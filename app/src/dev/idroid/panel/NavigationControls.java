package dev.idroid.panel;

import android.content.Context;
import android.content.SharedPreferences;
import android.content.res.ColorStateList;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.ColorFilter;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.PixelFormat;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.InsetDrawable;
import android.graphics.drawable.RippleDrawable;
import android.view.Gravity;
import android.view.HapticFeedbackConstants;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewConfiguration;
import android.widget.FrameLayout;
import android.widget.ImageButton;
import android.widget.ImageView;
import android.widget.LinearLayout;

/** Two movable controls over the panel: they never reduce the guest's viewport. */
final class NavigationControls extends LinearLayout {
    private final FrameLayout container;
    private final SharedPreferences position;
    private int safeLeft, safeTop, safeRight, safeBottom;
    private float downX, downY, startLeft, startTop;
    private boolean dragging;

    NavigationControls(Context context, FrameLayout container, PanelView panel) {
        super(context);
        this.container = container;
        position = context.getSharedPreferences("navigation-overlay", Context.MODE_PRIVATE);
        setOrientation(HORIZONTAL);
        GradientDrawable background = new GradientDrawable();
        background.setColor(0xE6222222);
        background.setCornerRadius(dp(16));
        background.setStroke(dp(1), 0x66FFFFFF);
        // A 32dp visible pill within 48dp touch targets.
        setBackground(new InsetDrawable(background, 0, dp(8), 0, dp(8)));
        setPadding(dp(4), 0, dp(4), 0);
        addButton(false, R.string.navigation_back_description, panel::navigateBack);
        addButton(true, R.string.navigation_home_description, panel::navigateHome);
        FrameLayout.LayoutParams layout = new FrameLayout.LayoutParams(
                LayoutParams.WRAP_CONTENT, dp(48), Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        layout.bottomMargin = dp(8);
        container.addView(this, layout);
        container.setOnApplyWindowInsetsListener((view, insets) -> {
            if (android.os.Build.VERSION.SDK_INT >= 29) {
                android.graphics.Insets gestures = insets.getMandatorySystemGestureInsets();
                safeLeft = gestures.left;
                safeRight = gestures.right;
                safeBottom = gestures.bottom;
            } else {
                safeLeft = insets.getSystemWindowInsetLeft();
                safeRight = insets.getSystemWindowInsetRight();
                safeBottom = insets.getSystemWindowInsetBottom();
            }
            safeTop = android.os.Build.VERSION.SDK_INT >= 28 && insets.getDisplayCutout() != null
                    ? insets.getDisplayCutout().getSafeInsetTop() : 0;
            layout.bottomMargin = safeBottom + dp(8);
            setLayoutParams(layout);
            post(this::restorePosition);
            return insets;
        });
        container.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> {
            if (r - l != or - ol || b - t != ob - ot) post(this::restorePosition);
        });
        post(this::restorePosition);
    }

