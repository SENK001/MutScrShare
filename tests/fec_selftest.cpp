#include "fec/ReedSolomon.h"
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

static int failures = 0;

static void expect(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

int main() {
    std::mt19937 rng(12345);

    // Sweep over several (k, r, symbolLen) configurations.
    for (int k : {4, 8, 16, 32, 64}) {
        for (int r : {1, 2, 4, 8}) {
            if (k + r > 255) continue;
            for (int symLen : {1, 7, 32, 1164}) {
                ReedSolomon rs(k, r);
                expect(rs.init(k, r), "init");

                // random data
                std::vector<std::vector<uint8_t>> data(k, std::vector<uint8_t>(symLen));
                std::vector<std::vector<uint8_t>> parity;
                for (auto& s : data)
                    for (auto& b : s) b = static_cast<uint8_t>(rng());

                rs.encode(data, parity);
                expect(static_cast<int>(parity.size()) == r, "parity count");

                // encode check: recompute parity independently for one config is
                // implicit through the round trips below.

                // Try every erasure pattern of size m in 1..r for small configs,
                // and random patterns for big ones.
                int patterns = 0;
                if (k <= 16) {
                    // exhaustive subsets
                    for (int m = 1; m <= r && m <= k; ++m) {
                        std::vector<int> sel(m);
                        for (int i = 0; i < m; ++i) sel[i] = i;
                        while (true) {
                            std::vector<bool> presentData(k, true);
                            for (int i : sel) presentData[i] = false;

                            // drop random subset of parity that still keeps >= m
                            std::vector<bool> presentParity(r, true);
                            std::vector<std::vector<uint8_t>> out;
                            bool ok = rs.recover(data, presentData, parity, presentParity, out);
                            expect(ok, "recover returned true");
                            if (ok) {
                                bool allOk = true;
                                for (int j = 0; j < k; ++j)
                                    if (out[j] != data[j]) { allOk = false; break; }
                                expect(allOk, "recovered data matches");
                            }
                            ++patterns;
                            // next combination
                            int i = m - 1;
                            while (i >= 0 && sel[i] == k - m + i) --i;
                            if (i < 0) break;
                            ++sel[i];
                            for (int j = i + 1; j < m; ++j) sel[j] = sel[j - 1] + 1;
                        }
                    }
                } else {
                    // random patterns
                    for (int iter = 0; iter < 50; ++iter) {
                        int m = 1 + static_cast<int>(rng() % r);
                        std::vector<bool> presentData(k, true);
                        for (int j = 0; j < m; ++j)
                            presentData[rng() % k] = false;
                        int gone = 0;
                        for (bool b : presentData) if (!b) ++gone;
                        if (gone == 0) { presentData[rng() % k] = false; }

                        std::vector<bool> presentParity(r, true);
                        int dropPar = static_cast<int>(rng() % (r + 1));
                        for (int j = 0; j < dropPar; ++j) presentParity[rng() % r] = false;
                        int avail = 0;
                        for (bool b : presentParity) if (b) ++avail;
                        std::vector<std::vector<uint8_t>> out;
                        bool expectOk = avail >= gone;
                        bool ok = rs.recover(data, presentData, parity, presentParity, out);
                        expect(ok == expectOk, "recover result matches feasibility");
                        if (ok && expectOk) {
                            bool allOk = true;
                            for (int j = 0; j < k; ++j)
                                if (out[j] != data[j]) { allOk = false; break; }
                            expect(allOk, "recovered data matches");
                        }
                        ++patterns;
                    }
                }
                std::printf("k=%3d r=%2d sym=%4d : %5d patterns ok\n", k, r, symLen, patterns);
            }
        }
    }

    if (failures == 0) {
        std::printf("\nALL FEC TESTS PASSED\n");
        return 0;
    }
    std::printf("\n%d FAILURES\n", failures);
    return 1;
}
