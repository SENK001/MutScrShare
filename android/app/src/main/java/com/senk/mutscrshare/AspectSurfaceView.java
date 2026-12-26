package com.senk.mutscrshare;

import android.content.Context;
import android.util.AttributeSet;
import android.view.SurfaceView;

/** SurfaceView that fits the decoded video aspect ratio inside its parent. */
public final class AspectSurfaceView extends SurfaceView {
    private int videoWidth = 16;
    private int videoHeight = 9;

    public AspectSurfaceView(Context context) {
        super(context);
    }

    public AspectSurfaceView(Context context, AttributeSet attrs) {
        super(context, attrs);
    }

    public void setVideoSize(int width, int height) {
        if (width <= 0 || height <= 0) return;
        if (width == videoWidth && height == videoHeight) return;
        videoWidth = width;
        videoHeight = height;
        requestLayout();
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
}
