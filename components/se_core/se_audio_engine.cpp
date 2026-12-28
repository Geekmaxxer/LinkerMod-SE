#include "se_audio_engine.hpp"
#include "se_audio_v3.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <objbase.h>
#pragma comment(lib, "mfuuid.lib")
#endif

#define STB_VORBIS_NO_STDIO
#define STB_VORBIS_NO_PUSHDATA_API
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable: 4100 4127 4244 4245 4389 4456 4457 4701 4703)
#endif
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wshadow"
#pragma clang diagnostic ignored "-Wimplicit-fallthrough"
#pragma clang diagnostic ignored "-Wtype-limits"
#pragma clang diagnostic ignored "-Wtautological-compare"
#pragma clang diagnostic ignored "-Wunused-but-set-variable"
#endif
#include "../shared/stb_vorbis.c"
#ifdef L
#undef L
#endif
#ifdef C
#undef C
#endif
#ifdef R
#undef R
#endif
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace se::audio {
namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr std::size_t kMaxAudioFileBytes = 64u * 1024u * 1024u; // 64 MiB safety cap
std::atomic<bool> g_processDetaching{false};

std::uint16_t ReadU16LE(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0]) |
           (static_cast<std::uint16_t>(p[1]) << 8u);
}

std::uint32_t ReadU32LE(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8u) |
           (static_cast<std::uint32_t>(p[2]) << 16u) |
           (static_cast<std::uint32_t>(p[3]) << 24u);
}

float ClampFloat(float v, float lo, float hi) noexcept {
    if (!std::isfinite(v)) return lo;
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

float ClampFloatOr(float v, float lo, float hi, float fallback) noexcept {
    if (!std::isfinite(v)) return fallback;
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

bool IsFiniteVec3(const float v[3]) noexcept {
    return v != nullptr &&
           std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

void ResampleStereoTo48k(const std::vector<float>& srcStereo,
                         std::uint32_t srcRate,
                         std::vector<float>& dstStereo) {
    const std::size_t srcFrames = srcStereo.size() / 2u;
    if (srcFrames == 0u || srcRate == 0u) {
        dstStereo.clear();
        return;
    }
    if (srcRate == kSampleRate) {
        dstStereo = srcStereo;
        return;
    }
    const double ratio = static_cast<double>(srcRate) / static_cast<double>(kSampleRate);
    const std::size_t dstFrames = static_cast<std::size_t>(
        std::max(1.0, std::floor(static_cast<double>(srcFrames) / ratio)));
    dstStereo.resize(dstFrames * 2u);
    for (std::size_t i = 0; i < dstFrames; ++i) {
        const double srcPos = static_cast<double>(i) * ratio;
        const std::size_t idx0 = static_cast<std::size_t>(srcPos);
        const std::size_t idx1 = (idx0 + 1u < srcFrames) ? (idx0 + 1u) : (srcFrames - 1u);
        const float frac = static_cast<float>(srcPos - static_cast<double>(idx0));
        const float l0 = srcStereo[idx0 * 2u];
        const float r0 = srcStereo[idx0 * 2u + 1u];
        const float l1 = srcStereo[idx1 * 2u];
        const float r1 = srcStereo[idx1 * 2u + 1u];
        dstStereo[i * 2u] = l0 + (l1 - l0) * frac;
        dstStereo[i * 2u + 1u] = r0 + (r1 - r0) * frac;
    }
}

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
bool DecodeWithMediaFoundation(const std::filesystem::path& path,
                               DecodedPcm& outPcm, std::string& outErr) {
    outPcm = {};
    if (g_processDetaching.load(std::memory_order_acquire)) {
        outErr = "process detaching";
        return false;
    }
    HMODULE hMfPlat = LoadLibraryW(L"mfplat.dll");
    HMODULE hMfReadWrite = LoadLibraryW(L"mfreadwrite.dll");
    if (!hMfPlat || !hMfReadWrite) {
        if (hMfReadWrite) FreeLibrary(hMfReadWrite);
        if (hMfPlat) FreeLibrary(hMfPlat);
        outErr = "Media Foundation DLLs unavailable";
        return false;
    }

    using MFStartup_t = HRESULT(STDAPICALLTYPE*)(ULONG, DWORD);
    using MFShutdown_t = HRESULT(STDAPICALLTYPE*)();
    using MFCreateMediaType_t = HRESULT(STDAPICALLTYPE*)(IMFMediaType**);
    using MFCreateSourceReaderFromURL_t = HRESULT(STDAPICALLTYPE*)(LPCWSTR, IMFAttributes*, IMFSourceReader**);

    auto pMFStartup = reinterpret_cast<MFStartup_t>(GetProcAddress(hMfPlat, "MFStartup"));
    auto pMFShutdown = reinterpret_cast<MFShutdown_t>(GetProcAddress(hMfPlat, "MFShutdown"));
    auto pMFCreateMediaType = reinterpret_cast<MFCreateMediaType_t>(GetProcAddress(hMfPlat, "MFCreateMediaType"));
    auto pMFCreateReader = reinterpret_cast<MFCreateSourceReaderFromURL_t>(
        GetProcAddress(hMfReadWrite, "MFCreateSourceReaderFromURL"));

    if (!pMFStartup || !pMFShutdown || !pMFCreateMediaType || !pMFCreateReader) {
        FreeLibrary(hMfReadWrite);
        FreeLibrary(hMfPlat);
        outErr = "Media Foundation entry points missing";
        return false;
    }

    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInit = SUCCEEDED(hrCom);
    const HRESULT hrMf = pMFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hrMf)) {
        if (comInit) CoUninitialize();
        FreeLibrary(hMfReadWrite);
        FreeLibrary(hMfPlat);
        outErr = "MFStartup failed";
        return false;
    }

    bool ok = false;
    IMFSourceReader* reader = nullptr;
    IMFMediaType* partialType = nullptr;
    IMFMediaType* actualType = nullptr;

    do {
        if (FAILED(pMFCreateReader(path.c_str(), nullptr, &reader)) || !reader) {
            outErr = "MFCreateSourceReaderFromURL failed";
            break;
        }
        if (FAILED(reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE))) {
            outErr = "SetStreamSelection(all=false) failed";
            break;
        }
        if (FAILED(reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), TRUE))) {
            outErr = "SetStreamSelection(audio=true) failed";
            break;
        }
        if (FAILED(pMFCreateMediaType(&partialType)) || !partialType) {
            outErr = "MFCreateMediaType failed";
            break;
        }
        partialType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        partialType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
        partialType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2u);
        partialType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kSampleRate);
        partialType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 32u);

        if (FAILED(reader->SetCurrentMediaType(
                static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, partialType))) {
            outErr = "SetCurrentMediaType(float32/48k/stereo) failed";
            break;
        }
        if (FAILED(reader->GetCurrentMediaType(
                static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), &actualType)) || !actualType) {
            outErr = "GetCurrentMediaType failed";
            break;
        }

        UINT32 channels = 2u;
        UINT32 sampleRate = kSampleRate;
        actualType->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels);
        actualType->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sampleRate);
        if (channels == 0u || sampleRate == 0u) {
            outErr = "invalid MF decoded format";
            break;
        }

        std::vector<float> stereoSrc;
        constexpr std::size_t kMaxDecodedFloats = 48000u * 2u * 600u; // 10 minutes cap
        while (stereoSrc.size() < kMaxDecodedFloats) {
            DWORD flags = 0;
            IMFSample* sample = nullptr;
            const HRESULT hrRead = reader->ReadSample(
                static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
                0, nullptr, &flags, nullptr, &sample);
            if (FAILED(hrRead)) {
                if (sample) sample->Release();
                outErr = "MF ReadSample failed";
                stereoSrc.clear();
                break;
            }
            if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0) {
                if (sample) sample->Release();
                break;
            }
            if (sample) {
                IMFMediaBuffer* buf = nullptr;
                if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                    BYTE* ptr = nullptr;
                    DWORD maxLen = 0;
                    DWORD curLen = 0;
                    if (SUCCEEDED(buf->Lock(&ptr, &maxLen, &curLen)) && ptr && curLen >= 4u) {
                        const DWORD safeLen = (maxLen > 0u && curLen > maxLen) ? maxLen : curLen;
                        const float* fptr = reinterpret_cast<const float*>(ptr);
                        const std::size_t totalFloats = safeLen / sizeof(float);
                        const std::size_t frames = totalFloats / channels;
                        stereoSrc.reserve(stereoSrc.size() + frames * 2u);
                        for (std::size_t i = 0; i < frames; ++i) {
                            const float rawL = fptr[i * channels];
                            const float rawR = (channels >= 2u) ? fptr[i * channels + 1u] : rawL;
                            const float l = !std::isfinite(rawL) ? 0.0f : std::clamp(rawL, -1.0f, 1.0f);
                            const float r = !std::isfinite(rawR) ? 0.0f : std::clamp(rawR, -1.0f, 1.0f);
                            stereoSrc.push_back(l);
                            stereoSrc.push_back(r);
                        }
                        buf->Unlock();
                    }
                    buf->Release();
                }
                sample->Release();
            }
        }

        if (!stereoSrc.empty()) {
            outPcm.sample_rate = kSampleRate;
            ResampleStereoTo48k(stereoSrc, sampleRate, outPcm.stereo_samples);
            ok = !outPcm.stereo_samples.empty();
        } else if (outErr.empty()) {
            outErr = "decoded audio stream was empty";
        }
    } while (false);

    if (actualType) actualType->Release();
    if (partialType) partialType->Release();
    if (reader) reader->Release();
    pMFShutdown();
    if (comInit) CoUninitialize();
    FreeLibrary(hMfReadWrite);
    FreeLibrary(hMfPlat);
    return ok;
}
#endif

} // namespace

