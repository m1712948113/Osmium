#pragma once

#include "OsmiumCommon.h"
#include <cstdint>
#include <string>

namespace osmium
{
    constexpr uint32_t kAgentInputMagic = 0x494D534Fu; // 'OSMI'

    enum class AgentInputOp : uint8_t
    {
        Ping = 1,
        SetDisplayRect = 2,
        InjectPacket = 3,
        ReleaseAllInputs = 4
    };

#pragma pack(push, 1)
    struct AgentInputMsgHeader
    {
        uint32_t magic;
        uint8_t op;
        uint8_t reserved[3];
        uint32_t payloadLen;
    };
#pragma pack(pop)

    // Secure-desktop capture shared memory. The SYSTEM input agent owns the mapping and
    // publishes frames captured from the Winlogon desktop (lock screen / UAC), which a normal
    // user-session process cannot open or duplicate.
    constexpr wchar_t kSecureDesktopMapPrefix[] = L"Local\\OsmiumSecureDesktop_";
    constexpr uint32_t kSecureDesktopMagic = 0x53444553u; // 'SDES'
    constexpr size_t kSecureDesktopFrameOffset = 4096;
    constexpr uint32_t kSecureDesktopMaxWidth = 4096;
    constexpr uint32_t kSecureDesktopMaxHeight = 2304;

#pragma pack(push, 1)
    struct SecureDesktopSharedHeader
    {
        volatile LONG64 sequence;          // incremented after a complete frame is published
        volatile LONG64 clientHeartbeatMs; // app refreshes this while it wants secure frames
        uint32_t magic;
        uint32_t width;
        uint32_t height;
        uint32_t stride;
        uint32_t bufferBytes;              // per-buffer capacity
        uint32_t flags;                    // bit0 = secure desktop active, bit1 = frame valid
        uint64_t updatedMs;
    };
#pragma pack(pop)

    class HostSystemAgent
    {
    public:
        HostSystemAgent() = default;
        ~HostSystemAgent();

        static bool SyncThreadDesktopToInput(HDESK* inOutLastDesk = nullptr);
        static bool IsSessionLocked();
        static bool IsSmartFullscreenOrCursorLocked(RECT targetDisplayRect);

        bool SendCtrlAltDel();
        bool OpenTaskManager();

        void ResetOnDisconnect();

        static int RunSystemServiceMain();
        static int RunOneShotSasServiceMain();
        static int RunInputAgentMain();

        static bool InstallSystemService();
        static bool UninstallSystemService();
        static bool IsSystemServiceRunning();

        static std::wstring GetInputAgentPipeName(DWORD sessionId);
        static bool RequestServiceEnsureInputAgent(DWORD timeoutMs = 2000);

        static std::wstring GetSecureDesktopMapName(DWORD sessionId);
        static HANDLE OpenSecureDesktopMap(DWORD sessionId, const uint8_t** outView);

    private:
        bool EnsureSoftwareSasPolicyEnabled();
        void RestoreSoftwareSasPolicy();
        bool InvokeSasViaLocalSystemHelper();

        bool m_ModifiedSasReg = false;
        bool m_HadOrigSasVal = false;
        DWORD m_OrigSasVal = 0;
    };
}
