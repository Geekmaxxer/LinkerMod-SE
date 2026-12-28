#include "se_sandbox_fs.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <limits>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace se::sfs {
namespace {

std::atomic<std::uint64_t> g_tmpSeq{1u};

std::string ToLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

#if defined(_WIN32)
std::wstring ToLowerAsciiWide(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t c : s) {
        if (c >= L'A' && c <= L'Z') {
            out.push_back(static_cast<wchar_t>(c + (L'a' - L'A')));
        } else {
            out.push_back(c);
        }
    }
    return out;
}

bool Utf8ToWide(std::string_view utf8, std::wstring& out) {
    out.clear();
    if (utf8.empty()) {
        return true;
    }
    if (utf8.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return false;
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        utf8.data(), static_cast<int>(utf8.size()),
        nullptr, 0);
    if (needed <= 0) {
        return false;
    }
    out.resize(static_cast<std::size_t>(needed));
    const int written = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        utf8.data(), static_cast<int>(utf8.size()),
        out.data(), needed);
    if (written != needed) {
        out.clear();
        return false;
    }
    return true;
}

std::string PathToUtf8(const std::filesystem::path& p, bool generic = false) {
    const std::wstring w = generic ? p.generic_wstring() : p.wstring();
    if (w.empty()) {
        return {};
    }
    if (w.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return {};
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0,
        w.data(), static_cast<int>(w.size()),
        nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    const int written = WideCharToMultiByte(
        CP_UTF8, 0,
        w.data(), static_cast<int>(w.size()),
        out.data(), needed, nullptr, nullptr);
    if (written != needed) {
        return {};
    }
    return out;
}
#else
std::string PathToUtf8(const std::filesystem::path& p, bool generic = false) {
    const auto u8 = generic ? p.generic_u8string() : p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}
#endif

bool IsReservedWindowsName(std::string_view segment) {
    std::string base = ToLowerAscii(segment);
    // Strip trailing dots/spaces, take stem before first '.', then strip trailing dots/spaces from stem
    while (!base.empty() && (base.back() == ' ' || base.back() == '.')) {
        base.pop_back();
    }
    const auto dot = base.find('.');
    if (dot != std::string::npos) {
        base.resize(dot);
    }
    while (!base.empty() && (base.back() == ' ' || base.back() == '.')) {
        base.pop_back();
    }
    if (base.empty()) return true;

    static constexpr const char* kReserved[] = {
        "con", "prn", "aux", "nul",
        "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
        "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"
    };
    for (const char* r : kReserved) {
        if (base == r) return true;
    }
    return false;
}

bool IsForbiddenWriteExtension(std::string_view filename) {
    const auto dot = filename.rfind('.');
    if (dot == std::string_view::npos) return false;
    const std::string ext = ToLowerAscii(filename.substr(dot));
    static constexpr const char* kForbidden[] = {
        ".exe", ".dll", ".bat", ".cmd", ".ps1", ".vbs", ".js",
        ".msi", ".scr", ".com", ".pif", ".reg", ".lnk", ".hta",
        ".cpl", ".sys", ".ocx", ".jar", ".wsf", ".sh", ".vbe",
        ".jse", ".msc", ".msp", ".ps2"
    };
    for (const char* f : kForbidden) {
        if (ext == f) return true;
    }
    return false;
}

bool IsReparseOrSymlink(const std::filesystem::path& p) {
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(p, ec);
    if (!ec && std::filesystem::is_symlink(st)) {
        return true;
    }
#if defined(_WIN32)
    const DWORD attrs = GetFileAttributesW(p.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        return true;
    }
#endif
    return false;
}

bool PathStartsWithNormalized(const std::filesystem::path& child,
                              const std::filesystem::path& parent) {
    auto cIt = child.begin();
    auto pIt = parent.begin();
    for (; pIt != parent.end(); ++pIt, ++cIt) {
        if (cIt == child.end()) return false;
#if defined(_WIN32)
        if (ToLowerAsciiWide(cIt->wstring()) != ToLowerAsciiWide(pIt->wstring())) {
            return false;
        }
#else
        if (*cIt != *pIt) {
            return false;
        }
#endif
    }
    return true;
}

bool ValidateAndSplitSegments(std::string_view relPath, bool allowEmpty,
                              std::vector<std::string>& outSegments,
                              std::string* outReason) {
    outSegments.clear();
    if (relPath.empty()) {
        if (allowEmpty) return true;
        if (outReason) *outReason = "empty path";
        return false;
    }
    if (relPath.size() > kMaxRelPathLen) {
        if (outReason) *outReason = "path exceeds max length";
        return false;
    }
    if (relPath[0] == '/' || relPath[0] == '\\') {
        if (outReason) *outReason = "absolute or UNC path rejected";
        return false;
    }
    for (unsigned char ch : relPath) {
        if (ch < 0x20u || ch == 0x7Fu) {
            if (outReason) *outReason = "control character rejected";
            return false;
        }
        if (ch == ':' || ch == '*' || ch == '?' || ch == '"' ||
            ch == '<' || ch == '>' || ch == '|') {
            if (outReason) *outReason = "forbidden character rejected";
            return false;
        }
    }

    std::size_t start = 0;
    while (start < relPath.size()) {
        std::size_t sep = relPath.find_first_of("/\\", start);
        if (sep == std::string_view::npos) sep = relPath.size();
        const std::string_view seg = relPath.substr(start, sep - start);
        start = (sep < relPath.size()) ? (sep + 1u) : relPath.size();

        if (seg.empty()) {
            if (outReason) *outReason = "empty path segment rejected";
            return false;
        }
        if (seg == ".") {
            if (allowEmpty) continue;
            if (outReason) *outReason = "dot segment rejected";
            return false;
        }
        if (seg == "..") {
            if (outReason) *outReason = "parent traversal rejected";
            return false;
        }
        if (seg.back() == ' ' || seg.back() == '.') {
            if (outReason) *outReason = "trailing dot or space rejected";
            return false;
        }
        if (IsReservedWindowsName(seg)) {
            if (outReason) *outReason = "reserved Windows device name rejected";
            return false;
        }
        outSegments.emplace_back(seg);
    }

    if (outSegments.empty() && !allowEmpty) {
        if (outReason) *outReason = "empty resolved path";
        return false;
    }
    return true;
}

bool CheckAncestorsAndConfinement(const std::filesystem::path& userdataRoot,
                                  const std::vector<std::string>& segments,
                                  std::filesystem::path& outAbsPath,
                                  std::string* outReason) {
    if (userdataRoot.empty()) {
        if (outReason) *outReason = "sandbox root not configured";
        return false;
    }
    std::error_code ec;
    std::filesystem::path canonRoot = std::filesystem::weakly_canonical(userdataRoot, ec);
    if (ec || canonRoot.empty()) {
        canonRoot = userdataRoot.lexically_normal();
    }
    if (IsReparseOrSymlink(canonRoot)) {
        if (outReason) *outReason = "sandbox root is symlink or reparse point";
        return false;
    }

    std::filesystem::path cur = canonRoot;
    for (const auto& seg : segments) {
#if defined(_WIN32)
        std::wstring wseg;
        if (!Utf8ToWide(seg, wseg)) {
            if (outReason) *outReason = "invalid UTF-8 path segment";
            return false;
        }
        cur /= std::filesystem::path(wseg);
#else
        cur /= std::filesystem::path(
            std::u8string_view(reinterpret_cast<const char8_t*>(seg.data()), seg.size()));
#endif
        if (IsReparseOrSymlink(cur)) {
            if (outReason) *outReason = "symlink or reparse point rejected";
            return false;
        }
    }

    std::filesystem::path canonTarget = std::filesystem::weakly_canonical(cur, ec);
    if (ec || canonTarget.empty()) {
        canonTarget = cur.lexically_normal();
    }
    if (!PathStartsWithNormalized(canonTarget, canonRoot)) {
        if (outReason) *outReason = "resolved path escaped sandbox root";
        return false;
    }

    outAbsPath = canonTarget;
    return true;
}

} // namespace

