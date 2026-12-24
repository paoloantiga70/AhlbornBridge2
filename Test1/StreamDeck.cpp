#include "StreamDeck.h"
#include "Midi.h"
#include "Xml.h"
#include "Hauptwerk.h"
#include "StreamDeck_profiler.h"
#include "Midi2Endpoint.h"
#include "Version.h"
#include "TrayIcon.h"
#include <algorithm>
#include <windows.h>
#include <mmsystem.h>
#include <shlobj.h>
#include <shellapi.h>
#include <knownfolders.h>
#include <tlhelp32.h>
#include <string>
#include <vector>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <thread>
#include <map>

// Physical MIDI output handle used to echo switch CC to the console LEDs.
// Opened on demand from the Hauptwerk output device name stored in Settings.
// Never added to g_midiOuts so MidiInProc never writes back to it.
static HMIDIOUT g_hPhysicalOut = nullptr;
static std::wstring g_physicalOutOpenedName;

// Hauptwerk start mode pushed to the Stream Deck: 1 = start hidden, 0 = visible.
static std::atomic<int> g_hwStartHidden{ 1 };

// ---------------------------------------------------------------------------
// Cached AhlbornSwitchInfo list — populated once per organ load so that
// MirrorHauptwerkOutputToConsole() can match incoming CCs without hitting
// the XML file on every MIDI callback.
// ---------------------------------------------------------------------------
static std::vector<AhlbornSwitchInfo> g_cachedSwitches;
static std::wstring                   g_cachedOrganUniqueId; // organ context for state updates
static CRITICAL_SECTION g_switchesCacheLock;
static bool g_switchesCacheLockInit = false;

// ---------------------------------------------------------------------------
// Console MIDI Monitor Event Queue
// ---------------------------------------------------------------------------
static std::vector<ConsoleMidiMonitorEntry> g_consoleMidiQueue;
static CRITICAL_SECTION g_consoleMidiQueueLock;
static bool g_consoleMidiQueueLockInit = false;
constexpr size_t kMaxConsoleMidiQueueEntries = 500;

static void EnsureConsoleMidiQueueLock()
{
    if (!g_consoleMidiQueueLockInit)
    {
        InitializeCriticalSection(&g_consoleMidiQueueLock);
        g_consoleMidiQueueLockInit = true;
    }
}

void PushConsoleMidiMonitorEvent(const std::wstring& source, const std::wstring& targetDev,
    int channel, int controlChange, int value, const std::wstring& switchName, const std::wstring& result)
{
    EnsureConsoleMidiQueueLock();
    EnterCriticalSection(&g_consoleMidiQueueLock);
    if (g_consoleMidiQueue.size() >= kMaxConsoleMidiQueueEntries)
    {
        // Drop oldest entries to keep buffer bounded
        g_consoleMidiQueue.erase(g_consoleMidiQueue.begin(), g_consoleMidiQueue.begin() + 50);
    }
    ConsoleMidiMonitorEntry entry = {};
    GetLocalTime(&entry.timestamp);
    entry.source = source;
    entry.targetDev = targetDev;
    entry.channel = channel;
    entry.controlChange = controlChange;
    entry.value = value;
    entry.switchName = switchName;
    entry.result = result;
    g_consoleMidiQueue.push_back(std::move(entry));
    LeaveCriticalSection(&g_consoleMidiQueueLock);
}

std::vector<ConsoleMidiMonitorEntry> PopConsoleMidiMonitorEvents()
{
    std::vector<ConsoleMidiMonitorEntry> drained;
    EnsureConsoleMidiQueueLock();
    if (TryEnterCriticalSection(&g_consoleMidiQueueLock))
    {
        drained.swap(g_consoleMidiQueue);
        LeaveCriticalSection(&g_consoleMidiQueueLock);
    }
    return drained;
}

void ClearConsoleMidiMonitorEvents()
{
    EnsureConsoleMidiQueueLock();
    EnterCriticalSection(&g_consoleMidiQueueLock);
    g_consoleMidiQueue.clear();
    LeaveCriticalSection(&g_consoleMidiQueueLock);
}

static void EnsureSwitchesCacheLock()
{
    if (!g_switchesCacheLockInit)
    {
        InitializeCriticalSection(&g_switchesCacheLock);
        g_switchesCacheLockInit = true;
    }
}

static std::wstring FindSwitchNameForMidiCC(int channel, int controlChange, int value)
{
    EnsureSwitchesCacheLock();
    if (!TryEnterCriticalSection(&g_switchesCacheLock))
        return L"";

    std::wstring result;
    // 1. Try exact match on channel + cc + value (valueOn if >=64, valueOff if <64)
    for (const auto& sw : g_cachedSwitches)
    {
        if (sw.channel == channel && sw.controlChange == controlChange)
        {
            if (value >= 64 && sw.valueOn == value)
            {
                result = sw.name;
                break;
            }
            else if (value < 64 && sw.valueOff == value)
            {
                result = sw.name;
                break;
            }
        }
    }

    // 2. Fallback: if value didn't match (or custom CC), match any switch with exact value match
    if (result.empty())
    {
        for (const auto& sw : g_cachedSwitches)
        {
            if (sw.channel == channel && (sw.valueOn == value || sw.valueOff == value))
            {
                result = sw.name;
                break;
            }
        }
    }

    // 3. Fallback: if only 1 switch exists for that channel & CC
    if (result.empty())
    {
        int matchCount = 0;
        std::wstring candidate;
        for (const auto& sw : g_cachedSwitches)
        {
            if (sw.channel == channel && sw.controlChange == controlChange)
            {
                matchCount++;
                candidate = sw.name;
            }
        }
        if (matchCount == 1)
        {
            result = candidate;
        }
    }

    LeaveCriticalSection(&g_switchesCacheLock);
    return result;
}

void RefreshSwitchesCache()
{
    EnsureSwitchesCacheLock();

    // Load switch definitions
    std::vector<AhlbornSwitchInfo> fresh = LoadAhlbornSwitches();

    // Resolve the uniqueOrganId for the currently loaded organ so that
    // MirrorHauptwerkOutputToConsole() can call UpdateInMemorySwitchState().
    std::wstring uniqueId;
    int idx = g_currentLoadedInstalledOrganIndex.load(std::memory_order_relaxed);
    if (idx > 0)
    {
        std::vector<InstalledOrganInfo> organs = LoadInstalledOrganInfos();
        if (idx <= static_cast<int>(organs.size()))
            uniqueId = organs[idx - 1].uniqueOrganId;
    }

    EnterCriticalSection(&g_switchesCacheLock);
    g_cachedSwitches      = std::move(fresh);
    g_cachedOrganUniqueId = uniqueId;
    LeaveCriticalSection(&g_switchesCacheLock);

    printf("[SwitchesCache] Refreshed: %zu switch(es), organId='%S'.\n",
           g_cachedSwitches.size(), uniqueId.c_str());
    for (int i = 0; i < static_cast<int>(g_cachedSwitches.size()); ++i)
    {
        printf("[SwitchesCache]   [%d] name='%S' h=%d c=%d d=%d e=%d\n",
            i + 1,
            g_cachedSwitches[i].name.c_str(),
            g_cachedSwitches[i].channel,
            g_cachedSwitches[i].controlChange,
            g_cachedSwitches[i].valueOn,
            g_cachedSwitches[i].valueOff);
    }
}

static void EnsurePhysicalOutOpen()
{
    std::wstring target = LoadFixedHauptwerkOutputName();
    if (target.empty() || target.find(L"AhlbornBridge") != std::wstring::npos)
        return; // no physical device configured or it is the virtual port

    if (g_hPhysicalOut != nullptr && target == g_physicalOutOpenedName)
        return; // already open with the right device

    // Close previous handle if device name changed
    if (g_hPhysicalOut != nullptr)
    {
        midiOutClose(g_hPhysicalOut);
        g_hPhysicalOut = nullptr;
        g_physicalOutOpenedName.clear();
    }

    UINT numOut = midiOutGetNumDevs();
    for (UINT i = 0; i < numOut; ++i)
    {
        MIDIOUTCAPS caps = {};
        if (midiOutGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR &&
            target == caps.szPname)
        {
            if (midiOutOpen(&g_hPhysicalOut, i, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR)
            {
                g_physicalOutOpenedName = target;
                printf("[SwitchCC] Opened physical output '%S' for console LED sync.\n", target.c_str());
            }
            else
            {
                printf("[SwitchCC] Failed to open physical output '%S'.\n", target.c_str());
            }
            return;
        }
    }
    printf("[PhysicalOut] EnsureOpen — '%S' not found among %u WinMM output devices.\n",
        target.c_str(), numOut);
}

void ClosePhysicalOutputForSwitches()
{
    if (g_hPhysicalOut != nullptr)
    {
        midiOutClose(g_hPhysicalOut);
        g_hPhysicalOut = nullptr;
        g_physicalOutOpenedName.clear();
        printf("[SwitchCC] Physical output closed.\n");
    }
}

void SendUnloadOrganMidiMessage(bool resetSwitches)
{
    // BF 50 00 = CC ch16, CC#80, value 0
    DWORD msg50 = CC_ch16 | (BF_0x50 << 8) | (0x00 << 16);
    // BF 51 00 = CC ch16, CC#81, value 0
    DWORD msg51 = CC_ch16 | (BF_0x51 << 8) | (0x00 << 16);

    bool ok50 = EnqueueMidiOutMessage(msg50);
    bool ok51 = EnqueueMidiOutMessage(msg51);

    printf("\nSendUnloadOrganMidiMessage: BF 50 00 %s, BF 51 00 %s.\n\n",
        ok50 ? "enqueued" : "FAILED",
        ok51 ? "enqueued" : "FAILED");

    NotifyStreamDeckOrganUnloaded(resetSwitches);
}

// ─── Named pipe server for Stream Deck plugin IPC ───────────────────────

static const wchar_t* kPipeName = L"\\\\.\\pipe\\AhlbornBridge";
static HANDLE g_pipeServerThread = nullptr;
static HANDLE g_pipeStopEvent = nullptr;
static HANDLE g_pipeHandle = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_pipeLock;
static bool g_pipeLockInitialized = false;
static std::atomic<bool> g_pipeConnected{ false };
static std::atomic<bool> g_altiverbUiOpen{ false };

// Sends the CTRL+ALT+S keyboard combination to the current foreground window
// using synthetic input events (keydown Ctrl, Alt, S -> keyup S, Alt, Ctrl).
static void SendCtrlAltS()
{
    INPUT inputs[6] = {};
    const WORD keys[3] = { VK_CONTROL, VK_MENU, 'S' };

    // Key down: Ctrl, Alt, S
    for (int i = 0; i < 3; ++i)
    {
        inputs[i].type = INPUT_KEYBOARD;
        inputs[i].ki.wVk = keys[i];
    }
    // Key up: S, Alt, Ctrl (reverse order)
    for (int i = 0; i < 3; ++i)
    {
        inputs[3 + i].type = INPUT_KEYBOARD;
        inputs[3 + i].ki.wVk = keys[2 - i];
        inputs[3 + i].ki.dwFlags = KEYEVENTF_KEYUP;
    }

    SendInput(6, inputs, sizeof(INPUT));
    printf("[PipeServer] Sent CTRL+ALT+S to foreground window.\n");
}

static void PipeSend(const std::string& json)
{
    if (!g_pipeLockInitialized) return;
    EnterCriticalSection(&g_pipeLock);
    if (g_pipeHandle != INVALID_HANDLE_VALUE && g_pipeConnected)
    {
        std::string msg = json + "\n";
        DWORD written = 0;
        OVERLAPPED ov = {};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        BOOL ok = WriteFile(g_pipeHandle, msg.c_str(), (DWORD)msg.size(), &written, &ov);
        if (!ok && GetLastError() == ERROR_IO_PENDING)
        {
            WaitForSingleObject(ov.hEvent, 5000);
            ok = GetOverlappedResult(g_pipeHandle, &ov, &written, FALSE);
        }
        CloseHandle(ov.hEvent);
        if (!ok)
            printf("[PipeServer] PipeSend FAILED: err=%lu\n", GetLastError());
    }
    LeaveCriticalSection(&g_pipeLock);
}

static std::string EscapeJsonString(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s)
    {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out += c;
    }
    return out;
}

