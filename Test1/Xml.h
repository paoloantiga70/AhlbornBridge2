#pragma once

#include <windows.h>
#include <string>
#include <vector>
#include <map>

struct InstalledOrganInfo
{
    std::wstring id;
    std::wstring displayName;
    std::wstring name;
    std::wstring uniqueOrganId;
    std::wstring outputDeviceId;
    std::wstring biduleProfile;
    int numberChannels = 0;
};

struct AudioDeviceInfo
{
    std::wstring id;
    std::wstring name;
};

struct AhlbornSwitchInfo
{
    std::wstring name;
    int channel = 1;
    int controlChange = 0;
    int valueOn = 127;
    int valueOff = 0;
    bool momentary = false;
};

// A Hauptwerk cache preset: cache file + organ settings file (+ Bidule profile).
struct HauptwerkCachePreset
{
    int number = 0;            // preset number (1..N)
    std::wstring name;         // descriptive name
    std::wstring date;         // creation timestamp "YYYY-MM-DD HH:MM"
    std::wstring filePath;     // full path to the preset cache file on disk
    bool isCurrent = false;    // preset in use: it owns the active (unsuffixed) Hauptwerk files
    bool hasCache = false;
    bool hasConfig = false;    // OrganIDnnnnnnConfig.OrganConfig_Hauptwerk_xml
    bool hasBiduleProfile = false;
};

// ---------- Dynamic multi-device assignment (new API) ----------
// Load/save ordered lists of assigned device names for inputs and outputs.
std::vector<std::wstring> LoadAssignedMidiInputNames();
std::vector<std::wstring> LoadAssignedMidiOutputNames();
bool SaveAssignedMidiInputNames(const std::vector<std::wstring>& names);
bool SaveAssignedMidiOutputNames(const std::vector<std::wstring>& names);
bool SaveFixedHauptwerkOutputName(const std::wstring& name);
std::wstring LoadFixedHauptwerkOutputName();
std::vector<InstalledOrganInfo> LoadInstalledOrganInfos();
std::vector<AudioDeviceInfo> LoadAudioOutputDevices();
bool SaveInstalledOrganOutputDevice(const std::wstring& uniqueOrganId, const std::wstring& outputDeviceId);
bool SaveInstalledOrganBiduleProfile(const std::wstring& uniqueOrganId, const std::wstring& biduleProfile);
bool EnsureHauptwerkAudioOutputDeviceId(const std::wstring& outputDeviceId, bool* changed = nullptr);
bool IsHauptwerkAudioOutputDeviceIdAligned(const std::wstring& outputDeviceId);

// Write the Hauptwerk Config.Config_Hauptwerk_xml to reflect the given
// MIDI input and output device names.  Looks up each name in the
// PreviouslySeenDevice list (typ=2 for inputs, typ=3 for outputs) to find
// the matching id, then replaces EnabledMIDIInputPort / EnabledMIDIOutputPort.
// Returns true if the file was written successfully.
bool WriteHauptwerkMidiConfig(const std::vector<std::wstring>& inputNames,
                              const std::vector<std::wstring>& outputNames);

// Read the <Control_MainStartUpModeCode> value from Config.Config_Hauptwerk_xml.
// Returns true and sets modeCode when the file/node is available and parsable;
// returns false (leaving modeCode unchanged) otherwise.
bool LoadHauptwerkMainStartupModeCode(int& modeCode);

// Configure AudioOutputSystem and AudioOutputUnit sections in the Hauptwerk
// Config.Config_Hauptwerk_xml with the fixed preset for this installation.
// Called once on first install after MIDI device detection.
// The <dev> field in AudioOutputUnit entries is left empty and must be
// filled later when the audio device ID is known.
bool WriteHauptwerkAudioConfig();

