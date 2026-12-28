#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace se::net {

inline constexpr const char* kChunkChannel = "__lmse_chk";
inline constexpr const char* kGfxChannel = "__lmse_gfx";
inline constexpr const char* kUiChannel = "__lmse_ui";

inline constexpr std::size_t kMaxLargePayloadBytes = 65536u;
inline constexpr std::size_t kMaxChunkEncodedBodyBytes = 440u;
inline constexpr std::uint32_t kMaxChunksPerMessage = 1024u;

inline constexpr std::size_t kDefaultMaxActiveMessagesPerSender = 8u;
inline constexpr std::size_t kDefaultMaxBufferedBytesPerSender = 131072u;
inline constexpr std::size_t kChunkMetadataOverheadBytes = 32u;
inline constexpr std::size_t kMaxTrackedSenders = 64u;
inline constexpr std::uint32_t kDefaultMaxChunksPerWindowPerSender = 1024u;
inline constexpr std::uint64_t kDefaultRateWindowMs = 1000u;
inline constexpr std::uint64_t kDefaultTimeoutMs = 10000u;

// Lossless ~XX escaping compatible with Wave 2 se::events::UnescapeNetPayload.
// Preserves spaces, quotes, newlines, tabs, %, ~, ;, \, and non-ASCII bytes; rejects embedded NUL.
bool EscapeChunkPayload(std::string_view raw, std::string& outEscaped);
std::string UnescapeChunkPayload(std::string_view encoded);

// Builds a single _lmse "<channel>" "<escapedPayload>" reliable command string.
bool BuildWireCommand(std::string_view channel, std::string_view rawPayload,
                      std::string& outWireCommand,
                      std::size_t maxEncodedBodyBytes = kMaxChunkEncodedBodyBytes);

// Extracts channel and unescaped payload from a wire command `_lmse "<channel>" "<escapedPayload>"`.
bool ExtractWireCommand(std::string_view wireCmd, std::string& outChannel,
                        std::string& outUnescapedPayload);

// Fragments payloads up to 65,536 bytes into ordered BO1 reliable command slices
// using channel `__lmse_chk` with framing:
//   _lmse "__lmse_chk" "<msgId>:<chunkIdx>/<chunkTotal>:<crc32Hex>:<origChannel>:<escapedChunkData>"
bool FragmentPayload(std::uint32_t msgId, std::string_view channel, std::string_view payload,
                     std::vector<std::string>& outWireCommands,
                     std::size_t maxEncodedBodyBytes = kMaxChunkEncodedBodyBytes);

enum class ChunkStatus : std::uint8_t {
    Incomplete = 0,
    Completed = 1,
    RejectedCrc = 2,
    RejectedQuota = 3,
    RejectedMalformed = 4,
    RejectedRateLimit = 5
};

struct ReassembledMessage {
    std::uint32_t msgId = 0u;
    std::string channel;
    std::string payload;
    std::uint32_t crc32 = 0u;
};

struct ReassemblerConfig {
    std::size_t maxActiveMessagesPerSender = kDefaultMaxActiveMessagesPerSender;
    std::size_t maxBufferedBytesPerSender = kDefaultMaxBufferedBytesPerSender;
    std::uint32_t maxChunksPerWindowPerSender = kDefaultMaxChunksPerWindowPerSender;
    std::uint64_t rateWindowMs = kDefaultRateWindowMs;
};

class ChunkReassembler {
public:
    explicit ChunkReassembler(ReassemblerConfig cfg = ReassemblerConfig{});

    // Ingests an already-unescaped `__lmse_chk` payload body:
    //   <msgId>:<chunkIdx>/<chunkTotal>:<crc32Hex>:<origChannel>:<chunkData>
    ChunkStatus IngestChunk(int senderId, std::string_view unescapedChunkBody,
                            std::uint64_t nowMs, ReassembledMessage& outMsg);

    // Convenience helper: parses `_lmse "__lmse_chk" "<escapedBody>"` and ingests it.
    ChunkStatus IngestWireCommand(int senderId, std::string_view wireCmd,
                                  std::uint64_t nowMs, ReassembledMessage& outMsg);

    // Evicts incomplete messages whose last chunk is older than timeoutMs. Returns evicted count.
    std::size_t EvictExpired(std::uint64_t nowMs, std::uint64_t timeoutMs = kDefaultTimeoutMs);

    void ClearSender(int senderId);
    void Reset();

    std::size_t ActiveMessageCount() const;
    std::size_t ActiveMessageCountForSender(int senderId) const;
    std::size_t BufferedBytesForSender(int senderId) const;

private:
    struct PendingMessage {
        std::uint32_t msgId = 0u;
        std::uint32_t chunkTotal = 0u;
        std::uint32_t receivedCount = 0u;
        std::uint32_t expectedCrc = 0u;
        std::string channel;
        std::vector<std::string> chunks;
        std::vector<std::uint8_t> received;
        std::size_t totalBytes = 0u;
        std::size_t overheadBytes = 0u;
        std::uint64_t createdMs = 0u;
        std::uint64_t lastUpdateMs = 0u;
    };

    struct SenderState {
        std::unordered_map<std::uint32_t, PendingMessage> activeMessages;
        std::size_t bufferedBytes = 0u;
        std::size_t overheadBytes = 0u;
        std::uint64_t rateWindowStartMs = 0u;
        std::uint32_t rateWindowChunks = 0u;
    };

    ReassemblerConfig config_;
    mutable std::mutex mutex_;
    std::unordered_map<int, SenderState> senders_;
};

// =========================================================================
// Per-Client Targeted Remote Command Codecs (__lmse_gfx & __lmse_ui)
// =========================================================================

enum class RemoteGfxOp : std::uint8_t {
    OverlayRect = 0,
    OverlayText = 1,
    OverlayBar = 2,
    OverlayImage = 3,
    OverlayRemove = 4,
    OverlayClear = 5,
    ShaderEnabled = 6,
    ShaderParam = 7,
    StockHudHidden = 8
};

struct RemoteGfxCmd {
    RemoteGfxOp op = RemoteGfxOp::OverlayClear;
    std::string id;
    std::string text;
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    float color[4]{1.0f, 1.0f, 1.0f, 1.0f};
    float bgColor[4]{0.0f, 0.0f, 0.0f, 0.5f};
    float progress = 0.0f;
    float fontScale = 1.0f;
    int align = 0;
    int zOrder = 0;
    int slot = 0;
    bool flag = false;
};

enum class RemoteUiOp : std::uint8_t {
    CreateWindow = 0,
    SetVisible = 1
};

struct RemoteUiCmd {
    RemoteUiOp op = RemoteUiOp::SetVisible;
    std::string id;
    std::string title;
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    std::uint32_t flags = 0u;
    bool visible = false;
};

std::string EncodeRemoteGfxCmd(const RemoteGfxCmd& cmd);
bool DecodeRemoteGfxCmd(std::string_view payload, RemoteGfxCmd& outCmd);

std::string EncodeRemoteUiCmd(const RemoteUiCmd& cmd);
bool DecodeRemoteUiCmd(std::string_view payload, RemoteUiCmd& outCmd);

} // namespace se::net
