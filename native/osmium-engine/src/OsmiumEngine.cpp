#include "OsmiumNative.h"
#include "OsmiumCommon.h"
#include "OsmiumProtocol.h"
#include "VideoDecodeGate.h"
#include "OsmiumFec.h"
#include "OsmiumTransport.h"
#include "DriverSetupHelper.h"
#include "GpuAdapterHelper.h"
#include "UsbIpVirtualDevices.h"
#include "HostSystemAgent.h"
#include "HostCapture.h"
#include "HostPrivacyScreen.h"
#include "HostVideoEncoder.h"
#include "HostAudioCapture.h"
#include "HostInputInjector.h"
#include "HostTextFocus.h"
#include "ClientVideoDecoder.h"
#include "ClientAudioPlayer.h"
#include "ClientMicCapture.h"
#include "ClientInputCapture.h"

#include <SDL3/SDL.h>

extern "C" {
#include <libavutil/log.h>
#include <libavcodec/avcodec.h>
}

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <intrin.h>
#include <map>
#include <memory>
#include <mutex>
#include <objbase.h>
#include <sstream>
#include <thread>
#include <timeapi.h>
#include <vector>

#pragma comment(lib, "winmm.lib")

using namespace osmium;

namespace
{
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

    class ScopedHighResTimer
    {
    public:
        ScopedHighResTimer()
        {
            m_PeriodActive = (timeBeginPeriod(1) == TIMERR_NOERROR);
            m_Timer = CreateWaitableTimerExW(
                nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (!m_Timer)
            {
                m_Timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
            }
        }

        ~ScopedHighResTimer()
        {
            if (m_Timer)
            {
                CloseHandle(m_Timer);
                m_Timer = nullptr;
            }
            if (m_PeriodActive)
            {
                timeEndPeriod(1);
                m_PeriodActive = false;
            }
        }

        ScopedHighResTimer(const ScopedHighResTimer&) = delete;
        ScopedHighResTimer& operator=(const ScopedHighResTimer&) = delete;

        void WaitUntilUs(uint64_t targetUs) const
        {
            uint64_t nowUs = NowMicros();
            if (nowUs >= targetUs) return;

            uint64_t remUs = targetUs - nowUs;
            if (remUs > 1000ULL)
            {
                uint64_t sleepUs = remUs - 800ULL;
                if (m_Timer)
                {
                    LARGE_INTEGER due{};
                    due.QuadPart = -static_cast<LONGLONG>(sleepUs * 10ULL);
                    if (SetWaitableTimer(m_Timer, &due, 0, nullptr, nullptr, FALSE))
                    {
                        WaitForSingleObject(m_Timer, static_cast<DWORD>(sleepUs / 1000ULL + 5ULL));
                    }
                }
                else
                {
                    DWORD ms = static_cast<DWORD>(sleepUs / 1000ULL);
                    if (ms > 0) Sleep(ms);
                }
            }

            while (NowMicros() < targetUs)
            {
                _mm_pause();
            }
        }

    private:
        HANDLE m_Timer = nullptr;
        bool m_PeriodActive = false;
    };

    bool g_Initialized = false;
    std::atomic<bool> g_ClientStopRequested{false};
    std::atomic<bool> g_ClientOverlayToggleRequested{false};

    void FfmpegLogBridge(void*, int level, const char* fmt, va_list vl)
    {
        if (level > AV_LOG_WARNING) return;
        char buf[1024];
        vsnprintf(buf, sizeof(buf), fmt, vl);
        size_t len = strlen(buf);
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
        {
            buf[--len] = '\0';
        }
        if (len > 0)
        {
            OSM_LOG_WARN("[FFmpeg] %s", buf);
        }
    }

    std::string EscapeJson(const char* raw)
    {
        if (!raw) return {};
        std::string out;
        out.reserve(strlen(raw) + 8);
        for (const unsigned char* p = reinterpret_cast<const unsigned char*>(raw); *p; ++p)
        {
            char c = static_cast<char>(*p);
            if (c == '\\') out += "\\\\";
            else if (c == '"') out += "\\\"";
            else if (c == '\n') out += "\\n";
            else if (c == '\r') out += "\\r";
            else if (c == '\t') out += "\\t";
            else if (*p >= 0x20) out.push_back(c);
        }
        return out;
    }

    class ActionSeqDeduplicator
    {
    public:
        bool Accept(uint16_t seq)
        {
            if (seq == 0) return true;
            if (!m_HasSeq)
            {
                m_HasSeq = true;
                m_MaxSeq = seq;
                m_Window[0] = 1ULL;
                m_Window[1] = 0ULL;
                m_Window[2] = 0ULL;
                m_Window[3] = 0ULL;
                return true;
            }

            const int16_t diff = static_cast<int16_t>(seq - m_MaxSeq);
            if (diff == 0) return false;
            if (diff > 0)
            {
                const uint32_t shift = static_cast<uint32_t>(diff);
                if (shift >= 256U)
                {
                    m_Window[0] = 1ULL;
                    m_Window[1] = 0ULL;
                    m_Window[2] = 0ULL;
                    m_Window[3] = 0ULL;
                }
                else
                {
                    const uint32_t wordShift = shift / 64U;
                    const uint32_t bitShift = shift % 64U;
                    uint64_t next[4]{};
                    for (uint32_t i = 0; i < 4U; ++i)
                    {
                        if (i + wordShift < 4U)
                        {
                            next[i + wordShift] |= (m_Window[i] << bitShift);
                        }
                        if (bitShift > 0U && i + wordShift + 1U < 4U)
                        {
                            next[i + wordShift + 1U] |= (m_Window[i] >> (64U - bitShift));
                        }
                    }
                    memcpy(m_Window, next, sizeof(m_Window));
                    m_Window[0] |= 1ULL;
                }
                m_MaxSeq = seq;
                return true;
            }

            const uint32_t age = static_cast<uint32_t>(-static_cast<int32_t>(diff));
            if (age >= 256U) return false;
            const uint32_t wordIdx = age / 64U;
            const uint64_t mask = 1ULL << (age % 64U);
            if ((m_Window[wordIdx] & mask) != 0ULL) return false;
            m_Window[wordIdx] |= mask;
            return true;
        }

        // True while no action newer than seq has been accepted.
        bool IsNotNewerThan(uint16_t seq) const
        {
            return !m_HasSeq || static_cast<int16_t>(seq - m_MaxSeq) >= 0;
        }

    private:
        bool m_HasSeq = false;
        uint16_t m_MaxSeq = 0;
        uint64_t m_Window[4]{};
    };

    struct HostVideoSettings
    {
        int32_t width = 0;
        int32_t height = 0;
        int32_t fps = 60;
        int32_t bitrateKbps = 20000;
        bool hdr = false;
        bool yuv444 = false;

        bool operator==(const HostVideoSettings&) const = default;
    };

    HostVideoSettings ApplyHostVideoLimits(const OsmiumHostConfig& config, HostVideoSettings settings,
                                           int32_t route)
    {
        const auto limitDimension = [](int32_t value, int32_t limit)
        {
            if (limit <= 0) return std::max(0, value);
            return value > 0 ? std::min(value, limit) : limit;
        };
        constexpr int32_t supportedMaxFps = 240;
        const int32_t supportedMaxBitrateKbps =
            route == static_cast<int32_t>(TransportRoute::CloudRelay) ? 16000 : 500000;
        const int32_t maxFps = std::clamp(config.maxFps > 0 ? config.maxFps : supportedMaxFps, 10, supportedMaxFps);
        const int32_t maxBitrateKbps = std::clamp(
            config.maxBitrateKbps > 0 ? config.maxBitrateKbps : supportedMaxBitrateKbps, 500, supportedMaxBitrateKbps);

        settings.width = limitDimension(settings.width, config.maxWidth);
        settings.height = limitDimension(settings.height, config.maxHeight);
        settings.fps = std::clamp(settings.fps > 0 ? settings.fps : HostVideoSettings{}.fps, 10, maxFps);
        settings.bitrateKbps = std::clamp(
            settings.bitrateKbps > 0 ? settings.bitrateKbps : HostVideoSettings{}.bitrateKbps,
            500, maxBitrateKbps);
        return settings;
    }

    struct HostSessionContext
    {
        OsmiumTransport* transport = nullptr;
        std::atomic<OsmiumTransport*> audioTransport{nullptr};
        std::mutex audioAttachMutex;
        OsmiumHostConfig config{};
        std::string preferredEncoderGpuId;
        OsmiumClientConfig clientProfile{};
        OsmiumHostCallbacks callbacks{};

        HostCapture capture;
        HostPrivacyScreen privacyScreen;
        HostVideoEncoder encoder;
        HostAudioCapture audio;
        HostInputInjector injector;
        HostTextFocus textFocus;
        UsbIpVirtualDevices virtualUsb;
        HostSystemAgent systemAgent;
        ActionSeqDeduplicator actionDedup;

        std::atomic<uint8_t> audioQualityPreset{0};
        std::atomic<uint16_t> audioRequestedBitrateKbps{0};

        std::mutex cfgMutex;
        int32_t activeDisplayIndex = 0;
        HostVideoSettings videoSettings;
        bool lastHostHdr = false;
        int32_t mouseMode = 0;
        bool hideHostCursorInHostMode = true;
        bool smartEngaged = false;
        bool virtualMouseRequested = false;
        bool virtualSpeakerRequested = false;
        bool virtualMicRequested = false;
        std::string lastActionMsg;
        std::wstring privacyWallpaperPath;

        std::atomic<bool> allowPrivacyScreen{false};
        std::atomic<bool> captureUsesDuplication{false};
        std::atomic<bool> reconfigNeeded{false};
        std::atomic<bool> statusDirty{true};
        std::atomic<bool> displayCacheDirty{true};
        std::atomic<bool> driverCacheDirty{true};
        std::atomic<bool> idrRecoveryPending{true};
        std::atomic<uint64_t> lastKeyFrameEmitMs{0};
        std::atomic<uint64_t> lastIdrReqAcceptedMs{0};
        std::atomic<uint32_t> idrReqBurstCount{0};
        std::atomic<uint64_t> idrReqBurstWindowStartMs{0};
        std::atomic<bool> emergencyIdrShrinkPending{false};
        std::atomic<bool> clientSupportsFec{false};
        std::atomic<uint32_t> clientFeedbackRttMs{0};
        std::atomic<uint32_t> clientFeedbackLossPermille{0};
        std::atomic<uint64_t> clientFeedbackSeq{0};
        std::atomic<int32_t> congestionLevel{0}; // 0=clean, 1=mild, 2=severe
        std::atomic<bool> stopFlag{false};

        struct CachedKeyFrame
        {
            uint32_t frameId = 0;
            proto::VideoCodecId codecId = proto::VideoCodecId::H264;
            uint16_t width = 0;
            uint16_t height = 0;
            uint8_t colorFlags = 0;
            uint64_t captureTimeUs = 0;
            size_t maxChunkPayload = proto::kMaxWanVideoChunkPayload;
            uint16_t totalChunks = 0;
            uint32_t totalRetransmittedChunks = 0;
            std::vector<uint8_t> data;
        };

        struct PendingKeyNackRequest
        {
            uint32_t frameId = 0;
            std::vector<uint16_t> chunkIndices;
        };

        std::mutex keyNackMutex;
        CachedKeyFrame lastKeyCache;
        std::deque<PendingKeyNackRequest> pendingKeyNacks;

        std::atomic<uint32_t> frameIdCounter{1};
        std::atomic<uint32_t> audioSeqCounter{1};
        std::atomic<uint64_t> bytesSentWindow{0};
        std::atomic<uint32_t> framesEncodedWindow{0};
        std::atomic<uint32_t> totalEncodedFrames{0};
        std::atomic<uint32_t> droppedFrames{0};

        std::atomic<int32_t> cachedNativeW{1920};
        std::atomic<int32_t> cachedNativeH{1080};
        std::atomic<int32_t> cachedStreamW{1920};
        std::atomic<int32_t> cachedStreamH{1080};
        std::atomic<bool> cachedHostHdr{false};
        std::atomic<bool> cachedPqHdr{false};
        std::atomic<bool> cachedYuv444{false};

        std::vector<OsmiumDisplayInfo> cachedDisplays;
        bool cachedHasUsb = false;
        uint64_t lastDisplayEnumMs = 0;
        uint64_t lastDriverProbeMs = 0;

        std::mutex statusMutex;
        std::condition_variable statusCv;

        std::mutex sysActionMutex;
        std::condition_variable sysActionCv;
        std::deque<int32_t> sysActionQueue;

        std::thread videoThread;
        std::thread recvThread;
        std::thread audioRecvThread;
        std::thread sysActionThread;
        std::thread statusThread;
    };

    void NotifyHostStatusDirty(HostSessionContext* ctx, bool refreshDisplays = false, bool refreshDriver = false)
    {
        if (!ctx) return;
        if (refreshDisplays) ctx->displayCacheDirty.store(true, std::memory_order_release);
        if (refreshDriver) ctx->driverCacheDirty.store(true, std::memory_order_release);
        ctx->statusDirty.store(true, std::memory_order_release);
        ctx->statusCv.notify_one();
    }

    void PushHostStatusJson(HostSessionContext* ctx)
    {
        if (!ctx || !ctx->transport || ctx->stopFlag.load()) return;

        const uint64_t nowMs = NowMillis();
        if (ctx->displayCacheDirty.exchange(false, std::memory_order_acq_rel) ||
            ctx->lastDisplayEnumMs == 0 || (nowMs - ctx->lastDisplayEnumMs) >= 10000ULL)
        {
            ctx->cachedDisplays = HostCapture::EnumerateDisplays();
            ctx->lastDisplayEnumMs = nowMs;
        }
        if (ctx->driverCacheDirty.exchange(false, std::memory_order_acq_rel) ||
            ctx->lastDriverProbeMs == 0 || (nowMs - ctx->lastDriverProbeMs) >= 30000ULL)
        {
            ctx->cachedHasUsb = UsbIpVirtualDevices::IsDriverAvailable();
            ctx->lastDriverProbeMs = nowMs;
        }

        const auto& displays = ctx->cachedDisplays;
        int32_t activeIdx = 0;
        int32_t nativeW = ctx->cachedNativeW.load(std::memory_order_relaxed);
        int32_t nativeH = ctx->cachedNativeH.load(std::memory_order_relaxed);
        int32_t streamW = ctx->cachedStreamW.load(std::memory_order_relaxed);
        int32_t streamH = ctx->cachedStreamH.load(std::memory_order_relaxed);
        HostVideoSettings video;
        bool hostHdrEnabled = ctx->cachedHostHdr.load(std::memory_order_relaxed);
        bool hdr = ctx->cachedPqHdr.load(std::memory_order_relaxed);
        bool yuv444 = ctx->cachedYuv444.load(std::memory_order_relaxed);
        int32_t mMode = 0;
        bool smartEng = false;
        bool vMouse = ctx->virtualUsb.IsVirtualMouseActive();
        bool vSpk = ctx->virtualUsb.IsVirtualSpeakerActive();
        bool vMic = ctx->virtualUsb.IsVirtualMicActive();
        bool locked = HostSystemAgent::IsSessionLocked();
        bool hasUsb = ctx->cachedHasUsb;
        std::string lastAct;

        {
            std::lock_guard<std::mutex> lock(ctx->cfgMutex);
            activeIdx = ctx->activeDisplayIndex;
            video = ctx->videoSettings;
            mMode = ctx->mouseMode;
            smartEng = ctx->smartEngaged;
            lastAct = ctx->lastActionMsg;
        }

        for (const auto& d : displays)
        {
            if (d.index == activeIdx)
            {
                nativeW = d.width;
                nativeH = d.height;
                break;
            }
        }

        std::ostringstream oss;
        oss << "{\"activeDisplayIndex\":" << activeIdx
            << ",\"nativeWidth\":" << nativeW
            << ",\"nativeHeight\":" << nativeH
            << ",\"streamWidth\":" << streamW
            << ",\"streamHeight\":" << streamH
            << ",\"fps\":" << video.fps
            << ",\"bitrateKbps\":" << video.bitrateKbps
            << ",\"hostHdrEnabled\":" << (hostHdrEnabled ? "true" : "false")
            << ",\"hdr\":" << (hdr ? "true" : "false")
            << ",\"yuv444\":" << (yuv444 ? "true" : "false")
            << ",\"mouseMode\":" << mMode
            << ",\"virtualMouseEngaged\":" << ((mMode == 1 || (mMode == 2 && smartEng)) ? "true" : "false")
            << ",\"virtualMouseHardware\":" << (vMouse ? "true" : "false")
            << ",\"smartFullscreenEngaged\":" << (smartEng ? "true" : "false")
            << ",\"virtualSpeakerActive\":" << (vSpk ? "true" : "false")
            << ",\"virtualMicActive\":" << (vMic ? "true" : "false")
            << ",\"screenLocked\":" << (locked ? "true" : "false")
            << ",\"hasUsbIpDriver\":" << (hasUsb ? "true" : "false")
            << ",\"allowRemoteDriverMgmt\":" << (ctx->config.allowRemoteDriverMgmt ? "true" : "false")
            << ",\"allowPrivacyScreen\":" << (ctx->allowPrivacyScreen.load() ? "true" : "false")
            << ",\"privacyScreenActive\":" << (ctx->privacyScreen.IsActive() ? "true" : "false")
            << ",\"touchInput\":" << (HostTouchInjector::IsSupported() ? "true" : "false")
            << ",\"lastAction\":\"" << EscapeJson(lastAct.c_str()) << "\""
            << ",\"displays\":[";

        size_t maxDisp = std::min<size_t>(displays.size(), 8);
        for (size_t i = 0; i < maxDisp; ++i)
        {
            const auto& d = displays[i];
            std::ostringstream item;
            if (i > 0) item << ",";
            item << "{\"index\":" << d.index
                << ",\"width\":" << d.width
                << ",\"height\":" << d.height
                << ",\"refreshRate\":" << d.refreshRate
                << ",\"isPrimary\":" << (d.isPrimary ? "true" : "false")
                << ",\"name\":\"" << EscapeJson(d.name) << "\""
                << ",\"deviceName\":\"" << EscapeJson(d.deviceName) << "\"}";
            std::string itemStr = item.str();
            if (oss.str().size() + itemStr.size() + 4 > proto::kMaxVideoChunkPayload)
            {
                break;
            }
            oss << itemStr;
        }
        oss << "]}";

        std::string json = oss.str();
        std::vector<uint8_t> pkt(sizeof(proto::AppPacketHeader) + json.size());
        memset(pkt.data(), 0, sizeof(proto::AppPacketHeader));
        memcpy(pkt.data() + sizeof(proto::AppPacketHeader), json.data(), json.size());
        ctx->transport->SendEncrypted(proto::AppPacketType::HostStatusJson, pkt.data(), pkt.size());
    }

    void HostStatusLoop(HostSessionContext* ctx)
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        uint64_t lastPushMs = 0;
        bool lastPrivacyActive = false;

        while (!ctx->stopFlag.load(std::memory_order_acquire))
        {
            {
                std::unique_lock<std::mutex> lock(ctx->statusMutex);
                ctx->statusCv.wait_for(lock, std::chrono::milliseconds(500), [ctx]
                {
                    return ctx->stopFlag.load(std::memory_order_acquire) ||
                        ctx->statusDirty.load(std::memory_order_acquire);
                });
            }
            if (ctx->stopFlag.load(std::memory_order_acquire)) break;

            const uint64_t nowMs = NowMillis();
            const bool privacyActive = ctx->privacyScreen.IsActive();
            if (ctx->statusDirty.exchange(false, std::memory_order_acq_rel) ||
                privacyActive != lastPrivacyActive ||
                lastPushMs == 0 ||
                (nowMs - lastPushMs) >= 2000ULL)
            {
                lastPrivacyActive = privacyActive;
                lastPushMs = nowMs;
                PushHostStatusJson(ctx);
            }
        }

        if (SUCCEEDED(hrCom)) CoUninitialize();
    }

    void ApplyHostMouseModeLocked(HostSessionContext* ctx)
    {
        bool engageVirtual = (ctx->mouseMode == 1) || (ctx->mouseMode == 2 && ctx->smartEngaged);
        ctx->virtualMouseRequested = engageVirtual;
        ctx->injector.SetVirtualMousePreferred(engageVirtual);

        bool shouldCaptureCursor = engageVirtual ? true : !ctx->hideHostCursorInHostMode;
        ctx->capture.SetCaptureCursor(shouldCaptureCursor);
    }

    void HostSysActionLoop(HostSessionContext* ctx)
    {
        while (!ctx->stopFlag.load())
        {
            int32_t action = 0;
            {
                std::unique_lock<std::mutex> lock(ctx->sysActionMutex);
                ctx->sysActionCv.wait_for(lock, std::chrono::milliseconds(150), [&]()
                {
                    return ctx->stopFlag.load() || !ctx->sysActionQueue.empty();
                });
                if (ctx->stopFlag.load()) break;
                if (ctx->sysActionQueue.empty()) continue;
                action = ctx->sysActionQueue.front();
                ctx->sysActionQueue.pop_front();
            }

            if (action == static_cast<int32_t>(proto::SystemActionId::EnablePrivacyScreen) ||
                action == static_cast<int32_t>(proto::SystemActionId::DisablePrivacyScreen))
            {
                if (!ctx->allowPrivacyScreen.load()) continue;
                std::string result;
                if (action == static_cast<int32_t>(proto::SystemActionId::DisablePrivacyScreen))
                {
                    ctx->privacyScreen.Hide();
                }
                else if (!ctx->privacyScreen.IsActive())
                {
                    std::wstring path;
                    {
                        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                        path = ctx->privacyWallpaperPath;
                    }
                    if (!ctx->captureUsesDuplication.load() || !ctx->privacyScreen.
                                                                     Show(std::move(path), &ctx->stopFlag))
                    {
                        result = "PRIVACY_SCREEN_UNAVAILABLE";
                    }
                }
                std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                ctx->lastActionMsg = std::move(result);
                ctx->statusDirty.store(true);
            }
            else if (action == static_cast<int32_t>(proto::SystemActionId::SendCtrlAltDel))
            {
                bool ok = ctx->systemAgent.SendCtrlAltDel();
                std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                ctx->lastActionMsg = ok ? "SAS_SENT" : "SAS_NEEDS_ADMIN";
                ctx->statusDirty.store(true);
            }
            else if (action == static_cast<int32_t>(proto::SystemActionId::OpenTaskManager))
            {
                bool ok = ctx->systemAgent.OpenTaskManager();
                std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                ctx->lastActionMsg = ok ? "TASKMGR_OPENED" : "TASKMGR_FAILED";
                ctx->statusDirty.store(true);
            }
            else if (action == static_cast<int32_t>(proto::SystemActionId::InstallVirtualDrivers) ||
                action == static_cast<int32_t>(proto::SystemActionId::UninstallVirtualDrivers))
            {
                const bool isInstall = (action == static_cast<int32_t>(proto::SystemActionId::InstallVirtualDrivers));

                if (ctx->config.allowRemoteDriverMgmt == 0)
                {
                    std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                    ctx->lastActionMsg = "DRIVER_MGMT_DISABLED";
                    ctx->statusDirty.store(true);
                    continue;
                }

                if (ctx->config.requireLocalDriverConfirm != 0 && ctx->callbacks.onConfirmDriverAction)
                {
                    int32_t allowed = ctx->callbacks.onConfirmDriverAction(isInstall ? 1 : 2);
                    if (allowed == 0)
                    {
                        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                        ctx->lastActionMsg = "DRIVER_MGMT_DENIED";
                        ctx->statusDirty.store(true);
                        continue;
                    }
                }

                if (!isInstall)
                {
                    ctx->virtualUsb.StopAll();
                    {
                        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                        ctx->virtualMouseRequested = false;
                        ctx->virtualSpeakerRequested = false;
                        ctx->virtualMicRequested = false;
                    }
                }

                bool ok = false;
                if (DriverSetupHelper::IsProcessElevated())
                {
                    ok = isInstall
                             ? (Osmium_InstallVirtualDrivers() != 0)
                             : (Osmium_UninstallVirtualDrivers() != 0);
                }
                else
                {
                    ok = DriverSetupHelper::RunElevatedSelfDriverOp(isInstall, 60000);
                }

                std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                if (isInstall)
                {
                    ctx->lastActionMsg = ok ? "DRIVER_INSTALLED" : "DRIVER_INSTALL_FAILED";
                }
                else
                {
                    ctx->lastActionMsg = ok ? "DRIVER_UNINSTALLED" : "DRIVER_UNINSTALL_FAILED";
                }
                NotifyHostStatusDirty(ctx, false, true);
            }
        }
        ctx->privacyScreen.Hide();
    }

    struct FecFramePlan
    {
        struct Block
        {
            uint16_t start = 0;
            uint8_t dataCount = 0;
            uint8_t parityCount = 0;
        };

        std::vector<Block> blocks;
        std::vector<uint8_t> parity; // block-ordered parity shards, shardBytes each
        size_t shardBytes = 0;
        size_t parityTotal = 0;
    };

    // Parity share of data shards, sized from the client's measured raw packet loss (before FEC
    // repair). Moonlight/Sunshine default to a fixed 20%; scaling with loss keeps clean links cheap
    // and lossy WAN paths recoverable.
    int ComputeFecPercent(bool isLanRoute, uint32_t lossPermille)
    {
        const int loss = static_cast<int>(std::min<uint32_t>(lossPermille, 1000U));
        return isLanRoute
                   ? std::clamp(10 + (loss * 2) / 10, 10, 40)
                   : std::clamp(20 + (loss * 3) / 10, 20, 60);
    }

    void BuildFecParity(const std::vector<uint8_t>& frame, size_t totalChunks, size_t shardBytes, int percent,
                        int minParity, FecFramePlan& plan, std::vector<uint8_t>& padScratch)
    {
        constexpr size_t kFecMaxBlockData = 120;
        plan.blocks.clear();
        plan.shardBytes = shardBytes;
        plan.parityTotal = 0;
        if (totalChunks == 0 || shardBytes == 0) return;

        const size_t blockCount = (totalChunks + kFecMaxBlockData - 1) / kFecMaxBlockData;
        const size_t base = totalChunks / blockCount;
        const size_t rem = totalChunks % blockCount;
        size_t start = 0;
        for (size_t b = 0; b < blockCount; ++b)
        {
            const int k = static_cast<int>(base + (b < rem ? 1 : 0));
            const int m = std::min(std::max(minParity, (k * percent + 99) / 100), fec::kMaxBlockShards - k);
            plan.blocks.push_back({static_cast<uint16_t>(start), static_cast<uint8_t>(k), static_cast<uint8_t>(m)});
            plan.parityTotal += static_cast<size_t>(m);
            start += static_cast<size_t>(k);
        }
        plan.parity.resize(plan.parityTotal * shardBytes);

        const size_t lastIdx = totalChunks - 1;
        const size_t lastLen = frame.size() - lastIdx * shardBytes;
        const bool padLast = lastLen < shardBytes;
        if (padLast)
        {
            padScratch.assign(shardBytes, 0);
            memcpy(padScratch.data(), frame.data() + lastIdx * shardBytes, lastLen);
        }

        const uint8_t* dataPtrs[fec::kMaxBlockShards];
        uint8_t* parityPtrs[fec::kMaxBlockShards];
        size_t parityOffset = 0;
        for (const auto& blk : plan.blocks)
        {
            for (int i = 0; i < blk.dataCount; ++i)
            {
                const size_t ci = static_cast<size_t>(blk.start) + static_cast<size_t>(i);
                dataPtrs[i] = (padLast && ci == lastIdx) ? padScratch.data() : frame.data() + ci * shardBytes;
            }
            for (int j = 0; j < blk.parityCount; ++j)
            {
                parityPtrs[j] = plan.parity.data() + (parityOffset + static_cast<size_t>(j)) * shardBytes;
            }
            fec::Encode(dataPtrs, blk.dataCount, parityPtrs, blk.parityCount, shardBytes);
            parityOffset += blk.parityCount;
        }
    }

