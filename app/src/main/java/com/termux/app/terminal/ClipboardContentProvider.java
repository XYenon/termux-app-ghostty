package com.termux.app.terminal;

import android.content.ContentResolver;
import android.content.Context;
import android.net.Uri;
import android.os.ParcelFileDescriptor;

import androidx.annotation.NonNull;
import androidx.core.content.FileProvider;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.LinkOption;

/** Makes OSC clipboard representations available to Android as read-only content URIs. */
public final class ClipboardContentProvider extends FileProvider {
    private static final String DIRECTORY = "osc-clipboard";

    private static String authority(Context context) {
        return context.getPackageName() + ".clipboard";
    }

    static boolean isClipboardContent(Context context, Uri uri) {
        return ContentResolver.SCHEME_CONTENT.equals(uri.getScheme()) &&
            authority(context).equals(uri.getAuthority());
    }

    static File newClipDirectory(Context context) throws IOException {
        File root = new File(context.getCacheDir(), DIRECTORY);
        Files.createDirectories(root.toPath());
        return Files.createTempDirectory(root.toPath(), "clip-").toFile();
    }

    static Uri store(Context context, File directory, String mime, byte[] data) throws IOException {
        File file = File.createTempFile("item-", ".bin", directory);
        Files.write(file.toPath(), data);
        return getUriForFile(context, authority(context), file).buildUpon()
            .appendQueryParameter("mime", mime).build();
    }

    static void discard(File directory) {
        if (directory == null || !Files.isDirectory(directory.toPath(), LinkOption.NOFOLLOW_LINKS)) return;
        File[] files = directory.listFiles();
        if (files != null) for (File file : files) file.delete();
        directory.delete();
    }

    static void discardPreviousClips(Context context, File current) {
        File[] directories = new File(context.getCacheDir(), DIRECTORY).listFiles();
        if (directories == null) return;
        for (File directory : directories) {
            if (!directory.equals(current)) discard(directory);
        }
    }

    @Override
    public String getType(@NonNull Uri uri) {
        String fallback = super.getType(uri);
        String mime = uri.getQueryParameter("mime");
        return mime == null ? fallback : mime;
    }

    @Override
    public ParcelFileDescriptor openFile(@NonNull Uri uri, @NonNull String mode)
        throws FileNotFoundException {
        if (!"r".equals(mode)) throw new FileNotFoundException("Clipboard data is read only");
        return super.openFile(uri, mode);
    }
}
