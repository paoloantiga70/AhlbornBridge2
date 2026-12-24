#include "Midi.h"
#include "StreamDeck.h"
#include "Xml.h"
#include "TrayIcon.h"
#include "Hauptwerk.h"
#include "Qt.h"
#include "Midi2Endpoint.h"
#include "PresetOverlay.h"
#include <cwchar>
#include <algorithm>
#include <string>
#include <vector>
#include <memory>
#include <thread>
#include <mutex>
#include <shlobj.h>
#include <knownfolders.h>

HMIDIIN hMidiIn = nullptr;
HMIDIIN hMidiIn2 = nullptr;
HMIDIOUT hMidiOut = nullptr;
HMIDIOUT hMidiOut2 = nullptr;
HANDLE hThread = nullptr;
CRITICAL_SECTION g_midiOutLock;

// Dynamic multi-device lists (protected by g_midiOutLock for outputs)
static std::vector<HMIDIIN>  g_midiIns;
static std::vector<HMIDIOUT> g_midiOuts;
static std::atomic<bool> g_midiMonitorEnabled{ true };
static std::atomic<bool> g_midiMonitorFilterFeEnabled{ true };

// Handle for the "Hauptwerk Virtual (B)" input — mirrors Hauptwerk's own output
// to the physical console without triggering switch-state processing.
static HMIDIIN  g_hHwVirtualBIn = nullptr;
static UINT     g_hwVirtualBDevIndex = UINT(-1);

// Handle for the "Display Port (B)" input — receives the hardware-display SysEx
// messages Hauptwerk sends to drive an external status display. These provide
// the authoritative, synchronized organ loading status / progress / ready state.
static HMIDIIN   g_hDisplayPortBIn = nullptr;
static UINT      g_displayPortBDevIndex = UINT(-1);
static MIDIHDR   g_displayPortBHdr{};
static char      g_displayPortBSysexBuf[256]{};

// SysEx receive buffers for the bridge input devices. WinMM only delivers SysEx
// as MIM_LONGDATA, and only if a buffer was pre-queued via midiInPrepareHeader +
// midiInAddBuffer. Each bridge input gets its own persistent buffer, tracked here
// so MidiInProc can log incoming SysEx and requeue the buffer.
struct BridgeSysexBuffer
{
    HMIDIIN  handle = nullptr;
    MIDIHDR  hdr{};
    char     buf[1024]{};
};
static std::vector<std::unique_ptr<BridgeSysexBuffer>> g_bridgeSysexBuffers;

// Set while bridge inputs are being closed/reset so the MIM_LONGDATA callback
// does not requeue buffers mid-teardown (which would deadlock midiInReset/Close).
static std::atomic<bool> g_bridgeSysexClosing{ false };

// Prepares and queues a SysEx receive buffer on a bridge input handle so the
// device can deliver MIM_LONGDATA (SysEx) messages. Must be called after the
// input has been opened. Safe to call once per handle.
static void RegisterBridgeSysexBuffer(HMIDIIN h)
{
    if (!h)
        return;
    for (const auto& b : g_bridgeSysexBuffers)
        if (b->handle == h)
            return; // already registered

    auto entry = std::make_unique<BridgeSysexBuffer>();
    entry->handle = h;
    entry->hdr.lpData = entry->buf;
    entry->hdr.dwBufferLength = sizeof(entry->buf);
    if (midiInPrepareHeader(h, &entry->hdr, sizeof(entry->hdr)) == MMSYSERR_NOERROR &&
        midiInAddBuffer(h, &entry->hdr, sizeof(entry->hdr)) == MMSYSERR_NOERROR)
    {
        g_bridgeSysexBuffers.push_back(std::move(entry));
    }
}
// Authoritative "organ is ready for play" flag from the Hauptwerk display SysEx
// (IsOrganAndAudioAndMIDIReady). Used as the primary ready-state source.
std::atomic<bool> g_hwDisplayOrganReady{ false };

// Audio level clipping state from the Hauptwerk display SysEx (AudioLevelClipping):
// 0 = green (ok), 1 = orange (near clip), 2 = red (clipping / distortion).
std::atomic<int> g_hwAudioLevelClipping{ 0 };
std::atomic<int> g_hwMasterDbTenths{ 0 };
// Master volume (0..100) from the Hauptwerk display SysEx F0 7D 1B 29 xx F7.
std::atomic<int> g_hwMasterVolume{ 0 };

// Per-slot last-message timestamp for activity indicators.
// Index matches the slot order: 0 = hMidiIn, 1 = hMidiIn2, 2+ = g_midiIns extras.
static constexpr int kMaxInputSlots  = 16;
static constexpr int kMaxOutputSlots = 16;
static std::atomic<DWORD> g_inputSlotLastMsg[kMaxInputSlots]   = {};
static std::atomic<DWORD> g_outputSlotLastMsg[kMaxOutputSlots] = {};
// Last output tick excluding Active Sensing (0xFE), for the Stream Deck LED.
static std::atomic<DWORD> g_bridgeOutNonFeTick{ 0 };

std::atomic<uint64_t> noteState[kChannels][2] = {};
std::atomic<uint64_t> outputNoteState[kChannels][2] = {};
std::atomic<TimePoint> lastActiveSensingTime{};
std::atomic<bool> running{ false };
TimePoint programStart{};
std::atomic<TimePoint> lastFeTime{};
std::atomic<DeviceState> deviceState{ DeviceState::Disconnected };
std::atomic<HWND> g_hauptwerkMainWindow{ nullptr };
std::atomic<bool> g_hauptwerkKeyHeld{ false };
// True when Hauptwerk must be kept hidden whenever no organ is loaded,
// because the console was powered on while <Control_MainStartUpModeCode> is
// < 4. The window is shown only while an organ is loaded.
std::atomic<bool> g_hauptwerkHideWhenNoOrgan{ false };
std::atomic<bool> g_0xFF_firstTime{ false };
std::atomic<bool> g_ignoreKeyReleaseOnDisconnect{ false };
std::atomic<bool> g_midiRouterEnabled{ false };
bool isOrganLoaded = false;
std::atomic<bool> g_inputDeviceOpen{ false };
std::atomic<bool> g_input2DeviceOpen{ false };
std::atomic<bool> g_outputDeviceOpen{ false };
std::atomic<bool> g_output2DeviceOpen{ false };
std::atomic<bool> g_isLoadingOrgan{ false };
std::atomic<bool> g_activeSensingEnabled{ true };
std::wstring g_activeSensingOutputName;          // protected by g_activeSensingNameLock
static CRITICAL_SECTION g_activeSensingNameLock;
static bool g_activeSensingNameLockInit = false;
static std::atomic<bool> s_activeSensingReopenNeeded{ false };
std::atomic<int> g_currentLoadedFavoriteIndex{ 0 };
std::atomic<int> g_currentLoadedInstalledOrganIndex{ 0 };
// True when Bidule currently has Empty.bidule loaded (after an unload save).
// Prevents a second CloseBiduleIfConfigured from overwriting an organ profile
// with the Empty document when unload triggers the save path twice.
std::atomic<bool> g_biduleEmptyLoaded{ false };
std::atomic<int> g_streamDeckLoadingInstalledOrganIndex{ 0 };
std::atomic<int> g_streamDeckLoadingProgress{ 0 };
std::atomic<bool> g_streamDeckBiduleSplashActive{ false };
std::atomic<unsigned long long> g_configPatchReloadSince{ 0 };
std::atomic<TrayIconImageStatus> g_trayIconImageStatus{ TrayIconImageStatus::Disabled };
std::wstring g_hauptwerkOrganTitle;
std::atomic<bool> g_autoDetectMidiSettingsActive{ false };
// True while Hauptwerk's "Rank Audio/Memory Options and Routing" dialog is visible.
std::atomic<bool> g_rankOptionsDialogActive{ false };
// Updated in MidiInProc; read by RefreshInternalBridgePortLeds for the activity LED.
static std::atomic<DWORD> g_hwVirtualBLastMsgTick{ 0 };

DWORD GetHauptwerkVirtualBLastMsgTime()
{
    return g_hwVirtualBLastMsgTick.load(std::memory_order_relaxed);
}

// Display Port (B) last SysEx receive tick (updated in MidiInProc).
static std::atomic<DWORD> g_displayPortBLastMsgTick{ 0 };

// Port status for the Stream Deck status panel:
// 0 = input not open, 1 = open but no recent data, 2 = data received recently.
static int PortActivityState(bool open, DWORD lastTick, DWORD windowMs)
{
    if (!open) return 0;
    if (lastTick != 0 && GetTickCount() - lastTick <= windowMs) return 2;
    return 1;
}

int GetDisplayPortBState()
{
    return PortActivityState(g_hDisplayPortBIn != nullptr,
        g_displayPortBLastMsgTick.load(std::memory_order_relaxed), 15000);
}

int GetHauptwerkVirtualBState()
{
    return PortActivityState(g_hHwVirtualBIn != nullptr,
        g_hwVirtualBLastMsgTick.load(std::memory_order_relaxed), 15000);
}

DWORD GetMidiOutputLastMsgByDeviceName(const std::wstring& deviceName);
bool IsMidiOutputDeviceOpen();

int GetBridgeVirtualPortState()
{
    return PortActivityState(IsMidiOutputDeviceOpen(),
        GetMidiOutputLastMsgByDeviceName(L"AhlbornBridge Virtual Port"), 15000);
}

void GetMidiActivityStates(DWORD windowMs, int& bridge, int& hwOut, int& display)
{
    bridge = PortActivityState(IsMidiOutputDeviceOpen(),
        g_bridgeOutNonFeTick.load(std::memory_order_relaxed), windowMs);
    hwOut = PortActivityState(g_hHwVirtualBIn != nullptr,
        g_hwVirtualBLastMsgTick.load(std::memory_order_relaxed), windowMs);
    display = PortActivityState(g_hDisplayPortBIn != nullptr,
        g_displayPortBLastMsgTick.load(std::memory_order_relaxed), windowMs);
}

void CloseHauptwerkProcess();
void OpenHauptwerkVirtualBInput();
void OpenDisplayPortBInput();

// Set to true before calling CloseHauptwerkProcess() from the FE-disconnect path
// to prevent the internal SendUnloadOrganMidiMessage() call (flush already done).
static std::atomic<bool> g_suppressNextUnloadMsg{ false };

namespace
{
    std::atomic<bool> g_hauptwerkWorkerActive{ false };
    std::wstring GetInstalledOrganOutputDeviceName(int installedOrganIndex);
    bool ShouldUseBiduleForInstalledOrgan(int installedOrganIndex);
    void CloseBiduleIfConfigured();

    static std::wstring MidiTypeToString(uint8_t status, uint8_t data2)
    {
        const uint8_t type = status & 0xF0;
        switch (type)
        {
        case 0x80: return L"NoteOff";
        case 0x90: return data2 == 0 ? L"NoteOff" : L"NoteOn";
        case 0xA0: return L"PolyAftertouch";
        case 0xB0: return L"ControlChange";
        case 0xC0: return L"ProgramChange";
        case 0xD0: return L"ChannelAftertouch";
        case 0xE0: return L"PitchBend";
        default:
            break;
        }

        if (status == ACTIVE_SENSING) return L"ActiveSensing";
        if (status == ALL_RESET) return L"SystemReset";
        return L"System";
    }