    void HostVideoLoop(HostSessionContext* ctx)
    {
        ScopedHighResTimer hiResTimer;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        ctx->injector.SetVirtualDevices(&ctx->virtualUsb);
        ctx->audio.SetVirtualDevices(&ctx->virtualUsb);

        int32_t activeFps = 60;
        int32_t configuredBitrateKbps = 20000;
        int32_t effectiveBitrateKbps = 20000;
        uint64_t lastFeedbackSeq = 0;
        uint32_t baselineRttMs = 0;
        uint32_t highRttMildStreak = 0;
        uint32_t highRttSevereStreak = 0;
        uint64_t lastCongestionCutMs = 0;
        uint64_t cleanSinceMs = 0;
        uint64_t lastBitrateBumpMs = 0;
        uint64_t lastBitrateReopenMs = 0;
        uint64_t lastDrainSkipMs = 0;
        int32_t drainSkipFrames = 0;
        bool lastPrivacyActivity = false;
        bool allowGpuEncoderInput = true;
        // bitrateOverrideKbps > 0 reopens the encoder at a congestion-control bitrate while keeping
        // the session's configured ceiling and controller state.
        auto reconfigurePipeline = [&](bool forceInitCapture, int32_t bitrateOverrideKbps = 0) -> bool
        {
            int dispIdx = 0;
            bool capCursor = false;
            HostVideoSettings settings;
            {
                std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                dispIdx = ctx->activeDisplayIndex;
                settings = ctx->videoSettings;
                ApplyHostMouseModeLocked(ctx);
                capCursor = ctx->virtualMouseRequested || !ctx->hideHostCursorInHostMode;
            }

            if (forceInitCapture || dispIdx != ctx->capture.GetDisplayIndex())
            {
                if (!ctx->capture.Initialize(dispIdx, capCursor))
                {
                    if (dispIdx != 0 && ctx->capture.Initialize(0, capCursor))
                    {
                        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                        ctx->activeDisplayIndex = 0;
                    }
                    else
                    {
                        return false;
                    }
                }
                ctx->injector.SetTargetDisplayRect(ctx->capture.GetDesktopRect());
                ctx->textFocus.SetDisplayRect(ctx->capture.GetDesktopRect());
            }

            ctx->injector.SetEnabled(ctx->config.allowInputControl != 0);
            ctx->capture.RefreshOutputHdrState();
            bool hostHdr = ctx->capture.IsOutputHdr();
            bool effectiveHdr = settings.hdr && hostHdr;
            ctx->lastHostHdr = hostHdr;

            int capW = ctx->capture.GetWidth();
            int capH = ctx->capture.GetHeight();

            int outW = capW;
            int outH = capH;
            if (settings.width > 0 && settings.height > 0 && (capW > settings.width || capH > settings.height))
            {
                double scale = std::min(1.0, std::min(static_cast<double>(settings.width) / capW,
                                                      static_cast<double>(settings.height) / capH));
                outW = std::max(256, static_cast<int>(capW * scale) & ~1);
                outH = std::max(144, static_cast<int>(capH * scale) & ~1);
            }

            int codecPref = ctx->clientProfile.codecPreference != 0
                                ? ctx->clientProfile.codecPreference
                                : ctx->config.codecPreference;
            // HostCapture tonemaps HDR->SDR and composites the cursor on GPU directly into NV12
            // with zero CPU readback, so zero-copy D3D11 encoding stays active whenever SDR is output.
            auto* captureDevice = !effectiveHdr ? ctx->capture.GetDevice() : nullptr;
            const bool isWanOrRelay =
                (ctx->transport->GetTransportRoute() != static_cast<int32_t>(TransportRoute::LanIPv4));
            const int32_t openBitrateKbps = bitrateOverrideKbps > 0 ? bitrateOverrideKbps : settings.bitrateKbps;
            if (!ctx->encoder.Initialize(capW, capH, outW, outH, settings.fps, openBitrateKbps, codecPref,
                                         ctx->config.encoderPreference, effectiveHdr, settings.yuv444, captureDevice,
                                         ctx->preferredEncoderGpuId, allowGpuEncoderInput && !effectiveHdr,
                                         isWanOrRelay))
            {
                return false;
            }
            const bool acceptsNv12 = ctx->encoder.AcceptsNv12();
            ctx->capture.SetNv12OutputSize(acceptsNv12 ? ctx->encoder.GetOutWidth() : 0,
                                           acceptsNv12 ? ctx->encoder.GetOutHeight() : 0,
                                           ctx->encoder.GetD3dInputDevice());
            activeFps = settings.fps;
            configuredBitrateKbps = settings.bitrateKbps;
            effectiveBitrateKbps = openBitrateKbps;
            if (bitrateOverrideKbps <= 0)
            {
                ctx->congestionLevel.store(0, std::memory_order_relaxed);
                cleanSinceMs = 0;
                lastBitrateBumpMs = 0;
            }
            drainSkipFrames = 0;
            ctx->cachedNativeW.store(capW, std::memory_order_relaxed);
            ctx->cachedNativeH.store(capH, std::memory_order_relaxed);
            ctx->cachedStreamW.store(ctx->encoder.GetOutWidth(), std::memory_order_relaxed);
            ctx->cachedStreamH.store(ctx->encoder.GetOutHeight(), std::memory_order_relaxed);
            ctx->cachedHostHdr.store(hostHdr, std::memory_order_relaxed);
            ctx->cachedPqHdr.store(ctx->encoder.IsPqHdrActive(), std::memory_order_relaxed);
            ctx->cachedYuv444.store(ctx->encoder.IsYuv444Active(), std::memory_order_relaxed);
            NotifyHostStatusDirty(ctx, true, false);
            return true;
        };

        if (!reconfigurePipeline(true))
        {
            if (ctx->callbacks.onEnded)
            {
                ctx->callbacks.onEnded(-1, "Failed to initialize screen capture or video encoder");
            }
            return;
        }

        if (ctx->config.captureAudio)
        {
            ctx->audio.Start([ctx](const uint8_t* opusData, int bytes, int sampleCount,
                                   uint64_t captureTimeUs, uint8_t audioFlags,
                                   const uint8_t* prevOpusData, int prevBytes)
            {
                if (ctx->stopFlag.load(std::memory_order_acquire) || bytes <= 0 || bytes > 1350) return;
                OsmiumTransport* audioTx = ctx->audioTransport.load(std::memory_order_acquire);
                if (!audioTx || !audioTx->IsConnected()) return;

                const int safeRedBytes = (prevOpusData && prevBytes > 0 && (bytes + prevBytes) <= 1350)
                                             ? prevBytes
                                             : 0;
                uint8_t pkt[sizeof(proto::AudioFrameHeader) + 1400];
                auto* hdr = reinterpret_cast<proto::AudioFrameHeader*>(pkt);
                memset(hdr, 0, sizeof(*hdr));
                hdr->hdr.flags = safeRedBytes > 0
                                     ? audioFlags
                                     : static_cast<uint8_t>(audioFlags & ~proto::kAudioFlagHasPrevRedundant);
                hdr->sequence = ctx->audioSeqCounter.fetch_add(1, std::memory_order_relaxed);
                hdr->captureTimeUs = captureTimeUs;
                hdr->sampleRate = 48000;
                hdr->channels = 2;
                hdr->codecFlags = proto::kAudioCodecFlagOpusAudioMode;
                hdr->sampleCount = static_cast<uint16_t>(sampleCount);
                hdr->payloadBytes = static_cast<uint16_t>(bytes);
                hdr->redundantBytes = static_cast<uint16_t>(safeRedBytes);
                memcpy(pkt + sizeof(proto::AudioFrameHeader), opusData, static_cast<size_t>(bytes));
                if (safeRedBytes > 0)
                {
                    memcpy(pkt + sizeof(proto::AudioFrameHeader) + static_cast<size_t>(bytes),
                           prevOpusData,
                           static_cast<size_t>(safeRedBytes));
                }
                audioTx->SendEncrypted(
                    proto::AppPacketType::AudioFrame,
                    pkt,
                    sizeof(proto::AudioFrameHeader) + static_cast<size_t>(bytes) + static_cast<size_t>(safeRedBytes));
            });
        }

        if (ctx->virtualMouseRequested)
        {
            ctx->virtualUsb.SetVirtualMouseEnabled(true);
        }

        uint64_t lastStatsMs = NowMillis();
        uint64_t lastMonitorTickMs = 0;
        uint64_t lastEncodedPacketMs = NowMillis();
        uint64_t lastEncoderRecoverMs = 0;
        uint32_t consecutiveEncodeErrors = 0;
        uint32_t consecutiveEmptyEncodes = 0;
        double avgEncodeMs = 0.0;
        struct StageTiming
        {
            uint64_t sumUs = 0;
            uint64_t maxUs = 0;
            uint32_t samples = 0;

            void Record(uint64_t elapsedUs)
            {
                sumUs += elapsedUs;
                maxUs = std::max(maxUs, elapsedUs);
                ++samples;
            }

            double MeanMs() const { return samples ? sumUs / (1000.0 * samples) : 0.0; }
            double MaxMs() const { return maxUs / 1000.0; }
        } captureTiming, encodeTiming, sendTiming;
        uint32_t freshCaptureCount = 0;
        uint64_t lastTimingMs = lastStatsMs;
        uint32_t lastTimingEncodedFrames = 0;
        uint32_t timingIdrCount = 0;
        uint32_t timingKeyNackRetx = 0;
        uint32_t timingFecParity = 0;
        size_t timingMaxFrameBytes = 0;
        size_t timingMaxKeyBytes = 0;
        CapturedFrame capFrame;
        std::vector<EncodedPacket> encodedPackets;
        FecFramePlan fecPlan;
        std::vector<uint8_t> fecPadScratch;
        std::vector<uint8_t> chunkBuf;
        chunkBuf.reserve(sizeof(proto::VideoChunkHeader) + proto::kMaxRelayVideoChunkPayload);

        NotifyHostStatusDirty(ctx, true, true);
        uint64_t nextFrameDeadlineUs = NowMicros();

        while (!ctx->stopFlag.load())
        {
            uint64_t loopStartUs = NowMicros();

            if (ctx->reconfigNeeded.exchange(false))
            {
                reconfigurePipeline(false);
                consecutiveEncodeErrors = 0;
                consecutiveEmptyEncodes = 0;
                lastEncodedPacketMs = NowMillis();
            }

            bool wantVirtMouse = false;
            {
                std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                wantVirtMouse = ctx->virtualMouseRequested;
            }
            if (wantVirtMouse && !ctx->virtualUsb.IsVirtualMouseActive())
            {
                if (ctx->virtualUsb.SetVirtualMouseEnabled(true))
                {
                    NotifyHostStatusDirty(ctx);
                }
            }
            else if (!wantVirtMouse && ctx->virtualUsb.IsVirtualMouseActive())
            {
                ctx->virtualUsb.SetVirtualMouseEnabled(false);
                NotifyHostStatusDirty(ctx);
            }

            uint64_t nowMs = NowMillis();

            // Service pending keyframe chunk NACKs cleanly before the next frame burst so missing
            // WAN keyframe packets are repaired in 1 RTT without encoding a new giant IDR.
            {
                std::deque<HostSessionContext::PendingKeyNackRequest> nacksToServe;
                HostSessionContext::CachedKeyFrame keySnap;
                bool haveSnap = false;
                {
                    std::lock_guard<std::mutex> kl(ctx->keyNackMutex);
                    if (!ctx->pendingKeyNacks.empty() && !ctx->lastKeyCache.data.empty())
                    {
                        nacksToServe.swap(ctx->pendingKeyNacks);
                        keySnap.frameId = ctx->lastKeyCache.frameId;
                        keySnap.codecId = ctx->lastKeyCache.codecId;
                        keySnap.width = ctx->lastKeyCache.width;
                        keySnap.height = ctx->lastKeyCache.height;
                        keySnap.colorFlags = ctx->lastKeyCache.colorFlags;
                        keySnap.captureTimeUs = ctx->lastKeyCache.captureTimeUs;
                        keySnap.maxChunkPayload = ctx->lastKeyCache.maxChunkPayload;
                        keySnap.totalChunks = ctx->lastKeyCache.totalChunks;
                        keySnap.totalRetransmittedChunks = ctx->lastKeyCache.totalRetransmittedChunks;
                        keySnap.data = ctx->lastKeyCache.data;
                        haveSnap = true;
                    }
                    else
                    {
                        ctx->pendingKeyNacks.clear();
                    }
                }
                if (haveSnap)
                {
                    constexpr uint32_t kMaxRetxChunksPerKeyFrame = 256U;
                    const int32_t routeNow = ctx->transport->GetTransportRoute();
                    const bool isLanNow = (routeNow == static_cast<int32_t>(TransportRoute::LanIPv4));
                    const int32_t congNow = ctx->congestionLevel.load(std::memory_order_relaxed);
                    const uint64_t nackPaceUs = isLanNow
                                                    ? 90ULL
                                                    : (congNow >= 2 ? 420ULL : (congNow == 1 ? 280ULL : 190ULL));
                    uint32_t retxCount = 0;
                    uint64_t nextSendUs = NowMicros();
                    for (const auto& req : nacksToServe)
                    {
                        if (req.frameId != keySnap.frameId || keySnap.totalChunks == 0) continue;
                        for (uint16_t ci : req.chunkIndices)
                        {
                            if (ctx->stopFlag.load(std::memory_order_relaxed)) break;
                            if (keySnap.totalRetransmittedChunks + retxCount >= kMaxRetxChunksPerKeyFrame) break;
                            if (ci >= keySnap.totalChunks) continue;
                            const size_t offset = static_cast<size_t>(ci) * keySnap.maxChunkPayload;
                            if (offset >= keySnap.data.size()) continue;
                            const size_t sliceLen = std::min(keySnap.maxChunkPayload, keySnap.data.size() - offset);

                            if (retxCount > 0)
                            {
                                nextSendUs += nackPaceUs;
                                for (;;)
                                {
                                    const uint64_t nowU = NowMicros();
                                    if (nowU >= nextSendUs) break;
                                    if (nextSendUs - nowU > 60ULL) SwitchToThread();
                                    else _mm_pause();
                                }
                            }

                            chunkBuf.resize(sizeof(proto::VideoChunkHeader) + sliceLen);
                            auto* hdr = reinterpret_cast<proto::VideoChunkHeader*>(chunkBuf.data());
                            memset(hdr, 0, sizeof(*hdr));
                            hdr->frameId = keySnap.frameId;
                            hdr->chunkIndex = ci;
                            hdr->totalChunks = keySnap.totalChunks;
                            hdr->codecId = static_cast<uint8_t>(keySnap.codecId);
                            hdr->isKeyFrame = 1;
                            hdr->width = keySnap.width;
                            hdr->height = keySnap.height;
                            hdr->colorFlags = keySnap.colorFlags;
                            hdr->captureTimeUs = keySnap.captureTimeUs;
                            memcpy(chunkBuf.data() + sizeof(proto::VideoChunkHeader), keySnap.data.data() + offset,
                                   sliceLen);

                            ctx->transport->SendEncrypted(proto::AppPacketType::VideoChunk, chunkBuf.data(),
                                                          chunkBuf.size());
                            ctx->bytesSentWindow.fetch_add(chunkBuf.size());
                            ++retxCount;
                            ++timingKeyNackRetx;
                        }
                    }
                    if (retxCount > 0)
                    {
                        std::lock_guard<std::mutex> kl(ctx->keyNackMutex);
                        if (ctx->lastKeyCache.frameId == keySnap.frameId)
                        {
                            ctx->lastKeyCache.totalRetransmittedChunks += retxCount;
                        }
                    }
                }
            }

            const int32_t route = ctx->transport->GetTransportRoute();
            const bool relayRoute = route == static_cast<int32_t>(TransportRoute::CloudRelay);
            const int32_t floorKbps = relayRoute ? 500 : std::clamp(configuredBitrateKbps / 8, 1000,
                route == static_cast<int32_t>(TransportRoute::LanIPv4) ? 6000 : 2500);

            // If repeated WAN VideoIdrRequests indicate previous recovery keyframes did not survive
            // transit, immediately shrink effective bitrate & VBV so the next forced IDR is compact.
            if (ctx->emergencyIdrShrinkPending.exchange(false, std::memory_order_acq_rel))
            {
                const int32_t nextKbps = std::max(floorKbps, (effectiveBitrateKbps * 65) / 100);
                if (nextKbps < effectiveBitrateKbps)
                {
                    effectiveBitrateKbps = nextKbps;
                    cleanSinceMs = 0;
                    lastCongestionCutMs = nowMs;
                    ctx->congestionLevel.store(2, std::memory_order_relaxed);
                    ctx->encoder.UpdateBitrate(effectiveBitrateKbps);
                    OSM_LOG_WARN("Emergency IDR shrink after repeated recovery requests: bitrate -> %d kbps",
                                 effectiveBitrateKbps);
                }
            }

            // Closed-loop RTT + sliding-window packet-loss AIMD congestion controller.
            // Requires sustained RTT inflation (3 consecutive fresh samples ~= 750ms) when
            // loss is 0% so transient Wi-Fi beacons/scans never slash bitrate or trigger
            // periodic bitrate-recovery pulses on clean LAN links.
            // Note: FFmpeg nvenc.c reconfig_encoder() calls nvEncReconfigureEncoder(resetEncoder=1,
            // forceIDR=1) whenever bit_rate/rc_max_rate/rc_buffer_size changes, so NVENC uses wider
            // hysteresis and longer cooldowns to prevent periodic recovery IDR stutters.
            const uint64_t fbSeq = ctx->clientFeedbackSeq.load(std::memory_order_acquire);
            if (fbSeq != lastFeedbackSeq)
            {
                lastFeedbackSeq = fbSeq;
                const uint32_t rttMs = ctx->clientFeedbackRttMs.load(std::memory_order_relaxed);
                const uint32_t lossPermille = ctx->clientFeedbackLossPermille.load(std::memory_order_relaxed);

                if (rttMs > 0)
                {
                    if (baselineRttMs == 0 || rttMs < baselineRttMs)
                    {
                        baselineRttMs = rttMs;
                    }
                    else if (lossPermille == 0 && rttMs < baselineRttMs + 20U)
                    {
                        baselineRttMs = (baselineRttMs * 15U + rttMs) / 16U;
                    }
                }

                // The absolute 240ms bound only applies to short paths; a 200-300ms cross-border
                // baseline must be judged by its inflation, or it reads as permanently "severe".
                const bool severeRttSample =
                    (rttMs >= 240U && baselineRttMs < 120U) ||
                    (baselineRttMs > 0 && rttMs >= baselineRttMs + 180U);
                const bool mildRttSample =
                    severeRttSample ||
                    (rttMs >= 110U && baselineRttMs > 0 && rttMs >= baselineRttMs + 80U);

                if (severeRttSample) highRttSevereStreak++;
                else highRttSevereStreak = 0;

                if (mildRttSample) highRttMildStreak++;
                else highRttMildStreak = 0;

                const bool bitrateChangeForcesIdr = ctx->encoder.BitrateChangeForcesIdr();
                // With FEC on, random loss is repaired by parity, so loss alone only counts as
                // congestion beyond what parity absorbs, or when the queue (RTT) is also growing.
                // Cutting bitrate for non-congestive loss only blurs the picture without reducing it.
                const bool fecOn = !relayRoute && ctx->clientSupportsFec.load(std::memory_order_relaxed);
                const bool severeCongestion = fecOn
                                                  ? ((lossPermille >= 100U) ||
                                                      (lossPermille >= 30U && highRttMildStreak >= 2U) ||
                                                      (highRttSevereStreak >= 3U))
                                                  : ((lossPermille >= 25U) ||
                                                      (highRttSevereStreak >= 3U));
                const bool mildCongestion =
                    !severeCongestion &&
                    (fecOn
                         ? ((lossPermille >= 50U) ||
                             (lossPermille >= 15U && highRttMildStreak >= 1U) ||
                             (highRttMildStreak >= 3U))
                         : ((lossPermille >= 6U) ||
                             (highRttMildStreak >= 3U)));

                if (severeCongestion)
                {
                    cleanSinceMs = 0;
                    ctx->congestionLevel.store(2, std::memory_order_relaxed);
                    const uint64_t severeCutGapMs = bitrateChangeForcesIdr ? 1200ULL : 800ULL;
                    if (lastCongestionCutMs == 0 || (nowMs - lastCongestionCutMs) >= severeCutGapMs)
                    {
                        lastCongestionCutMs = nowMs;
                        const int32_t nextKbps = std::max(floorKbps, (effectiveBitrateKbps * 65) / 100);
                        if (nextKbps < effectiveBitrateKbps)
                        {
                            effectiveBitrateKbps = nextKbps;
                            ctx->encoder.UpdateBitrate(effectiveBitrateKbps);
                            OSM_LOG_WARN("Congestion control (severe: rtt=%ums base=%ums loss=%.1f%%): bitrate -> %d kbps",
                                         rttMs, baselineRttMs, lossPermille / 10.0, effectiveBitrateKbps);
                        }
                    }
                    if ((rttMs >= 240U || (baselineRttMs > 0 && rttMs >= baselineRttMs + 180U)) &&
                        (nowMs - lastDrainSkipMs) >= 600ULL)
                    {
                        lastDrainSkipMs = nowMs;
                        drainSkipFrames = std::max(drainSkipFrames, 1);
                    }
                }
                else if (mildCongestion)
                {
                    cleanSinceMs = 0;
                    ctx->congestionLevel.store(1, std::memory_order_relaxed);
                    const uint64_t mildCutGapMs = bitrateChangeForcesIdr ? 2500ULL : 1200ULL;
                    if (lastCongestionCutMs == 0 || (nowMs - lastCongestionCutMs) >= mildCutGapMs)
                    {
                        lastCongestionCutMs = nowMs;
                        const int32_t nextKbps = std::max(floorKbps, (effectiveBitrateKbps * 82) / 100);
                        const bool significantDelta =
                            (nextKbps == floorKbps) ||
                            ((effectiveBitrateKbps - nextKbps) * 100 >= effectiveBitrateKbps * 12);
                        if (nextKbps < effectiveBitrateKbps && (!bitrateChangeForcesIdr || significantDelta))
                        {
                            effectiveBitrateKbps = nextKbps;
                            ctx->encoder.UpdateBitrate(effectiveBitrateKbps);
                            OSM_LOG_INFO("Congestion control (mild: rtt=%ums base=%ums loss=%.1f%%): bitrate -> %d kbps",
                                         rttMs, baselineRttMs, lossPermille / 10.0, effectiveBitrateKbps);
                        }
                    }
                }
                else
                {
                    if (cleanSinceMs == 0)
                    {
                        cleanSinceMs = nowMs;
                    }
                    const uint64_t cleanHoldMs = bitrateChangeForcesIdr ? 6000ULL : 3500ULL;
                    const uint64_t bumpIntervalMs = bitrateChangeForcesIdr ? 5000ULL : 2500ULL;
                    if (nowMs - cleanSinceMs >= cleanHoldMs)
                    {
                        ctx->congestionLevel.store(0, std::memory_order_relaxed);
                        if (effectiveBitrateKbps < configuredBitrateKbps &&
                            (lastBitrateBumpMs == 0 || nowMs - lastBitrateBumpMs >= bumpIntervalMs))
                        {
                            lastBitrateBumpMs = nowMs;
                            const int32_t step = bitrateChangeForcesIdr
                                                     ? std::max(1500, effectiveBitrateKbps / 3)
                                                     : std::max(1000, effectiveBitrateKbps / 4);
                            int32_t nextKbps = std::min(configuredBitrateKbps, effectiveBitrateKbps + step);
                            if (configuredBitrateKbps - nextKbps <= (configuredBitrateKbps * 20) / 100)
                            {
                                nextKbps = configuredBitrateKbps;
                            }
                            effectiveBitrateKbps = nextKbps;
                            ctx->encoder.UpdateBitrate(effectiveBitrateKbps);
                        }
                    }
                }
            }

            // AMF ignores bit_rate changes after open. Reopen at the latest requested bitrate,
            // spacing out changes that aren't urgent because every reopen costs a keyframe.
            const int32_t activeKbps = ctx->encoder.GetActiveBitrateKbps();
            if (!ctx->encoder.SupportsRuntimeBitrate() && effectiveBitrateKbps != activeKbps &&
                (effectiveBitrateKbps * 10 <= activeKbps * 6 || lastBitrateReopenMs == 0 ||
                 nowMs - lastBitrateReopenMs >= 2000ULL))
            {
                lastBitrateReopenMs = nowMs;
                OSM_LOG_INFO("Reopening %s for bitrate %d -> %d kbps",
                             ctx->encoder.GetEncoderName().c_str(), activeKbps, effectiveBitrateKbps);
                if (!reconfigurePipeline(false, effectiveBitrateKbps))
                {
                    OSM_LOG_WARN("Encoder bitrate reopen failed; restoring configured pipeline");
                    reconfigurePipeline(false);
                }
            }

            if (nowMs - lastMonitorTickMs >= 200)
            {
                lastMonitorTickMs = nowMs;

                int32_t mMode = 0;
                bool curSmart = false;
                bool hdrRequested = false;
                {
                    std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                    mMode = ctx->mouseMode;
                    curSmart = ctx->smartEngaged;
                    hdrRequested = ctx->videoSettings.hdr;
                }

                // Only poll Windows DisplayConfig HDR state when HDR is requested or active
                // (HostCapture internally throttles QueryDisplayConfig to once per 2000ms).
                if (hdrRequested || ctx->lastHostHdr)
                {
                    ctx->capture.RefreshOutputHdrState();
                    bool curHostHdr = ctx->capture.IsOutputHdr();
                    if (curHostHdr != ctx->lastHostHdr)
                    {
                        ctx->lastHostHdr = curHostHdr;
                        ctx->cachedHostHdr.store(curHostHdr, std::memory_order_relaxed);
                        ctx->reconfigNeeded.store(true);
                        NotifyHostStatusDirty(ctx);
                    }
                }

                if (mMode == 2)
                {
                    bool nextSmart = HostSystemAgent::IsSmartFullscreenOrCursorLocked(ctx->capture.GetDesktopRect());
                    if (nextSmart != curSmart)
                    {
                        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                        ctx->smartEngaged = nextSmart;
                        ApplyHostMouseModeLocked(ctx);
                        NotifyHostStatusDirty(ctx);
                    }
                }
            }

            const bool privacyActive = ctx->privacyScreen.IsActive();
            if (privacyActive != lastPrivacyActivity)
            {
                lastPrivacyActivity = privacyActive;
                NotifyHostStatusDirty(ctx);
            }

            const uint64_t frameIntervalUs = 1000000ULL / static_cast<uint64_t>(activeFps);
            const bool wantPqCapture = ctx->encoder.IsPqHdrActive();
            // [PATCH] +1ms 余量：60fps 时 frameInterval 取整是 16ms，而 DWM 的 Present
            // 间隔是 16.67ms，等 16ms 会周期性错过一个 Present。多给 1ms 让等待窗口
            // 完整覆盖一个 Present 周期；有帧时 AcquireNextFrame 会立即返回，不受影响。
            const int initialCaptureWaitMs = std::clamp<int>(static_cast<int>(frameIntervalUs / 1000ULL) + 1, 4, 16);

            const uint64_t captureStartUs = NowMicros();
            const bool captured = ctx->capture.CaptureNextFrame(capFrame, initialCaptureWaitMs, wantPqCapture,
                                                                &ctx->privacyScreen.ActiveFlag());
            captureTiming.Record(NowMicros() - captureStartUs);
            if (captured && capFrame.updated) ++freshCaptureCount;
            ctx->captureUsesDuplication.store(ctx->capture.HasDesktopDuplication());
            if (captured)
            {
                bool curHostHdr = ctx->capture.IsOutputHdr();
                if (curHostHdr != ctx->lastHostHdr)
                {
                    ctx->lastHostHdr = curHostHdr;
                    ctx->statusDirty.store(true);
                    reconfigurePipeline(false);
                }
                if (ctx->encoder.IsPqHdrActive() != capFrame.isHdr10Pq && capFrame.updated)
                {
                    reconfigurePipeline(false);
                }

                ctx->injector.SetTargetDisplayRect(ctx->capture.GetDesktopRect());
                ctx->textFocus.SetDisplayRect(ctx->capture.GetDesktopRect());
                const int planeRows = capFrame.height + (capFrame.isNv12 ? capFrame.height / 2 : 0);
                if (capFrame.width <= 0 || capFrame.height <= 0 || capFrame.stride <= 0 ||
                    (!capFrame.nv12Texture && capFrame.pixels.size() < static_cast<size_t>(capFrame.stride) *
                        planeRows))
                {
                    continue;
                }
                const int captureWidth = ctx->capture.GetWidth();
                const int captureHeight = ctx->capture.GetHeight();
                if (captureWidth != ctx->encoder.GetSrcWidth() || captureHeight != ctx->encoder.GetSrcHeight())
                {
                    OSM_LOG_INFO("Host capture geometry changed (%dx%d -> %dx%d); reconfiguring encoder",
                                 ctx->encoder.GetSrcWidth(), ctx->encoder.GetSrcHeight(), captureWidth, captureHeight);
                    if (!reconfigurePipeline(false))
                    {
                        Sleep(50);
                        continue;
                    }
                }
                const int expectedWidth = capFrame.isNv12 ? ctx->encoder.GetOutWidth() : ctx->encoder.GetSrcWidth();
                const int expectedHeight = capFrame.isNv12 ? ctx->encoder.GetOutHeight() : ctx->encoder.GetSrcHeight();
                if (capFrame.width != expectedWidth || capFrame.height != expectedHeight ||
                    (ctx->encoder.IsPqHdrActive() != capFrame.isHdr10Pq) ||
                    (capFrame.isNv12 && !ctx->encoder.AcceptsNv12()) ||
                    (capFrame.nv12Texture && !ctx->encoder.GetD3dInputDevice()))
                {
                    continue;
                }

                // Pre-encode AP/socket queue drain skip during severe RTT spikes:
                // skipping before EncodeFrame preserves the H.264/HEVC reference chain cleanly
                // while giving the Wi-Fi AP / kernel queue 1-2 frame intervals to drain.
                bool skipForQueueDrain = false;
                if (drainSkipFrames > 0 && !ctx->idrRecoveryPending.load(std::memory_order_relaxed))
                {
                    drainSkipFrames--;
                    skipForQueueDrain = true;
                }

                if (!skipForQueueDrain)
                {
                    uint64_t encStartUs = NowMicros();
                    const auto inputFormat = capFrame.isNv12
                                                 ? AV_PIX_FMT_NV12
                                                 : (capFrame.isHdr10Pq ? AV_PIX_FMT_X2BGR10LE : AV_PIX_FMT_BGRA);
                    const bool encoded = ctx->encoder.EncodeFrame(capFrame.pixels.data(), capFrame.stride,
                                                                  inputFormat, encodedPackets, capFrame.pixelRevision,
                                                                  capFrame.nv12Texture.Get());
                    const uint64_t sendStartUs = NowMicros();
                    encodeTiming.Record(sendStartUs - encStartUs);
                    if (encoded)
                    {
                        consecutiveEncodeErrors = 0;
                        double encMs = static_cast<double>(sendStartUs - encStartUs) / 1000.0;
                        avgEncodeMs = (avgEncodeMs * 0.85) + (encMs * 0.15);

                        uint8_t cFlags = 0;
                        if (ctx->encoder.IsPqHdrActive() && capFrame.isHdr10Pq) cFlags |= proto::kVideoFlagHdr;
                        if (ctx->encoder.IsYuv444Active()) cFlags |= proto::kVideoFlagYuv444;

                        const int32_t routeNow = ctx->transport->GetTransportRoute();
                        const bool isRelayRoute = (routeNow == static_cast<int32_t>(TransportRoute::CloudRelay));
                        const bool isLanRoute = (routeNow == static_cast<int32_t>(TransportRoute::LanIPv4));
                        const size_t maxChunkPayload = isRelayRoute
                                                           ? proto::kMaxRelayVideoChunkPayload
                                                           : (isLanRoute
                                                                  ? proto::kMaxLanVideoChunkPayload
                                                                  : proto::kMaxWanVideoChunkPayload);

                        bool sentAnyPacket = false;
                        for (const auto& ep : encodedPackets)
                        {
                            if (ep.data.empty()) continue;
                            uint32_t frameId = ctx->frameIdCounter.fetch_add(1);
                            size_t totalChunks = (ep.data.size() + maxChunkPayload - 1) / maxChunkPayload;
                            if (totalChunks > 65535) continue;

                            const int32_t congLevel = ctx->congestionLevel.load(std::memory_order_relaxed);

                            // Reed-Solomon parity rides after the data chunks on direct UDP routes; the relay
                            // path is already reliable per frame and carries 16 KB chunks.
                            const bool useFec = !isRelayRoute && ctx->clientSupportsFec.load(std::memory_order_relaxed);
                            if (useFec)
                            {
                                const uint32_t lossPermille =
                                    ctx->clientFeedbackLossPermille.load(std::memory_order_relaxed);
                                const int fecPercent = ComputeFecPercent(isLanRoute, lossPermille);
                                const int minParity = (!isLanRoute && (ep.isKeyFrame || lossPermille >= 15U)) ? 2 : 1;
                                const size_t shardBytes = (totalChunks == 1) ? ep.data.size() : maxChunkPayload;
                                BuildFecParity(ep.data, totalChunks, shardBytes, fecPercent, minParity, fecPlan,
                                               fecPadScratch);
                                timingFecParity += static_cast<uint32_t>(fecPlan.parityTotal);
                            }
                            const size_t parityTotal = useFec ? fecPlan.parityTotal : 0;
                            const size_t totalPackets = totalChunks + parityTotal;

                            // [PATCH] LAN 直连不做逐包节流。
                            // 原来的条件对局域网也生效，于是每包插 100~110us 的等待：30Mbps 下
                            // 一帧 ~173 包 = 17ms，被 maxSpanUs 封在 11ms，实测把 send 拖到 6.5ms，
                            // 帧率死死卡在 45。这套 pacing 是给公网 ISP 尾队列和 Windows
                            // NetworkThrottlingIndex 让路的，局域网既没有 ISP 队列、带宽也够，
                            // 留着它纯粹是把等待烧进帧时间。
                            const bool paceUdpBurst = (!isRelayRoute && !isLanRoute && totalPackets >= 2);
                            // On recovery keyframes up to 36 chunks (~41 KB), send a second decorrelated
                            // paced pass on direct UDP so 2-5% random WAN loss rarely drops recovery IDRs.
                            // FEC parity already covers that loss without doubling the burst.
                            const bool sendKeyRedundantPass = (!useFec && !isRelayRoute && ep.isKeyFrame &&
                                totalChunks <= 36 && congLevel <= 1 &&
                                ctx->idrRecoveryPending.exchange(false, std::memory_order_acq_rel));
                            if (ep.isKeyFrame && !sendKeyRedundantPass)
                            {
                                ctx->idrRecoveryPending.store(false, std::memory_order_relaxed);
                            }
                            const int passCount = sendKeyRedundantPass ? 2 : 1;

                            // Smooth per-chunk rate-matched UDP pacing:
                            // 1) Stays strictly below Windows NDIS NetworkThrottlingIndex (10 pkt/ms = 100us/pkt)
                            //    which Windows activates whenever host audio (Audiosrv) starts playing.
                            // 2) Bounds instantaneous WAN burst rate (~21-46 Mbps) so multi-chunk keyframes and
                            //    scene cuts never overflow ~200-packet ISP/router UDP tail-drop queues.
                            const uint64_t paceRateKbps =
                                static_cast<uint64_t>(std::max<int32_t>(8000, effectiveBitrateKbps * 3));
                            uint64_t perChunkUs = (static_cast<uint64_t>(maxChunkPayload) * 8000ULL) / paceRateKbps;
                            if (!isLanRoute && !isRelayRoute)
                            {
                                // Pacing shares the capture/encode thread, so parity packets must not
                                // stretch the per-frame send time; FEC absorbs the occasional tail drop
                                // that the stricter 200us floor was guarding against.
                                perChunkUs = std::max<uint64_t>(perChunkUs, useFec ? 120ULL : 200ULL);
                                if (congLevel == 1) perChunkUs = std::max<uint64_t>(perChunkUs, 300ULL);
                                else if (congLevel >= 2) perChunkUs = std::max<uint64_t>(perChunkUs, 450ULL);
                            }
                            else
                            {
                                if (effectiveBitrateKbps <= 75000 || congLevel > 0)
                                {
                                    perChunkUs = std::max<uint64_t>(perChunkUs, 110ULL);
                                }
                                else
                                {
                                    perChunkUs = std::max<uint64_t>(perChunkUs, 45ULL);
                                }
                                if (congLevel == 1) perChunkUs = std::max<uint64_t>(perChunkUs, 155ULL);
                                else if (congLevel >= 2) perChunkUs = std::max<uint64_t>(perChunkUs, 240ULL);
                            }

                            uint64_t maxSpanUs = ep.isKeyFrame
                                                     ? std::min<uint64_t>(
                                                         (frameIntervalUs * 85ULL) / 100ULL, 14000ULL)
                                                     : std::min<uint64_t>(
                                                         (frameIntervalUs * 72ULL) / 100ULL, 11000ULL);
                            // At high FPS (e.g. 144/180/240fps), frameIntervalUs is only 4-7ms; crushing a
                            // large WAN keyframe or scene-cut frame into 4ms creates a 200-900Mbps microburst
                            // that overflows cross-region WAN/router queues and causes permanent stalls.
                            if (!isLanRoute && !isRelayRoute && (ep.isKeyFrame || totalPackets >= 24))
                            {
                                const uint64_t wanLargeCapUs = ep.isKeyFrame
                                                                   ? (congLevel >= 2
                                                                          ? 95000ULL
                                                                          : (congLevel == 1 ? 75000ULL : 55000ULL))
                                                                   : (congLevel >= 1 ? 40000ULL : 25000ULL);
                                const uint64_t wanLargeTargetUs = static_cast<uint64_t>(totalPackets - 1) * perChunkUs;
                                maxSpanUs = std::max(maxSpanUs, std::min(wanLargeTargetUs, wanLargeCapUs));
                            }
                            const uint64_t targetSpanUs = paceUdpBurst
                                                              ? std::min<uint64_t>(
                                                                  maxSpanUs,
                                                                  static_cast<uint64_t>(totalPackets - 1) * perChunkUs)
                                                              : 0ULL;

                            auto waitUntilPaceUs = [](uint64_t deadlineUs)
                            {
                                for (;;)
                                {
                                    const uint64_t nowU = NowMicros();
                                    if (nowU >= deadlineUs) break;
                                    if (deadlineUs - nowU > 60ULL)
                                    {
                                        SwitchToThread();
                                    }
                                    else
                                    {
                                        _mm_pause();
                                    }
                                }
                            };

                            for (int pass = 0; pass < passCount; ++pass)
                            {
                                const uint64_t burstStartUs = paceUdpBurst ? NowMicros() : 0ULL;
                                for (size_t ci = 0; ci < totalChunks; ++ci)
                                {
                                    size_t offset = ci * maxChunkPayload;
                                    size_t sliceLen = std::min(maxChunkPayload, ep.data.size() - offset);

                                    chunkBuf.resize(sizeof(proto::VideoChunkHeader) + sliceLen);
                                    auto* hdr = reinterpret_cast<proto::VideoChunkHeader*>(chunkBuf.data());
                                    memset(hdr, 0, sizeof(*hdr));
                                    hdr->frameId = frameId;
                                    hdr->chunkIndex = static_cast<uint16_t>(ci);
                                    hdr->totalChunks = static_cast<uint16_t>(totalChunks);
                                    hdr->codecId = static_cast<uint8_t>(ep.codecId);
                                    hdr->isKeyFrame = ep.isKeyFrame ? 1 : 0;
                                    hdr->width = static_cast<uint16_t>(ctx->encoder.GetOutWidth());
                                    hdr->height = static_cast<uint16_t>(ctx->encoder.GetOutHeight());
                                    hdr->colorFlags = cFlags;
                                    hdr->captureTimeUs = capFrame.captureTimeUs;
                                    memcpy(chunkBuf.data() + sizeof(proto::VideoChunkHeader), ep.data.data() + offset,
                                           sliceLen);

                                    ctx->transport->SendEncrypted(proto::AppPacketType::VideoChunk, chunkBuf.data(),
                                                                  chunkBuf.size());
                                    ctx->bytesSentWindow.fetch_add(chunkBuf.size());
                                    if (paceUdpBurst && (ci + 1) < totalPackets)
                                    {
                                        const uint64_t targetUs = burstStartUs +
                                        ((static_cast<uint64_t>(ci + 1) * targetSpanUs) /
                                            static_cast<uint64_t>(totalPackets - 1));
                                        waitUntilPaceUs(targetUs);
                                    }
                                }

                                size_t pi = 0;
                                for (const auto& blk : fecPlan.blocks)
                                {
                                    if (pi >= parityTotal) break;
                                    for (uint8_t j = 0; j < blk.parityCount; ++j, ++pi)
                                    {
                                        const size_t shardBytes = fecPlan.shardBytes;
                                        chunkBuf.resize(sizeof(proto::VideoFecHeader) + shardBytes);
                                        auto* fh = reinterpret_cast<proto::VideoFecHeader*>(chunkBuf.data());
                                        memset(fh, 0, sizeof(*fh));
                                        fh->frameId = frameId;
                                        fh->totalChunks = static_cast<uint16_t>(totalChunks);
                                        fh->blockStart = blk.start;
                                        fh->blockDataCount = blk.dataCount;
                                        fh->blockParityCount = blk.parityCount;
                                        fh->parityIndex = j;
                                        fh->codecId = static_cast<uint8_t>(ep.codecId);
                                        fh->isKeyFrame = ep.isKeyFrame ? 1 : 0;
                                        fh->colorFlags = cFlags;
                                        fh->width = static_cast<uint16_t>(ctx->encoder.GetOutWidth());
                                        fh->height = static_cast<uint16_t>(ctx->encoder.GetOutHeight());
                                        fh->shardBytes = static_cast<uint16_t>(shardBytes);
                                        fh->frameBytes = static_cast<uint32_t>(ep.data.size());
                                        fh->captureTimeUs = capFrame.captureTimeUs;
                                        memcpy(chunkBuf.data() + sizeof(proto::VideoFecHeader),
                                               fecPlan.parity.data() + pi * shardBytes, shardBytes);

                                        ctx->transport->SendEncrypted(proto::AppPacketType::VideoFecChunk,
                                                                      chunkBuf.data(), chunkBuf.size());
                                        ctx->bytesSentWindow.fetch_add(chunkBuf.size());
                                        const size_t sentIdx = totalChunks + pi;
                                        if (paceUdpBurst && (sentIdx + 1) < totalPackets)
                                        {
                                            const uint64_t targetUs = burstStartUs +
                                            ((static_cast<uint64_t>(sentIdx + 1) * targetSpanUs) /
                                                static_cast<uint64_t>(totalPackets - 1));
                                            waitUntilPaceUs(targetUs);
                                        }
                                    }
                                }
                                if (pass + 1 < passCount)
                                {
                                    waitUntilPaceUs(NowMicros() + (isLanRoute ? 600ULL : 8000ULL));
                                }
                            }

                            ctx->framesEncodedWindow.fetch_add(1);
                            ctx->totalEncodedFrames.fetch_add(1);
                            timingMaxFrameBytes = std::max(timingMaxFrameBytes, ep.data.size());
                            if (ep.isKeyFrame)
                            {
                                ++timingIdrCount;
                                timingMaxKeyBytes = std::max(timingMaxKeyBytes, ep.data.size());
                                ctx->lastKeyFrameEmitMs.store(NowMillis(), std::memory_order_relaxed);
                                if (!isRelayRoute && totalChunks >= 2)
                                {
                                    std::lock_guard<std::mutex> kl(ctx->keyNackMutex);
                                    ctx->lastKeyCache.frameId = frameId;
                                    ctx->lastKeyCache.codecId = ep.codecId;
                                    ctx->lastKeyCache.width = static_cast<uint16_t>(ctx->encoder.GetOutWidth());
                                    ctx->lastKeyCache.height = static_cast<uint16_t>(ctx->encoder.GetOutHeight());
                                    ctx->lastKeyCache.colorFlags = cFlags;
                                    ctx->lastKeyCache.captureTimeUs = capFrame.captureTimeUs;
                                    ctx->lastKeyCache.maxChunkPayload = maxChunkPayload;
                                    ctx->lastKeyCache.totalChunks = static_cast<uint16_t>(totalChunks);
                                    ctx->lastKeyCache.totalRetransmittedChunks = 0;
                                    ctx->lastKeyCache.data = ep.data;
                                    ctx->pendingKeyNacks.clear();
                                }
                            }
                            sentAnyPacket = true;
                        }

                        if (sentAnyPacket)
                        {
                            sendTiming.Record(NowMicros() - sendStartUs);
                            consecutiveEmptyEncodes = 0;
                            lastEncodedPacketMs = NowMillis();
                        }
                        else
                        {
                            consecutiveEmptyEncodes++;
                        }
                    }
                    else
                    {
                        ctx->droppedFrames.fetch_add(1);
                        consecutiveEncodeErrors++;
                    }

                    uint64_t encNowMs = NowMillis();
                    bool encoderStalled = consecutiveEncodeErrors >= 8 ||
                        (consecutiveEmptyEncodes >= 15 && (encNowMs - lastEncodedPacketMs) >= 1000);
                    if (encoderStalled && (encNowMs - lastEncoderRecoverMs) >= 1500)
                    {
                        lastEncoderRecoverMs = encNowMs;
                        std::string stalledEnc = ctx->encoder.GetEncoderName();
                        OSM_LOG_WARN(
                            "Host video encoder %s stalled/failed (errors=%u, empty=%u); recovering pipeline",
                            stalledEnc.c_str(), consecutiveEncodeErrors, consecutiveEmptyEncodes);
                        if (ctx->encoder.GetD3dInputDevice())
                        {
                            allowGpuEncoderInput = false;
                        }
                        else if (ctx->encoder.IsHardwareEncoder() && ctx->config.encoderPreference != 1 && !stalledEnc.
                            empty())
                        {
                            ctx->encoder.ExcludeEncoderForSession(stalledEnc);
                        }
                        consecutiveEncodeErrors = 0;
                        consecutiveEmptyEncodes = 0;
                        lastEncodedPacketMs = encNowMs;
                        reconfigurePipeline(false);
                    }
                }
            }

            nowMs = NowMillis();
            if (nowMs - lastTimingMs >= 5000)
            {
                const double seconds = (nowMs - lastTimingMs) / 1000.0;
                const uint32_t encoded = ctx->totalEncodedFrames.load();
                OSM_LOG_INFO("Host video timing (%s, route=%d, eff=%dkbps, cong=%d): target=%d fps, fresh=%.1f fps, encoded=%.1f fps, "
                             "idr=%u, nackRetx=%u, fec=%d/%u (on/parity), loss=%.1f%%, maxFrame=%zuB, maxKey=%zuB, capture=%.2f/%.2f ms, convert+encode=%.2f/%.2f ms, send=%.2f/%.2f ms (avg/max)",
                             ctx->encoder.GetEncoderName().c_str(), ctx->transport->GetTransportRoute(),
                             effectiveBitrateKbps, ctx->congestionLevel.load(std::memory_order_relaxed),
                             activeFps, freshCaptureCount / seconds,
                             (encoded - lastTimingEncodedFrames) / seconds, timingIdrCount, timingKeyNackRetx,
                             ctx->clientSupportsFec.load(std::memory_order_relaxed) ? 1 : 0, timingFecParity,
                             ctx->clientFeedbackLossPermille.load(std::memory_order_relaxed) / 10.0,
                             timingMaxFrameBytes, timingMaxKeyBytes, captureTiming.MeanMs(),
                             captureTiming.MaxMs(), encodeTiming.MeanMs(), encodeTiming.MaxMs(),
                             sendTiming.MeanMs(), sendTiming.MaxMs());
                lastTimingMs = nowMs;
                lastTimingEncodedFrames = encoded;
                freshCaptureCount = 0;
                timingIdrCount = 0;
                timingKeyNackRetx = 0;
                timingFecParity = 0;
                timingMaxFrameBytes = 0;
                timingMaxKeyBytes = 0;
                captureTiming = {};
                encodeTiming = {};
                sendTiming = {};
            }
            if (nowMs - lastStatsMs >= 1000)
            {
                double elapsedSec = static_cast<double>(nowMs - lastStatsMs) / 1000.0;
                lastStatsMs = nowMs;

                uint32_t fWin = ctx->framesEncodedWindow.exchange(0);
                uint64_t bWin = ctx->bytesSentWindow.exchange(0);

                if (ctx->callbacks.onStatsUpdated)
                {
                    OsmiumHostStats st{};
                    st.encodedFrames = ctx->totalEncodedFrames.load();
                    st.droppedFrames = ctx->droppedFrames.load();
                    st.fps = static_cast<double>(fWin) / elapsedSec;
                    st.bitrateMbps = (static_cast<double>(bWin) * 8.0) / (elapsedSec * 1000000.0);
                    st.encodeLatencyMs = avgEncodeMs;
                    st.rttMs = ctx->transport->GetLastRttMs();
                    st.captureWidth = ctx->encoder.GetOutWidth();
                    st.captureHeight = ctx->encoder.GetOutHeight();
                    st.transportRoute = ctx->transport->GetTransportRoute();
                    CopyStringSafe(st.codecName, sizeof(st.codecName), ctx->encoder.GetCodecName());
                    std::string encDisplay = ctx->encoder.GetEncoderName();
                    if (!ctx->encoder.GetGpuName().empty() && ctx->encoder.IsHardwareEncoder())
                    {
                        encDisplay += " (" + ctx->encoder.GetGpuName() + ")";
                    }
                    CopyStringSafe(st.encoderName, sizeof(st.encoderName), encDisplay);
                    CopyStringSafe(st.peerEndpoint, sizeof(st.peerEndpoint), ctx->transport->GetActiveEndpointString());
                    ctx->callbacks.onStatsUpdated(&st);
                }
            }

            // Phase-locked frame pacing prevents downward FPS drift when individual frames
            // slightly overrun the interval, locking cleanly onto 60/90/120/144 FPS targets.
            nextFrameDeadlineUs += frameIntervalUs;
            const uint64_t afterFrameUs = NowMicros();
            if (nextFrameDeadlineUs + frameIntervalUs < afterFrameUs ||
                nextFrameDeadlineUs > loopStartUs + frameIntervalUs * 2ULL)
            {
                nextFrameDeadlineUs = afterFrameUs;
            }
            hiResTimer.WaitUntilUs(nextFrameDeadlineUs);
        }

        ctx->injector.ReleaseAllInputs();
        ctx->audio.Stop();
        ctx->encoder.Shutdown();
        ctx->capture.Shutdown();
        ctx->virtualUsb.StopAll();
        ctx->systemAgent.ResetOnDisconnect();
    }