static std::string BuildOrganListJson()
{
    wchar_t* appDataPath = nullptr;
    if (SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appDataPath) != S_OK)
        return "{\"type\":\"organs\",\"list\":[]}";
    std::wstring settingsW = std::wstring(appDataPath) + L"\\AhlbornBridge2\\Settings.xml";
    CoTaskMemFree(appDataPath);

    std::string settingsPath(settingsW.begin(), settingsW.end());
    std::vector<OrganInfo> organs = LoadInstalledOrgans(settingsPath);

    std::string json = "{\"type\":\"organs\",\"list\":[";
    for (int i = 0; i < (int)organs.size(); ++i)
    {
        if (i > 0) json += ",";
        std::string name = organs[i].displayName.empty()
            ? ("ORGAN " + std::to_string(i + 1))
            : organs[i].displayName;
        json += "{\"index\":" + std::to_string(i + 1) +
                ",\"name\":\"" + EscapeJsonString(name) + "\"}";
    }
    json += "]}";
    return json;
}

static int JsonExtractInt(const std::string& json, const std::string& key)
{
    std::string search = "\"" + key + "\":";
    size_t pos = json.find(search);
    if (pos == std::string::npos)
        return 0;
    pos += search.size();
    return atoi(json.c_str() + pos);
}

static double JsonExtractDouble(const std::string& json, const std::string& key)
{
    std::string search = "\"" + key + "\":";
    size_t pos = json.find(search);
    if (pos == std::string::npos)
        return 0.0;
    pos += search.size();
    return atof(json.c_str() + pos);
}

static std::string JsonExtractStringValue(const std::string& json, const std::string& key)
{
    std::string search = "\"" + key + "\":\"";
    size_t pos = json.find(search);
    if (pos == std::string::npos)
        return {};
    pos += search.size();
    size_t end = json.find('"', pos);
    if (end == std::string::npos)
        return {};
    return json.substr(pos, end - pos);
}

static std::string BuildSwitchesPayload()
{
    std::vector<AhlbornSwitchInfo> switches = LoadAhlbornSwitches();
    std::string json = "{\"type\":\"switches\",\"connected\":";
    json += g_pipeConnected.load() ? "true" : "false";
    json += ",\"switches\":[";
    for (size_t i = 0; i < switches.size(); ++i)
    {
        if (i > 0) json += ",";
        std::string name(switches[i].name.begin(), switches[i].name.end());
        json += "{\"index\":" + std::to_string(i + 1) +
                ",\"name\":\"" + EscapeJsonString(name) + "\"" +
                ",\"channel\":" + std::to_string(switches[i].channel) +
                ",\"cc\":" + std::to_string(switches[i].controlChange) +
                ",\"valueOn\":" + std::to_string(switches[i].valueOn) +
                ",\"valueOff\":" + std::to_string(switches[i].valueOff) +
                ",\"momentary\":" + (switches[i].momentary ? "1" : "0") + "}";
    }
    json += "]}";
    return json;
}

static bool IsVstLinkEngineForInstalledOrgan(int installedOrganIndex)
{
    if (installedOrganIndex <= 0)
        return false;

    std::vector<InstalledOrganInfo> organs = LoadInstalledOrganInfos();
    if (installedOrganIndex > static_cast<int>(organs.size()))
        return false;

    const std::wstring& outputDeviceId = organs[installedOrganIndex - 1].outputDeviceId;
    if (outputDeviceId.empty())
        return false;

    std::vector<AudioDeviceInfo> devices = LoadAudioOutputDevices();
    for (const auto& device : devices)
    {
        if (device.id == outputDeviceId)
            return _wcsicmp(device.name.c_str(), L"Hauptwerk VST Link") == 0;
    }

    return false;
}

static std::wstring ResolveCurrentLoadedOrganUniqueIdForPersistence()
{
    std::vector<InstalledOrganInfo> organs = LoadInstalledOrganInfos();
    if (organs.empty())
        return {};

    int loadedInstalledIndex = g_currentLoadedInstalledOrganIndex.load();
    if (loadedInstalledIndex > 0 && loadedInstalledIndex <= static_cast<int>(organs.size()))
    {
        const InstalledOrganInfo& info = organs[loadedInstalledIndex - 1];
        if (!info.uniqueOrganId.empty())
            return info.uniqueOrganId;
        // Fallback: use the positional id attribute when UniqueOrganID is absent
        if (!info.id.empty())
            return info.id;
    }

    if (!g_hauptwerkOrganTitle.empty())
    {
        for (const auto& organ : organs)
        {
            if ((!organ.name.empty() && _wcsicmp(organ.name.c_str(), g_hauptwerkOrganTitle.c_str()) == 0) ||
                (!organ.displayName.empty() && _wcsicmp(organ.displayName.c_str(), g_hauptwerkOrganTitle.c_str()) == 0))
            {
                if (!organ.uniqueOrganId.empty())
                    return organ.uniqueOrganId;
                if (!organ.id.empty())
                    return organ.id;
            }
        }
    }

    return {};
}

static std::string WideToUtf8Json(const std::wstring& w)
{
    if (w.empty())
        return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(len > 0 ? len : 0, '\0');
    if (len > 0)
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    // The plugin's minimal JSON reader stops at the first quote, even if escaped.
    std::replace(out.begin(), out.end(), '"', '\'');
    return EscapeJsonString(out);
}

// 1-based installed index of Options/LastLoadedOrgan, 0 when unknown.
static int ResolveLastLoadedOrganIndex()
{
    std::wstring uid = GetLastLoadedOrgan();
    if (uid.empty())
        return 0;
    std::vector<InstalledOrganInfo> organs = LoadInstalledOrganInfos();
    for (int i = 0; i < static_cast<int>(organs.size()); ++i)
        if (organs[i].uniqueOrganId == uid)
            return i + 1;
    return 0;
}

// {"type":"presets","index":N,"current":c,"list":[{"number":n,"name":"..."},...]}
static std::string BuildPresetsJson(int installedIndex)
{
    std::string json = "{\"type\":\"presets\",\"index\":" + std::to_string(installedIndex);
    std::vector<InstalledOrganInfo> organs = LoadInstalledOrganInfos();
    if (installedIndex <= 0 || installedIndex > static_cast<int>(organs.size())
        || organs[installedIndex - 1].uniqueOrganId.empty())
        return json + ",\"current\":0,\"list\":[]}";

    const std::wstring& uid = organs[installedIndex - 1].uniqueOrganId;
    std::vector<HauptwerkCachePreset> presets = EnumerateCachePresets(uid);
    int current = GetCurrentCachePresetNumber(uid);
    json += ",\"current\":" + std::to_string(current) + ",\"list\":[";
    bool first = true;
    for (const auto& p : presets)
    {
        if (p.number <= 0)
            continue;
        // A preset in use without organ settings nor cache (never loaded, or its files
        // were deleted) is not a real preset yet: Hauptwerk creates it at the next load.
        if (p.isCurrent && !p.hasCache && !p.hasConfig)
            continue;
        if (!first) json += ",";
        first = false;
        json += "{\"number\":" + std::to_string(p.number) + ",\"name\":\"" + WideToUtf8Json(p.name) + "\"}";
    }
    json += "]}";
    return json;
}

void NotifyStreamDeckPresets(int installedIndex)
{
    if (installedIndex > 0)
        PipeSend(BuildPresetsJson(installedIndex));
}

// Stream Deck organ/preset panel: activates the preset (unloading the organ first
// when it is the one loaded) and then loads the organ.
static std::atomic<bool> g_presetLoadBusy{ false };

static void SendPresetLoadResult(int index, int preset, bool ok, const std::string& error)
{
    PipeSend("{\"type\":\"presetLoad\",\"index\":" + std::to_string(index) +
             ",\"preset\":" + std::to_string(preset) +
             ",\"ok\":" + std::string(ok ? "true" : "false") +
             ",\"error\":\"" + error + "\"}");
}

