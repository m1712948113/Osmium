#pragma once

#include "VideoReassembler.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace osmium::mobile
{
    // iOS counterpart of AndroidVideoDecoder: decodes H.264/HEVC with
    // VideoToolbox and hands every decoded CVPixelBuffer to the render target
    // registered as the current "surface" (an OsmiumTexture from
    // OsmiumEnginePlugin.mm, which Flutter samples through a FlutterTexture).
    class IOSVideoDecoder
    {
    public:
        IOSVideoDecoder() = default;
        ~IOSVideoDecoder();

        IOSVideoDecoder(const IOSVideoDecoder&) = delete;
        IOSVideoDecoder& operator=(const IOSVideoDecoder&) = delete;

        // renderTarget is a borrowed id<OsmiumFrameSink> (see OsmiumFrameSink.h).
        void SetSurface(void* renderTarget);
        void Release();

        uint32_t DecodeAndRender(const AssembledVideoFrame& frame, uint32_t& outDecodeTimeUs,
                                 bool hasBacklog = false, uint64_t* outRenderedCaptureUs = nullptr);

        uint32_t DrainPendingOutput(uint32_t& outDecodeTimeUs, uint64_t* outRenderedCaptureUs = nullptr);

        void RecoverCodec(bool hardRebuild);

        uint32_t GetWidth() const { return m_Width.load(std::memory_order_relaxed); }
        uint32_t GetHeight() const { return m_Height.load(std::memory_order_relaxed); }
        uint8_t GetCodecId() const { return m_CodecId.load(std::memory_order_relaxed); }
        bool IsWaitingForKeyFrame() const { return m_WaitForKeyFrame.load(std::memory_order_relaxed); }
        bool HasSurface() const { return m_HasSurface.load(std::memory_order_acquire); }
        bool HasInFlightFrames() const { return false; } // VideoToolbox output is synchronous here
        bool ConsumeSurfaceStale() { return m_SurfaceStale.exchange(false, std::memory_order_acq_rel); }
        void ResyncAtNextKeyFrame() { m_WaitForKeyFrame.store(true, std::memory_order_relaxed); }

    private:
        void DestroySessionLocked();
        bool EnsureFormatLocked(const AssembledVideoFrame& frame);
        bool EnsureSessionLocked(uint8_t codecId, uint16_t width, uint16_t height);
        // Converts one length-free Annex-B frame into an AVCC (4-byte length
        // prefixed) block buffer that VideoToolbox accepts.
        void* CreateBlockBufferLocked(const AssembledVideoFrame& frame, size_t& outBytes);

        std::mutex m_Mutex;
        void* m_Session = nullptr;     // VTDecompressionSessionRef
        void* m_Format = nullptr;      // CMVideoFormatDescriptionRef
        void* m_Target = nullptr;      // borrowed id<OsmiumFrameSink>
        std::vector<uint8_t> m_ConfigNal; // SPS/PPS/VPS bytes kept for session rebuilds

        std::atomic<bool> m_WaitForKeyFrame{true};
        std::atomic<bool> m_HasSurface{false};
        std::atomic<bool> m_SurfaceStale{false};
        std::atomic<uint8_t> m_CodecId{0};
        std::atomic<uint32_t> m_Width{0};
        std::atomic<uint32_t> m_Height{0};
        std::atomic<uint32_t> m_RenderedFrames{0};
        uint32_t m_LastFormatCodec = 0;
        uint32_t m_LastFormatWidth = 0;
        uint32_t m_LastFormatHeight = 0;
        std::atomic<bool> m_FailedLastFrame{false};
    };
}
