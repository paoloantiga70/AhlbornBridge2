// AhlbornBridgeSD.exe  —  Native Stream Deck plugin for AhlbornBridge
//
// Launched by Stream Deck with:
//   --port <port> --pluginUUID <uuid> --registerEvent <event> --info <json>
//
// Connects:
//   1. WebSocket to Stream Deck (ws://127.0.0.1:<port>)
//   2. Named pipe to AhlbornBridge (\\.\pipe\AhlbornBridge)
//
// Proxies organ list, state changes, button presses between the two.

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sstream>
#include <vector>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <share.h>
#include <cmath>
#include "PluginVersion.h"

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "ws2_32.lib")

static const int PI_HTTP_PORT = 28781;

// ─── File logger

static FILE* g_logFile = nullptr;
static std::wstring g_logPath;
static std::mutex g_logMutex;
constexpr long kLogMaxBytes = 5L * 1024 * 1024;  // rotate to .old at 5 MB

static void LogOpen()
{
    g_logFile = _wfsopen(g_logPath.c_str(), L"a", _SH_DENYNO);
    if (g_logFile) setvbuf(g_logFile, NULL, _IOLBF, 4096);
}

static void LogInit()
{
    wchar_t tmpPath[MAX_PATH];
    GetTempPathW(MAX_PATH, tmpPath);
    g_logPath = std::wstring(tmpPath) + L"AhlbornBridgeSD.log";
    LogOpen();
}

static void Log(const char* fmt, ...)
{
    std::lock_guard<std::mutex> ll(g_logMutex);
    if (!g_logFile) return;
    if (ftell(g_logFile) >= kLogMaxBytes)
    {
        fclose(g_logFile);
        std::wstring oldPath = g_logPath + L".old";
        MoveFileExW(g_logPath.c_str(), oldPath.c_str(), MOVEFILE_REPLACE_EXISTING);
        LogOpen();
        if (!g_logFile) return;
    }
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(g_logFile, "%02d:%02d:%02d.%03d  ",
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_logFile, fmt, ap);
    va_end(ap);
    fprintf(g_logFile, "\n");
    fflush(g_logFile);
}

// ─── Globals ────────────────────────────────────────────────────────────

static int         g_port = 0;
static std::string g_pluginUUID;
static std::string g_registerEvent;

static HINTERNET   g_hSession = nullptr;
static HINTERNET   g_hConnect = nullptr;
static HINTERNET   g_hRequest = nullptr;
static HINTERNET   g_hWebSocket = nullptr;
static std::mutex  g_wsMutex;

static HANDLE      g_pipe = INVALID_HANDLE_VALUE;
static std::mutex  g_pipeMutex;
static std::atomic<bool> g_pipeConnected{ false };

static std::atomic<bool> g_running{ true };

static std::mutex  g_deviceMutex;
static std::string g_currentDeviceId;
// SDK device type per device id (from deviceDidConnect). 13 = Stream Deck +XL.
static std::map<std::string, int> g_deviceTypeById;
static const int kDeviceTypePlusXL = 13;

// Stream Deck profile (packaged in the plugin) activated when an organ is loaded.
static const char* kOrganLoadedProfile = "OrganLoaded";
static const char* kBaseProfile = "AhlbornBridge";

// Pending profile switch requested before the device id was known.
// hasPending=true means a switch is queued; pendingProfile is the target
// profile name ("" means return to the previous profile).
static std::mutex  g_pendingProfileMutex;
static bool        g_pendingProfileSwitch = false;
static std::string g_pendingProfileName;

// Track visible buttons for both actions
struct ButtonInfo
{
    std::string context;
    std::string action;
    int organIndex = 0;
    bool currentOrgan = false;  // true => button tracks whatever organ is loaded now
    std::string organName;
    int switchIndex = 0;
    bool switchIsOn = false;
    std::string thumbnail;       // IR church thumbnail filename (action com.ahlbornbridge.ir)
    std::string meterChannel;    // OSC target for the level meter (action com.ahlbornbridge.levelmeter)
    std::string device;          // Stream Deck device id (from willAppear)
    int col = -1;                // key coordinates on the device (from willAppear)
    int row = -1;
    // Cache to avoid redundant WS messages
    std::string lastSvg;
    int lastState = -1;
};
static std::mutex g_buttonsMutex;
static std::map<std::string, ButtonInfo> g_visibleButtons; // context -> info

// Current organ state
static std::mutex g_stateMutex;
static int g_loadedOrganIndex = 0;
static bool g_loadedOrganUsesVstLink = false;
static bool g_altiverbUiOpen = false;
static bool g_consoleConnected = false;
static bool g_hauptwerkRunning = false;
static bool g_biduleSplashActive = false;
// System status panel extras (from the bridge state message).
static std::string g_bridgeVersion;
// Copy of g_bridgeVersion for the logo-mode version key (leaf lock, readable
// while g_buttonsMutex is held).
static std::mutex g_logoVersionMutex;
static std::string g_logoVersion;
static bool g_midiConsoleIn = false;
static int g_midiHwFeedback = 0;   // 0 closed, 1 open/idle, 2 active
static bool g_midiVirtualB = false;
static int g_midiDisplayPort = 0;  // 0 closed, 1 open/idle, 2 active
static int g_midiBridgePort = 0;   // 0 closed, 1 open/idle, 2 active
static std::atomic<bool> g_consoleBooting{ false };  // mirrors the bridge tray-icon flashing
static std::atomic<int> g_hwWindowMode{ 0 };         // 0 none, 1 hidden, 2 visible
static std::atomic<int> g_hwStartHidden{ -1 };       // Hauptwerk start mode: -1 unknown, 0 visible, 1 hidden
static bool g_biduleRunning = false;
// Tracks the previous console-connected state to detect the power-on edge.
static bool g_prevConsoleConnected = false;
// Set when the bridge pipe (re)connects; the first state message then switches
// the Stream Deck to the AhlbornBridge (or OrganLoaded) profile.
static std::atomic<bool> g_switchProfileOnFirstState{ false };
// Audio level clipping of the loaded organ: 0 green, 1 orange, 2 red (clipping).
static std::atomic<int> g_audioClipping{ 0 };
// Last audio level (0..1) for the DSP_FRONT master meter, mapped from dB.
static std::atomic<float> g_masterLevel{ 0.0f };
static std::atomic<float> g_masterLevelDb{ -60.0f };
// Per-channel last audio level, keyed by OSC target (e.g. "AUDIO_FRONT_L").
// value.first = normalized 0..1 level, value.second = raw dB.
static std::mutex g_levelByChannelMutex;
static std::map<std::string, std::pair<float, float>> g_levelByChannel;
// Per-channel peak-hold, keyed by OSC target. Holds the maximum dB reached so a
// peak marker can be drawn on the meter once it enters the red zone. Reset to
// -60 dB when the user presses the meter key. Protected by g_levelByChannelMutex.
static std::map<std::string, float> g_peakHoldByChannel;
// Test gauge dial (Encoder) current value (0..100) keyed by action context.
static std::mutex g_gaugeMutex;
static std::map<std::string, int> g_gaugeValueByContext;
// Hauptwerk display (Stream Deck +XL encoders). Key 28 (Hauptwerk level meter)
// toggles g_hwActive; dial 5 cycles the mode; dials 0-4 show the values that
// will be received via SysEx from Hauptwerk's Display Port (B).
enum HwDisplayMode { HW_MODE_AUDIO = 0, HW_MODE_PITCH = 1, HW_MODE_PLAYER = 2, HW_MODE_EQ = 3, HW_MODE_PRESET = 4 };
constexpr int kHwModeCount = 5;
// Main mode selected by the level meter keys 28-31.
enum HwMainMode { MAIN_HAUPTWERK = 0, MAIN_DSP_FRONT = 1, MAIN_DSP_SIDE = 2, MAIN_DSP_REAR = 3 };
enum DspSubMode { DSP_SUB_AUDIO = 0, DSP_SUB_REVERB = 1, DSP_SUB_EQ = 2 };
static std::atomic<int> g_hwMain{ MAIN_HAUPTWERK };
static std::atomic<int> g_hwMode{ HW_MODE_AUDIO };          // Hauptwerk sub-mode
static std::atomic<int> g_dspSub[3]{ DSP_SUB_AUDIO, DSP_SUB_AUDIO, DSP_SUB_AUDIO }; // per DSP
// Values of the DSP AUDIO sub-mode, one per DSP (0 = FRONT, 1 = SIDE, 2 = REAR).
struct DspAudioValues
{
    bool  masterInKnown = false;
    float masterInDb = -144.0f;   // Master IN Level, -144..+24 dB
};
static DspAudioValues g_dspAudio[3];
// Values of the DSP REVERB sub-mode, one per DSP.
struct DspReverbValues
{
    bool  timeKnown = false;
    float timePct = 100.0f;       // Reverb Time, 1..150 %
};
static DspReverbValues g_dspReverb[3];
// Long press on DSP meter keys (29-31) toggles the plugin UI.
constexpr ULONGLONG kLongPressMs = 600;
static std::mutex g_keyDownTimeMutex;
static std::map<std::string, ULONGLONG> g_keyDownTimeByContext;
static bool g_dspUiOpen[3] = { false, false, false };

// Altiverb Reverb Time: OSC 0..1 -> 1..150 % (two linear segments, measured).
static float RvrbTimeToPct(float x)
{
    if (x <= 0.0f) return 1.0f;
    if (x >= 1.0f) return 150.0f;
    if (x <= 0.5f) return 1.0f + 158.0f * x;
    return 80.0f + 140.0f * (x - 0.5f);
}

static float RvrbTimePctToValue(float pct)
{
    if (pct <= 1.0f)   return 0.0f;
    if (pct >= 150.0f) return 1.0f;
    if (pct <= 80.0f)  return (pct - 1.0f) / 158.0f;
    return 0.5f + (pct - 80.0f) / 140.0f;
}

static int DspTargetToIndex(const std::string& dsp)
{
    if (dsp == "DSP_FRONT") return 0;
    if (dsp == "DSP_SIDE")  return 1;
    if (dsp == "DSP_REAR")  return 2;
    return -1;
}

static const char* DspIndexToTarget(int i)
{
    static const char* names[3] = { "DSP_FRONT", "DSP_SIDE", "DSP_REAR" };
    return (i >= 0 && i < 3) ? names[i] : "DSP_FRONT";
}

// Inverse of the bridge's MstInLvl mapping: dB -> Bidule fader value 0..1.
static float MstInLvlDbToValue(float db)
{
    if (db <= -144.0f) return 0.0f;
    if (db >= 24.0f)   return 1.0f;
    if (db <= -12.0f)  return (1.0f - cbrtf((-12.0f - db) / 132.0f)) / 4.0f;
    if (db <= 0.0f)    return 0.5f + db / 48.0f;
    if (db <= 6.0f)    return 0.5f + db / 24.0f;
    return 0.75f + (db - 6.0f) / 72.0f;
}

// Dial steps for Master IN Level: 1 dB from +24 to -24, then coarser to -144.
static const std::vector<float>& MstInLvlLadder()
{
    static std::vector<float> ladder = [] {
        std::vector<float> v = { -144, -120, -96, -80, -70, -60, -50, -45, -40, -36, -33, -30, -27 };
        for (int d = -24; d <= 24; ++d) v.push_back(static_cast<float>(d));
        return v;
    }();
    return ladder;
}

static int MeterLabelToMain(const std::string& label)
{
    if (label == "HAUPTWERK") return MAIN_HAUPTWERK;
    if (label == "FRONT")     return MAIN_DSP_FRONT;
    if (label == "SIDE")      return MAIN_DSP_SIDE;
    if (label == "REAR")      return MAIN_DSP_REAR;
    return -1;
}

// True when the Hauptwerk main mode is active with the given sub-mode.
static bool HwSubActive(int sub)
{
    return g_hwMain.load() == MAIN_HAUPTWERK && g_hwMode.load() == sub;
}
struct HwAudioValues
{
    int masterVolume = 0;   // 0..100
    int masterDb = 0;       // tenths of dB, -240..+240
    int front = 0;          // 0..100 %
    int side = 0;           // 0..100 %
    int rear = 0;           // 0..100 %
};
static std::mutex g_hwDisplayMutex;
static HwAudioValues g_hwAudio;
// Set when a new master-volume SysEx arrived; the dial resyncs its CC from it.
static bool g_hwMasterSysexPending = true;
static std::map<std::string, int> g_hwDisplayIndexByContext;  // context -> 0..5
// Front amplitude (Bidule /GAIN_FRONT/Amplitude): linear gain 0..2, dB = 20*log10(x).
static float g_frontAmp = 1.0f;
static constexpr float kFrontAmpMax = 3.16228f;  // +10 dB
// Front gain (Bidule /GAIN_FRONT/Gain): 0..1 linear = -30..+30 dB (0.5 = 0 dB).
static constexpr float kFrontGainMinDb = -30.0f;
static constexpr float kFrontGainMaxDb = 30.0f;
static inline float FrontGainDbToValue(float db) { return (db - kFrontGainMinDb) / (kFrontGainMaxDb - kFrontGainMinDb); }
static inline float FrontGainValueToDb(float v) { return kFrontGainMinDb + v * (kFrontGainMaxDb - kFrontGainMinDb); }
// /GAIN_xxx/Mode: 0 = processing, 1 = mute. Toggled by holding dials 2..4.
// Index 0 = FRONT (display 2), 1 = SIDE (display 3), 2 = REAR (display 4).
static const char* const kGainTargets[3] = { "GAIN_FRONT", "GAIN_SIDE", "GAIN_REAR" };
static const char* const kGainTitles[3] = { "FRONT", "SIDE", "REAR" };
static const char* const kGainColors[3] = { "#21b07a", "#8a7cf0", "#e5603a" };
static bool g_gainMuted[3] = { false, false, false };
// DSP_FRONT/SIDE/REAR in Bypass (organ with full release samples), reported by the
// bridge: the FRONT/SIDE/REAR meter keys show BYPASS and the church keys are disabled.
static std::atomic<bool> g_dspBypass{ false };
static ULONGLONG g_gainDialDownTick[3] = { 0, 0, 0 };
static constexpr ULONGLONG kDialHoldMs = 500;
static std::atomic<unsigned> g_gainPressGen[3];
static std::atomic<bool> g_gainHoldFired[3];
static bool g_gainDbKnown[3] = { false, false, false };
static float g_gainDb[3] = { 0.0f, 0.0f, 0.0f };
static int GainIndexFromTarget(const std::string& t)
{
    for (int i = 0; i < 3; ++i) if (t == kGainTargets[i]) return i;
    return -1;
}
// Hauptwerk EQ sub-mode: one 7-band + output graphic EQ per speaker group on
// displays 0..2 (FRONT, SIDE, REAR). Bidule nodes EQ_FRONT/EQ_SIDE/EQ_REAR,
// parameters EQA0..EQA6 and OGainA, OSC 0..1 linear = -12..+12 dB.
// Values, selection and edit flags are protected by g_hwDisplayMutex.
constexpr int kEqBands = 8;
constexpr float kEqMinDb = -12.0f;
constexpr float kEqMaxDb = 12.0f;
constexpr ULONGLONG kEqEchoGuardMs = 400;
static const char* const kEqTargets[3] = { "EQ_FRONT", "EQ_SIDE", "EQ_REAR" };
static const char* const kEqParams[kEqBands] = { "EQA0", "EQA1", "EQA2", "EQA3", "EQA4", "EQA5", "EQA6", "OGainA" };
static const char* const kEqLabels[kEqBands] = { "64", "150", "350", "1K", "2K", "6K", "12K", "OUT" };
static const char* const kEqFreqText[kEqBands] = { "64 Hz", "150 Hz", "350 Hz", "1 kHz", "2 kHz", "6 kHz", "12 kHz", "OUTPUT" };
struct EqValues
{
    bool known[kEqBands] = {};
    float db[kEqBands] = {};
    ULONGLONG sentTick[kEqBands] = {};   // last local change; older echoes are ignored
};
static EqValues g_eq[3];
static int g_eqSel[3] = { 0, 0, 0 };
static bool g_eqEdit[3] = { false, false, false };
static int g_eqLast = 0;                  // EQ shown in detail on display 3
static ULONGLONG g_eqDialDownTick[3] = { 0, 0, 0 };
static std::atomic<unsigned> g_eqPressGen[3];
static std::atomic<bool> g_eqHoldFired[3];
// An EQ dial (0..2) held this long outside edit mode resets that whole EQ.
constexpr ULONGLONG kEqResetHoldMs = 1000;
// Plugin window of each EQ (/EQ_xxx/Open_UI), toggled by the display 3 dial.
static bool g_eqUiOpen[3] = { false, false, false };
// PRESET page (organ loaded): a dial 0..4 held this long switches to the
// selected preset (Hauptwerk unloads and reloads the organ).
constexpr ULONGLONG kPresetSwitchHoldMs = 1000;
static std::atomic<unsigned> g_presetPressGen{ 0 };
static std::atomic<bool> g_presetHoldFired{ false };
static std::atomic<bool> g_presetDialDown{ false };
// Organ whose preset switch is in progress (0 = none) and when it was sent.
static std::atomic<int> g_presetSwitchOrgan{ 0 };
static std::atomic<ULONGLONG> g_presetSwitchTick{ 0 };
constexpr ULONGLONG kPresetSwitchGuardMs = 120000;
static int EqIndexFromTarget(const std::string& t)
{
    for (int i = 0; i < 3; ++i) if (t == kEqTargets[i]) return i;
    return -1;
}
static int EqBandFromParam(const std::string& p)
{
    for (int i = 0; i < kEqBands; ++i) if (p == kEqParams[i]) return i;
    return -1;
}
static inline float EqDbToValue(float db) { return (db - kEqMinDb) / (kEqMaxDb - kEqMinDb); }
static inline float EqValueToDb(float v) { return kEqMinDb + v * (kEqMaxDb - kEqMinDb); }
// Makes ei the EQ in use (caller holds g_hwDisplayMutex): only that EQ shows the
// slider selection, the other two leave edit mode.
static void ActivateEqLocked(int ei)
{
    for (int i = 0; i < 3; ++i)
        if (i != ei) g_eqEdit[i] = false;
    g_eqLast = ei;
}
// Last time the dial/press sent /GAIN_FRONT/Amplitude; feedback arriving
// shortly after is our own linear value echoed back, not dB, so ignore it.
static ULONGLONG g_frontAmpLastSendTick = 0;
// stays visible even after clipping clears, so the user notices it after
// playing. Cleared when the user presses the organ key.
static std::mutex g_clipLatchMutex;
static std::set<int> g_clipLatchedOrgans;
static std::atomic<bool> g_activeSensingEnabledState{ true };

// Organ and switch lists from AhlbornBridge
struct OrganEntry
{
    int index;
    std::string name;
};
struct SwitchEntry
{
    int index = 0;
    std::string name;
    int channel = 1;
    int cc = 0;
    int valueOn = 127;
    int valueOff = 0;
    bool momentary = false;
};
static std::mutex g_organsMutex;
static std::vector<OrganEntry> g_organs;
// True once the bridge has sent the organ list on the current pipe connection:
// from then on an organ index missing from g_organs is a removed organ.
static std::atomic<bool> g_organListReceived{ false };
static std::mutex g_switchesMutex;
static std::vector<SwitchEntry> g_switches;

// Organ/preset panel on the AhlbornBridge XL dials (Hauptwerk ready, no organ
// loaded): the organ chosen with a short key press (default: the last organ
// loaded) and its Hauptwerk cache presets. Rotating a dial browses the presets,
// pressing it loads the organ with the selected preset.
// g_presetPanelMutex is a leaf lock: never take another lock while holding it.
struct PresetEntry
{
    int number = 0;
    std::string name;
};
static std::mutex g_presetPanelMutex;
static int g_panelOrganIndex = 0;        // organ picked by the user (0 = last organ loaded)
static int g_lastOrganIndex = 0;         // last organ loaded, from the bridge state
static int g_presetsOrganIndex = 0;      // organ that g_presets belongs to
static int g_presetsCurrent = 0;         // preset in use for that organ
static std::vector<PresetEntry> g_presets;
static int g_presetSelPos = -1;          // browsed position in g_presets (-1 = preset in use)
static std::string g_presetPanelNote;    // transient message ("LOADING...", errors)
static bool g_presetPanelNoteError = false;
static ULONGLONG g_presetPanelNoteTick = 0;
static int g_presetsRequestedFor = 0;
static ULONGLONG g_presetsRequestTick = 0;
static std::atomic<unsigned> g_presetSelGen{ 0 };
constexpr ULONGLONG kPresetSelTimeoutMs = 10000;
constexpr ULONGLONG kPresetNoteMs = 8000;
// Drum animation of the preset strip (dials 3-5): the shown position slides
// from g_presetAnimFrom to the browsed position in kPresetAnimMs.
static double g_presetAnimFrom = -1.0;   // < 0 = no animation
static ULONGLONG g_presetAnimStart = 0;
static std::atomic<unsigned> g_presetAnimGen{ 0 };
constexpr ULONGLONG kPresetAnimMs = 450;
constexpr DWORD kPresetAnimFrameMs = 33;

// Remember switch ON/OFF state mirrored from bridge authoritative messages.
static std::mutex g_switchStateMutex;
static std::map<int, bool> g_currentSwitchStateByIndex;
static std::atomic<bool> g_freezeSwitchStateDuringUnload{ false };

static void PipeSend(const std::string& json);
static void SendDspReverbTime(int di, float pct);
static void UpdateAllButtons();

// Background images (base64-encoded PNG data, loaded at startup)
static std::string g_bgImageOff;
static std::string g_bgImageOn;

// Delayed refresh after willAppear burst (profile load)
static std::atomic<ULONGLONG> g_lastWillAppearTick{0};
static std::atomic<bool> g_refreshPending{false};

// Organ loading progress (real from host when available, simulated fallback)
static std::mutex g_loadingMutex;
static std::map<int, int> g_loadingProgressByOrgan;
static std::map<int, ULONGLONG> g_requestByOrgan;
static std::atomic<bool> g_loadingWorkerRunning{ false };
static std::atomic<bool> g_requestWorkerRunning{ false };
static std::atomic<bool> g_clipBlinkWorkerRunning{ false };
static std::atomic<int> g_realLoadingIndex{ 0 };
static std::atomic<int> g_realLoadingProgress{ -1 };
static std::atomic<bool> g_realLoadingVisible{ false };
static std::atomic<ULONGLONG> g_realLoadingLastTick{ 0 };
// The bridge is reloading a newly installed organ once to apply its configuration.
static std::atomic<bool> g_configPatchReloadActive{ false };
static bool IsOrganLoading(int organIndex, int* progressOut = nullptr);
static bool IsOrganRequesting(int organIndex);
static void StartOrganLoadingProgress(int organIndex);
static void CompleteOrganLoadingProgress(int organIndex);
static void StartOrganRequest(int organIndex);
static void StopOrganRequest(int organIndex);
static void ClearOrganRequests();

// Hold detection for loaded-organ button action (short press unload, long press toggle Bidule window)
struct KeyHoldInfo
{
    ULONGLONG downTick = 0;
    int organIndex = 0;
    bool longTriggered = false;
    ULONGLONG holdMs = 1000;
    bool holdAction = true;   // false: the key has no hold action (and no hold visual)
};
static std::mutex g_keyDownMutex;
static std::map<std::string, KeyHoldInfo> g_keyDownTickByContext;

// Hold time required on an organ key to unload the organ (organs load from the dial only).
constexpr ULONGLONG kOrganHoldMs = 1000;
// Shorter hold time on the key of the organ being loaded to cancel the load.
constexpr ULONGLONG kCancelLoadHoldMs = 600;

// Organ whose unload was just requested by a hold. Its key shows "UNLOADING"
// until the bridge reports it unloaded (or the timeout expires).
constexpr ULONGLONG kUnloadPendingTimeoutMs = 15000;
static std::atomic<int> g_unloadPendingIndex{ 0 };
static std::atomic<ULONGLONG> g_unloadPendingTick{ 0 };

// Organ whose loading was just cancelled by a hold. Its key shows
// "CANCELLING" until the bridge reports the load gone (or the timeout expires).
constexpr ULONGLONG kCancelPendingTimeoutMs = 5000;
static std::atomic<int> g_cancelPendingIndex{ 0 };
static std::atomic<ULONGLONG> g_cancelPendingTick{ 0 };

// Returns the hold progress (0..100, in 5% steps) of the given organ while one
// of its keys is held down and has not fired yet, or -1 when it is not being
// held. Keyed by organ (not by key) so the same organ's key on every connected
// device mirrors the feedback.
static int GetOrganHoldProgress(int organIndex)
{
    if (organIndex <= 0)
        return -1;
    std::lock_guard<std::mutex> kl(g_keyDownMutex);
    int best = -1;
    for (const auto& [ctx, hold] : g_keyDownTickByContext)
    {
        if (hold.organIndex != organIndex || hold.longTriggered || !hold.holdAction)
            continue;
        ULONGLONG held = GetTickCount64() - hold.downTick;
        const ULONGLONG holdMs = hold.holdMs > 0 ? hold.holdMs : kOrganHoldMs;
        int pct = static_cast<int>((held * 100ULL) / holdMs);
        if (pct > 100) pct = 100;
        pct = (pct / 5) * 5;
        if (pct > best) best = pct;
    }
    return best;
}

static bool IsUnloadPending(int organIndex)
{
    return organIndex > 0 && g_unloadPendingIndex.load() == organIndex &&
           (GetTickCount64() - g_unloadPendingTick.load()) < kUnloadPendingTimeoutMs;
}

static bool IsCancelPending(int organIndex)
{
    return organIndex > 0 && g_cancelPendingIndex.load() == organIndex &&
           (GetTickCount64() - g_cancelPendingTick.load()) < kCancelPendingTimeoutMs;
}

// ─── Simple JSON helpers ────────────────────────────────────────────────

static std::string JsonExtractString(const std::string& json, const std::string& key)
{
    std::string search = "\"" + key + "\":\"";
    size_t pos = json.find(search);
    if (pos == std::string::npos) return "";
    pos += search.size();
    size_t end = json.find('"', pos);
    if (end == std::string::npos) return "";
    return json.substr(pos, end - pos);
}

static int JsonExtractInt(const std::string& json, const std::string& key)
{
    std::string search = "\"" + key + "\":";
    size_t pos = json.find(search);
    if (pos == std::string::npos) return 0;
    pos += search.size();
    return atoi(json.c_str() + pos);
}

static float JsonExtractFloat(const std::string& json, const std::string& key, float defaultValue = 0.0f)
{
    std::string search = "\"" + key + "\":";
    size_t pos = json.find(search);
    if (pos == std::string::npos) return defaultValue;
    pos += search.size();
    return static_cast<float>(atof(json.c_str() + pos));
}

static bool JsonExtractBool(const std::string& json, const std::string& key, bool defaultValue = false)
{
    std::string search = "\"" + key + "\":";
    size_t pos = json.find(search);
    if (pos == std::string::npos)
    {
        search = "\"" + key + "\"";
        pos = json.find(search);
        if (pos == std::string::npos)
            return defaultValue;
        pos += search.size();
        while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
        if (pos >= json.size() || json[pos] != ':')
            return defaultValue;
        ++pos;
    }
    else
    {
        pos += search.size();
    }

    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    if (pos >= json.size())
        return defaultValue;

    if (json.compare(pos, 4, "true") == 0) return true;
    if (json.compare(pos, 5, "false") == 0) return false;
    if (json[pos] == '1') return true;
    if (json[pos] == '0') return false;

    return defaultValue;
}

static std::string JsonExtractObject(const std::string& json, const std::string& key)
{
    std::string search = "\"" + key + "\":";
    size_t pos = json.find(search);
    if (pos == std::string::npos) return "";
    pos += search.size();
    // Skip whitespace
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    if (pos >= json.size()) return "";

    char open = json[pos];
    char close = (open == '{') ? '}' : (open == '[') ? ']' : 0;
    if (close == 0) return "";

    int depth = 1;
    size_t start = pos;
    ++pos;
    while (pos < json.size() && depth > 0)
    {
        if (json[pos] == open) ++depth;
        else if (json[pos] == close) --depth;
        else if (json[pos] == '"')
        {
            ++pos;
            while (pos < json.size() && json[pos] != '"')
            {
                if (json[pos] == '\\') ++pos;
                ++pos;
            }
        }
        ++pos;
    }
    return json.substr(start, pos - start);
}

static std::string EscapeJson(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s)
    {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out += c;
    }
    return out;
}

// ─── WebSocket send ─────────────────────────────────────────────────────

static bool WsSend(const std::string& json)
{
    std::lock_guard<std::mutex> lk(g_wsMutex);
    if (!g_hWebSocket) { Log("[WS] Send: no websocket handle"); return false; }
    DWORD err = WinHttpWebSocketSend(g_hWebSocket,
        WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
        (PVOID)json.c_str(), (DWORD)json.size());
    if (err != NO_ERROR)
    {
        Log("[WS] Send FAILED: %lu  json=%s", err, json.c_str());
        return false;
    }
    return true;
}

// ─── SD API commands

static void SdSetTitle(const std::string& context, const std::string& title, int state = -1)
{
    std::string json = "{\"event\":\"setTitle\",\"context\":\"" + context +
        "\",\"payload\":{\"title\":\"" + EscapeJson(title) + "\",\"target\":0";
    if (state >= 0)
        json += ",\"state\":" + std::to_string(state);
    json += "}}";
    WsSend(json);
}

static void SdSetState(const std::string& context, int state)
{
    std::string json = "{\"event\":\"setState\",\"context\":\"" + context +
        "\",\"payload\":{\"state\":" + std::to_string(state) + "}}";
    WsSend(json);
}

static void SdSendToPropertyInspector(const std::string& context, const std::string& action, const std::string& payloadJson)
{
    std::string json = "{\"event\":\"sendToPropertyInspector\",\"context\":\"" + context +
        "\",\"action\":\"" + action + "\",\"payload\":" + payloadJson + "}";
    WsSend(json);
}

static void SdSetSettings(const std::string& context, const std::string& settingsJson)
{
    std::string json = "{\"event\":\"setSettings\",\"context\":\"" + context +
        "\",\"payload\":" + settingsJson + "}";
    WsSend(json);
}

static void SdGetSettings(const std::string& context)
{
    std::string json = "{\"event\":\"getSettings\",\"context\":\"" + context + "\"}";
    WsSend(json);
}

static bool SdSwitchToProfileOnDevice(const std::string& profileName, const std::string& deviceId, int page)
{
    // Stream Deck +XL uses its own bundled "<name> XL" profile (9x4 layout).
    std::string name = profileName;
    {
        std::lock_guard<std::mutex> dl(g_deviceMutex);
        auto it = g_deviceTypeById.find(deviceId);
        if (it != g_deviceTypeById.end() && it->second == kDeviceTypePlusXL)
            name += " XL";
    }

    // The optional "page" field (Stream Deck SDK) selects which page of a
    // multi-page profile to show. Omitted when page < 0.
    std::string payload = "{\"profile\":\"" + EscapeJson(name) + "\"";
    if (page >= 0)
        payload += ",\"page\":" + std::to_string(page);
    payload += "}";

    std::string json = "{\"event\":\"switchToProfile\",\"context\":\"" + g_pluginUUID +
        "\",\"device\":\"" + deviceId +
        "\",\"payload\":" + payload + "}";
    Log("[SD] SdSwitchToProfile: device=%s profile=%s page=%d", deviceId.c_str(), name.c_str(), page);
    return WsSend(json);
}

static bool SdSwitchToProfile(const std::string& profileName, const std::string& explicitDeviceId = "", int page = -1)
{
    std::vector<std::string> deviceIds;
    if (!explicitDeviceId.empty())
        deviceIds.push_back(explicitDeviceId);
    else
    {
        std::lock_guard<std::mutex> dl(g_deviceMutex);
        for (const auto& [id, type] : g_deviceTypeById)
            deviceIds.push_back(id);
        if (deviceIds.empty() && !g_currentDeviceId.empty())
            deviceIds.push_back(g_currentDeviceId);
    }

    if (deviceIds.empty())
    {
        // Device not known yet (pipe state can arrive before willAppear).
        // Queue the switch so it is retried once a device id is available.
        {
            std::lock_guard<std::mutex> pl(g_pendingProfileMutex);
            g_pendingProfileSwitch = true;
            g_pendingProfileName = profileName;
        }
        Log("[SD] SdSwitchToProfile deferred: deviceId unknown, queued profile='%s'", profileName.c_str());
        return false;
    }

    bool ok = true;
    for (const auto& id : deviceIds)
        ok = SdSwitchToProfileOnDevice(profileName, id, page) && ok;
    return ok;
}

static std::string BuildOrgansPayload()
{
    std::lock_guard<std::mutex> lk(g_organsMutex);
    std::string json = "{\"connected\":";
    json += g_pipeConnected.load() ? "true" : "false";
    json += ",\"organs\":[";
    for (size_t i = 0; i < g_organs.size(); ++i)
    {
        if (i > 0) json += ",";
        json += "{\"index\":" + std::to_string(g_organs[i].index) +
            ",\"name\":\"" + EscapeJson(g_organs[i].name) + "\"}";
    }
    json += "]}";
    return json;
}

static std::string BuildSwitchesPayload()
{
    std::lock_guard<std::mutex> lk(g_switchesMutex);
    std::string json = "{\"connected\":";
    json += g_pipeConnected.load() ? "true" : "false";
    json += ",\"switches\":[";
    for (size_t i = 0; i < g_switches.size(); ++i)
    {
        if (i > 0) json += ",";
        json += "{\"index\":" + std::to_string(g_switches[i].index) +
            ",\"name\":\"" + EscapeJson(g_switches[i].name) + "\"" +
            ",\"channel\":" + std::to_string(g_switches[i].channel) +
            ",\"cc\":" + std::to_string(g_switches[i].cc) +
            ",\"valueOn\":" + std::to_string(g_switches[i].valueOn) +
            ",\"valueOff\":" + std::to_string(g_switches[i].valueOff) + "}";
    }
    json += "]}";
    return json;
}

// Forward declarations (defined below)
static std::string Base64Encode(const std::string& input);
static void UpdateAllButtons();

// ─── Background image loading ───────────────────────────────────────────

static std::wstring GetPluginDir()
{
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(NULL, path, MAX_PATH);
    std::wstring dir(path);
    size_t pos = dir.find_last_of(L"\\/");
    if (pos != std::wstring::npos)
        dir.resize(pos + 1);
    return dir;
}

static std::string LoadFileAsBase64(const std::wstring& filePath)
{
    HANDLE hFile = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, 0, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return "";
    DWORD size = GetFileSize(hFile, nullptr);
    if (size == 0 || size == INVALID_FILE_SIZE)
    {
        CloseHandle(hFile);
        return "";
    }
    std::string data(size, '\0');
    DWORD bytesRead = 0;
    ReadFile(hFile, &data[0], size, &bytesRead, nullptr);
    CloseHandle(hFile);
    if (bytesRead != size) return "";
    return Base64Encode(data);
}

static void LoadBackgroundImages()
{
    std::wstring dir = GetPluginDir() + L"images\\";
    g_bgImageOff = LoadFileAsBase64(dir + L"organ-off.png");
    g_bgImageOn  = LoadFileAsBase64(dir + L"organ-on.png");
    Log("[Images] Background images: off=%s on=%s",
        g_bgImageOff.empty() ? "not found" : "loaded",
        g_bgImageOn.empty() ? "not found" : "loaded");
}

// ─── XML/SVG helpers ────────────────────────────────────────────────────

static std::string XmlEscape(const std::string& s)
{
    // Non-ASCII UTF-8 sequences are emitted as numeric character references so
    // the SVG stays pure ASCII (Stream Deck fails to render raw UTF-8, e.g. "Müller").
    std::string out;
    out.reserve(s.size() + 16);
    for (size_t i = 0; i < s.size(); ++i)
    {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= 0x80)
        {
            int extra = (c >= 0xF0) ? 3 : (c >= 0xE0) ? 2 : (c >= 0xC0) ? 1 : -1;
            if (extra < 0 || i + extra >= s.size()) continue;  // invalid / truncated byte
            unsigned int cp = c & (0x3F >> extra);
            for (int k = 1; k <= extra; ++k)
                cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
            i += extra;
            char buf[16];
            snprintf(buf, sizeof(buf), "&#x%X;", cp);
            out += buf;
            continue;
        }
        switch (c) {
        case '&':  out += "&amp;"; break;
        case '<':  out += "&lt;"; break;
        case '>':  out += "&gt;"; break;
        case '\'': out += "&apos;"; break;
        case '"':  out += "&quot;"; break;
        default:   out += static_cast<char>(c);
        }
    }
    return out;
}

static std::vector<std::string> WrapTitleLines(const std::string& text, int maxChars = 12, int maxLines = 4)
{
    std::vector<std::string> lines;
    std::string current;
    std::string word;

    auto flushWord = [&]()
    {
        if (word.empty())
            return;

        if (current.empty())
        {
            current = word;
        }
        else if ((int)(current.size() + 1 + word.size()) <= maxChars)
        {
            current += ' ';
            current += word;
        }
        else
        {
            lines.push_back(current);
            current = word;
        }

        word.clear();
    };

    for (size_t i = 0; i <= text.size(); ++i)
    {
        char c = (i < text.size()) ? text[i] : '\0';
        if (c == ' ' || c == '\0')
        {
            flushWord();
            if ((int)lines.size() >= maxLines)
                break;
        }
        else
        {
            word += c;
        }
    }

    if (!current.empty() && (int)lines.size() < maxLines)
        lines.push_back(current);

    if (lines.empty())
        lines.push_back(text.empty() ? std::string("Empty") : text.substr(0, maxChars));

    if ((int)lines.size() > maxLines)
        lines.resize(maxLines);

    if ((int)lines.size() == maxLines && (int)text.size() > (maxChars * maxLines))
    {
        std::string& last = lines.back();
        if ((int)last.size() > maxChars - 1)
            last.resize(maxChars - 1);
        last += "…";
    }

    return lines;
}

