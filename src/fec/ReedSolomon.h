#pragma once
#include <cstdint>
#include <vector>

// Systematic erasure Reed-Solomon code over GF(2^8).
//
// The generator matrix is an r x k Cauchy matrix whose rows/columns use
// disjoint, pairwise distinct field elements. Any square sub-matrix of a
// Cauchy matrix built this way is non-singular, therefore any combination of
// up to `r` erased data symbols can be recovered from the surviving data
// symbols plus any `m` parity symbols.
//
// Symbols are treated as vectors of bytes; every byte column is encoded with
// the same GF coefficients, so a "symbol" may be an arbitrary number of bytes
// (all symbols in one encode/decode call must have the same length).

class ReedSolomon {
public:
    ReedSolomon() = default;
    ReedSolomon(int dataCount, int parityCount) { init(dataCount, parityCount); }

    bool init(int dataCount, int parityCount);

    int dataCount() const { return k_; }
    int parityCount() const { return r_; }
    // r == 0 is the protocol's explicit "unprotected" configuration.
    bool valid() const { return k_ > 0 && r_ >= 0 && k_ + r_ <= 255; }

    // data   : k_ symbols of length symbolBytes each
    // parity : r_ output symbols of length symbolBytes each (pre-sized)
    void encode(const std::vector<std::vector<uint8_t>>& data,
                std::vector<std::vector<uint8_t>>& parity);

    // Recover erased data symbols.
    //   data        : k_ symbols (present symbols must hold their data)
    //   presentData : k_ flags, presentData[i]==false means symbol i was lost
    //   parity      : r_ symbols (present parity symbols must hold their data)
    //   presentParity: r_ flags
    //   outData     : k_ symbols; present ones are copied, erased ones are rebuilt
    // Returns false when not enough parity symbols are present to recover.
    bool recover(const std::vector<std::vector<uint8_t>>& data,
                 const std::vector<bool>& presentData,
                 const std::vector<std::vector<uint8_t>>& parity,
                 const std::vector<bool>& presentParity,
                 std::vector<std::vector<uint8_t>>& outData);

private:
    // Gaussian elimination inverse over GF(2^8); returns false if singular.
    static bool invertMatrix(std::vector<std::vector<uint8_t>> m,
                             std::vector<std::vector<uint8_t>>& invOut);

    int k_ = 0;
    int r_ = 0;
    std::vector<std::vector<uint8_t>> gen_; // [r_][k_]
};