bool DecodeWavFromBytes(const std::uint8_t* data, std::size_t size,
                        DecodedPcm& outPcm, std::string& outErr) {
    outPcm = {};
    if (!data || size < 44u) {
        outErr = "WAV buffer too small";
        return false;
    }
    if (std::memcmp(data, "RIFF", 4u) != 0 || std::memcmp(data + 8u, "WAVE", 4u) != 0) {
        outErr = "not a RIFF/WAVE file";
        return false;
    }

    bool haveFmt = false;
    bool haveData = false;
    std::uint16_t audioFormat = 0u;
    std::uint16_t channels = 0u;
    std::uint32_t sampleRate = 0u;
    std::uint16_t bitsPerSample = 0u;
    const std::uint8_t* pcmPtr = nullptr;
    std::size_t pcmBytes = 0u;

    std::size_t off = 12u;
    while (off + 8u <= size) {
        const std::uint8_t* hdr = data + off;
        const std::uint32_t chunkSize = ReadU32LE(hdr + 4u);
        off += 8u;
        if (chunkSize > size - off) {
            break;
        }
        if (std::memcmp(hdr, "fmt ", 4u) == 0) {
            if (chunkSize < 16u) {
                outErr = "WAV fmt chunk truncated";
                return false;
            }
            audioFormat = ReadU16LE(data + off);
            channels = ReadU16LE(data + off + 2u);
            sampleRate = ReadU32LE(data + off + 4u);
            bitsPerSample = ReadU16LE(data + off + 14u);
            if (audioFormat == 0xFFFEu && chunkSize >= 40u) {
                // WAVE_FORMAT_EXTENSIBLE: subformat GUID first 2 bytes
                audioFormat = ReadU16LE(data + off + 24u);
            }
            haveFmt = true;
        } else if (std::memcmp(hdr, "data", 4u) == 0) {
            pcmPtr = data + off;
            pcmBytes = chunkSize;
            haveData = true;
        }
        off += chunkSize + (chunkSize & 1u);
    }

    if (!haveFmt || !haveData || !pcmPtr || pcmBytes == 0u) {
        outErr = "WAV missing fmt or data chunk";
        return false;
    }
    if (channels != 1u && channels != 2u) {
        outErr = "WAV only mono or stereo supported";
        return false;
    }
    if (sampleRate < 4000u || sampleRate > 192000u) {
        outErr = "WAV unsupported sample rate";
        return false;
    }
    if (audioFormat != 1u && audioFormat != 3u) {
        outErr = "WAV unsupported format tag (expected PCM=1 or Float=3)";
        return false;
    }
    if ((audioFormat == 1u && bitsPerSample != 8u && bitsPerSample != 16u &&
         bitsPerSample != 24u && bitsPerSample != 32u) ||
        (audioFormat == 3u && bitsPerSample != 32u)) {
        outErr = "WAV unsupported bit depth";
        return false;
    }

    const std::size_t bytesPerSample = bitsPerSample / 8u;
    const std::size_t frameBytes = bytesPerSample * channels;
    const std::size_t frameCount = pcmBytes / frameBytes;
    if (frameCount == 0u) {
        outErr = "WAV contains zero frames";
        return false;
    }

    auto readSample = [&](const std::uint8_t* p) -> float {
        if (audioFormat == 3u) {
            float v = 0.0f;
            std::memcpy(&v, p, sizeof(float));
            return !std::isfinite(v) ? 0.0f : std::clamp(v, -1.0f, 1.0f);
        }
        if (bitsPerSample == 8u) {
            return (static_cast<float>(p[0]) - 128.0f) / 128.0f;
        }
        if (bitsPerSample == 16u) {
            const auto s = static_cast<std::int16_t>(ReadU16LE(p));
            return static_cast<float>(s) / 32768.0f;
        }
        if (bitsPerSample == 24u) {
            std::int32_t v = static_cast<std::int32_t>(p[0]) |
                             (static_cast<std::int32_t>(p[1]) << 8) |
                             (static_cast<std::int32_t>(p[2]) << 16);
            if ((v & 0x00800000) != 0) {
                v |= static_cast<std::int32_t>(0xFF000000u);
            }
            return static_cast<float>(v) / 8388608.0f;
        }
        const auto s32 = static_cast<std::int32_t>(ReadU32LE(p));
        return static_cast<float>(static_cast<double>(s32) / 2147483648.0);
    };

    std::vector<float> stereoSrc(frameCount * 2u);
    for (std::size_t i = 0; i < frameCount; ++i) {
        const std::uint8_t* fp = pcmPtr + i * frameBytes;
        const float l = readSample(fp);
        const float r = (channels == 2u) ? readSample(fp + bytesPerSample) : l;
        stereoSrc[i * 2u] = l;
        stereoSrc[i * 2u + 1u] = r;
    }

    outPcm.sample_rate = kSampleRate;
    ResampleStereoTo48k(stereoSrc, sampleRate, outPcm.stereo_samples);
    return !outPcm.stereo_samples.empty();
}

bool DecodeOggVorbisFromBytes(const std::uint8_t* data, std::size_t size,
                              DecodedPcm& outPcm, std::string& outErr) {
    outPcm = {};
    if (!data || size < 4u || size > kMaxAudioFileBytes || std::memcmp(data, "OggS", 4u) != 0) {
        outErr = "not a valid Ogg Vorbis stream";
        return false;
    }

    int channels = 0;
    int sampleRate = 0;
    short* pcm16 = nullptr;
    const int samples = stb_vorbis_decode_memory(
        data, static_cast<int>(size), &channels, &sampleRate, &pcm16);
    if (samples <= 0 || !pcm16 || channels < 1 || channels > 8 ||
        sampleRate < 4000 || sampleRate > 192000) {
        if (pcm16) {
            std::free(pcm16);
        }
        outErr = "stb_vorbis failed to decode Ogg Vorbis stream";
        return false;
    }

    const std::size_t frameCount = static_cast<std::size_t>(samples);
    std::vector<float> stereoSrc(frameCount * 2u);
    const std::size_t ch = static_cast<std::size_t>(channels);
    for (std::size_t i = 0; i < frameCount; ++i) {
        const float l = static_cast<float>(pcm16[i * ch]) / 32768.0f;
        const float r = (ch >= 2u) ? (static_cast<float>(pcm16[i * ch + 1u]) / 32768.0f) : l;
        stereoSrc[i * 2u] = ClampFloat(l, -1.0f, 1.0f);
        stereoSrc[i * 2u + 1u] = ClampFloat(r, -1.0f, 1.0f);
    }
    std::free(pcm16);

    outPcm.sample_rate = kSampleRate;
    ResampleStereoTo48k(stereoSrc, static_cast<std::uint32_t>(sampleRate), outPcm.stereo_samples);
    return !outPcm.stereo_samples.empty();
}

