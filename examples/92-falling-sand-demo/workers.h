// A pool of threads for the automaton's phases (D7): forEach(count, fn) runs fn(i) for i in [0, count) on the pool,
// the calling thread joining in, and returns when all are done. The Terraformer's (examples/99-terraformer-demo/
// world.h), copied: a demo's own, not the framework's.
#pragma once

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <functional>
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
            {
                std::lock_guard lock(mutex_);
                job_ = &fn;
                count_ = count;
                next_ = 0;
                done_ = 0;
                generation_++;
            }
            wake_.notify_all();
            work();
            std::unique_lock lock(mutex_);
            finished_.wait(lock, [&] { return done_ == count_; });
            job_ = nullptr;
        }
        // Rows [0, count) cut into chunks of `grain`, fn(begin, end).
        void rows(int count, const std::function<void(int, int)>& fn, int grain = 16) {
            const size_t chunks = size_t((count + grain - 1) / grain);
            forEach(chunks, [&](size_t i) { fn(int(i) * grain, std::min(count, int(i + 1) * grain)); });
        }

    private:
        // Claims items under the lock, so a worker can never run one forEach's job with the next one's index.
        void work() {
            for (;;) {
                const std::function<void(size_t)>* job;
                size_t i;
                {
                    std::lock_guard lock(mutex_);
                    if (!job_ || next_ >= count_) return;
                    job = job_;
                    i = next_++;
                }
                (*job)(i);
                std::lock_guard lock(mutex_);
                if (++done_ == count_) finished_.notify_all();
            }
        }
        void run() {
            uint64_t seen = 0;
            for (;;) {
                {
                    std::unique_lock lock(mutex_);
                    wake_.wait(lock, [&] { return stop_ || (generation_ != seen && job_); });
                    if (stop_) return;
                    seen = generation_;
                }
                work();
            }
        }
        std::vector<std::thread> pool_;
        std::mutex serial_, mutex_;
        std::condition_variable wake_, finished_;
        const std::function<void(size_t)>* job_ = nullptr;
        size_t count_ = 0, done_ = 0;
        size_t next_ = 0;
        uint64_t generation_ = 0;
        bool stop_ = false;
    };

    // The automaton's pool size: the hardware's threads, at most 12. Measured on a 14900K (--bench, the test scene):
    // 17 ms a tick on one thread, 3.0 on 8, 2.5 on 16, 6.7 on 32 -- past the performance cores, the hyperthreads and
    // efficiency cores slow every block more than they add.
    inline unsigned automatonThreads() { return std::clamp(std::thread::hardware_concurrency(), 2u, 12u); }

} // namespace falling_sand
