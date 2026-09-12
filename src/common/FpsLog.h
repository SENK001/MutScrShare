#pragma once
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>

// Minimal FPS logging helper, enabled by the MSS_FPS_LOG environment variable
// (path of the log file). Each call appends one line: "<tag> <valueMs>".
namespace fpslog {

inline const char* path() {
    static const char* p = [] {
        const char* v = std::getenv("MSS_FPS_LOG");
        return (v && *v) ? v : nullptr;
    }();
    return p;
}

inline void record(const char* tag, long long valueMs) {
    const char* p = path();
    if (!p) return;
    static std::mutex m;
    static std::ofstream f;
    std::lock_guard<std::mutex> g(m);
    if (!f.is_open()) f.open(p, std::ios::app);
    if (f.is_open()) {
        f << tag << ' ' << valueMs << '\n';
        f.flush();
    }
}

} // namespace fpslog
