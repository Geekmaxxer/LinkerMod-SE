#include "se_async_worker.hpp"
#include "se_json.hpp"
#include "se_sandbox_fs.hpp"
#include "se_sha256.hpp"
#include "se_stdlib.hpp"
#include "../shared/lz4/lz4.h"

#include <algorithm>
#include <exception>
#include <fstream>
#include <utility>

namespace se::async_worker {
namespace {

constexpr std::size_t kLz4HeaderBytes = 4u;

void WriteLeU32(char* dst, std::uint32_t val) noexcept {
    dst[0] = static_cast<char>(val & 0xFFu);
    dst[1] = static_cast<char>((val >> 8) & 0xFFu);
    dst[2] = static_cast<char>((val >> 16) & 0xFFu);
    dst[3] = static_cast<char>((val >> 24) & 0xFFu);
}

std::uint32_t ReadLeU32(const char* src) noexcept {
    const auto b0 = static_cast<std::uint32_t>(static_cast<unsigned char>(src[0]));
    const auto b1 = static_cast<std::uint32_t>(static_cast<unsigned char>(src[1]));
    const auto b2 = static_cast<std::uint32_t>(static_cast<unsigned char>(src[2]));
    const auto b3 = static_cast<std::uint32_t>(static_cast<unsigned char>(src[3]));
    return b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
}

bool ReadBinaryFileBounded(const std::filesystem::path& absPath,
                           std::size_t maxBytes,
                           std::string& outData,
                           std::string& outError) {
    outData.clear();
    std::error_code ec;
    if (!std::filesystem::exists(absPath, ec) || ec) {
        outError = "file does not exist";
        return false;
    }
    if (!std::filesystem::is_regular_file(absPath, ec) || ec) {
        outError = "path is not a regular file";
        return false;
    }
    const auto fsize = std::filesystem::file_size(absPath, ec);
    if (ec) {
        outError = "failed to query file size";
        return false;
    }
    if (fsize > maxBytes) {
        outError = "file exceeds maximum size limit";
        return false;
    }

    std::ifstream ifs(absPath, std::ios::binary);
    if (!ifs.is_open()) {
        outError = "failed to open file for reading";
        return false;
    }

    outData.resize(static_cast<std::size_t>(fsize));
    if (fsize > 0u) {
        ifs.read(outData.data(), static_cast<std::streamsize>(fsize));
        if (!ifs || static_cast<std::size_t>(ifs.gcount()) != static_cast<std::size_t>(fsize)) {
            outData.clear();
            outError = "failed to read complete file";
            return false;
        }
    }
    return true;
}

std::atomic<std::uint32_t> g_nextJobId{1u};
std::atomic<bool> g_processDetaching{false};

} // namespace

// =========================================================================
// Synchronous LZ4 & Base64 Helpers
// =========================================================================

bool CompressLZ4(std::string_view input, std::string& outCompressed) {
    outCompressed.clear();
    if (input.size() > kMaxDecompressedBytes ||
        input.size() > static_cast<std::size_t>(LZ4_MAX_INPUT_SIZE)) {
        return false;
    }

    const auto origLen = static_cast<std::uint32_t>(input.size());
    if (origLen == 0u) {
        outCompressed.resize(kLz4HeaderBytes);
        WriteLeU32(outCompressed.data(), 0u);
        return true;
    }

    const int srcSize = static_cast<int>(origLen);
    const int bound = LZ4_compressBound(srcSize);
    if (bound <= 0) {
        return false;
    }

    outCompressed.resize(kLz4HeaderBytes + static_cast<std::size_t>(bound));
    WriteLeU32(outCompressed.data(), origLen);

    const int compSize = LZ4_compress_default(
        input.data(),
        outCompressed.data() + kLz4HeaderBytes,
        srcSize,
        bound);
    if (compSize <= 0) {
        outCompressed.clear();
        return false;
    }

    outCompressed.resize(kLz4HeaderBytes + static_cast<std::size_t>(compSize));
    return true;
}

bool DecompressLZ4(std::string_view compressed,
                   std::string& outData,
                   std::size_t maxBytes) {
    outData.clear();
    if (compressed.size() < kLz4HeaderBytes) {
        return false;
    }

    const std::size_t effectiveCap = std::min(maxBytes, kMaxDecompressedBytes);
    const std::uint32_t origLen = ReadLeU32(compressed.data());
    if (static_cast<std::size_t>(origLen) > effectiveCap) {
        return false;
    }

    const std::size_t compBlockSize = compressed.size() - kLz4HeaderBytes;
    if (origLen == 0u) {
        // Reject trailing garbage on empty compressed payload.
        return compBlockSize == 0u;
    }
    if (compBlockSize == 0u ||
        compBlockSize > static_cast<std::size_t>(LZ4_MAX_INPUT_SIZE)) {
        return false;
    }

    outData.resize(static_cast<std::size_t>(origLen));
    const int decSize = LZ4_decompress_safe(
        compressed.data() + kLz4HeaderBytes,
        outData.data(),
        static_cast<int>(compBlockSize),
        static_cast<int>(origLen));
    if (decSize < 0 || static_cast<std::uint32_t>(decSize) != origLen) {
        outData.clear();
        return false;
    }
    return true;
}

bool CompressLZ4Base64(std::string_view input, std::string& outB64) {
    outB64.clear();
    std::string compressed;
    if (!CompressLZ4(input, compressed)) {
        return false;
    }
    outB64 = se::stdlib::Base64Encode(compressed);
    return true;
}

bool DecompressLZ4Base64(std::string_view b64,
                         std::string& outData,
                         std::size_t maxBytes) {
    outData.clear();
    if (b64.empty()) {
        return false;
    }
    std::string raw;
    if (!se::stdlib::Base64Decode(b64, raw)) {
        return false;
    }
    return DecompressLZ4(raw, outData, maxBytes);
}

// =========================================================================
// Bounded Background Async Worker Pool
// =========================================================================

AsyncWorkerPool::~AsyncWorkerPool() {
    if (g_processDetaching.load(std::memory_order_acquire)) {
        started_.store(false, std::memory_order_release);
        pendingCompletions_.store(0u, std::memory_order_release);
        for (std::thread& t : workers_) {
            if (t.joinable()) {
                t.detach();
            }
        }
        return;
    }
    ShutdownAndDrain();
}

void AsyncWorkerPool::EnsureStartedLocked() {
    if (!workers_.empty()) {
        return;
    }
    shuttingDown_ = false;
    workers_.reserve(kWorkerThreadCount);
    for (std::size_t i = 0u; i < kWorkerThreadCount; ++i) {
        workers_.emplace_back(&AsyncWorkerPool::WorkerLoop, this);
    }
    started_.store(true, std::memory_order_release);
}

std::uint64_t AsyncWorkerPool::GetInstanceEpochLocked(int scriptInst) const {
    auto it = instanceEpochs_.find(scriptInst);
    return (it != instanceEpochs_.end()) ? it->second : 0u;
}

bool AsyncWorkerPool::EnqueueJob(JobItem job) {
    if (g_processDetaching.load(std::memory_order_acquire)) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lifeLock(lifecycleMutex_);
        if (g_processDetaching.load(std::memory_order_acquire)) {
            return false;
        }
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (shuttingDown_ || queue_.size() >= kMaxQueuedJobs) {
            return false;
        }
        EnsureStartedLocked();
        job.globalEpoch = globalEpoch_;
        job.instEpoch = GetInstanceEpochLocked(job.scriptInst);
        queue_.push_back(std::move(job));
    }
    cv_.notify_one();
    return true;
}

