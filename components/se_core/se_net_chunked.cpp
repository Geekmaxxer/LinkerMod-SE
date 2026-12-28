#include "se_net_chunked.hpp"

#include "se_event_registry.hpp"
#include "se_json.hpp"
#include "se_stdlib.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>

namespace se::net {
namespace {

constexpr char kHexDigits[16] = {
    '0', '1', '2', '3', '4', '5', '6', '7',
    '8', '9', 'A', 'B', 'C', 'D', 'E', 'F'
};

bool NeedsEscape(unsigned char ch) {
    if (ch < 0x20u || ch >= 0x7Fu) return true;
    switch (ch) {
    case '~':
    case '%':
    case '"':
    case ';':
    case '\\':
        return true;
    default:
        return false;
    }
}

void AppendEscapedByte(unsigned char ch, std::string& out) {
    if (NeedsEscape(ch)) {
        out.push_back('~');
        out.push_back(kHexDigits[(ch >> 4u) & 0x0Fu]);
        out.push_back(kHexDigits[ch & 0x0Fu]);
    } else {
        out.push_back(static_cast<char>(ch));
    }
}

bool ParseStrictU32(std::string_view sv, std::uint32_t& out) {
    if (sv.empty() || sv.size() > 10u) return false;
    std::uint64_t acc = 0u;
    for (char ch : sv) {
        if (ch < '0' || ch > '9') return false;
        acc = acc * 10u + static_cast<std::uint64_t>(ch - '0');
        if (acc > (std::numeric_limits<std::uint32_t>::max)()) return false;
    }
    out = static_cast<std::uint32_t>(acc);
    return true;
}

bool ParseStrictHex8(std::string_view sv, std::uint32_t& out) {
    if (sv.size() != 8u) return false;
    std::uint32_t acc = 0u;
    for (char ch : sv) {
        std::uint32_t nib = 0u;
        if (ch >= '0' && ch <= '9') nib = static_cast<std::uint32_t>(ch - '0');
        else if (ch >= 'A' && ch <= 'F') nib = static_cast<std::uint32_t>(ch - 'A' + 10);
        else if (ch >= 'a' && ch <= 'f') nib = static_cast<std::uint32_t>(ch - 'a' + 10);
        else return false;
        acc = (acc << 4u) | nib;
    }
    out = acc;
    return true;
}

bool ReadJsonFloat(const se::json::JsonValue& obj, std::string_view key, float& out, float defVal = 0.0f) {
    const auto* v = obj.FindKey(key);
    if (!v) {
        out = defVal;
        return false;
    }
    if (v->type == se::json::Type::Double) {
        const float f = static_cast<float>(v->doubleVal);
        if (!std::isfinite(f)) {
            out = defVal;
            return false;
        }
        out = f;
        return true;
    }
    if (v->type == se::json::Type::Int) {
        const float f = static_cast<float>(v->intVal);
        if (!std::isfinite(f)) {
            out = defVal;
            return false;
        }
        out = f;
        return true;
    }
    out = defVal;
    return false;
}

bool ReadJsonInt(const se::json::JsonValue& obj, std::string_view key, int& out, int defVal = 0) {
    const auto* v = obj.FindKey(key);
    if (!v) {
        out = defVal;
        return false;
    }
    if (v->type == se::json::Type::Int) {
        out = static_cast<int>(v->intVal);
        return true;
    }
    if (v->type == se::json::Type::Double && std::isfinite(v->doubleVal) &&
        v->doubleVal >= static_cast<double>((std::numeric_limits<int>::min)()) &&
        v->doubleVal <= static_cast<double>((std::numeric_limits<int>::max)())) {
        out = static_cast<int>(v->doubleVal);
        return true;
    }
    out = defVal;
    return false;
}

bool ReadJsonBool(const se::json::JsonValue& obj, std::string_view key, bool& out, bool defVal = false) {
    const auto* v = obj.FindKey(key);
    if (!v) {
        out = defVal;
        return false;
    }
    if (v->type == se::json::Type::Bool) {
        out = v->boolVal;
        return true;
    }
    if (v->type == se::json::Type::Int) {
        out = (v->intVal != 0);
        return true;
    }
    out = defVal;
    return false;
}

bool ReadJsonString(const se::json::JsonValue& obj, std::string_view key, std::string& out) {
    const auto* v = obj.FindKey(key);
    if (!v || v->type != se::json::Type::String) {
        out.clear();
        return false;
    }
    out = v->strVal;
    return true;
}

se::json::JsonValue MakeColorArray(const float c[4]) {
    auto arr = se::json::JsonValue::MakeArray();
    arr.arrayVal.reserve(4u);
    for (int i = 0; i < 4; ++i) {
        arr.arrayVal.push_back(se::json::JsonValue::MakeDouble(static_cast<double>(c[i])));
    }
    return arr;
}

bool ReadColorArray(const se::json::JsonValue& obj, std::string_view key, float out[4]) {
    const auto* v = obj.FindKey(key);
    if (!v || v->type != se::json::Type::Array || v->arrayVal.size() != 4u) {
        return false;
    }
    for (std::size_t i = 0; i < 4u; ++i) {
        const auto& elem = v->arrayVal[i];
        float f = 0.0f;
        if (elem.type == se::json::Type::Double) {
            f = static_cast<float>(elem.doubleVal);
        } else if (elem.type == se::json::Type::Int) {
            f = static_cast<float>(elem.intVal);
        } else {
            return false;
        }
        if (!std::isfinite(f)) {
            return false;
        }
        out[i] = f;
    }
    return true;
}

} // namespace

bool EscapeChunkPayload(std::string_view raw, std::string& outEscaped) {
    outEscaped.clear();
    outEscaped.reserve(raw.size() + 16u);
    for (unsigned char ch : raw) {
        if (ch == 0u) {
            outEscaped.clear();
            return false;
        }
        AppendEscapedByte(ch, outEscaped);
    }
    return true;
}

std::string UnescapeChunkPayload(std::string_view encoded) {
    return se::events::UnescapeNetPayload(encoded);
}

bool BuildWireCommand(std::string_view channel, std::string_view rawPayload,
                      std::string& outWireCommand, std::size_t maxEncodedBodyBytes) {
    outWireCommand.clear();
    if (!se::events::ValidateChannelName(channel)) return false;
    std::string escaped;
    if (!EscapeChunkPayload(rawPayload, escaped)) return false;
    if (escaped.size() > maxEncodedBodyBytes) return false;

    outWireCommand.reserve(10u + channel.size() + escaped.size());
    outWireCommand.append("_lmse \"");
    outWireCommand.append(channel);
    outWireCommand.append("\" \"");
    outWireCommand.append(escaped);
    outWireCommand.push_back('"');
    return true;
}

bool ExtractWireCommand(std::string_view wireCmd, std::string& outChannel,
                        std::string& outUnescapedPayload) {
    outChannel.clear();
    outUnescapedPayload.clear();

    constexpr std::string_view kPrefix = "_lmse \"";
    if (wireCmd.size() < kPrefix.size() + 4u) return false;
    if (wireCmd.compare(0u, kPrefix.size(), kPrefix) != 0) return false;

    const std::size_t chanStart = kPrefix.size();
    const std::size_t chanEnd = wireCmd.find('"', chanStart);
    if (chanEnd == std::string_view::npos) return false;

    const std::string_view chan = wireCmd.substr(chanStart, chanEnd - chanStart);
    if (!se::events::ValidateChannelName(chan)) return false;

    if (chanEnd + 3u > wireCmd.size()) return false;
    if (wireCmd[chanEnd + 1u] != ' ' || wireCmd[chanEnd + 2u] != '"') return false;
    if (wireCmd.back() != '"') return false;

    const std::size_t payloadStart = chanEnd + 3u;
    const std::size_t payloadEnd = wireCmd.size() - 1u;
    if (payloadEnd < payloadStart) return false;

    const std::string_view escapedPayload = wireCmd.substr(payloadStart, payloadEnd - payloadStart);
    // Reject unescaped quotes inside the payload token
    if (escapedPayload.find('"') != std::string_view::npos) return false;

    outChannel = std::string(chan);
    outUnescapedPayload = UnescapeChunkPayload(escapedPayload);
    return true;
}

bool FragmentPayload(std::uint32_t msgId, std::string_view channel, std::string_view payload,
                     std::vector<std::string>& outWireCommands,
                     std::size_t maxEncodedBodyBytes) {
    outWireCommands.clear();

    if (msgId == 0u) return false;
    if (!se::events::ValidateChannelName(channel)) return false;
    if (channel == kChunkChannel) return false;
    if (payload.size() > kMaxLargePayloadBytes) return false;
    if (maxEncodedBodyBytes < 128u || maxEncodedBodyBytes > 800u) return false;

    for (unsigned char ch : payload) {
        if (ch == 0u) return false;
    }

    // Reserve exact worst-case header size: "<msgId>:9999/9999:FFFFFFFF:<channel>:"
    const std::string msgIdStr = std::to_string(msgId);
    const std::size_t maxHeaderLen = msgIdStr.size() + 1u + 4u + 1u + 4u + 1u + 8u + 1u + channel.size() + 1u;
    if (maxHeaderLen + 3u > maxEncodedBodyBytes) {
        return false;
    }
    const std::size_t dataBudget = maxEncodedBodyBytes - maxHeaderLen;

    struct Slice {
        std::size_t offset = 0u;
        std::size_t length = 0u;
    };
    std::vector<Slice> slices;

    if (payload.empty()) {
        slices.push_back(Slice{0u, 0u});
    } else {
        std::size_t pos = 0u;
        while (pos < payload.size()) {
            std::size_t start = pos;
            std::size_t escapedCost = 0u;
            while (pos < payload.size()) {
                const std::size_t charCost = NeedsEscape(static_cast<unsigned char>(payload[pos])) ? 3u : 1u;
                if (escapedCost + charCost > dataBudget) {
                    break;
                }
                escapedCost += charCost;
                ++pos;
            }
            if (pos == start) {
                return false;
            }
            slices.push_back(Slice{start, pos - start});
            if (slices.size() > kMaxChunksPerMessage) {
                return false;
            }
        }
    }

    const std::uint32_t chunkTotal = static_cast<std::uint32_t>(slices.size());
    const std::uint32_t crc = se::stdlib::Crc32(payload);
    char crcHex[16]{};
    std::snprintf(crcHex, sizeof(crcHex), "%08X", crc);

    outWireCommands.reserve(slices.size());
    for (std::uint32_t idx = 0u; idx < chunkTotal; ++idx) {
        const Slice& sl = slices[idx];
        std::string escapedSlice;
        if (!EscapeChunkPayload(payload.substr(sl.offset, sl.length), escapedSlice)) {
            outWireCommands.clear();
            return false;
        }

        char headerPrefix[160]{};
        const int hLen = std::snprintf(
            headerPrefix, sizeof(headerPrefix), "%u:%u/%u:%s:",
            msgId, idx, chunkTotal, crcHex);
        if (hLen <= 0 || static_cast<std::size_t>(hLen) >= sizeof(headerPrefix)) {
            outWireCommands.clear();
            return false;
        }

        const std::size_t bodyLen = static_cast<std::size_t>(hLen) + channel.size() + 1u + escapedSlice.size();
        if (bodyLen > maxEncodedBodyBytes) {
            outWireCommands.clear();
            return false;
        }

        std::string cmd;
        cmd.reserve(24u + bodyLen);
        cmd.append("_lmse \"");
        cmd.append(kChunkChannel);
        cmd.append("\" \"");
        cmd.append(headerPrefix, static_cast<std::size_t>(hLen));
        cmd.append(channel);
        cmd.push_back(':');
        cmd.append(escapedSlice);
        cmd.push_back('"');
        outWireCommands.push_back(std::move(cmd));
    }

    return true;
}

ChunkReassembler::ChunkReassembler(ReassemblerConfig cfg) : config_(cfg) {}

ChunkStatus ChunkReassembler::IngestChunk(int senderId, std::string_view unescapedChunkBody,
                                          std::uint64_t nowMs, ReassembledMessage& outMsg) {
    outMsg = ReassembledMessage{};

    // Validate senderId and full chunk header BEFORE mutating senders_ (prevents map DoS).
    if (senderId < -1) {
        return ChunkStatus::RejectedMalformed;
    }

    // Parse header: <msgId>:<chunkIdx>/<chunkTotal>:<crc32Hex>:<origChannel>:<chunkData>
    const std::size_t c1 = unescapedChunkBody.find(':');
    if (c1 == std::string_view::npos) return ChunkStatus::RejectedMalformed;
    const std::size_t c2 = unescapedChunkBody.find(':', c1 + 1u);
    if (c2 == std::string_view::npos) return ChunkStatus::RejectedMalformed;
    const std::size_t c3 = unescapedChunkBody.find(':', c2 + 1u);
    if (c3 == std::string_view::npos) return ChunkStatus::RejectedMalformed;
    const std::size_t c4 = unescapedChunkBody.find(':', c3 + 1u);
    if (c4 == std::string_view::npos) return ChunkStatus::RejectedMalformed;

    const std::string_view msgIdSv = unescapedChunkBody.substr(0u, c1);
    const std::string_view idxTotalSv = unescapedChunkBody.substr(c1 + 1u, c2 - (c1 + 1u));
    const std::string_view crcSv = unescapedChunkBody.substr(c2 + 1u, c3 - (c2 + 1u));
    const std::string_view origChanSv = unescapedChunkBody.substr(c3 + 1u, c4 - (c3 + 1u));
    const std::string_view chunkDataSv = unescapedChunkBody.substr(c4 + 1u);

    std::uint32_t msgId = 0u;
    if (!ParseStrictU32(msgIdSv, msgId) || msgId == 0u) {
        return ChunkStatus::RejectedMalformed;
    }

    const std::size_t slash = idxTotalSv.find('/');
    if (slash == std::string_view::npos) return ChunkStatus::RejectedMalformed;
    std::uint32_t chunkIdx = 0u;
    std::uint32_t chunkTotal = 0u;
    if (!ParseStrictU32(idxTotalSv.substr(0u, slash), chunkIdx) ||
        !ParseStrictU32(idxTotalSv.substr(slash + 1u), chunkTotal)) {
        return ChunkStatus::RejectedMalformed;
    }
    if (chunkTotal == 0u || chunkTotal > kMaxChunksPerMessage || chunkIdx >= chunkTotal) {
        return ChunkStatus::RejectedMalformed;
    }

    std::uint32_t expectedCrc = 0u;
    if (!ParseStrictHex8(crcSv, expectedCrc)) {
        return ChunkStatus::RejectedMalformed;
    }

    if (!se::events::ValidateChannelName(origChanSv) || origChanSv == kChunkChannel) {
        return ChunkStatus::RejectedMalformed;
    }

    if (chunkDataSv.size() > kMaxLargePayloadBytes) {
        return ChunkStatus::RejectedQuota;
    }

    const std::size_t msgOverhead = static_cast<std::size_t>(chunkTotal) * kChunkMetadataOverheadBytes;

    std::lock_guard<std::mutex> lock(mutex_);
    auto sIt = senders_.find(senderId);
    if (sIt == senders_.end()) {
        if (senders_.size() >= kMaxTrackedSenders) {
            return ChunkStatus::RejectedQuota;
        }
        sIt = senders_.emplace(senderId, SenderState{}).first;
    }
    SenderState& sender = sIt->second;

    // Per-sender rate limiting
    if (config_.maxChunksPerWindowPerSender > 0u && config_.rateWindowMs > 0u) {
        if (sender.rateWindowChunks == 0u ||
            nowMs < sender.rateWindowStartMs ||
            (nowMs - sender.rateWindowStartMs) >= config_.rateWindowMs) {
            sender.rateWindowStartMs = nowMs;
            sender.rateWindowChunks = 0u;
        }
        if (sender.rateWindowChunks >= config_.maxChunksPerWindowPerSender) {
            return ChunkStatus::RejectedRateLimit;
        }
        ++sender.rateWindowChunks;
    }

    auto it = sender.activeMessages.find(msgId);
    if (it == sender.activeMessages.end()) {
        if (sender.activeMessages.size() >= config_.maxActiveMessagesPerSender) {
            return ChunkStatus::RejectedQuota;
        }
        // Account for both payload bytes and per-chunk vector/metadata overhead.
        if (sender.bufferedBytes + sender.overheadBytes + msgOverhead + chunkDataSv.size() >
            config_.maxBufferedBytesPerSender) {
            return ChunkStatus::RejectedQuota;
        }
        PendingMessage pm{};
        pm.msgId = msgId;
        pm.chunkTotal = chunkTotal;
        pm.expectedCrc = expectedCrc;
        pm.channel = std::string(origChanSv);
        pm.chunks.resize(chunkTotal);
        pm.received.assign(chunkTotal, 0u);
        pm.overheadBytes = msgOverhead;
        pm.createdMs = nowMs;
        pm.lastUpdateMs = nowMs;
        sender.overheadBytes += msgOverhead;
        it = sender.activeMessages.emplace(msgId, std::move(pm)).first;
    } else {
        PendingMessage& pm = it->second;
        if (pm.chunkTotal != chunkTotal || pm.expectedCrc != expectedCrc || pm.channel != origChanSv) {
            return ChunkStatus::RejectedMalformed;
        }
        if (pm.received[chunkIdx] != 0u) {
            return ChunkStatus::RejectedMalformed;
        }
        if (pm.totalBytes + chunkDataSv.size() > kMaxLargePayloadBytes) {
            if (sender.bufferedBytes >= pm.totalBytes) {
                sender.bufferedBytes -= pm.totalBytes;
            } else {
                sender.bufferedBytes = 0u;
            }
            if (sender.overheadBytes >= pm.overheadBytes) {
                sender.overheadBytes -= pm.overheadBytes;
            } else {
                sender.overheadBytes = 0u;
            }
            sender.activeMessages.erase(it);
            return ChunkStatus::RejectedQuota;
        }
        if (sender.bufferedBytes + sender.overheadBytes + chunkDataSv.size() >
            config_.maxBufferedBytesPerSender) {
            return ChunkStatus::RejectedQuota;
        }
    }

    PendingMessage& pm = it->second;
    pm.chunks[chunkIdx].assign(chunkDataSv.data(), chunkDataSv.size());
    pm.received[chunkIdx] = 1u;
    ++pm.receivedCount;
    pm.totalBytes += chunkDataSv.size();
    pm.lastUpdateMs = nowMs;
    sender.bufferedBytes += chunkDataSv.size();

    if (pm.receivedCount < pm.chunkTotal) {
        return ChunkStatus::Incomplete;
    }

    // All chunks received: assemble, release buffer, and verify IEEE CRC32
    std::string assembled;
    assembled.reserve(pm.totalBytes);
    for (const auto& chunk : pm.chunks) {
        assembled.append(chunk);
    }

    const std::uint32_t wantCrc = pm.expectedCrc;
    std::string origChannel = std::move(pm.channel);
    const std::size_t releasedBytes = pm.totalBytes;
    const std::size_t releasedOverhead = pm.overheadBytes;

    sender.activeMessages.erase(it);
    if (sender.bufferedBytes >= releasedBytes) {
        sender.bufferedBytes -= releasedBytes;
    } else {
        sender.bufferedBytes = 0u;
    }
    if (sender.overheadBytes >= releasedOverhead) {
        sender.overheadBytes -= releasedOverhead;
    } else {
        sender.overheadBytes = 0u;
    }

    const std::uint32_t actualCrc = se::stdlib::Crc32(assembled);
    if (actualCrc != wantCrc) {
        return ChunkStatus::RejectedCrc;
    }

    outMsg.msgId = msgId;
    outMsg.channel = std::move(origChannel);
    outMsg.payload = std::move(assembled);
    outMsg.crc32 = actualCrc;
    return ChunkStatus::Completed;
}

ChunkStatus ChunkReassembler::IngestWireCommand(int senderId, std::string_view wireCmd,
                                                std::uint64_t nowMs, ReassembledMessage& outMsg) {
    std::string channel;
    std::string unescaped;
    if (!ExtractWireCommand(wireCmd, channel, unescaped) || channel != kChunkChannel) {
        return ChunkStatus::RejectedMalformed;
    }
    return IngestChunk(senderId, unescaped, nowMs, outMsg);
}

std::size_t ChunkReassembler::EvictExpired(std::uint64_t nowMs, std::uint64_t timeoutMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t evicted = 0u;
    for (auto sIt = senders_.begin(); sIt != senders_.end(); ) {
        auto& sender = sIt->second;
        for (auto mIt = sender.activeMessages.begin(); mIt != sender.activeMessages.end(); ) {
            const PendingMessage& pm = mIt->second;
            if (nowMs >= pm.lastUpdateMs && (nowMs - pm.lastUpdateMs) >= timeoutMs) {
                if (sender.bufferedBytes >= pm.totalBytes) {
                    sender.bufferedBytes -= pm.totalBytes;
                } else {
                    sender.bufferedBytes = 0u;
                }
                if (sender.overheadBytes >= pm.overheadBytes) {
                    sender.overheadBytes -= pm.overheadBytes;
                } else {
                    sender.overheadBytes = 0u;
                }
                mIt = sender.activeMessages.erase(mIt);
                ++evicted;
            } else {
                ++mIt;
            }
        }
        if (sender.activeMessages.empty() &&
            sender.bufferedBytes == 0u &&
            sender.overheadBytes == 0u &&
            (nowMs >= sender.rateWindowStartMs && (nowMs - sender.rateWindowStartMs) >= config_.rateWindowMs)) {
            sIt = senders_.erase(sIt);
        } else {
            ++sIt;
        }
    }
    return evicted;
}

void ChunkReassembler::ClearSender(int senderId) {
    std::lock_guard<std::mutex> lock(mutex_);
    senders_.erase(senderId);
}

void ChunkReassembler::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    senders_.clear();
}

