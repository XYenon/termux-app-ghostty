#include "ghostty_engine.h"
#include "ghostty_renderer.h"

#include <android/keycodes.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <png.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <vector>

#define LOG_TAG "TermuxGhostty"

namespace {

std::once_flag g_sys_init;

class ScopedEngineLock {
  public:
    explicit ScopedEngineLock(TermuxGhosttyEngine *engine) : engine_(engine) {
        termux_ghostty_engine_lock(engine_);
    }

    ~ScopedEngineLock() {
        if (locked_) termux_ghostty_engine_unlock(engine_);
    }

    ScopedEngineLock(const ScopedEngineLock &) = delete;
    ScopedEngineLock &operator=(const ScopedEngineLock &) = delete;

    void unlock() {
        if (!locked_) return;
        termux_ghostty_engine_unlock(engine_);
        locked_ = false;
    }

  private:
    TermuxGhosttyEngine *engine_;
    bool locked_ = true;
};

template <typename T>
T terminal_data(jlong handle, GhosttyTerminalData data, T value = {}) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    ScopedEngineLock lock(engine);
    ghostty_terminal_get(engine->terminal, data, &value);
    return value;
}

JNIEnv *get_env(TermuxGhosttyEngine *engine, bool *attached) {
    *attached = false;
    JNIEnv *env = nullptr;
    if (engine->vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) ==
        JNI_OK) {
        return env;
    }
    if (engine->vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return nullptr;
    *attached = true;
    return env;
}

void release_env(TermuxGhosttyEngine *engine, bool attached) {
    if (attached) engine->vm->DetachCurrentThread();
}

void throw_illegal_state(JNIEnv *env, const char *message);
void clear_java_exception(JNIEnv *env, const char *operation);

// Runs callback with a JNIEnv for the current thread, then logs and clears
// any pending Java exception and detaches the thread if it was attached here.
template <typename Callback>
void with_java_env(TermuxGhosttyEngine *engine, const char *operation,
                   Callback callback) {
    bool attached;
    JNIEnv *env = get_env(engine, &attached);
    if (!env) return;
    callback(env);
    clear_java_exception(env, operation);
    release_env(engine, attached);
}

bool string_array(JNIEnv *env, jobjectArray values,
                  std::vector<std::string> *result) {
    result->clear();
    if (!values) return true;
    try {
        jsize count = env->GetArrayLength(values);
        if (env->ExceptionCheck()) return false;
        result->reserve(static_cast<size_t>(count));
        for (jsize i = 0; i < count; ++i) {
            auto value = static_cast<jstring>(
                env->GetObjectArrayElement(values, i));
            if (env->ExceptionCheck()) return false;
            if (!value) continue;
            const char *characters = env->GetStringUTFChars(value, nullptr);
            if (!characters) {
                env->DeleteLocalRef(value);
                if (!env->ExceptionCheck())
                    throw_illegal_state(env, "Could not read terminal font path");
                return false;
            }
            std::string path;
            try {
                path.assign(characters);
            } catch (...) {
                env->ReleaseStringUTFChars(value, characters);
                env->DeleteLocalRef(value);
                throw;
            }
            env->ReleaseStringUTFChars(value, characters);
            env->DeleteLocalRef(value);
            result->emplace_back(std::move(path));
        }
    } catch (const std::bad_alloc &) {
        if (!env->ExceptionCheck())
            throw_illegal_state(env, "Out of memory reading terminal fonts");
        return false;
    }
    return true;
}

void clear_java_exception(JNIEnv *env, const char *operation) {
    if (!env->ExceptionCheck()) return;
    __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                        "Java exception during %s", operation);
    env->ExceptionDescribe();
    env->ExceptionClear();
}

void write_pty(GhosttyTerminal, void *userdata, const uint8_t *data,
               size_t length) {
    auto *engine = static_cast<TermuxGhosttyEngine *>(userdata);
    if (engine->pending_pty_writes) {
        constexpr size_t kMaxPendingPtyWriteBytes = 32 * 1024 * 1024;
        if (engine->pending_pty_writes_overflow) return;
        if (length > kMaxPendingPtyWriteBytes -
                std::min(kMaxPendingPtyWriteBytes,
                         engine->pending_pty_writes->size())) {
            engine->pending_pty_writes->clear();
            engine->pending_pty_writes_overflow = true;
            return;
        }
        // Reentrant call while the engine mutex is held: defer the write so we
        // do not call back into Java (which may block on a full PTY queue)
        // while holding the lock and stalling the render thread.
        try {
            engine->pending_pty_writes->insert(
                engine->pending_pty_writes->end(), data, data + length);
        } catch (const std::bad_alloc &) {
            engine->callback_allocation_failed = true;
        }
        return;
    }
    with_java_env(engine, "PTY response", [&](JNIEnv *env) {
        constexpr size_t kChunkSize = 1024 * 1024;
        size_t offset = 0;
        while (offset < length && !env->ExceptionCheck()) {
            const jsize chunk = static_cast<jsize>(
                std::min(kChunkSize, length - offset));
            jbyteArray bytes = env->NewByteArray(chunk);
            if (!bytes) break;
            env->SetByteArrayRegion(
                bytes, 0, chunk,
                reinterpret_cast<const jbyte *>(data + offset));
            if (!env->ExceptionCheck()) {
                env->CallVoidMethod(
                    engine->output, engine->write_method, bytes, 0, chunk);
            }
            env->DeleteLocalRef(bytes);
            offset += static_cast<size_t>(chunk);
        }
    });
}

void render_hold(GhosttyTerminal terminal, void *userdata, bool held) {
    auto *engine = static_cast<TermuxGhosttyEngine *>(userdata);
    if (held) {
        // The callback runs under the engine lock, before any bytes following
        // mode 2026 have been processed. Keep this exact completed frame.
        engine->render_held = ghostty_render_state_update(
            engine->render_state, terminal) == GHOSTTY_SUCCESS;
        engine->render_hold_started = std::chrono::steady_clock::now();
    } else {
        engine->render_held = false;
    }
}

bool terminal_size(GhosttyTerminal terminal, void *,
                   GhosttySizeReportSize *out_size) {
    uint16_t columns = 0;
    uint16_t rows = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    if (!out_size ||
        ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_COLS,
                            &columns) != GHOSTTY_SUCCESS ||
        ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_ROWS,
                            &rows) != GHOSTTY_SUCCESS ||
        ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_WIDTH_PX,
                            &width) != GHOSTTY_SUCCESS ||
        ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_HEIGHT_PX,
                            &height) != GHOSTTY_SUCCESS ||
        columns == 0 || rows == 0) {
        return false;
    }

    *out_size = {
        rows,
        columns,
        width / columns,
        height / rows,
    };
    return true;
}

bool color_scheme(GhosttyTerminal terminal, void *,
                  GhosttyColorScheme *out_scheme) {
    GhosttyColorRgb background{};
    if (!out_scheme ||
        ghostty_terminal_get(terminal,
                            GHOSTTY_TERMINAL_DATA_COLOR_BACKGROUND,
                            &background) != GHOSTTY_SUCCESS) {
        return false;
    }

    *out_scheme = ghostty_color_perceived_luminance(&background) > 0.5
        ? GHOSTTY_COLOR_SCHEME_LIGHT
        : GHOSTTY_COLOR_SCHEME_DARK;
    return true;
}

void bell(GhosttyTerminal, void *userdata) {
    auto *engine = static_cast<TermuxGhosttyEngine *>(userdata);
    with_java_env(engine, "bell callback", [&](JNIEnv *env) {
        env->CallVoidMethod(engine->output, engine->bell_method);
    });
}

std::string ghostty_string(const GhosttyString &value) {
    if (!value.ptr || value.len == 0) return {};
    return {reinterpret_cast<const char *>(value.ptr), value.len};
}

std::string terminal_string(GhosttyTerminal terminal, GhosttyTerminalData data) {
    GhosttyString value{};
    if (ghostty_terminal_get(terminal, data, &value) != GHOSTTY_SUCCESS) {
        return {};
    }
    return ghostty_string(value);
}

jstring new_java_string_from_utf8(JNIEnv *env, const std::string &value) {
    std::vector<jchar> utf16;
    utf16.reserve(value.size());
    const auto *bytes =
        reinterpret_cast<const uint8_t *>(value.data());
    size_t index = 0;
    while (index < value.size()) {
        const uint8_t lead = bytes[index];
        uint32_t codepoint;
        size_t continuation;
        uint32_t minimum;
        if (lead < 0x80) {
            codepoint = lead;
            continuation = 0;
            minimum = 0;
        } else if ((lead & 0xe0) == 0xc0) {
            codepoint = lead & 0x1f;
            continuation = 1;
            minimum = 0x80;
        } else if ((lead & 0xf0) == 0xe0) {
            codepoint = lead & 0x0f;
            continuation = 2;
            minimum = 0x800;
        } else if ((lead & 0xf8) == 0xf0) {
            codepoint = lead & 0x07;
            continuation = 3;
            minimum = 0x10000;
        } else {
            utf16.push_back(0xfffd);
            ++index;
            continue;
        }

        if (continuation > value.size() - index - 1) {
            utf16.push_back(0xfffd);
            ++index;
            continue;
        }
        bool valid = true;
        for (size_t i = 1; i <= continuation; ++i) {
            const uint8_t next = bytes[index + i];
            if ((next & 0xc0) != 0x80) {
                valid = false;
                break;
            }
            codepoint = (codepoint << 6) | (next & 0x3f);
        }
        if (!valid || codepoint < minimum || codepoint > 0x10ffff ||
            (codepoint >= 0xd800 && codepoint <= 0xdfff)) {
            utf16.push_back(0xfffd);
            ++index;
            continue;
        }

        index += continuation + 1;
        if (codepoint <= 0xffff) {
            utf16.push_back(static_cast<jchar>(codepoint));
        } else {
            codepoint -= 0x10000;
            utf16.push_back(static_cast<jchar>(
                0xd800 + (codepoint >> 10)));
            utf16.push_back(static_cast<jchar>(
                0xdc00 + (codepoint & 0x3ff)));
        }
    }
    if (utf16.size() > static_cast<size_t>(INT_MAX)) return nullptr;
    return env->NewString(
        utf16.empty() ? nullptr : utf16.data(),
        static_cast<jsize>(utf16.size()));
}

// Java callbacks receive null rather than "" for absent strings.
jstring new_nullable_java_string(JNIEnv *env, const std::string &value) {
    return value.empty() ? nullptr : new_java_string_from_utf8(env, value);
}

bool byte_array_to_vector(JNIEnv *env, jbyteArray value,
                          std::vector<uint8_t> &result) {
    result.clear();
    if (!value) return true;
    const jsize length = env->GetArrayLength(value);
    if (env->ExceptionCheck()) return false;
    result.resize(static_cast<size_t>(length));
    if (length > 0) {
        env->GetByteArrayRegion(
            value, 0, length, reinterpret_cast<jbyte *>(result.data()));
    }
    return !env->ExceptionCheck();
}

// Re-reads a dirty title/pwd value under the engine lock and updates the
// published cache. Returns true with the previous and new values when it
// changed. All allocation happens before any state is modified, so a
// bad_alloc leaves the cache untouched and the value still dirty.
bool refresh_string_cache(GhosttyTerminal terminal, GhosttyTerminalData data,
                          bool *dirty, std::string *cache,
                          std::string *old_value, std::string *new_value) {
    if (!*dirty) return false;
    std::string value = terminal_string(terminal, data);
    if (value == *cache) {
        *dirty = false;
        return false;
    }
    *new_value = value;
    old_value->swap(*cache);
    cache->swap(value);
    *dirty = false;
    return true;
}

void title_changed(GhosttyTerminal, void *userdata) {
    static_cast<TermuxGhosttyEngine *>(userdata)->title_dirty = true;
}

void pwd_changed(GhosttyTerminal, void *userdata) {
    static_cast<TermuxGhosttyEngine *>(userdata)->pwd_dirty = true;
}