bool AsyncWorkerPool::SubmitWriteFile(std::uint32_t jobId,
                                      const std::filesystem::path& sandboxRoot,
                                      std::string_view relPath,
                                      std::string data,
                                      bool compressLz4,
                                      std::string callbackTag,
                                      int scriptInst) {
    if (data.size() > se::sfs::kMaxFileBytes) {
        return false;
    }
    std::filesystem::path validated;
    if (!se::sfs::ResolveSandboxPath(sandboxRoot, relPath, true, validated, nullptr)) {
        return false;
    }

    JobItem job;
    job.jobId = jobId;
    job.kind = AsyncJobKind::WriteFile;
    job.scriptInst = scriptInst;
    job.sandboxRoot = sandboxRoot;
    job.relPath = std::string(relPath);
    job.payload = std::move(data);
    job.flag = compressLz4;
    job.callbackTag = std::move(callbackTag);
    return EnqueueJob(std::move(job));
}

bool AsyncWorkerPool::SubmitReadFile(std::uint32_t jobId,
                                     const std::filesystem::path& sandboxRoot,
                                     std::string_view relPath,
                                     bool decompressLz4,
                                     std::string callbackTag,
                                     int scriptInst) {
    std::filesystem::path validated;
    if (!se::sfs::ResolveSandboxPath(sandboxRoot, relPath, false, validated, nullptr)) {
        return false;
    }

    JobItem job;
    job.jobId = jobId;
    job.kind = AsyncJobKind::ReadFile;
    job.scriptInst = scriptInst;
    job.sandboxRoot = sandboxRoot;
    job.relPath = std::string(relPath);
    job.flag = decompressLz4;
    job.callbackTag = std::move(callbackTag);
    return EnqueueJob(std::move(job));
}