    void HostRecvLoop(HostSessionContext* ctx)
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        std::vector<uint8_t> plain;
        uint64_t lastPeerRxMs = NowMillis();
        // Long enough for a client to ride out a Wi-Fi roam or network switch: the transport re-adopts
        // its new address (path migration) as soon as its pings get through again.
        constexpr uint64_t kClientKeepaliveTimeoutMs = 15000;

        // Held-input safety net for clients that send InputStateSync snapshots: release whatever the
        // snapshot no longer holds, and everything if snapshots stop while something is held.
        const bool inputSyncPeer = (ctx->transport->GetPeerCaps() & proto::kPeerCapInputStateSync) != 0;
        constexpr uint64_t kInputSyncSilenceReleaseMs = 3000;
        uint64_t lastInputSyncMs = lastPeerRxMs;
        bool hasAppliedSync = false;
        proto::InputStateSyncPayload appliedSync{};
        auto isPressAlreadyReleased = [&](proto::AppPacketType type, const std::vector<uint8_t>& pkt) -> bool
        {
            if (!hasAppliedSync) return false;
            const auto* h = reinterpret_cast<const proto::AppPacketHeader*>(pkt.data());
            if ((h->flags & proto::kAppFlagHasActionSeq) == 0 || h->reserved == 0) return false;
            if (static_cast<int16_t>(h->reserved - appliedSync.lastActionSeq) > 0) return false;
            // A press the applied snapshot already reported as released arrived late (e.g. KCP
            // retransmit after the snapshot); replaying it as a plain press would re-stick it.
            if (type == proto::AppPacketType::InputMouseButton && pkt.size() >= sizeof(proto::InputMouseButtonPayload))
            {
                const auto* b = reinterpret_cast<const proto::InputMouseButtonPayload*>(pkt.data());
                return b->isDown && b->button >= 1 && b->button <= 8 &&
                    (appliedSync.mouseButtons & (1U << (b->button - 1))) == 0;
            }
            if (type == proto::AppPacketType::InputKey && pkt.size() >= sizeof(proto::InputKeyPayload))
            {
                const auto* k = reinterpret_cast<const proto::InputKeyPayload*>(pkt.data());
                return k->isDown && k->vkCode < 256 &&
                    (appliedSync.heldKeys[k->vkCode >> 3] & (1U << (k->vkCode & 7))) == 0;
            }
            return false;
        };