static std::string BuildSwitchButtonSvg(const std::string& title, bool isOn, int midiChannel)
{
    const bool isEmpty = (title == "Empty");
    const bool isOffline = (title == "Disconnected.");

    // Per-channel accent colours
    // ch1=PEDALE: blue  ch2=G.O.: gold  ch3=RECIT.: green  other: grey
    struct ChAccent { const char* hi; const char* lo; const char* bodyOn; const char* bodyOff; const char* insetOn; const char* insetOff; const char* badgeOn; const char* textOn; const char* shadowOn; };
    ChAccent accent;
    if      (midiChannel == 1) accent = { "#4a9eff", "#1a4a8a", "#c8e0ff", "#2f343a", "#a8ccf5", "#3a4048", "#1a3a6a", "#ddeeff", "#90b8e0" }; // blue
    else if (midiChannel == 2) accent = { "#d4b86a", "#5a4720", "#f2e8c9", "#2f343a", "#e6d8a8", "#3a4048", "#5a4720", "#ffe08a", "#c9bb90" }; // gold (original)
    else if (midiChannel == 3) accent = { "#39d353", "#123c1f", "#d4f5da", "#2f343a", "#b8ecbf", "#3a4048", "#0f3d18", "#c8f5d0", "#80cc90" }; // green
    else                       accent = { "#8b949e", "#2a2f36", "#e0e4e8", "#2f343a", "#c8cdd2", "#3a4048", "#20262d", "#c9d1d9", "#606870" }; // grey

    std::string accentHi  = isOffline ? "#ff4d4f" : accent.hi;
    std::string accentLo  = isOffline ? "#4f1012" : accent.lo;

    std::string outerBorder    = isOffline ? "#ff4d4f" : accentHi;
    std::string bodyFill       = isOffline ? "#351012" : isOn ? accent.bodyOn  : accent.bodyOff;
    std::string bodyInset      = isOffline ? "#4f1012" : isOn ? accent.insetOn : accent.insetOff;
    std::string badgeFill      = isOffline ? "#4f1012" : isOn ? accent.badgeOn : "#20262d";
    std::string badgeStroke    = isOffline ? "#ff4d4f" : accentHi;
    std::string badgeText      = isOffline ? "OFFLINE" : (midiChannel == 1 ? "PEDALE" : midiChannel == 2 ? "G.O." : midiChannel == 3 ? "RECIT." : "SWITCH");
    std::string badgeTextColor = isOffline ? "#ffd6d6" : isOn ? accent.textOn : "#c9d1d9";
    std::string titleColor     = isOffline ? "#ffd6d6" : isOn ? accent.bodyOff : "#f0f6fc";
    std::string titleShadow    = isOn ? accent.shadowOn : "#111111";
    std::string ledFill        = isOffline ? "#ff4d4f" : isOn ? accentHi : "#5a6169";
    std::string ledStroke      = isOffline ? "#ffd6d6" : isOn ? accent.textOn : "#c9d1d9";

    std::string svg = "<svg width='144' height='144' xmlns='http://www.w3.org/2000/svg'>";
    svg += "<rect width='144' height='144' rx='14' fill='#0f1115'/>";
    svg += "<rect x='4' y='4' width='136' height='136' rx='12' fill='" + bodyFill + "' stroke='" + outerBorder + "' stroke-width='3'/>";
    svg += "<rect x='10' y='10' width='124' height='124' rx='10' fill='" + bodyInset + "' opacity='0.75'/>";
    svg += "<rect x='14' y='12' width='116' height='24' rx='8' fill='" + badgeFill + "' stroke='" + badgeStroke + "' stroke-width='1.5'/>";
    svg += "<text x='72' y='29' font-family='Arial' font-size='12' fill='" + badgeTextColor + "' text-anchor='middle' font-weight='bold' letter-spacing='1'>" + badgeText + "</text>";

    std::string titleForRender = isOffline ? "" : title;
    if (!titleForRender.empty())
    {
        auto lines = WrapTitleLines(titleForRender, 11, 4);
        int fontSize = (int)lines.size() >= 4 ? 15 : (int)lines.size() == 3 ? 17 : 19;
        int lineHeight = fontSize + 4;
        int totalHeight = (int)lines.size() * lineHeight;
        int startY = 58 - (totalHeight / 2) + fontSize;
        for (int i = 0; i < (int)lines.size(); ++i)
        {
            int y = startY + i * lineHeight;
            svg += "<text x='72' y='" + std::to_string(y + 1) + "' font-family='Arial' font-size='" + std::to_string(fontSize) + "' fill='" + titleShadow + "' text-anchor='middle' font-weight='bold'>" + XmlEscape(lines[i]) + "</text>";
            svg += "<text x='72' y='" + std::to_string(y) + "' font-family='Arial' font-size='" + std::to_string(fontSize) + "' fill='" + titleColor + "' text-anchor='middle' font-weight='bold'>" + XmlEscape(lines[i]) + "</text>";
        }
    }

    svg += "<rect x='26' y='116' width='92' height='16' rx='8' fill='#11161c' stroke='" + outerBorder + "' stroke-width='1'/>";
    svg += "<circle cx='42' cy='124' r='6' fill='" + ledFill + "' stroke='" + ledStroke + "' stroke-width='1.8'/>";
    svg += "<text x='78' y='129' font-family='Arial' font-size='12' fill='" + badgeTextColor + "' text-anchor='middle' font-weight='bold'>" + std::string(isOn ? "ON" : isOffline ? "OFF" : "OFF") + "</text>";
    svg += "</svg>";
    return svg;
}

// Build an SVG image for the Console Power (Active Sensing toggle) button
static std::string BuildConsolePowerButtonSvg(const std::string& title, bool isOn)
{
    const bool isOffline = (title == "Disconnected.");

    std::string outerBorder   = isOffline ? "#ff4d4f" : isOn ? "#39d353" : "#8b949e";
    std::string bodyFill      = isOffline ? "#351012" : isOn ? "#0b2e12" : "#1a1f26";
    std::string bodyInset     = isOffline ? "#4f1012" : isOn ? "#0f3d18" : "#2a3040";
    std::string badgeFill     = isOffline ? "#4f1012" : isOn ? "#123c1f" : "#20262d";
    std::string badgeStroke   = isOffline ? "#ff4d4f" : isOn ? "#39d353" : "#8b949e";
    std::string badgeTextCol  = isOffline ? "#ffd6d6" : isOn ? "#85e89d" : "#c9d1d9";
    std::string titleColor    = isOffline ? "#ffd6d6" : isOn ? "#e6f4e9" : "#c9d1d9";
    std::string ledFill       = isOffline ? "#ff4d4f" : isOn ? "#39d353" : "#5a6169";
    std::string ledStroke     = isOffline ? "#ffd6d6" : isOn ? "#c8f5d0" : "#c9d1d9";
    std::string onOffText     = isOffline ? "---" : isOn ? "ON" : "OFF";
    std::string onOffColor    = isOffline ? "#ffd6d6" : isOn ? "#85e89d" : "#c9d1d9";

    std::string svg = "<svg width='144' height='144' xmlns='http://www.w3.org/2000/svg'>";
    svg += "<rect width='144' height='144' rx='14' fill='#0f1115'/>";
    svg += "<rect x='4' y='4' width='136' height='136' rx='12' fill='" + bodyFill + "' stroke='" + outerBorder + "' stroke-width='3'/>";
    svg += "<rect x='10' y='10' width='124' height='124' rx='10' fill='" + bodyInset + "' opacity='0.65'/>";
    svg += "<rect x='14' y='12' width='116' height='24' rx='8' fill='" + badgeFill + "' stroke='" + badgeStroke + "' stroke-width='1.5'/>";
    svg += "<text x='72' y='29' font-family='Arial' font-size='10' fill='" + badgeTextCol + "' text-anchor='middle' font-weight='bold' letter-spacing='1'>CONSOLE</text>";

    // Title
    if (!isOffline && !title.empty())
    {
        auto lines = WrapTitleLines(title, 11, 2);
        int fontSize = 18;
        int lineHeight = fontSize + 4;
        int totalHeight = (int)lines.size() * lineHeight;
        int startY = 72 - (totalHeight / 2) + fontSize;
        for (int i = 0; i < (int)lines.size(); ++i)
        {
            int y = startY + i * lineHeight;
            svg += "<text x='72' y='" + std::to_string(y) + "' font-family='Arial' font-size='" + std::to_string(fontSize) + "' fill='" + titleColor + "' text-anchor='middle' font-weight='bold'>" + XmlEscape(lines[i]) + "</text>";
        }
    }

    // ON/OFF indicator bar
    svg += "<rect x='26' y='103' width='92' height='22' rx='11' fill='#11161c' stroke='" + outerBorder + "' stroke-width='1.5'/>";
    svg += "<circle cx='44' cy='114' r='7' fill='" + ledFill + "' stroke='" + ledStroke + "' stroke-width='2'/>";
    svg += "<text x='82' y='119' font-family='Arial' font-size='14' fill='" + onOffColor + "' text-anchor='middle' font-weight='bold'>" + onOffText + "</text>";

    svg += "</svg>";
    return svg;
}

// Maps an OSC meter channel target (e.g. "AUDIO_FRONT_L") to a short label
// shown on the meter button (e.g. "FRONT").
static std::string MeterChannelLabel(const std::string& channel)
{
    if (channel.find("SIDE") != std::string::npos)      return "SIDE";
    if (channel.find("REAR") != std::string::npos)      return "REAR";
    if (channel.find("HAUPTWERK") != std::string::npos) return "HAUPTWERK";
    if (channel.find("FRONT") != std::string::npos)     return "FRONT";
    return "LEVEL";
}

// Build an SVG image for a horizontal audio level (VU) meter button.
// 'level' is a normalized 0.0-1.0 value (already mapped from dB). 'dB' is the raw
// decibel value used for the readout label. 'label' is the channel caption shown
// at the top of the key. The bar fills left-to-right with a green -> yellow ->
// red color scheme and a clipping indicator near full scale.
static std::string BuildLevelMeterSvg(float level, float dB, const std::string& label = "LEVEL", float peakDb = -60.0f)
{
    if (level < 0.0f) level = 0.0f;
    if (level > 1.0f) level = 1.0f;

    // Geometry of the horizontal bar track (within the 144x144 key).
    const int trackX = 14;
    const int trackY = 72;
    const int trackW = 116;
    const int trackH = 26;

    int fillW = static_cast<int>(trackW * level + 0.5f);
    if (fillW < 0) fillW = 0;
    if (fillW > trackW) fillW = trackW;

    // A level at/near the floor means "no signal yet" (idle look).
    const bool idle = (dB <= -59.5f);

    // Fill color follows the dB level, matching Hauptwerk's meter thresholds:
    //   green  : below -5 dB
    //   orange : -5 dB .. -3 dB
    //   red    : above -3 dB (up to +6 dB)
    std::string fillColor = "#21c25a";      // green
    if (dB >= -3.0f)      fillColor = "#e53935"; // red
    else if (dB >= -5.0f) fillColor = "#f2c744"; // orange

    char dbBuf[32] = {};
    if (idle)
        snprintf(dbBuf, sizeof(dbBuf), "-- dB");
    else
        snprintf(dbBuf, sizeof(dbBuf), "%.1f dB", dB);

    // The Hauptwerk meter acts as a selector for the +XL displays: when active
    // its caption and border turn green, like a loaded organ key.
    const int labelMain = MeterLabelToMain(label);
    const bool hwSelected = (labelMain >= 0) && (labelMain == g_hwMain.load());
    // DSP meters (FRONT/SIDE/REAR) while the DSPs are in Bypass.
    const bool bypass = labelMain > MAIN_HAUPTWERK && g_dspBypass.load();
    const std::string borderColor = hwSelected ? "#39d353" : (bypass ? "#f2a33a" : "#2a2f37");
    const std::string borderWidth = hwSelected ? "6" : (bypass ? "4" : "3");
    const std::string labelColor = hwSelected ? "#39d353" : (bypass ? "#f2a33a" : "#e6edf3");
    const std::string bgColor = hwSelected ? "#18301f" : (bypass ? "#2a2110" : "#161a20");

    std::string svg = "<svg width='144' height='144' xmlns='http://www.w3.org/2000/svg'>";
    svg += "<rect width='144' height='144' rx='14' fill='#0f1115'/>";
    svg += "<rect x='4' y='4' width='136' height='136' rx='12' fill='" + bgColor + "' stroke='" + borderColor + "' stroke-width='" + borderWidth + "'/>";
    // Small action-type tag so the key is identifiable even with no signal
    // (BYPASS while the DSPs are bypassed).
    if (bypass)
    {
        svg += "<rect x='36' y='12' width='72' height='20' rx='10' fill='#f2a33a'/>";
        svg += "<text x='72' y='26' font-family='Arial' font-size='12' fill='#1a1206' text-anchor='middle' font-weight='bold' letter-spacing='1.5'>BYPASS</text>";
    }
    else
    {
        svg += "<rect x='40' y='14' width='64' height='17' rx='8' fill='#1d2630' stroke='#30475e' stroke-width='1'/>";
        svg += "<text x='72' y='26' font-family='Arial' font-size='10' fill='#6ab0ff' text-anchor='middle' font-weight='bold' letter-spacing='1.5'>AUDIO VU</text>";
    }
    // Channel name badge (prominent).
    svg += "<text x='72' y='52' font-family='Arial' font-size='18' fill='" + labelColor + "' text-anchor='middle' font-weight='bold' letter-spacing='1'>" + XmlEscape(label) + "</text>";
    // Track background
    svg += "<rect x='" + std::to_string(trackX) + "' y='" + std::to_string(trackY) +
           "' width='" + std::to_string(trackW) + "' height='" + std::to_string(trackH) +
           "' rx='6' fill='#11161c' stroke='#2a2f37' stroke-width='1.5'/>";
    // Scale tick marks at the -5 dB (orange) and -3 dB (red) thresholds.
    for (float frac : { (-5.0f + 60.0f) / 66.0f, (-3.0f + 60.0f) / 66.0f })
    {
        int tx = trackX + static_cast<int>(trackW * frac + 0.5f);
        svg += "<rect x='" + std::to_string(tx) + "' y='" + std::to_string(trackY - 3) +
               "' width='1' height='" + std::to_string(trackH + 6) + "' fill='#3a4350'/>";
    }
    // Filled portion
    if (fillW > 0 && !idle)
    {
        svg += "<rect x='" + std::to_string(trackX) + "' y='" + std::to_string(trackY) +
               "' width='" + std::to_string(fillW) + "' height='" + std::to_string(trackH) +
               "' rx='6' fill='" + fillColor + "'/>";
    }
    // Clip marker at the right edge
    std::string clipColor = (!idle && level >= 0.98f) ? "#ff5252" : "#3a3f47";
    svg += "<rect x='" + std::to_string(trackX + trackW - 3) + "' y='" + std::to_string(trackY - 2) +
           "' width='4' height='" + std::to_string(trackH + 4) + "' rx='2' fill='" + clipColor + "'/>";
    // Peak-hold marker: once the peak has reached the red zone (>= -3 dB) leave a
    // persistent vertical marker at the highest level reached. Cleared on key press.
    if (peakDb >= -3.0f)
    {
        float peakFrac = (peakDb + 60.0f) / 66.0f;
        if (peakFrac < 0.0f) peakFrac = 0.0f;
        if (peakFrac > 1.0f) peakFrac = 1.0f;
        int px = trackX + static_cast<int>(trackW * peakFrac + 0.5f);
        if (px > trackX + trackW - 3) px = trackX + trackW - 3;
        svg += "<rect x='" + std::to_string(px) + "' y='" + std::to_string(trackY - 3) +
               "' width='3' height='" + std::to_string(trackH + 6) + "' rx='1' fill='#e53935'/>";
    }
    // dB readout
    std::string dbColor = idle ? "#6b7480" : "#e6edf3";
    svg += "<text x='72' y='124' font-family='Arial' font-size='18' fill='" + dbColor + "' text-anchor='middle' font-weight='bold'>" +
           XmlEscape(dbBuf) + "</text>";
    svg += "</svg>";
    return svg;
}

// Build an SVG image for a button with improved visual states and title layout
static std::string BuildButtonSvg(const std::string& title, bool loaded, bool vstLink, bool consoleConnected, bool hauptwerkRunning,
                                  bool loadingActive = false, int loadingProgress = 0, bool requestActive = false, bool requestBlinkOn = true,
                                  bool altiverbUiOpen = false, int audioClipping = 0, bool clipBlinkOn = false, bool clipLatched = false,
                                  int holdProgress = -1, bool unloadPending = false, bool panelSelected = false)
{
    const bool isEmpty = (title == "Empty");
    const bool isOffline = (title == "Disconnected.");
    const bool isRequest = requestActive && !loadingActive && !loaded && !isEmpty && !isOffline;
    const bool isLoading = loadingActive && !isEmpty && !isOffline;
    const bool isReady = !loaded && !isEmpty && !isOffline && !isLoading && !isRequest;
    const bool isVstLinkLoaded = loaded && vstLink;
    const bool isAltiverbActive = isVstLinkLoaded && altiverbUiOpen;
    const bool isReadyYellow = isReady && hauptwerkRunning;
    const bool isConnectedIdle = isReady && !hauptwerkRunning;

    std::string frameColor = isRequest ? (requestBlinkOn ? "#ffd33d" : "#9a8530") : isLoading ? "#ffd33d" : isAltiverbActive ? "#00e5ff" : isVstLinkLoaded ? "#a371f7" : loaded ? "#39d353" : isOffline ? "#ff4d4f" : isEmpty ? "#7d8590" : isConnectedIdle && consoleConnected ? "#ff7b72" : isConnectedIdle ? "#9aa4b2" : isReadyYellow ? "#ffd33d" : "#58a6ff";
    std::string outerBorderColor = isRequest ? (requestBlinkOn ? (consoleConnected ? "#ff4d4f" : "#ffd33d") : "#7d8590") : isLoading && consoleConnected ? "#ff4d4f" : isLoading ? "#ffd33d" : isAltiverbActive ? "#00e5ff" : loaded ? "#39d353" : isOffline ? "#ff4d4f" : isEmpty ? "#7d8590" : isConnectedIdle && consoleConnected ? "#ff4d4f" : isConnectedIdle ? "#7d8590" : isReadyYellow && consoleConnected ? "#ff4d4f" : isReadyYellow ? "#ffd33d" : "#58a6ff";
    std::string badgeBorderColor = ((loaded || isConnectedIdle) && consoleConnected) ? "#ff4d4f" : outerBorderColor;
    std::string badgeText = isRequest ? "REQUEST" : isLoading ? (g_configPatchReloadActive.load() ? "CONFIGURING" : "LOADING") : isAltiverbActive ? "ALTIVERB" : isVstLinkLoaded ? "VST LINK" : loaded ? "LOADED" : isOffline ? "OFFLINE" : isEmpty ? "EMPTY" : "READY";
    std::string badgeFill = isRequest ? (requestBlinkOn ? "#4a3b0a" : "#30363d") : isLoading ? "#4a3b0a" : isAltiverbActive ? "#003b46" : isVstLinkLoaded ? "#2f1a47" : loaded ? "#123c1f" : isOffline ? "#4f1012" : isEmpty ? "#30363d" : isConnectedIdle ? "#2d333b" : isReadyYellow ? "#4a3b0a" : "#0d2d4f";
    std::string titleColor = isOffline ? "#ffd6d6" : (isEmpty || isConnectedIdle) ? "#d0d7de" : "#ffffff";
    std::string shadowColor = "#000000";
    if (loadingProgress < 0) loadingProgress = 0;
    if (loadingProgress > 100) loadingProgress = 100;

    // Hold feedback: while an organ key is held down, mark the pressed key and
    // show how much of the hold time has elapsed before the load/unload/cancel
    // fires (green = load, orange = unload or cancel loading). After an unload
    // or cancel fires, keep the key marked as UNLOADING/CANCELLING until the
    // bridge confirms it. Red is reserved for offline, console-connected
    // borders and audio clipping.
    const bool isHold = holdProgress >= 0 && !isEmpty && !isOffline && !isRequest;
    const bool isUnloading = !isHold && unloadPending && loaded;
    const bool isCancelling = !isHold && unloadPending && isLoading;
    const bool isHoldVisual = isHold || isUnloading || isCancelling;
    const std::string holdAccent = (loaded || isLoading) ? "#ff9b1f" : "#39d353";
    if (isHoldVisual)
    {
        frameColor = holdAccent;
        outerBorderColor = isHold ? "#ffffff" : holdAccent;
        badgeBorderColor = holdAccent;
        badgeText = isUnloading ? "UNLOADING" : isCancelling ? "CANCELLING" : isLoading ? "HOLD: CANCEL" : loaded ? "HOLD: UNLOAD" : "HOLD: LOAD";
        badgeFill = "#0f1115";
        titleColor = "#ffffff";
        shadowColor = "#000000";
    }
    else if (isLoading)
    {
        titleColor = "#ffffff";
        shadowColor = "#000000";
    }
    // Hold and loading share the same visual: the key fills from the bottom.
    const bool isFillVisual = isHoldVisual || isLoading;
    // Organ shown on the XL organ/preset panel: same READY colours, SELECTED badge
    // and an amber inner ring.
    const bool isPanelSelected = panelSelected && isReadyYellow && !isHoldVisual;
    if (isPanelSelected)
    {
        badgeText = "SELECTED";
        frameColor = "#ffffff";
        badgeFill = "#8a6d00";
    }

    // State palette: accent colour (same meaning as the borders) and the background
    // gradient tinted with it.
    struct KeyPalette { const char* accent; const char* top; const char* bottom; };
    const KeyPalette pal =
        isLoading || isRequest ? KeyPalette{ "#ffd33d", "#5a470c", "#171204" } :
        isAltiverbActive       ? KeyPalette{ "#00e5ff", "#00505e", "#00161a" } :
        isVstLinkLoaded        ? KeyPalette{ "#a371f7", "#45277a", "#120a21" } :
        loaded                 ? KeyPalette{ "#39d353", "#17692f", "#061b0c" } :
        isOffline              ? KeyPalette{ "#ff4d4f", "#561719", "#170506" } :
        isEmpty                ? KeyPalette{ "#7d8590", "#2a3038", "#101317" } :
        isConnectedIdle        ? KeyPalette{ "#9aa4b2", "#343d49", "#111419" } :
        isPanelSelected        ? KeyPalette{ "#f2c230", "#7a5f0a", "#1f1803" } :
        isReadyYellow          ? KeyPalette{ "#ffd33d", "#54430b", "#161104" } :
                                 KeyPalette{ "#58a6ff", "#1a4373", "#08131f" };
    const bool dimState = isEmpty || isOffline || isConnectedIdle;

    // Active states get a solid badge in the accent colour with dark text.
    std::string badgeTextColor = frameColor;
    if (isPanelSelected)
    {
        badgeFill = "#ffd33d";
        badgeTextColor = "#2b2200";
    }
    else if (isReadyYellow && !isHoldVisual && !isRequest && !isLoading)
    {
        // Organs not selected on the panel: same yellow, dimmed as if switched off.
        badgeFill = "#3d3209";
        badgeTextColor = "#a08a2e";
    }
    else if (!isHoldVisual && !dimState && !(isRequest && !requestBlinkOn))
    {
        badgeFill = pal.accent;
        badgeTextColor = "#10130f";
    }

    std::string svg = "<svg width='144' height='144' xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink'>";
    svg += std::string("<defs><linearGradient id='kbg' x1='0' y1='0' x2='0' y2='1'>") +
           "<stop offset='0' stop-color='" + pal.top + "'/><stop offset='1' stop-color='" + pal.bottom + "'/></linearGradient>"
           "<linearGradient id='ksheen' x1='0' y1='0' x2='0' y2='1'>"
           "<stop offset='0' stop-color='#ffffff' stop-opacity='0.16'/><stop offset='1' stop-color='#ffffff' stop-opacity='0'/></linearGradient></defs>";
    svg += "<rect width='144' height='144' rx='14' fill='#0f1115'/>";
    svg += "<rect x='4' y='4' width='136' height='136' rx='12' fill='url(#kbg)'/>";

    // Organ pipe motif along the bottom (front of a case: tallest pipe in the middle).
    {
        static const int kPipeHeights[9] = { 20, 27, 34, 41, 48, 41, 34, 27, 20 };
        const char* pipeOpacity = dimState ? "0.10" : "0.24";
        for (int i = 0; i < 9; ++i)
        {
            const int cx = 20 + i * 13;
            const int h = kPipeHeights[i];
            const int top = 134 - h;
            svg += "<rect x='" + std::to_string(cx - 4) + "' y='" + std::to_string(top) + "' width='9' height='" + std::to_string(h) +
                   "' rx='2' fill='" + pal.accent + "' fill-opacity='" + pipeOpacity + "'/>";
            // Pipe mouth.
            svg += "<rect x='" + std::to_string(cx - 3) + "' y='" + std::to_string(top + h * 2 / 3) +
                   "' width='7' height='3' fill='#000000' fill-opacity='0.35'/>";
        }
    }
    svg += "<rect x='4' y='4' width='136' height='64' rx='12' fill='url(#ksheen)'/>";

    if (isFillVisual)
    {
        // Darken the key, then fill it from the bottom with the hold or the
        // organ loading progress.
        int pct = isHold ? (holdProgress > 100 ? 100 : holdProgress) : (isUnloading || isCancelling) ? 100 : loadingProgress;
        int fillHeight = (130 * pct) / 100;
        const std::string fillColor = isHoldVisual ? holdAccent : "#ffd33d";
        svg += "<rect x='4' y='4' width='136' height='136' rx='12' fill='#000000' fill-opacity='0.5'/>";
        if (fillHeight > 0)
            svg += "<rect x='7' y='" + std::to_string(137 - fillHeight) + "' width='130' height='" + std::to_string(fillHeight) +
                   "' fill='" + fillColor + "' fill-opacity='" + (isHoldVisual ? "0.55" : "0.45") + "'/>";
    }

    svg += "<rect x='4' y='4' width='136' height='136' rx='12' fill='none' stroke='" + outerBorderColor + "' stroke-width='" + (isHoldVisual ? "6" : "3") + "'/>";
    if (isPanelSelected)
        svg += "<rect x='9' y='9' width='126' height='126' rx='9' fill='none' stroke='#f2c230' stroke-width='4'/>";
    svg += "<rect x='14' y='12' width='116' height='24' rx='8' fill='" + badgeFill + "' stroke='" + badgeBorderColor + "' stroke-width='" + (badgeBorderColor == "#ff4d4f" && badgeFill != "#0f1115" ? "2.5" : "1.5") + "'/>";
    svg += "<text x='72' y='29' font-family='Arial' font-size='12' fill='" + badgeTextColor + "' text-anchor='middle' font-weight='bold' letter-spacing='" + (isHold ? "0" : "1") + "'>" + badgeText + "</text>";
    if (isLoading)
    {
        // Large loading percentage in the bottom-left corner.
        std::string pctText = std::to_string(loadingProgress) + "%";
        svg += "<text x='15' y='135' font-family='Arial' font-size='20' fill='#000000' font-weight='bold'>" + pctText + "</text>";
        svg += "<text x='14' y='134' font-family='Arial' font-size='20' fill='#ffffff' font-weight='bold'>" + pctText + "</text>";

        if (!isHoldVisual)
        {
            // Hint: hold this key to cancel the load.
            svg += "<rect x='78' y='114' width='58' height='22' rx='6' fill='#0f1115' fill-opacity='0.8' stroke='#ff9b1f' stroke-width='1.5'/>";
            svg += "<text x='84' y='130' font-family='Arial' font-size='12' fill='#ff9b1f' font-weight='bold'>HOLD</text>";
            svg += "<path d='M118 120 L128 130 M128 120 L118 130' stroke='#ff9b1f' stroke-width='2.5' stroke-linecap='round'/>";
        }
    }

    std::string titleForRender = isOffline ? "" : title;
    if (!titleForRender.empty())
    {
        auto lines = WrapTitleLines(titleForRender, 12, 4);
        int fontSize = (int)lines.size() >= 4 ? 16 : (int)lines.size() == 3 ? 18 : 20;
        int lineHeight = fontSize + 4;
        int totalHeight = (int)lines.size() * lineHeight;
        int startY = 78 - (totalHeight / 2) + fontSize;

        // Soft dark band behind the name so it stays readable over the pipes. The
        // fill visual already darkens the whole key, so it is skipped there.
        if (!isFillVisual && !lines.empty())
            svg += "<rect x='10' y='" + std::to_string(startY - fontSize - 2) + "' width='124' height='" + std::to_string(totalHeight + 6) +
                   "' rx='8' fill='#000000' fill-opacity='0.30'/>";

        for (int i = 0; i < (int)lines.size(); ++i)
        {
            int y = startY + i * lineHeight;
            svg += "<text x='72' y='" + std::to_string(y + 1) + "' font-family='Arial' font-size='" + std::to_string(fontSize) + "' fill='" + shadowColor + "' text-anchor='middle' font-weight='bold'>" + XmlEscape(lines[i]) + "</text>";
            svg += "<text x='72' y='" + std::to_string(y) + "' font-family='Arial' font-size='" + std::to_string(fontSize) + "' fill='" + titleColor + "' text-anchor='middle' font-weight='bold'>" + XmlEscape(lines[i]) + "</text>";
        }
    }

    // Audio clipping indicator (bottom-right corner, shown only on a clip):
    // when the loaded organ reports a red clip level (AudioLevelClipping == 2),
    // blink a red marker to warn the user that the organ volume is set too high
    // (audio distortion). Orange (1) shows a steady warning tint. A latched
    // clip (clipLatched) keeps a persistent red marker visible after clipping
    // clears, until the user acknowledges it.
    if (loaded && audioClipping >= 2)
    {
        // Red clipping: blink between bright red and dark to draw attention.
        std::string clipFill = clipBlinkOn ? "#ff1f1f" : "#5a0000";
        svg += "<circle cx='120' cy='120' r='10' fill='" + clipFill + "' stroke='#ffffff' stroke-width='2.5'/>";
    }
    else if (loaded && clipLatched)
    {
        // Persistent clip history: steady red dot with a white '!' so the user
        // notices distortion occurred during the session even after it stopped.
        svg += "<circle cx='120' cy='120' r='10' fill='#c21f1f' stroke='#ffffff' stroke-width='2.5'/>";
        svg += "<text x='120' y='125' font-family='Arial' font-size='14' fill='#ffffff' text-anchor='middle' font-weight='bold'>!</text>";
    }
    else if (loaded && audioClipping == 1)
    {
        // Orange near-clip warning: steady.
        svg += "<circle cx='120' cy='120' r='10' fill='#ff9b1f' stroke='#ffe0b3' stroke-width='2'/>";
    }

    svg += "</svg>";
    return svg;
}

static std::string Base64Encode(const std::string& input)
{
    static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((input.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i < input.size()) {
        size_t remaining = input.size() - i;
        uint32_t a = (uint8_t)input[i++];
        uint32_t b = (remaining > 1) ? (uint8_t)input[i++] : 0;
        uint32_t c = (remaining > 2) ? (uint8_t)input[i++] : 0;
        uint32_t triple = (a << 16) | (b << 8) | c;
        out += table[(triple >> 18) & 0x3F];
        out += table[(triple >> 12) & 0x3F];
        out += (remaining > 1) ? table[(triple >> 6) & 0x3F] : '=';
        out += (remaining > 2) ? table[triple & 0x3F] : '=';
    }
    return out;
}

static void SdSetImage(const std::string& context, const std::string& svg, int state = -1)
{
    std::string b64 = Base64Encode(svg);
    std::string payload = "data:image/svg+xml;base64," + b64;
    std::string json = "{\"event\":\"setImage\",\"context\":\"" + context +
        "\",\"payload\":{\"image\":\"" + payload + "\",\"target\":0";
    if (state >= 0)
        json += ",\"state\":" + std::to_string(state);
    json += "}}";
    WsSend(json);
}

// Sends a raw PNG (base64, no SVG wrapper) as the key image.
static void SdSetImagePng(const std::string& context, const std::string& pngBase64, int state = -1)
{
    std::string payload = "data:image/png;base64," + pngBase64;
    std::string json = "{\"event\":\"setImage\",\"context\":\"" + context +
        "\",\"payload\":{\"image\":\"" + payload + "\",\"target\":0";
    if (state >= 0)
        json += ",\"state\":" + std::to_string(state);
    json += "}}";
    WsSend(json);
}

// Sends a feedback update to an Encoder (Stream Deck +) touch display. The
// 'svg' is pushed into the layout's "canvas" pixmap item.
static void SdSetFeedback(const std::string& context, const std::string& svg)
{
    std::string b64 = Base64Encode(svg);
    std::string payload = "data:image/svg+xml;base64," + b64;
    std::string json = "{\"event\":\"setFeedback\",\"context\":\"" + context +
        "\",\"payload\":{\"canvas\":\"" + payload + "\"}}";
    WsSend(json);
}

// Builds a 200x100 SVG semicircular gauge for an encoder display. The arc
// sweeps 270 degrees, from 135 deg (lower-left) clockwise to 45 deg
// (lower-right), with the filled portion proportional to value/100.
static std::string BuildGaugeSvg(int value)
{
    if (value < 0)   value = 0;
    if (value > 100) value = 100;

    const double cx = 100.0, cy = 52.0, r = 38.0;
    const double startDeg = 135.0;        // lower-left
    const double sweepDeg = 270.0;        // clockwise span
    const double pi = 3.14159265358979323846;

    // Polar helper: angle measured clockwise from the +X axis, SVG y grows down.
    auto pointAt = [&](double deg) {
        double rad = deg * pi / 180.0;
        double x = cx + r * std::cos(rad);
        double y = cy + r * std::sin(rad);
        char buf[64];
        snprintf(buf, sizeof(buf), "%.2f %.2f", x, y);
        return std::string(buf);
    };

    double endDeg    = startDeg + sweepDeg;              // full track end (405)
    double valDeg    = startDeg + sweepDeg * (value / 100.0);

    // Track (full) and value arcs. Sweep flag = 1 (clockwise), large-arc > 180.
    std::string track = "M " + pointAt(startDeg) + " A " +
        std::to_string((int)r) + " " + std::to_string((int)r) +
        " 0 1 1 " + pointAt(endDeg);
    std::string filled = "M " + pointAt(startDeg) + " A " +
        std::to_string((int)r) + " " + std::to_string((int)r) + " 0 " +
        ((sweepDeg * (value / 100.0) > 180.0) ? "1" : "0") + " 1 " + pointAt(valDeg);

    char valBuf[16];
    snprintf(valBuf, sizeof(valBuf), "%d", value);

    // Scale labels and tick marks at 0/25/50/75/100 so the range is readable.
    std::string ticks;
    const int marks[] = { 0, 25, 50, 75, 100 };
    for (int m : marks)
    {
        double deg = startDeg + sweepDeg * (m / 100.0);
        double rad = deg * pi / 180.0;
        double ux = std::cos(rad), uy = std::sin(rad);
        // Short tick straddling the arc.
        double t1x = cx + (r - 9.0) * ux, t1y = cy + (r - 9.0) * uy;
        double t2x = cx + (r + 9.0) * ux, t2y = cy + (r + 9.0) * uy;
        char line[128];
        snprintf(line, sizeof(line),
            "<line x1='%.2f' y1='%.2f' x2='%.2f' y2='%.2f' stroke='#6b7480' stroke-width='2'/>",
            t1x, t1y, t2x, t2y);
        ticks += line;
        // Numeric label just inside the tick so it always fits the display.
        double lx = cx + (r - 16.0) * ux, ly = cy + (r - 16.0) * uy + 4.0;
        char lbl[160];
        snprintf(lbl, sizeof(lbl),
            "<text x='%.2f' y='%.2f' font-family='Arial' font-size='12' fill='#c7ced6' text-anchor='middle'>%d</text>",
            lx, ly, m);
        ticks += lbl;
    }

    std::string svg = "<svg width='200' height='100' xmlns='http://www.w3.org/2000/svg'>";
    svg += "<rect width='200' height='100' fill='#0f1115'/>";
    svg += "<path d='" + track + "' fill='none' stroke='#2a2f37' stroke-width='12' stroke-linecap='round'/>";
    if (value > 0)
        svg += "<path d='" + filled + "' fill='none' stroke='#21c25a' stroke-width='12' stroke-linecap='round'/>";
    svg += ticks;
    svg += "<text x='100' y='62' font-family='Arial' font-size='26' fill='#e6edf3' text-anchor='middle' font-weight='bold'>" +
           std::string(valBuf) + "</text>";
    svg += "</svg>";
    return svg;
}

// Loads (and caches) a church thumbnail PNG from the plugin's IR_thumbnails folder.
static std::mutex g_irThumbMutex;
static std::map<std::string, std::string> g_irThumbCache;  // filename -> base64 PNG

// Currently highlighted church (set by an incoming "churchHighlight" pipe message).
// Empty string means no church is highlighted. Compared case-insensitively.
static std::mutex g_highlightedChurchMutex;
static std::string g_highlightedChurch;

static std::string GetChurchThumbnailBase64(const std::string& fileName)
{
    if (fileName.empty()) return "";
    {
        std::lock_guard<std::mutex> lk(g_irThumbMutex);
        auto it = g_irThumbCache.find(fileName);
        if (it != g_irThumbCache.end()) return it->second;
    }
    // Convert UTF-8 filename to wide for the Win32 file API.
    int wlen = MultiByteToWideChar(CP_UTF8, 0, fileName.c_str(), -1, nullptr, 0);
    std::wstring wname(wlen > 0 ? wlen - 1 : 0, L'\0');
    if (wlen > 0)
        MultiByteToWideChar(CP_UTF8, 0, fileName.c_str(), -1, &wname[0], wlen);
    std::wstring path = GetPluginDir() + L"IR_thumbnails\\" + wname;
    std::string b64 = LoadFileAsBase64(path);
    {
        // Log the exact path searched so missing/renamed thumbnails are diagnosable.
        int ulen = WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string upath(ulen > 0 ? ulen - 1 : 0, '\0');
        if (ulen > 0)
            WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, &upath[0], ulen, nullptr, nullptr);
        Log("[SD] IR thumbnail %s: '%s'", b64.empty() ? "MISS" : "OK", upath.c_str());
    }
    {
        std::lock_guard<std::mutex> lk(g_irThumbMutex);
        g_irThumbCache[fileName] = b64;
    }
    return b64;
}