static void LoadOrganWithPresetWorker(int index, int preset)
{
    std::vector<InstalledOrganInfo> organs = LoadInstalledOrganInfos();
    std::wstring uid = (index > 0 && index <= static_cast<int>(organs.size()))
        ? organs[index - 1].uniqueOrganId : std::wstring();
    int current = uid.empty() ? 0 : GetCurrentCachePresetNumber(uid);

    if (preset > 0 && !uid.empty() && preset != current)
    {
        if (g_currentLoadedInstalledOrganIndex.load() == index)
        {
            printf("[PipeServer] loadPreset: organ %d is loaded, unloading before switching preset.\n", index);
            FreezeOrganSwitchStateForFlush();
            EnqueueUnloadOrgan();
            for (int i = 0; i < 400 && g_currentLoadedInstalledOrganIndex.load() == index; ++i)
                Sleep(50);
            if (g_currentLoadedInstalledOrganIndex.load() == index)
            {
                SendPresetLoadResult(index, preset, false, "Unload timed out");
                return;
            }
            // Let Hauptwerk release the cache and Bidule save the profile in use.
            Sleep(2500);
        }

        std::wstring err, warning;
        if (!SwitchToCachePreset(uid, preset, err, warning))
        {
            printf("[PipeServer] loadPreset: SwitchToCachePreset(%d) failed: %S\n", preset, err.c_str());
            SendPresetLoadResult(index, preset, false, "Preset change failed");
            PipeSend(BuildPresetsJson(index));
            return;
        }
        printf("[PipeServer] loadPreset: preset %02d of organ %d is now in use.\n", preset, index);
        PipeSend(BuildPresetsJson(index));
    }

    if (g_currentLoadedInstalledOrganIndex.load() != index)
    {
        printf("[PipeServer] loadPreset: loading organ %d.\n", index);
        EnqueueLoadInstalledOrgan(index);
    }
    SendPresetLoadResult(index, preset, true, "");
}

// DSP_FRONT/SIDE/REAR in Bypass for the loaded organ (set by the Bidule audio routing).
static std::atomic<bool> g_streamDeckDspBypass{ false };

static std::string BuildStateJson(int loadedIndex)
{
    bool consoleConnected = (deviceState.load() == DeviceState::Connected);
    bool hauptwerkRunning = IsProcessRunningByName(L"Hauptwerk.exe");
    bool loadingVisible = g_isLoadingOrgan.load();

    int loadingIndex = g_streamDeckLoadingInstalledOrganIndex.load();
    int loadingProgress = std::clamp(g_streamDeckLoadingProgress.load(), 0, 100);
    bool biduleSplashActive = g_streamDeckBiduleSplashActive.load();
    int audioClipping = std::clamp(g_hwAudioLevelClipping.load(), 0, 2);
    if (loadingVisible && loadingIndex <= 0)
        loadingIndex = loadedIndex;

    int effectiveLoadedIndex = loadingVisible ? 0 : loadedIndex;
    bool vstLink = IsVstLinkEngineForInstalledOrgan(effectiveLoadedIndex);
    bool altiverbUiOpen = g_altiverbUiOpen.load();
    const unsigned long long patchReloadSince = g_configPatchReloadSince.load();
    const bool configPatchReload = patchReloadSince != 0 && GetTickCount64() - patchReloadSince < 180000ULL;

    return "{\"type\":\"state\",\"loadedIndex\":" + std::to_string(effectiveLoadedIndex) +
           ",\"vstLink\":" + std::string(vstLink ? "true" : "false") +
           ",\"altiverbUiOpen\":" + std::string(altiverbUiOpen ? "true" : "false") +
           ",\"consoleConnected\":" + std::string(consoleConnected ? "true" : "false") +
           ",\"hauptwerkRunning\":" + std::string(hauptwerkRunning ? "true" : "false") +
           ",\"loadingIndex\":" + std::to_string(loadingIndex) +
           ",\"loadingProgress\":" + std::to_string(loadingProgress) +
           ",\"loadingVisible\":" + std::string(loadingVisible ? "true" : "false") +
           ",\"biduleSplashActive\":" + std::string(biduleSplashActive ? "true" : "false") +
           ",\"configPatchReload\":" + std::string(configPatchReload ? "true" : "false") +
           ",\"audioClipping\":" + std::to_string(audioClipping) +
           ",\"masterVolume\":" + std::to_string(std::clamp(g_hwMasterVolume.load(), 0, 100)) +
           ",\"masterDbTenths\":" + std::to_string(std::clamp(g_hwMasterDbTenths.load(), -240, 240)) +
           ",\"appVersion\":\"" + std::string(APP_VERSION) + "\"" +
           ",\"midiConsoleIn\":" + std::string(IsMidiInputDeviceOpen() ? "true" : "false") +
           ",\"midiHwFeedback\":" + std::to_string(GetHauptwerkVirtualBState()) +
           ",\"midiVirtualB\":" + std::string(IsMidiOutputDeviceOpen() ? "true" : "false") +
           ",\"midiDisplayPort\":" + std::to_string(GetDisplayPortBState()) +
           ",\"midiBridgePort\":" + std::to_string(GetBridgeVirtualPortState()) +
           ",\"lastOrganIndex\":" + std::to_string(ResolveLastLoadedOrganIndex()) +
           ",\"dspBypass\":" + std::string((effectiveLoadedIndex > 0 && g_streamDeckDspBypass.load()) ? "true" : "false") +
           ",\"biduleRunning\":" + std::string((IsProcessRunningByName(L"bidule.exe") || IsProcessRunningByName(L"Bidule.exe")) ? "true" : "false") + "}";
}

