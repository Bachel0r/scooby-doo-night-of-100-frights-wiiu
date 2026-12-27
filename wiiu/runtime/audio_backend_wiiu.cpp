// Wii U output for the AX/DSP HLE (wiicompiled/runtime/src/hle/audio): the game's AI DMA blocks
// (32 kHz stereo, big-endian, right/left) go into two 16-bit rings that two sndcore2 voices loop over,
// resampled to the 48 kHz renderer by AX. Same scheme as the Simpsons port (surround_output.cpp).
#include "audio_backend.h"

#include <coreinit/cache.h>
#include <coreinit/time.h>
#include <coreinit/thread.h>
#include <coreinit/core.h>
#include <sndcore2/core.h>
#include <sndcore2/device.h>
#include <sndcore2/voice.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <malloc.h>

void WiiUNativeLog(const char* format, ...);

namespace {
constexpr uint32_t kRing = 16384;     // samples per channel, 512 ms at 32 kHz
constexpr uint32_t kTarget = 4800;    // keep ~150 ms ahead of the voice (the game stalls for up to ~120 ms)
constexpr uint32_t kMaxQueue = 9600;  // more than 300 ms queued: drop the block (game ran ahead)
constexpr uint32_t kGuard = 1024;     // silence kept ahead of the writer, so an underrun is quiet
constexpr uint16_t kUnity = 0x8000;

AXVoice* Voice(void* v) { return static_cast<AXVoice*>(v); }
float g_baseRatio = 2.0f / 3.0f;
}  // namespace

AudioBackend& AudioBackend::Instance() {
    static AudioBackend instance;
    return instance;
}

float AudioBackend::EffectiveGainLocked() const { return m_muted ? 0.0f : m_masterVolume; }

void AudioBackend::ApplyVolumeLocked() {
    const uint16_t volume = static_cast<uint16_t>(std::clamp(EffectiveGainLocked(), 0.0f, 1.0f) * kUnity);
    for (void* v : m_voices) {
        if (!v) continue;
        AXVoiceBegin(Voice(v));
        AXVoiceVeData ve{};
        ve.volume = volume;
        AXSetVoiceVe(Voice(v), &ve);
        AXVoiceEnd(Voice(v));
    }
}
void AudioBackend::ApplyGainLocked() { ApplyVolumeLocked(); }

void AudioBackend::SetMasterVolume(float volume) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_masterVolume = std::clamp(volume, 0.0f, 1.0f);
    ApplyVolumeLocked();
}

extern "C" volatile uint32_t g_wiiuPhase[8], g_wiiuPhaseCount[8];  // live state report, native_entry.cpp
void AudioBackend::SetMuted(bool muted) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_muted = muted;
    ApplyVolumeLocked();
}