// Builds a 144x144 SVG that shows the church thumbnail (embedded PNG) with a
// small readable caption in a translucent band at the bottom. The caption text
// is wrapped to fit the key width using an approximate character budget.
// highlighted: active church (thick border + solid caption band).
// dimmed: another church is active, so this thumbnail is darkened to make the
// active key stand out at a glance.
static std::string BuildIrButtonSvg(const std::string& pngBase64, const std::string& caption, bool highlighted = false, bool dimmed = false)
{
    const int CANVAS = 144;
    const int fontSize = 15;
    const int maxCharsPerLine = 15;  // approximate budget for 144px at this size
    const int maxLines = 3;

    // Word-wrap the caption into at most maxLines lines.
    std::vector<std::string> lines;
    {
        std::istringstream iss(caption);
        std::string word, cur;
        while (iss >> word)
        {
            if (cur.empty()) { cur = word; }
            else if ((int)(cur.size() + 1 + word.size()) <= maxCharsPerLine) { cur += " " + word; }
            else { lines.push_back(cur); cur = word; }
            if ((int)lines.size() >= maxLines) break;
        }
        if (!cur.empty() && (int)lines.size() < maxLines) lines.push_back(cur);
        // Truncate an overly long single word so it never overflows.
        for (auto& ln : lines)
            if ((int)ln.size() > maxCharsPerLine + 2)
                ln = ln.substr(0, maxCharsPerLine) + "...";
    }

    const int lineHeight = fontSize + 3;
    const int bandHeight = (int)lines.size() * lineHeight + 8;
    const int bandTop = CANVAS - bandHeight;

    std::string svg = "<svg width='144' height='144' xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink'>";
    svg += "<image x='0' y='0' width='144' height='144' preserveAspectRatio='xMidYMid slice' xlink:href='data:image/png;base64," + pngBase64 + "'/>";
    if (highlighted)
    {
        // Thick colored border with a dark inner edge so it stays visible on
        // both bright and dark thumbnails. Drawn before the caption band so
        // the solid band merges with the frame and the text is never covered.
        svg += "<rect x='5' y='5' width='134' height='134' fill='none' "
               "stroke='#00e0ff' stroke-width='10' rx='8' ry='8'/>";
        svg += "<rect x='11' y='11' width='122' height='122' fill='none' "
               "stroke='#000000' stroke-width='2' rx='5' ry='5'/>";
    }
    else if (dimmed)
    {
        svg += "<rect x='0' y='0' width='144' height='144' fill='#000000' fill-opacity='0.5'/>";
    }
    if (!lines.empty())
    {
        const char* bandFill = highlighted ? "#00e0ff" : "#000000";
        const char* bandOpacity = highlighted ? "1" : "0.6";
        const char* textFill = highlighted ? "#000000" : (dimmed ? "#a8a8a8" : "#ffffff");
        svg += "<rect x='0' y='" + std::to_string(bandTop) + "' width='144' height='" + std::to_string(bandHeight) +
               "' fill='" + bandFill + "' fill-opacity='" + bandOpacity + "'/>";
        int y = bandTop + lineHeight;
        for (size_t i = 0; i < lines.size(); ++i)
        {
            svg += "<text x='72' y='" + std::to_string(y) + "' font-family='Arial' font-size='" + std::to_string(fontSize) +
                   "' fill='" + textFill + "' text-anchor='middle' font-weight='bold'>" + XmlEscape(lines[i]) + "</text>";
            y += lineHeight;
        }
    }
    svg += "</svg>";
    return svg;
}

static bool IsOrganLoading(int organIndex, int* progressOut)
{
    int simProgress = -1;
    {
        std::lock_guard<std::mutex> lk(g_loadingMutex);
        auto it = g_loadingProgressByOrgan.find(organIndex);
        if (it != g_loadingProgressByOrgan.end())
            simProgress = it->second;
    }

    const int realIdx = g_realLoadingIndex.load();
    const int realProgress = g_realLoadingProgress.load();
    const bool realVisible = g_realLoadingVisible.load();
    const ULONGLONG realTick = g_realLoadingLastTick.load();
    const ULONGLONG now = GetTickCount64();
    if (organIndex > 0 && realIdx == organIndex && realProgress >= 0 && realVisible && (now - realTick) <= 3000)
    {
        // Real host-reported progress (authoritative, driven by Hauptwerk display
        // SysEx) takes precedence over the simulated fallback progress.
        if (progressOut)
            *progressOut = realProgress;
        return true;
    }

    if (simProgress >= 0)
    {
        if (progressOut)
            *progressOut = simProgress;
        return true;
    }

    return false;
}

static bool IsOrganRequesting(int organIndex)
{
    if (organIndex <= 0)
        return false;
    std::lock_guard<std::mutex> lk(g_loadingMutex);
    return g_requestByOrgan.find(organIndex) != g_requestByOrgan.end();
}

static void RequestBlinkThread()
{
    while (g_running)
    {
        Sleep(350);
        {
            std::lock_guard<std::mutex> lk(g_loadingMutex);
            if (g_requestByOrgan.empty())
            {
                g_requestWorkerRunning = false;
                return;
            }
        }
        UpdateAllButtons();
    }
    g_requestWorkerRunning = false;
}

// Blinks the status dot while a loaded organ reports a red audio clipping level
// (AudioLevelClipping == 2), to warn the user the volume is too high. Stops
// automatically when clipping clears or no organ is loaded.
static void ClipBlinkThread()
{
    while (g_running)
    {
        Sleep(350);
        bool active;
        {
            std::lock_guard<std::mutex> sl(g_stateMutex);
            active = (g_loadedOrganIndex > 0) && (g_audioClipping.load() >= 2);
        }
        if (!active)
        {
            g_clipBlinkWorkerRunning = false;
            UpdateAllButtons();
            return;
        }
        UpdateAllButtons();
    }
    g_clipBlinkWorkerRunning = false;
}

static void StartClipBlinkIfNeeded()
{
    bool expected = false;
    if (g_clipBlinkWorkerRunning.compare_exchange_strong(expected, true))
        std::thread(ClipBlinkThread).detach();
}

// Returns true if the given organ has a latched (unacknowledged) red clip.
static bool IsClipLatched(int organIndex)
{
    if (organIndex <= 0)
        return false;
    std::lock_guard<std::mutex> cl(g_clipLatchMutex);
    return g_clipLatchedOrgans.count(organIndex) != 0;
}

// Clears the latched red clip marker for the given organ (user acknowledgement).
static void ClearClipLatch(int organIndex)
{
    bool changed = false;
    {
        std::lock_guard<std::mutex> cl(g_clipLatchMutex);
        changed = (g_clipLatchedOrgans.erase(organIndex) != 0);
    }
    if (changed)
        UpdateAllButtons();
}

static void StartOrganRequest(int organIndex)
{
    if (organIndex <= 0)
        return;
    {
        std::lock_guard<std::mutex> lk(g_loadingMutex);
        g_requestByOrgan[organIndex] = GetTickCount64();
    }
    UpdateAllButtons();
    bool expected = false;
    if (g_requestWorkerRunning.compare_exchange_strong(expected, true))
        std::thread(RequestBlinkThread).detach();
}

static void StopOrganRequest(int organIndex)
{
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(g_loadingMutex);
        auto it = g_requestByOrgan.find(organIndex);
        if (it != g_requestByOrgan.end())
        {
            g_requestByOrgan.erase(it);
            changed = true;
        }
    }
    if (changed)
        UpdateAllButtons();
}

static void ClearOrganRequests()
{
    std::lock_guard<std::mutex> lk(g_loadingMutex);
    g_requestByOrgan.clear();
}

static void LoadingProgressThread()
{
    while (g_running)
    {
        Sleep(1000);
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(g_loadingMutex);
            if (g_loadingProgressByOrgan.empty())
            {
                g_loadingWorkerRunning = false;
                return;
            }
            for (auto& kv : g_loadingProgressByOrgan)
            {
                if (kv.second < 99)
                {
                    kv.second += 10;
                    if (kv.second > 99)
                        kv.second = 99;
                    changed = true;
                }
            }
        }
        if (changed)
            UpdateAllButtons();
    }
    g_loadingWorkerRunning = false;
}

static void StartOrganLoadingProgress(int organIndex)
{
    if (organIndex <= 0)
        return;
    StopOrganRequest(organIndex);
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(g_loadingMutex);
        if (g_loadingProgressByOrgan.find(organIndex) == g_loadingProgressByOrgan.end())
        {
            g_loadingProgressByOrgan[organIndex] = 0;
            changed = true;
        }
    }
    if (changed)
        UpdateAllButtons();
    bool expected = false;
    if (g_loadingWorkerRunning.compare_exchange_strong(expected, true))
        std::thread(LoadingProgressThread).detach();
}

static void CompleteOrganLoadingProgress(int organIndex)
{
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(g_loadingMutex);
        auto it = g_loadingProgressByOrgan.find(organIndex);
        if (it != g_loadingProgressByOrgan.end())
        {
            g_loadingProgressByOrgan.erase(it);
            changed = true;
        }
    }
    if (changed)
        UpdateAllButtons();
}

static std::string ResolveButtonTitle(int organIndex, const std::string& cachedOrganName)
{
    if (organIndex == 0)
        return "Empty";
    if (!g_pipeConnected.load())
        return "Disconnected.";

    {
        std::lock_guard<std::mutex> ol(g_organsMutex);
        for (auto& o : g_organs)
        {
            if (o.index == organIndex)
                return o.name;
        }
    }
    // Organ no longer installed: never fall back to the name cached in the key.
    if (g_organListReceived.load())
        return "Empty";
    if (!cachedOrganName.empty())
        return cachedOrganName;
    return "ORGAN " + std::to_string(organIndex);
}

static bool IsRemovedOrganIndex(int organIndex)
{
    if (organIndex <= 0 || !g_organListReceived.load())
        return false;
    std::lock_guard<std::mutex> ol(g_organsMutex);
    for (const auto& o : g_organs)
        if (o.index == organIndex)
            return false;
    return true;
}

// ─── Hauptwerk +XL encoder displays (200x100 each) ─────────────────────────

static std::string HwBar(int x, int y, int w, int h, float frac, const std::string& color, int ticks)
{
    if (frac < 0.0f) frac = 0.0f;
    if (frac > 1.0f) frac = 1.0f;
    std::string s = "<rect x='" + std::to_string(x) + "' y='" + std::to_string(y) + "' width='" + std::to_string(w) +
                    "' height='" + std::to_string(h) + "' fill='#2a2d33'/>";
    int fw = static_cast<int>(w * frac + 0.5f);
    if (fw > 0)
        s += "<rect x='" + std::to_string(x) + "' y='" + std::to_string(y) + "' width='" + std::to_string(fw) +
             "' height='" + std::to_string(h) + "' fill='" + color + "'/>";
    for (int t = 1; t < ticks; ++t)
    {
        int tx = x + (w * t) / ticks;
        s += "<rect x='" + std::to_string(tx) + "' y='" + std::to_string(y + h + 3) + "' width='1' height='4' fill='#4a4f57'/>";
    }
    return s;
}

static std::string HwSvgOpen()
{
    return "<svg width='200' height='100' xmlns='http://www.w3.org/2000/svg'>"
           "<rect width='200' height='100' fill='#141518'/>";
}

// Same as HwSvgOpen, with a vertical gradient tinted by the accent color.
static std::string HwSvgOpenTinted(const std::string& color)
{
    return "<svg width='200' height='100' xmlns='http://www.w3.org/2000/svg'>"
           "<defs><linearGradient id='bg' x1='0' y1='0' x2='0' y2='1'>"
           "<stop offset='0' stop-color='" + color + "' stop-opacity='0.30'/>"
           "<stop offset='0.65' stop-color='" + color + "' stop-opacity='0.08'/>"
           "<stop offset='1' stop-color='" + color + "' stop-opacity='0'/>"
           "</linearGradient></defs>"
           "<rect width='200' height='100' fill='#141518'/>"
           "<rect width='200' height='100' fill='url(#bg)'/>";
}

// Two-line display caption shared by the Hauptwerk audio displays: line 1
// bold with the accent word, line 2 as a subtitle.
static std::string HwCaption(const std::string& lead, const std::string& accent, const std::string& color, const std::string& sub)
{
    return "<text x='12' y='19' font-family='Arial' font-size='16' font-weight='bold' fill='#e6edf3'>" + lead +
           " <tspan fill='" + color + "'>" + accent + "</tspan></text>"
           "<text x='12' y='36' font-family='Arial' font-size='14' font-weight='bold' fill='#c9ced6'>" + sub + "</text>";
}

static std::string BuildHwMasterVolumeSvg(int vol)
{
    std::string s = HwSvgOpen();
    s += HwCaption("MASTER", "VOLUME", "#21b07a", "HAUPTWERK");
    s += "<text x='100' y='64' font-family='Arial' font-size='26' font-weight='bold' fill='#ffffff' text-anchor='middle'>" + std::to_string(vol) + "</text>";
    s += HwBar(12, 76, 176, 7, vol / 100.0f, "#21b07a", 8);
    return s + "</svg>";
}

static std::string BuildHwMasterDbSvg(int dbTenths)
{
    std::string s = HwSvgOpen();
    s += HwCaption("MASTER", "DECIBEL", "#f2a33a", "HAUPTWERK");
    char vbuf[16];
    snprintf(vbuf, sizeof(vbuf), dbTenths > 0 ? "+%.1f" : "%.1f", dbTenths / 10.0);
    std::string val = vbuf;
    s += "<text x='140' y='64' font-family='Arial' font-size='26' font-weight='bold' fill='#f2a33a' text-anchor='end'>" + val + "</text>";
    s += "<text x='148' y='64' font-family='Arial' font-size='14' fill='#c9ced6'>dB</text>";
    // Centre-zero bar (-24 .. +24 dB).
    const int x = 12, y = 76, w = 176, h = 7;
    const float minDb = -24.0f, maxDb = 24.0f;
    int zx = x + static_cast<int>(w * (0.0f - minDb) / (maxDb - minDb));
    float f = (dbTenths / 10.0f - minDb) / (maxDb - minDb);
    if (f < 0.0f) f = 0.0f;
    if (f > 1.0f) f = 1.0f;
    int vx = x + static_cast<int>(w * f);
    s += "<rect x='" + std::to_string(x) + "' y='" + std::to_string(y) + "' width='" + std::to_string(w) + "' height='" + std::to_string(h) + "' fill='#2a2d33'/>";
    int a = (std::min)(zx, vx), b = (std::max)(zx, vx);
    if (b > a)
        s += "<rect x='" + std::to_string(a) + "' y='" + std::to_string(y) + "' width='" + std::to_string(b - a) + "' height='" + std::to_string(h) + "' fill='#f2a33a'/>";
    s += "<rect x='" + std::to_string(zx - 1) + "' y='" + std::to_string(y - 6) + "' width='2' height='" + std::to_string(h + 12) + "' fill='#ffffff'/>";
    for (int t = 1; t < 8; ++t)
        s += "<rect x='" + std::to_string(x + (w * t) / 8) + "' y='" + std::to_string(y + h + 3) + "' width='1' height='4' fill='#4a4f57'/>";
    return s + "</svg>";
}

// side: 0 = front (top speakers lit), 1 = side (left/right lit), 2 = rear (bottom lit).
static std::string BuildHwAmplitudeSvg(const std::string& title, const std::string& color, bool known, float db, bool muted)
{
    std::string s = HwSvgOpenTinted(color);
    // Two-line caption ("Speakers FRONT" / "Audio Level Out") so it is not
    // mistaken for the DSP controls.
    s += HwCaption("Speakers", title, color, "Audio Level Out");
    char vbuf[24];
    if (!known)
        snprintf(vbuf, sizeof(vbuf), "---");
    else
    {
        if (fabsf(db) < 0.05f) db = 0.0f;
        snprintf(vbuf, sizeof(vbuf), db > 0.0f ? "+%.1f" : "%.1f", db);
    }
    if (muted)
    {
        // Mute: big red MUTE
        s += "<text x='100' y='62' font-family='Arial' font-size='26' font-weight='bold' fill='#d9342b' text-anchor='middle' letter-spacing='2'>MUTE</text>";
        s += "<text x='190' y='36' font-family='Arial' font-size='11' fill='#6a6f78' text-anchor='end'>" + std::string(vbuf) + " dB</text>";
    }
    else
    {
        s += "<text x='140' y='64' font-family='Arial' font-size='26' font-weight='bold' fill='#ffffff' text-anchor='end'>" + std::string(vbuf) + "</text>";
        s += "<text x='148' y='64' font-family='Arial' font-size='14' fill='#c9ced6'>dB</text>";
    }
    // Bar spans -30..+30 dB; 0 dB tick in the middle.
    s += HwBar(12, 76, 176, 7, known ? FrontGainDbToValue(db) : 0.0f, muted ? std::string("#5a5f66") : color, 4);
    return s + "</svg>";
}

// side: 0 = front (top speakers lit), 1 = side (left/right lit), 2 = rear (bottom lit).
static std::string BuildHwSpeakerSvg(const std::string& title, const std::string& color, int side, int pct)
{
    std::string s = HwSvgOpen();
    s += "<text x='12' y='20' font-family='Arial' font-size='13' font-weight='bold' fill='" + color + "' letter-spacing='1.5'>" + title + "</text>";
    // Room outline with the listener dot.
    s += "<rect x='14' y='30' width='42' height='38' rx='5' fill='none' stroke='#5a5f68' stroke-width='1.5'/>";
    s += "<circle cx='35' cy='49' r='2.5' fill='#8a8f98'/>";
    auto spk = [&](int x, int y, int w, int h, bool lit) {
        s += "<rect x='" + std::to_string(x) + "' y='" + std::to_string(y) + "' width='" + std::to_string(w) + "' height='" +
             std::to_string(h) + "' rx='2' fill='" + (lit ? color : std::string("#3a3e45")) + "'/>";
    };
    spk(19, 27, 10, 6, side == 0); spk(41, 27, 10, 6, side == 0);    // front
    spk(11, 37, 6, 10, side == 1); spk(53, 37, 6, 10, side == 1);    // side L/R
    spk(19, 65, 10, 6, side == 2); spk(41, 65, 10, 6, side == 2);    // rear
    s += "<text x='140' y='62' font-family='Arial' font-size='30' font-weight='bold' fill='#ffffff' text-anchor='end'>" + std::to_string(pct) + "</text>";
    s += "<text x='160' y='62' font-family='Arial' font-size='14' fill='#c9ced6'>%</text>";
    s += HwBar(12, 80, 176, 6, pct / 100.0f, color, 1);
    return s + "</svg>";
}

static std::string HwModeName(int mode)
{
    switch (mode)
    {
    case HW_MODE_PITCH:  return "PITCH";
    case HW_MODE_PLAYER: return "PLAYER";
    case HW_MODE_EQ:     return "EQ";
    case HW_MODE_PRESET: return "PRESET";
    default:             return "AUDIO";
    }
}

static std::string DspSubName(int sub)
{
    switch (sub)
    {
    case DSP_SUB_REVERB: return "REVERB";
    case DSP_SUB_EQ:     return "EQ";
    default:             return "AUDIO";
    }
}

static std::string MainModeName(int main)
{
    switch (main)
    {
    case MAIN_DSP_FRONT: return "DSP FRONT";
    case MAIN_DSP_SIDE:  return "DSP SIDE";
    case MAIN_DSP_REAR:  return "DSP REAR";
    default:             return "HAUPTWERK";
    }
}

// Sub-mode caption of the active main mode (e.g. "AUDIO", "REVERB").
static std::string CurrentSubName()
{
    int main = g_hwMain.load();
    if (main == MAIN_HAUPTWERK) return HwModeName(g_hwMode.load());
    return DspSubName(g_dspSub[main - 1].load());
}

static size_t Utf8Length(const std::string& s);
static std::string FitTextXml(const std::string& s, size_t maxChars);
static std::string BuildPresetPanelSvg(int segment, int loadedOrgan = 0);

// With presetNumber > 0 the badge shows the organ name on one line and the
// preset in use below it; otherwise the name wraps on up to two lines.
static std::string BuildHwOrganModeSvg(const std::string& organName, int mode,
                                       int presetNumber = 0, const std::string& presetName = std::string())
{
    std::string s = HwSvgOpen();
    s += "<rect x='4' y='4' width='192' height='40' rx='4' fill='#3a3c40'/>";
    std::string name = organName.empty() ? std::string("---") : organName;
    if (presetNumber > 0)
    {
        char num[16];
        snprintf(num, sizeof(num), "%02d", presetNumber);
        s += "<text x='100' y='20' font-family='Arial' font-size='12' fill='#ffffff' text-anchor='middle'>" + FitTextXml(name, 28) + "</text>";
        std::string line = "<text x='100' y='37' font-family='Arial' font-size='11' fill='#c9ced6' text-anchor='middle'>"
                           "<tspan fill='#21b07a' font-weight='bold'>PRESET " + std::string(num) + "</tspan>";
        if (!presetName.empty())
            line += " &#183; " + FitTextXml(presetName, 20);
        s += line + "</text>";
    }
    else
    {
        std::string l1 = name, l2;
        if (name.size() > 24)
        {
            size_t cut = name.rfind(' ', 24);
            if (cut == std::string::npos || cut == 0) cut = 24;
            l1 = name.substr(0, cut);
            l2 = name.substr(cut + (name[cut] == ' ' ? 1 : 0));
            if (l2.size() > 25) l2 = l2.substr(0, 24) + "...";
        }
        if (l2.empty())
            s += "<text x='100' y='29' font-family='Arial' font-size='13' fill='#ffffff' text-anchor='middle'>" + XmlEscape(l1) + "</text>";
        else
        {
            s += "<text x='100' y='21' font-family='Arial' font-size='12' fill='#ffffff' text-anchor='middle'>" + XmlEscape(l1) + "</text>";
            s += "<text x='100' y='37' font-family='Arial' font-size='12' fill='#ffffff' text-anchor='middle'>" + XmlEscape(l2) + "</text>";
        }
    }
    (void)mode;
    std::string modeText = g_hwMain.load() == MAIN_HAUPTWERK ? CurrentSubName()
                                                             : MainModeName(g_hwMain.load()) + " - " + CurrentSubName();
    s += "<text x='100' y='63' font-family='Arial' font-size='15' font-weight='bold' fill='#ffffff' text-anchor='middle'>" + modeText + "</text>";

    // MIDI activity LEDs: red = closed, yellow = open/idle, green = active.
    int st[3];
    {
        std::lock_guard<std::mutex> sl(g_stateMutex);
        st[0] = g_midiBridgePort; st[1] = g_midiHwFeedback; st[2] = g_midiDisplayPort;
    }
    static const char* labels[3] = { "BRIDGE IN", "HW OUT", "DISPLAY" };
    for (int i = 0; i < 3; ++i)
    {
        int cx = 34 + i * 66;
        const char* col = st[i] == 2 ? "#21b07a" : (st[i] == 1 ? "#f5c518" : "#e5383b");
        char buf[384];
        snprintf(buf, sizeof(buf),
            "<circle cx='%d' cy='79' r='5' fill='%s'/>"
            "<text x='%d' y='96' font-family='Arial' font-size='9' fill='#c9ced6' text-anchor='middle'>%s</text>",
            cx, col, cx, labels[i]);
        s += buf;
    }
    return s + "</svg>";
}

static std::string BuildHwPendingSvg(int mode)
{
    (void)mode;
    std::string s = HwSvgOpen();
    s += "<text x='100' y='46' font-family='Arial' font-size='13' fill='#8a8f98' text-anchor='middle'>" + MainModeName(g_hwMain.load()) + "</text>";
    s += "<text x='100' y='66' font-family='Arial' font-size='14' fill='#5a5f68' text-anchor='middle'>" + CurrentSubName() + "</text>";
    return s + "</svg>";
}

static std::string ResolveButtonTitle(int organIndex, const std::string& cachedOrganName);

// DSP REVERB display 0: Reverb Time (1..150 %).
static std::string BuildDspReverbTimeSvg(const std::string& dspName, bool known, float pct)
{
    std::string s = HwSvgOpen();
    s += "<text x='12' y='20' font-family='Arial' font-size='12' font-weight='bold' fill='#8a8f98' letter-spacing='1'>REVERB</text>";
    s += "<text x='12' y='33' font-family='Arial' font-size='11' fill='#c9ced6'>TIME</text>";
    s += "<text x='190' y='20' font-family='Arial' font-size='11' fill='#8a8f98' text-anchor='end'>" + dspName + "</text>";
    char vbuf[16];
    if (!known) snprintf(vbuf, sizeof(vbuf), "--");
    else        snprintf(vbuf, sizeof(vbuf), "%.1f", pct);
    s += "<text x='100' y='62' font-family='Arial' font-size='30' font-weight='bold' fill='#b07cf0' text-anchor='middle'>" + std::string(vbuf) + "</text>";
    s += "<text x='166' y='62' font-family='Arial' font-size='14' fill='#c9ced6'>%</text>";
    const int x = 12, y = 76, w = 176, h = 7;
    float f = known ? (pct - 1.0f) / 149.0f : 0.0f;
    if (f < 0.0f) f = 0.0f;
    if (f > 1.0f) f = 1.0f;
    int mx = x + static_cast<int>(w * (100.0f - 1.0f) / 149.0f);   // 100 % mark
    s += "<rect x='" + std::to_string(x) + "' y='" + std::to_string(y) + "' width='" + std::to_string(w) + "' height='" + std::to_string(h) + "' fill='#2a2d33'/>";
    int fw = static_cast<int>(w * f);
    if (fw > 0)
        s += "<rect x='" + std::to_string(x) + "' y='" + std::to_string(y) + "' width='" + std::to_string(fw) + "' height='" + std::to_string(h) + "' fill='#b07cf0'/>";
    s += "<rect x='" + std::to_string(mx - 1) + "' y='" + std::to_string(y - 6) + "' width='2' height='" + std::to_string(h + 12) + "' fill='#ffffff'/>";
    return s + "</svg>";
}

// DSP AUDIO display 0: Master IN Level (-144..+24 dB, bar shows -60..+24).
static std::string BuildDspMasterInSvg(const std::string& dspName, bool known, float db)
{
    std::string s = HwSvgOpen();
    s += "<text x='12' y='20' font-family='Arial' font-size='12' font-weight='bold' fill='#8a8f98' letter-spacing='1'>MASTER IN</text>";
    s += "<text x='12' y='33' font-family='Arial' font-size='11' fill='#c9ced6'>LEVEL</text>";
    s += "<text x='190' y='20' font-family='Arial' font-size='11' fill='#8a8f98' text-anchor='end'>" + dspName + "</text>";
    char vbuf[16];
    if (!known)                snprintf(vbuf, sizeof(vbuf), "--");
    else if (db <= -143.95f)   snprintf(vbuf, sizeof(vbuf), "-inf");
    else                       snprintf(vbuf, sizeof(vbuf), db > 0.05f ? "+%.1f" : "%.1f", db);
    s += "<text x='100' y='62' font-family='Arial' font-size='30' font-weight='bold' fill='#3ab0f2' text-anchor='middle'>" + std::string(vbuf) + "</text>";
    s += "<text x='166' y='62' font-family='Arial' font-size='14' fill='#c9ced6'>dB</text>";
    const int x = 12, y = 76, w = 176, h = 7;
    const float minDb = -60.0f, maxDb = 24.0f;
    int zx = x + static_cast<int>(w * (0.0f - minDb) / (maxDb - minDb));
    float f = known ? (db - minDb) / (maxDb - minDb) : 0.0f;
    if (f < 0.0f) f = 0.0f;
    if (f > 1.0f) f = 1.0f;
    s += "<rect x='" + std::to_string(x) + "' y='" + std::to_string(y) + "' width='" + std::to_string(w) + "' height='" + std::to_string(h) + "' fill='#2a2d33'/>";
    int fw = static_cast<int>(w * f);
    if (fw > 0)
        s += "<rect x='" + std::to_string(x) + "' y='" + std::to_string(y) + "' width='" + std::to_string(fw) + "' height='" + std::to_string(h) + "' fill='#3ab0f2'/>";
    s += "<rect x='" + std::to_string(zx - 1) + "' y='" + std::to_string(y - 6) + "' width='2' height='" + std::to_string(h + 12) + "' fill='#ffffff'/>";
    return s + "</svg>";
}

// ─── Hauptwerk EQ sub-mode ──────────────────────────────────────────────
// Slider x positions: 7 bands, then the dB scale column (x=161) and OUT.
static const int kEqKnobX[kEqBands] = { 12, 33, 54, 75, 96, 117, 138, 186 };
constexpr int kEqTrackTop = 35;
constexpr int kEqTrackBottom = 91;

static int EqDbToY(float db)
{
    float f = (db - kEqMinDb) / (kEqMaxDb - kEqMinDb);
    if (f < 0.0f) f = 0.0f;
    if (f > 1.0f) f = 1.0f;
    return kEqTrackBottom - static_cast<int>(lroundf(f * (kEqTrackBottom - kEqTrackTop)));
}

static std::string FormatEqDb(float db)
{
    if (fabsf(db) < 0.05f) db = 0.0f;
    char b[16];
    snprintf(b, sizeof(b), db > 0.0f ? "+%.1f" : "%.1f", db);
    return b;
}

static int EqBandFromTapX(int x)
{
    int best = 0;
    for (int i = 1; i < kEqBands; ++i)
        if (abs(kEqKnobX[i] - x) < abs(kEqKnobX[best] - x)) best = i;
    return best;
}

// Displays 0..2: graphic EQ (7 bands + OUT) in the style of a hardware EQ panel.
// The selected slider is framed; in edit mode frame, knob and value turn yellow.
static std::string BuildHwEqSvg(int ei)
{
    EqValues v;
    int sel;
    bool edit, active;
    {
        std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
        v = g_eq[ei];
        sel = g_eqSel[ei];
        edit = g_eqEdit[ei];
        active = (g_eqLast == ei);
    }
    const std::string accent = kGainColors[ei];
    const std::string hi = edit ? "#ffd54a" : "#ffffff";
    // Background gradient tinted with the speaker group colour (FRONT green, SIDE purple, REAR orange).
    static const char* const kEqBgTop[3] = { "#2e7a64", "#5d52a6", "#a0583a" };
    static const char* const kEqBgBottom[3] = { "#143d31", "#2a2560", "#55291a" };
    char buf[1024];

    std::string s = std::string("<svg width='200' height='100' xmlns='http://www.w3.org/2000/svg'><defs>"
        "<linearGradient id='eqbg' x1='0' y1='0' x2='0' y2='1'>"
        "<stop offset='0' stop-color='") + kEqBgTop[ei] + "'/><stop offset='1' stop-color='" + kEqBgBottom[ei] + "'/></linearGradient>"
        "<linearGradient id='eqknob' x1='0' y1='0' x2='0' y2='1'>"
        "<stop offset='0' stop-color='#f6eed9'/><stop offset='0.5' stop-color='#d9cca9'/><stop offset='1' stop-color='#a39376'/></linearGradient>"
        "</defs><rect width='200' height='100' fill='url(#eqbg)'/>";

    // Title pill: solid light pill on the EQ in use, dimmed on the others.
    if (active)
    {
        s += "<rect x='3' y='2' width='62' height='14' rx='3' fill='#ffffff' fill-opacity='0.92' stroke='" + accent + "' stroke-width='2'/>";
        s += "<text x='34' y='12.5' font-family='Arial' font-size='10' font-weight='bold' fill='#141518' text-anchor='middle'>EQ " +
             std::string(kGainTitles[ei]) + "</text>";
    }
    else
    {
        s += "<rect x='3' y='2' width='62' height='14' rx='3' fill='#000000' fill-opacity='0.35' stroke='" + accent + "' stroke-width='1' stroke-opacity='0.6'/>";
        s += "<text x='34' y='12.5' font-family='Arial' font-size='10' font-weight='bold' fill='#ffffff' fill-opacity='0.55' text-anchor='middle'>EQ " +
             std::string(kGainTitles[ei]) + "</text>";
    }
    // Selected band value and slider frame only on the EQ in use.
    if (active)
    {
        std::string val = std::string(kEqLabels[sel]) + "  " + (v.known[sel] ? FormatEqDb(v.db[sel]) : std::string("---")) + " dB";
        s += "<text x='197' y='13' font-family='Arial' font-size='10' font-weight='bold' fill='" + hi + "' text-anchor='end'>" +
             (edit ? std::string("EDIT \xC2\xB7 ") : std::string()) + val + "</text>";

        snprintf(buf, sizeof(buf),
            "<rect x='%d' y='19' width='20' height='79' rx='3' fill='%s' fill-opacity='%s' stroke='%s' stroke-opacity='0.8' stroke-width='%s'/>",
            kEqKnobX[sel] - 10, hi.c_str(), edit ? "0.16" : "0.10", hi.c_str(), edit ? "1.5" : "1");
        s += buf;
    }

    // dB scale between the bands and OUT.
    static const int kScaleDb[5] = { 12, 6, 0, -6, -12 };
    for (int d : kScaleDb)
    {
        snprintf(buf, sizeof(buf),
            "<text x='161' y='%d' font-family='Arial' font-size='7' fill='#e8d9a8' text-anchor='middle'>%d</text>",
            EqDbToY(static_cast<float>(d)) + 2, d);
        s += buf;
    }

    for (int i = 0; i < kEqBands; ++i)
    {
        const int x = kEqKnobX[i];
        const bool isSel = active && (i == sel);
        snprintf(buf, sizeof(buf),
            "<text x='%d' y='28' font-family='Arial' font-size='8' font-weight='%s' fill='%s' text-anchor='middle'>%s</text>",
            x, isSel ? "bold" : "normal", isSel ? hi.c_str() : "#e8d9a8", kEqLabels[i]);
        s += buf;
        for (int d : kScaleDb)
        {
            int y = EqDbToY(static_cast<float>(d));
            const char* col = d == 0 ? "#e8d9a8" : "#0b0c0e";
            snprintf(buf, sizeof(buf),
                "<rect x='%d' y='%d' width='4' height='1' fill='%s'/><rect x='%d' y='%d' width='4' height='1' fill='%s'/>",
                x - 9, y, col, x + 5, y, col);
            s += buf;
        }
        snprintf(buf, sizeof(buf),
            "<rect x='%.1f' y='%d' width='3' height='%d' rx='1.5' fill='#0b0c0e'/>",
            x - 1.5, kEqTrackTop - 3, kEqTrackBottom - kEqTrackTop + 6);
        s += buf;

        const int y = EqDbToY(v.known[i] ? v.db[i] : 0.0f);
        snprintf(buf, sizeof(buf),
            "<g opacity='%s'>"
            "<rect x='%d' y='%d' width='16' height='10' rx='2' fill='#000000' fill-opacity='0.35'/>"
            "<rect x='%d' y='%d' width='16' height='10' rx='2' fill='url(#eqknob)' stroke='%s' stroke-width='%s'/>"
            "<rect x='%d' y='%d' width='12' height='1' fill='#8a7c5c'/>"
            "<rect x='%d' y='%d' width='12' height='1' fill='#4a402c'/>"
            "<rect x='%d' y='%d' width='12' height='1' fill='#8a7c5c'/>"
            "</g>",
            v.known[i] ? "1" : "0.45",
            x - 7, y - 4,
            x - 8, y - 5, isSel ? hi.c_str() : "#5d533e", isSel ? "1.3" : "0.6",
            x - 6, y - 3,
            x - 6, y,
            x - 6, y + 2);
        s += buf;
    }
    return s + "</svg>";
}