std::size_t ChunkReassembler::ActiveMessageCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t total = 0u;
    for (const auto& kv : senders_) {
        total += kv.second.activeMessages.size();
    }
    return total;
}

std::size_t ChunkReassembler::ActiveMessageCountForSender(int senderId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = senders_.find(senderId);
    return (it != senders_.end()) ? it->second.activeMessages.size() : 0u;
}

std::size_t ChunkReassembler::BufferedBytesForSender(int senderId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = senders_.find(senderId);
    return (it != senders_.end()) ? it->second.bufferedBytes : 0u;
}

// =========================================================================
// Per-Client Targeted Remote Command Codecs (__lmse_gfx & __lmse_ui)
// =========================================================================

std::string EncodeRemoteGfxCmd(const RemoteGfxCmd& cmd) {
    using se::json::JsonValue;
    JsonValue obj = JsonValue::MakeObject();

    switch (cmd.op) {
    case RemoteGfxOp::OverlayRect:
        obj.SetKey("op", JsonValue::MakeString("rect"));
        obj.SetKey("id", JsonValue::MakeString(cmd.id));
        obj.SetKey("x", JsonValue::MakeDouble(cmd.x));
        obj.SetKey("y", JsonValue::MakeDouble(cmd.y));
        obj.SetKey("w", JsonValue::MakeDouble(cmd.w));
        obj.SetKey("h", JsonValue::MakeDouble(cmd.h));
        obj.SetKey("c", MakeColorArray(cmd.color));
        obj.SetKey("z", JsonValue::MakeInt(cmd.zOrder));
        break;
    case RemoteGfxOp::OverlayText:
        obj.SetKey("op", JsonValue::MakeString("text"));
        obj.SetKey("id", JsonValue::MakeString(cmd.id));
        obj.SetKey("t", JsonValue::MakeString(cmd.text));
        obj.SetKey("x", JsonValue::MakeDouble(cmd.x));
        obj.SetKey("y", JsonValue::MakeDouble(cmd.y));
        obj.SetKey("s", JsonValue::MakeDouble(cmd.fontScale));
        obj.SetKey("c", MakeColorArray(cmd.color));
        obj.SetKey("a", JsonValue::MakeInt(cmd.align));
        obj.SetKey("z", JsonValue::MakeInt(cmd.zOrder));
        break;
    case RemoteGfxOp::OverlayBar:
        obj.SetKey("op", JsonValue::MakeString("bar"));
        obj.SetKey("id", JsonValue::MakeString(cmd.id));
        obj.SetKey("x", JsonValue::MakeDouble(cmd.x));
        obj.SetKey("y", JsonValue::MakeDouble(cmd.y));
        obj.SetKey("w", JsonValue::MakeDouble(cmd.w));
        obj.SetKey("h", JsonValue::MakeDouble(cmd.h));
        obj.SetKey("p", JsonValue::MakeDouble(cmd.progress));
        obj.SetKey("c", MakeColorArray(cmd.color));
        obj.SetKey("bg", MakeColorArray(cmd.bgColor));
        obj.SetKey("z", JsonValue::MakeInt(cmd.zOrder));
        break;
    case RemoteGfxOp::OverlayImage:
        obj.SetKey("op", JsonValue::MakeString("image"));
        obj.SetKey("id", JsonValue::MakeString(cmd.id));
        obj.SetKey("p", JsonValue::MakeString(cmd.text));
        obj.SetKey("x", JsonValue::MakeDouble(cmd.x));
        obj.SetKey("y", JsonValue::MakeDouble(cmd.y));
        obj.SetKey("w", JsonValue::MakeDouble(cmd.w));
        obj.SetKey("h", JsonValue::MakeDouble(cmd.h));
        obj.SetKey("a", JsonValue::MakeDouble(cmd.color[3]));
        obj.SetKey("z", JsonValue::MakeInt(cmd.zOrder));
        break;
    case RemoteGfxOp::OverlayRemove:
        obj.SetKey("op", JsonValue::MakeString("remove"));
        obj.SetKey("id", JsonValue::MakeString(cmd.id));
        break;
    case RemoteGfxOp::OverlayClear:
        obj.SetKey("op", JsonValue::MakeString("clear"));
        break;
    case RemoteGfxOp::ShaderEnabled:
        obj.SetKey("op", JsonValue::MakeString("shader_en"));
        obj.SetKey("id", JsonValue::MakeString(cmd.id));
        obj.SetKey("en", JsonValue::MakeBool(cmd.flag));
        break;
    case RemoteGfxOp::ShaderParam:
        obj.SetKey("op", JsonValue::MakeString("shader_param"));
        obj.SetKey("id", JsonValue::MakeString(cmd.id));
        obj.SetKey("slot", JsonValue::MakeInt(cmd.slot));
        obj.SetKey("v", MakeColorArray(cmd.color));
        break;
    case RemoteGfxOp::StockHudHidden:
        obj.SetKey("op", JsonValue::MakeString("hud_hide"));
        obj.SetKey("id", JsonValue::MakeString(cmd.id));
        obj.SetKey("h", JsonValue::MakeBool(cmd.flag));
        break;
    }

    return se::json::Stringify(obj, false);
}