bool AsyncWorkerPool::SubmitJsonParse(std::uint32_t jobId,
                                      std::string jsonText,
                                      std::string callbackTag,
                                      int scriptInst) {
    if (jsonText.size() > se::sfs::kMaxFileBytes) {
        return false;
    }
    JobItem job;
    job.jobId = jobId;
    job.kind = AsyncJobKind::JsonParse;
    job.scriptInst = scriptInst;
    job.payload = std::move(jsonText);
    job.callbackTag = std::move(callbackTag);
    return EnqueueJob(std::move(job));
}

bool AsyncWorkerPool::SubmitJsonStringify(std::uint32_t jobId,
                                          std::string jsonText,
                                          bool pretty,
                                          std::string callbackTag,
                                          int scriptInst) {
    if (jsonText.size() > se::sfs::kMaxFileBytes) {
        return false;
    }
    JobItem job;
    job.jobId = jobId;
    job.kind = AsyncJobKind::JsonStringify;
    job.scriptInst = scriptInst;
    job.payload = std::move(jsonText);
    job.flag = pretty;
    job.callbackTag = std::move(callbackTag);
    return EnqueueJob(std::move(job));
}

bool AsyncWorkerPool::SubmitHashFile(std::uint32_t jobId,
                                     const std::filesystem::path& sandboxRoot,
                                     std::string_view relPath,
                                     std::string callbackTag,
                                     int scriptInst) {
    std::filesystem::path validated;
    if (!se::sfs::ResolveSandboxPath(sandboxRoot, relPath, false, validated, nullptr)) {
        return false;
    }

    JobItem job;
    job.jobId = jobId;
    job.kind = AsyncJobKind::HashFile;
    job.scriptInst = scriptInst;
    job.sandboxRoot = sandboxRoot;
    job.relPath = std::string(relPath);
    job.callbackTag = std::move(callbackTag);
    return EnqueueJob(std::move(job));
}

