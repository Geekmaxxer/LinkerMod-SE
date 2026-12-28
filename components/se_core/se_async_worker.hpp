#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace se::async_worker {

inline constexpr std::size_t kWorkerThreadCount = 2u;
inline constexpr std::size_t kMaxQueuedJobs = 256u;
inline constexpr std::size_t kMaxDecompressedBytes = 16u * 1024u * 1024u; // 16 MiB cap

// =========================================================================
// Synchronous LZ4 & Base64 Helpers
// Wire format: [4-byte little-endian uncompressed length] + [LZ4 block bytes]
// =========================================================================

bool CompressLZ4(std::string_view input, std::string& outCompressed);
bool DecompressLZ4(std::string_view compressed,
                   std::string& outData,
                   std::size_t maxBytes = kMaxDecompressedBytes);

bool CompressLZ4Base64(std::string_view input, std::string& outB64);
bool DecompressLZ4Base64(std::string_view b64,
                         std::string& outData,
                         std::size_t maxBytes = kMaxDecompressedBytes);

// =========================================================================
// Bounded Background Async Worker Pool
// =========================================================================

enum class AsyncJobKind : std::uint8_t {
    WriteFile = 0,
    ReadFile,
    JsonParse,
    JsonStringify,
    HashFile
};

struct AsyncJobResult {
    std::uint32_t jobId = 0u;
    AsyncJobKind kind = AsyncJobKind::WriteFile;
    bool success = false;
    std::string callbackTag;
    std::string data;
    std::string error;
    int scriptInst = 0;
};

class AsyncWorkerPool {
public:
    AsyncWorkerPool() = default;
    ~AsyncWorkerPool();

    AsyncWorkerPool(const AsyncWorkerPool&) = delete;
    AsyncWorkerPool& operator=(const AsyncWorkerPool&) = delete;

    // Sandboxed async file write (atomic write via se::sfs::AtomicWriteFile).
    bool SubmitWriteFile(std::uint32_t jobId,
                         const std::filesystem::path& sandboxRoot,
                         std::string_view relPath,
                         std::string data,
                         bool compressLz4,
                         std::string callbackTag,
                         int scriptInst = 0);

    // Sandboxed async file read (optional LZ4 decompression).
    bool SubmitReadFile(std::uint32_t jobId,
                        const std::filesystem::path& sandboxRoot,
                        std::string_view relPath,
                        bool decompressLz4,
                        std::string callbackTag,
                        int scriptInst = 0);

    // Off-thread JSON parse and canonical normalization.
    bool SubmitJsonParse(std::uint32_t jobId,
                         std::string jsonText,
                         std::string callbackTag,
                         int scriptInst = 0);

    // Off-thread JSON parse and re-stringify (compact or pretty).
    bool SubmitJsonStringify(std::uint32_t jobId,
                             std::string jsonText,
                             bool pretty,
                             std::string callbackTag,
                             int scriptInst = 0);

    // Sandboxed async SHA-256 file hash via se::Sha256File.
    bool SubmitHashFile(std::uint32_t jobId,
                        const std::filesystem::path& sandboxRoot,
                        std::string_view relPath,
                        std::string callbackTag,
                        int scriptInst = 0);

    // Drains completed jobs on the owning VM thread. Lock-free fast-path when empty.
    // Pass scriptInst < 0 to drain all instances, or >= 0 for a specific VM instance.
    std::size_t PollCompleted(std::vector<AsyncJobResult>& out, int scriptInst = -1);

    // Cancels queued/completed callbacks and drops in-flight stale results.
    // Pass scriptInst < 0 to reset all instances, or >= 0 for a specific VM instance.
    void ResetInstance(int scriptInst = -1);

    // Cleanly stops and joins all worker threads. Safe to call multiple times or when idle.
    void ShutdownAndDrain();

    bool HasCompletedJobs() const noexcept;
    bool IsRunning() const noexcept;
    std::size_t PendingJobCount() const;
    std::size_t CompletedJobCount() const;

private:
    struct JobItem {
        std::uint32_t jobId = 0u;
        AsyncJobKind kind = AsyncJobKind::WriteFile;
        int scriptInst = 0;
        std::uint64_t globalEpoch = 0u;
        std::uint64_t instEpoch = 0u;
        std::filesystem::path sandboxRoot;
        std::string relPath;
        std::string payload;
        bool flag = false; // compressLz4 / decompressLz4 / pretty
        std::string callbackTag;
    };

    void EnsureStartedLocked();
    std::uint64_t GetInstanceEpochLocked(int scriptInst) const;
    bool EnqueueJob(JobItem job);
    void WorkerLoop();
    static AsyncJobResult ExecuteJob(const JobItem& job);

    mutable std::mutex lifecycleMutex_;
    mutable std::mutex queueMutex_;
    std::condition_variable cv_;
    std::deque<JobItem> queue_;
    std::vector<std::thread> workers_;
    bool shuttingDown_ = false;
    std::size_t inFlightCount_ = 0u;
    std::uint64_t globalEpoch_ = 1u;
    std::unordered_map<int, std::uint64_t> instanceEpochs_;

    mutable std::mutex completedMutex_;
    std::deque<AsyncJobResult> completed_;

    std::atomic<bool> started_{false};
    std::atomic<std::size_t> pendingCompletions_{0u};
};

// =========================================================================
// Global Pool Facade
// =========================================================================

AsyncWorkerPool& GlobalPool();
std::uint32_t NextJobId() noexcept;

bool SubmitWriteFile(std::uint32_t jobId,
                     const std::filesystem::path& sandboxRoot,
                     std::string_view relPath,
                     std::string data,
                     bool compressLz4,
                     std::string callbackTag,
                     int scriptInst = 0);

bool SubmitReadFile(std::uint32_t jobId,
                    const std::filesystem::path& sandboxRoot,
                    std::string_view relPath,
                    bool decompressLz4,
                    std::string callbackTag,
                    int scriptInst = 0);

bool SubmitJsonParse(std::uint32_t jobId,
                     std::string jsonText,
                     std::string callbackTag,
                     int scriptInst = 0);

bool SubmitJsonStringify(std::uint32_t jobId,
                         std::string jsonText,
                         bool pretty,
                         std::string callbackTag,
                         int scriptInst = 0);

bool SubmitHashFile(std::uint32_t jobId,
                    const std::filesystem::path& sandboxRoot,
                    std::string_view relPath,
                    std::string callbackTag,
                    int scriptInst = 0);

std::size_t PollCompleted(std::vector<AsyncJobResult>& out, int scriptInst = -1);
void ResetInstance(int scriptInst = -1);
void ShutdownAndDrain();
void NotifyProcessDetach() noexcept;
bool HasCompletedJobs() noexcept;
bool IsRunning() noexcept;
std::size_t PendingJobCount();
std::size_t CompletedJobCount();

} // namespace se::async_worker