// Display 3: the last used EQ band, large.
static std::string BuildHwEqDetailSvg()
{
    int ei, sel;
    bool edit, known, uiOpen;
    float db;
    {
        std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
        ei = g_eqLast;
        sel = g_eqSel[ei];
        edit = g_eqEdit[ei];
        known = g_eq[ei].known[sel];
        db = g_eq[ei].db[sel];
        uiOpen = g_eqUiOpen[ei];
    }
    const std::string color = kGainColors[ei];
    std::string s = HwSvgOpenTinted(color);
    s += HwCaption("EQ", kGainTitles[ei], color, kEqFreqText[sel]);
    s += std::string("<rect x='140' y='6' width='54' height='16' rx='3' fill='") + (edit ? "#ffd54a" : "#3a3e45") + "'/>";
    s += std::string("<text x='167' y='18' font-family='Arial' font-size='10' font-weight='bold' fill='") +
         (edit ? "#141518" : "#c9ced6") + "' text-anchor='middle'>" + (edit ? "EDIT" : "SELECT") + "</text>";
    s += std::string("<text x='140' y='64' font-family='Arial' font-size='26' font-weight='bold' fill='") +
         (edit ? "#ffd54a" : "#ffffff") + "' text-anchor='end'>" + (known ? FormatEqDb(db) : std::string("---")) + "</text>";
    s += "<text x='148' y='64' font-family='Arial' font-size='14' fill='#c9ced6'>dB</text>";
    // Centre-zero bar (-12 .. +12 dB).
    const int x = 12, y = 76, w = 176, h = 7;
    int zx = x + w / 2;
    int vx = x + static_cast<int>(w * EqDbToValue(known ? db : 0.0f));
    s += "<rect x='" + std::to_string(x) + "' y='" + std::to_string(y) + "' width='" + std::to_string(w) + "' height='" + std::to_string(h) + "' fill='#2a2d33'/>";
    int a = (std::min)(zx, vx), b = (std::max)(zx, vx);
    if (b > a)
        s += "<rect x='" + std::to_string(a) + "' y='" + std::to_string(y) + "' width='" + std::to_string(b - a) + "' height='" + std::to_string(h) + "' fill='" + color + "'/>";
    s += "<rect x='" + std::to_string(zx - 1) + "' y='" + std::to_string(y - 6) + "' width='2' height='" + std::to_string(h + 12) + "' fill='#ffffff'/>";
    s += std::string("<text x='100' y='97' font-family='Arial' font-size='8' fill='") + (uiOpen ? color : std::string("#8a8f98")) +
         "' text-anchor='middle'>" + (uiOpen ? "PRESS: CLOSE EQ WINDOW" : "PRESS: OPEN EQ WINDOW") + "</text>";
    return s + "</svg>";
}

// Display 4: EQ controls legend.
static std::string BuildHwEqHelpSvg()
{
    std::string s = HwSvgOpen();
    s += "<text x='12' y='19' font-family='Arial' font-size='14' font-weight='bold' fill='#e6edf3'>GRAPHIC <tspan fill='#e8d9a8'>EQ</tspan></text>";
    static const char* const rows[6][2] = {
        { "ROTATE",    "select band / value" },
        { "PRESS",     "edit on / off" },
        { "HOLD",      "whole EQ 0 dB" },
        { "EDIT+HOLD", "band 0 dB" },
        { "TAP",       "select + edit" },
        { "\xE2\x97\x80 DIAL", "EQ window open / close" },
    };
    for (int i = 0; i < 6; ++i)
    {
        int y = 33 + i * 12;
        s += "<text x='12' y='" + std::to_string(y) + "' font-family='Arial' font-size='10' font-weight='bold' fill='#e8d9a8'>" + rows[i][0] + "</text>";
        s += "<text x='76' y='" + std::to_string(y) + "' font-family='Arial' font-size='10' fill='#c9ced6'>" + rows[i][1] + "</text>";
    }
    return s + "</svg>";
}

static std::string BuildHwDisplaySvg(int displayIndex)
{
    int mode = g_hwMode.load();
    if (displayIndex == 5)
    {
        int loaded;
        {
            std::lock_guard<std::mutex> sl(g_stateMutex);
            loaded = g_loadedOrganIndex;
        }
        std::string name = loaded > 0 ? ResolveButtonTitle(loaded, "") : std::string();
        int presetNumber = 0;
        std::string presetName;
        if (loaded > 0)
        {
            std::lock_guard<std::mutex> pl(g_presetPanelMutex);
            if (g_presetsOrganIndex == loaded && g_presetsCurrent > 0)
            {
                presetNumber = g_presetsCurrent;
                for (const auto& p : g_presets)
                    if (p.number == g_presetsCurrent)
                        presetName = p.name;
            }
        }
        return BuildHwOrganModeSvg(name, mode, presetNumber, presetName);
    }
    {
        int main = g_hwMain.load();
        if (main != MAIN_HAUPTWERK && displayIndex == 0 && g_dspSub[main - 1].load() == DSP_SUB_AUDIO)
        {
            DspAudioValues dv;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                dv = g_dspAudio[main - 1];
            }
            return BuildDspMasterInSvg(MainModeName(main), dv.masterInKnown, dv.masterInDb);
        }
        if (main != MAIN_HAUPTWERK && displayIndex == 0 && g_dspSub[main - 1].load() == DSP_SUB_REVERB)
        {
            DspReverbValues rv;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                rv = g_dspReverb[main - 1];
            }
            return BuildDspReverbTimeSvg(MainModeName(main), rv.timeKnown, rv.timePct);
        }
    }
    if (HwSubActive(HW_MODE_PRESET) && displayIndex >= 0 && displayIndex <= 4)
    {
        int loaded;
        {
            std::lock_guard<std::mutex> sl(g_stateMutex);
            loaded = g_loadedOrganIndex;
        }
        if (loaded > 0)
            return BuildPresetPanelSvg(displayIndex, loaded);
    }
    if (HwSubActive(HW_MODE_EQ))
    {
        if (displayIndex >= 0 && displayIndex <= 2) return BuildHwEqSvg(displayIndex);
        if (displayIndex == 3) return BuildHwEqDetailSvg();
        return BuildHwEqHelpSvg();
    }
    if (g_hwMain.load() != MAIN_HAUPTWERK || mode != HW_MODE_AUDIO)
        return BuildHwPendingSvg(mode);  // DSP / Pitch / Player layouts to be defined

    HwAudioValues v;
    {
        std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
        v = g_hwAudio;
    }
    switch (displayIndex)
    {
    case 0: return BuildHwMasterVolumeSvg(v.masterVolume);
    case 1: return BuildHwMasterDbSvg(v.masterDb);
    case 2:
    case 3:
    case 4:
    {
        int gi = displayIndex - 2;
        bool known, muted;
        float db;
        {
            std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
            known = g_gainDbKnown[gi];
            db = g_gainDb[gi];
            muted = g_gainMuted[gi];
        }
        return BuildHwAmplitudeSvg(kGainTitles[gi], kGainColors[gi], known, db, muted);
    }
    default: return BuildHwPendingSvg(mode);
    }
}

static std::map<std::string, std::string> g_hwLastSvgByContext;

// System status panel (AhlbornBridge XL profile, no organ loaded). The six
// encoder displays form one 1200x100 panel; each segment shows its slice.
static std::map<std::string, int> g_statusDisplayByContext;

static int UpdateAllHwDisplays();
static void UpdateOrganButtons(int organIndex);

// ─── Organ/preset panel (AhlbornBridge XL dials) ────────────────────────
// Segments: 0-1 organ name, 2 previous preset, 3 selected preset, 4 next
// preset, 5 position counter (its dial press keeps toggling the Hauptwerk window).

static int PanelOrganIndexLocked()
{
    return g_panelOrganIndex > 0 ? g_panelOrganIndex : g_lastOrganIndex;
}

static int GetPanelOrganIndex()
{
    std::lock_guard<std::mutex> pl(g_presetPanelMutex);
    return PanelOrganIndexLocked();
}

static int CurrentPresetPosLocked()
{
    for (int i = 0; i < static_cast<int>(g_presets.size()); ++i)
        if (g_presets[i].number == g_presetsCurrent)
            return i;
    return 0;
}

// Position shown at 'now' while sliding towards 'target' (ease-in-out).
static double PresetShownPos(double from, ULONGLONG start, int target, ULONGLONG now)
{
    if (from < 0 || now - start >= kPresetAnimMs)
        return target;
    double t = static_cast<double>(now - start) / kPresetAnimMs;
    double e = t * t * (3.0 - 2.0 * t);
    return from + (target - from) * e;
}

// Starts sliding from the position shown now (old target) to a new one.
// Returns true when frames must be rendered (see RunPresetAnimFrames).
static bool StartPresetAnimLocked(int oldTarget, int newTarget)
{
    if (oldTarget == newTarget)
        return false;
    ULONGLONG now = GetTickCount64();
    g_presetAnimFrom = PresetShownPos(g_presetAnimFrom, g_presetAnimStart, oldTarget, now);
    g_presetAnimStart = now;
    return true;
}

static void RunPresetAnimFrames()
{
    unsigned gen = ++g_presetAnimGen;
    std::thread([gen]() {
        ULONGLONG start;
        double from;
        {
            std::lock_guard<std::mutex> pl(g_presetPanelMutex);
            start = g_presetAnimStart;
            from = g_presetAnimFrom;
        }
        int frames = 0, updates = 0;
        for (;;)
        {
            Sleep(kPresetAnimFrameMs);
            if (g_presetAnimGen.load() != gen)
            {
                Log("[SD] preset anim from %.2f: superseded after %d frame(s), %d display update(s)", from, frames, updates);
                return;
            }
            updates += UpdateAllHwDisplays();
            ++frames;
            if (GetTickCount64() - start >= kPresetAnimMs)
                break;
        }
        Log("[SD] preset anim from %.2f: %d frame(s), %d display update(s)", from, frames, updates);
        std::lock_guard<std::mutex> pl(g_presetPanelMutex);
        if (g_presetAnimGen.load() == gen)
            g_presetAnimFrom = -1.0;
    }).detach();
}

static std::string GetOrganNameByIndex(int organIndex)
{
    std::lock_guard<std::mutex> ol(g_organsMutex);
    for (const auto& o : g_organs)
        if (o.index == organIndex)
            return o.name;
    return {};
}

static bool IsAnyOrganLoading()
{
    if (g_realLoadingVisible.load() && g_realLoadingIndex.load() > 0)
        return true;
    std::vector<OrganEntry> organs;
    {
        std::lock_guard<std::mutex> ol(g_organsMutex);
        organs = g_organs;
    }
    for (const auto& o : organs)
        if (IsOrganLoading(o.index))
            return true;
    return false;
}

// True while the status dials show the organ/preset panel: Hauptwerk ready,
// no organ loaded or loading, and a known organ to show.
static bool IsPresetPanelVisible()
{
    if (!g_pipeConnected.load() || g_consoleBooting.load())
        return false;
    {
        std::lock_guard<std::mutex> sl(g_stateMutex);
        if (!g_hauptwerkRunning || g_loadedOrganIndex > 0)
            return false;
    }
    int organ = GetPanelOrganIndex();
    return organ > 0 && !GetOrganNameByIndex(organ).empty() && !IsAnyOrganLoading();
}

// ─── Stream Deck +XL logo mode
// While the bridge is connected but the console is off (and no organ is
// loaded, loading or requested), the organ/tile keys of the "AhlbornBridge XL"
// profile show the app logo split over the 9x4 grid
// (images\logo\tile_<col>_<row>.png, generated by make-logo-tiles.ps1).

static const char* kTileAction = "com.ahlbornbridge.tile";
static const int kXlCols = 9;
static const int kXlRows = 4;
// Logo key that also shows the app version (top-right, plain dark background).
static const int kVersionKeyCol = kXlCols - 1;
static const int kVersionKeyRow = 0;

static std::mutex g_logoTilesMutex;
static std::map<int, std::string> g_logoTileB64;  // col*16+row -> PNG base64 ("" = missing)

static std::string GetLogoTileB64(int col, int row)
{
    if (col < 0 || row < 0 || col >= kXlCols || row >= kXlRows)
        return {};
    std::lock_guard<std::mutex> tl(g_logoTilesMutex);
    int key = col * 16 + row;
    auto it = g_logoTileB64.find(key);
    if (it != g_logoTileB64.end())
        return it->second;
    std::wstring path = GetPluginDir() + L"images\\logo\\tile_" + std::to_wstring(col) +
                        L"_" + std::to_wstring(row) + L".png";
    std::string b64 = LoadFileAsBase64(path);
    if (b64.empty())
        Log("[Logo] Tile %d,%d not found", col, row);
    g_logoTileB64[key] = b64;
    return b64;
}

static bool IsPlusXLDevice(const std::string& deviceId)
{
    if (deviceId.empty())
        return false;
    std::lock_guard<std::mutex> dl(g_deviceMutex);
    auto it = g_deviceTypeById.find(deviceId);
    return it != g_deviceTypeById.end() && it->second == kDeviceTypePlusXL;
}

static bool IsLogoModeActive()
{
    if (!g_pipeConnected.load())
        return false;
    {
        std::lock_guard<std::mutex> sl(g_stateMutex);
        if (g_consoleConnected || g_loadedOrganIndex > 0)
            return false;
    }
    if (IsAnyOrganLoading())
        return false;
    std::vector<OrganEntry> organs;
    {
        std::lock_guard<std::mutex> ol(g_organsMutex);
        organs = g_organs;
    }
    for (const auto& o : organs)
        if (IsOrganRequesting(o.index))
            return false;
    return true;
}

// True for keys that take part in the +XL logo (organ keys and logo tiles of
// the AhlbornBridge XL profile). Caller holds g_buttonsMutex.
static bool IsLogoKey(const ButtonInfo& info)
{
    if (info.action != kTileAction &&
        !(info.action == "com.ahlbornbridge.organ.load" && !info.currentOrgan))
        return false;
    return info.col >= 0 && info.row >= 0 && info.col < kXlCols && info.row < kXlRows &&
           IsPlusXLDevice(info.device);
}

// Organ key with no installed organ behind it (spare slot of the generated profile or
// organ uninstalled). While the organ list is unknown, keys that never had an organ
// name stay blank and the others show OFFLINE. Caller holds g_buttonsMutex.
static bool IsUnusedOrganSlot(const ButtonInfo& info)
{
    if (info.action != "com.ahlbornbridge.organ.load" || info.currentOrgan || info.organIndex <= 0)
        return false;
    if (g_organListReceived.load())
        return IsRemovedOrganIndex(info.organIndex);
    return info.organName.empty();
}

// Draws the logo piece (logo mode) or a blank key (tile or unused organ slot).
// Returns true when the key was handled; false means normal organ rendering.
// Caller holds g_buttonsMutex.
static bool RenderLogoKey(const std::string& ctx, ButtonInfo& info, bool logoMode)
{
    const bool isTile = (info.action == kTileAction);
    const bool unusedSlot = !isTile && IsUnusedOrganSlot(info);
    if (unusedSlot && !info.organName.empty())
    {
        // Organ removed from OrganDefinitions: drop the stale name saved in the key,
        // so the key stays blank (not OFFLINE) while the bridge is disconnected.
        info.organName.clear();
        SdSetSettings(ctx, "{\"organIndex\":" + std::to_string(info.organIndex) + ",\"organName\":\"\"}");
    }
    if (logoMode && IsLogoKey(info))
    {
        std::string tile = GetLogoTileB64(info.col, info.row);
        if (!tile.empty())
        {
            std::string version;
            if (info.col == kVersionKeyCol && info.row == kVersionKeyRow)
            {
                std::lock_guard<std::mutex> vl(g_logoVersionMutex);
                version = g_logoVersion;
            }
            std::string marker = "logo:" + std::to_string(info.col) + "," + std::to_string(info.row);
            if (!version.empty())
                marker += ":v" + version;
            if (info.lastSvg != marker)
            {
                if (!version.empty())
                {
                    std::string svg = "<svg width='144' height='144' xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink'>";
                    svg += "<image x='0' y='0' width='144' height='144' href='data:image/png;base64," + tile +
                           "' xlink:href='data:image/png;base64," + tile + "'/>";
                    svg += "<rect x='10' y='46' width='124' height='52' rx='10' fill='#000000' fill-opacity='0.45' stroke='#2799F0' stroke-opacity='0.55' stroke-width='1.5'/>";
                    svg += "<text x='72' y='65' font-family='Arial' font-size='12' fill='#8A93A3' text-anchor='middle' font-weight='bold' letter-spacing='2'>VERSION</text>";
                    svg += "<text x='72' y='89' font-family='Arial' font-size='21' fill='#E6EAF0' text-anchor='middle' font-weight='bold'>" + XmlEscape(version) + "</text>";
                    svg += "</svg>";
                    if (isTile)
                    {
                        SdSetImage(ctx, svg);
                        SdSetTitle(ctx, "");
                    }
                    else
                    {
                        SdSetImage(ctx, svg, 0);
                        SdSetImage(ctx, svg, 1);
                        SdSetTitle(ctx, "", 0);
                        SdSetTitle(ctx, "", 1);
                    }
                }
                else if (isTile)
                {
                    SdSetImagePng(ctx, tile);
                    SdSetTitle(ctx, "");
                }
                else
                {
                    SdSetImagePng(ctx, tile, 0);
                    SdSetImagePng(ctx, tile, 1);
                    SdSetTitle(ctx, "", 0);
                    SdSetTitle(ctx, "", 1);
                }
                info.lastSvg = marker;
            }
            if (!isTile && info.lastState != 0)
            {
                SdSetState(ctx, 0);
                info.lastState = 0;
            }
            return true;
        }
    }
    if (isTile || unusedSlot)
    {
        static const std::string kBlankSvg =
            "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"144\" height=\"144\" viewBox=\"0 0 144 144\">"
            "<rect width=\"144\" height=\"144\" fill=\"#000000\"/></svg>";
        if (info.lastSvg != kBlankSvg)
        {
            if (isTile)
            {
                SdSetImage(ctx, kBlankSvg);
                SdSetTitle(ctx, "");
            }
            else
            {
                SdSetImage(ctx, kBlankSvg, 0);
                SdSetImage(ctx, kBlankSvg, 1);
                SdSetTitle(ctx, "", 0);
                SdSetTitle(ctx, "", 1);
            }
            info.lastSvg = kBlankSvg;
        }
        if (unusedSlot && info.lastState != 0)
        {
            SdSetState(ctx, 0);
            info.lastState = 0;
        }
        return true;
    }
    return false;
}

// True when a key press must be ignored because the key belongs to the logo.
static bool IsLogoKeyPressBlocked(const std::string& ctx, const std::string& action)
{
    if (action == kTileAction)
        return true;
    if (action != "com.ahlbornbridge.organ.load")
        return false;
    bool logoKey = false;
    {
        std::lock_guard<std::mutex> lk(g_buttonsMutex);
        auto it = g_visibleButtons.find(ctx);
        if (it != g_visibleButtons.end() && IsUnusedOrganSlot(it->second))
            return true;
        logoKey = it != g_visibleButtons.end() && IsLogoKey(it->second);
    }
    return logoKey && IsLogoModeActive();
}

static void RequestPresets(int organIndex)
{
    if (organIndex <= 0)
        return;
    {
        std::lock_guard<std::mutex> pl(g_presetPanelMutex);
        g_presetsRequestedFor = organIndex;
        g_presetsRequestTick = GetTickCount64();
    }
    PipeSend("{\"type\":\"getPresets\",\"index\":" + std::to_string(organIndex) + "}");
}

// Requests the presets of the panel organ when they are missing, or always with force.
static void EnsurePanelPresets(bool force)
{
    int organ = 0;
    bool need = false;
    {
        std::lock_guard<std::mutex> pl(g_presetPanelMutex);
        organ = PanelOrganIndexLocked();
        need = organ > 0 && (force || (g_presetsOrganIndex != organ &&
               (g_presetsRequestedFor != organ || GetTickCount64() - g_presetsRequestTick > 3000)));
    }
    if (need)
        RequestPresets(organ);
}

static void SelectPanelOrgan(int organIndex)
{
    int prev = 0;
    {
        std::lock_guard<std::mutex> pl(g_presetPanelMutex);
        prev = PanelOrganIndexLocked();
        g_panelOrganIndex = organIndex;
        g_presetSelPos = -1;
        g_presetAnimFrom = -1.0;
        g_presetPanelNote.clear();
        g_presetPanelNoteError = false;
    }
    ++g_presetSelGen;
    Log("[SD] preset panel: organ %d selected (was %d)", organIndex, prev);
    RequestPresets(organIndex);
    if (prev > 0 && prev != organIndex)
        UpdateOrganButtons(prev);
    UpdateOrganButtons(organIndex);
    UpdateAllHwDisplays();
}

// {"type":"presets","index":N,"current":c,"list":[{"number":n,"name":"..."},...]}
static void ParsePresetList(const std::string& msg)
{
    int organ = JsonExtractInt(msg, "index");
    int current = JsonExtractInt(msg, "current");
    std::vector<PresetEntry> list;
    std::string listStr = JsonExtractObject(msg, "list");
    size_t pos = 0;
    while (pos < listStr.size())
    {
        size_t objStart = listStr.find('{', pos);
        if (objStart == std::string::npos) break;
        size_t objEnd = listStr.find('}', objStart);
        if (objEnd == std::string::npos) break;
        std::string obj = listStr.substr(objStart, objEnd - objStart + 1);
        PresetEntry e;
        e.number = JsonExtractInt(obj, "number");
        e.name = JsonExtractString(obj, "name");
        if (e.number > 0)
            list.push_back(e);
        pos = objEnd + 1;
    }
    int count = static_cast<int>(list.size());
    {
        std::lock_guard<std::mutex> pl(g_presetPanelMutex);
        // Keep the preset the user is browsing when the same organ's list is refreshed.
        int keepNumber = 0;
        if (organ == g_presetsOrganIndex && g_presetSelPos >= 0 && g_presetSelPos < static_cast<int>(g_presets.size()))
            keepNumber = g_presets[g_presetSelPos].number;
        g_presetsOrganIndex = organ;
        g_presetsCurrent = current;
        g_presets = std::move(list);
        g_presetSelPos = -1;
        g_presetAnimFrom = -1.0;
        if (keepNumber > 0 && keepNumber != current)
        {
            for (int i = 0; i < static_cast<int>(g_presets.size()); ++i)
                if (g_presets[i].number == keepNumber)
                    g_presetSelPos = i;
        }
    }
    Log("[Pipe] presets: organ %d, %d preset(s), current %d", organ, count, current);
    UpdateAllHwDisplays();
}

static void StartPresetSelectionTimeout(unsigned gen)
{
    std::thread([gen]() {
        Sleep(static_cast<DWORD>(kPresetSelTimeoutMs));
        if (g_presetSelGen.load() != gen)
            return;
        bool animate = false;
        {
            std::lock_guard<std::mutex> pl(g_presetPanelMutex);
            if (g_presetSelPos >= 0)
                animate = StartPresetAnimLocked(g_presetSelPos, CurrentPresetPosLocked());
            g_presetSelPos = -1;
        }
        UpdateAllHwDisplays();
        if (animate)
            RunPresetAnimFrames();
    }).detach();
}

// Browses the presets by delta positions (no wrap-around at the ends).
static void MovePresetSelection(int delta)
{
    bool animate = false;
    {
        std::lock_guard<std::mutex> pl(g_presetPanelMutex);
        int organ = PanelOrganIndexLocked();
        if (organ <= 0 || g_presetsOrganIndex != organ || g_presets.empty())
            return;
        int pos = g_presetSelPos >= 0 ? g_presetSelPos : CurrentPresetPosLocked();
        int next = pos + delta;
        if (next < 0) next = 0;
        if (next >= static_cast<int>(g_presets.size())) next = static_cast<int>(g_presets.size()) - 1;
        animate = StartPresetAnimLocked(pos, next);
        g_presetSelPos = next;
        if (g_presetPanelNoteError)
            g_presetPanelNote.clear();
    }
    StartPresetSelectionTimeout(++g_presetSelGen);
    UpdateAllHwDisplays();
    if (animate)
        RunPresetAnimFrames();
}

static void ResetPresetSelection()
{
    bool animate = false;
    {
        std::lock_guard<std::mutex> pl(g_presetPanelMutex);
        if (g_presetSelPos >= 0 && PanelOrganIndexLocked() == g_presetsOrganIndex && !g_presets.empty())
            animate = StartPresetAnimLocked(g_presetSelPos, CurrentPresetPosLocked());
        g_presetSelPos = -1;
    }
    ++g_presetSelGen;
    UpdateAllHwDisplays();
    if (animate)
        RunPresetAnimFrames();
}

// Loads the panel organ with the selected preset (the bridge activates the
// preset first when it is not the one in use).
static void LoadPanelPreset()
{
    int organ = 0, preset = 0, current = 0;
    {
        std::lock_guard<std::mutex> pl(g_presetPanelMutex);
        organ = PanelOrganIndexLocked();
        if (organ > 0 && g_presetsOrganIndex == organ && !g_presets.empty())
        {
            int pos = g_presetSelPos >= 0 ? g_presetSelPos : CurrentPresetPosLocked();
            preset = g_presets[pos].number;
            current = g_presetsCurrent;
        }
    }
    if (organ <= 0 || IsOrganRequesting(organ))
        return;
    char note[64];
    if (preset > 0 && preset != current)
        snprintf(note, sizeof(note), "SWITCHING TO PRESET %02d...", preset);
    else
        snprintf(note, sizeof(note), "LOADING...");
    {
        std::lock_guard<std::mutex> pl(g_presetPanelMutex);
        g_presetPanelNote = note;
        g_presetPanelNoteError = false;
        g_presetPanelNoteTick = GetTickCount64();
    }
    ++g_presetSelGen;
    Log("[SD] preset panel: load organ %d with preset %d (in use %d)", organ, preset, current);
    StartOrganRequest(organ);
    PipeSend("{\"type\":\"loadPreset\",\"index\":" + std::to_string(organ) +
             ",\"preset\":" + std::to_string(preset) + "}");
    UpdateAllHwDisplays();
}

// PRESET page: points the preset browser at the loaded organ and fetches its
// presets when missing. Returns the loaded organ (0 = none).
static int BindPresetPageToLoadedOrgan()
{
    int loaded;
    {
        std::lock_guard<std::mutex> sl(g_stateMutex);
        loaded = g_loadedOrganIndex;
    }
    if (loaded <= 0)
        return 0;
    bool need;
    {
        std::lock_guard<std::mutex> pl(g_presetPanelMutex);
        if (PanelOrganIndexLocked() != loaded)
        {
            g_panelOrganIndex = loaded;
            g_presetSelPos = -1;
            g_presetAnimFrom = -1.0;
        }
        need = g_presetsOrganIndex != loaded &&
               (g_presetsRequestedFor != loaded || GetTickCount64() - g_presetsRequestTick > 3000);
    }
    if (need)
        RequestPresets(loaded);
    return loaded;
}

// PRESET page hold: switches the loaded organ to the selected preset (the
// bridge unloads the organ, activates the preset and loads it again).
static void SwitchLoadedOrganPreset()
{
    int loaded = BindPresetPageToLoadedOrgan();
    if (loaded <= 0)
        return;
    int busy = g_presetSwitchOrgan.load();
    if (busy > 0 && GetTickCount64() - g_presetSwitchTick.load() < kPresetSwitchGuardMs)
    {
        Log("[SD] PRESET page: switch already in progress for organ %d", busy);
        return;
    }
    int preset = 0, current = 0;
    {
        std::lock_guard<std::mutex> pl(g_presetPanelMutex);
        if (g_presetsOrganIndex == loaded && g_presetSelPos >= 0 &&
            g_presetSelPos < static_cast<int>(g_presets.size()))
        {
            preset = g_presets[g_presetSelPos].number;
            current = g_presetsCurrent;
        }
    }
    if (preset <= 0 || preset == current)
        return;
    g_presetSwitchOrgan = loaded;
    g_presetSwitchTick = GetTickCount64();
    Log("[SD] PRESET page: organ %d preset %d -> %d", loaded, current, preset);
    LoadPanelPreset();
}

static size_t Utf8Length(const std::string& s)
{
    size_t n = 0;
    for (unsigned char c : s)
        if ((c & 0xC0) != 0x80)
            ++n;
    return n;
}

// XML-escaped text cut to maxChars code points, with an ellipsis when cut.
static std::string FitTextXml(const std::string& s, size_t maxChars)
{
    if (maxChars < 2 || Utf8Length(s) <= maxChars)
        return XmlEscape(s);
    size_t count = 0, cut = s.size();
    for (size_t i = 0; i < s.size(); ++i)
    {
        if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80)
        {
            if (count == maxChars - 1) { cut = i; break; }
            ++count;
        }
    }
    std::string t = s.substr(0, cut);
    while (!t.empty() && t.back() == ' ')
        t.pop_back();
    return XmlEscape(t) + "&#8230;";
}

// loadedOrgan > 0: PRESET page of the Hauptwerk displays (organ loaded), where
// a held dial switches the preset; segments 0-4 only, display 5 keeps the organ badge.
static std::string BuildPresetPanelSvg(int segment, int loadedOrgan)
{
    const bool loadedPage = loadedOrgan > 0;
    int organ = 0, current = 0, selPos = -1;
    bool havePresets = false;
    std::vector<PresetEntry> presets;
    std::string note;
    bool noteError = false;
    double animFrom = -1.0;
    ULONGLONG animStart = 0;
    {
        std::lock_guard<std::mutex> pl(g_presetPanelMutex);
        organ = loadedPage ? loadedOrgan : PanelOrganIndexLocked();
        havePresets = (g_presetsOrganIndex == organ);
        if (havePresets)
        {
            presets = g_presets;
            current = g_presetsCurrent;
            selPos = PanelOrganIndexLocked() == organ ? g_presetSelPos : -1;
            animFrom = g_presetAnimFrom;
            animStart = g_presetAnimStart;
        }
        if (!g_presetPanelNote.empty() && GetTickCount64() - g_presetPanelNoteTick < kPresetNoteMs)
        {
            note = g_presetPanelNote;
            noteError = g_presetPanelNoteError;
        }
    }
    std::string organName = GetOrganNameByIndex(organ);
    const int n = static_cast<int>(presets.size());
    int curPos = -1;
    for (int i = 0; i < n; ++i)
        if (presets[i].number == current)
            curPos = i;
    if (selPos < 0 || selPos >= n)
        selPos = curPos >= 0 ? curPos : 0;
    const bool pending = n > 0 && presets[selPos].number != current;
    const char* amber = "#f2c230", *green = "#21b07a", *grey = "#8a929c", *red = "#e5393b";
    const char* accent = pending ? amber : green;
    const char* accentFill = pending ? "#2e2608" : "#0e2a1f";

    char buf[1024];
    std::string body = "<rect width='1200' height='100' fill='#0f1115'/>";

    if (havePresets && n > 0)
    {
        // Previous, selected and next preset (dials 3-5) on a drum: entries slide
        // through the fixed selection frame and shrink away from it.
        double shown = PresetShownPos(animFrom, animStart, selPos, GetTickCount64());
        if (shown < -0.5) shown = -0.5;
        if (shown > n - 0.5) shown = n - 0.5;
        snprintf(buf, sizeof(buf),
            "<rect x='606' y='8' width='188' height='84' rx='10' fill='%s' stroke='%s' stroke-width='3'/>",
            accentFill, accent);
        body += buf;
        int base = static_cast<int>(std::floor(shown));
        for (int p = base - 2; p <= base + 3; ++p)
        {
            double d = p - shown;
            double ad = d < 0 ? -d : d;
            if (ad >= 2.0 || p < -1 || p > n)
                continue;
            int cx = static_cast<int>(700 + d * 200 + (d < 0 ? -0.5 : 0.5));
            double scale = 1.0 - 0.2 * ad;
            if (p < 0 || p >= n)
            {
                snprintf(buf, sizeof(buf),
                    "<text x='%d' y='60' font-family='Arial' font-size='%d' font-weight='bold' fill='#3a3f46' text-anchor='middle'>&#8212;</text>",
                    cx, static_cast<int>(24 * scale));
                body += buf;
                continue;
            }
            const bool centre = ad < 0.5;
            const PresetEntry& e = presets[p];
            char numText[16];
            snprintf(numText, sizeof(numText), "%02d", e.number);
            std::string name = e.name.empty() ? std::string("Preset ") + numText : e.name;
            size_t len = Utf8Length(name);
            int nameFs = static_cast<int>((len <= 19 ? 15 : 13) * scale + 0.5);
            snprintf(buf, sizeof(buf),
                "<text x='%d' y='48' font-family='Arial' font-size='%d' font-weight='bold' fill='%s' text-anchor='middle'>%s</text>"
                "<text x='%d' y='76' font-family='Arial' font-size='%d' font-weight='bold' fill='%s' text-anchor='middle'>",
                cx, static_cast<int>(30 * scale + 0.5), centre ? accent : grey, numText,
                cx, nameFs, centre ? "#ffffff" : grey);
            body += buf + FitTextXml(name, 23) + "</text>";
            if (e.number == current)
            {
                if (centre)
                    snprintf(buf, sizeof(buf),
                        "<text x='784' y='24' font-family='Arial' font-size='10' font-weight='bold' fill='%s' text-anchor='end'>IN USE</text>",
                        green);
                else
                    snprintf(buf, sizeof(buf), "<circle cx='%d' cy='22' r='5' fill='%s'/>", cx - 76, green);
                body += buf;
            }
            else if (centre && loadedPage)
            {
                snprintf(buf, sizeof(buf),
                    "<text x='784' y='24' font-family='Arial' font-size='10' font-weight='bold' fill='%s' text-anchor='end'>HOLD TO SWITCH</text>",
                    amber);
                body += buf;
            }
        }
        // Mask entries sliding out of dials 3-5.
        body += "<rect width='400' height='100' fill='#0f1115'/><rect x='1000' width='200' height='100' fill='#0f1115'/>";
    }

    // Organ name (dials 1-2).
    size_t nameLen = Utf8Length(organName);
    int nameSize = nameLen <= 22 ? 26 : (nameLen <= 27 ? 22 : 18);
    body += "<text x='24' y='24' font-family='Arial' font-size='12' font-weight='bold' fill='#8a929c' letter-spacing='1'>ORGAN</text>";
    snprintf(buf, sizeof(buf), "<text x='24' y='58' font-family='Arial' font-size='%d' font-weight='bold' fill='#ffffff'>", nameSize);
    body += buf + FitTextXml(organName, 33) + "</text>";
    if (!note.empty())
        snprintf(buf, sizeof(buf), "<text x='24' y='86' font-family='Arial' font-size='13' font-weight='bold' fill='%s'>%s</text>",
                 noteError ? red : amber, FitTextXml(note, 40).c_str());
    else if (loadedPage)
        snprintf(buf, sizeof(buf), "<text x='24' y='86' font-family='Arial' font-size='13' font-weight='bold' fill='%s'>%s</text>",
                 pending ? amber : grey,
                 n == 0 ? "" : (pending ? "HOLD A DIAL 1 s: ORGAN RELOADS" : "TURN TO BROWSE &#183; HOLD TO SWITCH"));
    else
        snprintf(buf, sizeof(buf), "<text x='24' y='86' font-family='Arial' font-size='13' font-weight='bold' fill='#8a929c'>%s</text>",
                 n > 0 ? "TURN TO BROWSE &#183; PUSH TO LOAD" : "PUSH A DIAL TO LOAD");
    body += buf;
    if (loadedPage && n > 0)
    {
        snprintf(buf, sizeof(buf),
            "<text x='384' y='24' font-family='Arial' font-size='12' font-weight='bold' fill='#8a929c' text-anchor='end' letter-spacing='1'>PRESET <tspan fill='#ffffff'>%d</tspan> / %d</text>",
            selPos + 1, n);
        body += buf;
    }
    for (int x : { 400, 1000 })
    {
        snprintf(buf, sizeof(buf), "<line x1='%d' y1='10' x2='%d' y2='90' stroke='#2a2f36' stroke-width='2'/>", x, x);
        body += buf;
    }

    if (!havePresets || n == 0)
    {
        snprintf(buf, sizeof(buf),
            "<text x='700' y='56' font-family='Arial' font-size='16' font-weight='bold' fill='#8a929c' text-anchor='middle'>%s</text>",
            !havePresets ? "Reading presets..."
                         : (loadedPage ? "No presets for this organ" : "No presets: the organ loads with its current settings"));
        body += buf;
    }

    // Position counter (dial 6).
    body += "<text x='1100' y='26' font-family='Arial' font-size='12' font-weight='bold' fill='#8a929c' text-anchor='middle' letter-spacing='1'>PRESET</text>";
    if (n > 0)
        snprintf(buf, sizeof(buf),
            "<text x='1100' y='62' font-family='Arial' font-size='26' font-weight='bold' fill='#ffffff' text-anchor='middle'>%d <tspan fill='#8a929c' font-size='18'>/ %d</tspan></text>"
            "<text x='1100' y='86' font-family='Arial' font-size='12' font-weight='bold' fill='%s' text-anchor='middle'>%s</text>",
            selPos + 1, n, accent, pending ? "PUSH TO LOAD" : "IN USE");
    else
        snprintf(buf, sizeof(buf),
            "<text x='1100' y='62' font-family='Arial' font-size='26' font-weight='bold' fill='#3a3f46' text-anchor='middle'>&#8212;</text>");
    body += buf;
    int wm = g_hwWindowMode.load();
    if (wm == 1 || wm == 2)
    {
        snprintf(buf, sizeof(buf),
            "<text x='1192' y='12' font-family='Arial' font-size='9' font-weight='bold' fill='#5c636c' text-anchor='end'>HW %s</text>",
            wm == 1 ? "HIDDEN" : "VISIBLE");
        body += buf;
    }

    if (segment < 0) segment = 0;
    if (segment > 5) segment = 5;
    snprintf(buf, sizeof(buf),
        "<svg width='200' height='100' viewBox='%d 0 200 100' xmlns='http://www.w3.org/2000/svg'>",
        segment * 200);
    return std::string(buf) + body + "</svg>";
}