bool ResolveSandboxPath(const std::filesystem::path& userdataRoot,
                        std::string_view relPath,
                        bool forWrite,
                        std::filesystem::path& outAbsPath,
                        std::string* outReason) {
    outAbsPath.clear();
    std::vector<std::string> segments;
    if (!ValidateAndSplitSegments(relPath, false, segments, outReason)) {
        return false;
    }
    if (forWrite && IsForbiddenWriteExtension(segments.back())) {
        if (outReason) *outReason = "forbidden executable extension rejected";
        return false;
    }
    return CheckAncestorsAndConfinement(userdataRoot, segments, outAbsPath, outReason);
}

bool ResolveSandboxDir(const std::filesystem::path& userdataRoot,
                       std::string_view relDir,
                       std::filesystem::path& outAbsDir,
                       std::string* outReason) {
    outAbsDir.clear();
    std::vector<std::string> segments;
    if (!ValidateAndSplitSegments(relDir, true, segments, outReason)) {
        return false;
    }
    return CheckAncestorsAndConfinement(userdataRoot, segments, outAbsDir, outReason);
}

bool ResolveReadableModAsset(const std::filesystem::path& userdataRoot,
                             std::string_view relPath,
                             const std::vector<std::string>& allowedExts,
                             std::filesystem::path& outAbsPath,
                             std::string* outReason) {
    outAbsPath.clear();
    if (userdataRoot.empty()) {
        if (outReason) *outReason = "sandbox root not configured";
        return false;
    }
    std::vector<std::string> segments;
    if (!ValidateAndSplitSegments(relPath, false, segments, outReason)) {
        return false;
    }
    const std::string& filename = segments.back();
    if (IsForbiddenWriteExtension(filename)) {
        if (outReason) *outReason = "forbidden executable extension rejected";
        return false;
    }
    if (!allowedExts.empty()) {
        const auto dot = filename.rfind('.');
        if (dot == std::string::npos) {
            if (outReason) *outReason = "missing required file extension";
            return false;
        }
        const std::string ext = ToLowerAscii(std::string_view(filename).substr(dot));
        bool matched = false;
        for (const auto& allowed : allowedExts) {
            std::string norm = ToLowerAscii(allowed);
            if (!norm.empty() && norm[0] != '.') {
                norm.insert(norm.begin(), '.');
            }
            if (ext == norm) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            if (outReason) *outReason = "file extension not in allowlist";
            return false;
        }
    }

    // Check <modRoot>/userdata/<relPath> first
    std::filesystem::path userdataCandidate;
    if (CheckAncestorsAndConfinement(userdataRoot, segments, userdataCandidate, outReason)) {
        std::error_code ec;
        if (std::filesystem::exists(userdataCandidate, ec) &&
            std::filesystem::is_regular_file(userdataCandidate, ec)) {
            outAbsPath = userdataCandidate;
            return true;
        }
    }

    // Fallback: read-only mod-shipped asset inside <modRoot>/<relPath>
    const std::filesystem::path modRoot = userdataRoot.parent_path();
    if (modRoot.empty()) {
        if (outReason) *outReason = "asset not found in userdata";
        return false;
    }
    std::filesystem::path modCandidate;
    if (!CheckAncestorsAndConfinement(modRoot, segments, modCandidate, outReason)) {
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::exists(modCandidate, ec) ||
        !std::filesystem::is_regular_file(modCandidate, ec)) {
        if (outReason) *outReason = "asset file does not exist";
        return false;
    }
    outAbsPath = modCandidate;
    return true;
}

