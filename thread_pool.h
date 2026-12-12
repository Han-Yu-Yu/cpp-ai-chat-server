#pragma once

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

class BoundedThreadPool
{
public:
    BoundedThreadPool(std::size_t workerCount, std::size_t maxQueueSize)
        : maxQueueSize_(maxQueueSize)
    {
        workers_.reserve(workerCount);
        for (std::size_t i = 0; i < workerCount; ++i)
        {
            workers_.emplace_back([this]()
                                  { workerLoop(); });
        }
    }

    ~BoundedThreadPool()
    {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto &t : workers_)
        {
            if (t.joinable())
            {
                t.join();
            }
        }
    }

    BoundedThreadPool(const BoundedThreadPool &) = delete;
    BoundedThreadPool &operator=(const BoundedThreadPool &) = delete;

    // 生产者调用：队满或已停止直接返回 false（非阻塞快速失败）
    bool trySubmit(std::function<void()> task)
    {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (stop_ || tasks_.size() >= maxQueueSize_)
            {
                return false;
            }
            tasks_.push(std::move(task));
        }
        cv_.notify_one();
        return true;
    }

private:
    void workerLoop()
    {
        while (true)
        {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait(lock, [this]()
                         { return stop_ || !tasks_.empty(); });
                if (stop_ && tasks_.empty())
                {
                    return;
                }
                task = std::move(tasks_.front());
                tasks_.pop();
            }
            task();
        }
    }

    std::size_t maxQueueSize_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::queue<std::function<void()>> tasks_;
    std::vector<std::thread> workers_;
    bool stop_ = false;
};