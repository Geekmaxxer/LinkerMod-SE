#include "se_audio_engine.hpp"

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

float ClampFloat(float v, float lo, float hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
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
                        const float* fptr = reinterpret_cast<const float*>(ptr);
                        const std::size_t totalFloats = curLen / sizeof(float);
                        const std::size_t frames = totalFloats / channels;
                        stereoSrc.reserve(stereoSrc.size() + frames * 2u);
                        for (std::size_t i = 0; i < frames; ++i) {
                            const float l = fptr[i * channels];
                            const float r = (channels >= 2u) ? fptr[i * channels + 1u] : l;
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
            return ClampFloat(v, -1.0f, 1.0f);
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
    Shutdown();
}

void AudioEngine::ComputeSpatialGains(const ListenerPose& listener,
                                      const float srcPos[3],
                                      float minDist, float maxDist,
                                      float& outGainL, float& outGainR) {
    if (!listener.valid || !srcPos) {
        outGainL = 0.70710678f;
        outGainR = 0.70710678f;
        return;
    }
    const float dx = srcPos[0] - listener.origin[0];
    const float dy = srcPos[1] - listener.origin[1];
    const float dz = srcPos[2] - listener.origin[2];
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);

    const float safeMin = std::max(0.0f, minDist);
    const float safeMax = std::max(safeMin + 1.0f, maxDist);

    float atten = 1.0f;
    if (dist >= safeMax) {
        atten = 0.0f;
    } else if (dist > safeMin) {
        atten = 1.0f - (dist - safeMin) / (safeMax - safeMin);
    }

    if (atten <= 0.0f) {
        outGainL = 0.0f;
        outGainR = 0.0f;
        return;
    }

    float pan = 0.0f;
    if (dist > 1e-3f) {
        const float invD = 1.0f / dist;
        const float nx = dx * invD;
        const float ny = dy * invD;
        const float nz = dz * invD;
        // BO1 viewaxis[1] is LEFT, so RIGHT = -viewaxis[1]
        const float rightDot = -(nx * listener.left[0] +
                                 ny * listener.left[1] +
                                 nz * listener.left[2]);
        pan = ClampFloat(rightDot, -1.0f, 1.0f);
    }

    // Equal-power stereo panning: pan=-1 -> full L, pan=0 -> 0.707/0.707, pan=+1 -> full R
    const float angle = (pan + 1.0f) * (kPi * 0.25f);
    outGainL = std::cos(angle) * atten;
    outGainR = std::sin(angle) * atten;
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
    slot->pcm = std::move(pcm);
    slot->frame_pos = 0.0;
    slot->volume = ClampFloat(volume, 0.0f, 2.0f);
    slot->pitch = ClampFloat(pitch, 0.1f, 4.0f);
    if (pos) {
        slot->pos[0] = pos[0];
        slot->pos[1] = pos[1];
        slot->pos[2] = pos[2];
    } else {
        slot->pos[0] = slot->pos[1] = slot->pos[2] = 0.0f;
    }
    slot->min_dist = std::max(0.0f, minDist);
    slot->max_dist = std::max(slot->min_dist + 1.0f, maxDist);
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
    v->pos[0] = pos[0];
    v->pos[1] = pos[1];
    v->pos[2] = pos[2];
    if (minDist >= 0.0f) v->min_dist = minDist;
    if (maxDist >= 0.0f) v->max_dist = std::max(v->min_dist + 1.0f, maxDist);
    return true;
}

void AudioEngine::UpdateListener(const float origin[3], const float forward[3],
                                 const float left[3], const float up[3]) {
    if (!origin || !forward || !left || !up) return;
    std::lock_guard<std::mutex> lock(mutex_);
    std::memcpy(listener_.origin, origin, sizeof(listener_.origin));
    std::memcpy(listener_.forward, forward, sizeof(listener_.forward));
    std::memcpy(listener_.left, left, sizeof(listener_.left));
    std::memcpy(listener_.up, up, sizeof(listener_.up));
    listener_.valid = true;
}

bool AudioEngine::Stop(std::uint32_t handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    Voice* v = FindVoiceLocked(handle);
    if (!v) return false;
    v->active = false;
    v->pcm.reset();
    return true;
}

void AudioEngine::StopAll() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& v : voices_) {
            v.active = false;
            v.pcm.reset();
        }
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
    v->volume = ClampFloat(volume, 0.0f, 2.0f);
    return true;
}

bool AudioEngine::SetPitch(std::uint32_t handle, float pitch) {
    std::lock_guard<std::mutex> lock(mutex_);
    Voice* v = FindVoiceLocked(handle);
    if (!v) return false;
    v->pitch = ClampFloat(pitch, 0.1f, 4.0f);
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
    if (!v || !v->pcm) return 0u;
    return static_cast<std::uint32_t>((v->frame_pos * 1000.0) / static_cast<double>(kSampleRate));
}

