#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <fstream>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <future>

#include "compress/compress.h"
#include "context/context.h"
#include "crypt/crypt.h"
#include "mmap/mmap_buf.h"
#include "sinks/sink.h"
#include "space.h"
#include "context/log_queue.h"

namespace logger {

namespace detail {
struct ChunkHeader {
    static constexpr std::uint64_t kMagic = 0xdeadbeefdada1100;
    std::uint64_t magic;
    std::uint64_t size;
    char pub_key[128];

    ChunkHeader() : magic(kMagic), size(0) {}
};

struct ItemHeader {
    static constexpr std::uint32_t kMagic = 0xbe5fba11;
    std::uint32_t magic;
    std::uint32_t size;

    ItemHeader() : magic(kMagic), size(0) {}
};

}

class EffectiveSink final : public LogSink {
public:
    struct Conf {
        std::filesystem::path dir;
        std::string prefix;
        std::string pub_key;
        std::chrono::minutes interval{5};
        megabytes single_size{4};
        megabytes total_size{100};
    };

    explicit EffectiveSink(Conf conf, std::size_t queue_capacity = 1024);

    ~EffectiveSink() override;

    void Log(const LogMsg& msg) override;

    void SetFormatter(std::unique_ptr<Formatter> formatter) override;

    void Flush() override;

private:
    void SwapCache_();

    bool NeedCacheToFile_();

    void WriteToCache_(const void* data, std::uint32_t size);

    void PrepareToFile_();

    void CacheToFile_();

    std::filesystem::path GetFilePath_();

    void ElimateFiles_();

    void ProcessQueuedLogs_();

    void ProcessLog_(const std::string& buf);

    void FlushCaches_();

private:
    Conf conf_;
    std::mutex mutex_;
    std::unique_ptr<Formatter> formatter_;
    ctx::TaskRunnerTag task_runner_;
    ctx::RepeatedTaskId cleanup_task_id_;
    std::unique_ptr<crypt::Crypt> crypt_;
    std::unique_ptr<compress::Compression> compress_;
    std::unique_ptr<MMapBuffer> master_cache_;
    std::unique_ptr<MMapBuffer> slave_cache_;
    std::filesystem::path log_file_path_;
    
    std::ofstream log_stream_;
    std::filesystem::path opened_log_path_;

    std::string client_pub_key_;
    std::string compressed_buf_;
    std::string encryped_buf_;
    std::atomic<bool> is_slave_free_{true};

    ctx::LogQueue log_queue_;
    // Flush holds this lock until the file runner finishes the current batch.
    std::mutex submission_mutex_;
    std::size_t submitted_{0};
    std::mutex completion_mutex_;
    std::condition_variable completion_cv_;
    std::size_t completed_{0};
    std::exception_ptr worker_error_;

    ctx::ThreadPool worker_pool_{1};
    std::shared_ptr<std::future<void>> worker_result_;
};

}