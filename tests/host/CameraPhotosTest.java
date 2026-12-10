package dev.idroid.panel;

import java.io.File;
import java.nio.file.Files;
import java.util.Arrays;

/** Host regression: fresh captures preserve existing data and survive guest-copy failure. */
public final class CameraPhotosTest {
    private static void check(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }
    public static void main(String[] args) throws Exception {
        File home = Files.createTempDirectory("idroid-camera-test-").toFile();
        byte[] jpeg = {(byte) 255, (byte) 216, 12, 34, (byte) 255, (byte) 217};
        File launchd = new File(home, "root/sbin/launchd");
        check(launchd.getParentFile().mkdirs() && launchd.createNewFile(), "firmware fixture");
        File directory = new File(home, "root/private/var/mobile/Media/iDroidCamera");
        check(directory.mkdirs(), "photo fixture");
        File oldPhoto = new File(directory, "existing.jpg");
        Files.write(oldPhoto.toPath(), new byte[]{1, 2, 3});
        CameraPhotos.Saved first = CameraPhotos.save(home, jpeg);
        CameraPhotos.Saved second = CameraPhotos.save(home, jpeg);
        check(!first.local.equals(second.local), "each capture has a unique name");
        check(first.guest != null && first.local.getName().equals(first.guest.getName()), "matching guest name");
        check(Arrays.equals(jpeg, Files.readAllBytes(first.local.toPath())), "exact local JPEG");
        check(Arrays.equals(jpeg, Files.readAllBytes(first.guest.toPath())), "exact guest JPEG");
        check(first.importError == null && first.importRequest != null, "explicit new photo queued");
        byte[] manifest = Files.readAllBytes(first.importRequest.toPath());
        check(new String(manifest, java.nio.charset.StandardCharsets.US_ASCII)
                .equals("IDPHOTO1 " + first.guest.getName() + "\n"), "queue references this capture only");
        check(CameraPhotos.queueImport(first.guest).equals(first.importRequest), "queue retry is idempotent");
        check(Arrays.equals(manifest, Files.readAllBytes(first.importRequest.toPath())), "retry preserves manifest");
        check(Arrays.equals(new byte[]{1, 2, 3}, Files.readAllBytes(oldPhoto.toPath())), "existing photo preserved");
        int before = new File(home, "camera").list().length;
        try {
            CameraPhotos.save(home, new byte[]{1, 2, 3});
            throw new AssertionError("invalid data accepted");
        } catch (java.io.IOException expected) { }
        check(new File(home, "camera").list().length == before, "invalid data writes no capture");
        // An unavailable guest directory cannot lose the already saved local capture.
        File noCopy = Files.createTempDirectory("idroid-camera-no-copy-").toFile();
        File otherLaunchd = new File(noCopy, "root/sbin/launchd");
        check(otherLaunchd.getParentFile().mkdirs() && otherLaunchd.createNewFile(), "second firmware fixture");
        File blocked = new File(noCopy, "root/private");
        check(blocked.createNewFile(), "block guest directory");
        CameraPhotos.Saved fallback = CameraPhotos.save(noCopy, jpeg);
        check(fallback.local.isFile() && fallback.guest == null && fallback.guestError != null,
                "guest copy failure preserves local capture");
        check(Arrays.equals(jpeg, Files.readAllBytes(fallback.local.toPath())), "fallback bytes retained");
        // Queue errors do not destroy either JPEG and can be retried after fixing the directory.
        File queue = first.importRequest.getParentFile();
        File pending = second.importRequest;
        check(pending.delete(), "remove second request fixture");
        Files.write(pending.toPath(), new byte[]{7, 8});
        try {
            CameraPhotos.queueImport(second.guest);
            throw new AssertionError("different request was overwritten");
        } catch (java.io.IOException expected) { }
        check(Arrays.equals(new byte[]{7, 8}, Files.readAllBytes(pending.toPath())), "different request preserved");
        check(pending.delete(), "clear malformed request fixture");
        File done = new File(queue, second.guest.getName() + ".done");
        check(done.createNewFile(), "completion fixture");
        try {
            CameraPhotos.queueImport(second.guest);
            throw new AssertionError("completed import requeued");
        } catch (java.io.IOException expected) { }
        check(!pending.exists() && done.isFile(), "completed outcome prevents duplicate import");
        check(done.delete(), "clear completion fixture");
        check(CameraPhotos.queueImport(second.guest).isFile(), "retry publishes after correctable queue failure");
        try {
            CameraPhotos.queueImport(oldPhoto);
            throw new AssertionError("existing unrelated photo queued");
        } catch (java.io.IOException expected) { }
        System.out.println("CameraPhotos: all checks passed");
    }
}