static std::string BuildStatusPanelSvg(int segment)
{
    bool pipe = g_pipeConnected.load();
    bool console = false, hw = false;
    int loaded = 0;
    {
        std::lock_guard<std::mutex> sl(g_stateMutex);
        console = g_consoleConnected;
        hw = g_hauptwerkRunning;
        loaded = g_loadedOrganIndex;
    }

    const char* red = "#e5393b", *gray = "#7a828c", *yellow = "#f2c230", *green = "#21b07a", *blue = "#4da3ff";
    bool booting = pipe && g_consoleBooting.load();
    bool blinkOn = ((GetTickCount64() / 500) % 2) == 0;

    char buf[1024];
    std::string body;
    body += "<rect width='1200' height='100' fill='#0f1115'/>";

    // Organ loading: the whole strip becomes a progress bar with the organ name.
    int loadingIdx = 0, loadingPct = -1;
    if (pipe && loaded <= 0)
    {
        std::vector<OrganEntry> organs;
        {
            std::lock_guard<std::mutex> ol(g_organsMutex);
            organs = g_organs;
        }
        int ri = g_realLoadingIndex.load();
        if (g_realLoadingVisible.load() && ri > 0)
        {
            loadingIdx = ri;
            loadingPct = g_realLoadingProgress.load();
        }
        else
        {
            for (const auto& o : organs)
            {
                int p = -1;
                if (IsOrganLoading(o.index, &p)) { loadingIdx = o.index; loadingPct = p; break; }
            }
        }
        if (loadingIdx > 0)
        {
            std::string name = "Organ " + std::to_string(loadingIdx);
            for (const auto& o : organs)
                if (o.index == loadingIdx) { name = o.name; break; }
            if (loadingPct < 0) loadingPct = 0;
            if (loadingPct > 100) loadingPct = 100;
            int barW = 1120 * loadingPct / 100;
            const bool configReload = g_configPatchReloadActive.load();
            snprintf(buf, sizeof(buf),
                "<text x='40' y='34' font-family='Arial' font-size='15' font-weight='bold' fill='#8a929c'>%s</text>"
                "<text x='1160' y='34' font-family='Arial' font-size='22' font-weight='bold' fill='#f2c230' text-anchor='end'>%d %%</text>"
                "<rect x='40' y='48' width='1120' height='28' rx='6' fill='#22272e'/>"
                "<rect x='40' y='48' width='%d' height='28' rx='6' fill='#f2c230'/>",
                configReload ? "SETUP" : "LOADING", loadingPct, barW);
            body += buf;
            body += "<text x='140' y='34' font-family='Arial' font-size='22' font-weight='bold' fill='#ffffff'>" + XmlEscape(name) + "</text>";
            if (configReload)
                body += "<text x='600' y='95' font-family='Arial' font-size='15' font-weight='bold' fill='#4fc3f7' text-anchor='middle'>New organ: one-time reload to apply the AhlbornBridge configuration</text>";
            else
                body += "<text x='600' y='95' font-family='Arial' font-size='15' font-weight='bold' fill='#ff9b1f' text-anchor='middle'>Hold the organ key to cancel loading</text>";
        }
    }

    // Hauptwerk ready with no organ: the dials become the organ/preset panel.
    if (loadingIdx <= 0 && pipe && hw && loaded <= 0 && !booting && IsPresetPanelVisible())
        return BuildPresetPanelSvg(segment);

    if (loadingIdx <= 0)
    {
        // Three large cells, two dials each: Stream Deck link, console, Hauptwerk.
        struct Cell { const char* label; const char* value; const char* color; const char* hint; bool option; };
        const char* dim = "#3a3f46";
        Cell cells[3] = {
            { "STREAM DECK LINK", pipe ? "CONNECTED" : "OFFLINE", pipe ? green : red,
              pipe ? "" : "Start AhlbornBridge", false },
            { "CONSOLE &#183; AHLBORN SL 250",
              !pipe ? "&#8212;" : (booting ? "BOOTING..." : (console ? "ON" : "OFF")),
              !pipe ? gray : (booting ? (blinkOn ? yellow : dim) : (console ? green : red)),
              (pipe && !console && !booting) ? "Switch on to start" : "", false },
            { "HAUPTWERK START", "&#8212;", gray, "", false },
        };
        const int startHidden = g_hwStartHidden.load();
        const int wm = g_hwWindowMode.load();
        if (!pipe)
            ;
        else if (booting || (console && !hw))
            cells[2] = { "HAUPTWERK", "STARTING...", blinkOn ? yellow : dim, "", false };
        else if (hw && wm != 0)
            cells[2] = { "HAUPTWERK WINDOW", wm == 2 ? "VISIBLE" : "HIDDEN", blue, "PUSH DIAL TO SHOW / HIDE", true };
        else if (hw)
            cells[2] = { "HAUPTWERK", loaded > 0 ? "ORGAN LOADED" : "RUNNING", green, "", false };
        else if (startHidden >= 0)
            cells[2] = { "HAUPTWERK START", startHidden ? "HIDDEN" : "VISIBLE", blue, "PUSH DIAL TO CHANGE", true };

        // Visible length of a value, counting an XML entity as one character.
        auto visibleLen = [](const char* s) {
            int n = 0;
            for (const char* p = s; *p; ++p, ++n)
                if (*p == '&') { while (*p && *p != ';') ++p; if (!*p) break; }
            return n;
        };

        for (int i = 0; i < 3; ++i)
        {
            const int x0 = i * 400, cx = x0 + 200;
            const Cell& c = cells[i];
            if (i > 0)
            {
                snprintf(buf, sizeof(buf), "<line x1='%d' y1='12' x2='%d' y2='88' stroke='#2a2f36' stroke-width='2'/>", x0, x0);
                body += buf;
            }
            snprintf(buf, sizeof(buf),
                "<text x='%d' y='24' font-family='Arial' font-size='15' font-weight='bold' fill='#8a929c' "
                "text-anchor='middle' letter-spacing='1'>%s</text>", cx, c.label);
            body += buf;
            if (c.option)
            {
                // Selectable option: framed value.
                snprintf(buf, sizeof(buf),
                    "<rect x='%d' y='33' width='240' height='44' rx='10' fill='#0e1c2e' stroke='%s' stroke-width='3'/>"
                    "<text x='%d' y='66' font-family='Arial' font-size='30' font-weight='bold' fill='#ffffff' text-anchor='middle'>%s</text>",
                    cx - 120, c.color, cx, c.value);
            }
            else
            {
                // Status: dot + value, centred as a group.
                int textW = visibleLen(c.value) * 20;
                int start = cx - (textW + 34) / 2;
                snprintf(buf, sizeof(buf),
                    "<circle cx='%d' cy='56' r='11' fill='%s'/>"
                    "<text x='%d' y='67' font-family='Arial' font-size='30' font-weight='bold' fill='%s'>%s</text>",
                    start + 11, c.color, start + 34, c.color, c.value);
            }
            body += buf;
            if (*c.hint)
            {
                snprintf(buf, sizeof(buf),
                    "<text x='%d' y='94' font-family='Arial' font-size='13' font-weight='bold' fill='#8a929c' text-anchor='middle'>%s</text>",
                    cx, c.hint);
                body += buf;
            }
        }
    }

    if (segment < 0) segment = 0;
    if (segment > 5) segment = 5;
    snprintf(buf, sizeof(buf),
        "<svg width='200' height='100' viewBox='%d 0 200 100' xmlns='http://www.w3.org/2000/svg'>",
        segment * 200);
    return std::string(buf) + body + "</svg>";
}

// Returns the number of displays actually updated.
static int UpdateAllHwDisplays()
{
    int sent = 0;
    std::map<std::string, int> statusDisplays;
    {
        std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
        statusDisplays = g_statusDisplayByContext;
    }
    for (const auto& [ctx, idx] : statusDisplays)
    {
        std::string svg = BuildStatusPanelSvg(idx);
        {
            std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
            auto& last = g_hwLastSvgByContext[ctx];
            if (last == svg) continue;
            last = svg;
        }
        SdSetFeedback(ctx, svg);
        ++sent;
    }

    std::map<std::string, int> displays;
    {
        std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
        displays = g_hwDisplayIndexByContext;
    }
    for (const auto& [ctx, idx] : displays)
    {
        std::string svg = BuildHwDisplaySvg(idx);
        {
            std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
            auto& last = g_hwLastSvgByContext[ctx];
            if (last == svg) continue;
            last = svg;
        }
        SdSetFeedback(ctx, svg);
        ++sent;
    }
    return sent;
}

static std::string ResolveSwitchTitle(int switchIndex, const std::string& cachedName)
{
    if (switchIndex == 0)
        return "Empty";
    if (!g_pipeConnected.load())
        return "Disconnected.";

    {
        std::lock_guard<std::mutex> lk(g_switchesMutex);
        for (const auto& s : g_switches)
        {
            if (s.index == switchIndex)
                return s.name;
        }
    }
    if (!cachedName.empty())
        return cachedName;
    return "SWITCH " + std::to_string(switchIndex);
}

static std::string ResolveActiveSensingTitle()
{
    return "CONSOLE";
}

// ─── Update all visible buttons ─────────────────────────────────────────

static void UpdateAllButtons()
{
    UpdateAllHwDisplays();
    const bool logoMode = IsLogoModeActive();
    std::lock_guard<std::mutex> lk(g_buttonsMutex);
    int loaded = 0;
    bool loadedUsesVstLink = false;
    bool altiverbUiOpen = false;
    bool consoleConnected = false;
    bool hauptwerkRunning = false;
    {
        std::lock_guard<std::mutex> sl(g_stateMutex);
        loaded = g_loadedOrganIndex;
        loadedUsesVstLink = g_loadedOrganUsesVstLink;
        altiverbUiOpen = g_altiverbUiOpen;
        consoleConnected = g_consoleConnected;
        hauptwerkRunning = g_hauptwerkRunning;
    }

    Log("[UpdateAllButtons] visibleButtons=%d  loadedOrganIndex=%d",
        (int)g_visibleButtons.size(), loaded);

    const int panelOrgan = (g_pipeConnected.load() && hauptwerkRunning && loaded <= 0) ? GetPanelOrganIndex() : 0;

    for (auto& [ctx, info] : g_visibleButtons)
    {
        // IR church buttons render a static thumbnail set in willAppear; skip them.
        if (info.action == "com.ahlbornbridge.ir")
            continue;
        // +XL logo pieces (console off) and blank tile keys.
        if (RenderLogoKey(ctx, info, logoMode))
            continue;
        // Audio level (VU) meter buttons are driven by OSC level updates and
        // render their own caption/bar; redraw with the last known level so they
        // never fall back to the generic "Empty" organ look.
        if (info.action == "com.ahlbornbridge.levelmeter")
        {
            std::string ch = info.meterChannel.empty() ? std::string("AUDIO_FRONT_L") : info.meterChannel;
            float level = 0.0f, dB = -60.0f, peakDb = -60.0f;
            {
                std::lock_guard<std::mutex> ml(g_levelByChannelMutex);
                auto lit = g_levelByChannel.find(ch);
                if (lit != g_levelByChannel.end())
                {
                    level = lit->second.first;
                    dB = lit->second.second;
                }
                auto pit = g_peakHoldByChannel.find(ch);
                if (pit != g_peakHoldByChannel.end())
                    peakDb = pit->second;
            }
            std::string svg = BuildLevelMeterSvg(level, dB, MeterChannelLabel(ch), peakDb);
            if (svg != info.lastSvg)
            {
                SdSetImage(ctx, svg, 0);
                SdSetTitle(ctx, "", 0);
                info.lastSvg = svg;
            }
            continue;
        }
        bool isSwitchAction = (info.action == "com.ahlbornbridge.switch");
        bool isActiveSensingAction = (info.action == "com.ahlbornbridge.activesensing");
        // For a "current organ" button, resolve to whatever organ is loaded now.
        int effectiveOrganIndex = info.currentOrgan ? loaded : info.organIndex;
        int switchChannel = 0;
        if (isSwitchAction)
        {
            std::lock_guard<std::mutex> sk(g_switchesMutex);
            for (const auto& s : g_switches)
            {
                if (s.index == info.switchIndex)
                {
                    switchChannel = s.channel;
                    break;
                }
            }
        }
        std::string title = isActiveSensingAction
            ? ResolveActiveSensingTitle()
            : (isSwitchAction ? ResolveSwitchTitle(info.switchIndex, info.organName)
                              : ResolveButtonTitle(effectiveOrganIndex, info.organName));

        if (!isActiveSensingAction && !info.currentOrgan && title != info.organName && title != "Empty" && title != "Disconnected."
            && title.rfind(isSwitchAction ? "SWITCH " : "ORGAN ", 0) != 0)
        {
            info.organName = title;
            std::string settingsJson = isSwitchAction
                ? ("{\"switchIndex\":" + std::to_string(info.switchIndex) + ",\"switchName\":\"" + EscapeJson(title) + "\"}")
                : ("{\"organIndex\":" + std::to_string(info.organIndex) + ",\"organName\":\"" + EscapeJson(title) + "\"}");
            SdSetSettings(ctx, settingsJson);
        }
        else if (!isSwitchAction && !isActiveSensingAction && !info.currentOrgan && !info.organName.empty()
                 && IsRemovedOrganIndex(info.organIndex))
        {
            // Organ removed from OrganDefinitions: drop the stale name saved in the key.
            info.organName.clear();
            SdSetSettings(ctx, "{\"organIndex\":" + std::to_string(info.organIndex) + ",\"organName\":\"\"}");
        }

        int st = isActiveSensingAction
            ? (g_activeSensingEnabledState.load() ? 1 : 0)
            : (isSwitchAction
                ? (info.switchIsOn ? 1 : 0)
                : ((effectiveOrganIndex == loaded && loaded > 0) ? 1 : 0));
        int loadingProgress = 0;
        bool isLoading = (!isSwitchAction && !isActiveSensingAction) && (st == 0) && IsOrganLoading(effectiveOrganIndex, &loadingProgress);
        bool isRequest = (!isSwitchAction && !isActiveSensingAction) && (st == 0) && !isLoading && IsOrganRequesting(effectiveOrganIndex);
        bool requestBlinkOn = ((GetTickCount64() / 350ULL) % 2ULL) == 0ULL;
        bool biduleBlinkPhase = ((GetTickCount64() / 350ULL) % 2ULL) == 0ULL;
        bool forceRequestVisual = (!isSwitchAction && !isActiveSensingAction) && (st == 1) && loadedUsesVstLink && g_biduleSplashActive && biduleBlinkPhase;
        bool isOrganAction = !isSwitchAction && !isActiveSensingAction;
        int holdProgress = isOrganAction ? GetOrganHoldProgress(effectiveOrganIndex) : -1;
        bool unloadPending = isOrganAction && (((st == 1) && IsUnloadPending(effectiveOrganIndex)) ||
                                               (isLoading && IsCancelPending(effectiveOrganIndex)));
        std::string svg = isActiveSensingAction
            ? BuildConsolePowerButtonSvg(title, st == 1)
            : (isSwitchAction
                ? BuildSwitchButtonSvg(title, st == 1, switchChannel)
                : BuildButtonSvg(title, st == 1, st == 1 && loadedUsesVstLink, consoleConnected, hauptwerkRunning, isLoading, loadingProgress, isRequest || forceRequestVisual, requestBlinkOn, (st == 1 && loadedUsesVstLink && altiverbUiOpen), g_audioClipping.load(), requestBlinkOn, IsClipLatched(effectiveOrganIndex), holdProgress, unloadPending, isOrganAction && panelOrgan > 0 && effectiveOrganIndex == panelOrgan));
        if (svg != info.lastSvg)
        {
            SdSetImage(ctx, svg, 0);
            SdSetImage(ctx, svg, 1);
            SdSetTitle(ctx, "", 0);
            SdSetTitle(ctx, "", 1);
            info.lastSvg = svg;
        }
        if (st != info.lastState)
        {
            SdSetState(ctx, st);
            info.lastState = st;
        }
    }
}

// ─── Update a single button by context

static void UpdateButtonForContext(const std::string& context, int organIndex)
{
    {
        const bool logoMode = IsLogoModeActive();
        std::lock_guard<std::mutex> lk(g_buttonsMutex);
        auto it = g_visibleButtons.find(context);
        if (it != g_visibleButtons.end() && RenderLogoKey(context, it->second, logoMode))
            return;
    }
    std::string cachedName;
    std::string action;
    int switchIndex = 0;
    bool switchIsOn = false;
    bool currentOrgan = false;
    {
        std::lock_guard<std::mutex> lk(g_buttonsMutex);
        auto it = g_visibleButtons.find(context);
        if (it != g_visibleButtons.end())
        {
            cachedName = it->second.organName;
            action = it->second.action;
            switchIndex = it->second.switchIndex;
            switchIsOn = it->second.switchIsOn;
            currentOrgan = it->second.currentOrgan;
        }
    }
    // Audio level (VU) meter buttons render their own caption/bar; never apply
    // the generic organ/switch rendering path to them.
    if (action == "com.ahlbornbridge.levelmeter")
    {
        std::string ch;
        {
            std::lock_guard<std::mutex> lk(g_buttonsMutex);
            auto it = g_visibleButtons.find(context);
            if (it != g_visibleButtons.end())
                ch = it->second.meterChannel;
        }
        if (ch.empty()) ch = "AUDIO_FRONT_L";
        float level = 0.0f, dB = -60.0f, peakDb = -60.0f;
        {
            std::lock_guard<std::mutex> ml(g_levelByChannelMutex);
            auto lit = g_levelByChannel.find(ch);
            if (lit != g_levelByChannel.end())
            {
                level = lit->second.first;
                dB = lit->second.second;
            }
            auto pit = g_peakHoldByChannel.find(ch);
            if (pit != g_peakHoldByChannel.end())
                peakDb = pit->second;
        }
        SdSetImage(context, BuildLevelMeterSvg(level, dB, MeterChannelLabel(ch), peakDb), 0);
        SdSetTitle(context, "", 0);
        return;
    }
    bool isSwitchAction = (action == "com.ahlbornbridge.switch");
    bool isActiveSensingAction = (action == "com.ahlbornbridge.activesensing");
    int switchChannel = 0;
    if (isSwitchAction && switchIndex > 0)
    {
        std::lock_guard<std::mutex> sk(g_switchStateMutex);
        auto stIt = g_currentSwitchStateByIndex.find(switchIndex);
        if (stIt != g_currentSwitchStateByIndex.end())
            switchIsOn = stIt->second;
    }
    if (isSwitchAction)
    {
        std::lock_guard<std::mutex> sk(g_switchesMutex);
        for (const auto& s : g_switches)
        {
            if (s.index == switchIndex)
            {
                switchChannel = s.channel;
                break;
            }
        }
    }
    std::string title = isActiveSensingAction
        ? ResolveActiveSensingTitle()
        : (isSwitchAction ? ResolveSwitchTitle(switchIndex, cachedName)
                          : ResolveButtonTitle(organIndex, cachedName));

    int loaded;
    bool loadedUsesVstLink;
    bool altiverbUiOpen;
    bool consoleConnected;
    bool hauptwerkRunning;
    {
        std::lock_guard<std::mutex> sl(g_stateMutex);
        loaded = g_loadedOrganIndex;
        loadedUsesVstLink = g_loadedOrganUsesVstLink;
        altiverbUiOpen = g_altiverbUiOpen;
        consoleConnected = g_consoleConnected;
        hauptwerkRunning = g_hauptwerkRunning;
    }
    // For a "current organ" button, resolve to whatever organ is loaded now.
    if (currentOrgan)
    {
        organIndex = loaded;
        if (!isSwitchAction && !isActiveSensingAction)
            title = ResolveButtonTitle(organIndex, cachedName);
    }
    bool isLoaded = isActiveSensingAction
        ? g_activeSensingEnabledState.load()
        : (isSwitchAction ? switchIsOn : (organIndex == loaded && loaded > 0));
    int loadingProgress = 0;
    bool isLoading = !isSwitchAction && !isActiveSensingAction && !isLoaded && IsOrganLoading(organIndex, &loadingProgress);
    bool isRequest = !isSwitchAction && !isActiveSensingAction && !isLoaded && !isLoading && IsOrganRequesting(organIndex);
    bool requestBlinkOn = ((GetTickCount64() / 350ULL) % 2ULL) == 0ULL;
    bool biduleBlinkPhase = ((GetTickCount64() / 350ULL) % 2ULL) == 0ULL;
    bool forceRequestVisual = !isSwitchAction && !isActiveSensingAction && isLoaded && loadedUsesVstLink && g_biduleSplashActive && biduleBlinkPhase;
    bool requestBlinkState = forceRequestVisual ? biduleBlinkPhase : requestBlinkOn;
    bool isOrganAction = !isSwitchAction && !isActiveSensingAction;
    int holdProgress = isOrganAction ? GetOrganHoldProgress(organIndex) : -1;
    bool unloadPending = isOrganAction && ((isLoaded && IsUnloadPending(organIndex)) ||
                                           (isLoading && IsCancelPending(organIndex)));
    bool panelSelected = isOrganAction && organIndex > 0 && g_pipeConnected.load() && hauptwerkRunning && loaded <= 0 &&
                         organIndex == GetPanelOrganIndex();
    std::string svg = isActiveSensingAction
        ? BuildConsolePowerButtonSvg(title, isLoaded)
        : (isSwitchAction
            ? BuildSwitchButtonSvg(title, isLoaded, switchChannel)
            : BuildButtonSvg(title, isLoaded, isLoaded && loadedUsesVstLink, consoleConnected, hauptwerkRunning, isLoading, loadingProgress, isRequest || forceRequestVisual, requestBlinkState, (isLoaded && loadedUsesVstLink && altiverbUiOpen), g_audioClipping.load(), requestBlinkState, IsClipLatched(organIndex), holdProgress, unloadPending, panelSelected));
    int newState = isLoaded ? 1 : 0;
    {
        std::lock_guard<std::mutex> lk(g_buttonsMutex);
        auto it = g_visibleButtons.find(context);
        if (it != g_visibleButtons.end())
        {
            if (svg != it->second.lastSvg)
            {
                SdSetImage(context, svg, 0);
                SdSetImage(context, svg, 1);
                SdSetTitle(context, "", 0);
                SdSetTitle(context, "", 1);
                it->second.lastSvg = svg;
            }
            if (newState != it->second.lastState)
            {
                SdSetState(context, newState);
                it->second.lastState = newState;
            }
            return;
        }
    }
    SdSetImage(context, svg, 0);
    SdSetImage(context, svg, 1);
    SdSetTitle(context, "", 0);
    SdSetTitle(context, "", 1);
    SdSetState(context, newState);
}

// Redraws every visible key, on all connected devices, that represents the
// given organ (including "current organ" keys while that organ is loaded).
static void UpdateOrganButtons(int organIndex)
{
    if (organIndex <= 0)
        return;
    int loaded = 0;
    {
        std::lock_guard<std::mutex> sl(g_stateMutex);
        loaded = g_loadedOrganIndex;
    }
    std::vector<std::string> contexts;
    {
        std::lock_guard<std::mutex> lk(g_buttonsMutex);
        for (const auto& [ctx, info] : g_visibleButtons)
        {
            if (info.action == "com.ahlbornbridge.ir" || info.action == "com.ahlbornbridge.levelmeter" ||
                info.action == "com.ahlbornbridge.switch" || info.action == "com.ahlbornbridge.activesensing")
                continue;
            if ((info.currentOrgan ? loaded : info.organIndex) == organIndex)
                contexts.push_back(ctx);
        }
    }
    for (const auto& ctx : contexts)
        UpdateButtonForContext(ctx, organIndex);
}

// ─── Named pipe communication

static void SendDspReverbTime(int di, float pct)
{
    char vbuf[32];
    snprintf(vbuf, sizeof(vbuf), "%.6f", RvrbTimePctToValue(pct));
    PipeSend(std::string("{\"type\":\"biduleOscFloat\",\"address\":\"/") + DspIndexToTarget(di) +
             "/RvrbTime\",\"value\":" + vbuf + "}");
    Log("[SD] hwdisplay: %s Reverb Time -> %.0f %% (%s)", DspIndexToTarget(di), pct, vbuf);
}

// Sets one EQ band/output locally and in Bidule (/EQ_xxx/EQAn, 0..1 = -12..+12 dB).
static void SetEqBand(int ei, int band, float db)
{
    {
        std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
        g_eq[ei].known[band] = true;
        g_eq[ei].db[band] = db;
        g_eq[ei].sentTick[band] = GetTickCount64();
    }
    char vbuf[32];
    snprintf(vbuf, sizeof(vbuf), "%.6f", EqDbToValue(db));
    PipeSend(std::string("{\"type\":\"biduleOscFloat\",\"address\":\"/") + kEqTargets[ei] + "/" + kEqParams[band] +
             "\",\"value\":" + vbuf + "}");
    Log("[SD] hwdisplay: %s %s -> %.1f dB (%s)", kEqTargets[ei], kEqParams[band], db, vbuf);
}

// Every band and OUT of the given EQ back to 0 dB.
static void ResetWholeEq(int ei)
{
    {
        std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
        ActivateEqLocked(ei);
        g_eqEdit[ei] = false;
    }
    for (int b = 0; b < kEqBands; ++b)
        SetEqBand(ei, b, 0.0f);
    Log("[SD] hwdisplay: %s all bands reset to 0 dB", kEqTargets[ei]);
}

// Opens/closes the plugin window of the EQ in use (/EQ_xxx/Open_UI 1/0).
static void ToggleEqUi()
{
    int ei;
    bool open;
    {
        std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
        ei = g_eqLast;
        g_eqUiOpen[ei] = !g_eqUiOpen[ei];
        open = g_eqUiOpen[ei];
    }
    PipeSend(std::string("{\"type\":\"biduleOscFloat\",\"address\":\"/") + kEqTargets[ei] +
             "/Open_UI\",\"value\":" + (open ? "1" : "0") + "}");
    Log("[SD] hwdisplay: %s Open_UI -> %d", kEqTargets[ei], open ? 1 : 0);
}

static void PipeSend(const std::string& json)
{
    std::lock_guard<std::mutex> lk(g_pipeMutex);
    if (g_pipe == INVALID_HANDLE_VALUE)
    {
        Log("[Pipe] PipeSend: pipe not connected, dropping: %.200s", json.c_str());
        return;
    }
    std::string msg = json + "\n";
    DWORD written = 0;
    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    BOOL ok = WriteFile(g_pipe, msg.c_str(), (DWORD)msg.size(), &written, &ov);
    if (!ok && GetLastError() == ERROR_IO_PENDING)
    {
        DWORD wait = WaitForSingleObject(ov.hEvent, 5000);
        if (wait == WAIT_OBJECT_0)
            ok = GetOverlappedResult(g_pipe, &ov, &written, FALSE);
        else
        {
            CancelIo(g_pipe);
            Log("[Pipe] PipeSend TIMEOUT: %.200s", json.c_str());
            CloseHandle(ov.hEvent);
            return;
        }
    }
    CloseHandle(ov.hEvent);
    if (!ok)
        Log("[Pipe] PipeSend FAILED (err=%lu written=%lu): %.200s", GetLastError(), written, json.c_str());
    else
        Log("[Pipe] PipeSend OK (%lu bytes): %.200s", written, json.c_str());
}

static bool ConnectPipe()
{
    std::lock_guard<std::mutex> lk(g_pipeMutex);
    if (g_pipe != INVALID_HANDLE_VALUE)
    {
        CloseHandle(g_pipe);
        g_pipe = INVALID_HANDLE_VALUE;
    }

    g_pipe = CreateFileW(
        L"\\\\.\\pipe\\AhlbornBridge",
        GENERIC_READ | GENERIC_WRITE,
        0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);

    if (g_pipe == INVALID_HANDLE_VALUE)
    {
        // Only log occasionally to avoid flooding
        static int failCount = 0;
        if (++failCount % 15 == 1)
            Log("[Pipe] ConnectPipe failed (attempt %d): %lu", failCount, GetLastError());
        return false;
    }

    DWORD mode = PIPE_READMODE_BYTE;
    SetNamedPipeHandleState(g_pipe, &mode, nullptr, nullptr);
    g_pipeConnected = true;
    Log("[Pipe] Connected to AhlbornBridge");
    return true;
}

// Parse organ list: {"type":"organs","list":[{"index":1,"name":"..."},...]
static void ParseOrganList(const std::string& json)
{
    std::string listStr = JsonExtractObject(json, "list");
    if (listStr.empty()) return;

    std::vector<OrganEntry> organs;
    size_t pos = 0;
    while (pos < listStr.size())
    {
        size_t objStart = listStr.find('{', pos);
        if (objStart == std::string::npos) break;
        size_t objEnd = listStr.find('}', objStart);
        if (objEnd == std::string::npos) break;
        std::string obj = listStr.substr(objStart, objEnd - objStart + 1);

        OrganEntry e;
        e.index = JsonExtractInt(obj, "index");
        e.name = JsonExtractString(obj, "name");
        if (e.index > 0)
            organs.push_back(e);

        pos = objEnd + 1;
    }

    int count = (int)organs.size();
    std::vector<OrganEntry> oldOrgans;
    {
        std::lock_guard<std::mutex> lk(g_organsMutex);
        oldOrgans = std::move(g_organs);
        g_organs = organs;
    }
    g_organListReceived = true;

    // Installed indexes follow the alphabetical order of the organ definitions, so
    // installing/removing an organ can shift them: the preset panel (organ pick,
    // last organ, preset cache) is keyed by index and must follow the organ names.
    auto nameAt = [](const std::vector<OrganEntry>& list, int index) -> const std::string* {
        for (const auto& e : list)
            if (e.index == index)
                return &e.name;
        return nullptr;
    };
    auto indexOf = [](const std::vector<OrganEntry>& list, const std::string& name) {
        for (const auto& e : list)
            if (e.name == name)
                return e.index;
        return 0;
    };
    bool listChanged = oldOrgans.size() != organs.size();
    for (size_t i = 0; !listChanged && i < organs.size(); ++i)
    {
        const std::string* oldName = nameAt(oldOrgans, organs[i].index);
        listChanged = !oldName || *oldName != organs[i].name;
    }
    if (listChanged && !oldOrgans.empty())
    {
        // A newly installed organ becomes the panel organ (ready to be loaded).
        int addedIndex = 0;
        for (const auto& e : organs)
            if (indexOf(oldOrgans, e.name) == 0)
            {
                addedIndex = e.index;
                break;
            }
        auto remap = [&](int oldIndex) {
            const std::string* name = oldIndex > 0 ? nameAt(oldOrgans, oldIndex) : nullptr;
            return name ? indexOf(organs, *name) : 0;
        };
        int panel = 0, last = 0;
        {
            std::lock_guard<std::mutex> pl(g_presetPanelMutex);
            g_panelOrganIndex = addedIndex > 0 ? addedIndex : remap(g_panelOrganIndex);
            g_lastOrganIndex = remap(g_lastOrganIndex);
            g_presetsOrganIndex = 0;
            g_presetsCurrent = 0;
            g_presets.clear();
            g_presetsRequestedFor = 0;
            g_presetSelPos = -1;
            g_presetAnimFrom = -1.0;
            g_presetPanelNote.clear();
            g_presetPanelNoteError = false;
            panel = g_panelOrganIndex;
            last = g_lastOrganIndex;
        }
        ++g_presetSelGen;
        Log("[Pipe] ParseOrganList: organ list changed -> preset panel organ=%d (added=%d) last=%d, presets reloaded",
            panel, addedIndex, last);
    }

    Log("[Pipe] ParseOrganList: received %d organs", count);
    UpdateAllButtons();
    if (listChanged && !oldOrgans.empty())
    {
        if (g_pipeConnected)
            EnsurePanelPresets(true);
        UpdateAllHwDisplays();
    }
}

static void ParseSwitchList(const std::string& json)
{
    std::string listStr = JsonExtractObject(json, "switches");
    if (listStr.empty()) return;

    std::vector<SwitchEntry> switches;
    size_t pos = 0;
    while (pos < listStr.size())
    {
        size_t objStart = listStr.find('{', pos);
        if (objStart == std::string::npos) break;
        size_t objEnd = listStr.find('}', objStart);
        if (objEnd == std::string::npos) break;
        std::string obj = listStr.substr(objStart, objEnd - objStart + 1);

        SwitchEntry e;
        e.index = JsonExtractInt(obj, "index");
        e.name = JsonExtractString(obj, "name");
        e.channel = JsonExtractInt(obj, "channel");
        e.cc = JsonExtractInt(obj, "cc");
        e.valueOn = JsonExtractInt(obj, "valueOn");
        e.valueOff = JsonExtractInt(obj, "valueOff");
        e.momentary = (JsonExtractInt(obj, "momentary") != 0);
        if (e.index > 0)
            switches.push_back(e);

        pos = objEnd + 1;
    }

    int count = (int)switches.size();
    {
        std::lock_guard<std::mutex> lk(g_switchesMutex);
        g_switches = std::move(switches);
    }
    {
        std::lock_guard<std::mutex> lk(g_switchStateMutex);
        for (const auto& s : g_switches)
        {
            if (g_currentSwitchStateByIndex.find(s.index) == g_currentSwitchStateByIndex.end())
                g_currentSwitchStateByIndex[s.index] = false;
        }
    }

    Log("[Pipe] ParseSwitchList: received %d switches", count);

    std::vector<std::pair<std::string, std::string>> targets;
    {
        std::lock_guard<std::mutex> lk(g_buttonsMutex);
        for (const auto& [ctx, info] : g_visibleButtons)
        {
            if (info.action == "com.ahlbornbridge.switch")
                targets.push_back({ ctx, info.action });
        }
    }

    std::string payload = BuildSwitchesPayload();
    for (const auto& target : targets)
        SdSendToPropertyInspector(target.first, target.second, payload);

    // Persiste il flag momentary nelle settings di ogni pulsante switch visibile
    {
        std::lock_guard<std::mutex> lk(g_buttonsMutex);
        for (const auto& [ctx, info] : g_visibleButtons)
        {
            if (info.action != "com.ahlbornbridge.switch") continue;
            int idx = 0;
            {
                // recupera switchIndex dalle settings correnti tramite g_switches
                std::lock_guard<std::mutex> sk(g_switchesMutex);
                for (const auto& s : g_switches)
                {
                    // cerca per nome nel buttonInfo non disponibile qui;
                    // usiamo un secondo loop separato sotto
                    (void)s;
                }
            }
        }
    }
    // Aggiorna settings momentary per tutti i pulsanti switch visibili
    {
        std::vector<std::pair<std::string,int>> ctxSwitchIndex;
        {
            std::lock_guard<std::mutex> lk(g_buttonsMutex);
            for (const auto& [ctx, info] : g_visibleButtons)
            {
                if (info.action == "com.ahlbornbridge.switch" && info.switchIndex > 0)
                    ctxSwitchIndex.push_back({ctx, info.switchIndex});
            }
        }
        std::lock_guard<std::mutex> sk(g_switchesMutex);
        for (const auto& [ctx, sidx] : ctxSwitchIndex)
        {
            for (const auto& s : g_switches)
            {
                if (s.index == sidx)
                {
                    std::string sj = "{\"switchIndex\":" + std::to_string(s.index)
                        + ",\"switchName\":\"" + EscapeJson(s.name) + "\""
                        + ",\"switchIsOn\":false"
                        + ",\"momentary\":" + (s.momentary ? "true" : "false") + "}";
                    SdSetSettings(ctx, sj);
                    break;
                }
            }
        }
    }
}

// Re-renders every visible IR church button, applying the current highlight.
static void RefreshIrChurchHighlights()
{
    std::string current;
    {
        std::lock_guard<std::mutex> hl(g_highlightedChurchMutex);
        current = g_highlightedChurch;
    }

    // Snapshot the visible IR buttons so we don't hold g_buttonsMutex during I/O.
    std::vector<std::pair<std::string, ButtonInfo>> irButtons;
    {
        std::lock_guard<std::mutex> lk(g_buttonsMutex);
        for (const auto& [ctx, info] : g_visibleButtons)
        {
            if (info.action == "com.ahlbornbridge.ir")
                irButtons.push_back({ ctx, info });
        }
    }

    // DSPs in Bypass: no church is in use, every church key is shown disabled.
    const bool bypass = g_dspBypass.load();
    for (const auto& [ctx, info] : irButtons)
    {
        bool highlighted = !bypass && !current.empty() &&
                           _stricmp(current.c_str(), info.organName.c_str()) == 0;
        bool dimmed = bypass || (!current.empty() && !highlighted);
        std::string png = GetChurchThumbnailBase64(info.thumbnail);
        std::string svg;
        if (!png.empty())
            svg = BuildIrButtonSvg(png, info.organName, highlighted, dimmed);
        else
            svg = "<svg width='144' height='144' xmlns='http://www.w3.org/2000/svg'>"
                  "<rect x='0' y='0' width='144' height='144' fill='#000000'/></svg>";
        SdSetImage(ctx, svg, 0);
        SdSetTitle(ctx, "", 0);
    }
    Log("[SD] RefreshIrChurchHighlights: church='%s' buttons=%d", current.c_str(), (int)irButtons.size());
}

// Applies the DSP Bypass state reported by the bridge and redraws the affected keys.
static void SetDspBypass(bool bypass)
{
    if (g_dspBypass.exchange(bypass) == bypass)
        return;
    Log("[SD] DSPs %s", bypass ? "in BYPASS: church keys disabled" : "processing: church keys enabled");
    // The DSP pages of the dials cannot be selected in Bypass: go back to Hauptwerk.
    if (bypass && g_hwMain.load() > MAIN_HAUPTWERK)
    {
        g_hwMain = MAIN_HAUPTWERK;
        Log("[SD] DSPs in BYPASS -> main mode back to %s", MainModeName(MAIN_HAUPTWERK).c_str());
    }
    RefreshIrChurchHighlights();
    UpdateAllButtons();
}

