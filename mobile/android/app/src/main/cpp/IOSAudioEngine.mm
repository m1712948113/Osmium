#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>

#include "IOSAudioEngine.h"
#include "MobilePlatform.h"
#include "MobileTransport.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace osmium::mobile
{
    namespace
    {
        constexpr int kTargetRate = 48000;
        constexpr int kTargetChannels = 2;
        constexpr uint32_t kPrimeFrames = 2400;   // 50 ms of lead-in before playback starts
        constexpr uint32_t kMaxRingFill = 9600;   // 200 ms hard cap, drop oldest beyond this
    }

    IOSAudioEngine::~IOSAudioEngine()
    {
        StopAll();
        if (m_Decoder) { opus_decoder_destroy(m_Decoder); m_Decoder = nullptr; }
        if (m_Encoder) { opus_encoder_destroy(m_Encoder); m_Encoder = nullptr; }
    }

    void IOSAudioEngine::SetMuted(bool muted)
    {
        m_Muted.store(muted, std::memory_order_relaxed);
    }

    void IOSAudioEngine::RecordClockOffset(int64_t clockOffsetUs, uint32_t rttUs)
    {
        if (rttUs == 0 || (m_HasClockOffset && rttUs >= m_ClockRttUs)) return;
        m_ClockOffsetUs = clockOffsetUs;
        m_ClockRttUs = rttUs;
        m_HasClockOffset = true;
    }

    void IOSAudioEngine::NotifyVideoFrameRendered(uint64_t /*hostCaptureTimeUs*/, uint64_t /*clientRenderTimeUs*/)
    {
        // A/V drift compensation lives in the jitter window for now; the ring
        // is drained at the hardware rate and the 50 ms lead-in absorbs jitter.
    }

    void IOSAudioEngine::GetAudioTelemetry(uint16_t& outLossPermille, uint16_t& outJitterMs, uint16_t& outBufferMs) const
    {
        outLossPermille = m_TelemetryLoss.load(std::memory_order_relaxed);
        outJitterMs = m_TelemetryJitterMs.load(std::memory_order_relaxed);
        const uint32_t fill = (m_Write.load(std::memory_order_acquire) - m_Read.load(std::memory_order_acquire)) & kRingMask;
        outBufferMs = static_cast<uint16_t>((fill * 1000u) / kTargetRate);
    }

    void IOSAudioEngine::PushOpusFrame(const uint8_t* data, uint16_t bytes, uint16_t sampleRate, uint8_t channels,
                                       uint16_t sampleCount, uint32_t sequence, uint64_t captureTimeUs,
                                       uint8_t /*flags*/, const uint8_t* /*redundantData*/, uint16_t /*redundantBytes*/)
    {
        if (!data || bytes == 0) return;
        if (m_PlaybackFailed) return; // AVAudioEngine refused the format; keep video alive
        std::lock_guard<std::mutex> lock(m_Mutex);
        EnsureDecodeThreadLocked();

        const uint64_t nowUs = MobileTransport::NowMicros();
        if (m_LastArrivalUs != 0)
        {
            const double delta = static_cast<double>(nowUs - m_LastArrivalUs);
            const double expected = 1000000.0 * static_cast<double>(sampleCount) / static_cast<double>(sampleRate ? sampleRate : 48000);
            const double excursion = delta > expected ? delta - expected : expected - delta;
            m_JitterUs = m_JitterUs * 0.95 + excursion * 0.05;
            m_TelemetryJitterMs.store(static_cast<uint16_t>(std::min<double>(m_JitterUs / 1000.0, 250.0)), std::memory_order_relaxed);
        }
        m_LastArrivalUs = nowUs;
        if (m_FirstArrivalUs == 0) m_FirstArrivalUs = nowUs;

        if (m_HasExpected)
        {
            const int32_t gap = static_cast<int32_t>(sequence - m_ExpectedSeq);
            if (gap > 0 && gap < 64)
            {
                m_StatsLost += static_cast<uint32_t>(gap);
            }
        }
        m_StatsExpected++;

        Slot slot;
        slot.sequence = sequence;
        slot.captureTimeUs = captureTimeUs;
        slot.sampleCount = sampleCount ? sampleCount : 960;
        slot.channels = channels ? channels : 2;
        slot.data.assign(data, data + bytes);
        m_Jitter[sequence] = std::move(slot);

        if (m_Jitter.size() > 64)
        {
            m_Jitter.erase(m_Jitter.begin());
            m_StatsLost++;
        }

        const uint32_t denom = m_StatsExpected ? m_StatsExpected : 1;
        m_TelemetryLoss.store(static_cast<uint16_t>(std::min<uint32_t>((m_StatsLost * 1000u) / denom, 1000u)), std::memory_order_relaxed);
        m_Cv.notify_one();
    }

    void IOSAudioEngine::EnsureDecodeThreadLocked()
    {
        if (m_Thread.joinable()) return;
        m_Stop = false;
        StartPlayback();
        m_Thread = std::thread([this]() { DecodeLoop(); });
    }

    bool IOSAudioEngine::DecodeOne(const Slot& slot, std::vector<float>& out)
    {
        const int channels = slot.channels == 1 ? 1 : 2;
        if (!m_Decoder || m_DecoderRate != kTargetRate || m_DecoderChannels != channels)
        {
            if (m_Decoder) opus_decoder_destroy(m_Decoder);
            int err = 0;
            m_Decoder = opus_decoder_create(kTargetRate, channels, &err);
            if (!m_Decoder || err != OPUS_OK)
            {
                m_Decoder = nullptr;
                return false;
            }
            m_DecoderRate = kTargetRate;
            m_DecoderChannels = static_cast<uint8_t>(channels);
        }
        const int maxFrames = 5760;
        const size_t need = static_cast<size_t>(maxFrames) * static_cast<size_t>(channels);
        if (out.size() < need) out.resize(need);
        const int decoded = opus_decode_float(m_Decoder, slot.data.data(), static_cast<opus_int32>(slot.data.size()),
                                              out.data(), maxFrames, 0);
        if (decoded <= 0) return false;
        out.resize(static_cast<size_t>(decoded) * static_cast<size_t>(channels));
        return true;
    }

    void IOSAudioEngine::Conceal(std::vector<float>& out)
    {
        if (!m_Decoder) { out.clear(); return; }
        const int channels = m_DecoderChannels == 1 ? 1 : 2;
        const int maxFrames = 960;
        const size_t need = static_cast<size_t>(maxFrames) * static_cast<size_t>(channels);
        if (out.size() < need) out.resize(need);
        const int decoded = opus_decode_float(m_Decoder, nullptr, 0, out.data(), maxFrames, 0);
        if (decoded <= 0) { out.clear(); return; }
        out.resize(static_cast<size_t>(decoded) * static_cast<size_t>(channels));
    }

    void IOSAudioEngine::PushPcm(const float* interleaved, uint32_t frames, uint8_t channels)
    {
        uint32_t write = m_Write.load(std::memory_order_relaxed);
        const uint32_t read = m_Read.load(std::memory_order_acquire);
        if (((write - read) & kRingMask) > kMaxRingFill)
        {
            m_Read.store((write - kMaxRingFill) & kRingMask, std::memory_order_release);
        }
        for (uint32_t i = 0; i < frames; ++i)
        {
            const float l = interleaved[i * channels];
            const float r = channels > 1 ? interleaved[i * channels + 1] : l;
            m_Ring[(write * 2) % (kRingFrames * 2)] = l;
            m_Ring[(write * 2 + 1) % (kRingFrames * 2)] = r;
            write = (write + 1) & kRingMask;
        }
        m_Write.store(write, std::memory_order_release);
    }

    void IOSAudioEngine::DecodeLoop()
    {
        std::vector<float> pcm;
        while (true)
        {
            Slot slot;
            bool hasSlot = false;
            {
                std::unique_lock<std::mutex> lock(m_Mutex);
                m_Cv.wait_for(lock, std::chrono::milliseconds(20), [this]() { return m_Stop || !m_Jitter.empty(); });
                if (m_Stop) break;
                if (m_Jitter.empty()) continue;

                if (!m_HasExpected)
                {
                    m_ExpectedSeq = m_Jitter.begin()->first;
                    m_HasExpected = true;
                }
                auto it = m_Jitter.find(m_ExpectedSeq);
                if (it != m_Jitter.end())
                {
                    slot = it->second;
                    m_Jitter.erase(it);
                    hasSlot = true;
                    m_ExpectedSeq++;
                    m_ConsecutivePlc = 0;
                }
                else if (!m_Jitter.empty() && static_cast<int32_t>(m_Jitter.begin()->first - m_ExpectedSeq) > 3)
                {
                    // The expected packet will never arrive: conceal and move on.
                    m_ExpectedSeq++;
                    m_ConsecutivePlc++;
                }
                else
                {
                    continue;
                }
            }

            if (hasSlot && DecodeOne(slot, pcm))
            {
                PushPcm(pcm.data(), static_cast<uint32_t>(pcm.size() / (slot.channels == 1 ? 1 : 2)), slot.channels);
            }
            else if (!hasSlot && m_ConsecutivePlc <= 6)
            {
                Conceal(pcm);
                if (!pcm.empty()) PushPcm(pcm.data(), static_cast<uint32_t>(pcm.size() / (m_DecoderChannels == 1 ? 1 : 2)), m_DecoderChannels);
            }
        }
    }

    bool IOSAudioEngine::StartPlayback()
    {
        if (m_EngineHandle) return true;
        if (m_PlaybackFailed) return false;
        if (m_Ring.empty()) m_Ring.assign(static_cast<size_t>(kRingFrames) * 2u, 0.0f);

        @try
        {
            NSError* error = nil;
            AVAudioSession* session = [AVAudioSession sharedInstance];
            [session setCategory:AVAudioSessionCategoryPlayAndRecord
                     withOptions:AVAudioSessionCategoryOptionDefaultToSpeaker |
                                 AVAudioSessionCategoryOptionAllowBluetoothA2DP |
                                 AVAudioSessionCategoryOptionMixWithOthers
                           error:&error];
            [session setMode:AVAudioSessionModeVideoChat error:&error];
            [session setPreferredSampleRate:kTargetRate error:&error];
            [session setPreferredIOBufferDuration:0.005 error:&error];
            if (![session setActive:YES error:&error])
            {
                OSMIUM_LOGW("OsmiumAudio", "AVAudioSession activate failed: %s", error.localizedDescription.UTF8String);
            }

            AVAudioEngine* engine = [[AVAudioEngine alloc] init];
            // AVAudioSourceNode rejects interleaved PCM (AudioUnit -10868), so use the
            // standard de-interleaved layout: two mono float buffers per render block.
            AVAudioFormat* format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:kTargetRate
                                                                                   channels:kTargetChannels];
            if (!format)
            {
                m_PlaybackFailed = true;
                return false;
            }

            IOSAudioEngine* self = this;
            AVAudioSourceNode* source = [[AVAudioSourceNode alloc] initWithFormat:format
                renderBlock:^OSStatus(BOOL* isSilence, const AudioTimeStamp* /*ts*/,
                                      AVAudioFrameCount frameCount, AudioBufferList* outputData) {
                    const uint32_t want = static_cast<uint32_t>(frameCount);
                    uint32_t read = self->m_Read.load(std::memory_order_acquire);
                    const uint32_t write = self->m_Write.load(std::memory_order_acquire);
                    const uint32_t avail = (write - read) & kRingMask;

                    if (!self->m_Playing && avail >= kPrimeFrames) self->m_Playing = true;
                    if (self->m_Playing && avail < 480) self->m_Playing = false;

                    const bool play = self->m_Playing && !self->m_Muted.load(std::memory_order_relaxed);
                    const uint32_t take = play ? std::min(avail, want) : 0;

                    for (uint32_t b = 0; b < outputData->mNumberBuffers; ++b)
                    {
                        float* dst = static_cast<float*>(outputData->mBuffers[b].mData);
                        if (!dst) continue;
                        const bool right = (b == 1);
                        for (uint32_t i = 0; i < want; ++i)
                        {
                            float v = 0.0f;
                            if (i < take)
                            {
                                v = self->m_Ring[((read + i) * 2 + (right ? 1 : 0)) % (kRingFrames * 2)];
                            }
                            dst[i] = v;
                        }
                    }
                    self->m_Read.store((read + want) & kRingMask, std::memory_order_release);
                    if (take == 0) *isSilence = YES;
                    return noErr;
                }];

            [engine attachNode:source];
            [engine connect:source to:engine.mainMixerNode format:format];
            [engine prepare];
            if (![engine startAndReturnError:&error])
            {
                OSMIUM_LOGE("OsmiumAudio", "AVAudioEngine start failed: %s", error.localizedDescription.UTF8String);
                m_PlaybackFailed = true;
                return false;
            }
            m_EngineHandle = (__bridge_retained void*)engine;
            m_SourceHandle = (__bridge_retained void*)source;
            OSMIUM_LOGI("OsmiumAudio", "playback started (session %.0f Hz -> mixer 48 kHz)",
                        [session sampleRate]);
            return true;
        }
        @catch (NSException* ex)
        {
            OSMIUM_LOGE("OsmiumAudio", "AVAudioEngine threw %s: %s (audio disabled)",
                        ex.name.UTF8String, ex.reason.UTF8String);
            m_PlaybackFailed = true;
            return false;
        }
    }

    void IOSAudioEngine::StopPlayback()
    {
        if (m_EngineHandle)
        {
            AVAudioEngine* engine = (__bridge_transfer AVAudioEngine*)m_EngineHandle;
            [engine stop];
            m_EngineHandle = nullptr;
            (void)engine;
        }
        if (m_SourceHandle)
        {
            AVAudioSourceNode* node = (__bridge_transfer AVAudioSourceNode*)m_SourceHandle;
            (void)node;
            m_SourceHandle = nullptr;
        }
    }

    bool IOSAudioEngine::StartMicTap(OpusEncoder* encoder)
    {
        if (!m_EngineHandle || !encoder) return false;
        AVAudioEngine* engine = (__bridge AVAudioEngine*)m_EngineHandle;
        AVAudioInputNode* input = engine.inputNode;
        AVAudioFormat* inFormat = [input outputFormatForBus:0];
        if (!inFormat || inFormat.sampleRate <= 0) return false;

        const uint32_t tapFrames = 960; // 20 ms at 48 kHz
        __block AVAudioConverter* converter = nil;
        AVAudioFormat* target = [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatFloat32
                                                                sampleRate:kTargetRate
                                                                  channels:1
                                                               interleaved:YES];
        if (inFormat.sampleRate != kTargetRate || inFormat.channelCount != 1)
        {
            converter = [[AVAudioConverter alloc] initFromFormat:inFormat toFormat:target];
        }
        IOSAudioEngine* self = this;
        @try
        {
        [input installTapOnBus:0 bufferSize:tapFrames format:inFormat
                         block:^(AVAudioPCMBuffer* _Nonnull buffer, AVAudioTime* _Nonnull /*when*/) {
            if (!self->m_MicEnabled.load(std::memory_order_acquire) || !self->m_MicCb) return;
            AVAudioPCMBuffer* pcm = buffer;
            if (converter)
            {
                const AVAudioFrameCount capacity = (AVAudioFrameCount)(buffer.frameLength * kTargetRate / std::max<AVAudioFramePosition>(1, (AVAudioFramePosition)inFormat.sampleRate) + 64);
                AVAudioPCMBuffer* converted = [[AVAudioPCMBuffer alloc] initWithPCMFormat:target frameCapacity:capacity];
                NSError* convErr = nil;
                __block BOOL supplied = NO;
                AVAudioConverterInputBlock inputBlock = ^AVAudioBuffer* _Nullable(AVAudioPacketCount /*count*/, AVAudioConverterInputStatus* status) {
                    if (supplied) { *status = AVAudioConverterInputStatus_NoDataNow; return nil; }
                    supplied = YES;
                    *status = AVAudioConverterInputStatus_HaveData;
                    return buffer;
                };
                if ([converter convertToBuffer:converted error:&convErr withInputFromBlock:inputBlock])
                {
                    pcm = converted;
                }
            }
            const AVAudioFrameCount frames = pcm.frameLength;
            if (frames == 0) return;
            const float* src = pcm.floatChannelData ? pcm.floatChannelData[0] : nullptr;
            if (!src) return;

            std::vector<int16_t> pcm16(frames);
            for (AVAudioFrameCount i = 0; i < frames; ++i)
            {
                float v = src[i];
                if (v > 1.0f) v = 1.0f;
                if (v < -1.0f) v = -1.0f;
                pcm16[i] = static_cast<int16_t>(v * 32767.0f);
            }
            uint8_t out[1024];
            const int encoded = opus_encode(encoder, pcm16.data(), static_cast<int>(frames), out, sizeof(out));
            if (encoded > 0 && self->m_MicCb)
            {
                self->m_MicCb(out, static_cast<uint16_t>(encoded), kTargetRate, 1, static_cast<uint16_t>(frames));
            }
        }];
        }
        @catch (NSException* ex)
        {
            OSMIUM_LOGW("OsmiumAudio", "mic tap install failed: %s", ex.reason.UTF8String);
            return false;
        }
        m_TapInstalled = (__bridge_retained void*)input;
        return true;
    }

    bool IOSAudioEngine::StartMicCapture(MicFrameCallback callback)
    {
        if (m_MicEnabled.load(std::memory_order_acquire)) return true;
        m_MicCb = std::move(callback);
        if (!m_Encoder)
        {
            int err = 0;
            m_Encoder = opus_encoder_create(kTargetRate, 1, OPUS_APPLICATION_VOIP, &err);
            if (!m_Encoder || err != OPUS_OK) { m_Encoder = nullptr; return false; }
            opus_encoder_ctl(m_Encoder, OPUS_SET_BITRATE(32000));
            opus_encoder_ctl(m_Encoder, OPUS_SET_INBAND_FEC(1));
        }
        if (!StartPlayback()) return false;
        if (!m_TapInstalled) StartMicTap(m_Encoder);
        m_MicEnabled.store(true, std::memory_order_release);
        return true;
    }

    void IOSAudioEngine::StopMicCapture()
    {
        m_MicEnabled.store(false, std::memory_order_release);
        m_MicCb = nullptr;
        if (m_TapInstalled)
        {
            AVAudioNode* node = (__bridge_transfer AVAudioNode*)m_TapInstalled;
            [node removeTapOnBus:0];
            m_TapInstalled = nullptr;
            (void)node;
        }
    }

    void IOSAudioEngine::StopAll()
    {
        {
            std::lock_guard<std::mutex> lock(m_Mutex);
            m_Stop = true;
            m_Jitter.clear();
        }
        m_Cv.notify_all();
        if (m_Thread.joinable()) m_Thread.join();
        StopMicCapture();
    }
}