// ---------- Legacy wrappers (kept for backward compat) ----------
bool SaveSelectedDeviceId(UINT deviceId);
bool LoadSelectedDeviceId(UINT& deviceId);
bool SaveSelectedInput2DeviceId(UINT deviceId);
bool LoadSelectedInput2DeviceId(UINT& deviceId);
bool SaveSelectedOutputDeviceId(UINT deviceId);
bool LoadSelectedOutputDeviceId(UINT& deviceId);
bool SaveSelectedOutput2DeviceId(UINT deviceId);
bool LoadSelectedOutput2DeviceId(UINT& deviceId);
bool SaveMidiRouterEnabled(bool enabled);
bool LoadMidiRouterEnabled(bool& enabled);
bool SaveCloseSettingsOnDisconnect(bool enabled);
bool LoadCloseSettingsOnDisconnect(bool& enabled);
bool SaveShowDebugConsole(bool enabled);
bool LoadShowDebugConsole(bool& enabled);
bool SaveCheckForUpdateOnStart(bool enabled);
bool LoadCheckForUpdateOnStart(bool& enabled);
bool SaveLastSeenAppVersion(const std::wstring& version);
bool LoadLastSeenAppVersion(std::wstring& version);
std::wstring LoadChangelogForVersion(const std::wstring& version);
bool SaveBidulePath(const std::wstring& path);
bool LoadBidulePath(std::wstring& path);
bool SaveBiduleCloseOnUnload(bool enabled);
bool LoadBiduleCloseOnUnload(bool& enabled);
bool SaveBiduleHideHauptwerkOnAltiverbUi(bool enabled);
bool LoadBiduleHideHauptwerkOnAltiverbUi(bool& enabled);

// Bidule OSC/UDP port configuration (DSP input, Level input, OSC output).
void LoadBiduleOscPorts();
bool SaveBiduleOscPorts(bool dspEnabled, int dspPort,
                        bool levelEnabled, int levelPort,
                        bool oscOutEnabled, int oscOutPort);
bool IsBiduleDspPortEnabled();
int  GetBiduleDspPort();
bool IsBiduleLevelPortEnabled();
int  GetBiduleLevelPort();
bool IsBiduleOscOutEnabled();
int  GetBiduleOscOutPort();

bool SaveActiveSensingEnabled(bool enabled);
bool LoadActiveSensingEnabled(bool& enabled);
bool SaveActiveSensingOutputName(const std::wstring& name);
bool LoadActiveSensingOutputName(std::wstring& name);
void RefreshSettingsFile();
// uniqueOrganId of the last organ loaded in Hauptwerk (Options/LastLoadedOrgan).
std::wstring GetLastLoadedOrgan();
void SaveLastLoadedOrgan(const std::wstring& uniqueOrganId);

// ---------- Hauptwerk cache presets ----------
// A preset = cache file + organ settings file (+ its PrimaryBackup) + Bidule profile
// "<organ name> (PresetNN).bidule". The preset in use (CurrentPresetUsed) owns the
// active Hauptwerk files; the others are parked as ".PresetNN". Files are only
// moved (caches are several GB) and the organ must not be loaded.
std::wstring GetHauptwerkLogFilePath();
// CurrentPresetUsed of the organ (assigned on first use).
int GetCurrentCachePresetNumber(const std::wstring& uniqueOrganId);
// Bidule profile file name of the preset in use: "<organ name> (PresetNN).bidule".
std::wstring BuildCurrentPresetBiduleProfileFileName(const std::wstring& uniqueOrganId);
// Label of the preset in use for display: "Preset NN" or "Preset NN - <name>".
std::wstring GetCurrentCachePresetLabel(const std::wstring& uniqueOrganId);
// All presets of the organ, including the one in use.
std::vector<HauptwerkCachePreset> EnumerateCachePresets(const std::wstring& uniqueOrganId);
// Called while the rank options dialog is open: parks the active files as the
// preset in use so Hauptwerk writes new ones on OK. outParkedNumber = 0 when
// there was nothing to park.
bool ParkActivePresetForRebuild(const std::wstring& uniqueOrganId, int& outParkedNumber, std::wstring& errorMessage);
// The dialog was accepted: the files Hauptwerk writes become a new preset in use.
bool CommitRebuiltPreset(const std::wstring& uniqueOrganId, int parkedNumber, int& outNewNumber);
// Moves the parked files back. With committedNumber > 0 it also undoes the commit,
// but only while Hauptwerk has not written any new active file.
bool RollbackParkedPreset(const std::wstring& uniqueOrganId, int parkedNumber, int committedNumber,
                          std::wstring& errorMessage);
// Parks the preset in use and activates presetNumber (files + Bidule association).
// warningMessage is set for presets of the old cache-only format.
bool SwitchToCachePreset(const std::wstring& uniqueOrganId, int presetNumber, std::wstring& errorMessage,
                         std::wstring& warningMessage);
