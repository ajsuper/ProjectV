// Ticks beside the frame (docs/plans/falling-sand.md, D10): one job at a time on a thread of its own, so a slow tick
// is slow motion rather than a stalled picture. While one runs the automaton is the job's alone: the frame looks at
// what is drawn (peekDrawn), and what would change a cell waits until the job is done. The job reads the record from
// tables held for it (holdRecord), so the frame may do as it likes with the scene.
#pragma once

#include <chrono>
#include <functional>
#include <future>

namespace falling_sand {

    class Beside {
    public:
        ~Beside() { wait(); }
        // Not while one runs.
        void start(std::function<void()> job) { job_ = std::async(std::launch::async, std::move(job)); }
        bool running() const { return job_.valid() && job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready; }
        // Waits for the job, if there is one: what it wrote is this thread's to read.
        void wait() {
            if (job_.valid()) job_.get();
        }

    private:
        std::future<void> job_;
    };

} // namespace falling_sand