    private void addButton(boolean home, int description, Runnable action) {
        ImageButton button = new ImageButton(getContext());
        button.setImageDrawable(new NavigationIcon(home));
        button.setScaleType(ImageView.ScaleType.FIT_CENTER);
        String label = getContext().getString(description);
        String hint = getContext().getString(R.string.navigation_move_hint);
        button.setContentDescription(label + ". " + hint);
        button.setTooltipText(label);
        GradientDrawable mask = new GradientDrawable();
        mask.setColor(Color.WHITE);
        mask.setCornerRadius(dp(24));
        button.setBackground(new RippleDrawable(ColorStateList.valueOf(0x55FFFFFF), null,
                new InsetDrawable(mask, 0, dp(8), 0, dp(8))));
        button.setPadding(dp(14), dp(14), dp(14), dp(14));
        button.setOnClickListener(v -> action.run());
        button.setOnLongClickListener(v -> {
            dragging = true;
            v.setPressed(false);
            v.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS);
            return true;
        });
        button.setOnTouchListener((v, event) -> {
            switch (event.getActionMasked()) {
                case MotionEvent.ACTION_DOWN:
                    dragging = false;
                    downX = event.getRawX(); downY = event.getRawY();
                    startLeft = getLeft() + getTranslationX();
                    startTop = getTop() + getTranslationY();
                    break;
                case MotionEvent.ACTION_MOVE:
                    float dx = event.getRawX() - downX, dy = event.getRawY() - downY;
                    int slop = ViewConfiguration.get(getContext()).getScaledTouchSlop();
                    if (!dragging && dx * dx + dy * dy > slop * slop) {
                        dragging = true;
                        v.cancelLongPress();
                        v.setPressed(false);
                    }
                    if (dragging) {
                        place(startLeft + dx, startTop + dy);
                        return true;
                    }
                    break;
                case MotionEvent.ACTION_UP:
                case MotionEvent.ACTION_CANCEL:
                    if (dragging) {
                        dragging = false;
                        v.setPressed(false);
                        float x = getLeft() + getTranslationX(), y = getTop() + getTranslationY();
                        position.edit().putFloat("x", fraction(x, minX(), maxX()))
                                .putFloat("y", fraction(y, minY(), maxY())).apply();
                        return true;
                    }
                    break;
            }
            return false;
        });
        addView(button, new LayoutParams(dp(48), dp(48)));
    }

    private float minX() { return safeLeft + dp(8); }
    private float maxX() { return Math.max(minX(), container.getWidth() - getWidth() - safeRight - dp(8)); }
    private float minY() { return safeTop + dp(8); }
    private float maxY() { return Math.max(minY(), container.getHeight() - getHeight() - safeBottom - dp(8)); }
    private static float fraction(float value, float min, float max) { return max > min ? (value - min) / (max - min) : 0; }
    private void place(float x, float y) {
        setTranslationX(Math.max(minX(), Math.min(maxX(), x)) - getLeft());
        setTranslationY(Math.max(minY(), Math.min(maxY(), y)) - getTop());
    }
    private void restorePosition() {
        if (getWidth() == 0 || container.getWidth() == 0 || !position.contains("x")) return;
        place(minX() + position.getFloat("x", .5f) * (maxX() - minX()),
                minY() + position.getFloat("y", 1f) * (maxY() - minY()));
    }
    private int dp(int value) { return Math.round(value * getResources().getDisplayMetrics().density); }

    private static final class NavigationIcon extends Drawable {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Path path = new Path();
        NavigationIcon(boolean home) {
            paint.setColor(Color.WHITE);
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeWidth(2);
            paint.setStrokeCap(Paint.Cap.ROUND);
            paint.setStrokeJoin(Paint.Join.ROUND);
            if (home) {
                path.moveTo(3, 10); path.lineTo(12, 3); path.lineTo(21, 10);
                path.moveTo(5, 9); path.lineTo(5, 21); path.lineTo(10, 21);
                path.lineTo(10, 15); path.lineTo(14, 15); path.lineTo(14, 21);
                path.lineTo(19, 21); path.lineTo(19, 9);
            } else {
                path.moveTo(15, 5); path.lineTo(8, 12); path.lineTo(15, 19);
            }
        }
        @Override public void draw(Canvas canvas) {
            int save = canvas.save();
            android.graphics.Rect bounds = getBounds();
            canvas.translate(bounds.left, bounds.top);
            canvas.scale(bounds.width() / 24f, bounds.height() / 24f);
            canvas.drawPath(path, paint);
            canvas.restoreToCount(save);
        }
        @Override public void setAlpha(int alpha) { paint.setAlpha(alpha); invalidateSelf(); }
        @Override public void setColorFilter(ColorFilter filter) { paint.setColorFilter(filter); invalidateSelf(); }
        @Override public int getOpacity() { return PixelFormat.TRANSLUCENT; }
        @Override public int getIntrinsicWidth() { return 24; }
        @Override public int getIntrinsicHeight() { return 24; }
    }
}
