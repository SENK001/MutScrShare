package com.senk.mutscrshare;

import android.content.Context;
import android.util.AttributeSet;
import android.view.GestureDetector;
import android.view.MotionEvent;
import android.view.ScaleGestureDetector;
import android.view.TextureView;
import android.view.View;

/**
 * Full-screen-capable TextureView:
 *  - aspect-fit at zoom 1.0 (the video fills the available height/width)
 *  - pinch to zoom 1x..5x
 *  - drag with one finger after zooming, clamped so no blank gap appears
 *  - single tap is forwarded to the overlay toggle callback
 */
public final class ZoomTextureView extends TextureView {
    public interface OnTapListener {
        void onTap();
    }

    private static final float MIN_ZOOM = 1.0f;
    private static final float MAX_ZOOM = 5.0f;

    private int videoWidth = 16;
    private int videoHeight = 9;
    private float zoom = 1.0f;
    private float tx = 0.0f;
    private float ty = 0.0f;
    private float lastRawX = Float.NaN;
    private float lastRawY = Float.NaN;
    private boolean scaling;
    private OnTapListener tapListener;

    private final ScaleGestureDetector scaleDetector;
    private final GestureDetector gestureDetector;

    public ZoomTextureView(Context context) {
        this(context, null);
    }

    public ZoomTextureView(Context context, AttributeSet attrs) {
        super(context, attrs);
        scaleDetector = new ScaleGestureDetector(context,
                new ScaleGestureDetector.SimpleOnScaleGestureListener() {
                    @Override
                    public boolean onScaleBegin(ScaleGestureDetector detector) {
                        scaling = true;
                        return true;
                    }

                    @Override
                    public boolean onScale(ScaleGestureDetector detector) {
                        float old = zoom;
                        float next = clamp(old * detector.getScaleFactor(), MIN_ZOOM, MAX_ZOOM);
                        if (Math.abs(next - old) < 0.0001f) return true;
                        float vcx = getWidth() / 2.0f;
                        float vcy = getHeight() / 2.0f;
                        // Focus point (in the view's local coordinate space)
                        // stays under the fingers while scale changes.
                        tx += (old - next) * (detector.getFocusX() - vcx);
                        ty += (old - next) * (detector.getFocusY() - vcy);
                        zoom = next;
                        clampTranslation();
                        applyTransform();
                        return true;
                    }

                    @Override
                    public void onScaleEnd(ScaleGestureDetector detector) {
                        scaling = false;
                        lastRawX = Float.NaN;
                        lastRawY = Float.NaN;
                    }
                });
        gestureDetector = new GestureDetector(context,
                new GestureDetector.SimpleOnGestureListener() {
                    @Override
                    public boolean onDown(MotionEvent e) {
                        return true;
                    }

                    @Override
                    public boolean onSingleTapConfirmed(MotionEvent e) {
                        performClick();
                        return true;
                    }
                });
        setClickable(true);
    }

    public void setOnTapListener(OnTapListener listener) {
        tapListener = listener;
    }

    @Override
    public boolean performClick() {
        super.performClick();
        if (tapListener != null) tapListener.onTap();
        return true;
    }

    public void setVideoSize(int width, int height) {
        if (width <= 0 || height <= 0) return;
        if (width == videoWidth && height == videoHeight) return;
        videoWidth = width;
        videoHeight = height;
        resetZoom();
        requestLayout();
    }

    public void resetZoom() {
        zoom = MIN_ZOOM;
        tx = 0.0f;
        ty = 0.0f;
        applyTransform();
    }

    public void setZoom(float value) {
        zoom = clamp(value, MIN_ZOOM, MAX_ZOOM);
        tx = 0.0f;
        ty = 0.0f;
        clampTranslation();
        applyTransform();
    }

    public float getZoom() {
        return zoom;
    }

    @Override
    protected void onMeasure(int widthMeasureSpec, int heightMeasureSpec) {
        int availW = MeasureSpec.getSize(widthMeasureSpec);
        int availH = MeasureSpec.getSize(heightMeasureSpec);
        if (availW <= 0 || availH <= 0) {
            super.onMeasure(widthMeasureSpec, heightMeasureSpec);
            return;
        }
        float aspect = (float) videoWidth / (float) videoHeight;
        int w = availW;
        int h = Math.round(w / aspect);
        if (h > availH) {
            h = availH;
            w = Math.round(h * aspect);
        }
        setMeasuredDimension(Math.max(1, w), Math.max(1, h));
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        clampTranslation();
        applyTransform();
    }

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        scaleDetector.onTouchEvent(event);
        gestureDetector.onTouchEvent(event);
        switch (event.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                lastRawX = event.getRawX();
                lastRawY = event.getRawY();
                break;
            case MotionEvent.ACTION_POINTER_DOWN:
                lastRawX = Float.NaN;
                lastRawY = Float.NaN;
                break;
            case MotionEvent.ACTION_MOVE:
                if (event.getPointerCount() == 1 && !scaleDetector.isInProgress() &&
                        zoom > MIN_ZOOM + 0.0001f && !Float.isNaN(lastRawX)) {
                    float dx = event.getRawX() - lastRawX;
                    float dy = event.getRawY() - lastRawY;
                    tx += dx;
                    ty += dy;
                    clampTranslation();
                    applyTransform();
                    lastRawX = event.getRawX();
                    lastRawY = event.getRawY();
                } else {
                    lastRawX = event.getRawX();
                    lastRawY = event.getRawY();
                }
                break;
            case MotionEvent.ACTION_POINTER_UP:
                lastRawX = Float.NaN;
                lastRawY = Float.NaN;
                break;
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_CANCEL:
                lastRawX = Float.NaN;
                lastRawY = Float.NaN;
                break;
            default:
                break;
        }
        return true;
    }

    private void applyTransform() {
        setPivotX(getWidth() / 2.0f);
        setPivotY(getHeight() / 2.0f);
        setScaleX(zoom);
        setScaleY(zoom);
        setTranslationX(tx);
        setTranslationY(ty);
    }

    private void clampTranslation() {
        View parent = getParent() instanceof View ? (View) getParent() : null;
        float parentW = parent != null && parent.getWidth() > 0 ? parent.getWidth() : getWidth();
        float parentH = parent != null && parent.getHeight() > 0 ? parent.getHeight() : getHeight();
        float maxTx = Math.max(0.0f, (getWidth() * zoom - parentW) / 2.0f);
        float maxTy = Math.max(0.0f, (getHeight() * zoom - parentH) / 2.0f);
        tx = clamp(tx, -maxTx, maxTx);
        ty = clamp(ty, -maxTy, maxTy);
    }

    private static float clamp(float v, float lo, float hi) {
        return Math.max(lo, Math.min(hi, v));
    }
}