        while (!ctx->stopFlag.load())
        {
            if (inputSyncPeer)
            {
                const uint64_t syncNowMs = NowMillis();
                if (syncNowMs - lastInputSyncMs >= kInputSyncSilenceReleaseMs && ctx->injector.HasHeldInput())
                {
                    OSM_LOG_WARN("No input state sync for %llu ms; releasing held keys/buttons",
                                 syncNowMs - lastInputSyncMs);
                    ctx->injector.ReleaseHeldInput();
                    lastInputSyncMs = syncNowMs;
                }
            }

            int r = ctx->transport->ReceiveEncrypted(plain, 10);
            if (r < 0)
            {
                if (!ctx->stopFlag.load() && ctx->callbacks.onEnded)
                {
                    ctx->callbacks.onEnded(-1, "Transport closed");
                }
                break;
            }
            const uint64_t nowMs = NowMillis();
            if (r == 0 || plain.size() < sizeof(proto::AppPacketHeader))
            {
                if (nowMs - lastPeerRxMs >= kClientKeepaliveTimeoutMs)
                {
                    OSM_LOG_WARN("Client keepalive timeout (%llu ms); ending host session", kClientKeepaliveTimeoutMs);
                    ctx->stopFlag.store(true);
                    if (ctx->callbacks.onEnded)
                    {
                        ctx->callbacks.onEnded(-2, "Client connection timed out");
                    }
                    break;
                }
                continue;
            }

            // Drain up to 32 immediately available input/control packets per burst
            // without extra select()/NowMillis() overhead.
            bool closed = false;
            for (int burst = 0; burst < 32 && !ctx->stopFlag.load(); ++burst)
            {
                if (burst > 0)
                {
                    r = ctx->transport->ReceiveEncrypted(plain, 0);
                    if (r < 0)
                    {
                        if (!ctx->stopFlag.load() && ctx->callbacks.onEnded)
                        {
                            ctx->callbacks.onEnded(-1, "Transport closed");
                        }
                        closed = true;
                        break;
                    }
                    if (r == 0 || plain.size() < sizeof(proto::AppPacketHeader)) break;
                }

                lastPeerRxMs = nowMs;
                const auto* appHdr = reinterpret_cast<const proto::AppPacketHeader*>(plain.data());
                auto type = static_cast<proto::AppPacketType>(plain[0]);
                if (type != proto::AppPacketType::Ping && type != proto::AppPacketType::Pong &&
                    (appHdr->flags & proto::kAppFlagHasActionSeq) != 0 && appHdr->reserved != 0)
                {
                    if (!ctx->actionDedup.Accept(appHdr->reserved))
                    {
                        continue;
                    }
                }

                if (type == proto::AppPacketType::VideoIdrRequest)
                {
                    // Cooldown prevents duplicate UDP IDR requests or rapid client retries from
                    // triggering back-to-back giant keyframes that self-congest Wi-Fi/P2P/Relay.
                    // Guard against BOTH lastKeyFrameEmitMs and lastIdrReqAcceptedMs so even an
                    // encoder that temporarily misses AV_PKT_FLAG_KEY cannot cause an IDR storm.
                    const int32_t cong = ctx->congestionLevel.load(std::memory_order_relaxed);
                    const uint64_t peerRttMs = std::max<uint64_t>(
                        ctx->transport->GetLastRttMs(),
                        ctx->clientFeedbackRttMs.load(std::memory_order_relaxed));
                    const uint64_t baseCooldownMs = (cong >= 2) ? 800ULL : (cong == 1 ? 550ULL : 280ULL);
                    const uint64_t rttFloorMs = std::clamp<uint64_t>(peerRttMs + 160ULL, 280ULL, 900ULL);
                    const uint64_t cooldownMs = std::max(baseCooldownMs, rttFloorMs);
                    const uint64_t lastKeyMs = std::max(
                        ctx->lastKeyFrameEmitMs.load(std::memory_order_relaxed),
                        ctx->lastIdrReqAcceptedMs.load(std::memory_order_relaxed));
                    if (lastKeyMs == 0 || (nowMs - lastKeyMs) >= cooldownMs)
                    {
                        ctx->lastIdrReqAcceptedMs.store(nowMs, std::memory_order_relaxed);
                        const uint64_t winStart = ctx->idrReqBurstWindowStartMs.load(std::memory_order_relaxed);
                        uint32_t burstCount = 1;
                        if (winStart == 0 || (nowMs - winStart) > 4000ULL)
                        {
                            ctx->idrReqBurstWindowStartMs.store(nowMs, std::memory_order_relaxed);
                            ctx->idrReqBurstCount.store(1, std::memory_order_relaxed);
                        }
                        else
                        {
                            burstCount = ctx->idrReqBurstCount.fetch_add(1, std::memory_order_relaxed) + 1;
                        }
                        if (burstCount >= 2 &&
                            ctx->transport->GetTransportRoute() != static_cast<int32_t>(TransportRoute::LanIPv4))
                        {
                            ctx->emergencyIdrShrinkPending.store(true, std::memory_order_release);
                        }
                        ctx->idrRecoveryPending.store(true, std::memory_order_release);
                        ctx->encoder.ForceKeyFrame();
                    }
                }
                else if (type == proto::AppPacketType::VideoKeyChunkNack &&
                         plain.size() >= proto::kVideoKeyChunkNackHeaderSize)
                {
                    const auto* nack = reinterpret_cast<const proto::VideoKeyChunkNackPayload*>(plain.data());
                    const uint16_t count = std::min<uint16_t>(nack->missingCount, proto::kMaxNackChunksPerPacket);
                    const size_t expectedBytes =
                        proto::kVideoKeyChunkNackHeaderSize + static_cast<size_t>(count) * sizeof(uint16_t);
                    if (count > 0 && plain.size() >= expectedBytes)
                    {
                        HostSessionContext::PendingKeyNackRequest req;
                        req.frameId = nack->frameId;
                        req.chunkIndices.assign(nack->missingIndices, nack->missingIndices + count);
                        std::lock_guard<std::mutex> kl(ctx->keyNackMutex);
                        if (ctx->lastKeyCache.frameId == req.frameId && !ctx->lastKeyCache.data.empty())
                        {
                            if (ctx->pendingKeyNacks.size() >= 4)
                            {
                                ctx->pendingKeyNacks.pop_front();
                            }
                            ctx->pendingKeyNacks.push_back(std::move(req));
                        }
                    }
                }
                else if (type == proto::AppPacketType::Ping && plain.size() >= sizeof(proto::PingPongPayload))
                {
                    auto pong = *reinterpret_cast<const proto::PingPongPayload*>(plain.data());
                    if ((pong.hdr.flags & proto::kPingFlagHasTelemetry) != 0)
                    {
                        const uint32_t rttMs = pong.hdr.reserved;
                        const uint32_t lossPermille = static_cast<uint32_t>((pong.hdr.flags >> 1) & 0x3FU) * 2U;
                        ctx->transport->RecordRttMs(rttMs);
                        ctx->clientFeedbackRttMs.store(rttMs, std::memory_order_relaxed);
                        ctx->clientFeedbackLossPermille.store(lossPermille, std::memory_order_relaxed);
                        ctx->clientFeedbackSeq.fetch_add(1, std::memory_order_release);
                    }
                    pong.hdr.flags = 0;
                    pong.hdr.reserved = 0;
                    pong.hostTimeUs = NowMicros();
                    ctx->transport->SendEncrypted(proto::AppPacketType::Pong, &pong, sizeof(pong));
                }
                else if (type == proto::AppPacketType::AudioControl && plain.size() >= sizeof(proto::AudioControlPayload))
                {
                    const auto* ctrl = reinterpret_cast<const proto::AudioControlPayload*>(plain.data());
                    ctx->audio.SetPaused(ctrl->muted != 0);
                    ctx->audioQualityPreset.store(ctrl->qualityPreset, std::memory_order_relaxed);
                    ctx->audioRequestedBitrateKbps.store(ctrl->targetBitrateKbps, std::memory_order_relaxed);
                    if (ctrl->targetBitrateKbps >= 64)
                    {
                        ctx->audio.SetTargetBitrateKbps(ctrl->targetBitrateKbps);
                    }
                    else if (ctrl->qualityPreset == 1) ctx->audio.SetTargetBitrateKbps(128);
                    else if (ctrl->qualityPreset == 2) ctx->audio.SetTargetBitrateKbps(192);
                    else if (ctrl->qualityPreset == 3) ctx->audio.SetTargetBitrateKbps(256);
                }
                else if (type == proto::AppPacketType::AuthRequest)
                {
                    proto::AuthResponsePayload resp{};
                    resp.hdr.flags = proto::kLocalPeerCaps;
                    resp.accepted = 1;
                    resp.errorCode = 0;
                    CopyStringSafe(resp.message, sizeof(resp.message), "Authenticated");
                    ctx->transport->SendEncrypted(proto::AppPacketType::AuthResponse, &resp, sizeof(resp));
                }
                else if (type == proto::AppPacketType::ControlSwitchDisplay && plain.size() >= sizeof(
                    proto::ControlSwitchDisplayPayload))
                {
                    const auto* p = reinterpret_cast<const proto::ControlSwitchDisplayPayload*>(plain.data());
                    bool changed = false;
                    {
                        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                        if (ctx->activeDisplayIndex != p->displayIndex)
                        {
                            ctx->activeDisplayIndex = p->displayIndex;
                            changed = true;
                        }
                    }
                    if (changed)
                    {
                        ctx->reconfigNeeded.store(true);
                    }
                    NotifyHostStatusDirty(ctx, changed, false);
                }
                else if (type == proto::AppPacketType::ControlVideoParams && plain.size() >= sizeof(
                    proto::ControlVideoParamsPayload))
                {
                    const auto* p = reinterpret_cast<const proto::ControlVideoParamsPayload*>(plain.data());
                    std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                    HostVideoSettings settings = ctx->videoSettings;
                    if (p->targetWidth >= 0) settings.width = p->targetWidth;
                    if (p->targetHeight >= 0) settings.height = p->targetHeight;
                    if (p->fps > 0) settings.fps = p->fps;
                    if (p->bitrateKbps > 0) settings.bitrateKbps = p->bitrateKbps;
                    settings.hdr = (p->enableHdr != 0);
                    settings.yuv444 = (p->enableYuv444 != 0);
                    settings = ApplyHostVideoLimits(ctx->config, settings, ctx->transport->GetTransportRoute());

                    if (settings != ctx->videoSettings)
                    {
                        ctx->videoSettings = settings;
                        ctx->reconfigNeeded.store(true);
                    }
                }
                else if (type == proto::AppPacketType::ControlMouseMode && plain.size() >= sizeof(
                    proto::ControlMouseModePayload))
                {
                    const auto* p = reinterpret_cast<const proto::ControlMouseModePayload*>(plain.data());
                    {
                        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                        ctx->mouseMode = std::clamp(p->mouseMode, 0, 2);
                        ctx->hideHostCursorInHostMode = (p->hideHostCursor != 0);
                        ApplyHostMouseModeLocked(ctx);
                    }
                    NotifyHostStatusDirty(ctx);
                }
                else if (type == proto::AppPacketType::ControlVirtualAudio && plain.size() >= sizeof(
                    proto::ControlVirtualAudioPayload))
                {
                    const auto* p = reinterpret_cast<const proto::ControlVirtualAudioPayload*>(plain.data());
                    bool spkOk = ctx->virtualUsb.SetVirtualSpeakerEnabled(p->virtualSpeakerEnabled != 0);
                    bool micOk = ctx->virtualUsb.SetVirtualMicEnabled(p->virtualMicEnabled != 0);
                    {
                        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
                        if ((p->virtualSpeakerEnabled && !spkOk) || (p->virtualMicEnabled && !micOk))
                        {
                            ctx->lastActionMsg = "AUDIO_DRIVER_UNAVAILABLE";
                        }
                        else
                        {
                            ctx->lastActionMsg = "AUDIO_UPDATED";
                        }
                    }
                    NotifyHostStatusDirty(ctx);
                }
                else if (type == proto::AppPacketType::ControlSystemAction && plain.size() >= sizeof(
                    proto::ControlSystemActionPayload))
                {
                    const auto* p = reinterpret_cast<const proto::ControlSystemActionPayload*>(plain.data());
                    {
                        std::lock_guard<std::mutex> sl(ctx->sysActionMutex);
                        ctx->sysActionQueue.push_back(p->action);
                    }
                    ctx->sysActionCv.notify_one();
                }
                else if (type == proto::AppPacketType::ControlTextFocus && plain.size() >= sizeof(
                    proto::ControlTextFocusPayload))
                {
                    const auto* p = reinterpret_cast<const proto::ControlTextFocusPayload*>(plain.data());
                    if (p->enabled != 0)
                    {
                        ctx->textFocus.Start([ctx](const HostTextFocus::State& s)
                        {
                            if (ctx->stopFlag.load() || !ctx->transport) return;
                            proto::HostTextFocusPayload pkt{};
                            pkt.active = s.active ? 1 : 0;
                            pkt.hasRect = s.hasRect ? 1 : 0;
                            pkt.serial = s.serial;
                            pkt.x = s.x;
                            pkt.y = s.y;
                            pkt.w = s.w;
                            pkt.h = s.h;
                            ctx->transport->SendEncrypted(proto::AppPacketType::HostTextFocus, &pkt, sizeof(pkt));
                        });
                    }
                    else
                    {
                        ctx->textFocus.Stop();
                    }
                }
                else if (type == proto::AppPacketType::AuxData && plain.size() > sizeof(proto::AppPacketHeader))
                {
                    if (ctx->callbacks.onAuxData)
                    {
                        ctx->callbacks.onAuxData(
                            plain.data() + sizeof(proto::AppPacketHeader),
                            static_cast<int32_t>(plain.size() - sizeof(proto::AppPacketHeader)));
                    }
                }
                else if (type == proto::AppPacketType::Disconnect)
                {
                    ctx->stopFlag.store(true);
                    if (ctx->callbacks.onEnded)
                    {
                        ctx->callbacks.onEnded(0, "Peer disconnected");
                    }
                    closed = true;
                    break;
                }
                else if (type == proto::AppPacketType::InputStateSync &&
                    plain.size() >= sizeof(proto::InputStateSyncPayload))
                {
                    const auto* sync = reinterpret_cast<const proto::InputStateSyncPayload*>(plain.data());
                    lastInputSyncMs = nowMs;
                    if (ctx->actionDedup.IsNotNewerThan(sync->lastActionSeq))
                    {
                        appliedSync = *sync;
                        hasAppliedSync = true;
                        ctx->injector.ReconcileHeldInput(sync->mouseButtons, sync->heldKeys);
                    }
                }
                else
                {
                    const bool replayAsTap = isPressAlreadyReleased(type, plain);
                    ctx->injector.InjectPacket(plain.data(), plain.size());
                    if (replayAsTap)
                    {
                        // Keep the late press as a tap so the click/keystroke is not lost, but never
                        // leave it held; its own release, when it arrives, finds nothing held.
                        std::vector<uint8_t> up(plain);
                        if (type == proto::AppPacketType::InputMouseButton)
                        {
                            reinterpret_cast<proto::InputMouseButtonPayload*>(up.data())->isDown = 0;
                        }
                        else
                        {
                            reinterpret_cast<proto::InputKeyPayload*>(up.data())->isDown = 0;
                        }
                        ctx->injector.InjectPacket(up.data(), up.size());
                    }
                }
            }
            if (closed) break;
        }
    }

    void HostAudioRecvLoop(HostSessionContext* ctx, OsmiumTransport* audioTransport)
    {
        if (!ctx || !audioTransport) return;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
        std::vector<uint8_t> plain;
        uint32_t cleanWindows = 0;

        while (!ctx->stopFlag.load(std::memory_order_acquire))
        {
            if (ctx->audioTransport.load(std::memory_order_acquire) != audioTransport) break;

            int r = audioTransport->ReceiveEncrypted(plain, 20);
            if (r < 0)
            {
                // Independent audio channel closed/errored: NEVER tear down video session!
                OSM_LOG_WARN("Host independent audio channel ended; video session remains unaffected");
                break;
            }
            if (r == 0 || plain.size() < sizeof(proto::AppPacketHeader)) continue;

            auto type = static_cast<proto::AppPacketType>(plain[0]);
            if (type == proto::AppPacketType::ClientMicAudioFrame && plain.size() >= sizeof(proto::AudioFrameHeader))
            {
                const auto* hdr = reinterpret_cast<const proto::AudioFrameHeader*>(plain.data());
                if (plain.size() >= sizeof(proto::AudioFrameHeader) + hdr->payloadBytes)
                {
                    ctx->audio.PushClientMicOpus(
                        plain.data() + sizeof(proto::AudioFrameHeader),
                        hdr->payloadBytes,
                        hdr->sampleRate,
                        hdr->channels,
                        hdr->sampleCount);
                }
            }
            else if (type == proto::AppPacketType::AudioPing && plain.size() >= sizeof(proto::AudioPingPongPayload))
            {
                auto pong = *reinterpret_cast<const proto::AudioPingPongPayload*>(plain.data());
                if ((pong.hdr.flags & proto::kAudioPingFlagHasTelemetry) != 0)
                {
                    const uint16_t lossPermille = pong.audioLossPermille;
                    const uint16_t jitterMs = pong.hdr.reserved;
                    const bool isRelayAudio =
                        (audioTransport->GetTransportRoute() == static_cast<int32_t>(TransportRoute::CloudRelay));
                    // On direct UDP (LAN/Wi-Fi/P2P), keep bit-exact prev-frame redundancy always ON:
                    // 2x 20ms Opus @ 192kbps fits in ~960 bytes (1 UDP packet) and eliminates single-packet drops!
                    const bool needRedundancy = !isRelayAudio || (lossPermille >= 3U) || (jitterMs >= 20U);
                    if (needRedundancy)
                    {
                        cleanWindows = 0;
                        ctx->audio.SetRedundancyEnabled(true);
                    }
                    else if (++cleanWindows >= 12)
                    {
                        ctx->audio.SetRedundancyEnabled(false);
                    }

                    const int expectedLossPct = std::clamp(static_cast<int>(lossPermille / 10U) + 4, 4, 25);
                    ctx->audio.SetExpectedLossPerc(expectedLossPct);

                    if (ctx->audioRequestedBitrateKbps.load(std::memory_order_relaxed) == 0 &&
                        ctx->audioQualityPreset.load(std::memory_order_relaxed) == 0)
                    {
                        int autoKbps = 192;
                        if (lossPermille >= 80U) autoKbps = 128;
                        else if (lossPermille >= 35U) autoKbps = 160;
                        ctx->audio.SetTargetBitrateKbps(autoKbps);
                    }
                }
                pong.hdr.flags = 0;
                pong.hdr.reserved = 0;
                pong.hostTimeUs = NowMicros();
                audioTransport->SendEncrypted(proto::AppPacketType::AudioPong, &pong, sizeof(pong));
            }
            else if (type == proto::AppPacketType::AudioControl && plain.size() >= sizeof(proto::AudioControlPayload))
            {
                const auto* ctrl = reinterpret_cast<const proto::AudioControlPayload*>(plain.data());
                ctx->audio.SetPaused(ctrl->muted != 0);
                ctx->audioQualityPreset.store(ctrl->qualityPreset, std::memory_order_relaxed);
                ctx->audioRequestedBitrateKbps.store(ctrl->targetBitrateKbps, std::memory_order_relaxed);
                if (ctrl->targetBitrateKbps >= 64)
                {
                    ctx->audio.SetTargetBitrateKbps(ctrl->targetBitrateKbps);
                }
                else if (ctrl->qualityPreset == 1) ctx->audio.SetTargetBitrateKbps(128);
                else if (ctrl->qualityPreset == 2) ctx->audio.SetTargetBitrateKbps(192);
                else if (ctrl->qualityPreset == 3) ctx->audio.SetTargetBitrateKbps(256);
            }
            else if (type == proto::AppPacketType::Disconnect)
            {
                break;
            }
        }
    }

    struct AssembledVideoFrame
    {
        uint32_t frameId = 0;
        proto::VideoCodecId codecId = proto::VideoCodecId::H264;
        bool isKeyFrame = false;
        int width = 0;
        int height = 0;
        uint8_t colorFlags = 0;
        uint64_t captureTimeUs = 0;
        std::vector<uint8_t> payload;
    };

    struct PendingFrameChunks
    {
        struct FecBlock
        {
            uint16_t start = 0;
            uint8_t dataCount = 0;
            uint8_t parityCount = 0;
            uint8_t parityReceived = 0;
            std::vector<uint8_t> parityMask;
            std::vector<uint8_t> parity;
        };

        proto::VideoCodecId codecId = proto::VideoCodecId::H264;
        bool isKeyFrame = false;
        bool fecRepaired = false;
        int width = 0;
        int height = 0;
        uint8_t colorFlags = 0;
        uint64_t captureTimeUs = 0;
        uint16_t totalChunks = 0;
        uint16_t receivedCount = 0;
        uint32_t chunkStride = 0;
        uint32_t lastChunkSize = 0;
        uint32_t frameBytes = 0; // known once an FEC parity shard arrives
        uint64_t createdMs = 0;
        uint64_t lastChunkMs = 0;
        uint64_t lastNackMs = 0;
        uint8_t nackAttempts = 0;
        std::vector<uint8_t> receivedMask;
        std::vector<uint8_t> flatBuf;
        std::vector<uint8_t> lastChunkBuf;
        std::vector<FecBlock> fecBlocks;
    };

    using SessionVideoDecodeGate = osmium::VideoDecodeGate<AssembledVideoFrame>;

    struct ReassemblyDiag
    {
        std::atomic<uint32_t> assembledKey{0};
        std::atomic<uint32_t> assembledP{0};
        std::atomic<uint32_t> invalidChunk{0};
        std::atomic<uint32_t> dupChunk{0};
        std::atomic<uint32_t> evictedKey{0};
        std::atomic<uint32_t> evictedP{0};
        std::atomic<uint32_t> fecParityRecv{0};
        std::atomic<uint32_t> fecRecoveredChunks{0};
        std::atomic<uint32_t> fecRecoveredFrames{0};
        uint64_t lastEvictKeyLogMs = 0;
    };

    // Late chunks of frames that already completed (redundant keyframe pass, NACK retransmits,
    // parity trailing a frame whose data all arrived) must not open a pending slot that can
    // never finish.
    struct CompletedFrameRing
    {
        uint32_t ids[512] = {};

        bool Contains(uint32_t id) const { return id != 0 && ids[id & 511U] == id; }
        void Add(uint32_t id) { ids[id & 511U] = id; }
    };

    PendingFrameChunks* AcquirePendingFrame(
        std::map<uint32_t, PendingFrameChunks>& pending,
        uint32_t frameId,
        uint16_t totalChunks,
        uint8_t codecId,
        bool isKey,
        uint16_t width,
        uint16_t height,
        uint8_t colorFlags,
        uint64_t captureTimeUs,
        uint64_t nowMs,
        ReassemblyDiag* diag)
    {
        if (pending.find(frameId) == pending.end())
        {
            // Keep enough in-flight reassembly slots for high-FPS streams (64 frames ~= 267ms at 240fps)
            // and prefer evicting non-keyframes first so tiny P-frames cannot evict an in-flight IDR.
            constexpr size_t kMaxPendingReasmFrames = 64;
            while (pending.size() >= kMaxPendingReasmFrames)
            {
                auto victim = pending.end();
                for (auto it = pending.begin(); it != pending.end(); ++it)
                {
                    if (!it->second.isKeyFrame)
                    {
                        victim = it;
                        break;
                    }
                }
                if (victim == pending.end())
                {
                    victim = pending.begin();
                }
                if (diag)
                {
                    if (victim->second.isKeyFrame)
                    {
                        const uint32_t evK = diag->evictedKey.fetch_add(1, std::memory_order_relaxed) + 1;
                        if (evK <= 5 || (nowMs - diag->lastEvictKeyLogMs) >= 2000ULL)
                        {
                            diag->lastEvictKeyLogMs = nowMs;
                            OSM_LOG_WARN(
                                "Client reasm evicted IN-FLIGHT KEYFRAME frameId=%u (%u/%u chunks, age=%llums) for new frameId=%u (isKey=%d, evK=%u)",
                                victim->first, victim->second.receivedCount, victim->second.totalChunks,
                                nowMs >= victim->second.createdMs ? (nowMs - victim->second.createdMs) : 0ULL,
                                frameId, isKey ? 1 : 0, evK);
                        }
                    }
                    else
                    {
                        diag->evictedP.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                pending.erase(victim);
            }
        }

        auto& pf = pending[frameId];
        if (pf.receivedMask.empty())
        {
            pf.codecId = static_cast<proto::VideoCodecId>(codecId);
            pf.isKeyFrame = isKey;
            pf.width = width;
            pf.height = height;
            pf.colorFlags = colorFlags;
            pf.captureTimeUs = captureTimeUs;
            pf.totalChunks = totalChunks;
            pf.receivedMask.assign(totalChunks, 0);
            pf.createdMs = nowMs;
            pf.lastChunkMs = nowMs;
            pf.lastNackMs = 0;
            pf.nackAttempts = 0;
        }
        else if (pf.totalChunks != totalChunks)
        {
            // receivedMask is sized from the first packet; a mismatching count would index past it.
            if (diag) diag->invalidChunk.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        return &pf;
    }

    bool EnsurePendingStride(PendingFrameChunks& pf, uint32_t stride)
    {
        if (pf.chunkStride != 0) return pf.chunkStride == stride;
        if (stride == 0 || stride > 32768) return false;
        pf.chunkStride = stride;
        pf.flatBuf.resize(static_cast<size_t>(pf.totalChunks) * pf.chunkStride);
        if (!pf.lastChunkBuf.empty())
        {
            const size_t lastOff = static_cast<size_t>(pf.totalChunks - 1) * pf.chunkStride;
            if (pf.lastChunkBuf.size() > pf.chunkStride)
            {
                pf.flatBuf.resize(lastOff + pf.lastChunkBuf.size());
            }
            memcpy(pf.flatBuf.data() + lastOff, pf.lastChunkBuf.data(), pf.lastChunkBuf.size());
            pf.lastChunkSize = static_cast<uint32_t>(pf.lastChunkBuf.size());
            pf.lastChunkBuf.clear();
            pf.lastChunkBuf.shrink_to_fit();
        }
        return true;
    }

    // Rebuilds the missing data shards of one FEC block once data + parity received >= dataCount.
    void TryRecoverFecBlock(PendingFrameChunks& pf, PendingFrameChunks::FecBlock& blk, ReassemblyDiag* diag)
    {
        if (pf.chunkStride == 0 || pf.frameBytes == 0) return;
        const int k = blk.dataCount;
        const int m = blk.parityCount;
        int missing = 0;
        for (int i = 0; i < k; ++i)
        {
            if (pf.receivedMask[blk.start + i] == 0) ++missing;
        }
        if (missing == 0 || blk.parityReceived < missing) return;

        const size_t stride = pf.chunkStride;
        const size_t fullBytes = static_cast<size_t>(pf.totalChunks) * stride;
        if (pf.flatBuf.size() != fullBytes) return; // an oversized final chunk cannot be a shard

        uint8_t* shards[fec::kMaxBlockShards];
        uint8_t present[fec::kMaxBlockShards];
        for (int i = 0; i < k; ++i)
        {
            shards[i] = pf.flatBuf.data() + static_cast<size_t>(blk.start + i) * stride;
            present[i] = pf.receivedMask[blk.start + i];
        }
        for (int j = 0; j < m; ++j)
        {
            shards[k + j] = blk.parity.data() + static_cast<size_t>(j) * stride;
            present[k + j] = blk.parityMask[j];
        }
        if (!fec::Reconstruct(shards, present, k, m, stride)) return;

        for (int i = 0; i < k; ++i)
        {
            const uint16_t ci = static_cast<uint16_t>(blk.start + i);
            if (pf.receivedMask[ci] != 0) continue;
            pf.receivedMask[ci] = 1;
            pf.receivedCount++;
            if (ci + 1 == pf.totalChunks)
            {
                pf.lastChunkSize = pf.frameBytes - static_cast<uint32_t>((pf.totalChunks - 1) * stride);
            }
        }
        pf.fecRepaired = true;
        if (diag) diag->fecRecoveredChunks.fetch_add(static_cast<uint32_t>(missing), std::memory_order_relaxed);
    }

    bool FinalizePendingFrame(
        std::map<uint32_t, PendingFrameChunks>& pending,
        uint32_t& lastCompletedKeyFrameId,
        uint32_t frameId,
        PendingFrameChunks& pf,
        AssembledVideoFrame& outFrame,
        ReassemblyDiag* diag,
        CompletedFrameRing* completed)
    {
        const size_t finalSize = static_cast<size_t>(pf.totalChunks - 1) * pf.chunkStride + pf.lastChunkSize;
        pf.flatBuf.resize(finalSize);

        outFrame.frameId = frameId;
        outFrame.codecId = pf.codecId;
        outFrame.isKeyFrame = pf.isKeyFrame;
        outFrame.width = pf.width;
        outFrame.height = pf.height;
        outFrame.colorFlags = pf.colorFlags;
        outFrame.captureTimeUs = pf.captureTimeUs;
        outFrame.payload = std::move(pf.flatBuf);

        if (completed) completed->Add(frameId);
        if (diag && pf.fecRepaired) diag->fecRecoveredFrames.fetch_add(1, std::memory_order_relaxed);

        if (outFrame.isKeyFrame)
        {
            if (diag) diag->assembledKey.fetch_add(1, std::memory_order_relaxed);
            lastCompletedKeyFrameId = frameId;
            for (auto it = pending.begin(); it != pending.end();)
            {
                if (it->first < frameId) it = pending.erase(it);
                else ++it;
            }
        }
        else if (diag)
        {
            diag->assembledP.fetch_add(1, std::memory_order_relaxed);
        }
        pending.erase(frameId);
        return true;
    }

    bool TryAssembleVideoChunk(
        std::map<uint32_t, PendingFrameChunks>& pending,
        uint32_t& lastCompletedKeyFrameId,
        const proto::VideoChunkHeader* hdr,
        const uint8_t* dataPtr,
        size_t dataBytes,
        uint64_t nowMs,
        AssembledVideoFrame& outFrame,
        ReassemblyDiag* diag = nullptr,
        CompletedFrameRing* completed = nullptr)
    {
        if (hdr->totalChunks == 0 || hdr->chunkIndex >= hdr->totalChunks)
        {
            if (diag) diag->invalidChunk.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const bool isKey = hdr->isKeyFrame != 0;
        // Only keyframes are sent twice (redundant IDR pass). Suppress an
        // already-completed keyframe; keep inter frames that finish behind a
        // higher id so the decode gate can put them back in order instead of
        // turning packet reordering into a permanent gap.
        if ((isKey && hdr->frameId <= lastCompletedKeyFrameId) || (completed && completed->Contains(hdr->frameId)))
        {
            if (diag) diag->dupChunk.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        if (hdr->totalChunks == 1)
        {
            outFrame.frameId = hdr->frameId;
            outFrame.codecId = static_cast<proto::VideoCodecId>(hdr->codecId);
            outFrame.isKeyFrame = isKey;
            outFrame.width = hdr->width;
            outFrame.height = hdr->height;
            outFrame.colorFlags = hdr->colorFlags;
            outFrame.captureTimeUs = hdr->captureTimeUs;
            outFrame.payload.assign(dataPtr, dataPtr + dataBytes);
            if (completed) completed->Add(hdr->frameId);
            pending.erase(hdr->frameId); // parity may have opened a slot first

            if (isKey)
            {
                if (diag) diag->assembledKey.fetch_add(1, std::memory_order_relaxed);
                lastCompletedKeyFrameId = hdr->frameId;
                for (auto it = pending.begin(); it != pending.end();)
                {
                    if (it->first < hdr->frameId) it = pending.erase(it);
                    else ++it;
                }
            }
            else if (diag)
            {
                diag->assembledP.fetch_add(1, std::memory_order_relaxed);
            }
            return true;
        }

        PendingFrameChunks* pfp = AcquirePendingFrame(
            pending, hdr->frameId, hdr->totalChunks, hdr->codecId, isKey, hdr->width, hdr->height,
            hdr->colorFlags, hdr->captureTimeUs, nowMs, diag);
        if (!pfp) return false;
        auto& pf = *pfp;

        if (pf.receivedMask[hdr->chunkIndex] != 0)
        {
            if (diag) diag->dupChunk.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        pf.lastChunkMs = nowMs;

        const bool isLastChunk = (hdr->chunkIndex + 1 == pf.totalChunks);
        if (!isLastChunk)
        {
            if (dataBytes == 0 || !EnsurePendingStride(pf, static_cast<uint32_t>(std::min<size_t>(dataBytes, 65536))))
            {
                if (diag) diag->invalidChunk.fetch_add(1, std::memory_order_relaxed);
                return false;
            }

            const size_t offset = static_cast<size_t>(hdr->chunkIndex) * pf.chunkStride;
            memcpy(pf.flatBuf.data() + offset, dataPtr, dataBytes);
        }
        else
        {
            if (pf.chunkStride == 0)
            {
                pf.lastChunkBuf.assign(dataPtr, dataPtr + dataBytes);
                pf.lastChunkSize = static_cast<uint32_t>(dataBytes);
            }
            else
            {
                const size_t lastOff = static_cast<size_t>(pf.totalChunks - 1) * pf.chunkStride;
                if (dataBytes > pf.chunkStride)
                {
                    pf.flatBuf.resize(lastOff + dataBytes);
                }
                memcpy(pf.flatBuf.data() + lastOff, dataPtr, dataBytes);
                pf.lastChunkSize = static_cast<uint32_t>(dataBytes);
            }
        }

        pf.receivedMask[hdr->chunkIndex] = 1;
        pf.receivedCount++;

        if (pf.receivedCount != pf.totalChunks && !pf.fecBlocks.empty())
        {
            for (auto& blk : pf.fecBlocks)
            {
                if (hdr->chunkIndex >= blk.start && hdr->chunkIndex < blk.start + blk.dataCount)
                {
                    TryRecoverFecBlock(pf, blk, diag);
                    break;
                }
            }
        }

        if (pf.receivedCount != pf.totalChunks)
        {
            return false;
        }
        return FinalizePendingFrame(pending, lastCompletedKeyFrameId, hdr->frameId, pf, outFrame, diag, completed);
    }

    bool TryAssembleVideoFecChunk(
        std::map<uint32_t, PendingFrameChunks>& pending,
        uint32_t& lastCompletedKeyFrameId,
        const proto::VideoFecHeader* fh,
        const uint8_t* dataPtr,
        size_t dataBytes,
        uint64_t nowMs,
        AssembledVideoFrame& outFrame,
        ReassemblyDiag* diag = nullptr,
        CompletedFrameRing* completed = nullptr)
    {
        const int k = fh->blockDataCount;
        const int m = fh->blockParityCount;
        const size_t stride = fh->shardBytes;
        const size_t total = fh->totalChunks;
        if (total == 0 || !fec::IsValidBlock(k, m) || fh->parityIndex >= m ||
            static_cast<size_t>(fh->blockStart) + static_cast<size_t>(k) > total ||
            stride == 0 || stride > 32768 || dataBytes != stride ||
            fh->frameBytes <= (total - 1) * stride || fh->frameBytes > total * stride)
        {
            if (diag) diag->invalidChunk.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (diag) diag->fecParityRecv.fetch_add(1, std::memory_order_relaxed);

        // Most parity trails a frame whose data all arrived; that is expected, not a duplicate.
        const bool isKey = fh->isKeyFrame != 0;
        if ((isKey && fh->frameId <= lastCompletedKeyFrameId) || (completed && completed->Contains(fh->frameId)))
        {
            return false;
        }

        PendingFrameChunks* pfp = AcquirePendingFrame(
            pending, fh->frameId, fh->totalChunks, fh->codecId, isKey, fh->width, fh->height,
            fh->colorFlags, fh->captureTimeUs, nowMs, diag);
        if (!pfp) return false;
        auto& pf = *pfp;
        if (!EnsurePendingStride(pf, static_cast<uint32_t>(stride)) ||
            (pf.frameBytes != 0 && pf.frameBytes != fh->frameBytes))
        {
            if (diag) diag->invalidChunk.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        pf.frameBytes = fh->frameBytes;

        PendingFrameChunks::FecBlock* blk = nullptr;
        for (auto& b : pf.fecBlocks)
        {
            if (b.start == fh->blockStart)
            {
                blk = &b;
                break;
            }
        }
        if (!blk)
        {
            pf.fecBlocks.emplace_back();
            blk = &pf.fecBlocks.back();
            blk->start = fh->blockStart;
            blk->dataCount = static_cast<uint8_t>(k);
            blk->parityCount = static_cast<uint8_t>(m);
            blk->parityMask.assign(static_cast<size_t>(m), 0);
            blk->parity.assign(static_cast<size_t>(m) * stride, 0);
        }
        else if (blk->dataCount != k || blk->parityCount != m)
        {
            if (diag) diag->invalidChunk.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (blk->parityMask[fh->parityIndex] != 0)
        {
            if (diag) diag->dupChunk.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        memcpy(blk->parity.data() + static_cast<size_t>(fh->parityIndex) * stride, dataPtr, stride);
        blk->parityMask[fh->parityIndex] = 1;
        blk->parityReceived++;
        pf.lastChunkMs = nowMs;

        TryRecoverFecBlock(pf, *blk, diag);
        if (pf.receivedCount != pf.totalChunks)
        {
            return false;
        }
        return FinalizePendingFrame(pending, lastCompletedKeyFrameId, fh->frameId, pf, outFrame, diag, completed);
    }

    struct PendingUdpAction
    {
        proto::AppPacketType type = proto::AppPacketType::InputKey;
        std::vector<uint8_t> payload;
        uint64_t firstSendUs = 0;
        uint64_t nextSendUs = 0;
        int copiesSent = 0;
    };

    // Extra copies of a must-execute action on raw UDP (no KCP), relative to the first send.
    constexpr uint64_t kUdpActionRetxOffsetsUs[] = {4000ULL, 15000ULL, 45000ULL, 120000ULL};

    struct EmbeddedClientContext
    {
        OsmiumTransport* transport = nullptr;
        std::atomic<OsmiumTransport*> audioTransport{nullptr};
        std::mutex audioAttachMutex;
        std::atomic<bool> audioMuted{false};
        OsmiumClientConfig config{};
        std::string preferredDecoderGpuId;
        OsmiumClientCallbacks callbacks{};

        ClientVideoDecoder decoder;
        ClientAudioPlayer audioPlayer;
        ClientMicCapture micCapture;

        std::atomic<bool> stopFlag{false};
        std::atomic<bool> remoteEnded{false};

        std::mutex queueMutex;
        std::condition_variable queueCv;
        std::deque<AssembledVideoFrame> frameQueue;
        SessionVideoDecodeGate decodeGate;

        std::atomic<uint32_t> actionSeqCounter{1};
        std::mutex retxMutex;
        std::deque<PendingUdpAction> udpRetxQueue;

        // Keys/buttons this client has sent down; mirrored to the host in InputStateSync snapshots.
        std::mutex inputStateMutex;
        uint8_t heldMouseButtons = 0;
        uint8_t heldKeys[32] = {};
        uint16_t heldKeyScan[256] = {};
        uint8_t heldKeyExt[256] = {};
        uint64_t nextInputSyncMs = 0;
        uint8_t inputSyncBurst = 0;
        std::atomic<bool> hasLastAbsMouse{false};
        std::atomic<float> lastAbsMouseX{0.5f};
        std::atomic<float> lastAbsMouseY{0.5f};

        std::atomic<uint32_t> receivedFrames{0};
        std::atomic<uint32_t> droppedFrames{0};
        std::atomic<uint64_t> bytesRecvWindow{0};
        std::atomic<uint32_t> micSeqCounter{1};

        ReassemblyDiag reasmDiag;
        std::atomic<uint64_t> videoChunksRecv{0};
        std::atomic<uint64_t> videoKeyChunksRecv{0};
        std::atomic<uint32_t> lastVideoChunkFrameId{0};
        std::atomic<uint16_t> lastVideoChunkTotal{0};
        std::atomic<uint32_t> lastKeyChunkFrameId{0};
        std::atomic<uint16_t> lastKeyChunkTotal{0};
        std::atomic<uint32_t> reasmStalePurgedP{0};
        std::atomic<uint32_t> reasmStalePurgedKey{0};
        std::atomic<uint32_t> pendingSizeNow{0};
        std::atomic<uint32_t> gateQueueDropped{0};
        std::atomic<uint32_t> gateSelectDropped{0};
        std::atomic<uint32_t> idrReqSent{0};
        std::atomic<uint32_t> keyNackSent{0};
        std::atomic<uint64_t> activeKeyNackUntilMs{0};
        std::atomic<uint32_t> decodeOkCount{0};
        std::atomic<uint32_t> decodeFailCount{0};
        std::atomic<uint64_t> lastRecvAnyPktMs{0};
        std::atomic<uint64_t> lastRecvVideoChunkMs{0};
        std::atomic<uint64_t> lastRenderOkMs{0};
        std::atomic<uint64_t> pongRecvCount{0};
        std::atomic<uint64_t> statusJsonRecvCount{0};

        std::atomic<int32_t> nativeWidth{0};
        std::atomic<int32_t> nativeHeight{0};
        std::atomic<int32_t> activeDisplayIndex{0};
        std::atomic<int32_t> mouseMode{0};
        std::atomic<int32_t> virtualMouseEngaged{0};
        std::atomic<int32_t> enableHdr{0};
        std::atomic<int32_t> enableYuv444{0};

        SDL_Gamepad* gamepads[4]{};
        SDL_JoystickID gamepadIds[4]{};

        std::mutex callbackMutex;
        std::condition_variable callbackCv;
        bool hasPendingStatusJson = false;
        std::string pendingStatusJson;
        std::deque<std::vector<uint8_t>> pendingAuxData;

        std::thread recvThread;
        std::thread audioRecvThread;
        std::thread renderThread;
        std::thread callbackThread;
    };

    void ParseStatusHintFields(EmbeddedClientContext* c, const std::string& json)
    {
        auto extractInt = [&](const char* key, int32_t& outVal)
        {
            std::string pat = std::string("\"") + key + "\":";
            size_t p = json.find(pat);
            if (p == std::string::npos) return;
            p += pat.size();
            outVal = atoi(json.c_str() + p);
        };
        auto extractBool = [&](const char* key, int32_t& outVal)
        {
            std::string pat = std::string("\"") + key + "\":";
            size_t p = json.find(pat);
            if (p == std::string::npos) return;
            p += pat.size();
            outVal = (json.compare(p, 4, "true") == 0) ? 1 : 0;
        };

        int32_t nw = 0, nh = 0, ad = 0, mm = 0, vm = 0, hdr = 0, y444 = 0;
        extractInt("nativeWidth", nw);
        extractInt("nativeHeight", nh);
        extractInt("activeDisplayIndex", ad);
        extractInt("mouseMode", mm);
        extractBool("virtualMouseEngaged", vm);
        extractBool("hdr", hdr);
        extractBool("yuv444", y444);

        if (nw > 0) c->nativeWidth.store(nw);
        if (nh > 0) c->nativeHeight.store(nh);
        c->activeDisplayIndex.store(ad);
        c->mouseMode.store(mm);
        c->virtualMouseEngaged.store(vm);
        c->enableHdr.store(hdr);
        c->enableYuv444.store(y444);
    }

    void SendReliableIdrRequest(OsmiumTransport* transport)
    {
        if (!transport) return;
        proto::AppPacketHeader idrReq{};
        transport->SendEncrypted(proto::AppPacketType::VideoIdrRequest, &idrReq, sizeof(idrReq));
        if (!transport->IsKcpActive() &&
            transport->GetTransportRoute() != static_cast<int32_t>(TransportRoute::CloudRelay))
        {
            transport->SendEncrypted(proto::AppPacketType::VideoIdrRequest, &idrReq, sizeof(idrReq));
        }
    }

    bool SendKeyframeNacksIfNeeded(
        OsmiumTransport* transport,
        std::map<uint32_t, PendingFrameChunks>& pending,
        uint32_t maxSeenFrameId,
        uint64_t nowMs,
        uint64_t rttMs,
        std::atomic<uint32_t>* nackSentCounter = nullptr,
        std::atomic<uint64_t>* activeKeyNackUntilMs = nullptr)
    {
        if (!transport ||
            transport->GetTransportRoute() == static_cast<int32_t>(TransportRoute::CloudRelay))
        {
            return false;
        }
        const uint64_t reorderTriggerMs = std::clamp<uint64_t>(rttMs / 6ULL + 15ULL, 20ULL, 45ULL);
        const uint64_t stallTriggerMs = std::clamp<uint64_t>(rttMs / 3ULL + 50ULL, 70ULL, 160ULL);
        const uint64_t nackRetryMs = std::clamp<uint64_t>(rttMs + 60ULL, 100ULL, 350ULL);
        bool sentAny = false;

        for (auto it = pending.rbegin(); it != pending.rend(); ++it)
        {
            auto& pf = it->second;
            if (!pf.isKeyFrame || pf.totalChunks < 2 || pf.receivedCount >= pf.totalChunks) continue;
            // The key stale timeout (rtt*4+350ms) is the real bound; 5 rounds still fit inside it
            // and are needed to finish a keyframe on 20-35% loss paths.
            if (pf.nackAttempts >= 5) break;
            const uint64_t idleMs = (nowMs >= pf.lastChunkMs) ? (nowMs - pf.lastChunkMs) : 0ULL;
            const bool newerFrameArrived = (maxSeenFrameId > it->first);
            const bool ready = (newerFrameArrived && idleMs >= reorderTriggerMs) || (idleMs >= stallTriggerMs);
            if (!ready) break;
            if (pf.lastNackMs != 0 && nowMs >= pf.lastNackMs && (nowMs - pf.lastNackMs) < nackRetryMs) break;

            proto::VideoKeyChunkNackPayload nack{};
            nack.frameId = it->first;
            nack.totalChunks = pf.totalChunks;
            uint16_t count = 0;
            for (uint16_t ci = 0; ci < pf.totalChunks && count < proto::kMaxNackChunksPerPacket; ++ci)
            {
                if (ci < pf.receivedMask.size() && pf.receivedMask[ci] == 0)
                {
                    nack.missingIndices[count++] = ci;
                }
            }
            if (count > 0)
            {
                nack.missingCount = count;
                const size_t pktSize =
                    proto::kVideoKeyChunkNackHeaderSize + static_cast<size_t>(count) * sizeof(uint16_t);
                transport->SendEncrypted(proto::AppPacketType::VideoKeyChunkNack, &nack, pktSize);
                pf.lastNackMs = nowMs;
                pf.nackAttempts++;
                if (nackSentCounter) nackSentCounter->fetch_add(1, std::memory_order_relaxed);
                // Hold off competing VideoIdrRequest only on the first NACK round-trip so legacy hosts
                // that ignore NACK packets still fall back to VideoIdrRequest promptly.
                if (activeKeyNackUntilMs && pf.nackAttempts == 1)
                {
                    activeKeyNackUntilMs->store(
                        nowMs + std::clamp<uint64_t>(rttMs + 220ULL, 260ULL, 650ULL),
                        std::memory_order_relaxed);
                }
                sentAny = true;
            }
            break;
        }
        return sentAny;
    }

    void EmbeddedClientCallbackLoop(EmbeddedClientContext* ctx)
    {
        while (!ctx->stopFlag.load(std::memory_order_acquire))
        {
            std::string statusJson;
            bool hasStatus = false;
            std::vector<uint8_t> auxPkt;
            bool hasAux = false;

            {
                std::unique_lock<std::mutex> lock(ctx->callbackMutex);
                ctx->callbackCv.wait(lock, [ctx]
                {
                    return ctx->stopFlag.load(std::memory_order_acquire) ||
                        ctx->hasPendingStatusJson ||
                        !ctx->pendingAuxData.empty();
                });
                if (ctx->stopFlag.load(std::memory_order_acquire)) break;

                if (ctx->hasPendingStatusJson)
                {
                    statusJson = std::move(ctx->pendingStatusJson);
                    ctx->pendingStatusJson.clear();
                    ctx->hasPendingStatusJson = false;
                    hasStatus = true;
                }
                else if (!ctx->pendingAuxData.empty())
                {
                    auxPkt = std::move(ctx->pendingAuxData.front());
                    ctx->pendingAuxData.pop_front();
                    hasAux = true;
                }
            }

            if (hasStatus && ctx->callbacks.onStatusJson)
            {
                ctx->callbacks.onStatusJson(statusJson.c_str());
            }
            if (hasAux && ctx->callbacks.onAuxData && !auxPkt.empty())
            {
                ctx->callbacks.onAuxData(auxPkt.data(), static_cast<int32_t>(auxPkt.size()));
            }
        }
    }

    bool FlushPendingUdpActions(EmbeddedClientContext* ctx);
    void MaybeSendInputStateSync(EmbeddedClientContext* ctx, uint64_t nowMs);

    void EmbeddedClientRecvLoop(EmbeddedClientContext* ctx)
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        std::map<uint32_t, PendingFrameChunks> pending;
        CompletedFrameRing completedFrames;
        uint32_t lastCompletedKeyFrameId = 0;
        uint32_t maxSeenFrameId = 0;
        uint64_t lastStalePurgeMs = NowMillis();
        uint64_t lastKeyNackCheckMs = lastStalePurgeMs;
        uint64_t lastStaleKeyLogMs = 0;
        uint64_t lastPingMs = 0;
        uint64_t lastReportedRttSeq = 0;
        std::vector<uint8_t> plain;

        while (!ctx->stopFlag.load())
        {
            uint64_t preNowMs = NowMillis();
            if (preNowMs - lastPingMs >= 250ULL)
            {
                lastPingMs = preNowMs;
                const uint32_t lossX100 = ctx->transport->GetRecentLossPercentX100();
                const uint8_t lossSteps = static_cast<uint8_t>(std::min<uint32_t>(63U, (lossX100 + 19U) / 20U));
                const uint64_t curRttSeq = ctx->transport->GetRttSampleSeq();
                const bool freshRtt = (curRttSeq != lastReportedRttSeq);
                if (freshRtt) lastReportedRttSeq = curRttSeq;
                proto::PingPongPayload ping{};
                if (freshRtt || lossSteps > 0)
                {
                    ping.hdr.flags = proto::kPingFlagHasTelemetry | static_cast<uint8_t>(lossSteps << 1);
                    ping.hdr.reserved = freshRtt
                                            ? static_cast<uint16_t>(std::min<uint32_t>(65535U, ctx->transport->GetLastRttMs()))
                                            : 0U;
                }
                ping.timestampUs = NowMicros();
                ctx->transport->SendEncrypted(proto::AppPacketType::Ping, &ping, sizeof(ping));
            }

            int r = ctx->transport->ReceiveEncrypted(plain, 8);
            if (r < 0)
            {
                ctx->remoteEnded.store(true);
                ctx->queueCv.notify_all();
                break;
            }
            uint64_t nowMs = NowMillis();
            // Input reliability runs here too: the render loop can stall in decode/present.
            FlushPendingUdpActions(ctx);
            MaybeSendInputStateSync(ctx, nowMs);
            if (!pending.empty() && (nowMs - lastKeyNackCheckMs) >= 15ULL)
            {
                lastKeyNackCheckMs = nowMs;
                SendKeyframeNacksIfNeeded(
                    ctx->transport,
                    pending,
                    maxSeenFrameId,
                    nowMs,
                    ctx->transport->GetLastRttMs(),
                    &ctx->keyNackSent,
                    &ctx->activeKeyNackUntilMs);
            }
            if (!pending.empty() && (nowMs - lastStalePurgeMs) >= 40)
            {
                lastStalePurgeMs = nowMs;
                const uint64_t rtt = ctx->transport->GetLastRttMs();
                const bool isRelay =
                    (ctx->transport->GetTransportRoute() == static_cast<int32_t>(TransportRoute::CloudRelay));
                const uint64_t pStaleTimeoutMs = std::clamp<uint64_t>(rtt * 3ULL + 100ULL, 150ULL, 650ULL);
                const uint64_t keyStaleTimeoutMs =
                    isRelay ? pStaleTimeoutMs : std::clamp<uint64_t>(rtt * 4ULL + 350ULL, 500ULL, 1400ULL);
                bool purged = false;
                for (auto it = pending.begin(); it != pending.end();)
                {
                    const uint64_t itemTimeoutMs = it->second.isKeyFrame ? keyStaleTimeoutMs : pStaleTimeoutMs;
                    if (nowMs - it->second.createdMs > itemTimeoutMs)
                    {
                        if (it->second.isKeyFrame)
                        {
                            const uint32_t spK = ctx->reasmStalePurgedKey.fetch_add(1, std::memory_order_relaxed) + 1;
                            if (spK <= 5 || (nowMs - lastStaleKeyLogMs) >= 2000ULL)
                            {
                                lastStaleKeyLogMs = nowMs;
                                OSM_LOG_WARN(
                                    "Client reasm stale-purged IN-FLIGHT KEYFRAME frameId=%u (%u/%u chunks, nacks=%u, age=%llums, timeout=%llums, rtt=%llums, pending=%zu, spK=%u)",
                                    it->first, it->second.receivedCount, it->second.totalChunks,
                                    static_cast<unsigned>(it->second.nackAttempts),
                                    nowMs - it->second.createdMs, itemTimeoutMs, rtt, pending.size(), spK);
                            }
                        }
                        else
                        {
                            ctx->reasmStalePurgedP.fetch_add(1, std::memory_order_relaxed);
                        }
                        it = pending.erase(it);
                        purged = true;
                    }
                    else
                    {
                        ++it;
                    }
                }
                ctx->pendingSizeNow.store(static_cast<uint32_t>(pending.size()), std::memory_order_relaxed);
                if (purged)
                {
                    ctx->droppedFrames.fetch_add(1);
                }
            }
            if (r == 0 || plain.size() < sizeof(proto::AppPacketHeader)) continue;

            // Drain up to 32 immediately available packets per burst with zero select()/clock syscalls.
            bool ended = false;
            for (int burst = 0; burst < 32 && !ctx->stopFlag.load(); ++burst)
            {
                if (burst > 0)
                {
                    r = ctx->transport->ReceiveEncrypted(plain, 0);
                    if (r < 0)
                    {
                        ctx->remoteEnded.store(true);
                        ctx->queueCv.notify_all();
                        ended = true;
                        break;
                    }
                    if (r == 0 || plain.size() < sizeof(proto::AppPacketHeader)) break;
                }

                ctx->lastRecvAnyPktMs.store(nowMs, std::memory_order_relaxed);
                ctx->bytesRecvWindow.fetch_add(plain.size());
                auto type = static_cast<proto::AppPacketType>(plain[0]);

                const bool isVideoData =
                    (type == proto::AppPacketType::VideoChunk && plain.size() > sizeof(proto::VideoChunkHeader));
                const bool isVideoParity =
                    (type == proto::AppPacketType::VideoFecChunk && plain.size() > sizeof(proto::VideoFecHeader));
                if (isVideoData || isVideoParity)
                {
                    AssembledVideoFrame frame;
                    bool assembled = false;
                    ctx->lastRecvVideoChunkMs.store(nowMs, std::memory_order_relaxed);
                    if (isVideoData)
                    {
                        const auto* hdr = reinterpret_cast<const proto::VideoChunkHeader*>(plain.data());
                        if (hdr->frameId > maxSeenFrameId) maxSeenFrameId = hdr->frameId;
                        ctx->videoChunksRecv.fetch_add(1, std::memory_order_relaxed);
                        ctx->lastVideoChunkFrameId.store(hdr->frameId, std::memory_order_relaxed);
                        ctx->lastVideoChunkTotal.store(hdr->totalChunks, std::memory_order_relaxed);
                        if (hdr->isKeyFrame != 0)
                        {
                            ctx->videoKeyChunksRecv.fetch_add(1, std::memory_order_relaxed);
                            ctx->lastKeyChunkFrameId.store(hdr->frameId, std::memory_order_relaxed);
                            ctx->lastKeyChunkTotal.store(hdr->totalChunks, std::memory_order_relaxed);
                        }
                        assembled = TryAssembleVideoChunk(
                            pending,
                            lastCompletedKeyFrameId,
                            hdr,
                            plain.data() + sizeof(proto::VideoChunkHeader),
                            plain.size() - sizeof(proto::VideoChunkHeader),
                            nowMs,
                            frame,
                            &ctx->reasmDiag,
                            &completedFrames);
                    }
                    else
                    {
                        const auto* fh = reinterpret_cast<const proto::VideoFecHeader*>(plain.data());
                        if (fh->frameId > maxSeenFrameId) maxSeenFrameId = fh->frameId;
                        assembled = TryAssembleVideoFecChunk(
                            pending,
                            lastCompletedKeyFrameId,
                            fh,
                            plain.data() + sizeof(proto::VideoFecHeader),
                            plain.size() - sizeof(proto::VideoFecHeader),
                            nowMs,
                            frame,
                            &ctx->reasmDiag,
                            &completedFrames);
                    }
                    if (assembled)
                    {
                        ctx->receivedFrames.fetch_add(1);
                        uint32_t queueDropped;
                        {
                            std::lock_guard<std::mutex> ql(ctx->queueMutex);
                            queueDropped = ctx->decodeGate.Enqueue(ctx->frameQueue, std::move(frame));
                        }
                        if (queueDropped)
                        {
                            ctx->gateQueueDropped.fetch_add(queueDropped, std::memory_order_relaxed);
                            ctx->droppedFrames.fetch_add(queueDropped);
                        }
                        ctx->queueCv.notify_one();
                    }
                    ctx->pendingSizeNow.store(static_cast<uint32_t>(pending.size()), std::memory_order_relaxed);
                }
                else if (type == proto::AppPacketType::HostStatusJson && plain.size() > sizeof(proto::AppPacketHeader))
                {
                    ctx->statusJsonRecvCount.fetch_add(1, std::memory_order_relaxed);
                    std::string json(
                        reinterpret_cast<const char*>(plain.data() + sizeof(proto::AppPacketHeader)),
                        plain.size() - sizeof(proto::AppPacketHeader));
                    ParseStatusHintFields(ctx, json);
                    if (ctx->callbacks.onStatusJson)
                    {
                        {
                            std::lock_guard<std::mutex> lock(ctx->callbackMutex);
                            ctx->pendingStatusJson = std::move(json);
                            ctx->hasPendingStatusJson = true;
                        }
                        ctx->callbackCv.notify_one();
                    }
                }
                else if (type == proto::AppPacketType::Pong && plain.size() >= sizeof(proto::PingPongPayload))
                {
                    ctx->pongRecvCount.fetch_add(1, std::memory_order_relaxed);
                    const auto* pong = reinterpret_cast<const proto::PingPongPayload*>(plain.data());
                    const uint64_t nowUs = NowMicros();
                    if (nowUs >= pong->timestampUs)
                    {
                        const uint64_t rttUs = nowUs - pong->timestampUs;
                        ctx->transport->RecordRttMs(static_cast<uint32_t>(rttUs / 1000ULL));
                        if (pong->hostTimeUs > 0)
                        {
                            const int64_t midClientUs = static_cast<int64_t>(pong->timestampUs + (rttUs / 2ULL));
                            ctx->audioPlayer.RecordClockOffset(
                                midClientUs - static_cast<int64_t>(pong->hostTimeUs),
                                static_cast<uint32_t>(std::min<uint64_t>(rttUs, UINT32_MAX)));
                        }
                    }
                }
                else if (type == proto::AppPacketType::AuxData && plain.size() > sizeof(proto::AppPacketHeader))
                {
                    if (ctx->callbacks.onAuxData)
                    {
                        {
                            std::lock_guard<std::mutex> lock(ctx->callbackMutex);
                            if (ctx->pendingAuxData.size() >= 128)
                            {
                                ctx->pendingAuxData.pop_front();
                            }
                            ctx->pendingAuxData.emplace_back(
                                plain.data() + sizeof(proto::AppPacketHeader),
                                plain.data() + plain.size());
                        }
                        ctx->callbackCv.notify_one();
                    }
                }
                else if (type == proto::AppPacketType::Disconnect)
                {
                    ctx->remoteEnded.store(true);
                    ctx->queueCv.notify_all();
                    ended = true;
                    break;
                }
            }
            if (ended) break;
        }
    }

    void EmbeddedClientAudioRecvLoop(EmbeddedClientContext* ctx, OsmiumTransport* audioTransport)
    {
        if (!ctx || !audioTransport) return;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
        std::vector<uint8_t> plain;
        uint64_t lastAudioPingMs = 0;

        while (!ctx->stopFlag.load(std::memory_order_acquire))
        {
            if (ctx->audioTransport.load(std::memory_order_acquire) != audioTransport) break;

            const uint64_t preNowMs = NowMillis();
            if (preNowMs - lastAudioPingMs >= 300ULL)
            {
                lastAudioPingMs = preNowMs;
                uint16_t lossPermille = 0, jitterMs = 0, bufferMs = 0;
                ctx->audioPlayer.GetAudioTelemetry(lossPermille, jitterMs, bufferMs);

                proto::AudioPingPongPayload ping{};
                ping.hdr.flags = proto::kAudioPingFlagHasTelemetry;
                ping.hdr.reserved = jitterMs;
                ping.clientTimeUs = NowMicros();
                ping.hostTimeUs = 0;
                ping.audioLossPermille = lossPermille;
                ping.playoutBufferMs = bufferMs;
                audioTransport->SendEncrypted(proto::AppPacketType::AudioPing, &ping, sizeof(ping));
            }

            int r = audioTransport->ReceiveEncrypted(plain, 15);
            if (r < 0)
            {
                // Independent audio channel failure NEVER impacts the video session!
                OSM_LOG_WARN("Client independent audio channel ended; video session remains unaffected");
                break;
            }
            if (r == 0 || plain.size() < sizeof(proto::AppPacketHeader)) continue;

            for (int burst = 0; burst < 16 && !ctx->stopFlag.load(std::memory_order_acquire); ++burst)
            {
                if (burst > 0)
                {
                    r = audioTransport->ReceiveEncrypted(plain, 0);
                    if (r <= 0 || plain.size() < sizeof(proto::AppPacketHeader)) break;
                }

                auto type = static_cast<proto::AppPacketType>(plain[0]);
                if (type == proto::AppPacketType::AudioFrame && plain.size() >= sizeof(proto::AudioFrameHeader))
                {
                    const auto* hdr = reinterpret_cast<const proto::AudioFrameHeader*>(plain.data());
                    const size_t primaryEnd = sizeof(proto::AudioFrameHeader) + hdr->payloadBytes;
                    if (plain.size() >= primaryEnd)
                    {
                        const uint8_t* redPtr = nullptr;
                        int redLen = 0;
                        if ((hdr->hdr.flags & proto::kAudioFlagHasPrevRedundant) != 0 &&
                            hdr->redundantBytes > 0 &&
                            plain.size() >= primaryEnd + hdr->redundantBytes)
                        {
                            redPtr = plain.data() + primaryEnd;
                            redLen = hdr->redundantBytes;
                        }
                        ctx->audioPlayer.PushOpusFrame(
                            plain.data() + sizeof(proto::AudioFrameHeader),
                            hdr->payloadBytes,
                            hdr->sampleRate,
                            hdr->channels,
                            hdr->sampleCount,
                            hdr->sequence,
                            hdr->captureTimeUs,
                            hdr->hdr.flags,
                            redPtr,
                            redLen);
                    }
                }
                else if (type == proto::AppPacketType::AudioPong && plain.size() >= sizeof(proto::AudioPingPongPayload))
                {
                    const auto* pong = reinterpret_cast<const proto::AudioPingPongPayload*>(plain.data());
                    const uint64_t nowUs = NowMicros();
                    if (nowUs >= pong->clientTimeUs)
                    {
                        const uint64_t rttUs = nowUs - pong->clientTimeUs;
                        audioTransport->RecordRttMs(static_cast<uint32_t>(rttUs / 1000ULL));
                        if (pong->hostTimeUs > 0)
                        {
                            const int64_t midClientUs = static_cast<int64_t>(pong->clientTimeUs + (rttUs / 2ULL));
                            ctx->audioPlayer.RecordClockOffset(
                                midClientUs - static_cast<int64_t>(pong->hostTimeUs),
                                static_cast<uint32_t>(std::min<uint64_t>(rttUs, UINT32_MAX)));
                        }
                    }
                }
                else if (type == proto::AppPacketType::Disconnect)
                {
                    return;
                }
            }
        }
    }

    uint16_t AllocateActionSeq(EmbeddedClientContext* ctx)
    {
        uint32_t v = ctx->actionSeqCounter.fetch_add(1, std::memory_order_relaxed);
        uint16_t s = static_cast<uint16_t>(v & 0xFFFFU);
        if (s == 0)
        {
            v = ctx->actionSeqCounter.fetch_add(1, std::memory_order_relaxed);
            s = static_cast<uint16_t>(v & 0xFFFFU);
            if (s == 0) s = 1;
        }
        return s;
    }

    void SendMustExecuteAction(EmbeddedClientContext* ctx, proto::AppPacketType type, void* payload, size_t payloadLen)
    {
        if (!ctx || !ctx->transport || !payload || payloadLen < sizeof(proto::AppPacketHeader)) return;

        auto* hdr = reinterpret_cast<proto::AppPacketHeader*>(payload);
        hdr->flags |= proto::kAppFlagHasActionSeq;
        hdr->reserved = AllocateActionSeq(ctx);

        ctx->transport->SendEncrypted(type, payload, payloadLen);

        if (!ctx->transport->IsKcpActive() &&
            ctx->transport->GetTransportRoute() != static_cast<int32_t>(TransportRoute::CloudRelay))
        {
            PendingUdpAction item;
            item.type = type;
            item.payload.assign(reinterpret_cast<const uint8_t*>(payload),
                                reinterpret_cast<const uint8_t*>(payload) + payloadLen);
            item.firstSendUs = NowMicros();
            item.nextSendUs = item.firstSendUs + kUdpActionRetxOffsetsUs[0];
            {
                std::lock_guard<std::mutex> rl(ctx->retxMutex);
                if (ctx->udpRetxQueue.size() >= 96)
                {
                    ctx->udpRetxQueue.pop_front();
                }
                ctx->udpRetxQueue.push_back(std::move(item));
            }
            ctx->queueCv.notify_one();
        }
    }

    bool FlushPendingUdpActions(EmbeddedClientContext* ctx)
    {
        if (!ctx || !ctx->transport) return false;
        const uint64_t nowUs = NowMicros();
        std::vector<PendingUdpAction> toSend;
        bool hasMore = false;
        {
            std::lock_guard<std::mutex> rl(ctx->retxMutex);
            for (auto it = ctx->udpRetxQueue.begin(); it != ctx->udpRetxQueue.end();)
            {
                if (nowUs >= it->nextSendUs)
                {
                    PendingUdpAction copy;
                    copy.type = it->type;
                    copy.payload = it->payload;
                    toSend.push_back(std::move(copy));
                    it->copiesSent++;
                    if (it->copiesSent >= static_cast<int>(std::size(kUdpActionRetxOffsetsUs)))
                    {
                        it = ctx->udpRetxQueue.erase(it);
                        continue;
                    }
                    it->nextSendUs = it->firstSendUs + kUdpActionRetxOffsetsUs[it->copiesSent];
                }
                ++it;
            }
            hasMore = !ctx->udpRetxQueue.empty();
        }
        for (const auto& pkt : toSend)
        {
            ctx->transport->SendEncrypted(pkt.type, pkt.payload.data(), pkt.payload.size());
        }
        return hasMore;
    }

    // Caller holds inputStateMutex. Two quick snapshots follow every release so a lost or
    // KCP-delayed up is repaired within ~40-150 ms.
    void ScheduleInputSyncBurstLocked(EmbeddedClientContext* ctx)
    {
        ctx->inputSyncBurst = 2;
        ctx->nextInputSyncMs = std::min(ctx->nextInputSyncMs, NowMillis() + 40ULL);
    }

    void MaybeSendInputStateSync(EmbeddedClientContext* ctx, uint64_t nowMs)
    {
        if (!ctx || !ctx->transport || (ctx->transport->GetPeerCaps() & proto::kPeerCapInputStateSync) == 0) return;
        proto::InputStateSyncPayload sync{};
        {
            std::lock_guard<std::mutex> il(ctx->inputStateMutex);
            if (nowMs < ctx->nextInputSyncMs) return;
            bool anyHeld = ctx->heldMouseButtons != 0;
            for (uint8_t b : ctx->heldKeys) anyHeld = anyHeld || b != 0;
            uint64_t intervalMs = anyHeld ? 250ULL : 1000ULL;
            if (ctx->inputSyncBurst > 0 && --ctx->inputSyncBurst > 0) intervalMs = 110ULL;
            ctx->nextInputSyncMs = nowMs + intervalMs;

            // Every key/button action allocates its sequence under inputStateMutex, so the held
            // state below reflects exactly the actions up to this sequence.
            sync.lastActionSeq = static_cast<uint16_t>((ctx->actionSeqCounter.load(std::memory_order_relaxed) - 1U) &
                0xFFFFU);
            sync.mouseButtons = ctx->heldMouseButtons;
            memcpy(sync.heldKeys, ctx->heldKeys, sizeof(sync.heldKeys));
        }
        ctx->transport->SendEncrypted(proto::AppPacketType::InputStateSync, &sync, sizeof(sync));
    }

    void EmbeddedClientRenderLoop(EmbeddedClientContext* ctx)
    {
        ScopedHighResTimer hiResTimer;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        OsmiumClientStats stats{};
        stats.transportRoute = ctx->transport->GetTransportRoute();
        stats.localPort = static_cast<int32_t>(ctx->transport->GetLocalPort());
        CopyStringSafe(stats.peerEndpoint, sizeof(stats.peerEndpoint), ctx->transport->GetActiveEndpointString());
        CopyStringSafe(stats.localEndpoint, sizeof(stats.localEndpoint), ctx->transport->GetLocalEndpointString());

        uint32_t decodedTotal = 0;
        uint32_t renderedWindow = 0;
        double avgDecodeMs = 0.0;
        bool firedStarted = false;
        bool hasRenderedFirstFrame = false;
        uint64_t lastIdrReqMs = 0;
        uint64_t lastBacklogIdrMs = 0;
        uint64_t backlogSinceMs = 0;
        uint32_t idrRetryCount = 0;
        uint64_t lastStatsMs = NowMillis();
        uint64_t lastDiagMs = lastStatsMs;
        uint64_t lastWaitKeyLogMs = 0;
        uint32_t diagPrevDecoded = 0;
        bool prevGateWaiting = true;

        auto requestIdrBackoff = [&](uint64_t curMs, uint64_t curRttMs)
        {
            if (hasRenderedFirstFrame && curMs < ctx->activeKeyNackUntilMs.load(std::memory_order_relaxed))
            {
                return;
            }
            uint64_t gapMs = 0;
            if (!hasRenderedFirstFrame)
            {
                const uint64_t initGap = std::clamp<uint64_t>(curRttMs + 90ULL, 140ULL, 600ULL);
                gapMs = (idrRetryCount == 0) ? initGap : std::min<uint64_t>(initGap * 2ULL, 900ULL);
            }
            else
            {
                const uint64_t minRttGap = std::clamp<uint64_t>(curRttMs + 140ULL, 220ULL, 900ULL);
                gapMs = (idrRetryCount == 0)
                            ? minRttGap
                            : (idrRetryCount == 1
                                   ? std::max<uint64_t>(450ULL, minRttGap + 200ULL)
                                   : std::max<uint64_t>(850ULL, minRttGap * 2ULL));
            }
            if (lastIdrReqMs == 0 || (curMs - lastIdrReqMs) >= gapMs)
            {
                lastIdrReqMs = curMs;
                idrRetryCount++;
                ctx->idrReqSent.fetch_add(1, std::memory_order_relaxed);
                SendReliableIdrRequest(ctx->transport);
            }
        };

        ctx->idrReqSent.fetch_add(1, std::memory_order_relaxed);
        SendReliableIdrRequest(ctx->transport);

        while (!ctx->stopFlag.load() && !ctx->remoteEnded.load())
        {
            bool hasPendingRetx = FlushPendingUdpActions(ctx);

            uint64_t nowMs = NowMillis();
            const uint64_t rttMs = ctx->transport->GetLastRttMs();
            const uint64_t reorderGraceMs = std::clamp<uint64_t>(rttMs / 2ULL + 25ULL, 25ULL, 140ULL);

            AssembledVideoFrame nextFrame;
            bool hasFrame = false;
            bool gateWaiting = false;
            uint32_t gateLastFed = 0;
            uint32_t headFrameId = 0;
            bool headIsKey = false;
            size_t queuedAfterPop = 0;
            uint64_t queueSpanMs = 0;
            {
                std::unique_lock<std::mutex> ql(ctx->queueMutex);
                if (ctx->frameQueue.empty())
                {
                    ctx->queueCv.wait_for(ql, std::chrono::milliseconds(hasPendingRetx ? 3 : 8));
                }
                uint32_t gateDropped = 0;
                hasFrame = ctx->decodeGate.SelectNext(
                    ctx->frameQueue, NowMillis(), gateDropped, nextFrame, reorderGraceMs);
                queuedAfterPop = ctx->frameQueue.size();
                gateWaiting = ctx->decodeGate.waitingForKeyframe;
                gateLastFed = ctx->decodeGate.LastFedFrameId();
                if (!ctx->frameQueue.empty())
                {
                    headFrameId = ctx->frameQueue.front().frameId;
                    headIsKey = ctx->frameQueue.front().isKeyFrame;
                    if (ctx->frameQueue.size() >= 2 &&
                        ctx->frameQueue.back().captureTimeUs > ctx->frameQueue.front().captureTimeUs)
                    {
                        queueSpanMs =
                            (ctx->frameQueue.back().captureTimeUs - ctx->frameQueue.front().captureTimeUs) / 1000ULL;
                    }
                }
                if (gateDropped != 0)
                {
                    ctx->gateSelectDropped.fetch_add(gateDropped, std::memory_order_relaxed);
                    ctx->droppedFrames.fetch_add(gateDropped);
                }
            }

            if (hasRenderedFirstFrame && !prevGateWaiting && gateWaiting && (nowMs - lastWaitKeyLogMs) >= 1000ULL)
            {
                lastWaitKeyLogMs = nowMs;
                OSM_LOG_WARN(
                    "Client DecodeGate entered waitingForKeyframe (lastFed=%u, headId=%u, headKey=%d, q=%zu, rtt=%llums, grace=%llums, pending=%u)",
                    gateLastFed, headFrameId, headIsKey ? 1 : 0, queuedAfterPop, rttMs, reorderGraceMs,
                    ctx->pendingSizeNow.load(std::memory_order_relaxed));
            }
            prevGateWaiting = gateWaiting;

            FlushPendingUdpActions(ctx);

            // Trigger backlog-catchup IDR only on genuine time-span latency buildup (>= 250ms) or
            // near-full queue, with a long cooldown so high-FPS streams (e.g. 240fps where 12 frames
            // is only 50ms) never self-trigger continuous IDR storms.
            const bool severeBacklog =
                !gateWaiting &&
                ((queueSpanMs >= 250ULL && queuedAfterPop >= 12) ||
                    queuedAfterPop >= (osmium::kVideoMaxQueuedFrames * 3) / 4);
            // A NACK-repaired keyframe releases a burst of queued P-frames that catch-up decoding
            // drains on its own; only request an IDR if the backlog persists past that.
            if (!severeBacklog) backlogSinceMs = 0;
            else if (backlogSinceMs == 0) backlogSinceMs = nowMs;
            const uint64_t backlogCooldownMs = std::max<uint64_t>(1500ULL, rttMs * 4ULL);
            if (severeBacklog && (nowMs - backlogSinceMs) >= 400ULL &&
                (lastBacklogIdrMs == 0 || (nowMs - lastBacklogIdrMs) >= backlogCooldownMs))
            {
                lastBacklogIdrMs = nowMs;
                requestIdrBackoff(nowMs, rttMs);
            }

            if (!hasFrame)
            {
                ctx->decoder.RepaintIfResized();
                if (!hasRenderedFirstFrame || gateWaiting)
                {
                    requestIdrBackoff(nowMs, rttMs);
                }
                // Reorder grace leaves frames queued but nothing decodable;
                // yield instead of spinning the render thread.
                if (queuedAfterPop > 0) Sleep(1);
            }
            else
            {
                if (!hasRenderedFirstFrame && !nextFrame.isKeyFrame)
                {
                    requestIdrBackoff(nowMs, rttMs);
                }
                else
                {
                    double decMs = 0.0;
                    stats.videoWidth = nextFrame.width;
                    stats.videoHeight = nextFrame.height;
                    stats.nativeWidth = ctx->nativeWidth.load() > 0 ? ctx->nativeWidth.load() : nextFrame.width;
                    stats.nativeHeight = ctx->nativeHeight.load() > 0 ? ctx->nativeHeight.load() : nextFrame.height;
                    stats.receivedFrames = ctx->receivedFrames.load();
                    stats.droppedFrames = ctx->droppedFrames.load();
                    stats.rttMs = ctx->transport->GetLastRttMs();

                    bool ok = ctx->decoder.DecodeAndRenderFrame(
                        nextFrame.codecId,
                        nextFrame.isKeyFrame,
                        nextFrame.width,
                        nextFrame.height,
                        nextFrame.colorFlags,
                        nextFrame.payload.data(),
                        nextFrame.payload.size(),
                        stats,
                        decMs,
                        queuedAfterPop > 0);

                    if (ok)
                    {
                        ctx->decodeOkCount.fetch_add(1, std::memory_order_relaxed);
                        ctx->lastRenderOkMs.store(NowMillis(), std::memory_order_relaxed);
                        if (nextFrame.captureTimeUs > 0)
                        {
                            ctx->audioPlayer.NotifyVideoFrameRendered(nextFrame.captureTimeUs, NowMicros());
                        }
                        hasRenderedFirstFrame = true;
                        if (nextFrame.isKeyFrame || (!gateWaiting && queuedAfterPop <= osmium::kVideoMaxOrderedBacklog))
                        {
                            idrRetryCount = 0;
                        }
                        ctx->enableHdr.store((nextFrame.colorFlags & proto::kVideoFlagHdr) != 0 ? 1 : 0);
                        ctx->enableYuv444.store((nextFrame.colorFlags & proto::kVideoFlagYuv444) != 0 ? 1 : 0);
                        decodedTotal++;
                        renderedWindow++;
                        avgDecodeMs = avgDecodeMs * 0.85 + decMs * 0.15;

                        if (!firedStarted)
                        {
                            firedStarted = true;
                            if (ctx->callbacks.onStarted)
                            {
                                ctx->callbacks.onStarted(
                                    nextFrame.width,
                                    nextFrame.height,
                                    ctx->decoder.GetCodecName().c_str(),
                                    ctx->decoder.GetDecoderName().c_str());
                            }
                        }
                    }
                    else
                    {
                        ctx->decodeFailCount.fetch_add(1, std::memory_order_relaxed);
                        requestIdrBackoff(nowMs, rttMs);
                    }
                }
            }

            nowMs = NowMillis();
            if (nowMs - lastStatsMs >= 500)
            {
                double sec = static_cast<double>(nowMs - lastStatsMs) / 1000.0;
                lastStatsMs = nowMs;
                uint64_t bytesWin = ctx->bytesRecvWindow.exchange(0);

                uint64_t rxPkts = 0, lostPkts = 0;
                ctx->transport->GetPacketStats(rxPkts, lostPkts);
                double lossPct = static_cast<double>(ctx->transport->GetRecentLossPercentX100()) / 100.0;

                stats.receivedFrames = ctx->receivedFrames.load();
                stats.decodedFrames = decodedTotal;
                stats.renderedFrames = decodedTotal;
                stats.droppedFrames = ctx->droppedFrames.load();
                stats.fps = static_cast<double>(renderedWindow) / sec;
                stats.bitrateMbps = (static_cast<double>(bytesWin) * 8.0) / (sec * 1000000.0);
                stats.decodeLatencyMs = avgDecodeMs;
                stats.rttMs = ctx->transport->GetLastRttMs();
                stats.nativeWidth = ctx->nativeWidth.load() > 0 ? ctx->nativeWidth.load() : stats.videoWidth;
                stats.nativeHeight = ctx->nativeHeight.load() > 0 ? ctx->nativeHeight.load() : stats.videoHeight;
                stats.receivedPackets = rxPkts;
                stats.lostPackets = lostPkts;
                stats.packetLossPercent = lossPct;
                stats.activeDisplayIndex = ctx->activeDisplayIndex.load();
                stats.mouseMode = ctx->mouseMode.load();
                stats.virtualMouseEngaged = ctx->virtualMouseEngaged.load();
                stats.enableHdr = ctx->enableHdr.load();
                stats.enableYuv444 = ctx->enableYuv444.load();
                const uint64_t lastRxMs = ctx->lastRecvAnyPktMs.load(std::memory_order_relaxed);
                stats.linkSilentMs = (lastRxMs != 0 && nowMs > lastRxMs)
                                         ? static_cast<int32_t>(std::min<uint64_t>(nowMs - lastRxMs, 0x7FFFFFFFULL))
                                         : 0;
                stats.localPort = static_cast<int32_t>(ctx->transport->GetLocalPort());
                stats.transportRoute = ctx->transport->GetTransportRoute();
                CopyStringSafe(stats.codecName, sizeof(stats.codecName), ctx->decoder.GetCodecName());
                CopyStringSafe(stats.decoderName, sizeof(stats.decoderName), ctx->decoder.GetDecoderName());
                CopyStringSafe(stats.peerEndpoint, sizeof(stats.peerEndpoint),
                               ctx->transport->GetRemoteEndpointString());
                CopyStringSafe(stats.localEndpoint, sizeof(stats.localEndpoint),
                               ctx->transport->GetLocalEndpointString());
                renderedWindow = 0;

                if (ctx->callbacks.onStatsUpdated)
                {
                    ctx->callbacks.onStatsUpdated(&stats);
                }
            }

            if (nowMs - lastDiagMs >= 2000ULL)
            {
                const double diagSec = static_cast<double>(nowMs - lastDiagMs) / 1000.0;
                lastDiagMs = nowMs;
                const uint32_t diagRendered = decodedTotal - diagPrevDecoded;
                diagPrevDecoded = decodedTotal;
                const double diagFps = static_cast<double>(diagRendered) / std::max(0.1, diagSec);

                uint64_t rxPkts = 0, lostPkts = 0;
                ctx->transport->GetPacketStats(rxPkts, lostPkts);
                const auto txDiag = ctx->transport->GetDiagStats();
                const auto decDiag = ctx->decoder.GetDiagStats();

                const uint64_t lastAny = ctx->lastRecvAnyPktMs.load(std::memory_order_relaxed);
                const uint64_t lastVid = ctx->lastRecvVideoChunkMs.load(std::memory_order_relaxed);
                const uint64_t lastRen = ctx->lastRenderOkMs.load(std::memory_order_relaxed);
                const uint64_t idleAny = (lastAny > 0 && nowMs >= lastAny) ? (nowMs - lastAny) : 0ULL;
                const uint64_t idleVid = (lastVid > 0 && nowMs >= lastVid) ? (nowMs - lastVid) : 0ULL;
                const uint64_t idleRen = (lastRen > 0 && nowMs >= lastRen) ? (nowMs - lastRen) : 0ULL;

                const bool stalled = (diagRendered == 0);
                if (stalled)
                {
                    OSM_LOG_WARN(
                        "Client video diag [STALL] (route=%d, ep=%s): fps=%.1f, bw=%.2fMbps, rtt=%ums, loss=%.2f%% (rx=%llu lost=%llu seq=%llu), "
                        "chunks=%llu (keyCh=%llu lastF=%u/%uch lastK=%u/%uch), asm=(K:%u P:%u inv:%u dup:%u), pend=%u, "
                        "evict=(K:%u P:%u), stale=(K:%u P:%u), gate=(waitK=%d q=%zu lastFed=%u head=%u qDrop=%u selDrop=%u), "
                        "dec=(ok=%u fail=%u pres=%u eag=%u fl=%u needK=%d/%u hwF=%u swF=%u presF=%u presHr=0x%08X), "
                        "tx=(txE=%llu/%d rxE=%llu/%d decF=%llu/%d/0x%08X seqRej=%llu rDrop=%llu kcp=%llu/%llu), "
                        "idrReq=%u keyNack=%u fec=(rx=%u rec=%u/%uf), idleMs=(any=%llu vid=%llu ren=%llu), pong=%llu status=%llu",
                        stats.transportRoute, stats.peerEndpoint, diagFps, stats.bitrateMbps, stats.rttMs,
                        stats.packetLossPercent, rxPkts, lostPkts, txDiag.maxRecvSeq,
                        ctx->videoChunksRecv.load(std::memory_order_relaxed),
                        ctx->videoKeyChunksRecv.load(std::memory_order_relaxed),
                        ctx->lastVideoChunkFrameId.load(std::memory_order_relaxed),
                        static_cast<unsigned>(ctx->lastVideoChunkTotal.load(std::memory_order_relaxed)),
                        ctx->lastKeyChunkFrameId.load(std::memory_order_relaxed),
                        static_cast<unsigned>(ctx->lastKeyChunkTotal.load(std::memory_order_relaxed)),
                        ctx->reasmDiag.assembledKey.load(std::memory_order_relaxed),
                        ctx->reasmDiag.assembledP.load(std::memory_order_relaxed),
                        ctx->reasmDiag.invalidChunk.load(std::memory_order_relaxed),
                        ctx->reasmDiag.dupChunk.load(std::memory_order_relaxed),
                        ctx->pendingSizeNow.load(std::memory_order_relaxed),
                        ctx->reasmDiag.evictedKey.load(std::memory_order_relaxed),
                        ctx->reasmDiag.evictedP.load(std::memory_order_relaxed),
                        ctx->reasmStalePurgedKey.load(std::memory_order_relaxed),
                        ctx->reasmStalePurgedP.load(std::memory_order_relaxed),
                        gateWaiting ? 1 : 0, queuedAfterPop, gateLastFed, headFrameId,
                        ctx->gateQueueDropped.load(std::memory_order_relaxed),
                        ctx->gateSelectDropped.load(std::memory_order_relaxed),
                        ctx->decodeOkCount.load(std::memory_order_relaxed),
                        ctx->decodeFailCount.load(std::memory_order_relaxed),
                        decDiag.actualPresents, decDiag.eagainNoOutputs, decDiag.flushes,
                        decDiag.needsKeyframeNow ? 1 : 0, decDiag.needsKeyRejects,
                        decDiag.presentHwFails, decDiag.presentSwFails, decDiag.swapPresentFails, decDiag.lastPresentHr,
                        txDiag.txErrCount, txDiag.lastTxErr, txDiag.rxErrCount, txDiag.lastRxErr,
                        txDiag.decryptFailCount, txDiag.lastDecryptFailStage, txDiag.lastDecryptNtStatus,
                        txDiag.seqRejectCount, txDiag.relayQueueDropCount, txDiag.kcpTxSegs, txDiag.kcpRxSegs,
                        ctx->idrReqSent.load(std::memory_order_relaxed),
                        ctx->keyNackSent.load(std::memory_order_relaxed),
                        ctx->reasmDiag.fecParityRecv.load(std::memory_order_relaxed),
                        ctx->reasmDiag.fecRecoveredChunks.load(std::memory_order_relaxed),
                        ctx->reasmDiag.fecRecoveredFrames.load(std::memory_order_relaxed), idleAny, idleVid, idleRen,
                        ctx->pongRecvCount.load(std::memory_order_relaxed),
                        ctx->statusJsonRecvCount.load(std::memory_order_relaxed));
                }
                else
                {
                    OSM_LOG_INFO(
                        "Client video diag (route=%d, ep=%s): fps=%.1f, bw=%.2fMbps, rtt=%ums, loss=%.2f%% (rx=%llu lost=%llu), "
                        "chunks=%llu (keyCh=%llu lastF=%u/%uch lastK=%u/%uch), asm=(K:%u P:%u), pend=%u, "
                        "evict=(K:%u P:%u), stale=(K:%u P:%u), gate=(waitK=%d q=%zu lastFed=%u qDrop=%u selDrop=%u), "
                        "dec=(ok=%u fail=%u pres=%u eag=%u fl=%u), idrReq=%u keyNack=%u fec=(rx=%u rec=%u/%uf), pong=%llu",
                        stats.transportRoute, stats.peerEndpoint, diagFps, stats.bitrateMbps, stats.rttMs,
                        stats.packetLossPercent, rxPkts, lostPkts,
                        ctx->videoChunksRecv.load(std::memory_order_relaxed),
                        ctx->videoKeyChunksRecv.load(std::memory_order_relaxed),
                        ctx->lastVideoChunkFrameId.load(std::memory_order_relaxed),
                        static_cast<unsigned>(ctx->lastVideoChunkTotal.load(std::memory_order_relaxed)),
                        ctx->lastKeyChunkFrameId.load(std::memory_order_relaxed),
                        static_cast<unsigned>(ctx->lastKeyChunkTotal.load(std::memory_order_relaxed)),
                        ctx->reasmDiag.assembledKey.load(std::memory_order_relaxed),
                        ctx->reasmDiag.assembledP.load(std::memory_order_relaxed),
                        ctx->pendingSizeNow.load(std::memory_order_relaxed),
                        ctx->reasmDiag.evictedKey.load(std::memory_order_relaxed),
                        ctx->reasmDiag.evictedP.load(std::memory_order_relaxed),
                        ctx->reasmStalePurgedKey.load(std::memory_order_relaxed),
                        ctx->reasmStalePurgedP.load(std::memory_order_relaxed),
                        gateWaiting ? 1 : 0, queuedAfterPop, gateLastFed,
                        ctx->gateQueueDropped.load(std::memory_order_relaxed),
                        ctx->gateSelectDropped.load(std::memory_order_relaxed),
                        ctx->decodeOkCount.load(std::memory_order_relaxed),
                        ctx->decodeFailCount.load(std::memory_order_relaxed),
                        decDiag.actualPresents, decDiag.eagainNoOutputs, decDiag.flushes,
                        ctx->idrReqSent.load(std::memory_order_relaxed),
                        ctx->keyNackSent.load(std::memory_order_relaxed),
                        ctx->reasmDiag.fecParityRecv.load(std::memory_order_relaxed),
                        ctx->reasmDiag.fecRecoveredChunks.load(std::memory_order_relaxed),
                        ctx->reasmDiag.fecRecoveredFrames.load(std::memory_order_relaxed),
                        ctx->pongRecvCount.load(std::memory_order_relaxed));
                }
            }
        }

        if (ctx->callbacks.onEnded && ctx->remoteEnded.load())
        {
            ctx->callbacks.onEnded(0, "Host ended the session");
        }
    }
}

OSMIUM_API int32_t Osmium_Init(const char* gameControllerDbPath, OsmiumLogCallback logCallback)
{
    Logger::SetCallback(logCallback);
    if (g_Initialized) return 1;

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        OSM_LOG_ERROR("WSAStartup failed");
        return 0;
    }

    av_log_set_callback(FfmpegLogBridge);

    if (!SDL_Init(SDL_INIT_GAMEPAD | SDL_INIT_JOYSTICK | SDL_INIT_EVENTS))
    {
        OSM_LOG_WARN("SDL_Init partial failure: %s", SDL_GetError());
    }

    if (gameControllerDbPath && *gameControllerDbPath)
    {
        int added = SDL_AddGamepadMappingsFromFile(gameControllerDbPath);
        OSM_LOG_INFO("Loaded %d gamepad mappings from %s", added, gameControllerDbPath);
    }

    g_Initialized = true;
    OSM_LOG_INFO("Osmium native engine initialized (FFmpeg %s, SDL %d.%d.%d)",
                 av_version_info(), SDL_MAJOR_VERSION, SDL_MINOR_VERSION, SDL_MICRO_VERSION);
    return 1;
}

OSMIUM_API void Osmium_Shutdown(void)
{
    if (!g_Initialized) return;
    SDL_Quit();
    WSACleanup();
    g_Initialized = false;
}

static bool SafeProbeHardwareEncoder(const char* name)
{
    const AVCodec* c = avcodec_find_encoder_by_name(name);
    if (!c) return false;

    AVCodecContext* ctx = avcodec_alloc_context3(c);
    if (!ctx) return false;

    ctx->width = 1280;
    ctx->height = 720;
    ctx->time_base = {1, 60};
    ctx->framerate = {60, 1};
    ctx->pix_fmt = AV_PIX_FMT_NV12;

    bool ok = false;
    __try
    {
        ok = (avcodec_open2(ctx, c, nullptr) >= 0);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        ok = false;
    }

    avcodec_free_context(&ctx);
    return ok;
}

static bool SafeProbeD3D11VideoDevice()
{
    bool supported = false;
    __try
    {
        ID3D11Device* d3dRaw = nullptr;
        D3D_FEATURE_LEVEL fl{};
        if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
            D3D11_SDK_VERSION, &d3dRaw, &fl, nullptr)) && d3dRaw)
        {
            ID3D11VideoDevice* vdevRaw = nullptr;
            if (SUCCEEDED(d3dRaw->QueryInterface(__uuidof(ID3D11VideoDevice), reinterpret_cast<void**>(&vdevRaw))) &&
                vdevRaw)
            {
                supported = true;
                vdevRaw->Release();
            }
            d3dRaw->Release();
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        supported = false;
    }
    return supported;
}

OSMIUM_API int32_t Osmium_ProbeCapabilities(OsmiumCapabilities* outCaps)
{
    if (!outCaps) return 0;
    memset(outCaps, 0, sizeof(*outCaps));
    outCaps->maxWidth = 7680;
    outCaps->maxHeight = 4320;

    std::string chosenEnc;
    std::string chosenDec;
    std::thread probeThread([&]()
    {
        HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

        if (SafeProbeD3D11VideoDevice())
        {
            outCaps->hasHardwareDecoder = 1;
            chosenDec = "D3D11VA Hardware Decoder";
        }
        else
        {
            chosenDec = "FFmpeg Software Decoder";
        }

        outCaps->decoderSupportsH264 = avcodec_find_decoder(AV_CODEC_ID_H264) ? 1 : 0;
        outCaps->decoderSupportsHevc = avcodec_find_decoder(AV_CODEC_ID_HEVC) ? 1 : 0;
        outCaps->decoderSupportsAv1 = avcodec_find_decoder(AV_CODEC_ID_AV1) ? 1 : 0;

        const char* hwH264[] = {"h264_nvenc", "h264_amf", "h264_qsv", "h264_mf"};
        const char* hwHevc[] = {"hevc_nvenc", "hevc_amf", "hevc_qsv", "hevc_mf"};
        const char* hwAv1[] = {"av1_nvenc", "av1_amf", "av1_qsv", "av1_mf"};

        for (const char* n : hwHevc)
        {
            if (SafeProbeHardwareEncoder(n))
            {
                outCaps->encoderSupportsHevc = 1;
                outCaps->hasHardwareEncoder = 1;
                if (chosenEnc.empty()) chosenEnc = n;
                break;
            }
        }
        for (const char* n : hwH264)
        {
            if (SafeProbeHardwareEncoder(n))
            {
                outCaps->encoderSupportsH264 = 1;
                outCaps->hasHardwareEncoder = 1;
                if (chosenEnc.empty()) chosenEnc = n;
                break;
            }
        }
        for (const char* n : hwAv1)
        {
            if (SafeProbeHardwareEncoder(n))
            {
                outCaps->encoderSupportsAv1 = 1;
                outCaps->hasHardwareEncoder = 1;
                break;
            }
        }

        if (!outCaps->encoderSupportsH264 && avcodec_find_encoder_by_name("libopenh264"))
        {
            outCaps->encoderSupportsH264 = 1;
            if (chosenEnc.empty()) chosenEnc = "libopenh264";
        }
        if (!outCaps->encoderSupportsAv1 && avcodec_find_encoder_by_name("libsvtav1"))
        {
            outCaps->encoderSupportsAv1 = 1;
        }
        outCaps->supportsHdr = (outCaps->encoderSupportsHevc || outCaps->encoderSupportsAv1) ? 1 : 0;

        if (SUCCEEDED(hrCom))
        {
            CoUninitialize();
        }
    });
    probeThread.join();

    CopyStringSafe(outCaps->preferredDecoderName, sizeof(outCaps->preferredDecoderName), chosenDec);
    CopyStringSafe(outCaps->preferredEncoderName, sizeof(outCaps->preferredEncoderName),
                   chosenEnc.empty() ? "libopenh264" : chosenEnc);

    return 1;
}

OSMIUM_API int32_t Osmium_EnumDisplays(OsmiumDisplayInfo* outDisplays, int32_t maxCount)
{
    if (!outDisplays || maxCount <= 0) return 0;
    auto list = HostCapture::EnumerateDisplays();
    int32_t count = static_cast<int32_t>(std::min<size_t>(list.size(), static_cast<size_t>(maxCount)));
    for (int32_t i = 0; i < count; ++i)
    {
        outDisplays[i] = list[static_cast<size_t>(i)];
    }
    return count;
}

OSMIUM_API int32_t Osmium_EnumMicDevices(OsmiumAudioDeviceInfo* outDevices, int32_t maxCount)
{
    if (!outDevices || maxCount <= 0) return 0;
    auto list = ClientMicCapture::EnumerateMicDevices();
    int32_t count = static_cast<int32_t>(std::min<size_t>(list.size(), static_cast<size_t>(maxCount)));
    for (int32_t i = 0; i < count; ++i)
    {
        outDevices[i] = list[static_cast<size_t>(i)];
    }
    return count;
}

OSMIUM_API int32_t Osmium_EnumGpus(OsmiumGpuInfo* outGpus, int32_t maxCount)
{
    if (!outGpus || maxCount <= 0) return 0;
    auto list = EnumerateGpuInfos();
    int32_t count = static_cast<int32_t>(std::min<size_t>(list.size(), static_cast<size_t>(maxCount)));
    for (int32_t i = 0; i < count; ++i)
    {
        outGpus[i] = list[static_cast<size_t>(i)];
    }
    return count;
}

OSMIUM_API int32_t Osmium_GetDriverStatus(int32_t* outHasUsbIp, int32_t* outIsElevated, int32_t* outIsSystem)
{
    bool usbRun = UsbIpVirtualDevices::IsDriverAvailable();

    if (outHasUsbIp) *outHasUsbIp = usbRun ? 1 : 0;
    if (outIsElevated) *outIsElevated = DriverSetupHelper::IsProcessElevated() ? 1 : 0;
    if (outIsSystem) *outIsSystem = DriverSetupHelper::IsRunningAsSystem() ? 1 : 0;
    return 1;
}

OSMIUM_API int32_t Osmium_InstallVirtualDrivers(void)
{
    return UsbIpVirtualDevices::EnsureDriverInstalled() ? 1 : 0;
}

OSMIUM_API int32_t Osmium_UninstallVirtualDrivers(void)
{
    return UsbIpVirtualDevices::UninstallDriver() ? 1 : 0;
}

OSMIUM_API int32_t Osmium_RunSystemService(void)
{
    return HostSystemAgent::RunSystemServiceMain();
}

OSMIUM_API int32_t Osmium_RunOneShotSasService(void)
{
    return HostSystemAgent::RunOneShotSasServiceMain();
}

OSMIUM_API int32_t Osmium_RunInputAgent(void)
{
    return HostSystemAgent::RunInputAgentMain();
}

OSMIUM_API int32_t Osmium_TestVirtualKeyboardServer(void)
{
    WSADATA wsaData{};
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) return 1;
    UsbIpVirtualDevices devices;
    if (!devices.StartServer())
    {
        WSACleanup();
        return 2;
    }
    Sleep(60000);
    WSACleanup();
    return 0;
}

OSMIUM_API int32_t Osmium_TestVirtualKeyboard(void)
{
    WSADATA wsaData{};
    const bool winsockReady = WSAStartup(MAKEWORD(2, 2), &wsaData) == 0;
    if (!winsockReady) return 10;
    UsbIpVirtualDevices devices;
    if (!devices.SetVirtualKeyboardEnabled(true))
    {
        WSACleanup();
        return 11;
    }
    Sleep(30000);
    devices.SetVirtualKeyboardEnabled(false);
    WSACleanup();
    return 0;
}

OSMIUM_API int32_t Osmium_InstallSystemService(void)
{
    return HostSystemAgent::InstallSystemService() ? 1 : 0;
}

OSMIUM_API int32_t Osmium_UninstallSystemService(void)
{
    return HostSystemAgent::UninstallSystemService() ? 1 : 0;
}

OSMIUM_API int32_t Osmium_IsSystemServiceRunning(void)
{
    return HostSystemAgent::IsSystemServiceRunning() ? 1 : 0;
}

OSMIUM_API int32_t Osmium_GetConnectedGamepads(OsmiumGamepadInfo* outGamepads, int32_t maxCount)
{
    if (!outGamepads || maxCount <= 0) return 0;
    SDL_PumpEvents();

    int count = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&count);
    if (!ids) return 0;

    int written = 0;
    for (int i = 0; i < count && written < maxCount; ++i)
    {
        SDL_JoystickID jid = ids[i];
        OsmiumGamepadInfo info{};
        info.joystickIndex = i;
        info.instanceId = static_cast<int32_t>(jid);
        info.isGameController = SDL_IsGamepad(jid) ? 1 : 0;

        const char* name = SDL_GetJoystickNameForID(jid);
        CopyStringSafe(info.name, sizeof(info.name), name ? name : "Unknown Controller");

        SDL_GUID guid = SDL_GetJoystickGUIDForID(jid);
        SDL_GUIDToString(guid, info.guid, sizeof(info.guid));

        SDL_Joystick* joy = SDL_OpenJoystick(jid);
        if (joy)
        {
            info.buttonCount = SDL_GetNumJoystickButtons(joy);
            info.axisCount = SDL_GetNumJoystickAxes(joy);
            info.hatCount = SDL_GetNumJoystickHats(joy);
            SDL_CloseJoystick(joy);
        }

        outGamepads[written++] = info;
    }
    SDL_free(ids);
    return written;
}

OSMIUM_API int32_t Osmium_PollGamepadState(int32_t joystickIndex, OsmiumGamepadLiveState* outState)
{
    if (!outState) return 0;
    memset(outState, 0, sizeof(*outState));
    outState->lastPressedButton = -1;
    outState->lastMovedAxis = -1;

    SDL_PumpEvents();
    int count = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&count);
    if (!ids) return 0;

    if (joystickIndex < 0 || joystickIndex >= count)
    {
        SDL_free(ids);
        return 0;
    }

    SDL_Joystick* joy = SDL_OpenJoystick(ids[joystickIndex]);
    SDL_free(ids);
    if (!joy) return 0;

    outState->connected = 1;
    int nb = std::min(32, SDL_GetNumJoystickButtons(joy));
    for (int b = 0; b < nb; ++b)
    {
        if (SDL_GetJoystickButton(joy, b))
        {
            outState->buttonsMask |= (1 << b);
            outState->lastPressedButton = b;
        }
    }

    int na = std::min(8, SDL_GetNumJoystickAxes(joy));
    for (int a = 0; a < na; ++a)
    {
        int16_t val = SDL_GetJoystickAxis(joy, a);
        outState->axes[a] = val;
        if (abs(val) > 16000 && outState->lastMovedAxis == -1)
        {
            outState->lastMovedAxis = a;
            outState->lastMovedAxisDirection = val > 0 ? 1 : -1;
        }
    }

    int nh = std::min(4, SDL_GetNumJoystickHats(joy));
    for (int h = 0; h < nh; ++h)
    {
        outState->hats[h] = SDL_GetJoystickHat(joy, h);
    }

    SDL_CloseJoystick(joy);
    return 1;
}

OSMIUM_API int32_t Osmium_AddGamepadMapping(const char* mappingString)
{
    if (!mappingString || !*mappingString) return 0;
    return SDL_AddGamepadMapping(mappingString) >= 0 ? 1 : 0;
}

OSMIUM_API int32_t Osmium_CreateTransport(
    const char* stunHost,
    uint16_t stunPort,
    void** outTransport,
    char* outLocalCandidatesJson,
    int32_t jsonBufLen)
{
    if (!outTransport) return 0;
    auto* t = new OsmiumTransport();
    std::string candidates;
    if (!stunHost && stunPort == 0)
    {
        candidates = "[]";
    }
    else if (!t->InitializeAndProbeStun(stunHost, stunPort, candidates))
    {
        delete t;
        return 0;
    }
    CopyStringSafe(outLocalCandidatesJson, static_cast<size_t>(jsonBufLen), candidates);
    *outTransport = t;
    return 1;
}

OSMIUM_API void Osmium_DestroyTransport(void* transport)
{
    if (!transport) return;
    auto* t = static_cast<OsmiumTransport*>(transport);
    t->Close();
    delete t;
}

OSMIUM_API int32_t Osmium_ConnectPeerP2P(
    void* transport,
    const uint8_t* sessionToken16,
    int32_t localRole,
    const char* peerCandidatesJson,
    int32_t punchTimeoutMs,
    int32_t* outTransportRoute,
    char* outActiveEndpoint,
    int32_t endpointBufLen)
{
    if (!transport || !sessionToken16) return 0;
    auto* t = static_cast<OsmiumTransport*>(transport);
    int32_t route = 0;
    std::string ep;
    auto role = (localRole == 2) ? proto::PeerRole::Host : proto::PeerRole::Client;
    if (!t->ConnectPeer(sessionToken16, role, peerCandidatesJson, punchTimeoutMs, route, ep))
    {
        return 0;
    }
    if (outTransportRoute) *outTransportRoute = route;
    CopyStringSafe(outActiveEndpoint, static_cast<size_t>(endpointBufLen), ep);
    return 1;
}

OSMIUM_API int32_t Osmium_EnableTransportRelay(
    void* transport,
    const uint8_t* sessionToken16,
    int32_t localRole,
    OsmiumRelaySendCallback onSendRelay,
    const char* relayEndpointLabel)
{
    if (!transport || !sessionToken16 || !onSendRelay) return 0;
    auto* t = static_cast<OsmiumTransport*>(transport);
    auto role = (localRole == 2) ? proto::PeerRole::Host : proto::PeerRole::Client;
    return t->EnableRelay(
               sessionToken16,
               role,
               [onSendRelay](const uint8_t* data, size_t len, int32_t dropGroupId) -> bool
               {
                   return onSendRelay(data, static_cast<int32_t>(len), dropGroupId) != 0;
               },
               relayEndpointLabel)
               ? 1
               : 0;
}

OSMIUM_API int32_t Osmium_PushTransportRelayPacket(
    void* transport,
    const uint8_t* data,
    int32_t length)
{
    if (!transport || !data || length <= 0) return 0;
    return static_cast<OsmiumTransport*>(transport)->PushRelayPacket(data, static_cast<size_t>(length)) ? 1 : 0;
}

OSMIUM_API int32_t Osmium_PushTransportRelayBatch(
    void* transport,
    const uint8_t* batchData,
    int32_t batchLength)
{
    if (!transport || !batchData || batchLength <= 0) return 0;
    return static_cast<OsmiumTransport*>(transport)->PushRelayBatch(batchData, static_cast<size_t>(batchLength))
               ? 1
               : 0;
}

OSMIUM_API int32_t Osmium_SetTransportKey(void* transport, const uint8_t* aesKey32)
{
    if (!transport || !aesKey32) return 0;
    return static_cast<OsmiumTransport*>(transport)->SetSessionKey(aesKey32) ? 1 : 0;
}

OSMIUM_API int32_t Osmium_SetTransportEncryption(void* transport, int32_t enableEncryption)
{
    if (!transport) return 0;
    static_cast<OsmiumTransport*>(transport)->SetEncryptionEnabled(enableEncryption != 0);
    return 1;
}

OSMIUM_API int32_t Osmium_SetTransportKcpEnabled(void* transport, int32_t enableKcp)
{
    if (!transport) return 0;
    static_cast<OsmiumTransport*>(transport)->SetKcpEnabled(enableKcp != 0);
    return 1;
}

OSMIUM_API int32_t Osmium_AuthenticateClient(
    void* transport,
    const uint8_t* authTag32,
    const OsmiumClientConfig* requestedProfile,
    int32_t timeoutMs)
{
    if (!transport || !authTag32) return 0;
    auto* t = static_cast<OsmiumTransport*>(transport);

    proto::AuthRequestPayload req{};
    req.hdr.flags = proto::kLocalPeerCaps;
    memcpy(req.authTag, authTag32, 32);
    if (requestedProfile)
    {
        req.desiredWidth = requestedProfile->targetWidth;
        req.desiredHeight = requestedProfile->targetHeight;
        req.desiredFps = requestedProfile->fps;
        req.desiredBitrateKbps = requestedProfile->bitrateKbps;
        req.codecPreference = requestedProfile->codecPreference;
        req.enableHdr = requestedProfile->enableHdr;
    }

    const uint64_t deadline = NowMillis() + static_cast<uint64_t>(std::max(1000, timeoutMs));
    uint64_t lastSend = 0;
    int sendCount = 0;
    std::vector<uint8_t> plain;

    while (NowMillis() < deadline)
    {
        uint64_t now = NowMillis();
        const uint64_t retryInterval = (sendCount < 5) ? 35ULL : 80ULL;
        if (lastSend == 0 || now - lastSend >= retryInterval)
        {
            lastSend = now;
            sendCount++;
            t->SendEncrypted(proto::AppPacketType::AuthRequest, &req, sizeof(req));
        }

        int r = t->ReceiveEncrypted(plain, 25);
        if (r > 0 && plain.size() >= sizeof(proto::AuthResponsePayload) &&
            static_cast<proto::AppPacketType>(plain[0]) == proto::AppPacketType::AuthResponse)
        {
            const auto* resp = reinterpret_cast<const proto::AuthResponsePayload*>(plain.data());
            if (resp->accepted)
            {
                t->SetPeerCaps(resp->hdr.flags);
                return 1;
            }
            OSM_LOG_WARN("Host rejected access code: %s", resp->message);
            return -1;
        }
    }

    return 0;
}

OSMIUM_API int32_t Osmium_WaitClientAuthHost(
    void* transport,
    const uint8_t* expectedTempTag32,
    const uint8_t* expectedFixedTag32,
    int32_t hasFixedCode,
    int32_t timeoutMs,
    OsmiumClientConfig* outNegotiatedProfile)
{
    if (!transport || !expectedTempTag32) return 0;
    auto* t = static_cast<OsmiumTransport*>(transport);

    const uint64_t deadline = NowMillis() + static_cast<uint64_t>(std::max(1000, timeoutMs));
    std::vector<uint8_t> plain;

    auto constantTimeEq = [](const uint8_t* a, const uint8_t* b)
    {
        uint8_t diff = 0;
        for (int i = 0; i < 32; ++i) diff |= (a[i] ^ b[i]);
        return diff == 0;
    };

    while (NowMillis() < deadline)
    {
        int r = t->ReceiveEncrypted(plain, 25);
        if (r < 0) return 0;
        if (r > 0 && plain.size() >= sizeof(proto::AuthRequestPayload) &&
            static_cast<proto::AppPacketType>(plain[0]) == proto::AppPacketType::AuthRequest)
        {
            const auto* req = reinterpret_cast<const proto::AuthRequestPayload*>(plain.data());

            bool matched = constantTimeEq(req->authTag, expectedTempTag32) ||
                (hasFixedCode && expectedFixedTag32 && constantTimeEq(req->authTag, expectedFixedTag32));

            proto::AuthResponsePayload resp{};
            if (matched)
            {
                t->SetPeerCaps(req->hdr.flags);
                resp.hdr.flags = proto::kLocalPeerCaps;
                resp.accepted = 1;
                resp.errorCode = 0;
                CopyStringSafe(resp.message, sizeof(resp.message), "Authenticated");
                const bool isRelay = (t->GetTransportRoute() == static_cast<int32_t>(TransportRoute::CloudRelay));
                const int sendCount = isRelay ? 1 : 2;
                for (int i = 0; i < sendCount; ++i)
                {
                    if (i > 0) Sleep(2);
                    t->SendEncrypted(proto::AppPacketType::AuthResponse, &resp, sizeof(resp));
                }
                if (outNegotiatedProfile)
                {
                    memset(outNegotiatedProfile, 0, sizeof(*outNegotiatedProfile));
                    outNegotiatedProfile->targetWidth = req->desiredWidth;
                    outNegotiatedProfile->targetHeight = req->desiredHeight;
                    outNegotiatedProfile->fps = req->desiredFps;
                    outNegotiatedProfile->bitrateKbps = req->desiredBitrateKbps;
                    outNegotiatedProfile->codecPreference = req->codecPreference;
                    outNegotiatedProfile->enableHdr = req->enableHdr;
                }
                return 1;
            }
            else
            {
                resp.accepted = 0;
                resp.errorCode = 403;
                CopyStringSafe(resp.message, sizeof(resp.message), "Invalid remote access code");
                t->SendEncrypted(proto::AppPacketType::AuthResponse, &resp, sizeof(resp));
                return -1;
            }
        }
    }

    return 0;
}

OSMIUM_API int32_t Osmium_StartHostSession(
    void* transport,
    const OsmiumHostConfig* config,
    const OsmiumClientConfig* negotiatedClientProfile,
    const OsmiumHostCallbacks* callbacks,
    void** outHostHandle)
{
    if (!transport || !config || !outHostHandle) return 0;

    auto* ctx = new HostSessionContext();
    ctx->transport = static_cast<OsmiumTransport*>(transport);
    ctx->clientSupportsFec.store((ctx->transport->GetPeerCaps() & proto::kPeerCapVideoFec) != 0);
    ctx->config = *config;
    if (config->preferredEncoderGpuId)
    {
        ctx->preferredEncoderGpuId = config->preferredEncoderGpuId;
    }
    ctx->config.preferredEncoderGpuId = nullptr;
    if (negotiatedClientProfile)
    {
        ctx->clientProfile = *negotiatedClientProfile;
        ctx->clientProfile.windowTitle = nullptr;
        ctx->clientProfile.localMicDeviceId = nullptr;
        ctx->clientProfile.preferredDecoderGpuId = nullptr;
    }
    if (callbacks) ctx->callbacks = *callbacks;

    const auto& profile = ctx->clientProfile;
    ctx->activeDisplayIndex = ctx->config.displayIndex;
    ctx->videoSettings = ApplyHostVideoLimits(ctx->config, {
                                                  profile.targetWidth, profile.targetHeight, profile.fps,
                                                  profile.bitrateKbps,
                                                  profile.enableHdr != 0, profile.enableYuv444 != 0
                                              }, ctx->transport->GetTransportRoute());
    ctx->mouseMode = profile.mouseMode;
    ctx->hideHostCursorInHostMode = (ctx->mouseMode == 0);

    ctx->sysActionThread = std::thread(HostSysActionLoop, ctx);
    ctx->statusThread = std::thread(HostStatusLoop, ctx);
    ctx->videoThread = std::thread(HostVideoLoop, ctx);
    ctx->recvThread = std::thread(HostRecvLoop, ctx);

    *outHostHandle = ctx;
    return 1;
}

OSMIUM_API int32_t Osmium_AttachHostAudioTransport(void* hostHandle, void* audioTransport)
{
    if (!hostHandle || !audioTransport) return 0;
    auto* ctx = static_cast<HostSessionContext*>(hostHandle);
    auto* at = static_cast<OsmiumTransport*>(audioTransport);
    std::lock_guard<std::mutex> lock(ctx->audioAttachMutex);
    if (ctx->stopFlag.load(std::memory_order_acquire)) return 0;

    OsmiumTransport* prev = ctx->audioTransport.exchange(nullptr, std::memory_order_acq_rel);
    if (prev && prev != at)
    {
        prev->Close();
    }
    if (ctx->audioRecvThread.joinable())
    {
        if (ctx->audioRecvThread.get_id() == std::this_thread::get_id()) ctx->audioRecvThread.detach();
        else ctx->audioRecvThread.join();
    }

    at->SetKcpEnabled(false);
    ctx->audioTransport.store(at, std::memory_order_release);
    ctx->audioRecvThread = std::thread(HostAudioRecvLoop, ctx, at);
    OSM_LOG_INFO("Host independent audio transport attached (route=%d)", at->GetTransportRoute());
    return 1;
}

OSMIUM_API void Osmium_StopHostSession(void* hostHandle)
{
    if (!hostHandle) return;
    auto* ctx = static_cast<HostSessionContext*>(hostHandle);
    try
    {
        ctx->stopFlag.store(true, std::memory_order_release);
        ctx->sysActionCv.notify_all();
        ctx->statusCv.notify_all();
        // Signal non-blocking stops first so worker threads exit cleanly without racing
        // concurrent join() calls (HostVideoLoop calls audio.Stop(), HostRecvLoop calls textFocus.Start/Stop).
        ctx->textFocus.RequestStop();
        ctx->audio.RequestStop();

        {
            std::lock_guard<std::mutex> lock(ctx->audioAttachMutex);
            OsmiumTransport* at = ctx->audioTransport.exchange(nullptr, std::memory_order_acq_rel);
            if (at)
            {
                proto::AppPacketHeader bye{};
                at->SendEncrypted(proto::AppPacketType::Disconnect, &bye, sizeof(bye));
                at->Close();
            }
        }

        if (ctx->transport)
        {
            proto::AppPacketHeader bye{};
            for (int i = 0; i < 4; ++i)
            {
                ctx->transport->SendEncrypted(proto::AppPacketType::Disconnect, &bye, sizeof(bye));
                if (i < 3) Sleep(3);
            }
            ctx->transport->Close();
        }

        auto safeJoin = [](std::thread& t)
        {
            if (!t.joinable()) return;
            try
            {
                if (t.get_id() == std::this_thread::get_id()) t.detach();
                else t.join();
            }
            catch (const std::exception& ex)
            {
                OSM_LOG_WARN("Osmium_StopHostSession thread join warning: %s", ex.what());
            }
            catch (...)
            {
            }
        };

        safeJoin(ctx->videoThread);
        safeJoin(ctx->recvThread);
        {
            std::lock_guard<std::mutex> lock(ctx->audioAttachMutex);
            safeJoin(ctx->audioRecvThread);
        }
        safeJoin(ctx->statusThread);
        safeJoin(ctx->sysActionThread);

        // Now that no worker thread can call Start()/Stop() on textFocus or audio, join them safely.
        ctx->textFocus.Stop();
        ctx->audio.Stop();
        delete ctx;
    }
    catch (const std::exception& ex)
    {
        OSM_LOG_ERROR("Osmium_StopHostSession caught exception: %s", ex.what());
    }
    catch (...)
    {
        OSM_LOG_ERROR("Osmium_StopHostSession caught unknown exception");
    }
}

OSMIUM_API void Osmium_HostAllowPrivacyScreen(void* hostHandle, const wchar_t* wallpaperPath)
{
    if (!hostHandle) return;
    auto* ctx = static_cast<HostSessionContext*>(hostHandle);
    if (!ctx->config.allowInputControl) return;
    {
        std::lock_guard<std::mutex> lock(ctx->cfgMutex);
        ctx->privacyWallpaperPath = wallpaperPath ? wallpaperPath : L"";
    }
    ctx->allowPrivacyScreen.store(true);
    NotifyHostStatusDirty(ctx);
}

OSMIUM_API int32_t Osmium_HostSendAuxData(void* hostHandle, const uint8_t* data, int32_t length)
{
    if (!hostHandle || !data || length <= 0 ||
        static_cast<size_t>(length) > proto::kMaxAuxDataPayload)
    {
        return 0;
    }

    auto* ctx = static_cast<HostSessionContext*>(hostHandle);
    if (!ctx->transport || ctx->stopFlag.load(std::memory_order_acquire))
    {
        return 0;
    }

    uint8_t pkt[sizeof(proto::AppPacketHeader) + proto::kMaxAuxDataPayload];
    memset(pkt, 0, sizeof(proto::AppPacketHeader));
    memcpy(pkt + sizeof(proto::AppPacketHeader), data, static_cast<size_t>(length));
    return ctx->transport->SendEncrypted(
               proto::AppPacketType::AuxData,
               pkt,
               sizeof(proto::AppPacketHeader) + static_cast<size_t>(length))
               ? 1
               : 0;
}

OSMIUM_API int32_t Osmium_StartClientEmbedded(
    void* transport,
    void* swapChainPanelIUnknown,
    int32_t initialWidth,
    int32_t initialHeight,
    float dpiScale,
    const OsmiumClientConfig* config,
    const OsmiumClientCallbacks* callbacks,
    void** outClientHandle)
{
    if (!transport || !swapChainPanelIUnknown || !config || !outClientHandle) return 0;

    auto* ctx = new EmbeddedClientContext();
    ctx->transport = static_cast<OsmiumTransport*>(transport);
    ctx->config = *config;
    if (config->preferredDecoderGpuId)
    {
        ctx->preferredDecoderGpuId = config->preferredDecoderGpuId;
    }
    ctx->config.windowTitle = nullptr;
    ctx->config.localMicDeviceId = nullptr;
    ctx->config.preferredDecoderGpuId = nullptr;
    if (callbacks) ctx->callbacks = *callbacks;
    ctx->mouseMode.store(config->mouseMode);
    ctx->enableHdr.store(0);
    ctx->enableYuv444.store(config->enableYuv444);

    if (!ctx->decoder.InitializeCompositionRenderer(
        static_cast<IUnknown*>(swapChainPanelIUnknown),
        initialWidth, initialHeight, dpiScale,
        config->enableVsync != 0,
        config->decoderPreference,
        config->enableHdr != 0,
        ctx->preferredDecoderGpuId))
    {
        delete ctx;
        return 0;
    }

    ctx->decoder.SetOverlayVisible(config->showPerformanceOverlay != 0);

    // Start network recv + render threads BEFORE audio device open and gamepad enumeration
    // so the initial VideoIdrRequest flies immediately and Keyframe #1 arrives in parallel.
    ctx->callbackThread = std::thread(EmbeddedClientCallbackLoop, ctx);
    ctx->recvThread = std::thread(EmbeddedClientRecvLoop, ctx);
    ctx->renderThread = std::thread(EmbeddedClientRenderLoop, ctx);

    {
        proto::ControlVideoParamsPayload vp{};
        vp.targetWidth = config->targetWidth;
        vp.targetHeight = config->targetHeight;
        vp.fps = config->fps;
        vp.bitrateKbps = config->bitrateKbps;
        vp.enableHdr = config->enableHdr;
        vp.enableYuv444 = config->enableYuv444;
        SendMustExecuteAction(ctx, proto::AppPacketType::ControlVideoParams, &vp, sizeof(vp));

        proto::ControlMouseModePayload mp{};
        mp.mouseMode = config->mouseMode;
        mp.hideHostCursor = (config->mouseMode == 0) ? 1 : 0;
        SendMustExecuteAction(ctx, proto::AppPacketType::ControlMouseMode, &mp, sizeof(mp));
    }

    ctx->audioPlayer.Initialize();

    int count = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&count);
    if (ids)
    {
        int slot = 0;
        for (int i = 0; i < count && slot < 4; ++i)
        {
            if (SDL_IsGamepad(ids[i]))
            {
                ctx->gamepads[slot] = SDL_OpenGamepad(ids[i]);
                ctx->gamepadIds[slot] = ids[i];
                if (ctx->gamepads[slot]) slot++;
                if (!config->multiController) break;
            }
        }
        SDL_free(ids);
    }

    *outClientHandle = ctx;
    return 1;
}

OSMIUM_API int32_t Osmium_AttachClientAudioTransport(void* clientHandle, void* audioTransport)
{
    if (!clientHandle || !audioTransport) return 0;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    auto* at = static_cast<OsmiumTransport*>(audioTransport);
    std::lock_guard<std::mutex> lock(ctx->audioAttachMutex);
    if (ctx->stopFlag.load(std::memory_order_acquire)) return 0;

    OsmiumTransport* prev = ctx->audioTransport.exchange(nullptr, std::memory_order_acq_rel);
    if (prev && prev != at)
    {
        prev->Close();
    }
    if (ctx->audioRecvThread.joinable())
    {
        if (ctx->audioRecvThread.get_id() == std::this_thread::get_id()) ctx->audioRecvThread.detach();
        else ctx->audioRecvThread.join();
    }

    at->SetKcpEnabled(false);
    ctx->audioTransport.store(at, std::memory_order_release);

    // Sync initial mute state immediately on the dedicated audio transport
    proto::AudioControlPayload ctrl{};
    ctrl.muted = ctx->audioMuted.load(std::memory_order_acquire) ? 1 : 0;
    at->SendEncrypted(proto::AppPacketType::AudioControl, &ctrl, sizeof(ctrl));

    ctx->audioRecvThread = std::thread(EmbeddedClientAudioRecvLoop, ctx, at);
    OSM_LOG_INFO("Client independent audio transport attached (route=%d)", at->GetTransportRoute());
    return 1;
}

OSMIUM_API void Osmium_StopClientEmbedded(void* clientHandle)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    ctx->stopFlag.store(true, std::memory_order_release);
    ctx->queueCv.notify_all();
    ctx->callbackCv.notify_all();

    ctx->micCapture.Stop();

    {
        std::lock_guard<std::mutex> lock(ctx->audioAttachMutex);
        OsmiumTransport* at = ctx->audioTransport.exchange(nullptr, std::memory_order_acq_rel);
        if (at)
        {
            proto::AppPacketHeader bye{};
            at->SendEncrypted(proto::AppPacketType::Disconnect, &bye, sizeof(bye));
            at->Close();
        }
    }

    if (ctx->transport)
    {
        proto::AppPacketHeader bye{};
        for (int i = 0; i < 4; ++i)
        {
            ctx->transport->SendEncrypted(proto::AppPacketType::Disconnect, &bye, sizeof(bye));
            if (i < 3) Sleep(3);
        }
        ctx->transport->Close();
    }

    auto curTid = std::this_thread::get_id();
    if (ctx->recvThread.joinable())
    {
        if (ctx->recvThread.get_id() == curTid) ctx->recvThread.detach();
        else ctx->recvThread.join();
    }
    if (ctx->audioRecvThread.joinable())
    {
        if (ctx->audioRecvThread.get_id() == curTid) ctx->audioRecvThread.detach();
        else ctx->audioRecvThread.join();
    }
    if (ctx->renderThread.joinable())
    {
        if (ctx->renderThread.get_id() == curTid) ctx->renderThread.detach();
        else ctx->renderThread.join();
    }
    if (ctx->callbackThread.joinable())
    {
        if (ctx->callbackThread.get_id() == curTid) ctx->callbackThread.detach();
        else ctx->callbackThread.join();
    }

    for (int i = 0; i < 4; ++i)
    {
        if (ctx->gamepads[i])
        {
            SDL_CloseGamepad(ctx->gamepads[i]);
            ctx->gamepads[i] = nullptr;
            ctx->gamepadIds[i] = 0;
        }
    }

    ctx->audioPlayer.Shutdown();
    ctx->decoder.Shutdown();
    delete ctx;
}

