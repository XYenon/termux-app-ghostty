# Termux application

> [!IMPORTANT]
> **This is a fork of [termux/termux-app](https://github.com/termux/termux-app)**, based on the upstream
> [`v0.119.0-beta.3`](https://github.com/termux/termux-app/releases/tag/v0.119.0-beta.3) tag and maintained on the
> `ghostty` branch. It replaces Termux's Java terminal emulator with [Ghostty](https://ghostty.org)'s
> `libghostty-vt` and a native Vulkan renderer, and it requires **Android 10+ (API 29) with Vulkan 1.1**.
> It is not an official Termux release, and as with any Termux build, APKs from different sources are signed with
> different keys and must not be mixed on the same device — back up your data before switching. The installation,
> community and wiki links further down still refer to upstream Termux.
>
> See [Differences from upstream](#differences-from-upstream) for the complete list.

## Differences from upstream

### Terminal core

- **Ghostty replaces the Java terminal emulator.** `TerminalSession` drives the new `GhosttyTerminal` class, which
  talks to `libghostty-vt` through the JNI bridge in `terminal-emulator/src/main/jni/ghostty_engine.cpp`. Upstream's
  `TerminalEmulator` implementation is still in the tree but is no longer used at runtime.
- **Vulkan rendering.** `TerminalRenderer` was removed and `ghostty_renderer.cpp` draws the screen with Vulkan, so
  `android.hardware.vulkan.version` `0x401000` (Vulkan 1.1) and `vulkan.level` `1` are now required features in the
  manifest; on a device without Vulkan 1.1 the terminal stays blank and the failure is only written to logcat.
- **`xterm-ghostty` terminfo.** The terminfo database is generated from the pinned Ghostty source at build time,
  shipped as an APK asset and installed to `$PREFIX/share/terminfo/x/xterm-ghostty` during bootstrap; `TERM` is set
  to `xterm-ghostty` once it is installed, and falls back to `xterm-256color` otherwise.

### Terminal features

- **Find in terminal** from the terminal context menu, with next/previous navigation and a match counter.
- **Prompt navigation** from `Previous prompt` / `Next prompt` in the terminal context menu, or
  `Ctrl+Alt+PageUp` / `Ctrl+Alt+PageDown`, for shells that emit OSC 133 prompt markers.
  The pinned upstream integrations are installed under `$PREFIX/share/ghostty/shell-integration`.
  Bash and Zsh source them directly from `$PREFIX/etc/bash.bashrc` and `$PREFIX/etc/zshrc`;
  Fish uses `$PREFIX/etc/fish/conf.d`, and Nushell uses its system vendor autoload directory and native
  OSC 133 support. Elvish's module is installed under `$PREFIX/share/elvish/lib`; run
  `use ghostty-integration` in Elvish to activate it, as required by upstream. HOME configuration files
  are never edited. Restart the app and open a new session after upgrading or installing a new shell.
  Existing history without prompt markers cannot be navigated retroactively. Shell options that disable
  system rc files, or user themes that replace integration hooks, can disable prompt reporting.
- **OSC 52** reads, writes, and clears plain text on the Android clipboard.
- **Kitty clipboard (OSC 5522)** lists, reads, and writes MIME types on the Android clipboard and supports
  paste events in mode 5522. Plain text and HTML use Android clipboard items directly. Other data, such as
  images, can be read from and written as Android content URIs. Clipboard transactions have a 64 MiB limit.
- **OSC 7, OSC 9, OSC 777 and OSC 9;4** report the working directory, post Android notifications, and show progress.
- **OSC 22** sets and resets the pointer shape and supports Kitty's queries and push and pop operations.
  The main and alternate screens keep separate shape stacks.
- **OSC 7501 program status**: per-session task state, progress, and requests for approval, answers, or login,
  shown in the session sidebar with a tap to view all task details.
- **Kitty graphics** (inline images, including animations) with a 64 MiB storage limit, and the **Ghostty Glyph
  Protocol** for app-supplied vector glyphs.
- **Synchronized output** (DEC mode 2026) holds the last complete frame until the program finishes drawing, with a
  one-second timeout if it never releases the hold.
- **Scrollback compression** on 64-bit devices responds to Android memory pressure in the background, preserving
  history and restoring it transparently when you scroll back.
- **Optional screen checksums** (DECRQCRA / XTCHECKSUM) for terminal diagnostics, enabled with
  `vt-xt-checksum-report = true` in `termux.properties` (default `false`).
- **Mouse input**: precise touch mouse aiming with a target overlay and drag support, plus mouse-shape driven context
  menu actions (`Open link`, `Copy link`).
- **Extra keys**: `F13`–`F25`, `HELP` and `CONTEXT_MENU` (with `MENU`/`APP` aliases).
- **Configurable IME input** through the new `enable-ime-input` `termux.properties` property (default `true`).
- **Ordered font fallback**: additional fonts placed in `~/.termux/fonts` are applied in filename order, and HarfBuzz
  renders color fonts (COLR/CPAL), such as emoji.
- Fixes for text selection handles, the floating selection toolbar, block cursor text and stale cursor pixels.

### Usage notes

- **`$TERM` needs no setup.** The app installs the matching terminfo into `$PREFIX/share/terminfo/x/xterm-ghostty`
  whenever it starts, so programs that look the terminal up by name work out of the box.
- **Keys, IME and fonts are configured as before**, from `~/.termux/termux.properties` and `~/.termux`: use `F13`–`F25`,
  `HELP` or `CONTEXT_MENU` (also accepted as `MENU`, `APP` or `CONTEXTMENU`) in `extra-keys`, set
  `enable-ime-input = false` to go back to character-based input, and drop extra fonts (`.ttf`, `.otf` or `.ttc`) into
  `~/.termux/fonts` to have them appended in filename order after `~/.termux/font.ttf`.
- **Clipboard access** uses Android's system clipboard. Reading content requires approval, with a session grant
  available for OSC 5522 requests that provide a name and password. A mode 5522 paste event grants one read.
  Writes do not prompt.
- **Mouse aiming**: in a program that enables mouse reporting (tmux, vim, htop, …) a long press starts aiming instead
  of text selection. A crosshair with a magnifier appears; drag to fine-tune, release to fix the target, then choose
  `Click`, `More…` (the terminal menu) or `Cancel`. Dragging right after the long press sends a mouse drag instead.
  Programs without mouse reporting keep the normal long-press text selection.
- With mouse reporting active, **Shift + left click** selects text locally. **Shift + wheel** scrolls the
  terminal history. A program can request Shift mouse events with `CSI > 1 s` and restore local handling
  with `CSI > 0 s`. A drag keeps the destination chosen when the button was pressed.
- **Progress and notifications**: OSC 9;4 progress reports show a bar above the terminal, and OSC 9 / OSC 777
  notifications are posted as Android notifications (Android 13+ asks for the notification permission).
- **Program status**: OSC 7501 reports appear below each session title in the sidebar. Tap the status to see
  all tasks, including their messages and IDs. Completed and failed tasks stay until you choose `Dismiss finished`;
  a new OSC 133 prompt or process exit clears active tasks. Tasks without an `app` inherit it from their nearest
  retained ancestor. These reports do not post Android notifications.
- **Screen checksum reports**: set `vt-xt-checksum-report = true` in `~/.termux/termux.properties` when needed for
  terminal diagnostics. The default is `false`, since a program can query individual cells to recover previous
  screen output. Run `termux-reload-settings` to apply changes to running sessions. XTCHECKSUM selects the
  calculation until the terminal is reset.
- **Packages and plugins keep working**: the package name, `sharedUserId` and the `apt-android-7` bootstrap are
  unchanged, so `pkg`/`apt`, `RUN_COMMAND` intents and the upstream plugin apps (Termux:API, Termux:Boot, …) keep
  working when they are signed with the same key as this app.

### Platform, build and development

- `minSdkVersion` 21 → 29, so Android 10+ is required and only the `apt-android-7` bootstrap variant is built;
  `TERMUX_PACKAGE_VARIANT=apt-android-5` (Android 5/6) is rejected when Gradle configures the project, and the
  app no longer carries the runtime bootstrap min/max Android version check. `targetSdkVersion` remains 28 to allow
  executing bootstrap and shell binaries in writable app data.
- The `TERMUX_ABIS` environment variable (default: `defaultAndroidAbis` in `gradle.properties`) selects the ABIs
  for every native module, the downloaded bootstraps and the APKs, e.g.
  `TERMUX_ABIS=arm64-v8a ./gradlew :app:assembleDebug` builds only `arm64-v8a`. All native modules use the
  `ndkVersion` from `gradle.properties`.
- App version `0.200.0-beta.1` (versionCode `2050`) instead of `0.119.0-beta.3` (`1022`), plus the
  `POST_NOTIFICATIONS` permission.
- The `Build` workflow on the `ghostty` branch produces one APK per ABI and a universal APK containing all four
  ABIs. Debug and release APKs and SHA-256 manifests are available in workflow artifacts or release assets. These are test
  builds: the debug APKs use the shared test key that upstream also publishes; JitPack library builds use Zig 0.17 and
  NDK 29.
- [`docs/ghostty-upstream.md`](docs/ghostty-upstream.md) records every Ghostty sync and what was intentionally not
  adapted.

***

[![Build status](https://github.com/termux/termux-app/workflows/Build/badge.svg)](https://github.com/termux/termux-app/actions)
[![Testing status](https://github.com/termux/termux-app/workflows/Unit%20tests/badge.svg)](https://github.com/termux/termux-app/actions)
[![Join the chat at https://gitter.im/termux/termux](https://badges.gitter.im/termux/termux.svg)](https://gitter.im/termux/termux)
[![Join the Termux discord server](https://img.shields.io/discord/641256914684084234.svg?label=&logo=discord&logoColor=ffffff&color=5865F2)](https://discord.gg/HXpF69X)
[![Termux library releases at Jitpack](https://jitpack.io/v/termux/termux-app.svg)](https://jitpack.io/#termux/termux-app)


[Termux](https://termux.com) is an Android terminal application and Linux environment.

Note that this repository is for the app itself (the user interface and the terminal emulation). For the packages installable inside the app, see [termux/termux-packages](https://github.com/termux/termux-packages).

Quick how-to about Termux package management is available at [Package Management](https://github.com/termux/termux-packages/wiki/Package-Management). It also has info on how to fix **`repository is under maintenance or down`** errors when running `apt` or `pkg` commands.

**We are looking for Termux Android application maintainers.**

***

**NOTICE: Termux may be unstable on Android 12+.** Android OS will kill any (phantom) processes greater than 32 (limit is for all apps combined) and also kill any processes using excessive CPU. You may get `[Process completed (signal 9) - press Enter]` message in the terminal without actually exiting the shell process yourself. Check the related issue [#2366](https://github.com/termux/termux-app/issues/2366), [issue tracker](https://issuetracker.google.com/u/1/issues/205156966), [phantom cached and empty processes docs](https://github.com/agnostic-apollo/Android-Docs/blob/master/en/docs/apps/processes/phantom-cached-and-empty-processes.md) and [this TLDR comment](https://github.com/termux/termux-app/issues/2366#issuecomment-1237468220) on how to disable trimming of phantom and excessive cpu usage processes. A proper docs page will be added later. An option to disable the killing should be available in Android 12L or 13, so upgrade at your own risk if you are on Android 11, specially if you are not rooted.

***

## Contents
- [Termux App and Plugins](#termux-app-and-plugins)
- [Installation](#installation)
- [Uninstallation](#uninstallation)
- [Important Links](#important-links)
- [Debugging](#debugging)
- [For Maintainers and Contributors](#for-maintainers-and-contributors)
- [Forking](#forking)
##



## Termux App and Plugins

The core [Termux](https://github.com/termux/termux-app) app comes with the following optional plugin apps.

- [Termux:API](https://github.com/termux/termux-api)
- [Termux:Boot](https://github.com/termux/termux-boot)
- [Termux:Float](https://github.com/termux/termux-float)
- [Termux:Styling](https://github.com/termux/termux-styling)
- [Termux:Tasker](https://github.com/termux/termux-tasker)
- [Termux:Widget](https://github.com/termux/termux-widget)
##



## Installation

Latest version is `v0.118.1`.

**NOTICE: It is highly recommended that you update to `v0.118.0` or higher ASAP for various bug fixes, including a critical world-readable vulnerability reported [here](https://termux.github.io/general/2022/02/15/termux-apps-vulnerability-disclosures.html). See [below](#google-play-store-experimental-branch) for information regarding Termux on Google Play.**

Termux can be obtained through various sources listed below for **only** Android `>= 7` with full support for apps and packages. This fork requires Android `>= 10` (API 29).

Upstream dropped support for both app and packages for Android `5` and `6` on [2020-01-01](https://www.reddit.com/r/termux/comments/dnzdbs/end_of_android56_support_on_20200101/) at `v0.83`, and later re-added just the app via `apt-android-5` [GitHub](#github) builds *without any support for package updates* on [2022-05-24](https://github.com/termux/termux-app/pull/2740). This fork does not build `apt-android-5` variants.

The APK files of different sources are signed with different signature keys. The `Termux` app and all its plugins use the same [`sharedUserId`](https://developer.android.com/guide/topics/manifest/manifest-element) `com.termux` and so all their APKs installed on a device must have been signed with the same signature key to work together and so they must all be installed from the same source. Do not attempt to mix them together, i.e do not try to install an app or plugin from `F-Droid` and another one from a different source like `GitHub`. Android Package Manager will also normally not allow installation of APKs with different signatures and you will get errors on installation like `App not installed`, `Failed to install due to an unknown error`, `INSTALL_FAILED_UPDATE_INCOMPATIBLE`, `INSTALL_FAILED_SHARED_USER_INCOMPATIBLE`, `signatures do not match previously installed version`, etc. This restriction can be bypassed with root or with custom roms.

If you wish to install from a different source, then you must **uninstall any and all existing Termux or its plugin app APKs** from your device first, then install all new APKs from the same new source. Check [Uninstallation](#uninstallation) section for details. You may also want to consider [Backing up Termux](https://wiki.termux.com/wiki/Backing_up_Termux) before the uninstallation so that you can restore it after re-installing from Termux different source.

In the following paragraphs, *"bootstrap"* refers to the minimal packages that are shipped with the `termux-app` itself to start a working shell environment. Its zips are built and released [here](https://github.com/termux/termux-packages/releases).

### F-Droid

Termux application can be obtained from `F-Droid` from [here](https://f-droid.org/en/packages/com.termux/).

You **do not** need to download the `F-Droid` app (via the `Download F-Droid` link) to install Termux. You can download the Termux APK directly from the site by clicking the `Download APK` link at the bottom of each version section.

It usually takes a few days (or even a week or more) for updates to be available on `F-Droid` once an update has been released on `GitHub`. The `F-Droid` releases are built and published by `F-Droid` once they [detect](https://gitlab.com/fdroid/fdroiddata/-/blob/master/metadata/com.termux.yml) a new `GitHub` release. The Termux maintainers **do not** have any control over the building and publishing of the Termux apps on `F-Droid`. Moreover, the Termux maintainers also do not have access to the APK signing keys of `F-Droid` releases, so we cannot release an APK ourselves on `GitHub` that would be compatible with `F-Droid` releases.

The `F-Droid` app often may not notify you of updates and you will manually have to do a pull down swipe action in the `Updates` tab of the app for it to check updates. Make sure battery optimizations are disabled for the app, check https://dontkillmyapp.com/ for details on how to do that.

Only a universal APK is released, which will work on all supported architectures. The APK and bootstrap installation size will be `~180MB`. `F-Droid` does [not support](https://github.com/termux/termux-app/pull/1904) architecture specific APKs.

### GitHub

Termux application can be obtained on `GitHub` either from [`GitHub Releases`](https://github.com/termux/termux-app/releases) for version `>= 0.118.0` or from [`GitHub Build Action`](https://github.com/termux/termux-app/actions/workflows/debug_build.yml?query=branch%3Amaster+event%3Apush) workflows. **For android `>= 7`, only install `apt-android-7` variants. For android `5` and `6`, only install `apt-android-5` variants.** This fork only publishes `apt-android-7` variants.

The APKs for `GitHub Releases` will be listed under `Assets` drop-down of a release. These are automatically attached when a new version is released.

The APKs for `GitHub Build` action workflows will be listed under `Artifacts` section of a workflow run. These are created for each commit/push done to the repository and can be used by users who don't want to wait for releases and want to try out the latest features immediately or want to test their pull requests. Note that for action workflows, you need to be [**logged into a `GitHub` account**](https://github.com/login) for the `Artifacts` links to be enabled/clickable. If you are using the [`GitHub` app](https://github.com/mobile), then make sure to open workflow link in a browser like Chrome or Firefox that has your GitHub account logged in since the in-app browser may not be logged in.

The APKs for both of these are [`debuggable`](https://developer.android.com/studio/debug) and are compatible with each other but they are not compatible with other sources.

Both universal and architecture specific APKs are released. The APK and bootstrap installation size will be `~180MB` if using universal and `~120MB` if using architecture specific. Check [here](https://github.com/termux/termux-app/issues/2153) for details.

**Security warning**: APK files on GitHub are signed with a test key that has been [shared with community](https://github.com/termux/termux-app/blob/master/app/testkey_untrusted.jks). This IS NOT an official developer key and everyone can use it to generate releases for own testing. Be very careful when using Termux GitHub builds obtained elsewhere except https://github.com/termux/termux-app. Everyone is able to use it to forge a malicious Termux update installable over the GitHub build. Think twice about installing Termux builds distributed via Telegram or other social media. If your device get caught by malware, we will not be able to help you.

The [test key](https://github.com/termux/termux-app/blob/master/app/testkey_untrusted.jks) shall not be used to impersonate @termux and can't be used for this anyway. This key is not trusted by us and it is quite easy to detect its use in user generated content.

<details>
<summary>Keystore information</summary>

```
Alias name: alias
Creation date: Oct 4, 2019
Entry type: PrivateKeyEntry
Certificate chain length: 1
Certificate[1]:
Owner: CN=APK Signer, OU=Earth, O=Earth
Issuer: CN=APK Signer, OU=Earth, O=Earth
Serial number: 29be297b
Valid from: Wed Sep 04 02:03:24 EEST 2019 until: Tue Oct 26 02:03:24 EEST 2049
Certificate fingerprints:
         SHA1: 51:79:55:EA:BF:69:FC:05:7C:41:C7:D3:79:DB:BC:EF:20:AD:85:F2
         SHA256: B6:DA:01:48:0E:EF:D5:FB:F2:CD:37:71:B8:D1:02:1E:C7:91:30:4B:DD:6C:4B:F4:1D:3F:AA:BA:D4:8E:E5:E1
Signature algorithm name: SHA1withRSA (disabled)
Subject Public Key Algorithm: 2048-bit RSA key
Version: 3
```

</details>

### Google Play Store **(Experimental branch)**

There is currently a build of Termux available on Google Play for Android 11+ devices, with extensive adjustments in order to pass policy requirements there. This is under development and has missing functionality and bugs (see [here](https://github.com/termux-play-store/) for status updates) compared to the stable F-Droid build, which is why most users who can should still use F-Droid or GitHub build as mentioned above.

Currently, Google Play will try to update installations away from F-Droid ones. Updating will still fail as [sharedUserId](https://developer.android.com/guide/topics/manifest/manifest-element#uid) has been removed. A planned 0.118.1 F-Droid release will fix this by setting a higher version code than used for the PlayStore app. Meanwhile, to prevent Google Play from attempting to download and then fail to install the Google Play releases over existing installations, you can open the Termux apps pages on Google Play and then click on the 3 dots options button in the top right and then disable the Enable auto update toggle. However, the Termux apps updates will still show in the PlayStore app updates list.

If you want to help out with testing the Google Play build (or cannot install Termux from other sources), be aware that it's built from a separate repository (https://github.com/termux-play-store/) - be sure to report issues [there](https://github.com/termux-play-store/termux-issues/issues/new/choose), as any issues encountered might very well be specific to that repository.

## Uninstallation

Uninstallation may be required if a user doesn't want Termux installed in their device anymore or is switching to a different [install source](#installation). You may also want to consider [Backing up Termux](https://wiki.termux.com/wiki/Backing_up_Termux) before the uninstallation.

To uninstall Termux completely, you must uninstall **any and all existing Termux or its plugin app APKs** listed in [Termux App and Plugins](#termux-app-and-plugins).

Go to `Android Settings` -> `Applications` and then look for those apps. You can also use the search feature if it’s available on your device and search `termux` in the applications list.

Even if you think you have not installed any of the plugins, it's strongly suggested to go through the application list in Android settings and double-check.
##



## Important Links

### Community
All community links are available [here](https://wiki.termux.com/wiki/Community).

The main ones are the following.

- [Termux Reddit community](https://reddit.com/r/termux)
- [Termux User Matrix Channel](https://matrix.to/#/#termux_termux:gitter.im) ([Gitter](https://gitter.im/termux/termux))
- [Termux Dev Matrix Channel](https://matrix.to/#/#termux_dev:gitter.im) ([Gitter](https://gitter.im/termux/dev))
- [Termux X (Twitter)](https://twitter.com/termuxdevs)
- [Termux Support Email](mailto:support@termux.dev)

### Wikis

- [Termux Wiki](https://wiki.termux.com/wiki/)
- [Termux App Wiki](https://github.com/termux/termux-app/wiki)
- [Termux Packages Wiki](https://github.com/termux/termux-packages/wiki)

### Miscellaneous
- [FAQ](https://wiki.termux.com/wiki/FAQ)
- [Termux File System Layout](https://github.com/termux/termux-packages/wiki/Termux-file-system-layout)
- [Differences From Linux](https://wiki.termux.com/wiki/Differences_from_Linux)
- [Package Management](https://wiki.termux.com/wiki/Package_Management)
- [Remote Access](https://wiki.termux.com/wiki/Remote_Access)
- [Backing up Termux](https://wiki.termux.com/wiki/Backing_up_Termux)
- [Terminal Settings](https://wiki.termux.com/wiki/Terminal_Settings)
- [Touch Keyboard](https://wiki.termux.com/wiki/Touch_Keyboard)
- [Android Storage and Sharing Data with Other Apps](https://wiki.termux.com/wiki/Internal_and_external_storage)
- [Android APIs](https://wiki.termux.com/wiki/Termux:API)
- [Moved Termux Packages Hosting From Bintray to IPFS](https://github.com/termux/termux-packages/issues/6348)
- [Running Commands in Termux From Other Apps via `RUN_COMMAND` intent](https://github.com/termux/termux-app/wiki/RUN_COMMAND-Intent)
- [Termux and Android 10](https://github.com/termux/termux-packages/wiki/Termux-and-Android-10)


### Terminal

<details>
<summary></summary>

### Terminal resources

- [XTerm control sequences](https://invisible-island.net/xterm/ctlseqs/ctlseqs.html)
- [vt100.net](https://vt100.net/)
- [Terminal codes (ANSI and terminfo equivalents)](https://wiki.bash-hackers.org/scripting/terminalcodes)

### Terminal emulators

- VTE (libvte): Terminal emulator widget for GTK+, mainly used in gnome-terminal. [Source](https://github.com/GNOME/vte), [Open Issues](https://bugzilla.gnome.org/buglist.cgi?quicksearch=product%3A%22vte%22+), and [All (including closed) issues](https://bugzilla.gnome.org/buglist.cgi?bug_status=RESOLVED&bug_status=VERIFIED&chfield=resolution&chfieldfrom=-2000d&chfieldvalue=FIXED&product=vte&resolution=FIXED).

- iTerm 2: OS X terminal application. [Source](https://github.com/gnachman/iTerm2), [Issues](https://gitlab.com/gnachman/iterm2/issues) and [Documentation](https://iterm2.com/documentation.html) (which includes [iTerm2 proprietary escape codes](https://iterm2.com/documentation-escape-codes.html)).

- Konsole: KDE terminal application. [Source](https://projects.kde.org/projects/kde/applications/konsole/repository), in particular [tests](https://projects.kde.org/projects/kde/applications/konsole/repository/revisions/master/show/tests), [Bugs](https://bugs.kde.org/buglist.cgi?bug_severity=critical&bug_severity=grave&bug_severity=major&bug_severity=crash&bug_severity=normal&bug_severity=minor&bug_status=UNCONFIRMED&bug_status=NEW&bug_status=ASSIGNED&bug_status=REOPENED&product=konsole) and [Wishes](https://bugs.kde.org/buglist.cgi?bug_severity=wishlist&bug_status=UNCONFIRMED&bug_status=NEW&bug_status=ASSIGNED&bug_status=REOPENED&product=konsole).

- hterm: JavaScript terminal implementation from Chromium. [Source](https://github.com/chromium/hterm), including [tests](https://github.com/chromium/hterm/blob/master/js/hterm_vt_tests.js), and [Google group](https://groups.google.com/a/chromium.org/forum/#!forum/chromium-hterm).

- xterm: The grandfather of terminal emulators. [Source](https://invisible-island.net/datafiles/release/xterm.tar.gz).

- Connectbot: Android SSH client. [Source](https://github.com/connectbot/connectbot)

- Android Terminal Emulator: Android terminal app which Termux terminal handling is based on. Inactive. [Source](https://github.com/jackpal/Android-Terminal-Emulator).
</details>

##



### Debugging

You can help debug problems of the `Termux` app and its plugins by setting appropriate `logcat` `Log Level` in `Termux` app settings -> `<APP_NAME>` -> `Debugging` -> `Log Level` (Requires `Termux` app version `>= 0.118.0`). The `Log Level` defaults to `Normal` and log level `Verbose` currently logs additional information. Its best to revert log level to `Normal` after you have finished debugging since private data may otherwise be passed to `logcat` during normal operation and moreover, additional logging increases execution time.

The plugin apps **do not execute the commands themselves** but send execution intents to `Termux` app, which has its own log level which can be set in `Termux` app settings -> `Termux` -> `Debugging` -> `Log Level`. So you must set log level for both `Termux` and the respective plugin app settings to get all the info.

Once log levels have been set, you can run the `logcat` command in `Termux` app terminal to view the logs in realtime (`Ctrl+c` to stop) or use `logcat -d > logcat.txt` to take a dump of the log. You can also view the logs from a PC over `ADB`. For more information, check official android `logcat` guide [here](https://developer.android.com/studio/command-line/logcat).

Moreover, users can generate termux files `stat` info and `logcat` dump automatically too with terminal's long hold options menu `More` -> `Report Issue` option and selecting `YES` in the prompt shown to add debug info. This can be helpful for reporting and debugging other issues. If the report generated is too large, then `Save To File` option in context menu (3 dots on top right) of `ReportActivity` can be used and the file viewed/shared instead.

Users must post complete report (optionally without sensitive info) when reporting issues. Issues opened with **(partial) screenshots of error reports** instead of text will likely be automatically closed/deleted.

##### Log Levels

- `Off` - Log nothing.
- `Normal` - Start logging error, warn and info messages and stacktraces.
- `Debug` - Start logging debug messages.
- `Verbose` - Start logging verbose messages.
##



## For Maintainers and Contributors

The [termux-shared](termux-shared) library was added in [`v0.109`](https://github.com/termux/termux-app/releases/tag/v0.109). It defines shared constants and utils of the Termux app and its plugins. It was created to allow for the removal of all hardcoded paths in the Termux app. Some of the termux plugins are using this as well and rest will in future. If you are contributing code that is using a constant or a util that may be shared, then define it in `termux-shared` library if it currently doesn't exist and reference it from there. Update the relevant changelogs as well. Pull requests using hardcoded values **will/should not** be accepted. Termux app and plugin specific classes must be added under `com.termux.shared.termux` package and general classes outside it. The [`termux-shared` `LICENSE`](termux-shared/LICENSE.md) must also be checked and updated if necessary when contributing code. The licenses of any external library or code must be honoured.

The main Termux constants are defined by [`TermuxConstants`](https://github.com/termux/termux-app/blob/master/termux-shared/src/main/java/com/termux/shared/termux/TermuxConstants.java) class. It also contains information on how to fork Termux or build it with your own package name. Changing the package name will require building the bootstrap zip packages and other packages with the new `$PREFIX`, check [Building Packages](https://github.com/termux/termux-packages/wiki/Building-packages) for more info.

Check [Termux Libraries](https://github.com/termux/termux-app/wiki/Termux-Libraries) for how to import termux libraries in plugin apps and [Forking and Local Development](https://github.com/termux/termux-app/wiki/Termux-Libraries#forking-and-local-development) for how to update termux libraries for plugins.

The `versionName` in `build.gradle` files of Termux and its plugin apps must follow the [semantic version `2.0.0` spec](https://semver.org/spec/v2.0.0.html) in the format `major.minor.patch(-prerelease)(+buildmetadata)`. When bumping `versionName` in `build.gradle` files and when creating a tag for new releases on GitHub, make sure to include the patch number as well, like `v0.1.0` instead of just `v0.1`. The `build.gradle` files and `attach_debug_apks_to_release` workflow validates the version as well and the build/attachment will fail if `versionName` does not follow the spec.

### Commit Messages Guidelines

Commit messages **must** use the [Conventional Commits](https://www.conventionalcommits.org) spec so that chagelogs as per the [Keep a Changelog](https://github.com/olivierlacan/keep-a-changelog) spec can automatically be generated by the [`create-conventional-changelog`](https://github.com/termux/create-conventional-changelog) script, check its repo for further details on the spec. **The first letter for `type` and `description` must be capital and description should be in the present tense.** The space after the colon `:` is necessary. For a breaking change, add an exclamation mark `!` before the colon `:`, so that it is highlighted in the chagelog automatically.

```
<type>[optional scope]: <description>

[optional body]

[optional footer(s)]
```

**Only the `types` listed below must be used exactly as they are used in the changelog headings.** For example, `Added: Add foo`, `Added|Fixed: Add foo and fix bar`, `Changed!: Change baz as a breaking change`, etc. You can optionally add a scope as well, like `Fixed(terminal): Fix some bug`. **Do not use anything else as type, like `add` instead of `Added`, etc.**

- **Added** for new features.
- **Changed** for changes in existing functionality.
- **Deprecated** for soon-to-be removed features.
- **Removed** for now removed features.
- **Fixed** for any bug fixes.
- **Security** in case of vulnerabilities.
##



## Forking

- Check [`TermuxConstants`](https://github.com/termux/termux-app/blob/master/termux-shared/src/main/java/com/termux/shared/termux/TermuxConstants.java) javadocs for instructions on what changes to make in the app to change package name.
- You also need to recompile bootstrap zip for the new package name. Check [building bootstrap](https://github.com/termux/termux-packages/wiki/For-maintainers#build-bootstrap-archives), [here](https://github.com/termux/termux-app/issues/1983) and [here](https://github.com/termux/termux-app/issues/2081#issuecomment-865280111).
- Currently, not all plugins use `TermuxConstants` from `termux-shared` library and have hardcoded `com.termux` values and will need to be manually patched.
- If forking termux plugins, check [Forking and Local Development](https://github.com/termux/termux-app/wiki/Termux-Libraries#forking-and-local-development) for info on how to use termux libraries for plugins.