static void HandlePipeMessage(const std::string& msg)
{
    printf("[PipeServer] HandlePipeMessage: %s\n", msg.c_str());
    if (msg.find("\"getPresets\"") != std::string::npos)
    {
        int idx = JsonExtractInt(msg, "index");
        PipeSend(BuildPresetsJson(idx));
    }
    else if (msg.find("\"loadPreset\"") != std::string::npos)
    {
        int idx = JsonExtractInt(msg, "index");
        int preset = JsonExtractInt(msg, "preset");
        if (idx < 1 || idx > 127)
        {
            printf("[PipeServer] loadPreset REJECTED: index %d out of range\n", idx);
        }
        else if (g_isLoadingOrgan.load() || g_presetLoadBusy.exchange(true))
        {
            printf("[PipeServer] loadPreset REJECTED: a load is already in progress\n");
            SendPresetLoadResult(idx, preset, false, "Busy");
        }
        else
        {
            printf("[PipeServer] loadPreset requested: organ %d preset %d\n", idx, preset);
            std::thread([idx, preset]() {
                LoadOrganWithPresetWorker(idx, preset);
                g_presetLoadBusy.store(false);
            }).detach();
        }
    }
    else if (msg.find("\"getOrgans\"") != std::string::npos)
    {
        printf("[PipeServer] Client requested organ list\n");
        PipeSend(BuildOrganListJson());
    }
    else if (msg.find("\"getState\"") != std::string::npos)
    {
        // "poll":true = periodic refresh from the +XL status strip: state only.
        const bool poll = msg.find("\"poll\":true") != std::string::npos;
        const bool loading = g_isLoadingOrgan.load() || g_presetLoadBusy.load();
        if (!poll)
            printf("[PipeServer] Client requested state\n");
        int loadedIdx = g_currentLoadedInstalledOrganIndex.load();
        PipeSend(BuildStateJson(loadedIdx));
        // Also push current switch states so the plugin can mirror them immediately.
        // Never while an organ is loading: it forces loadedIndex (OrganLoaded profile)
        // and restores the switches of an organ that is not loaded yet.
        if (loadedIdx > 0 && !poll && !loading)
            NotifyStreamDeckSwitchesForOrgan(loadedIdx);
    }
    else if (msg.find("\"load\"") != std::string::npos)
    {
        size_t pos = msg.find("\"index\":");
        if (pos != std::string::npos)
        {
            int idx = atoi(msg.c_str() + pos + 8);
            if (idx >= 1 && idx <= 127)
            {
                printf("[PipeServer] Load organ %d requested — calling EnqueueLoadInstalledOrgan\n", idx);
                EnqueueLoadInstalledOrgan(idx);
                // Send acknowledgement back to plugin
                PipeSend("{\"type\":\"ack\",\"command\":\"load\",\"index\":" + std::to_string(idx) + "}");
            }
            else
            {
                printf("[PipeServer] Load organ REJECTED: index %d out of range\n", idx);
            }
        }
        else
        {
            printf("[PipeServer] Load organ REJECTED: no index found in message\n");
        }
    }
    else if (msg.find("\"cancelLoad\"") != std::string::npos)
    {
        bool cancelled = CancelOrganLoad();
        printf("[PipeServer] Cancel organ load requested -> %s\n", cancelled ? "Cancel pressed" : "no load in progress");
        PipeSend(std::string("{\"type\":\"ack\",\"command\":\"cancelLoad\",\"ok\":") + (cancelled ? "true" : "false") + "}");
    }
    else if (msg.find("\"unload\"") != std::string::npos)
    {
        printf("[PipeServer] Unload organ requested\n");
        FreezeOrganSwitchStateForFlush();
        EnqueueUnloadOrgan();
        PipeSend("{\"type\":\"ack\",\"command\":\"unload\"}");
    }
    else if (msg.find("\"toggleBiduleWindow\"") != std::string::npos)
    {
        printf("[PipeServer] Toggle Bidule window requested\n");
        bool toggled = ToggleBiduleWindowVisibility();
        PipeSend(std::string("{\"type\":\"ack\",\"command\":\"toggleBiduleWindow\",\"ok\":") + (toggled ? "true" : "false") + "}");
    }
    else if (msg.find("\"dspOpenUi\"") != std::string::npos)
    {
        // Single DSP plugin UI open/close: /DSP_xxx/Open_UI "true"|"false".
        std::string dsp = JsonExtractStringValue(msg, "dsp");
        bool open = JsonExtractInt(msg, "open") != 0;
        if (dsp == "DSP_FRONT" || dsp == "DSP_SIDE" || dsp == "DSP_REAR")
        {
            std::wstring addr = L"/" + std::wstring(dsp.begin(), dsp.end()) + L"/Open_UI";
            printf("[PipeServer] %s Open_UI -> %s\n", dsp.c_str(), open ? "true" : "false");
            SendBiduleOscStringCommand(addr, open ? L"true" : L"false");
        }
    }
    else if (msg.find("\"toggleAltiverbUi\"") != std::string::npos)
    {
        bool newState = !g_altiverbUiOpen.load();
        g_altiverbUiOpen.store(newState);
        const std::wstring oscVal = newState ? L"true" : L"false";
        printf("[PipeServer] Toggle Altiverb UI requested -> %s\n", newState ? "true" : "false");
        SendBiduleOscStringCommand(L"/DSP_FRONT/Open_UI", oscVal);
        SendBiduleOscStringCommand(L"/DSP_SIDE/Open_UI", oscVal);
        SendBiduleOscStringCommand(L"/DSP_REAR/Open_UI", oscVal);

        // Send CTRL+ALT+S to the foreground window on both open and close.
        SendCtrlAltS();

        // When opening the Altiverb plugin UIs, hide the Hauptwerk main window so the
        // plugin editors are not obscured; restore it (to its exact previous state,
        // e.g. maximized) when the UIs are closed again. Controlled by a Settings option.
        bool hideHwEnabled = true;
        LoadBiduleHideHauptwerkOnAltiverbUi(hideHwEnabled);
        static WINDOWPLACEMENT s_hwPrevPlacement{};
        static bool s_hwPlacementSaved = false;
        HWND hwMain = g_hauptwerkMainWindow.load();
        if (hideHwEnabled && hwMain != nullptr && IsWindow(hwMain))
        {
            if (newState)
            {
                s_hwPrevPlacement.length = sizeof(WINDOWPLACEMENT);
                s_hwPlacementSaved = (GetWindowPlacement(hwMain, &s_hwPrevPlacement) != FALSE);
                ShowWindow(hwMain, SW_HIDE);
                printf("[PipeServer] Hauptwerk window hidden while Altiverb UI is open.\n");
            }
            else
            {
                if (s_hwPlacementSaved)
                {
                    // Restore the exact previous placement (normal/maximized/minimized).
                    SetWindowPlacement(hwMain, &s_hwPrevPlacement);
                }
                else
                {
                    ShowWindow(hwMain, SW_SHOW);
                }
                SetForegroundWindow(hwMain);
                printf("[PipeServer] Hauptwerk window restored after Altiverb UI closed.\n");
            }
        }

        NotifyStreamDeckAltiverbUiState(newState);
        PipeSend(std::string("{\"type\":\"ack\",\"command\":\"toggleAltiverbUi\",\"open\":") +
            (newState ? "true" : "false") + "}");
    }
    else if (msg.find("\"toggleHauptwerkWindow\"") != std::string::npos)
    {
        // Stream Deck +XL (AhlbornBridge XL, dial 5 press): hide/show the Hauptwerk main window.
        HWND hwMain = g_hauptwerkMainWindow.load();
        bool visible = false;
        if (hwMain != nullptr && IsWindow(hwMain))
        {
            if (IsWindowVisible(hwMain))
            {
                ShowWindow(hwMain, SW_HIDE);
                printf("[PipeServer] Hauptwerk main window hidden (Stream Deck).\n");
            }
            else
            {
                // SW_SHOW keeps a maximized window maximized; restore only if minimized.
                ShowWindow(hwMain, IsIconic(hwMain) ? SW_RESTORE : SW_SHOW);
                SetForegroundWindow(hwMain);
                visible = true;
                printf("[PipeServer] Hauptwerk main window shown (Stream Deck).\n");
            }
        }
        else
        {
            printf("[PipeServer] Toggle Hauptwerk window ignored: no Hauptwerk main window.\n");
        }
        PipeSend(std::string("{\"type\":\"ack\",\"command\":\"toggleHauptwerkWindow\",\"visible\":") +
            (visible ? "true" : "false") + "}");
    }
    else if (msg.find("\"toggleHauptwerkStartMode\"") != std::string::npos)
    {
        // Stream Deck +XL status strip (dials 5-6): start Hauptwerk hidden or visible.
        bool startHidden = true;
        LoadHideHauptwerkOnConsolePowerOn(startHidden);
        startHidden = !startHidden;
        SaveHideHauptwerkOnConsolePowerOn(startHidden);
        g_hwStartHidden = startHidden ? 1 : 0;
        SyncHideHauptwerkOnConsolePowerOnCheck(startHidden);
        printf("[PipeServer] Hauptwerk start mode set to %s (Stream Deck).\n", startHidden ? "HIDDEN" : "VISIBLE");
        PipeSend(std::string("{\"type\":\"ack\",\"command\":\"toggleHauptwerkStartMode\",\"hidden\":") +
            (startHidden ? "true" : "false") + "}");
    }
    else if (msg.find("\"toggleActiveSensing\"") != std::string::npos)
    {
        bool newState = !g_activeSensingEnabled.load();
        g_activeSensingEnabled.store(newState);
        SaveActiveSensingEnabled(newState);
        NotifyStreamDeckActiveSensingState(newState);
        PipeSend(std::string("{\"type\":\"ack\",\"command\":\"toggleActiveSensing\",\"enabled\":") +
            (newState ? "true" : "false") + "}");
    }
    else if (msg.find("\"getActiveSensing\"") != std::string::npos)
    {
        PipeSend(std::string("{\"type\":\"activeSensingState\",\"enabled\":") +
            (g_activeSensingEnabled.load() ? "true" : "false") + "}");
    }
    else if (msg.find("\"biduleOscFloat\"") != std::string::npos)
    {
        std::string address = JsonExtractStringValue(msg, "address");
        float value = static_cast<float>(JsonExtractDouble(msg, "value"));
        if (!address.empty())
        {
            std::wstring waddress(address.begin(), address.end());
            printf("[PipeServer] Bidule OSC float requested: %s = %f\n", address.c_str(), value);
            if (SendBiduleOscFloatCommand(waddress, value))
                BiduleGainMemoryNoteSent(address, value);
            PipeSend("{\"type\":\"ack\",\"command\":\"biduleOscFloat\"}");
        }
        else
        {
            printf("[PipeServer] Bidule OSC float REJECTED: missing address\n");
        }
    }
    else if (msg.find("\"getSwitches\"") != std::string::npos)
    {
        printf("[PipeServer] Client requested switch list\n");
        PipeSend(BuildSwitchesPayload());
    }
    else if (msg.find("\"hwDbStep\"") != std::string::npos)
    {
        // Master dB buttons in Hauptwerk: F0 7D 1B 41 vv F7
        // (00 = reset to 0, 01 = dec, 02 = inc). Sent to Hauptwerk only.
        int value = JsonExtractInt(msg, "value");
        int count = JsonExtractInt(msg, "count");
        if (count < 1) count = 1;
        if (count > 24) count = 24;
        if (value >= 0 && value <= 2)
        {
            const unsigned char sx[6] = { 0xF0, 0x7D, 0x1B, 0x41, (unsigned char)value, 0xF7 };
            bool ok = true;
            for (int i = 0; i < count; ++i)
                ok = SendMidiOutSysex(sx, 6) && ok;
            printf("[PipeServer] Hauptwerk dB SysEx F0 7D 1B 41 %02X F7 x%d: %s\n", value, count, ok ? "sent OK" : "FAILED");
        }
    }
    else if (msg.find("\"hwRpn\"") != std::string::npos)
    {
        // Hauptwerk RPN from the Stream Deck +XL dials (e.g. master volume,
        // ch10 RPN 00/01): B9 65 msb, B9 64 lsb, B9 06 value, B9 26 00.
        // Sent only to Hauptwerk via AhlbornBridge Virtual Port.
        int channel = JsonExtractInt(msg, "channel");
        int msb = JsonExtractInt(msg, "msb");
        int lsb = JsonExtractInt(msg, "lsb");
        int value = JsonExtractInt(msg, "value");
        // Data Entry LSB (CC 38): Hauptwerk reads MSB+LSB as 14-bit, so a 00 LSB
        // makes full scale 100 arrive as ~99. The plugin sends a proportional LSB.
        int fine = JsonExtractInt(msg, "fine");
        if (fine < 0 || fine > 127) fine = 0;
        if (channel >= 1 && channel <= 16 && msb >= 0 && msb <= 127 && lsb >= 0 && lsb <= 127 && value >= 0 && value <= 127)
        {
            DWORD status = static_cast<DWORD>(0xB0 | ((channel - 1) & 0x0F));
            auto cc = [&](int ctl, int val) {
                return EnqueueMidiOutMessage(status | (static_cast<DWORD>(ctl) << 8) | (static_cast<DWORD>(val) << 16));
            };
            bool ok = cc(0x65, msb) && cc(0x64, lsb) && cc(0x06, value) && cc(0x26, fine);
            printf("[PipeServer] Hauptwerk RPN ch=%d %02X/%02X value=%d fine=%d: %s\n", channel, msb, lsb, value, fine, ok ? "enqueued OK" : "FAILED");
        }
    }
    else if (msg.find("\"hwCc\"") != std::string::npos)
    {
        // Hauptwerk control CC from the Stream Deck +XL dials (e.g. master
        // volume CC7 ch10). Sent only to Hauptwerk via AhlbornBridge Virtual
        // Port; NOT mirrored to the physical console.
        int channel = JsonExtractInt(msg, "channel");
        int cc = JsonExtractInt(msg, "cc");
        int value = JsonExtractInt(msg, "value");
        if (channel >= 1 && channel <= 16 && cc >= 0 && cc <= 127 && value >= 0 && value <= 127)
        {
            DWORD midiMsg = static_cast<DWORD>(0xB0 | ((channel - 1) & 0x0F)) |
                            (static_cast<DWORD>(cc) << 8) | (static_cast<DWORD>(value) << 16);
            bool ok = EnqueueMidiOutMessage(midiMsg);
            printf("[PipeServer] Hauptwerk CC ch=%d cc=%d value=%d: %s\n", channel, cc, value, ok ? "enqueued OK" : "FAILED");
        }
    }
    else if (msg.find("\"switchCc\"") != std::string::npos)
    {
        int channel = JsonExtractInt(msg, "channel");
        int cc = JsonExtractInt(msg, "cc");
        int value = JsonExtractInt(msg, "value");
        printf("[PipeServer] Switch CC requested: ch=%d cc=%d value=%d\n", channel, cc, value);
        SendAhlbornSwitchControlChange(channel, cc, value);

        // Fissatore press (CC 71, value 70 = ON) toggles Bidule window visibility OR sends ENTER if auto-detecting
        if (cc == AHLBORN_FISSATORE_CC && value == AHLBORN_FISSATORE_DN)
        {
            if (g_autoDetectMidiSettingsActive.load())
            {
                HWND hAutoDetectDlg = FindWindowW(nullptr, L"Auto-detecting MIDI settings");
                if (hAutoDetectDlg && IsWindow(hAutoDetectDlg))
                {
                    printf(">>> [PipeServer FISSATORE] Auto-detecting ACTIVE! Simulating ENTER key on 'Auto-detecting MIDI settings' (HWND=%p) <<<\n", (void*)hAutoDetectDlg);
                    PostMessageW(hAutoDetectDlg, WM_KEYDOWN, VK_RETURN, 0);
                    PostMessageW(hAutoDetectDlg, WM_KEYUP, VK_RETURN, 0);
                }
                else
                {
                    printf("[PipeServer] Fissatore press from Stream Deck -> EnqueueToggleBidule (Auto-detecting flag was true, but window was missing)\n");
                    EnqueueToggleBidule();
                }
            }
            else
            {
                printf("[PipeServer] Fissatore press from Stream Deck -> EnqueueToggleBidule\n");
                EnqueueToggleBidule();
            }
        }

        std::wstring uniqueOrganId = ResolveCurrentLoadedOrganUniqueIdForPersistence();
        printf("[PipeServer] switchCc persist: loadedIndex=%d uniqueOrganId=%S\n",
            g_currentLoadedInstalledOrganIndex.load(),
            uniqueOrganId.empty() ? L"(empty)" : uniqueOrganId.c_str());
        // Fissatore is a function button and must NOT persist its state in XML or memory.
        if (!uniqueOrganId.empty() && cc != AHLBORN_FISSATORE_CC)
        {
            std::vector<AhlbornSwitchInfo> switches = LoadAhlbornSwitches();
            bool matched = false;
            for (size_t i = 0; i < switches.size(); ++i)
            {
                const AhlbornSwitchInfo& s = switches[i];
                if (s.channel == channel && s.controlChange == cc &&
                    (value == s.valueOn || value == s.valueOff))
                {
                    int switchIndex = static_cast<int>(i) + 1;
                    bool isOn = (value == s.valueOn);
                    printf("[PipeServer] switchCc matched switch #%d (valueOn=%d valueOff=%d) -> isOn=%d\n",
                        switchIndex, s.valueOn, s.valueOff, (int)isOn);
                    UpdateInMemorySwitchState(uniqueOrganId, switchIndex, isOn, s.name);
                    matched = true;
                    break;
                }
            }
            if (!matched)
                printf("[PipeServer] switchCc: no switch matched ch=%d cc=%d value=%d in %zu switches\n",
                    channel, cc, value, switches.size());
        }
        else
        {
            printf("[PipeServer] switchCc: uniqueOrganId empty, state NOT saved\n");
        }

        PipeSend("{\"type\":\"ack\",\"command\":\"switchCc\",\"ok\":true}");
    }
    else
    {
        printf("[PipeServer] Unknown message: %s\n", msg.c_str());
    }
}