    static std::wstring GetMidiInDeviceName(HMIDIIN hIn)
    {
        if (!hIn) return L"(null)";
        UINT id = 0;
        MIDIINCAPSW caps{};
        if (midiInGetID(hIn, &id) == MMSYSERR_NOERROR &&
            midiInGetDevCapsW(id, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
        {
            return caps.szPname;
        }
        return L"(unknown-in)";
    }

    static std::wstring GetMidiOutDeviceName(HMIDIOUT hOut)
    {
        if (!hOut) return L"(null)";
        UINT id = 0;
        MIDIOUTCAPSW caps{};
        if (midiOutGetID(hOut, &id) == MMSYSERR_NOERROR &&
            midiOutGetDevCapsW(id, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
        {
            return caps.szPname;
        }
        return L"(unknown-out)";
    }

    static void LogMidiMonitorEvent(bool isInput, const std::wstring& deviceName, DWORD msg)
    {
        if (!g_midiMonitorEnabled.load(std::memory_order_relaxed))
            return;

        const uint8_t status = static_cast<uint8_t>(msg & 0xFF);
        if (status == ACTIVE_SENSING && g_midiMonitorFilterFeEnabled.load(std::memory_order_relaxed))
            return;

        const uint8_t data1 = static_cast<uint8_t>((msg >> 8) & 0xFF);
        const uint8_t data2 = static_cast<uint8_t>((msg >> 16) & 0xFF);
        const uint8_t channel = (status & 0x0F) + 1;
        const std::wstring type = MidiTypeToString(status, data2);

        if ((status & 0xF0) >= 0x80 && (status & 0xF0) <= 0xE0)
        {
            printf("\n[MIDI MON][%s][%S] ch=%u type=%S status=0x%02X d1=%u d2=%u\n\n",
                isInput ? "IN" : "OUT",
                deviceName.c_str(),
                static_cast<unsigned>(channel),
                type.c_str(),
                status,
                static_cast<unsigned>(data1),
                static_cast<unsigned>(data2));
        }
        else
        {
            printf("\n[MIDI MON][%s][%S] type=%S status=0x%02X d1=%u d2=%u\n\n",
                isInput ? "IN" : "OUT",
                deviceName.c_str(),
                type.c_str(),
                status,
                static_cast<unsigned>(data1),
                static_cast<unsigned>(data2));
        }
    }

    // Logs an incoming SysEx message (received as MIM_LONGDATA) to the MIDI
    // monitor as a hex dump of its raw bytes.
    static void LogMidiMonitorSysex(const std::wstring& deviceName, const unsigned char* data, int len)
    {
        if (!g_midiMonitorEnabled.load(std::memory_order_relaxed))
            return;
        if (!data || len <= 0)
            return;

        std::string hex;
        hex.reserve(static_cast<size_t>(len) * 3);
        char byteStr[4];
        const int maxBytes = 64; // cap the dump length for readability
        const int shown = (len < maxBytes) ? len : maxBytes;
        for (int i = 0; i < shown; ++i)
        {
            snprintf(byteStr, sizeof(byteStr), "%02X ", data[i]);
            hex += byteStr;
        }
        if (len > shown)
            hex += "...";

        printf("\n[MIDI MON][IN][%S] type=SysEx len=%d bytes=%s\n\n",
            deviceName.c_str(), len, hex.c_str());
    }

    // ---------------------------------------------------------------
    // Lock-free SPSC ring buffer for MIDI output routing.
    // The MIDI input callback enqueues messages here; a dedicated
    // worker thread dequeues and forwards them via midiOutShortMsg,
    // keeping multimedia API calls out of the callback context.
    // ---------------------------------------------------------------
    constexpr unsigned int kMidiOutQueueCapacity = 1024; // must be power of 2
    static_assert((kMidiOutQueueCapacity & (kMidiOutQueueCapacity - 1)) == 0,
        "kMidiOutQueueCapacity must be a power of 2");

    struct MidiOutQueue
    {
        DWORD buffer[kMidiOutQueueCapacity]{};
        std::atomic<unsigned int> head{ 0 }; // written by producer (callback)
        std::atomic<unsigned int> tail{ 0 }; // written by consumer (worker)

        bool TryEnqueue(DWORD msg)
        {
            unsigned int h = head.load(std::memory_order_relaxed);
            unsigned int next = (h + 1) & (kMidiOutQueueCapacity - 1);
            if (next == tail.load(std::memory_order_acquire))
                return false; // full
            buffer[h] = msg;
            head.store(next, std::memory_order_release);
            return true;
        }

        bool TryDequeue(DWORD& msg)
        {
            unsigned int t = tail.load(std::memory_order_relaxed);
            if (t == head.load(std::memory_order_acquire))
                return false; // empty
            msg = buffer[t];
            tail.store((t + 1) & (kMidiOutQueueCapacity - 1), std::memory_order_release);
            return true;
        }
    };

    MidiOutQueue g_midiOutQueue;
    // Separate queue for bridge input→output forwarding.
    // Only written by MidiInProc; drained only to non-Hauptwerk output slots.
    MidiOutQueue g_bridgeFwdQueue;
    // Number of leading g_midiOuts slots reserved for Hauptwerk outputs.
    // Messages from MidiInProc must skip these to avoid feedback loops.
    std::atomic<int> g_hwOutputSlotCount{ 0 };
    HANDLE g_midiOutWorkerThread = nullptr;

    DWORD WINAPI MidiOutWorkerThread(LPVOID)
    {
        while (running)
        {
            DWORD msg;
            bool dispatched = false;
            while (g_midiOutQueue.TryDequeue(msg))
            {
                EnterCriticalSection(&g_midiOutLock);
                int slot = 0;
                for (HMIDIOUT out : g_midiOuts)
                {
                    if (out != nullptr)
                    {
                        midiOutShortMsg(out, msg);
                        LogMidiMonitorEvent(false, GetMidiOutDeviceName(out), msg);
                        if (slot < kMaxOutputSlots)
                            g_outputSlotLastMsg[slot].store(GetTickCount(), std::memory_order_relaxed);
                        if ((msg & 0xFF) != 0xFE)
                            g_bridgeOutNonFeTick.store(GetTickCount(), std::memory_order_relaxed);
                    }
                    ++slot;
                }
                LeaveCriticalSection(&g_midiOutLock);
                dispatched = true;
            }
            // Bridge-forward queue: skip leading Hauptwerk-only slots.
            const int fwdStart = g_hwOutputSlotCount.load(std::memory_order_relaxed);
            while (g_bridgeFwdQueue.TryDequeue(msg))
            {
                EnterCriticalSection(&g_midiOutLock);
                int slot = 0;
                for (HMIDIOUT out : g_midiOuts)
                {
                    if (slot >= fwdStart && out != nullptr)
                    {
                        midiOutShortMsg(out, msg);
                        LogMidiMonitorEvent(false, GetMidiOutDeviceName(out), msg);
                        if (slot < kMaxOutputSlots)
                            g_outputSlotLastMsg[slot].store(GetTickCount(), std::memory_order_relaxed);
                        if ((msg & 0xFF) != 0xFE)
                            g_bridgeOutNonFeTick.store(GetTickCount(), std::memory_order_relaxed);
                    }
                    ++slot;
                }
                LeaveCriticalSection(&g_midiOutLock);
                dispatched = true;
            }
            if (!dispatched)
            {
                Sleep(1);
            }
        }
        // Drain remaining messages on shutdown
        DWORD msg;
        while (g_midiOutQueue.TryDequeue(msg))
        {
            EnterCriticalSection(&g_midiOutLock);
            int slot = 0;
            for (HMIDIOUT out : g_midiOuts)
            {
                if (out != nullptr)
                {
                    midiOutShortMsg(out, msg);
                    LogMidiMonitorEvent(false, GetMidiOutDeviceName(out), msg);
                    if (slot < kMaxOutputSlots)
                        g_outputSlotLastMsg[slot].store(GetTickCount(), std::memory_order_relaxed);
                }
                ++slot;
            }
            LeaveCriticalSection(&g_midiOutLock);
        }
        const int fwdStartDrain = g_hwOutputSlotCount.load(std::memory_order_relaxed);
        while (g_bridgeFwdQueue.TryDequeue(msg))
        {
            EnterCriticalSection(&g_midiOutLock);
            int slot = 0;
            for (HMIDIOUT out : g_midiOuts)
            {
                if (slot >= fwdStartDrain && out != nullptr)
                {
                    midiOutShortMsg(out, msg);
                    LogMidiMonitorEvent(false, GetMidiOutDeviceName(out), msg);
                    if (slot < kMaxOutputSlots)
                        g_outputSlotLastMsg[slot].store(GetTickCount(), std::memory_order_relaxed);
                }
                ++slot;
            }
            LeaveCriticalSection(&g_midiOutLock);
        }
        return 0;
    }

    void StartMidiOutWorker()
    {
        if (!g_midiOutWorkerThread)
        {
            g_midiOutWorkerThread = CreateThread(nullptr, 0, MidiOutWorkerThread, nullptr, 0, nullptr);
        }
    }

    // ---------------------------------------------------------------
    // Active Sensing sender.
    // Opens the device whose name is stored in g_activeSensingOutputName
    // (default: "Default App Loopback (A)") and sends MIDI 0xFE every
    // 200 ms to simulate the Ahlborn console being powered on.
    // ---------------------------------------------------------------
    HANDLE g_activeSensingSenderThread = nullptr;

    // Name of the device currently open in the sender thread.
    static std::wstring s_activeSensingOpenedName;

    static std::wstring GetActiveSensingTargetName()
    {
        if (!g_activeSensingNameLockInit)
            return L"Default App Loopback (A)";
        EnterCriticalSection(&g_activeSensingNameLock);
        std::wstring name = g_activeSensingOutputName;
        LeaveCriticalSection(&g_activeSensingNameLock);
        if (name.empty())
            name = L"Default App Loopback (A)";
        return name;
    }

    static HMIDIOUT OpenMidiOutByName(const std::wstring& targetName)
    {
        UINT numDevs = midiOutGetNumDevs();
        for (UINT i = 0; i < numDevs; ++i)
        {
            MIDIOUTCAPS caps = {};
            if (midiOutGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
            {
                if (std::wstring(caps.szPname) == targetName)
                {
                    HMIDIOUT h = nullptr;
                    if (midiOutOpen(&h, i, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR)
                    {
                        printf("[ActiveSensingSender] Opened output: [%S]\n", caps.szPname);
                        return h;
                    }
                    printf("[ActiveSensingSender] Failed to open: [%S]\n", caps.szPname);
                    return nullptr;
                }
            }
        }
        printf("[ActiveSensingSender] Output '%S' not found.\n", targetName.c_str());
        return nullptr;
    }

    DWORD WINAPI ActiveSensingSenderThread(LPVOID)
    {
        constexpr DWORD kIntervalMs = 200;
        constexpr DWORD kRetryMs    = 2000;

        HMIDIOUT hOut = nullptr;

        while (running)
        {
            if (!g_activeSensingEnabled.load(std::memory_order_relaxed))
            {
                Sleep(kIntervalMs);
                continue;
            }

            // Reopen if the target device has changed
            if (s_activeSensingReopenNeeded.exchange(false) && hOut)
            {
                midiOutClose(hOut);
                hOut = nullptr;
                s_activeSensingOpenedName.clear();
            }

            if (!hOut)
            {
                std::wstring target = GetActiveSensingTargetName();
                hOut = OpenMidiOutByName(target);
                if (!hOut)
                {
                    Sleep(kRetryMs);
                    continue;
                }
                s_activeSensingOpenedName = target;
            }

            if (midiOutShortMsg(hOut, ACTIVE_SENSING) != MMSYSERR_NOERROR)
            {
                midiOutClose(hOut);
                hOut = nullptr;
                s_activeSensingOpenedName.clear();
            }
            else
            {
                LogMidiMonitorEvent(false, GetMidiOutDeviceName(hOut), ACTIVE_SENSING);
            }

            Sleep(kIntervalMs);
        }

        if (hOut)
            midiOutClose(hOut);

        return 0;
    }

    void StartActiveSensingSender()
    {
        if (!g_activeSensingSenderThread)
        {
            g_activeSensingSenderThread = CreateThread(nullptr, 0, ActiveSensingSenderThread, nullptr, 0, nullptr);
        }
    }

    // ---------------------------------------------------------------
    // Deferred UI command queue.
    // The MIDI callback must not call blocking UI / COM / accessibility
    // functions directly.  Instead it enqueues a lightweight command
    // here; a dedicated worker thread picks it up and executes it on a
    // normal thread where those calls are safe.
    // ---------------------------------------------------------------
    enum class DeferredCmd : DWORD
    {
        None = 0,
        LoadFavoriteOrgan0,
        LoadFavoriteOrgan1,
        LoadFavoriteOrgan2,
        LoadFavoriteOrgan3,
        LoadFavoriteOrgan4,
        LoadFavoriteOrgan5,
        LoadFavoriteOrgan6,
        LoadFavoriteOrgan7,
        LoadFavoriteOrgan8,
        LoadFavoriteOrgan9,
        LoadFavoriteOrgan10,
        LoadFavoriteOrgan11,
        LoadFavoriteOrgan12,
        LoadFavoriteOrgan13,
        LoadFavoriteOrgan14,
        LoadFavoriteOrgan15,
        LoadFavoriteOrgan16,
        LoadFavoriteOrgan17,
        LoadFavoriteOrgan18,
        LoadFavoriteOrgan19,
        LoadFavoriteOrgan20,
        LoadFavoriteOrgan21,
        LoadFavoriteOrgan22,
        LoadFavoriteOrgan23,
        LoadFavoriteOrgan24,
        LoadFavoriteOrgan25,
        LoadFavoriteOrgan26,
        LoadFavoriteOrgan27,
        LoadFavoriteOrgan28,
        LoadFavoriteOrgan29,
        LoadFavoriteOrgan30,
        LoadFavoriteOrgan31,
        LoadFavoriteOrgan32,
        LoadInstalledOrgan,     // payload: g_pendingInstalledOrganIndex (1-based)
        ToggleBidule            // toggles Bidule visibility
    };

    constexpr unsigned int kDeferredCmdQueueCapacity = 64; // power of 2
    static_assert((kDeferredCmdQueueCapacity & (kDeferredCmdQueueCapacity - 1)) == 0,
        "kDeferredCmdQueueCapacity must be a power of 2");

    struct DeferredCmdQueue
    {
        DWORD buffer[kDeferredCmdQueueCapacity]{};
        std::atomic<unsigned int> head{ 0 };
        std::atomic<unsigned int> tail{ 0 };

        bool TryEnqueue(DeferredCmd cmd)
        {
            unsigned int h = head.load(std::memory_order_relaxed);
            unsigned int next = (h + 1) & (kDeferredCmdQueueCapacity - 1);
            if (next == tail.load(std::memory_order_acquire))
                return false;
            buffer[h] = static_cast<DWORD>(cmd);
            head.store(next, std::memory_order_release);
            return true;
        }

        bool TryDequeue(DeferredCmd& cmd)
        {
            unsigned int t = tail.load(std::memory_order_relaxed);
            if (t == head.load(std::memory_order_acquire))
                return false;
            cmd = static_cast<DeferredCmd>(buffer[t]);
            tail.store((t + 1) & (kDeferredCmdQueueCapacity - 1), std::memory_order_release);
            return true;
        }
    };

    DeferredCmdQueue g_deferredCmdQueue;
    HANDLE g_deferredCmdWorkerThread = nullptr;
    std::atomic<int> g_pendingInstalledOrganIndex{ 0 };
    // Set with g_pendingInstalledOrganIndex: load via the "Load organ, adjusting
    // rank audio/memory options/routing ..." menu item (rank options dialog shown).
    std::atomic<bool> g_pendingInstalledOrganAdjusting{ false };
    // Set when the organ just loaded is reloaded once to apply the Config_patch
    // (its settings file did not exist before the load, or it was loaded from
    // Hauptwerk directly). The reload skips the Bidule profile save.
    std::atomic<bool> g_configPatchReload{ false };
    // Organs with a Config_patch reload in progress, or whose reload did not manage to
    // patch the settings file: no further automatic reload for them (no reload loop).
    // Released once the patch is applied, so a reinstalled organ is handled again.
    std::mutex g_configPatchReloadLock;
    std::vector<std::wstring> g_configPatchReloadBlocked;

    bool TryBlockConfigPatchReload(const std::wstring& uid)
    {
        std::lock_guard<std::mutex> lock(g_configPatchReloadLock);
        if (std::find(g_configPatchReloadBlocked.begin(), g_configPatchReloadBlocked.end(), uid) != g_configPatchReloadBlocked.end())
            return false;
        g_configPatchReloadBlocked.push_back(uid);
        return true;
    }

    void ReleaseConfigPatchReload(const std::wstring& uid)
    {
        std::lock_guard<std::mutex> lock(g_configPatchReloadLock);
        g_configPatchReloadBlocked.erase(
            std::remove(g_configPatchReloadBlocked.begin(), g_configPatchReloadBlocked.end(), uid),
            g_configPatchReloadBlocked.end());
    }
    // Tick of the last time the Organ menu closed with the adjusting item
    // highlighted (user pick, or dismissal: confirmed only if a "Load organ"
    // dialog follows). Set by HauptwerkMenuWinEventProc, consumed by
    // OrganLoadingWatchThread. 0 = none.
    std::atomic<ULONGLONG> g_adjustMenuPickTick{ 0 };
    // Tick at which the bridge itself invoked the adjusting item. 0 = none.
    std::atomic<ULONGLONG> g_adjustBridgeInvokeTick{ 0 };

    // Forward declarations needed by DeferredCmdWorkerThread
    std::wstring GetInstalledOrganUniqueId(int installedOrganIndex);
    std::wstring BuildBiduleProfilePathForOrgan(int installedOrganIndex);

    // Until this tick, windows titled "Hauptwerk" shown while the main window is
    // hidden are parked without inspecting their content: during an unload the
    // Hauptwerk GUI thread is busy and MSAA queries would block until it is done.
    std::atomic<ULONGLONG> g_hwUnloadParkUntil{ 0 };

    // When Hauptwerk is hidden whenever no organ is loaded, hide it already before
    // a bridge-initiated unload (it would be hidden anyway once the unload is
    // complete), so the transient "Please wait..." window is parked off-screen by
    // HauptwerkDialogHideThread. Returns true when the window was hidden here.
    static bool HideHauptwerkBeforeUnload()
    {
        HWND hwMain = g_hauptwerkMainWindow.load();
        if (!hwMain || !IsWindow(hwMain))
            return false;
        bool hiddenHere = false;
        if (g_hauptwerkHideWhenNoOrgan.load() && IsWindowVisible(hwMain))
        {
            printf("[Hauptwerk] Unloading organ: hiding main window before unload.\n");
            ShowWindow(hwMain, SW_HIDE);
            hiddenHere = true;
        }
        if (!IsWindowVisible(hwMain))
            g_hwUnloadParkUntil.store(GetTickCount64() + 15000);
        return hiddenHere;
    }

    static void RestoreHauptwerkAfterFailedUnload(bool hiddenHere)
    {
        HWND hwMain = g_hauptwerkMainWindow.load();
        if (!hiddenHere || !hwMain || !IsWindow(hwMain))
            return;
        g_hwUnloadParkUntil.store(0);
        printf("[Hauptwerk] Unload not triggered: restoring main window.\n");
        ShowWindow(hwMain, SW_SHOWNOACTIVATE);
    }

    DWORD WINAPI DeferredCmdWorkerThread(LPVOID)
    {
        while (running)
        {
            DeferredCmd cmd;
            bool dispatched = false;
            while (g_deferredCmdQueue.TryDequeue(cmd))
            {
                dispatched = true;
                switch (cmd)
                {
                    
				case DeferredCmd::LoadFavoriteOrgan0:
					printf("[Deferred] Unload organ ...\n");
					CloseBiduleIfConfigured();
					{
						bool hiddenHere = HideHauptwerkBeforeUnload();
						if (!ClickMenu(g_hauptwerkMainWindow,  mUNLOAD_ORGAN ))
						{
							printf("Bridge is unchecked!!..\n");
							RestoreHauptwerkAfterFailedUnload(hiddenHere);
						}
					}
					break;
				case DeferredCmd::LoadInstalledOrgan:
					{
						int idx = g_pendingInstalledOrganIndex.load();
						bool adjusting = g_pendingInstalledOrganAdjusting.exchange(false);
						bool patchReload = g_configPatchReload.exchange(false);
						printf("[Deferred] LoadInstalledOrgan %d%s%s — loading via GUI automation\n", idx,
							adjusting ? " (adjusting rank options)" : "",
							patchReload ? " (reload to apply Config_patch)" : "");
							g_streamDeckLoadingInstalledOrganIndex.store(idx);
							g_streamDeckLoadingProgress.store(0);
							NotifyStreamDeckOrganState(g_currentLoadedInstalledOrganIndex.load());

						// If an organ is already loaded, silence Bidule and unload it first,
						// then wait until Hauptwerk reports standby before proceeding.
						if (g_currentLoadedInstalledOrganIndex.load() > 0)
						{
							printf("[Deferred] Organ already loaded — muting Bidule and unloading before loading new organ.\n");
							// On a Config_patch reload the Bidule profile of this organ was never
							// opened, so Bidule must not be saved into it.
							if (!patchReload && (IsProcessRunningByName(L"bidule.exe") || IsProcessRunningByName(L"Bidule.exe")))
							{
								int prevIdx = g_currentLoadedInstalledOrganIndex.load();
								std::wstring savePath = BuildBiduleProfilePathForOrgan(prevIdx);
								if (!savePath.empty())
								{
									printf("[Deferred] Saving Bidule profile before unload: %S\n", savePath.c_str());
									FILETIME prevWriteTime{};
									bool hadPrevTime = false;
									{
										WIN32_FILE_ATTRIBUTE_DATA fad{};
										if (GetFileAttributesExW(savePath.c_str(), GetFileExInfoStandard, &fad))
										{
											prevWriteTime = fad.ftLastWriteTime;
											hadPrevTime = true;
										}
									}
									if (SendBiduleOscFileSaveAs(savePath))
									{
										size_t sep = savePath.find_last_of(L"\\/");
										std::wstring profileName = (sep == std::wstring::npos) ? savePath : savePath.substr(sep + 1);
										SaveInstalledOrganBiduleProfile(GetInstalledOrganUniqueId(prevIdx), profileName);
										BiduleGainMemorySave(savePath);

										// Wait until Bidule has actually written the file before unloading.
										bool saved = false;
										for (int w = 0; w < 50 && !saved; ++w) // up to ~5s
										{
											Sleep(100);
											WIN32_FILE_ATTRIBUTE_DATA fad{};
											if (GetFileAttributesExW(savePath.c_str(), GetFileExInfoStandard, &fad))
											{
												if (!hadPrevTime || CompareFileTime(&fad.ftLastWriteTime, &prevWriteTime) != 0)
													saved = true;
											}
										}
													if (!saved)
														printf("[Deferred] Warning: profile save not confirmed within timeout: %S\n", savePath.c_str());
												}
											}
										}
														{
															bool hiddenHere = HideHauptwerkBeforeUnload();
															if (!ClickMenu(g_hauptwerkMainWindow, mUNLOAD_ORGAN))
																RestoreHauptwerkAfterFailedUnload(hiddenHere);
														}
											// Wait up to 10 s for the organ to be unloaded (watch thread sets index to 0)
							for (int w = 0; w < 100 && g_currentLoadedInstalledOrganIndex.load() > 0; ++w)
								Sleep(100);
							if (g_currentLoadedInstalledOrganIndex.load() > 0)
								printf("[Deferred] Warning: organ still loaded after unload wait, proceeding anyway.\n");
							else
								printf("[Deferred] Organ unloaded successfully, proceeding with load.\n");
							// Hauptwerk writes the organ settings file on unload: let it finish
							// before the patch below reads it.
							if (patchReload)
								Sleep(1000);
						}

                        if (!IsProcessRunningByName(L"Hauptwerk.exe") || g_hauptwerkMainWindow.load() == nullptr)
                        {
                            printf("[Deferred] Hauptwerk is not running - starting it before organ load.\n");
                            LaunchHauptwerkAndDismissWelcome();

                            if (!IsProcessRunningByName(L"Hauptwerk.exe") || g_hauptwerkMainWindow.load() == nullptr)
                            {
                                printf("[Deferred] Hauptwerk could not be started or main window not detected.\n");
                                break;
                            }
                        }

                        if (!WaitForMenuBarItem(g_hauptwerkMainWindow.load(), L"Organ", 15000))
                        {
                            printf("[Deferred] Hauptwerk started but menu 'Organ' is not ready yet.\n");
                            break;
                        }

						std::vector<std::wstring> names = LoadInstalledOrganNames();
						if (idx >= 1 && idx <= static_cast<int>(names.size()) && !names[idx - 1].empty())
						{
							const std::wstring& name = names[idx - 1];
                        printf("[AudioPreload] Organ name: %S (index=%d)\n", name.c_str(), idx);

                        std::vector<InstalledOrganInfo> organInfos = LoadInstalledOrganInfos();
                        if (idx >= 1 && idx <= static_cast<int>(organInfos.size()))
                        {
                            const auto& organInfo = organInfos[idx - 1];
                            printf("[AudioPreload] Organ metadata: id=%S uniqueId=%S channels=%d outputDeviceId=%S\n",
                                organInfo.id.c_str(),
                                organInfo.uniqueOrganId.c_str(),
                                organInfo.numberChannels,
                                organInfo.outputDeviceId.c_str());
                            if (!organInfo.outputDeviceId.empty())
                            {
                                printf("[AudioPreload] Checking AudioOutputUnit dev=%S for organ UniqueID=%S\n",
                                    organInfo.outputDeviceId.c_str(), organInfo.uniqueOrganId.c_str());
                                if (!IsHauptwerkAudioOutputDeviceIdAligned(organInfo.outputDeviceId))
                                {
                                    std::wstring outputDeviceName;
                                    std::vector<AudioDeviceInfo> audioDevices = LoadAudioOutputDevices();
                                    for (const auto& audioDevice : audioDevices)
                                    {
                                        if (audioDevice.id == organInfo.outputDeviceId)
                                        {
                                            outputDeviceName = audioDevice.name;
                                            break;
                                        }
                                    }

                                    printf("[AudioPreload] Audio config is not aligned. Closing Bidule and Hauptwerk before rewriting config...\n");
                                    ShowHauptwerkRestartSplash(outputDeviceName.c_str());
                                    UpdateHauptwerkRestartSplashProgress(10);
                                    printf("[AudioPreload] Saving and closing Bidule before audio rewrite.\n");
                                    CloseBiduleIfConfigured();
                                    UpdateHauptwerkRestartSplashProgress(20);
                                    CloseHauptwerkProcess();
                                    UpdateHauptwerkRestartSplashProgress(30);

                                    bool audioConfigChanged = false;
                                    if (!EnsureHauptwerkAudioOutputDeviceId(organInfo.outputDeviceId, &audioConfigChanged))
                                    {
                                        CloseHauptwerkRestartSplash();
                                        printf("[AudioPreload] Warning: failed to update AudioOutputUnit dev after closing Hauptwerk.\n");
                                        break;
                                    }
                                    UpdateHauptwerkRestartSplashProgress(50);

                                    printf("[AudioPreload] Relaunching Hauptwerk after audio config rewrite...\n");
                                    LaunchHauptwerkAndDismissWelcome();
                                    UpdateHauptwerkRestartSplashProgress(80);

                                    if (!IsProcessRunningByName(L"Hauptwerk.exe") || g_hauptwerkMainWindow.load() == nullptr)
                                    {
                                        CloseHauptwerkRestartSplash();
                                        printf("[AudioPreload] Hauptwerk could not be restarted after audio config change.\n");
                                        break;
                                    }

                                    if (!WaitForMenuBarItem(g_hauptwerkMainWindow.load(), L"Organ", 15000))
                                    {
                                        CloseHauptwerkRestartSplash();
                                        printf("[AudioPreload] Restarted Hauptwerk but menu 'Organ' is not ready yet.\n");
                                        break;
                                    }
                                    UpdateHauptwerkRestartSplashProgress(100);
                                    CloseHauptwerkRestartSplash();
                                }
                                else
                                {
                                    printf("[AudioPreload] Audio config already aligned for this organ. No restart needed.\n");
                                }
                            }
							else
							{
								printf("[AudioPreload] Organ has empty Output_Device. Audio pre-load alignment skipped.\n");
							}

							// Ensure SwitchInputOutput nodes are patched with the default MIDI output if needed
							EnsureOrganSwitchOutputDevices(organInfo.uniqueOrganId);

							// Apply the Config_patch SysFunction MIDI blocks (or the built-in combination nodes)
							EnsureOrganSysFunctionSwitchInputs(organInfo.uniqueOrganId);
							if (patchReload)
							{
								if (!IsOrganSysFunctionPatchPending(organInfo.uniqueOrganId))
								{
									ReleaseConfigPatchReload(organInfo.uniqueOrganId);
									printf("[ConfigPatch] Organ %S patched: loading it again.\n", organInfo.uniqueOrganId.c_str());
								}
								else
								{
									printf("[ConfigPatch] Organ %S still not patched after the reload: no further automatic reload this session.\n",
										organInfo.uniqueOrganId.c_str());
								}
							}
						}
						else
						{
							printf("[AudioPreload] Installed organ metadata index %d not found (list size=%zu).\n",
								idx, organInfos.size());
						}

							if (adjusting)
								g_adjustBridgeInvokeTick.store(GetTickCount64());
							if (!LoadOrganByName(g_hauptwerkMainWindow, name, adjusting))
							{
								printf("Bridge is unchecked!!..\n");
								if (patchReload)
									g_configPatchReloadSince.store(0);
							}
						}
						else
						{
							printf("[Deferred] Installed organ index %d not found (list size=%zu).\n",
								idx, names.size());
							if (patchReload)
								g_configPatchReloadSince.store(0);
							}
							break;
						}
						case DeferredCmd::ToggleBidule:
						{
							printf("[Deferred] Executing ToggleBiduleWindowVisibility...\n");
							ToggleBiduleWindowVisibility();
							break;
						}
						default:
				{
					DWORD cmdVal = static_cast<DWORD>(cmd);
					DWORD base   = static_cast<DWORD>(DeferredCmd::LoadFavoriteOrgan1);
					DWORD top    = static_cast<DWORD>(DeferredCmd::LoadFavoriteOrgan32);
					if (cmdVal >= base && cmdVal <= top)
					{
						int organIdx = static_cast<int>(cmdVal - base) + 1;
						printf("[Deferred] Loading favorite organ %d...\n", organIdx);
						std::wstring label = std::to_wstring(organIdx) + L": ";
						if (!ClickMenuPath(g_hauptwerkMainWindow,
							{ L"Organ", L"Load favorite organ", label.c_str() }))
						{
							printf("Bridge is unchecked!!..\n");
						}
					}
					break;
				}
                }
            }
            if (!dispatched)
            {
                Sleep(10);
            }
        }
        return 0;
    }

    void StartDeferredCmdWorker()
    {
        if (!g_deferredCmdWorkerThread)
        {
            g_deferredCmdWorkerThread = CreateThread(nullptr, 0, DeferredCmdWorkerThread, nullptr, 0, nullptr);
        }
    }

    // ---------------------------------------------------------------

    // Icon paths are constructed at runtime from the Roaming AppData folder
    static std::wstring BuildIconsBasePath()
    {
        PWSTR path = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &path)) && path != nullptr)
        {
            std::wstring base(path);
            CoTaskMemFree(path);
            base += L"\\AhlbornBridge2\\Icons";
            return base;
        }

        // Fallback to previous hardcoded location
        return std::wstring(L"C:\\Users\\Default\\AppData\\Roaming\\AhlbornBridge2\\Icons");
    }

    static const wchar_t* IconPath_A(const wchar_t* filename)
    {
        static std::wstring cachedDisabled;
        if (cachedDisabled.empty())
        {
            std::wstring base = BuildIconsBasePath();
            // Preallocate common names into static storage so returned pointer remains valid
            // We'll store a concatenation prefix here; individual getters below will replace it.
            (void)base;
        }

        static std::wstring storage[10];
        static int idx = 0;
        int cur = idx % 10;
        storage[cur].clear();
        storage[cur] = BuildIconsBasePath();
        storage[cur] += L"\\";
        storage[cur] += filename;
        idx++;
        return storage[cur].c_str();
    }

    static const wchar_t* kIconDisabled = IconPath_A(L"A_Disabled.png");
    static const wchar_t* kIconDisabled1 = IconPath_A(L"A_Disabled1.png");
    static const wchar_t* kIconStandbye = IconPath_A(L"A_Standbye.png");
    static const wchar_t* kIconStandbye1 = IconPath_A(L"A_Standbye1.png");
    static const wchar_t* kIconOnline = IconPath_A(L"A_Online.png");
    static const wchar_t* kIconOnline1 = IconPath_A(L"A_Online1.png");
    static const wchar_t* kIconError = IconPath_A(L"A_Error.png");
    static const wchar_t* kIconOffline = IconPath_A(L"A_Offline.png");
    static const wchar_t* kIconFlash = IconPath_A(L"A_Flash.png");
    constexpr std::chrono::milliseconds kTrayFlashInterval(500);
    constexpr std::chrono::milliseconds kHauptwerkKeyTapThreshold(300);
	constexpr wchar_t kHauptwerkOrganDefinitions[] = L"E:\\Audio applications\\h\\Hauptwerk\\HauptwerkSampleSetsAndComponents\\OrganDefinitions";

    std::atomic<bool> g_trayFlashActive{ false };
    std::atomic<bool> g_trayFlashFromFe{ false };
    std::atomic<bool> g_pendingOrganLoad{ false };
    // Incremented on every organ load request (console, Stream Deck, reroute), so
    // the loading watcher can tell a plain Cancel from a cancel caused by a new load.
    std::atomic<unsigned> g_organLoadRequestSeq{ 0 };
    std::atomic<bool> g_organLoadCancelled{ false };
    std::atomic<int> g_pendingManualRerouteInstalledOrganIndex{ 0 };
    HANDLE g_trayFlashThread = nullptr;
    HANDLE g_hauptwerkTitleMonitorThread = nullptr;
    HANDLE g_organLoadingWatchThread = nullptr;
    HANDLE g_hauptwerkDialogHideThread = nullptr;
    HANDLE g_streamDeckMonitorThread = nullptr;

    TimePoint g_hauptwerkKeyLastPressTime{};
    std::atomic<TimePoint> g_firstFeTime{}; // timestamp of first received FE in current session

    std::wstring ExtractOrganTitle(const wchar_t* windowTitle)
    {
        constexpr wchar_t kPrefix[] = L"Hauptwerk -";
        constexpr size_t kPrefixLen = (sizeof(kPrefix) / sizeof(wchar_t)) - 1;

        if (!windowTitle || std::wcsncmp(windowTitle, kPrefix, kPrefixLen) != 0)
        {
            return {};
        }

        const wchar_t* start = windowTitle + kPrefixLen;
        while (*start == L' ' || *start == L'\t')
        {
            ++start;
        }

        std::wstring title(start);
        size_t suffixPos = title.rfind(L" [");
        if (suffixPos != std::wstring::npos && !title.empty() && title.back() == L']')
            title = title.substr(0, suffixPos);

        while (!title.empty() && (title.back() == L' ' || title.back() == L'\t'))
            title.pop_back();

        return title;
    }

    std::wstring TrimOrganName(const std::wstring& name)
    {
        size_t first = 0;
        size_t last = name.size();
        while (first < last && iswspace(name[first])) ++first;
        while (last > first && iswspace(name[last - 1])) --last;
        return name.substr(first, last - first);
    }

    // Returns the 0-based index of the organ whose name matches the title read
    // from the Hauptwerk UI, or -1. An exact match wins; otherwise leading and
    // trailing whitespace is ignored, because a Hauptwerk definition name can
    // end with a space (e.g. "Velesovo Surround ") while the UI title is trimmed.
    int FindOrganNameIndex(const std::vector<std::wstring>& names, const std::wstring& title)
    {
        if (title.empty())
            return -1;
        for (size_t i = 0; i < names.size(); ++i)
        {
            if (!names[i].empty() && names[i] == title)
                return static_cast<int>(i);
        }
        const std::wstring trimmedTitle = TrimOrganName(title);
        if (trimmedTitle.empty())
            return -1;
        for (size_t i = 0; i < names.size(); ++i)
        {
            if (!names[i].empty() && TrimOrganName(names[i]) == trimmedTitle)
                return static_cast<int>(i);
        }
        return -1;
    }

    std::wstring GetInstalledOrganOutputDeviceName(int installedOrganIndex)
    {
        if (installedOrganIndex <= 0)
            return {};

        std::vector<InstalledOrganInfo> organs = LoadInstalledOrganInfos();
        if (installedOrganIndex > static_cast<int>(organs.size()))
            return {};

        const std::wstring& outputDeviceId = organs[installedOrganIndex - 1].outputDeviceId;
        if (outputDeviceId.empty())
            return {};

        std::vector<AudioDeviceInfo> devices = LoadAudioOutputDevices();
        for (const auto& device : devices)
        {
            if (device.id == outputDeviceId)
                return device.name;
        }

        return {};
    }

    bool ShouldUseBiduleForInstalledOrgan(int installedOrganIndex)
    {
        return _wcsicmp(GetInstalledOrganOutputDeviceName(installedOrganIndex).c_str(), L"Hauptwerk VST Link") == 0;
    }

    std::wstring GetInstalledOrganUniqueId(int installedOrganIndex)
    {
        if (installedOrganIndex <= 0)
            return {};

        std::vector<InstalledOrganInfo> organs = LoadInstalledOrganInfos();
        if (installedOrganIndex > static_cast<int>(organs.size()))
            return {};
        return organs[installedOrganIndex - 1].uniqueOrganId;
    }

    std::wstring BuildBiduleProfilePathForOrgan(int installedOrganIndex)
    {
        if (installedOrganIndex <= 0)
            return {};

        std::vector<InstalledOrganInfo> organs = LoadInstalledOrganInfos();
        if (installedOrganIndex > static_cast<int>(organs.size()))
            return {};

        const auto& organ = organs[installedOrganIndex - 1];
        if (!organ.biduleProfile.empty())
        {
            std::wstring path = organ.biduleProfile;
            bool rooted = (path.size() > 2 && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/'));
            bool unc = (path.size() > 1 && path[0] == L'\\' && path[1] == L'\\');

            if (rooted || unc)
            {
                const std::wstring legacyRoot = L"\\AppData\\Roaming\\AhlbornBridge\\BiduleProfiles\\";
                const std::wstring newRoot    = L"\\AppData\\Roaming\\AhlbornBridge2\\BiduleProfiles\\";
                size_t legacyPos = path.find(legacyRoot);
                if (legacyPos != std::wstring::npos)
                {
                    // Replace the old absolute prefix with the current user's settings dir.
                    std::wstring filename = path.substr(legacyPos + legacyRoot.size());
                    path = GetSettingsDirPath() + L"\\BiduleProfiles\\" + filename;
                    std::wstring uniqueOrganId = GetInstalledOrganUniqueId(installedOrganIndex);
                    if (!uniqueOrganId.empty())
                        SaveInstalledOrganBiduleProfile(uniqueOrganId, path);
                }
                // Also fix any absolute path that contains AhlbornBridge2 with a different user.
                else
                {
                    const std::wstring marker = L"\\AhlbornBridge2\\BiduleProfiles\\";
                    size_t markerPos = path.find(marker);
                    if (markerPos != std::wstring::npos)
                    {
                        std::wstring filename = path.substr(markerPos + marker.size());
                        path = GetSettingsDirPath() + L"\\BiduleProfiles\\" + filename;
                        std::wstring uniqueOrganId = GetInstalledOrganUniqueId(installedOrganIndex);
                        if (!uniqueOrganId.empty())
                            SaveInstalledOrganBiduleProfile(uniqueOrganId, path);
                    }
                }
                return path;
            }

            path = GetSettingsDirPath() + L"\\BiduleProfiles\\" + path;
            return path;
        }

        // biduleProfile is empty: no profile assigned, do not use a fallback.
        return {};
    }

    // ignoreRerouteGuard: the organ was unloaded by Hauptwerk itself (e.g. a load
    // started from its menus while an organ was loaded), so the profile must be
    // saved even if the load watcher has meanwhile marked that load for reroute.
    void CloseBiduleForOrgan(int loadedInstalledOrganIndex, bool ignoreRerouteGuard)
    {
        if (loadedInstalledOrganIndex <= 0)
            return;

        // Save and close Bidule if it is actually running, regardless of whether
        // the assigned audio device is "Hauptwerk VST Link". This covers the first
        // load where Bidule is launched but no device has been assigned yet.
        bool biduleRunning = IsProcessRunningByName(L"Bidule.exe") || IsProcessRunningByName(L"bidule.exe");
        if (!biduleRunning)
            return;

        bool closeOnUnload = true;
        if (!LoadBiduleCloseOnUnload(closeOnUnload))
            closeOnUnload = true;

        if (!closeOnUnload)
            return;

        // Suppress save-on-unload when this is a transient state produced by the
        // preload reroute flow (manual organ load intercepted, cancelled and
        // requeued through the deferred preload). In that case the organ is being
        // reloaded immediately, so saving the Bidule profile and switching to
        // Empty.bidule would overwrite the organ profile and mute audio spuriously.
        if ((!ignoreRerouteGuard && g_pendingManualRerouteInstalledOrganIndex.load() != 0) || g_pendingOrganLoad.load())
        {
            printf("[Bidule] save-on-unload skipped: organ load reroute/requeue in progress.\n");
            return;
        }

        // If Bidule already has Empty.bidule loaded (a previous CloseBiduleIfConfigured
        // during the same unload sequence already saved the organ and switched to Empty),
        // do NOT save again — otherwise we would overwrite the organ profile with Empty.
        if (g_biduleEmptyLoaded.load())
        {
            printf("[Bidule] Empty.bidule already loaded; skipping redundant save-on-unload.\n");
            return;
        }

        printf("[Bidule] save-on-unload triggered (organ index %d).\n", loadedInstalledOrganIndex);
        std::wstring savePath = BuildBiduleProfilePathForOrgan(loadedInstalledOrganIndex);
        if (savePath.empty())
        {
            // No profile assigned yet: save the current Bidule state as the profile of
            // the cache preset in use ("<organ name> (PresetNN).bidule") and associate it.
            std::vector<InstalledOrganInfo> organs = LoadInstalledOrganInfos();
            if (loadedInstalledOrganIndex <= static_cast<int>(organs.size()))
            {
                const auto& organ = organs[loadedInstalledOrganIndex - 1];
                std::wstring fileName = BuildCurrentPresetBiduleProfileFileName(organ.uniqueOrganId);
                if (fileName.empty() && !organ.name.empty())
                    fileName = organ.name + L".bidule";
                if (!fileName.empty())
                {
                    wchar_t appData[MAX_PATH] = {};
                    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appData)))
                        savePath = std::wstring(appData) + L"\\AhlbornBridge2\\BiduleProfiles\\" + fileName;
                }
            }
        }
        if (!savePath.empty())
        {
            // Capture the file's current last-write time (if it exists) so we can
            // detect when Bidule has actually finished writing the save.
            FILETIME prevWriteTime{};
            bool hadPrevTime = false;
            {
                WIN32_FILE_ATTRIBUTE_DATA fad{};
                if (GetFileAttributesExW(savePath.c_str(), GetFileExInfoStandard, &fad))
                {
                    prevWriteTime = fad.ftLastWriteTime;
                    hadPrevTime = true;
                }
            }

            if (SendBiduleOscFileSaveAs(savePath))
            {
                size_t sep = savePath.find_last_of(L"\\/");
                std::wstring profileName = (sep == std::wstring::npos) ? savePath : savePath.substr(sep + 1);
                SaveInstalledOrganBiduleProfile(GetInstalledOrganUniqueId(loadedInstalledOrganIndex), profileName);
                BiduleGainMemorySave(savePath);

                // Wait (poll) until Bidule has actually written the file before we load
                // Empty.bidule. Otherwise the /open can be processed first and Bidule
                // saves the Empty document into the organ profile path.
                bool saved = false;
                for (int w = 0; w < 50 && !saved; ++w) // up to ~5s
                {
                    Sleep(100);
                    WIN32_FILE_ATTRIBUTE_DATA fad{};
                    if (GetFileAttributesExW(savePath.c_str(), GetFileExInfoStandard, &fad))
                    {
                        if (!hadPrevTime)
                        {
                            saved = true; // file now exists (was absent before)
                        }
                        else if (CompareFileTime(&fad.ftLastWriteTime, &prevWriteTime) != 0)
                        {
                            saved = true; // timestamp changed -> written
                        }
                    }
                }
                if (saved)
                    printf("[Bidule] Profile save confirmed: %S\n", savePath.c_str());
                else
                    printf("[Bidule] Warning: profile save not confirmed within timeout: %S\n", savePath.c_str());
            }
        }

        // On organ unload, load Empty.bidule so no DSP plugins remain loaded.
        // Bidule will signal back on port 5000 with /Bidule/Empty_profile=1,
        // which triggers the /play false that stops the audio engine.
        std::wstring emptyProfile = GetSettingsDirPath() + L"\\BiduleProfiles\\Empty.bidule";
        if (GetFileAttributesW(emptyProfile.c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            SendBiduleOscOpenProfile(emptyProfile);
            BiduleAudioRoutingArm(std::wstring());
            g_biduleEmptyLoaded.store(true);
            Sleep(200);
        }
    }

    void CloseBiduleIfConfigured()
    {
        CloseBiduleForOrgan(g_currentLoadedInstalledOrganIndex.load(), false);
    }

    // Choose the appropriate standby icon based on the current device state.
    // If the console is connected use the alternative standby icon, otherwise
    // fall back to the default standby image.
    const wchar_t* GetStandbyIconForCurrentDeviceState()
    {
        return (deviceState.load() == DeviceState::Connected)
            ? kIconStandbye1
            : kIconStandbye;
    }

    // Choose the appropriate online icon based on the current device state.
    // If the console is connected use the alternative online icon, otherwise
    // fall back to the default online image.
    const wchar_t* GetOnlineIconForCurrentDeviceState()
    {
        return (deviceState.load() == DeviceState::Connected)
            ? kIconOnline1
            : kIconOnline;
    }

		void OnHauptwerkShortPress()
		{
			// Short press of the Hauptwerk "fissatore" key detected (press+release within threshold).
			printf("Hauptwerk [FISSATORE] short press detected.\n");

			if (g_autoDetectMidiSettingsActive.load())
			{
				HWND hAutoDetectDlg = FindWindowW(nullptr, L"Auto-detecting MIDI settings");
				if (hAutoDetectDlg && IsWindow(hAutoDetectDlg))
				{
					printf(">>> [FISSATORE] Auto-detecting ACTIVE! Simulating ENTER key on 'Auto-detecting MIDI settings' (HWND=%p) <<<\n", (void*)hAutoDetectDlg);
					PostMessageW(hAutoDetectDlg, WM_KEYDOWN, VK_RETURN, 0);
					PostMessageW(hAutoDetectDlg, WM_KEYUP, VK_RETURN, 0);
					return;
				}
			}
		}

    DWORD WINAPI TrayFlashThread(LPVOID)
    {
        bool showOnline = false;
        while (running)
        {
            if (!g_trayFlashActive.load())
            {
                Sleep(100);
                continue;
            }

            if (g_hauptwerkMainWindow != nullptr)
            {
                g_trayFlashActive = false;
                break;
            }

            UpdateTrayIconTooltip(L"STARTING HAUPTWERK...");
            showOnline = !showOnline;
            UpdateTrayIconFromFile(showOnline ? (g_trayFlashFromFe.load() ? kIconStandbye1 : kIconStandbye) : kIconDisabled);
            g_trayIconImageStatus = showOnline ? TrayIconImageStatus::Standby : TrayIconImageStatus::Disabled;
            Sleep(static_cast<DWORD>(kTrayFlashInterval.count()));
        }

        if (g_hauptwerkMainWindow != nullptr)
        {
            // If a Hauptwerk window is now available, pick the correct
            // final icon based on the actual window title: if the title
            // indicates an organ is loaded ("Hauptwerk - ...") show the
            // Online icon, otherwise show Standby.
            wchar_t title[512] = {};
            if (IsWindow(g_hauptwerkMainWindow) &&
                GetWindowTextW(g_hauptwerkMainWindow, title, static_cast<int>(_countof(title))) > 0 &&
                std::wcsncmp(title, L"Hauptwerk -", 11) == 0)
            {
                UpdateTrayIconTooltip(title);
                UpdateTrayIconFromFile(GetOnlineIconForCurrentDeviceState());
                g_trayIconImageStatus = TrayIconImageStatus::Online;
                g_hauptwerkOrganTitle = ExtractOrganTitle(title);
                NotifyOrganInfoTitleChanged();
            }
            else
            {
                UpdateTrayIconTooltip(L"HAUPTWERK");
                UpdateTrayIconFromFile(GetStandbyIconForCurrentDeviceState());
                g_trayIconImageStatus = TrayIconImageStatus::Standby;
                g_hauptwerkOrganTitle.clear();
                NotifyOrganInfoTitleChanged();
            }
        }

        return 0;
    }

    // Organ loading feedback on the tray icon, so a load started from the Stream
    // Deck (or the console) is visible on the monitor too. From the load request
    // until the organ is online the icon shows the standby "A" turning into the
    // online "A": a band sweeping up while the load is being prepared (previous
    // organ unload, Hauptwerk (re)start, organ selection), then a bottom-up fill
    // following Hauptwerk's loading percentage. The tooltip shows the organ name
    // and percentage. Normal tray updates keep running underneath and are
    // restored when the indicator ends.
    constexpr ULONGLONG kTrayLoadIndicatorMaxPendingMs = 180000;
    HANDLE g_trayLoadIndicatorThread = nullptr;

    DWORD WINAPI TrayLoadIndicatorThread(LPVOID)
    {
        // Started lazily by the first load request, which has already bumped the
        // sequence: treat the current value as a new request.
        bool firstPass = true;
        unsigned lastSeq = 0;
        ULONGLONG requestTick = 0;
        bool shown = false;
        int step = 0;
        int tick = 0;
        bool sawLoading = false;
        int lastPct = -2;
        std::wstring lastBase;
        std::wstring lastTip;
        int nameIdx = -1;
        std::wstring organName;
        std::wstring fallbackTitle;
        while (running)
        {
            Sleep(100);
            ++tick;
            ULONGLONG now = GetTickCount64();
            unsigned seq = g_organLoadRequestSeq.load();
            if (firstPass || seq != lastSeq)
            {
                firstPass = false;
                lastSeq = seq;
                requestTick = now;
                sawLoading = false;
            }

            bool loadingWnd = g_isLoadingOrgan.load();
            bool pending = g_pendingOrganLoad.load() && requestTick != 0 &&
                           now - requestTick < kTrayLoadIndicatorMaxPendingMs;
            // The "starting Hauptwerk" flash has priority while it runs.
            bool active = (loadingWnd || pending) && !g_trayFlashActive.load();
            if (!active)
            {
                if (shown)
                {
                    shown = false;
                    ClearTrayLoadingIndicator();
                    printf("[TrayLoad] Organ loading indicator stopped.\n");
                }
                continue;
            }
            if (loadingWnd)
                sawLoading = true;

            // Set by the deferred load as soon as it starts; for other loads the
            // organ title extracted from the loading window is used instead.
            int idx = g_streamDeckLoadingInstalledOrganIndex.load();
            if (idx != nameIdx)
            {
                nameIdx = idx;
                organName.clear();
                if (idx > 0)
                {
                    std::vector<std::wstring> names = LoadInstalledOrganNames();
                    if (idx <= static_cast<int>(names.size()))
                        organName = TrimOrganName(names[idx - 1]);
                }
            }
            // g_hauptwerkOrganTitle is shared with other threads: sample it about
            // once per second only.
            if (organName.empty() && (!shown || (tick % 10) == 0))
                fallbackTitle = g_hauptwerkOrganTitle;
            const std::wstring& name = organName.empty() ? fallbackTitle : organName;

            // The percentage belongs to this request only once Hauptwerk's loading
            // window has been seen (it may still hold the previous load's value).
            int pct = sawLoading ? g_streamDeckLoadingProgress.load() : 0;
            int fill = (pct > 0) ? (pct > 100 ? 100 : pct) : -1;
            const wchar_t* base = GetStandbyIconForCurrentDeviceState();
            // Source of the red console frame that is redrawn green as the organ loads.
            const wchar_t* frameIcon = kIconStandbye1;

            std::wstring tip = (fill >= 0)
                ? L"Loading organ " + std::to_wstring(fill) + L"%"
                : std::wstring(L"Preparing organ load...");
            if (!name.empty())
                tip += L"\n" + name;

            // A determinate frame is only redrawn when something changed; the
            // running segment is redrawn every tick.
            if (shown && fill >= 0 && fill == lastPct && lastBase == base && lastTip == tip)
                continue;

            if (SetTrayLoadingIndicator(base, frameIcon, fill, step++, tip.c_str()))
            {
                if (!shown)
                    printf("[TrayLoad] Organ loading indicator started (organ index=%d).\n", idx);
                shown = true;
                lastPct = fill;
                lastBase = base;
                lastTip = tip;
            }
        }
        if (shown)
            ClearTrayLoadingIndicator();
        return 0;
    }

    void EnsureTrayLoadIndicatorThread()
    {
        if (g_trayLoadIndicatorThread)
        {
            DWORD exitCode = 0;
            if (GetExitCodeThread(g_trayLoadIndicatorThread, &exitCode) && exitCode != STILL_ACTIVE)
            {
                CloseHandle(g_trayLoadIndicatorThread);
                g_trayLoadIndicatorThread = nullptr;
            }
        }
        if (!g_trayLoadIndicatorThread)
            g_trayLoadIndicatorThread = CreateThread(nullptr, 0, TrayLoadIndicatorThread, nullptr, 0, nullptr);
    }

    // ----- Cache presets: "Rank Audio/Memory Options and Routing" dialog session -----
    // Hauptwerk log entries used (Config0-Logs\HauptwerkLog.html):
    //   INF:2106 Starting to load the organ file <name>.Organ_Hauptwerk_xml  (before the dialog)
    //   INF:2229 The rank audio output routing was updated - sample set data cache will be (re)generated.
    //   INF:2157 / INF:2159 The organ <name>.Organ_Hauptwerk_xml has been loaded.
    //   INF:0060 The current action has been cancelled.
    std::atomic<bool> g_rankPresetSessionRunning{ false };

    // Reads the Hauptwerk log (UTF-8 HTML that Hauptwerk keeps appending to) from
    // 'offset' to the end, limited to the last maxBytes.
    bool ReadHauptwerkLogText(unsigned long long offset, size_t maxBytes, std::wstring& text)
    {
        text.clear();
        std::wstring path = GetHauptwerkLogFilePath();
        if (path.empty())
            return false;
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return false;
        bool ok = false;
        LARGE_INTEGER size{};
        if (GetFileSizeEx(h, &size))
        {
            unsigned long long total = static_cast<unsigned long long>(size.QuadPart);
            if (offset > total)
                offset = 0; // Hauptwerk started a new log
            if (total - offset > maxBytes)
                offset = total - maxBytes;
            std::string raw(static_cast<size_t>(total - offset), '\0');
            LARGE_INTEGER pos{};
            pos.QuadPart = static_cast<LONGLONG>(offset);
            DWORD read = 0;
            if (raw.empty())
            {
                ok = true;
            }
            else if (SetFilePointerEx(h, pos, nullptr, FILE_BEGIN) &&
                     ReadFile(h, &raw[0], static_cast<DWORD>(raw.size()), &read, nullptr))
            {
                raw.resize(read);
                int n = MultiByteToWideChar(CP_UTF8, 0, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
                if (n > 0)
                {
                    text.resize(n);
                    MultiByteToWideChar(CP_UTF8, 0, raw.data(), static_cast<int>(raw.size()), &text[0], n);
                }
                ok = true;
            }
        }
        CloseHandle(h);
        return ok;
    }

    // After a load Hauptwerk may still show dialogs the user must confirm (the organ
    // configuration wizard, INF:2336, on an organ's first load); it starts audio and
    // MIDI (INF:2505) only once they are closed. 1 = audio started after the last
    // completed load (INF:2157 / INF:2159), 0 = not yet, -1 = log not readable.
    int HauptwerkAudioStartedAfterLastLoad()
    {
        std::wstring text;
        if (!ReadHauptwerkLogText(0, 256 * 1024, text))
            return -1;
        const size_t npos = std::wstring::npos;
        size_t pStart = text.rfind(L"INF:2106 ");
        size_t pLoaded = text.rfind(L"INF:2157 ");
        size_t p2159 = text.rfind(L"INF:2159 ");
        if (p2159 != npos && (pLoaded == npos || p2159 > pLoaded))
            pLoaded = p2159;
        if (pLoaded == npos)
            return (pStart == npos) ? -1 : 0;
        if (pStart != npos && pStart > pLoaded)
            return 0;
        return (text.find(L"INF:2505 ", pLoaded) != npos) ? 1 : 0;
    }

    unsigned long long GetHauptwerkLogSize()
    {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        std::wstring path = GetHauptwerkLogFilePath();
        if (path.empty() || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
            return 0;
        return (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    }

    // Organ file name of the newest INF:2106 entry, if that load is still in
    // progress (no loaded/cancelled entry after it) and the entry is recent.
    std::wstring FindOrganLoadInProgressFromLog()
    {
        std::wstring text;
        if (!ReadHauptwerkLogText(0, 256 * 1024, text))
            return {};
        const std::wstring marker = L"INF:2106 Starting to load the organ file ";
        size_t pos = text.rfind(marker);
        if (pos == std::wstring::npos)
            return {};
        size_t nameStart = pos + marker.size();
        size_t nameEnd = text.find(L".Organ_Hauptwerk_xml", nameStart);
        if (nameEnd == std::wstring::npos || nameEnd - nameStart > 512)
            return {};
        for (const wchar_t* finished : { L"INF:2157 ", L"INF:2159 ", L"INF:0060 " })
        {
            if (text.find(finished, nameEnd) != std::wstring::npos)
                return {};
        }

        // Entry format: "<P>YYYY-MM-DD-HH-MM-SS: INF:2106 ..." (local time).
        size_t entry = text.rfind(L"<P>", pos);
        int y = 0, mo = 0, d = 0, hh = 0, mi = 0, ss = 0;
        if (entry == std::wstring::npos ||
            swscanf_s(text.c_str() + entry + 3, L"%d-%d-%d-%d-%d-%d", &y, &mo, &d, &hh, &mi, &ss) != 6)
            return {};
        SYSTEMTIME entryTime{};
        entryTime.wYear = static_cast<WORD>(y);
        entryTime.wMonth = static_cast<WORD>(mo);
        entryTime.wDay = static_cast<WORD>(d);
        entryTime.wHour = static_cast<WORD>(hh);
        entryTime.wMinute = static_cast<WORD>(mi);
        entryTime.wSecond = static_cast<WORD>(ss);
        SYSTEMTIME nowTime{};
        GetLocalTime(&nowTime);
        FILETIME ftEntry{}, ftNow{};
        if (!SystemTimeToFileTime(&entryTime, &ftEntry) || !SystemTimeToFileTime(&nowTime, &ftNow))
            return {};
        ULARGE_INTEGER a{}, b{};
        a.LowPart = ftEntry.dwLowDateTime; a.HighPart = ftEntry.dwHighDateTime;
        b.LowPart = ftNow.dwLowDateTime;   b.HighPart = ftNow.dwHighDateTime;
        long long ageSeconds = (static_cast<long long>(b.QuadPart) - static_cast<long long>(a.QuadPart)) / 10000000LL;
        if (ageSeconds < -60 || ageSeconds > 600)
            return {};

        std::wstring name = text.substr(nameStart, nameEnd - nameStart);
        size_t amp;
        while ((amp = name.find(L"&amp;")) != std::wstring::npos)
            name.replace(amp, 5, L"&");
        return name;
    }

    std::wstring FindUniqueOrganIdByOrganFileName(const std::wstring& organFileName)
    {
        const std::wstring wanted = TrimOrganName(organFileName);
        if (wanted.empty())
            return {};
        for (const auto& organ : LoadInstalledOrganInfos())
        {
            if ((!organ.name.empty() && _wcsicmp(TrimOrganName(organ.name).c_str(), wanted.c_str()) == 0) ||
                (!organ.displayName.empty() && _wcsicmp(TrimOrganName(organ.displayName).c_str(), wanted.c_str()) == 0))
                return organ.uniqueOrganId;
        }
        return {};
    }

    // 1-based installed organ index of an organ file name taken from the log, or 0.
    int FindInstalledOrganIndexByOrganFileName(const std::wstring& organFileName)
    {
        const std::wstring uid = FindUniqueOrganIdByOrganFileName(organFileName);
        if (uid.empty())
            return 0;
        std::vector<InstalledOrganInfo> organs = LoadInstalledOrganInfos();
        for (size_t i = 0; i < organs.size(); ++i)
        {
            if (organs[i].uniqueOrganId == uid)
                return static_cast<int>(i) + 1;
        }
        return 0;
    }

    struct HauptwerkLogLoadEvents
    {
        bool started = false;          // INF:2106: an organ load started
        bool loaded = false;           // INF:2157 / INF:2159: an organ load completed
        bool cancelled = false;        // INF:0060
        bool loadInProgress = false;   // the last start has no loaded/cancelled entry after it
        std::wstring loadedOrganFile;  // organ file of the last completed load
    };

    // Reads the Hauptwerk log entries appended since 'offset' and advances it past
    // the last complete entry ("...</P>"): Hauptwerk keeps rewriting the closing
    // tags at the end of the file, so the next entry starts right there.
    // parse == false only positions 'offset' (first call). Returns false if the log
    // could not be read.
    bool PollHauptwerkLogLoadEvents(const std::wstring& logPath, unsigned long long& offset, bool parse,
                                    HauptwerkLogLoadEvents& ev)
    {
        ev = HauptwerkLogLoadEvents{};
        if (logPath.empty())
            return false;
        HANDLE h = CreateFileW(logPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return false;
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(h, &size))
        {
            CloseHandle(h);
            return false;
        }
        const unsigned long long total = static_cast<unsigned long long>(size.QuadPart);
        unsigned long long start = offset;
        if (!parse)
            start = (total > 65536) ? total - 65536 : 0;
        else if (start > total)
            start = 0; // Hauptwerk started a new log
        if (total - start > 1024 * 1024)
            start = total - 1024 * 1024;
        offset = start;

        std::string raw(static_cast<size_t>(total - start), '\0');
        DWORD read = 0;
        LARGE_INTEGER pos{};
        pos.QuadPart = static_cast<LONGLONG>(start);
        bool ok = raw.empty() ||
                  (SetFilePointerEx(h, pos, nullptr, FILE_BEGIN) &&
                   ReadFile(h, &raw[0], static_cast<DWORD>(raw.size()), &read, nullptr));
        CloseHandle(h);
        if (!ok)
            return false;
        raw.resize(read);

        size_t entriesEnd = raw.rfind("</P>");
        if (entriesEnd == std::string::npos)
        {
            if (!parse)
                offset = total;
            return true;
        }
        entriesEnd += 4;
        offset = start + entriesEnd;
        if (!parse)
            return true;

        std::wstring text;
        int n = MultiByteToWideChar(CP_UTF8, 0, raw.data(), static_cast<int>(entriesEnd), nullptr, 0);
        if (n <= 0)
            return true;
        text.resize(n);
        MultiByteToWideChar(CP_UTF8, 0, raw.data(), static_cast<int>(entriesEnd), &text[0], n);

        const size_t npos = std::wstring::npos;
        size_t pStart = text.rfind(L"INF:2106 ");
        size_t p2157 = text.rfind(L"INF:2157 ");
        size_t p2159 = text.rfind(L"INF:2159 ");
        size_t pLoaded = p2157;
        if (p2159 != npos && (pLoaded == npos || p2159 > pLoaded))
            pLoaded = p2159;
        size_t pCancel = text.rfind(L"INF:0060 ");
        auto afterStart = [pStart, npos](size_t p) { return p != npos && (pStart == npos || p > pStart); };

        ev.started = (pStart != npos);
        ev.loaded = (pLoaded != npos);
        ev.cancelled = (pCancel != npos);
        ev.loadInProgress = ev.started && !afterStart(pLoaded) && !afterStart(pCancel);
        if (ev.loaded)
        {
            const std::wstring marker = L"The organ ";
            size_t nameStart = text.find(marker, pLoaded);
            if (nameStart != npos && nameStart - pLoaded < 16)
            {
                nameStart += marker.size();
                size_t nameEnd = text.find(L".Organ_Hauptwerk_xml", nameStart);
                if (nameEnd != npos && nameEnd - nameStart <= 512)
                {
                    std::wstring name = text.substr(nameStart, nameEnd - nameStart);
                    size_t amp;
                    while ((amp = name.find(L"&amp;")) != npos)
                        name.replace(amp, 5, L"&");
                    ev.loadedOrganFile = name;
                }
            }
        }
        return true;
    }

    struct RankLogOutcome
    {
        bool accepted = false;   // INF:2229: new rank settings, cache will be regenerated
        bool loaded = false;     // INF:2157 / INF:2159
        bool cancelled = false;  // INF:0060
    };

    RankLogOutcome ReadRankLogOutcome(unsigned long long fromOffset)
    {
        RankLogOutcome r;
        std::wstring text;
        if (ReadHauptwerkLogText(fromOffset, 1024 * 1024, text))
        {
            r.accepted = text.find(L"INF:2229 ") != std::wstring::npos;
            r.loaded = text.find(L"INF:2157 ") != std::wstring::npos || text.find(L"INF:2159 ") != std::wstring::npos;
            r.cancelled = text.find(L"INF:0060 ") != std::wstring::npos;
        }
        return r;
    }

    bool IsLoadingOrganWindowVisible()
    {
        HWND h = FindWindowW(nullptr, L"Loading organ");
        return h != nullptr && IsWindow(h) && IsWindowVisible(h);
    }

    // Started when the rank options dialog appears. The files of the preset in use
    // are parked while the dialog is open, so that on OK Hauptwerk writes a new
    // cache/settings pair (a new preset) instead of overwriting them. On cancel the
    // parked files are moved back.
    DWORD WINAPI RankPresetSessionThread(LPVOID)
    {
        struct SessionGuard { ~SessionGuard() { g_rankPresetSessionRunning.store(false); } } guard;

        const std::wstring dialogTitle = GetRankOptionsDialogTitle();
        auto dialogOpen = [&dialogTitle]()
        {
            HWND h = FindWindowW(nullptr, dialogTitle.c_str());
            return h != nullptr && IsWindow(h) && IsWindowVisible(h);
        };
        auto hauptwerkGone = []()
        {
            HWND w = g_hauptwerkMainWindow.load();
            return w == nullptr || !IsWindow(w);
        };

        // 1. Identify the organ: Hauptwerk logs the organ file before showing the dialog.
        std::wstring uid;
        std::wstring organFile;
        for (int attempt = 0; attempt < 25 && running && uid.empty(); ++attempt)
        {
            organFile = FindOrganLoadInProgressFromLog();
            if (!organFile.empty())
                uid = FindUniqueOrganIdByOrganFileName(organFile);
            if (uid.empty() && g_pendingOrganLoad.load())
                uid = GetInstalledOrganUniqueId(g_streamDeckLoadingInstalledOrganIndex.load());
            if (uid.empty())
            {
                if (!dialogOpen())
                    break;
                Sleep(200);
            }
        }
        if (uid.empty())
        {
            printf("[CachePreset] Rank options dialog: organ not identified (log: '%S'); files left untouched.\n",
                   organFile.c_str());
            return 0;
        }
        const unsigned long long logMarker = GetHauptwerkLogSize();

        // 2. Park the files of the preset in use.
        int parked = 0;
        std::wstring err;
        if (!ParkActivePresetForRebuild(uid, parked, err))
        {
            printf("[CachePreset] Organ %S: could not park the preset in use: %S\n", uid.c_str(), err.c_str());
            return 0;
        }
        if (parked == 0)
        {
            printf("[CachePreset] Organ %S: %S\n", uid.c_str(), err.c_str());
            return 0;
        }
        printf("[CachePreset] Organ %S ('%S'): Preset%02d parked while the rank options dialog is open.\n",
               uid.c_str(), organFile.c_str(), parked);

        // 3. Wait for the dialog to close.
        while (running && dialogOpen() && !hauptwerkGone())
            Sleep(200);

        // 4. Accepted (the load goes on) -> new preset in use; cancelled -> restore.
        bool committed = false;
        int newNumber = 0;
        const ULONGLONG closedAt = GetTickCount64();
        while (running && !hauptwerkGone())
        {
            RankLogOutcome outcome = ReadRankLogOutcome(logMarker);
            if (outcome.cancelled && !outcome.accepted)
                break;
            bool loadingNow = g_isLoadingOrgan.load() || IsLoadingOrganWindowVisible();
            if (outcome.accepted || outcome.loaded || (loadingNow && GetTickCount64() - closedAt > 1500))
            {
                committed = CommitRebuiltPreset(uid, parked, newNumber);
                break;
            }
            if (GetTickCount64() - closedAt > 15000)
                break;
            Sleep(250);
        }

        if (!committed)
        {
            if (RollbackParkedPreset(uid, parked, 0, err))
                printf("[CachePreset] Organ %S: rank options not applied; Preset%02d restored.\n", uid.c_str(), parked);
            else
                printf("[CachePreset] Organ %S: restoring Preset%02d failed: %S\n", uid.c_str(), parked, err.c_str());
            return 0;
        }
        printf("[CachePreset] Organ %S: new rank options accepted -> Preset%02d in use (Preset%02d kept).\n",
               uid.c_str(), newNumber, parked);

        // 5. A load cancelled before Hauptwerk wrote any new file is undone.
        const ULONGLONG committedAt = GetTickCount64();
        while (running && GetTickCount64() - committedAt < 60ULL * 60ULL * 1000ULL)
        {
            RankLogOutcome outcome = ReadRankLogOutcome(logMarker);
            if (outcome.loaded)
                break;
            if (outcome.cancelled || hauptwerkGone())
            {
                if (RollbackParkedPreset(uid, parked, newNumber, err))
                    printf("[CachePreset] Organ %S: load cancelled before any new file was written; back to Preset%02d.\n",
                           uid.c_str(), parked);
                else
                    printf("[CachePreset] Organ %S: load cancelled; Preset%02d kept (%S).\n",
                           uid.c_str(), newNumber, err.c_str());
                break;
            }
            Sleep(500);
        }
        return 0;
    }

    DWORD WINAPI HauptwerkTitleMonitorThread(LPVOID)
    {
        enum class IconState
        {
            Unknown,
            Standby,
            Online
        };

        IconState lastState = IconState::Unknown;
        DeviceState lastDeviceState = deviceState.load();

        // Organ loads seen in the Hauptwerk log (see the poll below).
        std::wstring hwLogPath;
        ULONGLONG hwLogPathTick = 0;
        unsigned long long hwLogOffset = 0;
        bool hwLogPrimed = false;
        std::wstring logLoadedOrganFile;
        bool reloadInProgress = false;
        ULONGLONG reloadIdleSince = 0;
        int onlineInstalledOrganIndex = 0;
        while (running)
        {
            // Track whether the physical console connection state has
            // changed so we can refresh the tray icon even if the
            // Hauptwerk window title (standby/online) has not.
            DeviceState currentDeviceState = deviceState.load();
            bool deviceStateChanged = (currentDeviceState != lastDeviceState);

            if (g_trayFlashActive.load())
            {
                Sleep(200);
                continue;
            }

            HWND mainWindow = g_hauptwerkMainWindow;
            if (!mainWindow)
            {
                Sleep(200);
                continue;
            }

            // If the Hauptwerk window handle is no longer valid, assume the
            // user has closed Hauptwerk manually and update tray/icon state.
            if (!IsWindow(mainWindow))
            {
                printf("Hauptwerk.exe process closed (detected by title monitor).\n");
				
                // Send an unload message to the Stream Deck plugin so it can reset
                // the buttons.
                printf("From Midi.cpp, line %d: Sending MIDI message to reset Stream Deck buttons...\n", __LINE__);
                SendUnloadOrganMidiMessage();
                
                g_hauptwerkMainWindow = nullptr;
                isOrganLoaded = false;
                CloseBiduleIfConfigured();
                g_hauptwerkOrganTitle.clear();
                NotifyOrganInfoTitleChanged();
                
                // Mirror the disconnected visual state when Hauptwerk is
                // closed manually: use the disabled icon and corresponding
                // tooltip so the tray clearly shows the console as OFF.
                UpdateTrayIconTooltip(L"Hauptwerk Closed!");
                UpdateTrayIconFromFile(deviceState.load() == DeviceState::Connected
                    ? kIconDisabled1
                    : kIconDisabled);
                g_trayIconImageStatus = TrayIconImageStatus::Disabled;
                // Force next valid window title check to refresh the tray
                // icon/tooltip by resetting the cached state.
                lastState = IconState::Unknown;
                lastDeviceState = currentDeviceState;
                reloadInProgress = false;
                onlineInstalledOrganIndex = 0;
                logLoadedOrganFile.clear();

                if (deviceState.load() == DeviceState::Disconnected)
                {
                    CloseSettingsWindowIfAutoClose();
                }

                Sleep(200);
                continue;
            }

			wchar_t title[512] = {};
			if (GetWindowTextW(mainWindow, title, static_cast<int>(_countof(title))) == 0)
			{
				Sleep(200);
				continue;
			}
			// Preset badge in Hauptwerk's bottom-left corner: only while an organ is online.
			std::wstring presetOverlayLabel;

			// A load started from the Hauptwerk menus while an organ is loaded (e.g.
			// "Load organ, adjusting rank ...") may never show the plain "Hauptwerk"
			// title: the log tells that the organ was unloaded and when the new load
			// ends, so the stale online title is ignored until then.
			bool reloadStartedWhileOnline = false;
			{
				ULONGLONG nowTick = GetTickCount64();
				if (hwLogPath.empty() || nowTick - hwLogPathTick > 5000)
				{
					hwLogPathTick = nowTick;
					std::wstring path = GetHauptwerkLogFilePath();
					if (path != hwLogPath)
					{
						hwLogPath = path;
						hwLogPrimed = false;
					}
				}
				HauptwerkLogLoadEvents ev;
				if (!hwLogPrimed)
				{
					hwLogPrimed = PollHauptwerkLogLoadEvents(hwLogPath, hwLogOffset, false, ev);
				}
				else if (PollHauptwerkLogLoadEvents(hwLogPath, hwLogOffset, true, ev))
				{
					if (ev.started && ev.loadInProgress)
						logLoadedOrganFile.clear();
					else if (ev.loaded && !ev.loadedOrganFile.empty())
						logLoadedOrganFile = ev.loadedOrganFile;

					if (ev.started && lastState == IconState::Online)
					{
						reloadStartedWhileOnline = true;
						reloadInProgress = ev.loadInProgress;
						reloadIdleSince = 0;
					}
					else if (reloadInProgress && !ev.loadInProgress && (ev.loaded || ev.cancelled))
					{
						reloadInProgress = false;
						printf("[TitleMonitor] Organ reload ended (%s, Hauptwerk log).\n", ev.loaded ? "loaded" : "cancelled");
					}
				}

				// Safety net if the log never reports the end of the load.
				if (reloadInProgress && !reloadStartedWhileOnline)
				{
					if (g_isLoadingOrgan.load() || g_rankOptionsDialogActive.load() || g_rankPresetSessionRunning.load())
						reloadIdleSince = 0;
					else if (reloadIdleSince == 0)
						reloadIdleSince = nowTick;
					else if (nowTick - reloadIdleSince > 60000)
					{
						reloadInProgress = false;
						printf("[TitleMonitor] Organ reload: no end found in the Hauptwerk log, resuming title tracking.\n");
					}
				}
			}
			if (reloadStartedWhileOnline)
			{
				int previousIndex = g_currentLoadedInstalledOrganIndex.load();
				if (previousIndex <= 0)
					previousIndex = onlineInstalledOrganIndex;
				printf("[TitleMonitor] Organ load started while installed organ %d was loaded (Hauptwerk log): handling it as an unload.\n",
					previousIndex);
				// Before the (slow) Bidule save: the load watcher checks it to tell a
				// cancelled loading window from a completed load.
				isOrganLoaded = false;
				if (!g_pendingOrganLoad.load())
					CloseBiduleForOrgan(previousIndex, true);
			}

			// Also monitor if Hauptwerk's "Auto-detecting MIDI settings" dialog is open
			HWND hAutoDetectDlg = FindWindowW(nullptr, L"Auto-detecting MIDI settings");
			if (hAutoDetectDlg != nullptr && IsWindow(hAutoDetectDlg))
			{
				if (!g_autoDetectMidiSettingsActive.load())
				{
					g_autoDetectMidiSettingsActive.store(true);
					printf("[TitleMonitor] Dialog 'Auto-detecting MIDI settings' detected!\n");
				}
			}
			else
			{
				if (g_autoDetectMidiSettingsActive.load())
				{
					g_autoDetectMidiSettingsActive.store(false);
					printf("[TitleMonitor] Dialog 'Auto-detecting MIDI settings' is no longer present.\n");
				}
			}

			// Detect Hauptwerk's "Rank Audio/Memory Options and Routing" dialog (organ
			// load while adjusting rank options). While it is open, the files of the
			// preset in use are parked so that on OK Hauptwerk creates a new preset.
			{
				std::wstring rankDlgTitle = GetRankOptionsDialogTitle();
				HWND hRankDlg = FindWindowW(nullptr, rankDlgTitle.c_str());
				bool rankDlgPresent = (hRankDlg != nullptr && IsWindow(hRankDlg) && IsWindowVisible(hRankDlg));
				if (rankDlgPresent)
				{
					if (!g_rankOptionsDialogActive.load())
					{
						g_rankOptionsDialogActive.store(true);
						printf("[TitleMonitor] Dialog '%S' detected.\n", rankDlgTitle.c_str());
						bool expected = false;
						if (g_rankPresetSessionRunning.compare_exchange_strong(expected, true))
						{
							HANDLE hSession = CreateThread(nullptr, 0, RankPresetSessionThread, nullptr, 0, nullptr);
							if (hSession)
								CloseHandle(hSession);
							else
								g_rankPresetSessionRunning.store(false);
						}
					}
				}
				else
				{
					if (g_rankOptionsDialogActive.load())
					{
						g_rankOptionsDialogActive.store(false);
						printf("[TitleMonitor] Dialog '%S' is no longer present.\n", rankDlgTitle.c_str());
					}
				}
			}

			bool standbyTitle = (std::wcscmp(title, L"Hauptwerk") == 0);
			if (standbyTitle)
				reloadInProgress = false;
			if (standbyTitle || reloadStartedWhileOnline)
			{
				if (lastState != IconState::Standby || deviceStateChanged)
				{
					g_streamDeckLoadingInstalledOrganIndex.store(0);
					g_streamDeckLoadingProgress.store(0);
					UpdateTrayIconTooltip(standbyTitle ? title : L"Hauptwerk");
					UpdateTrayIconFromFile(GetStandbyIconForCurrentDeviceState());
					lastState = IconState::Standby;
					isOrganLoaded = false;
					g_currentLoadedFavoriteIndex = 0;
					if (!g_isLoadingOrgan.load() && !g_pendingOrganLoad.load())
						CloseBiduleIfConfigured();
					g_currentLoadedInstalledOrganIndex = 0;
					onlineInstalledOrganIndex = 0;
					g_hauptwerkOrganTitle.clear();
					NotifyOrganInfoTitleChanged();
					g_trayIconImageStatus = TrayIconImageStatus::Standby;
					if (!g_isLoadingOrgan.load() && ! g_pendingOrganLoad.load())
					{
						SendUnloadOrganMidiMessage();
					}

					// If Hauptwerk must be hidden whenever no organ is loaded
					// (Control_MainStartUpModeCode < 4), hide it again now that
					// the organ has been unloaded (not while it is reloading one).
					if (standbyTitle && g_hauptwerkHideWhenNoOrgan.load())
					{
						HWND hwMain = g_hauptwerkMainWindow.load();
						if (hwMain)
						{
							printf("[Hauptwerk] Organ unloaded: hiding main window again.\n");
							ShowWindow(hwMain, SW_HIDE);
						}
					}

					// If the Hauptwerk Virtual (B) monitor input was not opened
					// during startup (e.g. timing issue), retry now.
					if (g_hHwVirtualBIn == nullptr)
					{
						printf("[HwVirtualB] Hauptwerk detected — retrying open of 'Hauptwerk Virtual (B)'.\n");
						for (int attempt = 0; attempt < 4 && g_hHwVirtualBIn == nullptr; ++attempt)
						{
							if (attempt > 0) Sleep(250);
							OpenHauptwerkVirtualBInput();
						}
					}
				}
			}
			else if (std::wcsncmp(title, L"Hauptwerk -", 11) == 0 && !reloadInProgress)
			{
				g_streamDeckLoadingProgress.store(100);
				bool enteringOnlineState = (lastState != IconState::Online);
				bool enteringFromStandby = (lastState == IconState::Standby);
				if (enteringOnlineState || deviceStateChanged)
				{
					UpdateTrayIconTooltip(title);
					UpdateTrayIconFromFile(GetOnlineIconForCurrentDeviceState());
					lastState = IconState::Online;
					isOrganLoaded = true;
					g_pendingOrganLoad = false;
					g_hauptwerkOrganTitle = ExtractOrganTitle(title);
					NotifyOrganInfoTitleChanged();
					g_trayIconImageStatus = TrayIconImageStatus::Online;
				}

				// If Hauptwerk must be hidden whenever no organ is loaded
				// (Control_MainStartUpModeCode < 4), restore it once now that an
				// organ is loaded. Only on the transition to online, otherwise
				// the window would be forced to the foreground on every cycle.
				if (enteringOnlineState && g_hauptwerkHideWhenNoOrgan.load())
				{
					HWND hwMain = g_hauptwerkMainWindow.load();
					if (hwMain)
					{
						printf("[Hauptwerk] Organ loaded: restoring previously hidden main window.\n");
						ShowWindow(hwMain, SW_RESTORE);
						SetForegroundWindow(hwMain);
					}
				}

				if (enteringOnlineState)
				{
					if (g_configPatchReloadSince.exchange(0) != 0)
						printf("[ConfigPatch] Reload complete.\n");
					int loadedInstalledOrganIndex = g_currentLoadedInstalledOrganIndex.load();
					if (loadedInstalledOrganIndex <= 0 && enteringFromStandby)
					{
						// The load watcher did not resolve the organ (e.g. a load it
						// meant to reroute completed anyway): resolve it from the title,
						// or else from the organ file of the load completed in the log.
						int iidx = FindOrganNameIndex(LoadInstalledOrganNames(), ExtractOrganTitle(title));
						int resolved = (iidx >= 0) ? iidx + 1 : 0;
						const char* source = "window title";
						if (resolved <= 0 && !logLoadedOrganFile.empty())
						{
							resolved = FindInstalledOrganIndexByOrganFileName(logLoadedOrganFile);
							source = "Hauptwerk log";
						}
						if (resolved <= 0)
						{
							// Hauptwerk loads a new organ right after installing it, and the
							// OrganDefinitions watcher defers the list refresh while an organ is
							// loading: refresh the installed organ list now and retry.
							printf("[TitleMonitor] Loaded organ not in the installed list: refreshing it.\n");
							ReloadInstalledOrgans();
							iidx = FindOrganNameIndex(LoadInstalledOrganNames(), ExtractOrganTitle(title));
							resolved = (iidx >= 0) ? iidx + 1 : 0;
							source = "window title (refreshed list)";
							if (resolved <= 0 && !logLoadedOrganFile.empty())
							{
								resolved = FindInstalledOrganIndexByOrganFileName(logLoadedOrganFile);
								source = "Hauptwerk log (refreshed list)";
							}
						}
						if (resolved > 0)
						{
							loadedInstalledOrganIndex = resolved;
							g_currentLoadedInstalledOrganIndex = loadedInstalledOrganIndex;
							g_pendingManualRerouteInstalledOrganIndex.store(0);
							EnqueueMidiOutMessage(CC_ch16 | (BF_0x51 << 8) | (loadedInstalledOrganIndex << 16));
							printf("[TitleMonitor] Loaded organ resolved from the %s: installed index %d.\n",
								source, loadedInstalledOrganIndex);
						}
						else
						{
							printf("[TitleMonitor] Loaded organ not resolved (title '%S', log '%S').\n",
								ExtractOrganTitle(title).c_str(), logLoadedOrganFile.c_str());
						}
					}
					onlineInstalledOrganIndex = loadedInstalledOrganIndex;
					printf("[StreamDeck] Online state reached, notifying loaded installed organ index=%d\n", loadedInstalledOrganIndex);
					if (loadedInstalledOrganIndex > 0)
						SaveLastLoadedOrgan(GetInstalledOrganUniqueId(loadedInstalledOrganIndex));
					NotifyStreamDeckOrganState(loadedInstalledOrganIndex);

					// The Config_patch is written before the load, so it misses an organ whose
					// settings file Hauptwerk creates only on its first load (or one loaded
					// from Hauptwerk directly). Reload it once: the deferred load unloads it,
					// patches the file and loads it again. Once per organ per session.
					bool patchReloadScheduled = false;
					if (loadedInstalledOrganIndex > 0 && !g_rankOptionsDialogActive.load() && !g_rankPresetSessionRunning.load())
					{
						std::wstring uidNow = GetInstalledOrganUniqueId(loadedInstalledOrganIndex);
						if (!uidNow.empty()
							&& IsOrganSysFunctionPatchPending(uidNow)
							&& TryBlockConfigPatchReload(uidNow))
						{
							patchReloadScheduled = true;
							printf("[ConfigPatch] Organ %S loaded without the Config_patch: reloading it once to apply it.\n", uidNow.c_str());
							std::thread([reloadIdx = loadedInstalledOrganIndex, uid = uidNow]()
							{
								auto organChanged = [reloadIdx]()
								{
									return !running || g_currentLoadedInstalledOrganIndex.load() != reloadIdx || g_pendingOrganLoad.load();
								};

								// The first load of an organ ends with the organ configuration wizard:
								// unloading while its dialogs are open fails, so wait until the user
								// has confirmed them (Hauptwerk then starts audio and MIDI).
								const ULONGLONG waitStart = GetTickCount64();
								bool waitLogged = false;
								for (;;)
								{
									if (organChanged())
									{
										printf("[ConfigPatch] Organ changed meanwhile: reload cancelled.\n");
										ReleaseConfigPatchReload(uid);
										return;
									}
									int audioStarted = HauptwerkAudioStartedAfterLastLoad();
									if (audioStarted != 0)
									{
										if (audioStarted < 0)
											printf("[ConfigPatch] Hauptwerk log not readable: reloading without waiting for its dialogs.\n");
										else if (waitLogged)
											printf("[ConfigPatch] Hauptwerk dialogs confirmed (audio and MIDI started).\n");
										break;
									}
									if (!waitLogged)
									{
										printf("[ConfigPatch] Waiting for the Hauptwerk dialogs (organ configuration wizard) to be confirmed before reloading.\n");
										waitLogged = true;
									}
									if (GetTickCount64() - waitStart > 10ULL * 60 * 1000)
									{
										printf("[ConfigPatch] Hauptwerk dialogs still open after 10 minutes: reload cancelled (the patch is applied at the next load).\n");
										ReleaseConfigPatchReload(uid);
										return;
									}
									Sleep(250);
								}

								Sleep(1500);
								for (int w = 0; w < 100 && g_isLoadingOrgan.load(); ++w)
									Sleep(100);
								if (organChanged())
								{
									printf("[ConfigPatch] Organ changed meanwhile: reload cancelled.\n");
									ReleaseConfigPatchReload(uid);
									return;
								}
								g_configPatchReloadSince.store(GetTickCount64());
								{
									std::vector<std::wstring> names = LoadInstalledOrganNames();
									std::wstring organName = (reloadIdx <= static_cast<int>(names.size())) ? names[reloadIdx - 1] : std::wstring();
									std::wstring msg = (organName.empty() ? std::wstring(L"The organ") : organName) +
										L" is reloaded once to apply the AhlbornBridge configuration.";
									ShowTrayBalloon(L"New organ: one-time reload", msg.c_str(), 1 /* NIIF_INFO */);
								}
								g_configPatchReload.store(true);
								EnqueueLoadInstalledOrgan(reloadIdx, false);
							}).detach();
						}
					}

					if (patchReloadScheduled)
					{
						printf("[Bidule] Profile not opened: the organ is about to be reloaded.\n");
					}
					else if (loadedInstalledOrganIndex > 0 && ShouldUseBiduleForInstalledOrgan(loadedInstalledOrganIndex))
					{
						// Profiles deleted by hand: fall back to the Default template.
						ReconcileOrganBiduleProfiles(GetInstalledOrganUniqueId(loadedInstalledOrganIndex));
						std::wstring biduleProfilePath;
						std::vector<InstalledOrganInfo> organInfos = LoadInstalledOrganInfos();
						if (loadedInstalledOrganIndex <= static_cast<int>(organInfos.size()))
						{
							biduleProfilePath = BuildBiduleProfilePathForOrgan(loadedInstalledOrganIndex);
						}

						bool isDefaultProfileFallback = false;
						std::wstring targetProfilePath = biduleProfilePath;
						std::wstring organDisplayName;
						if (loadedInstalledOrganIndex <= static_cast<int>(organInfos.size()))
						{
							const auto& info = organInfos[loadedInstalledOrganIndex - 1];
							organDisplayName = !info.displayName.empty() ? info.displayName : info.name;
						}

						if (targetProfilePath.empty())
						{
							printf("[Bidule] No profile assigned, loading Default.bidule template.\n");
							std::wstring defaultProfile = GetSettingsDirPath() + L"\\BiduleProfiles\\Default.bidule";
							if (GetFileAttributesW(defaultProfile.c_str()) != INVALID_FILE_ATTRIBUTES)
							{
								targetProfilePath = defaultProfile;
								isDefaultProfileFallback = true;

								// Deterministic rename: instead of relying on OSC name_set (which races with
								// Bidule's profile load and self-invalidates once the box is renamed), pre-write
								// the organ name directly into a working copy of Default.bidule and open that copy.
								if (!organDisplayName.empty())
								{
									// Read Default.bidule as raw UTF-8 bytes.
									HANDLE hFile = CreateFileW(defaultProfile.c_str(), GENERIC_READ, FILE_SHARE_READ,
										nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
									if (hFile != INVALID_HANDLE_VALUE)
									{
										LARGE_INTEGER fileSize{};
										std::string content;
										if (GetFileSizeEx(hFile, &fileSize) && fileSize.QuadPart > 0 && fileSize.QuadPart < (100 * 1024 * 1024))
										{
											content.resize(static_cast<size_t>(fileSize.QuadPart));
											DWORD bytesRead = 0;
											if (!ReadFile(hFile, &content[0], static_cast<DWORD>(content.size()), &bytesRead, nullptr))
											{
												content.clear();
											}
											else
											{
												content.resize(bytesRead);
											}
										}
										CloseHandle(hFile);

										if (!content.empty())
										{
											// Convert organ display name to UTF-8.
											std::string nameUtf8;
											int utf8Len = WideCharToMultiByte(CP_UTF8, 0, organDisplayName.c_str(), -1, nullptr, 0, nullptr, nullptr);
											if (utf8Len > 1)
											{
												nameUtf8.resize(utf8Len - 1);
												WideCharToMultiByte(CP_UTF8, 0, organDisplayName.c_str(), -1, &nameUtf8[0], utf8Len, nullptr, nullptr);
											}

											// XML-escape the name for use inside a double-quoted attribute value.
											std::string nameEscaped;
											nameEscaped.reserve(nameUtf8.size());
											for (char ch : nameUtf8)
											{
												switch (ch)
												{
												case '&':  nameEscaped += "&amp;";  break;
												case '<':  nameEscaped += "&lt;";   break;
												case '>':  nameEscaped += "&gt;";   break;
												case '"':  nameEscaped += "&quot;"; break;
												case '\'': nameEscaped += "&apos;"; break;
												default:   nameEscaped += ch;       break;
												}
											}

											// Replace the first occurrence of the Default profile comment displayName.
											const std::string needle = "displayName=\"Default profile\"";
											const std::string replacement = "displayName=\"" + nameEscaped + "\"";
											size_t pos = content.find(needle);
											if (pos != std::string::npos)
											{
												content.replace(pos, needle.size(), replacement);

												// Write the modified copy to DefaultActive.bidule.
												std::wstring activeProfile = GetSettingsDirPath() + L"\\BiduleProfiles\\DefaultActive.bidule";
												HANDLE hOut = CreateFileW(activeProfile.c_str(), GENERIC_WRITE, 0,
													nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
												if (hOut != INVALID_HANDLE_VALUE)
												{
													DWORD written = 0;
													if (WriteFile(hOut, content.data(), static_cast<DWORD>(content.size()), &written, nullptr) &&
														written == content.size())
													{
														targetProfilePath = activeProfile;
														printf("[Bidule] Pre-wrote organ name into DefaultActive.bidule: %S\n", organDisplayName.c_str());
													}
													CloseHandle(hOut);
												}
											}
											else
											{
												printf("[Bidule] Could not find 'Default profile' comment in Default.bidule; opening template unchanged.\n");
											}
										}
									}
								}
							}

							std::wstring balloonMsg = L"L'organo '" + (organDisplayName.empty() ? L"corrente" : organDisplayName) +
								L"' non ha ancora un profilo Bidule.\nFai clic qui (o apri dal menu) per configurarlo.";
							ShowTrayBalloon(L"Bidule VST Link", balloonMsg.c_str(), 1 /* NIIF_INFO */);
						}
						if (!LaunchBidule())
						{
							printf("[Bidule] Bidule launch skipped because no executable path is configured or detected.\n");
						}
						else
						{
							if (!targetProfilePath.empty())
							{
								DWORD attrs = GetFileAttributesW(targetProfilePath.c_str());
								if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY))
								{
									SendBiduleOscOpenProfile(targetProfilePath);
									BiduleGainMemoryArmRestore(isDefaultProfileFallback ? std::wstring() : targetProfilePath);
									BiduleAudioRoutingArm(GetInstalledOrganUniqueId(loadedInstalledOrganIndex));
										g_biduleEmptyLoaded.store(false);
										Sleep(200);

									// The organ name was pre-written into DefaultActive.bidule before opening,
									// so the comment box already shows the correct name at load time.
									// No OSC name_set needed (it would race and self-invalidate the address).
								}
								else
								{
									printf("[BiduleOSC] Profile file not found: %S\n", targetProfilePath.c_str());
								}
							}
								HideBiduleWindow();
									// Do NOT send /play here. When a non-Empty profile is
									// loaded, Bidule starts its audio processing automatically.
									// The engine is only stopped when the Empty profile is
									// loaded, which Bidule signals back via the OSC message
									// /Bidule/Empty_profile=1 on port 5000.
									printf("[Bidule] Profile opened; Bidule starts processing automatically.\n");
								}
							}
							else if (loadedInstalledOrganIndex > 0)
							{
								// Organ does not use VST Link: nothing to do for Bidule.
							}
				}
				else if (deviceStateChanged)
				{
					printf("[Bidule] Console reconnect detected while organ already online; keeping current Bidule profile/session.\n");
				}

				// If the organ was already loaded when the app started (not via our
				// loading flow), build the stop mappings here.  When an organ is loaded
				// through OrganLoadingWatchThread that path already calls
				// BuildOrganStopMappings, so we skip it here to avoid a duplicate write.
				if (enteringOnlineState && !g_isLoadingOrgan.load())
				{
					int idxNow = g_currentLoadedInstalledOrganIndex.load();
					if (idxNow > 0)
					{
						std::wstring uid = GetInstalledOrganUniqueId(idxNow);
						if (!uid.empty())
						{
							int nMapped = BuildOrganStopMappings(uid);
							printf("[TitleMonitor] BuildOrganStopMappings (startup): %d stop(s) mapped.\n", nMapped);
							StartOrganConfigWatcher(uid);
							NotifyHauptwerkStopMappingsChanged();
						}
					}
				}

				// Show the cache preset in use in Hauptwerk's title instead of the
				// audio output device. Refreshed every 2 s (a rename or preset
				// switch shows up without re-reading Settings.xml every cycle).
				std::wstring cleanOrganTitle = ExtractOrganTitle(title);
				if (!cleanOrganTitle.empty())
				{
					static std::wstring s_presetLabelUid;
					static std::wstring s_presetLabel;
					static ULONGLONG s_presetLabelTick = 0;
					std::wstring uidNow = GetInstalledOrganUniqueId(g_currentLoadedInstalledOrganIndex.load());
					ULONGLONG nowTick = GetTickCount64();
					if (uidNow != s_presetLabelUid || nowTick - s_presetLabelTick > 2000)
					{
						s_presetLabelUid = uidNow;
						s_presetLabel = uidNow.empty() ? std::wstring() : GetCurrentCachePresetLabel(uidNow);
						s_presetLabelTick = nowTick;
					}
					std::wstring desiredTitle = L"Hauptwerk - " + cleanOrganTitle;
					if (!s_presetLabel.empty())
						desiredTitle += L" [" + s_presetLabel + L"]";
					if (desiredTitle != title)
						SetWindowTextW(mainWindow, desiredTitle.c_str());
					presetOverlayLabel = s_presetLabel;
				}
			}
			SetHauptwerkPresetOverlay(mainWindow, presetOverlayLabel);

			lastDeviceState = currentDeviceState;
            Sleep(200);
        }

        return 0;
    }

    // Recursively collect accessible name/value strings from a window tree.
    void CollectAccessibleText(IAccessible* pAcc, std::vector<std::wstring>& texts, int depth = 0)
    {
        if (!pAcc || depth > 5) return;

        VARIANT varSelf;
        varSelf.vt = VT_I4;
        varSelf.lVal = CHILDID_SELF;

        BSTR bstrName = nullptr;
        if (SUCCEEDED(pAcc->get_accName(varSelf, &bstrName)) && bstrName)
        {
            std::wstring name(bstrName);
            SysFreeString(bstrName);
            if (!name.empty())
                texts.push_back(name);
        }

        BSTR bstrValue = nullptr;
        if (SUCCEEDED(pAcc->get_accValue(varSelf, &bstrValue)) && bstrValue)
        {
            std::wstring val(bstrValue);
            SysFreeString(bstrValue);
            if (!val.empty())
                texts.push_back(val);
        }

        long childCount = 0;
        pAcc->get_accChildCount(&childCount);
        if (childCount <= 0 || childCount > 200) return;

        std::vector<VARIANT> children(childCount);
        for (auto& v : children) VariantInit(&v);

        long obtained = 0;
        if (FAILED(AccessibleChildren(pAcc, 0, childCount, children.data(), &obtained)))
            return;

        for (long i = 0; i < obtained; ++i)
        {
            if (children[i].vt == VT_DISPATCH && children[i].pdispVal)
            {
                IAccessible* pChild = nullptr;
                if (SUCCEEDED(children[i].pdispVal->QueryInterface(IID_IAccessible, (void**)&pChild)))
                {
                    CollectAccessibleText(pChild, texts, depth + 1);
                    pChild->Release();
                }
                children[i].pdispVal->Release();
            }
            else if (children[i].vt == VT_I4)
            {
                VARIANT varChild;
                varChild.vt = VT_I4;
                varChild.lVal = children[i].lVal;
                BSTR bstrChildName = nullptr;
                if (SUCCEEDED(pAcc->get_accName(varChild, &bstrChildName)) && bstrChildName)
                {
                    std::wstring cname(bstrChildName);
                    SysFreeString(bstrChildName);
                    if (!cname.empty())
                        texts.push_back(cname);
                }
            }
            else
            {
                VariantClear(&children[i]);
            }
        }
    }

    // Try to extract the organ title from the "Loading organ" dialog using
    // both EnumChildWindows (standard Win32 child controls) and IAccessible
    // (Qt / MSAA accessible objects).  Returns the best candidate string
    // that looks like an organ name, or empty if nothing useful was found.
    std::wstring TryExtractOrganTitleFromLoadingWindow(HWND hLoadingWnd)
    {
        if (!hLoadingWnd || !IsWindow(hLoadingWnd))
            return {};

        std::vector<std::wstring> texts;

        // 1) Enumerate standard Win32 child windows.
        EnumChildWindows(hLoadingWnd, [](HWND hChild, LPARAM lp) -> BOOL {
            auto* v = reinterpret_cast<std::vector<std::wstring>*>(lp);
            wchar_t buf[512] = {};
            if (GetWindowTextW(hChild, buf, static_cast<int>(_countof(buf))) > 0)
                v->emplace_back(buf);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&texts));

        // 2) Use IAccessible to walk the accessible tree.
        IAccessible* pAcc = nullptr;
        if (SUCCEEDED(AccessibleObjectFromWindow(hLoadingWnd, OBJID_CLIENT,
                IID_IAccessible, (void**)&pAcc)) && pAcc)
        {
            CollectAccessibleText(pAcc, texts);
            pAcc->Release();
        }

        // Heuristic: pick the longest string that isn't a generic label,
        // button caption, or short progress indicator.
        int bestPercent = -1;
        for (const auto& t : texts)
        {
            size_t p = t.find(L'%');
            if (p != std::wstring::npos && p > 0)
            {
                size_t start = p;
                while (start > 0 && iswdigit(t[start - 1]))
                    --start;
                if (start < p)
                {
                    int val = _wtoi(t.substr(start, p - start).c_str());
                    if (val >= 0 && val <= 100 && val > bestPercent)
                        bestPercent = val;
                    continue;
                }
            }

            // Some Hauptwerk builds expose progress as plain number text (e.g. "90") without '%'.
            std::wstring trimmed = t;
            while (!trimmed.empty() && iswspace(trimmed.front())) trimmed.erase(trimmed.begin());
            while (!trimmed.empty() && iswspace(trimmed.back())) trimmed.pop_back();
            if (!trimmed.empty() && trimmed.size() <= 3)
            {
                bool allDigits = true;
                for (wchar_t ch : trimmed)
                {
                    if (!iswdigit(ch)) { allDigits = false; break; }
                }
                if (allDigits)
                {
                    int val = _wtoi(trimmed.c_str());
                    if (val >= 0 && val <= 100 && val > bestPercent)
                        bestPercent = val;
                }
            }
        }
        if (bestPercent >= 0)
            g_streamDeckLoadingProgress.store(bestPercent);

        std::wstring best;
        for (const auto& t : texts)
        {
            if (_wcsicmp(t.c_str(), L"Loading organ") == 0) continue;
            if (_wcsicmp(t.c_str(), L"Cancel") == 0) continue;
            if (_wcsicmp(t.c_str(), L"OK") == 0) continue;
            if (_wcsicmp(t.c_str(), L"Close") == 0) continue;
            // Skip short percentage strings like "42%"
            if (t.size() < 6 && t.find(L'%') != std::wstring::npos) continue;
            if (t.size() > best.size())
                best = t;
        }

        // Clean up the extracted title.
        // The IAccessible text typically looks like:
        //   "Loading: StAnnesMoseley\nPlease wait."
        // Strip the "Loading: " prefix and "\nPlease wait." suffix
        // so that only the organ name remains.
        constexpr wchar_t kLoadingPrefix[] = L"Loading: ";
        constexpr size_t kLoadingPrefixLen = (sizeof(kLoadingPrefix) / sizeof(wchar_t)) - 1;
        if (best.size() > kLoadingPrefixLen &&
            _wcsnicmp(best.c_str(), kLoadingPrefix, kLoadingPrefixLen) == 0)
        {
            best = best.substr(kLoadingPrefixLen);
        }
        // Remove everything from the first newline onwards ("\nPlease wait." etc.)
        size_t nl = best.find(L'\n');
        if (nl != std::wstring::npos)
        {
            best = best.substr(0, nl);
        }
        // Trim trailing whitespace
        while (!best.empty() && (best.back() == L' ' || best.back() == L'\t' || best.back() == L'\r'))
        {
            best.pop_back();
        }

        return best;
    }

    // True when a visible top-level window title starts with prefix. GetWindowText
    // on another process's window reads the cached caption (never blocks).
    static bool IsVisibleWindowWithTitlePrefix(const wchar_t* prefix)
    {
        struct Ctx { const wchar_t* prefix; size_t len; bool found; } ctx{ prefix, wcslen(prefix), false };
        EnumWindows([](HWND h, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(lp);
            if (!IsWindowVisible(h))
                return TRUE;
            wchar_t title[256] = {};
            GetWindowTextW(h, title, static_cast<int>(_countof(title)));
            if (_wcsnicmp(title, c->prefix, c->len) == 0)
            {
                c->found = true;
                return FALSE;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
        return ctx.found;
    }

    DWORD WINAPI OrganLoadingWatchThread(LPVOID)
    {
        bool wasLoading = false;
        HWND hLastLoadingWnd = nullptr;
        bool titleExtracted = false;
        bool cancelDetected = false;
        bool reroutedManualLoad = false;
        bool rerouteAdjusting = false;
        // "Load organ, adjusting rank audio/memory options/routing ..." session.
        // Hauptwerk loads in phases ("Loading organ" windows and the rank options
        // dialog), so while a session is active a "Loading organ" window closing
        // without an organ is not treated as a cancel right away: the reset is
        // deferred until the whole session ends without an organ loaded.
        bool adjustActive = false;
        bool adjustBridge = false;      // the bridge invoked the adjusting item
        bool adjustRankSeen = false;    // rank options dialog shown in this session
        bool adjustDeferredCancel = false;
        unsigned adjustSeqAtDefer = 0;
        ULONGLONG adjustLastActivity = 0;
        auto endAdjustSession = [&](const char* reason) {
            if (adjustActive)
                printf("[AdjustLoad] Adjusting load session ended (%s).\n", reason);
            adjustActive = false;
            adjustBridge = false;
            adjustRankSeen = false;
            adjustDeferredCancel = false;
        };
        unsigned loadSeqAtStart = g_organLoadRequestSeq.load();

        // A cancelled load leaves no organ loaded: clear the indexes set while the
        // loading window was open and notify like an unload, so the console LEDs and
        // the Stream Deck (back to the base profile) do not show the organ as loaded.
        // transient = another load follows (new request or manual-load reroute): keep
        // the pending flag and the switch visuals. Bidule is not touched: its organ
        // profile is only loaded once the organ load completes.
        auto resetCancelledLoad = [](bool transient) {
            g_currentLoadedInstalledOrganIndex = 0;
            g_currentLoadedFavoriteIndex = 0;
            g_streamDeckLoadingInstalledOrganIndex.store(0);
            g_streamDeckLoadingProgress.store(0);
            g_hauptwerkOrganTitle.clear();
            NotifyOrganInfoTitleChanged();
            if (!transient)
                g_pendingOrganLoad = false;
            SendUnloadOrganMidiMessage(!transient);
            printf("[OrganLoadingWatch] Cancelled load reset as unload (%s).\n",
                transient ? "another load follows" : "no organ loaded");
        };
        while (running)
        {
            HWND hWnd = FindWindowW(nullptr, L"Loading organ");
            bool loadingWindowExists = (hWnd != nullptr && IsWindow(hWnd));
            bool loading = (loadingWindowExists && IsWindowVisible(hWnd));

            {
                ULONGLONG now = GetTickCount64();
                if (g_adjustBridgeInvokeTick.exchange(0) != 0)
                {
                    endAdjustSession("new bridge adjusting load");
                    adjustActive = true;
                    adjustBridge = true;
                    adjustLastActivity = now;
                    g_adjustMenuPickTick.store(0);
                    printf("[AdjustLoad] Bridge invoked '%S': rank options dialog expected.\n", mLOAD_ORGAN_ADJUSTING_ITEM);
                }
                ULONGLONG pickTick = g_adjustMenuPickTick.load();
                if (pickTick != 0)
                {
                    if (IsVisibleWindowWithTitlePrefix(L"Load organ"))
                    {
                        g_adjustMenuPickTick.store(0);
                        if (!adjustActive)
                        {
                            adjustActive = true;
                            adjustBridge = false;
                            adjustRankSeen = false;
                            adjustDeferredCancel = false;
                        }
                        adjustLastActivity = now;
                        printf("[AdjustLoad] User picked '%S' in the Hauptwerk Organ menu.\n", mLOAD_ORGAN_ADJUSTING_ITEM);
                    }
                    else if (now - pickTick > 3000)
                    {
                        // Menu dismissed with the item highlighted: no dialog followed.
                        g_adjustMenuPickTick.store(0);
                    }
                }
                if (adjustActive)
                {
                    std::wstring rankDlgTitle = GetRankOptionsDialogTitle();
                    HWND hRankDlg = FindWindowW(nullptr, rankDlgTitle.c_str());
                    bool rankDlgPresent = (hRankDlg != nullptr && IsWindow(hRankDlg) && IsWindowVisible(hRankDlg));
                    if (rankDlgPresent && !adjustRankSeen)
                    {
                        adjustRankSeen = true;
                        printf("[AdjustLoad] Rank options dialog shown (HWND=%p).\n", (void*)hRankDlg);
                        if (GetForegroundWindow() != hRankDlg)
                            SetForegroundWindow(hRankDlg);
                    }
                    // A cancelled "Loading organ" window may stay around hidden, so
                    // only a visible one counts as activity.
                    if (rankDlgPresent || loading || IsVisibleWindowWithTitlePrefix(L"Load organ"))
                    {
                        adjustLastActivity = now;
                    }
                    else if (now - adjustLastActivity > 5000)
                    {
                        if (adjustDeferredCancel && !isOrganLoaded)
                        {
                            printf("[AdjustLoad] No organ loaded at the end of the adjusting load: deferred cancel reset.\n");
                            resetCancelledLoad(g_pendingManualRerouteInstalledOrganIndex.load() != 0 ||
                                               g_organLoadRequestSeq.load() != adjustSeqAtDefer);
                        }
                        endAdjustSession("no Hauptwerk load window left");
                    }
                }
            }
            if (loadingWindowExists)
            {
                hLastLoadingWnd = hWnd;

                // Detect cancellation by monitoring window visibility.
                // When the user (or our code) presses Cancel, Hauptwerk
                // hides the dialog before destroying it.  A window that
                // still exists but is no longer visible means the loading
                // was cancelled.
                if (!cancelDetected && !IsWindowVisible(hWnd))
                {
                    cancelDetected = true;
                    printf("[OrganLoadingWatch] Window hidden (HWND=%p) - waiting 1s to verify...\n", (void*)hWnd);
                    Sleep(1000);

                    bool organLoaded = isOrganLoaded;
                    if (!organLoaded)
                    {
                        g_organLoadCancelled = true;
                        printf("[OrganLoadingWatch] CANCEL confirmed (isOrganLoaded=%d)\n", (int)organLoaded);
                        bool transient = g_pendingManualRerouteInstalledOrganIndex.load() != 0 ||
                                         g_organLoadRequestSeq.load() != loadSeqAtStart;
                        if (adjustActive && !transient)
                        {
                            adjustDeferredCancel = true;
                            adjustSeqAtDefer = loadSeqAtStart;
                            printf("[AdjustLoad] Loading window closed without an organ during an adjusting load: reset deferred to the end of the session.\n");
                        }
                        else
                            resetCancelledLoad(transient);
                    }
                    else
                    {
                        g_organLoadCancelled = false;
                        cancelDetected = false;  // window hidden = load complete, not a cancel
                        printf("[OrganLoadingWatch] Load OK (isOrganLoaded=%d)\n", (int)organLoaded);
                    }
                }

                // While loading, keep reading loading-window text (also updates progress),
                // but extract/match the organ title only once.
                if (loading)
                {
                    std::wstring title = TryExtractOrganTitleFromLoadingWindow(hWnd);
                    if (!title.empty() && !titleExtracted)

                    {
                        printf("[OrganLoadingWatch] Extracted organ title: %S\n", title.c_str());
                        g_hauptwerkOrganTitle = title;
                        NotifyOrganInfoTitleChanged();
                        titleExtracted = true;

                        // Compare with standby organs stored in Settings.xml
                        // (exact match, then ignoring surrounding whitespace).
                        std::vector<std::wstring> standbyNames = LoadStandbyOrganNames();
                        int idx = FindOrganNameIndex(standbyNames, title);
                        if (idx >= 0 && idx < 32)
                        {
                            printf("[OrganLoadingWatch] MATCH Standby_Organ0%d: %S\n",
                                idx + 1, standbyNames[idx].c_str());

                            g_currentLoadedFavoriteIndex = idx + 1;
                            printf("[OrganLoadingWatch] g_currentLoadedFavoriteIndex = %d\n", idx + 1);

                            // Send MIDI out: BF 50 <1-based index>
                            DWORD midiMsg = CC_ch16 | (BF_0x50 << 8) | ((idx + 1) << 16);
                            EnqueueMidiOutMessage(midiMsg);
                            printf("[OrganLoadingWatch] Sent MIDI BF 50 %02X\n", idx + 1);
                        }

                        // Also compare with the installed organs list so that BF 51
                        // buttons are lit correctly when the Stream Deck starts late.
                        std::vector<std::wstring> installedNames = LoadInstalledOrganNames();
                        int iidx = FindOrganNameIndex(installedNames, title);
                        // Once the rank options dialog has been confirmed the load is
                        // final (Hauptwerk is regenerating the cache and ignores a
                        // cancel), so it must not be rerouted.
                        bool rankOptionsConfirmed = (adjustActive && adjustRankSeen) ||
                                                    g_rankOptionsDialogActive.load() ||
                                                    g_rankPresetSessionRunning.load();
                        if (iidx < 0)
                        {
                            printf("[OrganLoadingWatch] NO MATCH for '%S' among %d installed organ(s).\n",
                                title.c_str(), static_cast<int>(installedNames.size()));
                        }
                        else if (!g_pendingOrganLoad.load() && !reroutedManualLoad && !(adjustActive && adjustBridge) &&
                                 !rankOptionsConfirmed)
                        {
                            reroutedManualLoad = true;
                            // Adjusting load picked by the user: reroute through the
                            // adjusting item so the rank options dialog is still shown
                            // (unless the user has already confirmed it).
                            rerouteAdjusting = adjustActive && !adjustRankSeen;
                            printf("[AudioPreload] Manual organ load detected: %S (index=%d)%s. Cancelling and rerouting through deferred preload flow.\n",
                                installedNames[iidx].c_str(), iidx + 1,
                                rerouteAdjusting ? " [adjusting rank options]" : "");
                            g_pendingManualRerouteInstalledOrganIndex.store(iidx + 1);
                            PostMessageW(hWnd, WM_KEYDOWN, VK_RETURN, 0);
                            PostMessageW(hWnd, WM_KEYUP, VK_RETURN, 0);
                            printf("[AudioPreload] Manual organ load marked for reroute after cancel confirmation (index=%d).\n", iidx + 1);
                        }
                        else
                        {
                            if (rankOptionsConfirmed && !g_pendingOrganLoad.load())
                                printf("[AdjustLoad] Rank options confirmed: manual load accepted without reroute.\n");
                            printf("[OrganLoadingWatch] MATCH InstalledOrgan %d: %S\n",
                                iidx + 1, installedNames[iidx].c_str());

                            g_currentLoadedInstalledOrganIndex = iidx + 1;
                            printf("[OrganLoadingWatch] g_currentLoadedInstalledOrganIndex = %d\n", iidx + 1);

                            // Send MIDI out: BF 51 <1-based index>
                            DWORD midiMsg = CC_ch16 | (BF_0x51 << 8) | ((iidx + 1) << 16);
                            EnqueueMidiOutMessage(midiMsg);
                            printf("[OrganLoadingWatch] Sent MIDI BF 51 %02X\n", iidx + 1);
                        }
                    }
                }
            }
            if (loading != wasLoading)
            {
                if (!loading)
                    {
                        printf("[OrganLoadingWatch] Window no longer visible (HWND=%p, cancelDetected=%d)\n",
                            (void*)hLastLoadingWnd, (int)cancelDetected);

                        if (!cancelDetected)
                        {
                            // Window stopped being visible without the explicit cancel path.
                            // Wait and verify as fallback.
                            printf("[OrganLoadingWatch] Fallback: waiting 1s to verify outcome...\n");
                            Sleep(1000);

                            bool organLoaded = isOrganLoaded;
                            g_organLoadCancelled = !organLoaded;

                            printf("[OrganLoadingWatch] Loading organ %s (isOrganLoaded=%d)\n",
                                organLoaded ? "COMPLETED" : "CANCELLED", (int)organLoaded);

                            if (!organLoaded)
                            {
                                int rerouteIndex = g_pendingManualRerouteInstalledOrganIndex.exchange(0);
                                if (rerouteIndex > 0)
                                {
                                    // Transient cancel before requeue: do not reset switch visuals
                                    resetCancelledLoad(true);
                                    printf("[OrganLoadingWatch] Cancel notification sent (requeue follows)\n");
                                    printf("[AudioPreload] Fallback cancel confirmed. Requeueing installed organ %d via deferred preload flow.\n", rerouteIndex);
                                    EnqueueLoadInstalledOrgan(rerouteIndex, rerouteAdjusting);
                                }
                                else
                                {
                                    // True cancel resets switch visuals, unless a new load was requested.
                                    bool transient = g_organLoadRequestSeq.load() != loadSeqAtStart;
                                    if (adjustActive && !transient)
                                    {
                                        adjustDeferredCancel = true;
                                        adjustSeqAtDefer = loadSeqAtStart;
                                        printf("[AdjustLoad] Loading window closed without an organ during an adjusting load: reset deferred to the end of the session.\n");
                                    }
                                    else
                                    {
                                        resetCancelledLoad(transient);
                                        printf("[OrganLoadingWatch] Cancel notification sent (no requeue)\n");
                                    }
                                }
                            }
                            else
                            {
                                g_pendingManualRerouteInstalledOrganIndex.store(0);
                                endAdjustSession("organ loaded");
                                // Organ fully loaded — restore saved switch states.
                                // Wait briefly to ensure Hauptwerk is ready to receive CC.
                                int loadedIdx = g_currentLoadedInstalledOrganIndex.load();
                                printf("[OrganLoadingWatch] Organ load complete, restoring switch states for index=%d\n", loadedIdx);
                                Sleep(1500);
                                NotifyStreamDeckSwitchesForOrgan(loadedIdx);
                                // Build and persist the Ahlborn↔Hauptwerk stop mappings
                                // for this organ so they are available for diagnostics and
                                // future use (e.g. auto-configuration of new switches).
                                std::wstring uid = GetInstalledOrganUniqueId(loadedIdx);
                                if (!uid.empty())
                                {
                                    SaveLastLoadedOrgan(uid);
                                    int nMapped = BuildOrganStopMappings(uid);
                                    printf("[OrganLoadingWatch] BuildOrganStopMappings: %d stop(s) mapped.\n", nMapped);
                                    {
                                        OrganAudioConfigSummary audio = AnalyzeOrganAudioConfig(uid);
                                        printf("[RankAudio] Organ %d: %S\n", loadedIdx,
                                               FormatOrganAudioConfigSummary(audio).c_str());
                                    }
                                    // Presets still called "Preset NN" get a name from their rank options.
                                    if (AutoNameCachePresets(uid) > 0)
                                        NotifyStreamDeckPresets(loadedIdx);
                                    // Start the config-file watcher so that any stop assignment
                                    // made in Hauptwerk while this organ is loaded triggers a
                                    // rebuild of OrganStopMappings without requiring a reload.
                                    StartOrganConfigWatcher(uid);
                                    NotifyHauptwerkStopMappingsChanged();
                                }
                            }
                        }
                        else
                        {
                            if (g_organLoadCancelled.load())
                            {
                                int rerouteIndex = g_pendingManualRerouteInstalledOrganIndex.exchange(0);
                                if (rerouteIndex > 0)
                                {
                                    printf("[AudioPreload] Cancelled loading window is no longer visible. Requeueing installed organ %d via deferred preload flow.\n", rerouteIndex);
                                    EnqueueLoadInstalledOrgan(rerouteIndex, rerouteAdjusting);
                                }
                            }
                            else
                            {
                                g_pendingManualRerouteInstalledOrganIndex.store(0);
                            }
                        }

                        hLastLoadingWnd = nullptr;
                        titleExtracted = false;
                        cancelDetected = false;
                        reroutedManualLoad = false;
                        rerouteAdjusting = false;
                    }
                else
                {
                    printf("[OrganLoadingWatch] Loading organ started (HWND=%p)\n", (void*)hWnd);
                    g_organLoadCancelled = false;
                    cancelDetected = false;
                    reroutedManualLoad = false;
                    loadSeqAtStart = g_organLoadRequestSeq.load();
                }
                wasLoading = loading;
            }
            g_isLoadingOrgan = loading;
            if (loading)
            {
                NotifyStreamDeckOrganState(g_currentLoadedInstalledOrganIndex.load());
            }
            else if (!loadingWindowExists)
            {
                NotifyStreamDeckOrganState(g_currentLoadedInstalledOrganIndex.load());
            }
            Sleep(200);
        }
        g_isLoadingOrgan = false;
        return 0;
    }

    void StartTrayIconFlashing()
    {
        g_trayFlashActive = true;
        if (g_trayFlashThread)
        {
            DWORD exitCode = 0;
            if (GetExitCodeThread(g_trayFlashThread, &exitCode) && exitCode != STILL_ACTIVE)
            {
                CloseHandle(g_trayFlashThread);
                g_trayFlashThread = nullptr;
            }
        }

        if (!g_trayFlashThread)
        {
            g_trayFlashThread = CreateThread(nullptr, 0, TrayFlashThread, nullptr, 0, nullptr);
        }
    }

    void StopTrayIconFlashingInternal()
    {
        g_trayFlashActive = false;
    }

    // Logs the names of the currently open MIDI output ports.
    void LogOpenOutputPorts()
    {
        EnterCriticalSection(&g_midiOutLock);
        HMIDIOUT out1 = hMidiOut;
        HMIDIOUT out2 = hMidiOut2;
        LeaveCriticalSection(&g_midiOutLock);

        if (out1 != nullptr)
        {
            UINT id1 = 0;
            MIDIOUTCAPSW caps1{};
            if (midiOutGetID(out1, &id1) == MMSYSERR_NOERROR &&
                midiOutGetDevCapsW(id1, &caps1, sizeof(caps1)) == MMSYSERR_NOERROR)
                printf("[StreamDeck] Output 01 open: [%u] %S\n", id1, caps1.szPname);
        }
        else
        {
            printf("[StreamDeck] Output 01: NOT open\n");
        }

        if (out2 != nullptr)
        {
            UINT id2 = 0;
            MIDIOUTCAPSW caps2{};
            if (midiOutGetID(out2, &id2) == MMSYSERR_NOERROR &&
                midiOutGetDevCapsW(id2, &caps2, sizeof(caps2)) == MMSYSERR_NOERROR)
                printf("[StreamDeck] Output 02 open: [%u] %S\n", id2, caps2.szPname);
        }
        else
        {
            printf("[StreamDeck] Output 02: NOT open\n");
        }
    }

    // Sends the current organ state (favorite and/or installed) to the Stream Deck,
    // retrying at 500 ms, 2000 ms and 4000 ms after plugin detection
    // to cover slow plugin initialisation times.
    void SyncStreamDeckOrganState()
    {
        int favIdx  = g_currentLoadedFavoriteIndex.load();
        int instIdx = g_currentLoadedInstalledOrganIndex.load();
        if (favIdx <= 0 && instIdx <= 0)
        {
            printf("[StreamDeck] No organ loaded, skipping state sync.\n");
            return;
        }

        constexpr DWORD kRetryDelays[] = { 500, 1500, 2000 }; // cumulative gaps: 500, 2000, 4000 ms
        for (DWORD delay : kRetryDelays)
        {
            if (!running) break;
            Sleep(delay);

            favIdx  = g_currentLoadedFavoriteIndex.load();
            instIdx = g_currentLoadedInstalledOrganIndex.load();
            if (favIdx <= 0 && instIdx <= 0)
            {
                printf("[StreamDeck] Organ unloaded during retry, aborting sync.\n");
                break;
            }

            LogOpenOutputPorts();

            if (favIdx > 0)
            {
                DWORD midiMsg = CC_ch16 | (BF_0x50 << 8) | (static_cast<DWORD>(favIdx) << 16);
                bool enqueued = EnqueueMidiOutMessage(midiMsg);
                printf("[StreamDeck] Send BF 50 %02X (favorite %d): %s\n",
                    favIdx, favIdx, enqueued ? "enqueued OK" : "FAILED (queue full?)");
            }

            if (instIdx > 0)
            {
                DWORD midiMsg = CC_ch16 | (BF_0x51 << 8) | (static_cast<DWORD>(instIdx) << 16);
                bool enqueued = EnqueueMidiOutMessage(midiMsg);
                printf("[StreamDeck] Send BF 51 %02X (installed %d): %s\n",
                    instIdx, instIdx, enqueued ? "enqueued OK" : "FAILED (queue full?)");
            }
        }
    }

    DWORD WINAPI StreamDeckMonitorThread(LPVOID)
    {
        constexpr wchar_t kPluginProcess[] = L"se.trevligaspel.midiplugin.exe";
        bool wasRunning = false;
        while (running)
        {
            bool isRunning = IsProcessRunningByName(kPluginProcess);
            if (isRunning && !wasRunning)
            {
                printf("[StreamDeck] Plugin process started: %S\n", kPluginProcess);
                SyncStreamDeckOrganState();
            }
            else if (!isRunning && wasRunning)
            {
                printf("[StreamDeck] Plugin process stopped: %S\n", kPluginProcess);
            }
            wasRunning = isRunning;
            Sleep(500);
        }
        return 0;
    }

    void StartStreamDeckMonitor()
    {
        if (g_streamDeckMonitorThread)
        {
            DWORD exitCode = 0;
            if (GetExitCodeThread(g_streamDeckMonitorThread, &exitCode) && exitCode != STILL_ACTIVE)
            {
                CloseHandle(g_streamDeckMonitorThread);
                g_streamDeckMonitorThread = nullptr;
            }
        }

        if (!g_streamDeckMonitorThread)
        {
            g_streamDeckMonitorThread = CreateThread(nullptr, 0, StreamDeckMonitorThread, nullptr, 0, nullptr);
        }
    }

    // True when the accessible tree contains a control the user can interact with
    // (button, edit field, list, check/radio box, combo).
    static bool HasInteractiveAccessible(IAccessible* pAcc, int depth = 0)
    {
        if (!pAcc || depth > 5) return false;

        long childCount = 0;
        pAcc->get_accChildCount(&childCount);
        if (childCount <= 0 || childCount > 200) return false;

        std::vector<VARIANT> children(childCount);
        for (auto& v : children) VariantInit(&v);
        long obtained = 0;
        if (FAILED(AccessibleChildren(pAcc, 0, childCount, children.data(), &obtained)))
            return false;

        bool found = false;
        for (long i = 0; i < obtained; ++i)
        {
            if (!found)
            {
                IAccessible* target = pAcc;
                IAccessible* pChild = nullptr;
                VARIANT varId;
                varId.vt = VT_I4;
                varId.lVal = CHILDID_SELF;
                if (children[i].vt == VT_DISPATCH && children[i].pdispVal)
                {
                    children[i].pdispVal->QueryInterface(IID_IAccessible, (void**)&pChild);
                    target = pChild;
                }
                else if (children[i].vt == VT_I4)
                {
                    varId.lVal = children[i].lVal;
                }
                else
                {
                    target = nullptr;
                }

                if (target)
                {
                    VARIANT varRole;
                    VariantInit(&varRole);
                    target->get_accRole(varId, &varRole);
                    long role = (varRole.vt == VT_I4) ? varRole.lVal : 0;
                    VariantClear(&varRole);
                    switch (role)
                    {
                    case ROLE_SYSTEM_PUSHBUTTON:
                    case ROLE_SYSTEM_TEXT:
                    case ROLE_SYSTEM_CHECKBUTTON:
                    case ROLE_SYSTEM_RADIOBUTTON:
                    case ROLE_SYSTEM_COMBOBOX:
                    case ROLE_SYSTEM_LIST:
                    case ROLE_SYSTEM_OUTLINE:
                        found = true;
                        break;
                    default:
                        break;
                    }
                    if (!found && pChild)
                        found = HasInteractiveAccessible(pChild, depth + 1);
                }
                if (pChild)
                    pChild->Release();
            }
            VariantClear(&children[i]);
        }
        return found;
    }

    // Hauptwerk shows a transient window titled "Hauptwerk" with "Please wait..."
    // during organ load/unload. It is recognised by its text; as a fallback, after a
    // few checks, any "Hauptwerk" window without interactive controls is accepted
    // (real message boxes always have buttons and must stay visible).
    static bool IsHauptwerkWaitWindow(HWND hwnd, int checks)
    {
        IAccessible* pAcc = nullptr;
        if (FAILED(AccessibleObjectFromWindow(hwnd, OBJID_CLIENT, IID_IAccessible, (void**)&pAcc)) || !pAcc)
            return false;

        std::vector<std::wstring> texts;
        CollectAccessibleText(pAcc, texts);
        bool isWait = false;
        for (auto t : texts)
        {
            for (auto& ch : t) ch = static_cast<wchar_t>(towlower(ch));
            if (t.find(L"please wait") != std::wstring::npos) { isWait = true; break; }
        }
        if (!isWait && checks >= 3)
            isWait = !HasInteractiveAccessible(pAcc);
        pAcc->Release();
        return isWait;
    }

    // While the Hauptwerk main window is hidden, its secondary windows whose title
    // starts with one of kHideableTitles ("Loading organ", "Load organ ...") are
    // parked off-screen, as is the transient "Hauptwerk" / "Please wait..." window
    // (see IsHauptwerkWaitWindow). SW_HIDE is not used on purpose: the windows must stay
    // "visible" for Windows, because the organ loading watcher relies on
    // IsWindowVisible (load/cancel detection), the progress is read via IAccessible
    // and Cancel is posted to the dialog. The automatic organ load (LoadOrganByName)
    // also looks for a visible "Load organ" dialog; it selects via IAccessible and
    // confirms with Enter, both independent of the window position. Parked windows
    // are moved back to their original position as soon as the main window is shown.
    // Interactive dialogs (message boxes, auto-detect, rank options) stay visible.
    // Moves use SWP_ASYNCWINDOWPOS so this thread never blocks on a busy Hauptwerk
    // GUI thread, and an out-of-context WinEvent hook (EVENT_OBJECT_SHOW) wakes the
    // loop as soon as Hauptwerk shows a window instead of waiting for the next poll.
    static void CALLBACK HauptwerkShowWinEventProc(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD)
    {
        // Nothing to do here: delivering the event wakes MsgWaitForMultipleObjects
        // in HauptwerkDialogHideThread, which then rescans immediately.
    }

    // Organ menu pick detection for "Load organ, adjusting ...". Qt raises
    // EVENT_OBJECT_FOCUS on the QPopup window for each highlighted menu item (mouse
    // hover or keyboard) and EVENT_SYSTEM_MENUPOPUPEND when a menu closes, so the
    // item highlighted when the menu closes is the picked one. A dismissal with the
    // item highlighted is filtered out by OrganLoadingWatchThread, which confirms the
    // pick only if a "Load organ" dialog follows.
    static bool s_hwMenuAdjustingHighlighted = false; // HauptwerkDialogHideThread only

    static void CALLBACK HauptwerkMenuWinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd,
        LONG idObject, LONG idChild, DWORD, DWORD)
    {
        if (event == EVENT_SYSTEM_MENUPOPUPSTART)
        {
            s_hwMenuAdjustingHighlighted = false;
            return;
        }
        if (event == EVENT_SYSTEM_MENUPOPUPEND)
        {
            if (s_hwMenuAdjustingHighlighted)
                g_adjustMenuPickTick.store(GetTickCount64());
            return;
        }
        if (event != EVENT_OBJECT_FOCUS || !hwnd || idObject != OBJID_CLIENT || idChild <= 0)
            return;
        wchar_t cls[32] = {};
        GetClassNameW(hwnd, cls, static_cast<int>(_countof(cls)));
        if (wcscmp(cls, L"QPopup") != 0)
            return;

        bool adjusting = false;
        IAccessible* acc = nullptr;
        VARIANT child;
        VariantInit(&child);
        if (SUCCEEDED(AccessibleObjectFromEvent(hwnd, idObject, idChild, &acc, &child)) && acc)
        {
            BSTR name = nullptr;
            if (SUCCEEDED(acc->get_accName(child, &name)) && name)
            {
                adjusting = (_wcsicmp(name, mLOAD_ORGAN_ADJUSTING_ITEM) == 0);
                SysFreeString(name);
            }
            acc->Release();
        }
        VariantClear(&child);
        s_hwMenuAdjustingHighlighted = adjusting;
        if (!adjusting)
            g_adjustMenuPickTick.store(0);
    }

    DWORD WINAPI HauptwerkDialogHideThread(LPVOID)
    {
        static const wchar_t* const kHideableTitles[] = { L"Loading organ", L"Load organ" };
        struct Parked { HWND hwnd; RECT rc; };
        struct WaitCheck { HWND hwnd; int checks; };
        struct EnumCtx { DWORD pid; HWND main; std::vector<Parked>* parked; std::vector<HWND>* logged; std::vector<WaitCheck>* waitChecks; bool unloadPark; };
        std::vector<Parked> parked;
        std::vector<HWND> logged;
        std::vector<WaitCheck> waitChecks;
        HWINEVENTHOOK showHook = nullptr;
        HWINEVENTHOOK menuPopupHook = nullptr;
        HWINEVENTHOOK menuFocusHook = nullptr;
        DWORD showHookPid = 0;

        auto moveBack = [](const Parked& p) {
            if (IsWindow(p.hwnd))
                SetWindowPos(p.hwnd, nullptr, p.rc.left, p.rc.top, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        };

        while (running)
        {
            // Wait up to 50 ms, waking immediately when a WinEvent is delivered.
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }

            HWND hwMain = g_hauptwerkMainWindow.load();
            bool mainHidden = hwMain && IsWindow(hwMain) && !IsWindowVisible(hwMain);

            DWORD hwPid = 0;
            if (hwMain && IsWindow(hwMain))
                GetWindowThreadProcessId(hwMain, &hwPid);
            if (hwPid != showHookPid)
            {
                if (showHook)
                    UnhookWinEvent(showHook);
                if (menuPopupHook)
                    UnhookWinEvent(menuPopupHook);
                if (menuFocusHook)
                    UnhookWinEvent(menuFocusHook);
                showHook = hwPid ? SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr,
                    HauptwerkShowWinEventProc, hwPid, 0, WINEVENT_OUTOFCONTEXT) : nullptr;
                menuPopupHook = hwPid ? SetWinEventHook(EVENT_SYSTEM_MENUPOPUPSTART, EVENT_SYSTEM_MENUPOPUPEND, nullptr,
                    HauptwerkMenuWinEventProc, hwPid, 0, WINEVENT_OUTOFCONTEXT) : nullptr;
                menuFocusHook = hwPid ? SetWinEventHook(EVENT_OBJECT_FOCUS, EVENT_OBJECT_FOCUS, nullptr,
                    HauptwerkMenuWinEventProc, hwPid, 0, WINEVENT_OUTOFCONTEXT) : nullptr;
                s_hwMenuAdjustingHighlighted = false;
                showHookPid = hwPid;
            }

            // Release windows that were destroyed or hidden by Hauptwerk itself, so a
            // reused dialog never reappears off-screen.
            for (size_t i = 0; i < parked.size();)
            {
                if (!IsWindow(parked[i].hwnd) || !IsWindowVisible(parked[i].hwnd) || !mainHidden)
                {
                    moveBack(parked[i]);
                    if (!mainHidden && IsWindow(parked[i].hwnd))
                        printf("[HwHide] Hauptwerk main window visible: dialog restored (HWND=%p).\n", (void*)parked[i].hwnd);
                    parked.erase(parked.begin() + static_cast<std::ptrdiff_t>(i));
                }
                else
                    ++i;
            }
            if (!mainHidden)
            {
                logged.clear();
                waitChecks.clear();
                g_hwUnloadParkUntil.store(0);
                continue;
            }

            for (size_t i = 0; i < waitChecks.size();)
            {
                if (!IsWindow(waitChecks[i].hwnd) || !IsWindowVisible(waitChecks[i].hwnd))
                    waitChecks.erase(waitChecks.begin() + static_cast<std::ptrdiff_t>(i));
                else
                    ++i;
            }

            EnumCtx ctx{ 0, hwMain, &parked, &logged, &waitChecks,
                         GetTickCount64() < g_hwUnloadParkUntil.load() };
            GetWindowThreadProcessId(hwMain, &ctx.pid);
            EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<EnumCtx*>(lp);
                DWORD pid = 0;
                GetWindowThreadProcessId(hwnd, &pid);
                if (pid != c->pid || hwnd == c->main || !IsWindowVisible(hwnd))
                    return TRUE;
                for (const auto& p : *c->parked)
                    if (p.hwnd == hwnd) return TRUE;
                wchar_t title[256] = {};
                GetWindowTextW(hwnd, title, static_cast<int>(_countof(title)));
                if (title[0] == L'\0')
                    return TRUE;
                bool hideable = false;
                for (const wchar_t* t : kHideableTitles)
                    if (_wcsnicmp(title, t, wcslen(t)) == 0) { hideable = true; break; }
                if (!hideable && _wcsicmp(title, L"Hauptwerk") == 0 && c->unloadPark)
                {
                    // Bridge-initiated unload: this is the "Please wait..." window.
                    hideable = true;
                }
                if (!hideable && _wcsicmp(title, L"Hauptwerk") == 0)
                {
                    bool alreadyLogged = false;
                    for (HWND h : *c->logged)
                        if (h == hwnd) { alreadyLogged = true; break; }
                    if (!alreadyLogged)
                    {
                        WaitCheck* wc = nullptr;
                        for (auto& w : *c->waitChecks)
                            if (w.hwnd == hwnd) { wc = &w; break; }
                        if (!wc)
                        {
                            c->waitChecks->push_back({ hwnd, 0 });
                            wc = &c->waitChecks->back();
                        }
                        int checks = ++wc->checks;
                        hideable = IsHauptwerkWaitWindow(hwnd, checks);
                        if (hideable || checks >= 10)
                        {
                            for (size_t i = 0; i < c->waitChecks->size(); ++i)
                                if ((*c->waitChecks)[i].hwnd == hwnd)
                                {
                                    c->waitChecks->erase(c->waitChecks->begin() + static_cast<std::ptrdiff_t>(i));
                                    break;
                                }
                        }
                        else
                        {
                            // Not decided yet: Qt may still be populating the window.
                            return TRUE;
                        }
                    }
                }
                if (!hideable)
                {
                    bool seen = false;
                    for (HWND h : *c->logged)
                        if (h == hwnd) { seen = true; break; }
                    if (!seen)
                    {
                        c->logged->push_back(hwnd);
                        printf("[HwHide] Hauptwerk window left visible: '%S' (HWND=%p).\n", title, (void*)hwnd);
                    }
                    return TRUE;
                }
                RECT rc{};
                if (!GetWindowRect(hwnd, &rc))
                    return TRUE;
                // Park just left of the whole virtual desktop, same height.
                int x = GetSystemMetrics(SM_XVIRTUALSCREEN) - (rc.right - rc.left) - 200;
                SetWindowPos(hwnd, nullptr, x, rc.top, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
                c->parked->push_back({ hwnd, rc });
                printf("[HwHide] Hauptwerk main window hidden: '%S' moved off-screen (HWND=%p)%s.\n",
                       title, (void*)hwnd, c->unloadPark ? " [unload]" : "");
                return TRUE;
            }, reinterpret_cast<LPARAM>(&ctx));
        }

        if (showHook)
            UnhookWinEvent(showHook);
        if (menuPopupHook)
            UnhookWinEvent(menuPopupHook);
        if (menuFocusHook)
            UnhookWinEvent(menuFocusHook);
        for (const auto& p : parked)
            moveBack(p);
        return 0;
    }

    void StartHauptwerkTitleMonitor()
    {
        if (g_hauptwerkTitleMonitorThread)
        {
            DWORD exitCode = 0;
            if (GetExitCodeThread(g_hauptwerkTitleMonitorThread, &exitCode) && exitCode != STILL_ACTIVE)
            {
                CloseHandle(g_hauptwerkTitleMonitorThread);
                g_hauptwerkTitleMonitorThread = nullptr;
            }
        }

        if (!g_hauptwerkTitleMonitorThread)
        {
            g_hauptwerkTitleMonitorThread = CreateThread(nullptr, 0, HauptwerkTitleMonitorThread, nullptr, 0, nullptr);
        }

        if (g_organLoadingWatchThread)
        {
            DWORD exitCode = 0;
            if (GetExitCodeThread(g_organLoadingWatchThread, &exitCode) && exitCode != STILL_ACTIVE)
            {
                CloseHandle(g_organLoadingWatchThread);
                g_organLoadingWatchThread = nullptr;
            }
        }

        if (!g_organLoadingWatchThread)
        {
            g_organLoadingWatchThread = CreateThread(nullptr, 0, OrganLoadingWatchThread, nullptr, 0, nullptr);
        }

        if (g_hauptwerkDialogHideThread)
        {
            DWORD exitCode = 0;
            if (GetExitCodeThread(g_hauptwerkDialogHideThread, &exitCode) && exitCode != STILL_ACTIVE)
            {
                CloseHandle(g_hauptwerkDialogHideThread);
                g_hauptwerkDialogHideThread = nullptr;
            }
        }

        if (!g_hauptwerkDialogHideThread)
        {
            g_hauptwerkDialogHideThread = CreateThread(nullptr, 0, HauptwerkDialogHideThread, nullptr, 0, nullptr);
        }

        EnsureTrayLoadIndicatorThread();
    }

	bool OpenMidiDevice(UINT devIndex)
	{
		MIDIINCAPS caps;
		if (midiInGetDevCaps(devIndex, &caps, sizeof(caps)) != MMSYSERR_NOERROR)
		{
			printf("[OpenMidiDevice] : Failed to query device 01 capabilities for device %u.\n", devIndex);
			g_inputDeviceOpen = false;
			return false;
		}

		printf("[OpenMidiDevice] : Opening Midi Input device 01: [%S]\n", caps.szPname);

		if (midiInOpen(&hMidiIn,
			devIndex,
			(DWORD_PTR)MidiInProc,
			0,
			CALLBACK_FUNCTION) != MMSYSERR_NOERROR)
		{
			printf("[OpenMidiDevice] : Failed to open MIDI device 01.\n");
			g_inputDeviceOpen = false;
			return false;
		}

		midiInStart(hMidiIn);
		g_inputDeviceOpen = true;
		// Keep slot-0 in the dynamic vector in sync.
		if (g_midiIns.empty())
			g_midiIns.push_back(hMidiIn);
		else
			g_midiIns[0] = hMidiIn;
		RegisterBridgeSysexBuffer(hMidiIn);
		return true;
	}

	bool OpenMidiDevice2(UINT devIndex)
	{
		MIDIINCAPS caps;
		if (midiInGetDevCaps(devIndex, &caps, sizeof(caps)) != MMSYSERR_NOERROR)
		{
			printf("[OpenMidiDevice2] : Failed to query device 02 capabilities for device %u.\n", devIndex);
			g_input2DeviceOpen = false;
			return false;
		}

		printf("[OpenMidiDevice2] : Opening Midi Input device 02: [%S]\n", caps.szPname);

		if (midiInOpen(&hMidiIn2,
			devIndex,
			(DWORD_PTR)MidiInProc,
			0,
			CALLBACK_FUNCTION) != MMSYSERR_NOERROR)
		{
			printf("[OpenMidiDevice2] : Failed to open MIDI device 02.\n");
			g_input2DeviceOpen = false;
			return false;
		}

		midiInStart(hMidiIn2);
		g_input2DeviceOpen = true;
		if (g_midiIns.size() < 2)
			g_midiIns.push_back(hMidiIn2);
		else
			g_midiIns[1] = hMidiIn2;
		RegisterBridgeSysexBuffer(hMidiIn2);
		printf("\n");
		return true;
	}

bool OpenMidiOutputDevice(UINT devIndex)
{
	MIDIOUTCAPS caps;
	if (midiOutGetDevCaps(devIndex, &caps, sizeof(caps)) != MMSYSERR_NOERROR)
	{
		printf("[OpenMidiOutputDevice] : Failed to query output device capabilities for device %u.\n", devIndex);
		g_outputDeviceOpen = false;
		return false;
	}

	// Safety guard: the bridge must never open a physical output device.
	// Only AhlbornBridge Virtual Port is permitted.
	{
		std::wstring devName = caps.szPname;
		if (devName.find(L"AhlbornBridge") == std::wstring::npos)
		{
			printf("[OpenMidiOutputDevice] BLOCKED: attempted to open physical output '%S'. Only AhlbornBridge Virtual Port is allowed.\n", caps.szPname);
			MessageBoxW(nullptr,
				(std::wstring(L"MIDI loop prevention:\n\nThe bridge attempted to open a physical MIDI output device:\n\n") + devName + L"\n\nThis is not allowed. Only \"AhlbornBridge Virtual Port\" may be opened as output.\nThe operation has been blocked.").c_str(),
				L"AhlbornBridge — Output Device Blocked",
				MB_OK | MB_ICONERROR);
			g_outputDeviceOpen = false;
			return false;
		}
	}

	printf("[OpenMidiOutputDevice] : Opening Midi output device 01: [%S]\n", caps.szPname);

	if (midiOutOpen(&hMidiOut, devIndex, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR)
	{
		printf("[OpenMidiOutputDevice] : Failed to open MIDI output device 01.\n");
		g_outputDeviceOpen = false;
		return false;
	}

	printf("\n");
	g_outputDeviceOpen = true;
	EnterCriticalSection(&g_midiOutLock);
	if (g_midiOuts.empty())
		g_midiOuts.push_back(hMidiOut);
	else
		g_midiOuts[0] = hMidiOut;
	LeaveCriticalSection(&g_midiOutLock);
	return true;
}

bool OpenMidiOutput2Device(UINT devIndex)
{
	MIDIOUTCAPS caps;
	if (midiOutGetDevCaps(devIndex, &caps, sizeof(caps)) != MMSYSERR_NOERROR)
	{
		printf("Failed to query output device 2 capabilities for device %u.\n", devIndex);
		g_output2DeviceOpen = false;
		return false;
	}

	// Safety guard: the bridge must never open a physical output device.
	// Only AhlbornBridge Virtual Port is permitted.
	{
		std::wstring devName = caps.szPname;
		if (devName.find(L"AhlbornBridge") == std::wstring::npos)
		{
			printf("[OpenMidiOutput2Device] BLOCKED: attempted to open physical output '%S'. Only AhlbornBridge Virtual Port is allowed.\n", caps.szPname);
			MessageBoxW(nullptr,
				(std::wstring(L"MIDI loop prevention:\n\nThe bridge attempted to open a physical MIDI output device:\n\n") + devName + L"\n\nThis is not allowed. Only \"AhlbornBridge Virtual Port\" may be opened as output.\nThe operation has been blocked.").c_str(),
				L"AhlbornBridge — Output Device Blocked",
				MB_OK | MB_ICONERROR);
			g_output2DeviceOpen = false;
			return false;
		}
	}

	printf("Opening Midi output device 02: [%S]\n", caps.szPname);

	if (midiOutOpen(&hMidiOut2, devIndex, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR)
	{
		printf("Failed to open MIDI output device 02.\n");
		g_output2DeviceOpen = false;
		return false;
	}

	printf("\n");
	g_output2DeviceOpen = true;
	EnterCriticalSection(&g_midiOutLock);
	if (g_midiOuts.size() < 2)
		g_midiOuts.push_back(hMidiOut2);
	else
		g_midiOuts[1] = hMidiOut2;
	LeaveCriticalSection(&g_midiOutLock);
	return true;
}

	bool IsTopLevelWithChild(HWND hWnd)
	{
		if (!hWnd || !IsWindow(hWnd))
		{
			return false;
		}

		if (GetWindow(hWnd, GW_OWNER) != nullptr || GetParent(hWnd) != nullptr)
		{
			return false;
		}

		return GetWindow(hWnd, GW_CHILD) != nullptr;
	}

	// ---------------------------------------------------------------
	// Interactive MIDI input detection helpers.
	// ---------------------------------------------------------------
	std::atomic<int>    g_detectHitIndex{ -1 };
	std::vector<HMIDIIN> g_detectHandles;

	void CALLBACK DetectMidiInProc(HMIDIIN hIn, UINT wMsg, DWORD_PTR /*inst*/,
								   DWORD_PTR /*p1*/, DWORD_PTR /*p2*/)
	{
		if (wMsg != MIM_DATA) return;
		if (g_detectHitIndex.load() >= 0) return;
		for (int i = 0; i < (int)g_detectHandles.size(); ++i)
		{
			if (g_detectHandles[i] == hIn)
			{ g_detectHitIndex.store(i); break; }
		}
	}

}

// Public helper so other modules (e.g., tray icon handler) can trigger the
// same tray flashing behaviour used when Hauptwerk is launched due to FE.
void TriggerTrayIconStartupFlash()
{
    g_trayFlashFromFe = false;
    StartTrayIconFlashing();
}

// Public helper to stop the tray icon flashing animation from other modules.
void StopTrayIconFlashing()
{
    g_trayFlashActive = false;
}

bool IsTrayIconFlashing()
{
    return g_trayFlashActive.load();
}

bool EnqueueMidiOutMessage(DWORD msg)
{
    return g_midiOutQueue.TryEnqueue(msg);
}

// Sends a SysEx message to the same outputs used for Hauptwerk short messages.
bool SendMidiOutSysex(const unsigned char* data, int len)
{
    if (!data || len < 3) return false;
    std::vector<char> buf(data, data + len);
    bool ok = false;
    EnterCriticalSection(&g_midiOutLock);
    for (HMIDIOUT out : g_midiOuts)
    {
        if (out == nullptr) continue;
        MIDIHDR hdr{};
        hdr.lpData = buf.data();
        hdr.dwBufferLength = (DWORD)len;
        hdr.dwBytesRecorded = (DWORD)len;
        if (midiOutPrepareHeader(out, &hdr, sizeof(hdr)) != MMSYSERR_NOERROR) continue;
        if (midiOutLongMsg(out, &hdr, sizeof(hdr)) == MMSYSERR_NOERROR)
        {
            ok = true;
            for (int i = 0; i < 200 && !(hdr.dwFlags & MHDR_DONE); ++i)
                Sleep(1);
        }
        midiOutUnprepareHeader(out, &hdr, sizeof(hdr));
    }
    LeaveCriticalSection(&g_midiOutLock);
    return ok;
}

void EnqueueLoadInstalledOrgan(int index, bool adjusting)
{
    if (index < 1 || index > 127) return;
    if (g_isLoadingOrgan)
    {
        HWND hLoadingWnd = FindWindowW(nullptr, L"Loading organ");
        if (hLoadingWnd)
        {
            PostMessageW(hLoadingWnd, WM_KEYDOWN, VK_RETURN, 0);
            PostMessageW(hLoadingWnd, WM_KEYUP, VK_RETURN, 0);
        }
    }
    g_pendingOrganLoad = true;
    ++g_organLoadRequestSeq;
    g_pendingInstalledOrganAdjusting.store(adjusting);
    g_pendingInstalledOrganIndex.store(index);
    EnsureTrayLoadIndicatorThread();
    g_deferredCmdQueue.TryEnqueue(DeferredCmd::LoadInstalledOrgan);
}

void EnqueueUnloadOrgan()
{
    g_deferredCmdQueue.TryEnqueue(DeferredCmd::LoadFavoriteOrgan0);
}

// No load sequence increment here, so OrganLoadingWatchThread treats it as a
// true cancel and resets everything like an unload.
bool CancelOrganLoad()
{
    if (!g_isLoadingOrgan)
        return false;
    HWND hLoadingWnd = FindWindowW(nullptr, L"Loading organ");
    if (!hLoadingWnd)
        return false;
    PostMessageW(hLoadingWnd, WM_KEYDOWN, VK_RETURN, 0);
    PostMessageW(hLoadingWnd, WM_KEYUP, VK_RETURN, 0);
    return true;
}

void EnqueueToggleBidule()
{
    g_deferredCmdQueue.TryEnqueue(DeferredCmd::ToggleBidule);
}

// Close all dynamic inputs and reopen from the new name list.
void SetAssignedMidiInputNames(const std::vector<std::wstring>& names)
{
    // Release any SysEx receive buffers before closing their input handles.
    // Signal the callback to stop requeuing buffers, then stop/reset each input
    // (this flushes pending buffers synchronously) and unprepare the headers.
    g_bridgeSysexClosing.store(true, std::memory_order_release);
    for (auto& b : g_bridgeSysexBuffers)
    {
        if (b->handle)
        {
            midiInStop(b->handle);
            midiInReset(b->handle);
            midiInUnprepareHeader(b->handle, &b->hdr, sizeof(b->hdr));
        }
    }
    g_bridgeSysexBuffers.clear();
    g_bridgeSysexClosing.store(false, std::memory_order_release);

    // Close all open input handles beyond the first two legacy slots.
    for (size_t i = 2; i < g_midiIns.size(); ++i)
    {
        if (g_midiIns[i])
        {
            midiInStop(g_midiIns[i]);
            midiInReset(g_midiIns[i]);
            midiInClose(g_midiIns[i]);
        }
    }
    g_midiIns.clear();

    // Close legacy slots.
    if (hMidiIn)  { midiInStop(hMidiIn);  midiInReset(hMidiIn);  midiInClose(hMidiIn);  hMidiIn  = nullptr; }
    if (hMidiIn2) { midiInStop(hMidiIn2); midiInReset(hMidiIn2); midiInClose(hMidiIn2); hMidiIn2 = nullptr; }
    g_inputDeviceOpen  = false;
    g_input2DeviceOpen = false;

    UINT numInDevs = midiInGetNumDevs();
    bool anyOpened = false;
    for (size_t slot = 0; slot < names.size(); ++slot)
    {
        const std::wstring& name = names[slot];
        UINT idx = UINT(-1);
        for (UINT i = 0; i < numInDevs; ++i)
        {
            MIDIINCAPS caps = {};
            if (midiInGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR && name == caps.szPname)
            { idx = i; break; }
        }
        if (idx == UINT(-1)) { printf("[SetAssignedMidiInputNames] '%S' not found\n", name.c_str()); continue; }
        if (slot == 0)      anyOpened |= OpenMidiDevice(idx);
        else if (slot == 1) anyOpened |= OpenMidiDevice2(idx);
        else
        {
            HMIDIIN hExtra = nullptr;
            if (midiInOpen(&hExtra, idx, (DWORD_PTR)MidiInProc, 0, CALLBACK_FUNCTION) == MMSYSERR_NOERROR)
            { midiInStart(hExtra); g_midiIns.push_back(hExtra); RegisterBridgeSysexBuffer(hExtra); anyOpened = true; }
        }
    }
    if (!anyOpened) g_inputDeviceOpen = false;
}

// The bridge only ever opens AhlbornBridge Virtual Port as its output.
// Physical output devices (Focusrite, etc.) are owned exclusively by Hauptwerk.
// This function closes any currently open output handles and reopens only the
// virtual port, regardless of what names are passed in.
void SetAssignedMidiOutputNames(const std::vector<std::wstring>& /*names*/)
{
    // Close all currently open output handles.
    EnterCriticalSection(&g_midiOutLock);
    for (size_t i = 2; i < g_midiOuts.size(); ++i)
    {
        if (g_midiOuts[i]) { midiOutReset(g_midiOuts[i]); midiOutClose(g_midiOuts[i]); }
    }
    g_midiOuts.clear();
    if (hMidiOut)  { midiOutReset(hMidiOut);  midiOutClose(hMidiOut);  hMidiOut  = nullptr; }
    if (hMidiOut2) { midiOutReset(hMidiOut2); midiOutClose(hMidiOut2); hMidiOut2 = nullptr; }
    LeaveCriticalSection(&g_midiOutLock);
    g_outputDeviceOpen  = false;
    g_output2DeviceOpen = false;
    g_hwOutputSlotCount.store(0, std::memory_order_relaxed);

    // Reopen only AhlbornBridge Virtual Port.
    UINT numOutDevs = midiOutGetNumDevs();
    for (UINT i = 0; i < numOutDevs; ++i)
    {
        MIDIOUTCAPS caps = {};
        if (midiOutGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR &&
            std::wstring(caps.szPname) == L"AhlbornBridge Virtual Port")
        {
            OpenMidiOutputDevice(i);
            printf("[SetAssignedMidiOutputNames] Opened AhlbornBridge Virtual Port (slot 0)\n");
            break;
        }
    }
}


void clearAllNotes()
{
    for (int ch = 0; ch < kChannels; ++ch)
        clearChannel(ch);
}

bool anyNoteActive()
{
    for (int ch = 0; ch < kChannels; ++ch)
    {
        if (noteState[ch][0].load(std::memory_order_relaxed) != 0 ||
            noteState[ch][1].load(std::memory_order_relaxed) != 0)
            return true;
    }
    return false;
}

bool IsChannelActive(int ch)
{
    if (ch < 0 || ch >= kChannels)
    {
        return false;
    }

    return noteState[ch][0].load(std::memory_order_relaxed) != 0
        || noteState[ch][1].load(std::memory_order_relaxed) != 0;
}

bool IsOutputChannelActive(int ch)
{
    if (!g_midiRouterEnabled.load())
    {
        return false;
    }

    if (ch < 0 || ch >= kChannels)
    {
        return false;
    }

    return outputNoteState[ch][0].load(std::memory_order_relaxed) != 0
        || outputNoteState[ch][1].load(std::memory_order_relaxed) != 0;
}

void ClearOutputNotes()
{
    for (int ch = 0; ch < kChannels; ++ch)
    {
        outputNoteState[ch][0] = 0;
        outputNoteState[ch][1] = 0;
    }
}

FeStatus GetFeStatus()
{
    auto lastFe = lastFeTime.load();
    if (lastFe.time_since_epoch().count() == 0)
    {
        return FeStatus::None;
    }

    auto now = Clock::now();
    if ((now - lastFe) > feTimeout)
    {
        if (deviceState.load() == DeviceState::Disconnected)
        {
            return FeStatus::None;
        }

        return FeStatus::Interrupted;
    }

    return FeStatus::Active;
}

void CloseHauptwerkProcess()
{
	HWND mainWindow = g_hauptwerkMainWindow;
	g_hauptwerkMainWindow = nullptr;

	// Try a graceful close first by sending WM_CLOSE to the main
	// window, then fall back to a hard terminate if the process does
	// not exit within a short timeout.
	if (mainWindow && IsWindow(mainWindow))
	{
		DWORD pid = 0;
		GetWindowThreadProcessId(mainWindow, &pid);
		printf("Requesting Hauptwerk close via WM_CLOSE. HWND=%p PID=%lu\n", mainWindow, static_cast<unsigned long>(pid));
		SendMessageW(mainWindow, WM_CLOSE, 0, 0);

		if (pid != 0)
		{
			HANDLE hProc = OpenProcess(SYNCHRONIZE, FALSE, pid);
			if (hProc)
			{
				DWORD waitResult = WaitForSingleObject(hProc, 5000); // wait up to 5s
				CloseHandle(hProc);
				if (waitResult != WAIT_OBJECT_0)
				{
					printf("Hauptwerk did not exit after WM_CLOSE, forcing termination.\n");
					CloseProcessByName(L"Hauptwerk.exe");
					if (!g_suppressNextUnloadMsg.exchange(false))
						SendUnloadOrganMidiMessage();
				}
				else
				{
					printf("Hauptwerk.exe process closed gracefully via WM_CLOSE. (line %d)\n", __LINE__);
					if (!g_suppressNextUnloadMsg.exchange(false))
						SendUnloadOrganMidiMessage();
				}
			}
			else
			{
				// Could not open process handle, fall back to name-based terminate.
				CloseProcessByName(L"Hauptwerk.exe");
               
			}
		}
		else
		{
			// No PID associated with the window, use name-based terminate.
			CloseProcessByName(L"Hauptwerk.exe");
           
		}
	}
	else
	{
		// No valid window handle, still ensure the process is not left
		// running by terminating it by name.
		printf("No valid Hauptwerk window handle, forcing termination by name.\n");
		CloseProcessByName(L"Hauptwerk.exe");
       
	}
}

DWORD WINAPI WatchdogThread(LPVOID)
{
    // Tracks whether we have already issued an early freeze for the current
    // FE-loss event so we only freeze once per disconnect episode.
    bool feDisconnectFreezeIssued = false;

    while (running)
    {
        auto now = Clock::now();

        bool feAlive =
            (now - lastActiveSensingTime.load()) <= feTimeout;

        auto lastFe = lastFeTime.load();
        bool feMessageAlive = lastFe.time_since_epoch().count() != 0
            && (now - lastFe) <= feTimeout;

        bool notesAlive = anyNoteActive();

        bool disconnected = !(feAlive || notesAlive);

        // Early freeze: on the very first watchdog cycle where FE is lost while the
        // console is still considered connected and an organ is loaded, immediately
        // freeze the in-memory switch states.  This ensures that when Hauptwerk
        // reacts to the FE loss on its own and sends reset CCs on Hauptwerk Virtual (B),
        // UpdateInMemorySwitchState() sees g_switchStateFrozen==true and ignores them,
        // so the correct stop states survive until FlushOrganSwitchStatesToDisk() runs.
        if (disconnected
            && deviceState.load() == DeviceState::Connected
            && g_currentLoadedInstalledOrganIndex.load() > 0
            && !feDisconnectFreezeIssued)
        {
            printf("[FE-Disconnect] FE lost — freezing switch states early.\n");
            FreezeOrganSwitchStateForFlush();
            feDisconnectFreezeIssued = true;
        }
        // If the console reconnects before the disconnect is confirmed, release the freeze.
        if (!disconnected && feDisconnectFreezeIssued)
        {
            feDisconnectFreezeIssued = false;
            UnfreezeOrganSwitchState();
        }

        if (disconnected && g_ignoreKeyReleaseOnDisconnect.load())
        {
            Sleep(50);
            continue;
        }

        if (disconnected && g_hauptwerkKeyHeld.load())
        {
            g_ignoreKeyReleaseOnDisconnect = true;
        }

        if (!disconnected)
        {
            g_ignoreKeyReleaseOnDisconnect = false;
        }

        bool shouldConnect = feMessageAlive
            || (deviceState.load() == DeviceState::Connected && (feAlive || notesAlive));

        DeviceState newState =
            shouldConnect
            ? DeviceState::Connected
            : DeviceState::Disconnected;

        // Apply an initial grace period after the first FE has been seen:
        // during this window, transient gaps in FE should not be treated as
        // real disconnections, to accommodate devices that send a single FE
        // on power-up, pause, then start a regular FE stream.
        auto firstFe = g_firstFeTime.load();
        if (newState == DeviceState::Disconnected &&
            deviceState.load() == DeviceState::Connected &&
            firstFe.time_since_epoch().count() != 0)
        {
            auto sinceFirstFe = now - firstFe;
            using namespace std::chrono;
            if (sinceFirstFe < seconds(10)) // grace period duration
            {
                newState = DeviceState::Connected;
            }
        }
        


        if (newState != deviceState.load())
        {
            if (newState == DeviceState::Disconnected)
            {
                printf("[Bidule] FE disconnect path enter.\n");
                printf("\n>>> *************************** >>>\n");
                printf(">>> AHLBORN 250 SL DISCONNECTED >>>\n");
                printf(">>> *************************** >>>\n");

                StopTrayIconFlashingInternal();
				UpdateTrayIconTooltip(L"AHLBORN 250 SL (OFF)");
                UpdateTrayIconFromFile(kIconDisabled);
                g_trayIconImageStatus = TrayIconImageStatus::Disabled;

                // Reset first-FE timestamp so that, on the next console
                // power-up, we again apply the initial grace period for
                // unstable FE streams (single FE, pause, then stable).
                g_firstFeTime = TimePoint{};
				
                if (!g_hauptwerkKeyHeld.load() )
                {
                    printf("Closing Hauptwerk (no key held).\n");

                    // Flush switch states to disk exactly as the explicit unload path does:
                    // freeze first (so reset CCs from the console don't overwrite the state),
                    // then call SendUnloadOrganMidiMessage which invokes
                    // NotifyStreamDeckOrganUnloaded → FlushOrganSwitchStatesToDisk.
                    if (g_currentLoadedInstalledOrganIndex.load() > 0)
                    {
                        printf("[FE-Disconnect] Flushing switch states to disk.\n");
                        // The watchdog already froze switch states on FE-loss detection,
                        // so Hauptwerk's reset CCs have already been ignored.
                        // Suppress the SendUnloadOrganMidiMessage() call inside
                        // CloseHauptwerkProcess() so it doesn't trigger a second flush
                        // after the state has been corrupted by WM_CLOSE reset CCs.
                        g_suppressNextUnloadMsg.store(true);
                        // Flush and reset Stream Deck UI now, while state is still frozen.
                        NotifyStreamDeckOrganUnloaded(true);
                        // NotifyStreamDeckOrganUnloaded → FlushOrganSwitchStatesToDisk
                        // releases the freeze internally; re-freeze to block the reset
                        // CCs that WM_CLOSE will cause Hauptwerk to emit.
                        FreezeOrganSwitchStateForFlush();
                    }

                    CloseBiduleIfConfigured();

                    printf("g_midi_reset set to false.\n");
                    CloseHauptwerkProcess();
                    // Release freeze now that Hauptwerk is fully terminated.
                    UnfreezeOrganSwitchState();

                    if (g_hauptwerkMainWindow == nullptr)
                    {
                        CloseSettingsWindowIfAutoClose();
                    }
                }
                else
                {
                    printf("Keeping Hauptwerk running (key held).\n");
                    UpdateTrayIconTooltip(L"AHLBORN 250 SL (standbye)");
                    UpdateTrayIconFromFile(kIconError);
                    g_trayIconImageStatus = TrayIconImageStatus::Error;
                    //g_hauptwerkMainWindow = nullptr;
                }
                clearAllNotes(); // panic safety

                // Force Stream Deck/UI state back to no-loaded-organ on real console disconnect.
                isOrganLoaded = false;
                g_pendingOrganLoad = false;
                g_currentLoadedFavoriteIndex = 0;
                g_currentLoadedInstalledOrganIndex = 0;
                g_streamDeckLoadingInstalledOrganIndex.store(0);
                g_streamDeckLoadingProgress.store(0);
                g_streamDeckBiduleSplashActive.store(false);
                g_hauptwerkOrganTitle.clear();
                NotifyOrganInfoTitleChanged();
                feDisconnectFreezeIssued = false; // ready for next disconnect episode
            }
            else
            {
                printf("\n>>> ************************ >>>\n");
                printf(">>> AHLBORN 250 SL CONNECTED >>>\n");
                printf(">>> ************************ >>>\n");
                g_hauptwerkKeyHeld = false;
                if (feMessageAlive && g_hauptwerkMainWindow == nullptr)
                    {
                        g_trayFlashFromFe = true;
                        StartTrayIconFlashing();
                    }
                else
                {
                   
                    if (isOrganLoaded)
                    {
                         
                         UpdateTrayIconFromFile(GetOnlineIconForCurrentDeviceState());
                         g_trayIconImageStatus = TrayIconImageStatus::Online;
                    }
                    else
                    {

                        UpdateTrayIconTooltip(L"Hauptwerk");
                        UpdateTrayIconFromFile(GetStandbyIconForCurrentDeviceState());
                        g_trayIconImageStatus = TrayIconImageStatus::Standby;
                    }
                }
                LaunchHauptwerkAndDismissWelcome();

                // If Hauptwerk's <Control_MainStartUpModeCode> is < 4, hide the
                // main window on console power-on and keep it hidden whenever no
                // organ is loaded; it is shown only while an organ is loaded.
                // For values >= 4 (or missing/unreadable config) keep the current
                // behavior (window stays visible). Also honors the user setting.
                if (!isOrganLoaded)
                {
                    bool hideHauptwerkOnConsolePowerOn = true;
                    LoadHideHauptwerkOnConsolePowerOn(hideHauptwerkOnConsolePowerOn);
                    int startupModeCode = 0;
                    if (hideHauptwerkOnConsolePowerOn &&
                        LoadHauptwerkMainStartupModeCode(startupModeCode) && startupModeCode < 4)
                    {
                        g_hauptwerkHideWhenNoOrgan.store(true);
                        HWND hwMain = g_hauptwerkMainWindow.load();
                        if (hwMain)
                        {
                            printf("[Hauptwerk] Control_MainStartUpModeCode=%d (<4): hiding main window until organ is loaded.\n", startupModeCode);
                            ShowWindow(hwMain, SW_HIDE);
                        }
                    }
                }

            }

            deviceState = newState;

            // Refresh Stream Deck button visuals even when loaded organ index
            // does not change (for example console OFF->ON with organ already loaded).
            NotifyStreamDeckOrganState(g_currentLoadedInstalledOrganIndex.load());
        }

        Sleep(50);
    }

    return 0;
}

bool startsWithFe()
{
    // initialize program start timestamp. do NOT set lastActiveSensingTime
   // to program start: keep it zero so we don't print "CONNECTED" on
   // first run when no FE has been received yet.
    programStart = Clock::now();
    lastActiveSensingTime = TimePoint{};
    lastFeTime = TimePoint{};
    g_firstFeTime = TimePoint{};
    running = true;

    hThread = CreateThread(
        nullptr,
        0,
        WatchdogThread,
        nullptr,
        0,
        nullptr);

    StartMidiOutWorker();
    StartActiveSensingSender();
    StartDeferredCmdWorker();
    StartHauptwerkTitleMonitor();
    StartStreamDeckMonitor();

    if (hThread == NULL)
    {
        printf("Failed to create watchdog thread.\n");
        midiInStop(hMidiIn);
        midiInClose(hMidiIn);
        running = false;
        return false;
    }

    return true;
}

// ---------------------------------------------------------------------------
// Interactive MIDI input detection.
// Phase 1: wait indefinitely for a MIDI message (no countdown).
// Phase 2: confirm or choose a different device from a list.
// Phase 3: show a progress splash while configuring Hauptwerk MIDI/audio.
// Returns false if aborted/cancelled by user, true if setup completed.
// ---------------------------------------------------------------------------
static bool DetectMidiInputInteractive()
{
    UINT numInDevs = midiInGetNumDevs();
    if (numInDevs == 0)
    {
        printf("[DetectMidi] No MIDI input devices available.\n");
        return false;
    }

    // -----------------------------------------------------------------------
    // Build list of available input device names (excluding virtual ports).
    // -----------------------------------------------------------------------
    struct DevEntry { UINT index; std::wstring name; };
    std::vector<DevEntry> availableDevs;
    for (UINT i = 0; i < numInDevs; ++i)
    {
        MIDIINCAPS caps = {};
        if (midiInGetDevCaps(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) continue;
        std::wstring n = caps.szPname;
        if (n.find(L"AhlbornBridge") != std::wstring::npos) continue;
        if (n.find(L"Loopback") != std::wstring::npos) continue;
        if (n.find(L"Hauptwerk Virtual") != std::wstring::npos) continue;
        availableDevs.push_back({ i, n });
    }

    printf("\n[DetectMidi] *** No MIDI input configured. ***\n");
    printf("[DetectMidi] Listening on %zu device(s)...\n\n", availableDevs.size());

    // Open all candidate devices for sniffing
    g_detectHitIndex.store(-1);
    g_detectHandles.clear();
    for (auto& dev : availableDevs)
    {
        HMIDIIN h = nullptr;
        if (midiInOpen(&h, dev.index, (DWORD_PTR)DetectMidiInProc, 0, CALLBACK_FUNCTION) == MMSYSERR_NOERROR)
        {
            midiInStart(h);
            g_detectHandles.push_back(h);
            printf("[DetectMidi]   Listening on [%u] %S\n", dev.index, dev.name.c_str());
        }
    }

    // -----------------------------------------------------------------------
    // PHASE 1: wait indefinitely for first MIDI message
    // -----------------------------------------------------------------------
    struct Phase1Data { bool skipPressed; };
    Phase1Data phase1 = { false };

    HFONT hFontNormal = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HFONT hFontBig = CreateFontW(-20, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");

    auto phase1Proc = [](HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) -> INT_PTR
    {
        switch (msg)
        {
        case WM_INITDIALOG:
        {
            SetWindowLongPtrW(hDlg, GWLP_USERDATA, lp);
            SetWindowTextW(hDlg, L"AhlbornBridge \u2014 First Setup");
            SetWindowPos(hDlg, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
            SetForegroundWindow(hDlg);

            auto* fonts = reinterpret_cast<HFONT*>(lp);
            HFONT hF = fonts[0], hFB = fonts[1];

            HWND h;
            h = CreateWindowW(L"STATIC", L"MIDI Device Detection",
                WS_CHILD | WS_VISIBLE | SS_CENTER,
                20, 18, 360, 28, hDlg, nullptr, nullptr, nullptr);
            SendMessageW(h, WM_SETFONT, (WPARAM)hFB, TRUE);

            h = CreateWindowW(L"STATIC",
                L"Press any key or pedal on your console\nto automatically detect the MIDI device.",
                WS_CHILD | WS_VISIBLE | SS_CENTER,
                20, 58, 360, 44, hDlg, nullptr, nullptr, nullptr);
            SendMessageW(h, WM_SETFONT, (WPARAM)hF, TRUE);

            h = CreateWindowW(L"STATIC", L"\U0001F3B9  Waiting for MIDI input...",
                WS_CHILD | WS_VISIBLE | SS_CENTER,
                20, 112, 360, 24, hDlg, (HMENU)201, nullptr, nullptr);
            SendMessageW(h, WM_SETFONT, (WPARAM)hF, TRUE);

            h = CreateWindowW(L"BUTTON", L"ABORT",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                160, 150, 80, 28, hDlg, (HMENU)IDCANCEL, nullptr, nullptr);
            SendMessageW(h, WM_SETFONT, (WPARAM)hF, TRUE);

            SetTimer(hDlg, 1, 100, nullptr);
            return TRUE;
        }
        case WM_TIMER:
            if (wp == 1 && g_detectHitIndex.load() >= 0)
            {
                KillTimer(hDlg, 1);
                EndDialog(hDlg, IDOK);
                return TRUE;
            }
            return TRUE;
        case WM_COMMAND:
            if (LOWORD(wp) == IDCANCEL)
            {
                int answer = MessageBoxW(hDlg,
                    L"Do you want to abort the initial MIDI configuration and exit AhlbornBridge?",
                    L"AhlbornBridge \u2014 Abort Setup",
                    MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
                if (answer == IDYES)
                {
                    KillTimer(hDlg, 1);
                    EndDialog(hDlg, IDCANCEL);
                    return TRUE;
                }
                return TRUE;
            }
            break;
        }
        return FALSE;
    };

    HFONT fonts[2] = { hFontNormal, hFontBig };

#pragma pack(push, 4)
    struct { DLGTEMPLATE dt; WORD menu; WORD cls; WORD title; } dlgTpl = {};
#pragma pack(pop)
    dlgTpl.dt.style = DS_MODALFRAME | DS_CENTER | WS_POPUP | WS_CAPTION | WS_SYSMENU;
    dlgTpl.dt.cx = 230;
    dlgTpl.dt.cy = 120;

    INT_PTR phase1Result = DialogBoxIndirectParamW(GetModuleHandle(nullptr),
        reinterpret_cast<LPCDLGTEMPLATEW>(&dlgTpl),
        nullptr, phase1Proc, reinterpret_cast<LPARAM>(fonts));

    // Stop detection handles
    for (HMIDIIN h : g_detectHandles) { midiInStop(h); midiInReset(h); midiInClose(h); }
    g_detectHandles.clear();

    if (phase1Result != IDOK)
    {
        printf("[DetectMidi] User aborted detection.\n");
        g_detectHitIndex.store(-1);
        DeleteObject(hFontNormal);
        DeleteObject(hFontBig);
        return false;
    }

    // Resolve detected device name
    int hit = g_detectHitIndex.load();
    g_detectHitIndex.store(-1);
    std::wstring detectedName;
    {
        int openCount = 0;
        for (auto& dev : availableDevs)
        {
            if (openCount == hit) { detectedName = dev.name; break; }
            ++openCount;
        }
    }
    printf("[DetectMidi] Detected: %S (hit=%d)\n", detectedName.c_str(), hit);

    // -----------------------------------------------------------------------
    // PHASE 2: confirm device or choose from list
    // -----------------------------------------------------------------------
    struct Phase2Data
    {
        std::wstring detectedName;
        std::vector<DevEntry>* devs;
        std::wstring chosenName;
        HFONT hF, hFB;
    };
    Phase2Data phase2 = { detectedName, &availableDevs, detectedName, hFontNormal, hFontBig };

    auto phase2Proc = [](HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) -> INT_PTR
    {
        switch (msg)
        {
        case WM_INITDIALOG:
        {
            SetWindowLongPtrW(hDlg, GWLP_USERDATA, lp);
            auto* d = reinterpret_cast<Phase2Data*>(lp);
            SetWindowTextW(hDlg, L"AhlbornBridge \u2014 Device Detected");
            SetWindowPos(hDlg, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
            SetForegroundWindow(hDlg);

            HWND h;
            h = CreateWindowW(L"STATIC", L"MIDI device detected:",
                WS_CHILD | WS_VISIBLE | SS_CENTER,
                20, 16, 360, 24, hDlg, nullptr, nullptr, nullptr);
            SendMessageW(h, WM_SETFONT, (WPARAM)d->hFB, TRUE);

            h = CreateWindowW(L"STATIC", d->detectedName.c_str(),
                WS_CHILD | WS_VISIBLE | SS_CENTER,
                20, 44, 360, 32, hDlg, (HMENU)301, nullptr, nullptr);
            SendMessageW(h, WM_SETFONT, (WPARAM)d->hFB, TRUE);

            h = CreateWindowW(L"STATIC", L"Or select a different device:",
                WS_CHILD | WS_VISIBLE | SS_LEFT,
                20, 90, 360, 18, hDlg, nullptr, nullptr, nullptr);
            SendMessageW(h, WM_SETFONT, (WPARAM)d->hF, TRUE);

            HWND hList = CreateWindowW(WC_LISTBOXW, nullptr,
                WS_CHILD | WS_VISIBLE | WS_BORDER | WS_VSCROLL | LBS_NOTIFY,
                20, 110, 360, 88, hDlg, (HMENU)302, nullptr, nullptr);
            SendMessageW(hList, WM_SETFONT, (WPARAM)d->hF, TRUE);

            int selIdx = 0;
            for (int i = 0; i < (int)d->devs->size(); ++i)
            {
                SendMessageW(hList, LB_ADDSTRING, 0, (LPARAM)(*d->devs)[i].name.c_str());
                if ((*d->devs)[i].name == d->detectedName) selIdx = i;
            }
            SendMessageW(hList, LB_SETCURSEL, selIdx, 0);

            h = CreateWindowW(L"BUTTON", L"Use this device",
                WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                70, 214, 130, 28, hDlg, (HMENU)IDOK, nullptr, nullptr);
            SendMessageW(h, WM_SETFONT, (WPARAM)d->hF, TRUE);

            h = CreateWindowW(L"BUTTON", L"ABORT",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                220, 214, 80, 28, hDlg, (HMENU)IDCANCEL, nullptr, nullptr);
            SendMessageW(h, WM_SETFONT, (WPARAM)d->hF, TRUE);

            return TRUE;
        }
        case WM_COMMAND:
        {
            auto* d = reinterpret_cast<Phase2Data*>(GetWindowLongPtrW(hDlg, GWLP_USERDATA));
            if (LOWORD(wp) == IDOK)
            {
                // Read selected item from listbox
                HWND hList = GetDlgItem(hDlg, 302);
                int sel = (int)SendMessageW(hList, LB_GETCURSEL, 0, 0);
                if (sel >= 0 && sel < (int)d->devs->size())
                    d->chosenName = (*d->devs)[sel].name;
                EndDialog(hDlg, IDOK);
                return TRUE;
            }
            if (LOWORD(wp) == IDCANCEL)
            {
                int answer = MessageBoxW(hDlg,
                    L"Do you want to abort the initial MIDI configuration and exit AhlbornBridge?",
                    L"AhlbornBridge \u2014 Abort Setup",
                    MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
                if (answer == IDYES)
                {
                    EndDialog(hDlg, IDCANCEL);
                    return TRUE;
                }
                return TRUE;
            }
            break;
        }
        }
        return FALSE;
    };

    dlgTpl.dt.cx = 250;
    dlgTpl.dt.cy = 160;
    INT_PTR phase2Result = DialogBoxIndirectParamW(GetModuleHandle(nullptr),
        reinterpret_cast<LPCDLGTEMPLATEW>(&dlgTpl),
        nullptr, phase2Proc, reinterpret_cast<LPARAM>(&phase2));

    DeleteObject(hFontNormal);
    DeleteObject(hFontBig);

    if (phase2Result != IDOK || phase2.chosenName.empty())
    {
        printf("[DetectMidi] User aborted device selection.\n");
        return false;
    }

    detectedName = phase2.chosenName;
    printf("[DetectMidi] Chosen device: %S\n", detectedName.c_str());

    // -----------------------------------------------------------------------
    // PHASE 3: configuration splash with progress bar
    // -----------------------------------------------------------------------
    struct Phase3Data
    {
        std::wstring deviceName;
        int progress;       // 0-100
        std::wstring status;
        bool done;
        HWND hDlg;
        HFONT hF, hFB;
    };
    Phase3Data phase3 = { detectedName, 0, L"Starting configuration...", false, nullptr };
    phase3.hF  = CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    phase3.hFB = CreateFontW(-14, 0, 0, 0, FW_BOLD,   FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");

    auto phase3Proc = [](HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) -> INT_PTR
    {
        switch (msg)
        {
        case WM_INITDIALOG:
        {
            SetWindowLongPtrW(hDlg, GWLP_USERDATA, lp);
            auto* d = reinterpret_cast<Phase3Data*>(lp);
            d->hDlg = hDlg;
            SetWindowTextW(hDlg, L"AhlbornBridge \u2014 Configuring");
            SetWindowPos(hDlg, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
            SetForegroundWindow(hDlg);

            HWND h;
            h = CreateWindowW(L"STATIC", L"Configuring MIDI and audio for Hauptwerk",
                WS_CHILD | WS_VISIBLE | SS_CENTER,
                20, 16, 360, 22, hDlg, nullptr, nullptr, nullptr);
            SendMessageW(h, WM_SETFONT, (WPARAM)d->hFB, TRUE);

            std::wstring devLabel = L"Device:  " + d->deviceName;
            h = CreateWindowW(L"STATIC", devLabel.c_str(),
                WS_CHILD | WS_VISIBLE | SS_CENTER,
                20, 42, 360, 18, hDlg, nullptr, nullptr, nullptr);
            SendMessageW(h, WM_SETFONT, (WPARAM)d->hF, TRUE);

            // Progress bar
            INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_PROGRESS_CLASS };
            InitCommonControlsEx(&icc);
            CreateWindowW(PROGRESS_CLASSW, nullptr,
                WS_CHILD | WS_VISIBLE | PBS_SMOOTH,
                20, 72, 360, 18, hDlg, (HMENU)401, nullptr, nullptr);
            SendDlgItemMessageW(hDlg, 401, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
            SendDlgItemMessageW(hDlg, 401, PBM_SETPOS, 0, 0);

            h = CreateWindowW(L"STATIC", d->status.c_str(),
                WS_CHILD | WS_VISIBLE | SS_CENTER,
                20, 98, 360, 18, hDlg, (HMENU)402, nullptr, nullptr);
            SendMessageW(h, WM_SETFONT, (WPARAM)d->hF, TRUE);

            SetTimer(hDlg, 2, 80, nullptr);
            return TRUE;
        }
        case WM_TIMER:
        {
            if (wp != 2) break;
            auto* d = reinterpret_cast<Phase3Data*>(GetWindowLongPtrW(hDlg, GWLP_USERDATA));
            SendDlgItemMessageW(hDlg, 401, PBM_SETPOS, d->progress, 0);
            SetDlgItemTextW(hDlg, 402, d->status.c_str());
            if (d->done)
            {
                KillTimer(hDlg, 2);
                Sleep(600);
                EndDialog(hDlg, IDOK);
            }
            return TRUE;
        }
        }
        return FALSE;
    };

    // Launch configuration on a background thread, updating phase3 as steps complete
    struct CfgThreadParam { Phase3Data* d; std::wstring deviceName; std::vector<DevEntry>* devs; };
    CfgThreadParam cfgParam = { &phase3, detectedName, &availableDevs };

    HANDLE hCfgThread = CreateThread(nullptr, 0, [](LPVOID pv) -> DWORD
    {
        auto* p = reinterpret_cast<CfgThreadParam*>(pv);
        Phase3Data* d = p->d;
        const std::wstring& name = p->deviceName;

        auto step = [&](int pct, const wchar_t* msg)
        {
            d->progress = pct;
            d->status = msg;
            Sleep(300);
        };

        step(10, L"Saving MIDI assignments...");
        std::vector<std::wstring> inputNames  = { name };
        std::vector<std::wstring> outputNames = { L"AhlbornBridge Virtual Port" };
        // Save the physical device as FixedHauptwerkOutput so the bridge can
        // mirror Hauptwerk Virtual (B) -> physical console for LED sync.
        // Do NOT pass it as an hwOutput: WriteHauptwerkMidiConfig always sets
        // "Hauptwerk Virtual (A)" as Hauptwerk's sole output.
        SaveAssignedMidiInputNames(inputNames);
        SaveAssignedMidiOutputNames(outputNames);
        SaveFixedHauptwerkOutputName(name);

        step(35, L"Writing Hauptwerk MIDI configuration...");
        WriteHauptwerkMidiConfig(inputNames, {});

        step(60, L"Writing Hauptwerk audio configuration...");
        WriteHauptwerkAudioConfig();

        step(80, L"Opening MIDI devices...");
        SetAssignedMidiInputNames(inputNames);
        SetAssignedMidiOutputNames(outputNames);

        step(100, L"Configuration complete.");
        d->done = true;
        return 0;
    }, &cfgParam, 0, nullptr);

    dlgTpl.dt.cx = 250;
    dlgTpl.dt.cy = 90;
    DialogBoxIndirectParamW(GetModuleHandle(nullptr),
        reinterpret_cast<LPCDLGTEMPLATEW>(&dlgTpl),
        nullptr, phase3Proc, reinterpret_cast<LPARAM>(&phase3));

    WaitForSingleObject(hCfgThread, 5000);
    CloseHandle(hCfgThread);

    DeleteObject(phase3.hF);
    DeleteObject(phase3.hFB);

    // -----------------------------------------------------------------------
    // PHASE 4: Ready screen — inform the user the app is in the tray bar
    // -----------------------------------------------------------------------
    {
        HFONT hFN = CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HFONT hFB = CreateFontW(-16, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");

        struct Phase4Fonts { HFONT hF; HFONT hFB; };
        Phase4Fonts p4fonts = { hFN, hFB };

        auto phase4Proc = [](HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) -> INT_PTR
        {
            switch (msg)
            {
            case WM_INITDIALOG:
            {
                SetWindowLongPtrW(hDlg, GWLP_USERDATA, lp);
                auto* f = reinterpret_cast<Phase4Fonts*>(lp);
                SetWindowTextW(hDlg, L"AhlbornBridge \u2014 Ready");
                SetWindowPos(hDlg, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
                SetForegroundWindow(hDlg);

                HWND h;
                h = CreateWindowW(L"STATIC", L"\u2705  Setup complete!",
                    WS_CHILD | WS_VISIBLE | SS_CENTER,
                    20, 18, 360, 26, hDlg, nullptr, nullptr, nullptr);
                SendMessageW(h, WM_SETFONT, (WPARAM)f->hFB, TRUE);

                h = CreateWindowW(L"STATIC",
                    L"AhlbornBridge is now running in the background.\n\n"
                    L"You can find it in the Windows system tray bar\n"
                    L"(bottom-right corner of the taskbar).\n\n"
                    L"Right-click the tray icon to access all options.",
                    WS_CHILD | WS_VISIBLE | SS_CENTER,
                    20, 54, 360, 90, hDlg, nullptr, nullptr, nullptr);
                SendMessageW(h, WM_SETFONT, (WPARAM)f->hF, TRUE);

                h = CreateWindowW(L"BUTTON", L"Got it!",
                    WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                    140, 156, 120, 30, hDlg, (HMENU)IDOK, nullptr, nullptr);
                SendMessageW(h, WM_SETFONT, (WPARAM)f->hFB, TRUE);

                return TRUE;
            }
            case WM_COMMAND:
                if (LOWORD(wp) == IDOK)
                {
                    EndDialog(hDlg, IDOK);
                    return TRUE;
                }
                break;
            case WM_KEYDOWN:
                if (wp == VK_RETURN || wp == VK_ESCAPE)
                {
                    EndDialog(hDlg, IDOK);
                    return TRUE;
                }
                break;
            }
            return FALSE;
        };

        dlgTpl.dt.cx = 250;
        dlgTpl.dt.cy = 140;
        DialogBoxIndirectParamW(GetModuleHandle(nullptr),
            reinterpret_cast<LPCDLGTEMPLATEW>(&dlgTpl),
            nullptr, phase4Proc, reinterpret_cast<LPARAM>(&p4fonts));

        DeleteObject(hFN);
        DeleteObject(hFB);
    }

    return true;
}

// ---------------------------------------------------------------------------
// OpenHauptwerkVirtualBInput
// ---------------------------------------------------------------------------
// Opens "Hauptwerk Virtual (B)" as an additional WinMM MIDI input so
// MidiInProc can receive messages that Hauptwerk sends to its virtual output
// and mirror them to the physical console.  Called once after
// EnableMidi2Endpoint() has created both virtual port pairs.
// ---------------------------------------------------------------------------
void OpenHauptwerkVirtualBInput()
{
    std::wstring targetName = GetHauptwerkVirtualBDeviceName();
    if (targetName.empty())
        return; // MIDI 2.0 service not available or pair not created

    if (g_hHwVirtualBIn != nullptr)
        return; // already open

    UINT numIn = midiInGetNumDevs();
    printf("[HwVirtualB] Scanning %u WinMM input devices for '%S'...\n",
        numIn, targetName.c_str());
    for (UINT i = 0; i < numIn; ++i)
    {
        MIDIINCAPSW caps{};
        if (midiInGetDevCapsW(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
        {
            printf("[HwVirtualB]   [%u] '%S'\n", i, caps.szPname);
            if (targetName == caps.szPname)
            {
                HMIDIIN h = nullptr;
                if (midiInOpen(&h, i, (DWORD_PTR)MidiInProc, 0, CALLBACK_FUNCTION) == MMSYSERR_NOERROR)
                {
                    midiInStart(h);
                    g_hHwVirtualBIn      = h;
                    g_hwVirtualBDevIndex = i;
                    printf("[HwVirtualB] Opened '%S' (index %u) for Hauptwerk output monitoring.\n",
                        targetName.c_str(), i);
                }
                else
                {
                    printf("[HwVirtualB] Failed to open '%S' for Hauptwerk output monitoring.\n",
                        targetName.c_str());
                }
                break;
            }
        }
    }

    if (g_hHwVirtualBIn == nullptr)
        printf("[HwVirtualB] Device '%S' not yet visible in WinMM (%u devices scanned).\n",
            targetName.c_str(), numIn);
}

// ---------------------------------------------------------------------------
// Hauptwerk hardware-display SysEx handling (Display Port)
// ---------------------------------------------------------------------------
// Hauptwerk can drive an external hardware status display by emitting SysEx
// messages on a MIDI output. We monitor these on "Display Port (B)" to obtain
// an authoritative, perfectly synchronized view of the organ loading lifecycle.
//
// Messages of interest (manufacturer id 0x7D, 0x1B prefix):
//   F0 7D 1B 55 v F7  isOrganLoading             (v = 0/1)
//   F0 7D 1B 28 v F7  OrganLoadingProgressPct    (v = 0..99)
//   F0 7D 1B 26 v F7  IsOrganAndAudioAndMIDIReady (v = 0/1)
// ---------------------------------------------------------------------------
static void HandleDisplayPortSysex(const unsigned char* data, int len)
{
    // Master dB: F0 7D 1A 1D b0 b1 b2 b3 F7 -> 28-bit signed, tenths of dB.
    if (len == 9 && data[0] == 0xF0 && data[1] == 0x7D && data[2] == 0x1A && data[3] == 0x1D && data[8] == 0xF7)
    {
        int v = ((data[4] & 0x7F) << 21) | ((data[5] & 0x7F) << 14) | ((data[6] & 0x7F) << 7) | (data[7] & 0x7F);
        if (data[4] & 0x40) v -= (1 << 28);
        if (v < -240) v = -240;
        if (v > 240) v = 240;
        int prev = g_hwMasterDbTenths.exchange(v);
        if (v != prev)
        {
            printf("\n[MIDI MON] [Display] MasterDb = %+.1f dB\n\n", v / 10.0);
            NotifyStreamDeckOrganState(g_currentLoadedInstalledOrganIndex.load());
        }
        return;
    }

    // Expected form: F0 7D 1B <var> <value> F7 (6 bytes)
    if (len < 6 || data[0] != 0xF0 || data[1] != 0x7D || data[2] != 0x1B || data[len - 1] != 0xF7)
        return;

    const unsigned char var = data[3];
    const unsigned char value = data[4];
    bool stateChanged = false;

    switch (var)
    {
    case 0x55: // isOrganLoading
    {
        const bool loading = (value != 0);
        printf("\n[MIDI MON] [Display] isOrganLoading = %d\n\n", (int)loading);
        if (loading)
        {
            // Start of loading: show the loading UI and reset progress.
            g_isLoadingOrgan.store(true);
            g_streamDeckLoadingProgress.store(0);
            g_hwDisplayOrganReady.store(false);
            int idx = g_streamDeckLoadingInstalledOrganIndex.load();
            if (idx <= 0)
                idx = g_currentLoadedInstalledOrganIndex.load();
            if (idx > 0)
                g_streamDeckLoadingInstalledOrganIndex.store(idx);
        }
        else
        {
            // End of loading phase.
            g_isLoadingOrgan.store(false);
        }
        stateChanged = true;
        break;
    }
    case 0x28: // OrganLoadingProgressIndicatorPct (0..99)
    {
        int pct = (int)value;
        if (pct < 0) pct = 0;
        if (pct > 99) pct = 99;
        g_streamDeckLoadingProgress.store(pct);
        stateChanged = true;
        break;
    }
    case 0x26: // IsOrganAndAudioAndMIDIReady
    {
        const bool ready = (value != 0);
        printf("\n[MIDI MON] [Display] IsOrganAndAudioAndMIDIReady = %d\n\n", (int)ready);
        g_hwDisplayOrganReady.store(ready);
        if (ready)
        {
            // Organ fully available for play: finish any loading and mark loaded.
            g_isLoadingOrgan.store(false);
            g_streamDeckLoadingProgress.store(100);
        }
        stateChanged = true;
        break;
    }
    case 0x30: // AudioLevelClipping (0 = green, 1 = orange, 2 = red/clipping)
    {
        int level = (int)value;
        if (level < 0) level = 0;
        if (level > 2) level = 2;
        int prev = g_hwAudioLevelClipping.exchange(level);
        if (level != prev)
        {
            printf("\n[MIDI MON] [Display] AudioLevelClipping = %d%s\n\n",
                level, level == 2 ? " (RED - audio clipping!)" : "");
            stateChanged = true;
        }
        break;
    }
    case 0x29: // Master volume (0..100) -> Stream Deck +XL display 0
    {
        int vol = (int)value;
        if (vol > 100) vol = 100;
        int prev = g_hwMasterVolume.exchange(vol);
        if (vol != prev)
        {
            printf("\n[MIDI MON] [Display] MasterVolume = %d\n\n", vol);
            stateChanged = true;
        }
        break;
    }
    default:
        break;
    }

    if (stateChanged)
        NotifyStreamDeckOrganState(g_currentLoadedInstalledOrganIndex.load());
}

// ---------------------------------------------------------------------------
// OpenDisplayPortBInput
// ---------------------------------------------------------------------------
// Opens "Display Port (B)" as an additional WinMM MIDI input and registers a
// SysEx receive buffer so MidiInProc can process MIM_LONGDATA messages.
// ---------------------------------------------------------------------------
void OpenDisplayPortBInput()
{
    std::wstring targetName = GetDisplayPortBDeviceName();
    if (targetName.empty())
        return; // MIDI 2.0 service not available or pair not created

    if (g_hDisplayPortBIn != nullptr)
        return; // already open

    UINT numIn = midiInGetNumDevs();
    printf("[DisplayPortB] Scanning %u WinMM input devices for '%S'...\n",
        numIn, targetName.c_str());
    for (UINT i = 0; i < numIn; ++i)
    {
        MIDIINCAPSW caps{};
        if (midiInGetDevCapsW(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
        {
            if (targetName == caps.szPname)
            {
                HMIDIIN h = nullptr;
                if (midiInOpen(&h, i, (DWORD_PTR)MidiInProc, 0, CALLBACK_FUNCTION) == MMSYSERR_NOERROR)
                {
                    // Prepare and add a SysEx receive buffer (required for MIM_LONGDATA).
                    ZeroMemory(&g_displayPortBHdr, sizeof(g_displayPortBHdr));
                    g_displayPortBHdr.lpData = g_displayPortBSysexBuf;
                    g_displayPortBHdr.dwBufferLength = sizeof(g_displayPortBSysexBuf);
                    midiInPrepareHeader(h, &g_displayPortBHdr, sizeof(g_displayPortBHdr));
                    midiInAddBuffer(h, &g_displayPortBHdr, sizeof(g_displayPortBHdr));

                    midiInStart(h);
                    g_hDisplayPortBIn      = h;
                    g_displayPortBDevIndex = i;
                    printf("[DisplayPortB] Opened '%S' (index %u) for Hauptwerk display SysEx monitoring.\n",
                        targetName.c_str(), i);
                }
                else
                {
                    printf("[DisplayPortB] Failed to open '%S' for display SysEx monitoring.\n",
                        targetName.c_str());
                }
                break;
            }
        }
    }

    if (g_hDisplayPortBIn == nullptr)
        printf("[DisplayPortB] Device '%S' not yet visible in WinMM (%u devices scanned).\n",
            targetName.c_str(), numIn);
}

bool initMidiState()
{
    InitializeCriticalSection(&g_midiOutLock);
    InitializeCriticalSection(&g_activeSensingNameLock);
    g_activeSensingNameLockInit = true;

    // Create the virtual loopback endpoints BEFORE enumerating devices so that
    // "AhlbornBridge Virtual Port" and "(B)" are already visible in the snapshot.
    // Skip creation if the ports are already present in WinMM (e.g. left over
    // from a previous session), to avoid a duplicate-endpoint error from the
    // Windows MIDI Services loopback manager.
    {
        bool alreadyVisible = false;
        UINT n = midiInGetNumDevs();
        for (UINT i = 0; i < n; ++i)
        {
            MIDIINCAPS caps = {};
            if (midiInGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR &&
                wcscmp(caps.szPname, L"AhlbornBridge Virtual Port") == 0)
            { alreadyVisible = true; break; }
        }
        if (!alreadyVisible)
        {
            bool created = EnableMidi2Endpoint();
            if (created)
                Sleep(400); // give WinMM time to register the new virtual ports
        }
        else
        {
            printf("[Midi2] Virtual ports already visible in WinMM — skipping creation.\n");
        }

        // The Display Port pair is newer than Pair A/B and may be missing even
        // when A/B already exist from a previous session. Ensure it exists.
        if (EnsureDisplayPortEndpoint())
            Sleep(400); // give WinMM time to register the Display Port pair
    }

    UINT numInDevs = midiInGetNumDevs();
    UINT numOutDevs = midiOutGetNumDevs();

    // List available MIDI input devices.
    printf("\n[initMidiState] : Available MIDI input devices:\n\n");
    for (UINT i = 0; i < numInDevs; ++i)
    {
        MIDIINCAPS caps;
        if (midiInGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
            printf("  [%u] %S\n", i, caps.szPname);
        else
            printf("  [%u] (unknown)\n", i);
    }
    printf("\n");

    // List available MIDI output devices.
    printf("[initMidiState] : Available MIDI output devices:\n\n");
    for (UINT i = 0; i < numOutDevs; ++i)
    {
        MIDIOUTCAPS caps;
        if (midiOutGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
            printf("  [%u] %S\n", i, caps.szPname);
        else
            printf("  [%u] (unknown)\n", i);
    }
    printf("\n");

    // ---- If no assignments exist yet, run interactive detection ----
    {
        auto assignedInputs = LoadAssignedMidiInputNames();
        printf("[initMidiState] Assigned inputs loaded: %zu\n", assignedInputs.size());
        if (assignedInputs.empty())
        {
            printf("[initMidiState] First launch detected - starting interactive MIDI detection.\n");
            fflush(stdout);

            // Create MIDI2 virtual ports BEFORE opening devices so that
            // the virtual ports are visible when SetAssignedMidiOutputNames runs.
            EnableMidi2Endpoint();

            // DetectMidiInputInteractive persists the assignment and opens
            // the devices itself, so we can return early after it runs.
            if (!DetectMidiInputInteractive())
            {
                printf("[initMidiState] Initial MIDI detection aborted by user.\n");
                DeleteSettingsFile();
                StopMidi2Service();
                return false;
            }
            bool routerEnabled = false;
            if (LoadMidiRouterEnabled(routerEnabled))
                g_midiRouterEnabled = routerEnabled;
            RefreshSettingsFile();
            return true;
        }
    }

    // ---- Open all assigned MIDI input devices ----
    auto assignedInputs = LoadAssignedMidiInputNames();
    {
        bool anyOpened = false;
        for (size_t slot = 0; slot < assignedInputs.size(); ++slot)
        {
            const std::wstring& name = assignedInputs[slot];
            UINT idx = UINT(-1);
            for (UINT i = 0; i < numInDevs; ++i)
            {
                MIDIINCAPS caps = {};
                if (midiInGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR && name == caps.szPname)
                { idx = i; break; }
            }
            if (idx == UINT(-1))
            { printf("[initMidiState] : Assigned input '%S' not found, skipping.\n", name.c_str()); continue; }

            if (slot == 0)       anyOpened |= OpenMidiDevice(idx);
            else if (slot == 1)  anyOpened |= OpenMidiDevice2(idx);
            else
            {
                HMIDIIN hExtra = nullptr;
                if (midiInOpen(&hExtra, idx, (DWORD_PTR)MidiInProc, 0, CALLBACK_FUNCTION) == MMSYSERR_NOERROR)
                {
                    midiInStart(hExtra);
                    g_midiIns.push_back(hExtra);
                    printf("[initMidiState] : Opened extra input slot %zu: [%S]\n", slot, name.c_str());
                    anyOpened = true;
                }
            }
        }
        if (!anyOpened) g_inputDeviceOpen = false;
    }

    // ---- Open bridge MIDI output: only AhlbornBridge Virtual Port ----
    // The bridge must never open physical output devices (Focusrite, etc.) because
    // those are owned exclusively by Hauptwerk. Opening a physical device both as
    // input and output through the bridge causes a MIDI feedback loop.
    g_hwOutputSlotCount.store(0, std::memory_order_relaxed);
    std::vector<std::wstring> runtimeOutputs;
    runtimeOutputs.push_back(L"AhlbornBridge Virtual Port");

    if (runtimeOutputs.empty())
    {
        g_outputDeviceOpen = false;
        g_output2DeviceOpen = false;
    }
    else
    {
        for (size_t slot = 0; slot < runtimeOutputs.size(); ++slot)
        {
            const std::wstring& name = runtimeOutputs[slot];
            UINT idx = UINT(-1);
            for (UINT i = 0; i < numOutDevs; ++i)
            {
                MIDIOUTCAPS caps = {};
                if (midiOutGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR && name == caps.szPname)
                { idx = i; break; }
            }
            if (idx == UINT(-1))
            { printf("[initMidiState] : Assigned output '%S' not found, skipping.\n", name.c_str()); continue; }

            if (slot == 0)       OpenMidiOutputDevice(idx);
            else if (slot == 1)  OpenMidiOutput2Device(idx);
            else
            {
                HMIDIOUT hExtra = nullptr;
                if (midiOutOpen(&hExtra, idx, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR)
                {
                    EnterCriticalSection(&g_midiOutLock);
                    g_midiOuts.push_back(hExtra);
                    LeaveCriticalSection(&g_midiOutLock);
                    printf("[initMidiState] : Opened extra output slot %zu: [%S]\n", slot, name.c_str());
                }
            }
        }
    }

    bool routerEnabled = false;
    if (LoadMidiRouterEnabled(routerEnabled))
        g_midiRouterEnabled = routerEnabled;

    printf("[initMidiState] : HAUPTWERK bridge enabled: [%s]\n\n", g_midiRouterEnabled.load() ? "true" : "false");

    // EnableMidi2Endpoint was already called in the startup block above
    // (with the alreadyVisible guard). Calling it again here would fail
    // with "already exists" if ports were left from a previous session.
    // Just ensure the Hauptwerk Virtual (B) monitor input is open.
    {
        for (int attempt = 0; attempt < 8 && g_hHwVirtualBIn == nullptr; ++attempt)
        {
            if (attempt > 0) Sleep(250);
            OpenHauptwerkVirtualBInput();
        }
        if (g_hHwVirtualBIn == nullptr)
            printf("[HwVirtualB] Could not open 'Hauptwerk Virtual (B)' after retries — mirror inactive.\n");
    }

    // Open the Display Port (B) input to receive Hauptwerk's hardware-display
    // SysEx (organ loading status / progress / ready). Best-effort with retries.
    {
        for (int attempt = 0; attempt < 8 && g_hDisplayPortBIn == nullptr; ++attempt)
        {
            if (attempt > 0) Sleep(250);
            OpenDisplayPortBInput();
        }
        if (g_hDisplayPortBIn == nullptr)
            printf("[DisplayPortB] Could not open 'Display Port (B)' after retries — SysEx status inactive.\n");
    }

    RefreshSettingsFile();
    return true;
}

bool SwitchMidiInputDevice(UINT deviceId)
{
    UINT numDevs = midiInGetNumDevs();
    if (numDevs == 0)
    {
        printf("[SwitchMidiInputDevice] : No MIDI input devices found.\n");
        g_inputDeviceOpen = false;
        return false;
    }

    if (deviceId >= numDevs)
    {
        printf("[SwitchMidiInputDevice] : Selected MIDI device %u is out of range.\n", deviceId);
        g_inputDeviceOpen = false;
        return false;
    }

    if (hMidiIn != nullptr)
    {
        UINT currentId = 0;
        if (midiInGetID(hMidiIn, &currentId) == MMSYSERR_NOERROR)
        {
            printf("[SwitchMidiInputDevice] : Closing MIDI device [%u].\n", currentId);
        }
        else
        {
            printf("[SwitchMidiInputDevice] : Closing current MIDI device.\n");
        }

        midiInStop(hMidiIn);
        midiInReset(hMidiIn);
        midiInClose(hMidiIn);
        hMidiIn = nullptr;
    }

    return OpenMidiDevice(deviceId);
}

bool SwitchMidiInput2Device(UINT deviceId)
{
    UINT numDevs = midiInGetNumDevs();
    if (numDevs == 0)
    {
        printf("[SwitchMidiInput2Device] : No MIDI input devices found.\n");
        g_input2DeviceOpen = false;
        return false;
    }

    if (deviceId >= numDevs)
    {
        printf("[SwitchMidiInput2Device] : Selected MIDI device 2 %u is out of range.\n", deviceId);
        g_input2DeviceOpen = false;
        return false;
    }

    if (hMidiIn2 != nullptr)
    {
        UINT currentId = 0;
        if (midiInGetID(hMidiIn2, &currentId) == MMSYSERR_NOERROR)
        {
            printf("[SwitchMidiInput2Device] : Closing MIDI device 2 [%u].\n", currentId);
        }
        else
        {
            printf("[SwitchMidiInput2Device] : Closing current MIDI device 2.\n");
        }

        midiInStop(hMidiIn2);
        midiInReset(hMidiIn2);
        midiInClose(hMidiIn2);
        hMidiIn2 = nullptr;
    }

    return OpenMidiDevice2(deviceId);
}

bool RefreshMidiInputDevice()
{
    UINT numDevs = midiInGetNumDevs();
    if (numDevs == 0)
    {
        printf("[RefreshMidiInputDevice] : No MIDI input devices found.\n");
        g_inputDeviceOpen = false;
        return false;
    }

    UINT deviceId = 0;
    if (hMidiIn != nullptr && midiInGetID(hMidiIn, &deviceId) == MMSYSERR_NOERROR)
    {
        return SwitchMidiInputDevice(deviceId);
    }

    if (LoadSelectedDeviceId(deviceId) && deviceId < numDevs)
    {
        return SwitchMidiInputDevice(deviceId);
    }

    return SwitchMidiInputDevice(0);
}

bool SwitchMidiOutputDevice(UINT deviceId)
{
    UINT numDevs = midiOutGetNumDevs();
    if (numDevs == 0)
    {
        printf("[SwitchMidiOutputDevice] : No MIDI output devices found.\n");
        g_outputDeviceOpen = false;
        return false;
    }

    if (deviceId >= numDevs)
    {
        printf("[SwitchMidiOutputDevice] : Selected MIDI output device %u is out of range.\n", deviceId);
        g_outputDeviceOpen = false;
        return false;
    }

    EnterCriticalSection(&g_midiOutLock);
    if (hMidiOut != nullptr)
    {
        printf("[SwitchMidiOutputDevice] : Closing current MIDI output device.\n");
        midiOutReset(hMidiOut);
        midiOutClose(hMidiOut);
        hMidiOut = nullptr;
    }
    LeaveCriticalSection(&g_midiOutLock);

    return OpenMidiOutputDevice(deviceId);
}

bool SwitchMidiOutput2Device(UINT deviceId)
{
    UINT numDevs = midiOutGetNumDevs();
    if (numDevs == 0)
    {
        printf("[SwitchMidiOutput2Device] : No MIDI output devices found.\n");
        g_output2DeviceOpen = false;
        return false;
    }

    if (deviceId >= numDevs)
    {
        printf("[SwitchMidiOutput2Device] : Selected MIDI output device 2 %u is out of range.\n", deviceId);
        g_output2DeviceOpen = false;
        return false;
    }

    EnterCriticalSection(&g_midiOutLock);
    if (hMidiOut2 != nullptr)
    {
        printf("[SwitchMidiOutput2Device] : Closing current MIDI output device 2.\n");
        midiOutReset(hMidiOut2);
        midiOutClose(hMidiOut2);
        hMidiOut2 = nullptr;
    }
    LeaveCriticalSection(&g_midiOutLock);

    return OpenMidiOutput2Device(deviceId);
}

void CloseMidiInputDeviceOnly()
{
    if (hMidiIn != nullptr)
    {
        midiInStop(hMidiIn);
        midiInReset(hMidiIn);
        midiInClose(hMidiIn);
        hMidiIn = nullptr;
    }
    g_inputDeviceOpen = false;
}

void CloseMidiInput2DeviceOnly()
{
    if (hMidiIn2 != nullptr)
    {
        midiInStop(hMidiIn2);
        midiInReset(hMidiIn2);
        midiInClose(hMidiIn2);
        hMidiIn2 = nullptr;
    }
    g_input2DeviceOpen = false;
}

void CloseMidiOutputDeviceOnly()
{
    EnterCriticalSection(&g_midiOutLock);
    if (hMidiOut != nullptr)
    {
        midiOutReset(hMidiOut);
        midiOutClose(hMidiOut);
        hMidiOut = nullptr;
    }
    LeaveCriticalSection(&g_midiOutLock);
    g_outputDeviceOpen = false;
}

void CloseMidiOutput2DeviceOnly()
{
    EnterCriticalSection(&g_midiOutLock);
    if (hMidiOut2 != nullptr)
    {
        midiOutReset(hMidiOut2);
        midiOutClose(hMidiOut2);
        hMidiOut2 = nullptr;
    }
    LeaveCriticalSection(&g_midiOutLock);
    g_output2DeviceOpen = false;
}

bool IsMidiInputDeviceOpen()
{
    return g_inputDeviceOpen.load();
}

bool IsMidiInput2DeviceOpen()
{
    return g_input2DeviceOpen.load();
}

bool IsMidiOutputDeviceOpen()
{
    return g_outputDeviceOpen.load();
}

bool IsMidiOutput2DeviceOpen()
{
    return g_output2DeviceOpen.load();
}

// Returns the GetTickCount() value of the last MIDI message received on
// input slot `slotIndex` (0 = hMidiIn, 1 = hMidiIn2, 2+ extras).
// Returns 0 if the slot has never received a message.
DWORD GetMidiInputSlotLastMsg(int slotIndex)
{
    if (slotIndex < 0 || slotIndex >= kMaxInputSlots) return 0;
    return g_inputSlotLastMsg[slotIndex].load(std::memory_order_relaxed);
}

DWORD GetMidiOutputSlotLastMsg(int slotIndex)
{
    if (slotIndex < 0 || slotIndex >= kMaxOutputSlots) return 0;
    return g_outputSlotLastMsg[slotIndex].load(std::memory_order_relaxed);
}

DWORD GetMidiInputLastMsgByDeviceName(const std::wstring& deviceName)
{
    if (deviceName.empty())
        return 0;

    auto matchHandle = [&](HMIDIIN handle, int slot) -> DWORD
    {
        if (!handle || slot < 0 || slot >= kMaxInputSlots)
            return 0;

        UINT id = 0;
        MIDIINCAPSW caps{};
        if (midiInGetID(handle, &id) == MMSYSERR_NOERROR &&
            midiInGetDevCapsW(id, &caps, sizeof(caps)) == MMSYSERR_NOERROR &&
            deviceName == caps.szPname)
        {
            return g_inputSlotLastMsg[slot].load(std::memory_order_relaxed);
        }

        return 0;
    };

    DWORD last = matchHandle(::hMidiIn, 0);
    if (last != 0) return last;

    last = matchHandle(::hMidiIn2, 1);
    if (last != 0) return last;

    for (int i = 0; i < (int)g_midiIns.size() && i + 2 < kMaxInputSlots; ++i)
    {
        last = matchHandle(g_midiIns[i], i + 2);
        if (last != 0) return last;
    }

    return 0;
}

DWORD GetMidiOutputLastMsgByDeviceName(const std::wstring& deviceName)
{
    if (deviceName.empty())
        return 0;

    auto matchHandle = [&](HMIDIOUT handle, int slot) -> DWORD
    {
        if (!handle || slot < 0 || slot >= kMaxOutputSlots)
            return 0;

        UINT id = 0;
        MIDIOUTCAPSW caps{};
        if (midiOutGetID(handle, &id) == MMSYSERR_NOERROR &&
            midiOutGetDevCapsW(id, &caps, sizeof(caps)) == MMSYSERR_NOERROR &&
            deviceName == caps.szPname)
        {
            return g_outputSlotLastMsg[slot].load(std::memory_order_relaxed);
        }

        return 0;
    };

    EnterCriticalSection(&g_midiOutLock);
    DWORD last = matchHandle(hMidiOut, 0);
    if (last == 0)
        last = matchHandle(hMidiOut2, 1);
    if (last == 0)
    {
        for (int i = 0; i < (int)g_midiOuts.size() && i < kMaxOutputSlots; ++i)
        {
            last = matchHandle(g_midiOuts[i], i);
            if (last != 0) break;
        }
    }
    LeaveCriticalSection(&g_midiOutLock);

    return last;
}

void CleanupMidiLocks()
{
    // Close the Hauptwerk Virtual (B) monitor input before tearing down MIDI 2.0.
    if (g_hHwVirtualBIn != nullptr)
    {
        midiInStop(g_hHwVirtualBIn);
        midiInReset(g_hHwVirtualBIn);
        midiInClose(g_hHwVirtualBIn);
        g_hHwVirtualBIn    = nullptr;
        g_hwVirtualBDevIndex = UINT(-1);
    }
    DisableMidi2Endpoint();
    DeleteCriticalSection(&g_midiOutLock);
}

void RefreshMidiDeviceStatus()
{
    if (hMidiIn != nullptr)
    {
        UINT currentId = 0;
        g_inputDeviceOpen = midiInGetID(hMidiIn, &currentId) == MMSYSERR_NOERROR;
    }
    else
    {
        g_inputDeviceOpen = false;
    }

    if (hMidiIn2 != nullptr)
    {
        UINT currentId = 0;
        g_input2DeviceOpen = midiInGetID(hMidiIn2, &currentId) == MMSYSERR_NOERROR;
    }
    else
    {
        g_input2DeviceOpen = false;
    }

    if (hMidiOut != nullptr)
    {
        UINT currentId = 0;
        g_outputDeviceOpen = midiOutGetID(hMidiOut, &currentId) == MMSYSERR_NOERROR;
    }
    else
    {
        g_outputDeviceOpen = false;
    }

    if (hMidiOut2 != nullptr)
    {
        UINT currentId = 0;
        g_output2DeviceOpen = midiOutGetID(hMidiOut2, &currentId) == MMSYSERR_NOERROR;
    }
    else
    {
        g_output2DeviceOpen = false;
    }
}

void clearChannel(int ch)
{
    noteState[ch][0] = 0;
    noteState[ch][1] = 0;
    outputNoteState[ch][0] = 0;
    outputNoteState[ch][1] = 0;
}

void CALLBACK MidiInProc(
	HMIDIIN hMidiIn,
	UINT wMsg,
	DWORD_PTR dwInstance,
	DWORD_PTR dwParam1,
	DWORD_PTR dwParam2)
{
	if (wMsg != MIM_DATA)
	{
		// Hauptwerk display-status SysEx arrives as long messages on Display Port (B).
		if (wMsg == MIM_LONGDATA && hMidiIn == g_hDisplayPortBIn)
		{
			MIDIHDR* hdr = reinterpret_cast<MIDIHDR*>(dwParam1);
			if (hdr && hdr->dwBytesRecorded > 0)
			{
				g_displayPortBLastMsgTick.store(GetTickCount(), std::memory_order_relaxed);
				HandleDisplayPortSysex(
					reinterpret_cast<const unsigned char*>(hdr->lpData),
					(int)hdr->dwBytesRecorded);
			}
			// Requeue the buffer so further SysEx messages keep being received.
			if (hdr)
				midiInAddBuffer(hMidiIn, hdr, sizeof(MIDIHDR));
		}
		// SysEx received on a bridge input: log it to the MIDI monitor, then
		// requeue the buffer so further SysEx messages keep being received.
		else if (wMsg == MIM_LONGDATA)
		{
			MIDIHDR* hdr = reinterpret_cast<MIDIHDR*>(dwParam1);
			if (hdr && hdr->dwBytesRecorded > 0)
			{
				LogMidiMonitorSysex(GetMidiInDeviceName(hMidiIn),
					reinterpret_cast<const unsigned char*>(hdr->lpData),
					(int)hdr->dwBytesRecorded);
			}
			// Do not requeue while inputs are being torn down: midiInReset
			// flushes pending buffers through this callback, and re-adding one
			// mid-reset would deadlock midiInReset/midiInClose.
			if (hdr && !g_bridgeSysexClosing.load(std::memory_order_acquire))
				midiInAddBuffer(hMidiIn, hdr, sizeof(MIDIHDR));
		}
		return;
	}

	// Stamp the per-slot activity timestamp so the assignment window can
	// show a live signal indicator for each assigned input.
	{
		int slot = -1;
		if      (hMidiIn == ::hMidiIn)  slot = 0;
		else if (hMidiIn == ::hMidiIn2) slot = 1;
		else
		{
			for (int i = 0; i < (int)g_midiIns.size() && i + 2 < kMaxInputSlots; ++i)
				if (g_midiIns[i] == hMidiIn) { slot = i + 2; break; }
		}
		if (slot >= 0)
			g_inputSlotLastMsg[slot].store(GetTickCount(), std::memory_order_relaxed);
	}

	DWORD msg = (DWORD)dwParam1;
	LogMidiMonitorEvent(true, GetMidiInDeviceName(hMidiIn), msg);

	// -----------------------------------------------------------------------
	// If the message comes from "Hauptwerk Virtual (B)", it is Hauptwerk's own
	// output (e.g. stop changes driven by the virtual organ screen).
	// Mirror it directly to the physical console output for LED sync and return
	// — do NOT process it as console input to avoid feedback loops.
	// -----------------------------------------------------------------------
	if (hMidiIn == g_hHwVirtualBIn && g_hHwVirtualBIn != nullptr)
	{
		// Record activity timestamp for the internal bridge port LED.
		g_hwVirtualBLastMsgTick.store(GetTickCount(), std::memory_order_relaxed);

		// Filter out Active Sensing (0xFE) and System Real-Time messages —
		// they are keep-alive signals irrelevant to console LED state.
		uint8_t statusByte = static_cast<uint8_t>(msg & 0xFF);
		if (statusByte < 0xF0 || statusByte == 0xF8 /* MIDI Clock */ ||
			statusByte == 0xFE /* Active Sensing */ ||
			statusByte == 0xFF /* System Reset */)
		{
			if (statusByte < 0xF0)
				MirrorHauptwerkOutputToConsole(msg); // channel voice message — mirror it
			// else: discard Real-Time system messages silently
			return;
		}
		MirrorHauptwerkOutputToConsole(msg);
		return;
	}

	uint8_t status = msg & 0xFF;
	uint8_t data1 = (msg >> 8) & 0xFF;
	uint8_t data2 = (msg >> 16) & 0xFF;

	if (g_midiRouterEnabled.load())
	{
		// Forward to assigned bridge outputs (skips Hauptwerk-only slots).
		// AhlbornBridge Virtual Port is in AssignedMidiOutputs and is
		// opened as a WinMM device, so WinMM forwarding is sufficient.
		g_bridgeFwdQueue.TryEnqueue(msg);
	}

	if (status == ALL_RESET)
	{
		printf("Received MIDI All Reset (0xFF). Clearing all notes.\n");
		printf("g_midi_reset set to true.\n");

		return;
	}

	if (status == CC_ch16 && data1 == AHLBORN_FISSATORE_CC)
	{
		if (data2 == AHLBORN_FISSATORE_DN && !g_hauptwerkKeyHeld.load())
		{
			g_hauptwerkKeyHeld = true;
				g_hauptwerkKeyLastPressTime = Clock::now();
				printf("[MidiInProc] : Hauptwerk [FISSATORE] held: true\n");
		}
		else if (data2 == AHLBORN_FISSATORE_UP && g_hauptwerkKeyHeld.load())
		{
			auto nowKey = Clock::now();
			auto pressTime = g_hauptwerkKeyLastPressTime;
			if (pressTime.time_since_epoch().count() != 0)
			{
				auto delta = std::chrono::duration_cast<std::chrono::milliseconds>(nowKey - pressTime);
				if (delta <= kHauptwerkKeyTapThreshold)
				{
					OnHauptwerkShortPress();
				}
			}

			g_hauptwerkKeyLastPressTime = TimePoint{};
			g_hauptwerkKeyHeld = false;
			printf("[MidiInProc] : Hauptwerk [FISSATORE] held: false\n");
		}

		if (data2 == AHLBORN_FISSATORE_UP || data2 == AHLBORN_FISSATORE_DN)
		{
			return;
		}
	}

	auto now = Clock::now();

	// Treat any incoming MIDI message as recent device activity.
	// This ensures that if Active Sensing (0xFE) is not present but
	// other MIDI traffic continues, the watchdog will still consider
	// the device alive.
	lastActiveSensingTime = now;

	// compute timestamp relative to program start
	auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - programStart).count();

	// Active Sensing
	if (status == ACTIVE_SENSING)
	{
		// Remember time of the first FE received after startup so we can
		// apply an initial grace period where FE gaps are tolerated.
		if (g_firstFeTime.load().time_since_epoch().count() == 0)
		{
			g_firstFeTime.store(now);
		}

		// print delta since last FE
		auto prev = lastFeTime.load();
		long long delta = 0;
		bool prev_valid = prev.time_since_epoch().count() != 0;
		if (prev_valid)
			delta = std::chrono::duration_cast<std::chrono::milliseconds>(now - prev).count();

		bool over_timeout = prev_valid && (delta > (long long)feTimeout.count());

		if (over_timeout)
		{
			// append '***' when delta is beyond timeout and add an empty line after
			//printf("[FE] +%lldms delta=%lldms ***\n\n", (long long)ms, (long long)delta);
		}
		else
		{
			//printf("[FE] +%lldms delta=%lldms\n", (long long)ms, (long long)delta);
		}

		lastFeTime = now;
		return;
	}

	uint8_t type = status & 0xF0;
	uint8_t ch = status & 0x0F;

	switch (type)
	{
	case 0x90: // Note On
		if (data2 > 0)
			setNoteOn(ch, data1);
		else
			setNoteOff(ch, data1);
		break;

	case 0x80: // Note Off
		setNoteOff(ch, data1);
		break;

	case 0xB0: // Control Change channels 1-16
	{
		if (data1 == 123 || data1 == 120)
			clearChannel(ch);
       
		// Esegue Unload organ se viene ricevuto CC ch16, data1= BF_0x50 o BF_0x51, data2 = 0
		// oppure Cancel se l'organo è in caricamento
		if (ch == 0x0F && (data1 == BF_0x50 || data1 == BF_0x51) && data2 == 0)
		{
			printf("[MidiInProc] : Received MIDI message: CC ch16, data1= 0x%02X, data2 = 0\n", data1);
            if (isOrganLoaded)
            {
                printf("[MidiInProc] : Organo caricato : eseguo Unload organ\n");
                FreezeOrganSwitchStateForFlush();
                g_deferredCmdQueue.TryEnqueue(DeferredCmd::LoadFavoriteOrgan0);
                break;
            }
			if (g_isLoadingOrgan )
			{
				printf("[MidiInProc] : Organo in caricamento : eseguo Cancel\n");
				HWND hLoadingWnd = FindWindowW(nullptr, L"Loading organ");
				if (hLoadingWnd )
				{
					PostMessageW(hLoadingWnd, WM_KEYDOWN, VK_RETURN, 0);
					PostMessageW(hLoadingWnd, WM_KEYUP, VK_RETURN, 0);
				}
				break;
			}
		}
		
		// Esegue Load favorite organ 1..32 se viene ricevuto CC ch16, data1= BF_0x50, data2 = 1..32
		if (ch == 0x0F && data1 == BF_0x50 && data2 >= 1 && data2 <= 32)
		{
			int organIdx = static_cast<int>(data2);
			printf("[MidiInProc] : Received MIDI message: CC ch16, data1= BF_0x50, data2 = %d\n", organIdx);
			if (g_isLoadingOrgan)
			{
				printf("[MidiInProc] : Organo in caricamento : eseguo Cancel\n");
				HWND hLoadingWnd = FindWindowW(nullptr, L"Loading organ");
				if (hLoadingWnd)
				{
					PostMessageW(hLoadingWnd, WM_KEYDOWN, VK_RETURN, 0);
					PostMessageW(hLoadingWnd, WM_KEYUP, VK_RETURN, 0);
				}
			}
			g_pendingOrganLoad = true;
			++g_organLoadRequestSeq;
			SendUnloadOrganMidiMessage(false);
			EnqueueMidiOutMessage(CC_ch16 | (BF_0x50 << 8) | (static_cast<DWORD>(organIdx) << 16));
			DeferredCmd organCmd = static_cast<DeferredCmd>(
				static_cast<DWORD>(DeferredCmd::LoadFavoriteOrgan1) + static_cast<DWORD>(organIdx) - 1);
			g_deferredCmdQueue.TryEnqueue(organCmd);
			break;
		}

		// Esegue Load installed organ xx se viene ricevuto CC ch16, data1= BF_0x51, data2 = 1..127
		if (ch == 0x0F && data1 == BF_0x51 && data2 >= 1 && data2 <= 127)
		{
			int organIdx = static_cast<int>(data2);
			printf("[MidiInProc] : Received MIDI message: CC ch16, data1= BF_0x51 (Load installed organ %d)\n", organIdx);
			if (g_isLoadingOrgan)
			{
				printf("[MidiInProc] : Organo in caricamento : eseguo Cancel\n");
				HWND hLoadingWnd = FindWindowW(nullptr, L"Loading organ");
				if (hLoadingWnd)
				{
					PostMessageW(hLoadingWnd, WM_KEYDOWN, VK_RETURN, 0);
					PostMessageW(hLoadingWnd, WM_KEYUP, VK_RETURN, 0);
				}
			}
			g_pendingOrganLoad = true;
			++g_organLoadRequestSeq;
			EnqueueMidiOutMessage(CC_ch16 | (BF_0x51 << 8) | (0 << 16));
			EnqueueMidiOutMessage(CC_ch16 | (BF_0x51 << 8) | (static_cast<DWORD>(organIdx) << 16));
			g_pendingInstalledOrganIndex.store(organIdx);
			g_deferredCmdQueue.TryEnqueue(DeferredCmd::LoadInstalledOrgan);
			break;
		}

		// Sync Stream Deck switch buttons when matching CC arrives from MIDI input
		{
			// Stampa diagnostica immediata per qualsiasi CC 71 o 0x47 in ingresso
			if (data1 == 71)
			{
				printf("[MIDI DIAGNOSTIC] CC 71 received - ch (0-based)=%d, data2 (value)=%d\n", ch, data2);
			}

			// Se viene ricevuto il CC del Fissatore (CC 71, valore ON 70 - accettiamo qualsiasi canale per sicurezza, oppure canale 16 (0x0F))
			if (data1 == 71 && data2 == 70)
			{
				printf("[MidiInProc] Received Fissatore ON (CC71 v70) -> Enqueueing ToggleBidule\n");
				g_deferredCmdQueue.TryEnqueue(DeferredCmd::ToggleBidule);
			}

			std::vector<AhlbornSwitchInfo> switches = LoadAhlbornSwitches();
			for (size_t i = 0; i < switches.size(); ++i)
			{
				const AhlbornSwitchInfo& s = switches[i];
				if (s.channel == static_cast<int>(ch) + 1 &&
					s.controlChange == static_cast<int>(data1))
				{
					int switchIndex = static_cast<int>(i) + 1;
					if (s.valueOn == static_cast<int>(data2))
					{
						NotifyStreamDeckSwitchState(switchIndex, true);
						int loadedInstalledIndex = g_currentLoadedInstalledOrganIndex.load();
						if (loadedInstalledIndex > 0)
						{
							std::wstring uniqueOrganId = GetInstalledOrganUniqueId(loadedInstalledIndex);
								if (!uniqueOrganId.empty())
									UpdateInMemorySwitchState(uniqueOrganId, switchIndex, true, s.name);
								}
								break;
							}
							if (s.valueOff == static_cast<int>(data2))
							{
								NotifyStreamDeckSwitchState(switchIndex, false);
								int loadedInstalledIndex = g_currentLoadedInstalledOrganIndex.load();
								if (loadedInstalledIndex > 0)
								{
									std::wstring uniqueOrganId = GetInstalledOrganUniqueId(loadedInstalledIndex);
									if (!uniqueOrganId.empty())
										UpdateInMemorySwitchState(uniqueOrganId, switchIndex, false, s.name);
						}
						break;
					}
				}
			}
		}
	}
		break;

	default:
		break;
	}
}

void SetActiveSensingOutputName(const std::wstring& name)
{
	if (!g_activeSensingNameLockInit)
		return;
	EnterCriticalSection(&g_activeSensingNameLock);
	g_activeSensingOutputName = name;
	LeaveCriticalSection(&g_activeSensingNameLock);
	s_activeSensingReopenNeeded.store(true);
	printf("[ActiveSensingSender] Target output changed to: [%S]\n", name.empty() ? L"Default App Loopback (A)" : name.c_str());
}

void SetMidiMonitorEnabled(bool enabled)
{
	g_midiMonitorEnabled.store(enabled, std::memory_order_relaxed);
	printf("[MIDI MON] %s\n", enabled ? "enabled" : "disabled");
}

bool IsMidiMonitorEnabled()
{
	return g_midiMonitorEnabled.load(std::memory_order_relaxed);
}

void SetMidiMonitorFilterFeEnabled(bool enabled)
{
	g_midiMonitorFilterFeEnabled.store(enabled, std::memory_order_relaxed);
	printf("[MIDI MON] FE filter %s\n", enabled ? "enabled" : "disabled");
}

bool IsMidiMonitorFilterFeEnabled()
{
	return g_midiMonitorFilterFeEnabled.load(std::memory_order_relaxed);
}