static void HandlePipeMessage(const std::string& msg)
{
    if (msg.find("\"state\"") == std::string::npos && msg.find("\"level") == std::string::npos)
        Log("[Pipe] HandlePipeMessage: %.200s", msg.c_str());
    if (msg.find("\"type\":\"presets\"") != std::string::npos)
    {
        ParsePresetList(msg);
    }
    else if (msg.find("\"type\":\"presetLoad\"") != std::string::npos)
    {
        int organ = JsonExtractInt(msg, "index");
        if (!JsonExtractBool(msg, "ok", false))
        {
            std::string err = JsonExtractString(msg, "error");
            {
                std::lock_guard<std::mutex> pl(g_presetPanelMutex);
                g_presetPanelNote = "NOT LOADED: " + (err.empty() ? std::string("error") : err);
                g_presetPanelNoteError = true;
                g_presetPanelNoteTick = GetTickCount64();
            }
            Log("[Pipe] presetLoad failed for organ %d: %s", organ, err.c_str());
            g_presetSwitchOrgan = 0;
            StopOrganRequest(organ);
            UpdateAllHwDisplays();
        }
    }
    else if (msg.find("\"organs\"") != std::string::npos && msg.find("\"list\"") != std::string::npos)
    {
        ParseOrganList(msg);
    }
    else if (msg.find("\"churchHighlight\"") != std::string::npos)
    {
        // Highlight the IR church button matching "church" (empty = clear all).
        std::string church = JsonExtractString(msg, "church");
        int page = JsonExtractInt(msg, "page");
        bool changed = false;
        {
            std::lock_guard<std::mutex> hl(g_highlightedChurchMutex);
            changed = (g_highlightedChurch != church);
            g_highlightedChurch = church;
        }
        static int s_lastChurchPage = -1;
        Log("[Pipe] churchHighlight: '%s' page=%d changed=%d bypass=%d", church.c_str(), page, (int)changed,
            (int)g_dspBypass.load());
        // DSPs in Bypass: no church is in use, so do not jump to its page.
        if (g_dspBypass.load())
            page = -1;
        // If the church lives on a different page of the OrganLoaded profile,
        // jump straight to it so the highlighted button is visible. willAppear
        // on the new page will render it already highlighted. Repeated OSC
        // updates for the same church must not re-switch: every switchToProfile
        // reloads the profile and resets all keys/encoder displays.
        if (!church.empty() && page >= 0 && (changed || page != s_lastChurchPage))
        {
            s_lastChurchPage = page;
            SdSwitchToProfile(kOrganLoadedProfile, "", page);
        }
        if (church.empty())
            s_lastChurchPage = -1;
        RefreshIrChurchHighlights();
    }
    else if (msg.find("\"midiActivity\"") != std::string::npos)
    {
        // Real-time MIDI activity LEDs pushed by the bridge on change.
        {
            std::lock_guard<std::mutex> sl(g_stateMutex);
            g_midiBridgePort = JsonExtractInt(msg, "bridge");
            g_midiHwFeedback = JsonExtractInt(msg, "hwOut");
            g_midiDisplayPort = JsonExtractInt(msg, "display");
        }
        g_consoleBooting = JsonExtractInt(msg, "booting") != 0;
        g_hwWindowMode = JsonExtractInt(msg, "hwWindow");
        if (msg.find("\"hwStartHidden\":") != std::string::npos)
            g_hwStartHidden = JsonExtractInt(msg, "hwStartHidden") != 0 ? 1 : 0;
        UpdateAllHwDisplays();
    }
    else if (msg.find("\"dspValue\"") != std::string::npos)
    {
        // Real-time DSP value from an incoming OSC message (port 5000/5001).
        // Currently used to drive the horizontal audio level (VU) meter button.
        std::string dsp = JsonExtractString(msg, "dsp");
        std::string param = JsonExtractString(msg, "param");
        if (param == "RvrbTime")
        {
            int di = DspTargetToIndex(dsp);
            if (di >= 0)
            {
                float raw = JsonExtractFloat(msg, "value", 0.642857f);
                float pct = RvrbTimeToPct(raw);
                {
                    std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                    g_dspReverb[di].timeKnown = true;
                    g_dspReverb[di].timePct = pct;
                }
                Log("[SD] %s Reverb Time = %.4f -> %.1f %%", dsp.c_str(), raw, pct);
                UpdateAllHwDisplays();
            }
        }
        else if (EqIndexFromTarget(dsp) >= 0 && EqBandFromParam(param) >= 0)
        {
            // Graphic EQ value from Bidule (0..1 = -12..+12 dB).
            int ei = EqIndexFromTarget(dsp);
            int band = EqBandFromParam(param);
            float v = JsonExtractFloat(msg, "value", 0.5f);
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            float db = roundf(EqValueToDb(v) * 10.0f) / 10.0f;
            bool stale;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                // Echoes of older values arriving while the dial is turning would make the slider jump back.
                stale = g_eq[ei].known[band] && GetTickCount64() - g_eq[ei].sentTick[band] < kEqEchoGuardMs;
                if (!stale)
                {
                    g_eq[ei].known[band] = true;
                    g_eq[ei].db[band] = db;
                }
            }
            if (!stale)
            {
                Log("[SD] %s %s = %.6f -> %.1f dB", dsp.c_str(), param.c_str(), v, db);
                UpdateAllHwDisplays();
            }
        }
        else if (param == "Mode" && GainIndexFromTarget(dsp) >= 0)
        {
            int gi = GainIndexFromTarget(dsp);
            bool muted = JsonExtractFloat(msg, "value", 0.0f) >= 0.5f;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                g_gainMuted[gi] = muted;
            }
            Log("[SD] %s Mode = %s", dsp.c_str(), muted ? "MUTE" : "processing");
            UpdateAllHwDisplays();
        }
        else if (param == "Gain" && GainIndexFromTarget(dsp) >= 0)
        {
            int gi = GainIndexFromTarget(dsp);
            // Plugin sends its normalized value 0..1 (on organ load and on change).
            float v = JsonExtractFloat(msg, "value", 0.5f);
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            float db = roundf(FrontGainValueToDb(v) * 10.0f) / 10.0f;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                g_gainDbKnown[gi] = true;
                g_gainDb[gi] = db;
            }
            Log("[SD] %s Gain = %.6f -> %.1f dB", dsp.c_str(), v, db);
            UpdateAllHwDisplays();
        }
        else if (param == "Amplitude" && dsp == "GAIN_FRONT")
        {
            float db = JsonExtractFloat(msg, "value", 0.0f);
            if (GetTickCount64() - g_frontAmpLastSendTick < 1000)
            {
                Log("[SD] GAIN_FRONT Amplitude echo %.4f ignored (dial active)", db);
                return;
            }
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                g_gainDbKnown[0] = true;
                g_gainDb[0] = db;
                // Keep
                float a = (db < -120.0f) ? 0.0f : powf(10.0f, db / 20.0f);
                g_frontAmp = (a > kFrontAmpMax) ? kFrontAmpMax : a;
            }
            Log("[SD] GAIN_FRONT Amplitude = %.2f dB", db);
            UpdateAllHwDisplays();
        }
        else if (param == "MstInLvl")
        {
            int di = DspTargetToIndex(dsp);
            if (di >= 0)
            {
                float db = JsonExtractFloat(msg, "value", -144.0f);
                {
                    std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                    g_dspAudio[di].masterInKnown = true;
                    g_dspAudio[di].masterInDb = db;
                }
                Log("[SD] %s Master IN Level = %.2f dB", dsp.c_str(), db);
                UpdateAllHwDisplays();
            }
        }
        else if (param == "Level" && !dsp.empty())
        {
            float dB = JsonExtractFloat(msg, "value", -60.0f);
            // Map dB (-60..+6) to a normalized 0..1 bar fraction (66 dB span).
            float level = (dB + 60.0f) / 66.0f;
            if (level < 0.0f) level = 0.0f;
            if (level > 1.0f) level = 1.0f;

            // Store the latest level for this OSC channel.
            float peakDb = -60.0f;
            {
                std::lock_guard<std::mutex> ml(g_levelByChannelMutex);
                g_levelByChannel[dsp] = { level, dB };
                // Update the peak-hold for this channel (monotonic until key reset).
                auto pit = g_peakHoldByChannel.find(dsp);
                if (pit == g_peakHoldByChannel.end() || dB > pit->second)
                    g_peakHoldByChannel[dsp] = dB;
                peakDb = g_peakHoldByChannel[dsp];
            }
            // Keep the legacy default (FRONT_L) in sync for untitled meters.
            if (dsp == "AUDIO_FRONT_L")
            {
                g_masterLevel.store(level);
                g_masterLevelDb.store(dB);
            }

            // Update every meter button whose configured channel matches 'dsp'.
            // Buttons with no channel configured default to AUDIO_FRONT_L.
            std::vector<std::string> targets;
            {
                std::lock_guard<std::mutex> lk(g_buttonsMutex);
                for (const auto& [ctx, info] : g_visibleButtons)
                {
                    if (info.action != "com.ahlbornbridge.levelmeter")
                        continue;
                    std::string ch = info.meterChannel.empty() ? std::string("AUDIO_FRONT_L") : info.meterChannel;
                    if (ch == dsp)
                        targets.push_back(ctx);
                }
            }
            std::string svg = BuildLevelMeterSvg(level, dB, MeterChannelLabel(dsp), peakDb);
            for (const auto& ctx : targets)
                SdSetImage(ctx, svg, 0);
        }
    }
    else if (msg.find("\"switches\"") != std::string::npos)
    {
        ParseSwitchList(msg);
    }
    else if (msg.find("\"switchState\"") != std::string::npos)
    {
        int switchIndex = JsonExtractInt(msg, "index");
        bool isOn = JsonExtractBool(msg, "isOn", false);
        if (switchIndex > 0)
        {
            int loadedNow = 0;
            {
                std::lock_guard<std::mutex> sl(g_stateMutex);
                loadedNow = g_loadedOrganIndex;
            }

            bool ignoreUnloadFreeze = g_freezeSwitchStateDuringUnload.load() && loadedNow == 0;
            if (ignoreUnloadFreeze)
            {
                Log("[Pipe] Ignored switchState during unload freeze: index=%d isOn=%d", switchIndex, (int)isOn);
            }
            else
            {
                {
                    std::lock_guard<std::mutex> sk(g_switchStateMutex);
                    g_currentSwitchStateByIndex[switchIndex] = isOn;
                }

                std::vector<std::string> targets;
                {
                    std::lock_guard<std::mutex> lk(g_buttonsMutex);
                    for (auto& [ctx, info] : g_visibleButtons)
                    {
                        if (info.action == "com.ahlbornbridge.switch" && info.switchIndex == switchIndex)
                        {
                            info.switchIsOn = isOn;
                            targets.push_back(ctx);
                        }
                    }
                }

                for (const auto& ctx : targets)
                    UpdateButtonForContext(ctx, 0);

                Log("[Pipe] Switch state sync: index=%d isOn=%d targets=%d", switchIndex, (int)isOn, (int)targets.size());
            }
        }
    }
    else if (msg.find("\"activeSensingState\"") != std::string::npos)
    {
        bool enabled = JsonExtractBool(msg, "enabled", true);
        g_activeSensingEnabledState.store(enabled);
        UpdateAllButtons();
    }
    else if (msg.find("\"altiverbUiState\"") != std::string::npos)
    {
        bool open = JsonExtractBool(msg, "open", false);
        {
            std::lock_guard<std::mutex> lk(g_stateMutex);
            g_altiverbUiOpen = open;
        }
        Log("[Pipe] Altiverb UI state update: open=%d", (int)open);
        UpdateAllButtons();
    }
    else if (msg.find("\"type\":\"dspBypass\"") != std::string::npos)
    {
        SetDspBypass(JsonExtractBool(msg, "bypass", false));
    }
    else if (msg.find("\"state\"") != std::string::npos)
    {
        if (msg.find("\"dspBypass\":") != std::string::npos)
            SetDspBypass(JsonExtractBool(msg, "dspBypass", false));
        int loaded = JsonExtractInt(msg, "loadedIndex");
        int loadingIndex = JsonExtractInt(msg, "loadingIndex");
        int loadingProgress = JsonExtractInt(msg, "loadingProgress");
        bool loadingVisible = (msg.find("\"loadingVisible\":true") != std::string::npos);
        if (loadingProgress < 0) loadingProgress = 0;
        if (loadingProgress > 100) loadingProgress = 100;
        bool vstLink = (msg.find("\"vstLink\":true") != std::string::npos);
        bool altiverbUiOpen = JsonExtractBool(msg, "altiverbUiOpen", false);
        bool consoleConnected = (msg.find("\"consoleConnected\":true") != std::string::npos);
        bool hauptwerkRunning = (msg.find("\"hauptwerkRunning\":true") != std::string::npos);
        bool biduleSplashActive = (msg.find("\"biduleSplashActive\":true") != std::string::npos);
        const bool configPatchReload = (msg.find("\"configPatchReload\":true") != std::string::npos);
        const bool configPatchReloadChanged = (g_configPatchReloadActive.exchange(configPatchReload) != configPatchReload);
        if (configPatchReloadChanged)
            Log("[Pipe] Config patch reload %s", configPatchReload ? "started" : "ended");
        int audioClipping = JsonExtractInt(msg, "audioClipping");
        if (audioClipping < 0) audioClipping = 0;
        if (audioClipping > 2) audioClipping = 2;
        g_audioClipping.store(audioClipping);
        if (msg.find("\"masterVolume\"") != std::string::npos)
        {
            int masterVolume = JsonExtractInt(msg, "masterVolume");
            if (masterVolume < 0) masterVolume = 0;
            if (masterVolume > 100) masterVolume = 100;
            bool volumeChanged = false;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                volumeChanged = (g_hwAudio.masterVolume != masterVolume);
                if (volumeChanged)
                    g_hwMasterSysexPending = true;
                g_hwAudio.masterVolume = masterVolume;
            }
            if (volumeChanged)
            {
                // New master volume SysEx: clear the red peak-hold markers.
                std::lock_guard<std::mutex> ml(g_levelByChannelMutex);
                for (auto& [ch, peak] : g_peakHoldByChannel)
                    peak = -60.0f;
            }
        }
        if (msg.find("\"masterDbTenths\"") != std::string::npos)
        {
            int dbt = JsonExtractInt(msg, "masterDbTenths");
            if (dbt < -240) dbt = -240;
            if (dbt > 240) dbt = 240;
            std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
            g_hwAudio.masterDb = dbt;
        }
        if (audioClipping >= 2)
        {
            StartClipBlinkIfNeeded();
            // Latch the red clip on the currently loaded organ so it stays
            // visible after the user stops playing, until acknowledged.
            if (loaded > 0)
            {
                std::lock_guard<std::mutex> cl(g_clipLatchMutex);
                g_clipLatchedOrgans.insert(loaded);
            }
        }
        int previousLoaded = 0;
        {
            std::lock_guard<std::mutex> lk(g_stateMutex);
            previousLoaded = g_loadedOrganIndex;
            g_loadedOrganIndex = loaded;
            g_loadedOrganUsesVstLink = (loaded > 0) && vstLink;
            g_altiverbUiOpen = (loaded > 0) && altiverbUiOpen;
            g_consoleConnected = consoleConnected;
            g_hauptwerkRunning = hauptwerkRunning;
            g_biduleSplashActive = biduleSplashActive;
            std::string bv = JsonExtractString(msg, "appVersion");
            if (!bv.empty())
            {
                g_bridgeVersion = bv;
                std::lock_guard<std::mutex> vl(g_logoVersionMutex);
                g_logoVersion = bv;
            }
            g_midiConsoleIn = msg.find("\"midiConsoleIn\":true") != std::string::npos;
            g_midiVirtualB = msg.find("\"midiVirtualB\":true") != std::string::npos;
            g_biduleRunning = msg.find("\"biduleRunning\":true") != std::string::npos;
        }
        if (g_unloadPendingIndex.load() != 0 && g_unloadPendingIndex.load() != loaded)
            g_unloadPendingIndex = 0;
        if (g_cancelPendingIndex.load() != 0 &&
            (loaded > 0 || !loadingVisible || loadingIndex != g_cancelPendingIndex.load()))
            g_cancelPendingIndex = 0;
        if (loaded > 0)
        {
            g_realLoadingIndex = 0;
            g_realLoadingProgress = -1;
            g_realLoadingVisible = false;
            StopOrganRequest(loaded);
            CompleteOrganLoadingProgress(loaded);

            g_freezeSwitchStateDuringUnload.store(false);

            if (previousLoaded != loaded)
            {
                // New organ loaded: start in Hauptwerk main mode (key 28 highlighted).
                g_hwMain = MAIN_HAUPTWERK;
                UpdateAllHwDisplays();
            }
        }
        else if (loadingIndex > 0 && loadingVisible)
        {
            g_realLoadingIndex = loadingIndex;
            g_realLoadingProgress = loadingProgress;
            g_realLoadingVisible = true;
            g_realLoadingLastTick = GetTickCount64();
            StopOrganRequest(loadingIndex);

            // Real host progress is authoritative (driven by Hauptwerk display
            // SysEx). Store the exact value as fallback but do NOT start the
            // simulated increment worker, so the bar reflects real progress only.
            {
                std::lock_guard<std::mutex> lk(g_loadingMutex);
                g_loadingProgressByOrgan[loadingIndex] = loadingProgress;
            }
        }
        else
        {
            int prevLoading = g_realLoadingIndex.load();
            g_realLoadingIndex = 0;
            g_realLoadingProgress = -1;
            g_realLoadingVisible = false;
            if (prevLoading > 0)
                CompleteOrganLoadingProgress(prevLoading);
        }

        if (previousLoaded > 0 && loaded == 0)
        {
            // Organ unloaded: drop its DSP values; Bidule resends them on next load.
            std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
            for (auto& d : g_dspAudio) d = DspAudioValues{};
            for (auto& r : g_dspReverb) r = DspReverbValues{};
        }
        if (previousLoaded > 0 && previousLoaded != loaded)
            CompleteOrganLoadingProgress(previousLoaded);

        // Organ/preset panel: default organ = last organ loaded; an organ load
        // ends the user's pick, an unload refreshes the presets (the preset in
        // use may have changed during the session).
        if (msg.find("\"lastOrganIndex\"") != std::string::npos)
        {
            int lastOrgan = JsonExtractInt(msg, "lastOrganIndex");
            std::lock_guard<std::mutex> pl(g_presetPanelMutex);
            g_lastOrganIndex = lastOrgan;
        }
        if (loaded > 0 && previousLoaded <= 0)
        {
            g_presetSwitchOrgan = 0;
            {
                std::lock_guard<std::mutex> pl(g_presetPanelMutex);
                g_panelOrganIndex = 0;
                g_presetSelPos = -1;
                g_presetPanelNote.clear();
                g_presetPanelNoteError = false;
            }
            // Preset in use for the organ badge on display 6.
            RequestPresets(loaded);
        }
        if (loaded <= 0 && hauptwerkRunning)
            EnsurePanelPresets(previousLoaded > 0);

        // Switch the Stream Deck profile on organ load/unload transitions.
        if (loaded > 0 && previousLoaded <= 0)
        {
            Log("[SD] Organ loaded (index=%d) -> switching to profile '%s'", loaded, kOrganLoadedProfile);
            SdSwitchToProfile(kOrganLoadedProfile);
        }
        else if (loaded <= 0 && previousLoaded > 0)
        {
            Log("[SD] Organ unloaded (prev=%d) -> returning to AhlbornBridge profile", previousLoaded);
            // Clear any church highlight so a stale cyan border does not linger.
            {
                std::lock_guard<std::mutex> hl(g_highlightedChurchMutex);
                g_highlightedChurch.clear();
            }
            SdSwitchToProfile(kBaseProfile);
        }
        // When the Ahlborn console is powered on (edge false -> true), force the
        // Stream Deck onto the AhlbornBridge profile so the correct keys are shown
        // without the user having to switch manually. If an organ is already
        // loaded, the OrganLoaded profile above already applies; otherwise jump to
        // the base AhlbornBridge profile.
        if (consoleConnected && !g_prevConsoleConnected && !(loaded > 0 && previousLoaded <= 0))
        {
            Log("[SD] Console powered on -> switching to AhlbornBridge profile (loaded=%d)", loaded);
            if (loaded > 0)
                SdSwitchToProfile(kOrganLoadedProfile);
            else
                // The base "AhlbornBridge" profile is now packaged by the bridge as
                // a plugin-owned <name>.streamDeckProfile (with RequiredPlugins), so
                // switchToProfile can activate it by name from any current profile.
                SdSwitchToProfile(kBaseProfile);
        }
        g_prevConsoleConnected = consoleConnected;

        // First state after the bridge connection: show the right profile
        // immediately, even if the console is still off.
        if (g_switchProfileOnFirstState.exchange(false))
        {
            Log("[SD] Bridge connected -> switching to '%s' (loaded=%d)",
                loaded > 0 ? kOrganLoadedProfile : kBaseProfile, loaded);
            SdSwitchToProfile(loaded > 0 ? kOrganLoadedProfile : kBaseProfile);
        }

        if (loaded > 0 && previousLoaded != loaded)
            UpdateAllButtons();
        static std::string s_lastStateLog;
        char stateBuf[256];
        snprintf(stateBuf, sizeof(stateBuf), "loadedIndex=%d loadingIndex=%d loadingVisible=%d biduleSplashActive=%d vstLink=%d consoleConnected=%d hauptwerkRunning=%d",
            loaded, loadingIndex, (int)loadingVisible, (int)biduleSplashActive, (int)((loaded > 0) && vstLink), (int)consoleConnected, (int)hauptwerkRunning);
        if (s_lastStateLog != stateBuf)
        {
            s_lastStateLog = stateBuf;
            Log("[Pipe] State update: %s", stateBuf);
        }
        if (configPatchReloadChanged)
            UpdateAllHwDisplays();
        UpdateAllButtons();
    }
}

static void PipeReaderThread()
{
    Log("[Pipe] Reader thread started");
    while (g_running)
    {
        if (!g_pipeConnected)
        {
            if (!ConnectPipe())
            {
                Sleep(2000);
                continue;
            }

            // Request initial data
            g_switchProfileOnFirstState = true;
            Log("[Pipe] Requesting initial organ list, switch list and state");
            PipeSend("{\"type\":\"getOrgans\"}");
            PipeSend("{\"type\":\"getSwitches\"}");
            PipeSend("{\"type\":\"getState\"}");
            PipeSend("{\"type\":\"getActiveSensing\"}");
        }

        char buffer[4096];
        DWORD bytesRead = 0;
        HANDLE pipe;
        {
            std::lock_guard<std::mutex> lk(g_pipeMutex);
            pipe = g_pipe;
        }

        OVERLAPPED readOv = {};
        readOv.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        BOOL ok = ReadFile(pipe, buffer, sizeof(buffer) - 1, &bytesRead, &readOv);
        if (!ok && GetLastError() == ERROR_IO_PENDING)
        {
            // Wait with periodic checks so we can exit cleanly
            while (g_running)
            {
                DWORD wait = WaitForSingleObject(readOv.hEvent, 500);
                if (wait == WAIT_OBJECT_0)
                {
                    ok = GetOverlappedResult(pipe, &readOv, &bytesRead, FALSE);
                    break;
                }
                // Status panel visible: poll the bridge state every 5 s so the
                // MIDI port activity dots stay current.
                {
                    static ULONGLONG s_lastStatusPoll = 0;
                    bool hasStatus;
                    {
                        std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                        hasStatus = !g_statusDisplayByContext.empty();
                    }
                    ULONGLONG now = GetTickCount64();
                    if (hasStatus && now - s_lastStatusPoll >= 5000)
                    {
                        s_lastStatusPoll = now;
                        PipeSend("{\"type\":\"getState\",\"poll\":true}");
                    }
                    if (hasStatus && g_consoleBooting.load())
                        UpdateAllHwDisplays();
                }
                // Timeout — loop back to check g_running
            }
            if (!g_running)
            {
                CancelIo(pipe);
                CloseHandle(readOv.hEvent);
                break;
            }
        }
        CloseHandle(readOv.hEvent);

        if (!ok || bytesRead == 0)
        {
            Log("[Pipe] Disconnected from AhlbornBridge (ok=%d bytes=%lu err=%lu)",
                (int)ok, bytesRead, GetLastError());
            {
                std::lock_guard<std::mutex> lk(g_pipeMutex);
                if (g_pipe != INVALID_HANDLE_VALUE)
                {
                    CloseHandle(g_pipe);
                    g_pipe = INVALID_HANDLE_VALUE;
                }
            }
            g_pipeConnected = false;
            g_organListReceived = false;
            {
                std::lock_guard<std::mutex> ol(g_organsMutex);
                g_organs.clear();
            }
            {
                std::lock_guard<std::mutex> sl(g_stateMutex);
                g_loadedOrganIndex = 0;
                g_loadedOrganUsesVstLink = false;
                g_consoleConnected = false;
                g_hauptwerkRunning = false;
            }
            g_realLoadingIndex = 0;
            g_realLoadingProgress = -1;
            g_realLoadingVisible = false;
            ClearOrganRequests();
            {
                std::lock_guard<std::mutex> pl(g_presetPanelMutex);
                g_panelOrganIndex = 0;
                g_lastOrganIndex = 0;
                g_presetsOrganIndex = 0;
                g_presetsRequestedFor = 0;
                g_presets.clear();
                g_presetSelPos = -1;
                g_presetPanelNote.clear();
            }
            {
                std::lock_guard<std::mutex> ll(g_loadingMutex);
                g_loadingProgressByOrgan.clear();
            }
            UpdateAllButtons();
            Sleep(2000);
            continue;
        }

        buffer[bytesRead] = '\0';
        static std::string partial;
        partial += buffer;

        size_t pos;
        while ((pos = partial.find('\n')) != std::string::npos)
        {
            std::string line = partial.substr(0, pos);
            partial.erase(0, pos + 1);
            if (!line.empty())
                HandlePipeMessage(line);
        }
    }
    Log("[Pipe] Reader thread stopped");
}

// ─── HTTP listener for PI → Plugin direct communication ─────────────────

static SOCKET g_httpListener = INVALID_SOCKET;

static std::string UrlDecode(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); ++i)
    {
        if (s[i] == '%' && i + 2 < s.size())
        {
            int hi = 0, lo = 0;
            char c1 = s[i + 1], c2 = s[i + 2];
            if (c1 >= '0' && c1 <= '9') hi = c1 - '0';
            else if (c1 >= 'a' && c1 <= 'f') hi = c1 - 'a' + 10;
            else if (c1 >= 'A' && c1 <= 'F') hi = c1 - 'A' + 10;
            if (c2 >= '0' && c2 <= '9') lo = c2 - '0';
            else if (c2 >= 'a' && c2 <= 'f') lo = c2 - 'a' + 10;
            else if (c2 >= 'A' && c2 <= 'F') lo = c2 - 'A' + 10;
            out += (char)((hi << 4) | lo);
            i += 2;
        }
        else if (s[i] == '+')
            out += ' ';
        else
            out += s[i];
    }
    return out;
}

static std::string ExtractQueryParam(const std::string& request, const std::string& param)
{
    std::string search = param + "=";
    size_t pos = request.find(search);
    if (pos == std::string::npos) return "";
    pos += search.size();
    size_t end = request.find_first_of("& \r\n", pos);
    if (end == std::string::npos) end = request.size();
    return UrlDecode(request.substr(pos, end - pos));
}

static void HttpListenerThread()
{
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
    {
        Log("[HTTP] WSAStartup failed");
        return;
    }

    g_httpListener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_httpListener == INVALID_SOCKET)
    {
        Log("[HTTP] socket() failed: %d", WSAGetLastError());
        WSACleanup();
        return;
    }

    int optval = 1;
    setsockopt(g_httpListener, SOL_SOCKET, SO_REUSEADDR, (const char*)&optval, sizeof(optval));

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(PI_HTTP_PORT);

    if (bind(g_httpListener, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR)
    {
        Log("[HTTP] bind(%d) failed: %d", PI_HTTP_PORT, WSAGetLastError());
        closesocket(g_httpListener);
        g_httpListener = INVALID_SOCKET;
        WSACleanup();
        return;
    }

    listen(g_httpListener, 5);
    Log("[HTTP] Listening on port %d", PI_HTTP_PORT);

    while (g_running)
    {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(g_httpListener, &readfds);
        timeval tv = { 1, 0 };
        int sel = select(0, &readfds, nullptr, nullptr, &tv);
        if (sel <= 0) continue;

        SOCKET client = accept(g_httpListener, nullptr, nullptr);
        if (client == INVALID_SOCKET) continue;

        char buf[4096];
        int n = recv(client, buf, sizeof(buf) - 1, 0);
        if (n > 0)
        {
            buf[n] = '\0';
            std::string request(buf, n);
            Log("[HTTP] Request: %.200s", request.c_str());

            std::string ctx = ExtractQueryParam(request, "ctx");
            std::string organStr = ExtractQueryParam(request, "organ");
            std::string switchStr = ExtractQueryParam(request, "switch");
            std::string meterStr = ExtractQueryParam(request, "meter");
            int organIndex = atoi(organStr.c_str());
            int switchIndex = atoi(switchStr.c_str());

            std::string profileName = ExtractQueryParam(request, "name");
            std::string profileDevice = ExtractQueryParam(request, "device");
            if (request.find("/switchProfile") != std::string::npos || !profileName.empty())
            {
                bool switched = false;
                if (!profileName.empty())
                {
                    switched = SdSwitchToProfile(profileName, profileDevice);
                }

                std::string body = switched ? "OK: Switched" : "ERR: SwitchFailed";
                std::string resp = "HTTP/1.1 200 OK\r\n"
                    "Access-Control-Allow-Origin: *\r\n"
                    "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                    "Access-Control-Allow-Headers: *\r\n"
                    "Content-Length: " + std::to_string(body.size()) + "\r\n"
                    "Connection: close\r\n\r\n" + body;
                send(client, resp.c_str(), (int)resp.size(), 0);
                closesocket(client);
                continue;
            }

            if (!ctx.empty() && organIndex > 0)
            {
                Log("[HTTP] SetOrgan: ctx=%.40s organIndex=%d", ctx.c_str(), organIndex);

                // Look up organ name for settings persistence
                std::string organName;
                {
                    std::lock_guard<std::mutex> ol(g_organsMutex);
                    for (auto& o : g_organs)
                    {
                        if (o.index == organIndex)
                        {
                            organName = o.name;
                            break;
                        }
                    }
                }

                // Persist settings via SD API (plugin-side setSettings works)
                std::string settingsJson = "{\"organIndex\":" + std::to_string(organIndex);
                if (!organName.empty())
                    settingsJson += ",\"organName\":\"" + EscapeJson(organName) + "\"";
                settingsJson += "}";
                SdSetSettings(ctx, settingsJson);

                // Update internal state
                {
                    std::lock_guard<std::mutex> lk(g_buttonsMutex);
                    auto it = g_visibleButtons.find(ctx);
                    if (it != g_visibleButtons.end())
                    {
                        it->second.organIndex = organIndex;
                        if (!organName.empty())
                            it->second.organName = organName;
                    }
                }

                // Update button display
                UpdateButtonForContext(ctx, organIndex);
            }
            else if (!ctx.empty() && switchIndex > 0)
            {
                Log("[HTTP] SetSwitch: ctx=%.40s switchIndex=%d", ctx.c_str(), switchIndex);

                std::string switchName;
                {
                    std::lock_guard<std::mutex> sk(g_switchesMutex);
                    for (const auto& s : g_switches)
                    {
                        if (s.index == switchIndex)
                        {
                            switchName = s.name;
                            break;
                        }
                    }
                }

                std::string settingsJson = "{\"switchIndex\":" + std::to_string(switchIndex)
                    + ",\"switchName\":\"" + EscapeJson(switchName) + "\""
                    + ",\"switchIsOn\":false}";
                SdSetSettings(ctx, settingsJson);

                {
                    std::lock_guard<std::mutex> lk(g_buttonsMutex);
                    auto it = g_visibleButtons.find(ctx);
                    if (it != g_visibleButtons.end())
                    {
                        it->second.switchIndex = switchIndex;
                        it->second.switchIsOn = false;
                        if (!switchName.empty())
                            it->second.organName = switchName;
                    }
                }

                UpdateButtonForContext(ctx, 0);
            }
            else if (!ctx.empty() && !meterStr.empty())
            {
                std::string meterChannel = meterStr;
                if (meterChannel.empty())
                    meterChannel = "AUDIO_FRONT_L";
                Log("[HTTP] SetMeter: ctx=%.40s channel=%s", ctx.c_str(), meterChannel.c_str());

                std::string settingsJson = "{\"meterChannel\":\"" + EscapeJson(meterChannel) + "\"}";
                SdSetSettings(ctx, settingsJson);

                {
                    std::lock_guard<std::mutex> lk(g_buttonsMutex);
                    auto it = g_visibleButtons.find(ctx);
                    if (it != g_visibleButtons.end())
                        it->second.meterChannel = meterChannel;
                }

                float level = 0.0f, dB = -60.0f, peakDb = -60.0f;
                {
                    std::lock_guard<std::mutex> ml(g_levelByChannelMutex);
                    auto it = g_levelByChannel.find(meterChannel);
                    if (it != g_levelByChannel.end())
                    {
                        level = it->second.first;
                        dB = it->second.second;
                    }
                    auto pit = g_peakHoldByChannel.find(meterChannel);
                    if (pit != g_peakHoldByChannel.end())
                        peakDb = pit->second;
                }
                SdSetImage(ctx, BuildLevelMeterSvg(level, dB, MeterChannelLabel(meterChannel), peakDb), 0);
                SdSetTitle(ctx, "", 0);
            }
        }

        // Send CORS-friendly response
        const char* resp = "HTTP/1.1 200 OK\r\n"
            "Access-Control-Allow-Origin: *\r\n"
            "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
            "Access-Control-Allow-Headers: *\r\n"
            "Content-Length: 2\r\n"
            "Connection: close\r\n\r\nOK";
        send(client, resp, (int)strlen(resp), 0);
        closesocket(client);
    }

    closesocket(g_httpListener);
    g_httpListener = INVALID_SOCKET;
    WSACleanup();
    Log("[HTTP] Listener stopped");
}

// ─── WebSocket event handling ───────────────────────────────────────────

