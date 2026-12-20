#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace se::sfs {

inline constexpr std::size_t kMaxHandles = 64u;
inline constexpr std::size_t kMaxFileBytes = 16u * 1024u * 1024u; // 16 MiB cap
inline constexpr std::size_t kMaxRelPathLen = 240u;

// Strictly validates and resolves relPath inside userdataRoot.
// Rejects traversal ('..'), drive letters, NTFS ADS (':'), absolute/UNC paths,
// reserved Windows device names, symlinks/reparse points, and forbidden executable
// extensions when forWrite is true.
bool ResolveSandboxPath(const std::filesystem::path& userdataRoot,
                        std::string_view relPath,
                        bool forWrite,
                        std::filesystem::path& outAbsPath,
                        std::string* outReason = nullptr);

// Validates a directory path inside userdataRoot (relDir may be "" or "." for root).
bool ResolveSandboxDir(const std::filesystem::path& userdataRoot,
                       std::string_view relDir,
                       std::filesystem::path& outAbsDir,
                       std::string* outReason = nullptr);

// Strictly validates and resolves a read-only mod asset (images, shaders, audio).
// Rejects traversal ('..'), drive letters, UNC, ADS (':'), reserved Windows names,
// symlinks/reparse points, and extensions not in allowedExts (case-insensitive).
// Checks <userdataRoot>/<relPath> first; if not present, checks <modRoot>/<relPath>
// where modRoot is userdataRoot.parent_path().
bool ResolveReadableModAsset(const std::filesystem::path& userdataRoot,
                             std::string_view relPath,
                             const std::vector<std::string>& allowedExts,
                             std::filesystem::path& outAbsPath,
                             std::string* outReason = nullptr);

// Atomically writes data to absPath using temp-file + flush + MoveFileExW/rename.
bool AtomicWriteFile(const std::filesystem::path& absPath, std::string_view data);

class SandboxFileManager {
public:
    SandboxFileManager() = default;
    ~SandboxFileManager();

    void SetRoot(const std::filesystem::path& userdataRoot);
    std::filesystem::path GetRoot() const;

    // Modes: "r", "w", "a", "rw". Returns handle in [1..kMaxHandles], or 0 on failure.
    int Open(std::string_view relPath, std::string_view mode);
    bool Close(int handle);
    void CloseAll();
    std::size_t OpenHandleCount() const;

    bool ReadAllHandle(int handle, std::string& outData);
    bool ReadAllPath(std::string_view relPath, std::string& outData) const;
    bool ReadLine(int handle, std::string& outLine, bool& outEof);
    bool Write(int handle, std::string_view data);
    bool WriteLine(int handle, std::string_view line);
    bool WriteAllPath(std::string_view relPath, std::string_view data) const;

    bool Exists(std::string_view relPath) const;
    bool Delete(std::string_view relPath);
    bool FileSize(std::string_view relPath, std::int64_t& outSize) const;
    bool ListFiles(std::string_view relDir, std::string_view extFilter,
                   std::vector<std::string>& outRelPaths) const;
    bool MakeDir(std::string_view relDir) const;
    bool ResolveReadableAsset(std::string_view relPath,
                              const std::vector<std::string>& allowedExts,
                              std::filesystem::path& outAbsPath,
                              std::string* outReason = nullptr) const;
    bool ResolveWritablePath(std::string_view relPath,
                             std::filesystem::path& outAbsPath,
                             std::string* outReason = nullptr) const;

private:
    struct HandleSlot {
        bool inUse = false;
        bool readable = false;
        bool writable = false;
        std::filesystem::path absPath;
        std::unique_ptr<std::fstream> stream;
    };

    mutable std::mutex mutex_;
    std::filesystem::path root_;
    HandleSlot slots_[kMaxHandles]{};
};

SandboxFileManager& GlobalFs();

} // namespace se::sfs
