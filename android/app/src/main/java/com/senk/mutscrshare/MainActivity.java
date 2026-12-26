package com.senk.mutscrshare;

import android.app.Activity;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.SurfaceTexture;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.view.Surface;
import android.view.TextureView;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.view.inputmethod.InputMethodManager;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.net.InetAddress;
import java.util.Locale;

/** Android receiver for the MutScrShare multicast/FEC/Annex-B stream. */
public final class MainActivity extends Activity implements VideoDecoder.Listener {
    private static final String PREFS = "receiver";
    private static final int DEFAULT_PORT = 6007;

    private ZoomTextureView videoSurface;
    private View topBar;
    private TextView statusText;
    private TextView statsText;
    private TextView infoText;
    private EditText groupEdit;
    private EditText portEdit;
    private Button toggleButton;
    private Button settingsButton;
    private Button startButton;
    private LinearLayout controlPanel;

    private Surface videoOutputSurface;
    private WifiManager.MulticastLock multicastLock;
    private volatile ReceiverEngine receiver;
    private volatile VideoDecoder decoder;
    private volatile boolean running;
    private volatile boolean pendingStart;
    private boolean overlayVisible = true;
    private float pendingInitialZoom = 1.0f;
    private boolean initialZoomApplied = false;

    private final Handler uiHandler = new Handler(Looper.getMainLooper());
    private long lastStatsMs;
    private long lastDecodedFrames;
    private double currentFps;
    private boolean firstStatsSample;

    private final Runnable statsRunnable = new Runnable() {
        @Override
        public void run() {
            if (!running) return;
            updateStats();
            uiHandler.postDelayed(this, 500);
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.activity_main);
        setupFullscreen();

        videoSurface = findViewById(R.id.videoSurface);
        topBar = findViewById(R.id.topBar);
        statusText = findViewById(R.id.statusText);
        statsText = findViewById(R.id.statsText);
        infoText = findViewById(R.id.infoText);
        groupEdit = findViewById(R.id.groupEdit);
        portEdit = findViewById(R.id.portEdit);
        toggleButton = findViewById(R.id.toggleButton);
        settingsButton = findViewById(R.id.settingsButton);
        startButton = findViewById(R.id.startButton);
        controlPanel = findViewById(R.id.controlPanel);

        SharedPreferences prefs = getSharedPreferences(PREFS, MODE_PRIVATE);
        groupEdit.setText(prefs.getString("group", getString(R.string.default_group)));
        portEdit.setText(String.valueOf(prefs.getInt("port", DEFAULT_PORT)));

        toggleButton.setOnClickListener(v -> toggleReceiving());
        startButton.setOnClickListener(v -> startReceiving());
        settingsButton.setOnClickListener(v -> {
            controlPanel.setVisibility(View.VISIBLE);
            if (running) {
                infoText.setText("修改组播参数后，停止并重新开始观看才会生效");
            } else {
                infoText.setText(R.string.control_hint);
            }
        });

        videoSurface.setOnTapListener(this::onVideoTap);
        videoSurface.setSurfaceTextureListener(new TextureView.SurfaceTextureListener() {
            @Override
            public void onSurfaceTextureAvailable(SurfaceTexture texture, int width, int height) {
                releaseVideoSurface();
                videoOutputSurface = new Surface(texture);
                if (pendingStart) {
                    pendingStart = false;
                    startReceiving();
                }
            }

            @Override
            public void onSurfaceTextureSizeChanged(SurfaceTexture texture, int width, int height) {
            }

            @Override
            public boolean onSurfaceTextureDestroyed(SurfaceTexture texture) {
                if (running || pendingStart) {
                    pendingStart = false;
                    stopReceiving();
                }
                releaseVideoSurface();
                return true;
            }

            @Override
            public void onSurfaceTextureUpdated(SurfaceTexture texture) {
            }
        });

        setRunningUi(false);
        if (getIntent() != null) {
            String g = getIntent().getStringExtra("group");
            if (g != null && !g.trim().isEmpty()) groupEdit.setText(g.trim());
            int p = getIntent().getIntExtra("port", 0);
            if (p > 0) portEdit.setText(String.valueOf(p));
            float z = getIntent().getFloatExtra("zoom", 1.0f);
            if (z > 1.0f) pendingInitialZoom = z;
            if (getIntent().getBooleanExtra("autostart", false)) {
                pendingStart = true;
                statusText.setText("自动启动...");
            }
        }
    }