static void HandleSdEvent(const std::string& json)
{
    std::string event = JsonExtractString(json, "event");
    std::string context = JsonExtractString(json, "context");
    std::string action = JsonExtractString(json, "action");

    Log("[SD] Event: %s  context=%.40s", event.c_str(), context.c_str());

    if (event == "willAppear")
    {
        std::string payload = JsonExtractObject(json, "payload");
        std::string settings = JsonExtractObject(payload, "settings");
        int organIndex = JsonExtractInt(settings, "organIndex");
        bool currentOrgan = JsonExtractBool(settings, "currentOrgan", false);
        std::string organName = JsonExtractString(settings, "organName");
        std::string device = JsonExtractString(json, "device");

        int switchIndex = JsonExtractInt(settings, "switchIndex");
        bool switchIsOn = false;
        std::string switchName = JsonExtractString(settings, "switchName");
        {
            std::lock_guard<std::mutex> sk(g_switchStateMutex);
            auto sit = g_currentSwitchStateByIndex.find(switchIndex);
            if (sit != g_currentSwitchStateByIndex.end())
                switchIsOn = sit->second;
        }
        if (!device.empty())
        {
            {
                std::lock_guard<std::mutex> dl(g_deviceMutex);
                g_currentDeviceId = device;
            }
            // If a profile switch was queued before the device was known, run it now.
            bool runPending = false;
            std::string pendingName;
            {
                std::lock_guard<std::mutex> pl(g_pendingProfileMutex);
                if (g_pendingProfileSwitch)
                {
                    runPending = true;
                    pendingName = g_pendingProfileName;
                    g_pendingProfileSwitch = false;
                }
            }
            if (runPending)
            {
                Log("[SD] Executing deferred profile switch -> '%s'", pendingName.c_str());
                SdSwitchToProfile(pendingName, device);
            }
        }
        Log("[SD] willAppear: context=%.40s organIndex=%d switchIndex=%d organName=%s device=%.60s action=%s",
            context.c_str(), organIndex, switchIndex, organName.c_str(), device.c_str(), action.c_str());

        if (action == "com.ahlbornbridge.ir")
        {
            // IR church button: store its settings and show the thumbnail image.
            std::string churchName = JsonExtractString(settings, "churchName");
            std::string thumbnail = JsonExtractString(settings, "thumbnail");
            {
                std::lock_guard<std::mutex> lk(g_buttonsMutex);
                ButtonInfo info;
                info.context = context;
                info.action = action;
                info.organName = churchName;
                info.thumbnail = thumbnail;
                g_visibleButtons[context] = info;
            }
            // Determine whether this church is the currently highlighted one;
            // every other church is dimmed while a highlight is active.
            // DSPs in Bypass: every church key is shown disabled.
            bool highlighted = false;
            bool dimmed = false;
            const bool bypass = g_dspBypass.load();
            {
                std::lock_guard<std::mutex> hl(g_highlightedChurchMutex);
                highlighted = !bypass && !g_highlightedChurch.empty() &&
                              _stricmp(g_highlightedChurch.c_str(), churchName.c_str()) == 0;
                dimmed = bypass || (!g_highlightedChurch.empty() && !highlighted);
            }
            std::string png = GetChurchThumbnailBase64(thumbnail);
            if (!png.empty())
            {
                // Compose the thumbnail with a small caption band so the church
                // name stays readable without the oversized native title.
                std::string svg = BuildIrButtonSvg(png, churchName, highlighted, dimmed);
                SdSetImage(context, svg, 0);
                Log("[SD] willAppear: IR church '%s' thumbnail '%s' set", churchName.c_str(), thumbnail.c_str());
            }
            else
            {
                // Filler/empty slot or missing thumbnail: paint a solid black key
                // so no ghost image from another page lingers underneath.
                std::string blank = "<svg width='144' height='144' xmlns='http://www.w3.org/2000/svg'>"
                                    "<rect x='0' y='0' width='144' height='144' fill='#000000'/></svg>";
                SdSetImage(context, blank, 0);
                Log("[SD] willAppear: IR church '%s' thumbnail '%s' NOT found (blank)", churchName.c_str(), thumbnail.c_str());
            }
            // Native title is drawn inside the image; clear the SD title layer.
            SdSetTitle(context, "", 0);
            return;
        }

        if (action == "com.ahlbornbridge.levelmeter")
        {
            // Audio level (VU) meter button: register and render the last known level.
            std::string meterChannel = JsonExtractString(settings, "meterChannel");
            if (meterChannel.empty())
                meterChannel = "AUDIO_FRONT_L";
            {
                std::lock_guard<std::mutex> lk(g_buttonsMutex);
                ButtonInfo info;
                info.context = context;
                info.action = action;
                info.meterChannel = meterChannel;
                g_visibleButtons[context] = info;
            }
            float level = 0.0f, dB = -60.0f, peakDb = -60.0f;
            {
                std::lock_guard<std::mutex> ml(g_levelByChannelMutex);
                auto it = g_levelByChannel.find(meterChannel);
                if (it != g_levelByChannel.end())
                {
                    level = it->second.first;
                    dB = it->second.second;
                }
                auto pit = g_peakHoldByChannel.find(meterChannel);
                if (pit != g_peakHoldByChannel.end())
                    peakDb = pit->second;
            }
            std::string svg = BuildLevelMeterSvg(level, dB, MeterChannelLabel(meterChannel), peakDb);
            SdSetImage(context, svg, 0);
            SdSetTitle(context, "", 0);
            return;
        }

        if (action == "com.ahlbornbridge.hwdisplay")
        {
            // Hauptwerk +XL encoder display: 0-4 values, 5 organ name + mode.
            int displayIndex = JsonExtractInt(settings, "displayIndex");
            if (displayIndex < 0 || displayIndex > 5) displayIndex = 0;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                g_hwDisplayIndexByContext[context] = displayIndex;
                g_hwLastSvgByContext.erase(context);
            }
            SdSetFeedback(context, BuildHwDisplaySvg(displayIndex));
            return;
        }

        if (action == "com.ahlbornbridge.status")
        {
            // System status panel spanning the six +XL encoder displays.
            int displayIndex = JsonExtractInt(settings, "displayIndex");
            if (displayIndex < 0 || displayIndex > 5) displayIndex = 0;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                g_statusDisplayByContext[context] = displayIndex;
                g_hwLastSvgByContext.erase(context);
            }
            SdSetFeedback(context, BuildStatusPanelSvg(displayIndex));
            return;
        }

        if (action == "com.ahlbornbridge.gauge")
        {
            // Test semicircular gauge dial (Encoder). Render the current value.
            int value = 0;
            {
                std::lock_guard<std::mutex> gl(g_gaugeMutex);
                auto it = g_gaugeValueByContext.find(context);
                if (it != g_gaugeValueByContext.end())
                    value = it->second;
                else
                    g_gaugeValueByContext[context] = 0;
            }
            SdSetFeedback(context, BuildGaugeSvg(value));
            return;
        }

        // Schedule delayed refresh to handle bulk willAppear during profile load
        auto scheduleRefresh = []() {
            g_lastWillAppearTick = GetTickCount64();
            if (!g_refreshPending.exchange(true))
            {
                std::thread([]() {
                    while (true) {
                        Sleep(800);
                        ULONGLONG elapsed = GetTickCount64() - g_lastWillAppearTick;
                        if (elapsed >= 800) break;
                    }
                    g_refreshPending = false;
                    Log("[SD] Delayed refresh after willAppear burst");
                    UpdateAllButtons();
                }).detach();
            }
        };

        std::string coords = JsonExtractObject(payload, "coordinates");
        const bool logoMode = IsLogoModeActive();
        bool logoHandled = false;
        {
            std::lock_guard<std::mutex> lk(g_buttonsMutex);
            ButtonInfo info;
            info.context = context;
            info.action = action;
            info.organIndex = organIndex;
            info.currentOrgan = currentOrgan;
            info.organName = (action == "com.ahlbornbridge.switch") ? switchName : organName;
            info.switchIndex = switchIndex;
            info.switchIsOn = switchIsOn;
            info.device = device;
            if (!coords.empty())
            {
                info.col = JsonExtractInt(coords, "column");
                info.row = JsonExtractInt(coords, "row");
            }
            ButtonInfo& stored = g_visibleButtons[context];
            stored = info;
            logoHandled = RenderLogoKey(context, stored, logoMode);
        }
        if (logoHandled)
        {
            scheduleRefresh();
            return;
        }

        int loaded;
        bool loadedUsesVstLink;
        bool consoleConnected;
        bool hauptwerkRunning;
        {
            std::lock_guard<std::mutex> sl(g_stateMutex);
            loaded = g_loadedOrganIndex;
            loadedUsesVstLink = g_loadedOrganUsesVstLink;
            consoleConnected = g_consoleConnected;
            hauptwerkRunning = g_hauptwerkRunning;
        }
        // For a "current organ" button, resolve to whatever organ is loaded now.
        int effectiveOrganIndex = currentOrgan ? loaded : organIndex;

        std::string title = (action == "com.ahlbornbridge.activesensing") ? ResolveActiveSensingTitle()
                           : ((action == "com.ahlbornbridge.switch") ? ResolveSwitchTitle(switchIndex, switchName)
                                                                       : ResolveButtonTitle(effectiveOrganIndex, organName));

        bool isSwitchAction = (action == "com.ahlbornbridge.switch");
        bool isActiveSensingAction = (action == "com.ahlbornbridge.activesensing");
        int switchChannel = 0;
        if (isSwitchAction)
        {
            std::lock_guard<std::mutex> sk(g_switchesMutex);
            for (const auto& s : g_switches)
                if (s.index == switchIndex) { switchChannel = s.channel; break; }
        }
        bool isLoaded = isActiveSensingAction
            ? g_activeSensingEnabledState.load()
            : (isSwitchAction ? switchIsOn : (effectiveOrganIndex == loaded && loaded > 0));
        std::string svg = isActiveSensingAction
            ? BuildConsolePowerButtonSvg(title, isLoaded)
            : (isSwitchAction
                ? BuildSwitchButtonSvg(title, isLoaded, switchChannel)
                : BuildButtonSvg(title, isLoaded, isLoaded && loadedUsesVstLink, consoleConnected, hauptwerkRunning));
        SdSetImage(context, svg, 0);
        SdSetImage(context, svg, 1);
        SdSetTitle(context, "", 0);
        SdSetTitle(context, "", 1);
        SdSetState(context, isLoaded ? 1 : 0);
        // Seed the cache so UpdateAllButtons skips redundant sends for this button
        {
            std::lock_guard<std::mutex> lk(g_buttonsMutex);
            auto it = g_visibleButtons.find(context);
            if (it != g_visibleButtons.end())
            {
                it->second.lastSvg = svg;
                it->second.lastState = isLoaded ? 1 : 0;
            }
        }

        scheduleRefresh();
    }
    else if (event == "dialRotate" && action == "com.ahlbornbridge.hwdisplay")
    {
        // Dial 5 rotation cycles the sub-mode (Hauptwerk: Audio -> Pitch -> Player -> EQ).
        std::string payload = JsonExtractObject(json, "payload");
        int ticks = JsonExtractInt(payload, "ticks");
        int displayIndex = -1;
        {
            std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
            auto it = g_hwDisplayIndexByContext.find(context);
            if (it != g_hwDisplayIndexByContext.end()) displayIndex = it->second;
        }
        if (displayIndex == 0 && ticks != 0 && HwSubActive(HW_MODE_AUDIO))
        {
            // Master volume: send RPN 00/01 on ch10 (0..100) to Hauptwerk. The
            // display is updated by Hauptwerk's SysEx feedback (Display Port).
            static int s_masterCc = 0;
            {
                // Resync with the last SysEx value (e.g. slider moved manually).
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                if (g_hwMasterSysexPending)
                {
                    s_masterCc = g_hwAudio.masterVolume;
                    g_hwMasterSysexPending = false;
                }
                int cc = s_masterCc + ticks;
                if (cc < 0) cc = 0;
                if (cc > 100) cc = 100;
                s_masterCc = cc;
            }
            int cc = s_masterCc;
            // LSB proportional to the value (0 -> 00, 100 -> 7F) so Hauptwerk's
            // 14-bit reading maps 100 to full scale instead of ~99.
            int fine = (cc * 127 + 50) / 100;
            PipeSend("{\"type\":\"hwRpn\",\"channel\":10,\"msb\":0,\"lsb\":1,\"value\":" + std::to_string(cc) +
                     ",\"fine\":" + std::to_string(fine) + "}");
            Log("[SD] hwdisplay: master volume RPN 00/01 value=%d", cc);
        }
        if (displayIndex == 1 && ticks != 0 && HwSubActive(HW_MODE_AUDIO))
        {
            // Master dB: one Hauptwerk inc/dec SysEx per tick (02 = inc, 01 = dec).
            int value = ticks > 0 ? 2 : 1;
            int count = ticks > 0 ? ticks : -ticks;
            PipeSend("{\"type\":\"hwDbStep\",\"value\":" + std::to_string(value) + ",\"count\":" + std::to_string(count) + "}");
            Log("[SD] hwdisplay: master dB %s x%d", value == 2 ? "inc" : "dec", count);
        }
        if (displayIndex == 0 && ticks != 0 && g_hwMain.load() != MAIN_HAUPTWERK &&
            g_dspSub[g_hwMain.load() - 1].load() == DSP_SUB_AUDIO)
        {
            // DSP Master IN Level: step along the dB ladder and send the fader value.
            int di = g_hwMain.load() - 1;
            const auto& ladder = MstInLvlLadder();
            float db;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                float cur = g_dspAudio[di].masterInKnown ? g_dspAudio[di].masterInDb : 0.0f;
                // Snap to the nearest ladder entry, then move by the ticks.
                int idx = 0;
                for (int i = 1; i < (int)ladder.size(); ++i)
                    if (fabsf(ladder[i] - cur) < fabsf(ladder[idx] - cur)) idx = i;
                idx += ticks;
                if (idx < 0) idx = 0;
                if (idx >= (int)ladder.size()) idx = (int)ladder.size() - 1;
                db = ladder[idx];
                g_dspAudio[di].masterInKnown = true;
                g_dspAudio[di].masterInDb = db;
            }
            float x = MstInLvlDbToValue(db);
            char vbuf[32];
            snprintf(vbuf, sizeof(vbuf), "%.6f", x);
            PipeSend(std::string("{\"type\":\"biduleOscFloat\",\"address\":\"/") + DspIndexToTarget(di) +
                     "/MstInLvl\",\"value\":" + vbuf + "}");
            Log("[SD] hwdisplay: %s Master IN -> %.1f dB (%s)", DspIndexToTarget(di), db, vbuf);
            UpdateAllHwDisplays();
        }
        if (displayIndex == 0 && ticks != 0 && g_hwMain.load() != MAIN_HAUPTWERK &&
            g_dspSub[g_hwMain.load() - 1].load() == DSP_SUB_REVERB)
        {
            // Reverb Time: 1 % per tick, 2 % per tick when turned fast.
            int di = g_hwMain.load() - 1;
            int step = (ticks > 1 || ticks < -1) ? 2 : 1;
            float pct;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                float cur = g_dspReverb[di].timeKnown ? g_dspReverb[di].timePct : 100.0f;
                pct = roundf(cur) + static_cast<float>(ticks * step);
                if (pct < 1.0f)   pct = 1.0f;
                if (pct > 150.0f) pct = 150.0f;
                g_dspReverb[di].timeKnown = true;
                g_dspReverb[di].timePct = pct;
            }
            SendDspReverbTime(di, pct);
            UpdateAllHwDisplays();
        }
        if (displayIndex >= 2 && displayIndex <= 4 && ticks != 0 && HwSubActive(HW_MODE_AUDIO))
        {
            // Gain -30..+30 dB: 0.5 dB per tick slow, 2 dB fast.
            int gi = displayIndex - 2;
            float db;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                float step = (ticks > 1 || ticks < -1) ? 2.0f : 0.5f;
                db = (g_gainDbKnown[gi] ? g_gainDb[gi] : 0.0f) + (ticks > 0 ? step : -step);
                db = roundf(db * 2.0f) / 2.0f;
                if (db < kFrontGainMinDb) db = kFrontGainMinDb;
                if (db > kFrontGainMaxDb) db = kFrontGainMaxDb;
                g_gainDbKnown[gi] = true;
                g_gainDb[gi] = db;
            }
            char vbuf[32];
            snprintf(vbuf, sizeof(vbuf), "%.7f", FrontGainDbToValue(db));
            PipeSend(std::string("{\"type\":\"biduleOscFloat\",\"address\":\"/") + kGainTargets[gi] +
                     "/Gain\",\"value\":" + vbuf + "}");
            Log("[SD] hwdisplay: %s gain -> %.1f dB (%s)", kGainTitles[gi], db, vbuf);
            UpdateAllHwDisplays();
        }
        if (displayIndex >= 0 && displayIndex <= 2 && ticks != 0 && HwSubActive(HW_MODE_EQ))
        {
            // EQ: rotation moves across the 8 sliders, or changes the selected
            // one in edit mode (0.1 dB per tick).
            int ei = displayIndex, band;
            bool edit;
            float db = 0.0f;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                ActivateEqLocked(ei);
                edit = g_eqEdit[ei];
                band = g_eqSel[ei];
                if (!edit)
                {
                    band += ticks;
                    if (band < 0) band = 0;
                    if (band >= kEqBands) band = kEqBands - 1;
                    g_eqSel[ei] = band;
                }
                else
                {
                    db = (g_eq[ei].known[band] ? g_eq[ei].db[band] : 0.0f) + ticks * 0.1f;
                    db = roundf(db * 10.0f) / 10.0f;
                    if (db < kEqMinDb) db = kEqMinDb;
                    if (db > kEqMaxDb) db = kEqMaxDb;
                }
            }
            if (edit)
                SetEqBand(ei, band, db);
            UpdateAllHwDisplays();
        }
        if (displayIndex >= 0 && displayIndex <= 4 && ticks != 0 && HwSubActive(HW_MODE_PRESET))
        {
            // Browse the presets; turning while pressed cancels the pending hold.
            if (g_presetDialDown.load())
            {
                ++g_presetPressGen;
                g_presetHoldFired = true;
            }
            if (BindPresetPageToLoadedOrgan() > 0)
                MovePresetSelection(ticks);
        }
        if (displayIndex == 5 && ticks != 0)
        {
            int main = g_hwMain.load();
            std::atomic<int>& sub = (main == MAIN_HAUPTWERK) ? g_hwMode : g_dspSub[main - 1];
            int count = (main == MAIN_HAUPTWERK) ? kHwModeCount : 3;
            sub = (sub.load() + (ticks > 0 ? 1 : count - 1)) % count;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                for (bool& e : g_eqEdit) e = false;
            }
            ++g_presetPressGen;
            g_presetDialDown = false;
            if (HwSubActive(HW_MODE_PRESET) && BindPresetPageToLoadedOrgan() > 0)
            {
                // Enter the page on the preset in use.
                std::lock_guard<std::mutex> pl(g_presetPanelMutex);
                g_presetSelPos = -1;
                g_presetAnimFrom = -1.0;
                if (g_presetPanelNoteError)
                    g_presetPanelNote.clear();
            }
            Log("[SD] hwdisplay: %s sub-mode -> %s", MainModeName(main).c_str(), CurrentSubName().c_str());
            UpdateAllHwDisplays();
        }
    }
    else if (event == "dialUp" && action == "com.ahlbornbridge.hwdisplay")
    {
        int displayIndex = -1;
        {
            std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
            auto it = g_hwDisplayIndexByContext.find(context);
            if (it != g_hwDisplayIndexByContext.end()) displayIndex = it->second;
        }
        if (displayIndex >= 0 && displayIndex <= 2 && HwSubActive(HW_MODE_EQ) && g_eqDialDownTick[displayIndex] != 0)
        {
            // Short press toggles between slider selection and value editing.
            int ei = displayIndex;
            g_eqDialDownTick[ei] = 0;
            ++g_eqPressGen[ei]; // cancel pending hold timer
            if (!g_eqHoldFired[ei].exchange(false))
            {
                bool edit;
                {
                    std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                    ActivateEqLocked(ei);
                    g_eqEdit[ei] = !g_eqEdit[ei];
                    edit = g_eqEdit[ei];
                }
                Log("[SD] hwdisplay: %s %s", kEqTargets[ei], edit ? "EDIT" : "SELECT");
            }
            UpdateAllHwDisplays();
        }
        if (displayIndex >= 0 && displayIndex <= 4 && HwSubActive(HW_MODE_PRESET) && g_presetDialDown.exchange(false))
        {
            // Short press: back to the preset in use.
            ++g_presetPressGen; // cancel pending hold timer
            if (!g_presetHoldFired.exchange(false))
                ResetPresetSelection();
        }
        if (displayIndex >= 2 && displayIndex <= 4 && HwSubActive(HW_MODE_AUDIO) && g_gainDialDownTick[displayIndex - 2] != 0)
        {
            int gi = displayIndex - 2;
            g_gainDialDownTick[gi] = 0;
            ++g_gainPressGen[gi]; // cancel pending hold timer
            if (g_gainHoldFired[gi].exchange(false))
            {
                // Mute already toggled while held.
            }
            else
            {
                // Short press: gain back to 0 dB (0.5).
                {
                    std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                    g_gainDbKnown[gi] = true;
                    g_gainDb[gi] = 0.0f;
                }
                PipeSend(std::string("{\"type\":\"biduleOscFloat\",\"address\":\"/") + kGainTargets[gi] +
                         "/Gain\",\"value\":0.5}");
                Log("[SD] hwdisplay: %s gain reset to 0 dB", kGainTitles[gi]);
            }
            UpdateAllHwDisplays();
        }
    }
    else if ((event == "dialDown" || event == "touchTap") && action == "com.ahlbornbridge.hwdisplay")
    {
        // Display 1 press: reset master dB to 0 (F0 7D 1B 41 00 F7).
        int displayIndex = -1;
        {
            std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
            auto it = g_hwDisplayIndexByContext.find(context);
            if (it != g_hwDisplayIndexByContext.end()) displayIndex = it->second;
        }
        if (displayIndex >= 0 && displayIndex <= 2 && HwSubActive(HW_MODE_EQ) && event == "dialDown")
        {
            // Hold in edit mode (kDialHoldMs): selected band to 0 dB. Hold in select
            // mode (kEqResetHoldMs): this whole EQ to 0 dB. dialUp before that toggles edit.
            int ei = displayIndex;
            bool edit;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                edit = g_eqEdit[ei] && g_eqLast == ei;
            }
            g_eqDialDownTick[ei] = GetTickCount64();
            g_eqHoldFired[ei] = false;
            unsigned gen = ++g_eqPressGen[ei];
            std::thread([ei, gen, edit]() {
                Sleep(static_cast<DWORD>(edit ? kDialHoldMs : kEqResetHoldMs));
                if (g_eqPressGen[ei].load() != gen) return;
                g_eqHoldFired[ei] = true;
                if (edit)
                {
                    int band;
                    {
                        std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                        ActivateEqLocked(ei);
                        band = g_eqSel[ei];
                    }
                    SetEqBand(ei, band, 0.0f);
                }
                else
                    ResetWholeEq(ei);
                UpdateAllHwDisplays();
            }).detach();
        }
        else if (displayIndex >= 0 && displayIndex <= 2 && HwSubActive(HW_MODE_EQ))
        {
            // Touch tap: select the tapped slider and edit it (tap again to leave
            // edit mode); long touch resets that slider to 0 dB.
            int ei = displayIndex;
            std::string payload = JsonExtractObject(json, "payload");
            int band = -1;
            size_t tp = payload.find("\"tapPos\"");
            if (tp != std::string::npos)
            {
                size_t lb = payload.find('[', tp);
                if (lb != std::string::npos)
                    band = EqBandFromTapX(atoi(payload.c_str() + lb + 1));
            }
            size_t hp = payload.find("\"hold\"");
            bool hold = hp != std::string::npos && payload.find("true", hp) == payload.find_first_not_of(" :", hp + 6);
            bool reset = false;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                ActivateEqLocked(ei);
                if (band < 0) band = g_eqSel[ei];
                if (hold)
                    reset = true;
                else if (band == g_eqSel[ei] && g_eqEdit[ei])
                    g_eqEdit[ei] = false;
                else
                    g_eqEdit[ei] = true;
                g_eqSel[ei] = band;
            }
            if (reset)
                SetEqBand(ei, band, 0.0f);
            UpdateAllHwDisplays();
        }
        else if (displayIndex == 3 && HwSubActive(HW_MODE_EQ))
        {
            // Detail display press or tap: open/close the plugin window of the EQ in use.
            ToggleEqUi();
            UpdateAllHwDisplays();
        }
        else if (displayIndex >= 0 && displayIndex <= 4 && HwSubActive(HW_MODE_PRESET) && event == "dialDown")
        {
            // Hold kPresetSwitchHoldMs: switch to the selected preset; dialUp before
            // that returns the selection to the preset in use.
            g_presetDialDown = true;
            g_presetHoldFired = false;
            unsigned gen = ++g_presetPressGen;
            std::thread([gen]() {
                Sleep(static_cast<DWORD>(kPresetSwitchHoldMs));
                if (g_presetPressGen.load() != gen) return;
                g_presetHoldFired = true;
                SwitchLoadedOrganPreset();
            }).detach();
        }
        else if (displayIndex >= 0 && displayIndex <= 4 && HwSubActive(HW_MODE_PRESET))
        {
            // Touch: tap left/right of the centre to step, long touch to switch.
            std::string payload = JsonExtractObject(json, "payload");
            size_t hp = payload.find("\"hold\"");
            bool hold = hp != std::string::npos && payload.find("true", hp) == payload.find_first_not_of(" :", hp + 6);
            if (BindPresetPageToLoadedOrgan() > 0)
            {
                if (hold)
                    SwitchLoadedOrganPreset();
                else if (displayIndex != 3)
                    MovePresetSelection(displayIndex < 3 ? -1 : 1);
            }
        }
        if (displayIndex >= 2 && displayIndex <= 4 && HwSubActive(HW_MODE_AUDIO) && event == "dialDown")
        {
            // Hold >= kDialHoldMs toggles mute immediately; dialUp before that resets gain.
            int gi = displayIndex - 2;
            g_gainDialDownTick[gi] = GetTickCount64();
            g_gainHoldFired[gi] = false;
            unsigned gen = ++g_gainPressGen[gi];
            std::thread([gi, gen]() {
                Sleep(static_cast<DWORD>(kDialHoldMs));
                if (g_gainPressGen[gi].load() != gen) return;
                g_gainHoldFired[gi] = true;
                // Hold: toggle mute (/GAIN_xxx/Mode 1 = mute, 0 = processing).
                bool muted;
                {
                    std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                    g_gainMuted[gi] = !g_gainMuted[gi];
                    muted = g_gainMuted[gi];
                }
                PipeSend(std::string("{\"type\":\"biduleOscFloat\",\"address\":\"/") + kGainTargets[gi] +
                         "/Mode\",\"value\":" + (muted ? "1" : "0") + "}");
                Log("[SD] hwdisplay: %s %s", kGainTitles[gi], muted ? "MUTE" : "unmute");
                UpdateAllHwDisplays();
            }).detach();
        }
        else if (displayIndex >= 2 && displayIndex <= 4 && HwSubActive(HW_MODE_AUDIO))
        {
            // Touch tap: gain back to 0 dB (0.5).
            int gi = displayIndex - 2;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                g_gainDbKnown[gi] = true;
                g_gainDb[gi] = 0.0f;
            }
            PipeSend(std::string("{\"type\":\"biduleOscFloat\",\"address\":\"/") + kGainTargets[gi] +
                     "/Gain\",\"value\":0.5}");
            Log("[SD] hwdisplay: %s gain reset to 0 dB", kGainTitles[gi]);
            UpdateAllHwDisplays();
        }
        if (displayIndex == 0 && g_hwMain.load() != MAIN_HAUPTWERK &&
            g_dspSub[g_hwMain.load() - 1].load() == DSP_SUB_AUDIO)
        {
            // Display 0 press in DSP AUDIO: Master IN Level back to 0 dB (0.5).
            int di = g_hwMain.load() - 1;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                g_dspAudio[di].masterInKnown = true;
                g_dspAudio[di].masterInDb = 0.0f;
            }
            PipeSend(std::string("{\"type\":\"biduleOscFloat\",\"address\":\"/") + DspIndexToTarget(di) +
                     "/MstInLvl\",\"value\":0.5}");
            Log("[SD] hwdisplay: %s Master IN reset to 0 dB", DspIndexToTarget(di));
            UpdateAllHwDisplays();
        }
        if (displayIndex == 0 && g_hwMain.load() != MAIN_HAUPTWERK &&
            g_dspSub[g_hwMain.load() - 1].load() == DSP_SUB_REVERB)
        {
            // Display 0 press in DSP REVERB: Reverb Time back to 100 %.
            int di = g_hwMain.load() - 1;
            {
                std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
                g_dspReverb[di].timeKnown = true;
                g_dspReverb[di].timePct = 100.0f;
            }
            SendDspReverbTime(di, 100.0f);
            UpdateAllHwDisplays();
        }
        if (displayIndex == 0 && HwSubActive(HW_MODE_AUDIO))
        {
            // Display 0 press: master volume to 100% (RPN 00/01 value 100, fine 7F).
            PipeSend("{\"type\":\"hwRpn\",\"channel\":10,\"msb\":0,\"lsb\":1,\"value\":100,\"fine\":127}");
            Log("[SD] hwdisplay: master volume reset to 100");
        }
        if (displayIndex == 1 && HwSubActive(HW_MODE_AUDIO))
        {
            PipeSend("{\"type\":\"hwDbStep\",\"value\":0,\"count\":1}");
            Log("[SD] hwdisplay: master dB reset");
        }
    }
    else if ((event == "dialDown" || event == "dialUp" || event == "dialRotate" || event == "touchTap") &&
             action == "com.ahlbornbridge.status")
    {
        // AhlbornBridge XL status panel: dials 5-6 press toggles the Hauptwerk
        // window (running) or its start mode (not running). Other dial events are
        // consumed here so they never
        // reach the test gauge handler (which would overwrite the panel).
        // While the organ/preset panel is shown, rotating any dial browses the
        // presets, pressing dials 0-4 loads the organ with the selected preset,
        // and tapping the previous/next cell selects that preset.
        int displayIndex = -1;
        {
            std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
            auto it = g_statusDisplayByContext.find(context);
            if (it != g_statusDisplayByContext.end()) displayIndex = it->second;
        }
        const bool presetPanel = IsPresetPanelVisible();
        if (presetPanel && event == "dialRotate")
        {
            std::string payload = JsonExtractObject(json, "payload");
            int ticks = JsonExtractInt(payload, "ticks");
            if (ticks > 3) ticks = 3;
            if (ticks < -3) ticks = -3;
            if (ticks != 0)
                MovePresetSelection(ticks);
        }
        else if (presetPanel && event == "touchTap")
        {
            if (displayIndex == 2)
                MovePresetSelection(-1);
            else if (displayIndex == 4)
                MovePresetSelection(1);
            else if (displayIndex == 0 || displayIndex == 1)
                ResetPresetSelection();
        }
        else if (presetPanel && event == "dialDown" && displayIndex >= 0 && displayIndex <= 4)
        {
            LoadPanelPreset();
        }
        else if ((event == "dialDown" || event == "touchTap") && (displayIndex == 4 || displayIndex == 5) &&
                 g_pipeConnected.load())
        {
            // Dials 5-6 (Hauptwerk cell): while Hauptwerk runs, show/hide its main
            // window; otherwise switch the start mode (hidden/visible) used when
            // the console is powered on. The bridge pushes the new state
            // (midiActivity.hwWindow / hwStartHidden), which redraws the cell.
            bool hwRunning = false;
            {
                std::lock_guard<std::mutex> sl(g_stateMutex);
                hwRunning = g_hauptwerkRunning;
            }
            int wm = g_hwWindowMode.load();
            if (hwRunning && wm != 0)
            {
                PipeSend("{\"type\":\"toggleHauptwerkWindow\"}");
                Log("[SD] status: toggle Hauptwerk window (currently %s)", wm == 2 ? "VISIBLE" : "HIDDEN");
            }
            else if (!hwRunning && !g_consoleBooting.load())
            {
                PipeSend("{\"type\":\"toggleHauptwerkStartMode\"}");
                Log("[SD] status: toggle Hauptwerk start mode (currently %s)",
                    g_hwStartHidden.load() == 0 ? "VISIBLE" : "HIDDEN");
            }
        }
    }
    else if (event == "dialRotate")
    {
        // Test gauge dial: adjust the stored value and redraw the semicircle.
        std::string payload = JsonExtractObject(json, "payload");
        int ticks = JsonExtractInt(payload, "ticks");
        // Fixed step of 1 per detent, regardless of rotation speed.
        int step = (ticks > 0) ? 1 : ((ticks < 0) ? -1 : 0);
        int value = 0;
        {
            std::lock_guard<std::mutex> gl(g_gaugeMutex);
            auto it = g_gaugeValueByContext.find(context);
            value = (it != g_gaugeValueByContext.end()) ? it->second : 0;
            value += step;
            if (value < 0)   value = 0;
            if (value > 100) value = 100;
            g_gaugeValueByContext[context] = value;
        }
        Log("[SD] dialRotate: ticks=%d -> value=%d", ticks, value);
        SdSetFeedback(context, BuildGaugeSvg(value));
    }
    else if (event == "dialDown" || event == "touchTap")
    {
        // Press (or tap) resets the gauge to 0.
        {
            std::lock_guard<std::mutex> gl(g_gaugeMutex);
            g_gaugeValueByContext[context] = 0;
        }
        Log("[SD] %s: gauge reset to 0", event.c_str());
        SdSetFeedback(context, BuildGaugeSvg(0));
    }
    else if (event == "deviceDidConnect")
    {
        // A Stream Deck device connected. Capture its id so profile switches can
        // run even when no plugin action is currently visible (e.g. the console
        // powers on while another profile is active and willAppear never fires).
        std::string device = JsonExtractString(json, "device");
        int deviceType = JsonExtractInt(json, "type");
        Log("[SD] deviceDidConnect: device=%.60s type=%d", device.c_str(), deviceType);
        if (!device.empty())
        {
            {
                std::lock_guard<std::mutex> dl(g_deviceMutex);
                g_currentDeviceId = device;
                g_deviceTypeById[device] = deviceType;
            }
            bool runPending = false;
            std::string pendingName;
            {
                std::lock_guard<std::mutex> pl(g_pendingProfileMutex);
                if (g_pendingProfileSwitch)
                {
                    runPending = true;
                    pendingName = g_pendingProfileName;
                    g_pendingProfileSwitch = false;
                }
            }
            if (runPending)
            {
                Log("[SD] Executing deferred profile switch (deviceDidConnect) -> '%s'", pendingName.c_str());
                SdSwitchToProfile(pendingName, device);
            }
        }
    }
    else if (event == "willDisappear")
    {
        Log("[SD] willDisappear: context=%.40s", context.c_str());
        {
            std::lock_guard<std::mutex> lk(g_buttonsMutex);
            g_visibleButtons.erase(context);
        }
        {
            std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
            g_hwDisplayIndexByContext.erase(context);
            g_statusDisplayByContext.erase(context);
            g_hwLastSvgByContext.erase(context);
        }
        {
            std::lock_guard<std::mutex> kl(g_keyDownMutex);
            g_keyDownTickByContext.erase(context);
        }
    }
    else if (event == "keyDown")
    {
        if (IsLogoKeyPressBlocked(context, action))
        {
            Log("[SD] keyDown ignored: +XL logo key");
            return;
        }
        std::string payload = JsonExtractObject(json, "payload");
        std::string settings = JsonExtractObject(payload, "settings");
        int organIndex = JsonExtractInt(settings, "organIndex");
        bool currentOrgan = JsonExtractBool(settings, "currentOrgan", false);

        int loaded;
        {
            std::lock_guard<std::mutex> sl(g_stateMutex);
            loaded = g_loadedOrganIndex;
        }

        // A "current organ" button always targets whatever organ is loaded now.
        if (currentOrgan)
            organIndex = loaded;

        Log("[SD] keyDown: organIndex=%d loadedOrganIndex=%d currentOrgan=%d", organIndex, loaded, (int)currentOrgan);

        if (action == "com.ahlbornbridge.levelmeter")
        {
            // Pressing the level meter resets its peak-hold marker.
            std::string ch;
            {
                std::lock_guard<std::mutex> lk(g_buttonsMutex);
                auto it = g_visibleButtons.find(context);
                if (it != g_visibleButtons.end())
                    ch = it->second.meterChannel;
            }
            if (ch.empty()) ch = "AUDIO_FRONT_L";
            // DSPs in Bypass: the FRONT/SIDE/REAR keys do nothing (no DSP page, no
            // plugin window, no peak reset).
            if (MeterLabelToMain(MeterChannelLabel(ch)) > MAIN_HAUPTWERK && g_dspBypass.load())
            {
                Log("[SD] keyDown: %s meter ignored (DSPs in Bypass)", MeterChannelLabel(ch).c_str());
                return;
            }
            {
                std::lock_guard<std::mutex> tl(g_keyDownTimeMutex);
                g_keyDownTimeByContext[context] = GetTickCount64();
            }
            int lpMain = MeterLabelToMain(MeterChannelLabel(ch));
            if (lpMain > MAIN_HAUPTWERK)
            {
                ULONGLONG stamp;
                {
                    std::lock_guard<std::mutex> tl(g_keyDownTimeMutex);
                    stamp = g_keyDownTimeByContext[context];
                }
                std::thread([context, lpMain, stamp]() {
                    Sleep((DWORD)kLongPressMs);
                    {
                        std::lock_guard<std::mutex> tl(g_keyDownTimeMutex);
                        auto it = g_keyDownTimeByContext.find(context);
                        if (it == g_keyDownTimeByContext.end() || it->second != stamp) return;
                        g_keyDownTimeByContext.erase(it);
                    }
                    int di = lpMain - 1;
                    g_dspUiOpen[di] = !g_dspUiOpen[di];
                    PipeSend(std::string("{\"type\":\"dspOpenUi\",\"dsp\":\"") + DspIndexToTarget(di) +
                             "\",\"open\":" + (g_dspUiOpen[di] ? "1" : "0") + "}");
                    Log("[SD] long press: %s Open_UI -> %d", DspIndexToTarget(di), g_dspUiOpen[di] ? 1 : 0);
                }).detach();
            }
            int newMain = MeterLabelToMain(MeterChannelLabel(ch));
            if (newMain >= 0 && newMain != g_hwMain.load())
            {
                // Meter keys 28-31 select the +XL main mode.
                g_hwMain = newMain;
                Log("[SD] keyDown: main mode -> %s", MainModeName(newMain).c_str());
                UpdateAllHwDisplays();
                UpdateAllButtons();
            }
            float level = 0.0f, dB = -60.0f;
            {
                std::lock_guard<std::mutex> ml(g_levelByChannelMutex);
                g_peakHoldByChannel[ch] = -60.0f;
                auto lit = g_levelByChannel.find(ch);
                if (lit != g_levelByChannel.end())
                {
                    level = lit->second.first;
                    dB = lit->second.second;
                }
            }
            Log("[SD] keyDown: level meter peak reset for channel %s", ch.c_str());
            SdSetImage(context, BuildLevelMeterSvg(level, dB, MeterChannelLabel(ch), -60.0f), 0);
            SdSetTitle(context, "", 0);
            return;
        }

        if (action == "com.ahlbornbridge.dsp")
        {
            // DSP command: send an OSC float message to Bidule via the host.
            // Address/value come from the key settings so each key can differ.
            std::string oscAddress = JsonExtractString(settings, "oscAddress");
            std::string oscValue = JsonExtractString(settings, "oscValue");
            if (oscAddress.empty()) oscAddress = "/DSP_FRONT/IR_Autom";
            if (oscValue.empty()) oscValue = "0.010716579";
            Log("[SD] keyDown: DSP action -> OSC %s %s", oscAddress.c_str(), oscValue.c_str());
            PipeSend(std::string("{\"type\":\"biduleOscFloat\",\"address\":\"") + oscAddress +
                "\",\"value\":" + oscValue + "}");
            return;
        }

        if (action == "com.ahlbornbridge.ir")
        {
            // DSPs in Bypass: churches have no effect, the key does nothing.
            if (g_dspBypass.load())
            {
                Log("[SD] keyDown: IR church '%s' ignored (DSPs in Bypass)",
                    JsonExtractString(settings, "churchName").c_str());
                return;
            }
            // IR church: send FRONT/SIDE/REAR IR_Autom values to Bidule.
            std::string front = JsonExtractString(settings, "oscFront");
            std::string side  = JsonExtractString(settings, "oscSide");
            std::string rear  = JsonExtractString(settings, "oscRear");
            std::string churchName = JsonExtractString(settings, "churchName");
            if (side.empty())  side = rear.empty() ? front : rear;
            if (rear.empty())  rear = front;
            Log("[SD] keyDown: IR church '%s' -> FRONT=%s SIDE=%s REAR=%s",
                churchName.c_str(), front.c_str(), side.c_str(), rear.c_str());
            if (!front.empty())
                PipeSend(std::string("{\"type\":\"biduleOscFloat\",\"address\":\"/DSP_FRONT/IR_Autom\",\"value\":") + front + "}");
            if (!side.empty())
                PipeSend(std::string("{\"type\":\"biduleOscFloat\",\"address\":\"/DSP_SIDE/IR_Autom\",\"value\":") + side + "}");
            if (!rear.empty())
                PipeSend(std::string("{\"type\":\"biduleOscFloat\",\"address\":\"/DSP_REAR/IR_Autom\",\"value\":") + rear + "}");

            // Highlight this church immediately for instant visual feedback,
            // without waiting for the OSC echo from Altiverb.
            {
                std::lock_guard<std::mutex> hl(g_highlightedChurchMutex);
                g_highlightedChurch = churchName;
            }
            RefreshIrChurchHighlights();
            return;
        }

        if (action == "com.ahlbornbridge.switch")
        {
            SwitchEntry selected{};
            bool found = false;
            int switchIndex = JsonExtractInt(settings, "switchIndex");
            {
                std::lock_guard<std::mutex> sk(g_switchesMutex);
                for (const auto& s : g_switches)
                {
                    if (s.index == switchIndex)
                    {
                        selected = s;
                        found = true;
                        break;
                    }
                }
            }
            bool momentaryFromSettings = (JsonExtractInt(settings, "momentary") != 0) ||
                                           (JsonExtractString(settings, "momentary") == "true");
            Log("[SD] keyDown switch: switchIndex=%d found=%d momentary=%d momentarySettings=%d loadedNow=%d", switchIndex, (int)found, found ? (int)selected.momentary : -1, (int)momentaryFromSettings, loaded);
            bool isMomentary = (found && selected.momentary) || momentaryFromSettings;
            if (isMomentary)
            {
                // Momentary: keyDown invia ON, keyUp invia OFF (nessun controllo organo caricato)
                {
                    std::lock_guard<std::mutex> lk(g_buttonsMutex);
                    auto it = g_visibleButtons.find(context);
                    if (it != g_visibleButtons.end())
                    {
                        it->second.switchIsOn = true;
                        if (it->second.organName.empty())
                            it->second.organName = selected.name;
                    }
                }
                {
                    std::lock_guard<std::mutex> sk(g_switchStateMutex);
                    g_currentSwitchStateByIndex[selected.index] = true;
                }
                if (found)
                {
                    PipeSend("{\"type\":\"switchCc\",\"channel\":" + std::to_string(selected.channel) +
                             ",\"cc\":" + std::to_string(selected.cc) + ",\"value\":" + std::to_string(selected.valueOn) + "}");
                }
                UpdateButtonForContext(context, organIndex);
                return;
            }

            int loadedNow = 0;
            {
                std::lock_guard<std::mutex> sl(g_stateMutex);
                loadedNow = g_loadedOrganIndex;
            }
            if (loadedNow <= 0)
            {
                Log("[SD] keyDown: switch ignored because no organ is loaded");
                UpdateButtonForContext(context, organIndex);
                return;
            }
            if (found)
            {
                // Toggle: ogni pressione inverte lo stato
                bool currentOn = false;
                {
                    std::lock_guard<std::mutex> sk(g_switchStateMutex);
                    auto it = g_currentSwitchStateByIndex.find(selected.index);
                    if (it != g_currentSwitchStateByIndex.end())
                        currentOn = it->second;
                }
                bool nextOn = !currentOn;
                {
                    std::lock_guard<std::mutex> lk(g_buttonsMutex);
                    auto it = g_visibleButtons.find(context);
                    if (it != g_visibleButtons.end())
                    {
                        it->second.switchIsOn = nextOn;
                        if (it->second.organName.empty())
                            it->second.organName = selected.name;
                    }
                }
                {
                    std::lock_guard<std::mutex> sk(g_switchStateMutex);
                    g_currentSwitchStateByIndex[selected.index] = nextOn;
                }
                int value = nextOn ? selected.valueOn : selected.valueOff;
                PipeSend("{\"type\":\"switchCc\",\"channel\":" + std::to_string(selected.channel) +
                         ",\"cc\":" + std::to_string(selected.cc) + ",\"value\":" + std::to_string(value) + "}");
                std::string settingsJson = "{\"switchIndex\":" + std::to_string(selected.index) +
                    + ",\"switchName\":\"" + EscapeJson(selected.name) + "\""
                    + ",\"switchIsOn\":false}";
                SdSetSettings(context, settingsJson);
                UpdateButtonForContext(context, organIndex);
            }
            else
            {
                Log("[SD] keyDown: switchIndex not found for action");
            }
        }
        else if (action == "com.ahlbornbridge.activesensing")
        {
            bool currentlyOn = g_activeSensingEnabledState.load();
            if (!currentlyOn)
            {
                // OFF → ON: pressione immediata
                g_activeSensingEnabledState.store(true);
                PipeSend("{\"type\":\"toggleActiveSensing\"}");
                UpdateButtonForContext(context, 0);
                Log("[SD] keyDown: activeSensing ON (immediate)");
            }
            else
            {
                // ON → OFF: richiede hold 1 secondo
                ULONGLONG downTick = GetTickCount64();
                {
                    std::lock_guard<std::mutex> kl(g_keyDownMutex);
                    g_keyDownTickByContext[context] = { downTick, -1, false };
                }
                std::string holdCtx = context;
                std::thread([holdCtx, downTick]() {
                    Sleep(1000);
                    bool shouldTrigger = false;
                    {
                        std::lock_guard<std::mutex> kl(g_keyDownMutex);
                        auto it = g_keyDownTickByContext.find(holdCtx);
                        if (it != g_keyDownTickByContext.end()
                            && it->second.downTick == downTick
                            && !it->second.longTriggered)
                        {
                            it->second.longTriggered = true;
                            shouldTrigger = true;
                        }
                    }
                    if (!shouldTrigger) return;
                    Log("[SD] hold 1000ms: activeSensing OFF");
                    g_activeSensingEnabledState.store(false);
                    PipeSend("{\"type\":\"toggleActiveSensing\"}");
                    UpdateButtonForContext(holdCtx, 0);
                }).detach();
            }
        }
        else if (organIndex > 0 && IsRemovedOrganIndex(organIndex))
        {
            Log("[SD] keyDown: organ %d is no longer installed -> ignored", organIndex);
        }
        else if (organIndex > 0)
        {
            // If a latched red clip marker is present, the first press only
            // acknowledges/clears it and is consumed here: it must not toggle
            // Altiverb (short press) nor unload (hold). We mark longTriggered so
            // both the keyUp handler and the hold thread skip their actions.
            if (IsClipLatched(organIndex))
            {
                ClearClipLatch(organIndex);
                ULONGLONG downTick = GetTickCount64();
                {
                    std::lock_guard<std::mutex> kl(g_keyDownMutex);
                    g_keyDownTickByContext[context] = { downTick, organIndex, true };
                }
                Log("[SD] keyDown: organ %d had latched clip -> acknowledged, press consumed (no Altiverb/unload)", organIndex);
            }
            else
            {
            ULONGLONG downTick = GetTickCount64();
            const bool cancelMode = (organIndex != loaded) && IsOrganLoading(organIndex);
            const ULONGLONG holdMs = cancelMode ? kCancelLoadHoldMs : kOrganHoldMs;
            if (!cancelMode && organIndex != loaded)
            {
                // Organs are loaded from the dial only: the key of an organ that is
                // not loaded just selects it (on release) and has no hold action.
                {
                    std::lock_guard<std::mutex> kl(g_keyDownMutex);
                    g_keyDownTickByContext[context] = { downTick, organIndex, false, holdMs, false };
                }
                Log("[SD] keyDown: organ button %d not loaded -> no hold action (load from the dial)", organIndex);
            }
            else
            {
            {
                std::lock_guard<std::mutex> kl(g_keyDownMutex);
                g_keyDownTickByContext[context] = { downTick, organIndex, false, holdMs };
            }
            Log("[SD] keyDown: organ button %d hold tracking started (ctx=%.40s, loaded=%d, cancelMode=%d)",
                organIndex, context.c_str(), loaded, (int)cancelMode);

            // Immediate visual feedback on this organ's key (on every device).
            UpdateOrganButtons(organIndex);

            std::string holdContext = context;
            std::thread([holdContext, organIndex, downTick, cancelMode, holdMs]() {
                // Animate the hold progress on the key until the threshold is
                // reached or the key is released.
                bool shouldTrigger = false;
                for (;;)
                {
                    Sleep(100);
                    bool stillHeld = false;
                    {
                        std::lock_guard<std::mutex> kl(g_keyDownMutex);
                        auto it = g_keyDownTickByContext.find(holdContext);
                        if (it != g_keyDownTickByContext.end()
                            && it->second.downTick == downTick
                            && it->second.organIndex == organIndex
                            && !it->second.longTriggered)
                        {
                            stillHeld = true;
                            if (GetTickCount64() - downTick >= holdMs)
                            {
                                it->second.longTriggered = true;
                                shouldTrigger = true;
                            }
                        }
                    }
                    if (!stillHeld || shouldTrigger)
                        break;
                    UpdateOrganButtons(organIndex);
                }

                if (!shouldTrigger)
                {
                    // Released before the threshold: restore the normal key image.
                    UpdateOrganButtons(organIndex);
                    return;
                }

                int loadedNow = 0;
                {
                    std::lock_guard<std::mutex> sl(g_stateMutex);
                    loadedNow = g_loadedOrganIndex;
                }

                if (cancelMode)
                {
                    // The press started on a loading organ: only ever cancel, so
                    // a load that completes during the hold is not unloaded.
                    if (organIndex != loadedNow && IsOrganLoading(organIndex))
                    {
                        Log("[SD] hold threshold reached (%llu ms) on loading organ %d -> cancel loading", (unsigned long long)holdMs, organIndex);
                        g_cancelPendingTick = GetTickCount64();
                        g_cancelPendingIndex = organIndex;
                        PipeSend("{\"type\":\"cancelLoad\"}");
                    }
                    else
                    {
                        Log("[SD] hold threshold reached on organ %d but loading already ended -> no action", organIndex);
                    }
                }
                else if (organIndex == loadedNow && loadedNow > 0)
                {
                    Log("[SD] hold threshold reached (%llu ms) on loaded organ %d -> unload organ", (unsigned long long)holdMs, organIndex);
                    g_freezeSwitchStateDuringUnload.store(true);
                    g_unloadPendingTick = GetTickCount64();
                    g_unloadPendingIndex = organIndex;
                    PipeSend("{\"type\":\"unload\"}");
                }
                else
                {
                    Log("[SD] hold threshold reached on organ %d, which is no longer loaded -> no action (load from the dial)", organIndex);
                }
                UpdateOrganButtons(organIndex);
            }).detach();
            }
            }
        }
        else
        {
            Log("[SD] keyDown: organIndex=0, no action (button not configured)");
        }
    }
    else if (event == "keyUp")
    {
        if (IsLogoKeyPressBlocked(context, action))
            return;
        if (action == "com.ahlbornbridge.levelmeter")
        {
            std::lock_guard<std::mutex> tl(g_keyDownTimeMutex);
            g_keyDownTimeByContext.erase(context);
            return;
        }
        std::string payload = JsonExtractObject(json, "payload");
        std::string settings = JsonExtractObject(payload, "settings");
        int organIndex = JsonExtractInt(settings, "organIndex");
        bool currentOrgan = JsonExtractBool(settings, "currentOrgan", false);
        if (currentOrgan)
        {
            std::lock_guard<std::mutex> sl(g_stateMutex);
            organIndex = g_loadedOrganIndex;
        }

        // Gestione momentary per switch
        if (action == "com.ahlbornbridge.switch")
        {
            int switchIndex = JsonExtractInt(settings, "switchIndex");
            SwitchEntry selected{};
            bool found = false;
            {
                std::lock_guard<std::mutex> sk(g_switchesMutex);
                for (const auto& s : g_switches)
                {
                    if (s.index == switchIndex)
                    {
                        selected = s;
                        found = true;
                        break;
                    }
                }
            }
            bool momentaryFromSettings = (JsonExtractInt(settings, "momentary") != 0) ||
                                           (JsonExtractString(settings, "momentary") == "true");
            Log("[SD] keyUp switch: switchIndex=%d found=%d momentary=%d momentarySettings=%d", switchIndex, (int)found, found ? (int)selected.momentary : -1, (int)momentaryFromSettings);
            bool isMomentary = (found && selected.momentary) || momentaryFromSettings;
            if (isMomentary)
            {
                {
                    std::lock_guard<std::mutex> lk(g_buttonsMutex);
                    auto it = g_visibleButtons.find(context);
                    if (it != g_visibleButtons.end())
                        it->second.switchIsOn = false;
                }
                {
                    std::lock_guard<std::mutex> sk(g_switchStateMutex);
                    g_currentSwitchStateByIndex[selected.index] = false;
                }
                if (found)
                {
                    PipeSend("{\"type\":\"switchCc\",\"channel\":" + std::to_string(selected.channel) +
                             ",\"cc\":" + std::to_string(selected.cc) + ",\"value\":" + std::to_string(selected.valueOff) + "}");
                }
                UpdateButtonForContext(context, organIndex);
            }
            return;
        }

        KeyHoldInfo hold;
        bool hasHold = false;
        {
            std::lock_guard<std::mutex> kl(g_keyDownMutex);
            auto it = g_keyDownTickByContext.find(context);
            if (it != g_keyDownTickByContext.end())
            {
                hold = it->second;
                g_keyDownTickByContext.erase(it);
                hasHold = true;
            }
        }

        if (!hasHold)
            return;

        // Released before the hold threshold: drop the hold-progress visual.
        if (hold.organIndex > 0 && !hold.longTriggered)
            UpdateOrganButtons(hold.organIndex);

        ULONGLONG heldMs = GetTickCount64() - hold.downTick;

        if (hold.longTriggered)
        {
            Log("[SD] keyUp: hold action already triggered at threshold (held=%llu ms)", (unsigned long long)heldMs);
            return;
        }

        int loaded;
        bool loadedUsesVstLink;
        {
            std::lock_guard<std::mutex> sl(g_stateMutex);
            loaded = g_loadedOrganIndex;
            loadedUsesVstLink = g_loadedOrganUsesVstLink;
        }

        if (organIndex <= 0 || organIndex != loaded)
        {
            bool hwRunning;
            {
                std::lock_guard<std::mutex> sl(g_stateMutex);
                hwRunning = g_hauptwerkRunning;
            }
            // No organ loaded: a short press picks this organ for the dial panel
            // (presets browsing); pressing the dial loads it.
            if (organIndex > 0 && loaded <= 0 && hwRunning && g_pipeConnected.load() &&
                !g_consoleBooting.load() && !IsAnyOrganLoading() && !IsOrganRequesting(organIndex))
            {
                SelectPanelOrgan(organIndex);
                return;
            }
            Log("[SD] keyUp: ignoring short press action (organIndex=%d loaded=%d held=%llu)",
                organIndex, loaded, (unsigned long long)heldMs);
            return;
        }

        if (!loadedUsesVstLink)
        {
            Log("[SD] keyUp: short press (%llu ms) on loaded non-VST organ %d -> no Altiverb action",
                (unsigned long long)heldMs, organIndex);
            return;
        }

        Log("[SD] keyUp: short press (%llu ms) on loaded VST organ %d -> toggle Altiverb UI",
            (unsigned long long)heldMs, organIndex);
        PipeSend("{\"type\":\"toggleAltiverbUi\"}");
    }
    else if (event == "propertyInspectorDidAppear")
    {
        Log("[SD] propertyInspectorDidAppear: context=%.40s action=%s",
            context.c_str(), action.c_str());
        if (action == "com.ahlbornbridge.switch")
        {
            if (g_pipeConnected.load())
                PipeSend("{\"type\":\"getSwitches\"}");
            SdSendToPropertyInspector(context, action, BuildSwitchesPayload());
        }
        else if (action == "com.ahlbornbridge.activesensing")
        {
            SdSendToPropertyInspector(context, action, "{\"activeSensing\":true}");
        }
        else
        {
            SdSendToPropertyInspector(context, action, BuildOrgansPayload());
        }
    }
    else if (event == "propertyInspectorDidDisappear")
    {
        Log("[SD] propertyInspectorDidDisappear: context=%.40s", context.c_str());
        // PI closed — fetch settings in case PI saved changes via setSettings
        // SD doesn't relay didReceiveSettings from PI, so we request explicitly
        SdGetSettings(context);
    }
    else if (event == "sendToPlugin")
    {
        std::string payload = JsonExtractObject(json, "payload");
        std::string piEvent = JsonExtractString(payload, "piEvent");
        Log("[SD] sendToPlugin: piEvent=%s context=%.40s payload=%.200s",
            piEvent.c_str(), context.c_str(), payload.c_str());

        if (piEvent == "requestOrgans")
        {
            SdSendToPropertyInspector(context, action, BuildOrgansPayload());
        }
        else if (piEvent == "requestSwitches")
        {
            if (g_pipeConnected.load())
                PipeSend("{\"type\":\"getSwitches\"}");
            SdSendToPropertyInspector(context, action, BuildSwitchesPayload());
        }
        else if (piEvent == "setOrganIndex")
        {
            int organIndex = JsonExtractInt(payload, "organIndex");
            Log("[SD] sendToPlugin/setOrganIndex: organIndex=%d context=%.40s",
                organIndex, context.c_str());

            // Look up organ name to persist in settings
            std::string title;
            {
                std::lock_guard<std::mutex> ol(g_organsMutex);
                for (auto& o : g_organs)
                {
                    if (o.index == organIndex)
                    {
                        title = o.name;
                        break;
                    }
                }
            }
            if (title.empty())
                title = (organIndex == 0) ? "Empty" : "ORGAN " + std::to_string(organIndex);

            // Persist settings with organName so it survives plugin restart
            std::string nameEsc = EscapeJson(title);
            std::string settingsJson = "{\"organIndex\":" + std::to_string(organIndex)
                + ",\"organName\":\"" + nameEsc + "\"}";
            SdSetSettings(context, settingsJson);

            // Update internal state
            {
                std::lock_guard<std::mutex> lk(g_buttonsMutex);
                auto it = g_visibleButtons.find(context);
                if (it != g_visibleButtons.end())
                {
                    it->second.organIndex = organIndex;
                    it->second.organName = title;
                }
            }

            int loaded;
            bool loadedUsesVstLink;
            bool consoleConnected;
            bool hauptwerkRunning;
            {
                std::lock_guard<std::mutex> sl(g_stateMutex);
                loaded = g_loadedOrganIndex;
                loadedUsesVstLink = g_loadedOrganUsesVstLink;
                consoleConnected = g_consoleConnected;
                hauptwerkRunning = g_hauptwerkRunning;
            }
            bool isLoaded = (organIndex == loaded && loaded > 0);
            std::string svg = BuildButtonSvg(title, isLoaded, isLoaded && loadedUsesVstLink, consoleConnected, hauptwerkRunning);
            SdSetImage(context, svg, 0);
            SdSetImage(context, svg, 1);
            SdSetTitle(context, "", 0);
            SdSetTitle(context, "", 1);
            SdSetState(context, isLoaded ? 1 : 0);
        }
        else if (piEvent == "setSwitchIndex")
        {
            int switchIndex = JsonExtractInt(payload, "switchIndex");
            std::string switchName = JsonExtractString(payload, "switchName");
            bool isMomentary = false;
            {
                std::lock_guard<std::mutex> sk(g_switchesMutex);
                for (const auto& s : g_switches)
                {
                    if (s.index == switchIndex)
                    {
                        if (switchName.empty())
                            switchName = s.name;
                        isMomentary = s.momentary;
                        break;
                    }
                }
            }
            std::string settingsJson = "{\"switchIndex\":" + std::to_string(switchIndex)
                + ",\"switchName\":\"" + EscapeJson(switchName) + "\""
                + ",\"switchIsOn\":false"
                + ",\"momentary\":" + (isMomentary ? "true" : "false") + "}";
            SdSetSettings(context, settingsJson);
            {
                std::lock_guard<std::mutex> lk(g_buttonsMutex);
                auto it = g_visibleButtons.find(context);
                if (it != g_visibleButtons.end())
                {
                    it->second.switchIndex = switchIndex;
                    it->second.organName = switchName;
                    it->second.switchIsOn = false;
                }
            }
            UpdateButtonForContext(context, 0);
        }
        else if (piEvent == "setMeterChannel")
        {
            std::string meterChannel = JsonExtractString(payload, "meterChannel");
            if (meterChannel.empty())
                meterChannel = "AUDIO_FRONT_L";
            std::string settingsJson = "{\"meterChannel\":\"" + EscapeJson(meterChannel) + "\"}";
            SdSetSettings(context, settingsJson);
            {
                std::lock_guard<std::mutex> lk(g_buttonsMutex);
                auto it = g_visibleButtons.find(context);
                if (it != g_visibleButtons.end())
                    it->second.meterChannel = meterChannel;
            }
            // Re-render the meter with the last known level for the new channel.
            float level = 0.0f, dB = -60.0f;
            {
                std::lock_guard<std::mutex> ml(g_levelByChannelMutex);
                auto it = g_levelByChannel.find(meterChannel);
                if (it != g_levelByChannel.end())
                {
                    level = it->second.first;
                    dB = it->second.second;
                }
            }
            SdSetImage(context, BuildLevelMeterSvg(level, dB, MeterChannelLabel(meterChannel)), 0);
            SdSetTitle(context, "", 0);
        }
    }
    else if (event == "didReceiveSettings")
    {
        std::string payload = JsonExtractObject(json, "payload");
        std::string settings = JsonExtractObject(payload, "settings");

        // Audio level (VU) meter button: update the configured channel and
        // re-render the meter with the new caption/label. Handled separately
        // because meters do not use the organ/switch rendering path below.
        if (action == "com.ahlbornbridge.levelmeter")
        {
            std::string meterChannel = JsonExtractString(settings, "meterChannel");
            if (meterChannel.empty())
                meterChannel = "AUDIO_FRONT_L";
            {
                std::lock_guard<std::mutex> lk(g_buttonsMutex);
                auto it = g_visibleButtons.find(context);
                if (it != g_visibleButtons.end())
                    it->second.meterChannel = meterChannel;
            }
            float level = 0.0f, dB = -60.0f;
            {
                std::lock_guard<std::mutex> ml(g_levelByChannelMutex);
                auto it = g_levelByChannel.find(meterChannel);
                if (it != g_levelByChannel.end())
                {
                    level = it->second.first;
                    dB = it->second.second;
                }
            }
            Log("[SD] didReceiveSettings: meter context=%.40s channel=%s", context.c_str(), meterChannel.c_str());
            SdSetImage(context, BuildLevelMeterSvg(level, dB, MeterChannelLabel(meterChannel)), 0);
            SdSetTitle(context, "", 0);
            return;
        }

        int organIndex = JsonExtractInt(settings, "organIndex");
        bool currentOrgan = JsonExtractBool(settings, "currentOrgan", false);
        int switchIndex = JsonExtractInt(settings, "switchIndex");
        bool switchIsOn = false;
        {
            std::lock_guard<std::mutex> sk(g_switchStateMutex);
            auto sit = g_currentSwitchStateByIndex.find(switchIndex);
            if (sit != g_currentSwitchStateByIndex.end())
                switchIsOn = sit->second;
        }
        std::string organName = JsonExtractString(settings, "organName");
        std::string switchName = JsonExtractString(settings, "switchName");

        Log("[SD] didReceiveSettings: context=%.40s organIndex=%d switchIndex=%d organName=%s switchName=%s",
            context.c_str(), organIndex, switchIndex, organName.c_str(), switchName.c_str());

        std::string actionName;
        bool logoHandled = false;
        {
            const bool logoMode = IsLogoModeActive();
            std::lock_guard<std::mutex> lk(g_buttonsMutex);
            auto it = g_visibleButtons.find(context);
            if (it != g_visibleButtons.end())
            {
                actionName = it->second.action;
                it->second.organIndex = organIndex;
                it->second.currentOrgan = currentOrgan;
                it->second.switchIndex = switchIndex;
                it->second.switchIsOn = switchIsOn;
                if (!organName.empty())
                    it->second.organName = organName;
                if (!switchName.empty())
                    it->second.organName = switchName;
                logoHandled = RenderLogoKey(context, it->second, logoMode);
            }
        }
        if (logoHandled)
            return;

        std::string title = (actionName == "com.ahlbornbridge.activesensing") ? ResolveActiveSensingTitle()
                           : ((actionName == "com.ahlbornbridge.switch") ? ResolveSwitchTitle(switchIndex, switchName)
                                                                            : ResolveButtonTitle(organIndex, organName));

        int loaded;
        bool loadedUsesVstLink;
        bool consoleConnected;
        bool hauptwerkRunning;
        {
            std::lock_guard<std::mutex> sl(g_stateMutex);
            loaded = g_loadedOrganIndex;
            loadedUsesVstLink = g_loadedOrganUsesVstLink;
            consoleConnected = g_consoleConnected;
            hauptwerkRunning = g_hauptwerkRunning;
        }
        // For a "current organ" button, resolve to whatever organ is loaded now.
        int effectiveOrganIndex = currentOrgan ? loaded : organIndex;
        if (currentOrgan)
            title = (actionName == "com.ahlbornbridge.switch") ? title : ResolveButtonTitle(effectiveOrganIndex, organName);
        bool isSwitchAction = (actionName == "com.ahlbornbridge.switch");
        bool isActiveSensingAction = (actionName == "com.ahlbornbridge.activesensing");
        int switchChannel = 0;
        if (isSwitchAction)
        {
            std::lock_guard<std::mutex> sk(g_switchesMutex);
            for (const auto& s : g_switches)
                if (s.index == switchIndex) { switchChannel = s.channel; break; }
        }
        bool isLoaded = isActiveSensingAction
            ? g_activeSensingEnabledState.load()
            : (isSwitchAction ? switchIsOn : (effectiveOrganIndex == loaded && loaded > 0));
        std::string svg = isActiveSensingAction
            ? BuildConsolePowerButtonSvg(title, isLoaded)
            : (isSwitchAction
                ? BuildSwitchButtonSvg(title, isLoaded, switchChannel)
                : BuildButtonSvg(title, isLoaded, isLoaded && loadedUsesVstLink, consoleConnected, hauptwerkRunning));
        SdSetImage(context, svg, 0);
        SdSetImage(context, svg, 1);
        SdSetTitle(context, "", 0);
        SdSetTitle(context, "", 1);
        SdSetState(context, isLoaded ? 1 : 0);
    }
}

