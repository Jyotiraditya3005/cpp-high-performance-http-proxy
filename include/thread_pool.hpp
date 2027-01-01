#pragma once
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace proxy {

// Fixed set of workers fed by a bounded queue (thread-pool I/O mode).
class ThreadPool {
public:
    ThreadPool(std::size_t workers, std::size_t queue_limit);
    ~ThreadPool() { shutdown(); }
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    // Never blocks. Returns false if the queue is full or the pool is stopping.
    bool try_submit(std::function<void()> task);
    // Finishes queued tasks, then joins the workers. Safe to call twice.
    void shutdown();

private:
    void run();

    const std::size_t limit_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<std::function<void()>> queue_;
    bool stopping_ = false;
    std::vector<std::thread> workers_;
};

// Background workers for blocking calls (getaddrinfo, password hashing). Unlike ThreadPool,
// destruction never waits: queued jobs are dropped and running ones are detached, so a slow
// DNS server cannot delay shutdown. Jobs must therefore not capture raw pointers to objects
// that may die first; post results through a weak handle.
class Workers {
public:
    explicit Workers(std::size_t threads, std::size_t queue_limit = 4096);
    ~Workers();
    bool submit(std::function<void()> job);

private:
    struct State {
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<std::function<void()>> queue;
        bool stop = false;
        std::size_t limit = 0;
    };
    std::shared_ptr<State> state_;
    std::vector<std::thread> threads_;
};

}  // namespace proxy
