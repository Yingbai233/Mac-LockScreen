// Persistent collaborators for the settings-only software glass renderer.
// WIC/D2D software targets execute the optical kernels on the CPU.  A small fixed
// pool lets the paint thread and available logical CPUs drain the same row queue;
// jobs never spawn per frame and never nest.  Each row/column still executes the
// exact original arithmetic, so sharing cores cannot change a rendered pixel.
#pragma once
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

class GlassWorkPool {
public:
    static GlassWorkPool& Instance() {
        static GlassWorkPool pool;
        return pool;
    }

    template <class Fn>
    void Run(int total, int minTotal, Fn&& fn) {
        if (total <= 0) return;
        EnsureStarted();
        using Body = typename std::decay<Fn>::type;
        Body body(std::forward<Fn>(fn));
        auto invoke = [](void* context, int begin, int end) {
            (*static_cast<Body*>(context))(begin, end);
        };
        if (threadCount_ <= 1 || total < minTotal || total < 2) {
            invoke(&body, 0, total);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            invoke_ = invoke;
            context_ = &body;
            total_ = total;
            // More chunks than threads: a core finishing early immediately takes
            // another slice instead of leaving the rest of a big row to one core.
            chunk_ = (std::max)(1, total / (threadCount_ * 8));
            next_.store(0, std::memory_order_relaxed);
            remaining_ = threadCount_ - 1;
            ++epoch_;
        }
        cv_.notify_all();
        Drain();
        std::unique_lock<std::mutex> lock(mu_);
        done_.wait(lock, [this] { return remaining_ == 0; });
    }

private:
    GlassWorkPool() = default;
    ~GlassWorkPool() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stop_ = true;
            ++epoch_;
        }
        cv_.notify_all();
        for (auto& t : workers_) if (t.joinable()) t.join();
    }
    GlassWorkPool(const GlassWorkPool&) = delete;
    GlassWorkPool& operator=(const GlassWorkPool&) = delete;

    void EnsureStarted() {
        if (started_) return;
        started_ = true;
        unsigned hw = std::thread::hardware_concurrency();
        int logical = hw ? (int)hw : 1;
        logical = (std::max)(1, (std::min)(logical, 64));
        threadCount_ = logical;
        try {
            workers_.reserve((size_t)(threadCount_ - 1));
            for (int i = 1; i < threadCount_; ++i)
                workers_.emplace_back(&GlassWorkPool::WorkerMain, this);
        } catch (...) {
            // A restricted process may create fewer workers.  They are all readers of
            // the same atomic queue, so the caller and the survivors stay correct.
            threadCount_ = (int)workers_.size() + 1;
        }
    }

    void Drain() {
        for (;;) {
            const int begin = next_.fetch_add(chunk_, std::memory_order_relaxed);
            if (begin >= total_) break;
            const int end = (std::min)(begin + chunk_, total_);
            invoke_(context_, begin, end);
        }
    }

    void WorkerMain() {
        uint64_t seen = 0;
        for (;;) {
            void (*invoke)(void*, int, int) = nullptr;
            void* context = nullptr;
            {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait(lock, [this, seen] { return stop_ || epoch_ != seen; });
                if (stop_) return;
                seen = epoch_;
                invoke = invoke_;
                context = context_;
            }
            Drain();
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (--remaining_ == 0) done_.notify_one();
            }
            (void)invoke; (void)context;
        }
    }

    std::mutex mu_;
    std::condition_variable cv_, done_;
    std::vector<std::thread> workers_;
    uint64_t epoch_ = 0;
    bool stop_ = false, started_ = false;
    int remaining_ = 0, total_ = 0, chunk_ = 1, threadCount_ = 1;
    void (*invoke_)(void*, int, int) = nullptr;
    void* context_ = nullptr;
    std::atomic<int> next_{0};
};

template <class Fn>
static inline void GlassParallelItems(int total, int minTotal, Fn&& fn) {
    GlassWorkPool::Instance().Run(total, minTotal, std::forward<Fn>(fn));
}
