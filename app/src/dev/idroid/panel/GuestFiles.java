// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.Arrays;
import java.util.Enumeration;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * This project's own files for iOS's side that the package carries as assets and puts into
 * the root at every boot, so that they are always of the package's build: the speaker's
 * driver (guest/audio, scripts/build-audio.sh), which scripts/install-audio.sh puts there
 * from a computer, and the app installer's daemon (guest/installer, scripts/build-installer.sh;
 * scripts/install-installer.sh), with its launchd job.
 */
final class GuestFiles {
    private static final String TAG = "iDroid";

    private GuestFiles() { }

    static void install(Context c, File root) {
        graphicsCapabilities(c, root);
        try {
            // An absent offline model inventory makes this firmware repeatedly retry
            // dictation availability while Safari observes it. Empty means no models.
            GuestPreferenceDefaults.install(root);
        } catch (IOException e) {
            Log.w(TAG, "cannot initialize missing offline dictation inventory", e);
        }
        copy(c, "assets/camera/", new File(root, "private/var/idroid"));
        CameraBridge.prepare(c);
        copy(c, "assets/audio/iDroidAudio.driver/", new File(root, "Library/Audio/Plug-Ins/HAL/iDroidAudio.driver"));
        if (copy(c, "assets/installer/", new File(root, "usr/libexec")) > 0) installerJob(c, root);
    }

    // Kernel.boot calls install after stopping the old guest and before launching
    // any guest process, so MobileGestalt's per-process capability caches are cold.
    private static void graphicsCapabilities(Context c, File root) {
        File fwprep = new File(c.getApplicationInfo().nativeLibraryDir, "libfwprep.so");
        if (!fwprep.exists()) {
            Log.w(TAG, "no fwprep in this build: cannot correct graphics capabilities");
            return;
        }
        Process p = null;
        try {
            p = new ProcessBuilder(fwprep.getPath(), "graphics-caps", "-root", root.getPath())
                    .redirectErrorStream(true)
                    .redirectOutput(new File(root.getParentFile(), "fwprep-graphics-caps.log"))
                    .start();
            if (!p.waitFor(30, java.util.concurrent.TimeUnit.SECONDS)) {
                p.destroyForcibly();
                p.waitFor();
                Log.w(TAG, "graphics capability preparation timed out (files/fwprep-graphics-caps.log)");
            } else if (p.exitValue() != 0) {
                Log.w(TAG, "graphics capability preparation failed (files/fwprep-graphics-caps.log)");
            }
        } catch (IOException e) {
            Log.w(TAG, "cannot correct guest graphics capabilities", e);
        } catch (InterruptedException e) {
            if (p != null) {
                p.destroyForcibly();
                try { p.waitFor(); }
                catch (InterruptedException again) { /* preserve interruption below */ }
            }
            Thread.currentThread().interrupt();
        }
    }

    /**
     * The installer daemon's job in launchd's job cache, where it is not (`fwprep job`, the
     * one place that writes the cache: a firmware install makes it again from the firmware's).
     */
    private static void installerJob(Context c, File root) {
        File cache = new File(root, "System/Library/xpc/launchd.plist");
        try {
            // A binary plist keeps its strings as they are: the label is in it once the job is.
            byte[] all = readAll(cache);
            if (new String(all, java.nio.charset.StandardCharsets.ISO_8859_1).contains("dev.idroid.installd")) return;
            File fwprep = new File(c.getApplicationInfo().nativeLibraryDir, "libfwprep.so");
            if (!fwprep.exists()) {
                Log.w(TAG, "no fwprep in this build: no app installer");
                return;
            }
            Process p = new ProcessBuilder(fwprep.getPath(), "job", "-root", root.getPath())
                    .redirectErrorStream(true)
                    .redirectOutput(new File(root.getParentFile(), "fwprep-job.log"))
                    .start();
            if (!p.waitFor(30, java.util.concurrent.TimeUnit.SECONDS)) p.destroy();
            else if (p.exitValue() != 0) Log.w(TAG, "fwprep job failed (files/fwprep-job.log)");
        } catch (IOException e) {
            Log.w(TAG, "cannot add the installer's job", e);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    /**
     * The package's files under `prefix` into `to`, where they differ; none: nothing.
     * Returns how many files the package has there (0 also when it cannot be read).
     */
    private static int copy(Context c, String prefix, File to) {
        int files = 0;
        try (ZipFile apk = new ZipFile(c.getApplicationInfo().sourceDir)) {
            for (Enumeration<? extends ZipEntry> all = apk.entries(); all.hasMoreElements(); ) {
                ZipEntry e = all.nextElement();
                if (e.isDirectory() || !e.getName().startsWith(prefix)) continue;
                files++;
                File f = new File(to, e.getName().substring(prefix.length()));
                if (!f.getCanonicalPath().startsWith(to.getCanonicalPath() + File.separator)) continue;
                f.getParentFile().mkdirs();
                byte[] bytes;
                try (InputStream in = apk.getInputStream(e)) {
                    bytes = readAll(in);
                }
                if (f.exists() && f.length() == bytes.length && Arrays.equals(bytes, readAll(f))) continue;
                // A new file, not the old one written over: a process that has it mapped keeps its own.
                File fresh = new File(f.getPath() + ".new");
                try (OutputStream out = new FileOutputStream(fresh)) {
                    out.write(bytes);
                }
                if (!fresh.renameTo(f)) throw new IOException("cannot put " + f + " in place");
                f.setExecutable(true, false);
            }
        } catch (IOException e) {
            Log.w(TAG, "cannot install " + prefix, e);
            return 0;
        }
        return files;
    }

    private static byte[] readAll(InputStream in) throws IOException {
        ByteArrayOutputStream all = new ByteArrayOutputStream();
        byte[] buf = new byte[65536];
        for (int n; (n = in.read(buf)) > 0; ) all.write(buf, 0, n);
        return all.toByteArray();
    }

    private static byte[] readAll(File f) throws IOException {
        try (InputStream in = new FileInputStream(f)) {
            return readAll(in);
        }
    }
}