bool AtomicWriteFile(const std::filesystem::path& absPath, std::string_view data) {
    if (absPath.empty() || data.size() > kMaxFileBytes) {
        return false;
    }
    std::error_code ec;
    const auto parent = absPath.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) return false;
    }

    const std::uint64_t seq = g_tmpSeq.fetch_add(1u, std::memory_order_relaxed);
    std::filesystem::path tmpPath = absPath;
    tmpPath += ".lmse_tmp." + std::to_string(seq);

    {
        std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        if (!data.empty()) {
            ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
        }
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            std::filesystem::remove(tmpPath, ec);
            return false;
        }
    }

#if defined(_WIN32)
    if (!MoveFileExW(tmpPath.c_str(), absPath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    return true;
#else
    std::filesystem::rename(tmpPath, absPath, ec);
    if (ec) {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    return true;
#endif
}

SandboxFileManager::~SandboxFileManager() {
    CloseAll();
}

void SandboxFileManager::SetRoot(const std::filesystem::path& userdataRoot) {
    std::lock_guard<std::mutex> lock(mutex_);
    root_ = userdataRoot;
}

std::filesystem::path SandboxFileManager::GetRoot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return root_;
}

int SandboxFileManager::Open(std::string_view relPath, std::string_view mode) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool isRead = (mode == "r");
    const bool isWrite = (mode == "w");
    const bool isAppend = (mode == "a");
    const bool isReadWrite = (mode == "rw" || mode == "r+" || mode == "w+");
    if (!isRead && !isWrite && !isAppend && !isReadWrite) {
        return 0;
    }

    const bool forWrite = !isRead;
    std::filesystem::path absPath;
    if (!ResolveSandboxPath(root_, relPath, forWrite, absPath)) {
        return 0;
    }

    int freeIdx = -1;
    for (std::size_t i = 0; i < kMaxHandles; ++i) {
        if (!slots_[i].inUse) {
            freeIdx = static_cast<int>(i);
            break;
        }
    }
    if (freeIdx < 0) {
        return 0;
    }

    if (forWrite) {
        std::error_code ec;
        std::filesystem::create_directories(absPath.parent_path(), ec);
        if (ec) return 0;
    }

    std::ios::openmode om = std::ios::binary;
    if (isRead) {
        om |= std::ios::in;
    } else if (isWrite) {
        om |= std::ios::out | std::ios::trunc;
    } else if (isAppend) {
        om |= std::ios::out | std::ios::app;
    } else {
        om |= std::ios::in | std::ios::out;
        std::error_code ec;
        if (!std::filesystem::exists(absPath, ec)) {
            om |= std::ios::trunc;
        }
    }

    auto fs = std::make_unique<std::fstream>(absPath, om);
    if (!fs->is_open()) {
        return 0;
    }

    HandleSlot& slot = slots_[static_cast<std::size_t>(freeIdx)];
    slot.inUse = true;
    slot.readable = isRead || isReadWrite;
    slot.writable = forWrite;
    slot.absPath = std::move(absPath);
    slot.stream = std::move(fs);
    return freeIdx + 1;
}