OSMIUM_API void Osmium_ClientResize(void* clientHandle, int32_t width, int32_t height, float dpiScale)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    ctx->decoder.OnWindowResized(width, height, dpiScale);
    ctx->queueCv.notify_all();
}

OSMIUM_API void Osmium_ClientSwitchDisplay(void* clientHandle, int32_t displayIndex)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;
    proto::ControlSwitchDisplayPayload pkt{};
    pkt.displayIndex = displayIndex;
    SendMustExecuteAction(ctx, proto::AppPacketType::ControlSwitchDisplay, &pkt, sizeof(pkt));
}

OSMIUM_API void Osmium_ClientUpdateVideoParams(
    void* clientHandle,
    int32_t targetWidth,
    int32_t targetHeight,
    int32_t fps,
    int32_t bitrateKbps,
    int32_t enableHdr,
    int32_t enableYuv444)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    ctx->enableYuv444.store(enableYuv444);
    ctx->decoder.SetHdrRequested(enableHdr != 0);
    if (!ctx->transport) return;

    proto::ControlVideoParamsPayload pkt{};
    pkt.targetWidth = targetWidth;
    pkt.targetHeight = targetHeight;
    pkt.fps = fps;
    pkt.bitrateKbps = bitrateKbps;
    pkt.enableHdr = enableHdr;
    pkt.enableYuv444 = enableYuv444;
    SendMustExecuteAction(ctx, proto::AppPacketType::ControlVideoParams, &pkt, sizeof(pkt));
}

