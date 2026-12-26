package com.senk.mutscrshare;

import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.os.Build;
import android.view.Surface;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicLong;

/** MediaCodec H.264/HEVC/AV1 decoder rendering directly to a Surface. */
final class VideoDecoder {
    interface Listener {
        void onCodecReady(String name, String codecName);
        void onVideoFormat(int width, int height);
        void onDecoderError(String message);
        void onNeedKeyframe();
    }

    private static final int MAX_QUEUE = 8;
    private final Surface surface;
    private final Listener listener;
    private final ArrayBlockingQueue<Frame> queue = new ArrayBlockingQueue<>(MAX_QUEUE);
    private final AtomicLong queueDrops = new AtomicLong();
    private volatile boolean running;
    private Thread thread;
    private MediaCodec codec;
    private int currentCodec = -1;
    private int videoWidth;
    private int videoHeight;
    private volatile String codecName = "";
    private volatile long decodedFrames;
    private volatile boolean waitingKeyframe = true;
    private String lastError = "";

    VideoDecoder(Surface surface, Listener listener) {
        this.surface = surface;
        this.listener = listener;
    }

    void start() {
        if (running) return;
        running = true;
        thread = new Thread(this::decodeLoop, "mutscrshare-decoder");
        thread.start();
    }

    void stop() {
        running = false;
        Thread t = thread;
        if (t != null) {
            t.interrupt();
            try {
                t.join(1500);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
        thread = null;
        queue.clear();
    }

    long getDecodedFrames() {
        return decodedFrames;
    }

    long getQueueDrops() {
        return queueDrops.get();
    }

    String getCodecName() {
        return codecName;
    }

    int getVideoWidth() {
        return videoWidth;
    }

    int getVideoHeight() {
        return videoHeight;
    }

    String getLastError() {
        return lastError;
    }

    void submit(byte[] au, boolean keyframe, int codecId, long frameId, long timestampMs) {
        if (!running) return;
        if (waitingKeyframe && !keyframe) {
            queueDrops.incrementAndGet();
            return;
        }
        if (keyframe) {
            queue.clear();
            waitingKeyframe = false;
        }
        Frame frame = new Frame(au, keyframe, codecId);
        if (!queue.offer(frame)) {
            Frame old = queue.poll();
            if (old != null) queueDrops.incrementAndGet();
            if (!queue.offer(frame)) {
                queueDrops.incrementAndGet();
                waitingKeyframe = true;
                listener.onNeedKeyframe();
            }
        }
    }

    private void decodeLoop() {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        Frame pending = null;
        try {
            while (running) {
                try {
                    if (pending == null) pending = queue.poll(2, TimeUnit.MILLISECONDS);
                    if (codec != null) drainOutput(info);
                    if (pending == null) continue;

                    if (currentCodec != pending.codec) {
                        if (codec != null) releaseCodec();
                        if (!pending.keyframe) {
                            waitingKeyframe = true;
                            pending = null;
                            continue;
                        }
                        openCodec(pending);
                    }
                    if (!running || codec == null) {
                        pending = null;
                        continue;
                    }
                    int inIdx = codec.dequeueInputBuffer(0);
                    if (inIdx >= 0) {
                        ByteBuffer in = codec.getInputBuffer(inIdx);
                        if (in == null || in.capacity() < pending.data.length) {
                            failDecoder("输入缓冲不足: " + (in == null ? 0 : in.capacity()) +
                                    " < " + pending.data.length);
                            pending = null;
                            continue;
                        }
                        in.clear();
                        in.put(pending.data);
                        int flags = pending.keyframe ? MediaCodec.BUFFER_FLAG_KEY_FRAME : 0;
                        codec.queueInputBuffer(inIdx, 0, pending.data.length,
                                System.nanoTime() / 1000L, flags);
                        pending = null;
                    }
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    break;
                } catch (Exception e) {
                    failDecoder("解码异常: " + e);
                    pending = null;
                }
            }
        } finally {
            if (codec != null) releaseCodec();
            waitingKeyframe = true;
        }
    }

    private void drainOutput(MediaCodec.BufferInfo info) {
        if (codec == null) return;
        try {
            while (true) {
                int out = codec.dequeueOutputBuffer(info, 0);
                if (out >= 0) {
                    boolean render = info.size > 0;
                    codec.releaseOutputBuffer(out, render);
                    if (render) decodedFrames++;
                } else if (out == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    MediaFormat fmt = codec.getOutputFormat();
                    applyOutputFormat(fmt);
                } else if (out == MediaCodec.INFO_TRY_AGAIN_LATER ||
                        out == MediaCodec.INFO_OUTPUT_BUFFERS_CHANGED) {
                    break;
                } else {
                    break;
                }
            }
        } catch (Exception e) {
            failDecoder("输出异常: " + e);
        }
    }

    private void applyOutputFormat(MediaFormat fmt) {
        int w = fmt.getInteger(MediaFormat.KEY_WIDTH, 0);
        int h = fmt.getInteger(MediaFormat.KEY_HEIGHT, 0);
        int actualW = w;
        int actualH = h;
        // Crop values from MediaCodec are rectangle coordinates (inclusive),
        // not amounts to subtract from width/height.
        if (fmt.containsKey(MediaFormat.KEY_CROP_LEFT) && fmt.containsKey(MediaFormat.KEY_CROP_RIGHT) &&
                fmt.containsKey(MediaFormat.KEY_CROP_TOP) && fmt.containsKey(MediaFormat.KEY_CROP_BOTTOM)) {
            int cropL = fmt.getInteger(MediaFormat.KEY_CROP_LEFT);
            int cropR = fmt.getInteger(MediaFormat.KEY_CROP_RIGHT);
            int cropT = fmt.getInteger(MediaFormat.KEY_CROP_TOP);
            int cropB = fmt.getInteger(MediaFormat.KEY_CROP_BOTTOM);
            int cropW = cropR - cropL + 1;
            int cropH = cropB - cropT + 1;
            if (cropW > 0) actualW = cropW;
            if (cropH > 0) actualH = cropH;
        }
        if (actualW > 0 && actualH > 0) {
            videoWidth = actualW;
            videoHeight = actualH;
            listener.onVideoFormat(actualW, actualH);
        }
    }

    private void openCodec(Frame first) {
        String mime = mimeFor(first.codec);
        if (mime == null) {
            failDecoder("不支持的视频编码: " + first.codec);
            return;
        }
        MediaCodec c = null;
        String usedName = null;
        String defaultName = null;
        for (String candidate : decoderCandidates(mime)) {
            try {
                MediaCodec candidateCodec = candidate == null
                        ? MediaCodec.createDecoderByType(mime)
                        : MediaCodec.createByCodecName(candidate);
                MediaFormat fmt = buildFormat(mime, first);
                candidateCodec.configure(fmt, surface, null, 0);
                candidateCodec.start();
                c = candidateCodec;
                usedName = candidate != null ? candidate : mime;
                break;
            } catch (Exception e) {
                defaultName = e.toString();
            }
        }
        if (c == null) {
            failDecoder("打开解码器失败: " + mime + " " + (defaultName == null ? "" : defaultName));
            return;
        }
        codec = c;
        currentCodec = first.codec;
        codecName = usedName;
        lastError = "";
        waitingKeyframe = false;
        queueDrops.set(0);
        listener.onCodecReady(usedName, codecLabel(first.codec));
    }

    private MediaFormat buildFormat(String mime, Frame first) {
        MediaFormat fmt = MediaFormat.createVideoFormat(mime, 1920, 1080);
        fmt.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 2 * 1024 * 1024);
        // The stream carries Annex-B access units. Supplying the matching
        // parameter sets as codec-specific data improves decoder compatibility;
        // the keyframe itself still contains them in-band.
        try {
            if (first.codec == PacketHeader.CODEC_H264) {
                byte[] sps = null, pps = null;
                for (byte[] nal : splitAnnexB(first.data)) {
                    if (nal.length == 0) continue;
                    int type = nal[0] & 0x1F;
                    if (type == 7) sps = withStartCode(nal);
                    else if (type == 8) pps = withStartCode(nal);
                }
                if (sps != null && pps != null) {
                    fmt.setByteBuffer("csd-0", ByteBuffer.wrap(sps));
                    fmt.setByteBuffer("csd-1", ByteBuffer.wrap(pps));
                }
            } else if (first.codec == PacketHeader.CODEC_HEVC) {
                byte[] vps = null, sps = null, pps = null;
                for (byte[] nal : splitAnnexB(first.data)) {
                    if (nal.length == 0) continue;
                    int type = (nal[0] >> 1) & 0x3F;
                    if (type == 32) vps = withStartCode(nal);
                    else if (type == 33) sps = withStartCode(nal);
                    else if (type == 34) pps = withStartCode(nal);
                }
                if (vps != null && sps != null && pps != null) {
                    ByteArrayOutputStream csd = new ByteArrayOutputStream();
                    csd.write(vps); csd.write(sps); csd.write(pps);
                    fmt.setByteBuffer("csd-0", ByteBuffer.wrap(csd.toByteArray()));
                }
            }
        } catch (Exception ignored) {
            // Falling back to in-band parameter sets is fine.
        }
        return fmt;
    }

    private static List<String> decoderCandidates(String mime) {
        List<String> names = new ArrayList<>();
        try {
            for (MediaCodecInfo info : new MediaCodecList(MediaCodecList.REGULAR_CODECS).getCodecInfos()) {
                if (info.isEncoder()) continue;
                boolean supports = false;
                for (String type : info.getSupportedTypes()) {
                    if (type.equalsIgnoreCase(mime)) {
                        supports = true;
                        break;
                    }
                }
                if (!supports) continue;
                String name = info.getName();
                if (name.contains("secure")) continue;
                if (name.toLowerCase().contains("low_latency") &&
                        !names.contains(name)) names.add(name);
            }
        } catch (Exception ignored) {
        }
        names.add(null); // framework default decoder for this MIME
        return names;
    }

    private static String mimeFor(int codecId) {
        switch (codecId) {
            case PacketHeader.CODEC_H264: return "video/avc";
            case PacketHeader.CODEC_HEVC: return "video/hevc";
            case PacketHeader.CODEC_AV1: return "video/av01";
            default: return null;
        }
    }

    private static String codecLabel(int codecId) {
        switch (codecId) {
            case PacketHeader.CODEC_H264: return "H.264";
            case PacketHeader.CODEC_HEVC: return "HEVC";
            case PacketHeader.CODEC_AV1: return "AV1";
            default: return "未知";
        }
    }

    private void failDecoder(String message) {
        lastError = message;
        listener.onDecoderError(message);
        if (codec != null) {
            try {
                releaseCodec();
            } catch (Exception ignored) {
            }
        }
        currentCodec = -1;
        waitingKeyframe = true;
        queue.clear();
        decodedFrames = 0;
        listener.onNeedKeyframe();
    }

    private void releaseCodec() {
        MediaCodec c = codec;
        codec = null;
        currentCodec = -1;
        if (c != null) {
            try {
                c.stop();
            } catch (Exception ignored) {
            }
            try {
                c.release();
            } catch (Exception ignored) {
            }
        }
    }

    /** Split an Annex-B access unit into NAL payloads without start codes. */
    private static List<byte[]> splitAnnexB(byte[] data) {
        List<byte[]> out = new ArrayList<>();
        int i = 0;
        int start = -1;
        while (i + 3 <= data.length) {
            int scLen = 0;
            if (data[i] == 0 && data[i + 1] == 0) {
                if (data[i + 2] == 1) scLen = 3;
                else if (i + 4 <= data.length && data[i + 2] == 0 && data[i + 3] == 1) scLen = 4;
            }
            if (scLen > 0) {
                if (start >= 0 && i > start) {
                    byte[] nal = new byte[i - start];
                    System.arraycopy(data, start, nal, 0, nal.length);
                    out.add(nal);
                }
                i += scLen;
                start = i;
            } else {
                i++;
            }
        }
        if (start >= 0 && start < data.length) {
            byte[] nal = new byte[data.length - start];
            System.arraycopy(data, start, nal, 0, nal.length);
            out.add(nal);
        }
        return out;
    }

    private static byte[] withStartCode(byte[] nal) {
        byte[] out = new byte[nal.length + 4];
        out[3] = 1;
        System.arraycopy(nal, 0, out, 4, nal.length);
        return out;
    }

    private static final class Frame {
        final byte[] data;
        final boolean keyframe;
        final int codec;

        Frame(byte[] data, boolean keyframe, int codec) {
            this.data = data;
            this.keyframe = keyframe;
            this.codec = codec;
        }
    }
}
