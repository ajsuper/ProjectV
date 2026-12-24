// A pool of threads for the automaton's phases (D7): forEach(count, fn) runs fn(i) for i in [0, count) on the pool,
// the calling thread joining in, and returns when all are done. The Terraformer's (examples/99-terraformer-demo/
// world.h), copied: a demo's own, not the framework's.
#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace falling_sand {

    class Workers {
    public:
        explicit Workers(unsigned threads) {
            for (unsigned i = 1; i < std::max(threads, 1u); i++) pool_.emplace_back([this] { run(); });
        }
        ~Workers() {
            {
                std::lock_guard lock(mutex_);
                stop_ = true;
            }
            wake_.notify_all();
            for (auto& t : pool_) t.join();
        }
        Workers(const Workers&) = delete;
        Workers& operator=(const Workers&) = delete;
        unsigned threads() const { return unsigned(pool_.size()) + 1; }

        void forEach(size_t count, const std::function<void(size_t)>& fn) {
            if (count == 0) return;
            std::lock_guard one(serial_);
            auto job = std::make_shared<Job>(&fn, count);
            {
                std::lock_guard lock(mutex_);
                job_ = job;
                generation_++;
            }
            wake_.notify_all();
            work(*job);
            std::unique_lock lock(mutex_);
            finished_.wait(lock, [&] { return job->done.load(std::memory_order_acquire) == count; });
            job_.reset();
        }
        // Rows [0, count) cut into chunks of `grain`, fn(begin, end).
        void rows(int count, const std::function<void(int, int)>& fn, int grain = 16) {
            const size_t chunks = size_t((count + grain - 1) / grain);
            forEach(chunks, [&](size_t i) { fn(int(i) * grain, std::min(count, int(i + 1) * grain)); });
        }

    private:
        // A forEach's own: a worker that comes late holds its job, not the next one's, and finds nothing left in it
        // (so it never calls a function that is gone). Items are claimed without the lock: a tick has thousands.
        struct Job {
            Job(const std::function<void(size_t)>* f, size_t n) : fn(f), count(n) {}
            const std::function<void(size_t)>* fn;
            const size_t count;
            alignas(64) std::atomic<size_t> next{0};
            alignas(64) std::atomic<size_t> done{0};
        };
        void work(Job& job) {
            size_t did = 0;
            for (size_t i; (i = job.next.fetch_add(1, std::memory_order_relaxed)) < job.count; ++did) (*job.fn)(i);
            if (did && job.done.fetch_add(did, std::memory_order_acq_rel) + did == job.count) {
                std::lock_guard lock(mutex_);   // so the caller is waiting, or has yet to look
                finished_.notify_all();
            }
        }
        void run() {
            uint64_t seen = 0;
            for (;;) {
                std::shared_ptr<Job> job;
                {
                    std::unique_lock lock(mutex_);
                    wake_.wait(lock, [&] { return stop_ || (generation_ != seen && job_); });
                    if (stop_) return;
                    seen = generation_;
                    job = job_;
                }
                work(*job);
            }
        }
        std::vector<std::thread> pool_;
        std::mutex serial_, mutex_;
        std::condition_variable wake_, finished_;
        std::shared_ptr<Job> job_;
        uint64_t generation_ = 0;
        bool stop_ = false;
    };

    // The automaton's pool size: the hardware's threads, at most 12. Measured on a 14900K (--bench, the test scene):
    // 17 ms a tick on one thread, 3.0 on 8, 2.5 on 16, 6.7 on 32 -- past the performance cores, the hyperthreads and
    // efficiency cores slow every block more than they add.
    inline unsigned automatonThreads() { return std::clamp(std::thread::hardware_concurrency(), 2u, 12u); }

} // namespace falling_sand