    private void setupFullscreen() {
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            getWindow().setDecorFitsSystemWindows(false);
            View decor = getWindow().getDecorView();
            WindowInsetsController controller = decor.getWindowInsetsController();
            if (controller != null) {
                controller.hide(WindowInsets.Type.systemBars());
                controller.setSystemBarsBehavior(
                        WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        } else {
            getWindow().getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY |
                            View.SYSTEM_UI_FLAG_FULLSCREEN |
                            View.SYSTEM_UI_FLAG_HIDE_NAVIGATION |
                            View.SYSTEM_UI_FLAG_LAYOUT_STABLE |
                            View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN |
                            View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
        }
    }

    private void toggleReceiving() {
        if (running) stopReceiving();
        else startReceiving();
    }

    private void startReceiving() {
        if (running) return;
        String groupText = groupEdit.getText().toString().trim();
        int port;
        try {
            port = Integer.parseInt(portEdit.getText().toString().trim());
        } catch (Exception e) {
            port = -1;
        }
        if (port < 1 || port > 65534) {
            infoText.setText("端口必须在 1–65534 之间（控制信道使用端口 +1）");
            return;
        }
        InetAddress group;
        try {
            group = InetAddress.getByName(groupText);
        } catch (Exception e) {
            infoText.setText("无效的组播地址: " + groupText);
            return;
        }
        if (!group.isMulticastAddress() || !(group instanceof java.net.Inet4Address)) {
            infoText.setText("组播地址必须是 IPv4 组播地址（例如 239.255.23.11）");
            return;
        }
        if (videoOutputSurface == null || !videoOutputSurface.isValid()) {
            pendingStart = true;
            statusText.setText("等待视频画面...");
            return;
        }

        hideKeyboard();
        getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                .putString("group", groupText).putInt("port", port).apply();
        acquireMulticastLock();
        running = true;
        firstStatsSample = true;
        currentFps = 0;
        initialZoomApplied = false;
        videoSurface.resetZoom();
        setRunningUi(true);
        statsText.setText(R.string.waiting_frame);
        statusText.setText("正在加入组播...");
        infoText.setText(R.string.control_hint);

        try {
            VideoDecoder d = new VideoDecoder(videoOutputSurface, this);
            decoder = d;
            d.start();
            ReceiverEngine r = new ReceiverEngine(
                    (au, keyframe, codecId, frameId, timestampMs) -> {
                        VideoDecoder current = decoder;
                        if (current != null) current.submit(au, keyframe, codecId, frameId, timestampMs);
                    },
                    message -> runOnUiThread(() -> {
                        if (running) statusText.setText(message);
                    }));
            receiver = r;
            if (!r.start(group, port)) throw new java.io.IOException("接收启动失败");
            lastStatsMs = SystemClock.elapsedRealtime();
            lastDecodedFrames = 0;
            uiHandler.removeCallbacks(statsRunnable);
            uiHandler.postDelayed(statsRunnable, 500);
        } catch (Exception e) {
            stopReceiving();
            infoText.setText("启动失败: " + e.getMessage());
            statusText.setText("连接失败");
        }
    }

    private void stopReceiving() {
        running = false;
        pendingStart = false;
        uiHandler.removeCallbacks(statsRunnable);
        ReceiverEngine r = receiver;
        receiver = null;
        if (r != null) r.stop();
        VideoDecoder d = decoder;
        decoder = null;
        if (d != null) d.stop();
        releaseMulticastLock();
        setRunningUi(false);
        statusText.setText("已停止");
        infoText.setText("已停止，可修改参数后重新开始观看");
    }

    private void setRunningUi(boolean active) {
        overlayVisible = true;
        topBar.setVisibility(View.VISIBLE);
        controlPanel.setVisibility(active ? View.GONE : View.VISIBLE);
        statsText.setVisibility(active ? View.VISIBLE : View.GONE);
        toggleButton.setText(active ? R.string.stop_watch : R.string.start_watch);
        toggleButton.setTextColor(getColor(active ? R.color.error : R.color.primary));
        settingsButton.setVisibility(active ? View.GONE : View.VISIBLE);
        if (!active && statusText != null) statusText.setText(R.string.connecting);
    }

    private void onVideoTap() {
        if (running) {
            setOverlayVisible(!overlayVisible);
        } else if (topBar.getVisibility() != View.VISIBLE) {
            topBar.setVisibility(View.VISIBLE);
        }
    }

    private void setOverlayVisible(boolean visible) {
        overlayVisible = visible;
        if (!running) {
            topBar.setVisibility(View.VISIBLE);
            statsText.setVisibility(View.GONE);
            return;
        }
        topBar.setVisibility(visible ? View.VISIBLE : View.GONE);
        statsText.setVisibility(visible ? View.VISIBLE : View.GONE);
    }

    private void releaseVideoSurface() {
        if (videoOutputSurface != null) {
            try {
                videoOutputSurface.release();
            } catch (Exception ignored) {
            }
            videoOutputSurface = null;
        }
    }

    private void updateStats() {
        VideoDecoder d = decoder;
        ReceiverEngine r = receiver;
        if (d == null || r == null) return;
        long now = SystemClock.elapsedRealtime();
        long decoded = d.getDecodedFrames();
        if (firstStatsSample) {
            firstStatsSample = false;
            currentFps = 0;
        } else if (now > lastStatsMs) {
            double sample = (decoded - lastDecodedFrames) * 1000.0 / (now - lastStatsMs);
            currentFps = currentFps * 0.5 + sample * 0.5;
        }
        lastStatsMs = now;
        lastDecodedFrames = decoded;

        ReceiverEngine.Stats s = r.stats();
        int w = d.getVideoWidth();
        int h = d.getVideoHeight();
        StringBuilder sb = new StringBuilder();
        if (w > 0 && h > 0) sb.append(w).append("×").append(h).append(" · ");
        String name = d.getCodecName();
        sb.append(name == null || name.isEmpty() ? "等待解码器" : name);
        sb.append(" · ").append(String.format(Locale.US, "%.1f fps", currentFps));
        sb.append(" · 丢帧 ").append(s.drops);
        if (s.receiverFramesDropped > 0) sb.append(" · 队列 ").append(s.receiverFramesDropped);
        if (d.getQueueDrops() > 0) sb.append("/").append(d.getQueueDrops());
        if (s.recovered > 0) sb.append(" · FEC恢复 ").append(s.recovered);
        statsText.setText(sb.toString());
        String err = d.getLastError();
        if (err != null && !err.isEmpty()) statusText.setText(err);
    }

    private void acquireMulticastLock() {
        if (multicastLock != null && multicastLock.isHeld()) return;
        try {
            WifiManager wm = (WifiManager) getApplicationContext()
                    .getSystemService(Context.WIFI_SERVICE);
            if (wm != null) {
                multicastLock = wm.createMulticastLock("mutscrshare-multicast");
                multicastLock.setReferenceCounted(false);
                multicastLock.acquire();
            }
        } catch (Exception ignored) {
        }
    }

    private void releaseMulticastLock() {
        try {
            if (multicastLock != null && multicastLock.isHeld()) multicastLock.release();
        } catch (Exception ignored) {
        }
        multicastLock = null;
    }

    private void hideKeyboard() {
        try {
            InputMethodManager imm = (InputMethodManager) getSystemService(Context.INPUT_METHOD_SERVICE);
            if (imm != null) imm.hideSoftInputFromWindow(groupEdit.getWindowToken(), 0);
        } catch (Exception ignored) {
        }
        groupEdit.clearFocus();
        portEdit.clearFocus();
    }

    // VideoDecoder.Listener callbacks are invoked on the decoder thread.
    @Override
    public void onCodecReady(String name, String codecLabel) {
        runOnUiThread(() -> {
            if (running) statusText.setText("正在解码 " + codecLabel + " · " + name);
        });
    }

    @Override
    public void onVideoFormat(int width, int height) {
        runOnUiThread(() -> {
            if (running) {
                videoSurface.setVideoSize(width, height);
                if (!initialZoomApplied && pendingInitialZoom > 1.0f) {
                    videoSurface.setZoom(pendingInitialZoom);
                    initialZoomApplied = true;
                }
            }
        });
    }

    @Override
    public void onDecoderError(String message) {
        runOnUiThread(() -> {
            if (running) statusText.setText(message);
        });
    }

    @Override
    public void onNeedKeyframe() {
        ReceiverEngine r = receiver;
        if (r != null) r.requestKeyframe(true);
    }

    @Override
    public void onBackPressed() {
        if (running) {
            stopReceiving();
        } else {
            super.onBackPressed();
        }
    }

    @Override
    protected void onDestroy() {
        stopReceiving();
        releaseVideoSurface();
        uiHandler.removeCallbacksAndMessages(null);
        super.onDestroy();
    }
}