bool AudioBackend::EnsureInitializedLocked(uint32_t sampleRate, uint32_t channels) {
    if (m_initialized) {
        if (m_sampleRate != sampleRate && m_voices[0]) {
            const float ratio = float(sampleRate) / float(AXGetInputSamplesPerSec());
            for (void* v : m_voices) { AXVoiceBegin(Voice(v)); AXSetVoiceSrcRatio(Voice(v), ratio); AXVoiceEnd(Voice(v)); }
            m_sampleRate = sampleRate;
        }
        return m_voices[0] != nullptr;
    }
    m_initialized = true;  // one attempt only
    m_sampleRate = sampleRate;
    m_channels = channels;
    if (!AXIsInit()) {
        AXInitParams params{};
        params.renderer = AX_INIT_RENDERER_48KHZ;
        params.pipeline = AX_INIT_PIPELINE_SINGLE;
        AXInitWithParams(&params);
    }
    for (int ch = 0; ch < 2; ++ch) {
        m_rings[ch] = static_cast<int16_t*>(memalign(64, kRing * sizeof(int16_t)));
        if (!m_rings[ch]) return false;
        std::memset(m_rings[ch], 0, kRing * sizeof(int16_t));
        DCFlushRange(m_rings[ch], kRing * sizeof(int16_t));
        m_voices[ch] = AXAcquireVoice(31, nullptr, nullptr);
        if (!m_voices[ch]) {
            WiiUNativeLog("audio: could not acquire an AX voice");
            return false;
        }
    }
    const float ratio = float(sampleRate) / float(AXGetInputSamplesPerSec());
    g_baseRatio = ratio;
    for (void* v : m_voices) AXVoiceBegin(Voice(v));
    for (int ch = 0; ch < 2; ++ch) {
        AXVoice* voice = Voice(m_voices[ch]);
        AXSetVoiceType(voice, 0);
        AXVoiceVeData ve{};
        ve.volume = kUnity;
        AXSetVoiceVe(voice, &ve);
        AXVoiceDeviceMixData tv[6]{};
        tv[ch].bus[0].volume = kUnity;
        AXSetVoiceDeviceMix(voice, AX_DEVICE_TYPE_TV, 0, tv);
        AXVoiceDeviceMixData drc[6]{};
        drc[ch].bus[0].volume = kUnity;
        AXSetVoiceDeviceMix(voice, AX_DEVICE_TYPE_DRC, 0, drc);
        AXSetVoiceSrcType(voice, AX_VOICE_SRC_TYPE_LINEAR);
        AXSetVoiceSrcRatio(voice, ratio);
        AXVoiceOffsets offsets{};
        offsets.dataType = AX_VOICE_FORMAT_LPCM16;
        offsets.loopingEnabled = AX_VOICE_LOOP_ENABLED;
        offsets.loopOffset = 0;
        offsets.endOffset = kRing - 1;
        offsets.currentOffset = 0;
        offsets.data = m_rings[ch];
        AXSetVoiceOffsets(voice, &offsets);
    }
    for (void* v : m_voices) AXSetVoiceState(Voice(v), AX_VOICE_STATE_PLAYING);
    for (void* v : m_voices) AXVoiceEnd(Voice(v));
    m_write = kTarget;
    ApplyVolumeLocked();
    WiiUNativeLog("audio: Wii U AX output open, %u Hz in, ratio %.4f", sampleRate, ratio);
    return true;
}

bool AudioBackend::Init(uint32_t sampleRate, uint32_t channels) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return EnsureInitializedLocked(sampleRate, channels);
}

void AudioBackend::Shutdown() {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (int ch = 0; ch < 2; ++ch) {
        if (m_voices[ch]) {
            AXVoiceBegin(Voice(m_voices[ch]));
            AXSetVoiceState(Voice(m_voices[ch]), AX_VOICE_STATE_STOPPED);
            AXVoiceEnd(Voice(m_voices[ch]));
            AXFreeVoice(Voice(m_voices[ch]));
            m_voices[ch] = nullptr;
        }
        std::free(m_rings[ch]);
        m_rings[ch] = nullptr;
    }
    m_initialized = false;
}

bool AudioBackend::QueueHasCapacityLocked(int) { return true; }
uint32_t AudioBackend::QueueLimitBytesLocked() const { return kMaxQueue * 4u; }

// Frames are left/right pairs of native (big-endian) int16 here.
static void WriteFrames(int16_t* const rings[2], uint32_t& write, const int16_t* src, uint32_t frames, bool rightFirst) {
    const uint32_t start = write;
    for (uint32_t i = 0; i < frames; ++i) {
        const uint32_t at = (start + i) % kRing;
        rings[0][at] = src[i * 2 + (rightFirst ? 1 : 0)];
        rings[1][at] = src[i * 2 + (rightFirst ? 0 : 1)];
    }
    for (uint32_t i = 0; i < kGuard; ++i) {
        const uint32_t at = (start + frames + i) % kRing;
        rings[0][at] = 0;
        rings[1][at] = 0;
    }
    // Flush the written span plus the guard (two ranges when it wraps).
    const uint32_t span = frames + kGuard;
    for (int ch = 0; ch < 2; ++ch) {
        const uint32_t first = std::min(span, kRing - start);
        DCFlushRange(rings[ch] + start, first * sizeof(int16_t));
        if (span > first) DCFlushRange(rings[ch], (span - first) * sizeof(int16_t));
    }
    write = (start + frames) % kRing;
}