bool DecodeAudioFile(const std::filesystem::path& path,
                     DecodedPcm& outPcm, std::string& outErr) {
    outPcm = {};
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec || sz == 0u || sz > kMaxAudioFileBytes) {
        outErr = "audio file missing, empty, or exceeds size cap";
        return false;
    }

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        outErr = "failed to open audio file";
        return false;
    }

    // Peek container header so WAV and Ogg Vorbis use built-in zero-dependency decoders
    std::uint8_t header[12]{};
    ifs.read(reinterpret_cast<char*>(header), sizeof(header));
    const std::streamsize got = ifs.gcount();
    if (got == 12 &&
        std::memcmp(header, "RIFF", 4u) == 0 &&
        std::memcmp(header + 8u, "WAVE", 4u) == 0) {
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(sz));
        ifs.seekg(0, std::ios::beg);
        ifs.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        return DecodeWavFromBytes(bytes.data(), bytes.size(), outPcm, outErr);
    }
    if (got >= 4 && std::memcmp(header, "OggS", 4u) == 0) {
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(sz));
        ifs.seekg(0, std::ios::beg);
        ifs.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        return DecodeOggVorbisFromBytes(bytes.data(), bytes.size(), outPcm, outErr);
    }

    ifs.close();
#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
    return DecodeWithMediaFoundation(path, outPcm, outErr);
#else
    outErr = "non-WAV/OGG decoding requires Windows Media Foundation";
    return false;
#endif
}

// =========================================================================
// RetailMixerState
// =========================================================================

void RetailMixerState::SetMasterMute(bool muted) {
    master_muted_.store(muted, std::memory_order_release);
}

bool RetailMixerState::GetMasterMute() const {
    return master_muted_.load(std::memory_order_acquire);
}

void RetailMixerState::SetMasterVolumeScale(float scale) {
    master_scale_.store(ClampFloat(scale, 0.0f, 2.0f), std::memory_order_release);
}

float RetailMixerState::GetMasterVolumeScale() const {
    return master_scale_.load(std::memory_order_acquire);
}

void RetailMixerState::SetCinematicVolumeScale(float scale) {
    cinematic_scale_.store(ClampFloat(scale, 0.0f, 2.0f), std::memory_order_release);
}

float RetailMixerState::GetCinematicVolumeScale() const {
    return cinematic_scale_.load(std::memory_order_acquire);
}

void RetailMixerState::Reset() {
    master_muted_.store(false, std::memory_order_release);
    master_scale_.store(1.0f, std::memory_order_release);
    cinematic_scale_.store(1.0f, std::memory_order_release);
}

RetailMixerState& Mixer() {
    static RetailMixerState instance;
    return instance;
}

// =========================================================================
// AudioEngine
// =========================================================================

AudioEngine::~AudioEngine() {
    if (g_processDetaching.load(std::memory_order_acquire)) {
        StopOutputThread();
        return;
    }
    Shutdown();
}

void AudioEngine::ComputeSpatialGains(const ListenerPose& listener,
                                      const float srcPos[3],
                                      float minDist, float maxDist,
                                      float& outGainL, float& outGainR) {
    if (!listener.valid || !IsFiniteVec3(srcPos) ||
        !IsFiniteVec3(listener.origin) || !IsFiniteVec3(listener.left)) {
        outGainL = 0.70710678f;
        outGainR = 0.70710678f;
        return;
    }
    const double dx = static_cast<double>(srcPos[0]) - static_cast<double>(listener.origin[0]);
    const double dy = static_cast<double>(srcPos[1]) - static_cast<double>(listener.origin[1]);
    const double dz = static_cast<double>(srcPos[2]) - static_cast<double>(listener.origin[2]);
    const double dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!std::isfinite(dist)) {
        outGainL = 0.0f;
        outGainR = 0.0f;
        return;
    }

    const double safeMin = std::isfinite(minDist) ? std::max(0.0, static_cast<double>(minDist)) : 0.0;
    const double safeMax = std::isfinite(maxDist)
        ? std::max(safeMin + 1.0, static_cast<double>(maxDist))
        : (safeMin + 1200.0);

    double atten = 1.0;
    if (dist >= safeMax) {
        atten = 0.0;
    } else if (dist > safeMin) {
        const double span = safeMax - safeMin;
        atten = (span > 0.0 && std::isfinite(span)) ? (1.0 - (dist - safeMin) / span) : 0.0;
    }

    if (!std::isfinite(atten) || atten <= 0.0) {
        outGainL = 0.0f;
        outGainR = 0.0f;
        return;
    }
    if (atten > 1.0) {
        atten = 1.0;
    }

    float pan = 0.0f;
    if (dist > 1e-3) {
        const double invD = 1.0 / dist;
        const double nx = dx * invD;
        const double ny = dy * invD;
        const double nz = dz * invD;
        // BO1 viewaxis[1] is LEFT, so RIGHT = -viewaxis[1]
        const double rightDot = -(nx * static_cast<double>(listener.left[0]) +
                                  ny * static_cast<double>(listener.left[1]) +
                                  nz * static_cast<double>(listener.left[2]));
        pan = ClampFloatOr(static_cast<float>(rightDot), -1.0f, 1.0f, 0.0f);
    }

    // Equal-power stereo panning: pan=-1 -> full L, pan=0 -> 0.707/0.707, pan=+1 -> full R
    const float angle = (pan + 1.0f) * (kPi * 0.25f);
    outGainL = static_cast<float>(std::cos(angle) * atten);
    outGainR = static_cast<float>(std::sin(angle) * atten);
    if (!std::isfinite(outGainL)) outGainL = 0.0f;
    if (!std::isfinite(outGainR)) outGainR = 0.0f;
}

std::uint32_t AudioEngine::AllocVoiceLocked(std::shared_ptr<const DecodedPcm> pcm,
                                            bool is3D, const float pos[3],
                                            float volume, float minDist, float maxDist,
                                            bool loop, float pitch) {
    if (!pcm || pcm->FrameCount() == 0u) return 0u;

    Voice* slot = nullptr;
    for (auto& v : voices_) {
        if (!v.active) {
            slot = &v;
            break;
        }
    }
    if (!slot) return 0u;

    const std::uint32_t handle = next_handle_++;
    if (next_handle_ == 0u) next_handle_ = 1u;

    slot->active = true;
    slot->paused = false;
    slot->loop = loop;
    slot->is_3d = is3D;
    slot->handle = handle;
    slot->music_group_id = 0u;
    slot->pcm = std::move(pcm);
    slot->frame_pos = 0.0;
    slot->volume = ClampFloatOr(volume, 0.0f, 2.0f, 1.0f);
    slot->pitch = ClampFloatOr(pitch, 0.1f, 4.0f, 1.0f);
    if (pos) {
        slot->pos[0] = std::isfinite(pos[0]) ? pos[0] : 0.0f;
        slot->pos[1] = std::isfinite(pos[1]) ? pos[1] : 0.0f;
        slot->pos[2] = std::isfinite(pos[2]) ? pos[2] : 0.0f;
    } else {
        slot->pos[0] = slot->pos[1] = slot->pos[2] = 0.0f;
    }
    slot->min_dist = std::isfinite(minDist) ? std::max(0.0f, minDist) : 64.0f;
    slot->max_dist = std::isfinite(maxDist)
        ? std::max(slot->min_dist + 1.0f, maxDist)
        : std::max(slot->min_dist + 1.0f, 1200.0f);
    if (!std::isfinite(slot->max_dist)) {
        slot->min_dist = 64.0f;
        slot->max_dist = 1200.0f;
    }
    slot->filter.Clear();
    slot->filter.ResetState();
    slot->vol_fade.Cancel();
    slot->pitch_fade.Cancel();
    slot->meter.Reset();
    return handle;
}