bool DecodeRemoteGfxCmd(std::string_view payload, RemoteGfxCmd& outCmd) {
    outCmd = RemoteGfxCmd{};
    se::json::JsonValue root;
    if (!se::json::Parse(payload, root) || root.type != se::json::Type::Object) {
        return false;
    }
    std::string opStr;
    if (!ReadJsonString(root, "op", opStr)) {
        return false;
    }

    if (opStr == "rect") {
        outCmd.op = RemoteGfxOp::OverlayRect;
        if (!ReadJsonString(root, "id", outCmd.id) || outCmd.id.empty()) return false;
        if (!ReadJsonFloat(root, "x", outCmd.x) || !ReadJsonFloat(root, "y", outCmd.y) ||
            !ReadJsonFloat(root, "w", outCmd.w) || !ReadJsonFloat(root, "h", outCmd.h)) return false;
        if (!ReadColorArray(root, "c", outCmd.color)) return false;
        ReadJsonInt(root, "z", outCmd.zOrder, 0);
        return true;
    }
    if (opStr == "text") {
        outCmd.op = RemoteGfxOp::OverlayText;
        if (!ReadJsonString(root, "id", outCmd.id) || outCmd.id.empty()) return false;
        if (!ReadJsonString(root, "t", outCmd.text)) return false;
        if (!ReadJsonFloat(root, "x", outCmd.x) || !ReadJsonFloat(root, "y", outCmd.y)) return false;
        ReadJsonFloat(root, "s", outCmd.fontScale, 1.0f);
        if (!ReadColorArray(root, "c", outCmd.color)) return false;
        ReadJsonInt(root, "a", outCmd.align, 0);
        ReadJsonInt(root, "z", outCmd.zOrder, 0);
        return true;
    }
    if (opStr == "bar") {
        outCmd.op = RemoteGfxOp::OverlayBar;
        if (!ReadJsonString(root, "id", outCmd.id) || outCmd.id.empty()) return false;
        if (!ReadJsonFloat(root, "x", outCmd.x) || !ReadJsonFloat(root, "y", outCmd.y) ||
            !ReadJsonFloat(root, "w", outCmd.w) || !ReadJsonFloat(root, "h", outCmd.h) ||
            !ReadJsonFloat(root, "p", outCmd.progress)) return false;
        if (!ReadColorArray(root, "c", outCmd.color)) return false;
        if (!ReadColorArray(root, "bg", outCmd.bgColor)) return false;
        ReadJsonInt(root, "z", outCmd.zOrder, 0);
        return true;
    }
    if (opStr == "image") {
        outCmd.op = RemoteGfxOp::OverlayImage;
        if (!ReadJsonString(root, "id", outCmd.id) || outCmd.id.empty()) return false;
        if (!ReadJsonString(root, "p", outCmd.text) || outCmd.text.empty()) return false;
        if (!ReadJsonFloat(root, "x", outCmd.x) || !ReadJsonFloat(root, "y", outCmd.y) ||
            !ReadJsonFloat(root, "w", outCmd.w) || !ReadJsonFloat(root, "h", outCmd.h)) return false;
        ReadJsonFloat(root, "a", outCmd.color[3], 1.0f);
        ReadJsonInt(root, "z", outCmd.zOrder, 0);
        return true;
    }
    if (opStr == "remove") {
        outCmd.op = RemoteGfxOp::OverlayRemove;
        return ReadJsonString(root, "id", outCmd.id) && !outCmd.id.empty();
    }
    if (opStr == "clear") {
        outCmd.op = RemoteGfxOp::OverlayClear;
        return true;
    }
    if (opStr == "shader_en") {
        outCmd.op = RemoteGfxOp::ShaderEnabled;
        if (!ReadJsonString(root, "id", outCmd.id) || outCmd.id.empty()) return false;
        return ReadJsonBool(root, "en", outCmd.flag);
    }
    if (opStr == "shader_param") {
        outCmd.op = RemoteGfxOp::ShaderParam;
        if (!ReadJsonString(root, "id", outCmd.id) || outCmd.id.empty()) return false;
        if (!ReadJsonInt(root, "slot", outCmd.slot)) return false;
        return ReadColorArray(root, "v", outCmd.color);
    }
    if (opStr == "hud_hide") {
        outCmd.op = RemoteGfxOp::StockHudHidden;
        if (!ReadJsonString(root, "id", outCmd.id) || outCmd.id.empty()) return false;
        return ReadJsonBool(root, "h", outCmd.flag);
    }
    return false;
}