static DWORD WINAPI PipeServerThread(LPVOID)
{
    printf("[PipeServer] Thread started\n");

    while (WaitForSingleObject(g_pipeStopEvent, 0) != WAIT_OBJECT_0)
    {
        HANDLE pipe = CreateNamedPipeW(
            kPipeName,
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            1, 4096, 4096, 0, nullptr);

        if (pipe == INVALID_HANDLE_VALUE)
        {
            printf("[PipeServer] CreateNamedPipe failed: %lu\n", GetLastError());
            Sleep(2000);
            continue;
        }

        // Wait for a client connection (overlapped so we can be interrupted)
        OVERLAPPED ov = {};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ConnectNamedPipe(pipe, &ov);

        DWORD lastErr = GetLastError();
        if (lastErr == ERROR_PIPE_CONNECTED)
        {
            // Client already connected before ConnectNamedPipe returned
            SetEvent(ov.hEvent);
        }
        else if (lastErr != ERROR_IO_PENDING)
        {
            printf("[PipeServer] ConnectNamedPipe failed: %lu\n", lastErr);
            CloseHandle(ov.hEvent);
            CloseHandle(pipe);
            Sleep(1000);
            continue;
        }

        HANDLE waitHandles[] = { ov.hEvent, g_pipeStopEvent };
        DWORD waitResult = WaitForMultipleObjects(2, waitHandles, FALSE, INFINITE);
        CloseHandle(ov.hEvent);

        if (waitResult != WAIT_OBJECT_0)
        {
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
            break;
        }

        printf("[PipeServer] Client connected\n");

        EnterCriticalSection(&g_pipeLock);
        g_pipeHandle = pipe;
        g_pipeConnected = true;
        LeaveCriticalSection(&g_pipeLock);

        // Send initial data to the plugin
        PipeSend(BuildOrganListJson());
        PipeSend(BuildStateJson(g_currentLoadedInstalledOrganIndex.load()));

        // Read loop
        char buffer[4096];
        std::string partial;

        while (WaitForSingleObject(g_pipeStopEvent, 0) != WAIT_OBJECT_0)
        {
            OVERLAPPED readOv = {};
            readOv.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            DWORD bytesRead = 0;

            BOOL ok = ReadFile(pipe, buffer, sizeof(buffer) - 1, &bytesRead, &readOv);
            if (!ok && GetLastError() == ERROR_IO_PENDING)
            {
                HANDLE rh[] = { readOv.hEvent, g_pipeStopEvent };
                DWORD rw = WaitForMultipleObjects(2, rh, FALSE, INFINITE);
                if (rw == WAIT_OBJECT_0)
                {
                    if (!GetOverlappedResult(pipe, &readOv, &bytesRead, FALSE))
                    {
                        CloseHandle(readOv.hEvent);
                        break; // pipe broken
                    }
                }
                else
                {
                    CancelIo(pipe);
                    CloseHandle(readOv.hEvent);
                    break; // stop event
                }
            }
            else if (!ok)
            {
                CloseHandle(readOv.hEvent);
                break; // client disconnected
            }

            CloseHandle(readOv.hEvent);

            if (bytesRead == 0)
                break;

            buffer[bytesRead] = '\0';
            partial += buffer;

            // Process complete messages (newline-delimited JSON)
            size_t pos;
            while ((pos = partial.find('\n')) != std::string::npos)
            {
                std::string line = partial.substr(0, pos);
                partial.erase(0, pos + 1);
                if (!line.empty())
                    HandlePipeMessage(line);
            }
        }

        printf("[PipeServer] Client disconnected\n");

        EnterCriticalSection(&g_pipeLock);
        g_pipeHandle = INVALID_HANDLE_VALUE;
        g_pipeConnected = false;
        LeaveCriticalSection(&g_pipeLock);

        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }

    printf("[PipeServer] Thread stopped\n");
    return 0;
}

void StartStreamDeckPipeServer()
{
    InitializeCriticalSection(&g_pipeLock);
    g_pipeLockInitialized = true;
    g_pipeStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_pipeServerThread = CreateThread(nullptr, 0, PipeServerThread, nullptr, 0, nullptr);
    std::thread([]() { UpdateStreamDeckProfileTitles(); }).detach();
    // Real-time MIDI activity LEDs: push only on change, 50 ms sampling,
    // "active" = data within the last 200 ms.
    std::thread([]() {
        int last[6] = { -1, -1, -1, -1, -1, -1 };
        bool wasConnected = false;
        unsigned tick = 0;
        while (g_pipeStopEvent && WaitForSingleObject(g_pipeStopEvent, 50) == WAIT_TIMEOUT)
        {
            bool connected = g_pipeConnected;
            if (!connected) { wasConnected = false; continue; }
            int b, h, d;
            GetMidiActivityStates(200, b, h, d);
            int boot = IsTrayIconFlashing() ? 1 : 0;
            // Hauptwerk main window: 0 = none, 1 = hidden, 2 = visible.
            HWND hwMain = g_hauptwerkMainWindow.load();
            int hwWin = (hwMain && IsWindow(hwMain)) ? (IsWindowVisible(hwMain) ? 2 : 1) : 0;
            // Hauptwerk start mode (Settings > Hauptwerk), re-read about once per second
            // so changes made in the Settings window reach the Stream Deck too.
            if (!wasConnected || (++tick % 20) == 0)
            {
                bool startHidden = true;
                LoadHideHauptwerkOnConsolePowerOn(startHidden);
                g_hwStartHidden = startHidden ? 1 : 0;
            }
            int startHidden = g_hwStartHidden.load();
            if (!wasConnected || b != last[0] || h != last[1] || d != last[2] || boot != last[3] || hwWin != last[4] ||
                startHidden != last[5])
            {
                last[0] = b; last[1] = h; last[2] = d; last[3] = boot; last[4] = hwWin; last[5] = startHidden;
                wasConnected = true;
                PipeSend("{\"type\":\"midiActivity\",\"bridge\":" + std::to_string(b) +
                         ",\"hwOut\":" + std::to_string(h) + ",\"display\":" + std::to_string(d) +
                         ",\"booting\":" + std::to_string(boot) +
                         ",\"hwWindow\":" + std::to_string(hwWin) +
                         ",\"hwStartHidden\":" + std::to_string(startHidden) + "}");
            }
        }
    }).detach();
    printf("[Startup] StreamDeck pipe server started.\n");
}

void StopStreamDeckPipeServer()
{
    if (g_pipeStopEvent)
    {
        SetEvent(g_pipeStopEvent);
    }
    if (g_pipeServerThread)
    {
        WaitForSingleObject(g_pipeServerThread, 3000);
        CloseHandle(g_pipeServerThread);
        g_pipeServerThread = nullptr;
    }
    if (g_pipeStopEvent)
    {
        CloseHandle(g_pipeStopEvent);
        g_pipeStopEvent = nullptr;
    }
    if (g_pipeLockInitialized)
    {
        DeleteCriticalSection(&g_pipeLock);
        g_pipeLockInitialized = false;
    }
    printf("[Shutdown] StreamDeck pipe server stopped.\n");
}

// ─── Update profile titles on disk and restart Stream Deck ────────────────

