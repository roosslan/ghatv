#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

// Called from the UI thread. Completed workers are joined before starting new ones.
class BackgroundTasks
{
public:
    ~BackgroundTasks() { finish(); }
    void start(std::function<void()> fn)
    {
        for (auto it = workers_.begin(); it != workers_.end();)
            if (!it->thread.joinable() || it->done->load())
            {
                if (it->thread.joinable())
                    it->thread.join();
                it = workers_.erase(it);
            }
            else
                ++it;
        auto done = std::make_shared<std::atomic<bool>>(false);
        // Allocate before launching, so allocation failure cannot destroy a joinable thread.
        workers_.emplace_back();
        auto &worker = workers_.back();
        worker.done = done;
        worker.thread = std::thread([fn = std::move(fn), done] {
            fn();
            done->store(true);
        });
    }
    void finish()
    {
        for (auto &worker : workers_)
            if (worker.thread.joinable())
                worker.thread.join();
        workers_.clear();
    }
private:
    struct Worker
    {
        std::shared_ptr<std::atomic<bool>> done;
        std::thread thread;
    };
    std::vector<Worker> workers_;
};
