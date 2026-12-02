#include "sinks/effective_sink.h"

#include <fstream>
#include <algorithm>
#include <stdexcept>

#include "compress/zlib_compress.h"
#include "compress/zstd_compress.h"
#include "crypt/aes_crypt.h"
#include "defer.h"
#include "formatter/effective_formatter.h"
#include "internal_log.h"
#include "utils/file_util.h"
#include "utils/sys_util.h"
#include "utils/timer_count.h"

namespace logger {

EffectiveSink::EffectiveSink(Conf conf, std::size_t queue_capacity)
    : conf_(std::move(conf)), log_queue_(queue_capacity) {
    LOG_INFO("EffectiveSink: dir={}, prefix={}, pub_key={}, interval={}, single_size={}, total_size={}",
            conf_.dir.string(), conf_.prefix, conf_.pub_key, conf_.interval.count(), conf_.single_size.count(),
            conf_.total_size.count());
    if (!std::filesystem::exists(conf_.dir)) {
        std::filesystem::create_directories(conf_.dir);
    }
    formatter_ = std::make_unique<EffectiveFormatter>();
    auto ecdh_key = crypt::GenECDHKey();
    auto client_pri = std::get<0>(ecdh_key);
    client_pub_key_ = std::get<1>(ecdh_key);
    LOG_INFO("EffectiveSink: client pub size {}", client_pub_key_.size());
    std::string svr_pub_key_bin = crypt::HexKeyToBinary(conf_.pub_key);
    std::string shared_secret = crypt::GenECDHSharedSecret(client_pri, svr_pub_key_bin);
    crypt_ = std::make_unique<crypt::AESCrypt>(shared_secret);
    compress_ = std::make_unique<compress::ZstdCompress>();
    master_cache_ = std::make_unique<MMapBuffer>(conf_.dir / "master_cache");
    slave_cache_ = std::make_unique<MMapBuffer>(conf_.dir / "slave_cache");
    if (!master_cache_ || !slave_cache_) {
        throw std::runtime_error("EffectiveSink::EffectiveSink: create mmap failed");
    }

    task_runner_ = NEW_TASK_RUNNER(10086);
    try {
        is_slave_free_.store(slave_cache_->Empty());
        if (!is_slave_free_.load() || !master_cache_->Empty()) {
            FlushCaches_();
        }

        worker_pool_.Start();
        worker_result_ = worker_pool_.SubmitTaskWithResult(&EffectiveSink::ProcessQueuedLogs_, this);
        if (!worker_result_) {
            throw std::runtime_error("EffectiveSink: could not start queue worker");
        }

        cleanup_task_id_ = POST_REPEATED_TASK(task_runner_, [this]() {
            try {
                ElimateFiles_();
            } catch (const std::exception& error) {
                LOG_ERROR("EffectiveSink: cleanup failed: {}", error.what());
            }
        }, conf_.interval, -1);
    } catch (...) {
        log_queue_.Close();
        if (worker_result_) {
            worker_result_->wait();
        }
        worker_pool_.Stop();
        WAIT_TASK_IDLE(task_runner_);
        EXECUTOR->RemoveTaskRunner(task_runner_);
        throw;
    }
}

EffectiveSink::~EffectiveSink() {
    EXECUTOR->CancelRepeatedTask(cleanup_task_id_);
    log_queue_.Close();
    worker_result_->wait();
    worker_pool_.Stop();

    try {
        Flush();
    } catch (const std::exception& error) {
        LOG_ERROR("EffectiveSink: shutdown flush failed: {}", error.what());
    } catch (...) {
        LOG_ERROR("EffectiveSink: shutdown flush failed");
    }

    WAIT_TASK_IDLE(task_runner_);
    EXECUTOR->RemoveTaskRunner(task_runner_);
}

void EffectiveSink::Log(const LogMsg& msg) {
    static thread_local MemoryBuf buf;
    formatter_->Format(msg, &buf);

    std::lock_guard<std::mutex> lock(submission_mutex_);
    if (!log_queue_.Push(buf)) {
        throw std::runtime_error("EffectiveSink: log queue is closed");
    }
    ++submitted_;
}

void EffectiveSink::SetFormatter(std::unique_ptr<Formatter> formatter) {}

void EffectiveSink::Flush() {
    TIMER_COUNT("Flush");
    std::lock_guard<std::mutex> submission_lock(submission_mutex_);
    std::exception_ptr worker_error;
    {
        std::unique_lock<std::mutex> completion_lock(completion_mutex_);
        completion_cv_.wait(completion_lock, [this]() {
            return completed_ == submitted_ || worker_error_;
        });
        worker_error = worker_error_;
    }

    FlushCaches_();
    if (worker_error) {
        std::rethrow_exception(worker_error);
    }
}

void EffectiveSink::ProcessQueuedLogs_() {
    try {
        std::string record;
        while (log_queue_.WaitPop(record)) {
            ProcessLog_(record);
            {
                std::lock_guard<std::mutex> lock(completion_mutex_);
                ++completed_;
            }
            completion_cv_.notify_one();
        }
    } catch (...) {
        {
            std::lock_guard<std::mutex> lock(completion_mutex_);
            worker_error_ = std::current_exception();
        }
        log_queue_.Close();
        completion_cv_.notify_one();
    }
}

void EffectiveSink::ProcessLog_(const std::string& buf) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (master_cache_->Empty()) {
            compress_->ResetStream();
        }

        compressed_buf_.resize(compress_->CompressedBound(buf.size()));
        std::size_t compressed_size = compress_->Compress(buf.data(), buf.size(), compressed_buf_.data(), compressed_buf_.size());

        if (compressed_size == 0) {
            throw std::runtime_error("EffectiveSink: compress failed");
        }

