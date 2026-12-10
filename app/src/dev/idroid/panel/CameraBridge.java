package dev.idroid.panel;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.os.FileObserver;
import android.os.Handler;
import android.system.Os;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;

/** Foreground Camera.app requests only. No polling, icon coordinates or background launch. */
final class CameraBridge {
    private static final String TAG = "iDroidCamera";
    private static final String NAME = "camera-request";
    private final Activity activity;
    private final Handler main = new Handler();
    private final File directory;
    private FileObserver observer;
    private boolean started;
    private long startedAt;
    private int generation;
    private String consumed;

    CameraBridge(Activity activity) {
        this.activity = activity;
        directory = requestDirectory(activity);
    }

    private static File requestDirectory(Context context) {
        return new File(context.getFilesDir(), "root/private/var/idroid/camera-requests");
    }

    /** Call before boot as well as on panel resume; never changes firmware app bytes. */
    static boolean prepare(Context context) {
        File directory = requestDirectory(context);
        if (!directory.isDirectory() && !directory.mkdirs()) return false;
        try {
            // This dedicated IPC directory belongs to the guest mobile user;
            // leave /private/var/idroid itself and its other files untouched.
            byte[] owner = ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN)
                    .putInt(501).putInt(501).array();
            Os.setxattr(directory.getPath(), "user.idroid.owner", owner, 0);
            Os.chmod(directory.getPath(), 0755);
            return true;
        } catch (Exception e) {
            Log.w(TAG, "Cannot prepare camera IPC directory", e);
            return false;
        }
    }

    /** MainActivity.onResume, paired with stop in onPause. Old requests are never replayed. */
    @SuppressWarnings("deprecation")
    void start() {
        stop();
        if (!prepare(activity)) return;
        started = true;
        startedAt = System.nanoTime();
        final int token = generation;
        observer = new FileObserver(directory.getPath(), FileObserver.MOVED_TO | FileObserver.CLOSE_WRITE) {
            @Override public void onEvent(int event, String path) {
                if (NAME.equals(path)) main.post(() -> receive(token));
            }
        };
        observer.startWatching();
        // Deliberately do not read the existing marker: it belongs to an earlier foreground session.
    }

    void stop() {
        started = false;
        ++generation;
        if (observer != null) observer.stopWatching();
        observer = null;
    }

    private void receive(int token) {
        if (!started || generation != token || activity.isFinishing() || activity.isDestroyed()
                || !activity.hasWindowFocus()) return;
        try {
            File request = new File(directory, NAME);
            if (!request.isFile() || request.length() <= 0 || request.length() > 160) return;
            byte[] data = new byte[161];
            int length;
            try (FileInputStream input = new FileInputStream(request)) { length = input.read(data); }
            if (length <= 0 || length > 160) return;
            String message = new String(data, 0, length, StandardCharsets.US_ASCII).trim();
            if (message.equals(consumed) || !freshRequest(message, startedAt, System.nanoTime())) return;
            consumed = message;
            Log.i(TAG, "Accepted foreground Camera.app request");
            // Stop before launching: another guest active notification cannot stack a
            // second camera Activity before Android delivers MainActivity.onPause.
            stop();
            activity.startActivity(new Intent(activity, CameraCaptureActivity.class));
        } catch (IOException | RuntimeException e) {
            Log.w(TAG, "Cannot handle Camera.app request", e);
        }
    }

    static boolean freshRequest(String message, long startedAt, long now) {
        String[] fields = message.split(" ", -1);
        if (fields.length != 4 || !"IDCAM1".equals(fields[0])) return false;
        try {
            long timestamp = Long.parseLong(fields[1]);
            long pid = Long.parseLong(fields[2]);
            long serial = Long.parseLong(fields[3]);
            return pid > 0 && pid <= Integer.MAX_VALUE && serial > 0
                    && timestamp >= startedAt && timestamp <= now && now - timestamp <= 5_000_000_000L;
        } catch (NumberFormatException e) { return false; }
    }
}