AudioEngine::Voice* AudioEngine::FindVoiceLocked(std::uint32_t handle) {
    if (handle == 0u) return nullptr;
    for (auto& v : voices_) {
        if (v.active && v.handle == handle) return &v;
    }
    return nullptr;
}

const AudioEngine::Voice* AudioEngine::FindVoiceLocked(std::uint32_t handle) const {
    if (handle == 0u) return nullptr;
    for (const auto& v : voices_) {
        if (v.active && v.handle == handle) return &v;
    }
    return nullptr;
}

MusicStemGroup* AudioEngine::FindMusicGroupLocked(std::uint32_t groupId) {
    if (groupId == 0u) return nullptr;
    for (auto& g : music_groups_) {
        if (g.active && g.group_id == groupId) return &g;
    }
    return nullptr;
}

const MusicStemGroup* AudioEngine::FindMusicGroupLocked(std::uint32_t groupId) const {
    if (groupId == 0u) return nullptr;
    for (const auto& g : music_groups_) {
        if (g.active && g.group_id == groupId) return &g;
    }
    return nullptr;
}

std::uint32_t AudioEngine::PlayFile2D(const std::filesystem::path& absPath,
                                      float volume, bool loop, float pitch) {
    auto pcm = std::make_shared<DecodedPcm>();
    std::string err;
    if (!DecodeAudioFile(absPath, *pcm, err)) {
        return 0u;
    }
    std::uint32_t handle = 0u;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        handle = AllocVoiceLocked(std::move(pcm), false, nullptr, volume, 64.0f, 1200.0f, loop, pitch);
    }
    if (handle != 0u) {
        EnsureOutputStarted();
    }
    return handle;
}

std::uint32_t AudioEngine::PlayFile3D(const std::filesystem::path& absPath,
                                      const float pos[3], float volume,
                                      float minDist, float maxDist,
                                      bool loop, float pitch) {
    auto pcm = std::make_shared<DecodedPcm>();
    std::string err;
    if (!DecodeAudioFile(absPath, *pcm, err)) {
        return 0u;
    }
    std::uint32_t handle = 0u;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        handle = AllocVoiceLocked(std::move(pcm), true, pos, volume, minDist, maxDist, loop, pitch);
    }
    if (handle != 0u) {
        EnsureOutputStarted();
    }
    return handle;
}

std::uint32_t AudioEngine::PlayDecodedForTest(std::shared_ptr<const DecodedPcm> pcm,
                                              bool is3D, const float pos[3],
                                              float volume, float minDist, float maxDist,
                                              bool loop, float pitch) {
    std::lock_guard<std::mutex> lock(mutex_);
    return AllocVoiceLocked(std::move(pcm), is3D, pos, volume, minDist, maxDist, loop, pitch);
}

bool AudioEngine::Update3D(std::uint32_t handle, const float pos[3],
                           float minDist, float maxDist) {
    std::lock_guard<std::mutex> lock(mutex_);
    Voice* v = FindVoiceLocked(handle);
    if (!v || !v->is_3d || !pos) return false;
    v->pos[0] = std::isfinite(pos[0]) ? pos[0] : 0.0f;
    v->pos[1] = std::isfinite(pos[1]) ? pos[1] : 0.0f;
    v->pos[2] = std::isfinite(pos[2]) ? pos[2] : 0.0f;
    if (std::isfinite(minDist) && minDist >= 0.0f) v->min_dist = minDist;
    if (std::isfinite(maxDist) && maxDist >= 0.0f) {
        v->max_dist = std::max(v->min_dist + 1.0f, maxDist);
    }
    return true;
}

void AudioEngine::UpdateListener(const float origin[3], const float forward[3],
                                 const float left[3], const float up[3]) {
    if (!origin || !forward || !left || !up) return;
    std::lock_guard<std::mutex> lock(mutex_);
    for (int i = 0; i < 3; ++i) {
        listener_.origin[i] = std::isfinite(origin[i]) ? origin[i] : 0.0f;
        listener_.forward[i] = std::isfinite(forward[i]) ? forward[i] : (i == 0 ? 1.0f : 0.0f);
        listener_.left[i] = std::isfinite(left[i]) ? left[i] : (i == 1 ? 1.0f : 0.0f);
        listener_.up[i] = std::isfinite(up[i]) ? up[i] : (i == 2 ? 1.0f : 0.0f);
    }
    listener_.valid = true;
}

bool AudioEngine::Stop(std::uint32_t handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    Voice* v = FindVoiceLocked(handle);
    if (!v) return false;
    v->active = false;
    v->music_group_id = 0u;
    v->pcm.reset();
    v->filter.Clear();
    v->vol_fade.Cancel();
    v->pitch_fade.Cancel();
    v->meter.Reset();
    return true;
}

void AudioEngine::StopAll() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& v : voices_) {
            v.active = false;
            v.music_group_id = 0u;
            v.pcm.reset();
            v.filter.Clear();
            v.vol_fade.Cancel();
            v.pitch_fade.Cancel();
            v.meter.Reset();
        }
        for (auto& g : music_groups_) {
            g.Stop();
        }
        for (auto& z : reverb_zones_) {
            z.active = false;
        }
        reverb_zone_count_ = 0u;
        master_filter_.Clear();
        master_filter_.ResetState();
        master_reverb_.ResetImmediate();
        master_meter_.Reset();
    }
    StopOutputThread();
}

bool AudioEngine::Pause(std::uint32_t handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    Voice* v = FindVoiceLocked(handle);
    if (!v) return false;
    v->paused = true;
    return true;
}

bool AudioEngine::Resume(std::uint32_t handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    Voice* v = FindVoiceLocked(handle);
    if (!v) return false;
    v->paused = false;
    return true;
}

bool AudioEngine::SetVolume(std::uint32_t handle, float volume) {
    std::lock_guard<std::mutex> lock(mutex_);
    Voice* v = FindVoiceLocked(handle);
    if (!v) return false;
    v->vol_fade.Cancel();
    v->volume = ClampFloatOr(volume, 0.0f, 2.0f, 1.0f);
    return true;
}

bool AudioEngine::SetPitch(std::uint32_t handle, float pitch) {
    std::lock_guard<std::mutex> lock(mutex_);
    Voice* v = FindVoiceLocked(handle);
    if (!v) return false;
    v->pitch_fade.Cancel();
    v->pitch = ClampFloatOr(pitch, 0.1f, 4.0f, 1.0f);
    return true;
}

bool AudioEngine::SeekMs(std::uint32_t handle, std::uint32_t ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    Voice* v = FindVoiceLocked(handle);
    if (!v || !v->pcm) return false;
    const std::size_t total = v->pcm->FrameCount();
    const double target = (static_cast<double>(ms) * static_cast<double>(kSampleRate)) / 1000.0;
    if (total == 0u) {
        v->frame_pos = 0.0;
    } else if (target >= static_cast<double>(total)) {
        v->frame_pos = static_cast<double>(total - 1u);
    } else {
        v->frame_pos = target;
    }
    return true;
}

std::uint32_t AudioEngine::GetPositionMs(std::uint32_t handle) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const Voice* v = FindVoiceLocked(handle);
    if (!v || !v->pcm || !std::isfinite(v->frame_pos) || v->frame_pos <= 0.0) return 0u;
    const double ms = (v->frame_pos * 1000.0) / static_cast<double>(kSampleRate);
    if (!std::isfinite(ms) || ms <= 0.0) return 0u;
    if (ms >= static_cast<double>(UINT32_MAX)) return UINT32_MAX;
    return static_cast<std::uint32_t>(ms);
}

double AudioEngine::GetVoiceFramePos(std::uint32_t handle) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const Voice* v = FindVoiceLocked(handle);
    if (!v || !v->pcm) return 0.0;
    return v->frame_pos;
}

