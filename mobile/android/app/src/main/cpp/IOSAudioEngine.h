#pragma once

#include "OsmiumProtocol.h"
#include <opus.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

namespace osmium::mobile
{
    // iOS counterpart of AndroidAudioEngine: opus decode -> AVAudioEngine
    // source node, and microphone -> opus encode. Keeps the same public
    // surface as the Android class so OsmiumMobileApi.cpp stays shared.
    class IOSAudioEngine
    {
    public:
        using MicFrameCallback = std::function<void(const uint8_t* opusData, uint16_t payloadBytes,
                                                    uint16_t sampleRate, uint8_t channels, uint16_t sampleCount)>;

        IOSAudioEngine() = default;
        ~IOSAudioEngine();

        IOSAudioEngine(const IOSAudioEngine&) = delete;
        IOSAudioEngine& operator=(const IOSAudioEngine&) = delete;

        void SetMuted(bool muted);
        bool IsMuted() const { return m_Muted.load(std::memory_order_relaxed); }

        void PushOpusFrame(const uint8_t* data, uint16_t bytes, uint16_t sampleRate, uint8_t channels,
                           uint16_t sampleCount, uint32_t sequence, uint64_t captureTimeUs = 0,
                           uint8_t flags = 0, const uint8_t* redundantData = nullptr,
                           uint16_t redundantBytes = 0);

        void NotifyVideoFrameRendered(uint64_t hostCaptureTimeUs, uint64_t clientRenderTimeUs);
        void RecordClockOffset(int64_t clockOffsetUs, uint32_t rttUs);
        void GetAudioTelemetry(uint16_t& outLossPermille, uint16_t& outJitterMs, uint16_t& outBufferMs) const;

        bool StartMicCapture(MicFrameCallback callback);
        void StopMicCapture();
        void StopAll();

    private:
        struct Slot
        {
            uint32_t sequence = 0;
            uint64_t captureTimeUs = 0;
            uint16_t sampleCount = 960;
            uint8_t channels = 2;
            std::vector<uint8_t> data;
        };

        void EnsureDecodeThreadLocked();
        void DecodeLoop();
        bool DecodeOne(const Slot& slot, std::vector<float>& out);
        void Conceal(std::vector<float>& out);
        void PushPcm(const float* interleaved, uint32_t frames, uint8_t channels);
        bool StartPlayback();
        void StopPlayback();
        bool StartMicTap(OpusEncoder* encoder);

        static constexpr uint32_t kRingFrames = 32768;
        static constexpr uint32_t kRingMask = kRingFrames - 1;

        std::mutex m_Mutex;
        std::condition_variable m_Cv;
        std::map<uint32_t, Slot> m_Jitter;
        bool m_HasExpected = false;
        uint32_t m_ExpectedSeq = 0;
        bool m_Stop = false;
        bool m_Priming = true;
        bool m_Playing = false;
        bool m_PlaybackFailed = false; // AVAudioEngine refused the format; audio disabled // true once the ring holds >= kPrimeFrames
        uint64_t m_FirstArrivalUs = 0;
        uint64_t m_LastArrivalUs = 0;
        double m_JitterUs = 8000.0;
        int m_ConsecutivePlc = 0;
        uint32_t m_StatsExpected = 0;
        uint32_t m_StatsLost = 0;
        std::thread m_Thread;

        std::atomic<bool> m_Muted{false};
        std::atomic<uint16_t> m_TelemetryLoss{0};
        std::atomic<uint16_t> m_TelemetryJitterMs{8};
        std::atomic<uint16_t> m_TelemetryBufferMs{0};

        int64_t m_ClockOffsetUs = 0;
        uint32_t m_ClockRttUs = 0;
        bool m_HasClockOffset = false;

        OpusDecoder* m_Decoder = nullptr;
        uint16_t m_DecoderRate = 0;
        uint8_t m_DecoderChannels = 0;

        std::vector<float> m_Ring;             // interleaved stereo
        alignas(64) std::atomic<uint32_t> m_Write{0};
        alignas(64) std::atomic<uint32_t> m_Read{0};

        void* m_EngineHandle = nullptr;   // AVAudioEngine (retained)
        void* m_SourceHandle = nullptr;   // AVAudioSourceNode (retained)
        void* m_TapInstalled = nullptr;   // AVAudioNode the tap was installed on
        std::atomic<bool> m_MicEnabled{false};
        OpusEncoder* m_Encoder = nullptr;
        MicFrameCallback m_MicCb;
    };
}
