#pragma once
#include <condition_variable>
#include <deque>
#include <mutex>

// Bounded thread-safe queue with blocking push and optional "latency drop"
// semantics for live streaming pipelines.
template <typename T>
class ThreadQueue {
public:
    explicit ThreadQueue(size_t capacity) : capacity_(capacity ? capacity : 1) {}
    ThreadQueue(const ThreadQueue&) = delete;
    ThreadQueue& operator=(const ThreadQueue&) = delete;

    void close() {
        {
            std::lock_guard<std::mutex> g(m_);
            closed_ = true;
        }
        notEmpty_.notify_all();
        notFull_.notify_all();
    }

    bool isClosed() {
        std::lock_guard<std::mutex> g(m_);
        return closed_;
    }

    void clear() {
        {
            std::lock_guard<std::mutex> g(m_);
            q_.clear();
            closed_ = false;
        }
        notEmpty_.notify_all();
        notFull_.notify_all();
    }

    size_t size() {
        std::lock_guard<std::mutex> g(m_);
        return q_.size();
    }

    // Blocking push. Returns false when the queue is closed.
    bool push(T v) {
        {
            std::unique_lock<std::mutex> lk(m_);
            notFull_.wait(lk, [&] { return q_.size() < capacity_ || closed_; });
            if (closed_) return false;
            q_.push_back(std::move(v));
        }
        notEmpty_.notify_one();
        return true;
    }

    // Non-blocking push: drop the oldest item when full. Returns true if an
    // older item was dropped to make room.
    bool pushDropOldest(T v) {
        bool dropped = false;
        {
            std::lock_guard<std::mutex> g(m_);
            if (closed_) return false;
            if (q_.size() >= capacity_) {
                q_.pop_front();
                dropped = true;
            }
            q_.push_back(std::move(v));
        }
        notEmpty_.notify_one();
        return dropped;
    }

    // Pop front (FIFO). Blocks up to timeoutMs. Returns false on timeout/close.
    bool pop(T& out, int timeoutMs) {
        std::unique_lock<std::mutex> lk(m_);
        if (!notEmpty_.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                                [&] { return !q_.empty() || closed_; }))
            return false;
        if (q_.empty()) return false;
        out = std::move(q_.front());
        q_.pop_front();
        notFull_.notify_one();
        return true;
    }

    // Latency-first variant: keep only the freshest item, discarding backlog.
    bool popNewest(T& out, int timeoutMs) {
        std::unique_lock<std::mutex> lk(m_);
        if (!notEmpty_.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                                [&] { return !q_.empty() || closed_; }))
            return false;
        if (q_.empty()) return false;
        out = std::move(q_.back());
        q_.clear(); // drop stale frames to keep latency low
        notFull_.notify_all();
        return true;
    }

private:
    const size_t capacity_;
    std::deque<T> q_;
    std::mutex m_;
    std::condition_variable notEmpty_;
    std::condition_variable notFull_;
    bool closed_ = false;
};