// Deletes all files of a parked preset (the preset in use cannot be deleted).
bool DeleteCachePreset(const std::wstring& uniqueOrganId, int presetNumber, std::wstring& errorMessage);
// Bidule profile files of the organ: the associated one and every "(PresetNN)" one.
std::vector<std::wstring> ListOrganBiduleProfileFiles(const std::wstring& uniqueOrganId);
// Drops associations and gain memory of Bidule profiles deleted outside the bridge,
// so the organ falls back to the Default template. Returns true when anything changed.
bool ReconcileOrganBiduleProfiles(const std::wstring& uniqueOrganId);
// Clears the organ's Bidule association; with deleteFiles it also deletes every
// profile file of the organ (with backups and gain memory). Returns files deleted.
int ClearOrganBiduleProfiles(const std::wstring& uniqueOrganId, bool deleteFiles);
// Finds the files left by organs no longer installed in Hauptwerk (settings, presets and
// caches of every Hauptwerk configuration, Config_patch backups, Bidule preset profiles)
// and deletes them after confirmation, with their presets and patch records in Settings.xml.
void CleanUpUninstalledOrganFiles(HWND owner);
// Deletes only the Bidule profile of one preset, keeping its Hauptwerk files.
bool DeleteCachePresetBiduleProfile(const std::wstring& uniqueOrganId, int presetNumber);
bool RenameCachePreset(const std::wstring& uniqueOrganId, int presetNumber, const std::wstring& newName);

// ---------- Rank audio settings (<ObjectList ObjectType="AudioOutputRankMapping">) ----------
// One <o> node of the organ config that carries the rank audio options. Nodes that
// only hold routing (<rank> + <dest>) are skipped.
struct RankAudioSettings
{
    int rank = 0;
    int group = 0;           // <ugrp>  audio output group
    int channelFormat = 0;   // <uchfm> mono/stereo mode
    int truncation = 0;      // <utrnc> truncated samples (1 = normal, full release samples)
    int resolution = 0;      // <uresn> sample resolution code (3 = 16-bit, 5 = 24-bit)
};

struct OrganAudioConfigSummary
{
    bool found = false;                    // config file read and section present
    std::wstring configPath;
    std::vector<RankAudioSettings> ranks;
    std::map<int, int> truncationCounts;   // utrnc -> number of ranks
    std::map<int, int> groupCounts;        // ugrp  -> number of ranks
    std::map<int, int> channelFormatCounts;// uchfm -> number of ranks
    std::map<int, int> resolutionCounts;   // uresn -> number of ranks
    double memoryBytes = 0.0;              // <Control_TotalMemUsageBytesWithCurrentSettings>

    // At least one rank uses truncated (simulated dry / semi-dry) samples.
    bool IsTruncated() const;
    // utrnc used by most ranks (0 when no rank has audio settings).
    int DominantTruncation() const;
};

// Parses the AudioOutputRankMapping section of an OrganConfig_Hauptwerk_xml file.
std::vector<RankAudioSettings> ReadRankAudioSettings(const std::wstring& configPath);
// Analyzes the organ config of a preset: presetNumber 0 (or the preset in use) reads
// the active config, any other number reads the parked ".PresetNN" config.
OrganAudioConfigSummary AnalyzeOrganAudioConfig(const std::wstring& uniqueOrganId, int presetNumber = 0);
// Hauptwerk "Truncated samples" option text for a <utrnc> value (1..17).
std::wstring TruncationModeLabel(int truncation);
// One-line description, e.g. "31 ranks; truncation: 2 - Simulated dry, ... x31; groups: 1 x31; uchfm: 2 x31".
std::wstring FormatOrganAudioConfigSummary(const OrganAudioConfigSummary& summary);
// Names the organ's presets that still have the default "Preset NN" name after
// their rank options, e.g. "Original (Front+Rear, 16 bit)" (memory usage is
// added when two names match). Returns the number of presets renamed.
int AutoNameCachePresets(const std::wstring& uniqueOrganId);

// Hauptwerk audio groups and outputs (general settings Config.Config_Hauptwerk_xml):
// AudioOutputSystem <id> = rank <ugrp>, named <nam>; the AudioOutputUnit entry with
// <grp> = group lists in <axNout> the <id>s of the physical outputs it plays through.
struct AudioPhysicalOutput
{
    int id = 0;
    std::wstring name;       // e.g. "10). FRONT"
    int firstChannel = 0;    // <ch1dvch>: 1 = channels 1-2, 3 = channels 3-4, ...
};

struct AudioGroupOutputs
{
    int group = 0;
    std::wstring name;       // e.g. "Close"
    std::vector<AudioPhysicalOutput> outputs;
};

// Group id -> group name and physical outputs. Empty when the file cannot be read.
std::map<int, AudioGroupOutputs> ReadAudioGroupOutputs();
// Returns the (configurable) title of the Hauptwerk "Rank Audio/Memory Options
// and Routing" dialog. Default is the English title; override via
// Options/RankOptionsDialogTitle in Settings.xml for localized Hauptwerk.
std::wstring GetRankOptionsDialogTitle();