bool AudioEngine::IsPlaying(std::uint32_t handle) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const Voice* v = FindVoiceLocked(handle);
    return v != nullptr && !v->paused;
}

bool AudioEngine::VoiceExists(std::uint32_t handle) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return FindVoiceLocked(handle) != nullptr;
}

std::size_t AudioEngine::ActiveVoiceCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t count = 0u;
    for (const auto& v : voices_) {
        if (v.active) ++count;
    }
    return count;
}

bool AudioEngine::SetFilter(int handleOrMaster, const char* type, float cutoffHz, float q) {
    if (!type || !type[0]) return false;
    const FilterType ft = ParseFilterType(type);
    if (ft == FilterType::None) {
        // Explicit "none"/"off" clears the filter; unrecognized strings return false.
        const std::string_view sv(type);
        const bool explicitNone =
            (sv == "none" || sv == "NONE" || sv == "off" || sv == "OFF" || sv == "bypass");
        if (!explicitNone) return false;
        return ClearFilter(handleOrMaster);
    }
    if (handleOrMaster <= 0) {
        master_filter_.SetParams(ft, cutoffHz, q, kSampleRate);
        return true;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    Voice* v = FindVoiceLocked(static_cast<std::uint32_t>(handleOrMaster));
    if (!v) return false;
    v->filter.SetParams(ft, cutoffHz, q, kSampleRate);
    return true;
}

bool AudioEngine::ClearFilter(int handleOrMaster) {
    if (handleOrMaster <= 0) {
        master_filter_.Clear();
        return true;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    Voice* v = FindVoiceLocked(static_cast<std::uint32_t>(handleOrMaster));
    if (!v) return false;
    v->filter.Clear();
    return true;
}

bool AudioEngine::SetReverb(float wetMix, float roomSize, float damping) {
    master_reverb_.SetParams(wetMix, roomSize, damping);
    return true;
}

void AudioEngine::ClearReverb() {
    master_reverb_.Clear();
}

bool AudioEngine::AddReverbZone(std::string_view id, const float mins[3], const float maxs[3],
                                float wet, float roomSize, float damping) {
    if (id.empty() || !mins || !maxs) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    // Update existing zone with matching id if present
    for (std::size_t i = 0; i < reverb_zone_count_; ++i) {
        if (reverb_zones_[i].active && std::string_view(reverb_zones_[i].id) == id) {
            reverb_zones_[i].Set(id, mins, maxs, wet, roomSize, damping);
            return true;
        }
    }
    if (reverb_zone_count_ >= kMaxReverbZones) return false;
    reverb_zones_[reverb_zone_count_].Set(id, mins, maxs, wet, roomSize, damping);
    ++reverb_zone_count_;
    return true;
}

void AudioEngine::ClearReverbZones() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& z : reverb_zones_) {
        z.active = false;
    }
    reverb_zone_count_ = 0u;
}

bool AudioEngine::FadeVolume(int handle, float targetVol, std::uint32_t durationMs, bool stopAtEnd) {
    if (handle <= 0) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    Voice* v = FindVoiceLocked(static_cast<std::uint32_t>(handle));
    if (!v) return false;
    const float clamped = ClampFloatOr(targetVol, 0.0f, 2.0f, 1.0f);
    if (durationMs == 0u) {
        v->vol_fade.Cancel();
        v->volume = clamped;
        if (stopAtEnd) {
            v->active = false;
            v->music_group_id = 0u;
            v->pcm.reset();
            v->meter.Reset();
        }
        return true;
    }
    v->vol_fade.Start(v->volume, clamped, durationMs, stopAtEnd, FadeCurve::Linear, kSampleRate);
    return true;
}

bool AudioEngine::FadePitch(int handle, float targetPitch, std::uint32_t durationMs) {
    if (handle <= 0) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    Voice* v = FindVoiceLocked(static_cast<std::uint32_t>(handle));
    if (!v) return false;
    const float clamped = ClampFloatOr(targetPitch, 0.1f, 4.0f, 1.0f);
    if (durationMs == 0u) {
        v->pitch_fade.Cancel();
        v->pitch = clamped;
        return true;
    }
    v->pitch_fade.Start(v->pitch, clamped, durationMs, false, FadeCurve::Linear, kSampleRate);
    return true;
}

std::uint32_t AudioEngine::CreateMusicGroup(const std::vector<std::uint32_t>& voiceHandles, bool loop) {
    if (voiceHandles.empty() || voiceHandles.size() > kMaxStemsPerGroup) return 0u;
    std::lock_guard<std::mutex> lock(mutex_);
    MusicStemGroup* slot = nullptr;
    for (auto& g : music_groups_) {
        if (!g.active) {
            slot = &g;
            break;
        }
    }
    if (!slot) return 0u;

    for (std::uint32_t h : voiceHandles) {
        Voice* v = FindVoiceLocked(h);
        if (!v || !v->pcm) return 0u;
    }

    const std::uint32_t gid = next_group_id_++;
    if (next_group_id_ == 0u) next_group_id_ = 1u;

    if (!slot->Init(gid, voiceHandles.data(), voiceHandles.size(), loop)) {
        return 0u;
    }
    for (std::uint32_t h : voiceHandles) {
        Voice* v = FindVoiceLocked(h);
        if (v) {
            v->music_group_id = gid;
            v->loop = loop;
            v->frame_pos = 0.0;
        }
    }
    return gid;
}

std::uint32_t AudioEngine::CreateMusicGroupFromFiles(const std::vector<std::filesystem::path>& absPaths,
                                                     float initialVolume, bool loop) {
    if (absPaths.empty() || absPaths.size() > kMaxStemsPerGroup) return 0u;

    std::vector<std::shared_ptr<const DecodedPcm>> decoded;
    decoded.reserve(absPaths.size());
    for (const auto& p : absPaths) {
        auto pcm = std::make_shared<DecodedPcm>();
        std::string err;
        if (!DecodeAudioFile(p, *pcm, err)) {
            return 0u;
        }
        decoded.push_back(std::move(pcm));
    }

    std::uint32_t gid = 0u;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        MusicStemGroup* slot = nullptr;
        for (auto& g : music_groups_) {
            if (!g.active) {
                slot = &g;
                break;
            }
        }
        if (!slot) return 0u;

        std::uint32_t handles[kMaxStemsPerGroup]{};
        std::size_t allocated = 0u;
        for (std::size_t i = 0; i < decoded.size(); ++i) {
            const std::uint32_t h = AllocVoiceLocked(decoded[i], false, nullptr,
                                                     initialVolume, 64.0f, 1200.0f, loop, 1.0f);
            if (h == 0u) {
                for (std::size_t j = 0; j < allocated; ++j) {
                    if (Voice* v = FindVoiceLocked(handles[j])) {
                        v->active = false;
                        v->pcm.reset();
                    }
                }
                return 0u;
            }
            handles[allocated++] = h;
        }

        gid = next_group_id_++;
        if (next_group_id_ == 0u) next_group_id_ = 1u;
        if (!slot->Init(gid, handles, allocated, loop)) {
            for (std::size_t j = 0; j < allocated; ++j) {
                if (Voice* v = FindVoiceLocked(handles[j])) {
                    v->active = false;
                    v->pcm.reset();
                }
            }
            return 0u;
        }
        for (std::size_t j = 0; j < allocated; ++j) {
            if (Voice* v = FindVoiceLocked(handles[j])) {
                v->music_group_id = gid;
            }
        }
    }

    if (gid != 0u) {
        EnsureOutputStarted();
    }
    return gid;
}

bool AudioEngine::SetMusicStemVolume(std::uint32_t groupId, std::size_t stemIdx,
                                     float volume, std::uint32_t fadeMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    MusicStemGroup* g = FindMusicGroupLocked(groupId);
    if (!g) return false;
    return g->SetStemVolume(stemIdx, volume, fadeMs, kSampleRate);
}

