#pragma once

#include "OsmiumCommon.h"
#include "OsmiumProtocol.h"
#include "HostSystemAgent.h"
#include "HostTouchInjector.h"
#include <atomic>
#include <memory>
#include <mutex>

namespace osmium
{
    class UsbIpVirtualDevices;

    // Which backend injected a held key/button. A release must leave through the same backend:
    // a SendInput LEFTDOWN followed by a virtual-HID "up" (Smart mouse mode flipping mid-drag)
    // never releases anything on the host.
    enum class HeldInputRoute : uint8_t
    {
        None = 0,
        Local = 1,
        Agent = 2,
        VirtualHid = 3
    };

    class HostInputInjector
    {
    public:
        explicit HostInputInjector(bool allowAgentForwarding = true);
        ~HostInputInjector();

        HostInputInjector(const HostInputInjector&) = delete;
        HostInputInjector& operator=(const HostInputInjector&) = delete;

        void SetTargetDisplayRect(RECT rect);
        void SetEnabled(bool enabled) { m_Enabled = enabled; }
        void SetVirtualDevices(UsbIpVirtualDevices* virtualDevices) { m_VirtualDevices = virtualDevices; }
        void SetVirtualMousePreferred(bool preferred) { m_UseVirtualMouse.store(preferred); }

        void InjectPacket(const uint8_t* data, size_t len);
        void ReleaseAllInputs();

        // Releases every key/button this injector pressed that the client snapshot no longer holds.
        // heldButtons bit (n-1) = InputMouseButtonPayload::button n; heldKeys = 256-bit VK bitmap.
        void ReconcileHeldInput(uint8_t heldButtons, const uint8_t* heldKeys32);
        void ReleaseHeldInput();
        bool HasHeldInput() const;

    private:
        bool WillUseVirtualMouse(const uint8_t* data, size_t len) const;
        bool EnsureAgentConnectedLocked();
        void CloseAgentPipeLocked();
        bool SendAgentMessageLocked(AgentInputOp op, const void* payload, size_t payloadLen);
        bool TryForwardPacketToAgent(const uint8_t* data, size_t len);
        bool TryForwardReleaseAllToAgent();

        void InjectKey(const proto::InputKeyPayload& pkt);
        bool TryVirtualKey(const proto::InputKeyPayload& pkt);
        void RebuildVirtualKeyboardReport();
        static uint8_t VkToHidModifier(uint16_t vk);
        static uint8_t VkToHidUsage(uint16_t vk);
        void InjectMouseButton(const proto::InputMouseButtonPayload& pkt);
        HeldInputRoute RouteKey(const proto::InputKeyPayload& pkt, HeldInputRoute forced);
        HeldInputRoute RouteMouseButton(const proto::InputMouseButtonPayload& pkt, HeldInputRoute forced);

        void HandleKey(const proto::InputKeyPayload& pkt);
        void HandleMouseMove(const proto::InputMouseMovePayload& pkt);
        void HandleMouseButtonLocal(const proto::InputMouseButtonPayload& pkt);
        void HandleMouseWheel(const proto::InputMouseWheelPayload& pkt);
        void HandleUnicodeText(const uint8_t* data, size_t len);
        void HandleTouch(const uint8_t* data, size_t len);

        RECT m_DisplayRect{0, 0, 1920, 1080};
        std::unique_ptr<HostTouchInjector> m_Touch;
        std::mutex m_RectMutex;
        std::atomic<bool> m_Enabled{true};
        std::atomic<bool> m_UseVirtualMouse{false};
        UsbIpVirtualDevices* m_VirtualDevices = nullptr;
        HDESK m_LastInputDesk = nullptr;
        int32_t m_WheelAccumX = 0;
        int32_t m_WheelAccumY = 0;
        bool m_LoggedFirstMove = false;
        bool m_LoggedSendErr = false;

        bool m_AllowAgentForwarding = true;
        std::mutex m_AgentMutex;
        HANDLE m_AgentPipe = INVALID_HANDLE_VALUE;
        uint64_t m_LastAgentProbeMs = 0;
        std::atomic<bool> m_AgentRectDirty{true};
        bool m_LoggedAgentErr = false;

        struct HeldKey
        {
            HeldInputRoute route = HeldInputRoute::None;
            uint8_t isExtended = 0;
            uint16_t scanCode = 0;
        };

        mutable std::mutex m_HeldMutex;
        HeldInputRoute m_HeldButtons[8]{};
        HeldKey m_HeldKeys[256]{};
    };
}