bool AudioEngine::IsPlaying(std::uint32_t handle) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const Voice* v = FindVoiceLocked(handle);
    return v != nullptr && !v->paused;
}

std::size_t AudioEngine::ActiveVoiceCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t count = 0u;
    for (const auto& v : voices_) {
        if (v.active) ++count;
    }
    return count;
}

void AudioEngine::SetFocusPaused(bool paused) {
    focus_paused_.store(paused, std::memory_order_release);
}

void AudioEngine::Shutdown() {
    StopAll();
}

void AudioEngine::MixFrames(std::int16_t* outInterleavedStereo, std::size_t frameCount) {
    if (!outInterleavedStereo || frameCount == 0u) return;

    std::vector<float> acc(frameCount * 2u, 0.0f);
    const bool muted = Mixer().GetMasterMute();
    const float masterScale = muted ? 0.0f : Mixer().GetMasterVolumeScale();
    const bool focusPaused = focus_paused_.load(std::memory_order_acquire);

    if (!focusPaused) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& v : voices_) {
            if (!v.active || v.paused || !v.pcm) continue;
            const std::size_t totalFrames = v.pcm->FrameCount();
            if (totalFrames == 0u) {
                v.active = false;
                v.pcm.reset();
                continue;
            }

            float gainL = v.volume * masterScale;
            float gainR = v.volume * masterScale;
            if (v.is_3d) {
                float spL = 0.0f;
                float spR = 0.0f;
                ComputeSpatialGains(listener_, v.pos, v.min_dist, v.max_dist, spL, spR);
                gainL *= spL;
                gainR *= spR;
            }

            const float* src = v.pcm->stereo_samples.data();
            const double step = static_cast<double>(v.pitch);

            for (std::size_t i = 0; i < frameCount; ++i) {
                if (v.frame_pos >= static_cast<double>(totalFrames)) {
                    if (v.loop) {
                        v.frame_pos = std::fmod(v.frame_pos, static_cast<double>(totalFrames));
                    } else {
                        v.active = false;
                        v.pcm.reset();
                        break;
                    }
                }
                const std::size_t idx0 = static_cast<std::size_t>(v.frame_pos);
                const std::size_t idx1 = (idx0 + 1u < totalFrames) ? (idx0 + 1u) : (v.loop ? 0u : idx0);
                const float frac = static_cast<float>(v.frame_pos - static_cast<double>(idx0));

                const float l = src[idx0 * 2u] + (src[idx1 * 2u] - src[idx0 * 2u]) * frac;
                const float r = src[idx0 * 2u + 1u] + (src[idx1 * 2u + 1u] - src[idx0 * 2u + 1u]) * frac;
                acc[i * 2u] += l * gainL;
                acc[i * 2u + 1u] += r * gainR;
                v.frame_pos += step;
            }
        }
    }

    for (std::size_t i = 0; i < frameCount * 2u; ++i) {
        const float clamped = ClampFloat(acc[i], -1.0f, 1.0f);
        outInterleavedStereo[i] = static_cast<std::int16_t>(clamped * 32767.0f);
    }
}

void AudioEngine::EnsureOutputStarted() {
#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
    std::lock_guard<std::mutex> lock(output_mutex_);
    if (output_running_.load(std::memory_order_acquire)) return;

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
            if (hWinmm) FreeLibrary(hWinmm);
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
            while (output_running_.load(std::memory_order_acquire)) {
                MixFrames(scratch, 1024u);
                Sleep(21);
            }
            if (hWinmm) FreeLibrary(hWinmm);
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

        while (output_running_.load(std::memory_order_acquire)) {
            WaitForSingleObject(hEvent, 25);
            for (std::size_t i = 0; i < kBufCount; ++i) {
                if ((hdrs[i].dwFlags & WHDR_DONE) != 0) {
                    MixFrames(pcmBufs[i].data(), kBufFrames);
                    pWrite(hwo, &hdrs[i], sizeof(WAVEHDR));
                }
            }
        }

        pReset(hwo);
        for (std::size_t i = 0; i < kBufCount; ++i) {
            pUnprep(hwo, &hdrs[i], sizeof(WAVEHDR));
        }
        pClose(hwo);
        CloseHandle(hEvent);
        if (hWinmm) FreeLibrary(hWinmm);
    });
#endif
}

void AudioEngine::StopOutputThread() {
#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(output_mutex_);
        output_running_.store(false, std::memory_order_release);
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

} // namespace se::audio
