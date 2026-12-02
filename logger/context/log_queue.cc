#include "context/log_queue.h"

#include <stdexcept>
#include <utility>

namespace logger {
namespace ctx {

LogQueue::LogQueue(std::size_t capacity) : capacity_(capacity) {
    if (capacity_ == 0) {
        throw std::invalid_argument("LogQueue capacity must be positive");
    }
}

bool LogQueue::Push(const std::string& record) {
    {
        std::unique_lock<std::mutex> lock(mutex_);
        not_full_.wait(lock, [this]() {
            return closed_ || records_.size() < capacity_;
        });

        if (closed_) {
            return false;
        }

        records_.push(record);
    }

    not_empty_.notify_one();
    return true;
}

bool LogQueue::WaitPop(std::string& record) {
    {
        std::unique_lock<std::mutex> lock(mutex_);
        not_empty_.wait(lock, [this]() {
            return closed_ || !records_.empty();
        });

        if (records_.empty()) {
            return false;
        }

        record = std::move(records_.front());
        records_.pop();
    }

    not_full_.notify_one();
    return true;
}

void LogQueue::Close() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
    }

    not_empty_.notify_all();
    not_full_.notify_all();
}

}  // namespace ctx
}  // namespace logger
