package com.senk.mutscrshare;

/**
 * Systematic erasure Reed-Solomon over GF(2^8/0x11D), matching the desktop
 * receiver's Cauchy generator and recovery layout.
 */
final class ReedSolomon {
    static final int SYMBOL_SIZE = PacketHeader.SYMBOL_SIZE;

    private static final int[] EXP = new int[512];
    private static final int[] LOG = new int[256];
    private static final byte[][] MUL = new byte[256][256];

    static {
        int x = 1;
        for (int i = 0; i < 255; i++) {
            EXP[i] = x;
            x = ((x << 1) ^ ((x & 0x80) != 0 ? 0x1D : 0)) & 0xFF;
        }
        for (int i = 255; i < 512; i++) EXP[i] = EXP[i - 255];
        for (int i = 0; i < 255; i++) LOG[EXP[i]] = i;
        for (int a = 0; a < 256; a++) {
            for (int b = 0; b < 256; b++) {
                MUL[a][b] = (byte) (a == 0 || b == 0 ? 0 : EXP[LOG[a] + LOG[b]]);
            }
        }
    }

    private final int k;
    private final int r;
    private final int[][] gen;

    ReedSolomon(int dataCount, int parityCount) {
        k = dataCount;
        r = parityCount;
        if (k <= 0 || r < 0 || k + r > 255) {
            throw new IllegalArgumentException("invalid FEC shape " + k + "/" + r);
        }
        gen = new int[r][k];
        for (int i = 0; i < r; i++) {
            for (int c = 0; c < k; c++) {
                gen[i][c] = inv((i ^ (r + c)) & 0xFF);
            }
        }
    }

    /** Encode parity symbols (used by the JVM self-test and symmetry with C++). */
    void encode(byte[][] data, byte[][] parity) {
        if (data.length != k || parity.length != r) throw new IllegalArgumentException("bad shape");
        for (int i = 0; i < r; i++) {
            java.util.Arrays.fill(parity[i], (byte) 0);
            for (int c = 0; c < k; c++) {
                int g = gen[i][c];
                if (g != 0) xorScaled(parity[i], data[c], MUL[g]);
            }
        }
    }

    boolean recover(byte[][] data, boolean[] presentData, byte[][] parity,
                    boolean[] presentParity, byte[][] outData) {
        if (data.length != k || presentData.length != k ||
                parity.length != r || presentParity.length != r) return false;

        int[] lost = new int[k];
        int m = 0;
        for (int c = 0; c < k; c++) {
            if (presentData[c] && data[c] != null && data[c].length == SYMBOL_SIZE) {
                System.arraycopy(data[c], 0, outData[c], 0, SYMBOL_SIZE);
            } else {
                lost[m++] = c;
                java.util.Arrays.fill(outData[c], (byte) 0);
            }
        }
        if (m == 0) return true;

        int[] rows = new int[r];
        int rowCount = 0;
        for (int i = 0; i < r; i++) {
            if (presentParity[i] && parity[i] != null && parity[i].length == SYMBOL_SIZE) {
                rows[rowCount++] = i;
            }
        }
        if (rowCount < m) return false;

        int[][] a = new int[m][m];
        for (int t = 0; t < m; t++)
            for (int j = 0; j < m; j++)
                a[t][j] = gen[rows[t]][lost[j]];
        int[][] invA = invertMatrix(a);
        if (invA == null) return false;

        byte[][] rhs = new byte[m][];
        for (int t = 0; t < m; t++) {
            int pr = rows[t];
            rhs[t] = parity[pr].clone();
            for (int c = 0; c < k; c++) {
                if (!presentData[c] || data[c] == null || data[c].length != SYMBOL_SIZE) continue;
                int g = gen[pr][c];
                if (g == 0) continue;
                xorScaled(rhs[t], data[c], MUL[g]);
            }
        }

        for (int j = 0; j < m; j++) {
            byte[] dst = outData[lost[j]];
            java.util.Arrays.fill(dst, (byte) 0);
            for (int t = 0; t < m; t++) {
                int g = invA[j][t];
                if (g == 0) continue;
                xorScaled(dst, rhs[t], MUL[g]);
            }
        }
        return true;
    }

    private static void xorScaled(byte[] dst, byte[] src, byte[] table) {
        for (int i = 0; i < SYMBOL_SIZE; i++) {
            dst[i] ^= table[src[i] & 0xFF];
        }
    }

    private static int[][] invertMatrix(int[][] matrix) {
        int n = matrix.length;
        int[][] m = new int[n][];
        int[][] inv = new int[n][n];
        for (int i = 0; i < n; i++) {
            m[i] = matrix[i].clone();
            inv[i][i] = 1;
        }
        for (int col = 0; col < n; col++) {
            int pivot = -1;
            for (int row = col; row < n; row++) {
                if (m[row][col] != 0) {
                    pivot = row;
                    break;
                }
            }
            if (pivot < 0) return null;
            if (pivot != col) {
                int[] tmp = m[pivot]; m[pivot] = m[col]; m[col] = tmp;
                tmp = inv[pivot]; inv[pivot] = inv[col]; inv[col] = tmp;
            }
            int invDiag = inv(m[col][col]);
            for (int j = 0; j < n; j++) {
                m[col][j] = mul(m[col][j], invDiag);
                inv[col][j] = mul(inv[col][j], invDiag);
            }
            for (int row = 0; row < n; row++) {
                if (row == col) continue;
                int f = m[row][col];
                if (f == 0) continue;
                for (int j = 0; j < n; j++) {
                    m[row][j] ^= mul(f, m[col][j]);
                    inv[row][j] ^= mul(f, inv[col][j]);
                }
            }
        }
        return inv;
    }

    private static int mul(int a, int b) {
        return MUL[a][b] & 0xFF;
    }

    private static int inv(int a) {
        if (a == 0) return 0;
        return EXP[255 - LOG[a]];
    }
}