// Force a re-read of the standby organ names from the Hauptwerk config.
// Call this when Hauptwerk is launched or detected running so the cache
// is refreshed with up-to-date data.
void ReloadStandbyOrgans();

// Force a re-scan of installed organs from the OrganDefinitions folder
// and persist the updated list to Settings.xml.
void ReloadInstalledOrgans();

// Returns the standby organ names (1..32) read from Settings.xml.
// The vector always has 32 entries; unused slots are empty strings.
// Slots 0..7  correspond to Standby_Organ01..08 (Hauptwerk config nodes).
// Slots 8..31 correspond to sborg09..sborg32 (Hauptwerk config nodes).
std::vector<std::wstring> LoadStandbyOrganNames();

// Returns the names of all installed organs found in the OrganDefinitions
// folder, as written to the <InstalledOrgans> section of Settings.xml.
std::vector<std::wstring> LoadInstalledOrganNames();
std::vector<AhlbornSwitchInfo> LoadAhlbornSwitches();
bool SaveOrganSwitchState(const std::wstring& uniqueOrganId, int switchIndex, bool isOn);
std::map<int, bool> LoadOrganSwitchStates(const std::wstring& uniqueOrganId);

// Detect / configure Hauptwerk installation folders.
// On first run, checks the default install path or shows a folder picker.
// Reads FileLocations to extract UserData, SampleSets and WorkingFiles paths.
// Returns true if paths were successfully configured.
bool InitHauptwerkPaths();

// Load the saved Hauptwerk application root folder from Settings.xml.
bool LoadHauptwerkAppPath(std::wstring& path);

// Returns the physical MIDI output fixed at first installation and always
// preserved in Hauptwerk's EnabledMIDIOutputPort list.
std::wstring LoadPrimaryHauptwerkOutputName();

// Read actual enabled MIDI input and output ports straight from Hauptwerk's Config.Config_Hauptwerk_xml
void ReadActualHauptwerkMidiPorts(std::vector<std::wstring>& inputNames, std::vector<std::wstring>& outputNames);

// Start/stop a background thread that monitors the OrganDefinitions folder
// for file additions or removals and automatically calls ReloadInstalledOrgans().
void StartOrganFolderWatcher();
void StopOrganFolderWatcher();

// Start/stop a background thread that monitors Config0-OrganSettings for
// writes to the currently loaded organ's config file and automatically
// calls BuildOrganStopMappings() when Hauptwerk saves new stop assignments.
// Call StartOrganConfigWatcher with the uniqueOrganId on organ load,
// and StopOrganConfigWatcher on organ unload.
void StartOrganConfigWatcher(const std::wstring& uniqueOrganId);
void StopOrganConfigWatcher();

// Load/save the enabled (open) state of each MIDI device LED toggle.
bool LoadMidiInput1DeviceEnabled(bool& enabled);
bool LoadMidiInput2DeviceEnabled(bool& enabled);
bool LoadMidiOutput1DeviceEnabled(bool& enabled);
bool LoadMidiOutput2DeviceEnabled(bool& enabled);
bool SaveMidiInput1DeviceEnabled(bool enabled);
bool SaveMidiInput2DeviceEnabled(bool enabled);
bool SaveMidiOutput1DeviceEnabled(bool enabled);
bool SaveMidiOutput2DeviceEnabled(bool enabled);

bool SaveStreamDeckSettings(int ccNumber, const std::wstring& midiOut, const std::wstring& midiIn);
bool LoadStreamDeckSettings(int& ccNumber, std::wstring& midiOut, std::wstring& midiIn);
bool SaveStreamDeckPipeServerEnabled(bool enabled);
bool LoadStreamDeckPipeServerEnabled(bool& enabled);

// Hauptwerk process priority settings (idle = no organ, loaded = organ loaded).
// Priority strings: "NORMAL", "ABOVE_NORMAL", "HIGH", "REALTIME"
bool SaveHauptwerkPrioritySettings(const std::wstring& idlePriority, const std::wstring& loadedPriority);
bool LoadHauptwerkPrioritySettings(std::wstring& idlePriority, std::wstring& loadedPriority);

// Returns the path to the AhlbornBridge2 settings directory in the current user's AppData\Roaming.
// Always use this instead of hardcoded paths so it works correctly on any user account.
std::wstring GetSettingsDirPath();
std::wstring GetSettingsFilePath();
bool DeleteSettingsFile();

