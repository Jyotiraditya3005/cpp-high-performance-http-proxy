#pragma once
#include <atomic>
#include <cstddef>
#include <string>
#include <string_view>

namespace proxy {

// Process-wide cap on buffered bytes (connection buffers and in-flight cache candidates).
// Counts payload bytes, not allocator overhead.
class MemoryBudget {
public:
    explicit MemoryBudget(std::size_t limit) : limit_(limit) {}
    bool try_add(std::size_t n) {
        auto cur = used_.load(std::memory_order_relaxed);
        do {
            if (cur + n > limit_) return false;
        } while (!used_.compare_exchange_weak(cur, cur + n, std::memory_order_relaxed));
        return true;
    }
    void add(std::size_t n) { used_.fetch_add(n, std::memory_order_relaxed); }
    void sub(std::size_t n) { used_.fetch_sub(n, std::memory_order_relaxed); }
    std::size_t used() const { return used_.load(std::memory_order_relaxed); }
    std::size_t limit() const { return limit_; }
    bool over() const { return used() > limit_; }

private:
    std::size_t limit_;
    std::atomic<std::size_t> used_{0};
};

// Byte queue with a read offset, so consuming from the front never moves memory
// until a large dead prefix has built up.
class Buffer {
public:
    explicit Buffer(MemoryBudget* budget = nullptr) : budget_(budget) {}
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;
    ~Buffer() { clear(); }

    void append(std::string_view s) {
        data_.append(s);
        if (budget_) budget_->add(s.size());
    }
    std::string_view view() const { return std::string_view(data_).substr(off_); }
    std::size_t size() const { return data_.size() - off_; }
    bool empty() const { return size() == 0; }

    void consume(std::size_t n) {
        if (n > size()) n = size();
        off_ += n;
        if (budget_) budget_->sub(n);
        if (off_ == data_.size()) {
            data_.clear();
            off_ = 0;
            if (data_.capacity() > 64 * 1024) std::string().swap(data_);  // release big buffers
        } else if (off_ >= 64 * 1024 && off_ * 2 >= data_.size()) {
            data_.erase(0, off_);
            off_ = 0;
        }
    }
    void clear() { consume(size()); }

private:
    std::string data_;
    std::size_t off_ = 0;
    MemoryBudget* budget_;
};

}  // namespace proxy
