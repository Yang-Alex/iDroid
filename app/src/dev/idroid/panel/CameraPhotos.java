package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.file.StandardOpenOption;
import java.nio.file.Files;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.UUID;

/** New captures only: never opens or replaces an existing photo. No Photos database edits. */
final class CameraPhotos {
    static final class Saved {
        final File local;
        final File guest;
        final IOException guestError;
        final File importRequest;
        final IOException importError;
        Saved(File local, File guest, IOException error, File request, IOException queueError) {
            this.local = local; this.guest = guest; this.guestError = error;
            this.importRequest = request; this.importError = queueError;
        }
    }

    static Saved save(File home, byte[] jpeg) throws IOException {
        if (jpeg.length < 4 || (jpeg[0] & 255) != 255 || (jpeg[1] & 255) != 216)
            throw new IOException("Camera returned invalid JPEG data");
        String name = "IDROID_" + new SimpleDateFormat("yyyyMMdd_HHmmss_SSS", Locale.US)
                .format(new Date()) + "_" + UUID.randomUUID().toString().substring(0, 8) + ".jpg";
        File local = writeNew(new File(home, "camera"), name, jpeg);
        File guest = null;
        IOException error = null;
        File request = null;
        IOException queueError = null;
        if (new File(home, "root/sbin/launchd").isFile()) {
            try {
                // The kernel defaults this subtree to mobile:mobile (501:501).
                guest = writeNew(new File(home, "root/private/var/mobile/Media/iDroidCamera"), name, jpeg);
                try { request = queueImport(guest); }
                catch (IOException e) { queueError = e; }
            } catch (IOException e) { error = e; }
        }
        return new Saved(local, guest, error, request, queueError);
    }

    /** Idempotent publication retry for one newly captured JPEG, never an existing camera roll scan. */
    static File queueImport(File guest) throws IOException {
        String name = guest.getName();
        if (!name.matches("IDROID_[0-9]{8}_[0-9]{6}_[0-9]{3}_[0-9a-f]{8}\\.jpg")
                || !guest.isFile() || guest.length() < 4)
            throw new IOException("Not a new iDroid capture");
        File queue = new File(guest.getParentFile(), "import-queue");
        // Never retry an import whose outcome may already be committed in Photos.
        for (String suffix : new String[]{".working", ".done", ".failed"}) {
            if (new File(queue, name + suffix).exists())
                throw new IOException("Photo import already consumed; preserve its recorded outcome");
        }
        byte[] manifest = ("IDPHOTO1 " + name + "\n").getBytes(StandardCharsets.US_ASCII);
        File request = new File(queue, name + ".request");
        if (request.exists()) {
            if (request.length() <= 160 && Arrays.equals(manifest, Files.readAllBytes(request.toPath()))) return request;
            throw new IOException("Existing import request differs; refusing to replace it");
        }
        return writeNew(queue, request.getName(), manifest);
    }

    private static File writeNew(File directory, String name, byte[] bytes) throws IOException {
        if (!directory.isDirectory() && !directory.mkdirs())
            throw new IOException("Cannot create capture directory");
        File target = new File(directory, name);
        boolean created = false;
        try (FileChannel output = FileChannel.open(target.toPath(),
                StandardOpenOption.CREATE_NEW, StandardOpenOption.WRITE)) {
            created = true;
            ByteBuffer buffer = ByteBuffer.wrap(bytes);
            while (buffer.hasRemaining()) output.write(buffer);
            output.force(true);
        } catch (IOException e) {
            if (created) target.delete();
            throw e;
        }
        return target;
    }

    private CameraPhotos() { }
}