AsyncJobResult AsyncWorkerPool::ExecuteJob(const JobItem& job) {
    AsyncJobResult res;
    res.jobId = job.jobId;
    res.kind = job.kind;
    res.callbackTag = job.callbackTag;
    res.scriptInst = job.scriptInst;
    res.success = false;

    switch (job.kind) {
    case AsyncJobKind::WriteFile: {
        std::filesystem::path absPath;
        std::string reason;
        if (!se::sfs::ResolveSandboxPath(job.sandboxRoot, job.relPath, true, absPath, &reason)) {
            res.error = reason.empty() ? "sandbox path rejected" : std::move(reason);
            return res;
        }
        if (job.flag) {
            std::string compressed;
            if (!CompressLZ4(job.payload, compressed)) {
                res.error = "lz4 compression failed";
                return res;
            }
            if (!se::sfs::AtomicWriteFile(absPath, compressed)) {
                res.error = "atomic write failed";
                return res;
            }
        } else {
            if (!se::sfs::AtomicWriteFile(absPath, job.payload)) {
                res.error = "atomic write failed";
                return res;
            }
        }
        res.success = true;
        return res;
    }

    case AsyncJobKind::ReadFile: {
        std::filesystem::path absPath;
        std::string reason;
        if (!se::sfs::ResolveSandboxPath(job.sandboxRoot, job.relPath, false, absPath, &reason)) {
            res.error = reason.empty() ? "sandbox path rejected" : std::move(reason);
            return res;
        }
        std::string raw;
        if (!ReadBinaryFileBounded(absPath, se::sfs::kMaxFileBytes, raw, res.error)) {
            return res;
        }
        if (job.flag) {
            std::string decompressed;
            if (!DecompressLZ4(raw, decompressed, kMaxDecompressedBytes)) {
                res.error = "lz4 decompression failed";
                return res;
            }
            res.data = std::move(decompressed);
        } else {
            res.data = std::move(raw);
        }
        res.success = true;
        return res;
    }

    case AsyncJobKind::JsonParse: {
        se::json::JsonValue parsed;
        std::string err;
        if (!se::json::Parse(job.payload, parsed, &err)) {
            res.error = err.empty() ? "json parse failed" : std::move(err);
            return res;
        }
        res.data = se::json::Stringify(parsed, false);
        res.success = true;
        return res;
    }

    case AsyncJobKind::JsonStringify: {
        se::json::JsonValue parsed;
        std::string err;
        if (!se::json::Parse(job.payload, parsed, &err)) {
            res.error = err.empty() ? "json parse failed" : std::move(err);
            return res;
        }
        res.data = se::json::Stringify(parsed, job.flag);
        res.success = true;
        return res;
    }

    case AsyncJobKind::HashFile: {
        std::filesystem::path absPath;
        std::string reason;
        if (!se::sfs::ResolveSandboxPath(job.sandboxRoot, job.relPath, false, absPath, &reason)) {
            res.error = reason.empty() ? "sandbox path rejected" : std::move(reason);
            return res;
        }
        std::error_code ec;
        if (!std::filesystem::exists(absPath, ec) ||
            !std::filesystem::is_regular_file(absPath, ec)) {
            res.error = "file does not exist";
            return res;
        }
        std::string hex = se::Sha256File(absPath);
        if (hex.empty()) {
            res.error = "sha256 computation failed";
            return res;
        }
        res.data = std::move(hex);
        res.success = true;
        return res;
    }
    }

    res.error = "unknown async job kind";
    return res;
}

void AsyncWorkerPool::WorkerLoop() {
    for (;;) {
        JobItem job;
        {
            std::unique_lock<std::mutex> lock(queueMutex_);
            cv_.wait(lock, [this]() { return shuttingDown_ || !queue_.empty(); });
            if (shuttingDown_) {
                return;
            }
            job = std::move(queue_.front());
            queue_.pop_front();
            ++inFlightCount_;
        }

        AsyncJobResult result;
        try {
            result = ExecuteJob(job);
        } catch (const std::exception& e) {
            result = AsyncJobResult{};
            result.jobId = job.jobId;
            result.kind = job.kind;
            result.callbackTag = job.callbackTag;
            result.scriptInst = job.scriptInst;
            result.success = false;
            result.error = std::string("worker exception: ") + e.what();
        } catch (...) {
            result = AsyncJobResult{};
            result.jobId = job.jobId;
            result.kind = job.kind;
            result.callbackTag = job.callbackTag;
            result.scriptInst = job.scriptInst;
            result.success = false;
            result.error = "worker unknown exception";
        }

        {
            std::lock_guard<std::mutex> qLock(queueMutex_);
            if (inFlightCount_ > 0u) {
                --inFlightCount_;
            }
            const bool stale = shuttingDown_ ||
                               (job.globalEpoch != globalEpoch_) ||
                               (job.instEpoch != GetInstanceEpochLocked(job.scriptInst));
            if (!stale) {
                std::lock_guard<std::mutex> cLock(completedMutex_);
                completed_.push_back(std::move(result));
                pendingCompletions_.store(completed_.size(), std::memory_order_release);
            }
        }
    }
}

