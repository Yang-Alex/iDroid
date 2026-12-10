package dev.idroid.panel;

import android.content.Context;
import android.util.Log;
import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.util.Collections;
import java.util.List;

/** System DNS-SD API backed by Android's real resolver in this app's sandbox. */
final class GuestNetwork {
    static final String PROGRAM = "libidroiddns.so";
    static final String GUEST_SOCKET = "/private/var/idroid/dns.sock";
    private static Process resolver;
    private GuestNetwork() { }

    static synchronized List<String> start(Context context, File home) {
        File program = new File(context.getApplicationInfo().nativeLibraryDir, PROGRAM);
        File socket = new File(new File(home, "root"), GUEST_SOCKET.substring(1));
        File log = new File(home, "dns-proxy.log");
        if (!program.isFile() || !socket.getParentFile().isDirectory()
                && !socket.getParentFile().mkdirs()) return Collections.emptyList();
        try {
            if (resolver == null || !resolver.isAlive()) {
                resolver = new ProcessBuilder(program.getPath(), socket.getPath())
                        .directory(home).redirectErrorStream(true).redirectOutput(log).start();
            }
            for (int i = 0; i < 50 && resolver.isAlive(); ++i) {
                if (socket.exists() && listening(log))
                    return java.util.Arrays.asList("--guest-env", "IDROID_DNS_PROXY_PATH=" + GUEST_SOCKET);
                Thread.sleep(100);
            }
            resolver.destroy();
            Log.w("iDroid", "Guest DNS resolver did not start; see files/dns-proxy.log");
        } catch (IOException error) {
            Log.w("iDroid", "Cannot start guest DNS resolver", error);
        } catch (InterruptedException interrupted) {
            Thread.currentThread().interrupt();
        }
        return Collections.emptyList();
    }

    private static boolean listening(File log) {
        try (RandomAccessFile file = new RandomAccessFile(log, "r")) {
            byte[] bytes = new byte[(int)Math.min(4096, file.length())];
            file.readFully(bytes);
            return new String(bytes, java.nio.charset.StandardCharsets.UTF_8).contains("dns-proxy: listening on ");
        } catch (IOException ignored) { return false; }
    }
}