void program_status(GhosttyTerminal, void *userdata,
                    const GhosttyTerminalProgramStatus *report) {
    auto *engine = static_cast<TermuxGhosttyEngine *>(userdata);
    if (!engine->pending_program_status) return;
    try {
        TermuxGhosttyEngine::ProgramStatusEvent event;
        event.state = report->state;
        event.kind = report->kind;
        event.progress = report->progress;
        event.id.assign(reinterpret_cast<const char *>(report->id.ptr), report->id.len);
        event.app.assign(reinterpret_cast<const char *>(report->app.ptr), report->app.len);
        event.title.assign(reinterpret_cast<const char *>(report->title.ptr), report->title.len);
        event.message.assign(reinterpret_cast<const char *>(report->message.ptr), report->message.len);
        engine->pending_program_status->push_back(std::move(event));
    } catch (const std::bad_alloc &) {
        engine->callback_allocation_failed = true;
    }
}

void semantic_prompt(GhosttyTerminal, void *userdata,
                     const GhosttyTerminalSemanticPrompt *prompt) {
    auto *engine = static_cast<TermuxGhosttyEngine *>(userdata);
    if (!engine->pending_program_status ||
        prompt->kind != GHOSTTY_SEMANTIC_PROMPT_PROMPT_START) return;
    try {
        TermuxGhosttyEngine::ProgramStatusEvent event;
        event.prompt = true;
        engine->pending_program_status->push_back(std::move(event));
    } catch (const std::bad_alloc &) {
        engine->callback_allocation_failed = true;
    }
}

void notify_program_status(JNIEnv *env, TermuxGhosttyEngine *engine,
                           const TermuxGhosttyEngine::ProgramStatusEvent &event) {
    if (event.prompt) {
        env->CallVoidMethod(engine->output, engine->program_status_prompt_method);
    } else {
        jstring id = new_java_string_from_utf8(env, event.id);
        jstring app = new_java_string_from_utf8(env, event.app);
        jstring title = new_java_string_from_utf8(env, event.title);
        jstring message = new_java_string_from_utf8(env, event.message);
        if (!env->ExceptionCheck() && id && app && title && message) {
            env->CallVoidMethod(engine->output, engine->program_status_method,
                                event.state, event.kind, event.progress,
                                id, app, title, message);
        }
        env->DeleteLocalRef(id);
        env->DeleteLocalRef(app);
        env->DeleteLocalRef(title);
        env->DeleteLocalRef(message);
    }
    clear_java_exception(env, "program status callback");
}

void terminal_reset(GhosttyTerminal, void *userdata) {
    auto *engine = static_cast<TermuxGhosttyEngine *>(userdata);
    // RIS does not emit title/pwd effects. Mark both dirty so the caller
    // re-reads the cleared (or subsequently set) values and publishes any
    // change after releasing the engine lock.
    engine->title_dirty = true;
    engine->pwd_dirty = true;
    engine->render_held = false;
    ghostty_mouse_encoder_reset(engine->mouse_encoder);
    engine->pending_desktop_notification = false;
    engine->pending_notification_title.clear();
    engine->pending_notification_body.clear();
}

void desktop_notification(
    GhosttyTerminal, void *userdata,
    const GhosttyTerminalDesktopNotification *notification) {
    auto *engine = static_cast<TermuxGhosttyEngine *>(userdata);
    if (!notification ||
        (notification->title.len > 0 && !notification->title.ptr) ||
        (notification->body.len > 0 && !notification->body.ptr)) {
        return;
    }
    try {
        if (notification->title.len == 0) {
            engine->pending_notification_title.clear();
        } else {
            engine->pending_notification_title.assign(
                reinterpret_cast<const char *>(notification->title.ptr),
                notification->title.len);
        }
        if (notification->body.len == 0) {
            engine->pending_notification_body.clear();
        } else {
            engine->pending_notification_body.assign(
                reinterpret_cast<const char *>(notification->body.ptr),
                notification->body.len);
        }
        // A single PTY read can contain several requests. Keep the latest one;
        // Android applies user-visible rate limiting after the native lock is
        // released.
        engine->pending_desktop_notification = true;
    } catch (const std::bad_alloc &) {
        engine->callback_allocation_failed = true;
        engine->pending_desktop_notification = false;
    }
}

void progress_report(GhosttyTerminal, void *userdata,
                     const GhosttyTerminalProgressReport *report) {
    auto *engine = static_cast<TermuxGhosttyEngine *>(userdata);
    if (!report) return;
    engine->pending_progress_report = true;
    engine->pending_progress_state = static_cast<int>(report->state);
    engine->pending_progress_value = static_cast<int>(report->progress);
}

void notify_string_changed(TermuxGhosttyEngine *engine, jmethodID method,
                           const std::string &value, const char *operation) {
    with_java_env(engine, operation, [&](JNIEnv *env) {
        jstring java_value = new_nullable_java_string(env, value);
        if (!env->ExceptionCheck()) {
            env->CallVoidMethod(engine->output, method, java_value);
        }
        if (java_value) env->DeleteLocalRef(java_value);
    });
}

void notify_strings_changed(TermuxGhosttyEngine *engine, jmethodID method,
                            const std::string &first,
                            const std::string &second,
                            const char *operation) {
    with_java_env(engine, operation, [&](JNIEnv *env) {
        jstring java_first = new_nullable_java_string(env, first);
        jstring java_second = new_nullable_java_string(env, second);
        if (!env->ExceptionCheck()) {
            env->CallVoidMethod(engine->output, method, java_first,
                                java_second);
        }
        if (java_first) env->DeleteLocalRef(java_first);
        if (java_second) env->DeleteLocalRef(java_second);
    });
}

void notify_title_changed(TermuxGhosttyEngine *engine,
                          const std::string &old_title,
                          const std::string &new_title) {
    notify_strings_changed(engine, engine->title_method, old_title, new_title,
                           "title callback");
}

void notify_mouse_shape_changed(TermuxGhosttyEngine *engine, int shape) {
    with_java_env(engine, "mouse shape callback", [&](JNIEnv *env) {
        env->CallVoidMethod(engine->output, engine->mouse_shape_method,
                            static_cast<jint>(shape));
    });
}

void notify_progress_report(TermuxGhosttyEngine *engine, int state,
                            int progress) {
    with_java_env(engine, "progress report callback", [&](JNIEnv *env) {
        env->CallVoidMethod(engine->output, engine->progress_report_method,
                            static_cast<jint>(state),
                            static_cast<jint>(progress));
    });
}

// MIME types are restricted to visible ASCII, excluding spaces.
bool is_visible_ascii(const GhosttyString &value) {
    const auto *bytes = static_cast<const uint8_t *>(value.ptr);
    return std::all_of(bytes, bytes + value.len, [](uint8_t byte) {
        return byte >= 0x21 && byte <= 0x7e;
    });
}

GhosttyClipboardWriteResult clipboard_write_result(
    void *userdata, const GhosttyClipboardWrite *write) {
    constexpr size_t kMaxClipboardBytes = 64 * 1024 * 1024;
    constexpr size_t kMaxClipboardRepresentations = 1024;
    constexpr size_t kMaxMimeBytes = 256;
    auto *engine = static_cast<TermuxGhosttyEngine *>(userdata);
    if (!write)
        return GHOSTTY_CLIPBOARD_WRITE_RESULT_INVALID_DATA;
    if (write->contents_len > 0 && !write->contents) {
        return GHOSTTY_CLIPBOARD_WRITE_RESULT_INVALID_DATA;
    }

    if (write->contents_len > kMaxClipboardRepresentations ||
        write->contents_len > INT_MAX)
        return GHOSTTY_CLIPBOARD_WRITE_RESULT_INVALID_DATA;
    size_t total_bytes = 0;
    for (size_t i = 0; i < write->contents_len; ++i) {
        const auto &content = write->contents[i];
        if ((content.mime.len > 0 && !content.mime.ptr) ||
            (content.data.len > 0 && !content.data.ptr)) {
            return GHOSTTY_CLIPBOARD_WRITE_RESULT_INVALID_DATA;
        }
        if (content.mime.len == 0 || content.mime.len > kMaxMimeBytes ||
            content.data.len > INT_MAX)
            return GHOSTTY_CLIPBOARD_WRITE_RESULT_INVALID_DATA;
        if (content.data.len > kMaxClipboardBytes - total_bytes)
            return GHOSTTY_CLIPBOARD_WRITE_RESULT_INVALID_DATA;
        total_bytes += content.data.len;
        if (!is_visible_ascii(content.mime))
            return GHOSTTY_CLIPBOARD_WRITE_RESULT_INVALID_DATA;
    }

    bool attached;
    JNIEnv *env = get_env(engine, &attached);
    if (!env) return GHOSTTY_CLIPBOARD_WRITE_RESULT_IO_ERROR;

    jclass string_class = nullptr;
    jclass bytes_class = nullptr;
    jobjectArray mimes = nullptr;
    jobjectArray data = nullptr;
    bool item_allocation_failed = false;
    auto cleanup_allocations = [&]() {
        clear_java_exception(env, "clipboard allocation");
        if (string_class) env->DeleteLocalRef(string_class);
        if (bytes_class) env->DeleteLocalRef(bytes_class);
        if (mimes) env->DeleteLocalRef(mimes);
        if (data) env->DeleteLocalRef(data);
    };
    auto fail = [&]() {
        cleanup_allocations();
        release_env(engine, attached);
        return GHOSTTY_CLIPBOARD_WRITE_RESULT_IO_ERROR;
    };

    string_class = env->FindClass("java/lang/String");
    if (!string_class || env->ExceptionCheck()) return fail();
    bytes_class = env->FindClass("[B");
    if (!bytes_class || env->ExceptionCheck()) return fail();
    mimes = env->NewObjectArray(
        static_cast<jsize>(write->contents_len), string_class, nullptr);
    if (!mimes || env->ExceptionCheck()) return fail();
    data = env->NewObjectArray(
        static_cast<jsize>(write->contents_len), bytes_class, nullptr);
    if (!data || env->ExceptionCheck()) return fail();
    try {
        for (size_t i = 0; i < write->contents_len; ++i) {
            const auto &content = write->contents[i];
            std::string mime_value = ghostty_string(content.mime);
            jstring mime = env->NewStringUTF(mime_value.c_str());
            if (!mime || env->ExceptionCheck()) {
                item_allocation_failed = true;
                if (mime) env->DeleteLocalRef(mime);
                break;
            }
            jbyteArray bytes = env->NewByteArray(static_cast<jsize>(content.data.len));
            if (!bytes || env->ExceptionCheck()) {
                item_allocation_failed = true;
                env->DeleteLocalRef(mime);
                if (bytes) env->DeleteLocalRef(bytes);
                break;
            }
            if (content.data.len > 0) {
                env->SetByteArrayRegion(
                    bytes, 0, static_cast<jsize>(content.data.len),
                    reinterpret_cast<const jbyte *>(content.data.ptr));
            }
            if (!env->ExceptionCheck()) {
                env->SetObjectArrayElement(mimes, static_cast<jsize>(i), mime);
            }
            if (!env->ExceptionCheck()) {
                env->SetObjectArrayElement(data, static_cast<jsize>(i), bytes);
            }
            env->DeleteLocalRef(mime);
            env->DeleteLocalRef(bytes);
            if (env->ExceptionCheck()) break;
        }
    } catch (const std::bad_alloc &) {
        return fail();
    }
    if (item_allocation_failed || env->ExceptionCheck()) return fail();

    jint result = env->CallIntMethod(
        engine->output, engine->clipboard_write_method,
        static_cast<jint>(write->location), mimes, data,
        static_cast<jboolean>(write->contents_len == 0));
    bool failed = env->ExceptionCheck();
    clear_java_exception(env, "clipboard callback");
    env->DeleteLocalRef(string_class);
    env->DeleteLocalRef(bytes_class);
    env->DeleteLocalRef(mimes);
    env->DeleteLocalRef(data);
    release_env(engine, attached);
    if (failed || result < GHOSTTY_CLIPBOARD_WRITE_RESULT_SUCCESS ||
        result > GHOSTTY_CLIPBOARD_WRITE_RESULT_IO_ERROR) {
        return GHOSTTY_CLIPBOARD_WRITE_RESULT_IO_ERROR;
    }
    return static_cast<GhosttyClipboardWriteResult>(result);
}