// Freezes the in-memory switch cache so that reset CCs arriving from the
// physical console during organ unload do not overwrite the captured state.
// Call this immediately before triggering the organ unload sequence.
void FreezeOrganSwitchStateForFlush();
// Releases the freeze set by FreezeOrganSwitchStateForFlush().
void UnfreezeOrganSwitchState();
// Updates the in-memory switch state for an organ without writing to disk.
// Call FlushOrganSwitchStatesToDisk() to persist.
void UpdateInMemorySwitchState(const std::wstring& uniqueOrganId, int switchIndex, bool isOn, const std::wstring& switchName = L"");
// Writes all in-memory switch states to Settings.xml. Call on organ unload and app shutdown.
bool FlushOrganSwitchStatesToDisk();

// Represents a matched mapping between an Ahlborn console stop and a Hauptwerk organ stop.
struct OrganStopMapping
{
    std::wstring hwStopName;     // from <b> in ObjectList ObjectType="Switch" of the organ Definition
    std::wstring ahlbornName;    // from <nam> in AhlbornSwitches of Settings.xml
    int channel  = 0;            // MIDI channel
    int cc       = 70;           // always 70 (from <c>19 → cc 70)
    int dataOn   = 0;            // dataOff + 64
    int dataOff  = 0;            // <s> - 1
    bool midiOut = false;        // true if <i2> exists in the SwitchInputOutput node
};

// Scans the OrganConfig file for the currently loaded organ, matches every
// SwitchInputOutput entry (c==19) against AhlbornSwitches in Settings.xml,
// resolves the Hauptwerk stop name from the organ Definition file, and
// writes the resulting <OrganStopMappings> section to Settings.xml.
// Returns the number of matched stop mappings written (0 on failure).
int BuildOrganStopMappings(const std::wstring& uniqueOrganId);

// Loads the persisted stop mappings for a specific organ from
// <StreamDeck><OrganStopMappings> in Settings.xml.
std::vector<OrganStopMapping> LoadOrganStopMappings(const std::wstring& uniqueOrganId);

// Removes the <ObjectList ObjectType="SwitchInputOutput"> section from the organ's
// OrganConfig_Hauptwerk_xml file and removes its persisted stop mappings from Settings.xml.
bool ResetOrganSwitchInputOutput(const std::wstring& uniqueOrganId);

// Loads/saves the preference for auto-assigning Hauptwerk Virtual (A) to switch outputs on organ load.
bool LoadAutoAssignSwitchOutputs(bool& enabled);
bool SaveAutoAssignSwitchOutputs(bool enabled);

// Loads/saves the preference for restoring saved organ switch states on organ load.
bool LoadRestoreOrganSwitchStates(bool& enabled);
bool SaveRestoreOrganSwitchStates(bool enabled);

// Loads/saves the preference for auto-starting the Elgato Stream Deck app with AhlbornBridge.
bool LoadStreamDeckAppAutoStart(bool& enabled);
bool SaveStreamDeckAppAutoStart(bool enabled);

// Loads/saves the preference for hiding the Hauptwerk main window on external
// console power-on (when Control_MainStartUpModeCode < 4), until an organ is loaded.
bool LoadHideHauptwerkOnConsolePowerOn(bool& enabled);
bool SaveHideHauptwerkOnConsolePowerOn(bool enabled);

// Ensures all SwitchInputOutput nodes in the organ's OrganConfig have the default
// Hauptwerk Virtual (A) output device configured (<i2>1</i2><j2>{hwId}</j2><a3>1</a3>).
bool EnsureOrganSwitchOutputDevices(const std::wstring& uniqueOrganId);

// Writes the MIDI assignments of the SysFunctionSwitchInputOutput and SysFunctionCCInputOutput
// lists into the organ's OrganConfig before it is loaded, from the ready-made blocks in
// %APPDATA%\AhlbornBridge2\Config_patch (or the exe folder), with every assignment pointed at
// "AhlbornBridge Virtual Port (B)". Without those files only the 12 combination nodes
// (<a> 541..550, 581, 613) are enforced. Patched organs are recorded in <Options><OrganConfigPatch>.
bool EnsureOrganSysFunctionSwitchInputs(const std::wstring& uniqueOrganId);

// Dry run of EnsureOrganSysFunctionSwitchInputs: true when the organ's settings file is still
// missing or does not contain the patched nodes yet (nothing is written).
bool IsOrganSysFunctionPatchPending(const std::wstring& uniqueOrganId);
