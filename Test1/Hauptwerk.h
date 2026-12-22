#pragma once
#include "Midi.h"

bool LaunchHauptwerkAndDismissWelcome();
void CloseProcessByName(const wchar_t* processName);
bool IsProcessRunningByName(const wchar_t* processName);
bool LaunchBidule();
bool SendBiduleOscOpenProfile(const std::wstring& profilePath, unsigned short port = 3210);
bool SendBiduleOscFileSaveAs(const std::wstring& profilePath, unsigned short port = 3210);
bool SendBiduleOscPlay(bool play, unsigned short port = 3210);
bool SendBiduleOscStringCommand(const std::wstring& address, const std::wstring& value, unsigned short port = 3210);
bool SendBiduleOscFloatCommand(const std::wstring& address, float value, unsigned short port = 3210);
bool SendBiduleOscIntCommand(const std::wstring& address, int value, unsigned short port = 3210);

// GAIN_xxx plugin value memory. The GAIN plugins drop host-set (OSC) gain values
// when Bidule saves the profile, so the bridge remembers the gains per profile in
// BiduleProfiles\GainMemory.ini and re-applies them after the profile is opened.
// The EQ_xxx graphic EQ parameters (EQA0..EQA6, OGainA) are remembered the same way.
void BiduleGainMemoryArmRestore(const std::wstring& profilePath); // empty path = nothing to restore
void BiduleGainMemorySave(const std::wstring& profilePath);
void BiduleGainMemoryNoteSent(const std::string& oscAddress, float value);
// Returns the value to report to the Stream Deck (stored value while restoring).
float BiduleGainMemoryOnEcho(const std::string& target, const std::string& param, float value);
// Sets the DSP modes (/DSP_xxx/Mode) and the Matrix crosspoints from the organ's
// rank audio options once the just-opened Bidule profile is loaded.
void BiduleAudioRoutingArm(const std::wstring& uniqueOrganId);
void CloseBiduleProcess();
std::wstring DetectBiduleExePath();
bool IsBiduleWindowVisible();
bool EnsureBiduleWindowReady(unsigned int timeoutMs = 10000);
bool ShowBiduleWindow();
bool HideBiduleWindow();
bool ToggleBiduleWindowVisibility();
// Reads current priority settings and applies them to Hauptwerk immediately.
void ApplyHauptwerkPriorityNow();

// Incoming OSC listeners: DSP parameters on UDP 5000, audio levels on UDP 5001.
// Each runs in its own thread; safe to call Start/Stop once.
void StartOscListeners();
void StopOscListeners();

// Enable/disable the OSC monitor: when enabled, every parsed incoming OSC
// message is logged to the debug console as a "[OSC MON]" entry.
void SetOscMonitorEnabled(bool enabled);
bool IsOscMonitorEnabled();

// A single received OSC message captured for the Settings OSC Monitor window.
struct OscMonitorEntry
{
    SYSTEMTIME   timestamp{};
    unsigned short port = 0;   // source UDP port (5000 DSP, 5001 levels)
    std::wstring address;      // e.g. "/DSP_FRONT/RvrbTime"
    std::wstring args;         // e.g. "f=0.45" or "s=\"Church\""
};

// Drains and returns the queued incoming OSC messages (thread-safe). Incoming
// messages are always queued regardless of the console-echo toggle so the
// Settings OSC Monitor window can display live traffic.
std::vector<OscMonitorEntry> PopOscMonitorEvents();
void ClearOscMonitorEvents();