static bool PushFrames(void* const voices[2], int16_t* const rings[2], uint32_t& write, uint32_t& underruns, uint32_t& drops,
                       const int16_t* src, uint32_t frames, bool rightFirst) {
    if (!voices[0] || frames == 0) return false;
    AXVoiceOffsets offsets{};
    AXGetVoiceOffsets(static_cast<AXVoice*>(voices[0]), &offsets);
    const uint32_t base = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(rings[0]) - reinterpret_cast<uintptr_t>(offsets.data)) / sizeof(int16_t));
    const uint32_t read = (offsets.currentOffset - base) % kRing;
    const uint32_t queued = (write + kRing - read) % kRing;
    // The game catches up in bursts after a stall, so the queue can legitimately grow well past
    // kTarget; only a "queue" near the full ring means the voice passed the writer.
    if (queued > kRing - 2048) {  // the voice passed the writer: restart ahead of it
        ++underruns;
        write = (read + kTarget) % kRing;
    } else if (queued > kMaxQueue) {
        ++drops;
        return true;
    } else {
        // The game feeds 31.5-32 kHz rather than exactly 32 kHz: steer the playback rate by up to
        // -3 %/+2 % from the fill level so the ring neither runs dry nor fills up.
        static float lastScale = 1.0f;
        float scale = 1.0f + 0.03f * (float(int(queued) - int(kTarget)) / float(kTarget));
        scale = std::clamp(scale, 0.97f, 1.02f);
        if (std::fabs(scale - lastScale) > 0.002f) {
            const float ratio = g_baseRatio * scale;
            for (int ch = 0; ch < 2; ++ch) {
                AXVoiceBegin(static_cast<AXVoice*>(voices[ch]));
                AXSetVoiceSrcRatio(static_cast<AXVoice*>(voices[ch]), ratio);
                AXVoiceEnd(static_cast<AXVoice*>(voices[ch]));
            }
            lastScale = scale;
        }
    }
    WriteFrames(rings, write, src, frames, rightFirst);
    return true;
}

// HOME menu: the voices loop over their rings, so without this the last half second would repeat.
// After it the sound stays off until the game delivers again, and starts from silence.
static volatile bool g_resumeSound = false;
void WiiUAudioPause(bool pause) {
    if (pause) { g_resumeSound = false; AudioBackend::Instance().SetMuted(true); }
    else g_resumeSound = true;
}

bool AudioBackend::PushWiiAiSamplesBE16(const uint8_t* data, size_t bytes) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (g_resumeSound && m_voices[0]) {
        g_resumeSound = false;
        for (int ch = 0; ch < 2; ++ch) {
            std::memset(m_rings[ch], 0, kRing * sizeof(int16_t));
            DCFlushRange(m_rings[ch], kRing * sizeof(int16_t));
        }
        m_muted = false;
        ApplyVolumeLocked();
    }
    static int peak = 0;
    const int16_t* frames = reinterpret_cast<const int16_t*>(data);
    for (size_t i = 0; i < bytes / 2u; ++i) peak = std::max(peak, std::abs(int(frames[i])));
    static OSTime lastReport = 0;
    static uint64_t framesSince = 0;
    framesSince += bytes / 4u;
    if (++m_pushes % 3000u == 0u) {  // ~9 s of 3 ms blocks
        const OSTime now = OSGetTime();
        const uint64_t us = lastReport ? OSTicksToMicroseconds(now - lastReport) : 0;
        WiiUNativeLog("audio: pushes %u underruns %u drops %u peak %d rate %u Hz", m_pushes, m_underruns, m_drops, peak,
                      us ? unsigned(framesSince * 1000000ull / us) : 0u);
        lastReport = now;
        framesSince = 0;
        peak = 0;
    }
    // Big-endian int16 is native on the Wii U; the AI frame order is right, left.
    ++g_wiiuPhaseCount[5]; g_wiiuPhase[5] = 1;
    const bool pushed = PushFrames(m_voices, m_rings, m_write, m_underruns, m_drops, reinterpret_cast<const int16_t*>(data),
                      static_cast<uint32_t>(bytes / 4u), true);
    g_wiiuPhase[5] = 0;
    return pushed;
}

bool AudioBackend::PushSamplesLE16(const int16_t* samples, size_t sampleCount) {
    std::lock_guard<std::mutex> lock(m_mutex);
    // Already host-endian left/right pairs.
    return PushFrames(m_voices, m_rings, m_write, m_underruns, m_drops, samples, static_cast<uint32_t>(sampleCount / 2u), false);
}

void WiiUMoveMixWorkerToCpu2() {
    OSThread* self = OSGetCurrentThread();
    OSSetThreadAffinity(self, OS_THREAD_ATTRIB_AFFINITY_CPU2);
    OSSetThreadName(self, "AX mix");
    OSYieldThread();
    WiiUNativeLog("audio: mix worker on core %u", OSGetCoreId());
}

