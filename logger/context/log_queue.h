#pragma once

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <queue>
#include <string>

namespace logger {
namespace ctx {

class LogQueue {
public:
    explicit LogQueue(std::size_t capacity);

    // Wait for space and copy the record into the queue. Return false after Close().
    bool Push(const std::string& record);

    // Wait for a record. Return false once the closed queue has been drained.
    bool WaitPop(std::string& record);

    void Close();

private:
    const std::size_t capacity_;
    std::queue<std::string> records_;
    std::mutex mutex_;
    std::condition_variable not_empty_;
    std::condition_variable not_full_;
    bool closed_{false};
};

}  // namespace ctx
}  // namespace logger
