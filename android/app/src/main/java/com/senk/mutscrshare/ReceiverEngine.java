package com.senk.mutscrshare;

import java.io.IOException;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.MulticastSocket;
import java.net.NetworkInterface;
import java.net.SocketException;
import java.net.SocketTimeoutException;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Multicast receiver + Reed-Solomon FEC reassembly, ported from the desktop
 * MulticastReceiver. Frames are delivered in decode order on the receiver
 * thread; the sink must be non-blocking.
 */
final class ReceiverEngine {
    interface FrameSink {
        void onFrame(byte[] au, boolean keyframe, int codec, long frameId, long timestampMs);
    }

    interface StatusSink {
        void onMessage(String msg);
    }

    static final class Stats {
        long packets;
        long recovered;
        long frames;
        long drops;
        long receiverFramesDropped;
    }

    private static final int BLOCK_TIMEOUT_MS = 500;
    private static final int FRAME_TIMEOUT_MS = 1500;
    private static final int SWEEP_INTERVAL_MS = 25;
    private static final int MAX_SYMBOLS = 60000;

    private final FrameSink frameSink;
    private final StatusSink statusSink;
    private volatile boolean running;
    private volatile InetAddress sender;
    private volatile int ctrlPort;
    private volatile long packetsReceived;
    private volatile long symbolsRecovered;
    private volatile long framesDelivered;
    private volatile long drops;
    private volatile long receiverFramesDropped;

    private MulticastSocket socket;
    private DatagramSocket controlSocket;
    private Thread thread;
    private long lastSweepMs;
    private long lastKeyReqMs;
    private long lastJoinReqMs;
    private final Object controlLock = new Object();
    private final AtomicBoolean lossEvent = new AtomicBoolean(false);

    private final HashMap<Integer, BlockState> blocks = new HashMap<>();
    private final HashMap<Long, FrameState> frames = new HashMap<>();
    private final HashMap<Integer, Boolean> completedBlocks = new HashMap<>();
    private final ArrayDeque<Integer> completedOrder = new ArrayDeque<>();
    private final HashMap<Integer, ReedSolomon> rsCache = new HashMap<>();

    private boolean synced;
    private long lastDeliveredFrameId = -1;
    private long lastDeliveredMs;
    private long newestAssembledFrameId;
    private long sessionId;

    ReceiverEngine(FrameSink frameSink, StatusSink statusSink) {
        this.frameSink = frameSink;
        this.statusSink = statusSink;
    }

    boolean start(InetAddress group, int port) throws IOException {
        if (running) return true;
        if (!group.isMulticastAddress() || !(group instanceof java.net.Inet4Address)) {
            throw new IOException("组播地址必须是 IPv4 组播地址");
        }
        MulticastSocket ms = new MulticastSocket(null);
        try {
            ms.setReuseAddress(true);
            ms.bind(new InetSocketAddress(port));
            try {
                ms.setReceiveBufferSize(8 * 1024 * 1024);
            } catch (SocketException ignored) {
            }
            ms.setSoTimeout(5);
            ms.setTimeToLive(64);

            int joined = 0;
            List<String> joinedNames = new ArrayList<>();
            for (NetworkInterface nif : Collections.list(NetworkInterface.getNetworkInterfaces())) {
                if (!nif.isUp() || nif.isLoopback()) continue;
                boolean ipv4 = false;
                for (InetAddress addr : Collections.list(nif.getInetAddresses())) {
                    if (addr instanceof java.net.Inet4Address && !addr.isLoopbackAddress()) {
                        ipv4 = true;
                        break;
                    }
                }
                if (!ipv4) continue;
                try {
                    ms.joinGroup(new InetSocketAddress(group, port), nif);
                    joined++;
                    joinedNames.add(nif.getName());
                } catch (IOException ignored) {
                    // Cellular/other interfaces may reject multicast membership.
                }
            }
            if (joined == 0) throw new IOException("没有可加入组播的网络接口");

            DatagramSocket cs = new DatagramSocket();
            cs.setSoTimeout(5);

            socket = ms;
            controlSocket = cs;
            sender = null;
            ctrlPort = port > 0 && port < 65535 ? port + 1 : 0;
            packetsReceived = 0;
            symbolsRecovered = 0;
            framesDelivered = 0;
            drops = 0;
            receiverFramesDropped = 0;
            lossEvent.set(false);
            resetAssemblyState();
            lastKeyReqMs = 0;
            lastJoinReqMs = 0;
            lastSweepMs = nowMs();
            running = true;
            if (statusSink != null) {
                statusSink.onMessage("已加入组播 " + group.getHostAddress() + ":" + port +
                        "，接口 " + String.join(",", joinedNames) + "，等待关键帧...");
            }
            thread = new Thread(this::receiveLoop, "mutscrshare-receiver");
            thread.start();
            return true;
        } catch (IOException | RuntimeException e) {
            try { ms.close(); } catch (Exception ignored) {}
            throw e;
        }
    }