void clipboard_write(GhosttyTerminal, void *userdata,
                     const GhosttyClipboardWrite *write) {
    if (!write) return;
    const GhosttyClipboardWriteReplyFn reply_fn = write->reply;
    if (!reply_fn) return;
    GhosttyClipboardWriteReply reply{};
    reply.size = sizeof(reply);
    reply.result = clipboard_write_result(userdata, write);
    reply_fn(write, &reply);
}

void clipboard_read(GhosttyTerminal, void *userdata,
                    const GhosttyClipboardRead *read) {
    auto *engine = static_cast<TermuxGhosttyEngine *>(userdata);
    if (!read || !read->reply) return;

    GhosttyClipboardReadReply reply{};
    reply.size = sizeof(reply);
    auto send_reply = [&](decltype(reply.result) result) {
        reply.result = result;
        read->reply(read, &reply);
    };

    constexpr size_t kMaxClipboardBytes = 64 * 1024 * 1024;
    constexpr size_t kMaxRequestedMimes = 4;
    constexpr jsize kMaxAvailableMimes = 16;
    constexpr size_t kMaxMimeBytes = 256;

    if (read->location != GHOSTTY_CLIPBOARD_LOCATION_STANDARD) {
        send_reply(GHOSTTY_CLIPBOARD_READ_RESULT_UNSUPPORTED);
        return;
    }
    if (read->mimes_len == 0 && !read->list) {
        send_reply(GHOSTTY_CLIPBOARD_READ_RESULT_SUCCESS);
        return;
    }
    const bool reads_content = read->mimes_len > 0;
    if (engine->clipboard_read_requests_remaining == 0 ||
        (reads_content && engine->clipboard_read_bytes_remaining == 0)) {
        send_reply(GHOSTTY_CLIPBOARD_READ_RESULT_IO_ERROR);
        return;
    }
    --engine->clipboard_read_requests_remaining;
    if (read->mimes_len > kMaxRequestedMimes ||
        (read->mimes_len > 0 && !read->mimes) ||
        read->name.len > kMaxMimeBytes ||
        (read->name.len > 0 && !read->name.ptr)) {
        send_reply(GHOSTTY_CLIPBOARD_READ_RESULT_IO_ERROR);
        return;
    }
    for (size_t i = 0; i < read->mimes_len; ++i) {
        if (!read->mimes[i].ptr || read->mimes[i].len == 0 ||
            read->mimes[i].len > kMaxMimeBytes ||
            !is_visible_ascii(read->mimes[i])) {
            send_reply(GHOSTTY_CLIPBOARD_READ_RESULT_IO_ERROR);
            return;
        }
    }

    bool attached;
    JNIEnv *env = get_env(engine, &attached);
    if (!env) {
        send_reply(GHOSTTY_CLIPBOARD_READ_RESULT_IO_ERROR);
        return;
    }
    jint permission = 1;
    try {
        if (read->mimes_len > 0) {
            std::string name_value = ghostty_string(read->name);
            jstring name = new_java_string_from_utf8(env, name_value);
            if (!name || env->ExceptionCheck()) {
                if (name) env->DeleteLocalRef(name);
                clear_java_exception(env, "clipboard permission allocation");
                release_env(engine, attached);
                send_reply(GHOSTTY_CLIPBOARD_READ_RESULT_IO_ERROR);
                return;
            }
            permission = env->CallIntMethod(
                engine->output, engine->clipboard_permission_method, name,
                static_cast<jboolean>(read->granted),
                static_cast<jboolean>(read->can_remember));
            if (name) env->DeleteLocalRef(name);
            if (env->ExceptionCheck() || permission <= 0) {
                clear_java_exception(env, "clipboard permission callback");
                release_env(engine, attached);
                send_reply(GHOSTTY_CLIPBOARD_READ_RESULT_DENIED);
                return;
            }
        }
    } catch (const std::bad_alloc &) {
        clear_java_exception(env, "clipboard permission allocation");
        release_env(engine, attached);
        send_reply(GHOSTTY_CLIPBOARD_READ_RESULT_IO_ERROR);
        return;
    }

    auto java_mimes = static_cast<jobjectArray>(env->CallObjectMethod(
        engine->output, engine->clipboard_mimes_method,
        static_cast<jint>(read->location)));
    if (env->ExceptionCheck() || !java_mimes) {
        clear_java_exception(env, "clipboard MIME callback");
        if (java_mimes) env->DeleteLocalRef(java_mimes);
        env->CallVoidMethod(engine->output, engine->clipboard_read_complete_method);
        clear_java_exception(env, "clipboard read completion");
        release_env(engine, attached);
        send_reply(GHOSTTY_CLIPBOARD_READ_RESULT_IO_ERROR);
        return;
    }

    std::vector<std::string> available_strings;
    std::vector<GhosttyString> available;
    std::vector<std::vector<uint8_t>> buffers;
    std::vector<GhosttyClipboardContent> contents;
    bool failed = false;
    size_t content_bytes = 0;
    static constexpr uint8_t kEmptyClipboardData = 0;
    try {
        jsize available_len = env->GetArrayLength(java_mimes);
        if (available_len < 0 || available_len > kMaxAvailableMimes) failed = true;
        if (!failed && read->list) {
            available_strings.reserve(static_cast<size_t>(available_len));
            for (jsize i = 0; i < available_len && !failed; ++i) {
                auto mime = static_cast<jstring>(
                    env->GetObjectArrayElement(java_mimes, i));
                const char *chars = mime
                    ? env->GetStringUTFChars(mime, nullptr) : nullptr;
                size_t length = chars ? strlen(chars) : 0;
                if (!chars || env->ExceptionCheck() || length == 0 ||
                    length > kMaxMimeBytes) {
                    failed = true;
                } else {
                    available_strings.emplace_back(chars, length);
                }
                if (chars) env->ReleaseStringUTFChars(mime, chars);
                if (mime) env->DeleteLocalRef(mime);
            }
        }
        available.reserve(available_strings.size());
        for (const auto &mime : available_strings)
            available.push_back({reinterpret_cast<const uint8_t *>(mime.data()), mime.size()});

        buffers.reserve(read->mimes_len);
        contents.reserve(read->mimes_len);
        for (size_t i = 0; i < read->mimes_len && !failed; ++i) {
            std::string mime_value = ghostty_string(read->mimes[i]);
            jstring mime = env->NewStringUTF(mime_value.c_str());
            if (!mime || env->ExceptionCheck()) {
                if (mime) env->DeleteLocalRef(mime);
                failed = true;
                break;
            }
            auto bytes = static_cast<jbyteArray>(env->CallObjectMethod(
                engine->output, engine->clipboard_read_method,
                static_cast<jint>(read->location), mime));
            if (mime) env->DeleteLocalRef(mime);
            if (env->ExceptionCheck()) {
                if (bytes) env->DeleteLocalRef(bytes);
                failed = true;
                break;
            }
            if (!bytes) continue;
            jsize length = env->GetArrayLength(bytes);
            const size_t request_budget = std::min(
                kMaxClipboardBytes, engine->clipboard_read_bytes_remaining);
            if (length < 0 || static_cast<size_t>(length) >
                    request_budget - content_bytes) {
                env->DeleteLocalRef(bytes);
                failed = true;
                break;
            }
            content_bytes += static_cast<size_t>(length);
            buffers.emplace_back(static_cast<size_t>(length));
            if (length > 0)
                env->GetByteArrayRegion(bytes, 0, length,
                    reinterpret_cast<jbyte *>(buffers.back().data()));
            env->DeleteLocalRef(bytes);
            if (env->ExceptionCheck()) {
                failed = true;
                break;
            }
            contents.push_back({
                read->mimes[i],
                {buffers.back().empty() ? &kEmptyClipboardData : buffers.back().data(),
                 buffers.back().size()}});
        }
    } catch (const std::bad_alloc &) {
        failed = true;
    }
    clear_java_exception(env, "clipboard read copy");
    env->DeleteLocalRef(java_mimes);
    env->CallVoidMethod(engine->output, engine->clipboard_read_complete_method);
    if (env->ExceptionCheck()) {
        clear_java_exception(env, "clipboard read completion");
        failed = true;
    }
    if (!failed) {
        engine->clipboard_read_bytes_remaining -= content_bytes;
        reply.contents = contents.empty() ? nullptr : contents.data();
        reply.contents_len = contents.size();
        reply.remember = permission == 2 && read->can_remember;
        if (read->list) {
            reply.available = available.empty() ? nullptr : available.data();
            reply.available_len = available.size();
        }
        send_reply(GHOSTTY_CLIPBOARD_READ_RESULT_SUCCESS);
    } else {
        send_reply(GHOSTTY_CLIPBOARD_READ_RESULT_IO_ERROR);
    }
    release_env(engine, attached);
}

void colors_changed(TermuxGhosttyEngine *engine) {
    with_java_env(engine, "colors callback", [&](JNIEnv *env) {
        env->CallVoidMethod(engine->output, engine->colors_method);
    });
}

bool read_background(GhosttyTerminal terminal, GhosttyColorRgb *color) {
    return ghostty_terminal_get(
        terminal, GHOSTTY_TERMINAL_DATA_COLOR_BACKGROUND, color) ==
        GHOSTTY_SUCCESS;
}

bool background_changed(bool had_before, GhosttyColorRgb before,
                        bool has_after, GhosttyColorRgb after) {
    if (had_before != has_after) return true;
    return had_before && (before.r != after.r || before.g != after.g ||
                          before.b != after.b);
}

bool decode_png(void *, const GhosttyAllocator *allocator, const uint8_t *data,
                size_t length, GhosttySysImage *out) {
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, data, length)) return false;
    image.format = PNG_FORMAT_RGBA;
    size_t size = PNG_IMAGE_SIZE(image);
    auto *pixels = static_cast<uint8_t *>(ghostty_alloc(allocator, size));
    if (!pixels) {
        png_image_free(&image);
        return false;
    }
    if (!png_image_finish_read(&image, nullptr, pixels, 0, nullptr)) {
        ghostty_free(allocator, pixels, size);
        png_image_free(&image);
        return false;
    }
    out->width = image.width;
    out->height = image.height;
    out->data = pixels;
    out->data_len = size;
    png_image_free(&image);
    return true;
}

void init_ghostty_sys() {
    ghostty_sys_set(GHOSTTY_SYS_OPT_DECODE_PNG,
                    reinterpret_cast<const void *>(decode_png));
    ghostty_sys_set(GHOSTTY_SYS_OPT_LOG,
                    reinterpret_cast<const void *>(ghostty_sys_log_stderr));
}

void throw_illegal_state(JNIEnv *env, const char *message) {
    jclass clazz = env->FindClass("java/lang/IllegalStateException");
    if (clazz) env->ThrowNew(clazz, message);
}

void throw_illegal_argument(JNIEnv *env, const char *message) {
    jclass clazz = env->FindClass("java/lang/IllegalArgumentException");
    if (clazz) env->ThrowNew(clazz, message);
}

// Extra-keys F13-F25 / Context Menu are not Android KeyEvent codes on
// API 30. These values are shared with ExtraKeysConstants.
constexpr jint kSyntheticKeyBase = 0x10000;
constexpr jint kSyntheticF13 = kSyntheticKeyBase + 13;
constexpr jint kSyntheticF25 = kSyntheticKeyBase + 25;
constexpr jint kSyntheticContextMenu = kSyntheticKeyBase + 29;