bool SandboxFileManager::Close(int handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (handle <= 0 || static_cast<std::size_t>(handle) > kMaxHandles) {
        return false;
    }
    HandleSlot& slot = slots_[static_cast<std::size_t>(handle - 1)];
    if (!slot.inUse) {
        return false;
    }
    if (slot.stream) {
        slot.stream->flush();
        slot.stream->close();
        slot.stream.reset();
    }
    slot.inUse = false;
    slot.readable = false;
    slot.writable = false;
    slot.absPath.clear();
    return true;
}

void SandboxFileManager::CloseAll() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& slot : slots_) {
        if (slot.inUse) {
            if (slot.stream) {
                slot.stream->flush();
                slot.stream->close();
                slot.stream.reset();
            }
            slot.inUse = false;
            slot.readable = false;
            slot.writable = false;
            slot.absPath.clear();
        }
    }
}

std::size_t SandboxFileManager::OpenHandleCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t count = 0;
    for (const auto& s : slots_) {
        if (s.inUse) ++count;
    }
    return count;
}

bool SandboxFileManager::ReadAllHandle(int handle, std::string& outData) {
    outData.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    if (handle <= 0 || static_cast<std::size_t>(handle) > kMaxHandles) {
        return false;
    }
    HandleSlot& slot = slots_[static_cast<std::size_t>(handle - 1)];
    if (!slot.inUse || !slot.readable || !slot.stream) {
        return false;
    }
    slot.stream->clear();
    slot.stream->seekg(0, std::ios::end);
    const std::streampos endPos = slot.stream->tellg();
    if (endPos < 0 || static_cast<std::size_t>(endPos) > kMaxFileBytes) {
        return false;
    }
    const std::size_t sz = static_cast<std::size_t>(endPos);
    slot.stream->seekg(0, std::ios::beg);
    outData.resize(sz);
    if (sz > 0) {
        slot.stream->read(outData.data(), static_cast<std::streamsize>(sz));
        if (!slot.stream->good() && !slot.stream->eof()) {
            outData.clear();
            return false;
        }
        outData.resize(static_cast<std::size_t>(slot.stream->gcount()));
    }
    return true;
}

bool SandboxFileManager::ReadAllPath(std::string_view relPath, std::string& outData) const {
    outData.clear();
    std::filesystem::path absPath;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ResolveSandboxPath(root_, relPath, false, absPath)) {
            return false;
        }
    }
    std::error_code ec;
    const auto sz = std::filesystem::file_size(absPath, ec);
    if (ec || sz > kMaxFileBytes) {
        return false;
    }
    std::ifstream ifs(absPath, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    outData.resize(static_cast<std::size_t>(sz));
    if (sz > 0) {
        ifs.read(outData.data(), static_cast<std::streamsize>(sz));
        outData.resize(static_cast<std::size_t>(ifs.gcount()));
    }
    return true;
}

bool SandboxFileManager::ReadLine(int handle, std::string& outLine, bool& outEof) {
    outLine.clear();
    outEof = false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (handle <= 0 || static_cast<std::size_t>(handle) > kMaxHandles) {
        return false;
    }
    HandleSlot& slot = slots_[static_cast<std::size_t>(handle - 1)];
    if (!slot.inUse || !slot.readable || !slot.stream) {
        return false;
    }
    if (!std::getline(*slot.stream, outLine)) {
        outEof = true;
        return false;
    }
    if (!outLine.empty() && outLine.back() == '\r') {
        outLine.pop_back();
    }
    return true;
}

