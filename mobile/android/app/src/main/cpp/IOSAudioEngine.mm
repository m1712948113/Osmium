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
        constexpr uint32_t kMaxScheduledBuffers = 12; // ~240 ms of queued audio
    }

    IOSAudioEngine::~IOSAudioEngine()
    {
        StopAll();
        if (m_Decoder) { opus_decoder_destroy(m_Decoder); m_Decoder = nullptr; }
        if (m_Encoder) { opus_encoder_destroy(m_Encoder); m_Encoder = nullptr; }
    }

    IOSAudioDiag IOSAudioEngine::GetDiag() const
    {
        IOSAudioDiag d;
        d.packets = m_DiagPackets.load(std::memory_order_relaxed);
        d.decoded = m_DiagDecoded.load(std::memory_order_relaxed);
        d.scheduled = m_DiagScheduled.load(std::memory_order_relaxed);
        d.decodeErrors = m_DiagDecodeErrors.load(std::memory_order_relaxed);
        d.playState = m_DiagPlayState.load(std::memory_order_relaxed);
        d.lastError = m_DiagLastError.load(std::memory_order_relaxed);
        return d;
    }

    void IOSAudioEngine::SetMuted(bool muted)
    {
        m_Muted.store(muted, std::memory_order_relaxed);
    }

    void IOSAudioEngine::RecordClockOffset(int64_t, uint32_t) {}
    void IOSAudioEngine::NotifyVideoFrameRendered(uint64_t, uint64_t) {}

    void IOSAudioEngine::GetAudioTelemetry(uint16_t& outLossPermille, uint16_t& outJitterMs, uint16_t& outBufferMs) const
    {
        outLossPermille = m_TelemetryLoss.load(std::memory_order_relaxed);
        outJitterMs = m_TelemetryJitterMs.load(std::memory_order_relaxed);
        outBufferMs = m_TelemetryBufferMs.load(std::memory_order_relaxed);
    }

    bool IOSAudioEngine::StartPlaybackLocked()
    {
        if (m_EngineHandle) return true;
        if (m_PlaybackFailed) return false;

        @try
        {
            NSError* error = nil;
            AVAudioSession* session = [AVAudioSession sharedInstance];
            [session setCategory:AVAudioSessionCategoryPlayAndRecord
                     withOptions:AVAudioSessionCategoryOptionDefaultToSpeaker |
                                 AVAudioSessionCategoryOptionAllowBluetoothA2DP
                           error:&error];
            [session setMode:AVAudioSessionModeDefault error:&error];
            [session setPreferredSampleRate:kTargetRate error:&error];
            [session setPreferredIOBufferDuration:0.01 error:&error];
            if (![session setActive:YES error:&error])
            {
                OSMIUM_LOGW("OsmiumAudio", "session activate failed: %s", error.localizedDescription.UTF8String);
            }

            AVAudioFormat* format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:kTargetRate
                                                                                   channels:kTargetChannels];
            if (!format)
            {
                m_PlaybackFailed = true;
                m_DiagPlayState.store(2, std::memory_order_relaxed);
                return false;
            }

            AVAudioEngine* engine = [[AVAudioEngine alloc] init];
            AVAudioPlayerNode* player = [[AVAudioPlayerNode alloc] init];
            [engine attachNode:player];
            [engine connect:player to:engine.mainMixerNode format:format];
            engine.mainMixerNode.outputVolume = 1.0f;
            [engine prepare];

            if (![engine startAndReturnError:&error])
            {
                OSMIUM_LOGE("OsmiumAudio", "engine start failed: %s", error.localizedDescription.UTF8String);
                m_PlaybackFailed = true;
                m_DiagPlayState.store(2, std::memory_order_relaxed);
                m_DiagLastError.store(static_cast<int32_t>(error.code), std::memory_order_relaxed);
                return false;
            }
            [player play];

            m_EngineHandle = (__bridge_retained void*)engine;
            m_PlayerHandle = (__bridge_retained void*)player;
            m_FormatHandle = (__bridge_retained void*)format;
            m_ScheduledBuffers.store(0);
            m_DiagPlayState.store(1, std::memory_order_relaxed);
            OSMIUM_LOGI("OsmiumAudio", "player started (session %.0f Hz)", [session sampleRate]);
            return true;
        }
        @catch (NSException* ex)
        {
            OSMIUM_LOGE("OsmiumAudio", "player setup threw %s: %s", ex.name.UTF8String, ex.reason.UTF8String);
            m_PlaybackFailed = true;
            m_DiagPlayState.store(2, std::memory_order_relaxed);
            return false;
        }
    }

    void IOSAudioEngine::FlushScheduledLocked()
    {
        if (!m_PlayerHandle) return;
        AVAudioPlayerNode* player = (__bridge AVAudioPlayerNode*)m_PlayerHandle;
        [player stop];
        m_ScheduledBuffers.store(0);
    }

    void IOSAudioEngine::StopPlaybackLocked()
    {
        if (m_PlayerHandle)
        {
            AVAudioPlayerNode* player = (__bridge_transfer AVAudioPlayerNode*)m_PlayerHandle;
            [player stop];
            m_PlayerHandle = nullptr;
        }
        if (m_EngineHandle)
        {
            AVAudioEngine* engine = (__bridge_transfer AVAudioEngine*)m_EngineHandle;
            [engine stop];
            m_EngineHandle = nullptr;
        }
        if (m_FormatHandle)
        {
            AVAudioFormat* fmt = (__bridge_transfer AVAudioFormat*)m_FormatHandle;
            (void)fmt;
            m_FormatHandle = nullptr;
        }
        m_ScheduledBuffers.store(0);
        m_DiagPlayState.store(0, std::memory_order_relaxed);
    }

    void IOSAudioEngine::SchedulePcm(const float* interleaved, uint32_t frames, uint8_t channels)
    {
        if (!m_PlayerHandle || !m_FormatHandle || frames == 0) return;
        if (m_ScheduledBuffers.load(std::memory_order_relaxed) >= kMaxScheduledBuffers) return; // host is ahead of the DAC, drop

        AVAudioPlayerNode* player = (__bridge AVAudioPlayerNode*)m_PlayerHandle;
        AVAudioFormat* format = (__bridge AVAudioFormat*)m_FormatHandle;
        AVAudioPCMBuffer* buffer = [[AVAudioPCMBuffer alloc] initWithPCMFormat:format frameCapacity:frames];
        if (!buffer) return;
        buffer.frameLength = frames;
        float* left = buffer.floatChannelData ? buffer.floatChannelData[0] : nullptr;
        float* right = (format.channelCount > 1 && buffer.floatChannelData) ? buffer.floatChannelData[1] : nullptr;
        if (!left) return;
        const bool muted = m_Muted.load(std::memory_order_relaxed);
        for (uint32_t i = 0; i < frames; ++i)
        {
            const float l = muted ? 0.0f : interleaved[i * channels];
            const float r = muted ? 0.0f : (channels > 1 ? interleaved[i * channels + 1] : l);
            left[i] = l;
            if (right) right[i] = r;
        }
        m_ScheduledBuffers.fetch_add(1, std::memory_order_relaxed);
        m_DiagScheduled.fetch_add(1, std::memory_order_relaxed);
        [player scheduleBuffer:buffer
                    completionHandler:^{
                        uint32_t current = m_ScheduledBuffers.load(std::memory_order_relaxed);
                        while (current > 0 && !m_ScheduledBuffers.compare_exchange_weak(current, current - 1)) {}
                    }];
        if (![player isPlaying]) [player play];
    }

    void IOSAudioEngine::PushOpusFrame(const uint8_t* data, uint16_t bytes, uint16_t sampleRate, uint8_t channels,
                                       uint16_t sampleCount, uint32_t sequence, uint64_t captureTimeUs,
                                       uint8_t /*flags*/, const uint8_t* /*redundantData*/, uint16_t /*redundantBytes*/)
    {
        if (!data || bytes == 0) return;
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (m_PlaybackFailed) return;
        EnsureDecodeThreadLocked(); // start playback + decode thread on first packet
        m_DiagPackets.fetch_add(1, std::memory_order_relaxed);

        const uint64_t nowUs = MobileTransport::NowMicros();
        if (m_LastArrivalUs != 0)
        {
            const double delta = static_cast<double>(nowUs - m_LastArrivalUs);
            const double expected = 1000000.0 * static_cast<double>(sampleCount ? sampleCount : 960) /
                                    static_cast<double>(sampleRate ? sampleRate : 48000);
            const double excursion = delta > expected ? delta - expected : expected - delta;
            m_JitterUs = m_JitterUs * 0.95 + excursion * 0.05;
            m_TelemetryJitterMs.store(static_cast<uint16_t>(std::min<double>(m_JitterUs / 1000.0, 250.0)),
                                      std::memory_order_relaxed);
        }
        m_LastArrivalUs = nowUs;

        if (m_HasExpected)
        {
            const int32_t gap = static_cast<int32_t>(sequence - m_ExpectedSeq);
            if (gap > 0 && gap < 64) m_StatsLost += static_cast<uint32_t>(gap);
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
        m_TelemetryLoss.store(static_cast<uint16_t>(
            std::min<uint32_t>((m_StatsLost * 1000u) / std::max<uint32_t>(m_StatsExpected, 1), 1000u)),
            std::memory_order_relaxed);
        m_Cv.notify_one();
    }

    void IOSAudioEngine::EnsureDecodeThreadLocked()
    {
        if (m_Thread.joinable()) return;
        m_Stop = false;
        if (!StartPlaybackLocked()) return; // stay silent, video keeps running
        m_Thread = std::thread([this]() { DecodeLoop(); });
    }

    bool IOSAudioEngine::DecodeOne(const Slot& slot, std::vector<float>& out, uint8_t& outChannels)
    {
        const int channels = slot.channels == 1 ? 1 : 2;
        outChannels = static_cast<uint8_t>(channels);
        if (!m_Decoder || m_DecoderRate != kTargetRate || m_DecoderChannels != channels)
        {
            if (m_Decoder) opus_decoder_destroy(m_Decoder);
            int err = 0;
            m_Decoder = opus_decoder_create(kTargetRate, channels, &err);
            if (!m_Decoder || err != OPUS_OK) { m_Decoder = nullptr; return false; }
            m_DecoderRate = kTargetRate;
            m_DecoderChannels = static_cast<uint8_t>(channels);
        }
        constexpr int kMaxFrames = 5760;
        const size_t need = static_cast<size_t>(kMaxFrames) * static_cast<size_t>(channels);
        if (out.size() < need) out.resize(need);
        const int decoded = opus_decode_float(m_Decoder, slot.data.data(), static_cast<opus_int32>(slot.data.size()),
                                              out.data(), kMaxFrames, 0);
        if (decoded <= 0) return false;
        out.resize(static_cast<size_t>(decoded) * static_cast<size_t>(channels));
        return true;
    }

    void IOSAudioEngine::DecodeLoop()
    {
        std::vector<float> pcm;
        uint8_t pcmChannels = 2;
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
                if (it == m_Jitter.end())
                {
                    if (!m_Jitter.empty() && static_cast<int32_t>(m_Jitter.begin()->first - m_ExpectedSeq) > 3)
                    {
                        m_ExpectedSeq++;
                    }
                    continue;
                }
                slot = it->second;
                m_Jitter.erase(it);
                hasSlot = true;
                m_ExpectedSeq++;
            }
            if (!hasSlot) continue;
            if (DecodeOne(slot, pcm, pcmChannels))
            {
                m_DiagDecoded.fetch_add(1, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lock(m_Mutex);
                if (m_Stop) break;
                SchedulePcm(pcm.data(), static_cast<uint32_t>(pcm.size() / (pcmChannels == 1 ? 1 : 2)), pcmChannels);
            }
            else
            {
                m_DiagDecodeErrors.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    bool IOSAudioEngine::StartMicCapture(MicFrameCallback callback)
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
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
        if (!m_EngineHandle && !StartPlaybackLocked()) return false;
        if (!m_TapInstalled && m_EngineHandle)
        {
            AVAudioEngine* engine = (__bridge AVAudioEngine*)m_EngineHandle;
            AVAudioInputNode* input = engine.inputNode;
            AVAudioFormat* inFormat = [input outputFormatForBus:0];
            if (inFormat && inFormat.sampleRate > 0)
            {
                AVAudioFormat* target = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:kTargetRate channels:1];
                AVAudioConverter* converter = (inFormat.sampleRate != kTargetRate || inFormat.channelCount != 1)
                    ? [[AVAudioConverter alloc] initFromFormat:inFormat toFormat:target] : nil;
                IOSAudioEngine* self = this;
                @try
                {
                    [input installTapOnBus:0 bufferSize:960 format:inFormat block:^(AVAudioPCMBuffer* buffer, AVAudioTime* when) {
                        (void)when;
                        if (!self->m_MicEnabled.load(std::memory_order_acquire) || !self->m_MicCb) return;
                        AVAudioPCMBuffer* pcm = buffer;
                        if (converter)
                        {
                            AVAudioPCMBuffer* converted =
                                [[AVAudioPCMBuffer alloc] initWithPCMFormat:target frameCapacity:buffer.frameLength + 64];
                            NSError* convErr = nil;
                            __block BOOL supplied = NO;
                            AVAudioConverterInputBlock inputBlock = ^AVAudioBuffer* (AVAudioPacketCount count, AVAudioConverterInputStatus* status) {
                                (void)count;
                                if (supplied) { *status = AVAudioConverterInputStatus_NoDataNow; return nil; }
                                supplied = YES;
                                *status = AVAudioConverterInputStatus_HaveData;
                                return buffer;
                            };
                            if ([converter convertToBuffer:converted error:&convErr withInputFromBlock:inputBlock]) pcm = converted;
                        }
                        const AVAudioFrameCount frames = pcm.frameLength;
                        const float* src = pcm.floatChannelData ? pcm.floatChannelData[0] : nullptr;
                        if (frames == 0 || !src) return;
                        std::vector<int16_t> pcm16(frames);
                        for (AVAudioFrameCount i = 0; i < frames; ++i)
                        {
                            float v2 = src[i];
                            if (v2 > 1.0f) v2 = 1.0f;
                            if (v2 < -1.0f) v2 = -1.0f;
                            pcm16[i] = static_cast<int16_t>(v2 * 32767.0f);
                        }
                        uint8_t out[1024];
                        const int encoded = opus_encode(self->m_Encoder, pcm16.data(), static_cast<int>(frames), out, sizeof(out));
                        if (encoded > 0 && self->m_MicCb)
                        {
                            self->m_MicCb(out, static_cast<uint16_t>(encoded), kTargetRate, 1, static_cast<uint16_t>(frames));
                        }
                    }];
                    m_TapInstalled = (__bridge_retained void*)input;
                }
                @catch (NSException* ex)
                {
                    OSMIUM_LOGW("OsmiumAudio", "mic tap failed: %s", ex.reason.UTF8String);
                }
            }
        }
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
            @try { [node removeTapOnBus:0]; } @catch (NSException* ex) { (void)ex; }
            m_TapInstalled = nullptr;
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
        std::lock_guard<std::mutex> lock(m_Mutex);
        FlushScheduledLocked();
        StopPlaybackLocked();
        if (m_Decoder) { opus_decoder_destroy(m_Decoder); m_Decoder = nullptr; }
        if (m_Encoder) { opus_encoder_destroy(m_Encoder); m_Encoder = nullptr; }
        m_HasExpected = false;
        m_ExpectedSeq = 0;
        m_LastArrivalUs = 0;
        @try
        {
            [[AVAudioSession sharedInstance] setActive:NO withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation error:nil];
        }
        @catch (NSException* ex) { (void)ex; }
    }
}