GhosttyKey map_android_key(jint key) {
    if (key >= AKEYCODE_A && key <= AKEYCODE_Z) {
        return static_cast<GhosttyKey>(
            GHOSTTY_KEY_A + (key - AKEYCODE_A));
    }
    if (key >= AKEYCODE_0 && key <= AKEYCODE_9) {
        return static_cast<GhosttyKey>(
            GHOSTTY_KEY_DIGIT_0 + (key - AKEYCODE_0));
    }
    if (key >= AKEYCODE_F1 && key <= AKEYCODE_F12) {
        return static_cast<GhosttyKey>(
            GHOSTTY_KEY_F1 + (key - AKEYCODE_F1));
    }
    if (key >= kSyntheticF13 && key <= kSyntheticF25) {
        return static_cast<GhosttyKey>(
            GHOSTTY_KEY_F13 + (key - kSyntheticF13));
    }
    if (key >= AKEYCODE_NUMPAD_0 && key <= AKEYCODE_NUMPAD_9) {
        return static_cast<GhosttyKey>(
            GHOSTTY_KEY_NUMPAD_0 + (key - AKEYCODE_NUMPAD_0));
    }
    switch (key) {
        case AKEYCODE_DEL: return GHOSTTY_KEY_BACKSPACE;
        case AKEYCODE_FORWARD_DEL: return GHOSTTY_KEY_DELETE;
        case AKEYCODE_ENTER: return GHOSTTY_KEY_ENTER;
        case AKEYCODE_DPAD_CENTER: return GHOSTTY_KEY_ENTER;
        case AKEYCODE_NUMPAD_ENTER: return GHOSTTY_KEY_NUMPAD_ENTER;
        case AKEYCODE_TAB: return GHOSTTY_KEY_TAB;
        case AKEYCODE_SPACE: return GHOSTTY_KEY_SPACE;
        case AKEYCODE_ESCAPE:
        case AKEYCODE_BACK: return GHOSTTY_KEY_ESCAPE;
        case AKEYCODE_DPAD_UP: return GHOSTTY_KEY_ARROW_UP;
        case AKEYCODE_DPAD_DOWN: return GHOSTTY_KEY_ARROW_DOWN;
        case AKEYCODE_DPAD_LEFT: return GHOSTTY_KEY_ARROW_LEFT;
        case AKEYCODE_DPAD_RIGHT: return GHOSTTY_KEY_ARROW_RIGHT;
        case AKEYCODE_MOVE_HOME: return GHOSTTY_KEY_HOME;
        case AKEYCODE_MOVE_END: return GHOSTTY_KEY_END;
        case AKEYCODE_INSERT: return GHOSTTY_KEY_INSERT;
        case AKEYCODE_PAGE_UP: return GHOSTTY_KEY_PAGE_UP;
        case AKEYCODE_PAGE_DOWN: return GHOSTTY_KEY_PAGE_DOWN;
        case AKEYCODE_NUM_LOCK: return GHOSTTY_KEY_NUM_LOCK;
        case AKEYCODE_NUMPAD_ADD: return GHOSTTY_KEY_NUMPAD_ADD;
        case AKEYCODE_NUMPAD_SUBTRACT: return GHOSTTY_KEY_NUMPAD_SUBTRACT;
        case AKEYCODE_NUMPAD_MULTIPLY: return GHOSTTY_KEY_NUMPAD_MULTIPLY;
        case AKEYCODE_NUMPAD_DIVIDE: return GHOSTTY_KEY_NUMPAD_DIVIDE;
        case AKEYCODE_NUMPAD_DOT: return GHOSTTY_KEY_NUMPAD_DECIMAL;
        case AKEYCODE_NUMPAD_COMMA: return GHOSTTY_KEY_NUMPAD_COMMA;
        case AKEYCODE_NUMPAD_EQUALS: return GHOSTTY_KEY_NUMPAD_EQUAL;
        case AKEYCODE_MINUS: return GHOSTTY_KEY_MINUS;
        case AKEYCODE_EQUALS: return GHOSTTY_KEY_EQUAL;
        case AKEYCODE_LEFT_BRACKET: return GHOSTTY_KEY_BRACKET_LEFT;
        case AKEYCODE_RIGHT_BRACKET: return GHOSTTY_KEY_BRACKET_RIGHT;
        case AKEYCODE_BACKSLASH: return GHOSTTY_KEY_BACKSLASH;
        case AKEYCODE_SEMICOLON: return GHOSTTY_KEY_SEMICOLON;
        case AKEYCODE_APOSTROPHE: return GHOSTTY_KEY_QUOTE;
        case AKEYCODE_COMMA: return GHOSTTY_KEY_COMMA;
        case AKEYCODE_PERIOD: return GHOSTTY_KEY_PERIOD;
        case AKEYCODE_SLASH: return GHOSTTY_KEY_SLASH;
        case AKEYCODE_GRAVE: return GHOSTTY_KEY_BACKQUOTE;
        case AKEYCODE_SHIFT_LEFT: return GHOSTTY_KEY_SHIFT_LEFT;
        case AKEYCODE_SHIFT_RIGHT: return GHOSTTY_KEY_SHIFT_RIGHT;
        case AKEYCODE_CTRL_LEFT: return GHOSTTY_KEY_CONTROL_LEFT;
        case AKEYCODE_CTRL_RIGHT: return GHOSTTY_KEY_CONTROL_RIGHT;
        case AKEYCODE_ALT_LEFT: return GHOSTTY_KEY_ALT_LEFT;
        case AKEYCODE_ALT_RIGHT: return GHOSTTY_KEY_ALT_RIGHT;
        case AKEYCODE_META_LEFT: return GHOSTTY_KEY_META_LEFT;
        case AKEYCODE_META_RIGHT: return GHOSTTY_KEY_META_RIGHT;
        case AKEYCODE_CAPS_LOCK: return GHOSTTY_KEY_CAPS_LOCK;
        case AKEYCODE_SYSRQ: return GHOSTTY_KEY_PRINT_SCREEN;
        case AKEYCODE_BREAK: return GHOSTTY_KEY_PAUSE;
        case AKEYCODE_HELP: return GHOSTTY_KEY_HELP;
        case kSyntheticContextMenu: return GHOSTTY_KEY_CONTEXT_MENU;
        default: return GHOSTTY_KEY_UNIDENTIFIED;
    }
}

jbyteArray vector_to_byte_array(JNIEnv *env, const uint8_t *data,
                                size_t length) {
    jbyteArray result = env->NewByteArray(static_cast<jsize>(length));
    if (result && length > 0) {
        env->SetByteArrayRegion(result, 0, static_cast<jsize>(length),
                                reinterpret_cast<const jbyte *>(data));
    }
    return result;
}

// Copies a buffer allocated by libghostty's default allocator into a Java
// byte array and frees the native buffer.
jbyteArray take_ghostty_bytes(JNIEnv *env, uint8_t *data, size_t length) {
    jbyteArray bytes = vector_to_byte_array(env, data, length);
    ghostty_free(nullptr, data, length);
    return bytes;
}

template <size_t N>
jintArray new_int_array(JNIEnv *env, const jint (&values)[N]) {
    jintArray array = env->NewIntArray(static_cast<jsize>(N));
    if (array) env->SetIntArrayRegion(array, 0, static_cast<jsize>(N), values);
    return array;
}

jbyteArray format_transcript(JNIEnv *env, TermuxGhosttyEngine *engine,
                             bool unwrap, bool trim,
                             const GhosttySelection *selection = nullptr) {
    GhosttyFormatter formatter = nullptr;
    if (ghostty_formatter_terminal_new(nullptr, &formatter, engine->terminal) !=
        GHOSTTY_SUCCESS) {
        return nullptr;
    }
    const GhosttyFormatterExtras extras = GHOSTTY_FORMATTER_EXTRAS_NONE;
    GhosttyResult result = ghostty_formatter_set(
        formatter, GHOSTTY_FORMATTER_OPT_UNWRAP, &unwrap);
    if (result == GHOSTTY_SUCCESS) result = ghostty_formatter_set(
        formatter, GHOSTTY_FORMATTER_OPT_TRIM, &trim);
    if (result == GHOSTTY_SUCCESS) result = ghostty_formatter_set(
        formatter, GHOSTTY_FORMATTER_OPT_EXTRAS, &extras);
    if (result == GHOSTTY_SUCCESS && selection) result = ghostty_formatter_set(
        formatter, GHOSTTY_FORMATTER_OPT_SELECTION, selection);
    uint8_t *data = nullptr;
    size_t length = 0;
    if (result == GHOSTTY_SUCCESS) result =
        ghostty_formatter_format_alloc(formatter, nullptr, &data, &length);
    ghostty_formatter_free(formatter);
    if (result != GHOSTTY_SUCCESS) return nullptr;
    return take_ghostty_bytes(env, data, length);
}

bool relative_viewport_ref(TermuxGhosttyEngine *engine, int column, int row,
                           const GhosttyTerminalScrollbar &scrollbar,
                           GhosttyGridRef *out) {
    if (scrollbar.total == 0) return false;
    int64_t screen_row =
        static_cast<int64_t>(scrollbar.offset) + static_cast<int64_t>(row);
    screen_row = std::max<int64_t>(0, std::min<int64_t>(
        screen_row, static_cast<int64_t>(scrollbar.total - 1)));
    GhosttyPoint point{};
    point.tag = GHOSTTY_POINT_TAG_SCREEN;
    point.value.coordinate.x = static_cast<uint16_t>(std::max(0, column));
    point.value.coordinate.y = static_cast<uint32_t>(screen_row);
    *out = {};
    return ghostty_terminal_grid_ref(engine->terminal, point, out) ==
        GHOSTTY_SUCCESS;
}

bool viewport_ref(TermuxGhosttyEngine *engine, int column, int row,
                  GhosttyGridRef *out) {
    GhosttyPoint point{};
    point.tag = GHOSTTY_POINT_TAG_VIEWPORT;
    point.value.coordinate.x = static_cast<uint16_t>(std::max(0, column));
    point.value.coordinate.y = static_cast<uint32_t>(std::max(0, row));
    *out = {};
    return ghostty_terminal_grid_ref(engine->terminal, point, out) ==
        GHOSTTY_SUCCESS;
}

jbyteArray format_selection(JNIEnv *env, TermuxGhosttyEngine *engine,
                            const GhosttySelection &selection, bool unwrap,
                            bool trim) {
    return format_transcript(env, engine, unwrap, trim, &selection);
}

void destroy_engine(JNIEnv *env, TermuxGhosttyEngine *engine) {
    if (!engine) return;
    termux_renderer_destroy(engine->renderer);
    ghostty_search_free(engine->search);
    ghostty_render_state_row_cells_free(engine->row_cells);
    ghostty_render_state_row_iterator_free(engine->row_iterator);
    ghostty_render_state_free(engine->render_state);
    ghostty_mouse_event_free(engine->mouse_event);
    ghostty_mouse_encoder_free(engine->mouse_encoder);
    ghostty_key_event_free(engine->key_event);
    ghostty_key_encoder_free(engine->key_encoder);
    ghostty_terminal_free(engine->terminal);
    if (engine->output) env->DeleteGlobalRef(engine->output);
    pthread_mutex_destroy(&engine->mutex);
    delete engine;
}

}  // namespace

TermuxGhosttyEngine *termux_ghostty_engine_from_handle(jlong handle) {
    return reinterpret_cast<TermuxGhosttyEngine *>(
        static_cast<uintptr_t>(handle));
}

void termux_ghostty_engine_lock(TermuxGhosttyEngine *engine) {
    pthread_mutex_lock(&engine->mutex);
}

void termux_ghostty_engine_unlock(TermuxGhosttyEngine *engine) {
    pthread_mutex_unlock(&engine->mutex);
}