std::size_t AsyncWorkerPool::PollCompleted(std::vector<AsyncJobResult>& out, int scriptInst) {
    out.clear();
    if (pendingCompletions_.load(std::memory_order_acquire) == 0u) {
        return 0u;
    }

    std::lock_guard<std::mutex> cLock(completedMutex_);
    if (completed_.empty()) {
        pendingCompletions_.store(0u, std::memory_order_release);
        return 0u;
    }

    if (scriptInst < 0) {
        out.reserve(completed_.size());
        while (!completed_.empty()) {
            out.push_back(std::move(completed_.front()));
            completed_.pop_front();
        }
    } else {
        std::deque<AsyncJobResult> remaining;
        while (!completed_.empty()) {
            AsyncJobResult item = std::move(completed_.front());
            completed_.pop_front();
            if (item.scriptInst == scriptInst) {
                out.push_back(std::move(item));
            } else {
                remaining.push_back(std::move(item));
            }
        }
        completed_.swap(remaining);
    }

    pendingCompletions_.store(completed_.size(), std::memory_order_release);
    return out.size();
}

void AsyncWorkerPool::ResetInstance(int scriptInst) {
    if (!started_.load(std::memory_order_acquire) &&
        pendingCompletions_.load(std::memory_order_acquire) == 0u) {
        return;
    }

    std::lock_guard<std::mutex> qLock(queueMutex_);
    if (scriptInst < 0) {
        ++globalEpoch_;
        queue_.clear();
        std::lock_guard<std::mutex> cLock(completedMutex_);
        completed_.clear();
        pendingCompletions_.store(0u, std::memory_order_release);
    } else {
        ++instanceEpochs_[scriptInst];
        std::deque<JobItem> keptJobs;
        while (!queue_.empty()) {
            JobItem item = std::move(queue_.front());
            queue_.pop_front();
            if (item.scriptInst != scriptInst) {
                keptJobs.push_back(std::move(item));
            }
        }
        queue_.swap(keptJobs);

        std::lock_guard<std::mutex> cLock(completedMutex_);
        std::deque<AsyncJobResult> keptResults;
        while (!completed_.empty()) {
            AsyncJobResult item = std::move(completed_.front());
            completed_.pop_front();
            if (item.scriptInst != scriptInst) {
                keptResults.push_back(std::move(item));
            }
        }
        completed_.swap(keptResults);
        pendingCompletions_.store(completed_.size(), std::memory_order_release);
    }
}

void AsyncWorkerPool::ShutdownAndDrain() {
    if (g_processDetaching.load(std::memory_order_acquire)) {
        started_.store(false, std::memory_order_release);
        pendingCompletions_.store(0u, std::memory_order_release);
        for (std::thread& t : workers_) {
            if (t.joinable()) {
                t.detach();
            }
        }
        return;
    }

    std::lock_guard<std::mutex> lifeLock(lifecycleMutex_);

    std::vector<std::thread> toJoin;
    {
        std::lock_guard<std::mutex> qLock(queueMutex_);
        if (workers_.empty() &&
            !started_.load(std::memory_order_acquire) &&
            pendingCompletions_.load(std::memory_order_acquire) == 0u) {
            return;
        }
        shuttingDown_ = true;
        ++globalEpoch_;
        queue_.clear();
        toJoin.swap(workers_);

        std::lock_guard<std::mutex> cLock(completedMutex_);
        completed_.clear();
        pendingCompletions_.store(0u, std::memory_order_release);
    }

    cv_.notify_all();
    for (std::thread& t : toJoin) {
        if (t.joinable()) {
            t.join();
        }
    }

    {
        std::lock_guard<std::mutex> qLock(queueMutex_);
        shuttingDown_ = false;
        inFlightCount_ = 0u;
        started_.store(false, std::memory_order_release);
    }
}

