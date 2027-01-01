#include "thread_pool.hpp"

#include "logger.hpp"

namespace proxy {

ThreadPool::ThreadPool(std::size_t workers, std::size_t queue_limit) : limit_(queue_limit) {
    workers_.reserve(workers);
    for (std::size_t i = 0; i < workers; ++i) workers_.emplace_back([this] { run(); });
}

bool ThreadPool::try_submit(std::function<void()> task) {
    {
        std::lock_guard lock(mutex_);
        if (stopping_ || queue_.size() >= limit_) return false;
        queue_.push_back(std::move(task));
    }
    ready_.notify_one();
    return true;
}

void ThreadPool::shutdown() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    ready_.notify_all();
    for (auto& w : workers_)
        if (w.joinable()) w.join();
}

void ThreadPool::run() {
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock lock(mutex_);
            ready_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (queue_.empty()) return;  // stopping and drained
            task = std::move(queue_.front());
            queue_.pop_front();
        }
        try {
            task();
        } catch (const std::exception& e) {
            log::error(std::string("worker task failed: ") + e.what());
        }
    }
}

}  // namespace proxy

namespace proxy {

Workers::Workers(std::size_t threads, std::size_t queue_limit) : state_(std::make_shared<State>()) {
    state_->limit = queue_limit;
    for (std::size_t i = 0; i < threads; ++i)
        threads_.emplace_back([st = state_] {
            for (;;) {
                std::function<void()> job;
                {
                    std::unique_lock lock(st->mutex);
                    st->cv.wait(lock, [&] { return st->stop || !st->queue.empty(); });
                    if (st->stop) return;
                    job = std::move(st->queue.front());
                    st->queue.pop_front();
                }
                try {
                    job();
                } catch (...) {  // NOLINT(bugprone-empty-catch): a throwing job must never kill the worker thread
                }
            }
        });
}

Workers::~Workers() {
    {
        std::lock_guard lock(state_->mutex);
        state_->stop = true;
        state_->queue.clear();
    }
    state_->cv.notify_all();
    for (auto& t : threads_) t.detach();
}

bool Workers::submit(std::function<void()> job) {
    {
        std::lock_guard lock(state_->mutex);
        if (state_->stop || state_->queue.size() >= state_->limit) return false;
        state_->queue.push_back(std::move(job));
    }
    state_->cv.notify_one();
    return true;
}

}  // namespace proxy
