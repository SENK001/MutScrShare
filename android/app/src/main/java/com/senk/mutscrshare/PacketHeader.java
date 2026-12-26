package com.senk.mutscrshare;

/** Parser for the 36-byte little-endian MutScrShare datagram header. */
final class PacketHeader {
    static final int MAGIC = 0x3153534D; // "MSS1"
    static final int VERSION = 1;
    static final int HEADER_SIZE = 36;
    static final int DATAGRAM_SIZE = 1200;
    static final int SYMBOL_SIZE = DATAGRAM_SIZE - HEADER_SIZE;

    static final int TYPE_DATA = 0;
    static final int TYPE_PARITY = 1;
    static final int FLAG_KEYFRAME = 0x01;

    static final int CODEC_H264 = 0;
    static final int CODEC_HEVC = 1;
    static final int CODEC_AV1 = 2;

    static final long MAX_FRAME_BYTES = 60000L * SYMBOL_SIZE;

    long magic;
    int version;
    int type;
    int flags;
    int codec;
    long frameId;
    long timestampMs;
    long seq;
    int blockId;
    int frameSymbol;
    int k;
    int r;
    int blockIdx;
    int reserved1;
    long frameLen;
    int dataLen;
    int reserved2;
    long sessionId;

    static PacketHeader parse(byte[] data, int length) {
        if (length < HEADER_SIZE) return null;
        PacketHeader h = new PacketHeader();
        h.magic = get32(data, 0);
        h.version = data[4] & 0xFF;
        h.type = data[5] & 0xFF;
        h.flags = data[6] & 0xFF;
        h.codec = data[7] & 0xFF;
        h.frameId = get32(data, 8);
        h.timestampMs = get32(data, 12);
        h.seq = get32(data, 16);
        h.blockId = get16(data, 20);
        h.frameSymbol = get16(data, 22);
        h.k = data[24] & 0xFF;
        h.r = data[25] & 0xFF;
        h.blockIdx = data[26] & 0xFF;
        h.reserved1 = data[27] & 0xFF;
        h.frameLen = get32(data, 28);
        h.dataLen = get16(data, 32);
        h.reserved2 = get16(data, 34);
        h.sessionId = (h.reserved1 & 0xFFL) | ((long) h.reserved2 << 8);
        if (h.magic != MAGIC || h.version != VERSION) return null;
        return h;
    }

    boolean isKeyframe() {
        return (flags & FLAG_KEYFRAME) != 0;
    }

    private static long get32(byte[] b, int off) {
        return (b[off] & 0xFFL) | ((b[off + 1] & 0xFFL) << 8) |
                ((b[off + 2] & 0xFFL) << 16) | ((b[off + 3] & 0xFFL) << 24);
    }

    private static int get16(byte[] b, int off) {
        return (b[off] & 0xFF) | ((b[off + 1] & 0xFF) << 8);
    }
}