std::string EncodeRemoteUiCmd(const RemoteUiCmd& cmd) {
    using se::json::JsonValue;
    JsonValue obj = JsonValue::MakeObject();

    switch (cmd.op) {
    case RemoteUiOp::CreateWindow:
        obj.SetKey("op", JsonValue::MakeString("create_win"));
        obj.SetKey("id", JsonValue::MakeString(cmd.id));
        obj.SetKey("title", JsonValue::MakeString(cmd.title));
        obj.SetKey("x", JsonValue::MakeDouble(cmd.x));
        obj.SetKey("y", JsonValue::MakeDouble(cmd.y));
        obj.SetKey("w", JsonValue::MakeDouble(cmd.w));
        obj.SetKey("h", JsonValue::MakeDouble(cmd.h));
        obj.SetKey("flags", JsonValue::MakeInt(static_cast<std::int64_t>(cmd.flags)));
        break;
    case RemoteUiOp::SetVisible:
        obj.SetKey("op", JsonValue::MakeString("set_vis"));
        obj.SetKey("id", JsonValue::MakeString(cmd.id));
        obj.SetKey("vis", JsonValue::MakeBool(cmd.visible));
        break;
    }

    return se::json::Stringify(obj, false);
}

bool DecodeRemoteUiCmd(std::string_view payload, RemoteUiCmd& outCmd) {
    outCmd = RemoteUiCmd{};
    se::json::JsonValue root;
    if (!se::json::Parse(payload, root) || root.type != se::json::Type::Object) {
        return false;
    }
    std::string opStr;
    if (!ReadJsonString(root, "op", opStr)) {
        return false;
    }

    if (opStr == "create_win") {
        outCmd.op = RemoteUiOp::CreateWindow;
        if (!ReadJsonString(root, "id", outCmd.id) || outCmd.id.empty()) return false;
        if (!ReadJsonString(root, "title", outCmd.title)) return false;
        if (!ReadJsonFloat(root, "x", outCmd.x) || !ReadJsonFloat(root, "y", outCmd.y) ||
            !ReadJsonFloat(root, "w", outCmd.w) || !ReadJsonFloat(root, "h", outCmd.h)) return false;
        int flagsInt = 0;
        ReadJsonInt(root, "flags", flagsInt, 0);
        outCmd.flags = static_cast<std::uint32_t>(flagsInt);
        return true;
    }
    if (opStr == "set_vis") {
        outCmd.op = RemoteUiOp::SetVisible;
        if (!ReadJsonString(root, "id", outCmd.id) || outCmd.id.empty()) return false;
        return ReadJsonBool(root, "vis", outCmd.visible);
    }
    return false;
}

} // namespace se::net