        encryped_buf_.clear();
        encryped_buf_.reserve(compressed_size + 16);
        crypt_->Encrypt(compressed_buf_.data(), compressed_size, encryped_buf_);

        if (encryped_buf_.empty()) {
            throw std::runtime_error("EffectiveSink: encrypt failed");
        }

        WriteToCache_(encryped_buf_.data(), encryped_buf_.size());
    }

    if (NeedCacheToFile_() && is_slave_free_.load()) {
        is_slave_free_.store(false);
        SwapCache_();
        PrepareToFile_();
    }
}

void EffectiveSink::FlushCaches_() {
    PrepareToFile_();
    WAIT_TASK_IDLE(task_runner_);
    if (!is_slave_free_.load()) {
        throw std::runtime_error("EffectiveSink: could not write the slave cache");
    }

    if (master_cache_->Empty()) {
        return;
    }
    is_slave_free_.store(false);
    SwapCache_();
    PrepareToFile_();
    WAIT_TASK_IDLE(task_runner_);
    if (!is_slave_free_.load()) {
        throw std::runtime_error("EffectiveSink: could not write the remaining cache");
    }
}

void EffectiveSink::SwapCache_() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::swap(master_cache_, slave_cache_);
}

bool EffectiveSink::NeedCacheToFile_() {
     return master_cache_->GetRatio() > 0.8;
}

void EffectiveSink::WriteToCache_(const void* data, std::uint32_t size) {
    detail::ItemHeader item_header;
    item_header.size = size;
    master_cache_->Push(&item_header, sizeof(item_header));
    master_cache_->Push(data, size);
}

void EffectiveSink::PrepareToFile_() {
    POST_TASK(task_runner_, [this]() {
        try {
            CacheToFile_();
        } catch (const std::exception& error) {
            LOG_ERROR("EffectiveSink: file task failed: {}", error.what());
        }
    });
}

void EffectiveSink::CacheToFile_() {
    TIMER_COUNT("CacheToFile_");
    if (is_slave_free_.load()) {
        return;
    }

    if (slave_cache_->Empty()) {
        is_slave_free_.store(true);
        return;
    }

    auto file_path = GetFilePath_();

    if (!log_stream_.is_open() || opened_log_path_ != file_path) {
        if (log_stream_.is_open()) {
            log_stream_.close();
        }

        log_stream_.open(file_path, std::ios::binary | std::ios::app);
        if (!log_stream_) {
            LOG_ERROR("EffectiveSink::CacheToFile_: open failed, path={}", file_path.string());
            return;
        }

        opened_log_path_ = file_path;
    }

    detail::ChunkHeader chunk_header;
    chunk_header.size = slave_cache_->Size();
    memcpy(chunk_header.pub_key, client_pub_key_.data(), client_pub_key_.size());

    log_stream_.write(reinterpret_cast<const char*>(&chunk_header), sizeof(chunk_header));
    log_stream_.write(reinterpret_cast<const char*>(slave_cache_->Data()), chunk_header.size);
    log_stream_.flush();

    if (!log_stream_) {
        LOG_ERROR("EffectiveSink::CacheToFile_: write failed, path={}", file_path.string());
        return;
    }

    slave_cache_->Clear();
    is_slave_free_.store(true);
}

std::filesystem::path EffectiveSink::GetFilePath_() {
    auto GetDateTimePath = [this]() -> std::filesystem::path {
        std::time_t now = std::time(nullptr);
        std::tm tm;
        LocalTime(&tm, &now);
        char time_buf[32] = {0};
        std::strftime(time_buf, sizeof(time_buf), "%Y%m%d%H%M%S", &tm);
        return (conf_.dir / (conf_.prefix + "_" + time_buf));
    };

    if (log_file_path_.empty()) {
        log_file_path_ = GetDateTimePath().string() + ".log";
    } else {
        auto file_size = fs::GetFileSize(log_file_path_);
        bytes single_bytes = space_cast<bytes>(conf_.single_size);
        if (file_size > single_bytes.count()) {
            auto date_time_path = GetDateTimePath();
            auto file_path = date_time_path.string() + ".log";
            if (std::filesystem::exists(file_path)) {
                int index = 0;
                for (auto& p : std::filesystem::directory_iterator(conf_.dir)) {
                    if (p.path().filename().string().find(date_time_path.filename().string()) != std::string::npos) {
                        ++index;
                    }
                }
                log_file_path_ = date_time_path.string() + "_" + std::to_string(index) + ".log";
            } else {
                log_file_path_ = file_path;
            }
        }
    }
    LOG_INFO("EffectiveSink::GetFilePath_: log_file_path={}", log_file_path_.string());
    return log_file_path_;
}

void EffectiveSink::ElimateFiles_() {
    LOG_INFO("EffectiveSink::ElimateFiles_: start");
    std::vector<std::filesystem::path> files;
    for (auto& p : std::filesystem::directory_iterator(conf_.dir)) {
        if (p.path().extension() == ".log") {
            files.push_back(p.path());
        }
    }

    std::sort(files.begin(), files.end(), [](const std::filesystem::path& lhs, const std::filesystem::path& rhs) {
        return std::filesystem::last_write_time(lhs) > std::filesystem::last_write_time(rhs);
    });

    std::size_t total_bytes = space_cast<bytes>(conf_.total_size).count();
    std::size_t used_bytes = 0;

    for (auto& file : files) {
        used_bytes += fs::GetFileSize(file);
        if (used_bytes > total_bytes) {
            LOG_INFO("EffectiveSink::ElimateFiles_: remove file={}", file.string());
            std::filesystem::remove(file);
        }
    }
}

}