OSMIUM_API void Osmium_ClientSetMouseMode(void* clientHandle, int32_t mouseMode, int32_t hideHostCursor)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    ctx->mouseMode.store(mouseMode);
    if (!ctx->transport) return;
    proto::ControlMouseModePayload pkt{};
    pkt.mouseMode = mouseMode;
    pkt.hideHostCursor = hideHostCursor;
    SendMustExecuteAction(ctx, proto::AppPacketType::ControlMouseMode, &pkt, sizeof(pkt));
}

OSMIUM_API void Osmium_ClientSetVirtualAudio(
    void* clientHandle,
    int32_t virtualSpeaker,
    int32_t virtualMic,
    const char* localMicDeviceId)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;

    proto::ControlVirtualAudioPayload pkt{};
    pkt.virtualSpeakerEnabled = virtualSpeaker ? 1 : 0;
    pkt.virtualMicEnabled = virtualMic ? 1 : 0;
    SendMustExecuteAction(ctx, proto::AppPacketType::ControlVirtualAudio, &pkt, sizeof(pkt));

    if (virtualMic)
    {
        std::string micId = localMicDeviceId ? localMicDeviceId : "";
        ctx->micCapture.Start(micId, [ctx](const uint8_t* opusData, int bytes, int sampleCount)
        {
            if (ctx->stopFlag.load(std::memory_order_acquire) || bytes <= 0 || bytes > 1350) return;
            OsmiumTransport* audioTx = ctx->audioTransport.load(std::memory_order_acquire);
            if (!audioTx || !audioTx->IsConnected()) return;
            std::vector<uint8_t> mpkt(sizeof(proto::AudioFrameHeader) + static_cast<size_t>(bytes));
            auto* hdr = reinterpret_cast<proto::AudioFrameHeader*>(mpkt.data());
            memset(hdr, 0, sizeof(*hdr));
            hdr->sequence = ctx->micSeqCounter.fetch_add(1, std::memory_order_relaxed);
            hdr->captureTimeUs = NowMicros();
            hdr->sampleRate = 48000;
            hdr->channels = 2;
            hdr->sampleCount = static_cast<uint16_t>(sampleCount);
            hdr->payloadBytes = static_cast<uint16_t>(bytes);
            memcpy(mpkt.data() + sizeof(proto::AudioFrameHeader), opusData, static_cast<size_t>(bytes));
            audioTx->SendEncrypted(proto::AppPacketType::ClientMicAudioFrame, mpkt.data(), mpkt.size());
        });
    }
    else
    {
        ctx->micCapture.Stop();
    }
}

