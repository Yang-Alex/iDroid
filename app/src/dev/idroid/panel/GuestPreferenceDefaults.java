package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.FileAlreadyExistsException;
import java.nio.file.AccessDeniedException;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.nio.file.attribute.PosixFilePermissions;

/** Restore-time data absent from the firmware image; existing preferences always win. */
final class GuestPreferenceDefaults {
    static final String OFFLINE_DOMAIN =
            "private/var/mobile/Library/Preferences/com.apple.assistant.support.plist";
    private static final byte[] EMPTY_OFFLINE_INVENTORY = (
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            + "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
            + "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            + "<plist version=\"1.0\"><dict><key>Offline Dictation Status</key>"
            + "<dict/></dict></plist>\n").getBytes(StandardCharsets.UTF_8);

    private GuestPreferenceDefaults() { }

    static boolean install(File root) throws IOException {
        Path destination = new File(root, OFFLINE_DOMAIN).toPath();
        // NOFOLLOW_LINKS also preserves a dangling guest symlink or an existing directory.
        if (Files.exists(destination, LinkOption.NOFOLLOW_LINKS)) return false;
        Path directory = destination.getParent();
        Files.createDirectories(directory);
        Path temporary = Files.createTempFile(directory, ".idroid-offline-", ".tmp");
        try {
            Files.setPosixFilePermissions(temporary, PosixFilePermissions.fromString("rw-r--r--"));
            try (FileChannel channel = FileChannel.open(temporary, StandardOpenOption.WRITE)) {
                ByteBuffer bytes = ByteBuffer.wrap(EMPTY_OFFLINE_INVENTORY);
                while (bytes.hasRemaining()) channel.write(bytes);
                channel.force(true);
            }
            try {
                // Same-directory hard-link publication is atomic and never replaces a
                // domain another installer or the guest created after the initial check.
                publish(temporary, destination);
            } catch (FileAlreadyExistsException existing) {
                return false;
            }
            syncDirectory(directory);
            return true;
        } finally {
            Files.deleteIfExists(temporary);
            syncDirectory(directory);
        }
    }

    private static void publish(Path temporary, Path destination) throws IOException {
        try {
            Files.createLink(destination, temporary);
        } catch (AccessDeniedException sandboxDenial) {
            if (!"Dalvik".equals(System.getProperty("java.vm.name"))) throw sandboxDenial;
            // Android's app sandbox can forbid hard links. renameat2(NOREPLACE)
            // retains the same complete-file, never-replace publication contract.
            System.loadLibrary("idroidpanel");
            int error = renameNoReplace(temporary.toString(), destination.toString());
            if (error == 17) throw new FileAlreadyExistsException(destination.toString());
            if (error != 0) throw new IOException("preference renameat2 failed: errno " + error, sandboxDenial);
        }
    }

    private static native int renameNoReplace(String source, String destination);

    private static void syncDirectory(Path directory) throws IOException {
        try (FileChannel channel = FileChannel.open(directory, StandardOpenOption.READ)) {
            channel.force(true);
        }
    }
}