static void UpdateStreamDeckProfileTitles()
{
    // Organ count changed: the profiles are rebuilt with one key per organ
    // (titles included), so there is nothing left to patch.
    if (SyncStreamDeckOrganProfiles())
        return;

    // 1. Load organ list from Settings.xml
    wchar_t* appDataPath = nullptr;
    if (SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appDataPath) != S_OK)
        return;
    std::wstring settingsW = std::wstring(appDataPath) + L"\\AhlbornBridge2\\Settings.xml";
    CoTaskMemFree(appDataPath);

    std::string settingsPath(settingsW.begin(), settingsW.end());
    std::vector<OrganInfo> organs = LoadInstalledOrgans(settingsPath);
    if (organs.empty()) return;

    // 2. Build organIndex -> wrapped title map
    std::map<int, std::string> titleMap;
    for (int i = 0; i < (int)organs.size(); ++i)
    {
        std::string raw = organs[i].displayName.empty()
            ? ("ORGAN " + std::to_string(i + 1))
            : organs[i].displayName;
        titleMap[i + 1] = WrapTitle(raw);
    }

    // 3. Find existing AhlbornBridge profile
    std::wstring rootPath = GetProfilesRootPath();
    if (rootPath.empty()) return;
    std::wstring profileFolder = FindExistingProfile(rootPath, "AhlbornBridge");
    if (profileFolder.empty())
    {
        printf("[ProfileUpdate] AhlbornBridge profile not found\n");
        return;
    }

    namespace fs = std::filesystem;
    std::wstring profilesDir = profileFolder + L"\\Profiles";

    bool anyChanged = false;
    std::error_code dirEc;
    for (auto& entry : fs::directory_iterator(profilesDir, dirEc))
    {
        if (!entry.is_directory()) continue;
        std::wstring manifestPath = entry.path().wstring() + L"\\manifest.json";

        std::ifstream f(manifestPath);
        if (!f.is_open()) continue;
        std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        f.close();

        if (content.find("com.ahlbornbridge.organ.load") == std::string::npos)
            continue;

        std::string updated = content;

        // For each organ button, find organIndex and update Title/ShowTitle fields in States
        size_t searchPos = 0;
        while (true)
        {
            std::string indexKey = "\"organIndex\":";
            size_t indexPos = updated.find(indexKey, searchPos);
            if (indexPos == std::string::npos) break;

            size_t numStart = indexPos + indexKey.size();
            size_t numEnd = updated.find_first_not_of("0123456789", numStart);
            if (numEnd == std::string::npos || numEnd == numStart)
            { searchPos = numStart + 1; continue; }
            int organIndex = std::stoi(updated.substr(numStart, numEnd - numStart));

            // Verify this is our plugin action (UUID must follow within ~2000 chars)
            size_t uuidCheck = updated.find("\"com.ahlbornbridge.organ.load\"", numEnd);
            if (uuidCheck == std::string::npos || uuidCheck - numEnd > 2000)
            { searchPos = numEnd; continue; }

            auto it = titleMap.find(organIndex);
            if (organIndex <= 0) { searchPos = numEnd; continue; }
            // Organ no longer installed: clear the key's title.
            std::string newTitle = (it != titleMap.end()) ? it->second : std::string();

            // Find "States":[ between organIndex and UUID
            std::string statesKey = "\"States\":[";
            size_t statesPos = updated.find(statesKey, numEnd);
            if (statesPos == std::string::npos || statesPos > uuidCheck)
            { searchPos = numEnd; continue; }

            // Find matching ] for the States array (skip string contents)
            size_t bracketStart = statesPos + statesKey.size() - 1;
            int depth = 1;
            size_t bracketEnd = bracketStart + 1;
            for (; bracketEnd < updated.size() && depth > 0; ++bracketEnd)
            {
                if (updated[bracketEnd] == '"')
                {
                    ++bracketEnd;
                    while (bracketEnd < updated.size())
                    {
                        if (updated[bracketEnd] == '\\') { bracketEnd += 2; continue; }
                        if (updated[bracketEnd] == '"') break;
                        ++bracketEnd;
                    }
                    continue;
                }
                if (updated[bracketEnd] == '[') ++depth;
                else if (updated[bracketEnd] == ']') --depth;
            }

            // Replace all "Title":"..." within the States array
            std::string titleKey = "\"Title\":\"";
            size_t pos = bracketStart;
            while (pos < bracketEnd)
            {
                size_t titlePos = updated.find(titleKey, pos);
                if (titlePos == std::string::npos || titlePos >= bracketEnd) break;

                size_t valueStart = titlePos + titleKey.size();
                size_t valueEnd = valueStart;
                while (valueEnd < updated.size())
                {
                    if (updated[valueEnd] == '\\') { valueEnd += 2; continue; }
                    if (updated[valueEnd] == '"') break;
                    ++valueEnd;
                }
                if (valueEnd >= updated.size()) break;

                std::string oldTitle = updated.substr(valueStart, valueEnd - valueStart);
                if (oldTitle != newTitle)
                {
                    updated.replace(valueStart, valueEnd - valueStart, newTitle);
                    int delta = (int)newTitle.size() - (int)oldTitle.size();
                    bracketEnd += delta;
                }
                pos = valueStart + newTitle.size() + 1;
            }

            std::string imageKey = "\"Image\":\"";
            pos = bracketStart;
            while (pos < bracketEnd)
            {
                size_t imagePos = updated.find(imageKey, pos);
                if (imagePos == std::string::npos || imagePos >= bracketEnd) break;

                size_t valueStart = imagePos + imageKey.size();
                size_t valueEnd = valueStart;
                while (valueEnd < updated.size())
                {
                    if (updated[valueEnd] == '\\') { valueEnd += 2; continue; }
                    if (updated[valueEnd] == '"') break;
                    ++valueEnd;
                }
                if (valueEnd >= updated.size()) break;

                size_t removeEnd = valueEnd + 1;
                if (removeEnd < updated.size() && updated[removeEnd] == ',')
                    ++removeEnd;

                updated.erase(imagePos, removeEnd - imagePos);
                bracketEnd -= (removeEnd - imagePos);
                pos = imagePos;
            }

            std::string showTitleFalse = "\"ShowTitle\":false";
            std::string showTitleTrue = "\"ShowTitle\":true";
            pos = bracketStart;
            while (pos < bracketEnd)
            {
                size_t showTitlePos = updated.find(showTitleTrue, pos);
                if (showTitlePos == std::string::npos || showTitlePos >= bracketEnd) break;
                updated.replace(showTitlePos, showTitleTrue.size(), showTitleFalse);
                int delta = (int)showTitleFalse.size() - (int)showTitleTrue.size();
                bracketEnd += delta;
                pos = showTitlePos + showTitleFalse.size();
            }

            searchPos = bracketEnd;
        }

        if (updated != content)
        {
            std::ofstream out(manifestPath, std::ios::trunc);
            if (out.is_open())
            {
                out << updated;
                anyChanged = true;
                printf("[ProfileUpdate] Updated titles in page: %ls\n",
                    entry.path().filename().c_str());
            }
        }
    }

    if (anyChanged)
    {
        printf("[ProfileUpdate] Titles changed, restarting Stream Deck...\n");

        // Kill Stream Deck (this also kills the plugin process)
        system("taskkill /f /im StreamDeck.exe >nul 2>&1");
        Sleep(3000);

        // Restart Stream Deck
        ShellExecuteW(nullptr, L"open",
            L"C:\\Program Files\\Elgato\\StreamDeck\\StreamDeck.exe",
            nullptr, nullptr, SW_HIDE);

        printf("[ProfileUpdate] Stream Deck restarted.\n");
    }
    else
    {
        printf("[ProfileUpdate] No title changes needed.\n");
    }
}

// ─── Launch / close the Elgato Stream Deck desktop application ──────────────
namespace
{
    // Resolves the Stream Deck executable path, trying the 64-bit and 32-bit
    // Program Files locations. Returns an empty string if not found.
    std::wstring ResolveStreamDeckExePath()
    {
        const wchar_t* candidates[] = {
            L"C:\\Program Files\\Elgato\\StreamDeck\\StreamDeck.exe",
            L"C:\\Program Files (x86)\\Elgato\\StreamDeck\\StreamDeck.exe",
        };
        for (const wchar_t* path : candidates)
        {
            DWORD attr = GetFileAttributesW(path);
            if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY))
                return path;
        }
        return {};
    }
}

bool IsStreamDeckAppRunning()
{
    bool running = false;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot != INVALID_HANDLE_VALUE)
    {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snapshot, &pe))
        {
            do
            {
                if (_wcsicmp(pe.szExeFile, L"StreamDeck.exe") == 0)
                {
                    running = true;
                    break;
                }
            } while (Process32NextW(snapshot, &pe));
        }
        CloseHandle(snapshot);
    }
    return running;
}