    void stop() {
        running = false;
        if (socket != null) {
            try { socket.close(); } catch (Exception ignored) {}
        }
        if (controlSocket != null) {
            try { controlSocket.close(); } catch (Exception ignored) {}
        }
        Thread t = thread;
        if (t != null && t != Thread.currentThread()) {
            try { t.join(1500); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
        }
        socket = null;
        controlSocket = null;
        thread = null;
        synchronized (frames) {
            blocks.clear();
            frames.clear();
            completedBlocks.clear();
            completedOrder.clear();
        }
    }

    Stats stats() {
        Stats s = new Stats();
        s.packets = packetsReceived;
        s.recovered = symbolsRecovered;
        s.frames = framesDelivered;
        s.drops = drops;
        s.receiverFramesDropped = receiverFramesDropped;
        return s;
    }

    void requestKeyframe(boolean force) {
        sendKeyframeRequest(force);
    }

    void notifyFrameDroppedByDecoder() {
        receiverFramesDropped++;
        sendKeyframeRequest(true);
    }

    /** Test hook: feed one datagram without a socket (JVM unit test). */
    void injectDatagramForTest(byte[] datagram) {
        handleDatagram(datagram, datagram.length);
    }

    private void receiveLoop() {
        byte[] buf = new byte[2048];
        while (running) {
            boolean got = false;
            try {
                DatagramPacket p = new DatagramPacket(buf, buf.length);
                socket.receive(p);
                got = true;
                InetAddress from = p.getAddress();
                if (from != null && (sender == null || !sender.equals(from))) {
                    sender = from;
                    lastKeyReqMs = 0;
                    lastJoinReqMs = 0;
                    if (statusSink != null) statusSink.onMessage("收到来自 " + from.getHostAddress() + " 的画面数据");
                }
                handleDatagram(p.getData(), p.getLength());
            } catch (SocketTimeoutException ignored) {
            } catch (SocketException e) {
                if (running && statusSink != null) statusSink.onMessage("组播接收停止: " + e.getMessage());
                break;
            } catch (Exception e) {
                // Malformed datagrams or decoder-adjacent races must not kill the receiver.
            }
            long now = nowMs();
            if (now - lastSweepMs >= SWEEP_INTERVAL_MS) {
                lastSweepMs = now;
                sweep(now);
            }
            boolean wantKey = lossEvent.getAndSet(false);
            if (sender != null && !wantKey) {
                boolean waitingForFirstKey = !synced;
                if (waitingForFirstKey && now - lastJoinReqMs >= 500) {
                    wantKey = true;
                    lastJoinReqMs = now;
                }
            }
            if (wantKey) sendKeyframeRequest(false);
            if (!got) {
                try { Thread.sleep(1); } catch (InterruptedException e) { Thread.currentThread().interrupt(); break; }
            }
        }
    }

    private void sendKeyframeRequest(boolean force) {
        DatagramSocket cs = controlSocket;
        InetAddress srv = sender;
        int port = ctrlPort;
        if (!running || cs == null || srv == null || port <= 0) return;
        synchronized (controlLock) {
            long now = nowMs();
            if (!force && now - lastKeyReqMs < 100) return;
            lastKeyReqMs = now;
            byte[] msg = new byte[] {
                    0x4D, 0x53, 1, 0, 0, 0, 0, 0 // magic 0x534D, RequestKeyframe
            };
            try {
                cs.send(new DatagramPacket(msg, msg.length, srv, port));
            } catch (IOException ignored) {
            }
        }
    }

    private void handleDatagram(byte[] data, int length) {
        if (length < PacketHeader.DATAGRAM_SIZE) return;
        PacketHeader h = PacketHeader.parse(data, length);
        if (h == null) return;
        if (h.k <= 0 || h.k + h.r > 255) return;
        if (h.frameLen <= 0 || h.frameLen > PacketHeader.MAX_FRAME_BYTES) return;
        if (h.type == PacketHeader.TYPE_DATA) {
            if (h.blockIdx >= h.k) return;
            packetsReceived++;
            handleData(h, data);
        } else if (h.type == PacketHeader.TYPE_PARITY) {
            if (h.r == 0 || h.blockIdx >= h.r) return;
            packetsReceived++;
            handleParity(h, data);
        }
    }

    private static int expectedSymbols(long frameLen) {
        if (frameLen <= 0 || frameLen > PacketHeader.MAX_FRAME_BYTES) return -1;
        long n = (frameLen + PacketHeader.SYMBOL_SIZE - 1) / PacketHeader.SYMBOL_SIZE;
        return n > 0 && n <= MAX_SYMBOLS ? (int) n : -1;
    }

    private void resetAssemblyState() {
        blocks.clear();
        frames.clear();
        completedBlocks.clear();
        completedOrder.clear();
        synced = false;
        lastDeliveredFrameId = -1;
        newestAssembledFrameId = 0;
        sessionId = 0;
        lossEvent.set(false);
    }

    private void rememberCompletedBlock(int id) {
        if (completedBlocks.put(id, Boolean.TRUE) != null) return;
        completedOrder.addLast(id);
        while (completedOrder.size() > 4096) {
            Integer old = completedOrder.removeFirst();
            completedBlocks.remove(old);
        }
    }

    private boolean resetForNewStreamIfNeeded(PacketHeader h) {
        long sid = h.sessionId;
        if (sid != 0) {
            if (sessionId != 0 && sid != sessionId) {
                resetAssemblyState();
                sessionId = sid;
                return true;
            }
            if (sessionId == 0) sessionId = sid;
            return !(synced && h.frameId <= lastDeliveredFrameId);
        }
        if (!synced || h.frameId > lastDeliveredFrameId) return true;
        if (!h.isKeyframe()) return false;
        if (nowMs() - lastDeliveredMs < 500) return false;
        resetAssemblyState();
        return true;
    }

    private FrameState frameFor(PacketHeader h) {
        int expected = expectedSymbols(h.frameLen);
        if (expected < 0) return null;
        FrameState f = frames.get(h.frameId);
        if (f == null) {
            f = new FrameState();
            f.frameId = h.frameId;
            f.frameLen = h.frameLen;
            f.tsMs = h.timestampMs;
            f.keyframe = h.isKeyframe();
            f.codec = h.codec;
            f.firstMs = nowMs();
            f.have = new boolean[expected];
            f.sym = new byte[expected][];
            frames.put(h.frameId, f);
            if (h.frameId > newestAssembledFrameId) newestAssembledFrameId = h.frameId;
        } else {
            if (f.frameLen != h.frameLen) return null;
            if (h.isKeyframe()) f.keyframe = true;
        }
        return f;
    }

    private void handleData(PacketHeader h, byte[] datagram) {
        if (!resetForNewStreamIfNeeded(h)) return;
        if (h.frameSymbol < h.blockIdx) return;
        long base = (long) h.frameSymbol - h.blockIdx;
        if (base + h.k > MAX_SYMBOLS) return;
        int expected = expectedSymbols(h.frameLen);
        if (expected < 0 || h.frameSymbol >= expected) return;

        int bid = h.blockId;
        BlockState blk = blocks.get(bid);
        if (blk == null && completedBlocks.containsKey(bid)) return;
        if (blk != null) {
            if (blk.finalized || blk.frameId != h.frameId || blk.k != h.k || blk.r != h.r ||
                    blk.baseFrameSym != (int) base ||
                    blk.baseFrameSym + h.blockIdx != h.frameSymbol) return;
        }
        if (!addSymbolToFrame(h, datagram)) return;

        if (blk == null) {
            blk = new BlockState();
            blk.id = bid;
            blk.frameId = h.frameId;
            blk.baseFrameSym = (int) base;
            blk.k = h.k;
            blk.r = h.r;
            blk.firstMs = nowMs();
            blk.haveData = new boolean[h.k];
            blk.data = new byte[h.k][];
            blk.haveParity = new boolean[h.r];
            blk.parity = new byte[h.r][];
            blk.frameSymPos = new int[h.k];
            blocks.put(bid, blk);
        }
        int d = h.blockIdx;
        if (d < blk.k && !blk.haveData[d]) {
            blk.haveData[d] = true;
            byte[] sym = new byte[PacketHeader.SYMBOL_SIZE];
            System.arraycopy(datagram, PacketHeader.HEADER_SIZE, sym, 0, PacketHeader.SYMBOL_SIZE);
            blk.data[d] = sym;
            blk.frameSymPos[d] = h.frameSymbol;
        }
        finalizeBlock(blk);
    }

    private boolean addSymbolToFrame(PacketHeader h, byte[] datagram) {
        int expected = expectedSymbols(h.frameLen);
        if (expected < 0 || h.frameSymbol >= expected) return false;
        FrameState f = frameFor(h);
        if (f == null) return false;
        if (f.have[h.frameSymbol]) return false;
        byte[] sym = new byte[PacketHeader.SYMBOL_SIZE];
        System.arraycopy(datagram, PacketHeader.HEADER_SIZE, sym, 0, PacketHeader.SYMBOL_SIZE);
        f.have[h.frameSymbol] = true;
        f.sym[h.frameSymbol] = sym;
        for (boolean b : f.have) {
            if (!b) return true;
        }
        deliverFrame(f);
        return true;
    }

    private void handleParity(PacketHeader h, byte[] datagram) {
        if (!resetForNewStreamIfNeeded(h)) return;
        int expected = expectedSymbols(h.frameLen);
        if (expected < 0 || h.frameSymbol >= expected) return;
        if ((long) h.frameSymbol + h.k > MAX_SYMBOLS) return;

        int bid = h.blockId;
        BlockState blk = blocks.get(bid);
        if (blk == null && completedBlocks.containsKey(bid)) return;
        if (blk != null) {
            if (blk.finalized || blk.frameId != h.frameId || blk.k != h.k || blk.r != h.r ||
                    blk.baseFrameSym != h.frameSymbol) return;
        }
        if (frameFor(h) == null) return;
        if (blk == null) {
            blk = new BlockState();
            blk.id = bid;
            blk.frameId = h.frameId;
            blk.baseFrameSym = h.frameSymbol;
            blk.k = h.k;
            blk.r = h.r;
            blk.firstMs = nowMs();
            blk.haveData = new boolean[h.k];
            blk.data = new byte[h.k][];
            blk.haveParity = new boolean[h.r];
            blk.parity = new byte[h.r][];
            blk.frameSymPos = new int[h.k];
            blocks.put(bid, blk);
        }
        if (h.blockIdx >= blk.r) return;
        if (!blk.haveParity[h.blockIdx]) {
            blk.haveParity[h.blockIdx] = true;
            byte[] sym = new byte[PacketHeader.SYMBOL_SIZE];
            System.arraycopy(datagram, PacketHeader.HEADER_SIZE, sym, 0, PacketHeader.SYMBOL_SIZE);
            blk.parity[h.blockIdx] = sym;
        }
        finalizeBlock(blk);
    }

    private ReedSolomon rsFor(int k, int r) {
        int key = (k << 8) | (r & 0xFF);
        ReedSolomon rs = rsCache.get(key);
        if (rs == null) {
            rs = new ReedSolomon(k, r);
            rsCache.put(key, rs);
        }
        return rs;
    }

    private void finalizeBlock(BlockState b) {
        if (b.finalized) return;
        int haveData = 0;
        for (boolean v : b.haveData) if (v) haveData++;
        int missing = b.k - haveData;
        if (missing == 0) {
            for (int d = 0; d < b.k; d++) {
                if (b.haveData[d] && b.data[d] != null) {
                    insertSymbol(b.frameId, b.frameSymPos[d], b.data[d]);
                }
            }
            b.finalized = true;
            rememberCompletedBlock(b.id);
            blocks.remove(b.id);
            return;
        }
        int haveParity = 0;
        for (boolean v : b.haveParity) if (v) haveParity++;
        if (haveParity >= missing) {
            byte[][] outData = new byte[b.k][PacketHeader.SYMBOL_SIZE];
            boolean ok = rsFor(b.k, b.r).recover(b.data, b.haveData, b.parity, b.haveParity, outData);
            int base = b.baseFrameSym;
            if (ok && base + b.k <= MAX_SYMBOLS) {
                for (int d = 0; d < b.k; d++) {
                    if (!b.haveData[d]) {
                        symbolsRecovered++;
                        insertSymbol(b.frameId, base + d, outData[d]);
                    }
                }
            } else {
                lossEvent.set(true);
            }
            b.finalized = true;
            rememberCompletedBlock(b.id);
            blocks.remove(b.id);
        }
    }

    private void insertSymbol(long frameId, int frameSymbol, byte[] padded) {
        FrameState f = frames.get(frameId);
        if (f == null) return;
        int expected = expectedSymbols(f.frameLen);
        if (expected < 0 || frameSymbol < 0 || frameSymbol >= expected) return;
        if (f.have[frameSymbol]) return;
        byte[] sym = new byte[PacketHeader.SYMBOL_SIZE];
        System.arraycopy(padded, 0, sym, 0, PacketHeader.SYMBOL_SIZE);
        f.have[frameSymbol] = true;
        f.sym[frameSymbol] = sym;
        for (boolean b : f.have) {
            if (!b) return;
        }
        deliverFrame(f);
    }

    private static boolean allHave(FrameState f) {
        for (boolean b : f.have) if (!b) return false;
        return true;
    }

    private void deliverFrame(FrameState f) {
        if (f.delivered) return;
        boolean deliver = (!synced && f.keyframe) ||
                (synced && f.frameId == lastDeliveredFrameId + 1) ||
                (synced && f.keyframe);
        if (!deliver) return;
        deliverEligible(f);
        while (synced) {
            FrameState next = frames.get(lastDeliveredFrameId + 1);
            if (next == null || !allHave(next)) break;
            deliverEligible(next);
        }
    }

    private void deliverEligible(FrameState f) {
        long id = f.frameId;
        boolean firstSync = !synced;
        if (f.keyframe) {
            Iterator<Map.Entry<Long, FrameState>> it = frames.entrySet().iterator();
            while (it.hasNext()) {
                Map.Entry<Long, FrameState> e = it.next();
                if (e.getValue().frameId < id) {
                    if (!firstSync) drops++;
                    it.remove();
                }
            }
            synced = true;
        }
        int expected = expectedSymbols(f.frameLen);
        if (expected < 0) {
            frames.remove(id);
            return;
        }
        int total = (int) f.frameLen;
        byte[] au = new byte[total];
        for (int i = 0; i < expected; i++) {
            int take = Math.min(PacketHeader.SYMBOL_SIZE, total - i * PacketHeader.SYMBOL_SIZE);
            System.arraycopy(f.sym[i], 0, au, i * PacketHeader.SYMBOL_SIZE, take);
        }
        f.delivered = true;
        long now = nowMs();
        lastDeliveredFrameId = id;
        lastDeliveredMs = now;
        framesDelivered++;
        frames.remove(id);
        frameSink.onFrame(au, f.keyframe, f.codec, id, f.tsMs);
    }

    private void sweep(long now) {
        List<Integer> timedOut = new ArrayList<>();
        for (BlockState b : blocks.values()) {
            if (!b.finalized && now - b.firstMs > BLOCK_TIMEOUT_MS) timedOut.add(b.id);
        }
        for (int id : timedOut) {
            BlockState b = blocks.remove(id);
            if (b == null) continue;
            int haveData = 0;
            for (boolean v : b.haveData) if (v) haveData++;
            int haveParity = 0;
            for (boolean v : b.haveParity) if (v) haveParity++;
            rememberCompletedBlock(id);
            if (haveData == b.k || haveParity >= b.k - haveData) {
                finalizeBlock(b);
            } else {
                lossEvent.set(true);
            }
        }
        Iterator<Map.Entry<Long, FrameState>> it = frames.entrySet().iterator();
        while (it.hasNext()) {
            FrameState f = it.next().getValue();
            if (now - f.firstMs > FRAME_TIMEOUT_MS) {
                drops++;
                lossEvent.set(true);
                it.remove();
            }
        }
    }

    private static long nowMs() {
        return System.nanoTime() / 1_000_000L;
    }

    private static final class BlockState {
        int id;
        long frameId;
        int baseFrameSym;
        int k;
        int r;
        boolean finalized;
        long firstMs;
        boolean[] haveData;
        byte[][] data;
        boolean[] haveParity;
        byte[][] parity;
        int[] frameSymPos;
    }

    private static final class FrameState {
        long frameId;
        long frameLen;
        long tsMs;
        boolean keyframe;
        boolean delivered;
        int codec;
        long firstMs;
        boolean[] have;
        byte[][] sym;
    }
}
