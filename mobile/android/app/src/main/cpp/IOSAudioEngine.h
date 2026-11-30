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
    struct IOSAudioDiag
    {
        uint32_t packets = 0;
        uint32_t decoded = 0;
        uint32_t scheduled = 0;
        uint32_t decodeErrors = 0;
        int32_t playState = 0;   // 0=idle 1=running 2=failed
        int32_t lastError = 0;
    };

    // iOS counterpart of AndroidAudioEngine: opus -> AVAudioPlayerNode,
    // microphone -> opus. Push model (no render callback) so a bad output
    // format can never kill the process.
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

        IOSAudioDiag GetDiag() const;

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
        bool DecodeOne(const Slot& slot, std::vector<float>& out, uint8_t& outChannels);
        void SchedulePcm(const float* interleaved, uint32_t frames, uint8_t channels);
        bool StartPlaybackLocked();
        void StopPlaybackLocked();
        void FlushScheduledLocked();

        std::mutex m_Mutex;
        std::condition_variable m_Cv;
        std::map<uint32_t, Slot> m_Jitter;
        bool m_HasExpected = false;
        uint32_t m_ExpectedSeq = 0;
        bool m_Stop = false;
        bool m_Priming = true;
        uint64_t m_LastArrivalUs = 0;
        double m_JitterUs = 8000.0;
        uint32_t m_StatsExpected = 0;
        uint32_t m_StatsLost = 0;
        std::thread m_Thread;

        std::atomic<bool> m_Muted{false};
        std::atomic<uint16_t> m_TelemetryLoss{0};
        std::atomic<uint16_t> m_TelemetryJitterMs{8};
        std::atomic<uint16_t> m_TelemetryBufferMs{0};

        OpusDecoder* m_Decoder = nullptr;
        uint16_t m_DecoderRate = 0;
        uint8_t m_DecoderChannels = 0;

        void* m_EngineHandle = nullptr;   // AVAudioEngine
        void* m_PlayerHandle = nullptr;   // AVAudioPlayerNode
        void* m_FormatHandle = nullptr;   // AVAudioFormat (48k stereo float)
        bool m_PlaybackFailed = false;
        std::atomic<uint32_t> m_ScheduledBuffers{0};

        std::atomic<bool> m_MicEnabled{false};
        OpusEncoder* m_Encoder = nullptr;
        MicFrameCallback m_MicCb;
        void* m_TapInstalled = nullptr;

        std::atomic<uint32_t> m_DiagPackets{0};
        std::atomic<uint32_t> m_DiagDecoded{0};
        std::atomic<uint32_t> m_DiagScheduled{0};
        std::atomic<uint32_t> m_DiagDecodeErrors{0};
        std::atomic<int32_t> m_DiagPlayState{0};
        std::atomic<int32_t> m_DiagLastError{0};
    };
}