void LaunchStreamDeckApp()
{
    if (IsStreamDeckAppRunning())
    {
        printf("[StreamDeckApp] Already running — not launching again.\n");
        return;
    }

    std::wstring exePath = ResolveStreamDeckExePath();
    if (exePath.empty())
    {
        printf("[StreamDeckApp] StreamDeck.exe not found — cannot launch.\n");
        return;
    }

    HINSTANCE result = ShellExecuteW(nullptr, L"open", exePath.c_str(), nullptr, nullptr, SW_HIDE);
    if (reinterpret_cast<INT_PTR>(result) > 32)
        printf("[StreamDeckApp] Launched Stream Deck application.\n");
    else
    {
        printf("[StreamDeckApp] Failed to launch Stream Deck (code=%lld).\n", (long long)reinterpret_cast<INT_PTR>(result));
        return;
    }

    // Stream Deck ignores the SW_HIDE flag and shows its main window anyway, so
    // hide it manually: for a few seconds, enumerate the StreamDeck.exe top-level
    // windows and hide them as soon as they appear (the app keeps running in the
    // system tray).
    std::thread([]() {
        for (int i = 0; i < 40; ++i) // up to ~20s
        {
            Sleep(500);

            DWORD sdPid = 0;
            {
                HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
                if (snapshot != INVALID_HANDLE_VALUE)
                {
                    PROCESSENTRY32W pe{};
                    pe.dwSize = sizeof(pe);
                    if (Process32FirstW(snapshot, &pe))
                    {
                        do
                        {
                            if (_wcsicmp(pe.szExeFile, L"StreamDeck.exe") == 0)
                            {
                                sdPid = pe.th32ProcessID;
                                break;
                            }
                        } while (Process32NextW(snapshot, &pe));
                    }
                    CloseHandle(snapshot);
                }
            }
            if (sdPid == 0)
                continue;

            bool hidAny = false;
            std::pair<DWORD, bool*> ctx(sdPid, &hidAny);
            EnumWindows([](HWND hWnd, LPARAM lParam) -> BOOL {
                auto* ctx = reinterpret_cast<std::pair<DWORD, bool*>*>(lParam);
                DWORD winPid = 0;
                GetWindowThreadProcessId(hWnd, &winPid);
                if (winPid == ctx->first && IsWindowVisible(hWnd))
                {
                    // Only hide real top-level application windows (with a title).
                    wchar_t title[256] = {};
                    if (GetWindowTextW(hWnd, title, 256) > 0)
                    {
                        ShowWindow(hWnd, SW_HIDE);
                        *(ctx->second) = true;
                    }
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&ctx));

            if (hidAny)
            {
                printf("[StreamDeckApp] Stream Deck window hidden to tray.\n");
                break;
            }
        }
    }).detach();
}

void CloseStreamDeckApp()
{
    if (!IsStreamDeckAppRunning())
        return;

    printf("[StreamDeckApp] Closing Stream Deck application.\n");
    system("taskkill /f /im StreamDeck.exe >nul 2>&1");
}

void NotifyStreamDeckOrganList()
{
    printf("[PipeServer] NotifyStreamDeckOrganList called, pipeConnected=%d\n", (int)g_pipeConnected.load());
    if (g_pipeConnected)
    {
        std::string json = BuildOrganListJson();
        printf("[PipeServer] Sending organ list (%d bytes)\n", (int)json.size());
        PipeSend(json);
    }

    // Update profile titles on disk and restart SD (runs on background thread
    // to avoid blocking the caller while waiting for SD restart)
    std::thread([]() { UpdateStreamDeckProfileTitles(); }).detach();
}

void NotifyStreamDeckOrganState(int loadedIndex)
{
    if (g_pipeConnected)
        PipeSend(BuildStateJson(loadedIndex));
}

void NotifyStreamDeckOrganUnloaded(bool resetSwitches)
{
    // Stop watching the organ config file — the organ is being unloaded.
    StopOrganConfigWatcher();

    // Persist all in-memory switch states before the organ is unloaded
    FlushOrganSwitchStatesToDisk();

    if (!g_pipeConnected)
        return;

    if (resetSwitches)
    {
        // Reset all switch states to off in the plugin UI
        std::vector<AhlbornSwitchInfo> switches = LoadAhlbornSwitches();
        for (int i = 0; i < static_cast<int>(switches.size()); ++i)
        {
            int switchIndex = i + 1;
            PipeSend(std::string("{\"type\":\"switchState\",\"index\":") +
                     std::to_string(switchIndex) + ",\"isOn\":false}");
        }
    }

    g_altiverbUiOpen.store(false);
    g_streamDeckDspBypass.store(false);
    // Clear any church highlight so the cyan border does not persist after unload.
    NotifyStreamDeckChurchHighlight("");
    PipeSend(BuildStateJson(0));
}

void NotifyStreamDeckDspBypass(bool bypass)
{
    g_streamDeckDspBypass.store(bypass);
    if (!g_pipeConnected)
        return;
    std::string msg = std::string("{\"type\":\"dspBypass\",\"bypass\":") + (bypass ? "true" : "false") + "}";
    printf("[NotifyStreamDeckDspBypass] Sending: %s\n", msg.c_str());
    PipeSend(msg);
}

void NotifyStreamDeckAltiverbUiState(bool isOpen)
{
    if (!g_pipeConnected)
        return;
    std::string msg = std::string("{\"type\":\"altiverbUiState\",\"open\":") +
             (isOpen ? "true" : "false") + "}";
    printf("[NotifyStreamDeckAltiverbUiState] Sending: %s\n", msg.c_str());
    PipeSend(msg);
}

// Highlights (or clears) the Stream Deck button for a given church. Triggered by
// an incoming OSC /DSP_xxx/IR_Autom message that selects a church via the IR table.
// Passing an empty churchName clears the highlight.
//
// The message also carries the 0-based page index where the church button lives
// in the OrganLoaded profile, so the plugin can jump straight to that page.
// Page layout mirrors CreateStreamDeckOrganLoadedProfile: slot 0 of every page
// is the organ button, so each page holds (keysPerPage - 1) churches, listed in
// the same alphabetical order as LoadChurches().
static int ComputeChurchPageIndex(const std::string& churchName)
{
    if (churchName.empty())
        return -1;

    std::vector<ChurchInfo> churches = LoadChurches();
    int churchPos = -1;
    for (size_t i = 0; i < churches.size(); ++i)
    {
        if (_stricmp(churches[i].name.c_str(), churchName.c_str()) == 0)
        {
            churchPos = static_cast<int>(i);
            break;
        }
    }
    if (churchPos < 0)
        return -1;

    DeviceInfo device = FindFirstDevice(GetProfilesRootPath());
    int keysPerPage = GetKeysPerPage(DeviceTypeFromModel(device.model));
    if (keysPerPage < 2)
        keysPerPage = 15;
    int churchesPerPage = keysPerPage - 1;       // slot 0 is the organ button
    if (churchesPerPage < 1)
        churchesPerPage = 1;

    return churchPos / churchesPerPage;
}

void NotifyStreamDeckChurchHighlight(const std::string& churchName)
{
    if (!g_pipeConnected)
        return;
    int page = ComputeChurchPageIndex(churchName);
    std::string msg = std::string("{\"type\":\"churchHighlight\",\"church\":\"") +
             EscapeJsonString(churchName) + "\",\"page\":" + std::to_string(page) + "}";
    printf("[NotifyStreamDeckChurchHighlight] Sending: %s\n", msg.c_str());
    PipeSend(msg);
}

// Updates a DSP parameter display (LCD) on the Stream Deck with a raw value coming
// from an incoming OSC /DSP_xxx/<param> message. The plugin decides how to render it.
void NotifyStreamDeckDspValue(const std::string& dspTarget, const std::string& param, float value)
{
    if (!g_pipeConnected)
        return;
    char valueBuf[32] = {};
    snprintf(valueBuf, sizeof(valueBuf), "%.5f", value);
    std::string msg = std::string("{\"type\":\"dspValue\",\"dsp\":\"") +
             EscapeJsonString(dspTarget) + "\",\"param\":\"" +
                       EscapeJsonString(param) + "\",\"value\":" + valueBuf + "}";
             // Real-time audio meters (AUDIO_FRONT_L, AUDIO_SIDE_L, AUDIO_REAR_L, ...)
             // stream at high rate: do not echo them to the debug console.
             if (dspTarget.rfind("AUDIO_", 0) != 0)
                 printf("[NotifyStreamDeckDspValue] Sending: %s\n", msg.c_str());
             PipeSend(msg);
}

void NotifyStreamDeckSwitchState(int switchIndex, bool isOn)
{
    if (!g_pipeConnected || switchIndex <= 0)
    {
        printf("[NotifyStreamDeckSwitchState] SKIPPED index=%d pipeConnected=%d\n", switchIndex, (int)g_pipeConnected.load());
        return;
    }
    std::string msg = std::string("{\"type\":\"switchState\",\"index\":") +
             std::to_string(switchIndex) +
             ",\"isOn\":" + (isOn ? "true" : "false") + "}";
    printf("[NotifyStreamDeckSwitchState] Sending: %s\n", msg.c_str());
    PipeSend(msg);
}

void NotifyStreamDeckSwitchesForOrgan(int loadedIndex)
{
    // Ensure any freeze left over from a previous unload/restore cycle is cleared
    // before we start, so user toggle actions are not silently dropped.
    UnfreezeOrganSwitchState();

    // Refresh the CC→switch cache so MirrorHauptwerkOutputToConsole can update
    // Stream Deck in real time when Hauptwerk sends CC changes on its virtual output.
    RefreshSwitchesCache();

    if (loadedIndex <= 0)
        return;

    std::vector<InstalledOrganInfo> organs = LoadInstalledOrganInfos();
    if (loadedIndex > static_cast<int>(organs.size()))
    {
        printf("[NotifyStreamDeckSwitchesForOrgan] loadedIndex=%d exceeds organs.size()=%d, aborting\n",
            loadedIndex, (int)organs.size());
        return;
    }

    const InstalledOrganInfo& organInfo = organs[loadedIndex - 1];
    std::wstring uniqueId = organInfo.uniqueOrganId;
    if (uniqueId.empty())
        uniqueId = organInfo.id;  // fallback: use positional id when UniqueOrganID is absent
    if (uniqueId.empty())
    {
        printf("[NotifyStreamDeckSwitchesForOrgan] uniqueId empty for loadedIndex=%d, aborting\n", loadedIndex);
        return;
    }

    printf("[NotifyStreamDeckSwitchesForOrgan] loadedIndex=%d id=%S uniqueOrganId=%S -> using uniqueId=%S\n",
        loadedIndex, organInfo.id.c_str(), organInfo.uniqueOrganId.c_str(), uniqueId.c_str());

    std::vector<AhlbornSwitchInfo> switches = LoadAhlbornSwitches();
    bool restoreStatesEnabled = true;
    LoadRestoreOrganSwitchStates(restoreStatesEnabled);
    std::map<int, bool> savedStates = LoadOrganSwitchStates(uniqueId);
    std::map<int, bool> states;
    if (restoreStatesEnabled)
    {
        states = savedStates;
    }
    else
    {
        printf("[NotifyStreamDeckSwitchesForOrgan] Restore organ switch states on load is disabled in settings. Skipping UI and MIDI restore.\n");
    }

    printf("[NotifyStreamDeckSwitchesForOrgan] pipeConnected=%d savedCount=%d restoredCount=%d\n",
        (int)g_pipeConnected.load(), (int)savedStates.size(), (int)states.size());

    // Send the state first so the plugin knows an organ is loaded before
    // receiving switchState messages (which are ignored when loadedIndex == 0).
    // Use a direct state message with the known loadedIndex instead of
    // BuildStateJson() which returns loadedIndex=0 when g_isLoadingOrgan is still set.
    if (g_pipeConnected)
    {
        bool consoleConnected = (deviceState.load() == DeviceState::Connected);
        bool hauptwerkRunning = IsProcessRunningByName(L"Hauptwerk.exe");
        bool vstLink = IsVstLinkEngineForInstalledOrgan(loadedIndex);
        bool altiverbUiOpen = g_altiverbUiOpen.load();
        std::string stateMsg = "{\"type\":\"state\",\"loadedIndex\":" + std::to_string(loadedIndex) +
            ",\"vstLink\":" + std::string(vstLink ? "true" : "false") +
            ",\"altiverbUiOpen\":" + std::string(altiverbUiOpen ? "true" : "false") +
            ",\"consoleConnected\":" + std::string(consoleConnected ? "true" : "false") +
            ",\"hauptwerkRunning\":" + std::string(hauptwerkRunning ? "true" : "false") +
            ",\"loadingIndex\":0,\"loadingProgress\":0,\"loadingVisible\":false,\"biduleSplashActive\":false}";
        PipeSend(stateMsg);

        // Reset all switches to OFF first so stale ON states from the previous
        // organ are cleared before the new organ's saved states arrive.
        for (int i = 1; i <= static_cast<int>(switches.size()); ++i)
            NotifyStreamDeckSwitchState(i, false);
    }

    // Update Stream Deck UI immediately with saved states
    for (const auto& [switchIndex, isOn] : states)
    {
        printf("[NotifyStreamDeckSwitchesForOrgan] Sending switchState #%d isOn=%d pipeConnected=%d\n",
            switchIndex, (int)isOn, (int)g_pipeConnected.load());
        if (g_pipeConnected)
            NotifyStreamDeckSwitchState(switchIndex, isOn);
    }

    // Wait for Hauptwerk to complete its internal stop reset after organ load
    // before sending the CC restore messages, otherwise Hauptwerk resets them
    // immediately after we send them.
    printf("[NotifyStreamDeckSwitchesForOrgan] Waiting 2s for Hauptwerk post-load reset to complete...\n");
    Sleep(2000);

    // If restore is disabled, preserve existing saved states in memory so that
    // an unload flush does not overwrite the organ's node with an empty state.
    // If restore is enabled, write all restored states into memory.
    const std::map<int, bool>& statesToSeed = restoreStatesEnabled ? states : savedStates;
    for (const auto& [switchIndex, isOn] : statesToSeed)
    {
        if (switchIndex >= 1 && switchIndex <= static_cast<int>(switches.size()))
        {
            const AhlbornSwitchInfo& s = switches[switchIndex - 1];
            UpdateInMemorySwitchState(uniqueId, switchIndex, isOn, s.name);
        }
    }
    FreezeOrganSwitchStateForFlush();

    // Send the actual CCs to Hauptwerk to restore the physical stop states.
    for (const auto& [switchIndex, isOn] : states)
    {
        if (switchIndex >= 1 && switchIndex <= static_cast<int>(switches.size()))
        {
            const AhlbornSwitchInfo& s = switches[switchIndex - 1];
            int value = isOn ? s.valueOn : s.valueOff;
            printf("[NotifyStreamDeckSwitchesForOrgan] Restoring switch #%d ch=%d cc=%d value=%d (isOn=%d)\n",
                switchIndex, s.channel, s.controlChange, value, (int)isOn);
            SendAhlbornSwitchControlChange(s.channel, s.controlChange, value);
        }
    }

    // Unfreeze: user can now toggle stops normally. Any CC from Hauptwerk
    // that arrives after this point is a genuine user action.
    UnfreezeOrganSwitchState();
}

void NotifyStreamDeckActiveSensingState(bool enabled)
{
    if (!g_pipeConnected)
        return;
    PipeSend(std::string("{\"type\":\"activeSensingState\",\"enabled\":") +
        (enabled ? "true" : "false") + "}");
}

void SendAhlbornSwitchControlChange(int channel, int controlChange, int value)
{
    if (channel < 1 || channel > 16 || controlChange < 0 || controlChange > 127 || value < 0 || value > 127)
    {
        printf("[StreamDeck] Invalid switch CC request: ch=%d cc=%d value=%d\n", channel, controlChange, value);
        return;
    }

    DWORD status  = static_cast<DWORD>(0xB0 | ((channel - 1) & 0x0F));
    DWORD midiMsg = status | (static_cast<DWORD>(controlChange) << 8) | (static_cast<DWORD>(value) << 16);

    // Look up switch name if present in cache (channel + cc + value matching)
    std::wstring swName = FindSwitchNameForMidiCC(channel, controlChange, value);

    // 1. Send to Hauptwerk via virtual Port (A)
    bool enqueued = EnqueueMidiOutMessage(midiMsg);
    printf("[StreamDeck] Send switch CC ch=%d cc=%d value=%d: %s\n",
        channel, controlChange, value, enqueued ? "enqueued OK" : "FAILED");

    // 2. Mirror to physical console output so LED registers stay in sync
    EnsurePhysicalOutOpen();
    if (g_hPhysicalOut != nullptr)
    {
        MMRESULT res = midiOutShortMsg(g_hPhysicalOut, midiMsg);
        bool ok = (res == MMSYSERR_NOERROR);
        printf("[SwitchCC] Mirrored to console '%S': %s\n",
            g_physicalOutOpenedName.c_str(), ok ? "OK" : "FAILED");
        PushConsoleMidiMonitorEvent(L"SwitchCC", g_physicalOutOpenedName,
            channel, controlChange, value, swName, ok ? L"OK" : L"FAILED");
    }
    else
    {
        std::wstring target = LoadFixedHauptwerkOutputName();
        PushConsoleMidiMonitorEvent(L"SwitchCC", target.empty() ? L"(none)" : target,
            channel, controlChange, value, swName, L"SKIPPED (no port)");
    }
}

// ---------------------------------------------------------------------------
// MirrorHauptwerkOutputToConsole
// ---------------------------------------------------------------------------
// Called from MidiInProc when a message arrives on "Hauptwerk Virtual (B)".
// Sends the message to the physical console output so LED registers reflect
// what Hauptwerk's own virtual organ screen is doing.
// ---------------------------------------------------------------------------
void MirrorHauptwerkOutputToConsole(DWORD midiMsg)
{
    const uint8_t rawStatus = static_cast<uint8_t>(midiMsg & 0xFF);
    const int rawCh  = (rawStatus & 0x0F) + 1;
    const int rawCc  = static_cast<int>((midiMsg >> 8)  & 0xFF);
    const int rawVal = static_cast<int>((midiMsg >> 16) & 0xFF);
    const bool isCC  = ((rawStatus & 0xF0) == 0xB0);

    // Look up switch name if present in cache (channel + cc + value matching)
    std::wstring matchedSwName;
    if (isCC)
    {
        matchedSwName = FindSwitchNameForMidiCC(rawCh, rawCc, rawVal);
    }

    // 1. Mirror to physical console (LED sync)
    EnsurePhysicalOutOpen();
    if (g_hPhysicalOut != nullptr)
    {
        MMRESULT res = midiOutShortMsg(g_hPhysicalOut, midiMsg);
        bool ok = (res == MMSYSERR_NOERROR);
        // Log only non-trivial channel voice messages (skip 0xFE Active Sensing etc.)
        if (rawStatus < 0xF0)
        {
            printf("[HwMirror] ch=%d CC%d=%d -> '%S': %s\n",
                rawCh, rawCc, rawVal,
                g_physicalOutOpenedName.c_str(), ok ? "OK" : "FAILED");
            if (isCC)
            {
                PushConsoleMidiMonitorEvent(L"HwMirror", g_physicalOutOpenedName,
                    rawCh, rawCc, rawVal, matchedSwName, ok ? L"OK" : L"FAILED");
            }
        }
    }
    else
    {
        std::wstring target = LoadFixedHauptwerkOutputName();
        printf("[HwMirror] SKIPPED — g_hPhysicalOut=null, FixedHauptwerkOutput='%S'\n",
            target.c_str());
        if (rawStatus < 0xF0 && isCC)
        {
            PushConsoleMidiMonitorEvent(L"HwMirror", target.empty() ? L"(none)" : target,
                rawCh, rawCc, rawVal, matchedSwName, L"SKIPPED (no port)");
        }
    }

    // 2. Update Stream Deck switch state if the CC matches a configured switch.
    //    Guard: skip if no organ is loaded — these are Hauptwerk's unload-reset
    //    CCs and Stream Deck is already being reset by NotifyStreamDeckOrganUnloaded().
    //    Use TryEnterCriticalSection — we are in a MIDI callback, must not block.
    if (g_currentLoadedInstalledOrganIndex.load(std::memory_order_relaxed) <= 0)
        return;

    const uint8_t status = static_cast<uint8_t>(midiMsg & 0xFF);
    if ((status & 0xF0) == 0xB0) // Control Change only
    {
        const int ch  = (status & 0x0F) + 1;
        const int cc  = static_cast<int>((midiMsg >> 8)  & 0xFF);
        const int val = static_cast<int>((midiMsg >> 16) & 0xFF);

        EnsureSwitchesCacheLock();
        if (TryEnterCriticalSection(&g_switchesCacheLock))
        {
            for (int i = 0; i < static_cast<int>(g_cachedSwitches.size()); ++i)
            {
                const AhlbornSwitchInfo& sw = g_cachedSwitches[i];
                if (sw.channel == ch && sw.controlChange == cc)
                {
                    // Full three-way match: channel + cc + data value.
                    // val >= 64 → ON,  must match <d> (sw.valueOn)
                    // val <  64 → OFF, must match <e> (sw.valueOff)
                    bool isOn;
                    if (val >= 64)
                    {
                        if (sw.valueOn != val) continue; // not this switch
                        isOn = true;
                    }
                    else
                    {
                        if (sw.valueOff != val) continue; // not this switch
                        isOn = false;
                    }
                    std::wstring organId = g_cachedOrganUniqueId;
                    std::wstring swName  = sw.name;
                    LeaveCriticalSection(&g_switchesCacheLock);
                    printf("[HwMirror] Matched switch index=%d name='%S' ch=%d cc=%d val=%d isOn=%d\n",
                        i + 1, swName.c_str(), ch, cc, val, (int)isOn);
                    // Update Stream Deck UI
                    NotifyStreamDeckSwitchState(i + 1, isOn);
                    // Persist in-memory state so FlushOrganSwitchStatesToDisk()
                    // saves the correct value on organ unload.
                    UpdateInMemorySwitchState(organId, i + 1, isOn, swName);
                    return;
                }
            }
            LeaveCriticalSection(&g_switchesCacheLock);
        }
    }
}