bool AsyncWorkerPool::HasCompletedJobs() const noexcept {
    return pendingCompletions_.load(std::memory_order_acquire) != 0u;
}

bool AsyncWorkerPool::IsRunning() const noexcept {
    return started_.load(std::memory_order_acquire);
}

std::size_t AsyncWorkerPool::PendingJobCount() const {
    if (!started_.load(std::memory_order_acquire)) return 0u;
    std::lock_guard<std::mutex> lock(queueMutex_);
    return queue_.size() + inFlightCount_;
}

std::size_t AsyncWorkerPool::CompletedJobCount() const {
    return pendingCompletions_.load(std::memory_order_acquire);
}

// =========================================================================
// Global Pool Facade
// =========================================================================

AsyncWorkerPool& GlobalPool() {
    static AsyncWorkerPool instance;
    return instance;
}

std::uint32_t NextJobId() noexcept {
    std::uint32_t id = g_nextJobId.fetch_add(1u, std::memory_order_relaxed);
    if (id == 0u) {
        id = g_nextJobId.fetch_add(1u, std::memory_order_relaxed);
    }
    return id;
}

bool SubmitWriteFile(std::uint32_t jobId,
                     const std::filesystem::path& sandboxRoot,
                     std::string_view relPath,
                     std::string data,
                     bool compressLz4,
                     std::string callbackTag,
                     int scriptInst) {
    return GlobalPool().SubmitWriteFile(
        jobId, sandboxRoot, relPath, std::move(data), compressLz4, std::move(callbackTag), scriptInst);
}

bool SubmitReadFile(std::uint32_t jobId,
                    const std::filesystem::path& sandboxRoot,
                    std::string_view relPath,
                    bool decompressLz4,
                    std::string callbackTag,
                    int scriptInst) {
    return GlobalPool().SubmitReadFile(
        jobId, sandboxRoot, relPath, decompressLz4, std::move(callbackTag), scriptInst);
}

bool SubmitJsonParse(std::uint32_t jobId,
                     std::string jsonText,
                     std::string callbackTag,
                     int scriptInst) {
    return GlobalPool().SubmitJsonParse(
        jobId, std::move(jsonText), std::move(callbackTag), scriptInst);
}

bool SubmitJsonStringify(std::uint32_t jobId,
                         std::string jsonText,
                         bool pretty,
                         std::string callbackTag,
                         int scriptInst) {
    return GlobalPool().SubmitJsonStringify(
        jobId, std::move(jsonText), pretty, std::move(callbackTag), scriptInst);
}

bool SubmitHashFile(std::uint32_t jobId,
                    const std::filesystem::path& sandboxRoot,
                    std::string_view relPath,
                    std::string callbackTag,
                    int scriptInst) {
    return GlobalPool().SubmitHashFile(
        jobId, sandboxRoot, relPath, std::move(callbackTag), scriptInst);
}

std::size_t PollCompleted(std::vector<AsyncJobResult>& out, int scriptInst) {
    return GlobalPool().PollCompleted(out, scriptInst);
}

void ResetInstance(int scriptInst) {
    GlobalPool().ResetInstance(scriptInst);
}

void ShutdownAndDrain() {
    GlobalPool().ShutdownAndDrain();
}

void NotifyProcessDetach() noexcept {
    g_processDetaching.store(true, std::memory_order_release);
}

bool HasCompletedJobs() noexcept {
    return GlobalPool().HasCompletedJobs();
}

bool IsRunning() noexcept {
    return GlobalPool().IsRunning();
}

std::size_t PendingJobCount() {
    return GlobalPool().PendingJobCount();
}

std::size_t CompletedJobCount() {
    return GlobalPool().CompletedJobCount();
}

} // namespace se::async_worker
