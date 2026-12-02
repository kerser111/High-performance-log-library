#include "context/executor.h"

namespace logger {
namespace ctx {

Executor::Executor() {
    executor_context_ = std::make_unique<ExecutorContext>();
    executor_timer_= std::make_unique<ExecutorTimer>();
}

Executor::~Executor() {
    executor_context_.reset();
    executor_timer_.reset();
}

TaskRunnerTag Executor::AddTaskRunner(const TaskRunnerTag& tag) {
    return executor_context_->AddTaskRunner(tag);
}

void Executor::RemoveTaskRunner(const TaskRunnerTag& tag) {
    executor_context_->RemoveTaskRunner(tag);
}

void Executor::PostTask(const TaskRunnerTag& runner_tag, Task task) {
    auto task_runner = executor_context_->GetTaskRunner(runner_tag);
    if (task_runner) {
        task_runner->SubmitTask(std::move(task));
    }
}

TaskRunnerTag Executor::ExecutorContext::AddTaskRunner(const TaskRunnerTag& tag) {
    std::lock_guard<std::mutex> lock(mutex_);
    TaskRunnerTag latest_tag = tag;
    while (task_runner_dict_.find(latest_tag) != task_runner_dict_.end()) {
        latest_tag = GetNextRunnerTag();
    }

    TaskRunnerPtr runner = std::make_shared<ThreadPool>(1);
    runner->Start();
    task_runner_dict_.emplace(latest_tag, std::move(runner));
    return latest_tag;
}

TaskRunnerTag Executor::ExecutorContext::GetNextRunnerTag() {
    static uint64_t index = 0;
    ++index;
    return index;
}

Executor::ExecutorContext::TaskRunnerPtr Executor::ExecutorContext::GetTaskRunner(const TaskRunnerTag& tag) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto runner = task_runner_dict_.find(tag);
    return runner == task_runner_dict_.end() ? nullptr : runner->second;
}

void Executor::ExecutorContext::RemoveTaskRunner(const TaskRunnerTag& tag) {
    TaskRunnerPtr runner;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = task_runner_dict_.find(tag);
        if (it == task_runner_dict_.end()) {
            return;
        }
        runner = std::move(it->second);
        task_runner_dict_.erase(it);
    }
    runner->Stop();
}

Executor::ExecutorTimer::ExecutorTimer() {
    thread_pool_ = std::make_unique<ThreadPool>(1);
    repeated_task_id_.store(0);
    running_.store(false);
}

Executor::ExecutorTimer::~ExecutorTimer() {
    Stop();
}

bool Executor::ExecutorTimer::Start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) {
        return true;
    }

    running_.store(true);
    bool res = thread_pool_->Start();
    thread_pool_->SubmitTask(&Executor::ExecutorTimer::Run_, this);
    return res;
}

void Executor::ExecutorTimer::Stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_.store(false);
        cond_.notify_all();
    }
    thread_pool_.reset();
}

void Executor::ExecutorTimer::Run_() {
    while (true) {
        std::unique_lock<std::mutex> lock(mutex_);
        cond_.wait(lock, [this]() {
            return !running_.load() || !queue_.empty();
        });

        if (!running_.load()) {
            break;
        }

        auto s = queue_.top();
        auto diff = s.time_point - std::chrono::high_resolution_clock::now();

        if (std::chrono::duration_cast<std::chrono::microseconds>(diff).count() > 0) {
            cond_.wait_for(lock, diff);
            continue;
        } else {
            queue_.pop();
            lock.unlock();
            s.task();
        }
    }
}

void Executor::ExecutorTimer::PostDelayedTask(Task task, const std::chrono::microseconds& delta) {
    InternalS s;
    s.time_point = std::chrono::high_resolution_clock::now() + delta;
    s.task = std::move(task);
    {
        std::unique_lock<std::mutex> lock(mutex_);
        queue_.push(s);
        cond_.notify_all();
    }
}

RepeatedTaskId Executor::ExecutorTimer::PostRepeatedTask(Task task, const std::chrono::microseconds& delta, std::uint64_t repeat_num) {
    RepeatedTaskId id = GetNextRepeatedTaskId();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        repeated_id_state_set_.insert(id);
    }
    PostRepeatedTask_(std::move(task), delta, id, repeat_num);
    return id;
}

void Executor::ExecutorTimer::CancelRepeatedTask(RepeatedTaskId task_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    repeated_id_state_set_.erase(task_id);
}

void Executor::ExecutorTimer::PostTask_(Task task, std::chrono::microseconds delta, RepeatedTaskId repeated_task_id, std::uint64_t repeat_num) {
    PostRepeatedTask_(std::move(task), delta, repeated_task_id, repeat_num);
}

void Executor::ExecutorTimer::PostRepeatedTask_(Task task, const std::chrono::microseconds& delta, RepeatedTaskId repeated_task_id, std::uint64_t repeat_num) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (repeated_id_state_set_.find(repeated_task_id) == repeated_id_state_set_.end() || repeat_num == 0) {
        return;
    }

    task();
    Task func = std::bind(&Executor::ExecutorTimer::PostTask_, this, std::move(task), delta, repeated_task_id, repeat_num - 1);
    InternalS s;
    s.time_point = std::chrono::high_resolution_clock::now() + delta;
    s.repeated_id = repeated_task_id;
    s.task = std::move(func);

    queue_.push(std::move(s));
    lock.unlock();
    cond_.notify_all();
}

}
}