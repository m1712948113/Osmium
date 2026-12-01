#include "HostInputInjector.h"
#include "HostSystemAgent.h"
#include "DriverSetupHelper.h"
#include "UsbIpVirtualDevices.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace osmium
{
    HostInputInjector::HostInputInjector(bool allowAgentForwarding)
        : m_AllowAgentForwarding(allowAgentForwarding)
    {
    }

    HostInputInjector::~HostInputInjector()
    {
        {
            std::lock_guard<std::mutex> lock(m_AgentMutex);
            CloseAgentPipeLocked();
        }
        if (m_LastInputDesk)
        {
            CloseDesktop(m_LastInputDesk);
            m_LastInputDesk = nullptr;
        }
    }

    void HostInputInjector::SetTargetDisplayRect(RECT rect)
    {
        {
            std::lock_guard<std::mutex> lock(m_RectMutex);
            m_DisplayRect = rect;
            if (m_Touch) m_Touch->SetTargetDisplayRect(rect);
        }
        m_AgentRectDirty.store(true);
    }

    bool HostInputInjector::WillUseVirtualMouse(const uint8_t* data, size_t len) const
    {
        if (!m_UseVirtualMouse.load() || !m_VirtualDevices || !m_VirtualDevices->HasActiveHidConsumer())
        {
            return false;
        }
        if (!data || len < sizeof(proto::AppPacketHeader))
        {
            return false;
        }

        const auto* hdr = reinterpret_cast<const proto::AppPacketHeader*>(data);
        switch (static_cast<proto::AppPacketType>(hdr->type))
        {
        case proto::AppPacketType::InputMouseMove:
            if (len >= sizeof(proto::InputMouseMovePayload))
            {
                const auto* pkt = reinterpret_cast<const proto::InputMouseMovePayload*>(data);
                return !pkt->isAbsolute;
            }
            return false;
        case proto::AppPacketType::InputMouseButton:
            return len >= sizeof(proto::InputMouseButtonPayload);
        case proto::AppPacketType::InputMouseWheel:
            return len >= sizeof(proto::InputMouseWheelPayload);
        default:
            return false;
        }
    }

    void HostInputInjector::CloseAgentPipeLocked()
    {
        if (m_AgentPipe != INVALID_HANDLE_VALUE)
        {
            CloseHandle(m_AgentPipe);
            m_AgentPipe = INVALID_HANDLE_VALUE;
        }
    }

    bool HostInputInjector::EnsureAgentConnectedLocked()
    {
        if (!m_AllowAgentForwarding)
        {
            return false;
        }

        static const bool s_RunningAsSystem = DriverSetupHelper::IsRunningAsSystem();
        if (s_RunningAsSystem)
        {
            return false;
        }

        if (m_AgentPipe != INVALID_HANDLE_VALUE)
        {
            return true;
        }

        const uint64_t nowMs = NowMillis();
        if (m_LastAgentProbeMs != 0 && (nowMs - m_LastAgentProbeMs) < 1500)
        {
            return false;
        }
        m_LastAgentProbeMs = nowMs;

        DWORD mySid = 0;
        if (!ProcessIdToSessionId(GetCurrentProcessId(), &mySid))
        {
            return false;
        }

        std::wstring pipeName = HostSystemAgent::GetInputAgentPipeName(mySid);
        auto tryOpenPipe = [&]() -> HANDLE
        {
            HANDLE h = CreateFileW(
                pipeName.c_str(),
                GENERIC_READ | GENERIC_WRITE,
                0,
                nullptr,
                OPEN_EXISTING,
                0,
                nullptr);
            if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY)
            {
                if (WaitNamedPipeW(pipeName.c_str(), 150))
                {
                    h = CreateFileW(
                        pipeName.c_str(),
                        GENERIC_READ | GENERIC_WRITE,
                        0,
                        nullptr,
                        OPEN_EXISTING,
                        0,
                        nullptr);
                }
            }
            return h;
        };

        HANDLE h = tryOpenPipe();
        if (h == INVALID_HANDLE_VALUE)
        {
            if (HostSystemAgent::RequestServiceEnsureInputAgent(1500))
            {
                h = tryOpenPipe();
            }
        }

        if (h == INVALID_HANDLE_VALUE)
        {
            return false;
        }

        DWORD mode = PIPE_READMODE_MESSAGE;
        SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
        m_AgentPipe = h;
        m_AgentRectDirty.store(true);
        m_LoggedAgentErr = false;
        OSM_LOG_INFO("HostInputInjector connected to SYSTEM input agent (session=%lu)", mySid);
        return true;
    }

    bool HostInputInjector::SendAgentMessageLocked(AgentInputOp op, const void* payload, size_t payloadLen)
    {
        if (m_AgentPipe == INVALID_HANDLE_VALUE || payloadLen > 65536)
        {
            return false;
        }

        const size_t totalLen = sizeof(AgentInputMsgHeader) + payloadLen;
        AgentInputMsgHeader hdr{};
        hdr.magic = kAgentInputMagic;
        hdr.op = static_cast<uint8_t>(op);
        hdr.payloadLen = static_cast<uint32_t>(payloadLen);

        uint8_t stackBuf[512];
        std::vector<uint8_t> heapBuf;
        uint8_t* buf = stackBuf;
        if (totalLen > sizeof(stackBuf))
        {
            heapBuf.resize(totalLen);
            buf = heapBuf.data();
        }

        memcpy(buf, &hdr, sizeof(hdr));
        if (payloadLen > 0 && payload)
        {
            memcpy(buf + sizeof(hdr), payload, payloadLen);
        }

        DWORD written = 0;
        BOOL ok = WriteFile(m_AgentPipe, buf, static_cast<DWORD>(totalLen), &written, nullptr);
        if (!ok || written != static_cast<DWORD>(totalLen))
        {
            DWORD err = GetLastError();
            CloseAgentPipeLocked();
            if (!m_LoggedAgentErr)
            {
                m_LoggedAgentErr = true;
                OSM_LOG_WARN("HostInputInjector write to SYSTEM input agent failed (err=%lu), falling back locally",
                             err);
            }
            const uint64_t nowMs = NowMillis();
            m_LastAgentProbeMs = (nowMs > 1200) ? (nowMs - 1200) : 0;
            return false;
        }
        return true;
    }

    bool HostInputInjector::TryForwardPacketToAgent(const uint8_t* data, size_t len)
    {
        std::lock_guard<std::mutex> lock(m_AgentMutex);
        if (!EnsureAgentConnectedLocked())
        {
            return false;
        }

        if (m_AgentRectDirty.exchange(false))
        {
            RECT rect{};
            {
                std::lock_guard<std::mutex> rlock(m_RectMutex);
                rect = m_DisplayRect;
            }
            if (!SendAgentMessageLocked(AgentInputOp::SetDisplayRect, &rect, sizeof(rect)))
            {
                m_AgentRectDirty.store(true);
                return false;
            }
        }

        return SendAgentMessageLocked(AgentInputOp::InjectPacket, data, len);
    }

    bool HostInputInjector::TryForwardReleaseAllToAgent()
    {
        std::lock_guard<std::mutex> lock(m_AgentMutex);
        if (!EnsureAgentConnectedLocked())
        {
            return false;
        }
        return SendAgentMessageLocked(AgentInputOp::ReleaseAllInputs, nullptr, 0);
    }

    void HostInputInjector::InjectPacket(const uint8_t* data, size_t len)
    {
        if (!m_Enabled.load() || !data || len < sizeof(proto::AppPacketHeader)) return;

        const auto* hdr = reinterpret_cast<const proto::AppPacketHeader*>(data);
        const auto pktType = static_cast<proto::AppPacketType>(hdr->type);
        const bool isInputPkt =
            pktType == proto::AppPacketType::InputKey ||
            pktType == proto::AppPacketType::InputMouseMove ||
            pktType == proto::AppPacketType::InputMouseButton ||
            pktType == proto::AppPacketType::InputMouseWheel ||
            pktType == proto::AppPacketType::InputUnicodeText ||
            pktType == proto::AppPacketType::InputTouch;

        if (!isInputPkt) return;

        if (pktType == proto::AppPacketType::InputKey && len >= sizeof(proto::InputKeyPayload))
        {
            InjectKey(*reinterpret_cast<const proto::InputKeyPayload*>(data));
            return;
        }
        if (pktType == proto::AppPacketType::InputMouseButton && len >= sizeof(proto::InputMouseButtonPayload))
        {
            InjectMouseButton(*reinterpret_cast<const proto::InputMouseButtonPayload*>(data));
            return;
        }

        if (m_AllowAgentForwarding && !WillUseVirtualMouse(data, len))
        {
            if (TryForwardPacketToAgent(data, len))
            {
                return;
            }
        }

        switch (pktType)
        {
        case proto::AppPacketType::InputMouseMove:
            if (len >= sizeof(proto::InputMouseMovePayload))
            {
                HandleMouseMove(*reinterpret_cast<const proto::InputMouseMovePayload*>(data));
            }
            break;
        case proto::AppPacketType::InputMouseWheel:
            if (len >= sizeof(proto::InputMouseWheelPayload))
            {
                HandleMouseWheel(*reinterpret_cast<const proto::InputMouseWheelPayload*>(data));
            }
            break;
        case proto::AppPacketType::InputUnicodeText:
            HandleUnicodeText(data, len);
            break;
        case proto::AppPacketType::InputTouch:
            HandleTouch(data, len);
            break;
        default:
            break;
        }
    }

    namespace
    {
        uint8_t HidButtonBit(uint8_t button)
        {
            switch (button)
            {
            case 1: return 0x01;
            case 3: return 0x02;
            case 2: return 0x04;
            case 4: return 0x08;
            case 5: return 0x10;
            default: return 0;
            }
        }
    }

    HeldInputRoute HostInputInjector::RouteMouseButton(const proto::InputMouseButtonPayload& pkt,
                                                       HeldInputRoute forced)
    {
        const uint8_t hidBit = HidButtonBit(pkt.button);
        const bool useHid = (forced == HeldInputRoute::None)
                                ? (m_UseVirtualMouse.load() && m_VirtualDevices &&
                                    m_VirtualDevices->HasActiveHidConsumer())
                                : (forced == HeldInputRoute::VirtualHid);
        if (useHid && hidBit != 0 && m_VirtualDevices)
        {
            m_VirtualDevices->PushMouseButton(hidBit, pkt.isDown != 0);
            return HeldInputRoute::VirtualHid;
        }
        if (forced != HeldInputRoute::Local && m_AllowAgentForwarding &&
            TryForwardPacketToAgent(reinterpret_cast<const uint8_t*>(&pkt), sizeof(pkt)))
        {
            return HeldInputRoute::Agent;
        }
        HandleMouseButtonLocal(pkt);
        return HeldInputRoute::Local;
    }

    HeldInputRoute HostInputInjector::RouteKey(const proto::InputKeyPayload& pkt, HeldInputRoute forced)
    {
        if (forced == HeldInputRoute::VirtualHid)
        {
            RebuildVirtualKeyboardReport();
            return HeldInputRoute::VirtualHid;
        }
        if (forced != HeldInputRoute::Local && m_AllowAgentForwarding &&
            TryForwardPacketToAgent(reinterpret_cast<const uint8_t*>(&pkt), sizeof(pkt)))
        {
            return HeldInputRoute::Agent;
        }
        HandleKey(pkt);
        return HeldInputRoute::Local;
    }

    void HostInputInjector::InjectMouseButton(const proto::InputMouseButtonPayload& pkt)
    {
        const int idx = static_cast<int>(pkt.button) - 1;
        if (idx < 0 || idx >= 8)
        {
            RouteMouseButton(pkt, HeldInputRoute::None);
            return;
        }
        if (pkt.isDown)
        {
            const HeldInputRoute route = RouteMouseButton(pkt, HeldInputRoute::None);
            std::lock_guard<std::mutex> lock(m_HeldMutex);
            m_HeldButtons[idx] = route;
            return;
        }
        HeldInputRoute held = HeldInputRoute::None;
        {
            std::lock_guard<std::mutex> lock(m_HeldMutex);
            held = m_HeldButtons[idx];
            m_HeldButtons[idx] = HeldInputRoute::None;
        }
        // Nothing we pressed: a duplicate/late release (already reconciled) or a button the local
        // host user is holding; injecting it would only produce a stray button-up.
        if (held == HeldInputRoute::None) return;
        RouteMouseButton(pkt, held);
    }

    uint8_t HostInputInjector::VkToHidModifier(uint16_t vk)
    {
        switch (vk)
        {
        case VK_LCONTROL: return 0x01;
        case VK_LSHIFT: return 0x02;
        case VK_LMENU: return 0x04;
        case VK_LWIN: return 0x08;
        case VK_RCONTROL: return 0x10;
        case VK_RSHIFT: return 0x20;
        case VK_RMENU: return 0x40;
        case VK_RWIN: return 0x80;
        // Generic modifier VKs used by some clients.
        case VK_CONTROL: return 0x01;
        case VK_SHIFT: return 0x02;
        case VK_MENU: return 0x04;
        default: return 0;
        }
    }

    uint8_t HostInputInjector::VkToHidUsage(uint16_t vk)
    {
        if (vk >= 'A' && vk <= 'Z') return static_cast<uint8_t>(0x04 + (vk - 'A'));
        if (vk >= '1' && vk <= '9') return static_cast<uint8_t>(0x1E + (vk - '1'));
        if (vk == '0') return 0x27;
        if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return static_cast<uint8_t>(0x62 - (vk - VK_NUMPAD0));
        if (vk >= VK_F1 && vk <= VK_F12) return static_cast<uint8_t>(0x3A + (vk - VK_F1));
        switch (vk)
        {
        case VK_RETURN: return 0x28;
        case VK_ESCAPE: return 0x29;
        case VK_BACK: return 0x2A;
        case VK_TAB: return 0x2B;
        case VK_SPACE: return 0x2C;
        case VK_OEM_MINUS: return 0x2D;
        case VK_OEM_PLUS: return 0x2E;
        case VK_OEM_4: return 0x2F;
        case VK_OEM_6: return 0x30;
        case VK_OEM_5: return 0x31;
        case VK_OEM_1: return 0x33;
        case VK_OEM_7: return 0x34;
        case VK_OEM_3: return 0x35;
        case VK_OEM_COMMA: return 0x36;
        case VK_OEM_PERIOD: return 0x37;
        case VK_OEM_2: return 0x38;
        case VK_CAPITAL: return 0x39;
        case VK_SNAPSHOT: return 0x46;
        case VK_SCROLL: return 0x47;
        case VK_PAUSE: return 0x48;
        case VK_INSERT: return 0x49;
        case VK_HOME: return 0x4A;
        case VK_PRIOR: return 0x4B;
        case VK_DELETE: return 0x4C;
        case VK_END: return 0x4D;
        case VK_NEXT: return 0x4E;
        case VK_RIGHT: return 0x4F;
        case VK_LEFT: return 0x50;
        case VK_DOWN: return 0x51;
        case VK_UP: return 0x52;
        case VK_NUMLOCK: return 0x53;
        case VK_DIVIDE: return 0x54;
        case VK_MULTIPLY: return 0x55;
        case VK_SUBTRACT: return 0x56;
        case VK_ADD: return 0x57;
        case VK_DECIMAL: return 0x63;
        default: return 0;
        }
    }

    void HostInputInjector::RebuildVirtualKeyboardReport()
    {
        if (!m_VirtualDevices) return;
        VirtualKeyboardReport report{};
        {
            std::lock_guard<std::mutex> lock(m_HeldMutex);
            int slot = 0;
            for (int vk = 0; vk < 256; ++vk)
            {
                if (m_HeldKeys[vk].route != HeldInputRoute::VirtualHid) continue;
                const uint8_t modifier = VkToHidModifier(static_cast<uint16_t>(vk));
                if (modifier != 0)
                {
                    report.modifiers = static_cast<uint8_t>(report.modifiers | modifier);
                    continue;
                }
                const uint8_t usage = VkToHidUsage(static_cast<uint16_t>(vk));
                if (usage != 0 && slot < 6) report.keys[slot++] = usage;
            }
        }
        m_VirtualDevices->PushKeyboardReport(report);
    }

    bool HostInputInjector::TryVirtualKey(const proto::InputKeyPayload& pkt)
    {
        if (!m_VirtualDevices || !m_VirtualDevices->HasActiveKeyboardConsumer()) return false;
        if (pkt.vkCode >= 256) return false;
        const uint8_t modifier = VkToHidModifier(pkt.vkCode);
        const uint8_t usage = VkToHidUsage(pkt.vkCode);
        if (modifier == 0 && usage == 0) return false;
        if (!pkt.isDown) return false;
        {
            std::lock_guard<std::mutex> lock(m_HeldMutex);
            m_HeldKeys[pkt.vkCode] = {HeldInputRoute::VirtualHid, pkt.isExtended, pkt.scanCode};
        }
        RebuildVirtualKeyboardReport();
        return true;
    }

    void HostInputInjector::InjectKey(const proto::InputKeyPayload& pkt)
    {
        if (pkt.vkCode >= 256)
        {
            RouteKey(pkt, HeldInputRoute::None);
            return;
        }
        if (pkt.isDown)
        {
            if (TryVirtualKey(pkt)) return;
            const HeldInputRoute route = RouteKey(pkt, HeldInputRoute::None);
            std::lock_guard<std::mutex> lock(m_HeldMutex);
            m_HeldKeys[pkt.vkCode] = {route, pkt.isExtended, pkt.scanCode};
            return;
        }

        HeldInputRoute held = HeldInputRoute::None;
        bool virtualHeld = false;
        {
            std::lock_guard<std::mutex> lock(m_HeldMutex);
            held = m_HeldKeys[pkt.vkCode].route;
            virtualHeld = (held == HeldInputRoute::VirtualHid);
            m_HeldKeys[pkt.vkCode] = {};
        }
        if (virtualHeld)
        {
            RebuildVirtualKeyboardReport();
            return;
        }
        if (held == HeldInputRoute::None) return;
        RouteKey(pkt, held);
    }

    void HostInputInjector::ReconcileHeldInput(uint8_t heldButtons, const uint8_t* heldKeys32)
    {
        HeldInputRoute buttons[8]{};
        HeldKey keys[256]{};
        bool any = false;
        {
            std::lock_guard<std::mutex> lock(m_HeldMutex);
            for (int i = 0; i < 8; ++i)
            {
                if (m_HeldButtons[i] != HeldInputRoute::None && (heldButtons & (1U << i)) == 0)
                {
                    buttons[i] = m_HeldButtons[i];
                    m_HeldButtons[i] = HeldInputRoute::None;
                    any = true;
                }
            }
            for (int vk = 0; vk < 256; ++vk)
            {
                const bool clientHeld = heldKeys32 && (heldKeys32[vk >> 3] & (1U << (vk & 7))) != 0;
                if (m_HeldKeys[vk].route != HeldInputRoute::None && !clientHeld)
                {
                    keys[vk] = m_HeldKeys[vk];
                    m_HeldKeys[vk] = {};
                    any = true;
                }
            }
        }
        if (!any) return;

        for (int i = 0; i < 8; ++i)
        {
            if (buttons[i] == HeldInputRoute::None) continue;
            proto::InputMouseButtonPayload up{};
            up.hdr.type = static_cast<uint8_t>(proto::AppPacketType::InputMouseButton);
            up.button = static_cast<uint8_t>(i + 1);
            up.isDown = 0;
            RouteMouseButton(up, buttons[i]);
            OSM_LOG_INFO("HostInputInjector released stale mouse button %d (route=%d)", i + 1,
                         static_cast<int>(buttons[i]));
        }
        for (int vk = 0; vk < 256; ++vk)
        {
            if (keys[vk].route == HeldInputRoute::None) continue;
            proto::InputKeyPayload up{};
            up.hdr.type = static_cast<uint8_t>(proto::AppPacketType::InputKey);
            up.vkCode = static_cast<uint16_t>(vk);
            up.scanCode = keys[vk].scanCode;
            up.isExtended = keys[vk].isExtended;
            up.isDown = 0;
            RouteKey(up, keys[vk].route);
            OSM_LOG_INFO("HostInputInjector released stale key vk=0x%02X (route=%d)", vk,
                         static_cast<int>(keys[vk].route));
        }
    }

    void HostInputInjector::ReleaseHeldInput()
    {
        ReconcileHeldInput(0, nullptr);
    }

    bool HostInputInjector::HasHeldInput() const
    {
        std::lock_guard<std::mutex> lock(m_HeldMutex);
        for (const auto route : m_HeldButtons)
        {
            if (route != HeldInputRoute::None) return true;
        }
        for (const auto& key : m_HeldKeys)
        {
            if (key.route != HeldInputRoute::None) return true;
        }
        return false;
    }

    void HostInputInjector::ReleaseAllInputs()
    {
        ReleaseHeldInput();
        {
            std::lock_guard<std::mutex> lock(m_RectMutex);
            if (m_Touch) m_Touch->ReleaseAll();
        }

        if (m_AllowAgentForwarding && TryForwardReleaseAllToAgent())
        {
            if (m_LastInputDesk)
            {
                CloseDesktop(m_LastInputDesk);
                m_LastInputDesk = nullptr;
            }
            return;
        }

        HostSystemAgent::SyncThreadDesktopToInput(&m_LastInputDesk);

        const WORD modifiers[] = {VK_LCONTROL, VK_RCONTROL, VK_LSHIFT, VK_RSHIFT, VK_LMENU, VK_RMENU, VK_LWIN, VK_RWIN};
        for (WORD vk : modifiers)
        {
            if (GetAsyncKeyState(vk) & 0x8000)
            {
                INPUT in{};
                in.type = INPUT_KEYBOARD;
                in.ki.wVk = vk;
                in.ki.dwFlags = KEYEVENTF_KEYUP | ((vk == VK_RCONTROL || vk == VK_RMENU || vk == VK_LWIN || vk ==
                                                       VK_RWIN)
                                                       ? KEYEVENTF_EXTENDEDKEY
                                                       : 0);
                SendInput(1, &in, sizeof(INPUT));
            }
        }
        if (m_LastInputDesk)
        {
            CloseDesktop(m_LastInputDesk);
            m_LastInputDesk = nullptr;
        }
    }

    namespace
    {
        UINT SendInputWithDesktopRetry(INPUT& input, HDESK* lastDesk)
        {
            UINT sent = SendInput(1, &input, sizeof(INPUT));
            if (sent == 0)
            {
                if (lastDesk && *lastDesk)
                {
                    CloseDesktop(*lastDesk);
                    *lastDesk = nullptr;
                }
                HostSystemAgent::SyncThreadDesktopToInput(lastDesk);
                sent = SendInput(1, &input, sizeof(INPUT));
            }
            return sent;
        }
    }

    void HostInputInjector::HandleKey(const proto::InputKeyPayload& pkt)
    {
        HostSystemAgent::SyncThreadDesktopToInput(&m_LastInputDesk);

        INPUT input{};
        input.type = INPUT_KEYBOARD;
        input.ki.wVk = pkt.vkCode;
        input.ki.wScan = pkt.scanCode;
        if (pkt.scanCode == 0 && pkt.vkCode != 0)
        {
            input.ki.wScan = static_cast<WORD>(MapVirtualKeyW(pkt.vkCode, MAPVK_VK_TO_VSC));
        }
        DWORD flags = 0;
        if (!pkt.isDown) flags |= KEYEVENTF_KEYUP;
        if (pkt.isExtended) flags |= KEYEVENTF_EXTENDEDKEY;
        input.ki.dwFlags = flags;
        SendInputWithDesktopRetry(input, &m_LastInputDesk);
    }

    void HostInputInjector::HandleMouseMove(const proto::InputMouseMovePayload& pkt)
    {
        if (m_UseVirtualMouse.load() && !pkt.isAbsolute && m_VirtualDevices && m_VirtualDevices->HasActiveHidConsumer())
        {
            int32_t dx = static_cast<int32_t>(std::lround(pkt.xOrDeltaX));
            int32_t dy = static_cast<int32_t>(std::lround(pkt.yOrDeltaY));
            if (dx != 0 || dy != 0)
            {
                m_VirtualDevices->PushMouseDelta(
                    static_cast<int16_t>(std::clamp(dx, -32767, 32767)),
                    static_cast<int16_t>(std::clamp(dy, -32767, 32767)));
            }
            return;
        }

        HostSystemAgent::SyncThreadDesktopToInput(&m_LastInputDesk);

        INPUT input{};
        input.type = INPUT_MOUSE;
        double targetScreenX = 0.0;
        double targetScreenY = 0.0;

        if (pkt.isAbsolute)
        {
            RECT disp{};
            {
                std::lock_guard<std::mutex> lock(m_RectMutex);
                disp = m_DisplayRect;
            }
            int dispW = std::max(1L, disp.right - disp.left);
            int dispH = std::max(1L, disp.bottom - disp.top);
            int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
            int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
            int vw = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
            int vh = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));

            double nx = std::clamp(static_cast<double>(pkt.xOrDeltaX), 0.0, 1.0);
            double ny = std::clamp(static_cast<double>(pkt.yOrDeltaY), 0.0, 1.0);

            targetScreenX = disp.left + nx * static_cast<double>(std::max(1, dispW - 1));
            targetScreenY = disp.top + ny * static_cast<double>(std::max(1, dispH - 1));

            const bool multiMon = (vx != 0 || vy != 0 || vw != dispW || vh != dispH || disp.left != 0 || disp.top != 0);
            if (multiMon)
            {
                LONG absX = static_cast<LONG>(std::lround(
                    ((targetScreenX - vx) * 65535.0) / static_cast<double>(std::max(1, vw - 1))));
                LONG absY = static_cast<LONG>(std::lround(
                    ((targetScreenY - vy) * 65535.0) / static_cast<double>(std::max(1, vh - 1))));
                input.mi.dx = std::clamp(absX, 0L, 65535L);
                input.mi.dy = std::clamp(absY, 0L, 65535L);
                input.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
            }
            else
            {
                LONG absX = static_cast<LONG>(std::lround(
                    (targetScreenX * 65535.0) / static_cast<double>(std::max(1, dispW - 1))));
                LONG absY = static_cast<LONG>(std::lround(
                    (targetScreenY * 65535.0) / static_cast<double>(std::max(1, dispH - 1))));
                input.mi.dx = std::clamp(absX, 0L, 65535L);
                input.mi.dy = std::clamp(absY, 0L, 65535L);
                input.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
            }
        }
        else
        {
            input.mi.dx = static_cast<LONG>(std::lround(pkt.xOrDeltaX));
            input.mi.dy = static_cast<LONG>(std::lround(pkt.yOrDeltaY));
            input.mi.dwFlags = MOUSEEVENTF_MOVE;
        }

        UINT sent = SendInput(1, &input, sizeof(INPUT));
        if (sent == 0)
        {
            DWORD err = GetLastError();
            if (!m_LoggedSendErr)
            {
                m_LoggedSendErr = true;
                OSM_LOG_WARN("Host SendInput(mouse move) failed (err=%lu, abs=%d)", err, pkt.isAbsolute ? 1 : 0);
            }
            if (pkt.isAbsolute)
            {
                SetCursorPos(static_cast<int>(std::lround(targetScreenX)),
                             static_cast<int>(std::lround(targetScreenY)));
            }
        }
        else if (!m_LoggedFirstMove)
        {
            m_LoggedFirstMove = true;
            OSM_LOG_INFO("Host mouse input active (abs=%d)", pkt.isAbsolute ? 1 : 0);
        }
    }

    void HostInputInjector::HandleMouseButtonLocal(const proto::InputMouseButtonPayload& pkt)
    {
        HostSystemAgent::SyncThreadDesktopToInput(&m_LastInputDesk);

        INPUT input{};
        input.type = INPUT_MOUSE;

        switch (pkt.button)
        {
        case 1: input.mi.dwFlags = pkt.isDown ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
            break;
        case 2: input.mi.dwFlags = pkt.isDown ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
            break;
        case 3: input.mi.dwFlags = pkt.isDown ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
            break;
        case 4: input.mi.dwFlags = pkt.isDown ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
            input.mi.mouseData = XBUTTON1;
            break;
        case 5: input.mi.dwFlags = pkt.isDown ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
            input.mi.mouseData = XBUTTON2;
            break;
        default: return;
        }

        if (SendInputWithDesktopRetry(input, &m_LastInputDesk) == 0 && !m_LoggedSendErr)
        {
            m_LoggedSendErr = true;
            OSM_LOG_WARN("Host SendInput(mouse button %u) failed (err=%lu)", pkt.button, GetLastError());
        }
    }

    void HostInputInjector::HandleMouseWheel(const proto::InputMouseWheelPayload& pkt)
    {
        if (m_UseVirtualMouse.load() && m_VirtualDevices && m_VirtualDevices->HasActiveHidConsumer())
        {
            m_WheelAccumY += static_cast<int32_t>(pkt.deltaY);
            int32_t stepsY = m_WheelAccumY / WHEEL_DELTA;
            m_WheelAccumY -= stepsY * WHEEL_DELTA;

            m_WheelAccumX += static_cast<int32_t>(pkt.deltaX);
            int32_t stepsX = m_WheelAccumX / WHEEL_DELTA;
            m_WheelAccumX -= stepsX * WHEEL_DELTA;

            if (stepsY != 0 || stepsX != 0)
            {
                m_VirtualDevices->PushMouseWheel(
                    static_cast<int8_t>(std::clamp<int32_t>(stepsY, -127, 127)),
                    static_cast<int8_t>(std::clamp<int32_t>(stepsX, -127, 127)));
            }
            return;
        }

        HostSystemAgent::SyncThreadDesktopToInput(&m_LastInputDesk);

        if (pkt.deltaY != 0)
        {
            INPUT input{};
            input.type = INPUT_MOUSE;
            input.mi.dwFlags = MOUSEEVENTF_WHEEL;
            input.mi.mouseData = static_cast<DWORD>(static_cast<int32_t>(pkt.deltaY));
            SendInputWithDesktopRetry(input, &m_LastInputDesk);
        }
        if (pkt.deltaX != 0)
        {
            INPUT input{};
            input.type = INPUT_MOUSE;
            input.mi.dwFlags = MOUSEEVENTF_HWHEEL;
            input.mi.mouseData = static_cast<DWORD>(static_cast<int32_t>(pkt.deltaX));
            SendInputWithDesktopRetry(input, &m_LastInputDesk);
        }
    }

    void HostInputInjector::HandleUnicodeText(const uint8_t* data, size_t len)
    {
        if (len <= sizeof(proto::AppPacketHeader)) return;
        HostSystemAgent::SyncThreadDesktopToInput(&m_LastInputDesk);

        const char* utf8 = reinterpret_cast<const char*>(data + sizeof(proto::AppPacketHeader));
        int utf8Len = static_cast<int>(len - sizeof(proto::AppPacketHeader));

        int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, utf8Len, nullptr, 0);
        if (wlen <= 0) return;
        std::wstring wide(static_cast<size_t>(wlen), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, utf8, utf8Len, wide.data(), wlen);

        std::vector<INPUT> inputs;
        inputs.reserve(wide.size() * 2);
        for (wchar_t ch : wide)
        {
            INPUT down{};
            down.type = INPUT_KEYBOARD;
            down.ki.wScan = ch;
            down.ki.dwFlags = KEYEVENTF_UNICODE;
            inputs.push_back(down);

            INPUT up = down;
            up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
            inputs.push_back(up);
        }

        if (!inputs.empty())
        {
            SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
        }
    }

    void HostInputInjector::HandleTouch(const uint8_t* data, size_t len)
    {
        HostTouchInjector* touch = nullptr;
        {
            std::lock_guard<std::mutex> lock(m_RectMutex);
            if (!m_Touch)
            {
                if (!HostTouchInjector::IsSupported()) return;
                m_Touch = std::make_unique<HostTouchInjector>();
                m_Touch->SetTargetDisplayRect(m_DisplayRect);
            }
            touch = m_Touch.get();
        }
        touch->Submit(data, len);
    }
}