bool SandboxFileManager::Write(int handle, std::string_view data) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (handle <= 0 || static_cast<std::size_t>(handle) > kMaxHandles || data.size() > kMaxFileBytes) {
        return false;
    }
    HandleSlot& slot = slots_[static_cast<std::size_t>(handle - 1)];
    if (!slot.inUse || !slot.writable || !slot.stream) {
        return false;
    }
    if (!data.empty()) {
        slot.stream->write(data.data(), static_cast<std::streamsize>(data.size()));
    }
    slot.stream->flush();
    return slot.stream->good();
}

bool SandboxFileManager::WriteLine(int handle, std::string_view line) {
    std::string buf;
    buf.reserve(line.size() + 1u);
    buf.append(line);
    buf.push_back('\n');
    return Write(handle, buf);
}

bool SandboxFileManager::WriteAllPath(std::string_view relPath, std::string_view data) const {
    std::filesystem::path absPath;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ResolveSandboxPath(root_, relPath, true, absPath)) {
            return false;
        }
    }
    return AtomicWriteFile(absPath, data);
}

bool SandboxFileManager::Exists(std::string_view relPath) const {
    std::filesystem::path absPath;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ResolveSandboxPath(root_, relPath, false, absPath)) {
            return false;
        }
    }
    std::error_code ec;
    return std::filesystem::exists(absPath, ec) && std::filesystem::is_regular_file(absPath, ec);
}

bool SandboxFileManager::Delete(std::string_view relPath) {
    std::filesystem::path absPath;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ResolveSandboxPath(root_, relPath, true, absPath)) {
            return false;
        }
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(absPath, ec)) {
        return false;
    }
    return std::filesystem::remove(absPath, ec) && !ec;
}

bool SandboxFileManager::FileSize(std::string_view relPath, std::int64_t& outSize) const {
    outSize = -1;
    std::filesystem::path absPath;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ResolveSandboxPath(root_, relPath, false, absPath)) {
            return false;
        }
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(absPath, ec)) {
        return false;
    }
    const auto sz = std::filesystem::file_size(absPath, ec);
    if (ec) return false;
    outSize = static_cast<std::int64_t>(sz);
    return true;
}

bool SandboxFileManager::ListFiles(std::string_view relDir, std::string_view extFilter,
                                   std::vector<std::string>& outRelPaths) const {
    outRelPaths.clear();
    std::filesystem::path absDir;
    std::filesystem::path rootCopy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ResolveSandboxDir(root_, relDir, absDir)) {
            return false;
        }
        rootCopy = root_;
    }

    std::error_code ec;
    if (!std::filesystem::exists(absDir, ec) || !std::filesystem::is_directory(absDir, ec)) {
        return true; // Non-existent directory cleanly returns empty list
    }

    std::string normFilter = ToLowerAscii(extFilter);
    if (!normFilter.empty() && normFilter[0] != '.') {
        normFilter.insert(normFilter.begin(), '.');
    }

    for (const auto& entry : std::filesystem::directory_iterator(absDir, ec)) {
        if (ec) break;
        if (IsReparseOrSymlink(entry.path())) continue;
        if (!entry.is_regular_file(ec)) continue;
        const std::string fname = PathToUtf8(entry.path().filename());
        if (!normFilter.empty()) {
            const std::string ext = ToLowerAscii(PathToUtf8(entry.path().extension()));
            if (ext != normFilter) continue;
        }
        std::filesystem::path rel = std::filesystem::relative(entry.path(), absDir, ec);
        if (!ec) {
            outRelPaths.push_back(PathToUtf8(rel, true));
        } else {
            outRelPaths.push_back(fname);
        }
    }
    std::sort(outRelPaths.begin(), outRelPaths.end());
    return true;
}

bool SandboxFileManager::MakeDir(std::string_view relDir) const {
    std::filesystem::path absDir;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ResolveSandboxDir(root_, relDir, absDir)) {
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(absDir, ec);
    return !ec;
}

bool SandboxFileManager::ResolveReadableAsset(std::string_view relPath,
                                              const std::vector<std::string>& allowedExts,
                                              std::filesystem::path& outAbsPath,
                                              std::string* outReason) const {
    std::filesystem::path rootCopy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        rootCopy = root_;
    }
    return ResolveReadableModAsset(rootCopy, relPath, allowedExts, outAbsPath, outReason);
}

bool SandboxFileManager::ResolveWritablePath(std::string_view relPath,
                                             std::filesystem::path& outAbsPath,
                                             std::string* outReason) const {
    std::filesystem::path rootCopy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        rootCopy = root_;
    }
    return ResolveSandboxPath(rootCopy, relPath, true, outAbsPath, outReason);
}

SandboxFileManager& GlobalFs() {
    static SandboxFileManager instance;
    return instance;
}

} // namespace se::sfs