bool AudioEngine::CrossfadeMusicGroup(std::uint32_t groupId, std::size_t activeStemIdx,
                                      std::uint32_t fadeMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    MusicStemGroup* g = FindMusicGroupLocked(groupId);
    if (!g) return false;
    return g->Crossfade(activeStemIdx, fadeMs, kSampleRate);
}

bool AudioEngine::StopMusicGroup(std::uint32_t groupId) {
    std::lock_guard<std::mutex> lock(mutex_);
    MusicStemGroup* g = FindMusicGroupLocked(groupId);
    if (!g) return false;
    for (std::size_t i = 0; i < g->stem_count; ++i) {
        if (Voice* v = FindVoiceLocked(g->stems[i].voice_handle)) {
            v->active = false;
            v->music_group_id = 0u;
            v->pcm.reset();
            v->filter.Clear();
            v->vol_fade.Cancel();
            v->pitch_fade.Cancel();
            v->meter.Reset();
        }
    }
    g->Stop();
    return true;
}

double AudioEngine::GetMusicGroupFramePos(std::uint32_t groupId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const MusicStemGroup* g = FindMusicGroupLocked(groupId);
    return g ? g->shared_frame_pos : 0.0;
}

float AudioEngine::GetPeakLevel(int handleOrMaster) const {
    if (handleOrMaster <= 0) {
        return master_meter_.GetPeakLevel();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const Voice* v = FindVoiceLocked(static_cast<std::uint32_t>(handleOrMaster));
    return v ? v->meter.GetPeakLevel() : 0.0f;
}

float AudioEngine::GetRmsLevel(int handleOrMaster) const {
    if (handleOrMaster <= 0) {
        return master_meter_.GetRmsLevel();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const Voice* v = FindVoiceLocked(static_cast<std::uint32_t>(handleOrMaster));
    return v ? v->meter.GetRmsLevel() : 0.0f;
}

void AudioEngine::SetFocusPaused(bool paused) {
    focus_paused_.store(paused, std::memory_order_release);
}

void AudioEngine::Shutdown() {
    StopAll();
}

void AudioEngine::MixChunkLocked(float* acc, std::size_t chunkFrames, float masterScale) {
    std::memset(acc, 0, chunkFrames * 2u * sizeof(float));
    masterScale = ClampFloat(masterScale, 0.0f, 2.0f);

    // 1. Standalone voices (not owned by a synchronized MusicStemGroup)
    for (auto& v : voices_) {
        if (!v.active || v.paused || !v.pcm || v.music_group_id != 0u) continue;
        const std::size_t totalFrames = v.pcm->FrameCount();
        if (totalFrames == 0u) {
            v.active = false;
            v.pcm.reset();
            v.meter.Reset();
            continue;
        }
        if (!std::isfinite(v.frame_pos) || v.frame_pos < 0.0) {
            v.frame_pos = 0.0;
        }
        v.volume = ClampFloatOr(v.volume, 0.0f, 2.0f, 1.0f);
        v.pitch = ClampFloatOr(v.pitch, 0.1f, 4.0f, 1.0f);

        float spL = 1.0f;
        float spR = 1.0f;
        if (v.is_3d) {
            ComputeSpatialGains(listener_, v.pos, v.min_dist, v.max_dist, spL, spR);
        }

        const float* src = v.pcm->stereo_samples.data();
        const bool hasFilter = !v.filter.IsBypassed();
        const bool hasFades = v.vol_fade.active || v.pitch_fade.active;
        const bool hasV3 = se::audio_v3::HasActiveVoices();
        if (hasV3 && !se::audio_v3::IsInlineDspMode()) {
            se::audio_v3::SetInlineDspMode(true);
        }

        float vPeak = 0.0f;
        double vSumSq = 0.0;
        std::size_t rendered = 0u;

        if (!hasFilter && !hasFades && !hasV3) {
            const float gainL = v.volume * spL * masterScale;
            const float gainR = v.volume * spR * masterScale;
            const double step = static_cast<double>(v.pitch);

            for (std::size_t i = 0; i < chunkFrames; ++i) {
                if (v.frame_pos >= static_cast<double>(totalFrames)) {
                    if (v.loop) {
                        v.frame_pos = std::fmod(v.frame_pos, static_cast<double>(totalFrames));
                        if (!std::isfinite(v.frame_pos) || v.frame_pos < 0.0) v.frame_pos = 0.0;
                    } else {
                        v.active = false;
                        v.pcm.reset();
                        break;
                    }
                }
                std::size_t idx0 = static_cast<std::size_t>(v.frame_pos);
                if (idx0 >= totalFrames) idx0 = totalFrames - 1u;
                const std::size_t idx1 = (idx0 + 1u < totalFrames) ? (idx0 + 1u) : (v.loop ? 0u : idx0);
                const float frac = static_cast<float>(v.frame_pos - static_cast<double>(idx0));

                const float rawL = (src[idx0 * 2u] + (src[idx1 * 2u] - src[idx0 * 2u]) * frac) * gainL;
                const float rawR = (src[idx0 * 2u + 1u] + (src[idx1 * 2u + 1u] - src[idx0 * 2u + 1u]) * frac) * gainR;
                const float l = std::isfinite(rawL) ? rawL : 0.0f;
                const float r = std::isfinite(rawR) ? rawR : 0.0f;
                acc[i * 2u] += l;
                acc[i * 2u + 1u] += r;
                const float al = std::fabs(l);
                const float ar = std::fabs(r);
                if (al > vPeak) vPeak = al;
                if (ar > vPeak) vPeak = ar;
                vSumSq += static_cast<double>(l) * l + static_cast<double>(r) * r;
                v.frame_pos += step;
                ++rendered;
            }
        } else {
            for (std::size_t i = 0; i < chunkFrames; ++i) {
                if (v.vol_fade.active) {
                    bool stopNow = false;
                    v.volume = ClampFloatOr(v.vol_fade.StepSample(stopNow), 0.0f, 2.0f, 1.0f);
                    if (stopNow) {
                        v.active = false;
                        v.pcm.reset();
                        break;
                    }
                }
                if (v.pitch_fade.active) {
                    bool unusedStop = false;
                    v.pitch = ClampFloatOr(v.pitch_fade.StepSample(unusedStop), 0.1f, 4.0f, 1.0f);
                }

                if (v.frame_pos >= static_cast<double>(totalFrames)) {
                    if (v.loop) {
                        v.frame_pos = std::fmod(v.frame_pos, static_cast<double>(totalFrames));
                        if (!std::isfinite(v.frame_pos) || v.frame_pos < 0.0) v.frame_pos = 0.0;
                    } else {
                        v.active = false;
                        v.pcm.reset();
                        break;
                    }
                }
                std::size_t idx0 = static_cast<std::size_t>(v.frame_pos);
                if (idx0 >= totalFrames) idx0 = totalFrames - 1u;
                const std::size_t idx1 = (idx0 + 1u < totalFrames) ? (idx0 + 1u) : (v.loop ? 0u : idx0);
                const float frac = static_cast<float>(v.frame_pos - static_cast<double>(idx0));

                const float gainL = v.volume * spL * masterScale;
                const float gainR = v.volume * spR * masterScale;
                const float rawL = (src[idx0 * 2u] + (src[idx1 * 2u] - src[idx0 * 2u]) * frac) * gainL;
                const float rawR = (src[idx0 * 2u + 1u] + (src[idx1 * 2u + 1u] - src[idx0 * 2u + 1u]) * frac) * gainR;
                voice_buf_[i * 2u] = std::isfinite(rawL) ? rawL : 0.0f;
                voice_buf_[i * 2u + 1u] = std::isfinite(rawR) ? rawR : 0.0f;
                v.frame_pos += static_cast<double>(v.pitch);
                ++rendered;
            }

            if (rendered > 0u) {
                if (hasFilter) {
                    v.filter.ProcessStereo(voice_buf_, rendered);
                }
                if (hasV3) {
                    se::audio_v3::ProcessVoiceAudioBlock(v.handle, voice_buf_, rendered, kSampleRate);
                }
                for (std::size_t i = 0; i < rendered; ++i) {
                    const float l = std::isfinite(voice_buf_[i * 2u]) ? voice_buf_[i * 2u] : 0.0f;
                    const float r = std::isfinite(voice_buf_[i * 2u + 1u]) ? voice_buf_[i * 2u + 1u] : 0.0f;
                    acc[i * 2u] += l;
                    acc[i * 2u + 1u] += r;
                    const float al = std::fabs(l);
                    const float ar = std::fabs(r);
                    if (al > vPeak) vPeak = al;
                    if (ar > vPeak) vPeak = ar;
                    vSumSq += static_cast<double>(l) * l + static_cast<double>(r) * r;
                }
            }
        }

        if (v.active) {
            v.meter.UpdateFromStats(vPeak, vSumSq, rendered * 2u);
        } else {
            v.meter.Reset();
        }
    }

    // 2. Synchronized MusicStemGroups (all stems share one sample-accurate frame cursor)
    for (auto& grp : music_groups_) {
        if (!grp.active || grp.stem_count == 0u) continue;

        if (!std::isfinite(grp.shared_frame_pos) || grp.shared_frame_pos < 0.0) {
            grp.shared_frame_pos = 0.0;
        }
        const double startPos = grp.shared_frame_pos;
        const double step = static_cast<double>(ClampFloatOr(grp.master_pitch, 0.1f, 4.0f, 1.0f));
        std::size_t minLoopFrames = 0u;
        std::size_t maxStemFrames = 0u;
        bool anyActiveStem = false;

        for (std::size_t si = 0; si < grp.stem_count; ++si) {
            auto& stem = grp.stems[si];
            Voice* v = FindVoiceLocked(stem.voice_handle);
            if (!v || !v->active || !v->pcm) {
                stem.volume_fade.Advance(chunkFrames, stem.volume);
                continue;
            }
            const std::size_t totalFrames = v->pcm->FrameCount();
            if (totalFrames == 0u) continue;

            anyActiveStem = true;
            if (minLoopFrames == 0u || totalFrames < minLoopFrames) minLoopFrames = totalFrames;
            if (totalFrames > maxStemFrames) maxStemFrames = totalFrames;

            if (v->paused) {
                stem.volume_fade.Advance(chunkFrames, stem.volume);
                continue;
            }

            const float* src = v->pcm->stereo_samples.data();
            const bool hasFilter = !v->filter.IsBypassed();
            double pos = startPos;
            std::size_t rendered = 0u;

            for (std::size_t i = 0; i < chunkFrames; ++i) {
                if (stem.volume_fade.active) {
                    bool unusedStop = false;
                    stem.volume = ClampFloatOr(stem.volume_fade.StepSample(unusedStop), 0.0f, 2.0f, 1.0f);
                }
                if (v->vol_fade.active) {
                    bool stopNow = false;
                    v->volume = ClampFloatOr(v->vol_fade.StepSample(stopNow), 0.0f, 2.0f, 1.0f);
                    if (stopNow) {
                        v->volume = 0.0f;
                    }
                }
                if (pos >= static_cast<double>(totalFrames)) {
                    if (grp.loop) {
                        pos = std::fmod(pos, static_cast<double>(totalFrames));
                        if (!std::isfinite(pos) || pos < 0.0) pos = 0.0;
                    } else {
                        break;
                    }
                }
                std::size_t idx0 = static_cast<std::size_t>(pos);
                if (idx0 >= totalFrames) idx0 = totalFrames - 1u;
                const std::size_t idx1 = (idx0 + 1u < totalFrames) ? (idx0 + 1u) : (grp.loop ? 0u : idx0);
                const float frac = static_cast<float>(pos - static_cast<double>(idx0));

                const float g = v->volume * stem.volume * masterScale;
                const float rawL = (src[idx0 * 2u] + (src[idx1 * 2u] - src[idx0 * 2u]) * frac) * g;
                const float rawR = (src[idx0 * 2u + 1u] + (src[idx1 * 2u + 1u] - src[idx0 * 2u + 1u]) * frac) * g;
                voice_buf_[i * 2u] = std::isfinite(rawL) ? rawL : 0.0f;
                voice_buf_[i * 2u + 1u] = std::isfinite(rawR) ? rawR : 0.0f;
                pos += step;
                ++rendered;
            }

            if (rendered > 0u) {
                if (hasFilter) {
                    v->filter.ProcessStereo(voice_buf_, rendered);
                }
                float vPeak = 0.0f;
                double vSumSq = 0.0;
                for (std::size_t i = 0; i < rendered; ++i) {
                    const float l = std::isfinite(voice_buf_[i * 2u]) ? voice_buf_[i * 2u] : 0.0f;
                    const float r = std::isfinite(voice_buf_[i * 2u + 1u]) ? voice_buf_[i * 2u + 1u] : 0.0f;
                    acc[i * 2u] += l;
                    acc[i * 2u + 1u] += r;
                    const float al = std::fabs(l);
                    const float ar = std::fabs(r);
                    if (al > vPeak) vPeak = al;
                    if (ar > vPeak) vPeak = ar;
                    vSumSq += static_cast<double>(l) * l + static_cast<double>(r) * r;
                }
                v->meter.UpdateFromStats(vPeak, vSumSq, rendered * 2u);
            }
            v->frame_pos = pos;
        }

        if (!anyActiveStem) {
            grp.Stop();
            continue;
        }

        grp.shared_frame_pos = startPos + step * static_cast<double>(chunkFrames);
        if (grp.loop && minLoopFrames > 0u && grp.shared_frame_pos >= static_cast<double>(minLoopFrames)) {
            grp.shared_frame_pos = std::fmod(grp.shared_frame_pos, static_cast<double>(minLoopFrames));
            if (!std::isfinite(grp.shared_frame_pos) || grp.shared_frame_pos < 0.0) {
                grp.shared_frame_pos = 0.0;
            }
        } else if (!grp.loop && maxStemFrames > 0u && grp.shared_frame_pos >= static_cast<double>(maxStemFrames)) {
            for (std::size_t si = 0; si < grp.stem_count; ++si) {
                if (Voice* v = FindVoiceLocked(grp.stems[si].voice_handle)) {
                    v->active = false;
                    v->music_group_id = 0u;
                    v->pcm.reset();
                    v->meter.Reset();
                }
            }
            grp.Stop();
        }
    }

    // 3. Master Biquad Filter (zero-cost bypass when FilterType::None)
    if (!master_filter_.IsBypassed()) {
        master_filter_.ProcessStereo(acc, chunkFrames);
    }

    // 4. Master Stereo Reverb (direct + spatial ReverbZones, zero-cost bypass when wet <= 0.0001)
    float effWet = master_reverb_.GetWetMix();
    float effRoom = master_reverb_.GetRoomSize();
    float effDamp = master_reverb_.GetDamping();
    if (reverb_zone_count_ > 0u && listener_.valid) {
        float zoneWet = 0.0f;
        float zoneRoom = 0.5f;
        float zoneDamp = 0.4f;
        if (EvaluateReverbZones(reverb_zones_, reverb_zone_count_, listener_.origin,
                                zoneWet, zoneRoom, zoneDamp) && zoneWet > effWet) {
            effWet = zoneWet;
            effRoom = zoneRoom;
            effDamp = zoneDamp;
        }
    }
    if (effWet > 0.0001f) {
        master_reverb_.ProcessStereoWithParams(acc, chunkFrames, effWet, effRoom, effDamp);
    }
}

void AudioEngine::MixFrames(std::int16_t* outInterleavedStereo, std::size_t frameCount) {
    if (!outInterleavedStereo || frameCount == 0u) return;

    const bool muted = Mixer().GetMasterMute();
    const float masterScale = muted ? 0.0f : ClampFloat(Mixer().GetMasterVolumeScale(), 0.0f, 2.0f);
    const bool focusPaused = focus_paused_.load(std::memory_order_acquire);

    if (focusPaused) {
        std::memset(outInterleavedStereo, 0, frameCount * 2u * sizeof(std::int16_t));
        master_meter_.UpdateFromStats(0.0f, 0.0, 0u);
        return;
    }

    float masterPeak = 0.0f;
    double masterSumSq = 0.0;
    std::size_t offset = 0u;

    while (offset < frameCount) {
        const std::size_t chunk = std::min<std::size_t>(kMixChunkFrames, frameCount - offset);
        std::int16_t* dst = outInterleavedStereo + offset * 2u;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            MixChunkLocked(mix_acc_, chunk, masterScale);
            for (std::size_t i = 0; i < chunk * 2u; ++i) {
                const float s = mix_acc_[i];
                const float clamped = !std::isfinite(s) ? 0.0f : ClampFloat(s, -1.0f, 1.0f);
                const float a = std::fabs(clamped);
                if (a > masterPeak) masterPeak = a;
                masterSumSq += static_cast<double>(clamped) * static_cast<double>(clamped);
                dst[i] = static_cast<std::int16_t>(clamped * 32767.0f);
            }
        }
        offset += chunk;
    }

    master_meter_.UpdateFromStats(masterPeak, masterSumSq, frameCount * 2u);
}

void AudioEngine::EnsureOutputStarted() {
#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
    if (g_processDetaching.load(std::memory_order_acquire)) return;

    std::lock_guard<std::mutex> lock(output_mutex_);
    if (output_running_.load(std::memory_order_acquire)) return;
    if (output_thread_.joinable()) {
        output_thread_.join();
    }
    if (g_processDetaching.load(std::memory_order_acquire)) return;

    output_running_.store(true, std::memory_order_release);
    output_thread_ = std::thread([this]() {
        // Load real System32\winmm.dll dynamically so we never collide with LinkerMod-SE's own winmm.dll proxy
        wchar_t sysDir[MAX_PATH]{};
        const UINT sysLen = GetSystemDirectoryW(sysDir, MAX_PATH);
        std::wstring winmmPath = (sysLen > 0u && sysLen < MAX_PATH)
            ? (std::wstring(sysDir, sysLen) + L"\\winmm.dll")
            : L"winmm.dll";
        HMODULE hWinmm = LoadLibraryW(winmmPath.c_str());

        using waveOutOpen_t = MMRESULT(WINAPI*)(LPHWAVEOUT, UINT, LPCWAVEFORMATEX, DWORD_PTR, DWORD_PTR, DWORD);
        using waveOutPrepareHeader_t = MMRESULT(WINAPI*)(HWAVEOUT, LPWAVEHDR, UINT);
        using waveOutWrite_t = MMRESULT(WINAPI*)(HWAVEOUT, LPWAVEHDR, UINT);
        using waveOutUnprepareHeader_t = MMRESULT(WINAPI*)(HWAVEOUT, LPWAVEHDR, UINT);
        using waveOutReset_t = MMRESULT(WINAPI*)(HWAVEOUT);
        using waveOutClose_t = MMRESULT(WINAPI*)(HWAVEOUT);

        auto pOpen = hWinmm ? reinterpret_cast<waveOutOpen_t>(GetProcAddress(hWinmm, "waveOutOpen")) : nullptr;
        auto pPrep = hWinmm ? reinterpret_cast<waveOutPrepareHeader_t>(GetProcAddress(hWinmm, "waveOutPrepareHeader")) : nullptr;
        auto pWrite = hWinmm ? reinterpret_cast<waveOutWrite_t>(GetProcAddress(hWinmm, "waveOutWrite")) : nullptr;
        auto pUnprep = hWinmm ? reinterpret_cast<waveOutUnprepareHeader_t>(GetProcAddress(hWinmm, "waveOutUnprepareHeader")) : nullptr;
        auto pReset = hWinmm ? reinterpret_cast<waveOutReset_t>(GetProcAddress(hWinmm, "waveOutReset")) : nullptr;
        auto pClose = hWinmm ? reinterpret_cast<waveOutClose_t>(GetProcAddress(hWinmm, "waveOutClose")) : nullptr;

        WAVEFORMATEX wfx{};
        wfx.wFormatTag = WAVE_FORMAT_PCM;
        wfx.nChannels = 2;
        wfx.nSamplesPerSec = kSampleRate;
        wfx.wBitsPerSample = 16;
        wfx.nBlockAlign = (wfx.nChannels * wfx.wBitsPerSample) / 8;
        wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

        HWAVEOUT hwo = nullptr;
        HANDLE hEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!hEvent) {
            if (hWinmm && !g_processDetaching.load(std::memory_order_acquire)) FreeLibrary(hWinmm);
            output_running_.store(false, std::memory_order_release);
            return;
        }

        const bool opened = (pOpen && pPrep && pWrite && pUnprep && pReset && pClose &&
                             pOpen(&hwo, WAVE_MAPPER, &wfx,
                                   reinterpret_cast<DWORD_PTR>(hEvent), 0, CALLBACK_EVENT) == MMSYSERR_NOERROR);
        if (!opened) {
            // Headless / no audio device fallback: still advance voice clocks at ~21ms cadence
            CloseHandle(hEvent);
            std::int16_t scratch[1024 * 2]{};
            while (output_running_.load(std::memory_order_acquire) &&
                   !g_processDetaching.load(std::memory_order_acquire)) {
                MixFrames(scratch, 1024u);
                Sleep(21);
            }
            if (hWinmm && !g_processDetaching.load(std::memory_order_acquire)) FreeLibrary(hWinmm);
            return;
        }

        constexpr std::size_t kBufCount = 4u;
        constexpr std::size_t kBufFrames = 1024u;
        std::vector<std::int16_t> pcmBufs[kBufCount];
        WAVEHDR hdrs[kBufCount]{};

        for (std::size_t i = 0; i < kBufCount; ++i) {
            pcmBufs[i].resize(kBufFrames * 2u, 0);
            hdrs[i].lpData = reinterpret_cast<LPSTR>(pcmBufs[i].data());
            hdrs[i].dwBufferLength = static_cast<DWORD>(pcmBufs[i].size() * sizeof(std::int16_t));
            pPrep(hwo, &hdrs[i], sizeof(WAVEHDR));
            MixFrames(pcmBufs[i].data(), kBufFrames);
            pWrite(hwo, &hdrs[i], sizeof(WAVEHDR));
        }

        while (output_running_.load(std::memory_order_acquire) &&
               !g_processDetaching.load(std::memory_order_acquire)) {
            WaitForSingleObject(hEvent, 25);
            for (std::size_t i = 0; i < kBufCount; ++i) {
                if ((hdrs[i].dwFlags & WHDR_DONE) != 0) {
                    MixFrames(pcmBufs[i].data(), kBufFrames);
                    pWrite(hwo, &hdrs[i], sizeof(WAVEHDR));
                }
            }
        }

        if (!g_processDetaching.load(std::memory_order_acquire)) {
            pReset(hwo);
            for (std::size_t i = 0; i < kBufCount; ++i) {
                pUnprep(hwo, &hdrs[i], sizeof(WAVEHDR));
            }
            pClose(hwo);
        }
        CloseHandle(hEvent);
        if (hWinmm && !g_processDetaching.load(std::memory_order_acquire)) FreeLibrary(hWinmm);
    });
#endif
}

void AudioEngine::StopOutputThread() {
#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
    const bool detaching = g_processDetaching.load(std::memory_order_acquire);
    output_running_.store(false, std::memory_order_release);
    if (detaching) {
        std::unique_lock<std::mutex> lock(output_mutex_, std::try_to_lock);
        if (output_thread_.joinable()) {
            output_thread_.detach();
        }
        return;
    }

    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(output_mutex_);
        if (output_thread_.joinable()) {
            toJoin = std::move(output_thread_);
        }
    }
    if (toJoin.joinable()) {
        toJoin.join();
    }
#endif
}

AudioEngine& Engine() {
    static AudioEngine instance;
    return instance;
}

void NotifyProcessDetach() noexcept {
    g_processDetaching.store(true, std::memory_order_release);
}

} // namespace se::audio