OSMIUM_API void Osmium_ClientSendSystemAction(void* clientHandle, int32_t action)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;
    proto::ControlSystemActionPayload pkt{};
    pkt.action = action;
    SendMustExecuteAction(ctx, proto::AppPacketType::ControlSystemAction, &pkt, sizeof(pkt));
}

OSMIUM_API void Osmium_ClientSendKey(void* clientHandle, uint16_t vkCode, uint16_t scanCode, int32_t isDown,
                                     int32_t isExtended)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;
    proto::InputKeyPayload pkt{};
    pkt.vkCode = vkCode;
    pkt.scanCode = scanCode;
    pkt.isDown = isDown ? 1 : 0;
    pkt.isExtended = isExtended ? 1 : 0;
    std::lock_guard<std::mutex> il(ctx->inputStateMutex);
    if (vkCode < 256)
    {
        uint8_t& byte = ctx->heldKeys[vkCode >> 3];
        const uint8_t bit = static_cast<uint8_t>(1U << (vkCode & 7));
        if (isDown)
        {
            byte |= bit;
            ctx->heldKeyScan[vkCode] = scanCode;
            ctx->heldKeyExt[vkCode] = pkt.isExtended;
        }
        else
        {
            if ((byte & bit) == 0) return;
            byte &= static_cast<uint8_t>(~bit);
            ScheduleInputSyncBurstLocked(ctx);
        }
    }
    SendMustExecuteAction(ctx, proto::AppPacketType::InputKey, &pkt, sizeof(pkt));
}