// ─── WebSocket connection ───────────────────────────────────────────────

static bool ConnectWebSocket()
{
    g_hSession = WinHttpOpen(L"AhlbornBridgeSD/1.0",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!g_hSession)
    {
        Log("[WS] WinHttpOpen failed: %lu", GetLastError());
        return false;
    }

    g_hConnect = WinHttpConnect(g_hSession, L"127.0.0.1", (INTERNET_PORT)g_port, 0);
    if (!g_hConnect)
    {
        Log("[WS] WinHttpConnect failed: %lu", GetLastError());
        return false;
    }

    g_hRequest = WinHttpOpenRequest(g_hConnect, L"GET", L"/",
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (!g_hRequest)
    {
        Log("[WS] WinHttpOpenRequest failed: %lu", GetLastError());
        return false;
    }

    // Request WebSocket upgrade
    BOOL bResult = WinHttpSetOption(g_hRequest,
        WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0);
    if (!bResult)
    {
        Log("[WS] SetOption failed: %lu", GetLastError());
        return false;
    }

    bResult = WinHttpSendRequest(g_hRequest,
        WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0);
    if (!bResult)
    {
        Log("[WS] SendRequest failed: %lu", GetLastError());
        return false;
    }

    bResult = WinHttpReceiveResponse(g_hRequest, nullptr);
    if (!bResult)
    {
        Log("[WS] ReceiveResponse failed: %lu", GetLastError());
        return false;
    }

    g_hWebSocket = WinHttpWebSocketCompleteUpgrade(g_hRequest, 0);
    if (!g_hWebSocket)
    {
        Log("[WS] CompleteUpgrade failed: %lu", GetLastError());
        return false;
    }

    // Close the request handle - no longer needed after upgrade
    WinHttpCloseHandle(g_hRequest);
    g_hRequest = nullptr;

    Log("[WS] WebSocket connected to port %d", g_port);
    return true;
}

// ─── Command-line parsing ───────────────────────────────────────────────

static bool ParseArgs(int argc, char* argv[])
{
    for (int i = 1; i < argc; ++i)
    {
        std::string arg = argv[i];
        if (arg == "-port" || arg == "--port")
        {
            if (++i < argc) g_port = atoi(argv[i]);
        }
        else if (arg == "-pluginUUID" || arg == "--pluginUUID")
        {
            if (++i < argc) g_pluginUUID = argv[i];
        }
        else if (arg == "-registerEvent" || arg == "--registerEvent")
        {
            if (++i < argc) g_registerEvent = argv[i];
        }
        else if (arg == "-info" || arg == "--info")
        {
            if (++i < argc)
            {
                // Record every device ({"id":"...", ..., "type":N}) so profile
                // switches reach all connected devices, including +XL.
                std::string info = argv[i];
                size_t pos = info.find("\"devices\"");
                while (pos != std::string::npos)
                {
                    size_t idPos = info.find("\"id\":\"", pos);
                    if (idPos == std::string::npos) break;
                    idPos += 6;
                    size_t idEnd = info.find('"', idPos);
                    size_t objEnd = info.find('}', idEnd);
                    // Skip nested "size":{...} object to reach the device's closing brace.
                    size_t sizePos = info.find("\"size\"", idEnd);
                    if (sizePos != std::string::npos && sizePos < objEnd)
                        objEnd = info.find('}', objEnd + 1);
                    if (idEnd == std::string::npos || objEnd == std::string::npos) break;
                    std::string obj = info.substr(idPos - 6, objEnd - idPos + 7);
                    std::string id = info.substr(idPos, idEnd - idPos);
                    int type = JsonExtractInt(obj, "type");
                    {
                        std::lock_guard<std::mutex> dl(g_deviceMutex);
                        g_deviceTypeById[id] = type;
                    }
                    Log("[SD] info device: id=%s type=%d", id.c_str(), type);
                    pos = objEnd;
                }
            }
        }
    }

    if (g_port == 0 || g_pluginUUID.empty() || g_registerEvent.empty())
    {
        Log("Usage: AhlbornBridgeSD.exe -port <port> -pluginUUID <uuid> -registerEvent <event> -info <json>");
        return false;
    }
    return true;
}

// ─── Main ───────────────────────────────────────────────────────────────

// Numpad 1-6 select which +XL dial is controlled (default 6 = sub-mode);
// numpad +/- simulate one tick of that dial, numpad Enter a press. With an
// organ loaded the Hauptwerk Display dials are driven, otherwise the
// AhlbornBridge XL status panel dials (dial 6 press = Hauptwerk hide/show).
// Keys are not swallowed; autorepeat is ignored (one step per press).
static std::atomic<int> g_numpadDial{ 5 };

static void SimulateDialEvent(int ticks, bool release = false)
{
    bool organLoaded;
    {
        std::lock_guard<std::mutex> sl(g_stateMutex);
        organLoaded = g_loadedOrganIndex > 0;
    }
    int dial = g_numpadDial.load();
    const char* action = organLoaded ? "com.ahlbornbridge.hwdisplay" : "com.ahlbornbridge.status";
    std::string context;
    {
        std::lock_guard<std::mutex> hl(g_hwDisplayMutex);
        const auto& contexts = organLoaded ? g_hwDisplayIndexByContext : g_statusDisplayByContext;
        for (const auto& kv : contexts)
            if (kv.second == dial) { context = kv.first; break; }
    }
    if (context.empty()) { Log("[SD] numpad: dial %d not visible (%s)", dial + 1, action); return; }
    if (ticks == 0)
    {
        Log("[SD] numpad Enter -> dial %d %s (%s)", dial + 1, release ? "release" : "press", action);
        HandleSdEvent(std::string("{\"event\":\"") + (release ? "dialUp" : "dialDown") +
                      "\",\"action\":\"" + action + "\",\"context\":\"" + context +
                      "\",\"payload\":{}}");
        return;
    }
    Log("[SD] numpad %c -> dial %d (%s)", ticks > 0 ? '+' : '-', dial + 1, action);
    HandleSdEvent(std::string("{\"event\":\"dialRotate\",\"action\":\"") + action + "\",\"context\":\"" + context +
                  "\",\"payload\":{\"ticks\":" + std::to_string(ticks) + "}}");
}

static LRESULT CALLBACK NumpadHookProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    if (nCode == HC_ACTION)
    {
        static bool s_addDown = false, s_subDown = false, s_enterDown = false;
        auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lParam);
        bool down = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
        bool up = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
        if (down && kb->vkCode >= VK_NUMPAD1 && kb->vkCode <= VK_NUMPAD6)
        {
            g_numpadDial = static_cast<int>(kb->vkCode - VK_NUMPAD1);
            Log("[SD] numpad: dial %d selected", g_numpadDial.load() + 1);
        }
        if (kb->vkCode == VK_RETURN && (kb->flags & LLKHF_EXTENDED))
        {
            if (down && !s_enterDown)
            {
                s_enterDown = true;
                std::thread([]() { SimulateDialEvent(0); }).detach();
            }
            else if (up && s_enterDown)
            {
                s_enterDown = false;
                std::thread([]() { SimulateDialEvent(0, true); }).detach();
            }
        }
        bool* state = kb->vkCode == VK_ADD ? &s_addDown : (kb->vkCode == VK_SUBTRACT ? &s_subDown : nullptr);
        if (state)
        {
            if (down && !*state)
            {
                *state = true;
                int ticks = kb->vkCode == VK_ADD ? 1 : -1;
                std::thread([ticks]() { SimulateDialEvent(ticks); }).detach();
            }
            else if (up)
                *state = false;
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

static void NumpadHookThread()
{
    HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, NumpadHookProc, GetModuleHandleW(nullptr), 0);
    if (!hook) { Log("[Main] Numpad hook failed (%lu)", GetLastError()); return; }
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {}
    UnhookWindowsHookEx(hook);
}

int main(int argc, char* argv[])
{
    LogInit();
    Log("======== AhlbornBridgeSD plugin starting ========");

    if (!ParseArgs(argc, argv))
        return 1;

    // Load background images (optional PNG files in images/ folder)
    LoadBackgroundImages();

    Log("[Main] port=%d pluginUUID=%s registerEvent=%s",
        g_port, g_pluginUUID.c_str(), g_registerEvent.c_str());

    // Connect WebSocket to Stream Deck
    if (!ConnectWebSocket())
    {
        Log("[Main] Failed to connect WebSocket");
        return 1;
    }

    // Register with Stream Deck
    std::string regMsg = "{\"event\":\"" + g_registerEvent +
        "\",\"uuid\":\"" + g_pluginUUID + "\"}";
    if (!WsSend(regMsg))
    {
        Log("[Main] Failed to send registration");
        return 1;
    }
    Log("[Main] Registered with Stream Deck");

    // Start pipe reader thread (connects to AhlbornBridge)
    std::thread pipeThread(PipeReaderThread);

    // Start HTTP listener for direct PI → Plugin communication
    std::thread httpThread(HttpListenerThread);

    std::thread(NumpadHookThread).detach();

    // WebSocket receive loop (main thread)
    char wsBuffer[65536];
    std::string wsAccum;  // accumulate fragments
    while (g_running)
    {
        DWORD bytesRead = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE bufferType;

        // NOTE: No mutex here — WinHTTP supports concurrent send/receive
        // on the same WebSocket handle. Locking here would deadlock with
        // WsSend() called from the pipe reader thread.
        DWORD err = WinHttpWebSocketReceive(g_hWebSocket,
            wsBuffer, sizeof(wsBuffer) - 1, &bytesRead, &bufferType);

        if (err != NO_ERROR)
        {
            Log("[WS] Receive failed: %lu", err);
            g_running = false;
            break;
        }

        if (bufferType == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE)
        {
            Log("[WS] Server closed connection");
            g_running = false;
            break;
        }

        // Handle WebSocket fragments
        if (bufferType == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE)
        {
            wsAccum.append(wsBuffer, bytesRead);
            Log("[WS] Fragment received (%lu bytes, total=%d)", bytesRead, (int)wsAccum.size());
            continue;
        }

        // Complete message (possibly preceded by fragments)
        std::string json;
        if (!wsAccum.empty())
        {
            wsAccum.append(wsBuffer, bytesRead);
            json = std::move(wsAccum);
            wsAccum.clear();
            Log("[WS] Recv assembled (%d bytes): %.300s", (int)json.size(), json.c_str());
        }
        else
        {
            json.assign(wsBuffer, bytesRead);
            Log("[WS] Recv (%d bytes): %.300s", (int)json.size(), json.c_str());
        }

        HandleSdEvent(json);
    }

    // Cleanup
    Log("[Main] Shutting down...");
    g_running = false;

    // Close pipe to unblock reader thread
    {
        std::lock_guard<std::mutex> lk(g_pipeMutex);
        if (g_pipe != INVALID_HANDLE_VALUE)
        {
            CloseHandle(g_pipe);
            g_pipe = INVALID_HANDLE_VALUE;
        }
    }

    // Close HTTP listener to unblock accept
    if (g_httpListener != INVALID_SOCKET)
    {
        closesocket(g_httpListener);
        g_httpListener = INVALID_SOCKET;
    }

    if (pipeThread.joinable())
        pipeThread.join();
    if (httpThread.joinable())
        httpThread.join();

    {
        std::lock_guard<std::mutex> lk(g_wsMutex);
        if (g_hWebSocket)
        {
            WinHttpWebSocketClose(g_hWebSocket,
                WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
            WinHttpCloseHandle(g_hWebSocket);
        }
    }
    if (g_hConnect) WinHttpCloseHandle(g_hConnect);
    if (g_hSession) WinHttpCloseHandle(g_hSession);

    Log("[Main] Plugin stopped");
    if (g_logFile) fclose(g_logFile);
    return 0;
}