void termux_ghostty_engine_write(TermuxGhosttyEngine *engine,
                                 const uint8_t *data, size_t length) {
    write_pty(engine->terminal, engine, data, length);
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeCreate(
    JNIEnv *env, jclass, jobject output, jint columns, jint rows,
    jint cell_width, jint cell_height, jint transcript_rows) {
    std::call_once(g_sys_init, init_ghostty_sys);

    auto *engine = new (std::nothrow) TermuxGhosttyEngine{};
    if (!engine) {
        throw_illegal_state(env, "Out of memory creating libghostty terminal");
        return 0;
    }
    env->GetJavaVM(&engine->vm);
    engine->output = env->NewGlobalRef(output);
    pthread_mutex_init(&engine->mutex, nullptr);

    jclass output_class = env->GetObjectClass(output);
    engine->write_method = env->GetMethodID(output_class, "write", "([BII)V");
    engine->title_method = env->GetMethodID(
        output_class, "titleChanged",
        "(Ljava/lang/String;Ljava/lang/String;)V");
    engine->pwd_method = env->GetMethodID(
        output_class, "workingDirectoryChanged", "(Ljava/lang/String;)V");
    engine->mouse_shape_method = env->GetMethodID(
        output_class, "onMouseShapeChanged", "(I)V");
    engine->desktop_notification_method = env->GetMethodID(
        output_class, "onDesktopNotification",
        "(Ljava/lang/String;Ljava/lang/String;)V");
    engine->progress_report_method = env->GetMethodID(
        output_class, "onProgressReport", "(II)V");
    engine->program_status_method = env->GetMethodID(
        output_class, "onProgramStatusReport",
        "(IIILjava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");
    engine->program_status_prompt_method = env->GetMethodID(
        output_class, "onProgramStatusPrompt", "()V");
    engine->clipboard_write_method = env->GetMethodID(
        output_class, "onOscClipboard", "(I[Ljava/lang/String;[[BZ)I");
    engine->clipboard_permission_method = env->GetMethodID(
        output_class, "onOscClipboardReadPermission",
        "(Ljava/lang/String;ZZ)I");
    engine->clipboard_mimes_method = env->GetMethodID(
        output_class, "onOscClipboardMimeTypes", "(I)[Ljava/lang/String;");
    engine->clipboard_read_method = env->GetMethodID(
        output_class, "onOscClipboardRead", "(ILjava/lang/String;)[B");
    engine->clipboard_read_complete_method = env->GetMethodID(
        output_class, "onOscClipboardReadComplete", "()V");
    engine->bell_method = env->GetMethodID(output_class, "onBell", "()V");
    engine->colors_method =
        env->GetMethodID(output_class, "onColorsChanged", "()V");
    env->DeleteLocalRef(output_class);
    if (env->ExceptionCheck()) {
        clear_java_exception(env, "resolving TerminalOutput methods");
        env->DeleteGlobalRef(engine->output);
        pthread_mutex_destroy(&engine->mutex);
        delete engine;
        throw_illegal_state(env, "Invalid TerminalOutput JNI interface");
        return 0;
    }

    const bool track_last_mouse_cell = true;
    if (ghostty_terminal_new(nullptr, &engine->terminal,
                             static_cast<uint16_t>(columns),
                             static_cast<uint16_t>(rows)) !=
            GHOSTTY_SUCCESS ||
        ghostty_key_encoder_new(nullptr, &engine->key_encoder) !=
            GHOSTTY_SUCCESS ||
        ghostty_key_event_new(nullptr, &engine->key_event) != GHOSTTY_SUCCESS ||
        ghostty_mouse_encoder_new(nullptr, &engine->mouse_encoder) !=
            GHOSTTY_SUCCESS ||
        ghostty_mouse_encoder_set(engine->mouse_encoder,
                                 GHOSTTY_MOUSE_ENCODER_OPT_TRACK_LAST_CELL,
                                 &track_last_mouse_cell) != GHOSTTY_SUCCESS ||
        ghostty_mouse_event_new(nullptr, &engine->mouse_event) !=
            GHOSTTY_SUCCESS ||
        ghostty_render_state_new(nullptr, &engine->render_state) !=
            GHOSTTY_SUCCESS ||
        ghostty_render_state_row_iterator_new(nullptr, &engine->row_iterator) !=
            GHOSTTY_SUCCESS ||
        ghostty_render_state_row_cells_new(nullptr, &engine->row_cells) !=
            GHOSTTY_SUCCESS) {
        destroy_engine(env, engine);
        throw_illegal_state(env, "Could not initialize libghostty state");
        return 0;
    }

    size_t max_scrollback =
        static_cast<size_t>(std::max(0, transcript_rows));
    if (ghostty_terminal_set(
            engine->terminal, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_LINES,
            &max_scrollback) != GHOSTTY_SUCCESS) {
        destroy_engine(env, engine);
        throw_illegal_state(env, "Could not configure terminal scrollback");
        return 0;
    }

    static constexpr uint8_t terminfo_name_data[] = "xterm-ghostty";
    const GhosttyString terminfo_name{
        terminfo_name_data,
        sizeof(terminfo_name_data) - 1,
    };
    if (ghostty_terminal_set(engine->terminal,
                             GHOSTTY_TERMINAL_OPT_TERMINFO_NAME,
                             &terminfo_name) != GHOSTTY_SUCCESS) {
        destroy_engine(env, engine);
        throw_illegal_state(env, "Could not configure terminal name");
        return 0;
    }

    // Default grapheme clustering (private mode 2027) to enabled so
    // multi-codepoint emoji such as 🏳️‍⚧️ are stored as a single cell and can
    // render as one glyph. Applications can still toggle it via CSI ?2027 h/l,
    // and a full reset (RIS) restores this configured default.
    const GhosttyTerminalModeConfig grapheme_cluster_mode{
        GHOSTTY_MODE_GRAPHEME_CLUSTER,
        true,
    };
    if (ghostty_terminal_set(engine->terminal,
                             GHOSTTY_TERMINAL_OPT_MODE_DEFAULT,
                             &grapheme_cluster_mode) != GHOSTTY_SUCCESS) {
        destroy_engine(env, engine);
        throw_illegal_state(env,
                            "Could not enable grapheme cluster mode");
        return 0;
    }

    ghostty_terminal_set(engine->terminal, GHOSTTY_TERMINAL_OPT_USERDATA,
                         engine);
    ghostty_terminal_set(engine->terminal, GHOSTTY_TERMINAL_OPT_WRITE_PTY,
                         reinterpret_cast<const void *>(write_pty));
    ghostty_terminal_set(engine->terminal, GHOSTTY_TERMINAL_OPT_RENDER_HOLD,
                         reinterpret_cast<const void *>(render_hold));
    ghostty_terminal_set(engine->terminal, GHOSTTY_TERMINAL_OPT_RESET,
                         reinterpret_cast<const void *>(terminal_reset));
    ghostty_terminal_set(engine->terminal, GHOSTTY_TERMINAL_OPT_SIZE,
                         reinterpret_cast<const void *>(terminal_size));
    ghostty_terminal_set(engine->terminal, GHOSTTY_TERMINAL_OPT_COLOR_SCHEME,
                         reinterpret_cast<const void *>(color_scheme));
    ghostty_terminal_set(engine->terminal, GHOSTTY_TERMINAL_OPT_BELL,
                         reinterpret_cast<const void *>(bell));
    ghostty_terminal_set(engine->terminal, GHOSTTY_TERMINAL_OPT_TITLE_CHANGED,
                         reinterpret_cast<const void *>(title_changed));
    ghostty_terminal_set(engine->terminal, GHOSTTY_TERMINAL_OPT_PWD_CHANGED,
                         reinterpret_cast<const void *>(pwd_changed));
    ghostty_terminal_set(
        engine->terminal, GHOSTTY_TERMINAL_OPT_DESKTOP_NOTIFICATION,
        reinterpret_cast<const void *>(desktop_notification));
    ghostty_terminal_set(engine->terminal,
                         GHOSTTY_TERMINAL_OPT_PROGRESS_REPORT,
                         reinterpret_cast<const void *>(progress_report));
    ghostty_terminal_set(engine->terminal, GHOSTTY_TERMINAL_OPT_PROGRAM_STATUS,
                         reinterpret_cast<const void *>(program_status));
    ghostty_terminal_set(engine->terminal, GHOSTTY_TERMINAL_OPT_SEMANTIC_PROMPT,
                         reinterpret_cast<const void *>(semantic_prompt));
    ghostty_terminal_set(engine->terminal, GHOSTTY_TERMINAL_OPT_CLIPBOARD_WRITE,
                         reinterpret_cast<const void *>(clipboard_write));
    ghostty_terminal_set(engine->terminal, GHOSTTY_TERMINAL_OPT_CLIPBOARD_READ,
                         reinterpret_cast<const void *>(clipboard_read));
    ghostty_terminal_resize(engine->terminal, static_cast<uint16_t>(columns),
                            static_cast<uint16_t>(rows),
                            static_cast<uint32_t>(cell_width),
                            static_cast<uint32_t>(cell_height));
    engine->mouse_shape = GHOSTTY_MOUSE_SHAPE_TEXT;
    return reinterpret_cast<jlong>(engine);
}

extern "C" JNIEXPORT jintArray JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeMeasureFont(
    JNIEnv *env, jclass, jint text_size, jobjectArray font_paths) {
    std::vector<std::string> paths;
    if (!string_array(env, font_paths, &paths)) return nullptr;
    try {
        uint32_t width = 0;
        uint32_t height = 0;
        std::string error;
        bool success = termux_renderer_measure_font(
            static_cast<uint32_t>(text_size), paths, &width, &height, &error);
        if (!success) {
            throw_illegal_state(env, error.c_str());
            return nullptr;
        }
        const jint values[] = {
            static_cast<jint>(width),
            static_cast<jint>(height),
        };
        return new_int_array(env, values);
    } catch (const std::bad_alloc &) {
        throw_illegal_state(env, "Out of memory measuring terminal fonts");
        return nullptr;
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeDestroy(
    JNIEnv *env, jclass, jlong handle) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    destroy_engine(env, engine);
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeFeed(
    JNIEnv *env, jclass, jlong handle, jbyteArray data, jint offset,
    jint count) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    if (!engine || !data || offset < 0 || count < 0 ||
        offset > env->GetArrayLength(data) ||
        count > env->GetArrayLength(data) - offset) {
        throw_illegal_argument(env, "Invalid VT input range");
        return;
    }
    try {
        GhosttyColorRgb before{};
        GhosttyColorRgb after{};
        std::string old_title;
        std::string new_title;
        std::string old_pwd;
        std::string new_pwd;
        bool title_updated;
        bool pwd_updated;
        int old_mouse_shape;
        int new_mouse_shape;
        bool has_notification;
        std::string notification_title;
        std::string notification_body;
        bool has_progress;
        int progress_state;
        int progress_value;
        std::vector<TermuxGhosttyEngine::ProgramStatusEvent> program_events;
        std::vector<uint8_t> pty_replies;
        bool callback_allocation_failed;
        bool pty_replies_overflow;
        bool had_before;
        bool has_after;
        {
            ScopedEngineLock lock(engine);
            // Java rejects concurrent feeds, but the reused buffer is still
            // only accessed under the engine mutex.
            std::vector<uint8_t> &buffer = engine->feed_buffer;
            buffer.resize(static_cast<size_t>(count));
            env->GetByteArrayRegion(data, offset, count,
                                    reinterpret_cast<jbyte *>(buffer.data()));
            if (env->ExceptionCheck()) return;
            old_mouse_shape = engine->mouse_shape;
            engine->pending_desktop_notification = false;
            engine->pending_progress_report = false;
            engine->callback_allocation_failed = false;
            engine->pending_pty_writes_overflow = false;
            engine->clipboard_read_bytes_remaining = 64 * 1024 * 1024;
            engine->clipboard_read_requests_remaining = 16;
            had_before = read_background(engine->terminal, &before);
            engine->pending_pty_writes = &pty_replies;
            engine->pending_program_status = &program_events;
            ghostty_terminal_vt_write(
                engine->terminal, buffer.data(), buffer.size());
            engine->pending_program_status = nullptr;
            engine->pending_pty_writes = nullptr;
            has_after = read_background(engine->terminal, &after);
            title_updated = refresh_string_cache(
                engine->terminal, GHOSTTY_TERMINAL_DATA_TITLE,
                &engine->title_dirty, &engine->title, &old_title, &new_title);
            pwd_updated = refresh_string_cache(
                engine->terminal, GHOSTTY_TERMINAL_DATA_PWD,
                &engine->pwd_dirty, &engine->pwd, &old_pwd, &new_pwd);
            GhosttyMouseShape mouse_shape =
                GHOSTTY_MOUSE_SHAPE_TEXT;
            ghostty_terminal_get(engine->terminal,
                                 GHOSTTY_TERMINAL_DATA_MOUSE_SHAPE,
                                 &mouse_shape);
            new_mouse_shape = static_cast<int>(mouse_shape);
            engine->mouse_shape = new_mouse_shape;
            has_notification = engine->pending_desktop_notification;
            if (has_notification) {
                notification_title.swap(engine->pending_notification_title);
                notification_body.swap(engine->pending_notification_body);
                engine->pending_desktop_notification = false;
            }
            has_progress = engine->pending_progress_report;
            progress_state = engine->pending_progress_state;
            progress_value = engine->pending_progress_value;
            callback_allocation_failed = engine->callback_allocation_failed;
            pty_replies_overflow = engine->pending_pty_writes_overflow;
        }
        if (callback_allocation_failed) {
            throw std::bad_alloc();
        }
        if (!pty_replies_overflow && !pty_replies.empty()) {
            termux_ghostty_engine_write(engine, pty_replies.data(),
                                        pty_replies.size());
        }
        if (title_updated) {
            notify_title_changed(engine, old_title, new_title);
        }
        if (pwd_updated) {
            notify_string_changed(engine, engine->pwd_method, new_pwd,
                                  "working directory callback");
        }
        if (old_mouse_shape != new_mouse_shape) {
            notify_mouse_shape_changed(engine, new_mouse_shape);
        }
        if (has_notification) {
            notify_strings_changed(engine, engine->desktop_notification_method,
                                   notification_title, notification_body,
                                   "desktop notification callback");
        }
        if (has_progress) {
            notify_progress_report(engine, progress_state, progress_value);
        }
        for (const auto &event : program_events) {
            notify_program_status(env, engine, event);
        }
        if (background_changed(had_before, before, has_after, after)) {
            colors_changed(engine);
        }
    } catch (const std::bad_alloc &) {
        {
            ScopedEngineLock lock(engine);
            engine->pending_pty_writes = nullptr;
            engine->pending_program_status = nullptr;
        }
        throw_illegal_state(env, "Out of memory handling terminal effects");
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeResize(
    JNIEnv *, jclass, jlong handle, jint columns, jint rows, jint cell_width,
    jint cell_height) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    termux_ghostty_engine_lock(engine);
    ghostty_terminal_resize(engine->terminal, static_cast<uint16_t>(columns),
                            static_cast<uint16_t>(rows),
                            static_cast<uint32_t>(cell_width),
                            static_cast<uint32_t>(cell_height));
    termux_ghostty_engine_unlock(engine);
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeReset(
    JNIEnv *env, jclass, jlong handle) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    try {
        GhosttyColorRgb before{};
        GhosttyColorRgb after{};
        std::string old_title;
        std::string new_title;
        std::string old_pwd;
        std::string new_pwd;
        bool title_updated;
        bool pwd_updated;
        int old_mouse_shape;
        bool had_before;
        bool has_after;
        {
            ScopedEngineLock lock(engine);
            had_before = read_background(engine->terminal, &before);
            ghostty_terminal_reset(engine->terminal);
            terminal_reset(engine->terminal, engine);
            has_after = read_background(engine->terminal, &after);
            old_mouse_shape = engine->mouse_shape;
            engine->mouse_shape = GHOSTTY_MOUSE_SHAPE_TEXT;
            // The reset cleared title and pwd; publish only real changes.
            title_updated = refresh_string_cache(
                engine->terminal, GHOSTTY_TERMINAL_DATA_TITLE,
                &engine->title_dirty, &engine->title, &old_title, &new_title);
            pwd_updated = refresh_string_cache(
                engine->terminal, GHOSTTY_TERMINAL_DATA_PWD,
                &engine->pwd_dirty, &engine->pwd, &old_pwd, &new_pwd);
        }
        if (title_updated) {
            notify_title_changed(engine, old_title, new_title);
        }
        if (pwd_updated) {
            notify_string_changed(engine, engine->pwd_method, new_pwd,
                                  "working directory reset callback");
        }
        if (old_mouse_shape != GHOSTTY_MOUSE_SHAPE_TEXT) {
            notify_mouse_shape_changed(
                engine, GHOSTTY_MOUSE_SHAPE_TEXT);
        }
        notify_progress_report(
            engine, GHOSTTY_TERMINAL_PROGRESS_STATE_REMOVE, -1);
        notify_program_status(env, engine, TermuxGhosttyEngine::ProgramStatusEvent{});
        if (background_changed(had_before, before, has_after, after)) {
            colors_changed(engine);
        }
    } catch (const std::bad_alloc &) {
        throw_illegal_state(env, "Out of memory resetting libghostty terminal");
    }
}

extern "C" JNIEXPORT jint JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeGetInt(
    JNIEnv *, jclass, jlong handle, jint data) {
    return static_cast<jint>(terminal_data<uint64_t>(
        handle, static_cast<GhosttyTerminalData>(data)));
}

extern "C" JNIEXPORT jint JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeGetMouseShape(
    JNIEnv *, jclass, jlong handle) {
    return static_cast<jint>(terminal_data(
        handle, GHOSTTY_TERMINAL_DATA_MOUSE_SHAPE, GHOSTTY_MOUSE_SHAPE_TEXT));
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeGetBoolean(
    JNIEnv *, jclass, jlong handle, jint data) {
    return terminal_data<bool>(handle, static_cast<GhosttyTerminalData>(data));
}

extern "C" JNIEXPORT jint JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeGetBackgroundColor(
    JNIEnv *, jclass, jlong handle) {
    GhosttyColorRgb color = terminal_data<GhosttyColorRgb>(
        handle, GHOSTTY_TERMINAL_DATA_COLOR_BACKGROUND);
    return static_cast<jint>(0xff000000u |
        (static_cast<uint32_t>(color.r) << 16u) |
        (static_cast<uint32_t>(color.g) << 8u) | color.b);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeGetString(
    JNIEnv *env, jclass, jlong handle, jint data) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    std::string value;
    termux_ghostty_engine_lock(engine);
    value = terminal_string(engine->terminal,
                            static_cast<GhosttyTerminalData>(data));
    termux_ghostty_engine_unlock(engine);
    return new_nullable_java_string(env, value);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeGetViewportOffset(
    JNIEnv *, jclass, jlong handle) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    GhosttyTerminalScrollbar scrollbar{};
    termux_ghostty_engine_lock(engine);
    GhosttyResult result = ghostty_terminal_get(
        engine->terminal, GHOSTTY_TERMINAL_DATA_SCROLLBAR, &scrollbar);
    termux_ghostty_engine_unlock(engine);
    if (result != GHOSTTY_SUCCESS) return 0;
    return static_cast<jint>(std::min<uint64_t>(
        scrollbar.offset, static_cast<uint64_t>(INT_MAX)));
}

extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeFormatTranscript(
    JNIEnv *env, jclass, jlong handle, jboolean unwrap, jboolean trim) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    termux_ghostty_engine_lock(engine);
    jbyteArray result = format_transcript(env, engine, unwrap, trim);
    termux_ghostty_engine_unlock(engine);
    return result;
}

extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeFormatViewport(
    JNIEnv *env, jclass, jlong handle) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    GhosttyTerminalScrollbar scrollbar{};
    GhosttySelection selection{};
    uint16_t columns = 0;
    termux_ghostty_engine_lock(engine);
    bool ok = ghostty_terminal_get(
                  engine->terminal, GHOSTTY_TERMINAL_DATA_SCROLLBAR,
                  &scrollbar) == GHOSTTY_SUCCESS &&
        ghostty_terminal_get(engine->terminal, GHOSTTY_TERMINAL_DATA_COLS,
                             &columns) == GHOSTTY_SUCCESS &&
        columns > 0 && scrollbar.len > 0 &&
        relative_viewport_ref(engine, 0, 0, scrollbar, &selection.start) &&
        relative_viewport_ref(
            engine, columns - 1, static_cast<int>(scrollbar.len - 1),
            scrollbar, &selection.end);
    jbyteArray result =
        ok ? format_selection(env, engine, selection, false, false) : nullptr;
    termux_ghostty_engine_unlock(engine);
    return result;
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeSetColorScheme(
    JNIEnv *env, jclass, jlong handle, jintArray colors) {
    if (!colors || env->GetArrayLength(colors) < 259) {
        throw_illegal_argument(env, "Terminal color scheme must have 259 colors");
        return;
    }
    jint *values = env->GetIntArrayElements(colors, nullptr);
    auto rgb = [](jint argb) -> GhosttyColorRgb {
        return {
            static_cast<uint8_t>((argb >> 16) & 0xff),
            static_cast<uint8_t>((argb >> 8) & 0xff),
            static_cast<uint8_t>(argb & 0xff),
        };
    };
    GhosttyColorRgb palette[256];
    for (size_t i = 0; i < 256; ++i) palette[i] = rgb(values[i]);
    GhosttyColorRgb foreground = rgb(values[256]);
    GhosttyColorRgb background = rgb(values[257]);
    GhosttyColorRgb cursor = rgb(values[258]);
    env->ReleaseIntArrayElements(colors, values, JNI_ABORT);

    auto *engine = termux_ghostty_engine_from_handle(handle);
    termux_ghostty_engine_lock(engine);
    ghostty_terminal_set(engine->terminal,
                         GHOSTTY_TERMINAL_OPT_COLOR_PALETTE, palette);
    ghostty_terminal_set(engine->terminal,
                         GHOSTTY_TERMINAL_OPT_COLOR_FOREGROUND, &foreground);
    ghostty_terminal_set(engine->terminal,
                         GHOSTTY_TERMINAL_OPT_COLOR_BACKGROUND, &background);
    ghostty_terminal_set(engine->terminal,
                         GHOSTTY_TERMINAL_OPT_COLOR_CURSOR, &cursor);
    termux_ghostty_engine_unlock(engine);
    colors_changed(engine);
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeSetDefaultCursor(
    JNIEnv *, jclass, jlong handle, jint style, jboolean blink) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    auto cursor_style = static_cast<GhosttyCursorStyle>(style);
    bool should_blink = blink;
    termux_ghostty_engine_lock(engine);
    ghostty_terminal_set(engine->terminal,
                         GHOSTTY_TERMINAL_OPT_DEFAULT_CURSOR_STYLE,
                         &cursor_style);
    ghostty_terminal_set(engine->terminal,
                         GHOSTTY_TERMINAL_OPT_DEFAULT_CURSOR_BLINK,
                         &should_blink);
    termux_ghostty_engine_unlock(engine);
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeSetGlyphProtocolEnabled(
    JNIEnv *, jclass, jlong handle, jboolean enabled) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    bool value = enabled;
    termux_ghostty_engine_lock(engine);
    ghostty_terminal_set(engine->terminal,
                         GHOSTTY_TERMINAL_OPT_GLYPH_PROTOCOL, &value);
    termux_ghostty_engine_unlock(engine);
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeSetKittyGraphicsOptions(
    JNIEnv *env, jclass, jlong handle, jlong storage_limit,
    jstring temp_directory) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    uint64_t limit = static_cast<uint64_t>(std::max<jlong>(0, storage_limit));
    const char *path = temp_directory ?
        env->GetStringUTFChars(temp_directory, nullptr) : nullptr;
    GhosttyString directory{
        reinterpret_cast<const uint8_t *>(path),
        path ? strlen(path) : 0,
    };
    termux_ghostty_engine_lock(engine);
    ghostty_terminal_set(engine->terminal,
                         GHOSTTY_TERMINAL_OPT_KITTY_IMAGE_STORAGE_LIMIT,
                         &limit);
    ghostty_terminal_set(engine->terminal,
                         GHOSTTY_TERMINAL_OPT_KITTY_IMAGE_MEDIUM_TEMP_FILE,
                         path ? &directory : nullptr);
    termux_ghostty_engine_unlock(engine);
    if (path) env->ReleaseStringUTFChars(temp_directory, path);
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativePaste(
    JNIEnv *env, jclass, jlong handle, jobjectArray mime_types, jobject read_text) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    static constexpr uint8_t plain_text[] = "text/plain";
    const GhosttyString plain_mime{plain_text, sizeof(plain_text) - 1};
    std::vector<std::string> mime_names;
    std::vector<GhosttyString> mimes;
    try {
        const jsize count = mime_types ? env->GetArrayLength(mime_types) : 0;
        mime_names.reserve(count);
        mimes.reserve(count);
        for (jsize i = 0; i < count; ++i) {
            auto mime = static_cast<jstring>(env->GetObjectArrayElement(mime_types, i));
            if (!mime) return;
            const char *name = env->GetStringUTFChars(mime, nullptr);
            if (!name) return;
            try {
                mime_names.emplace_back(name);
            } catch (const std::bad_alloc &) {
                env->ReleaseStringUTFChars(mime, name);
                throw;
            }
            env->ReleaseStringUTFChars(mime, name);
            env->DeleteLocalRef(mime);
        }
        for (const auto &name : mime_names) {
            mimes.push_back({reinterpret_cast<const uint8_t *>(name.data()), name.size()});
        }
    } catch (const std::bad_alloc &) {
        throw_illegal_state(env, "Out of memory encoding terminal paste");
        return;
    }

    jclass supplier_class = env->FindClass("java/util/function/Supplier");
    if (!supplier_class) return;
    jmethodID get = env->GetMethodID(supplier_class, "get", "()Ljava/lang/Object;");
    env->DeleteLocalRef(supplier_class);
    if (!get) return;
    struct TextReader {
        JNIEnv *env;
        jobject supplier;
        jmethodID get;
    } reader{env, read_text, get};

    GhosttyPaste paste{};
    paste.size = sizeof(paste);
    paste.location = GHOSTTY_CLIPBOARD_LOCATION_STANDARD;
    paste.source = mime_types ? GHOSTTY_PASTE_SOURCE_CLIPBOARD : GHOSTTY_PASTE_SOURCE_TEXT;
    paste.mimes = mime_types ? mimes.data() : &plain_mime;
    paste.mimes_len = mime_types ? mimes.size() : 1;
    paste.reader = {
        [](void *userdata, GhosttyString, GhosttyWriter writer) -> bool {
            const auto &reader = *static_cast<const TextReader *>(userdata);
            JNIEnv *env = reader.env;
            auto bytes = static_cast<jbyteArray>(env->CallObjectMethod(reader.supplier, reader.get));
            if (!bytes) return !env->ExceptionCheck();
            const jsize length = env->GetArrayLength(bytes);
            jbyte chunk[4096];
            bool ok = true;
            for (jsize offset = 0; offset < length;) {
                const jsize count = std::min<jsize>(sizeof(chunk), length - offset);
                env->GetByteArrayRegion(bytes, offset, count, chunk);
                if (env->ExceptionCheck() || !writer.write(
                        writer.userdata, reinterpret_cast<const uint8_t *>(chunk), count)) {
                    ok = false;
                    break;
                }
                offset += count;
            }
            env->DeleteLocalRef(bytes);
            return ok;
        },
        &reader,
    };
    // Preserve Termux's existing paste behavior. Ghostty still strips unsafe
    // control bytes and applies the current bracketed-paste mode.
    paste.allow_unsafe = true;

    std::vector<uint8_t> pty_writes;
    bool written = false;
    termux_ghostty_engine_lock(engine);
    engine->callback_allocation_failed = false;
    engine->pending_pty_writes_overflow = false;
    engine->pending_pty_writes = &pty_writes;
    GhosttyResult result = ghostty_terminal_paste(engine->terminal, &paste,
                                                  &written);
    engine->pending_pty_writes = nullptr;
    bool allocation_failed = engine->callback_allocation_failed;
    bool pty_writes_overflow = engine->pending_pty_writes_overflow;
    termux_ghostty_engine_unlock(engine);

    if (env->ExceptionCheck()) return;
    if (allocation_failed) {
        throw_illegal_state(env, "Out of memory handling terminal paste");
    } else if (result != GHOSTTY_SUCCESS) {
        throw_illegal_state(env, "Could not paste terminal data");
    } else if (!pty_writes_overflow && written && !pty_writes.empty()) {
        termux_ghostty_engine_write(engine, pty_writes.data(),
                                    pty_writes.size());
    }
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeTickKittyGraphicsAnimations(
    JNIEnv *, jclass, jlong handle, jlong now_millis) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    uint64_t next_millis = 0;
    const uint64_t now = static_cast<uint64_t>(std::max<jlong>(0, now_millis));
    ScopedEngineLock lock(engine);
    GhosttyKittyGraphics graphics = nullptr;
    if (ghostty_terminal_get(engine->terminal,
                             GHOSTTY_TERMINAL_DATA_KITTY_GRAPHICS,
                             &graphics) != GHOSTTY_SUCCESS || !graphics)
        return -1;
    // Upstream returns an absolute deadline; the view schedules a delay.
    GhosttyResult result = ghostty_kitty_graphics_animation_tick(
        graphics, now, &next_millis);
    return result == GHOSTTY_SUCCESS ? static_cast<jlong>(next_millis - now) : -1;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeSendKey(
    JNIEnv *env, jclass, jlong handle, jint key, jint action, jint modifiers,
    jint consumed_modifiers, jbyteArray text, jint unshifted_codepoint,
    jboolean composing) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    std::vector<uint8_t> utf8;
    try {
        if (!byte_array_to_vector(env, text, utf8)) return false;
    } catch (const std::bad_alloc &) {
        throw_illegal_state(env, "Out of memory encoding terminal key");
        return false;
    }
    uint8_t output[128];
    size_t written = 0;
    termux_ghostty_engine_lock(engine);
    ghostty_key_encoder_set_from_terminal(engine->key_encoder,
                                             engine->terminal);
    ghostty_key_event_set_key(engine->key_event, map_android_key(key));
    ghostty_key_event_set_action(
        engine->key_event, static_cast<GhosttyKeyAction>(action));
    ghostty_key_event_set_mods(engine->key_event,
                               static_cast<GhosttyMods>(modifiers));
    ghostty_key_event_set_consumed_mods(
        engine->key_event, static_cast<GhosttyMods>(consumed_modifiers));
    ghostty_key_event_set_composing(engine->key_event, composing);
    ghostty_key_event_set_utf8(engine->key_event,
                               {utf8.data(), utf8.size()});
    ghostty_key_event_set_unshifted_codepoint(
        engine->key_event, static_cast<uint32_t>(unshifted_codepoint));
    GhosttyResult result = ghostty_key_encoder_encode(
        engine->key_encoder, engine->key_event, output, sizeof(output),
        &written);
    termux_ghostty_engine_unlock(engine);
    if (result == GHOSTTY_SUCCESS && written == 0 && !composing &&
        action != GHOSTTY_KEY_ACTION_RELEASE) {
        const char *fallback = nullptr;
        if (key == AKEYCODE_SYSRQ) fallback = "\x1b[32~";
        if (key == AKEYCODE_BREAK) fallback = "\x1b[34~";
        if (fallback) {
            written = strlen(fallback);
            memcpy(output, fallback, written);
        }
    }
    if (result == GHOSTTY_SUCCESS && written > 0) {
        termux_ghostty_engine_write(
            engine, reinterpret_cast<const uint8_t *>(output), written);
        return true;
    }
    return false;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeSendMouse(
    JNIEnv *, jclass, jlong handle, jint action, jint button, jint modifiers,
    jfloat x, jfloat y, jint screen_width, jint screen_height, jint cell_width,
    jint cell_height) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    uint8_t output[128];
    size_t written = 0;
    GhosttyMouseEncoderSize size{};
    size.size = sizeof(size);
    size.screen_width = static_cast<uint32_t>(screen_width);
    size.screen_height = static_cast<uint32_t>(screen_height);
    size.cell_width = static_cast<uint32_t>(cell_width);
    size.cell_height = static_cast<uint32_t>(cell_height);

    termux_ghostty_engine_lock(engine);
    ghostty_mouse_encoder_set_from_terminal(engine->mouse_encoder,
                                               engine->terminal);
    ghostty_mouse_encoder_set(engine->mouse_encoder,
                                 GHOSTTY_MOUSE_ENCODER_OPT_SIZE, &size);
    ghostty_mouse_event_set_action(
        engine->mouse_event, static_cast<GhosttyMouseAction>(action));
    if (button == 0) {
        ghostty_mouse_event_clear_button(engine->mouse_event);
    } else {
        ghostty_mouse_event_set_button(
            engine->mouse_event, static_cast<GhosttyMouseButton>(button));
    }
    ghostty_mouse_event_set_mods(engine->mouse_event,
                                 static_cast<GhosttyMods>(modifiers));
    ghostty_mouse_event_set_position(engine->mouse_event, {x, y});
    GhosttyResult result = ghostty_mouse_encoder_encode(
        engine->mouse_encoder, engine->mouse_event, output, sizeof(output),
        &written);
    termux_ghostty_engine_unlock(engine);
    if (result == GHOSTTY_SUCCESS && written > 0) {
        termux_ghostty_engine_write(
            engine, reinterpret_cast<const uint8_t *>(output), written);
        return true;
    }
    return false;
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeSendFocus(
    JNIEnv *, jclass, jlong handle, jboolean focused) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    bool enabled = false;
    uint8_t output[8];
    size_t written = 0;
    termux_ghostty_engine_lock(engine);
    GhosttyTerminalModeConfig mode{GHOSTTY_MODE_FOCUS_EVENT, false};
    if (ghostty_terminal_get(engine->terminal, GHOSTTY_TERMINAL_DATA_MODE,
                            &mode) == GHOSTTY_SUCCESS) {
        enabled = mode.value;
    }
    termux_ghostty_engine_unlock(engine);
    if (enabled &&
        ghostty_focus_encode(
            focused ? GHOSTTY_FOCUS_GAINED : GHOSTTY_FOCUS_LOST, output,
            sizeof(output), &written) == GHOSTTY_SUCCESS) {
        termux_ghostty_engine_write(
            engine, reinterpret_cast<const uint8_t *>(output), written);
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeScrollViewport(
    JNIEnv *, jclass, jlong handle, jint rows) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    GhosttyTerminalScrollViewport scroll{};
    scroll.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_DELTA;
    scroll.value.delta = rows;
    termux_ghostty_engine_lock(engine);
    ghostty_terminal_scroll_viewport(engine->terminal, scroll);
    termux_ghostty_engine_unlock(engine);
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeScrollToPrompt(
    JNIEnv *, jclass, jlong handle, jint count) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    GhosttyTerminalScrollViewport scroll{};
    scroll.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_DELTA_PROMPT;
    scroll.value.delta_prompt = count;
    termux_ghostty_engine_lock(engine);
    ghostty_terminal_scroll_viewport(engine->terminal, scroll);
    termux_ghostty_engine_unlock(engine);
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeScrollToBottom(
    JNIEnv *, jclass, jlong handle) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    GhosttyTerminalScrollViewport scroll{};
    scroll.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_BOTTOM;
    termux_ghostty_engine_lock(engine);
    ghostty_terminal_scroll_viewport(engine->terminal, scroll);
    termux_ghostty_engine_unlock(engine);
}

extern "C" JNIEXPORT jintArray JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeSearch(
    JNIEnv *env, jclass, jlong handle, jbyteArray query, jboolean next) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    if (!engine || !query) {
        throw_illegal_argument(env, "Invalid terminal search");
        return nullptr;
    }

    const jsize query_length = env->GetArrayLength(query);
    std::vector<uint8_t> query_bytes(static_cast<size_t>(query_length));
    env->GetByteArrayRegion(query, 0, query_length,
                            reinterpret_cast<jbyte *>(query_bytes.data()));
    if (env->ExceptionCheck()) return nullptr;

    const GhosttyString needle{query_bytes.data(), query_bytes.size()};
    size_t selected = 0;
    size_t total = 0;
    GhosttySelection match{};

    termux_ghostty_engine_lock(engine);
    GhosttyResult result = GHOSTTY_SUCCESS;
    if (!engine->search) {
        result = ghostty_search_new(nullptr, &engine->search,
                                    engine->terminal);
    }
    if (result == GHOSTTY_SUCCESS) {
        result = ghostty_search_set(
            engine->search, GHOSTTY_SEARCH_OPT_NEEDLE, &needle);
    }
    if (result == GHOSTTY_SUCCESS) result = ghostty_search_run(engine->search);
    if (result == GHOSTTY_SUCCESS) {
        result = next ? ghostty_search_select_next(engine->search)
                      : ghostty_search_select_prev(engine->search);
    }
    if (result == GHOSTTY_SUCCESS) {
        const GhosttySearchData keys[] = {
            GHOSTTY_SEARCH_DATA_SELECTED_INDEX,
            GHOSTTY_SEARCH_DATA_TOTAL_MATCHES,
            GHOSTTY_SEARCH_DATA_SELECTED_MATCH,
        };
        void *values[] = {&selected, &total, &match};
        result = ghostty_search_get_multi(engine->search, 3, keys, values,
                                          nullptr);
    }
    if (result == GHOSTTY_SUCCESS) {
        result = ghostty_terminal_set(engine->terminal,
                                      GHOSTTY_TERMINAL_OPT_SELECTION, &match);
    } else if (result == GHOSTTY_NO_VALUE) {
        ghostty_terminal_set(engine->terminal,
                             GHOSTTY_TERMINAL_OPT_SELECTION, nullptr);
    }
    termux_ghostty_engine_unlock(engine);

    if (result != GHOSTTY_SUCCESS && result != GHOSTTY_NO_VALUE) {
        throw_illegal_state(env, result == GHOSTTY_OUT_OF_MEMORY
            ? "Out of memory searching terminal"
            : "Could not search terminal");
        return nullptr;
    }

    const jint values[] = {
        result == GHOSTTY_SUCCESS ? static_cast<jint>(selected + 1) : 0,
        result == GHOSTTY_SUCCESS ? static_cast<jint>(total) : 0,
    };
    return new_int_array(env, values);
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeClearSearch(
    JNIEnv *, jclass, jlong handle) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    if (!engine) return;
    termux_ghostty_engine_lock(engine);
    if (engine->search) {
        ghostty_search_set(engine->search, GHOSTTY_SEARCH_OPT_NEEDLE, nullptr);
    }
    ghostty_terminal_set(engine->terminal, GHOSTTY_TERMINAL_OPT_SELECTION,
                         nullptr);
    termux_ghostty_engine_unlock(engine);
}

extern "C" JNIEXPORT jintArray JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeSelectWord(
    JNIEnv *env, jclass, jlong handle, jint column, jint viewport_row) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    GhosttyGridRef ref;
    GhosttySelection selection{};
    GhosttySelection ordered{};
    GhosttyPointCoordinate start{};
    GhosttyPointCoordinate end{};
    GhosttyTerminalScrollbar scrollbar{};
    termux_ghostty_engine_lock(engine);
    bool ok = viewport_ref(engine, column, viewport_row, &ref);
    if (ok) {
        GhosttyTerminalSelectWordOptions options{};
        options.size = sizeof(options);
        options.ref = ref;
        GhosttyResult result = ghostty_terminal_select_word(
            engine->terminal, &options, &selection);
        ok = result == GHOSTTY_SUCCESS &&
            ghostty_terminal_selection_ordered(
                engine->terminal, &selection, GHOSTTY_SELECTION_ORDER_FORWARD,
                &ordered) == GHOSTTY_SUCCESS &&
            ghostty_terminal_point_from_grid_ref(
                engine->terminal, &ordered.start, GHOSTTY_POINT_TAG_SCREEN,
                &start) == GHOSTTY_SUCCESS &&
            ghostty_terminal_point_from_grid_ref(
                engine->terminal, &ordered.end, GHOSTTY_POINT_TAG_SCREEN,
                &end) == GHOSTTY_SUCCESS &&
            ghostty_terminal_get(
                engine->terminal, GHOSTTY_TERMINAL_DATA_SCROLLBAR,
                &scrollbar) == GHOSTTY_SUCCESS &&
            ghostty_terminal_set(engine->terminal,
                                 GHOSTTY_TERMINAL_OPT_SELECTION,
                                 &ordered) == GHOSTTY_SUCCESS;
    }
    termux_ghostty_engine_unlock(engine);
    if (!ok) return nullptr;

    const jint values[] = {
        static_cast<jint>(start.x),
        static_cast<jint>(static_cast<int64_t>(start.y) -
                          static_cast<int64_t>(scrollbar.offset)),
        static_cast<jint>(end.x),
        static_cast<jint>(static_cast<int64_t>(end.y) -
                          static_cast<int64_t>(scrollbar.offset)),
    };
    return new_int_array(env, values);
}

extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeGetWordAt(
    JNIEnv *env, jclass, jlong handle, jint column, jint viewport_row) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    GhosttyGridRef ref{};
    GhosttySelection selection{};
    const uint32_t boundary = ' ';
    GhosttyTerminalSelectWordOptions options{};
    options.size = sizeof(options);
    options.boundary_codepoints = &boundary;
    options.boundary_codepoints_len = 1;
    termux_ghostty_engine_lock(engine);
    bool ok = viewport_ref(engine, column, viewport_row, &ref);
    options.ref = ref;
    ok = ok && ghostty_terminal_select_word(
                   engine->terminal, &options, &selection) == GHOSTTY_SUCCESS;
    jbyteArray result =
        ok ? format_selection(env, engine, selection, true, true) : nullptr;
    termux_ghostty_engine_unlock(engine);
    return result;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeSetSelection(
    JNIEnv *, jclass, jlong handle, jint start_column, jint start_row,
    jint end_column, jint end_row) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    GhosttySelection selection{};
    GhosttyTerminalScrollbar scrollbar{};
    termux_ghostty_engine_lock(engine);
    bool ok = ghostty_terminal_get(
                  engine->terminal, GHOSTTY_TERMINAL_DATA_SCROLLBAR,
                  &scrollbar) == GHOSTTY_SUCCESS &&
        relative_viewport_ref(
            engine, start_column, start_row, scrollbar, &selection.start) &&
        relative_viewport_ref(
            engine, end_column, end_row, scrollbar, &selection.end) &&
        ghostty_terminal_set(engine->terminal, GHOSTTY_TERMINAL_OPT_SELECTION,
                             &selection) == GHOSTTY_SUCCESS;
    termux_ghostty_engine_unlock(engine);
    return ok;
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeClearSelection(
    JNIEnv *, jclass, jlong handle) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    termux_ghostty_engine_lock(engine);
    ghostty_terminal_set(engine->terminal, GHOSTTY_TERMINAL_OPT_SELECTION,
                         nullptr);
    termux_ghostty_engine_unlock(engine);
}

extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeGetSelectedText(
    JNIEnv *env, jclass, jlong handle) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    GhosttySelection selection{};
    termux_ghostty_engine_lock(engine);
    GhosttyResult result = ghostty_terminal_get(
        engine->terminal, GHOSTTY_TERMINAL_DATA_SELECTION, &selection);
    jbyteArray text = result == GHOSTTY_SUCCESS
        ? format_selection(env, engine, selection, true, true) : nullptr;
    termux_ghostty_engine_unlock(engine);
    return text;
}

extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeGetHyperlink(
    JNIEnv *env, jclass, jlong handle, jint column, jint viewport_row) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    GhosttyGridRef ref;
    size_t length = 0;
    std::vector<uint8_t> uri;
    termux_ghostty_engine_lock(engine);
    bool ok = viewport_ref(engine, column, viewport_row, &ref);
    if (ok) {
        GhosttyResult result =
            ghostty_grid_ref_hyperlink_uri(&ref, nullptr, 0, &length);
        if (result == GHOSTTY_OUT_OF_SPACE && length > 0) {
            uri.resize(length);
            ok = ghostty_grid_ref_hyperlink_uri(
                &ref, uri.data(), uri.size(), &length) == GHOSTTY_SUCCESS;
        } else {
            ok = false;
        }
    }
    termux_ghostty_engine_unlock(engine);
    return ok ? vector_to_byte_array(env, uri.data(), length) : nullptr;
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeAttachSurface(
    JNIEnv *env, jclass, jlong handle, jobject surface, jint width,
    jint height, jint text_size, jobjectArray font_paths) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    std::vector<std::string> paths;
    if (!string_array(env, font_paths, &paths)) return;
    ANativeWindow *window = ANativeWindow_fromSurface(env, surface);
    if (!window) {
        if (!env->ExceptionCheck())
            throw_illegal_state(env, "Could not acquire Android native window");
        return;
    }
    try {
        std::string error;
        termux_renderer_destroy(engine->renderer);
        engine->renderer = nullptr;
        engine->renderer = termux_renderer_create(
            engine, window, static_cast<uint32_t>(width),
            static_cast<uint32_t>(height), static_cast<uint32_t>(text_size),
            paths, &error);
        ANativeWindow_release(window);
        if (!engine->renderer) throw_illegal_state(env, error.c_str());
    } catch (const std::bad_alloc &) {
        ANativeWindow_release(window);
        throw_illegal_state(env, "Out of memory attaching terminal surface");
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeResizeSurface(
    JNIEnv *env, jclass, jlong handle, jint width, jint height,
    jint text_size, jobjectArray font_paths) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    std::vector<std::string> paths;
    if (!string_array(env, font_paths, &paths)) return;
    try {
        std::string error;
        bool success = engine->renderer &&
            termux_renderer_resize(
                engine->renderer, static_cast<uint32_t>(width),
                static_cast<uint32_t>(height),
                static_cast<uint32_t>(text_size), paths, &error);
        if (!success) throw_illegal_state(env, error.c_str());
    } catch (const std::bad_alloc &) {
        throw_illegal_state(env, "Out of memory resizing terminal surface");
    }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeRender(
    JNIEnv *env, jclass, jlong handle, jboolean cursor_visible) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    if (!engine->renderer) return JNI_TRUE;
    std::string error;
    TermuxRendererDrawResult result = termux_renderer_draw(
        engine->renderer, cursor_visible, &error);
    if (result == TermuxRendererDrawResult::failure) {
        throw_illegal_state(env, error.c_str());
        return JNI_FALSE;
    }
    return result == TermuxRendererDrawResult::success
        ? JNI_TRUE
        : JNI_FALSE;
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeRenderHoldDelay(
    JNIEnv *, jclass, jlong handle) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    ScopedEngineLock lock(engine);
    if (!engine->render_held) return -1;
    auto remaining = std::chrono::milliseconds(1000) -
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - engine->render_hold_started);
    return std::max<int64_t>(1, remaining.count());
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeDetachSurface(
    JNIEnv *, jclass, jlong handle) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    termux_renderer_destroy(engine->renderer);
    engine->renderer = nullptr;
}

