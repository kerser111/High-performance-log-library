#pragma once

#include <cstdint>
#include <chrono>
#include <string>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <future>
#include <unordered_map>
#include <unordered_set>

#include "context/thread_pool.h"

namespace logger {
namespace ctx {

using Task = std::function<void()>;
using TaskRunnerTag = uint64_t;
using RepeatedTaskId = uint64_t;

class Executor {
private:
    class ExecutorTimer {
    public:
        struct  InternalS {
            std::chrono::time_point<std::chrono::high_resolution_clock> time_point;
            Task task;
            RepeatedTaskId repeated_id;

            bool operator<(const InternalS& b) const {
                return time_point > b.time_point;
            }
        };
    
    public:
        ExecutorTimer();
        ~ExecutorTimer();

        ExecutorTimer(const ExecutorTimer& other) = delete;
        ExecutorTimer& operator=(const ExecutorTimer& other) = delete;

        bool Start();
        void Stop();

        void PostDelayedTask(Task task, const std::chrono::microseconds& delta);

        RepeatedTaskId PostRepeatedTask(Task task, const std::chrono::microseconds& delta, std::uint64_t repeat_num);

        void CancelRepeatedTask(RepeatedTaskId task_id);
    
    private:
        void Run_();

        void PostRepeatedTask_(Task task, const std::chrono::microseconds& delta, RepeatedTaskId repeated_task_id, std::uint64_t repeat_num);
        
        void PostTask_(Task task, const std::chrono::microseconds delta, RepeatedTaskId repeated_task_id, std::uint64_t repeat_num);

        RepeatedTaskId GetNextRepeatedTaskId() {
            return repeated_task_id_++;
        }

    private:
        std::priority_queue<InternalS> queue_;
        std::mutex mutex_;
        std::condition_variable cond_;
        std::atomic<bool> running_;
        std::unique_ptr<ThreadPool> thread_pool_;

        std::atomic<RepeatedTaskId> repeated_task_id_;
        std::unordered_set<RepeatedTaskId> repeated_id_state_set_;
    };

    class ExecutorContext {
    public:
        ExecutorContext() = default;
        ~ExecutorContext() = default;

        ExecutorContext(const ExecutorContext& other) = delete;
        ExecutorContext& operator=(const ExecutorContext& other) = delete;

        TaskRunnerTag AddTaskRunner(const TaskRunnerTag& tag);

    private:
        using TaskRunner = ThreadPool;
        using TaskRunnerPtr = std::shared_ptr<TaskRunner>;
        friend class Executor;

    private:
        TaskRunnerPtr GetTaskRunner(const TaskRunnerTag& tag);

        void RemoveTaskRunner(const TaskRunnerTag& tag);

        TaskRunnerTag GetNextRunnerTag();

    private:
        std::unordered_map<TaskRunnerTag, TaskRunnerPtr> task_runner_dict_;
        std::mutex mutex_;
    };

public:
    Executor();
    ~Executor();

    Executor(const Executor& other) = delete;
    Executor& operator=(const Executor& other) = delete;

    TaskRunnerTag AddTaskRunner(const TaskRunnerTag& tag);

    void RemoveTaskRunner(const TaskRunnerTag& tag);

    void PostTask(const TaskRunnerTag& runner_tag, Task task);

    template <typename R, typename P>
    void PostDelayedTask(const TaskRunnerTag& runner_tag, Task task, const std::chrono::duration<R, P>& delay) {
        Task func = std::bind(&Executor::PostTask, this, runner_tag, std::move(task));

        executor_timer_->Start();
        executor_timer_->PostDelayedTask(std::move(func), std::chrono::duration_cast<std::chrono::microseconds>(delay));
    }

    template <typename R, typename P>
    RepeatedTaskId PostRepeatedTask(const TaskRunnerTag& runner_tag, Task task, const std::chrono::duration<R, P>& delay, std::uint64_t repeat_num) {
        Task func = std::bind(&Executor::PostTask, this, runner_tag, std::move(task));

        executor_timer_->Start();
        return executor_timer_->PostRepeatedTask(std::move(func), std::chrono::duration_cast<std::chrono::microseconds>(delay), repeat_num);
    }

    void CancelRepeatedTask(RepeatedTaskId task_id) {
        executor_timer_->CancelRepeatedTask(task_id);
    }

    template <typename F, typename... Args>
    auto PostTaskAndGetResult(const TaskRunnerTag& runner_tag, F&& f, Args&&... args) -> std::shared_ptr<std::future<std::result_of_t<F(Args...)>>> {
        auto task_runner = executor_context_->GetTaskRunner(runner_tag);
        if (!task_runner) {
            return nullptr;
        }
        return task_runner->SubmitTaskWithResult(std::forward<F>(f), std::forward<Args>(args)...);
    }

private:
    std::unique_ptr<ExecutorContext> executor_context_;
    std::unique_ptr<ExecutorTimer> executor_timer_;
};

}
}