OSMIUM_API void Osmium_ClientSendMouseMove(void* clientHandle, int32_t isAbsolute, float xOrDeltaX, float yOrDeltaY)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;
    if (isAbsolute)
    {
        ctx->lastAbsMouseX.store(xOrDeltaX, std::memory_order_relaxed);
        ctx->lastAbsMouseY.store(yOrDeltaY, std::memory_order_relaxed);
        ctx->hasLastAbsMouse.store(true, std::memory_order_release);
    }
    proto::InputMouseMovePayload pkt{};
    pkt.isAbsolute = isAbsolute ? 1 : 0;
    pkt.xOrDeltaX = xOrDeltaX;
    pkt.yOrDeltaY = yOrDeltaY;
    ctx->transport->SendEncrypted(proto::AppPacketType::InputMouseMove, &pkt, sizeof(pkt));
}

OSMIUM_API void Osmium_ClientSendMouseButton(void* clientHandle, uint8_t button, int32_t isDown)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;
    std::lock_guard<std::mutex> il(ctx->inputStateMutex);
    if (button >= 1 && button <= 8)
    {
        const uint8_t bit = static_cast<uint8_t>(1U << (button - 1));
        if (isDown)
        {
            ctx->heldMouseButtons |= bit;
        }
        else
        {
            if ((ctx->heldMouseButtons & bit) == 0) return;
            ctx->heldMouseButtons &= static_cast<uint8_t>(~bit);
            ScheduleInputSyncBurstLocked(ctx);
        }
    }
    if (ctx->transport->GetTransportRoute() != static_cast<int32_t>(TransportRoute::CloudRelay) &&
        ctx->hasLastAbsMouse.load(std::memory_order_acquire))
    {
        proto::InputMouseMovePayload mv{};
        mv.isAbsolute = 1;
        mv.xOrDeltaX = ctx->lastAbsMouseX.load(std::memory_order_relaxed);
        mv.yOrDeltaY = ctx->lastAbsMouseY.load(std::memory_order_relaxed);
        ctx->transport->SendEncrypted(proto::AppPacketType::InputMouseMove, &mv, sizeof(mv));
    }
    proto::InputMouseButtonPayload pkt{};
    pkt.button = button;
    pkt.isDown = isDown ? 1 : 0;
    SendMustExecuteAction(ctx, proto::AppPacketType::InputMouseButton, &pkt, sizeof(pkt));
}

OSMIUM_API void Osmium_ClientReleaseHeldInput(void* clientHandle, int32_t includeKeys)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;
    std::lock_guard<std::mutex> il(ctx->inputStateMutex);
    bool released = false;
    for (uint8_t button = 1; button <= 8; ++button)
    {
        const uint8_t bit = static_cast<uint8_t>(1U << (button - 1));
        if ((ctx->heldMouseButtons & bit) == 0) continue;
        ctx->heldMouseButtons &= static_cast<uint8_t>(~bit);
        proto::InputMouseButtonPayload pkt{};
        pkt.button = button;
        pkt.isDown = 0;
        SendMustExecuteAction(ctx, proto::AppPacketType::InputMouseButton, &pkt, sizeof(pkt));
        released = true;
    }
    for (uint16_t vk = 0; includeKeys && vk < 256; ++vk)
    {
        uint8_t& byte = ctx->heldKeys[vk >> 3];
        const uint8_t bit = static_cast<uint8_t>(1U << (vk & 7));
        if ((byte & bit) == 0) continue;
        byte &= static_cast<uint8_t>(~bit);
        proto::InputKeyPayload pkt{};
        pkt.vkCode = vk;
        pkt.scanCode = ctx->heldKeyScan[vk];
        pkt.isExtended = ctx->heldKeyExt[vk];
        pkt.isDown = 0;
        SendMustExecuteAction(ctx, proto::AppPacketType::InputKey, &pkt, sizeof(pkt));
        released = true;
    }
    if (released) ScheduleInputSyncBurstLocked(ctx);
}

OSMIUM_API void Osmium_ClientSendMouseWheel(void* clientHandle, int16_t deltaX, int16_t deltaY)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;
    proto::InputMouseWheelPayload pkt{};
    pkt.deltaX = deltaX;
    pkt.deltaY = deltaY;
    SendMustExecuteAction(ctx, proto::AppPacketType::InputMouseWheel, &pkt, sizeof(pkt));
}

OSMIUM_API void Osmium_ClientPollInput(void* clientHandle, int32_t windowFocused)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport) return;

    SDL_PumpEvents();
    if (!windowFocused && !ctx->config.backgroundGamepad) return;

    for (int i = 0; i < 4; ++i)
    {
        SDL_Gamepad* gp = ctx->gamepads[i];
        if (!gp) continue;

        uint16_t mask = 0;
        bool swapFace = ctx->config.swapFaceButtons != 0;
        if (SDL_GetGamepadButton(gp, swapFace ? SDL_GAMEPAD_BUTTON_EAST : SDL_GAMEPAD_BUTTON_SOUTH)) mask |= 0x1000;
        if (SDL_GetGamepadButton(gp, swapFace ? SDL_GAMEPAD_BUTTON_SOUTH : SDL_GAMEPAD_BUTTON_EAST)) mask |= 0x2000;
        if (SDL_GetGamepadButton(gp, swapFace ? SDL_GAMEPAD_BUTTON_NORTH : SDL_GAMEPAD_BUTTON_WEST)) mask |= 0x4000;
        if (SDL_GetGamepadButton(gp, swapFace ? SDL_GAMEPAD_BUTTON_WEST : SDL_GAMEPAD_BUTTON_NORTH)) mask |= 0x8000;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_UP)) mask |= 0x0001;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_DOWN)) mask |= 0x0002;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_LEFT)) mask |= 0x0004;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) mask |= 0x0008;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_START)) mask |= 0x0010;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_BACK)) mask |= 0x0020;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_LEFT_STICK)) mask |= 0x0040;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_RIGHT_STICK))mask |= 0x0080;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) mask |= 0x0100;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) mask |= 0x0200;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_GUIDE)) mask |= 0x0400;

        proto::InputGamepadPayload pkt{};
        pkt.controllerIndex = static_cast<uint8_t>(i);
        pkt.connected = 1;
        pkt.buttonsMask = mask;
        pkt.leftTrigger = static_cast<uint8_t>(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) >> 7);
        pkt.rightTrigger = static_cast<uint8_t>(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) >> 7);
        pkt.leftThumbX = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX);
        pkt.leftThumbY = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY);
        pkt.rightThumbX = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTX);
        pkt.rightThumbY = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTY);
        ctx->transport->SendEncrypted(proto::AppPacketType::InputGamepad, &pkt, sizeof(pkt));
    }
}

OSMIUM_API void Osmium_ClientSetOverlayVisible(void* clientHandle, int32_t visible)
{
    if (!clientHandle) return;
    static_cast<EmbeddedClientContext*>(clientHandle)->decoder.SetOverlayVisible(visible != 0);
}

OSMIUM_API void Osmium_ClientSetVsync(void* clientHandle, int32_t enableVsync)
{
    if (!clientHandle) return;
    static_cast<EmbeddedClientContext*>(clientHandle)->decoder.SetVsync(enableVsync != 0);
}

OSMIUM_API void Osmium_ClientSetMute(void* clientHandle, int32_t muted)
{
    if (!clientHandle) return;
    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    const bool isMuted = (muted != 0);
    ctx->audioMuted.store(isMuted, std::memory_order_release);
    ctx->audioPlayer.SetMuted(isMuted);

    proto::AudioControlPayload ctrl{};
    ctrl.muted = isMuted ? 1 : 0;
    OsmiumTransport* audioTx = ctx->audioTransport.load(std::memory_order_acquire);
    if (audioTx && audioTx->IsConnected())
    {
        audioTx->SendEncrypted(proto::AppPacketType::AudioControl, &ctrl, sizeof(ctrl));
    }
    else if (ctx->transport)
    {
        ctx->transport->SendEncrypted(proto::AppPacketType::AudioControl, &ctrl, sizeof(ctrl));
    }
}

OSMIUM_API int32_t Osmium_ClientSendAuxData(void* clientHandle, const uint8_t* data, int32_t length)
{
    if (!clientHandle || !data || length <= 0 ||
        static_cast<size_t>(length) > proto::kMaxAuxDataPayload)
    {
        return 0;
    }

    auto* ctx = static_cast<EmbeddedClientContext*>(clientHandle);
    if (!ctx->transport || ctx->stopFlag.load(std::memory_order_acquire) ||
        ctx->remoteEnded.load(std::memory_order_acquire))
    {
        return 0;
    }

    uint8_t pkt[sizeof(proto::AppPacketHeader) + proto::kMaxAuxDataPayload];
    memset(pkt, 0, sizeof(proto::AppPacketHeader));
    memcpy(pkt + sizeof(proto::AppPacketHeader), data, static_cast<size_t>(length));
    return ctx->transport->SendEncrypted(
               proto::AppPacketType::AuxData,
               pkt,
               sizeof(proto::AppPacketHeader) + static_cast<size_t>(length))
               ? 1
               : 0;
}

OSMIUM_API int32_t Osmium_RunClientSession(
    void* transport,
    const OsmiumClientConfig* config,
    const OsmiumClientCallbacks* callbacks)
{
    if (!transport || !config) return -1;
    auto* t = static_cast<OsmiumTransport*>(transport);

    g_ClientStopRequested.store(false);
    g_ClientOverlayToggleRequested.store(false);

    if (!SDL_WasInit(SDL_INIT_VIDEO))
    {
        if (!SDL_InitSubSystem(SDL_INIT_VIDEO))
        {
            OSM_LOG_ERROR("SDL_InitSubSystem(VIDEO) failed: %s", SDL_GetError());
            return -2;
        }
    }

    int initW = config->targetWidth > 0 ? std::min(config->targetWidth, 1600) : 1280;
    int initH = config->targetHeight > 0 ? std::min(config->targetHeight, 900) : 720;

    SDL_WindowFlags winFlags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (config->windowMode == 0) winFlags |= SDL_WINDOW_FULLSCREEN;
    else if (config->windowMode == 1) winFlags |= SDL_WINDOW_BORDERLESS | SDL_WINDOW_MAXIMIZED;

    const char* title = (config->windowTitle && *config->windowTitle) ? config->windowTitle : "Osmium Remote Session";
    SDL_Window* window = SDL_CreateWindow(title, initW, initH, winFlags);
    if (!window) return -3;

    HWND hwnd = static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window),
                                                         SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    if (!hwnd)
    {
        SDL_DestroyWindow(window);
        return -4;
    }

    if (config->keepAwake) SDL_DisableScreenSaver();

    ClientVideoDecoder decoder;
    const std::string preferredGpuId = config->preferredDecoderGpuId ? config->preferredDecoderGpuId : "";
    if (!decoder.InitializeRenderer(hwnd, config->enableVsync != 0, config->decoderPreference, preferredGpuId))
    {
        SDL_DestroyWindow(window);
        return -5;
    }
    decoder.SetOverlayVisible(config->showPerformanceOverlay != 0);

    ClientAudioPlayer audioPlayer;
    audioPlayer.Initialize();

    bool isFullscreen = (config->windowMode == 0);
    ClientInputCapture inputCapture;
    inputCapture.Initialize(window, t, *config, {
                                []() { g_ClientStopRequested.store(true); },
                                []() { g_ClientOverlayToggleRequested.store(true); },
                                [window, &isFullscreen]()
                                {
                                    isFullscreen = !isFullscreen;
                                    SDL_SetWindowFullscreen(window, isFullscreen);
                                }
                            });

    std::atomic<bool> recvStop{false};
    std::mutex queueMutex;
    std::condition_variable queueCv;
    std::deque<AssembledVideoFrame> frameQueue;
    SessionVideoDecodeGate decodeGate;
    std::atomic<uint32_t> receivedFrames{0};
    std::atomic<uint32_t> droppedFrames{0};
    std::atomic<uint64_t> bytesRecvWindow{0};
    std::atomic<bool> remoteEnded{false};

    std::thread recvThread([&]()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        std::map<uint32_t, PendingFrameChunks> pending;
        CompletedFrameRing completedFrames;
        uint32_t lastCompletedKeyFrameId = 0;
        uint32_t maxSeenFrameId = 0;
        uint64_t lastStalePurgeMs = NowMillis();
        uint64_t lastKeyNackCheckMs = lastStalePurgeMs;
        uint64_t lastPingMs = 0;
        std::vector<uint8_t> plain;

        while (!recvStop.load() && !g_ClientStopRequested.load())
        {
            uint64_t preNowMs = NowMillis();
            if (preNowMs - lastPingMs >= 250ULL)
            {
                lastPingMs = preNowMs;
                const uint32_t lossX100 = t->GetRecentLossPercentX100();
                const uint8_t lossSteps = static_cast<uint8_t>(std::min<uint32_t>(63U, (lossX100 + 19U) / 20U));
                proto::PingPongPayload ping{};
                ping.hdr.flags = proto::kPingFlagHasTelemetry | static_cast<uint8_t>(lossSteps << 1);
                ping.hdr.reserved = static_cast<uint16_t>(std::min<uint32_t>(65535U, t->GetLastRttMs()));
                ping.timestampUs = NowMicros();
                t->SendEncrypted(proto::AppPacketType::Ping, &ping, sizeof(ping));
            }
            int r = t->ReceiveEncrypted(plain, 8);
            if (r < 0)
            {
                remoteEnded.store(true);
                break;
            }
            uint64_t nowMs = NowMillis();
            if (!pending.empty() && (nowMs - lastKeyNackCheckMs) >= 15ULL)
            {
                lastKeyNackCheckMs = nowMs;
                SendKeyframeNacksIfNeeded(t, pending, maxSeenFrameId, nowMs, t->GetLastRttMs());
            }
            if (!pending.empty() && (nowMs - lastStalePurgeMs) >= 40)
            {
                lastStalePurgeMs = nowMs;
                const uint64_t rtt = t->GetLastRttMs();
                const bool isRelay = (t->GetTransportRoute() == static_cast<int32_t>(TransportRoute::CloudRelay));
                const uint64_t pStaleTimeoutMs = std::clamp<uint64_t>(rtt * 3ULL + 100ULL, 150ULL, 650ULL);
                const uint64_t keyStaleTimeoutMs =
                    isRelay ? pStaleTimeoutMs : std::clamp<uint64_t>(rtt * 4ULL + 350ULL, 500ULL, 1400ULL);
                bool purged = false;
                for (auto it = pending.begin(); it != pending.end();)
                {
                    const uint64_t itemTimeoutMs = it->second.isKeyFrame ? keyStaleTimeoutMs : pStaleTimeoutMs;
                    if (nowMs - it->second.createdMs > itemTimeoutMs)
                    {
                        it = pending.erase(it);
                        purged = true;
                    }
                    else
                    {
                        ++it;
                    }
                }
                if (purged)
                {
                    droppedFrames.fetch_add(1);
                }
            }
            if (r == 0 || plain.size() < sizeof(proto::AppPacketHeader)) continue;

            bytesRecvWindow.fetch_add(plain.size());
            auto type = static_cast<proto::AppPacketType>(plain[0]);

            const bool isVideoData =
                (type == proto::AppPacketType::VideoChunk && plain.size() > sizeof(proto::VideoChunkHeader));
            const bool isVideoParity =
                (type == proto::AppPacketType::VideoFecChunk && plain.size() > sizeof(proto::VideoFecHeader));
            if (isVideoData || isVideoParity)
            {
                AssembledVideoFrame frame;
                bool assembled = false;
                if (isVideoData)
                {
                    const auto* hdr = reinterpret_cast<const proto::VideoChunkHeader*>(plain.data());
                    if (hdr->frameId > maxSeenFrameId) maxSeenFrameId = hdr->frameId;
                    assembled = TryAssembleVideoChunk(
                        pending,
                        lastCompletedKeyFrameId,
                        hdr,
                        plain.data() + sizeof(proto::VideoChunkHeader),
                        plain.size() - sizeof(proto::VideoChunkHeader),
                        nowMs,
                        frame,
                        nullptr,
                        &completedFrames);
                }
                else
                {
                    const auto* fh = reinterpret_cast<const proto::VideoFecHeader*>(plain.data());
                    if (fh->frameId > maxSeenFrameId) maxSeenFrameId = fh->frameId;
                    assembled = TryAssembleVideoFecChunk(
                        pending,
                        lastCompletedKeyFrameId,
                        fh,
                        plain.data() + sizeof(proto::VideoFecHeader),
                        plain.size() - sizeof(proto::VideoFecHeader),
                        nowMs,
                        frame,
                        nullptr,
                        &completedFrames);
                }
                if (assembled)
                {
                    receivedFrames.fetch_add(1);
                    uint32_t queueDropped;
                    {
                        std::lock_guard<std::mutex> ql(queueMutex);
                        queueDropped = decodeGate.Enqueue(frameQueue, std::move(frame));
                    }
                    if (queueDropped) droppedFrames.fetch_add(queueDropped);
                    queueCv.notify_one();
                }
            }
            else if (type == proto::AppPacketType::AudioFrame && plain.size() >= sizeof(proto::AudioFrameHeader))
            {
                const auto* hdr = reinterpret_cast<const proto::AudioFrameHeader*>(plain.data());
                const size_t primaryEnd = sizeof(proto::AudioFrameHeader) + hdr->payloadBytes;
                if (plain.size() >= primaryEnd)
                {
                    const uint8_t* redPtr = nullptr;
                    int redLen = 0;
                    if ((hdr->hdr.flags & proto::kAudioFlagHasPrevRedundant) != 0 &&
                        hdr->redundantBytes > 0 &&
                        plain.size() >= primaryEnd + hdr->redundantBytes)
                    {
                        redPtr = plain.data() + primaryEnd;
                        redLen = hdr->redundantBytes;
                    }
                    audioPlayer.PushOpusFrame(
                        plain.data() + sizeof(proto::AudioFrameHeader),
                        hdr->payloadBytes, hdr->sampleRate, hdr->channels, hdr->sampleCount,
                        hdr->sequence, hdr->captureTimeUs, hdr->hdr.flags, redPtr, redLen);
                }
            }
            else if (type == proto::AppPacketType::Pong && plain.size() >= sizeof(proto::PingPongPayload))
            {
                const auto* pong = reinterpret_cast<const proto::PingPongPayload*>(plain.data());
                const uint64_t nowUs = NowMicros();
                if (nowUs >= pong->timestampUs)
                {
                    const uint64_t rttUs = nowUs - pong->timestampUs;
                    t->RecordRttMs(static_cast<uint32_t>(rttUs / 1000ULL));
                    if (pong->hostTimeUs > 0)
                    {
                        const int64_t midClientUs = static_cast<int64_t>(pong->timestampUs + (rttUs / 2ULL));
                        audioPlayer.RecordClockOffset(
                            midClientUs - static_cast<int64_t>(pong->hostTimeUs),
                            static_cast<uint32_t>(std::min<uint64_t>(rttUs, UINT32_MAX)));
                    }
                }
            }
            else if (type == proto::AppPacketType::Disconnect)
            {
                remoteEnded.store(true);
                break;
            }
        }
    });

    SendReliableIdrRequest(t);

    OsmiumClientStats stats{};
    stats.transportRoute = t->GetTransportRoute();
    CopyStringSafe(stats.peerEndpoint, sizeof(stats.peerEndpoint), t->GetActiveEndpointString());

    uint32_t decodedTotal = 0, renderedWindow = 0;
    double avgDecodeMs = 0.0;
    bool firedStarted = false, hasRenderedFirstFrame = false;
    uint64_t lastIdrReqMs = 0, lastStatsMs = NowMillis(), lastGamepadPollMs = 0;

    while (!g_ClientStopRequested.load() && !remoteEnded.load())
    {
        SDL_Event ev;
        while (SDL_PollEvent(&ev))
        {
            if (ev.type == SDL_EVENT_QUIT || ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
            {
                g_ClientStopRequested.store(true);
                break;
            }
            if (ev.type == SDL_EVENT_WINDOW_RESIZED) decoder.OnWindowResized(ev.window.data1, ev.window.data2);
            else if (ev.type == SDL_EVENT_WINDOW_FOCUS_GAINED)
            {
                inputCapture.OnFocusChanged(true, isFullscreen);
                if (config->muteOnFocusLoss) audioPlayer.SetMuted(false);
            }
            else if (ev.type == SDL_EVENT_WINDOW_FOCUS_LOST)
            {
                inputCapture.OnFocusChanged(false, isFullscreen);
                if (config->muteOnFocusLoss) audioPlayer.SetMuted(true);
            }
            inputCapture.ProcessSdlEvent(ev);
        }

        if (g_ClientOverlayToggleRequested.exchange(false)) decoder.ToggleOverlay();

        uint64_t nowMs = NowMillis();
        if (nowMs - lastGamepadPollMs >= 8)
        {
            lastGamepadPollMs = nowMs;
            inputCapture.PollGamepads();
        }

        const uint64_t curRttMs = t->GetLastRttMs();
        const uint64_t reorderGraceMs = std::clamp<uint64_t>(curRttMs / 2ULL + 25ULL, 25ULL, 140ULL);
        const uint64_t idrMinGapMs = std::clamp<uint64_t>(curRttMs + 140ULL, 220ULL, 900ULL);
        AssembledVideoFrame nextFrame;
        bool hasFrame = false;
        size_t queuedAfterPop = 0;
        {
            std::unique_lock<std::mutex> ql(queueMutex);
            if (frameQueue.empty()) queueCv.wait_for(ql, std::chrono::milliseconds(4));
            uint32_t gateDropped = 0;
            hasFrame = decodeGate.SelectNext(
                frameQueue, NowMillis(), gateDropped, nextFrame, reorderGraceMs);
            queuedAfterPop = frameQueue.size();
            if (gateDropped != 0) droppedFrames.fetch_add(gateDropped);
        }

        if (!hasFrame)
        {
            decoder.RepaintIfResized();
            if ((!hasRenderedFirstFrame || decodeGate.waitingForKeyframe) && (nowMs - lastIdrReqMs >= idrMinGapMs))
            {
                lastIdrReqMs = nowMs;
                SendReliableIdrRequest(t);
            }
            // Reorder grace leaves frames queued but nothing decodable; yield
            // instead of spinning the render loop.
            if (queuedAfterPop > 0) Sleep(1);
        }
        else
        {
            if (!hasRenderedFirstFrame && !nextFrame.isKeyFrame)
            {
                if (nowMs - lastIdrReqMs >= idrMinGapMs)
                {
                    lastIdrReqMs = nowMs;
                    SendReliableIdrRequest(t);
                }
            }
            else
            {
                double decMs = 0.0;
                stats.videoWidth = nextFrame.width;
                stats.videoHeight = nextFrame.height;
                stats.receivedFrames = receivedFrames.load();
                stats.droppedFrames = droppedFrames.load();
                stats.rttMs = t->GetLastRttMs();

                bool ok = decoder.DecodeAndRenderFrame(
                    nextFrame.codecId, nextFrame.isKeyFrame, nextFrame.width, nextFrame.height, nextFrame.colorFlags,
                    nextFrame.payload.data(), nextFrame.payload.size(), stats, decMs, queuedAfterPop > 0);

                if (ok)
                {
                    hasRenderedFirstFrame = true;
                    decodedTotal++;
                    renderedWindow++;
                    avgDecodeMs = avgDecodeMs * 0.85 + decMs * 0.15;
                    if (!firedStarted)
                    {
                        firedStarted = true;
                        if (callbacks && callbacks->onStarted)
                        {
                            callbacks->onStarted(nextFrame.width, nextFrame.height,
                                                 decoder.GetCodecName().c_str(), decoder.GetDecoderName().c_str());
                        }
                    }
                }
                else if (nowMs - lastIdrReqMs >= idrMinGapMs)
                {
                    lastIdrReqMs = nowMs;
                    SendReliableIdrRequest(t);
                }
            }
        }

        if (nowMs - lastStatsMs >= 500)
        {
            double sec = static_cast<double>(nowMs - lastStatsMs) / 1000.0;
            lastStatsMs = nowMs;
            uint64_t bytesWin = bytesRecvWindow.exchange(0);

            stats.receivedFrames = receivedFrames.load();
            stats.decodedFrames = decodedTotal;
            stats.renderedFrames = decodedTotal;
            stats.droppedFrames = droppedFrames.load();
            stats.fps = static_cast<double>(renderedWindow) / sec;
            stats.bitrateMbps = (static_cast<double>(bytesWin) * 8.0) / (sec * 1000000.0);
            stats.decodeLatencyMs = avgDecodeMs;
            stats.rttMs = t->GetLastRttMs();
            CopyStringSafe(stats.codecName, sizeof(stats.codecName), decoder.GetCodecName());
            CopyStringSafe(stats.decoderName, sizeof(stats.decoderName), decoder.GetDecoderName());
            renderedWindow = 0;

            if (callbacks && callbacks->onStatsUpdated) callbacks->onStatsUpdated(&stats);
        }
    }

    recvStop.store(true);
    proto::AppPacketHeader bye{};
    for (int i = 0; i < 4; ++i)
    {
        t->SendEncrypted(proto::AppPacketType::Disconnect, &bye, sizeof(bye));
        if (i < 3) Sleep(3);
    }
    t->Close();
    if (recvThread.joinable()) recvThread.join();

    inputCapture.Shutdown();
    audioPlayer.Shutdown();
    decoder.Shutdown();
    if (config->keepAwake) SDL_EnableScreenSaver();
    SDL_DestroyWindow(window);

    if (callbacks && callbacks->onEnded)
    {
        callbacks->onEnded(0, remoteEnded.load() ? "Host ended the session" : "Session closed by user");
    }
    return 0;
}

OSMIUM_API void Osmium_StopClientSession(void)
{
    g_ClientStopRequested.store(true);
}

OSMIUM_API void Osmium_ToggleClientOverlay(void)
{
    g_ClientOverlayToggleRequested.store(true);
}