extern "C" JNIEXPORT jlongArray JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeGetMemoryUsageForCompression(
    JNIEnv *env, jclass, jlong handle) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    GhosttyTerminalMemoryUsage usage = {};
    usage.size = sizeof(usage);
    {
        ScopedEngineLock lock(engine);
        if (ghostty_terminal_get(
                engine->terminal,
                GHOSTTY_TERMINAL_DATA_MEMORY_USAGE,
                &usage) != GHOSTTY_SUCCESS) {
            return nullptr;
        }
    }
    jlong values[2] = {
        static_cast<jlong>(usage.primary_resident_bytes +
            usage.primary_image_bytes + usage.alternate_resident_bytes +
            usage.alternate_image_bytes),
        static_cast<jlong>(usage.compression_supported ? 1 : 0)
    };
    jlongArray output = env->NewLongArray(2);
    if (output) env->SetLongArrayRegion(output, 0, 2, values);
    return output;
}

extern "C" JNIEXPORT jint JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeCompressScrollbackIncrementally(
    JNIEnv *, jclass, jlong handle) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    GhosttyTerminalCompressionResult compression_result =
        GHOSTTY_TERMINAL_COMPRESSION_RESULT_UNSUPPORTED;
    ScopedEngineLock lock(engine);
    if (ghostty_terminal_compress(
            engine->terminal,
            GHOSTTY_TERMINAL_COMPRESSION_MODE_INCREMENTAL,
            &compression_result) != GHOSTTY_SUCCESS) {
        return GHOSTTY_TERMINAL_COMPRESSION_RESULT_UNSUPPORTED;
    }
    return static_cast<jint>(compression_result);
}

extern "C" JNIEXPORT void JNICALL
Java_com_termux_terminal_GhosttyTerminal_nativeSetXtChecksumReportEnabled(
    JNIEnv *, jclass, jlong handle, jboolean enabled) {
    auto *engine = termux_ghostty_engine_from_handle(handle);
    bool value = enabled;
    ScopedEngineLock lock(engine);
    ghostty_terminal_set(engine->terminal,
                         GHOSTTY_TERMINAL_OPT_XT_CHECKSUM_REPORT, &value);
}
