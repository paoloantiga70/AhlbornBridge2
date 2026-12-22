#pragma once

#include <windows.h>
#include <string>
#include <vector>

#define LOAD_FAVORITE_ORGAN_1   1
#define LOAD_FAVORITE_ORGAN_2   2
#define LOAD_FAVORITE_ORGAN_3   3
#define LOAD_FAVORITE_ORGAN_4   4
#define LOAD_FAVORITE_ORGAN_5   5
#define LOAD_FAVORITE_ORGAN_6   6
#define LOAD_FAVORITE_ORGAN_7   7
#define LOAD_FAVORITE_ORGAN_8   8

// Sends MIDI message BF 50 00 (CC ch16, CC#80, value 0) on the current output device.
void SendUnloadOrganMidiMessage(bool resetSwitches = true);

// Named pipe server for Stream Deck plugin IPC
void StartStreamDeckPipeServer();
void StopStreamDeckPipeServer();

// Launch/close the Elgato Stream Deck desktop application alongside this app.
bool IsStreamDeckAppRunning();
void LaunchStreamDeckApp();
void CloseStreamDeckApp();

// Notify the connected Stream Deck plugin of state changes.
// Safe to call even when no plugin is connected.
void NotifyStreamDeckOrganList();
void NotifyStreamDeckOrganState(int loadedIndex);
void NotifyStreamDeckOrganUnloaded(bool resetSwitches = true);
void NotifyStreamDeckSwitchState(int switchIndex, bool isOn);
void NotifyStreamDeckSwitchesForOrgan(int loadedIndex);
// Resends the preset list of an installed organ (e.g. after presets were renamed).
void NotifyStreamDeckPresets(int installedIndex);
void NotifyStreamDeckActiveSensingState(bool enabled);
void NotifyStreamDeckAltiverbUiState(bool isOpen);

// Highlights the Stream Deck button of a church (empty string clears the highlight).
void NotifyStreamDeckChurchHighlight(const std::string& churchName);
// Pushes a DSP parameter value to a Stream Deck LCD display.
void NotifyStreamDeckDspValue(const std::string& dspTarget, const std::string& param, float value);
// Reports whether DSP_FRONT/SIDE/REAR are in Bypass (also carried by every state message).
void NotifyStreamDeckDspBypass(bool bypass);

struct AhlbornSwitchInfo;

// Updates organ titles in the existing SD profile files and restarts Stream Deck.
// Called automatically when organ names change.
void UpdateStreamDeckProfileTitles();
void SendAhlbornSwitchControlChange(int channel, int controlChange, int value);
// Closes the physical MIDI output handle used for console LED sync. Call at app shutdown.
void ClosePhysicalOutputForSwitches();

// Mirrors a MIDI message received from "Hauptwerk Virtual (B)" to the physical
// console output for LED register sync.  Called from MidiInProc; best-effort.
void MirrorHauptwerkOutputToConsole(DWORD midiMsg);

// Refreshes the internal cache of AhlbornSwitchInfo used by MirrorHauptwerkOutputToConsole.
// Call after organ load so the cache reflects the current switch definitions.
void RefreshSwitchesCache();

// Structure and queue APIs for monitoring MIDI messages sent to the physical console.
struct ConsoleMidiMonitorEntry
{
    SYSTEMTIME timestamp;
    std::wstring source;     // L"SwitchCC" or L"HwMirror"
    std::wstring targetDev;  // e.g. L"Focusrite USB MIDI"
    int channel;             // 1..16
    int controlChange;       // 0..127
    int value;               // 0..127
    std::wstring switchName; // Switch name if matched/known
    std::wstring result;     // L"OK", L"FAILED", L"SKIPPED", etc.
};

void PushConsoleMidiMonitorEvent(const std::wstring& source, const std::wstring& targetDev,
    int channel, int controlChange, int value, const std::wstring& switchName, const std::wstring& result);
std::vector<ConsoleMidiMonitorEntry> PopConsoleMidiMonitorEvents();
void ClearConsoleMidiMonitorEvents();