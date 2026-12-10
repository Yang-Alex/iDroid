package dev.idroid.panel;

import android.Manifest;
import android.app.Activity;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.graphics.ImageFormat;
import android.graphics.Matrix;
import android.graphics.RectF;
import android.graphics.SurfaceTexture;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureFailure;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.Image;
import android.media.ImageReader;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.provider.Settings;
import android.util.Log;
import android.util.Size;
import android.view.Gravity;
import android.view.Surface;
import android.view.TextureView;
import android.view.View;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.nio.ByteBuffer;
import java.util.Arrays;

/** Explicit foreground-only Android camera bridge. It does not emulate AVFoundation. */
public final class CameraCaptureActivity extends Activity implements TextureView.SurfaceTextureListener {
    private static final String TAG = "iDroidCamera";
    private final Handler main = new Handler();
    private Preview preview;
    private TextView status;
    private Button shutter, switcher, retry;
    private CameraManager manager;
    private CameraDevice camera;
    private CameraCaptureSession session;
    private ImageReader reader;
    private Surface previewSurface;
    private HandlerThread ioThread;
    private Handler io;
    private boolean resumed, opening, taking, front;
    private int generation, sensorOrientation = 90, previewFrames;
    private Size previewSize;
    private CameraCharacteristics characteristics;

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        manager = (CameraManager) getSystemService(CAMERA_SERVICE);
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        content.setBackgroundColor(Color.BLACK);
        content.setPadding(dp(8), 0, dp(8), 0);
        content.setFitsSystemWindows(true);
        TextView title = new TextView(this);
        title.setText(R.string.camera_title);
        title.setTextColor(Color.WHITE);
        title.setTextSize(20);
        title.setPadding(dp(8), dp(8), dp(8), dp(8));
        content.addView(title);
        FrameLayout viewfinder = new FrameLayout(this);
        preview = new Preview();
        preview.setSurfaceTextureListener(this);
        viewfinder.addView(preview, new FrameLayout.LayoutParams(-1, -1, Gravity.CENTER));
        content.addView(viewfinder, new LinearLayout.LayoutParams(-1, 0, 1));
        status = new TextView(this);
        status.setTextColor(Color.WHITE);
        status.setTextSize(14);
        status.setPadding(dp(8), dp(8), dp(8), dp(8));
        status.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        content.addView(status);
        retry = button(R.string.camera_retry, () -> {
            if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED
                    && !shouldShowRequestPermissionRationale(Manifest.permission.CAMERA)
                    && getPreferences(0).getBoolean("permission-requested", false)) {
                startActivity(new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                        Uri.parse("package:" + getPackageName())));
            } else { closeCamera(); openCamera(); }
        });
        content.addView(retry, new LinearLayout.LayoutParams(-1, dp(48)));
        LinearLayout controls = new LinearLayout(this);
        controls.setGravity(Gravity.CENTER_VERTICAL);
        controls.addView(button(R.string.camera_close, this::finish), controlLayout());
        shutter = button(R.string.camera_shutter, this::takePhoto);
        controls.addView(shutter, controlLayout());
        switcher = button(R.string.camera_switch, () -> {
            if (taking) return;
            front = !front;
            closeCamera(); openCamera();
        });
        controls.addView(switcher, controlLayout());
        content.addView(controls);
        setContentView(content);
        setStatus(R.string.camera_opening);
        updateControls();
    }

    private Button button(int text, Runnable action) {
        Button button = new Button(this);
        button.setText(text);
        button.setContentDescription(getString(text));
        button.setAllCaps(false);
        button.setMinHeight(dp(48));
        button.setTextSize(14);
        button.setOnClickListener(v -> action.run());
        return button;
    }
    private LinearLayout.LayoutParams controlLayout() {
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(0, dp(56), 1);
        p.setMargins(dp(4), dp(4), dp(4), dp(4));
        return p;
    }
    private int dp(int value) { return Math.round(value * getResources().getDisplayMetrics().density); }
    private void setStatus(int text) { status.setText(text); }
    private void fail(String reason) {
        Log.w(TAG, reason);
        closeCamera();
        status.setText(getString(R.string.camera_error, reason));
        retry.setVisibility(View.VISIBLE);
    }
    private void updateControls() {
        shutter.setEnabled(session != null && !taking);
        switcher.setEnabled(session != null && !taking && hasFacing(!front));
    }
    private boolean hasFacing(boolean wantFront) {
        try { return cameraId(wantFront) != null; }
        catch (CameraAccessException e) { return false; }
    }
    private String cameraId(boolean wantFront) throws CameraAccessException {
        int facing = wantFront ? CameraCharacteristics.LENS_FACING_FRONT : CameraCharacteristics.LENS_FACING_BACK;
        for (String id : manager.getCameraIdList()) {
            Integer value = manager.getCameraCharacteristics(id).get(CameraCharacteristics.LENS_FACING);
            if (value != null && value == facing) return id;
        }
        return null;
    }

    @Override protected void onResume() {
        super.onResume();
        resumed = true;
        ioThread = new HandlerThread("iDroid-camera-save");
        ioThread.start();
        io = new Handler(ioThread.getLooper());
        openCamera();
    }
    @Override protected void onPause() {
        resumed = false;
        closeCamera();
        // Already accepted shutter writes finish; no new capture can occur after close.
        if (ioThread != null) ioThread.quitSafely();
        ioThread = null;
        io = null;
        super.onPause();
    }
    @Override public void onRequestPermissionsResult(int request, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(request, permissions, results);
        if (request == 7) {
            if (results.length > 0 && results[0] == PackageManager.PERMISSION_GRANTED) openCamera();
            else { setStatus(R.string.camera_permission); retry.setVisibility(View.VISIBLE); }
        }
    }

    private void openCamera() {
        if (!resumed || !preview.isAvailable() || camera != null || opening) return;
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            setStatus(R.string.camera_permission);
            retry.setVisibility(View.VISIBLE);
            if (!getPreferences(0).getBoolean("permission-requested", false)
                    || shouldShowRequestPermissionRationale(Manifest.permission.CAMERA)) {
                getPreferences(0).edit().putBoolean("permission-requested", true).apply();
                requestPermissions(new String[]{Manifest.permission.CAMERA}, 7);
            }
            return;
        }
        final int token = ++generation;
        try {
            String id = cameraId(front);
            if (id == null) {
                front = !front; id = cameraId(front);
            }
            if (id == null) { fail(getString(R.string.camera_no_device)); return; }
            characteristics = manager.getCameraCharacteristics(id);
            Integer orientation = characteristics.get(CameraCharacteristics.SENSOR_ORIENTATION);
            sensorOrientation = orientation == null ? 90 : orientation;
            StreamConfigurationMap map = characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
            if (map == null) { fail("No camera stream configuration"); return; }
            Size photo = photoSize(map.getOutputSizes(ImageFormat.JPEG));
            previewSize = previewSize(map.getOutputSizes(SurfaceTexture.class), photo);
            if (photo == null || previewSize == null) { fail("No compatible JPEG/preview stream"); return; }
            reader = ImageReader.newInstance(photo.getWidth(), photo.getHeight(), ImageFormat.JPEG, 2);
            reader.setOnImageAvailableListener(source -> receivePhoto(source, token), io);
            preview.aspect = (sensorOrientation % 180 == 0) ? previewSize :
                    new Size(previewSize.getHeight(), previewSize.getWidth());
            preview.requestLayout();
            preview.setScaleX(front ? -1 : 1);
            configureTransform();
            previewFrames = 0;
            opening = true;
            setStatus(R.string.camera_opening);
            retry.setVisibility(View.GONE);
            manager.openCamera(id, new CameraDevice.StateCallback() {
                @Override public void onOpened(CameraDevice device) {
                    if (!resumed || token != generation) { device.close(); return; }
                    opening = false; camera = device; startPreview(token);
                }
                @Override public void onDisconnected(CameraDevice device) {
                    device.close(); if (token == generation) fail("Camera disconnected");
                }
                @Override public void onError(CameraDevice device, int error) {
                    device.close(); if (token == generation) fail("Camera error " + error);
                }
            }, main);
        } catch (CameraAccessException | SecurityException | IllegalArgumentException e) { fail(e.getMessage()); }
    }

    private static Size photoSize(Size[] sizes) {
        if (sizes == null) return null;
        Size best = null, smallest = null;
        for (Size size : sizes) {
            long pixels = (long) size.getWidth() * size.getHeight();
            if (smallest == null || pixels < (long) smallest.getWidth() * smallest.getHeight()) smallest = size;
            if (pixels <= 16000000 && (best == null || pixels > (long) best.getWidth() * best.getHeight())) best = size;
        }
        return best != null ? best : smallest;
    }
    private static Size previewSize(Size[] sizes, Size photo) {
        if (sizes == null || photo == null) return null;
        Size best = null;
        double bestScore = Double.MAX_VALUE;
        double ratio = (double) photo.getWidth() / photo.getHeight();
        for (Size size : sizes) {
            if (size.getWidth() > 1920 || size.getHeight() > 1080) continue;
            double score = Math.abs((double) size.getWidth() / size.getHeight() - ratio) * 10000
                    + Math.abs(size.getWidth() - 1280);
            if (score < bestScore) { best = size; bestScore = score; }
        }
        return best != null ? best : sizes.length > 0 ? sizes[0] : null;
    }

    private void startPreview(int token) {
        try {
            SurfaceTexture texture = preview.getSurfaceTexture();
            if (texture == null) { closeCamera(); return; }
            texture.setDefaultBufferSize(previewSize.getWidth(), previewSize.getHeight());
            previewSurface = new Surface(texture);
            camera.createCaptureSession(Arrays.asList(previewSurface, reader.getSurface()),
                    new CameraCaptureSession.StateCallback() {
                @Override public void onConfigured(CameraCaptureSession configured) {
                    if (!resumed || token != generation || camera == null) { configured.close(); return; }
                    session = configured;
                    try {
                        CaptureRequest.Builder request = camera.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
                        request.addTarget(previewSurface);
                        configureFocus(request);
                        session.setRepeatingRequest(request.build(), null, main);
                        setStatus(R.string.camera_ready);
                        updateControls();
                    } catch (CameraAccessException | IllegalStateException e) { fail(e.getMessage()); }
                }
                @Override public void onConfigureFailed(CameraCaptureSession configured) {
                    configured.close(); if (token == generation) fail("Preview configuration failed");
                }
            }, main);
        } catch (CameraAccessException | IllegalStateException e) { fail(e.getMessage()); }
    }
    private void configureFocus(CaptureRequest.Builder request) {
        int[] modes = characteristics.get(CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES);
        if (modes != null) for (int mode : modes) {
            if (mode == CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE) {
                request.set(CaptureRequest.CONTROL_AF_MODE, mode); break;
            }
        }
        request.set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_ON);
    }

    private void takePhoto() {
        if (!resumed || session == null || camera == null || taking) return;
        taking = true; updateControls(); setStatus(R.string.camera_capturing);
        final int token = generation;
        try {
            CaptureRequest.Builder request = camera.createCaptureRequest(CameraDevice.TEMPLATE_STILL_CAPTURE);
            request.addTarget(reader.getSurface());
            configureFocus(request);
            int rotation = getWindowManager().getDefaultDisplay().getRotation() * 90;
            request.set(CaptureRequest.JPEG_ORIENTATION,
                    (sensorOrientation + (front ? rotation : -rotation) + 360) % 360);
            session.capture(request.build(), new CameraCaptureSession.CaptureCallback() {
                @Override public void onCaptureFailed(CameraCaptureSession s, CaptureRequest r, CaptureFailure failure) {
                    if (token == generation) { taking = false; updateControls(); fail("Photo capture failed"); }
                }
            }, main);
        } catch (CameraAccessException | IllegalStateException e) { taking = false; fail(e.getMessage()); }
    }
    private void receivePhoto(ImageReader source, int token) {
        byte[] jpeg;
        try (Image image = source.acquireNextImage()) {
            if (image == null) return;
            ByteBuffer data = image.getPlanes()[0].getBuffer();
            jpeg = new byte[data.remaining()]; data.get(jpeg);
        } catch (IllegalStateException e) { return; }
        // A shutter initiated while foreground may finish saving after onPause.
        try {
            CameraPhotos.Saved saved = CameraPhotos.save(getFilesDir(), jpeg);
            Log.i(TAG, "Saved " + saved.local.getName() + "; guestCopy=" + (saved.guest != null));
            if (saved.guestError != null) Log.w(TAG, "Guest copy failed", saved.guestError);
            main.post(() -> {
                if (token != generation) return;
                taking = false; updateControls();
                status.setText(getString(saved.guest != null ? R.string.camera_saved : R.string.camera_saved_local,
                        saved.local.getName()));
            });
        } catch (Exception e) {
            Log.e(TAG, "Cannot save capture", e);
            main.post(() -> { if (token == generation) { taking = false; fail("Cannot save photo"); } });
        }
    }
    private void closeCamera() {
        ++generation; opening = false; taking = false;
        if (session != null) { session.close(); session = null; }
        if (camera != null) { camera.close(); camera = null; }
        if (reader != null) { reader.close(); reader = null; }
        if (previewSurface != null) { previewSurface.release(); previewSurface = null; }
        if (shutter != null) updateControls();
    }
    private void configureTransform() {
        if (previewSize == null || preview.getWidth() == 0) return;
        int rotation = getWindowManager().getDefaultDisplay().getRotation();
        Matrix matrix = new Matrix();
        float cx = preview.getWidth() / 2f, cy = preview.getHeight() / 2f;
        if (rotation == Surface.ROTATION_90 || rotation == Surface.ROTATION_270) {
            RectF view = new RectF(0, 0, preview.getWidth(), preview.getHeight());
            RectF buffer = new RectF(0, 0, previewSize.getHeight(), previewSize.getWidth());
            buffer.offset(cx - buffer.centerX(), cy - buffer.centerY());
            matrix.setRectToRect(view, buffer, Matrix.ScaleToFit.FILL);
            float scale = Math.max((float) preview.getHeight() / previewSize.getHeight(),
                    (float) preview.getWidth() / previewSize.getWidth());
            matrix.postScale(scale, scale, cx, cy);
            matrix.postRotate(90 * (rotation - 2), cx, cy);
        } else if (rotation == Surface.ROTATION_180) matrix.postRotate(180, cx, cy);
        preview.setTransform(matrix);
    }
    @Override public void onSurfaceTextureAvailable(SurfaceTexture texture, int w, int h) { openCamera(); }
    @Override public void onSurfaceTextureSizeChanged(SurfaceTexture texture, int w, int h) { configureTransform(); }
    @Override public boolean onSurfaceTextureDestroyed(SurfaceTexture texture) { closeCamera(); return true; }
    @Override public void onSurfaceTextureUpdated(SurfaceTexture texture) {
        if (++previewFrames == 30)
            Log.i(TAG, "Preview received 30 frames; lens=" + (front ? "front" : "rear"));
    }

    private final class Preview extends TextureView {
        Size aspect;
        Preview() { super(CameraCaptureActivity.this); }
        @Override protected void onMeasure(int widthSpec, int heightSpec) {
            int width = MeasureSpec.getSize(widthSpec), height = MeasureSpec.getSize(heightSpec);
            if (aspect != null) {
                float ratio = (float) aspect.getWidth() / aspect.getHeight();
                if (width > height * ratio) width = Math.round(height * ratio);
                else height = Math.round(width / ratio);
            }
            setMeasuredDimension(width, height);
        }
    }
}
