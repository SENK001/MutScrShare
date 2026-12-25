#include "fec/ReedSolomon.h"
#include "fec/Gf256.h"

bool ReedSolomon::init(int dataCount, int parityCount) {
    k_ = dataCount;
    r_ = parityCount;
    gen_.clear();
    if (!valid()) {
        k_ = r_ = 0;
        return false;
    }

    gen_.assign(r_, std::vector<uint8_t>(k_, 0));
    // Cauchy construction: rows use field elements 0..r-1, columns use r..r+k-1.
    for (int i = 0; i < r_; ++i) {
        for (int c = 0; c < k_; ++c) {
            uint8_t x = static_cast<uint8_t>(i);
            uint8_t y = static_cast<uint8_t>(r_ + c);
            gen_[i][c] = gf::inv(static_cast<uint8_t>(x ^ y));
        }
    }
    return true;
}

void ReedSolomon::encode(const std::vector<std::vector<uint8_t>>& data,
                         std::vector<std::vector<uint8_t>>& parity) {
    if (!valid() || static_cast<int>(data.size()) != k_) {
        parity.clear();
        return;
    }
    const size_t len = data.empty() ? 0 : data[0].size();
    parity.assign(r_, std::vector<uint8_t>(len, 0));
    for (int i = 0; i < r_; ++i) {
        for (int c = 0; c < k_; ++c) {
            const uint8_t g = gen_[i][c];
            const auto& d = data[c];
            auto& p = parity[i];
            for (size_t b = 0; b < len; ++b) p[b] ^= gf::mul(g, d[b]);
        }
    }
}

bool ReedSolomon::invertMatrix(std::vector<std::vector<uint8_t>> m,
                               std::vector<std::vector<uint8_t>>& invOut) {
    const int n = static_cast<int>(m.size());
    invOut.assign(n, std::vector<uint8_t>(n, 0));
    for (int i = 0; i < n; ++i) invOut[i][i] = 1;

    for (int col = 0; col < n; ++col) {
        int pivot = -1;
        for (int r = col; r < n; ++r) {
            if (m[r][col] != 0) { pivot = r; break; }
        }
        if (pivot < 0) return false;
        if (pivot != col) {
            std::swap(m[pivot], m[col]);
            std::swap(invOut[pivot], invOut[col]);
        }
        const uint8_t dInv = gf::inv(m[col][col]);
        for (int j = 0; j < n; ++j) {
            m[col][j] = gf::mul(m[col][j], dInv);
            invOut[col][j] = gf::mul(invOut[col][j], dInv);
        }
        for (int r = 0; r < n; ++r) {
            if (r == col) continue;
            const uint8_t f = m[r][col];
            if (!f) continue;
            for (int j = 0; j < n; ++j) {
                m[r][j] ^= gf::mul(f, m[col][j]);
                invOut[r][j] ^= gf::mul(f, invOut[col][j]);
            }
        }
    }
    return true;
}

bool ReedSolomon::recover(const std::vector<std::vector<uint8_t>>& data,
                          const std::vector<bool>& presentData,
                          const std::vector<std::vector<uint8_t>>& parity,
                          const std::vector<bool>& presentParity,
                          std::vector<std::vector<uint8_t>>& outData) {
    if (static_cast<int>(data.size()) != k_ || static_cast<int>(presentData.size()) != k_ ||
        static_cast<int>(parity.size()) != r_ || static_cast<int>(presentParity.size()) != r_)
        return false;

    // Symbol length must come from a *present* symbol, not data[0] (which may
    // be an erased/empty slot in the receiver path).
    size_t len = 0;
    for (int c = 0; c < k_; ++c)
        if (presentData[c] && !data[c].empty()) { len = data[c].size(); break; }
    if (len == 0) {
        for (int i = 0; i < r_; ++i)
            if (presentParity[i] && !parity[i].empty()) { len = parity[i].size(); break; }
    }
    if (len == 0) return false;

    outData = data;
    for (auto& s : outData) s.resize(len); // erased slots become zero-filled

    std::vector<int> lostIdx;
    for (int c = 0; c < k_; ++c)
        if (!presentData[c]) lostIdx.push_back(c);
    const int m = static_cast<int>(lostIdx.size());
    if (m == 0) return true;

    std::vector<int> parityRows; // available parity indices we will use
    for (int i = 0; i < r_; ++i)
        if (presentParity[i]) parityRows.push_back(i);
    if (static_cast<int>(parityRows.size()) < m) return false;

    // A = m x m Cauchy sub-matrix: A[t][j] = gen_[parityRows[t]][lostIdx[j]]
    std::vector<std::vector<uint8_t>> A(m, std::vector<uint8_t>(m, 0));
    for (int t = 0; t < m; ++t)
        for (int j = 0; j < m; ++j)
            A[t][j] = gen_[parityRows[t]][lostIdx[j]];

    std::vector<std::vector<uint8_t>> invA;
    if (!invertMatrix(std::move(A), invA)) return false;

    // rhs[t][b] = parity[pr][b] + sum_{present c} gen_[pr][c] * data[c][b]
    std::vector<std::vector<uint8_t>> rhs(m, std::vector<uint8_t>(len, 0));
    for (int t = 0; t < m; ++t) {
        const int pr = parityRows[t];
        rhs[t] = parity[pr];
        for (int c = 0; c < k_; ++c) {
            if (!presentData[c]) continue;
            const uint8_t g = gen_[pr][c];
            const auto& d = data[c];
            auto& rv = rhs[t];
            for (size_t b = 0; b < len; ++b) rv[b] ^= gf::mul(g, d[b]);
        }
    }

    // lostData[j][b] = sum_t invA[j][t] * rhs[t][b]
    for (int j = 0; j < m; ++j) {
        auto& dst = outData[lostIdx[j]];
        std::fill(dst.begin(), dst.end(), 0);
        for (int t = 0; t < m; ++t) {
            const uint8_t g = invA[j][t];
            const auto& rv = rhs[t];
            for (size_t b = 0; b < len; ++b) dst[b] ^= gf::mul(g, rv[b]);
        }
    }
    return true;
}
