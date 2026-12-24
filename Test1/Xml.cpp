#include "Xml.h"
#include "Midi.h"
#include "TrayIcon.h"
#include "StreamDeck.h"
#include "Hauptwerk.h"

#include <string>
#include <map>
#include <functional>
#include <set>
#include <vector>
#include <algorithm>
#include <mutex>
#include <atomic>
#include <thread>
#include <shlobj.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")

// Returns the path to the AhlbornBridge2 settings directory for the current user.
std::wstring GetSettingsDirPath()
{
    wchar_t buf[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, buf)))
    {
        std::wstring dir(buf);
        dir += L"\\AhlbornBridge2";
        return dir;
    }
    return std::wstring(L"C:\\Users\\Default\\AppData\\Roaming\\AhlbornBridge2");
}

std::wstring GetSettingsFilePath()
{
    std::wstring dir = GetSettingsDirPath();
    return dir + L"\\Settings.xml";
}

bool DeleteSettingsFile()
{
    std::wstring path = GetSettingsFilePath();
    if (DeleteFileW(path.c_str()))
    {
        printf("[Settings] Deleted %S\n", path.c_str());
        return true;
    }
    DWORD err = GetLastError();
    if (err == ERROR_FILE_NOT_FOUND)
    {
        printf("[Settings] %S not found, nothing to delete.\n", path.c_str());
        return true;
    }
    printf("[Settings] Failed to delete %S (error %lu)\n", path.c_str(), err);
    return false;
}

namespace
{
    // Settings are stored per-user in the Roaming AppData folder.
    // Path: %APPDATA%\AhlbornBridge2\Settings.xml

    bool TryGetTagEnabledAttribute(const std::wstring& xml, const std::wstring& tagName, bool& enabled)
    {
        std::wstring search = L"<" + tagName;
        size_t pos = xml.find(search);
        if (pos == std::wstring::npos) { enabled = true; return true; }
        size_t tagEnd = xml.find(L'>', pos);
        if (tagEnd == std::wstring::npos) return false;
        std::wstring tagContent = xml.substr(pos, tagEnd - pos);
        std::wstring attr = L"enabled=\"";
        size_t attrPos = tagContent.find(attr);
        if (attrPos == std::wstring::npos) { enabled = true; return true; }
        attrPos += attr.size();
        size_t attrEnd = tagContent.find(L'"', attrPos);
        if (attrEnd == std::wstring::npos) return false;
        enabled = (tagContent.substr(attrPos, attrEnd - attrPos) != L"0");
        return true;
    }

    struct DeviceEnabledStates
    {
        bool input1  = true;
        bool input2  = true;
        bool output1 = true;
        bool output2 = true;
    };

    // Forward declarations.
    bool WriteSettingsXml(const std::wstring& inputDeviceName, const std::wstring& input2DeviceName, const std::wstring& outputDeviceName, const std::wstring& output2DeviceName, bool routerEnabled, bool closeSettingsOnDisconnect, bool showDebugConsole, bool checkForUpdateOnStart, const DeviceEnabledStates& devEnabled, bool bootstrapDefaults = false);
    std::wstring ReadHauptwerkStandbyOrgans();
    std::wstring ReadHauptwerkInstalledOrgans();
    void SetCurrentPresetBiduleAttr(std::wstring& organContent, const std::wstring& profile);
    void CheckRemovedOrganBiduleProfiles(const std::wstring& previousFragment, const std::wstring& currentFragment);
    std::wstring FindReusableBiduleProfile(const std::wstring& organName);
    void EnsureAudioSettingsLoaded();
    std::wstring NormalizeAhlbornSwitchesSection(const std::wstring& section);
    std::wstring NormalizeOrganStopMappingsSection(const std::wstring& section);

    // Cached standby-organ XML fragment (read once from the Hauptwerk config).
    std::wstring s_cachedStandbyOrgans;
    bool s_standbyOrgansLoaded = false;

    // Cached installed-organs XML fragment (scanned once from OrganDefinitions).
    std::wstring s_cachedInstalledOrgans;
    bool s_installedOrgansLoaded = false;

    // Cached Stream Deck settings (persisted to <StreamDeck> in Settings.xml).
    std::wstring s_cachedStreamDeckCC = L"81";
    std::wstring s_cachedStreamDeckMidiOut;
    std::wstring s_cachedStreamDeckMidiIn;
    std::wstring s_cachedFixedHauptwerkOutput;
    std::wstring s_cachedOrganSwitchStates;
    // True once s_cachedOrganSwitchStates has been explicitly set (even to "").
    // Prevents WriteSettingsXml from reloading a stale on-disk value after
    // FlushOrganSwitchStatesToDisk has intentionally cleared the cache.
    bool s_organSwitchStatesCacheValid = false;
    bool s_cachedStreamDeckPipeServerEnabled = true;
    bool s_streamDeckSettingsLoaded = false;

    // Cached <OrganStopMappings> XML fragment (built on organ load, persisted to Settings.xml).
    std::wstring s_cachedOrganStopMappings;
    // True once the cache holds the authoritative value: an empty cache after the last
    // organ's mappings were removed must not be reloaded from the stale file.
    bool s_organStopMappingsCacheValid = false;

    // Cached <HauptwerkCachePresets> XML fragment (preset metadata: descriptive name + date,
    // keyed by uniqueOrganId and preset number; persisted to Settings.xml).
    std::wstring s_cachedHauptwerkCachePresets;
    bool s_hauptwerkCachePresetsCacheValid = false;

    // Cached <Options><OrganConfigPatch> body: one <Organ id=.. patch=.. configWrite=.. date=../>
    // line per organ whose settings file has received the Config_patch blocks.
    std::wstring s_cachedOrganConfigPatch;
    bool s_organConfigPatchCacheValid = false;

    // Cached <Options><LastLoadedOrgan>: uniqueOrganId of the last organ loaded in
    // Hauptwerk (preselected on the Stream Deck organ/preset panel).
    std::wstring s_cachedLastLoadedOrgan;
    bool s_lastLoadedOrganCacheValid = false;

    std::wstring NormalizeOrganConfigPatchSection(const std::wstring& section)
    {
        std::wstring out;
        size_t pos = 0;
        while (true)
        {
            size_t s = section.find(L"<Organ ", pos);
            if (s == std::wstring::npos)
                break;
            size_t e = section.find(L"/>", s);
            if (e == std::wstring::npos)
                break;
            out += L"      " + section.substr(s, e + 2 - s) + L"\r\n";
            pos = e + 2;
        }
        return out;
    }

    std::wstring s_cachedBidulePath;
    bool s_cachedBiduleCloseOnUnload = true;
    bool s_cachedBiduleHideHauptwerkOnAltiverbUi = true;

    // Configurable OSC/UDP ports for Bidule integration.
    //   DSP input   : Altiverb DSP parameters (default 5000)
    //   Level input : real-time audio meter levels (default 5001)
    //   OSC output  : commands sent to Bidule, e.g. /play, /open (default 3210)
    // Each port has an enable flag; when disabled the relevant listener is not
    // started (inputs) or no command is sent (output).
    bool s_cachedBiduleDspPortEnabled = true;
    int  s_cachedBiduleDspPort = 5000;
    bool s_cachedBiduleLevelPortEnabled = true;
    int  s_cachedBiduleLevelPort = 5001;
    bool s_cachedBiduleOscOutEnabled = true;
    int  s_cachedBiduleOscOutPort = 3210;
    bool s_cachedAutoAssignSwitchOutputs = true;
    bool s_cachedRestoreOrganSwitchStates = true;
    bool s_cachedStreamDeckAppAutoStart = true;
    bool s_cachedHideHauptwerkOnConsolePowerOn = true;
    bool s_optionTogglesLoaded = false;
    std::wstring s_cachedLastSeenAppVersion;

    std::wstring s_cachedHauptwerkIdlePriority   = L"HIGH";
    std::wstring s_cachedHauptwerkLoadedPriority = L"REALTIME";
    bool s_hauptwerkPriorityLoaded = false;

    // Cached audio output devices (all entries from AudioOutputDevice in Hauptwerk config,
    // persisted to <Audio><Devices> in Settings.xml).
    // Each entry: "<Device id=\"NNN\">name</Device>"
    std::wstring s_cachedAudioDevices;  // raw XML fragmentsi

    std::wstring s_cachedAsioDevId;     // id of first ASIO: device (convenience)
    std::wstring s_cachedAsioDevName;   // name of first ASIO: device
    bool s_audioSettingsLoaded = false;

    const wchar_t* kDefaultAhlbornSwitchesXml =
        LR"(<o><nam>Principale 16'</nam><h>1</h><c>70</c><d>65</d><e>1</e></o>
<o><nam>Subbasso 16'</nam><h>1</h><c>70</c><d>66</d><e>2</e></o>
<o><nam>Ottave 8'</nam><h>1</h><c>70</c><d>67</d><e>3</e></o>
<o><nam>Bordone 8'</nam><h>1</h><c>70</c><d>68</d><e>4</e></o>
<o><nam>Decima Quinta 4'</nam><h>1</h><c>70</c><d>69</d><e>5</e></o>
<o><nam>Ripieno IV</nam><h>1</h><c>70</c><d>72</d><e>8</e></o>
<o><nam>Controfagotto 16'</nam><h>1</h><c>70</c><d>74</d><e>10</e></o>
<o><nam>Regale 4'</nam><h>1</h><c>70</c><d>76</d><e>12</e></o>
<o><nam>Unione I-Ped</nam><h>1</h><c>70</c><d>77</d><e>13</e></o>
<o><nam>Unione II-Ped</nam><h>1</h><c>70</c><d>78</d><e>14</e></o>
<o><nam>Quintadena 16'</nam><h>2</h><c>70</c><d>66</d><e>2</e></o>
<o><nam>Principale 8'</nam><h>2</h><c>70</c><d>67</d><e>3</e></o>
<o><nam>Flauto a camino 8'</nam><h>2</h><c>70</c><d>64</d><e>0</e></o>
<o><nam>Ottava 4'</nam><h>2</h><c>70</c><d>68</d><e>4</e></o>
<o><nam>Flauto a cuspide 4'</nam><h>2</h><c>70</c><d>65</d><e>1</e></o>
<o><nam>Decima quinta 2'</nam><h>2</h><c>70</c><d>69</d><e>5</e></o>
<o><nam>Ripieno 4 File</nam><h>2</h><c>70</c><d>73</d><e>9</e></o>
<o><nam>Voce umana 8'</nam><h>2</h><c>70</c><d>77</d><e>13</e></o>
<o><nam>Tromba 8'</nam><h>2</h><c>70</c><d>75</d><e>11</e></o>
<o><nam>Ripieno G.O.</nam><h>2</h><c>70</c><d>79</d><e>15</e></o>
<o><nam>Unione II-I'</nam><h>2</h><c>70</c><d>80</d><e>16</e></o>
<o><nam>Bordone 8'</nam><h>3</h><c>70</c><d>65</d><e>1</e></o>
<o><nam>Viola da gamba 8'</nam><h>3</h><c>70</c><d>74</d><e>10</e></o>
<o><nam>Principale 4'</nam><h>3</h><c>70</c><d>69</d><e>5</e></o>
<o><nam>Flauto a camino 4'</nam><h>3</h><c>70</c><d>66</d><e>2</e></o>
<o><nam>Nazardo 2 2/3'</nam><h>3</h><c>70</c><d>72</d><e>8</e></o>
<o><nam>Flautino 2'</nam><h>3</h><c>70</c><d>68</d><e>4</e></o>
<o><nam>Cimbalo 3 file</nam><h>3</h><c>70</c><d>76</d><e>12</e></o>
<o><nam>Sesquialtera 2 file</nam><h>3</h><c>70</c><d>84</d><e>20</e></o>
<o><nam>Cromorno 8'</nam><h>3</h><c>70</c><d>81</d><e>17</e></o>
<o><nam>Ripieno Rec.</nam><h>3</h><c>70</c><d>83</d><e>19</e></o>
<o><nam>Tremolo</nam><h>3</h><c>92</c><d>127</d><e>0</e></o>
<o><nam>Ance</nam><h>16</h><c>71</c><d>67</d><e>3</e></o>
<o><nam>Tutti</nam><h>16</h><c>71</c><d>66</d><e>2</e></o>
<o><nam>Pedale Auto</nam><h>16</h><c>71</c><d>65</d><e>1</e></o>
<o><nam>Fissatore</nam><h>16</h><c>71</c><d>70</d><e>6</e><m>1</m></o>
<o><nam>Annullatore</nam><h>16</h><c>71</c><d>0</d><e>0</e></o>)";

    // Cached assigned MIDI device name lists (new dynamic multi-device model).
    std::vector<std::wstring> s_assignedInputNames;
    std::vector<std::wstring> s_assignedOutputNames;
    bool s_assignedDevicesLoaded = false;

    // Cached Hauptwerk folder paths (detected once at startup).
    std::wstring s_rootHauptwerkApp;
    std::wstring s_rootHauptwerkUserData;
    std::wstring s_rootHauptwerkSampleSets;
    std::wstring s_rootHauptwerkWorkingFiles;
    bool s_hauptwerkPathsLoaded = false;

    void EnsureStandbyOrgansLoaded()
    {
        if (!s_standbyOrgansLoaded)
        {
            s_standbyOrgansLoaded = true;
            s_cachedStandbyOrgans = ReadHauptwerkStandbyOrgans();
        }
    }

    // The "<Organ id=.. displayName=..>name" header lines: what the Stream Deck organ keys show.
    std::wstring InstalledOrganListSignature(const std::wstring& fragment)
    {
        std::wstring sig;
        size_t pos = 0;
        while ((pos = fragment.find(L"<Organ id=\"", pos)) != std::wstring::npos)
        {
            size_t end = fragment.find_first_of(L"\r\n", pos);
            if (end == std::wstring::npos) end = fragment.size();
            sig.append(fragment, pos, end - pos);
            sig += L'\n';
            pos = end;
        }
        return sig;
    }

    std::wstring s_installedOrgansSignature;
    bool s_installedOrgansSignatureValid = false;
    std::atomic<bool> s_organListNotifyPending{ false };

    // Persists the organ list and notifies Stream Deck (organ list + profile sync).
    // Coalesced, and held while an organ is loading: the profile sync may restart Stream Deck.
    void ScheduleOrganListNotify()
    {
        if (s_organListNotifyPending.exchange(true))
            return;
        std::thread([]() {
            Sleep(1000);
            while (g_isLoadingOrgan.load())
                Sleep(500);
            s_organListNotifyPending = false;
            RefreshSettingsFile();
            NotifyStreamDeckOrganList();
        }).detach();
    }

    void EnsureInstalledOrgansLoaded()
    {
        if (!s_installedOrgansLoaded)
        {
            s_installedOrgansLoaded = true;
            const bool firstLoad = !s_installedOrgansSignatureValid;
            std::wstring previousFragment = firstLoad ? std::wstring() : s_cachedInstalledOrgans;
            s_cachedInstalledOrgans = ReadHauptwerkInstalledOrgans();

            // The cache is rebuilt from many paths; any of them may be the first
            // to see an organ installed or removed.
            std::wstring sig = InstalledOrganListSignature(s_cachedInstalledOrgans);
            const bool changed = !firstLoad && sig != s_installedOrgansSignature;
            if (changed)
            {
                printf("[OrganWatcher] Installed organ list changed, notifying Stream Deck.\n");
                ScheduleOrganListNotify();
            }
            s_installedOrgansSignature = sig;
            s_installedOrgansSignatureValid = true;

            // At first load Settings.xml still lists organs removed while the app was closed.
            if (firstLoad || changed)
                CheckRemovedOrganBiduleProfiles(previousFragment, s_cachedInstalledOrgans);
        }
    }

    bool TryReadSettingsXml(std::wstring& xml)
    {
        std::wstring settingsFile = GetSettingsFilePath();
        HANDLE fileHandle = CreateFileW(settingsFile.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fileHandle == INVALID_HANDLE_VALUE)
        {
            DWORD err = GetLastError();
            // If the settings file is missing, create a default one and try again.
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
            {
                // Ensure directory exists and write defaults (device 0, output 0, router enabled, auto-close enabled, debug console hidden)
                if (!WriteSettingsXml(L"", L"", L"", L"", true, true, false, true, DeviceEnabledStates{}, true))
                    return false;
                fileHandle = CreateFileW(settingsFile.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
                if (fileHandle == INVALID_HANDLE_VALUE)
                {
                    return false;
                }
            }
            else
            {
                return false;
            }
        }

        DWORD fileSize = GetFileSize(fileHandle, nullptr);
        if (fileSize == INVALID_FILE_SIZE || fileSize == 0)
        {
            CloseHandle(fileHandle);
            return false;
        }

        std::string utf8(fileSize, '\0');
        DWORD bytesRead = 0;
        BOOL readOk = ReadFile(fileHandle, utf8.data(), fileSize, &bytesRead, nullptr);
        CloseHandle(fileHandle);

        if (readOk == FALSE || bytesRead != fileSize)
        {
            return false;
        }

        int wideSize = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
        if (wideSize <= 0)
        {
            return false;
        }

        xml.assign(wideSize, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), xml.data(), wideSize);

        return true;
    }

    // Extract the inner text of a named section, e.g. sectionName = L"Midi" will
    // return the substring between <Midi> and </Midi> (not including the tags).
    bool TryGetSection(const std::wstring& xml, const std::wstring& sectionName, std::wstring& sectionContent)
    {
        // Accepts both <Name> and <Name attr="...">.
        std::wstring startTag = L"<" + sectionName;
        std::wstring endTag = L"</" + sectionName + L">";
        size_t start = 0;
        while (true)
        {
            start = xml.find(startTag, start);
            if (start == std::wstring::npos)
                return false;
            size_t after = start + startTag.size();
            if (after < xml.size() && (xml[after] == L'>' || xml[after] == L' ' || xml[after] == L'\t' ||
                                       xml[after] == L'\r' || xml[after] == L'\n'))
                break;
            start = after;
        }

        size_t tagEnd = xml.find(L'>', start);
        if (tagEnd == std::wstring::npos || xml[tagEnd - 1] == L'/')
            return false;
        start = tagEnd + 1;
        size_t end = xml.find(endTag, start);
        if (end == std::wstring::npos || end <= start)
            return false;

        sectionContent = xml.substr(start, end - start);
        return true;
    }

    bool TryGetTagValue(const std::wstring& xml, const std::wstring& startTag, const std::wstring& endTag, UINT& value)
    {
        size_t start = xml.find(startTag);
        if (start == std::wstring::npos)
        {
            return false;
        }

        start += startTag.size();
        size_t end = xml.find(endTag, start);
        if (end == std::wstring::npos || end <= start)
        {
            return false;
        }

        std::wstring rawValue = xml.substr(start, end - start);
        try
        {
            value = static_cast<UINT>(std::stoul(rawValue));
        }
        catch (...)
        {
            return false;
        }

        return true;
    }

	bool TryGetTagStringValue(const std::wstring& xml, const std::wstring& startTag, const std::wstring& endTag, std::wstring& value)
	{
		// Support tags with attributes: strip trailing '>' from startTag
		// and scan forward to the actual '>' so that
		// <MidiInputDevice01 id="0">value</...> is matched by startTag "<MidiInputDevice01>".
		std::wstring prefix = startTag;
		if (!prefix.empty() && prefix.back() == L'>')
			prefix.pop_back();

		size_t pos = xml.find(prefix);
		if (pos == std::wstring::npos)
			return false;

		size_t start = xml.find(L'>', pos + prefix.size());
		if (start == std::wstring::npos)
			return false;
		++start; // move past '>'

		size_t end = xml.find(endTag, start);
		if (end == std::wstring::npos)
			return false;

		value = xml.substr(start, end - start);

		// Trim leading/trailing spaces and line breaks to avoid preserving
		// blank lines inside sections such as <AhlbornSwitches>.
		size_t first = value.find_first_not_of(L" \t\r\n");
		if (first == std::wstring::npos)
		{
			value.clear();
		}
		else
		{
			size_t last = value.find_last_not_of(L" \t\r\n");
			value = value.substr(first, last - first + 1);
		}

		return true;
	}

	void EnsureHauptwerkPriorityLoaded()
	{
		if (s_hauptwerkPriorityLoaded) return;
		s_hauptwerkPriorityLoaded = true;
		std::wstring xml;
		if (!TryReadSettingsXml(xml)) return;
		std::wstring optionsSection;
		if (!TryGetSection(xml, L"Options", optionsSection)) return;
		std::wstring tmp;
		if (TryGetTagStringValue(optionsSection, L"<HauptwerkIdlePriority>", L"</HauptwerkIdlePriority>", tmp) && !tmp.empty())
			s_cachedHauptwerkIdlePriority = tmp;
		if (TryGetTagStringValue(optionsSection, L"<HauptwerkLoadedPriority>", L"</HauptwerkLoadedPriority>", tmp) && !tmp.empty())
			s_cachedHauptwerkLoadedPriority = tmp;
	}

	// Extract the numeric value of an id="X" attribute from a tag.
	// tagName is the bare element name, e.g. L"MidiInputDevice01".
	bool TryGetTagIdAttribute(const std::wstring& xml, const std::wstring& tagName, UINT& id)
	{
		std::wstring search = L"<" + tagName;
		size_t pos = xml.find(search);
		if (pos == std::wstring::npos)
			return false;

		size_t tagEnd = xml.find(L'>', pos);
		if (tagEnd == std::wstring::npos)
			return false;

		std::wstring tagContent = xml.substr(pos, tagEnd - pos);
		std::wstring idAttr = L"id=\"";
		size_t idPos = tagContent.find(idAttr);
		if (idPos == std::wstring::npos)
			return false;

		idPos += idAttr.size();
		size_t idEnd = tagContent.find(L'"', idPos);
		if (idEnd == std::wstring::npos)
			return false;

		std::wstring idStr = tagContent.substr(idPos, idEnd - idPos);
		try
		{
			id = static_cast<UINT>(std::stoul(idStr));
		}
		catch (...)
		{
			return false;
		}
		return true;
	}

	std::wstring GetMidiInputDeviceName(UINT index)
	{
		MIDIINCAPS caps = {};
		if (midiInGetDevCaps(index, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
			return std::wstring(caps.szPname);
		return {};
	}

	std::wstring GetMidiOutputDeviceName(UINT index)
	{
		MIDIOUTCAPS caps = {};
		if (midiOutGetDevCaps(index, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
			return std::wstring(caps.szPname);
		return {};
	}

	bool FindMidiInputDeviceIndex(const std::wstring& name, UINT& index)
	{
		if (name.empty())
			return false;
		UINT numDevs = midiInGetNumDevs();
		for (UINT i = 0; i < numDevs; ++i)
		{
			MIDIINCAPS caps = {};
			if (midiInGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
			{
				if (name == caps.szPname)
				{
					index = i;
					return true;
				}
			}
		}
		return false;
	}

	bool FindMidiOutputDeviceIndex(const std::wstring& name, UINT& index)
	{
		if (name.empty())
			return false;
		UINT numDevs = midiOutGetNumDevs();
		for (UINT i = 0; i < numDevs; ++i)
		{
			MIDIOUTCAPS caps = {};
			if (midiOutGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
			{
				if (name == caps.szPname)
				{
					index = i;
					return true;
				}
			}
		}
		return false;
	}

	// Read a UTF-8 file into a wide string.  Returns empty on failure.
	std::wstring ReadFileToWString(const std::wstring& path)
	{
		HANDLE fh = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
			nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (fh == INVALID_HANDLE_VALUE) return {};
		DWORD fileSize = GetFileSize(fh, nullptr);
		if (fileSize == INVALID_FILE_SIZE || fileSize == 0) { CloseHandle(fh); return {}; }
		std::string raw(fileSize, '\0');
		DWORD bytesRead = 0;
		BOOL ok = ReadFile(fh, raw.data(), fileSize, &bytesRead, nullptr);
		CloseHandle(fh);
		if (!ok || bytesRead != fileSize) return {};
		int wideSize = MultiByteToWideChar(CP_UTF8, 0, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
		if (wideSize <= 0) return {};
		std::wstring result(wideSize, L'\0');
		MultiByteToWideChar(CP_UTF8, 0, raw.data(), static_cast<int>(raw.size()), result.data(), wideSize);
		return result;
	}

    std::wstring GetConfiguredHauptwerkUserDataRoot()
    {
        if (!s_rootHauptwerkUserData.empty())
            return s_rootHauptwerkUserData;

        std::wstring xml;
        std::wstring userDataRoot;
        if (TryReadSettingsXml(xml))
        {
            std::wstring opts;
            if (TryGetSection(xml, L"Options", opts))
                TryGetTagStringValue(opts, L"<RootFolder_HauptwerkUserData>",
                    L"</RootFolder_HauptwerkUserData>", userDataRoot);
        }

        return userDataRoot;
    }

    std::vector<std::wstring> ExtractHauptwerkEnabledPortNames(const std::wstring& hwXml, const std::wstring& objectType)
    {
        std::vector<std::wstring> names;
        const std::wstring kOpen = L"<ObjectList ObjectType=\"" + objectType + L"\">";
        size_t secStart = hwXml.find(kOpen);
        if (secStart == std::wstring::npos)
            return names;

        size_t contentStart = secStart + kOpen.size();
        size_t nextOL = hwXml.find(L"<ObjectList", contentStart);
        size_t closeOL = hwXml.find(L"</ObjectList>", contentStart);
        size_t contentEnd;
        if (closeOL != std::wstring::npos && (nextOL == std::wstring::npos || closeOL < nextOL))
            contentEnd = closeOL;
        else if (nextOL != std::wstring::npos)
            contentEnd = nextOL;
        else
            contentEnd = hwXml.size();

        std::wstring section = hwXml.substr(contentStart, contentEnd - contentStart);
        size_t pos = 0;
        while (pos < section.size())
        {
            size_t oStart = section.find(L"<o>", pos);
            if (oStart == std::wstring::npos) break;
            size_t oEnd = section.find(L"</o>", oStart);
            if (oEnd == std::wstring::npos) break;

            std::wstring node = section.substr(oStart + 3, oEnd - oStart - 3);
            std::wstring name;
            TryGetTagStringValue(node, L"<nam>", L"</nam>", name);
            if (!name.empty())
                names.push_back(name);

            pos = oEnd + 4;
        }

        return names;
    }

    void ReadActualHauptwerkMidiPortsImpl(std::vector<std::wstring>& inputNames, std::vector<std::wstring>& outputNames)
    {
        inputNames.clear();
        outputNames.clear();

        std::wstring userDataRoot = GetConfiguredHauptwerkUserDataRoot();
        if (userDataRoot.empty())
            return;

        if (!userDataRoot.empty() && (userDataRoot.back() == L'\\' || userDataRoot.back() == L'/'))
            userDataRoot.pop_back();

        std::wstring configPath = userDataRoot + L"\\Config0-GeneralSettings\\Config.Config_Hauptwerk_xml";
        std::wstring hwXml = ReadFileToWString(configPath);
        if (hwXml.empty())
            return;

        inputNames = ExtractHauptwerkEnabledPortNames(hwXml, L"EnabledMIDIInputPort");
        outputNames = ExtractHauptwerkEnabledPortNames(hwXml, L"EnabledMIDIOutputPort");
    }

    std::wstring BuildDeviceListSectionXml(const std::vector<std::wstring>& names)
    {
        std::wstring section;
        for (const auto& name : names)
            section += L"    <Device>" + name + L"</Device>\r\n";
        return section;
    }

	// Navigate into a section whose opening tag may carry attributes.
	bool TrySectionWithAttrs(const std::wstring& xml, const std::wstring& name, std::wstring& out)
	{
		std::wstring prefix = L"<" + name;
		size_t pos = xml.find(prefix);
		if (pos == std::wstring::npos) return false;
		size_t gt = xml.find(L'>', pos + prefix.size());
		if (gt == std::wstring::npos) return false;
		size_t start = gt + 1;
		std::wstring endTag = L"</" + name + L">";
		size_t end = xml.find(endTag, start);
		if (end == std::wstring::npos || end <= start) return false;
		out = xml.substr(start, end - start);
		return true;
	}

	// Read Hauptwerk FileLocations config and extract root folders.
	bool ReadHauptwerkFileLocations(const std::wstring& appPath)
	{
		std::wstring filePath = appPath + L"\\InternalResources\\FileLocations.FileLocations_Hauptwerk_xml";
		std::wstring xml = ReadFileToWString(filePath);
		if (xml.empty())
		{
			printf("ReadHauptwerkFileLocations: Cannot read %S\n", filePath.c_str());
			return false;
		}

		std::wstring hwSection, objList, general;
		if (!TrySectionWithAttrs(xml, L"Hauptwerk", hwSection)) return false;
		if (!TrySectionWithAttrs(hwSection, L"ObjectList", objList)) return false;
		if (!TrySectionWithAttrs(objList, L"_General", general)) return false;

		TryGetTagStringValue(general, L"<RootFolder_HauptwerkUserData>", L"</RootFolder_HauptwerkUserData>", s_rootHauptwerkUserData);
		TryGetTagStringValue(general, L"<RootFolder_HauptwerkSampleSetsAndComponents>", L"</RootFolder_HauptwerkSampleSetsAndComponents>", s_rootHauptwerkSampleSets);
		TryGetTagStringValue(general, L"<RootFolder_HauptwerkInternalWorkingFiles>", L"</RootFolder_HauptwerkInternalWorkingFiles>", s_rootHauptwerkWorkingFiles);

		printf("ReadHauptwerkFileLocations: UserData      = %S\n", s_rootHauptwerkUserData.c_str());
		printf("ReadHauptwerkFileLocations: SampleSets    = %S\n", s_rootHauptwerkSampleSets.c_str());
		printf("ReadHauptwerkFileLocations: WorkingFiles  = %S\n", s_rootHauptwerkWorkingFiles.c_str());
		return true;
	}

	// Show a folder picker dialog.  Returns true if a folder was selected.
	bool BrowseForHauptwerkFolder(std::wstring& selectedPath)
	{
		IFileOpenDialog* pDialog = nullptr;
		HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
			IID_IFileOpenDialog, (void**)&pDialog);
		if (FAILED(hr) || !pDialog) return false;

		DWORD options = 0;
		pDialog->GetOptions(&options);
		pDialog->SetOptions(options | FOS_PICKFOLDERS);
		pDialog->SetTitle(L"Seleziona la cartella di installazione di Hauptwerk");

		hr = pDialog->Show(nullptr);
		if (FAILED(hr)) { pDialog->Release(); return false; }

		IShellItem* pItem = nullptr;
		hr = pDialog->GetResult(&pItem);
		if (FAILED(hr) || !pItem) { pDialog->Release(); return false; }

		PWSTR pPath = nullptr;
		hr = pItem->GetDisplayName(SIGDN_FILESYSPATH, &pPath);
		if (SUCCEEDED(hr) && pPath)
		{
			selectedPath = pPath;
			CoTaskMemFree(pPath);
		}

		pItem->Release();
		pDialog->Release();
		return !selectedPath.empty();
	}

	// Read the Hauptwerk config file and extract Standby_Organ01..08 values
	// from <Hauptwerk><ObjectList><_General>.  Returns an XML fragment ready
	// to be inserted inside <StandbyeOrgans>.
	std::wstring ReadHauptwerkStandbyOrgans()
	{
		// Build the config path from the saved RootFolder_HauptwerkUserData.
		std::wstring userDataRoot = s_rootHauptwerkUserData;
		if (userDataRoot.empty())
		{
			// Fallback: try to load from Settings.xml in case the cache
			// has not been populated yet.
			std::wstring xml;
			if (TryReadSettingsXml(xml))
			{
				std::wstring opts;
				if (TryGetSection(xml, L"Options", opts))
					TryGetTagStringValue(opts, L"<RootFolder_HauptwerkUserData>", L"</RootFolder_HauptwerkUserData>", userDataRoot);
			}
		}
		if (userDataRoot.empty())
		{
			printf("ReadHauptwerkStandbyOrgans: RootFolder_HauptwerkUserData not configured.\n");
			return {};
		}

		// Remove trailing backslash if present.
		if (!userDataRoot.empty() && (userDataRoot.back() == L'\\' || userDataRoot.back() == L'/'))
			userDataRoot.pop_back();

		std::wstring configPath = userDataRoot + L"\\Config0-GeneralSettings\\Config.Config_Hauptwerk_xml";
		printf("ReadHauptwerkStandbyOrgans: configPath = %S\n", configPath.c_str());

		HANDLE fh = CreateFileW(configPath.c_str(), GENERIC_READ, FILE_SHARE_READ,
			nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (fh == INVALID_HANDLE_VALUE)
		{
			printf("ReadHauptwerkStandbyOrgans: Cannot open config (error %lu)\n", GetLastError());
			return {};
		}

		DWORD fileSize = GetFileSize(fh, nullptr);
		if (fileSize == INVALID_FILE_SIZE || fileSize == 0)
		{
			CloseHandle(fh);
			return {};
		}

		std::string raw(fileSize, '\0');
		DWORD bytesRead = 0;
		BOOL readOk = ReadFile(fh, raw.data(), fileSize, &bytesRead, nullptr);
		CloseHandle(fh);

		if (readOk == FALSE || bytesRead != fileSize)
			return {};

		int wideSize = MultiByteToWideChar(CP_UTF8, 0, raw.data(),
			static_cast<int>(raw.size()), nullptr, 0);
		if (wideSize <= 0)
			return {};

		std::wstring hwXml(wideSize, L'\0');
		MultiByteToWideChar(CP_UTF8, 0, raw.data(),
			static_cast<int>(raw.size()), hwXml.data(), wideSize);

		// Navigate: <Hauptwerk> -> <ObjectList> -> <_General>
		// Hauptwerk config tags often carry attributes (e.g.
		// <_General ObjectID="1">), so we use a prefix search
		// that tolerates attributes instead of TryGetSection
		// which requires an exact "<tag>" match.
		auto trySectionWithAttrs = [](const std::wstring& xml,
			const std::wstring& name, std::wstring& out) -> bool
		{
			std::wstring prefix = L"<" + name;
			size_t pos = xml.find(prefix);
			if (pos == std::wstring::npos)
			{
				printf("ReadHauptwerkStandbyOrgans: <%S> NOT FOUND\n", name.c_str());
				return false;
			}
			size_t gt = xml.find(L'>', pos + prefix.size());
			if (gt == std::wstring::npos) return false;
			size_t start = gt + 1;

			std::wstring endTag = L"</" + name + L">";
			size_t end = xml.find(endTag, start);
			if (end == std::wstring::npos || end <= start) return false;

			out = xml.substr(start, end - start);
			printf("ReadHauptwerkStandbyOrgans: <%S> found (%zu chars)\n",
				name.c_str(), out.size());
			return true;
		};

		std::wstring hauptwerkSection;
		if (!trySectionWithAttrs(hwXml, L"Hauptwerk", hauptwerkSection))
			return {};

		std::wstring objectListSection;
		if (!trySectionWithAttrs(hauptwerkSection, L"ObjectList", objectListSection))
			return {};

		std::wstring generalSection;
		if (!trySectionWithAttrs(objectListSection, L"_General", generalSection))
			return {};

		// Extract Standby_Organ01 .. Standby_Organ08
		std::wstring result;
		for (int i = 1; i <= 8; ++i)
		{
			std::wstring tagName = L"Standby_Organ0" + std::to_wstring(i);
			std::wstring startTag = L"<" + tagName + L">";
			std::wstring endTag = L"</" + tagName + L">";
			std::wstring value;
			if (TryGetTagStringValue(generalSection, startTag, endTag, value) && !value.empty())
			{
				// Strip the known ".Organ_Hauptwerk_xml" suffix so that only
				// the organ name remains.  Fall back to stripping from the
				// last '.' if the expected suffix is not present.
				// e.g. "Leens Hinsz.Organ_Hauptwerk_xml" -> "Leens Hinsz"
				constexpr wchar_t kSuffix[] = L".Organ_Hauptwerk_xml";
				constexpr size_t kSuffixLen = (sizeof(kSuffix) / sizeof(wchar_t)) - 1;
				if (value.size() > kSuffixLen &&
					value.compare(value.size() - kSuffixLen, kSuffixLen, kSuffix) == 0)
				{
					value = value.substr(0, value.size() - kSuffixLen);
				}
				else
				{
					size_t dot = value.rfind(L'.');
					if (dot != std::wstring::npos)
						value = value.substr(0, dot);
				}

				result += L"    <" + tagName + L">" + value + L"</" + tagName + L">\r\n";
				printf("ReadHauptwerkStandbyOrgans: %S = %S\n", tagName.c_str(), value.c_str());
			}
		}

		// Extract sborg09 .. sborg32
		constexpr wchar_t kSuffix[] = L".Organ_Hauptwerk_xml";
		constexpr size_t kSuffixLen = (sizeof(kSuffix) / sizeof(wchar_t)) - 1;
		for (int i = 9; i <= 32; ++i)
		{
			std::wstring tagName = std::wstring(L"sborg") + (i < 10 ? L"0" : L"") + std::to_wstring(i);
			std::wstring startTag = L"<" + tagName + L">";
			std::wstring endTag = L"</" + tagName + L">";
			std::wstring value;
			if (TryGetTagStringValue(generalSection, startTag, endTag, value) && !value.empty())
			{
				if (value.size() > kSuffixLen &&
					value.compare(value.size() - kSuffixLen, kSuffixLen, kSuffix) == 0)
				{
					value = value.substr(0, value.size() - kSuffixLen);
				}
				else
				{
					size_t dot = value.rfind(L'.');
					if (dot != std::wstring::npos)
						value = value.substr(0, dot);
				}

				result += L"    <" + tagName + L">" + value + L"</" + tagName + L">\r\n";
				printf("ReadHauptwerkStandbyOrgans: %S = %S\n", tagName.c_str(), value.c_str());
			}
		}

		return result;
	}

	// Scan {RootFolder_HauptwerkSampleSetsAndComponents}\OrganDefinitions for
	// installed organ files (*.Organ_Hauptwerk_xml) and return an XML fragment
	// with one <Organ id="NN">name</Organ> entry per file.
	std::wstring ReadHauptwerkInstalledOrgans()
	{
        EnsureAudioSettingsLoaded();

        auto findAudioDeviceIdByName = [](const std::wstring& fragment, const std::wstring& deviceName) -> std::wstring
        {
            size_t pos = 0;
            while (true)
            {
                size_t deviceStart = fragment.find(L"<Device", pos);
                if (deviceStart == std::wstring::npos)
                    break;

                size_t tagEnd = fragment.find(L">", deviceStart);
                if (tagEnd == std::wstring::npos)
                    break;

                size_t closeStart = fragment.find(L"</Device>", tagEnd);
                if (closeStart == std::wstring::npos)
                    break;

                std::wstring openTag = fragment.substr(deviceStart, tagEnd - deviceStart + 1);
                std::wstring value = fragment.substr(tagEnd + 1, closeStart - tagEnd - 1);
                if (value == deviceName)
                {
                    size_t idPos = openTag.find(L"id=\"");
                    if (idPos != std::wstring::npos)
                    {
                        idPos += 4;
                        size_t idEnd = openTag.find(L'"', idPos);
                        if (idEnd != std::wstring::npos)
                            return openTag.substr(idPos, idEnd - idPos);
                    }
                }

                pos = closeStart + 9;
            }

            return {};
        };

        const std::wstring hauptwerkVstLinkDeviceId = findAudioDeviceIdByName(s_cachedAudioDevices, L"Hauptwerk VST Link");

        std::map<std::wstring, std::wstring> existingOutputDeviceByUniqueId;
        std::map<std::wstring, std::wstring> existingBiduleProfileByUniqueId;
        std::map<std::wstring, std::wstring> existingPresetsByUniqueId;
        bool existingOrgansKnown = false;
        {
            std::wstring existingSettingsXml;
            std::wstring installedOrgansSection;
            if (TryReadSettingsXml(existingSettingsXml) && TryGetSection(existingSettingsXml, L"InstalledOrgans", installedOrgansSection))
            {
                existingOrgansKnown = true;
                size_t pos = 0;
                while (true)
                {
                    size_t organStart = installedOrgansSection.find(L"<Organ", pos);
                    if (organStart == std::wstring::npos)
                        break;

                    size_t openEnd = installedOrgansSection.find(L'>', organStart);
                    size_t closeStart = installedOrgansSection.find(L"</Organ>", openEnd);
                    if (openEnd == std::wstring::npos || closeStart == std::wstring::npos)
                        break;

                    std::wstring organContent = installedOrgansSection.substr(openEnd + 1, closeStart - openEnd - 1);
                    std::wstring existingUniqueId;
                    std::wstring existingOutputDevice;
                    std::wstring existingBiduleProfile;
                    TryGetTagStringValue(organContent, L"<Identification_UniqueOrganID>", L"</Identification_UniqueOrganID>", existingUniqueId);
                    TryGetTagStringValue(organContent, L"<Output_Device>", L"</Output_Device>", existingOutputDevice);
                    TryGetTagStringValue(organContent, L"<BiduleProfile>", L"</BiduleProfile>", existingBiduleProfile);
                    if (!existingUniqueId.empty())
                    {
                        existingOutputDeviceByUniqueId[existingUniqueId] = existingOutputDevice;
                        existingBiduleProfileByUniqueId[existingUniqueId] = existingBiduleProfile;
                        size_t ps = organContent.find(L"<Presets");
                        size_t pe = (ps == std::wstring::npos) ? std::wstring::npos : organContent.find(L"</Presets>", ps);
                        if (pe != std::wstring::npos)
                            existingPresetsByUniqueId[existingUniqueId] = organContent.substr(ps, pe + 10 - ps);
                    }

                    pos = closeStart + 8;
                }
            }
        }

		std::wstring sampleSetsRoot = s_rootHauptwerkSampleSets;
		if (sampleSetsRoot.empty())
		{
			// Fallback: try to load from Settings.xml in case the cache
			// has not been populated yet.
			std::wstring xml;
			if (TryReadSettingsXml(xml))
			{
				std::wstring opts;
				if (TryGetSection(xml, L"Options", opts))
					TryGetTagStringValue(opts,
						L"<RootFolder_HauptwerkSampleSetsAndComponents>",
						L"</RootFolder_HauptwerkSampleSetsAndComponents>",
						sampleSetsRoot);
			}
		}
		if (sampleSetsRoot.empty())
		{
			printf("ReadHauptwerkInstalledOrgans: RootFolder_HauptwerkSampleSetsAndComponents not configured.\n");
			return {};
		}

		// Remove trailing backslash if present.
		if (sampleSetsRoot.back() == L'\\' || sampleSetsRoot.back() == L'/')
			sampleSetsRoot.pop_back();

		std::wstring searchPath = sampleSetsRoot + L"\\OrganDefinitions\\*";
		printf("ReadHauptwerkInstalledOrgans: scanning %S\n", searchPath.c_str());

		WIN32_FIND_DATAW fd = {};
		HANDLE hFind = FindFirstFileW(searchPath.c_str(), &fd);
		if (hFind == INVALID_HANDLE_VALUE)
		{
			printf("ReadHauptwerkInstalledOrgans: no files found (error %lu)\n", GetLastError());
			return {};
		}

		constexpr wchar_t kSuffix[] = L".Organ_Hauptwerk_xml";
		constexpr size_t kSuffixLen = (sizeof(kSuffix) / sizeof(wchar_t)) - 1;

		std::wstring result;
		int id = 1;
		do
		{
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				continue;

			std::wstring name(fd.cFileName);
			if (name.size() <= kSuffixLen ||
				name.compare(name.size() - kSuffixLen, kSuffixLen, kSuffix) != 0)
				continue;

			name = name.substr(0, name.size() - kSuffixLen);

            printf("\nReadHauptwerkInstalledOrgans: analyzing %S\n", name.c_str());

				// Read the entire organ definition file once
				std::wstring displayName, uniqueOrganID, outputDevice;
				int numberChannels = 0;
				{
					std::wstring organFilePath = sampleSetsRoot + L"\\OrganDefinitions\\" + std::wstring(fd.cFileName);
					HANDLE fh = CreateFileW(organFilePath.c_str(), GENERIC_READ, FILE_SHARE_READ,
						nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
					if (fh != INVALID_HANDLE_VALUE)
					{
						DWORD fileSize = GetFileSize(fh, nullptr);
						if (fileSize != INVALID_FILE_SIZE && fileSize > 0)
						{
							std::string raw(fileSize, '\0');
							DWORD bytesRead = 0;
							if (ReadFile(fh, raw.data(), fileSize, &bytesRead, nullptr) && bytesRead > 0)
							{
								int wideSize = MultiByteToWideChar(CP_UTF8, 0, raw.data(),
									static_cast<int>(bytesRead), nullptr, 0);
								if (wideSize > 0)
								{
									std::wstring hwXml(wideSize, L'\0');
									MultiByteToWideChar(CP_UTF8, 0, raw.data(),
										static_cast<int>(bytesRead), hwXml.data(), wideSize);

									TryGetTagStringValue(hwXml, L"<Identification_Name>", L"</Identification_Name>", displayName);
									TryGetTagStringValue(hwXml, L"<Identification_UniqueOrganID>", L"</Identification_UniqueOrganID>", uniqueOrganID);

									// Compute Number_Channels from Stop + StopRank:
									// 1) read the <a> (object id) of the first <o> inside ObjectList ObjectType="Stop"
									// 2) in ObjectList ObjectType="StopRank", find every <o> whose <a> matches that id
									//    AND whose <g> value is 1 (a real stop/rank pairing; other <g> values are
									//    engage/disengage effects and must be ignored)
									// 3) channels = matchCount * 2 (each matched pairing is a stereo perspective)
									auto extractObjectListSection = [&](const std::wstring& objectType, std::wstring& section) -> bool
									{
										const std::wstring openTag = L"<ObjectList ObjectType=\"" + objectType + L"\">";
										size_t start = hwXml.find(openTag);
										if (start == std::wstring::npos)
											return false;
										start += openTag.size();
										size_t end = hwXml.find(L"</ObjectList>", start);
										if (end == std::wstring::npos)
											return false;
										section = hwXml.substr(start, end - start);
										return true;
									};

									std::wstring stopSection;
									std::wstring stopRankSection;
									if (extractObjectListSection(L"Stop", stopSection) && extractObjectListSection(L"StopRank", stopRankSection))
									{
										// Object id (<a>) of the first Stop node.
										std::wstring targetStopId;
										size_t firstO = stopSection.find(L"<o>");
										if (firstO != std::wstring::npos)
										{
											size_t firstOEnd = stopSection.find(L"</o>", firstO);
											if (firstOEnd != std::wstring::npos)
											{
												std::wstring firstStopNode = stopSection.substr(firstO + 3, firstOEnd - firstO - 3);
												TryGetTagStringValue(firstStopNode, L"<a>", L"</a>", targetStopId);
											}
										}

										if (!targetStopId.empty())
										{
											int matchCount = 0;
											size_t pos2 = 0;
											while (true)
											{
												size_t oPos = stopRankSection.find(L"<o>", pos2);
												if (oPos == std::wstring::npos)
													break;
												size_t oEnd = stopRankSection.find(L"</o>", oPos);
												if (oEnd == std::wstring::npos)
													break;

												std::wstring node = stopRankSection.substr(oPos + 3, oEnd - oPos - 3);
												std::wstring nodeA, nodeG;
												if (TryGetTagStringValue(node, L"<a>", L"</a>", nodeA) &&
													nodeA == targetStopId &&
													TryGetTagStringValue(node, L"<g>", L"</g>", nodeG) &&
													nodeG == L"1")
												{
													++matchCount;
													std::wstring nodeName;
													TryGetTagStringValue(node, L"<b>", L"</b>", nodeName);
													printf("ReadHauptwerkInstalledOrgans: StopRank match a=%S g=1 '%S'\n",
														targetStopId.c_str(), nodeName.c_str());
												}

												pos2 = oEnd + 4;
											}

											numberChannels = matchCount * 2;
											printf("ReadHauptwerkInstalledOrgans: stop id=%S -> %d StopRank match(es) -> %d channel(s)\n",
												targetStopId.c_str(), matchCount, numberChannels);
										}
									}
								}
							}
						}
						CloseHandle(fh);
					}
				}

				// Fallback: if channel detection found nothing (e.g. extended organs
				// whose first stop name carries a numeric prefix that does not appear
				// in any rank name), treat the organ as standard stereo (2 channels).
				if (numberChannels <= 0)
				{
					numberChannels = 2;
					printf("ReadHauptwerkInstalledOrgans: no channels detected for %S -> defaulting to 2\n",
						name.c_str());
				}

                auto existingIt = existingOutputDeviceByUniqueId.find(uniqueOrganID);
                if (existingIt != existingOutputDeviceByUniqueId.end() && !existingIt->second.empty())
                {
                    outputDevice = existingIt->second;
                }
                else
                {
                    // Default for organs without a saved assignment: always VST Link,
                    // whatever the channel count. ASIO only if VST Link is not available.
                    outputDevice = !hauptwerkVstLinkDeviceId.empty() ? hauptwerkVstLinkDeviceId : s_cachedAsioDevId;
                }

				std::wstring idStr = (id < 10 ? L"0" : L"") + std::to_wstring(id);
				std::wstring displayAttr = displayName.empty() ? L"" : L" displayName=\"" + displayName + L"\"";
				std::wstring biduleProfile;
				auto biduleIt = existingBiduleProfileByUniqueId.find(uniqueOrganID);
				if (biduleIt != existingBiduleProfileByUniqueId.end())
				{
					biduleProfile = biduleIt->second;
				}
				else if (existingOrgansKnown)
				{
					// Organ (re)installed: profiles kept from a previous install are linked back.
					biduleProfile = FindReusableBiduleProfile(name);
					if (!biduleProfile.empty())
						printf("ReadHauptwerkInstalledOrgans: %S re-linked to kept Bidule profile '%S'\n",
							name.c_str(), biduleProfile.c_str());
				}
				result += L"    <Organ id=\"" + idStr + L"\"" + displayAttr + L">" + name + L"\r\n";
				result += L"       <o><Identification_UniqueOrganID>" + uniqueOrganID + L"</Identification_UniqueOrganID></o>\r\n";
				result += L"       <o><Number_Channels>" + (numberChannels > 0 ? std::to_wstring(numberChannels) : L"") + L"</Number_Channels></o>\r\n";
				result += L"       <o><Output_Device>" + outputDevice + L"</Output_Device></o>\r\n";
				result += L"       <o><BiduleProfile>" + biduleProfile + L"</BiduleProfile></o>\r\n";
				auto presetsIt = existingPresetsByUniqueId.find(uniqueOrganID);
				if (presetsIt != existingPresetsByUniqueId.end())
					result += L"       " + presetsIt->second + L"\r\n";
				result += L"    </Organ>\r\n";
				printf("ReadHauptwerkInstalledOrgans: [%02d] %S (displayName: %S, channels: %d)\n", id, name.c_str(),
					displayName.empty() ? L"(none)" : displayName.c_str(), numberChannels);
				++id;
		} while (FindNextFileW(hFind, &fd));

		FindClose(hFind);
		return result;
	}

	void EnsureStreamDeckSettingsLoaded()
	{
		if (s_streamDeckSettingsLoaded) return;
		s_streamDeckSettingsLoaded = true;
		std::wstring xml;
		if (!TryReadSettingsXml(xml)) return;
		std::wstring section;
		if (!TryGetSection(xml, L"StreamDeck", section)) return;
		TryGetTagStringValue(section, L"<CC>", L"</CC>", s_cachedStreamDeckCC);
		TryGetTagStringValue(section, L"<MidiOut>", L"</MidiOut>", s_cachedStreamDeckMidiOut);
		TryGetTagStringValue(section, L"<MidiIn>", L"</MidiIn>", s_cachedStreamDeckMidiIn);
		TryGetTagStringValue(section, L"<FixedHauptwerkOutput>", L"</FixedHauptwerkOutput>", s_cachedFixedHauptwerkOutput);
		{
			std::wstring pipeServerEnabledStr;
			if (TryGetTagStringValue(section, L"<PipeServerEnabled>", L"</PipeServerEnabled>", pipeServerEnabledStr))
				s_cachedStreamDeckPipeServerEnabled = (pipeServerEnabledStr != L"0");
		}
		std::wstring switchStatesSection;
		if (TryGetSection(section, L"OrganSwitchStates", switchStatesSection))
		{
			// Trim leading/trailing whitespace so we don't accumulate blank lines on each save.
			size_t first = switchStatesSection.find_first_not_of(L" \t\r\n");
			if (first == std::wstring::npos)
			{
				s_cachedOrganSwitchStates.clear();
				s_organSwitchStatesCacheValid = true;
			}
			else
			{
				size_t last = switchStatesSection.find_last_not_of(L" \t\r\n");
				s_cachedOrganSwitchStates = switchStatesSection.substr(first, last - first + 1) + L"\r\n";
				s_organSwitchStatesCacheValid = true;
			}
		}
		// Preserve OrganStopMappings from the file so they survive across
		// unrelated WriteSettingsXml calls that happen before BuildOrganStopMappings runs.
		if (!s_organStopMappingsCacheValid)
		{
			std::wstring stopMappingsSection;
			if (TryGetSection(section, L"OrganStopMappings", stopMappingsSection))
			{
				s_cachedOrganStopMappings = NormalizeOrganStopMappingsSection(stopMappingsSection);
				s_organStopMappingsCacheValid = true;
			}
		}
		// Preserve <HauptwerkCachePresets> metadata (descriptive names + dates) across saves.
		if (!s_hauptwerkCachePresetsCacheValid)
		{
			std::wstring cachePresetsSection;
			if (TryGetSection(section, L"HauptwerkCachePresets", cachePresetsSection))
			{
				size_t first = cachePresetsSection.find_first_not_of(L" \t\r\n");
				if (first == std::wstring::npos)
				{
					s_cachedHauptwerkCachePresets.clear();
				}
				else
				{
					size_t last = cachePresetsSection.find_last_not_of(L" \t\r\n");
					s_cachedHauptwerkCachePresets = cachePresetsSection.substr(first, last - first + 1) + L"\r\n";
				}
				s_hauptwerkCachePresetsCacheValid = true;
			}
		}
	}

	void EnsureAudioSettingsLoaded()
	{
		if (s_audioSettingsLoaded) return;
		s_audioSettingsLoaded = true;
		std::wstring xml;
		if (!TryReadSettingsXml(xml)) return;
		std::wstring section;
		if (!TryGetSection(xml, L"Audio", section)) return;
		TryGetTagStringValue(section, L"<AsioDevId>",   L"</AsioDevId>",   s_cachedAsioDevId);
		TryGetTagStringValue(section, L"<AsioDevName>", L"</AsioDevName>", s_cachedAsioDevName);
		// Rebuild the cached devices fragment from <Devices>...</Devices>
		std::wstring devSection;
		if (TryGetSection(section, L"Devices", devSection))
		{
			// Strip leading/trailing whitespace so we don't preserve blank tail lines
			// inside <Devices> when rewriting Settings.xml.
			size_t first = devSection.find_first_not_of(L" \t\r\n");
			size_t last  = devSection.find_last_not_of(L" \t\r\n");
			if (first != std::wstring::npos)
				s_cachedAudioDevices = devSection.substr(first, last - first + 1) + L"\r\n";
			else
				s_cachedAudioDevices.clear();
		}
	}

	std::wstring NormalizeAhlbornSwitchesSection(const std::wstring& section)
	{
		std::wstring normalized;
		size_t pos = 0;
		while (true)
		{
			size_t oStart = section.find(L"<o>", pos);
			if (oStart == std::wstring::npos)
				break;
			size_t oEnd = section.find(L"</o>", oStart);
			if (oEnd == std::wstring::npos)
				break;

			if (!normalized.empty())
				normalized += L"\r\n";
			normalized += section.substr(oStart, oEnd - oStart + 4);
			pos = oEnd + 4;
		}
		return normalized;
	}

    std::wstring NormalizeOrganStopMappingsSection(const std::wstring& section)
    {
        std::wstring normalized;
        size_t pos = 0;
        while (true)
        {
            size_t organStart = section.find(L"<Organ", pos);
            if (organStart == std::wstring::npos)
                break;

            size_t openEnd = section.find(L'>', organStart);
            size_t closeStart = section.find(L"</Organ>", openEnd);
            if (openEnd == std::wstring::npos || closeStart == std::wstring::npos)
                break;

            std::wstring openTag = section.substr(organStart, openEnd - organStart + 1);
            std::wstring organBody = section.substr(openEnd + 1, closeStart - openEnd - 1);

            normalized += L"      " + openTag + L"\r\n";

            size_t mpos = 0;
            while (true)
            {
                size_t mstart = organBody.find(L"<o", mpos);
                if (mstart == std::wstring::npos)
                    break;
                size_t mend = organBody.find(L"/>", mstart);
                if (mend == std::wstring::npos)
                    break;

                normalized += L"        " + organBody.substr(mstart, mend - mstart + 2) + L"\r\n";
                mpos = mend + 2;
            }

            normalized += L"      </Organ>\r\n";
            pos = closeStart + 8;
        }
        return normalized;
    }

	// Parse a <AssignedMidi*s> section: each <Device>name</Device> child.
	std::vector<std::wstring> ParseDeviceListSection(const std::wstring& section)
	{
		std::vector<std::wstring> result;
		const std::wstring startTag = L"<Device>";
		const std::wstring endTag = L"</Device>";
		size_t pos = 0;
		while (true)
		{
			size_t s = section.find(startTag, pos);
			if (s == std::wstring::npos) break;
			s += startTag.size();
			size_t e = section.find(endTag, s);
			if (e == std::wstring::npos) break;
			std::wstring name = section.substr(s, e - s);
			if (!name.empty())
				result.push_back(name);
			pos = e + endTag.size();
		}
		return result;
	}

	// Reads PreviouslySeenDevice from Hauptwerk's Config.Config_Hauptwerk_xml
	// and builds name -> id maps for inputs (typ=2) and outputs (typ=3).
	static void ReadHauptwerkPreviouslySeenDevices(std::map<std::wstring, std::wstring>& inputHwIds,
												  std::map<std::wstring, std::wstring>& outputHwIds)
	{
		inputHwIds.clear();
		outputHwIds.clear();

		std::wstring userDataRoot = GetConfiguredHauptwerkUserDataRoot();
		if (userDataRoot.empty())
			return;

		if (!userDataRoot.empty() && (userDataRoot.back() == L'\\' || userDataRoot.back() == L'/'))
			userDataRoot.pop_back();

		std::wstring configPath = userDataRoot + L"\\Config0-GeneralSettings\\Config.Config_Hauptwerk_xml";
		std::wstring hwXml = ReadFileToWString(configPath);
		if (hwXml.empty())
			return;

		const std::wstring kPSD = L"<ObjectList ObjectType=\"PreviouslySeenDevice\">";
		size_t psdPos = hwXml.find(kPSD);
		if (psdPos == std::wstring::npos)
			return;

		size_t psdEnd = hwXml.find(L"<ObjectList", psdPos + kPSD.size());
		if (psdEnd == std::wstring::npos) psdEnd = hwXml.size();
		std::wstring psdSection = hwXml.substr(psdPos + kPSD.size(), psdEnd - psdPos - kPSD.size());

		size_t pos = 0;
		while (pos < psdSection.size())
		{
			size_t oStart = psdSection.find(L"<o>", pos);
			if (oStart == std::wstring::npos) break;
			size_t oEnd = psdSection.find(L"</o>", oStart);
			if (oEnd == std::wstring::npos) break;
			std::wstring node = psdSection.substr(oStart + 3, oEnd - oStart - 3);
			pos = oEnd + 4;

			std::wstring typ, id, nam;
			TryGetTagStringValue(node, L"<typ>", L"</typ>", typ);
			TryGetTagStringValue(node, L"<id>",  L"</id>",  id);
			TryGetTagStringValue(node, L"<nam>", L"</nam>", nam);
			if (id.empty() || nam.empty()) continue;

			if (typ == L"2")
				inputHwIds[nam] = id;
			else if (typ == L"3")
				outputHwIds[nam] = id;
		}
	}

	void EnsureAssignedDevicesLoaded()
	{
		if (s_assignedDevicesLoaded) return;
		s_assignedDevicesLoaded = true;

		std::wstring xml;
		if (!TryReadSettingsXml(xml)) return;

		// Try new schema first: <AssignedMidiInputs> / <AssignedMidiOutputs>
		std::wstring section;
		if (TryGetSection(xml, L"AssignedMidiInputs", section))
		{
			s_assignedInputNames = ParseDeviceListSection(section);
		}
		if (TryGetSection(xml, L"AssignedMidiOutputs", section))
		{
			s_assignedOutputNames = ParseDeviceListSection(section);
		}

		// Fall back to old SettingsDevices schema for upgrade compatibility
		if (s_assignedInputNames.empty() && s_assignedOutputNames.empty())
		{
			std::wstring midiSection, devicesSection;
			if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
			{
				std::wstring name1, name2;
				TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", name1);
				TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", name2);
				if (!name1.empty()) s_assignedInputNames.push_back(name1);
				if (!name2.empty()) s_assignedInputNames.push_back(name2);

				std::wstring out1, out2;
				TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", out1);
				TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", out2);
				if (!out1.empty()) s_assignedOutputNames.push_back(out1);
				if (!out2.empty()) s_assignedOutputNames.push_back(out2);
			}
		}
	}

    bool WriteSettingsXml(const std::wstring& inputDeviceName, const std::wstring& input2DeviceName, const std::wstring& outputDeviceName, const std::wstring& output2DeviceName, bool routerEnabled, bool closeSettingsOnDisconnect, bool showDebugConsole, bool checkForUpdateOnStart, const DeviceEnabledStates& devEnabled, bool bootstrapDefaults)
	{
		std::wstring settingsDir = GetSettingsDirPath();
		if (!CreateDirectoryW(settingsDir.c_str(), nullptr))
		{
			DWORD error = GetLastError();
			if (error != ERROR_ALREADY_EXISTS)
			{
				return false;
			}
		}
		CreateDirectoryW((settingsDir + L"\\Icons").c_str(), nullptr);
		CreateDirectoryW((settingsDir + L"\\BiduleProfiles").c_str(), nullptr);

		// Enumerate all currently available MIDI devices.
		std::map<std::wstring, std::wstring> hwSeenInputs, hwSeenOutputs;
		ReadHauptwerkPreviouslySeenDevices(hwSeenInputs, hwSeenOutputs);

		std::wstring inputDevices;
		UINT numInDevs = midiInGetNumDevs();
		printf("WriteSettingsXml: %u input device(s), ", numInDevs);
		for (UINT i = 0; i < numInDevs; ++i)
		{
			MIDIINCAPS inCaps = {};
			if (midiInGetDevCaps(i, &inCaps, sizeof(inCaps)) == MMSYSERR_NOERROR)
			{
				std::wstring devName = inCaps.szPname;
				std::wstring hwId;
				auto it = hwSeenInputs.find(devName);
				if (it != hwSeenInputs.end())
					hwId = it->second;

				inputDevices += L"    <Device id=\"" + std::to_wstring(i) + L"\">";
				if (!hwId.empty())
					inputDevices += L"<ID_Hw>" + hwId + L"</ID_Hw>";
				inputDevices += devName + L"</Device>\r\n";
			}
		}

		std::wstring outputDevices;
		UINT numOutDevs = midiOutGetNumDevs();
		printf("%u output device(s)\n", numOutDevs);
		for (UINT i = 0; i < numOutDevs; ++i)
		{
			MIDIOUTCAPS outCaps = {};
			if (midiOutGetDevCaps(i, &outCaps, sizeof(outCaps)) == MMSYSERR_NOERROR)
			{
				std::wstring devName = outCaps.szPname;
				std::wstring hwId;
				auto it = hwSeenOutputs.find(devName);
				if (it != hwSeenOutputs.end())
					hwId = it->second;

				outputDevices += L"    <Device id=\"" + std::to_wstring(i) + L"\">";
				if (!hwId.empty())
					outputDevices += L"<ID_Hw>" + hwId + L"</ID_Hw>";
				outputDevices += devName + L"</Device>\r\n";
			}
		}

		std::wstring standbyOrgans;
		std::wstring installedOrgans;
		std::wstring ahlbornSwitches = kDefaultAhlbornSwitchesXml;

		if (!bootstrapDefaults)
		{
			// Ensure standby organ names are loaded (cached on first call).
			EnsureStandbyOrgansLoaded();
			standbyOrgans = s_cachedStandbyOrgans;

			// Ensure installed organs are loaded (cached on first call).
			EnsureInstalledOrgansLoaded();
			installedOrgans = s_cachedInstalledOrgans;

			// Ensure Stream Deck settings are loaded (cached on first call).
			EnsureStreamDeckSettingsLoaded();

			// Ensure audio settings are loaded (cached on first call).
			EnsureAudioSettingsLoaded();

			// Preserve data from existing Settings.xml.
			std::wstring existingXml;
			if (TryReadSettingsXml(existingXml))
			{
				std::wstring optionsSection;
					if (TryGetSection(existingXml, L"Options", optionsSection))
					{
						TryGetTagStringValue(optionsSection, L"<LastSeenAppVersion>", L"</LastSeenAppVersion>", s_cachedLastSeenAppVersion);
							// Priority is managed by EnsureHauptwerkPriorityLoaded / SaveHauptwerkPrioritySettings.

						// Preserve the new toggle options so WriteSettingsXml calls that
						// happen before the respective Load*/Save* populate the cache do
						// not overwrite the on-disk value with the default (true).
						// Only seed the cache from disk ONCE; afterwards the cache is the
						// authoritative source (updated by the Save* functions). Re-reading
						// on every write would revert values the user just changed.
						if (!s_optionTogglesLoaded)
						{
							s_optionTogglesLoaded = true;
							UINT optVal = 1;
							if (TryGetTagValue(optionsSection, L"<StreamDeckAppAutoStart>", L"</StreamDeckAppAutoStart>", optVal))
								s_cachedStreamDeckAppAutoStart = (optVal != 0);
							optVal = 1;
							if (TryGetTagValue(optionsSection, L"<HideHauptwerkOnConsolePowerOn>", L"</HideHauptwerkOnConsolePowerOn>", optVal))
								s_cachedHideHauptwerkOnConsolePowerOn = (optVal != 0);
							optVal = 1;
							if (TryGetTagValue(optionsSection, L"<AutoAssignSwitchOutputs>", L"</AutoAssignSwitchOutputs>", optVal))
								s_cachedAutoAssignSwitchOutputs = (optVal != 0);
							optVal = 1;
							if (TryGetTagValue(optionsSection, L"<RestoreOrganSwitchStatesOnLoad>", L"</RestoreOrganSwitchStatesOnLoad>", optVal))
								s_cachedRestoreOrganSwitchStates = (optVal != 0);
						}
						if (!s_organConfigPatchCacheValid)
						{
							std::wstring patchSection;
							if (TryGetSection(optionsSection, L"OrganConfigPatch", patchSection))
								s_cachedOrganConfigPatch = NormalizeOrganConfigPatchSection(patchSection);
							s_organConfigPatchCacheValid = true;
						}
						if (!s_lastLoadedOrganCacheValid)
						{
							std::wstring lastOrgan;
							if (TryGetTagStringValue(optionsSection, L"<LastLoadedOrgan>", L"</LastLoadedOrgan>", lastOrgan))
								s_cachedLastLoadedOrgan = lastOrgan;
							s_lastLoadedOrganCacheValid = true;
						}
					}

				// Preserve the existing AhlbornSwitches table if it is already present in Settings.xml.
				std::wstring streamDeckSection;
				if (TryGetSection(existingXml, L"StreamDeck", streamDeckSection))
				{
					std::wstring switchesSection;
					if (TryGetSection(streamDeckSection, L"AhlbornSwitches", switchesSection) && !switchesSection.empty())
					{
						std::wstring normalizedSwitches = NormalizeAhlbornSwitchesSection(switchesSection);
						if (!normalizedSwitches.empty())
							ahlbornSwitches = normalizedSwitches;
					}
					std::wstring savedSwitchStates;
					if (TryGetSection(streamDeckSection, L"OrganSwitchStates", savedSwitchStates) && !s_organSwitchStatesCacheValid)
					{
						// Only load from file if the cache has never been explicitly set.
						// An empty cache after a flush is intentional (all stops OFF) and
						// must NOT be overwritten with the stale on-disk value.
						size_t first = savedSwitchStates.find_first_not_of(L" \t\r\n");
						if (first == std::wstring::npos)
							savedSwitchStates.clear();
						else
						{
							size_t last = savedSwitchStates.find_last_not_of(L" \t\r\n");
							savedSwitchStates = savedSwitchStates.substr(first, last - first + 1) + L"\r\n";
						}
						s_cachedOrganSwitchStates = savedSwitchStates;
						s_organSwitchStatesCacheValid = true;
					}
					// Preserve OrganStopMappings from file when the in-memory cache is empty
					// (e.g. on writes that happen before BuildOrganStopMappings has run).
					if (!s_organStopMappingsCacheValid)
					{
						std::wstring savedMappings;
						if (TryGetSection(streamDeckSection, L"OrganStopMappings", savedMappings))
						{
						s_cachedOrganStopMappings = NormalizeOrganStopMappingsSection(savedMappings);
						s_organStopMappingsCacheValid = true;
						}
					}
				}
			}
		}

        // Build the assigned device list sections and the actual Hauptwerk snapshot.
        std::wstring assignedInputSection = BuildDeviceListSectionXml(s_assignedInputNames);
        std::wstring assignedOutputSection = BuildDeviceListSectionXml(s_assignedOutputNames);
        std::vector<std::wstring> actualHauptwerkInputs;
        std::vector<std::wstring> actualHauptwerkOutputs;
        if (!bootstrapDefaults)
            ReadActualHauptwerkMidiPorts(actualHauptwerkInputs, actualHauptwerkOutputs);
        std::wstring actualHauptwerkInputSection = BuildDeviceListSectionXml(actualHauptwerkInputs);
        std::wstring actualHauptwerkOutputSection = BuildDeviceListSectionXml(actualHauptwerkOutputs);

		std::wstring xml = L"<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
			L"<Settings>\r\n"
			L"  <Midi>\r\n"
			L"    <MidiOptions>\r\n"
			L"      <MidiRouterEnabled>" + std::to_wstring(routerEnabled ? 1 : 0) + L"</MidiRouterEnabled>\r\n"
			L"    </MidiOptions>\r\n"
			L"    <CurrentMidiInputDevices>\r\n" + inputDevices +
			L"    </CurrentMidiInputDevices>\r\n"
			L"    <CurrentMidiOutputDevices>\r\n" + outputDevices +
			L"    </CurrentMidiOutputDevices>\r\n"
			L"    <AssignedMidiInputs>\r\n" + assignedInputSection +
			L"    </AssignedMidiInputs>\r\n"
			L"    <HauptwerkMidiInputsActual>\r\n" + actualHauptwerkInputSection +
			L"    </HauptwerkMidiInputsActual>\r\n"
			L"    <HauptwerkMidiOutputsActual>\r\n" + actualHauptwerkOutputSection +
			L"    </HauptwerkMidiOutputsActual>\r\n"
			L"  </Midi>\r\n"
			L"  <Options>\r\n"
			L"    <CloseSettingsOnDisconnect>" + std::to_wstring(closeSettingsOnDisconnect ? 1 : 0) + L"</CloseSettingsOnDisconnect>\r\n"
			L"    <ShowDebugConsole>" + std::to_wstring(showDebugConsole ? 1 : 0) + L"</ShowDebugConsole>\r\n"
			L"    <CheckForUpdateOnStart>" + std::to_wstring(checkForUpdateOnStart ? 1 : 0) + L"</CheckForUpdateOnStart>\r\n"
			L"    <LastSeenAppVersion>" + s_cachedLastSeenAppVersion + L"</LastSeenAppVersion>\r\n"
			L"    <HauptwerkIdlePriority>" + s_cachedHauptwerkIdlePriority + L"</HauptwerkIdlePriority>\r\n"
			L"    <HauptwerkLoadedPriority>" + s_cachedHauptwerkLoadedPriority + L"</HauptwerkLoadedPriority>\r\n"
			L"    <BidulePath>" + s_cachedBidulePath + L"</BidulePath>\r\n"
			L"    <BiduleCloseOnUnload>" + std::to_wstring(s_cachedBiduleCloseOnUnload ? 1 : 0) + L"</BiduleCloseOnUnload>\r\n"
			L"    <BiduleHideHauptwerkOnAltiverbUi>" + std::to_wstring(s_cachedBiduleHideHauptwerkOnAltiverbUi ? 1 : 0) + L"</BiduleHideHauptwerkOnAltiverbUi>\r\n"
			L"    <BiduleDspPortEnabled>" + std::to_wstring(s_cachedBiduleDspPortEnabled ? 1 : 0) + L"</BiduleDspPortEnabled>\r\n"
			L"    <BiduleDspPort>" + std::to_wstring(s_cachedBiduleDspPort) + L"</BiduleDspPort>\r\n"
			L"    <BiduleLevelPortEnabled>" + std::to_wstring(s_cachedBiduleLevelPortEnabled ? 1 : 0) + L"</BiduleLevelPortEnabled>\r\n"
			L"    <BiduleLevelPort>" + std::to_wstring(s_cachedBiduleLevelPort) + L"</BiduleLevelPort>\r\n"
			L"    <BiduleOscOutEnabled>" + std::to_wstring(s_cachedBiduleOscOutEnabled ? 1 : 0) + L"</BiduleOscOutEnabled>\r\n"
			L"    <BiduleOscOutPort>" + std::to_wstring(s_cachedBiduleOscOutPort) + L"</BiduleOscOutPort>\r\n"
			L"    <AutoAssignSwitchOutputs>" + std::to_wstring(s_cachedAutoAssignSwitchOutputs ? 1 : 0) + L"</AutoAssignSwitchOutputs>\r\n"
			L"    <RestoreOrganSwitchStatesOnLoad>" + std::to_wstring(s_cachedRestoreOrganSwitchStates ? 1 : 0) + L"</RestoreOrganSwitchStatesOnLoad>\r\n"
			L"    <StreamDeckAppAutoStart>" + std::to_wstring(s_cachedStreamDeckAppAutoStart ? 1 : 0) + L"</StreamDeckAppAutoStart>\r\n"
			L"    <HideHauptwerkOnConsolePowerOn>" + std::to_wstring(s_cachedHideHauptwerkOnConsolePowerOn ? 1 : 0) + L"</HideHauptwerkOnConsolePowerOn>\r\n"
			L"    <ActiveSensingEnabled>" + std::to_wstring(g_activeSensingEnabled.load() ? 1 : 0) + L"</ActiveSensingEnabled>\r\n"
			L"    <ActiveSensingOutput>" + g_activeSensingOutputName + L"</ActiveSensingOutput>\r\n"
			L"    <RootFolder_HauptwerkApplication>" + s_rootHauptwerkApp + L"</RootFolder_HauptwerkApplication>\r\n"
			L"    <RootFolder_HauptwerkUserData>" + s_rootHauptwerkUserData + L"</RootFolder_HauptwerkUserData>\r\n"
			L"    <RootFolder_HauptwerkSampleSetsAndComponents>" + s_rootHauptwerkSampleSets + L"</RootFolder_HauptwerkSampleSetsAndComponents>\r\n"
			L"    <RootFolder_HauptwerkInternalWorkingFiles>" + s_rootHauptwerkWorkingFiles + L"</RootFolder_HauptwerkInternalWorkingFiles>\r\n"
			L"    <AppDataPath>" + GetSettingsDirPath() + L"</AppDataPath>\r\n" +
			(s_cachedLastLoadedOrgan.empty() ? std::wstring() :
				L"    <LastLoadedOrgan>" + s_cachedLastLoadedOrgan + L"</LastLoadedOrgan>\r\n") +
			(s_cachedOrganConfigPatch.empty() ? std::wstring() :
				L"    <OrganConfigPatch description=\"Organs whose settings file has received the Config_patch MIDI blocks (SysFunctionSwitchInputOutput, SysFunctionCCInputOutput)\">\r\n"
				+ s_cachedOrganConfigPatch + L"    </OrganConfigPatch>\r\n") +
			L"  </Options>\r\n"
			L"  <StandbyeOrgans>\r\n" + standbyOrgans +
			L"  </StandbyeOrgans>\r\n"
			L"  <InstalledOrgans>\r\n" + installedOrgans +
			L"  </InstalledOrgans>\r\n"
			L"  <StreamDeck>\r\n"
				L"    <CC>" + s_cachedStreamDeckCC + L"</CC>\r\n"
				L"    <MidiOut>" + s_cachedStreamDeckMidiOut + L"</MidiOut>\r\n"
				L"    <MidiIn>" + s_cachedStreamDeckMidiIn + L"</MidiIn>\r\n"
				L"    <PipeServerEnabled>" + std::to_wstring(s_cachedStreamDeckPipeServerEnabled ? 1 : 0) + L"</PipeServerEnabled>\r\n"
			L"    <FixedHauptwerkOutput>" + s_cachedFixedHauptwerkOutput + L"</FixedHauptwerkOutput>\r\n"
			L"    <AhlbornSwitches>\r\n"
				+ ahlbornSwitches + L"\r\n"
			L"    </AhlbornSwitches>\r\n"
			L"    <OrganSwitchStates description=\"Last ON/OFF state of the Ahlborn stop switches of each organ, restored when the organ is loaded\">\r\n" + s_cachedOrganSwitchStates +
			L"    </OrganSwitchStates>\r\n"
			L"    <OrganStopMappings description=\"Ahlborn switch to Hauptwerk stop assignments of each organ, read from the SwitchInputOutput list of its organ settings file\">\r\n" + s_cachedOrganStopMappings +
			L"    </OrganStopMappings>\r\n" +
			(s_cachedHauptwerkCachePresets.empty() ? std::wstring() :
				L"    <HauptwerkCachePresets>\r\n" + s_cachedHauptwerkCachePresets + L"    </HauptwerkCachePresets>\r\n") +
			L"  </StreamDeck>\r\n"
			L"  <Audio>\r\n"
			L"    <AsioDevId>" + s_cachedAsioDevId + L"</AsioDevId>\r\n"
			L"    <AsioDevName>" + s_cachedAsioDevName + L"</AsioDevName>\r\n"
			L"    <Devices>\r\n" + s_cachedAudioDevices +
			L"    </Devices>\r\n"
			L"  </Audio>\r\n"
			L"  <Organ_Info>\r\n"
			L"  </Organ_Info>\r\n"
			L"</Settings>\r\n";

		int utf8Size = WideCharToMultiByte(CP_UTF8, 0, xml.c_str(), -1, nullptr, 0, nullptr, nullptr);
		if (utf8Size <= 0)
		{
			return false;
		}

		std::string utf8(utf8Size - 1, '\0');
		WideCharToMultiByte(CP_UTF8, 0, xml.c_str(), -1, utf8.data(), utf8Size, nullptr, nullptr);

		std::wstring settingsFile = GetSettingsFilePath();
		HANDLE fileHandle = CreateFileW(settingsFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
			FILE_ATTRIBUTE_NORMAL, nullptr);
		if (fileHandle == INVALID_HANDLE_VALUE)
		{
			printf("WriteSettingsXml: CreateFileW FAILED (error %lu)\n", GetLastError());
			return false;
		}

		DWORD bytesWritten = 0;
		BOOL ok = WriteFile(fileHandle, utf8.data(), static_cast<DWORD>(utf8.size()), &bytesWritten, nullptr);
		CloseHandle(fileHandle);

		return ok != FALSE && bytesWritten == utf8.size();
	}
}

// ---------- Public: dynamic multi-device assignment API ----------

std::vector<std::wstring> LoadAssignedMidiInputNames()
{
	EnsureAssignedDevicesLoaded();
	return s_assignedInputNames;
}

std::vector<std::wstring> LoadAssignedMidiOutputNames()
{
	EnsureAssignedDevicesLoaded();
	return s_assignedOutputNames;
}

bool SaveAssignedMidiInputNames(const std::vector<std::wstring>& names)
{
	EnsureAssignedDevicesLoaded();
	s_assignedInputNames = names;
	// Persist: re-read other settings and write the full XML.
	bool routerEnabled = false; LoadMidiRouterEnabled(routerEnabled);
	bool closeOnDisconnect = false; LoadCloseSettingsOnDisconnect(closeOnDisconnect);
	bool showConsole = true; LoadShowDebugConsole(showConsole);
	bool checkUpdate = true; LoadCheckForUpdateOnStart(checkUpdate);
	// Build legacy compat names from slot 0/1.
	std::wstring in1 = names.size() > 0 ? names[0] : L"";
	std::wstring in2 = names.size() > 1 ? names[1] : L"";
	std::wstring out1, out2;
	if (!s_assignedOutputNames.empty()) out1 = s_assignedOutputNames[0];
	if (s_assignedOutputNames.size() > 1) out2 = s_assignedOutputNames[1];
	DeviceEnabledStates devEnabled;
	return WriteSettingsXml(in1, in2, out1, out2, routerEnabled, closeOnDisconnect, showConsole, checkUpdate, devEnabled);
}

bool SaveFixedHauptwerkOutputName(const std::wstring& name)
{
    EnsureStreamDeckSettingsLoaded();
    s_cachedFixedHauptwerkOutput = name;

    bool routerEnabled = false; LoadMidiRouterEnabled(routerEnabled);
    bool closeOnDisconnect = false; LoadCloseSettingsOnDisconnect(closeOnDisconnect);
    bool showConsole = true; LoadShowDebugConsole(showConsole);
    bool checkUpdate = true; LoadCheckForUpdateOnStart(checkUpdate);
    std::wstring in1, in2;
    if (!s_assignedInputNames.empty()) in1 = s_assignedInputNames[0];
    if (s_assignedInputNames.size() > 1) in2 = s_assignedInputNames[1];
    std::wstring out1, out2;
    if (!s_assignedOutputNames.empty()) out1 = s_assignedOutputNames[0];
    if (s_assignedOutputNames.size() > 1) out2 = s_assignedOutputNames[1];
    DeviceEnabledStates devEnabled;
    return WriteSettingsXml(in1, in2, out1, out2, routerEnabled, closeOnDisconnect, showConsole, checkUpdate, devEnabled);
}

std::wstring LoadFixedHauptwerkOutputName()
{
    EnsureStreamDeckSettingsLoaded();
    return s_cachedFixedHauptwerkOutput;
}

std::vector<InstalledOrganInfo> LoadInstalledOrganInfos()
{
    EnsureInstalledOrgansLoaded();

    std::vector<InstalledOrganInfo> result;
    const std::wstring& xml = s_cachedInstalledOrgans;
    size_t pos = 0;
    while (true)
    {
        size_t organStart = xml.find(L"<Organ", pos);
        if (organStart == std::wstring::npos)
            break;

        size_t openEnd = xml.find(L'>', organStart);
        size_t closeStart = xml.find(L"</Organ>", openEnd);
        if (openEnd == std::wstring::npos || closeStart == std::wstring::npos)
            break;

        std::wstring openTag = xml.substr(organStart, openEnd - organStart + 1);
        std::wstring organContent = xml.substr(openEnd + 1, closeStart - openEnd - 1);

        InstalledOrganInfo info;
        size_t idPos = openTag.find(L"id=\"");
        if (idPos != std::wstring::npos)
        {
            idPos += 4;
            size_t idEnd = openTag.find(L'"', idPos);
            if (idEnd != std::wstring::npos)
                info.id = openTag.substr(idPos, idEnd - idPos);
        }

        size_t displayPos = openTag.find(L"displayName=\"");
        if (displayPos != std::wstring::npos)
        {
            displayPos += 13;
            size_t displayEnd = openTag.find(L'"', displayPos);
            if (displayEnd != std::wstring::npos)
                info.displayName = openTag.substr(displayPos, displayEnd - displayPos);
        }

        size_t firstChild = organContent.find(L"<o>");
        std::wstring organNameBlock = firstChild == std::wstring::npos ? organContent : organContent.substr(0, firstChild);
        size_t nameFirst = organNameBlock.find_first_not_of(L" \t\r\n");
        size_t nameLast = organNameBlock.find_last_not_of(L" \t\r\n");
        if (nameFirst != std::wstring::npos)
            info.name = organNameBlock.substr(nameFirst, nameLast - nameFirst + 1);

        TryGetTagStringValue(organContent, L"<Identification_UniqueOrganID>", L"</Identification_UniqueOrganID>", info.uniqueOrganId);
        TryGetTagStringValue(organContent, L"<Output_Device>", L"</Output_Device>", info.outputDeviceId);
        TryGetTagStringValue(organContent, L"<BiduleProfile>", L"</BiduleProfile>", info.biduleProfile);
        UINT channels = 0;
        if (TryGetTagValue(organContent, L"<Number_Channels>", L"</Number_Channels>", channels))
            info.numberChannels = static_cast<int>(channels);

        result.push_back(info);
        pos = closeStart + 8;
    }

    return result;
}

std::vector<AudioDeviceInfo> LoadAudioOutputDevices()
{
    EnsureAudioSettingsLoaded();

    std::vector<AudioDeviceInfo> result;
    const std::wstring& xml = s_cachedAudioDevices;
    size_t pos = 0;
    while (true)
    {
        size_t deviceStart = xml.find(L"<Device", pos);
        if (deviceStart == std::wstring::npos)
            break;

        size_t tagEnd = xml.find(L'>', deviceStart);
        size_t closeStart = xml.find(L"</Device>", tagEnd);
        if (tagEnd == std::wstring::npos || closeStart == std::wstring::npos)
            break;

        AudioDeviceInfo info;
        std::wstring openTag = xml.substr(deviceStart, tagEnd - deviceStart + 1);
        size_t idPos = openTag.find(L"id=\"");
        if (idPos != std::wstring::npos)
        {
            idPos += 4;
            size_t idEnd = openTag.find(L'"', idPos);
            if (idEnd != std::wstring::npos)
                info.id = openTag.substr(idPos, idEnd - idPos);
        }

        info.name = xml.substr(tagEnd + 1, closeStart - tagEnd - 1);
        result.push_back(info);
        pos = closeStart + 9;
    }

    return result;
}

bool SaveInstalledOrganOutputDevice(const std::wstring& uniqueOrganId, const std::wstring& outputDeviceId)
{
    if (uniqueOrganId.empty())
        return false;

    EnsureInstalledOrgansLoaded();
    std::wstring xml = s_cachedInstalledOrgans;
    size_t pos = 0;
    while (true)
    {
        size_t organStart = xml.find(L"<Organ", pos);
        if (organStart == std::wstring::npos)
            break;

        size_t openEnd = xml.find(L'>', organStart);
        size_t closeStart = xml.find(L"</Organ>", openEnd);
        if (openEnd == std::wstring::npos || closeStart == std::wstring::npos)
            break;

        std::wstring organContent = xml.substr(openEnd + 1, closeStart - openEnd - 1);
        std::wstring currentUniqueId;
        TryGetTagStringValue(organContent, L"<Identification_UniqueOrganID>", L"</Identification_UniqueOrganID>", currentUniqueId);
        if (currentUniqueId == uniqueOrganId)
        {
            const std::wstring startTag = L"<Output_Device>";
            const std::wstring endTag = L"</Output_Device>";
            size_t valueStart = organContent.find(startTag);
            if (valueStart == std::wstring::npos)
                return false;
            valueStart += startTag.size();
            size_t valueEnd = organContent.find(endTag, valueStart);
            if (valueEnd == std::wstring::npos)
                return false;

            organContent = organContent.substr(0, valueStart) + outputDeviceId + organContent.substr(valueEnd);
            xml = xml.substr(0, openEnd + 1) + organContent + xml.substr(closeStart);
            s_cachedInstalledOrgans = xml;

            bool routerEnabled = false; LoadMidiRouterEnabled(routerEnabled);
            bool closeOnDisconnect = false; LoadCloseSettingsOnDisconnect(closeOnDisconnect);
            bool showConsole = true; LoadShowDebugConsole(showConsole);
            bool checkUpdate = true; LoadCheckForUpdateOnStart(checkUpdate);
            std::wstring in1, in2;
            if (!s_assignedInputNames.empty()) in1 = s_assignedInputNames[0];
            if (s_assignedInputNames.size() > 1) in2 = s_assignedInputNames[1];
            std::wstring out1, out2;
            if (!s_assignedOutputNames.empty()) out1 = s_assignedOutputNames[0];
            if (s_assignedOutputNames.size() > 1) out2 = s_assignedOutputNames[1];
            DeviceEnabledStates devEnabled;
            return WriteSettingsXml(in1, in2, out1, out2, routerEnabled, closeOnDisconnect, showConsole, checkUpdate, devEnabled);
        }

        pos = closeStart + 8;
    }

    return false;
}

bool SaveInstalledOrganBiduleProfile(const std::wstring& uniqueOrganId, const std::wstring& biduleProfile)
{
    if (uniqueOrganId.empty())
        return false;

    // Always store only the filename (relative to BiduleProfiles folder),
    // never an absolute path, so the setting works on any user account or PC.
    std::wstring profileToSave = biduleProfile;
    size_t sep = profileToSave.find_last_of(L"\\/");
    if (sep != std::wstring::npos)
        profileToSave = profileToSave.substr(sep + 1);

    EnsureInstalledOrgansLoaded();
    std::wstring xml = s_cachedInstalledOrgans;
    size_t pos = 0;
    while (true)
    {
        size_t organStart = xml.find(L"<Organ", pos);
        if (organStart == std::wstring::npos)
            break;

        size_t openEnd = xml.find(L'>', organStart);
        size_t closeStart = xml.find(L"</Organ>", openEnd);
        if (openEnd == std::wstring::npos || closeStart == std::wstring::npos)
            break;

        std::wstring organContent = xml.substr(openEnd + 1, closeStart - openEnd - 1);
        std::wstring currentUniqueId;
        TryGetTagStringValue(organContent, L"<Identification_UniqueOrganID>", L"</Identification_UniqueOrganID>", currentUniqueId);
        if (currentUniqueId == uniqueOrganId)
        {
            const std::wstring startTag = L"<BiduleProfile>";
            const std::wstring endTag = L"</BiduleProfile>";
            size_t valueStart = organContent.find(startTag);
            if (valueStart == std::wstring::npos)
                return false;
            valueStart += startTag.size();
            size_t valueEnd = organContent.find(endTag, valueStart);
            if (valueEnd == std::wstring::npos)
                return false;

            organContent = organContent.substr(0, valueStart) + biduleProfile + organContent.substr(valueEnd);
            SetCurrentPresetBiduleAttr(organContent, biduleProfile);
            xml = xml.substr(0, openEnd + 1) + organContent + xml.substr(closeStart);
            s_cachedInstalledOrgans = xml;

            std::wstring targetDir = GetSettingsDirPath() + L"\\BiduleProfiles";
            CreateDirectoryW(targetDir.c_str(), nullptr);

            bool routerEnabled = false; LoadMidiRouterEnabled(routerEnabled);
            bool closeOnDisconnect = false; LoadCloseSettingsOnDisconnect(closeOnDisconnect);
            bool showConsole = true; LoadShowDebugConsole(showConsole);
            bool checkUpdate = true; LoadCheckForUpdateOnStart(checkUpdate);
            std::wstring in1, in2;
            if (!s_assignedInputNames.empty()) in1 = s_assignedInputNames[0];
            if (s_assignedInputNames.size() > 1) in2 = s_assignedInputNames[1];
            std::wstring out1, out2;
            if (!s_assignedOutputNames.empty()) out1 = s_assignedOutputNames[0];
            if (s_assignedOutputNames.size() > 1) out2 = s_assignedOutputNames[1];
            DeviceEnabledStates devEnabled;
            return WriteSettingsXml(in1, in2, out1, out2, routerEnabled, closeOnDisconnect, showConsole, checkUpdate, devEnabled);
        }

        pos = closeStart + 8;
    }

    return false;
}

bool IsHauptwerkAudioOutputDeviceIdAligned(const std::wstring& outputDeviceId)
{
    if (outputDeviceId.empty())
        return false;

    std::wstring userDataRoot = s_rootHauptwerkUserData;
    if (userDataRoot.empty())
    {
        std::wstring xml;
        if (TryReadSettingsXml(xml))
        {
            std::wstring opts;
            if (TryGetSection(xml, L"Options", opts))
                TryGetTagStringValue(opts, L"<RootFolder_HauptwerkUserData>",
                    L"</RootFolder_HauptwerkUserData>", userDataRoot);
        }
    }
    if (userDataRoot.empty())
        return false;
    if (!userDataRoot.empty() && (userDataRoot.back() == L'\\' || userDataRoot.back() == L'/'))
        userDataRoot.pop_back();

    std::wstring configPath = userDataRoot + L"\\Config0-GeneralSettings\\Config.Config_Hauptwerk_xml";
    std::wstring hwXml = ReadFileToWString(configPath);
    if (hwXml.empty())
        return false;

    const std::wstring kOpen = L"<ObjectList ObjectType=\"AudioOutputUnit\">";
    size_t secStart = hwXml.find(kOpen);
    if (secStart == std::wstring::npos)
        return false;

    size_t contentStart = secStart + kOpen.size();
    size_t nextOL = hwXml.find(L"<ObjectList", contentStart);
    size_t closeOL = hwXml.find(L"</ObjectList>", contentStart);
    size_t contentEnd;
    if (closeOL != std::wstring::npos && (nextOL == std::wstring::npos || closeOL < nextOL))
        contentEnd = closeOL;
    else if (nextOL != std::wstring::npos)
        contentEnd = nextOL;
    else
        contentEnd = hwXml.size();

    std::wstring content = hwXml.substr(contentStart, contentEnd - contentStart);
    size_t firstDevStart = content.find(L"<dev>");
    if (firstDevStart == std::wstring::npos)
        return false;
    firstDevStart += 5;
    size_t firstDevEnd = content.find(L"</dev>", firstDevStart);
    if (firstDevEnd == std::wstring::npos)
        return false;

    std::wstring currentFirstDev = content.substr(firstDevStart, firstDevEnd - firstDevStart);
    printf("[AudioPreload] Alignment check: desired=%S currentFirstDev=%S\n", outputDeviceId.c_str(), currentFirstDev.c_str());
    return currentFirstDev == outputDeviceId;
}

bool EnsureHauptwerkAudioOutputDeviceId(const std::wstring& outputDeviceId, bool* changed)
{
    if (outputDeviceId.empty())
    {
        printf("[AudioPreload] Requested outputDeviceId is empty.\n");
        return false;
    }

    if (changed)
        *changed = false;

    std::wstring userDataRoot = s_rootHauptwerkUserData;
    if (userDataRoot.empty())
    {
        std::wstring xml;
        if (TryReadSettingsXml(xml))
        {
            std::wstring opts;
            if (TryGetSection(xml, L"Options", opts))
                TryGetTagStringValue(opts, L"<RootFolder_HauptwerkUserData>",
                    L"</RootFolder_HauptwerkUserData>", userDataRoot);
        }
    }
    if (userDataRoot.empty())
    {
        printf("[AudioPreload] RootFolder_HauptwerkUserData is empty.\n");
        return false;
    }
    if (!userDataRoot.empty() && (userDataRoot.back() == L'\\' || userDataRoot.back() == L'/'))
        userDataRoot.pop_back();

    std::wstring configPath = userDataRoot + L"\\Config0-GeneralSettings\\Config.Config_Hauptwerk_xml";
    printf("[AudioPreload] Target config: %S\n", configPath.c_str());
    printf("[AudioPreload] Desired dev: %S\n", outputDeviceId.c_str());

    std::wstring hwXml = ReadFileToWString(configPath);
    if (hwXml.empty())
    {
        printf("[AudioPreload] Config read failed or empty.\n");
        return false;
    }

    const std::wstring kOpen = L"<ObjectList ObjectType=\"AudioOutputUnit\">";
    size_t secStart = hwXml.find(kOpen);
    if (secStart == std::wstring::npos)
    {
        printf("[AudioPreload] AudioOutputUnit section not found.\n");
        return false;
    }

    size_t contentStart = secStart + kOpen.size();
    size_t nextOL = hwXml.find(L"<ObjectList", contentStart);
    size_t closeOL = hwXml.find(L"</ObjectList>", contentStart);
    size_t contentEnd;
    if (closeOL != std::wstring::npos && (nextOL == std::wstring::npos || closeOL < nextOL))
        contentEnd = closeOL;
    else if (nextOL != std::wstring::npos)
        contentEnd = nextOL;
    else
        contentEnd = hwXml.size();

    std::wstring content = hwXml.substr(contentStart, contentEnd - contentStart);
    size_t firstDevStart = content.find(L"<dev>");
    if (firstDevStart == std::wstring::npos)
    {
        printf("[AudioPreload] No <dev> tag found in AudioOutputUnit.\n");
        return false;
    }
    firstDevStart += 5;
    size_t firstDevEnd = content.find(L"</dev>", firstDevStart);
    if (firstDevEnd == std::wstring::npos)
    {
        printf("[AudioPreload] Malformed first <dev> tag in AudioOutputUnit.\n");
        return false;
    }

    std::wstring currentFirstDev = content.substr(firstDevStart, firstDevEnd - firstDevStart);
    printf("[AudioPreload] Current first dev: %S\n", currentFirstDev.c_str());

    if (currentFirstDev == outputDeviceId)
    {
        printf("[AudioPreload] First <dev> already matches desired value. No rewrite needed.\n");
        return true;
    }

    size_t pos = 0;
    int replacedCount = 0;
    while (true)
    {
        size_t devStart = content.find(L"<dev>", pos);
        if (devStart == std::wstring::npos)
            break;
        devStart += 5;
        size_t devEnd = content.find(L"</dev>", devStart);
        if (devEnd == std::wstring::npos)
            break;
        content = content.substr(0, devStart) + outputDeviceId + content.substr(devEnd);
        devEnd = devStart + outputDeviceId.size();
        pos = devEnd + 6;
        ++replacedCount;
    }

    printf("[AudioPreload] First <dev> differs. Rewriting %d <dev> node(s) to %S\n",
        replacedCount, outputDeviceId.c_str());

    hwXml = hwXml.substr(0, contentStart) + content + hwXml.substr(contentEnd);

    int utf8Size = WideCharToMultiByte(CP_UTF8, 0, hwXml.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (utf8Size <= 0)
        return false;
    std::string utf8(utf8Size - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, hwXml.c_str(), -1, utf8.data(), utf8Size, nullptr, nullptr);

    HANDLE fh = CreateFileW(configPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE)
    {
        printf("[AudioPreload] Cannot open config for write (error %lu).\n", GetLastError());
        return false;
    }
    DWORD written = 0;
    BOOL ok = WriteFile(fh, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    if (ok != FALSE)
        FlushFileBuffers(fh);
    CloseHandle(fh);
    if (ok != FALSE && written == utf8.size() && changed)
        *changed = true;
    printf("[AudioPreload] Write result: ok=%d bytes=%lu expected=%zu changed=%d\n",
        ok != FALSE ? 1 : 0, written, utf8.size(), changed && *changed ? 1 : 0);
    return ok != FALSE && written == utf8.size();
}

bool SaveAssignedMidiOutputNames(const std::vector<std::wstring>& names)
{
	EnsureAssignedDevicesLoaded();
	s_assignedOutputNames = names;
	bool routerEnabled = false; LoadMidiRouterEnabled(routerEnabled);
	bool closeOnDisconnect = false; LoadCloseSettingsOnDisconnect(closeOnDisconnect);
	bool showConsole = true; LoadShowDebugConsole(showConsole);
	bool checkUpdate = true; LoadCheckForUpdateOnStart(checkUpdate);
	std::wstring in1, in2;
	if (!s_assignedInputNames.empty()) in1 = s_assignedInputNames[0];
	if (s_assignedInputNames.size() > 1) in2 = s_assignedInputNames[1];
	std::wstring out1 = names.size() > 0 ? names[0] : L"";
	std::wstring out2 = names.size() > 1 ? names[1] : L"";
	DeviceEnabledStates devEnabled;
	return WriteSettingsXml(in1, in2, out1, out2, routerEnabled, closeOnDisconnect, showConsole, checkUpdate, devEnabled);
}

void ReadActualHauptwerkMidiPorts(std::vector<std::wstring>& inputNames, std::vector<std::wstring>& outputNames)
{
	ReadActualHauptwerkMidiPortsImpl(inputNames, outputNames);
}

bool LoadHauptwerkMainStartupModeCode(int& modeCode)
{
	std::wstring userDataRoot = GetConfiguredHauptwerkUserDataRoot();
	if (userDataRoot.empty())
		return false;

	if (userDataRoot.back() == L'\\' || userDataRoot.back() == L'/')
		userDataRoot.pop_back();

	std::wstring configPath = userDataRoot + L"\\Config0-GeneralSettings\\Config.Config_Hauptwerk_xml";
	std::wstring hwXml = ReadFileToWString(configPath);
	if (hwXml.empty())
		return false;

	std::wstring value;
	if (!TryGetTagStringValue(hwXml, L"<Control_MainStartUpModeCode>",
		L"</Control_MainStartUpModeCode>", value))
		return false;

	// Trim surrounding whitespace.
	size_t first = value.find_first_not_of(L" \t\r\n");
	size_t last = value.find_last_not_of(L" \t\r\n");
	if (first == std::wstring::npos)
		return false;
	value = value.substr(first, last - first + 1);

	try
	{
		modeCode = std::stoi(value);
	}
	catch (...)
	{
		return false;
	}
	return true;
}

bool WriteHauptwerkMidiConfig(const std::vector<std::wstring>& inputNames,
							  const std::vector<std::wstring>& outputNames)
{
    // Build path to Config.Config_Hauptwerk_xml
    std::wstring userDataRoot = s_rootHauptwerkUserData;
    if (userDataRoot.empty())
    {
        std::wstring xml;
        if (TryReadSettingsXml(xml))
        {
            std::wstring opts;
            if (TryGetSection(xml, L"Options", opts))
                TryGetTagStringValue(opts, L"<RootFolder_HauptwerkUserData>",
                                     L"</RootFolder_HauptwerkUserData>", userDataRoot);
        }
    }
    if (userDataRoot.empty())
    {
        printf("[WriteHauptwerkMidiConfig] RootFolder_HauptwerkUserData not configured.\n");
        return false;
    }
    if (!userDataRoot.empty() && (userDataRoot.back() == L'\\' || userDataRoot.back() == L'/'))
        userDataRoot.pop_back();

    std::wstring configPath = userDataRoot + L"\\Config0-GeneralSettings\\Config.Config_Hauptwerk_xml";

    // Read existing config
    std::wstring hwXml = ReadFileToWString(configPath);
    if (hwXml.empty())
    {
        printf("[WriteHauptwerkMidiConfig] Cannot read config: %S\n", configPath.c_str());
        return false;
    }

    // --- Parse PreviouslySeenDevice to build id maps ---
    // Each device entry looks like: <o><typ>2</typ><id>1234</id><nam>Device Name</nam></o>
    // typ=2 → MIDI input, typ=3 → MIDI output
    // (Audio/other devices may omit <typ>, meaning a different type; we ignore those.)

    struct SeenDevice { std::wstring id; std::wstring name; };
    std::vector<SeenDevice> seenInputs, seenOutputs;

    {
        // Find PreviouslySeenDevice section boundaries
        const std::wstring kPSD = L"<ObjectList ObjectType=\"PreviouslySeenDevice\">";
        size_t psdPos = hwXml.find(kPSD);
        if (psdPos != std::wstring::npos)
        {
            // Section ends at the next <ObjectList or end of file
            size_t psdEnd = hwXml.find(L"<ObjectList", psdPos + kPSD.size());
            if (psdEnd == std::wstring::npos) psdEnd = hwXml.size();
            std::wstring psdSection = hwXml.substr(psdPos + kPSD.size(), psdEnd - psdPos - kPSD.size());

            // Walk all <o>...</o> nodes
            size_t pos = 0;
            while (pos < psdSection.size())
            {
                size_t oStart = psdSection.find(L"<o>", pos);
                if (oStart == std::wstring::npos) break;
                size_t oEnd = psdSection.find(L"</o>", oStart);
                if (oEnd == std::wstring::npos) break;
                std::wstring node = psdSection.substr(oStart + 3, oEnd - oStart - 3);
                pos = oEnd + 4;

                std::wstring typ, id, nam;
                TryGetTagStringValue(node, L"<typ>", L"</typ>", typ);
                TryGetTagStringValue(node, L"<id>",  L"</id>",  id);
                TryGetTagStringValue(node, L"<nam>", L"</nam>", nam);
                if (id.empty() || nam.empty()) continue;

                if (typ == L"2")
                    seenInputs.push_back({ id, nam });
                else if (typ == L"3")
                    seenOutputs.push_back({ id, nam });
            }
        }
    }
    printf("[WriteHauptwerkMidiConfig] PreviouslySeenDevice: %zu inputs, %zu outputs found.\n",
           seenInputs.size(), seenOutputs.size());

    // --- Inject virtual ports into PreviouslySeenDevice if not already present ---
    // Hauptwerk uses this list to decide if a device is "new" and needs a user prompt.
    // If our virtual ports are missing, inject them so Hauptwerk silently accepts them.
    {
        // Generate a stable numeric ID from a device name using djb2 hash, clamped to 5 digits.
        auto makeStableId = [](const std::wstring& name) -> std::wstring
        {
            unsigned long hash = 5381;
            for (wchar_t c : name)
                hash = ((hash << 5) + hash) + (unsigned long)c;
            // Keep in range 10000-99999 for a plausible 5-digit Hauptwerk ID.
            unsigned long id = 10000 + (hash % 90000);
            return std::to_wstring(id);
        };

        // Virtual port names: both pairs must be injected so Hauptwerk does not
        // prompt the user about "new devices" on first startup.
        // Pair 1: AhlbornBridge Virtual Port / (B)  — bridge ↔ Hauptwerk input
        // Pair 2: Hauptwerk Virtual (A) / (B)        — Hauptwerk output monitor
        // Pair 3: Display Port (A) / (B)             — Hauptwerk hardware-display SysEx
        struct VirtualPort { std::wstring name; std::wstring typ; std::vector<SeenDevice>* list; };
        std::vector<VirtualPort> toCheck = {
            { L"AhlbornBridge Virtual Port",     L"2", &seenInputs  },
            { L"AhlbornBridge Virtual Port",     L"3", &seenOutputs },
            { L"AhlbornBridge Virtual Port (B)", L"2", &seenInputs  },
            { L"AhlbornBridge Virtual Port (B)", L"3", &seenOutputs },
            { L"Hauptwerk Virtual (A)",           L"2", &seenInputs  },
            { L"Hauptwerk Virtual (A)",           L"3", &seenOutputs },
            { L"Hauptwerk Virtual (B)",           L"2", &seenInputs  },
            { L"Hauptwerk Virtual (B)",           L"3", &seenOutputs },
            { L"Display Port (A)",                L"2", &seenInputs  },
            { L"Display Port (A)",                L"3", &seenOutputs },
            { L"Display Port (B)",                L"2", &seenInputs  },
            { L"Display Port (B)",                L"3", &seenOutputs },
        };

        const std::wstring kPSD = L"<ObjectList ObjectType=\"PreviouslySeenDevice\">";
        size_t psdPos = hwXml.find(kPSD);

        for (auto& vp : toCheck)
        {
            bool found = false;
            for (const auto& dev : *vp.list)
                if (dev.name == vp.name) { found = true; break; }

            if (!found)
            {
                std::wstring id = makeStableId(vp.name + vp.typ);
                std::wstring newNode = L"\r\n<o><typ>" + vp.typ + L"</typ><id>" + id + L"</id><nam>" + vp.name + L"</nam></o>";
                vp.list->push_back({ id, vp.name });

                // Inject into the PreviouslySeenDevice section in the XML.
                if (psdPos != std::wstring::npos)
                {
                    size_t insertAt = psdPos + kPSD.size();
                    hwXml.insert(insertAt, newNode);
                    // Recalculate psdPos since we modified the string.
                    psdPos = hwXml.find(kPSD);
                }
                printf("[WriteHauptwerkMidiConfig] Injected virtual port into PreviouslySeenDevice: '%S' (typ=%S id=%S)\n",
                       vp.name.c_str(), vp.typ.c_str(), id.c_str());
            }
        }
    }

    auto extractSectionPortNames = [&](const std::wstring& objectType) -> std::vector<std::wstring>
    {
        std::vector<std::wstring> names;
        const std::wstring kOpen = L"<ObjectList ObjectType=\"" + objectType + L"\">";
        size_t secStart = hwXml.find(kOpen);
        if (secStart == std::wstring::npos)
            return names;

        size_t contentStart = secStart + kOpen.size();
        size_t nextOL = hwXml.find(L"<ObjectList", contentStart);
        size_t closeOL = hwXml.find(L"</ObjectList>", contentStart);
        size_t contentEnd;
        if (closeOL != std::wstring::npos && (nextOL == std::wstring::npos || closeOL < nextOL))
            contentEnd = closeOL;
        else if (nextOL != std::wstring::npos)
            contentEnd = nextOL;
        else
            contentEnd = hwXml.size();

        std::wstring section = hwXml.substr(contentStart, contentEnd - contentStart);
        size_t pos = 0;
        while (pos < section.size())
        {
            size_t oStart = section.find(L"<o>", pos);
            if (oStart == std::wstring::npos) break;
            size_t oEnd = section.find(L"</o>", oStart);
            if (oEnd == std::wstring::npos) break;

            std::wstring node = section.substr(oStart + 3, oEnd - oStart - 3);
            std::wstring name;
            TryGetTagStringValue(node, L"<nam>", L"</nam>", name);
            if (!name.empty())
                names.push_back(name);

            pos = oEnd + 4;
        }

        return names;
    };

    // --- Build new <o> node lists ---
    // EnabledMIDIInputPort  → always "AhlbornBridge Virtual Port (B)" (typ=2 in PreviouslySeenDevice)
    // EnabledMIDIOutputPort → preserve the original physical output from first install,
    //                         then append any newly assigned output devices (typ=3 in PreviouslySeenDevice)
    auto buildNode = [](const std::wstring& name, const std::vector<SeenDevice>& seen) -> std::wstring
    {
        std::wstring id;
        for (const auto& dev : seen)
        {
            if (dev.name == name)
            {
                id = dev.id;
                printf("[WriteHauptwerkMidiConfig] Matched: '%S' id=%S\n",
                       dev.name.c_str(), dev.id.c_str());
                break;
            }
        }
        if (id.empty())
            printf("[WriteHauptwerkMidiConfig] Not in PreviouslySeenDevice, writing with empty id: '%S'\n",
                   name.c_str());
        return L"\r\n<o><id>" + id + L"</id><nam>" + name + L"</nam></o>";
    };

    // Fixed input port for Hauptwerk: AhlbornBridge Virtual Port (B)
    const std::wstring kHWInput = L"AhlbornBridge Virtual Port (B)";
    std::wstring newInputNodes = buildNode(kHWInput, seenInputs);

    // Fixed output port for Hauptwerk: "Hauptwerk Virtual (A)" (A-side of the new loopback).
    // The bridge monitors the B-side ("Hauptwerk Virtual (B)") and mirrors messages
    // to the physical console output.  Any AhlbornBridge virtual ports are excluded.
    const std::wstring kHWOutput = L"Hauptwerk Virtual (A)";
    // Fixed hardware-display output: Hauptwerk sends its status SysEx to
    // "Display Port (A)" and the bridge reads it on "Display Port (B)"
    // (Stream Deck feedback). Its id is also written to <staoupt> below.
    const std::wstring kDisplayOutput = L"Display Port (A)";

    auto currentEnabledOutputs = extractSectionPortNames(L"EnabledMIDIOutputPort");
    std::vector<std::wstring> mergedOutputs;

    auto appendUniqueOutput = [&](const std::wstring& name)
    {
        if (name.empty())
            return;
        // Exclude the bridge's own virtual ports from Hauptwerk's output list.
        if (name.find(L"AhlbornBridge") != std::wstring::npos)
            return;
        // Exclude the physical console device — Hauptwerk must NOT output there
        // directly; the bridge mirrors Hauptwerk Virtual (B) to it instead.
        if (!s_cachedFixedHauptwerkOutput.empty() && name == s_cachedFixedHauptwerkOutput)
            return;
        // Exclude the fixed virtual ports themselves from the appended user outputs.
        if (name == L"Hauptwerk Virtual (A)" || name == L"Hauptwerk Virtual (B)"
            || name == L"Display Port (A)" || name == L"Display Port (B)")
            return;
        if (std::find(mergedOutputs.begin(), mergedOutputs.end(), name) != mergedOutputs.end())
            return;
        mergedOutputs.push_back(name);
    };

    // Always include the Hauptwerk Virtual (A) port as the primary output
    // and Display Port (A) as the second one.
    // Push directly — appendUniqueOutput filters out these names
    // to prevent duplicates from user-assigned lists, so we bypass it here.
    mergedOutputs.push_back(kHWOutput);
    mergedOutputs.push_back(kDisplayOutput);
    printf("[WriteHauptwerkMidiConfig] Hauptwerk outputs set to virtual ports: '%S', '%S'\n",
           kHWOutput.c_str(), kDisplayOutput.c_str());

    // Also preserve any additional user-assigned outputs (from the UI config),
    // but do NOT add back the old physical device automatically.
    for (const auto& name : outputNames)
        appendUniqueOutput(name);

    std::wstring newOutputNodes;
    for (const auto& name : mergedOutputs)
        newOutputNodes += buildNode(name, seenOutputs);

    // --- Replace EnabledMIDIInputPort section content ---
    auto replaceSection = [&](std::wstring& xml, const std::wstring& objectType,
                              const std::wstring& newNodes) -> bool
    {
        const std::wstring kOpen = L"<ObjectList ObjectType=\"" + objectType + L"\">";
        size_t secStart = xml.find(kOpen);
        if (secStart == std::wstring::npos)
        {
            printf("[WriteHauptwerkMidiConfig] Section '%S' not found.\n", objectType.c_str());
            return false;
        }
        size_t contentStart = secStart + kOpen.size();
        // Content ends at next <ObjectList (or </ObjectList> if present)
        size_t nextOL = xml.find(L"<ObjectList", contentStart);
        // Also check for </ObjectList>
        size_t closeOL = xml.find(L"</ObjectList>", contentStart);
        size_t contentEnd;
        if (closeOL != std::wstring::npos && (nextOL == std::wstring::npos || closeOL < nextOL))
            contentEnd = closeOL;
        else if (nextOL != std::wstring::npos)
            contentEnd = nextOL;
        else
            contentEnd = xml.size();

        // Count existing <o> nodes being removed
        std::wstring oldContent = xml.substr(contentStart, contentEnd - contentStart);
        int oldCount = 0;
        size_t p = 0;
        while ((p = oldContent.find(L"<o>", p)) != std::wstring::npos) { ++oldCount; p += 3; }

        // Count new <o> nodes being written
        int newCount = 0;
        p = 0;
        while ((p = newNodes.find(L"<o>", p)) != std::wstring::npos) { ++newCount; p += 3; }

        printf("[WriteHauptwerkMidiConfig] Section '%S': removed %d old port(s), writing %d new port(s).\n",
               objectType.c_str(), oldCount, newCount);

        xml = xml.substr(0, contentStart) + newNodes + L"\r\n" + xml.substr(contentEnd);
        return true;
    };

    if (!replaceSection(hwXml, L"EnabledMIDIInputPort",  newInputNodes))
        printf("[WriteHauptwerkMidiConfig] Warning: EnabledMIDIInputPort not replaced.\n");
    if (!replaceSection(hwXml, L"EnabledMIDIOutputPort", newOutputNodes))
        printf("[WriteHauptwerkMidiConfig] Warning: EnabledMIDIOutputPort not replaced.\n");

    // --- Hauptwerk hardware-display MIDI output (<staoupt>) = Display Port (A) id ---
    {
        std::wstring displayId;
        for (const auto& dev : seenOutputs)
        {
            if (dev.name == kDisplayOutput)
            {
                displayId = dev.id;
                break;
            }
        }

        const std::wstring kOpen = L"<staoupt>";
        const std::wstring kClose = L"</staoupt>";
        size_t tagStart = hwXml.find(kOpen);
        size_t valueStart = (tagStart == std::wstring::npos) ? std::wstring::npos : tagStart + kOpen.size();
        size_t valueEnd = (valueStart == std::wstring::npos) ? std::wstring::npos : hwXml.find(kClose, valueStart);
        if (displayId.empty())
            printf("[WriteHauptwerkMidiConfig] Warning: '%S' id not found, <staoupt> not updated.\n", kDisplayOutput.c_str());
        else if (valueEnd == std::wstring::npos)
            printf("[WriteHauptwerkMidiConfig] Warning: <staoupt> not found in config.\n");
        else
        {
            hwXml.replace(valueStart, valueEnd - valueStart, displayId);
            printf("[WriteHauptwerkMidiConfig] <staoupt> set to '%S' id=%S\n", kDisplayOutput.c_str(), displayId.c_str());
        }
    }

    // --- Write back as UTF-8 ---
    int utf8Size = WideCharToMultiByte(CP_UTF8, 0, hwXml.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (utf8Size <= 0)
    {
        printf("[WriteHauptwerkMidiConfig] UTF-8 conversion failed.\n");
        return false;
    }
    std::string utf8(utf8Size - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, hwXml.c_str(), -1, utf8.data(), utf8Size, nullptr, nullptr);

    HANDLE fh = CreateFileW(configPath.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE)
    {
        printf("[WriteHauptwerkMidiConfig] Cannot write config (error %lu).\n", GetLastError());
        return false;
    }
    DWORD written = 0;
    BOOL ok = WriteFile(fh, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    CloseHandle(fh);
    printf("[WriteHauptwerkMidiConfig] Written %lu bytes to %S\n", written, configPath.c_str());
    bool success = ok != FALSE && written == utf8.size();
    if (success)
        RefreshSettingsFile();
    return success;
}

bool WriteHauptwerkAudioConfig()
{
    // Resolve config file path
    std::wstring userDataRoot = s_rootHauptwerkUserData;
    if (userDataRoot.empty())
    {
        std::wstring xml;
        if (TryReadSettingsXml(xml))
        {
            std::wstring opts;
            if (TryGetSection(xml, L"Options", opts))
                TryGetTagStringValue(opts, L"<RootFolder_HauptwerkUserData>",
                                     L"</RootFolder_HauptwerkUserData>", userDataRoot);
        }
    }
    if (userDataRoot.empty())
    {
        printf("[WriteHauptwerkAudioConfig] RootFolder_HauptwerkUserData not configured.\n");
        return false;
    }
    if (!userDataRoot.empty() && (userDataRoot.back() == L'\\' || userDataRoot.back() == L'/'))
        userDataRoot.pop_back();

    std::wstring configPath = userDataRoot + L"\\Config0-GeneralSettings\\Config.Config_Hauptwerk_xml";

    std::wstring hwXml = ReadFileToWString(configPath);
    if (hwXml.empty())
    {
        printf("[WriteHauptwerkAudioConfig] Cannot read config: %S\n", configPath.c_str());
        return false;
    }

    // Fixed content for AudioOutputSystem
    const std::wstring kAudioSystemNodes =
        L"\r\n<o><id>1</id><nam>Close</nam></o>"
        L"\r\n<o><id>2</id><nam>Organist</nam></o>"
        L"\r\n<o><id>3</id><nam>Diffuse</nam></o>"
        L"\r\n<o><id>4</id><nam>Rear Surround</nam></o>"
        L"\r\n<o><id>5</id><nam>Rear</nam></o>"
        L"\r\n<o><id>6</id><nam>MultiChannels</nam></o>";

    // Read all audio output devices from AudioOutputDevice section;
    // also identify the first ASIO: device to use as <dev> in AudioOutputUnit.
    std::wstring asioDevId, asioDevName;
    {
        const std::wstring kDevOpen = L"<ObjectList ObjectType=\"AudioOutputDevice\">";
        size_t devSecStart = hwXml.find(kDevOpen);
        if (devSecStart != std::wstring::npos)
        {
            size_t contentStart = devSecStart + kDevOpen.size();
            size_t nextOL  = hwXml.find(L"<ObjectList", contentStart);
            size_t closeOL = hwXml.find(L"</ObjectList>", contentStart);
            size_t contentEnd;
            if (closeOL != std::wstring::npos && (nextOL == std::wstring::npos || closeOL < nextOL))
                contentEnd = closeOL;
            else if (nextOL != std::wstring::npos)
                contentEnd = nextOL;
            else
                contentEnd = hwXml.size();

            std::wstring devSection = hwXml.substr(contentStart, contentEnd - contentStart);
            std::wstring allDevFragment; // will be stored in s_cachedAudioDevices
            size_t pos = 0;
            while (pos < devSection.size())
            {
                size_t oStart = devSection.find(L"<o>", pos);
                if (oStart == std::wstring::npos) break;
                size_t oEnd = devSection.find(L"</o>", oStart);
                if (oEnd == std::wstring::npos) break;
                std::wstring node = devSection.substr(oStart + 3, oEnd - oStart - 3);
                std::wstring nam, id;
                TryGetTagStringValue(node, L"<nam>", L"</nam>", nam);
                TryGetTagStringValue(node, L"<id>",  L"</id>",  id);

                if (!id.empty() && !nam.empty())
                {
                    allDevFragment += L"      <Device id=\"" + id + L"\">" + nam + L"</Device>\r\n";
                    printf("[WriteHauptwerkAudioConfig] AudioOutputDevice: id=%S nam=%S\n",
                           id.c_str(), nam.c_str());

                    // First ASIO: device becomes the <dev> for AudioOutputUnit
                    if (asioDevId.empty() && nam.compare(0, 5, L"ASIO:") == 0)
                    {
                        asioDevId   = id;
                        asioDevName = nam;
                        printf("[WriteHauptwerkAudioConfig] Selected ASIO device: id=%S nam=%S\n",
                               id.c_str(), nam.c_str());
                    }
                }
                pos = oEnd + 4;
            }

            // Update cache
            s_cachedAudioDevices  = allDevFragment;
            s_cachedAsioDevId     = asioDevId;
            s_cachedAsioDevName   = asioDevName;
            s_audioSettingsLoaded = true;
            s_installedOrgansLoaded = false;
        }
        if (asioDevId.empty())
            printf("[WriteHauptwerkAudioConfig] Warning: no ASIO device found in AudioOutputDevice, <dev> will be empty.\n");
    }

    // Helper: build a single AudioOutputUnit <dev> tag with the resolved id
    auto devTag = [&]() -> std::wstring { return L"<dev>" + asioDevId + L"</dev>"; };

    // Fixed content for AudioOutputUnit
    std::wstring kAudioUnitNodes;
    kAudioUnitNodes +=
        L"\r\n<o><id>1</id>"  + devTag() + L"<typ>2</typ><ch1dvch>1</ch1dvch><ch2dvch>2</ch2dvch><bufsz>32</bufsz><recfmt>2</recfmt><nam>10). FRONT </nam></o>";
    kAudioUnitNodes +=
        L"\r\n<o><id>2</id>"  + devTag() + L"<typ>2</typ><ch1dvch>3</ch1dvch><ch2dvch>4</ch2dvch><bufsz>32</bufsz><recfmt>2</recfmt><nam>11). SIDE</nam></o>";
    kAudioUnitNodes +=
        L"\r\n<o><id>3</id>"  + devTag() + L"<typ>2</typ><ch1dvch>7</ch1dvch><ch2dvch>8</ch2dvch><bufsz>32</bufsz><recfmt>2</recfmt><nam>13). REAR</nam></o>";
    kAudioUnitNodes +=
        L"\r\n<o><id>4</id>"  + devTag() + L"<bufsz>32</bufsz><recfmt>2</recfmt><grp>1</grp><ax1out>1</ax1out><nam>A). Close</nam></o>";
    kAudioUnitNodes +=
        L"\r\n<o><id>5</id>"  + devTag() + L"<bufsz>32</bufsz><recfmt>2</recfmt><grp>2</grp><ax1out>1</ax1out><nam>B). Organist</nam></o>";
    kAudioUnitNodes +=
        L"\r\n<o><id>6</id>"  + devTag() + L"<bufsz>32</bufsz><recfmt>2</recfmt><grp>3</grp><ax1out>2</ax1out><nam>C). Diffuse</nam></o>";
    kAudioUnitNodes +=
        L"\r\n<o><id>7</id>"  + devTag() + L"<bufsz>32</bufsz><recfmt>2</recfmt><grp>4</grp><ax1out>2</ax1out><nam>D). Rear Surround</nam></o>";
    kAudioUnitNodes +=
        L"\r\n<o><id>8</id>"  + devTag() + L"<bufsz>32</bufsz><recfmt>2</recfmt><grp>5</grp><ax1out>3</ax1out><nam>E). Rear</nam></o>";
    kAudioUnitNodes +=
        L"\r\n<o><id>9</id>"  + devTag() + L"<typ>2</typ><ch1dvch>5</ch1dvch><ch2dvch>6</ch2dvch><bufsz>32</bufsz><recfmt>2</recfmt><nam>12). REAR SURROUND</nam></o>";
    kAudioUnitNodes +=
        L"\r\n<o><id>10</id>" + devTag() + L"<bufsz>32</bufsz><recfmt>2</recfmt><grp>6</grp><ax1out>1</ax1out><ax2out>2</ax2out><ax3out>9</ax3out><ax4out>3</ax4out><nam>F). MultiChannels</nam></o>";

    // Helper: clear all <o> children inside an ObjectList section and replace with newNodes
    auto replaceAudioSection = [&](std::wstring& xml, const std::wstring& objectType,
                                   const std::wstring& newNodes) -> bool
    {
        const std::wstring kOpen = L"<ObjectList ObjectType=\"" + objectType + L"\">";
        size_t secStart = xml.find(kOpen);
        if (secStart == std::wstring::npos)
        {
            printf("[WriteHauptwerkAudioConfig] Section '%S' not found.\n", objectType.c_str());
            return false;
        }
        size_t contentStart = secStart + kOpen.size();
        size_t nextOL  = xml.find(L"<ObjectList", contentStart);
        size_t closeOL = xml.find(L"</ObjectList>", contentStart);
        size_t contentEnd;
        if (closeOL != std::wstring::npos && (nextOL == std::wstring::npos || closeOL < nextOL))
            contentEnd = closeOL;
        else if (nextOL != std::wstring::npos)
            contentEnd = nextOL;
        else
            contentEnd = xml.size();

        int oldCount = 0;
        size_t p = contentStart;
        while ((p = xml.find(L"<o>", p)) != std::wstring::npos && p < contentEnd) { ++oldCount; p += 3; }

        int newCount = 0;
        p = 0;
        while ((p = newNodes.find(L"<o>", p)) != std::wstring::npos) { ++newCount; p += 3; }

        printf("[WriteHauptwerkAudioConfig] Section '%S': removed %d old node(s), writing %d new node(s).\n",
               objectType.c_str(), oldCount, newCount);

        xml = xml.substr(0, contentStart) + newNodes + L"\r\n" + xml.substr(contentEnd);
        return true;
    };

    if (!replaceAudioSection(hwXml, L"AudioOutputSystem", kAudioSystemNodes))
        printf("[WriteHauptwerkAudioConfig] Warning: AudioOutputSystem not replaced.\n");
    if (!replaceAudioSection(hwXml, L"AudioOutputUnit", kAudioUnitNodes))
        printf("[WriteHauptwerkAudioConfig] Warning: AudioOutputUnit not replaced.\n");

    // Write back as UTF-8
    int utf8Size = WideCharToMultiByte(CP_UTF8, 0, hwXml.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (utf8Size <= 0)
    {
        printf("[WriteHauptwerkAudioConfig] UTF-8 conversion failed.\n");
        return false;
    }
    std::string utf8(utf8Size - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, hwXml.c_str(), -1, utf8.data(), utf8Size, nullptr, nullptr);

    HANDLE fh = CreateFileW(configPath.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE)
    {
        printf("[WriteHauptwerkAudioConfig] Cannot write config (error %lu).\n", GetLastError());
        return false;
    }
    DWORD written = 0;
    BOOL ok = WriteFile(fh, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    CloseHandle(fh);
    printf("[WriteHauptwerkAudioConfig] Written %lu bytes to %S\n", written, configPath.c_str());
    bool success = ok != FALSE && written == static_cast<DWORD>(utf8.size());
    if (success)
        RefreshSettingsFile(); // persist <Audio> section to Settings.xml
    return success;
}

bool SaveSelectedDeviceId(UINT deviceId)
{
    std::wstring input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(GetMidiInputDeviceName(deviceId), input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool SaveSelectedOutputDeviceId(UINT deviceId)
{
    std::wstring inputName, input2Name, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, GetMidiOutputDeviceName(deviceId), output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool SaveMidiRouterEnabled(bool enabled)
{
    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, enabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool SaveCloseSettingsOnDisconnect(bool enabled)
{
    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, enabled, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool LoadSelectedDeviceId(UINT& deviceId)
{
    // "First launch" detection: we consider the app configured if at least
    // one MIDI input device is assigned in <AssignedMidiInputs>.
    EnsureAssignedDevicesLoaded();
    if (s_assignedInputNames.empty())
        return false;

    // Return the system device index of the first assigned input, if found.
    return FindMidiInputDeviceIndex(s_assignedInputNames[0], deviceId);
}

bool SaveSelectedInput2DeviceId(UINT deviceId)
{
    std::wstring inputName, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, GetMidiInputDeviceName(deviceId), outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool LoadSelectedInput2DeviceId(UINT& deviceId)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;

    std::wstring midiSection;
    if (!TryGetSection(xml, L"Midi", midiSection))
        return false;

    std::wstring devicesSection;
    if (!TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        return false;

    std::wstring name;
    if (!TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", name))
        return false;

    return FindMidiInputDeviceIndex(name, deviceId);
}

bool LoadSelectedOutputDeviceId(UINT& deviceId)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;

    std::wstring midiSection;
    if (!TryGetSection(xml, L"Midi", midiSection))
        return false;

    std::wstring devicesSection;
    if (!TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        return false;

    std::wstring name;
    if (!TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", name))
        return false;

    return FindMidiOutputDeviceIndex(name, deviceId);
}

bool LoadMidiRouterEnabled(bool& enabled)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
    {
        return false;
    }

    UINT value = 0;
    // Require the <Midi> section, then <MidiOptions> inside it.
    std::wstring midiSection;
    if (!TryGetSection(xml, L"Midi", midiSection))
    {
        return false;
    }

    std::wstring midiOptions;
    if (!TryGetSection(midiSection, L"MidiOptions", midiOptions))
    {
        // fallback: old schema had <MidiRouterEnabled> directly under <Midi>
        midiOptions = midiSection;
    }

    if (!TryGetTagValue(midiOptions, L"<MidiRouterEnabled>", L"</MidiRouterEnabled>", value))
    {
        return false;
    }

    enabled = value != 0;
    return true;
}

bool LoadBidulePath(std::wstring& path)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;

    std::wstring optionsSection;
    if (!TryGetSection(xml, L"Options", optionsSection))
        return false;

    if (!TryGetTagStringValue(optionsSection, L"<BidulePath>", L"</BidulePath>", path))
    {
        path.clear();
        return true;
    }

    s_cachedBidulePath = path;
    return true;
}

std::wstring GetRankOptionsDialogTitle()
{
    // Title of the Hauptwerk dialog that appears when the user chooses to load an
    // organ while adjusting rank/audio/memory options. When this dialog is shown,
    // the active cache has not yet been overwritten, so it is the right moment to
    // preserve the current cache as a preset. The title is language dependent, so
    // it can be overridden in Settings.xml (Options/RankOptionsDialogTitle).
    const std::wstring kDefault = L"Rank Audio/Memory Options and Routing";

    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return kDefault;

    std::wstring optionsSection;
    if (!TryGetSection(xml, L"Options", optionsSection))
        return kDefault;

    std::wstring title;
    if (!TryGetTagStringValue(optionsSection, L"<RankOptionsDialogTitle>", L"</RankOptionsDialogTitle>", title) ||
        title.empty())
    {
        return kDefault;
    }

    return title;
}

bool SaveBidulePath(const std::wstring& path)
{
    s_cachedBidulePath = path;

    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool LoadBiduleCloseOnUnload(bool& enabled)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;

    std::wstring optionsSection;
    if (!TryGetSection(xml, L"Options", optionsSection))
        return false;

    UINT value = 1;
    if (!TryGetTagValue(optionsSection, L"<BiduleCloseOnUnload>", L"</BiduleCloseOnUnload>", value))
    {
        enabled = true;
        return true;
    }

    enabled = value != 0;
    s_cachedBiduleCloseOnUnload = enabled;
    return true;
}

bool SaveBiduleCloseOnUnload(bool enabled)
{
    s_cachedBiduleCloseOnUnload = enabled;

    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool LoadBiduleHideHauptwerkOnAltiverbUi(bool& enabled)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;

    std::wstring optionsSection;
    if (!TryGetSection(xml, L"Options", optionsSection))
        return false;

    UINT value = 1;
    if (!TryGetTagValue(optionsSection, L"<BiduleHideHauptwerkOnAltiverbUi>", L"</BiduleHideHauptwerkOnAltiverbUi>", value))
    {
        enabled = true;
        return true;
    }

    enabled = value != 0;
    s_cachedBiduleHideHauptwerkOnAltiverbUi = enabled;
    return true;
}

bool SaveBiduleHideHauptwerkOnAltiverbUi(bool enabled)
{
    s_cachedBiduleHideHauptwerkOnAltiverbUi = enabled;

    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

// ---- Bidule OSC/UDP port configuration ----------------------------------
// Rewrites Settings.xml preserving the MIDI device section, like the other
// Bidule toggles above. Called after any of the port caches changes.
static bool PersistBiduleOptionsToDisk()
{
    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

void LoadBiduleOscPorts()
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return;

    std::wstring optionsSection;
    if (!TryGetSection(xml, L"Options", optionsSection))
        return;

    UINT value = 0;
    if (TryGetTagValue(optionsSection, L"<BiduleDspPortEnabled>", L"</BiduleDspPortEnabled>", value))
        s_cachedBiduleDspPortEnabled = value != 0;
    if (TryGetTagValue(optionsSection, L"<BiduleDspPort>", L"</BiduleDspPort>", value) && value > 0 && value <= 65535)
        s_cachedBiduleDspPort = static_cast<int>(value);
    if (TryGetTagValue(optionsSection, L"<BiduleLevelPortEnabled>", L"</BiduleLevelPortEnabled>", value))
        s_cachedBiduleLevelPortEnabled = value != 0;
    if (TryGetTagValue(optionsSection, L"<BiduleLevelPort>", L"</BiduleLevelPort>", value) && value > 0 && value <= 65535)
        s_cachedBiduleLevelPort = static_cast<int>(value);
    if (TryGetTagValue(optionsSection, L"<BiduleOscOutEnabled>", L"</BiduleOscOutEnabled>", value))
        s_cachedBiduleOscOutEnabled = value != 0;
    if (TryGetTagValue(optionsSection, L"<BiduleOscOutPort>", L"</BiduleOscOutPort>", value) && value > 0 && value <= 65535)
        s_cachedBiduleOscOutPort = static_cast<int>(value);
}

bool IsBiduleDspPortEnabled()   { return s_cachedBiduleDspPortEnabled; }
int  GetBiduleDspPort()         { return s_cachedBiduleDspPort; }
bool IsBiduleLevelPortEnabled() { return s_cachedBiduleLevelPortEnabled; }
int  GetBiduleLevelPort()       { return s_cachedBiduleLevelPort; }
bool IsBiduleOscOutEnabled()    { return s_cachedBiduleOscOutEnabled; }
int  GetBiduleOscOutPort()      { return s_cachedBiduleOscOutPort; }

bool SaveBiduleOscPorts(bool dspEnabled, int dspPort,
                        bool levelEnabled, int levelPort,
                        bool oscOutEnabled, int oscOutPort)
{
    if (dspPort    > 0 && dspPort    <= 65535) s_cachedBiduleDspPort    = dspPort;
    if (levelPort  > 0 && levelPort  <= 65535) s_cachedBiduleLevelPort  = levelPort;
    if (oscOutPort > 0 && oscOutPort <= 65535) s_cachedBiduleOscOutPort = oscOutPort;
    s_cachedBiduleDspPortEnabled   = dspEnabled;
    s_cachedBiduleLevelPortEnabled = levelEnabled;
    s_cachedBiduleOscOutEnabled    = oscOutEnabled;
    return PersistBiduleOptionsToDisk();
}

bool LoadAutoAssignSwitchOutputs(bool& enabled)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;

    std::wstring optionsSection;
    if (!TryGetSection(xml, L"Options", optionsSection))
        return false;

    UINT value = 1;
    if (!TryGetTagValue(optionsSection, L"<AutoAssignSwitchOutputs>", L"</AutoAssignSwitchOutputs>", value))
    {
        enabled = true;
        return true;
    }

    enabled = value != 0;
    s_cachedAutoAssignSwitchOutputs = enabled;
    s_optionTogglesLoaded = true;
    return true;
}

bool SaveAutoAssignSwitchOutputs(bool enabled)
{
    s_cachedAutoAssignSwitchOutputs = enabled;
    s_optionTogglesLoaded = true;

    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool LoadRestoreOrganSwitchStates(bool& enabled)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;

    std::wstring optionsSection;
    if (!TryGetSection(xml, L"Options", optionsSection))
        return false;

    UINT value = 1;
    if (!TryGetTagValue(optionsSection, L"<RestoreOrganSwitchStatesOnLoad>", L"</RestoreOrganSwitchStatesOnLoad>", value))
    {
        enabled = true;
        return true;
    }

    enabled = value != 0;
    s_cachedRestoreOrganSwitchStates = enabled;
    return true;
}

bool SaveRestoreOrganSwitchStates(bool enabled)
{
    s_cachedRestoreOrganSwitchStates = enabled;
    s_optionTogglesLoaded = true;

    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool LoadStreamDeckAppAutoStart(bool& enabled)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;

    std::wstring optionsSection;
    if (!TryGetSection(xml, L"Options", optionsSection))
        return false;

    UINT value = 1;
    if (!TryGetTagValue(optionsSection, L"<StreamDeckAppAutoStart>", L"</StreamDeckAppAutoStart>", value))
    {
        enabled = true;
        return true;
    }

    enabled = value != 0;
    s_cachedStreamDeckAppAutoStart = enabled;
    s_optionTogglesLoaded = true;
    return true;
}

bool SaveStreamDeckAppAutoStart(bool enabled)
{
    s_cachedStreamDeckAppAutoStart = enabled;
    s_optionTogglesLoaded = true;

    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool LoadHideHauptwerkOnConsolePowerOn(bool& enabled)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;

    std::wstring optionsSection;
    if (!TryGetSection(xml, L"Options", optionsSection))
        return false;

    UINT value = 1;
    if (!TryGetTagValue(optionsSection, L"<HideHauptwerkOnConsolePowerOn>", L"</HideHauptwerkOnConsolePowerOn>", value))
    {
        enabled = true;
        return true;
    }

    enabled = value != 0;
    s_cachedHideHauptwerkOnConsolePowerOn = enabled;
    s_optionTogglesLoaded = true;
    return true;
}

bool SaveHideHauptwerkOnConsolePowerOn(bool enabled)
{
    s_cachedHideHauptwerkOnConsolePowerOn = enabled;
    s_optionTogglesLoaded = true;

    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool LoadCloseSettingsOnDisconnect(bool& enabled)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
    {
        return false;
    }

    UINT value = 0;
    // Require the <Options> section and the <CloseSettingsOnDisconnect> tag inside it.
    std::wstring optionsSection;
    if (!TryGetSection(xml, L"Options", optionsSection))
    {
        return false;
    }

    if (!TryGetTagValue(optionsSection, L"<CloseSettingsOnDisconnect>", L"</CloseSettingsOnDisconnect>", value))
    {
        return false;
    }

    enabled = value != 0;
    return true;
}

bool LoadShowDebugConsole(bool& enabled)
{
    // Not configured yet (first install / empty Settings.xml): console hidden.
    // Callers that rewrite Settings.xml then persist 0 instead of their own default.
    enabled = false;

    std::wstring xml;
    if (!TryReadSettingsXml(xml))
    {
        return false;
    }

    UINT value = 0;
    std::wstring optionsSection;
    if (!TryGetSection(xml, L"Options", optionsSection))
    {
        return false;
    }

    if (!TryGetTagValue(optionsSection, L"<ShowDebugConsole>", L"</ShowDebugConsole>", value))
    {
        return false;
    }

    enabled = value != 0;
    return true;
}

bool SaveShowDebugConsole(bool enabled)
{
    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, enabled, checkForUpdateOnStart, devEnabled);
}

bool LoadCheckForUpdateOnStart(bool& enabled)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;

    std::wstring optionsSection;
    if (!TryGetSection(xml, L"Options", optionsSection))
        return false;

    UINT value = 1;
    if (!TryGetTagValue(optionsSection, L"<CheckForUpdateOnStart>", L"</CheckForUpdateOnStart>", value))
    {
        enabled = true;
        return true;
    }

    enabled = value != 0;
    return true;
}

bool SaveCheckForUpdateOnStart(bool enabled)
{
    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, enabled, devEnabled);
}

bool LoadLastSeenAppVersion(std::wstring& version)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;

    std::wstring optionsSection;
    if (!TryGetSection(xml, L"Options", optionsSection))
        return false;

    if (!TryGetTagStringValue(optionsSection, L"<LastSeenAppVersion>", L"</LastSeenAppVersion>", version))
    {
        version.clear();
        return true;
    }

    return true;
}

bool SaveLastSeenAppVersion(const std::wstring& version)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;

    const std::wstring openTag = L"<LastSeenAppVersion>";
    const std::wstring closeTag = L"</LastSeenAppVersion>";
    const std::wstring replacement = openTag + version + closeTag;

    size_t start = xml.find(openTag);
    if (start != std::wstring::npos)
    {
        size_t end = xml.find(closeTag, start + openTag.size());
        if (end == std::wstring::npos)
            return false;
        end += closeTag.size();
        xml.replace(start, end - start, replacement);
    }
    else
    {
        const std::wstring optionsClose = L"</Options>";
        size_t optionsPos = xml.find(optionsClose);
        if (optionsPos == std::wstring::npos)
            return false;

        std::wstring insertion = L"    " + replacement + L"\r\n";
        xml.insert(optionsPos, insertion);
    }

    int utf8Size = WideCharToMultiByte(CP_UTF8, 0, xml.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (utf8Size <= 0)
        return false;

    std::string utf8(utf8Size - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, xml.c_str(), -1, utf8.data(), utf8Size, nullptr, nullptr);

    std::wstring settingsFile = GetSettingsFilePath();
    HANDLE fileHandle = CreateFileW(settingsFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fileHandle == INVALID_HANDLE_VALUE)
        return false;

    DWORD bytesWritten = 0;
    BOOL ok = WriteFile(fileHandle, utf8.data(), static_cast<DWORD>(utf8.size()), &bytesWritten, nullptr);
    CloseHandle(fileHandle);

    return ok != FALSE && bytesWritten == static_cast<DWORD>(utf8.size());
}

// Reads CHANGELOG.md from the app directory and extracts the bullet points
// for the given version (e.g. "1.0.109"). Returns an empty string if not found.
std::wstring LoadChangelogForVersion(const std::wstring& version)
{
    // Build path: <exeDir>\CHANGELOG.md
    wchar_t exePath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    wchar_t* lastSlash = wcsrchr(exePath, L'\\');
    if (!lastSlash) return {};
    *lastSlash = L'\0';
    std::wstring changelogPath = std::wstring(exePath) + L"\\CHANGELOG.md";

    HANDLE hFile = CreateFileW(changelogPath.c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE)
        return {};

    DWORD fileSize = GetFileSize(hFile, nullptr);
    if (fileSize == 0 || fileSize == INVALID_FILE_SIZE) { CloseHandle(hFile); return {}; }

    std::string utf8(fileSize, '\0');
    DWORD bytesRead = 0;
    ReadFile(hFile, utf8.data(), fileSize, &bytesRead, nullptr);
    CloseHandle(hFile);

    // Convert UTF-8 to wide
    int wLen = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(bytesRead), nullptr, 0);
    if (wLen <= 0) return {};
    std::wstring content(wLen, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(bytesRead), content.data(), wLen);

    // Find the section header "## <version>"
    std::wstring header = L"## " + version;
    size_t start = content.find(header);
    if (start == std::wstring::npos) return {};
    start = content.find(L'\n', start);
    if (start == std::wstring::npos) return {};
    ++start;

    // Read until next "## " section or end of file
    size_t end = content.find(L"\n## ", start);
    std::wstring section = (end == std::wstring::npos)
        ? content.substr(start)
        : content.substr(start, end - start);

    // Strip leading/trailing whitespace
    size_t first = section.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) return {};
    size_t last = section.find_last_not_of(L" \t\r\n");
    return section.substr(first, last - first + 1);
}

// UniqueOrganID of the installed organ whose Hauptwerk settings file
// (Config0-OrganSettings\OrganIDnnnnnnConfig...) was written most recently, i.e.
// the organ used last. Empty when none is found.
static std::wstring FindMostRecentlyUsedOrganId()
{
    std::wstring userDataRoot = GetConfiguredHauptwerkUserDataRoot();
    if (userDataRoot.empty())
        return {};
    if (userDataRoot.back() == L'\\' || userDataRoot.back() == L'/')
        userDataRoot.pop_back();

    std::wstring bestId;
    unsigned long long bestTime = 0;
    for (const InstalledOrganInfo& organ : LoadInstalledOrganInfos())
    {
        if (organ.uniqueOrganId.empty())
            continue;
        wchar_t fileName[64];
        swprintf_s(fileName, L"OrganID%06dConfig.OrganConfig_Hauptwerk_xml", _wtoi(organ.uniqueOrganId.c_str()));
        WIN32_FILE_ATTRIBUTE_DATA fad = {};
        if (!GetFileAttributesExW((userDataRoot + L"\\Config0-OrganSettings\\" + fileName).c_str(),
                GetFileExInfoStandard, &fad))
            continue;
        unsigned long long t = (static_cast<unsigned long long>(fad.ftLastWriteTime.dwHighDateTime) << 32)
            | fad.ftLastWriteTime.dwLowDateTime;
        if (t > bestTime)
        {
            bestTime = t;
            bestId = organ.uniqueOrganId;
        }
    }
    return bestId;
}

std::wstring GetLastLoadedOrgan()
{
    if (!s_lastLoadedOrganCacheValid)
    {
        std::wstring xml, optionsSection, value;
        if (!TryReadSettingsXml(xml))
            return s_cachedLastLoadedOrgan;   // retry on the next call
        if (TryGetSection(xml, L"Options", optionsSection)
            && TryGetTagStringValue(optionsSection, L"<LastLoadedOrgan>", L"</LastLoadedOrgan>", value))
            s_cachedLastLoadedOrgan = value;
        s_lastLoadedOrganCacheValid = true;
    }
    if (s_cachedLastLoadedOrgan.empty())
    {
        // Nothing recorded yet (first run after install/update): fall back to the
        // organ Hauptwerk used last. Persisted with the next Settings.xml write.
        std::wstring fallback = FindMostRecentlyUsedOrganId();
        if (!fallback.empty())
        {
            printf("[Settings] LastLoadedOrgan not set, using most recently used organ %S.\n", fallback.c_str());
            s_cachedLastLoadedOrgan = fallback;
        }
    }
    return s_cachedLastLoadedOrgan;
}

void SaveLastLoadedOrgan(const std::wstring& uniqueOrganId)
{
    if (uniqueOrganId.empty() || GetLastLoadedOrgan() == uniqueOrganId)
        return;
    s_cachedLastLoadedOrgan = uniqueOrganId;
    RefreshSettingsFile();
}

bool LoadActiveSensingEnabled(bool& enabled)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;

    std::wstring optionsSection;
    if (!TryGetSection(xml, L"Options", optionsSection))
        return false;

    UINT value = 0;
    if (!TryGetTagValue(optionsSection, L"<ActiveSensingEnabled>", L"</ActiveSensingEnabled>", value))
    {
        enabled = false;
        return true;
    }

    enabled = value != 0;
    return true;
}

bool SaveActiveSensingEnabled(bool enabled)
{
    g_activeSensingEnabled.store(enabled);
    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool LoadActiveSensingOutputName(std::wstring& name)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;
    std::wstring optionsSection;
    if (!TryGetSection(xml, L"Options", optionsSection))
        return false;
    return TryGetTagStringValue(optionsSection, L"<ActiveSensingOutput>", L"</ActiveSensingOutput>", name);
}

bool SaveActiveSensingOutputName(const std::wstring& name)
{
    SetActiveSensingOutputName(name);

    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

void RefreshSettingsFile()
{
    std::wstring inputName, input2Name, outputName, output2Name;
    bool routerEnabled = false;
    bool closeSettingsOnDisconnect = false;

    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }

    // --- Snapshot-based connect / disconnect detection ---
    // Build current device name lists.
    std::vector<std::wstring> curInputs, curOutputs;
    {
        UINT n = midiInGetNumDevs();
        for (UINT i = 0; i < n; ++i)
        {
            MIDIINCAPS c = {};
            if (midiInGetDevCaps(i, &c, sizeof(c)) == MMSYSERR_NOERROR)
                curInputs.emplace_back(c.szPname);
        }
    }
    {
        UINT n = midiOutGetNumDevs();
        for (UINT i = 0; i < n; ++i)
        {
            MIDIOUTCAPS c = {};
            if (midiOutGetDevCaps(i, &c, sizeof(c)) == MMSYSERR_NOERROR)
                curOutputs.emplace_back(c.szPname);
        }
    }

    static std::vector<std::wstring> s_prevInputs;
    static std::vector<std::wstring> s_prevOutputs;
    static bool s_firstRun = true;

    auto toSet = [](const std::vector<std::wstring>& v) { return std::set<std::wstring>(v.begin(), v.end()); };
    std::set<std::wstring> prevInSet  = toSet(s_prevInputs);
    std::set<std::wstring> prevOutSet = toSet(s_prevOutputs);
    std::set<std::wstring> curInSet   = toSet(curInputs);
    std::set<std::wstring> curOutSet  = toSet(curOutputs);

    // Compute added / removed
    std::vector<std::wstring> addedInputs, removedInputs, addedOutputs, removedOutputs;
    if (!s_firstRun)
    {
        for (const auto& d : curInSet)
            if (prevInSet.find(d) == prevInSet.end()) addedInputs.push_back(d);
        for (const auto& d : prevInSet)
            if (curInSet.find(d) == curInSet.end()) removedInputs.push_back(d);
        for (const auto& d : curOutSet)
            if (prevOutSet.find(d) == prevOutSet.end()) addedOutputs.push_back(d);
        for (const auto& d : prevOutSet)
            if (curOutSet.find(d) == curOutSet.end()) removedOutputs.push_back(d);

        for (const auto& d : addedInputs)
            printf("MIDI input  CONNECTED:    %S\n", d.c_str());
        for (const auto& d : removedInputs)
            printf("MIDI input  DISCONNECTED: %S\n", d.c_str());
        for (const auto& d : addedOutputs)
            printf("MIDI output CONNECTED:    %S\n", d.c_str());
        for (const auto& d : removedOutputs)
            printf("MIDI output DISCONNECTED: %S\n", d.c_str());
    }
    s_prevInputs  = curInputs;
    s_prevOutputs = curOutputs;
    s_firstRun    = false;

    bool isDisconnect = !removedInputs.empty() || !removedOutputs.empty();
    bool isConnect    = !addedInputs.empty()    || !addedOutputs.empty();

    // Detect whether any saved device is no longer available.
    // Show one combined MessageBox at most once per disappearance;
    // once dismissed it will not reappear until the device comes
    // back and disappears again.
    static std::set<std::wstring> s_alreadyNotified;

    struct DeviceCheck { const wchar_t* label; const std::wstring& name; bool isOutput; };
    DeviceCheck checks[] = {
        { L"MidiInputDevice01",  inputName,   false },
        { L"MidiInputDevice02",  input2Name,  false },
        { L"MidiOutputDevice01", outputName,  true  },
        { L"MidiOutputDevice02", output2Name, true  },
    };

    std::wstring missingMsg;
    for (const auto& dc : checks)
    {
        if (dc.name.empty())
            continue;

        UINT dummy = 0;
        bool found = dc.isOutput
            ? FindMidiOutputDeviceIndex(dc.name, dummy)
            : FindMidiInputDeviceIndex(dc.name, dummy);

        if (found)
        {
            // Device is back — allow a future notification if it disappears again.
            s_alreadyNotified.erase(dc.name);
        }
        else if (s_alreadyNotified.find(dc.name) == s_alreadyNotified.end())
        {
            if (!missingMsg.empty())
                missingMsg += L"\n";
            missingMsg += L"[";
            missingMsg += dc.label;
            missingMsg += L"]  ";
            missingMsg += dc.name;
            s_alreadyNotified.insert(dc.name);
        }
    }

    if (!missingMsg.empty())
    {
        // If configured devices are missing, it is always a disconnection
        // scenario — even on first run when the snapshot diff is empty.
        isDisconnect = true;

        // Build a detailed message showing what happened.
        std::wstring fullMsg;
        fullMsg += L"DISCONNESSIONE rilevata:\n";
        if (!removedInputs.empty() || !removedOutputs.empty())
        {
            for (const auto& d : removedInputs)
                fullMsg += L"  \u2212 Input:  " + d + L"\n";
            for (const auto& d : removedOutputs)
                fullMsg += L"  \u2212 Output: " + d + L"\n";
        }
        fullMsg += L"\n";
        fullMsg += L"Dispositivo/i MIDI configurato/i non pi\u00f9 disponibile/i:\n\n";
        fullMsg += missingMsg;
        fullMsg += L"\n\nRiconnettere il dispositivo per abilitare OK.";

        // Build a modal dialog in memory with a disabled OK button.
        // A timer polls the MIDI subsystem every 500ms and enables OK
        // once all missing devices reappear.
        struct DlgData
        {
            const wchar_t* message;
            DeviceCheck* checks;
            int checkCount;
            HFONT hFontNormal;
            HFONT hFontBold;
            HBRUSH hWhiteBrush;
            bool blinkToggle;
        };

        DlgData dlgData = { fullMsg.c_str(), checks, _countof(checks), nullptr, nullptr, nullptr, false };

        constexpr int kIconCtrlId = 99;
        constexpr int kMessageId = 100;
        constexpr int kStatusTextId = 102;
        constexpr int kSeparatorId = 103;
        constexpr int kSkipBtnId = 200;

        auto dlgProc = [](HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) -> INT_PTR
        {
            constexpr int kIconId = 99;
            constexpr int kMsgId = 100;
            constexpr int kStatusId = 102;
            constexpr int kSkipId = 200;

            switch (msg)
            {
            case WM_INITDIALOG:
            {
                SetWindowLongPtrW(hDlg, GWLP_USERDATA, lp);
                auto* data = reinterpret_cast<DlgData*>(lp);

                SetWindowTextW(hDlg, L"AhlbornBridge \u2014 Disconnessione MIDI");

                // Create fonts (Segoe UI for a modern look)
                data->hFontNormal = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
                data->hFontBold = CreateFontW(-14, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
                data->hWhiteBrush = CreateSolidBrush(RGB(255, 255, 255));

                // Centre on screen and keep on top
                RECT rc;
                GetWindowRect(hDlg, &rc);
                int scrW = GetSystemMetrics(SM_CXSCREEN);
                int scrH = GetSystemMetrics(SM_CYSCREEN);
                int dlgW = rc.right - rc.left;
                int dlgH = rc.bottom - rc.top;
                SetWindowPos(hDlg, HWND_TOPMOST,
                    (scrW - dlgW) / 2, (scrH - dlgH) / 2,
                    0, 0, SWP_NOSIZE);
                SetForegroundWindow(hDlg);

                // Warning icon (32x32 system icon)
                HWND hIconCtrl = CreateWindowW(L"STATIC", nullptr,
                    WS_CHILD | WS_VISIBLE | SS_ICON,
                    20, 20, 32, 32, hDlg, (HMENU)kIconId, nullptr, nullptr);
                SendMessageW(hIconCtrl, STM_SETICON,
                    (WPARAM)LoadIconW(nullptr, IDI_WARNING), 0);

                // Message text (right of the icon)
                HWND hMsg = CreateWindowW(L"STATIC", data->message,
                    WS_CHILD | WS_VISIBLE | SS_LEFT,
                    64, 20, 390, 170, hDlg, (HMENU)kMsgId, nullptr, nullptr);
                SendMessageW(hMsg, WM_SETFONT, (WPARAM)data->hFontNormal, TRUE);

                // Status indicator text (\u25CF = filled circle)
                HWND hStatus = CreateWindowW(L"STATIC",
                    L"\u25CF  In attesa di riconnessione...",
                    WS_CHILD | WS_VISIBLE | SS_LEFT,
                    24, 200, 420, 22, hDlg, (HMENU)kStatusId, nullptr, nullptr);
                SendMessageW(hStatus, WM_SETFONT, (WPARAM)data->hFontBold, TRUE);

                // Etched separator line
                CreateWindowW(L"STATIC", nullptr,
                    WS_CHILD | WS_VISIBLE | SS_ETCHEDHORZ,
                    16, 234, 440, 2, hDlg, nullptr, nullptr, nullptr);

                // SKIP button (always enabled, closes dialog and opens Settings)
                HWND hSkipBtn = CreateWindowW(L"BUTTON", L"SKIP",
                    WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                    260, 248, 90, 30, hDlg, (HMENU)kSkipId, nullptr, nullptr);
                SendMessageW(hSkipBtn, WM_SETFONT, (WPARAM)data->hFontNormal, TRUE);

                // OK button (initially disabled, enabled when devices reconnect)
                HWND hBtn = CreateWindowW(L"BUTTON", L"OK",
                    WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON | WS_DISABLED,
                    360, 248, 90, 30, hDlg, (HMENU)IDOK, nullptr, nullptr);
                SendMessageW(hBtn, WM_SETFONT, (WPARAM)data->hFontNormal, TRUE);

                SetTimer(hDlg, 1, 500, nullptr);
                return TRUE;
            }
            case WM_CTLCOLORDLG:
            {
                auto* data = reinterpret_cast<DlgData*>(GetWindowLongPtrW(hDlg, GWLP_USERDATA));
                if (data && data->hWhiteBrush)
                    return (INT_PTR)data->hWhiteBrush;
                break;
            }
            case WM_CTLCOLORSTATIC:
            {
                HDC hdc = (HDC)wp;
                HWND hCtrl = (HWND)lp;
                auto* data = reinterpret_cast<DlgData*>(GetWindowLongPtrW(hDlg, GWLP_USERDATA));
                if (!data) break;
                SetBkMode(hdc, TRANSPARENT);
                int ctrlId = GetDlgCtrlID(hCtrl);
                if (ctrlId == kStatusId)
                {
                    HWND hBtn = GetDlgItem(hDlg, IDOK);
                    bool reconnected = hBtn && IsWindowEnabled(hBtn);
                    if (reconnected)
                        SetTextColor(hdc, RGB(0, 160, 0));
                    else
                        SetTextColor(hdc, data->blinkToggle ? RGB(200, 0, 0) : RGB(120, 0, 0));
                }
                else
                {
                    SetTextColor(hdc, RGB(30, 30, 30));
                }
                return (INT_PTR)data->hWhiteBrush;
            }
            case WM_TIMER:
            {
                if (wp != 1) break;
                auto* data = reinterpret_cast<DlgData*>(GetWindowLongPtrW(hDlg, GWLP_USERDATA));
                if (!data) break;

                data->blinkToggle = !data->blinkToggle;

                bool allFound = true;
                for (int i = 0; i < data->checkCount; ++i)
                {
                    const auto& dc = data->checks[i];
                    if (dc.name.empty()) continue;
                    UINT dummy = 0;
                    bool found = dc.isOutput
                        ? FindMidiOutputDeviceIndex(dc.name, dummy)
                        : FindMidiInputDeviceIndex(dc.name, dummy);
                    if (!found) { allFound = false; break; }
                }

                HWND hBtn = GetDlgItem(hDlg, IDOK);
                if (hBtn)
                {
                    BOOL wasEnabled = IsWindowEnabled(hBtn);
                    EnableWindow(hBtn, allFound ? TRUE : FALSE);

                    HWND hSkipBtn = GetDlgItem(hDlg, kSkipId);
                    if (hSkipBtn)
                        EnableWindow(hSkipBtn, allFound ? FALSE : TRUE);

                    if (allFound && !wasEnabled)
                    {
                        // Update message
                        HWND hLabel = GetDlgItem(hDlg, kMsgId);
                        if (hLabel)
                        {
                            SetWindowTextW(hLabel,
                                L"Dispositivo/i MIDI riconnesso/i.\n\n"
                                L"Premere OK per continuare.");
                        }
                        // Update status text
                        HWND hStatus = GetDlgItem(hDlg, kStatusId);
                        if (hStatus)
                        {
                            SetWindowTextW(hStatus, L"\u25CF  Dispositivo/i riconnesso/i");
                            InvalidateRect(hStatus, nullptr, TRUE);
                        }
                        // Swap icon to IDI_INFORMATION
                        HWND hIconCtrl = GetDlgItem(hDlg, kIconId);
                        if (hIconCtrl)
                            SendMessageW(hIconCtrl, STM_SETICON,
                                (WPARAM)LoadIconW(nullptr, IDI_INFORMATION), 0);
                        SetWindowTextW(hDlg, L"AhlbornBridge \u2014 Dispositivo riconnesso");
                    }
                }

                // Repaint the status label so its colour updates (blink or green)
                HWND hStatus = GetDlgItem(hDlg, kStatusId);
                if (hStatus) InvalidateRect(hStatus, nullptr, TRUE);

                return TRUE;
            }
            case WM_COMMAND:
                if (LOWORD(wp) == IDOK)
                {
                    KillTimer(hDlg, 1);
                    EndDialog(hDlg, IDOK);
                    return TRUE;
                }
                if (LOWORD(wp) == kSkipId)
                {
                    KillTimer(hDlg, 1);
                    EndDialog(hDlg, kSkipId);
                    return TRUE;
                }
                break;
            case WM_CLOSE:
                KillTimer(hDlg, 1);
                EndDialog(hDlg, kSkipId);
                return TRUE;
            case WM_DESTROY:
            {
                auto* data = reinterpret_cast<DlgData*>(GetWindowLongPtrW(hDlg, GWLP_USERDATA));
                if (data)
                {
                    if (data->hFontNormal) { DeleteObject(data->hFontNormal); data->hFontNormal = nullptr; }
                    if (data->hFontBold)   { DeleteObject(data->hFontBold);   data->hFontBold = nullptr; }
                    if (data->hWhiteBrush) { DeleteObject(data->hWhiteBrush); data->hWhiteBrush = nullptr; }
                }
                break;
            }
            }
            return FALSE;
        };

        // Build a DLGTEMPLATE in memory (no resource file needed).
        #pragma pack(push, 4)
        struct { DLGTEMPLATE dt; WORD menu; WORD cls; WORD title; } dlgTpl = {};
        #pragma pack(pop)
        dlgTpl.dt.style = DS_MODALFRAME | DS_CENTER | WS_POPUP | WS_CAPTION | WS_SYSMENU;
        dlgTpl.dt.cx = 240;
        dlgTpl.dt.cy = 145;

        INT_PTR dlgResult = DialogBoxIndirectParamW(nullptr,
            reinterpret_cast<LPCDLGTEMPLATEW>(&dlgTpl),
            nullptr, dlgProc, reinterpret_cast<LPARAM>(&dlgData));

        // Dialog closed — clear the notification state so a future
        // disconnection will be detected again.
        for (const auto& dc : checks)
        {
            if (!dc.name.empty())
                s_alreadyNotified.erase(dc.name);
        }

        if (dlgResult == kSkipBtnId)
        {
            // SKIP pressed — open Settings window to change device
            ShowSettingsWindow(GetModuleHandle(nullptr), nullptr);
        }
        else
        {
            // Reopen MIDI ports after reconnection so they are not left closed.
            UINT idx = 0;
            if (!inputName.empty() && FindMidiInputDeviceIndex(inputName, idx))
            {
                printf("Reopening MIDI input device 01: [%S]\n", inputName.c_str());
                SwitchMidiInputDevice(idx);
            }
            if (!input2Name.empty() && FindMidiInputDeviceIndex(input2Name, idx))
            {
                printf("Reopening MIDI input device 02: [%S]\n", input2Name.c_str());
                SwitchMidiInput2Device(idx);
            }
            // Physical output devices are owned exclusively by Hauptwerk.
            // The bridge only opens AhlbornBridge Virtual Port as its output.
            // Do not reopen any physical MIDI output devices here.
        }

        // Update the snapshot to reflect the current device state after
        // reconnection, so the next diff correctly detects any change.
        s_prevInputs.clear();
        s_prevOutputs.clear();
        {
            UINT n = midiInGetNumDevs();
            for (UINT i = 0; i < n; ++i)
            {
                MIDIINCAPS c = {};
                if (midiInGetDevCaps(i, &c, sizeof(c)) == MMSYSERR_NOERROR)
                    s_prevInputs.emplace_back(c.szPname);
            }
        }
        {
            UINT n = midiOutGetNumDevs();
            for (UINT i = 0; i < n; ++i)
            {
                MIDIOUTCAPS c = {};
                if (midiOutGetDevCaps(i, &c, sizeof(c)) == MMSYSERR_NOERROR)
                    s_prevOutputs.emplace_back(c.szPname);
            }
        }
    }

    LoadMidiRouterEnabled(routerEnabled);
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    bool ok = WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
    printf("RefreshSettingsFile: WriteSettingsXml returned %s\n", ok ? "true" : "false");
}

void ReloadStandbyOrgans()
{
    s_standbyOrgansLoaded = false;
    EnsureStandbyOrgansLoaded();

    // Persist the refreshed cache to Settings.xml so that organs
    // removed from the Hauptwerk config are no longer kept on disk.
    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

void ReloadInstalledOrgans()
{
    // Called by the OrganDefinitions watcher and by the title monitor (organ just
    // installed and loaded): one reload at a time.
    static std::mutex s_reloadMutex;
    std::lock_guard<std::mutex> reloadLock(s_reloadMutex);
    s_installedOrgansLoaded = false;
    EnsureInstalledOrgansLoaded();

    // Persist the refreshed cache to Settings.xml so that organs
    // added or removed from OrganDefinitions are updated on disk.
    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);

    // Notify the Stream Deck plugin that the organ list has changed
    ScheduleOrganListNotify();
}

// ---------------------------------------------------------------
// OrganDefinitions folder watcher
// ---------------------------------------------------------------
namespace
{
    HANDLE g_organWatcherThread = nullptr;
    HANDLE g_organWatcherStopEvent = nullptr;

    // True while another process holds an organ definition open for writing.
    bool IsAnyOrganDefinitionBeingWritten(const std::wstring& organDir)
    {
        bool busy = false;
        WIN32_FIND_DATAW fd;
        HANDLE hFind = FindFirstFileW((organDir + L"\\*.Organ_Hauptwerk_xml").c_str(), &fd);
        if (hFind == INVALID_HANDLE_VALUE)
            return false;
        do
        {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            HANDLE h = CreateFileW((organDir + L"\\" + fd.cFileName).c_str(), GENERIC_READ, FILE_SHARE_READ,
                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE)
            {
                if (GetLastError() == ERROR_SHARING_VIOLATION) { busy = true; break; }
                continue;
            }
            CloseHandle(h);
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
        return busy;
    }

    DWORD WINAPI OrganFolderWatcherThread(LPVOID)
    {
        std::wstring organDir = s_rootHauptwerkSampleSets;
        if (organDir.empty())
        {
            printf("[OrganWatcher] SampleSets path not configured, watcher exiting.\n");
            return 0;
        }
        if (organDir.back() == L'\\' || organDir.back() == L'/')
            organDir.pop_back();
        organDir += L"\\OrganDefinitions";

        DWORD attrs = GetFileAttributesW(organDir.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
        {
            printf("[OrganWatcher] OrganDefinitions folder not found: %S\n", organDir.c_str());
            return 0;
        }

        printf("[OrganWatcher] Watching: %S\n", organDir.c_str());

        const DWORD kFilter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE;

        while (true)
        {
            // Create a fresh notification handle each iteration so the
            // baseline is always up-to-date.  FindNextChangeNotification
            // can silently stop working for LAST_WRITE on some systems.
            HANDLE hChange = FindFirstChangeNotificationW(
                organDir.c_str(), FALSE, kFilter);

            if (hChange == INVALID_HANDLE_VALUE)
            {
                printf("[OrganWatcher] FindFirstChangeNotification failed (error %lu), retrying...\n", GetLastError());
                if (WaitForSingleObject(g_organWatcherStopEvent, 3000) == WAIT_OBJECT_0)
                    break;
                continue;
            }

            HANDLE waitHandles[2] = { g_organWatcherStopEvent, hChange };
            DWORD result = WaitForMultipleObjects(2, waitHandles, FALSE, INFINITE);
            FindCloseChangeNotification(hChange);

            if (result == WAIT_OBJECT_0)
                break;

            if (result == WAIT_OBJECT_0 + 1)
            {
                // Wait until the folder is quiet and no definition is still being
                // written: installing an organ copies a large file for many seconds.
                bool stop = false;
                for (int i = 0; i < 150; ++i)
                {
                    HANDLE hMore = FindFirstChangeNotificationW(organDir.c_str(), FALSE, kFilter);
                    if (hMore == INVALID_HANDLE_VALUE)
                    {
                        Sleep(2000);
                        break;
                    }
                    HANDLE moreHandles[2] = { g_organWatcherStopEvent, hMore };
                    DWORD r = WaitForMultipleObjects(2, moreHandles, FALSE, 2000);
                    FindCloseChangeNotification(hMore);
                    if (r == WAIT_OBJECT_0) { stop = true; break; }
                    if (r == WAIT_TIMEOUT && !IsAnyOrganDefinitionBeingWritten(organDir))
                        break;
                }
                if (stop)
                    break;

                // Hauptwerk may touch OrganDefinitions while loading an organ: reload
                // once loading is over (the change may be a real install).
                if (g_isLoadingOrgan.load())
                {
                    printf("[OrganWatcher] Change detected while an organ is loading, reload deferred.\n");
                    while (g_isLoadingOrgan.load())
                    {
                        if (WaitForSingleObject(g_organWatcherStopEvent, 500) == WAIT_OBJECT_0) { stop = true; break; }
                    }
                    if (stop)
                        break;
                }

                printf("[OrganWatcher] Change detected in OrganDefinitions, reloading...\n");
                ReloadInstalledOrgans();
                printf("[OrganWatcher] InstalledOrgans refreshed.\n");
            }
            else
            {
                printf("[OrganWatcher] WaitForMultipleObjects returned %lu\n", result);
                break;
            }
        }

        printf("[OrganWatcher] Watcher stopped.\n");
        return 0;
    }
}

void StartOrganFolderWatcher()
{
    if (g_organWatcherThread)
        return;

    g_organWatcherStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_organWatcherStopEvent)
        return;

    g_organWatcherThread = CreateThread(nullptr, 0, OrganFolderWatcherThread, nullptr, 0, nullptr);
    if (!g_organWatcherThread)
    {
        CloseHandle(g_organWatcherStopEvent);
        g_organWatcherStopEvent = nullptr;
    }
}

void StopOrganFolderWatcher()
{
    if (!g_organWatcherThread)
        return;

    SetEvent(g_organWatcherStopEvent);
    WaitForSingleObject(g_organWatcherThread, 3000);
    CloseHandle(g_organWatcherThread);
    CloseHandle(g_organWatcherStopEvent);
    g_organWatcherThread = nullptr;
    g_organWatcherStopEvent = nullptr;
}

// ---------------------------------------------------------------
// OrganConfig file watcher — monitors Config0-OrganSettings for
// changes to the currently loaded organ's config file so that
// BuildOrganStopMappings is re-run whenever Hauptwerk saves new
// stop assignments without waiting for the next organ load.
// ---------------------------------------------------------------
namespace
{
    HANDLE g_organConfigWatcherThread  = nullptr;
    HANDLE g_organConfigWatcherStop    = nullptr;
    // The uniqueOrganId of the organ whose config file is being watched.
    // Protected by g_organConfigWatcherLock.
    CRITICAL_SECTION g_organConfigWatcherLock;
    bool             g_organConfigWatcherLockInit = false;
    std::wstring     g_watchedOrganUniqueId;
    // When true the watcher is in "drain" mode: it will do one final rebuild
    // after the next file-change notification (or after a timeout) and then
    // stop itself.  Set by StopOrganConfigWatcher() instead of signalling
    // the stop event immediately.
    std::atomic<bool> g_organConfigDraining{ false };

    void EnsureOrganConfigWatcherLock()
    {
        if (!g_organConfigWatcherLockInit)
        {
            InitializeCriticalSection(&g_organConfigWatcherLock);
            g_organConfigWatcherLockInit = true;
        }
    }

    DWORD WINAPI OrganConfigWatcherThread(LPVOID)
    {
        // Build the watch directory path.
        std::wstring watchDir = s_rootHauptwerkUserData;
        if (watchDir.empty())
        {
            std::wstring xml;
            if (TryReadSettingsXml(xml))
            {
                std::wstring opts;
                if (TryGetSection(xml, L"Options", opts))
                    TryGetTagStringValue(opts,
                        L"<RootFolder_HauptwerkUserData>",
                        L"</RootFolder_HauptwerkUserData>", watchDir);
            }
        }
        if (watchDir.empty())
        {
            printf("[OrganConfigWatcher] HauptwerkUserData not configured, watcher exiting.\n");
            return 0;
        }
        if (watchDir.back() == L'\\' || watchDir.back() == L'/')
            watchDir.pop_back();
        watchDir += L"\\Config0-OrganSettings";

        DWORD attrs = GetFileAttributesW(watchDir.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
        {
            printf("[OrganConfigWatcher] Config0-OrganSettings folder not found: %S\n", watchDir.c_str());
            return 0;
        }

        printf("[OrganConfigWatcher] Watching: %S\n", watchDir.c_str());

        while (true)
        {
            HANDLE hChange = FindFirstChangeNotificationW(
                watchDir.c_str(), FALSE,
                FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME);

            if (hChange == INVALID_HANDLE_VALUE)
            {
                printf("[OrganConfigWatcher] FindFirstChangeNotification failed (error %lu), retrying...\n", GetLastError());
                if (WaitForSingleObject(g_organConfigWatcherStop, 3000) == WAIT_OBJECT_0)
                    break;
                continue;
            }

            HANDLE handles[2] = { g_organConfigWatcherStop, hChange };
            DWORD result = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
            FindCloseChangeNotification(hChange);

            if (result == WAIT_OBJECT_0)
                break; // stop event

            if (result == WAIT_OBJECT_0 + 1)
            {
                // Debounce: wait for Hauptwerk to finish writing.
                Sleep(1500);

                // Skip if an organ is currently loading (Hauptwerk touches
                // config files during load — we handle that via the load path).
                if (g_isLoadingOrgan.load())
                {
                    printf("[OrganConfigWatcher] Change detected but organ loading, skipping.\n");
                    continue;
                }

                EnsureOrganConfigWatcherLock();
                EnterCriticalSection(&g_organConfigWatcherLock);
                std::wstring uid = g_watchedOrganUniqueId;
                LeaveCriticalSection(&g_organConfigWatcherLock);

                if (uid.empty())
                {
                    printf("[OrganConfigWatcher] Change detected but no organ watched, skipping.\n");
                    // In drain mode with no uid: nothing to do, stop now.
                    if (g_organConfigDraining.load())
                        break;
                    continue;
                }

                printf("[OrganConfigWatcher] Change detected — rebuilding stop mappings for organId=%S\n", uid.c_str());
                int nMapped = BuildOrganStopMappings(uid);
                printf("[OrganConfigWatcher] Rebuilt: %d stop(s) mapped.\n", nMapped);
                NotifyHauptwerkStopMappingsChanged();

                // If we were draining (unload path), one rebuild is enough — stop.
                if (g_organConfigDraining.load())
                {
                    printf("[OrganConfigWatcher] Drain rebuild done, stopping.\n");
                    break;
                }
            }
            else
            {
                printf("[OrganConfigWatcher] WaitForMultipleObjects returned %lu\n", result);
                break;
            }
        }

        printf("[OrganConfigWatcher] Watcher stopped.\n");
        return 0;
    }
}

void StartOrganConfigWatcher(const std::wstring& uniqueOrganId)
{
    EnsureOrganConfigWatcherLock();

    // Update the watched organ id even if the thread is already running
    // (handles the case where a different organ is loaded).
    EnterCriticalSection(&g_organConfigWatcherLock);
    g_watchedOrganUniqueId = uniqueOrganId;
    LeaveCriticalSection(&g_organConfigWatcherLock);

    if (g_organConfigWatcherThread)
        return; // thread already running, uid updated above is enough

    g_organConfigWatcherStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_organConfigWatcherStop)
        return;

    g_organConfigWatcherThread = CreateThread(nullptr, 0, OrganConfigWatcherThread, nullptr, 0, nullptr);
    if (!g_organConfigWatcherThread)
    {
        CloseHandle(g_organConfigWatcherStop);
        g_organConfigWatcherStop = nullptr;
    }
    else
    {
        printf("[OrganConfigWatcher] Started watching Config0-OrganSettings for organId=%S\n",
            uniqueOrganId.c_str());
    }
}

void StopOrganConfigWatcher()
{
    if (!g_organConfigWatcherThread)
        return;

    // Enter drain mode: the watcher will do one final rebuild after Hauptwerk
    // writes the OrganConfig file on unload, then stop itself.
    // We give it up to 8 seconds; after that we force-stop it.
    g_organConfigDraining.store(true);
    printf("[OrganConfigWatcher] Drain mode set — waiting for final write (up to 8s).\n");

    // Kick off a background thread that force-stops after the timeout.
    struct DrainCtx { HANDLE hThread; HANDLE hStop; };
    DrainCtx* ctx = new DrainCtx{ g_organConfigWatcherThread, g_organConfigWatcherStop };
    CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
        DrainCtx* dc = static_cast<DrainCtx*>(p);
        // Wait for the watcher to finish on its own (drain rebuild done).
        if (WaitForSingleObject(dc->hThread, 8000) != WAIT_OBJECT_0)
        {
            // Timeout: force-stop.
            printf("[OrganConfigWatcher] Drain timeout, force-stopping.\n");
            SetEvent(dc->hStop);
            WaitForSingleObject(dc->hThread, 2000);
        }

        EnsureOrganConfigWatcherLock();
        EnterCriticalSection(&g_organConfigWatcherLock);
        g_watchedOrganUniqueId.clear();
        LeaveCriticalSection(&g_organConfigWatcherLock);
        g_organConfigDraining.store(false);

        CloseHandle(dc->hThread);
        CloseHandle(dc->hStop);
        delete dc;
        printf("[OrganConfigWatcher] Drain complete.\n");
        return 0;
    }, ctx, 0, nullptr);

    // Reset our own handles so StartOrganConfigWatcher can create a new thread
    // for the next organ load without waiting for the drain to finish.
    g_organConfigWatcherThread = nullptr;
    g_organConfigWatcherStop   = nullptr;
}

std::vector<std::wstring> LoadStandbyOrganNames()
{
    std::vector<std::wstring> names(32);
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return names;

    std::wstring section;
    if (!TryGetSection(xml, L"StandbyeOrgans", section))
        return names;

    // Read Standby_Organ01 .. Standby_Organ08
    for (int i = 1; i <= 8; ++i)
    {
        std::wstring tag = L"Standby_Organ0" + std::to_wstring(i);
        std::wstring startTag = L"<" + tag + L">";
        std::wstring endTag = L"</" + tag + L">";
        TryGetTagStringValue(section, startTag, endTag, names[i - 1]);
    }

    // Read sborg09 .. sborg32
    for (int i = 9; i <= 32; ++i)
    {
        std::wstring tag = std::wstring(L"sborg") + (i < 10 ? L"0" : L"") + std::to_wstring(i);
        std::wstring startTag = L"<" + tag + L">";
        std::wstring endTag = L"</" + tag + L">";
        TryGetTagStringValue(section, startTag, endTag, names[i - 1]);
    }

    return names;
}

std::vector<std::wstring> LoadInstalledOrganNames()
{
    std::vector<std::wstring> names;
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return names;

    std::wstring section;
    if (!TryGetSection(xml, L"InstalledOrgans", section))
        return names;

    // Parse <Organ id="NN">name ... </Organ> entries.
    // The organ name is the text immediately after '>' and before the first '\r', '\n' or '<'.
    size_t pos = 0;
    while (true)
    {
        size_t start = section.find(L"<Organ", pos);
        if (start == std::wstring::npos)
            break;
        size_t gt = section.find(L'>', start);
        if (gt == std::wstring::npos)
            break;
        size_t end = section.find(L"</Organ>", gt + 1);
        if (end == std::wstring::npos)
            break;
        // Extract only the text portion (up to the first newline or '<' child element)
        std::wstring inner = section.substr(gt + 1, end - gt - 1);
        size_t nameEnd = inner.find_first_of(L"\r\n<");
        std::wstring organName = (nameEnd != std::wstring::npos) ? inner.substr(0, nameEnd) : inner;
        names.push_back(organName);
        pos = end + 8; // skip past "</Organ>"
    }

    return names;
}

std::vector<AhlbornSwitchInfo> LoadAhlbornSwitches()
{
    std::vector<AhlbornSwitchInfo> result;
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return result;

    std::wstring streamDeckSection;
    if (!TryGetSection(xml, L"StreamDeck", streamDeckSection))
        return result;

    std::wstring switchesSection;
    if (!TryGetSection(streamDeckSection, L"AhlbornSwitches", switchesSection))
        return result;

    size_t pos = 0;
    while (true)
    {
        size_t start = switchesSection.find(L"<o>", pos);
        if (start == std::wstring::npos)
            break;
        size_t end = switchesSection.find(L"</o>", start);
        if (end == std::wstring::npos)
            break;

        std::wstring item = switchesSection.substr(start, end - start + 4);
        AhlbornSwitchInfo info;
        std::wstring tmp;
        UINT val = 0;

        if (!TryGetTagStringValue(item, L"<nam>", L"</nam>", info.name) || info.name.empty())
        {
            pos = end + 4;
            continue;
        }
        if (TryGetTagValue(item, L"<h>", L"</h>", val)) info.channel = static_cast<int>(val);
        if (TryGetTagValue(item, L"<c>", L"</c>", val)) info.controlChange = static_cast<int>(val);
        if (TryGetTagValue(item, L"<d>", L"</d>", val)) info.valueOn = static_cast<int>(val);
        if (TryGetTagValue(item, L"<e>", L"</e>", val)) info.valueOff = static_cast<int>(val);
        if (TryGetTagValue(item, L"<m>", L"</m>", val)) info.momentary = (val != 0);
        result.push_back(info);
        pos = end + 4;
    }

    return result;
}

// ---------- In-memory switch state cache (written to disk only on unload/shutdown) ----------
static std::map<std::wstring, std::map<int, bool>> g_inMemorySwitchStates;
static CRITICAL_SECTION g_switchStateMemLock;
static bool g_switchStateMemLockInit = false;
// When true, UpdateInMemorySwitchState is a no-op so that reset CCs sent
// by the physical console during organ unload do not overwrite the state
// we captured just before the unload was triggered.
static bool g_switchStateFrozen = false;

// Maps switch index -> stop name (populated during UpdateInMemorySwitchState calls).
static std::map<int, std::wstring> g_switchNames;

static void EnsureSwitchStateMemLock()
{
    if (!g_switchStateMemLockInit)
    {
        InitializeCriticalSection(&g_switchStateMemLock);
        g_switchStateMemLockInit = true;
    }
}

void FreezeOrganSwitchStateForFlush()
{
    EnsureSwitchStateMemLock();
    EnterCriticalSection(&g_switchStateMemLock);
    g_switchStateFrozen = true;
    LeaveCriticalSection(&g_switchStateMemLock);
}

void UnfreezeOrganSwitchState()
{
    EnsureSwitchStateMemLock();
    EnterCriticalSection(&g_switchStateMemLock);
    g_switchStateFrozen = false;
    LeaveCriticalSection(&g_switchStateMemLock);
}

void UpdateInMemorySwitchState(const std::wstring& uniqueOrganId, int switchIndex, bool isOn, const std::wstring& switchName)
{
    if (uniqueOrganId.empty() || switchIndex <= 0)
        return;
    EnsureSwitchStateMemLock();
    EnterCriticalSection(&g_switchStateMemLock);
    if (!g_switchStateFrozen)
    {
        g_inMemorySwitchStates[uniqueOrganId][switchIndex] = isOn;
        if (!switchName.empty())
            g_switchNames[switchIndex] = switchName;
    }
    LeaveCriticalSection(&g_switchStateMemLock);
}

bool FlushOrganSwitchStatesToDisk()
{
    // Pre-populate g_switchNames from the configured switch list so that
    // nodes already on disk (written in previous sessions without nam="")
    // also get the name attribute on the next flush.
    {
        std::vector<AhlbornSwitchInfo> switches = LoadAhlbornSwitches();
        EnsureSwitchStateMemLock();
        EnterCriticalSection(&g_switchStateMemLock);
        for (size_t i = 0; i < switches.size(); ++i)
        {
            int idx = static_cast<int>(i) + 1;
            if (g_switchNames.find(idx) == g_switchNames.end() && !switches[i].name.empty())
                g_switchNames[idx] = switches[i].name;
        }
        LeaveCriticalSection(&g_switchStateMemLock);
    }

    EnsureSwitchStateMemLock();
    EnterCriticalSection(&g_switchStateMemLock);
    std::map<std::wstring, std::map<int, bool>> snapshot = g_inMemorySwitchStates;
    LeaveCriticalSection(&g_switchStateMemLock);

    if (snapshot.empty() && g_switchNames.empty())
    {
        // Even with an empty snapshot, we must still write the file if the
        // disk has persisted ON-states (e.g. user turned off all stops while
        // the freeze was active).  Check whether the disk has any Organ nodes.
        std::wstring probeXml;
        bool diskHasOrganNodes = false;
        if (TryReadSettingsXml(probeXml))
        {
            std::wstring sd, sw;
            if (TryGetSection(probeXml, L"StreamDeck", sd) &&
                TryGetSection(sd, L"OrganSwitchStates", sw))
                diskHasOrganNodes = (sw.find(L"<Organ") != std::wstring::npos);
        }
        if (!diskHasOrganNodes)
        {
            printf("[SwitchFlush] Nothing to flush.\n");
            return true;
        }
        printf("[SwitchFlush] Snapshot empty but disk has Organ nodes — clearing them.\n");
        // Fall through with empty snapshot so the merge produces no Organ nodes.
    }

    EnsureStreamDeckSettingsLoaded();

    // Merge snapshot into the existing persisted states.
    // Read directly from disk (not from cache) so that manual edits to
    // Settings.xml (e.g. deleting an <Organ> node) are respected.
    std::map<std::wstring, std::map<int, bool>> allStates;
    std::wstring section;
    {
        std::wstring freshXml;
        if (TryReadSettingsXml(freshXml))
        {
            std::wstring streamDeckSection, switchStatesSection;
            if (TryGetSection(freshXml, L"StreamDeck", streamDeckSection) &&
                TryGetSection(streamDeckSection, L"OrganSwitchStates", switchStatesSection))
            {
                size_t first = switchStatesSection.find(L'<');
                if (first != std::wstring::npos)
                    section = switchStatesSection.substr(first);
            }
        }
    }
    size_t pos = 0;
    while (true)
    {
        size_t start = section.find(L"<Organ", pos);
        if (start == std::wstring::npos) break;
        size_t openEnd = section.find(L'>', start);
        size_t close   = section.find(L"</Organ>", openEnd);
        if (openEnd == std::wstring::npos || close == std::wstring::npos) break;

        std::wstring organNode = section.substr(start, close - start + 8);
        size_t idPos = organNode.find(L"id=\"");
        if (idPos != std::wstring::npos)
        {
            idPos += 4;
            size_t idEnd = organNode.find(L'\"', idPos);
            if (idEnd != std::wstring::npos)
            {
                std::wstring oid = organNode.substr(idPos, idEnd - idPos);
                std::map<int, bool> organStates;
                size_t spos = 0;
                while (true)
                {
                    size_t sstart = organNode.find(L"<s", spos);
                    if (sstart == std::wstring::npos) break;
                    size_t send = organNode.find(L"/>", sstart);
                    if (send == std::wstring::npos) break;
                    std::wstring switchNode = organNode.substr(sstart, send - sstart + 2);
                    size_t idxPos2 = switchNode.find(L"idx=\"");
                    size_t onPos  = switchNode.find(L"on=\"");
                    if (idxPos2 != std::wstring::npos && onPos != std::wstring::npos)
                    {
                        idxPos2 += 5; onPos += 4;
                        size_t idxEnd = switchNode.find(L'\"', idxPos2);
                        size_t onEnd  = switchNode.find(L'\"', onPos);
                        if (idxEnd != std::wstring::npos && onEnd != std::wstring::npos)
                        {
                            int idx = _wtoi(switchNode.substr(idxPos2, idxEnd - idxPos2).c_str());
                            int on  = _wtoi(switchNode.substr(onPos, onEnd - onPos).c_str());
                            if (idx > 0) organStates[idx] = (on != 0);
                        }
                    }
                    spos = send + 2;
                }
                allStates[oid] = organStates;
            }
        }
        pos = close + 8;
    }

    // Apply in-memory snapshot on top of persisted data
    for (const auto& [oid, states] : snapshot)
        for (const auto& [idx, on] : states)
            allStates[oid][idx] = on;

    std::wstring serialized;
    for (const auto& [oid, organStates] : allStates)
    {
        std::wstring organBody;
        for (const auto& [idx, on] : organStates)
        {
            if (!on) continue;
            auto nameIt = g_switchNames.find(idx);
            std::wstring namAttr = (nameIt != g_switchNames.end() && !nameIt->second.empty())
                ? L" nam=\"" + nameIt->second + L"\""
                : L"";
            organBody += L"        <s idx=\"" + std::to_wstring(idx) + L"\"" + namAttr + L" on=\"1\"/>\r\n";
        }
        if (!organBody.empty())
            serialized += L"      <Organ id=\"" + oid + L"\">\r\n" + organBody + L"      </Organ>\r\n";
    }

    s_cachedOrganSwitchStates = serialized;
    s_organSwitchStatesCacheValid = true;

    bool routerEnabled = false; LoadMidiRouterEnabled(routerEnabled);
    bool closeOnDisconnect = false; LoadCloseSettingsOnDisconnect(closeOnDisconnect);
    bool showConsole = true; LoadShowDebugConsole(showConsole);
    bool checkUpdate = true; LoadCheckForUpdateOnStart(checkUpdate);

    EnsureAssignedDevicesLoaded();
    std::wstring in1, in2, out1, out2;
    if (!s_assignedInputNames.empty())  in1  = s_assignedInputNames[0];
    if (s_assignedInputNames.size() > 1) in2 = s_assignedInputNames[1];
    if (!s_assignedOutputNames.empty()) out1 = s_assignedOutputNames[0];
    if (s_assignedOutputNames.size() > 1) out2 = s_assignedOutputNames[1];

    DeviceEnabledStates devEnabled;
    bool ok = WriteSettingsXml(in1, in2, out1, out2, routerEnabled, closeOnDisconnect, showConsole, checkUpdate, devEnabled);
    printf("[SwitchFlush] Flushed %zu organ(s) switch states to disk: %s\n", snapshot.size(), ok ? "OK" : "FAILED");
    // Unfreeze so normal state updates resume after the flush
    g_switchStateFrozen = false;
    return ok;
}

bool SaveOrganSwitchState(const std::wstring& uniqueOrganId, int switchIndex, bool isOn)
{
    if (uniqueOrganId.empty() || switchIndex <= 0)
        return false;

    EnsureStreamDeckSettingsLoaded();

    std::map<int, bool> states = LoadOrganSwitchStates(uniqueOrganId);
    states[switchIndex] = isOn;

    std::map<std::wstring, std::map<int, bool>> allStates;
    std::wstring section = s_cachedOrganSwitchStates;
    size_t pos = 0;
    while (true)
    {
        size_t start = section.find(L"<Organ", pos);
        if (start == std::wstring::npos)
            break;
        size_t openEnd = section.find(L'>', start);
        size_t close = section.find(L"</Organ>", openEnd);
        if (openEnd == std::wstring::npos || close == std::wstring::npos)
            break;

        std::wstring organNode = section.substr(start, close - start + 8);
        size_t idPos = organNode.find(L"id=\"");
        if (idPos != std::wstring::npos)
        {
            idPos += 4;
            size_t idEnd = organNode.find(L'\"', idPos);
            if (idEnd != std::wstring::npos)
            {
                std::wstring oid = organNode.substr(idPos, idEnd - idPos);
                std::map<int, bool> organStates;
                size_t spos = 0;
                while (true)
                {
                    size_t sstart = organNode.find(L"<s", spos);
                    if (sstart == std::wstring::npos)
                        break;
                    size_t send = organNode.find(L"/>", sstart);
                    if (send == std::wstring::npos)
                        break;
                    std::wstring switchNode = organNode.substr(sstart, send - sstart + 2);

                    size_t idxPos = switchNode.find(L"idx=\"");
                    size_t onPos = switchNode.find(L"on=\"");
                    if (idxPos != std::wstring::npos && onPos != std::wstring::npos)
                    {
                        idxPos += 5;
                        onPos += 4;
                        size_t idxEnd = switchNode.find(L'\"', idxPos);
                        size_t onEnd = switchNode.find(L'\"', onPos);
                        if (idxEnd != std::wstring::npos && onEnd != std::wstring::npos)
                        {
                            int idx = _wtoi(switchNode.substr(idxPos, idxEnd - idxPos).c_str());
                            int on = _wtoi(switchNode.substr(onPos, onEnd - onPos).c_str());
                            if (idx > 0)
                                organStates[idx] = (on != 0);
                        }
                    }
                    spos = send + 2;
                }
                allStates[oid] = organStates;
            }
        }

        pos = close + 8;
    }

    allStates[uniqueOrganId] = states;

    std::wstring serialized;
    for (const auto& [oid, organStates] : allStates)
    {
        std::wstring organBody;
        for (const auto& [idx, on] : organStates)
        {
            if (!on) continue;
            auto nameIt = g_switchNames.find(idx);
            std::wstring namAttr = (nameIt != g_switchNames.end() && !nameIt->second.empty())
                ? L" nam=\"" + nameIt->second + L"\""
                : L"";
            organBody += L"        <s idx=\"" + std::to_wstring(idx) + L"\"" + namAttr + L" on=\"1\"/>\r\n";
        }
        if (!organBody.empty())
            serialized += L"      <Organ id=\"" + oid + L"\">\r\n" + organBody + L"      </Organ>\r\n";
    }

    s_cachedOrganSwitchStates = serialized;
    s_organSwitchStatesCacheValid = true;

    bool routerEnabled = false; LoadMidiRouterEnabled(routerEnabled);
    bool closeOnDisconnect = false; LoadCloseSettingsOnDisconnect(closeOnDisconnect);
    bool showConsole = true; LoadShowDebugConsole(showConsole);
    bool checkUpdate = true; LoadCheckForUpdateOnStart(checkUpdate);

    EnsureAssignedDevicesLoaded();
    std::wstring in1, in2;
    if (!s_assignedInputNames.empty()) in1 = s_assignedInputNames[0];
    if (s_assignedInputNames.size() > 1) in2 = s_assignedInputNames[1];
    std::wstring out1, out2;
    if (!s_assignedOutputNames.empty()) out1 = s_assignedOutputNames[0];
    if (s_assignedOutputNames.size() > 1) out2 = s_assignedOutputNames[1];

    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            if (in1.empty()) TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", in1);
            if (in2.empty()) TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", in2);
            if (out1.empty()) TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", out1);
            if (out2.empty()) TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", out2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }

    bool writeOk = WriteSettingsXml(in1, in2, out1, out2, routerEnabled, closeOnDisconnect, showConsole, checkUpdate, devEnabled);
    printf("[SaveOrganSwitchState] WriteSettingsXml result=%d, organId=%S, switchIdx=%d, isOn=%d\n",
        (int)writeOk, uniqueOrganId.c_str(), switchIndex, (int)isOn);
    return writeOk;
}

std::map<int, bool> LoadOrganSwitchStates(const std::wstring& uniqueOrganId)
{
    std::map<int, bool> result;
    if (uniqueOrganId.empty())
        return result;

    // Always read from disk so the restore uses the last flushed values,
    // not a potentially stale in-memory cache.
    std::wstring section;
    {
        std::wstring freshXml;
        if (TryReadSettingsXml(freshXml))
        {
            std::wstring streamDeckSection, switchStatesSection;
            if (TryGetSection(freshXml, L"StreamDeck", streamDeckSection) &&
                TryGetSection(streamDeckSection, L"OrganSwitchStates", switchStatesSection))
            {
                size_t first = switchStatesSection.find(L'<');
                if (first != std::wstring::npos)
                    section = switchStatesSection.substr(first);
            }
        }
    }
    if (section.empty())
        return result;
    size_t pos = 0;
    while (true)
    {
        size_t start = section.find(L"<Organ", pos);
        if (start == std::wstring::npos)
            break;
        size_t openEnd = section.find(L'>', start);
        size_t close = section.find(L"</Organ>", openEnd);
        if (openEnd == std::wstring::npos || close == std::wstring::npos)
            break;

        std::wstring organNode = section.substr(start, close - start + 8);
        size_t idPos = organNode.find(L"id=\"");
        if (idPos != std::wstring::npos)
        {
            idPos += 4;
            size_t idEnd = organNode.find(L'\"', idPos);
            if (idEnd != std::wstring::npos)
            {
                std::wstring oid = organNode.substr(idPos, idEnd - idPos);
                if (oid == uniqueOrganId)
                {
                    size_t spos = 0;
                    while (true)
                    {
                        size_t sstart = organNode.find(L"<s", spos);
                        if (sstart == std::wstring::npos)
                            break;
                        size_t send = organNode.find(L"/>", sstart);
                        if (send == std::wstring::npos)
                            break;
                        std::wstring switchNode = organNode.substr(sstart, send - sstart + 2);

                        size_t idxPos = switchNode.find(L"idx=\"");
                        size_t onPos = switchNode.find(L"on=\"");
                        if (idxPos != std::wstring::npos && onPos != std::wstring::npos)
                        {
                            idxPos += 5;
                            onPos += 4;
                            size_t idxEnd = switchNode.find(L'\"', idxPos);
                            size_t onEnd = switchNode.find(L'\"', onPos);
                            if (idxEnd != std::wstring::npos && onEnd != std::wstring::npos)
                            {
                                int idx = _wtoi(switchNode.substr(idxPos, idxEnd - idxPos).c_str());
                                int on = _wtoi(switchNode.substr(onPos, onEnd - onPos).c_str());
                                if (idx > 0)
                                    result[idx] = (on != 0);
                            }
                        }
                        spos = send + 2;
                    }
                    return result;
                }
            }
        }

        pos = close + 8;
    }

    return result;
}

// ===================== Hauptwerk cache presets =====================
// A preset is the set of files that holds one rank audio/memory/routing setup of
// an organ:
//   cache   {InternalWorkingFiles}\Config0-OrganCaches\OrganIDnnnnnn.Cache_Hauptwerk_hbb
//   config  {UserData}\Config0-OrganSettings\OrganIDnnnnnnConfig.OrganConfig_Hauptwerk_xml
//   backup  {UserData}\Config0-OrganSettings\OrganIDnnnnnnConfig-PrimaryBackup.OrganConfig_Hauptwerk_xml
//   Bidule  <settings>\BiduleProfiles\<organ name> (PresetNN).bidule
// The preset in use (CurrentPresetUsed, stored as cur="N" in the metadata) owns
// the active, unsuffixed Hauptwerk files. Every other preset is parked with a
// ".PresetNN" infix. Cache files are several GB, so they are only ever moved.

namespace
{
    const wchar_t* const kCacheSuffix = L".Cache_Hauptwerk_hbb";
    const wchar_t* const kOrganConfigSuffix = L".OrganConfig_Hauptwerk_xml";

    std::wstring GetOrganCacheFolderPath()
    {
        std::wstring root = s_rootHauptwerkWorkingFiles;
        if (root.empty())
        {
            std::wstring xml;
            if (TryReadSettingsXml(xml))
            {
                std::wstring opts;
                if (TryGetSection(xml, L"Options", opts))
                    TryGetTagStringValue(opts, L"<RootFolder_HauptwerkInternalWorkingFiles>",
                                         L"</RootFolder_HauptwerkInternalWorkingFiles>", root);
            }
        }
        if (root.empty())
            return {};

        if (root.back() == L'\\' || root.back() == L'/')
            root.pop_back();
        return root + L"\\Config0-OrganCaches";
    }

    std::wstring GetOrganSettingsFolderPath()
    {
        std::wstring root = GetConfiguredHauptwerkUserDataRoot();
        if (root.empty())
            return {};
        if (root.back() == L'\\' || root.back() == L'/')
            root.pop_back();
        return root + L"\\Config0-OrganSettings";
    }

    // Builds "OrganIDnnnnnn" (6-digit zero-padded) from the numeric uniqueOrganId ("2223").
    std::wstring MakeOrganCacheId(const std::wstring& uniqueOrganId)
    {
        std::wstring digits;
        for (wchar_t c : uniqueOrganId)
            if (c >= L'0' && c <= L'9')
                digits.push_back(c);
        if (digits.empty())
            return {};
        int value = _wtoi(digits.c_str());
        wchar_t buf[32] = {};
        swprintf_s(buf, L"OrganID%06d", value);
        return buf;
    }

    std::wstring PresetInfix(int presetNumber)
    {
        wchar_t buf[16] = {};
        swprintf_s(buf, L".Preset%02d", presetNumber);
        return buf;
    }

    enum class PresetFile { Cache, Config, Backup };

    // presetNumber 0 = the active (unsuffixed) Hauptwerk file.
    std::wstring GetPresetFilePath(const std::wstring& uniqueOrganId, PresetFile kind, int presetNumber)
    {
        std::wstring id = MakeOrganCacheId(uniqueOrganId);
        if (id.empty())
            return {};
        std::wstring infix = presetNumber > 0 ? PresetInfix(presetNumber) : std::wstring();
        if (kind == PresetFile::Cache)
        {
            std::wstring folder = GetOrganCacheFolderPath();
            if (folder.empty())
                return {};
            return folder + L"\\" + id + infix + kCacheSuffix;
        }
        std::wstring folder = GetOrganSettingsFolderPath();
        if (folder.empty())
            return {};
        std::wstring base = id + (kind == PresetFile::Config ? L"Config" : L"Config-PrimaryBackup");
        return folder + L"\\" + base + infix + kOrganConfigSuffix;
    }

    bool CachePresetFileExists(const std::wstring& path)
    {
        if (path.empty())
            return false;
        DWORD attrs = GetFileAttributesW(path.c_str());
        return (attrs != INVALID_FILE_ATTRIBUTES) && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
    }

    // Hauptwerk may still hold a file for a moment after an unload: retry while
    // the failure looks transient.
    bool MoveFileWithRetry(const std::wstring& from, const std::wstring& to, DWORD flags, DWORD timeoutMs)
    {
        ULONGLONG start = GetTickCount64();
        while (true)
        {
            if (MoveFileExW(from.c_str(), to.c_str(), flags))
                return true;
            DWORD e = GetLastError();
            bool transient = (e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION || e == ERROR_ACCESS_DENIED);
            if (!transient || GetTickCount64() - start >= timeoutMs)
            {
                SetLastError(e);
                return false;
            }
            Sleep(200);
        }
    }

    void CollectPresetNumbers(const std::wstring& pattern, std::set<int>& numbers)
    {
        WIN32_FIND_DATAW fd = {};
        HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
        if (hFind == INVALID_HANDLE_VALUE)
            return;
        do
        {
            std::wstring name = fd.cFileName;
            size_t p = name.find(L".Preset");
            if (p == std::wstring::npos)
                continue;
            size_t d = p + 7;
            std::wstring digits;
            while (d < name.size() && name[d] >= L'0' && name[d] <= L'9')
                digits.push_back(name[d++]);
            if (!digits.empty())
            {
                int n = _wtoi(digits.c_str());
                if (n > 0)
                    numbers.insert(n);
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    // Numbers of the parked presets found on disk (parked cache and/or config file).
    std::set<int> ScanPresetNumbersOnDisk(const std::wstring& uniqueOrganId)
    {
        std::set<int> numbers;
        std::wstring id = MakeOrganCacheId(uniqueOrganId);
        if (id.empty())
            return numbers;
        std::wstring cacheFolder = GetOrganCacheFolderPath();
        if (!cacheFolder.empty())
            CollectPresetNumbers(cacheFolder + L"\\" + id + L".Preset*" + kCacheSuffix, numbers);
        std::wstring settingsFolder = GetOrganSettingsFolderPath();
        if (!settingsFolder.empty())
            CollectPresetNumbers(settingsFolder + L"\\" + id + L"Config.Preset*" + kOrganConfigSuffix, numbers);
        return numbers;
    }

    // ----- Preset metadata persisted in Settings.xml -----
    // Stored in the organ's node of <InstalledOrgans>:
    //   <Presets current="2" total="3">
    //     <Preset number="1" name="..." date="..." bidule="..." settingsCreated="..."/>
    //   </Presets>
    // The old <StreamDeck><HauptwerkCachePresets> form (<Organ id=".." cur=".."><p n= nam= date=/>)
    // is still read for migration and keeps the presets of organs no longer installed.

    std::wstring CachePresetXmlEscapeAttr(const std::wstring& in)
    {
        std::wstring out;
        for (wchar_t c : in)
        {
            switch (c)
            {
            case L'&':  out += L"&amp;"; break;
            case L'<':  out += L"&lt;"; break;
            case L'>':  out += L"&gt;"; break;
            case L'"':  out += L"&quot;"; break;
            default:    out.push_back(c); break;
            }
        }
        return out;
    }

    std::wstring CachePresetXmlUnescapeAttr(const std::wstring& in)
    {
        std::wstring out;
        size_t i = 0;
        while (i < in.size())
        {
            if (in.compare(i, 5, L"&amp;") == 0) { out.push_back(L'&'); i += 5; }
            else if (in.compare(i, 4, L"&lt;") == 0) { out.push_back(L'<'); i += 4; }
            else if (in.compare(i, 4, L"&gt;") == 0) { out.push_back(L'>'); i += 4; }
            else if (in.compare(i, 6, L"&quot;") == 0) { out.push_back(L'"'); i += 6; }
            else { out.push_back(in[i]); ++i; }
        }
        return out;
    }

    struct CachePresetMeta
    {
        std::wstring name;
        std::wstring date;
        // Creation time (FILETIME) of the preset's organ settings file: Hauptwerk keeps it
        // across saves, so a different value means the file was regenerated from scratch.
        unsigned long long configCreated = 0;
        // Bidule profile file of the preset (informational: written from the files on disk).
        std::wstring bidule;
    };

    struct OrganPresetMeta
    {
        int current = 0;                          // CurrentPresetUsed (0 = not assigned yet)
        std::map<int, CachePresetMeta> presets;   // slot 0 = active-cache name of the old scheme
    };

    using PresetMetaMap = std::map<std::wstring, OrganPresetMeta>;

    std::wstring ReadPresetMetaAttr(const std::wstring& node, const wchar_t* key)
    {
        std::wstring k = key;
        size_t kp = node.find(k);
        if (kp == std::wstring::npos)
            return {};
        kp += k.size();
        size_t ke = node.find(L'"', kp);
        if (ke == std::wstring::npos)
            return {};
        return node.substr(kp, ke - kp);
    }

    void ParsePresetItems(const std::wstring& body, const wchar_t* itemTag, const wchar_t* numberKey,
                          const wchar_t* nameKey, const wchar_t* createdKey, OrganPresetMeta& meta)
    {
        size_t ppos = 0;
        while (true)
        {
            size_t pstart = body.find(itemTag, ppos);
            if (pstart == std::wstring::npos)
                break;
            size_t pend = body.find(L"/>", pstart);
            if (pend == std::wstring::npos)
                break;
            std::wstring node = body.substr(pstart, pend - pstart + 2);

            std::wstring nStr = ReadPresetMetaAttr(node, numberKey);
            if (!nStr.empty())
            {
                CachePresetMeta m;
                m.name = CachePresetXmlUnescapeAttr(ReadPresetMetaAttr(node, nameKey));
                m.date = CachePresetXmlUnescapeAttr(ReadPresetMetaAttr(node, L" date=\""));
                m.bidule = CachePresetXmlUnescapeAttr(ReadPresetMetaAttr(node, L" bidule=\""));
                std::wstring cfg = ReadPresetMetaAttr(node, createdKey);
                if (!cfg.empty())
                    m.configCreated = _wcstoui64(cfg.c_str(), nullptr, 10);
                meta.presets[_wtoi(nStr.c_str())] = m;
            }
            ppos = pend + 2;
        }
    }

    void SerializeAndPersistPresetMeta(const PresetMetaMap& all);
    std::wstring NormalizeOrganKey(const std::wstring& uniqueOrganId);

    PresetMetaMap ParseAllPresetMeta()
    {
        EnsureStreamDeckSettingsLoaded();
        EnsureInstalledOrgansLoaded();
        PresetMetaMap all;
        std::set<std::wstring> installedKeys;
        bool migrate = false;

        const std::wstring organs = s_cachedInstalledOrgans;
        size_t pos = 0;
        while (true)
        {
            size_t start = organs.find(L"<Organ", pos);
            if (start == std::wstring::npos)
                break;
            size_t openEnd = organs.find(L'>', start);
            size_t close = (openEnd == std::wstring::npos) ? std::wstring::npos : organs.find(L"</Organ>", openEnd);
            if (close == std::wstring::npos)
                break;
            std::wstring content = organs.substr(openEnd + 1, close - openEnd - 1);
            pos = close + 8;

            std::wstring uid;
            TryGetTagStringValue(content, L"<Identification_UniqueOrganID>", L"</Identification_UniqueOrganID>", uid);
            if (uid.empty())
                continue;
            installedKeys.insert(NormalizeOrganKey(uid));

            size_t ps = content.find(L"<Presets");
            size_t te = (ps == std::wstring::npos) ? std::wstring::npos : content.find(L'>', ps);
            size_t pe = (te == std::wstring::npos) ? std::wstring::npos : content.find(L"</Presets>", te);
            if (pe == std::wstring::npos)
                continue;
            OrganPresetMeta meta;
            std::wstring openTag = content.substr(ps, te - ps + 1);
            if (openTag.find(L" total=\"") == std::wstring::npos)
                migrate = true;
            std::wstring cur = ReadPresetMetaAttr(openTag, L" current=\"");
            if (!cur.empty())
                meta.current = _wtoi(cur.c_str());
            ParsePresetItems(content.substr(te + 1, pe - te - 1), L"<Preset ", L" number=\"", L" name=\"",
                             L" settingsCreated=\"", meta);
            all[NormalizeOrganKey(uid)] = meta;
        }

        // Old <HauptwerkCachePresets> section.
        const std::wstring section = s_cachedHauptwerkCachePresets;
        pos = 0;
        while (true)
        {
            size_t start = section.find(L"<Organ", pos);
            if (start == std::wstring::npos)
                break;
            size_t openEnd = section.find(L'>', start);
            size_t close = (openEnd == std::wstring::npos) ? std::wstring::npos : section.find(L"</Organ>", openEnd);
            if (close == std::wstring::npos)
                break;
            std::wstring openTag = section.substr(start, openEnd - start + 1);
            std::wstring body = section.substr(openEnd + 1, close - openEnd - 1);
            pos = close + 8;

            std::wstring oid = ReadPresetMetaAttr(openTag, L" id=\"");
            if (oid.empty() || all.count(NormalizeOrganKey(oid)))
                continue;
            OrganPresetMeta meta;
            std::wstring cur = ReadPresetMetaAttr(openTag, L" cur=\"");
            if (!cur.empty())
                meta.current = _wtoi(cur.c_str());
            ParsePresetItems(body, L"<p ", L" n=\"", L" nam=\"", L" cfg=\"", meta);
            all[NormalizeOrganKey(oid)] = meta;
            if (installedKeys.count(NormalizeOrganKey(oid)))
                migrate = true;
        }

        static std::atomic<bool> s_migrated{ false };
        if (migrate && !s_migrated.exchange(true))
        {
            printf("[CachePreset] Preset metadata moved into the <InstalledOrgans> organ nodes.\n");
            SerializeAndPersistPresetMeta(all);
        }
        return all;
    }

    std::wstring GetPresetBiduleProfilePath(const std::wstring& uniqueOrganId, int presetNumber);
    std::wstring FileNameOfPath(const std::wstring& path);

    std::wstring BuildOrganPresetsBlock(const std::wstring& uniqueOrganId, const OrganPresetMeta& meta,
                                        const std::wstring& activeProfile)
    {
        std::wstring block = L"       <Presets current=\"" + std::to_wstring(meta.current) + L"\" total=\""
                           + std::to_wstring(meta.presets.size()) + L"\">\r\n";
        for (const auto& [n, m] : meta.presets)
        {
            // The preset in use loads the organ's associated profile; the others keep
            // theirs under the "(PresetNN)" name until they are loaded again.
            std::wstring bidule;
            if (n == meta.current)
            {
                bidule = activeProfile;
            }
            else
            {
                std::wstring path = GetPresetBiduleProfilePath(uniqueOrganId, n);
                if (!path.empty() && CachePresetFileExists(path))
                    bidule = FileNameOfPath(path);
            }
            block += L"          <Preset number=\"" + std::to_wstring(n) + L"\" name=\"" + CachePresetXmlEscapeAttr(m.name)
                   + L"\" date=\"" + CachePresetXmlEscapeAttr(m.date) + L"\" bidule=\"" + CachePresetXmlEscapeAttr(bidule) + L"\"";
            if (m.configCreated != 0)
                block += L" settingsCreated=\"" + std::to_wstring(m.configCreated) + L"\"";
            block += L"/>\r\n";
        }
        block += L"       </Presets>\r\n";
        return block;
    }

    void SerializeAndPersistPresetMeta(const PresetMetaMap& all)
    {
        EnsureInstalledOrgansLoaded();
        std::set<std::wstring> stored;
        std::wstring xml = s_cachedInstalledOrgans;
        size_t pos = 0;
        while (true)
        {
            size_t start = xml.find(L"<Organ", pos);
            if (start == std::wstring::npos)
                break;
            size_t openEnd = xml.find(L'>', start);
            size_t close = (openEnd == std::wstring::npos) ? std::wstring::npos : xml.find(L"</Organ>", openEnd);
            if (close == std::wstring::npos)
                break;
            std::wstring content = xml.substr(openEnd + 1, close - openEnd - 1);

            size_t ps = content.find(L"<Presets");
            size_t pe = (ps == std::wstring::npos) ? std::wstring::npos : content.find(L"</Presets>", ps);
            if (pe != std::wstring::npos)
            {
                size_t lineStart = content.rfind(L'\n', ps);
                lineStart = (lineStart == std::wstring::npos) ? ps : lineStart + 1;
                pe += 10;
                if (content.compare(pe, 2, L"\r\n") == 0)
                    pe += 2;
                content.erase(lineStart, pe - lineStart);
            }

            std::wstring uid;
            TryGetTagStringValue(content, L"<Identification_UniqueOrganID>", L"</Identification_UniqueOrganID>", uid);
            auto it = uid.empty() ? all.end() : all.find(NormalizeOrganKey(uid));
            if (it != all.end() && (it->second.current > 0 || !it->second.presets.empty()))
            {
                std::wstring activeProfile;
                TryGetTagStringValue(content, L"<BiduleProfile>", L"</BiduleProfile>", activeProfile);
                size_t insertAt = content.rfind(L'\n');
                insertAt = (insertAt == std::wstring::npos) ? content.size() : insertAt + 1;
                content.insert(insertAt, BuildOrganPresetsBlock(uid, it->second, activeProfile));
                stored.insert(it->first);
            }

            xml = xml.substr(0, openEnd + 1) + content + xml.substr(close);
            pos = openEnd + 1 + content.size() + 8;
        }
        s_cachedInstalledOrgans = xml;

        // Organs that are not installed (any more) keep their presets in the old section.
        std::wstring serialized;
        for (const auto& [oid, meta] : all)
        {
            if (stored.count(oid))
                continue;
            std::wstring body;
            for (const auto& [n, m] : meta.presets)
            {
                body += L"        <p n=\"" + std::to_wstring(n) + L"\" nam=\"" + CachePresetXmlEscapeAttr(m.name)
                     + L"\" date=\"" + CachePresetXmlEscapeAttr(m.date) + L"\"";
                if (m.configCreated != 0)
                    body += L" cfg=\"" + std::to_wstring(m.configCreated) + L"\"";
                body += L"/>\r\n";
            }
            if (body.empty() && meta.current <= 0)
                continue;
            serialized += L"      <Organ id=\"" + oid + L"\"";
            if (meta.current > 0)
                serialized += L" cur=\"" + std::to_wstring(meta.current) + L"\"";
            serialized += L">\r\n" + body + L"      </Organ>\r\n";
        }
        s_cachedHauptwerkCachePresets = serialized;
        s_hauptwerkCachePresetsCacheValid = true;
        RefreshSettingsFile();
    }

    // Keeps the bidule attribute of the preset in use in step with <BiduleProfile>.
    void SetCurrentPresetBiduleAttr(std::wstring& organContent, const std::wstring& profile)
    {
        size_t ps = organContent.find(L"<Presets");
        size_t te = (ps == std::wstring::npos) ? std::wstring::npos : organContent.find(L'>', ps);
        size_t pe = (te == std::wstring::npos) ? std::wstring::npos : organContent.find(L"</Presets>", te);
        if (pe == std::wstring::npos)
            return;
        std::wstring cur = ReadPresetMetaAttr(organContent.substr(ps, te - ps + 1), L" current=\"");
        if (cur.empty())
            return;
        size_t np = organContent.find(L"<Preset number=\"" + cur + L"\"", te);
        if (np == std::wstring::npos || np > pe)
            return;
        size_t ne = organContent.find(L"/>", np);
        if (ne == std::wstring::npos || ne > pe)
            return;
        std::wstring value = CachePresetXmlEscapeAttr(profile);
        size_t bp = organContent.find(L" bidule=\"", np);
        if (bp != std::wstring::npos && bp < ne)
        {
            bp += 9;
            size_t be = organContent.find(L'"', bp);
            if (be != std::wstring::npos && be <= ne)
                organContent.replace(bp, be - bp, value);
        }
        else
        {
            organContent.insert(ne, L" bidule=\"" + value + L"\"");
        }
    }

    std::wstring CachePresetTimestampString()
    {
        SYSTEMTIME st = {};
        GetLocalTime(&st);
        wchar_t buf[32] = {};
        swprintf_s(buf, L"%04d-%02d-%02d %02d:%02d",
                   st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
        return buf;
    }

    std::wstring DefaultPresetName(int presetNumber)
    {
        wchar_t buf[32] = {};
        swprintf_s(buf, L"Preset %02d", presetNumber);
        return buf;
    }

    std::wstring NormalizeOrganKey(const std::wstring& uniqueOrganId)
    {
        std::wstring digits;
        for (wchar_t c : uniqueOrganId)
            if (c >= L'0' && c <= L'9')
                digits.push_back(c);
        if (digits.empty())
            return uniqueOrganId;
        return std::to_wstring(_wtoi(digits.c_str()));
    }

    // Organs whose preset in use is parked while the rank options dialog is open.
    // Their parked files carry the current number, which must not be taken for
    // a number clash by EnsureCurrentPreset.
    std::mutex g_parkedOrganMutex;
    std::set<std::wstring> g_parkedOrganKeys;

    void SetOrganPresetParked(const std::wstring& uniqueOrganId, bool parked)
    {
        std::lock_guard<std::mutex> lock(g_parkedOrganMutex);
        if (parked)
            g_parkedOrganKeys.insert(NormalizeOrganKey(uniqueOrganId));
        else
            g_parkedOrganKeys.erase(NormalizeOrganKey(uniqueOrganId));
    }

    bool IsOrganPresetParked(const std::wstring& uniqueOrganId)
    {
        std::lock_guard<std::mutex> lock(g_parkedOrganMutex);
        return g_parkedOrganKeys.count(NormalizeOrganKey(uniqueOrganId)) != 0;
    }

    // ----- Bidule profiles of the presets -----

    std::wstring GetBiduleProfilesDirPath()
    {
        return GetSettingsDirPath() + L"\\BiduleProfiles";
    }

    std::wstring FileNameOfPath(const std::wstring& path)
    {
        size_t sep = path.find_last_of(L"\\/");
        return (sep == std::wstring::npos) ? path : path.substr(sep + 1);
    }

    bool FindInstalledOrganByUid(const std::wstring& uniqueOrganId, InstalledOrganInfo& out)
    {
        std::wstring key = NormalizeOrganKey(uniqueOrganId);
        for (const auto& o : LoadInstalledOrganInfos())
        {
            if (NormalizeOrganKey(o.uniqueOrganId) == key)
            {
                out = o;
                return true;
            }
        }
        return false;
    }

    std::wstring SanitizeProfileFileStem(const std::wstring& name)
    {
        std::wstring s;
        for (wchar_t c : name)
            s.push_back(wcschr(L"\\/:*?\"<>|", c) ? L'_' : c);
        size_t first = s.find_first_not_of(L" \t");
        if (first == std::wstring::npos)
            return {};
        s.erase(0, first);
        while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'.'))
            s.pop_back();
        return s;
    }

    // "<organ name> (PresetNN).bidule"
    std::wstring BuildPresetBiduleFileName(const std::wstring& uniqueOrganId, int presetNumber)
    {
        if (presetNumber <= 0)
            return {};
        std::wstring stem;
        InstalledOrganInfo organ;
        if (FindInstalledOrganByUid(uniqueOrganId, organ))
            stem = SanitizeProfileFileStem(organ.name.empty() ? organ.displayName : organ.name);
        if (stem.empty())
            stem = MakeOrganCacheId(uniqueOrganId);
        if (stem.empty())
            return {};
        wchar_t suffix[32] = {};
        swprintf_s(suffix, L" (Preset%02d).bidule", presetNumber);
        return stem + suffix;
    }

    std::wstring GetPresetBiduleProfilePath(const std::wstring& uniqueOrganId, int presetNumber)
    {
        std::wstring name = BuildPresetBiduleFileName(uniqueOrganId, presetNumber);
        return name.empty() ? std::wstring() : GetBiduleProfilesDirPath() + L"\\" + name;
    }

    // Full path of the organ's associated Bidule profile (empty when none is assigned).
    std::wstring ResolveActiveBiduleProfilePath(const std::wstring& uniqueOrganId)
    {
        InstalledOrganInfo organ;
        if (!FindInstalledOrganByUid(uniqueOrganId, organ) || organ.biduleProfile.empty())
            return {};

        const std::wstring& profile = organ.biduleProfile;
        bool rooted = (profile.size() > 2 && profile[1] == L':' &&
                       (profile[2] == L'\\' || profile[2] == L'/'));
        bool unc = (profile.size() > 1 && profile[0] == L'\\' && profile[1] == L'\\');
        if (rooted || unc)
            return profile;

        return GetBiduleProfilesDirPath() + L"\\" + profile;
    }

    // The shared Default template is never a real per-organ profile.
    bool IsDefaultBiduleProfilePath(const std::wstring& path)
    {
        if (path.empty())
            return false;
        std::wstring name = FileNameOfPath(path);
        return _wcsicmp(name.c_str(), L"Default.bidule") == 0 ||
               _wcsicmp(name.c_str(), L"DefaultActive.bidule") == 0;
    }

    // GainMemory.ini keeps the remembered GAIN_* values in a section named after the
    // profile file, so the section must follow the profile when it is renamed.
    void MoveGainMemorySection(const std::wstring& fromFileName, const std::wstring& toFileName)
    {
        std::wstring ini = GetBiduleProfilesDirPath() + L"\\GainMemory.ini";
        if (!CachePresetFileExists(ini))
            return;
        std::vector<wchar_t> buf(8192, L'\0');
        DWORD n = GetPrivateProfileSectionW(fromFileName.c_str(), buf.data(), static_cast<DWORD>(buf.size()), ini.c_str());
        if (n > 0 && !toFileName.empty())
            WritePrivateProfileSectionW(toFileName.c_str(), buf.data(), ini.c_str());
        WritePrivateProfileStringW(fromFileName.c_str(), nullptr, nullptr, ini.c_str());
    }

    // Moves a Bidule profile together with Bidule's ".previous" backup and its gains.
    bool MoveBiduleProfile(const std::wstring& from, const std::wstring& to)
    {
        if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_COPY_ALLOWED))
            return false;
        std::wstring prevFrom = from + L".previous";
        if (CachePresetFileExists(prevFrom))
            MoveFileExW(prevFrom.c_str(), (to + L".previous").c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING);
        MoveGainMemorySection(FileNameOfPath(from), FileNameOfPath(to));
        return true;
    }

    void DeleteBiduleProfile(const std::wstring& path)
    {
        DeleteFileW(path.c_str());
        DeleteFileW((path + L".previous").c_str());
        MoveGainMemorySection(FileNameOfPath(path), std::wstring());
    }

    // Gives the organ's associated Bidule profile the file name of preset 'presetNumber'
    // (e.g. "Leens Hinsz.bidule" -> "Leens Hinsz (Preset01).bidule") and updates the
    // association. Returns the resulting profile path, empty when none is associated.
    std::wstring AdoptActiveBiduleProfileAsPreset(const std::wstring& uniqueOrganId, int presetNumber)
    {
        std::wstring active = ResolveActiveBiduleProfilePath(uniqueOrganId);
        if (active.empty() || IsDefaultBiduleProfilePath(active) || !CachePresetFileExists(active))
            return {};
        std::wstring target = GetPresetBiduleProfilePath(uniqueOrganId, presetNumber);
        if (target.empty() || _wcsicmp(active.c_str(), target.c_str()) == 0)
            return active;
        if (CachePresetFileExists(target))
        {
            printf("[CachePreset] Bidule profile '%S' not renamed: '%S' already exists.\n",
                   active.c_str(), target.c_str());
            return active;
        }
        if (!MoveBiduleProfile(active, target))
        {
            printf("[CachePreset] Could not rename Bidule profile '%S' (error %lu).\n", active.c_str(), GetLastError());
            return active;
        }
        SaveInstalledOrganBiduleProfile(uniqueOrganId, FileNameOfPath(target));
        printf("[CachePreset] Bidule profile renamed: '%S' -> '%S'.\n",
               FileNameOfPath(active).c_str(), FileNameOfPath(target).c_str());
        return target;
    }

    // First number not used by a parked preset (files on disk) nor by a leftover
    // Bidule profile of that number.
    int FindFirstFreePresetNumber(const std::wstring& uniqueOrganId)
    {
        std::set<int> used = ScanPresetNumbersOnDisk(uniqueOrganId);
        int n = 1;
        while (used.count(n) || CachePresetFileExists(GetPresetBiduleProfilePath(uniqueOrganId, n)))
            ++n;
        return n;
    }

    // Returns the organ's CurrentPresetUsed, assigning it on first use: the active
    // files become the first free preset number, the stale entries of the old
    // cache-only scheme are dropped and old "OrganIDnnnnnn.PresetNN.bidule"
    // snapshots of parked presets get the new profile name. Persists when changed.
    // Serializes the preset operations (file moves + metadata) between the UI, the
    // rank-options session and the periodic title/badge refresh.
    std::recursive_mutex& PresetOpMutex()
    {
        static std::recursive_mutex m;
        return m;
    }

    bool GetFileCreationTime64(const std::wstring& path, unsigned long long& out)
    {
        WIN32_FILE_ATTRIBUTE_DATA fad = {};
        if (path.empty() || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
            return false;
        out = (static_cast<unsigned long long>(fad.ftCreationTime.dwHighDateTime) << 32) |
              fad.ftCreationTime.dwLowDateTime;
        return out != 0;
    }

    // "YYYY-MM-DD HH:MM" (local time) -> UTC FILETIME; 0 when it cannot be parsed.
    unsigned long long PresetDateToFileTime(const std::wstring& date)
    {
        SYSTEMTIME local = {};
        int y = 0, mo = 0, d = 0, h = 0, mi = 0;
        if (swscanf_s(date.c_str(), L"%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi) != 5)
            return 0;
        local.wYear = static_cast<WORD>(y);
        local.wMonth = static_cast<WORD>(mo);
        local.wDay = static_cast<WORD>(d);
        local.wHour = static_cast<WORD>(h);
        local.wMinute = static_cast<WORD>(mi);
        SYSTEMTIME utc = {};
        FILETIME ft = {};
        if (!TzSpecificLocalTimeToSystemTime(nullptr, &local, &utc) || !SystemTimeToFileTime(&utc, &ft))
            return 0;
        return (static_cast<unsigned long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    }

    std::wstring FileTimeToPresetDate(unsigned long long value)
    {
        FILETIME ft = { static_cast<DWORD>(value & 0xFFFFFFFFULL), static_cast<DWORD>(value >> 32) };
        SYSTEMTIME utc = {}, local = {};
        if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local))
            return CachePresetTimestampString();
        wchar_t buf[32] = {};
        swprintf_s(buf, L"%04d-%02d-%02d %02d:%02d",
                   local.wYear, local.wMonth, local.wDay, local.wHour, local.wMinute);
        return buf;
    }

    // Orphan profiles go to the Recycle Bin (recoverable) together with their gains.
    void RecycleBiduleProfile(const std::wstring& path)
    {
        std::wstring from;
        for (const std::wstring& p : { path, path + L".previous" })
        {
            if (CachePresetFileExists(p))
            {
                from += p;
                from.push_back(L'\0');
            }
        }
        if (from.empty())
            return;
        from.push_back(L'\0');
        SHFILEOPSTRUCTW op = {};
        op.wFunc = FO_DELETE;
        op.pFrom = from.c_str();
        op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
        if (SHFileOperationW(&op) != 0 || CachePresetFileExists(path))
            DeleteFileW(path.c_str());
        MoveGainMemorySection(FileNameOfPath(path), std::wstring());
    }

    // Aligns the metadata with the files on disk when they were changed outside the
    // bridge (e.g. caches / organ settings deleted by hand and rebuilt by Hauptwerk):
    //  - presets whose parked files no longer exist are dropped (orphan profile recycled);
    //  - when the active organ settings file was regenerated, the files in use are a
    //    new preset: it takes the first free number, keeping the active Bidule profile.
    // Returns true when the metadata changed.
    bool ReconcilePresetsWithDisk(const std::wstring& uniqueOrganId, OrganPresetMeta& meta,
                                  const std::set<int>& onDisk)
    {
        bool changed = false;
        std::wstring activeProfile = ResolveActiveBiduleProfilePath(uniqueOrganId);
        for (auto it = meta.presets.begin(); it != meta.presets.end();)
        {
            int n = it->first;
            if (n == meta.current || onDisk.count(n))
            {
                ++it;
                continue;
            }
            std::wstring profile = GetPresetBiduleProfilePath(uniqueOrganId, n);
            if (!profile.empty() && CachePresetFileExists(profile) &&
                _wcsicmp(profile.c_str(), activeProfile.c_str()) != 0)
                RecycleBiduleProfile(profile);
            printf("[CachePreset] Organ %S: Preset%02d no longer has files on disk; removed.\n",
                   uniqueOrganId.c_str(), n);
            it = meta.presets.erase(it);
            changed = true;
        }

        unsigned long long created = 0;
        if (!GetFileCreationTime64(GetPresetFilePath(uniqueOrganId, PresetFile::Config, 0), created))
        {
            // No organ settings and no cache in use. When the preset had files (it was
            // fingerprinted, or dated by an older bridge that did not fingerprint) they
            // were deleted by hand: the preset in use restarts empty with the first free
            // number, so the next files Hauptwerk writes do not inherit the name of the
            // deleted preset. A brand-new empty preset (no fingerprint, no date) is still
            // waiting for its files and is left alone.
            if (CachePresetFileExists(GetPresetFilePath(uniqueOrganId, PresetFile::Cache, 0)))
                return changed;
            const CachePresetMeta& cur = meta.presets[meta.current];
            if (cur.configCreated == 0 && cur.date.empty())
                return changed;
            int n = 1;
            while (onDisk.count(n) ||
                   (n != meta.current && CachePresetFileExists(GetPresetBiduleProfilePath(uniqueOrganId, n))))
                ++n;
            printf("[CachePreset] Organ %S: organ settings and cache deleted; Preset%02d reset to an empty Preset%02d.\n",
                   uniqueOrganId.c_str(), meta.current, n);
            meta.presets.erase(meta.current);
            meta.current = n;
            meta.presets[n] = { DefaultPresetName(n), std::wstring(), 0 };
            AdoptActiveBiduleProfileAsPreset(uniqueOrganId, n);
            return true;
        }

        CachePresetMeta& cm = meta.presets[meta.current];
        if (cm.configCreated == 0 && cm.date.empty())
        {
            // Empty preset: its organ settings were just written by Hauptwerk.
            cm.configCreated = created;
            cm.date = FileTimeToPresetDate(created);
            return true;
        }
        bool regenerated;
        if (cm.configCreated != 0)
        {
            regenerated = cm.configCreated != created;
        }
        else
        {
            // Not fingerprinted yet: the preset is stamped when it starts being used, so
            // a settings file created well after that date belongs to a later rebuild.
            const unsigned long long tolerance = 10ULL * 60ULL * 10000000ULL;
            unsigned long long stamped = PresetDateToFileTime(cm.date);
            regenerated = stamped != 0 && created > stamped + tolerance;
        }
        if (!regenerated)
        {
            if (cm.configCreated != created)
            {
                cm.configCreated = created;
                changed = true;
            }
            return changed;
        }

        int old = meta.current;
        meta.presets.erase(old);
        int n = 1;
        while (onDisk.count(n) ||
               (n != old && CachePresetFileExists(GetPresetBiduleProfilePath(uniqueOrganId, n))))
            ++n;
        meta.current = n;
        meta.presets[n] = { DefaultPresetName(n), FileTimeToPresetDate(created), created };
        AdoptActiveBiduleProfileAsPreset(uniqueOrganId, n);
        printf("[CachePreset] Organ %S: organ settings regenerated outside the bridge; Preset%02d replaced by Preset%02d.\n",
               uniqueOrganId.c_str(), old, n);
        return true;
    }

    int EnsureCurrentPreset(const std::wstring& uniqueOrganId, PresetMetaMap& all)
    {
        std::lock_guard<std::recursive_mutex> lock(PresetOpMutex());
        OrganPresetMeta& meta = all[NormalizeOrganKey(uniqueOrganId)];
        if (meta.current > 0 && IsOrganPresetParked(uniqueOrganId))
            return meta.current;
        std::set<int> onDisk = ScanPresetNumbersOnDisk(uniqueOrganId);
        if (meta.current > 0 && onDisk.count(meta.current) == 0)
        {
            if (ReconcilePresetsWithDisk(uniqueOrganId, meta, onDisk))
                SerializeAndPersistPresetMeta(all);
            return meta.current;
        }

        CachePresetMeta activeMeta;
        if (meta.current <= 0)
        {
            auto slot0 = meta.presets.find(0);
            if (slot0 != meta.presets.end())
                activeMeta = slot0->second;
            for (auto it = meta.presets.begin(); it != meta.presets.end();)
            {
                if (it->first == 0 || onDisk.count(it->first) == 0)
                    it = meta.presets.erase(it);
                else
                    ++it;
            }
        }
        else
        {
            // Parked files with the current number exist (e.g. created by hand): the
            // active files move to a new number so nothing is overwritten.
            printf("[CachePreset] Organ %S: parked files already use Preset%02d; renumbering the preset in use.\n",
                   uniqueOrganId.c_str(), meta.current);
        }

        std::wstring cacheId = MakeOrganCacheId(uniqueOrganId);
        for (int p : onDisk)
        {
            std::wstring legacy = GetBiduleProfilesDirPath() + L"\\" + cacheId + PresetInfix(p) + L".bidule";
            std::wstring target = GetPresetBiduleProfilePath(uniqueOrganId, p);
            if (!target.empty() && CachePresetFileExists(legacy) && !CachePresetFileExists(target))
                MoveBiduleProfile(legacy, target);
        }

        int n = FindFirstFreePresetNumber(uniqueOrganId);
        meta.current = n;
        if (activeMeta.name.empty())
            activeMeta.name = DefaultPresetName(n);
        unsigned long long created = 0;
        if (GetFileCreationTime64(GetPresetFilePath(uniqueOrganId, PresetFile::Config, 0), created))
        {
            activeMeta.configCreated = created;
            if (activeMeta.date.empty())
                activeMeta.date = FileTimeToPresetDate(created);
        }
        else if (activeMeta.date.empty() &&
                 CachePresetFileExists(GetPresetFilePath(uniqueOrganId, PresetFile::Cache, 0)))
        {
            activeMeta.date = CachePresetTimestampString();
        }
        meta.presets[n] = activeMeta;
        SerializeAndPersistPresetMeta(all);
        printf("[CachePreset] Organ %S: CurrentPresetUsed = %02d.\n", uniqueOrganId.c_str(), n);
        return n;
    }
}

std::wstring GetHauptwerkLogFilePath()
{
    std::wstring root = GetConfiguredHauptwerkUserDataRoot();
    if (root.empty())
        return {};
    if (root.back() == L'\\' || root.back() == L'/')
        root.pop_back();
    return root + L"\\Config0-Logs\\HauptwerkLog.html";
}

int GetCurrentCachePresetNumber(const std::wstring& uniqueOrganId)
{
    std::lock_guard<std::recursive_mutex> lock(PresetOpMutex());
    PresetMetaMap all = ParseAllPresetMeta();
    return EnsureCurrentPreset(uniqueOrganId, all);
}

std::wstring BuildCurrentPresetBiduleProfileFileName(const std::wstring& uniqueOrganId)
{
    return BuildPresetBiduleFileName(uniqueOrganId, GetCurrentCachePresetNumber(uniqueOrganId));
}

std::wstring GetCurrentCachePresetLabel(const std::wstring& uniqueOrganId)
{
    if (MakeOrganCacheId(uniqueOrganId).empty())
        return {};
    // Refreshed periodically: never wait for a preset operation in progress.
    std::unique_lock<std::recursive_mutex> lock(PresetOpMutex(), std::try_to_lock);
    PresetMetaMap all = ParseAllPresetMeta();
    int cur = all[NormalizeOrganKey(uniqueOrganId)].current;
    if (lock.owns_lock() || cur <= 0)
        cur = EnsureCurrentPreset(uniqueOrganId, all);
    if (cur <= 0)
        return {};

    std::wstring label = DefaultPresetName(cur);
    const auto& presets = all[NormalizeOrganKey(uniqueOrganId)].presets;
    auto it = presets.find(cur);
    if (it != presets.end() && !it->second.name.empty() && it->second.name != label)
        label += L" - " + it->second.name;
    // The label is shown as " [label]" in Hauptwerk's title, which is parsed back.
    for (wchar_t& c : label)
    {
        if (c == L'[') c = L'(';
        else if (c == L']') c = L')';
    }
    return label;
}

std::vector<HauptwerkCachePreset> EnumerateCachePresets(const std::wstring& uniqueOrganId)
{
    std::vector<HauptwerkCachePreset> result;
    if (MakeOrganCacheId(uniqueOrganId).empty())
        return result;

    std::lock_guard<std::recursive_mutex> lock(PresetOpMutex());
    PresetMetaMap all = ParseAllPresetMeta();
    int cur = EnsureCurrentPreset(uniqueOrganId, all);
    std::wstring activeProfile = AdoptActiveBiduleProfileAsPreset(uniqueOrganId, cur);

    std::set<int> numbers = ScanPresetNumbersOnDisk(uniqueOrganId);
    numbers.insert(cur);
    const OrganPresetMeta& meta = all[NormalizeOrganKey(uniqueOrganId)];

    for (int n : numbers)
    {
        HauptwerkCachePreset p;
        p.number = n;
        p.isCurrent = (n == cur);
        int slot = p.isCurrent ? 0 : n;
        p.filePath = GetPresetFilePath(uniqueOrganId, PresetFile::Cache, slot);
        p.hasCache = CachePresetFileExists(p.filePath);
        p.hasConfig = CachePresetFileExists(GetPresetFilePath(uniqueOrganId, PresetFile::Config, slot));
        p.hasBiduleProfile = p.isCurrent
            ? (!activeProfile.empty() && CachePresetFileExists(activeProfile))
            : CachePresetFileExists(GetPresetBiduleProfilePath(uniqueOrganId, n));
        auto mi = meta.presets.find(n);
        if (mi != meta.presets.end())
        {
            p.name = mi->second.name;
            p.date = mi->second.date;
        }
        if (p.name.empty())
            p.name = DefaultPresetName(n);
        result.push_back(p);
    }

    std::wstring listed;
    for (const auto& p : result)
    {
        wchar_t item[96] = {};
        swprintf_s(item, L" %02d%s(cache=%d cfg=%d)", p.number, p.isCurrent ? L"*" : L"",
                   p.hasCache ? 1 : 0, p.hasConfig ? 1 : 0);
        listed += item;
    }
    printf("[CachePreset] Organ %S: current Preset%02d, %zu preset(s) in metadata; listed:%S\n"
           "[CachePreset]   settings folder: %S\n[CachePreset]   cache folder:    %S\n",
           uniqueOrganId.c_str(), cur, meta.presets.size(), listed.c_str(),
           GetOrganSettingsFolderPath().c_str(), GetOrganCacheFolderPath().c_str());
    return result;
}

// ===================== Rank audio settings =====================

bool OrganAudioConfigSummary::IsTruncated() const
{
    for (const auto& [value, count] : truncationCounts)
        if (value > 1 && count > 0)
            return true;
    return false;
}

int OrganAudioConfigSummary::DominantTruncation() const
{
    int best = 0, bestCount = 0;
    for (const auto& [value, count] : truncationCounts)
        if (count > bestCount) { best = value; bestCount = count; }
    return best;
}

std::vector<RankAudioSettings> ReadRankAudioSettings(const std::wstring& configPath)
{
    std::vector<RankAudioSettings> result;
    std::wstring xml = ReadFileToWString(configPath);
    if (xml.empty())
        return result;

    const std::wstring kOpen = L"<ObjectList ObjectType=\"AudioOutputRankMapping\">";
    size_t start = xml.find(kOpen);
    if (start == std::wstring::npos)
        return result;
    start += kOpen.size();
    size_t end = xml.find(L"</ObjectList>", start);
    if (end == std::wstring::npos)
        end = xml.size();

    size_t pos = start;
    while (pos < end)
    {
        size_t o = xml.find(L"<o>", pos);
        if (o == std::wstring::npos || o >= end)
            break;
        size_t oEnd = xml.find(L"</o>", o);
        if (oEnd == std::wstring::npos || oEnd > end)
            break;
        std::wstring node = xml.substr(o + 3, oEnd - o - 3);
        pos = oEnd + 4;

        UINT rank = 0, group = 0, format = 0, trunc = 0, resn = 0;
        if (!TryGetTagValue(node, L"<utrnc>", L"</utrnc>", trunc))
            continue;   // routing-only node
        TryGetTagValue(node, L"<rank>", L"</rank>", rank);
        TryGetTagValue(node, L"<ugrp>", L"</ugrp>", group);
        TryGetTagValue(node, L"<uchfm>", L"</uchfm>", format);
        TryGetTagValue(node, L"<uresn>", L"</uresn>", resn);
        RankAudioSettings r;
        r.rank = static_cast<int>(rank);
        r.group = static_cast<int>(group);
        r.channelFormat = static_cast<int>(format);
        r.truncation = static_cast<int>(trunc);
        r.resolution = static_cast<int>(resn);
        result.push_back(r);
    }
    return result;
}

OrganAudioConfigSummary AnalyzeOrganAudioConfig(const std::wstring& uniqueOrganId, int presetNumber)
{
    OrganAudioConfigSummary s;
    int slot = 0;
    if (presetNumber > 0 && presetNumber != GetCurrentCachePresetNumber(uniqueOrganId))
        slot = presetNumber;
    s.configPath = GetPresetFilePath(uniqueOrganId, PresetFile::Config, slot);
    if (s.configPath.empty() || !CachePresetFileExists(s.configPath))
        return s;
    s.ranks = ReadRankAudioSettings(s.configPath);
    s.found = !s.ranks.empty();
    for (const auto& r : s.ranks)
    {
        ++s.truncationCounts[r.truncation];
        ++s.groupCounts[r.group];
        ++s.channelFormatCounts[r.channelFormat];
        ++s.resolutionCounts[r.resolution];
    }
    if (s.found)
    {
        std::wstring xml = ReadFileToWString(s.configPath);
        const std::wstring kMem = L"<Control_TotalMemUsageBytesWithCurrentSettings>";
        size_t m = xml.find(kMem);
        if (m != std::wstring::npos)
            s.memoryBytes = _wtof(xml.c_str() + m + kMem.size());
    }
    return s;
}

std::wstring TruncationModeLabel(int truncation)
{
    static const wchar_t* const kLabels[] = {
        L"Normal (full release samples)",
        L"Simulated dry, short decay (2' C @120 ms)",
        L"Simulated dry, med decay (2' C @150 ms)",
        L"Simulated dry, long decay (2' C @180 ms)",
        L"Simulated dry, long decay (2' C @250 ms)",
        L"Simulated dry, long decay (2' C @350 ms)",
        L"Simulated dry, long decay (2' C @500 ms)",
        L"Simulated dry, long decay (2' C @750 ms)",
        L"Simulated semi-dry, long decay (2' C @1 s)",
        L"Simulated semi-dry, long decay (2' C @1.5 s)",
        L"Simulated semi-dry, long decay (2' C @2 s)",
        L"Simulated semi-dry, long decay (2' C @2.5 s)",
        L"Simulated semi-dry, long decay (2' C @3 s)",
        L"Simulated semi-dry, long decay (2' C @3.5 s)",
        L"Simulated semi-dry, long decay (2' C @4 s)",
        L"Simulated semi-dry, long decay (2' C @4.5 s)",
        L"Simulated semi-dry, long decay (2' C @5 s)",
    };
    if (truncation >= 1 && truncation <= static_cast<int>(sizeof(kLabels) / sizeof(kLabels[0])))
        return std::to_wstring(truncation) + L" - " + kLabels[truncation - 1];
    return std::to_wstring(truncation) + L" - Unknown";
}

std::wstring FormatOrganAudioConfigSummary(const OrganAudioConfigSummary& summary)
{
    if (!summary.found)
        return L"no rank audio settings";
    auto counts = [](const std::map<int, int>& m) {
        std::wstring out;
        for (const auto& [value, count] : m)
        {
            if (!out.empty()) out += L", ";
            out += std::to_wstring(value) + L" x" + std::to_wstring(count);
        }
        return out;
    };
    std::wstring trunc;
    for (const auto& [value, count] : summary.truncationCounts)
    {
        if (!trunc.empty()) trunc += L"; ";
        trunc += TruncationModeLabel(value) + L" x" + std::to_wstring(count);
    }
    return std::to_wstring(summary.ranks.size()) + L" ranks, " +
           (summary.IsTruncated() ? L"TRUNCATED" : L"ORIGINAL") + L" samples | truncation: " + trunc +
           L" | groups: " + counts(summary.groupCounts) +
           L" | uchfm: " + counts(summary.channelFormatCounts);
}

namespace
{
    // Value used by most ranks (0 when none).
    int DominantValue(const std::map<int, int>& counts)
    {
        int best = 0, bestCount = 0;
        for (const auto& [value, count] : counts)
            if (count > bestCount) { best = value; bestCount = count; }
        return best;
    }

    // Short truncation text for a preset name: "Original", "120ms", "Semi-dry 2.5s".
    std::wstring ShortTruncationName(int truncation)
    {
        static const int kDryMs[] = { 120, 150, 180, 250, 350, 500, 750 };            // utrnc 2..8
        static const wchar_t* const kSemiDry[] = { L"1", L"1.5", L"2", L"2.5", L"3",
                                                   L"3.5", L"4", L"4.5", L"5" };       // utrnc 9..17
        if (truncation <= 1)
            return L"Original";
        if (truncation <= 8)
            return std::to_wstring(kDryMs[truncation - 2]) + L"ms";
        if (truncation <= 17)
            return std::wstring(L"Semi-dry ") + kSemiDry[truncation - 9] + L"s";
        return L"Trunc " + std::to_wstring(truncation);
    }

    // Hauptwerk sample resolution choices (uresn 1..5).
    std::wstring ResolutionName(int resolution)
    {
        static const int kBits[] = { 12, 14, 16, 20, 24 };
        if (resolution >= 1 && resolution <= 5)
            return std::to_wstring(kBits[resolution - 1]) + L" bit";
        return L"Res " + std::to_wstring(resolution);
    }

    // "10). REAR SURROUND" -> "Rear": first word of an output name, capitalized.
    std::wstring ShortOutputName(const std::wstring& name)
    {
        size_t start = name.find(L").");
        start = (start == std::wstring::npos) ? 0 : start + 2;
        while (start < name.size() && iswspace(name[start]))
            ++start;
        size_t end = start;
        while (end < name.size() && !iswspace(name[end]))
            ++end;
        std::wstring word = name.substr(start, end - start);
        for (size_t i = 0; i < word.size(); ++i)
            word[i] = i == 0 ? towupper(word[i]) : towlower(word[i]);
        return word;
    }

    struct PresetNameTraits
    {
        int number = 0;
        int truncation = 0;
        int resolution = 0;
        std::set<int> groups;
        double memoryBytes = 0.0;
    };
}

int AutoNameCachePresets(const std::wstring& uniqueOrganId)
{
    if (MakeOrganCacheId(uniqueOrganId).empty())
        return 0;
    std::lock_guard<std::recursive_mutex> lock(PresetOpMutex());
    PresetMetaMap all = ParseAllPresetMeta();
    int cur = EnsureCurrentPreset(uniqueOrganId, all);
    std::set<int> numbers = ScanPresetNumbersOnDisk(uniqueOrganId);
    if (cur > 0)
        numbers.insert(cur);

    std::vector<PresetNameTraits> traits;
    for (int n : numbers)
    {
        OrganAudioConfigSummary s = AnalyzeOrganAudioConfig(uniqueOrganId, n);
        if (!s.found)
            continue;
        PresetNameTraits t;
        t.number = n;
        t.truncation = DominantValue(s.truncationCounts);
        t.resolution = DominantValue(s.resolutionCounts);
        for (const auto& [group, count] : s.groupCounts)
            t.groups.insert(group);
        t.memoryBytes = s.memoryBytes;
        traits.push_back(t);
    }
    if (traits.empty())
        return 0;

    OrganPresetMeta& meta = all[NormalizeOrganKey(uniqueOrganId)];
    auto isDefaultName = [&](int n) {
        auto it = meta.presets.find(n);
        return it == meta.presets.end() || it->second.name.empty() || it->second.name == DefaultPresetName(n);
    };
    bool anyDefault = false;
    for (const auto& t : traits)
        anyDefault = anyDefault || isDefaultName(t.number);
    if (!anyDefault)
        return 0;

    // Perspective of an audio group: the physical outputs it plays through.
    std::map<int, std::vector<std::wstring>> groupNames;
    for (const auto& [id, g] : ReadAudioGroupOutputs())
    {
        for (const auto& o : g.outputs)
        {
            std::wstring w = ShortOutputName(o.name);
            if (!w.empty())
                groupNames[id].push_back(w);
        }
        if (groupNames[id].empty() && !g.name.empty())
            groupNames[id].push_back(ShortOutputName(g.name));
    }

    std::map<int, std::wstring> names;
    std::map<int, std::vector<std::wstring>> details;
    for (const auto& t : traits)
    {
        names[t.number] = ShortTruncationName(t.truncation);
        std::vector<std::wstring> words;
        for (int g : t.groups)
        {
            auto gi = groupNames.find(g);
            std::vector<std::wstring> fallback{ L"Group " + std::to_wstring(g) };
            for (const auto& w : (gi != groupNames.end() && !gi->second.empty()) ? gi->second : fallback)
                if (std::find(words.begin(), words.end(), w) == words.end())
                    words.push_back(w);
        }
        std::wstring persp;
        for (const auto& w : words)
            persp += (persp.empty() ? L"" : L"+") + w;
        if (!persp.empty())
            details[t.number].push_back(persp);
        if (t.resolution > 0)
            details[t.number].push_back(ResolutionName(t.resolution));
    }
    auto fullName = [&](int n) {
        std::wstring s = names[n], d;
        for (const auto& part : details[n])
            d += (d.empty() ? L"" : L", ") + part;
        return d.empty() ? s : s + L" (" + d + L")";
    };
    // Presets still named alike are told apart by their memory usage.
    std::map<int, std::wstring> finalNames;
    for (const auto& t : traits)
    {
        bool duplicate = false;
        for (const auto& o : traits)
            duplicate = duplicate || (o.number != t.number && fullName(o.number) == fullName(t.number));
        finalNames[t.number] = fullName(t.number);
        if (duplicate && t.memoryBytes > 0.0)
        {
            wchar_t mem[32] = {};
            swprintf_s(mem, L"%.1f GB", t.memoryBytes / (1024.0 * 1024.0 * 1024.0));
            details[t.number].push_back(mem);
            finalNames[t.number] = fullName(t.number);
            details[t.number].pop_back();
        }
    }

    int renamed = 0;
    for (const auto& t : traits)
    {
        if (!isDefaultName(t.number))
            continue;
        CachePresetMeta& m = meta.presets[t.number];
        m.name = finalNames[t.number];
        if (m.date.empty())
            m.date = CachePresetTimestampString();
        printf("[CachePreset] Organ %S: Preset%02d auto-named '%S'.\n", uniqueOrganId.c_str(), t.number, m.name.c_str());
        ++renamed;
    }
    if (renamed > 0)
        SerializeAndPersistPresetMeta(all);
    return renamed;
}

std::map<int, AudioGroupOutputs> ReadAudioGroupOutputs()
{
    std::map<int, AudioGroupOutputs> result;

    std::wstring userDataRoot = s_rootHauptwerkUserData;
    if (userDataRoot.empty())
    {
        std::wstring xml;
        if (TryReadSettingsXml(xml))
        {
            std::wstring opts;
            if (TryGetSection(xml, L"Options", opts))
                TryGetTagStringValue(opts, L"<RootFolder_HauptwerkUserData>",
                                     L"</RootFolder_HauptwerkUserData>", userDataRoot);
        }
    }
    if (userDataRoot.empty())
        return result;
    if (userDataRoot.back() == L'\\' || userDataRoot.back() == L'/')
        userDataRoot.pop_back();

    std::wstring hwXml = ReadFileToWString(userDataRoot + L"\\Config0-GeneralSettings\\Config.Config_Hauptwerk_xml");
    if (hwXml.empty())
        return result;

    auto forEachObject = [&hwXml](const wchar_t* objectType, const std::function<void(const std::wstring&)>& fn)
    {
        std::wstring open = std::wstring(L"<ObjectList ObjectType=\"") + objectType + L"\">";
        size_t start = hwXml.find(open);
        if (start == std::wstring::npos)
            return;
        start += open.size();
        size_t end = hwXml.find(L"</ObjectList>", start);
        if (end == std::wstring::npos)
            end = hwXml.size();
        size_t pos = start;
        while (pos < end)
        {
            size_t o = hwXml.find(L"<o>", pos);
            if (o == std::wstring::npos || o >= end)
                break;
            size_t oEnd = hwXml.find(L"</o>", o);
            if (oEnd == std::wstring::npos || oEnd > end)
                break;
            fn(hwXml.substr(o + 3, oEnd - o - 3));
            pos = oEnd + 4;
        }
    };

    forEachObject(L"AudioOutputSystem", [&result](const std::wstring& node)
    {
        UINT id = 0;
        if (!TryGetTagValue(node, L"<id>", L"</id>", id))
            return;
        AudioGroupOutputs& g = result[static_cast<int>(id)];
        g.group = static_cast<int>(id);
        TryGetTagStringValue(node, L"<nam>", L"</nam>", g.name);
    });

    std::map<int, AudioPhysicalOutput> physical;
    std::map<int, std::vector<int>> groupOutputIds;
    forEachObject(L"AudioOutputUnit", [&physical, &groupOutputIds](const std::wstring& node)
    {
        UINT id = 0;
        if (!TryGetTagValue(node, L"<id>", L"</id>", id))
            return;
        UINT grp = 0;
        if (TryGetTagValue(node, L"<grp>", L"</grp>", grp))
        {
            std::vector<int>& ids = groupOutputIds[static_cast<int>(grp)];
            for (int n = 1; n <= 32; ++n)
            {
                std::wstring open = L"<ax" + std::to_wstring(n) + L"out>";
                std::wstring close = L"</ax" + std::to_wstring(n) + L"out>";
                UINT out = 0;
                if (TryGetTagValue(node, open.c_str(), close.c_str(), out))
                    ids.push_back(static_cast<int>(out));
            }
            return;
        }
        AudioPhysicalOutput p;
        p.id = static_cast<int>(id);
        TryGetTagStringValue(node, L"<nam>", L"</nam>", p.name);
        UINT ch = 0;
        if (TryGetTagValue(node, L"<ch1dvch>", L"</ch1dvch>", ch))
            p.firstChannel = static_cast<int>(ch);
        physical[p.id] = p;
    });

    for (const auto& [grp, ids] : groupOutputIds)
    {
        AudioGroupOutputs& g = result[grp];
        g.group = grp;
        for (int id : ids)
        {
            auto it = physical.find(id);
            if (it != physical.end())
                g.outputs.push_back(it->second);
        }
    }
    return result;
}

bool ParkActivePresetForRebuild(const std::wstring& uniqueOrganId, int& outParkedNumber, std::wstring& errorMessage)
{
    outParkedNumber = 0;
    std::lock_guard<std::recursive_mutex> lock(PresetOpMutex());
    PresetMetaMap all = ParseAllPresetMeta();
    int cur = EnsureCurrentPreset(uniqueOrganId, all);

    std::wstring activeCache = GetPresetFilePath(uniqueOrganId, PresetFile::Cache, 0);
    std::wstring activeConfig = GetPresetFilePath(uniqueOrganId, PresetFile::Config, 0);
    std::wstring activeBackup = GetPresetFilePath(uniqueOrganId, PresetFile::Backup, 0);
    if (activeCache.empty() || activeConfig.empty())
    {
        errorMessage = L"Hauptwerk folders or organ ID could not be resolved.";
        return false;
    }

    bool hasCache = CachePresetFileExists(activeCache);
    bool hasConfig = CachePresetFileExists(activeConfig);
    if (!hasCache && !hasConfig)
    {
        errorMessage = L"No active cache or organ settings file to preserve.";
        return true;
    }

    std::wstring presetCache = GetPresetFilePath(uniqueOrganId, PresetFile::Cache, cur);
    std::wstring presetConfig = GetPresetFilePath(uniqueOrganId, PresetFile::Config, cur);
    std::wstring presetBackup = GetPresetFilePath(uniqueOrganId, PresetFile::Backup, cur);

    if (hasConfig && !MoveFileWithRetry(activeConfig, presetConfig, 0, 3000))
    {
        wchar_t buf[160] = {};
        swprintf_s(buf, L"Could not park the organ settings file (error %lu).", GetLastError());
        errorMessage = buf;
        return false;
    }
    if (hasCache && !MoveFileWithRetry(activeCache, presetCache, 0, 3000))
    {
        wchar_t buf[160] = {};
        swprintf_s(buf, L"Could not park the cache file (error %lu).", GetLastError());
        errorMessage = buf;
        if (hasConfig)
            MoveFileWithRetry(presetConfig, activeConfig, 0, 3000);
        return false;
    }
    if (CachePresetFileExists(activeBackup))
        CopyFileW(activeBackup.c_str(), presetBackup.c_str(), FALSE);

    SetOrganPresetParked(uniqueOrganId, true);
    outParkedNumber = cur;
    return true;
}

bool CommitRebuiltPreset(const std::wstring& uniqueOrganId, int parkedNumber, int& outNewNumber)
{
    outNewNumber = 0;
    if (parkedNumber <= 0)
        return false;
    std::lock_guard<std::recursive_mutex> lock(PresetOpMutex());
    SetOrganPresetParked(uniqueOrganId, false);

    // The parked preset keeps its Bidule profile under its own preset name; the
    // new preset starts from the Default profile and is saved at unload.
    AdoptActiveBiduleProfileAsPreset(uniqueOrganId, parkedNumber);
    SaveInstalledOrganBiduleProfile(uniqueOrganId, L"");

    PresetMetaMap all = ParseAllPresetMeta();
    OrganPresetMeta& meta = all[NormalizeOrganKey(uniqueOrganId)];
    if (meta.presets.find(parkedNumber) == meta.presets.end())
        meta.presets[parkedNumber] = { DefaultPresetName(parkedNumber), CachePresetTimestampString() };

    int n = FindFirstFreePresetNumber(uniqueOrganId);
    meta.current = n;
    meta.presets[n] = { DefaultPresetName(n), CachePresetTimestampString() };
    SerializeAndPersistPresetMeta(all);
    outNewNumber = n;
    return true;
}

bool RollbackParkedPreset(const std::wstring& uniqueOrganId, int parkedNumber, int committedNumber,
                          std::wstring& errorMessage)
{
    if (parkedNumber <= 0)
        return true;
    std::lock_guard<std::recursive_mutex> lock(PresetOpMutex());

    std::wstring activeCache = GetPresetFilePath(uniqueOrganId, PresetFile::Cache, 0);
    std::wstring activeConfig = GetPresetFilePath(uniqueOrganId, PresetFile::Config, 0);
    std::wstring presetCache = GetPresetFilePath(uniqueOrganId, PresetFile::Cache, parkedNumber);
    std::wstring presetConfig = GetPresetFilePath(uniqueOrganId, PresetFile::Config, parkedNumber);
    std::wstring presetBackup = GetPresetFilePath(uniqueOrganId, PresetFile::Backup, parkedNumber);

    if (committedNumber > 0 && (CachePresetFileExists(activeCache) || CachePresetFileExists(activeConfig)))
    {
        errorMessage = L"Hauptwerk already wrote files for the new preset; it is kept.";
        return false;
    }

    bool ok = true;
    if (CachePresetFileExists(presetCache))
    {
        // An aborted rebuild may leave an incomplete cache behind.
        if (CachePresetFileExists(activeCache))
            DeleteFileW(activeCache.c_str());
        if (!MoveFileWithRetry(presetCache, activeCache, 0, 5000))
        {
            wchar_t buf[160] = {};
            swprintf_s(buf, L"Could not restore the cache file (error %lu).", GetLastError());
            errorMessage = buf;
            ok = false;
        }
    }
    if (CachePresetFileExists(presetConfig) &&
        !MoveFileWithRetry(presetConfig, activeConfig, MOVEFILE_REPLACE_EXISTING, 5000))
    {
        wchar_t buf[160] = {};
        swprintf_s(buf, L"Could not restore the organ settings file (error %lu).", GetLastError());
        errorMessage = buf;
        ok = false;
    }
    if (ok && CachePresetFileExists(presetBackup))
        DeleteFileW(presetBackup.c_str());

    if (committedNumber > 0)
    {
        PresetMetaMap all = ParseAllPresetMeta();
        OrganPresetMeta& meta = all[NormalizeOrganKey(uniqueOrganId)];
        meta.current = parkedNumber;
        meta.presets.erase(committedNumber);
        SerializeAndPersistPresetMeta(all);
        std::wstring profile = GetPresetBiduleProfilePath(uniqueOrganId, parkedNumber);
        if (CachePresetFileExists(profile))
            SaveInstalledOrganBiduleProfile(uniqueOrganId, FileNameOfPath(profile));
    }
    if (ok)
        SetOrganPresetParked(uniqueOrganId, false);
    return ok;
}

bool SwitchToCachePreset(const std::wstring& uniqueOrganId, int presetNumber, std::wstring& errorMessage,
                         std::wstring& warningMessage)
{
    warningMessage.clear();
    std::lock_guard<std::recursive_mutex> lock(PresetOpMutex());
    PresetMetaMap all = ParseAllPresetMeta();
    int cur = EnsureCurrentPreset(uniqueOrganId, all);
    if (presetNumber == cur)
    {
        errorMessage = L"This preset is already in use.";
        return false;
    }

    std::wstring aCache = GetPresetFilePath(uniqueOrganId, PresetFile::Cache, 0);
    std::wstring aConfig = GetPresetFilePath(uniqueOrganId, PresetFile::Config, 0);
    std::wstring aBackup = GetPresetFilePath(uniqueOrganId, PresetFile::Backup, 0);
    std::wstring cCache = GetPresetFilePath(uniqueOrganId, PresetFile::Cache, cur);
    std::wstring cConfig = GetPresetFilePath(uniqueOrganId, PresetFile::Config, cur);
    std::wstring cBackup = GetPresetFilePath(uniqueOrganId, PresetFile::Backup, cur);
    std::wstring tCache = GetPresetFilePath(uniqueOrganId, PresetFile::Cache, presetNumber);
    std::wstring tConfig = GetPresetFilePath(uniqueOrganId, PresetFile::Config, presetNumber);
    std::wstring tBackup = GetPresetFilePath(uniqueOrganId, PresetFile::Backup, presetNumber);
    if (aCache.empty() || aConfig.empty())
    {
        errorMessage = L"Hauptwerk folders or organ ID could not be resolved.";
        return false;
    }

    bool targetHasCache = CachePresetFileExists(tCache);
    bool targetHasConfig = CachePresetFileExists(tConfig);
    if (!targetHasCache && !targetHasConfig)
    {
        errorMessage = L"The selected preset has no files on disk.";
        return false;
    }

    AdoptActiveBiduleProfileAsPreset(uniqueOrganId, cur);

    struct MoveStep { std::wstring from, to; };
    std::vector<MoveStep> done;
    bool copiedConfig = false;
    auto move = [&done](const std::wstring& from, const std::wstring& to) -> bool
    {
        if (!MoveFileWithRetry(from, to, 0, 10000))
            return false;
        done.push_back({ from, to });
        return true;
    };
    auto fail = [&](const wchar_t* what) -> bool
    {
        DWORD e = GetLastError();
        for (auto it = done.rbegin(); it != done.rend(); ++it)
            MoveFileWithRetry(it->to, it->from, 0, 5000);
        if (copiedConfig)
            DeleteFileW(cConfig.c_str());
        wchar_t buf[256] = {};
        swprintf_s(buf, L"%s (error %lu). Nothing was changed.", what, e);
        errorMessage = buf;
        return false;
    };

    // 1. Park the files of the preset in use.
    if (CachePresetFileExists(aConfig))
    {
        if (targetHasConfig)
        {
            if (!move(aConfig, cConfig))
                return fail(L"Could not park the active organ settings file");
        }
        else
        {
            // Preset of the old cache-only scheme: it keeps using the current
            // settings, which also stay archived with the preset in use.
            copiedConfig = CopyFileW(aConfig.c_str(), cConfig.c_str(), TRUE) != FALSE;
            warningMessage = L"The selected preset only has a cache file (older format). The current organ settings "
                             L"were kept, so Hauptwerk may rebuild the cache on the next load.";
        }
    }
    if (CachePresetFileExists(aCache) && !move(aCache, cCache))
        return fail(L"Could not park the active cache file (is the organ still loaded?)");

    // 2. Promote the selected preset.
    if (targetHasConfig && !move(tConfig, aConfig))
        return fail(L"Could not activate the organ settings file of the preset");
    if (targetHasCache && !move(tCache, aCache))
        return fail(L"Could not activate the cache file of the preset");

    // 3. Backups: the parked preset keeps a copy, the promoted preset brings its own.
    if (CachePresetFileExists(aBackup))
        CopyFileW(aBackup.c_str(), cBackup.c_str(), FALSE);
    if (targetHasConfig)
    {
        if (CachePresetFileExists(tBackup))
            MoveFileExW(tBackup.c_str(), aBackup.c_str(), MOVEFILE_REPLACE_EXISTING);
        else
            CopyFileW(aConfig.c_str(), aBackup.c_str(), FALSE);
    }

    OrganPresetMeta& meta = all[NormalizeOrganKey(uniqueOrganId)];
    meta.current = presetNumber;
    if (meta.presets.find(presetNumber) == meta.presets.end())
        meta.presets[presetNumber] = { DefaultPresetName(presetNumber), CachePresetTimestampString() };
    SerializeAndPersistPresetMeta(all);

    // Bidule follows the preset; without a saved profile the Default flow is used.
    std::wstring profile = GetPresetBiduleProfilePath(uniqueOrganId, presetNumber);
    SaveInstalledOrganBiduleProfile(uniqueOrganId, CachePresetFileExists(profile) ? FileNameOfPath(profile) : L"");
    printf("[CachePreset] Organ %S: switched from Preset%02d to Preset%02d.\n", uniqueOrganId.c_str(), cur, presetNumber);
    return true;
}

bool DeleteCachePreset(const std::wstring& uniqueOrganId, int presetNumber, std::wstring& errorMessage)
{
    std::lock_guard<std::recursive_mutex> lock(PresetOpMutex());
    PresetMetaMap all = ParseAllPresetMeta();
    int cur = EnsureCurrentPreset(uniqueOrganId, all);
    if (presetNumber == cur)
    {
        errorMessage = L"The preset in use cannot be deleted. Load another preset first.";
        return false;
    }

    for (PresetFile kind : { PresetFile::Cache, PresetFile::Config, PresetFile::Backup })
    {
        std::wstring path = GetPresetFilePath(uniqueOrganId, kind, presetNumber);
        if (CachePresetFileExists(path) && !DeleteFileW(path.c_str()))
        {
            wchar_t buf[160] = {};
            swprintf_s(buf, L"Failed to delete '%s' (error %lu).", FileNameOfPath(path).c_str(), GetLastError());
            errorMessage = buf;
            return false;
        }
    }

    std::wstring profile = GetPresetBiduleProfilePath(uniqueOrganId, presetNumber);
    if (CachePresetFileExists(profile))
        DeleteBiduleProfile(profile);

    all[NormalizeOrganKey(uniqueOrganId)].presets.erase(presetNumber);
    SerializeAndPersistPresetMeta(all);
    return true;
}

namespace
{
    bool SameFilePath(const std::wstring& a, const std::wstring& b)
    {
        return _wcsicmp(a.c_str(), b.c_str()) == 0;
    }

    // "<stem> (PresetNN).bidule" files in the profiles folder.
    std::vector<std::wstring> FindPresetBiduleProfilesByStem(const std::wstring& stem)
    {
        std::vector<std::wstring> out;
        if (stem.empty())
            return out;
        const std::wstring prefix = stem + L" (Preset";
        const std::wstring suffix = L").bidule";
        const std::wstring dir = GetBiduleProfilesDirPath();

        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((dir + L"\\" + prefix + L"*" + suffix).c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE)
            return out;
        do
        {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                continue;
            std::wstring name = fd.cFileName;
            if (name.size() <= prefix.size() + suffix.size() ||
                _wcsnicmp(name.c_str(), prefix.c_str(), prefix.size()) != 0 ||
                _wcsicmp(name.c_str() + name.size() - suffix.size(), suffix.c_str()) != 0)
                continue;
            std::wstring digits = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
            if (digits.find_first_not_of(L"0123456789") != std::wstring::npos)
                continue;
            out.push_back(dir + L"\\" + name);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        return out;
    }

    // "<organ name> (PresetNN).bidule" files of the organ in the profiles folder.
    std::vector<std::wstring> FindPresetBiduleProfiles(const std::wstring& uniqueOrganId)
    {
        const std::wstring sample = BuildPresetBiduleFileName(uniqueOrganId, 1);
        const std::wstring sampleSuffix = L" (Preset01).bidule";
        if (sample.size() <= sampleSuffix.size())
            return {};
        return FindPresetBiduleProfilesByStem(sample.substr(0, sample.size() - sampleSuffix.size()));
    }
}

std::vector<std::wstring> ListOrganBiduleProfileFiles(const std::wstring& uniqueOrganId)
{
    std::vector<std::wstring> files;
    std::wstring active = ResolveActiveBiduleProfilePath(uniqueOrganId);
    if (!active.empty() && !IsDefaultBiduleProfilePath(active) && CachePresetFileExists(active))
        files.push_back(active);
    for (const auto& f : FindPresetBiduleProfiles(uniqueOrganId))
        if (std::none_of(files.begin(), files.end(), [&](const std::wstring& x) { return SameFilePath(x, f); }))
            files.push_back(f);
    return files;
}

bool ReconcileOrganBiduleProfiles(const std::wstring& uniqueOrganId)
{
    if (uniqueOrganId.empty())
        return false;
    std::lock_guard<std::recursive_mutex> lock(PresetOpMutex());
    InstalledOrganInfo organ;
    if (!FindInstalledOrganByUid(uniqueOrganId, organ))
        return false;

    bool changed = false;
    std::wstring active = ResolveActiveBiduleProfilePath(uniqueOrganId);
    // Absolute paths of an older install are migrated at load, so the copy in the
    // current profiles folder counts too.
    if (!active.empty() && !CachePresetFileExists(active) &&
        !CachePresetFileExists(GetBiduleProfilesDirPath() + L"\\" + FileNameOfPath(active)))
    {
        printf("[Bidule] Organ %S: profile '%S' no longer exists; association cleared.\n",
               uniqueOrganId.c_str(), FileNameOfPath(active).c_str());
        MoveGainMemorySection(FileNameOfPath(active), std::wstring());
        SaveInstalledOrganBiduleProfile(uniqueOrganId, L"");
        changed = true;
    }

    // Parked presets still listing a deleted profile.
    PresetMetaMap all = ParseAllPresetMeta();
    auto it = all.find(NormalizeOrganKey(uniqueOrganId));
    if (it != all.end())
    {
        for (const auto& [n, m] : it->second.presets)
        {
            if (n == it->second.current || m.bidule.empty())
                continue;
            std::wstring name = FileNameOfPath(m.bidule);
            if (!CachePresetFileExists(GetBiduleProfilesDirPath() + L"\\" + name))
            {
                printf("[Bidule] Organ %S: Preset%02d profile '%S' no longer exists; entry cleared.\n",
                       uniqueOrganId.c_str(), n, name.c_str());
                MoveGainMemorySection(name, std::wstring());
                changed = true;
            }
        }
        if (changed)
            SerializeAndPersistPresetMeta(all);
    }
    return changed;
}

int ClearOrganBiduleProfiles(const std::wstring& uniqueOrganId, bool deleteFiles)
{
    std::lock_guard<std::recursive_mutex> lock(PresetOpMutex());
    int deleted = 0;
    if (deleteFiles)
    {
        for (const auto& f : ListOrganBiduleProfileFiles(uniqueOrganId))
        {
            DeleteBiduleProfile(f);
            if (CachePresetFileExists(f))
                printf("[Bidule] Could not delete '%S' (error %lu).\n", f.c_str(), GetLastError());
            else
                ++deleted;
        }
    }
    SaveInstalledOrganBiduleProfile(uniqueOrganId, L"");
    SerializeAndPersistPresetMeta(ParseAllPresetMeta());
    printf("[Bidule] Organ %S: Bidule profiles cleared (%d file(s) deleted).\n", uniqueOrganId.c_str(), deleted);
    return deleted;
}

// ----- Bidule profiles of uninstalled organs -----
namespace
{
    struct OrganBiduleEntry
    {
        std::wstring key;
        std::wstring name;
        std::wstring displayName;
        std::wstring uniqueOrganId;
        std::wstring biduleProfile;
        std::vector<std::wstring> presetProfiles;
    };

    // <Organ> entries of an InstalledOrgans fragment (cache or Settings.xml).
    std::vector<OrganBiduleEntry> ParseOrganBiduleEntries(const std::wstring& xml)
    {
        std::vector<OrganBiduleEntry> out;
        size_t pos = 0;
        while (true)
        {
            size_t organStart = xml.find(L"<Organ id=\"", pos);
            if (organStart == std::wstring::npos)
                break;
            size_t openEnd = xml.find(L'>', organStart);
            size_t closeStart = (openEnd == std::wstring::npos) ? std::wstring::npos : xml.find(L"</Organ>", openEnd);
            if (closeStart == std::wstring::npos)
                break;

            std::wstring openTag = xml.substr(organStart, openEnd - organStart + 1);
            std::wstring content = xml.substr(openEnd + 1, closeStart - openEnd - 1);
            OrganBiduleEntry e;

            size_t dp = openTag.find(L"displayName=\"");
            if (dp != std::wstring::npos)
            {
                dp += 13;
                size_t de = openTag.find(L'"', dp);
                if (de != std::wstring::npos)
                    e.displayName = openTag.substr(dp, de - dp);
            }

            size_t firstChild = content.find(L'<');
            std::wstring nameBlock = content.substr(0, firstChild == std::wstring::npos ? content.size() : firstChild);
            size_t nf = nameBlock.find_first_not_of(L" \t\r\n");
            size_t nl = nameBlock.find_last_not_of(L" \t\r\n");
            if (nf != std::wstring::npos)
                e.name = nameBlock.substr(nf, nl - nf + 1);

            TryGetTagStringValue(content, L"<Identification_UniqueOrganID>", L"</Identification_UniqueOrganID>", e.uniqueOrganId);
            TryGetTagStringValue(content, L"<BiduleProfile>", L"</BiduleProfile>", e.biduleProfile);

            size_t ps = content.find(L"<Presets");
            size_t pe = (ps == std::wstring::npos) ? std::wstring::npos : content.find(L"</Presets>", ps);
            if (pe != std::wstring::npos)
            {
                const std::wstring presets = content.substr(ps, pe - ps);
                const std::wstring attr = L" bidule=\"";
                size_t ap = 0;
                while ((ap = presets.find(attr, ap)) != std::wstring::npos)
                {
                    ap += attr.size();
                    size_t ae = presets.find(L'"', ap);
                    if (ae == std::wstring::npos)
                        break;
                    std::wstring value = CachePresetXmlUnescapeAttr(presets.substr(ap, ae - ap));
                    if (!value.empty())
                        e.presetProfiles.push_back(value);
                    ap = ae + 1;
                }
            }

            e.key = e.uniqueOrganId.empty() ? e.name : NormalizeOrganKey(e.uniqueOrganId);
            if (!e.name.empty())
                out.push_back(e);
            pos = closeStart + 8;
        }
        return out;
    }

    std::wstring OrganDefinitionsDirPath()
    {
        std::wstring root = s_rootHauptwerkSampleSets;
        if (root.empty())
        {
            std::wstring xml, opts;
            if (TryReadSettingsXml(xml) && TryGetSection(xml, L"Options", opts))
                TryGetTagStringValue(opts, L"<RootFolder_HauptwerkSampleSetsAndComponents>",
                                     L"</RootFolder_HauptwerkSampleSetsAndComponents>", root);
        }
        while (!root.empty() && (root.back() == L'\\' || root.back() == L'/'))
            root.pop_back();
        return root.empty() ? std::wstring() : root + L"\\OrganDefinitions";
    }

    // True only when the definitions folder is reachable and the organ file is gone,
    // so an unreachable drive is never mistaken for an uninstall.
    bool IsOrganDefinitionRemoved(const std::wstring& organName)
    {
        std::wstring dir = OrganDefinitionsDirPath();
        if (dir.empty() || organName.empty())
            return false;
        DWORD attrs = GetFileAttributesW(dir.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
            return false;
        std::wstring file = dir + L"\\" + organName + L".Organ_Hauptwerk_xml";
        if (GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES)
            return false;
        DWORD err = GetLastError();
        return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
    }

    std::wstring BiduleProfileInProfilesDir(const std::wstring& profile)
    {
        std::wstring name = FileNameOfPath(profile);
        return name.empty() ? std::wstring() : GetBiduleProfilesDirPath() + L"\\" + name;
    }

    // Profile files left by a removed organ; templates and profiles referenced by an
    // installed organ are never included.
    std::vector<std::wstring> CollectRemovedOrganBiduleFiles(const OrganBiduleEntry& organ,
                                                             const std::vector<OrganBiduleEntry>& installed)
    {
        std::vector<std::wstring> files;
        auto usedByInstalled = [&](const std::wstring& fileName) {
            for (const auto& c : installed)
            {
                if (_wcsicmp(FileNameOfPath(c.biduleProfile).c_str(), fileName.c_str()) == 0)
                    return true;
                for (const auto& p : c.presetProfiles)
                    if (_wcsicmp(FileNameOfPath(p).c_str(), fileName.c_str()) == 0)
                        return true;
            }
            return false;
        };
        auto add = [&](const std::wstring& path) {
            if (path.empty() || IsDefaultBiduleProfilePath(path) || !CachePresetFileExists(path))
                return;
            std::wstring fileName = FileNameOfPath(path);
            if (_wcsicmp(fileName.c_str(), L"Empty.bidule") == 0 || usedByInstalled(fileName))
                return;
            if (std::none_of(files.begin(), files.end(), [&](const std::wstring& x) { return SameFilePath(x, path); }))
                files.push_back(path);
        };

        add(BiduleProfileInProfilesDir(organ.biduleProfile));
        for (const auto& p : organ.presetProfiles)
            add(BiduleProfileInProfilesDir(p));
        std::wstring stem = SanitizeProfileFileStem(organ.name);
        if (!stem.empty())
        {
            add(GetBiduleProfilesDirPath() + L"\\" + stem + L".bidule");
            for (const auto& f : FindPresetBiduleProfilesByStem(stem))
                add(f);
        }
        if (!organ.uniqueOrganId.empty())
            for (const auto& f : FindPresetBiduleProfilesByStem(MakeOrganCacheId(organ.uniqueOrganId)))
                add(f);
        return files;
    }

    std::mutex s_removedOrganPromptMutex;
    std::set<std::wstring> s_removedOrganPrompted;

    // ----- Leftover files of uninstalled organs -----
    // Hauptwerk does not delete an organ's settings and caches when the organ is
    // uninstalled: every configuration (Config0..N) keeps OrganIDnnnnnn* files,
    // the parked presets included, next to the bridge's Config_patch backups and
    // Bidule profiles. Its saved combinations stay in OrganCombinations\OrganIDnnnnnn.
    enum class LeftoverKind { Hauptwerk, Combinations, Bridge, Bidule };

    struct LeftoverFile
    {
        std::wstring path;
        std::wstring label;
        std::wstring organKey;      // empty for Bidule profiles matched by organ name only
        unsigned long long size = 0;
        LeftoverKind kind = LeftoverKind::Hauptwerk;
        bool directory = false;
    };

    std::wstring ParentDirOf(const std::wstring& path)
    {
        size_t sep = path.find_last_of(L"\\/");
        return (sep == std::wstring::npos) ? std::wstring() : path.substr(0, sep);
    }

    // Config0-OrganSettings, Config1-OrganSettings, ... (one per Hauptwerk configuration).
    std::vector<std::wstring> HauptwerkConfigDirs(const std::wstring& root, const wchar_t* suffix)
    {
        std::vector<std::wstring> dirs;
        if (root.empty())
            return dirs;
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((root + L"\\Config*" + suffix).c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE)
            return dirs;
        do
        {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                dirs.push_back(root + L"\\" + fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        return dirs;
    }

    std::vector<std::pair<std::wstring, LeftoverKind>> OrganIdFileDirs()
    {
        std::vector<std::pair<std::wstring, LeftoverKind>> dirs;
        for (const auto& d : HauptwerkConfigDirs(ParentDirOf(GetOrganSettingsFolderPath()), L"-OrganSettings"))
            dirs.emplace_back(d, LeftoverKind::Hauptwerk);
        for (const auto& d : HauptwerkConfigDirs(ParentDirOf(GetOrganCacheFolderPath()), L"-OrganCaches"))
            dirs.emplace_back(d, LeftoverKind::Hauptwerk);
        dirs.emplace_back(GetSettingsDirPath() + L"\\Config_patch\\Backup", LeftoverKind::Bridge);
        return dirs;
    }

    // Organ key ("2212") of an "OrganIDnnnnnn..." file name; empty for any other file.
    std::wstring OrganKeyOfFileName(const std::wstring& name)
    {
        if (_wcsnicmp(name.c_str(), L"OrganID", 7) != 0)
            return {};
        size_t end = 7;
        while (end < name.size() && name[end] >= L'0' && name[end] <= L'9')
            ++end;
        return (end == 7) ? std::wstring() : NormalizeOrganKey(name.substr(7, end - 7));
    }

    void MeasureDirectory(const std::wstring& dir, unsigned long long& bytes, int& files)
    {
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE)
            return;
        do
        {
            std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..")
                continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                MeasureDirectory(dir + L"\\" + name, bytes, files);
            else
            {
                bytes += (static_cast<unsigned long long>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                ++files;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    template <typename Pred>
    void CollectOrganIdFiles(Pred acceptKey, std::vector<LeftoverFile>& out)
    {
        for (const auto& [dir, kind] : OrganIdFileDirs())
        {
            WIN32_FIND_DATAW fd{};
            HANDLE h = FindFirstFileW((dir + L"\\OrganID*").c_str(), &fd);
            if (h == INVALID_HANDLE_VALUE)
                continue;
            do
            {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                    continue;
                std::wstring name = fd.cFileName;
                std::wstring key = OrganKeyOfFileName(name);
                if (key.empty() || !acceptKey(key))
                    continue;
                LeftoverFile f;
                f.path = dir + L"\\" + name;
                f.label = (kind == LeftoverKind::Bridge ? std::wstring(L"Config_patch\\Backup") : FileNameOfPath(dir)) + L"\\" + name;
                f.organKey = key;
                f.size = (static_cast<unsigned long long>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                f.kind = kind;
                out.push_back(f);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }

        // OrganCombinations\OrganIDnnnnnn folders (combination sets of the organ).
        const std::wstring combDir = ParentDirOf(GetOrganSettingsFolderPath()) + L"\\OrganCombinations";
        WIN32_FIND_DATAW fd{};
        HANDLE h = ParentDirOf(GetOrganSettingsFolderPath()).empty() ? INVALID_HANDLE_VALUE
                 : FindFirstFileW((combDir + L"\\OrganID*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE)
            return;
        do
        {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                continue;
            std::wstring name = fd.cFileName;
            std::wstring key = OrganKeyOfFileName(name);
            if (key.empty() || name.find_first_not_of(L"0123456789", 7) != std::wstring::npos || !acceptKey(key))
                continue;
            LeftoverFile f;
            f.path = combDir + L"\\" + name;
            int count = 0;
            MeasureDirectory(f.path, f.size, count);
            f.label = L"OrganCombinations\\" + name + L" (" + std::to_wstring(count) + L" file(s))";
            f.organKey = key;
            f.kind = LeftoverKind::Combinations;
            f.directory = true;
            out.push_back(f);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    void AddBiduleLeftover(const std::wstring& path, const std::wstring& organKey, std::vector<LeftoverFile>& out)
    {
        if (std::any_of(out.begin(), out.end(), [&](const LeftoverFile& f) { return SameFilePath(f.path, path); }))
            return;
        LeftoverFile f;
        f.path = path;
        f.label = FileNameOfPath(path);
        f.organKey = organKey;
        f.kind = LeftoverKind::Bidule;
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
            f.size = (static_cast<unsigned long long>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
        out.push_back(f);
    }

    std::wstring FormatLeftoverSize(unsigned long long bytes)
    {
        wchar_t buf[32] = {};
        if (bytes >= 1024ull * 1024 * 1024)
            swprintf_s(buf, L"%.1f GB", bytes / (1024.0 * 1024 * 1024));
        else if (bytes >= 1024ull * 1024)
            swprintf_s(buf, L"%.0f MB", bytes / (1024.0 * 1024));
        else
            swprintf_s(buf, L"%llu KB", (bytes + 1023) / 1024);
        return buf;
    }

    std::wstring DescribeLeftovers(const std::vector<LeftoverFile>& files)
    {
        static const struct { LeftoverKind kind; const wchar_t* title; } groups[] = {
            { LeftoverKind::Hauptwerk, L"Hauptwerk organ settings, presets and caches" },
            { LeftoverKind::Combinations, L"Hauptwerk combinations saved for the organ" },
            { LeftoverKind::Bridge, L"AhlbornBridge backups of the organ settings" },
            { LeftoverKind::Bidule, L"Bidule profiles" },
        };
        constexpr int kMaxLines = 12;
        std::wstring text;
        for (const auto& g : groups)
        {
            unsigned long long total = 0;
            int count = 0;
            std::wstring lines;
            for (const auto& f : files)
            {
                if (f.kind != g.kind)
                    continue;
                total += f.size;
                if (++count <= kMaxLines)
                    lines += L"    " + f.label + L"\n";
            }
            if (count == 0)
                continue;
            if (count > kMaxLines)
                lines += L"    ... and " + std::to_wstring(count - kMaxLines) + L" more\n";
            text += std::wstring(g.title) + L" (" + FormatLeftoverSize(total) + L"):\n" + lines + L"\n";
        }
        return text;
    }

    bool DeleteFileWithRetry(const std::wstring& path)
    {
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
        ULONGLONG start = GetTickCount64();
        while (!DeleteFileW(path.c_str()))
        {
            DWORD e = GetLastError();
            if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
                return true;
            bool transient = (e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION || e == ERROR_ACCESS_DENIED);
            if (!transient || GetTickCount64() - start >= 3000)
            {
                SetLastError(e);
                return false;
            }
            Sleep(200);
        }
        return true;
    }

    bool DeleteDirectoryTree(const std::wstring& dir)
    {
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE)
        {
            do
            {
                std::wstring name = fd.cFileName;
                if (name == L"." || name == L"..")
                    continue;
                std::wstring path = dir + L"\\" + name;
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                    DeleteDirectoryTree(path);
                else
                    DeleteFileWithRetry(path);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_NORMAL);
        return RemoveDirectoryW(dir.c_str()) != 0;
    }

    // Deletes the files; returns the organ keys that still have a file on disk.
    std::set<std::wstring> DeleteLeftovers(const std::vector<LeftoverFile>& files, size_t& failed)
    {
        std::set<std::wstring> keysLeft;
        failed = 0;
        std::lock_guard<std::recursive_mutex> lock(PresetOpMutex());
        for (const auto& f : files)
        {
            if (f.directory)
                DeleteDirectoryTree(f.path);
            else if (f.kind == LeftoverKind::Bidule)
                DeleteBiduleProfile(f.path);
            else
                DeleteFileWithRetry(f.path);
            if (GetFileAttributesW(f.path.c_str()) != INVALID_FILE_ATTRIBUTES)
            {
                ++failed;
                keysLeft.insert(f.organKey);
                printf("[OrganCleanup] Could not delete '%S' (error %lu).\n", f.path.c_str(), GetLastError());
            }
            else
                printf("[OrganCleanup] Deleted '%S'.\n", f.path.c_str());
        }
        return keysLeft;
    }

    void EnsureOrganConfigPatchCacheLoaded()
    {
        if (s_organConfigPatchCacheValid)
            return;
        std::wstring xml, opts, sec;
        if (TryReadSettingsXml(xml) && TryGetSection(xml, L"Options", opts) && TryGetSection(opts, L"OrganConfigPatch", sec))
            s_cachedOrganConfigPatch = NormalizeOrganConfigPatchSection(sec);
        s_organConfigPatchCacheValid = true;
    }

    // Forgets the presets and the Config_patch record of organs that are not installed.
    void PurgeOrganMetadata(const std::set<std::wstring>& keys)
    {
        if (keys.empty())
            return;
        std::lock_guard<std::recursive_mutex> lock(PresetOpMutex());
        std::set<std::wstring> installedKeys;
        for (const auto& o : LoadInstalledOrganInfos())
            if (!o.uniqueOrganId.empty())
                installedKeys.insert(NormalizeOrganKey(o.uniqueOrganId));

        PresetMetaMap all = ParseAllPresetMeta();
        bool presetsChanged = false;
        for (const auto& k : keys)
            if (!k.empty() && !installedKeys.count(k) && all.erase(k) > 0)
                presetsChanged = true;

        EnsureOrganConfigPatchCacheLoaded();
        bool patchChanged = false;
        for (const auto& k : keys)
        {
            if (k.empty() || installedKeys.count(k))
                continue;
            std::wstring& cache = s_cachedOrganConfigPatch;
            size_t s = cache.find(L"<Organ id=\"" + k + L"\"");
            if (s == std::wstring::npos)
                continue;
            size_t lineStart = cache.rfind(L'\n', s);
            lineStart = (lineStart == std::wstring::npos) ? 0 : lineStart + 1;
            size_t lineEnd = cache.find(L'\n', s);
            lineEnd = (lineEnd == std::wstring::npos) ? cache.size() : lineEnd + 1;
            cache.erase(lineStart, lineEnd - lineStart);
            patchChanged = true;
        }

        if (presetsChanged || patchChanged)
            printf("[OrganCleanup] Settings entries removed for %zu uninstalled organ(s).\n", keys.size());
        if (presetsChanged)
            SerializeAndPersistPresetMeta(all);
        else if (patchChanged)
            RefreshSettingsFile();
    }

    void PromptRemovedOrganFiles(const OrganBiduleEntry& organ, const std::vector<OrganBiduleEntry>& installed)
    {
        std::thread([organ, installed]() {
            Sleep(1500);
            while (g_isLoadingOrgan.load())
                Sleep(500);
            if (!IsOrganDefinitionRemoved(organ.name))
                return;

            // The OrganID files are only taken when no installed organ has the same id.
            std::wstring key = organ.uniqueOrganId.empty() ? std::wstring() : NormalizeOrganKey(organ.uniqueOrganId);
            if (!key.empty() && std::any_of(installed.begin(), installed.end(), [&](const OrganBiduleEntry& c) {
                    return !c.uniqueOrganId.empty() && NormalizeOrganKey(c.uniqueOrganId) == key; }))
                key.clear();

            std::vector<LeftoverFile> files;
            std::set<std::wstring> keys;
            if (!key.empty())
            {
                keys.insert(key);
                CollectOrganIdFiles([&](const std::wstring& k) { return k == key; }, files);
            }
            for (const auto& f : CollectRemovedOrganBiduleFiles(organ, installed))
                AddBiduleLeftover(f, key, files);

            if (files.empty())
            {
                printf("[OrganCleanup] Organ '%S' uninstalled: no files left.\n", organ.name.c_str());
                PurgeOrganMetadata(keys);
                return;
            }

            const std::wstring label = organ.displayName.empty() ? organ.name : organ.displayName;
            std::wstring msg = L"The organ '" + label + L"' has been uninstalled from Hauptwerk.\n"
                               L"These files of the organ are still on disk:\n\n" + DescribeLeftovers(files) +
                               L"Yes: delete all these files, with the organ's presets, Bidule backups and remembered gains.\n"
                               L"No: keep them; if the organ is installed again, its settings, presets and Bidule profiles are used again.";

            printf("[OrganCleanup] Organ '%S' uninstalled: %zu file(s) left, asking whether to delete them.\n",
                   organ.name.c_str(), files.size());
            const wchar_t* title = L"AhlbornBridge - Organ uninstalled";
            int answer = MessageBoxW(nullptr, msg.c_str(), title,
                                     MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_TOPMOST | MB_SETFOREGROUND);
            if (answer != IDYES)
            {
                printf("[OrganCleanup] Organ '%S': files kept.\n", organ.name.c_str());
                return;
            }
            if (!IsOrganDefinitionRemoved(organ.name))
            {
                printf("[OrganCleanup] Organ '%S' was installed again; files kept.\n", organ.name.c_str());
                return;
            }

            size_t failed = 0;
            std::set<std::wstring> keysLeft = DeleteLeftovers(files, failed);
            for (const auto& k : keysLeft)
                keys.erase(k);
            PurgeOrganMetadata(keys);
            printf("[OrganCleanup] Organ '%S': %zu of %zu file(s) deleted.\n", organ.name.c_str(), files.size() - failed, files.size());
            if (failed > 0)
                MessageBoxW(nullptr, L"Some files could not be deleted (in use?).\n"
                                     L"Close Hauptwerk and Bidule, then use 'Clean up uninstalled organs' in the tray menu.",
                            title, MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
        }).detach();
    }

    void CheckRemovedOrganBiduleProfiles(const std::wstring& previousFragment, const std::wstring& currentFragment)
    {
        std::vector<OrganBiduleEntry> known = ParseOrganBiduleEntries(previousFragment);
        {
            std::wstring xml, section;
            if (TryReadSettingsXml(xml) && TryGetSection(xml, L"InstalledOrgans", section))
            {
                for (const auto& e : ParseOrganBiduleEntries(section))
                {
                    auto it = std::find_if(known.begin(), known.end(),
                                           [&](const OrganBiduleEntry& k) { return k.key == e.key; });
                    if (it == known.end())
                    {
                        known.push_back(e);
                        continue;
                    }
                    if (it->biduleProfile.empty())
                        it->biduleProfile = e.biduleProfile;
                    it->presetProfiles.insert(it->presetProfiles.end(), e.presetProfiles.begin(), e.presetProfiles.end());
                }
            }
        }

        std::vector<OrganBiduleEntry> installed = ParseOrganBiduleEntries(currentFragment);
        {
            // A reinstalled organ may be asked about again if it is removed later.
            std::lock_guard<std::mutex> lock(s_removedOrganPromptMutex);
            for (const auto& c : installed)
                s_removedOrganPrompted.erase(c.key);
        }

        for (const auto& e : known)
        {
            bool stillInstalled = std::any_of(installed.begin(), installed.end(), [&](const OrganBiduleEntry& c) {
                if (!e.uniqueOrganId.empty() && !c.uniqueOrganId.empty() &&
                    NormalizeOrganKey(c.uniqueOrganId) == NormalizeOrganKey(e.uniqueOrganId))
                    return true;
                return _wcsicmp(c.name.c_str(), e.name.c_str()) == 0;
            });
            if (stillInstalled || !IsOrganDefinitionRemoved(e.name))
                continue;
            {
                std::lock_guard<std::mutex> lock(s_removedOrganPromptMutex);
                if (!s_removedOrganPrompted.insert(e.key).second)
                    continue;
            }
            printf("[OrganCleanup] Organ '%S' is no longer installed; checking its leftover files.\n", e.name.c_str());
            PromptRemovedOrganFiles(e, installed);
        }
    }

    // First "<organ name> (PresetNN).bidule" kept from a previous install (file name only).
    std::wstring FindReusableBiduleProfile(const std::wstring& organName)
    {
        std::vector<std::wstring> files = FindPresetBiduleProfilesByStem(SanitizeProfileFileStem(organName));
        if (files.empty())
            return {};
        std::sort(files.begin(), files.end(), [](const std::wstring& a, const std::wstring& b) {
            return _wcsicmp(a.c_str(), b.c_str()) < 0;
        });
        return FileNameOfPath(files.front());
    }
}

static std::wstring ReadFileAsWideString(const std::wstring& path);

void CleanUpUninstalledOrganFiles(HWND owner)
{
    const wchar_t* title = L"AhlbornBridge - Clean up uninstalled organs";
    if (g_isLoadingOrgan.load())
    {
        MessageBoxW(owner, L"An organ is loading. Try again when it has finished.", title, MB_OK | MB_ICONINFORMATION);
        return;
    }

    // Every organ definition must be known with its id, otherwise the files of an
    // installed organ could be taken for leftovers.
    int definitions = -1;
    const std::wstring defDir = OrganDefinitionsDirPath();
    if (!defDir.empty())
    {
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((defDir + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE)
        {
            constexpr wchar_t kSuffix[] = L".Organ_Hauptwerk_xml";
            constexpr size_t kSuffixLen = (sizeof(kSuffix) / sizeof(wchar_t)) - 1;
            definitions = 0;
            do
            {
                std::wstring name = fd.cFileName;
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && name.size() > kSuffixLen &&
                    name.compare(name.size() - kSuffixLen, kSuffixLen, kSuffix) == 0)
                    ++definitions;
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    std::vector<InstalledOrganInfo> organs = LoadInstalledOrganInfos();
    bool complete = definitions >= 0 && definitions == static_cast<int>(organs.size()) &&
                    std::all_of(organs.begin(), organs.end(), [](const InstalledOrganInfo& o) { return !o.uniqueOrganId.empty(); });
    if (!complete)
    {
        printf("[OrganCleanup] Installed organs not verified (definitions=%d, organs=%zu); nothing deleted.\n",
               definitions, organs.size());
        MessageBoxW(owner, L"The installed organs could not be verified (OrganDefinitions folder not reachable, "
                           L"organ list being updated, or an organ without id).\n\nNothing was deleted. Try again in a few seconds.",
                    title, MB_OK | MB_ICONWARNING);
        return;
    }

    auto lower = [](std::wstring s) {
        std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
        return s;
    };
    std::set<std::wstring> installedKeys;
    std::set<std::wstring> installedStems;
    for (const auto& o : organs)
    {
        installedKeys.insert(NormalizeOrganKey(o.uniqueOrganId));
        for (const auto& stem : { SanitizeProfileFileStem(o.name), SanitizeProfileFileStem(o.displayName), MakeOrganCacheId(o.uniqueOrganId) })
            if (!stem.empty())
                installedStems.insert(lower(stem));
    }
    auto notInstalled = [&](const std::wstring& k) { return !k.empty() && !installedKeys.count(k); };

    // Custom organs (CustomOrganDefinitions) have their own ids and Hauptwerk files.
    const std::wstring userRoot = ParentDirOf(GetOrganSettingsFolderPath());
    if (!userRoot.empty())
    {
        const std::wstring customDir = userRoot + L"\\CustomOrganDefinitions";
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((customDir + L"\\*.CustomOrgan_Hauptwerk_xml").c_str(), &fd);
        bool unreadable = false;
        if (h != INVALID_HANDLE_VALUE)
        {
            do
            {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                    continue;
                const std::wstring text = ReadFileAsWideString(customDir + L"\\" + fd.cFileName);
                const std::wstring tag = L"UniqueOrganID>";
                bool found = false;
                size_t p = 0;
                while ((p = text.find(tag, p)) != std::wstring::npos)
                {
                    p += tag.size();
                    size_t e = p;
                    while (e < text.size() && text[e] >= L'0' && text[e] <= L'9')
                        ++e;
                    if (e > p)
                    {
                        installedKeys.insert(NormalizeOrganKey(text.substr(p, e - p)));
                        found = true;
                    }
                }
                if (!found)
                {
                    unreadable = true;
                    printf("[OrganCleanup] Custom organ '%S': id not found.\n", fd.cFileName);
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        if (unreadable)
        {
            MessageBoxW(owner, L"A custom organ definition could not be read.\n\nNothing was deleted.", title, MB_OK | MB_ICONWARNING);
            return;
        }
    }

    std::vector<LeftoverFile> files;
    CollectOrganIdFiles(notInstalled, files);
    std::set<std::wstring> keys;
    for (const auto& f : files)
        keys.insert(f.organKey);
    {
        std::lock_guard<std::recursive_mutex> lock(PresetOpMutex());
        for (const auto& entry : ParseAllPresetMeta())
            if (notInstalled(entry.first))
                keys.insert(entry.first);
        EnsureOrganConfigPatchCacheLoaded();
        const std::wstring idAttr = L"<Organ id=\"";
        size_t p = 0;
        while ((p = s_cachedOrganConfigPatch.find(idAttr, p)) != std::wstring::npos)
        {
            p += idAttr.size();
            size_t e = s_cachedOrganConfigPatch.find(L'"', p);
            if (e == std::wstring::npos)
                break;
            std::wstring k = NormalizeOrganKey(s_cachedOrganConfigPatch.substr(p, e - p));
            if (notInstalled(k))
                keys.insert(k);
        }
    }

    // "<stem> (PresetNN).bidule" profiles whose stem is no installed organ and that
    // no installed organ uses.
    {
        std::vector<OrganBiduleEntry> installedEntries = ParseOrganBiduleEntries(s_cachedInstalledOrgans);
        std::set<std::wstring> usedProfiles;
        for (const auto& c : installedEntries)
        {
            if (!c.biduleProfile.empty())
                usedProfiles.insert(lower(FileNameOfPath(c.biduleProfile)));
            for (const auto& pp : c.presetProfiles)
                usedProfiles.insert(lower(FileNameOfPath(pp)));
        }
        const std::wstring dir = GetBiduleProfilesDirPath();
        const std::wstring marker = L" (Preset";
        const std::wstring suffix = L").bidule";
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((dir + L"\\*" + marker + L"*" + suffix).c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE)
        {
            do
            {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                    continue;
                std::wstring name = fd.cFileName;
                size_t m = name.rfind(marker);
                if (m == std::wstring::npos || m == 0 || name.size() <= suffix.size() ||
                    _wcsicmp(name.c_str() + name.size() - suffix.size(), suffix.c_str()) != 0)
                    continue;
                size_t digitsStart = m + marker.size();
                size_t digitsEnd = name.size() - suffix.size();
                if (digitsEnd <= digitsStart ||
                    name.substr(digitsStart, digitsEnd - digitsStart).find_first_not_of(L"0123456789") != std::wstring::npos)
                    continue;
                std::wstring stem = name.substr(0, m);
                std::wstring path = dir + L"\\" + name;
                if (installedStems.count(lower(stem)) || usedProfiles.count(lower(name)) || IsDefaultBiduleProfilePath(path))
                    continue;
                std::wstring key = OrganKeyOfFileName(stem);
                if (!key.empty() && !notInstalled(key))
                    continue;
                AddBiduleLeftover(path, key, files);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    keys.erase(std::wstring());

    if (files.empty())
    {
        PurgeOrganMetadata(keys);
        printf("[OrganCleanup] No files of uninstalled organs found (%zu stale settings entr%s removed).\n",
               keys.size(), keys.size() == 1 ? "y" : "ies");
        MessageBoxW(owner, keys.empty() ? L"No files of uninstalled organs were found."
                                        : L"No files of uninstalled organs were found.\nTheir leftover entries in the settings have been removed.",
                    title, MB_OK | MB_ICONINFORMATION);
        return;
    }

    unsigned long long total = 0;
    for (const auto& f : files)
        total += f.size;
    std::wstring msg = L"These files belong to organs that are no longer installed in Hauptwerk:\n\n" + DescribeLeftovers(files) +
                       L"Delete them all (" + FormatLeftoverSize(total) + L")?\n"
                       L"The organs' presets, Bidule backups and remembered gains are removed too.";
    printf("[OrganCleanup] %zu leftover file(s) of uninstalled organs found, asking whether to delete them.\n", files.size());
    if (MessageBoxW(owner, msg.c_str(), title, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
    {
        printf("[OrganCleanup] Leftover files kept.\n");
        return;
    }

    size_t failed = 0;
    for (const auto& k : DeleteLeftovers(files, failed))
        keys.erase(k);
    PurgeOrganMetadata(keys);
    printf("[OrganCleanup] %zu of %zu leftover file(s) deleted.\n", files.size() - failed, files.size());
    if (failed > 0)
        MessageBoxW(owner, (std::to_wstring(failed) + L" file(s) could not be deleted (in use?).\n"
                            L"Close Hauptwerk and Bidule, then try again.").c_str(), title, MB_OK | MB_ICONWARNING);
    else
        MessageBoxW(owner, (std::to_wstring(files.size()) + L" file(s) deleted.").c_str(), title, MB_OK | MB_ICONINFORMATION);
}

bool DeleteCachePresetBiduleProfile(const std::wstring& uniqueOrganId, int presetNumber)
{
    std::lock_guard<std::recursive_mutex> lock(PresetOpMutex());
    PresetMetaMap all = ParseAllPresetMeta();
    int cur = EnsureCurrentPreset(uniqueOrganId, all);
    std::wstring profile = (presetNumber == cur) ? ResolveActiveBiduleProfilePath(uniqueOrganId)
                                                 : GetPresetBiduleProfilePath(uniqueOrganId, presetNumber);
    bool deleted = false;
    if (!profile.empty() && !IsDefaultBiduleProfilePath(profile) && CachePresetFileExists(profile))
    {
        DeleteBiduleProfile(profile);
        deleted = !CachePresetFileExists(profile);
    }
    if (presetNumber == cur)
        SaveInstalledOrganBiduleProfile(uniqueOrganId, L"");
    SerializeAndPersistPresetMeta(all);
    printf("[Bidule] Organ %S: Preset%02d Bidule profile %s.\n", uniqueOrganId.c_str(), presetNumber,
           deleted ? "deleted" : "not found");
    return deleted;
}

bool RenameCachePreset(const std::wstring& uniqueOrganId, int presetNumber, const std::wstring& newName)
{
    std::lock_guard<std::recursive_mutex> lock(PresetOpMutex());
    PresetMetaMap all = ParseAllPresetMeta();
    CachePresetMeta& m = all[NormalizeOrganKey(uniqueOrganId)].presets[presetNumber];
    m.name = newName;
    if (m.date.empty())
        m.date = CachePresetTimestampString();
    SerializeAndPersistPresetMeta(all);
    return true;
}

bool LoadHauptwerkAppPath(std::wstring& path)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;

    std::wstring optionsSection;
    if (!TryGetSection(xml, L"Options", optionsSection))
        return false;

    return TryGetTagStringValue(optionsSection,
        L"<RootFolder_HauptwerkApplication>", L"</RootFolder_HauptwerkApplication>", path)
        && !path.empty();
}

std::wstring LoadPrimaryHauptwerkOutputName()
{
    std::wstring fixedOutput = LoadFixedHauptwerkOutputName();
    if (!fixedOutput.empty())
        return fixedOutput;

    std::wstring userDataRoot = s_rootHauptwerkUserData;
    if (userDataRoot.empty())
    {
        std::wstring xml;
        if (TryReadSettingsXml(xml))
        {
            std::wstring opts;
            if (TryGetSection(xml, L"Options", opts))
                TryGetTagStringValue(opts, L"<RootFolder_HauptwerkUserData>",
                                     L"</RootFolder_HauptwerkUserData>", userDataRoot);
        }
    }

    if (userDataRoot.empty())
        return {};

    if (!userDataRoot.empty() && (userDataRoot.back() == L'\\' || userDataRoot.back() == L'/'))
        userDataRoot.pop_back();

    std::wstring configPath = userDataRoot + L"\\Config0-GeneralSettings\\Config.Config_Hauptwerk_xml";
    std::wstring hwXml = ReadFileToWString(configPath);
    if (hwXml.empty())
        return {};

    const std::wstring kOpen = L"<ObjectList ObjectType=\"EnabledMIDIOutputPort\">";
    size_t secStart = hwXml.find(kOpen);
    if (secStart == std::wstring::npos)
        return {};

    size_t contentStart = secStart + kOpen.size();
    size_t nextOL = hwXml.find(L"<ObjectList", contentStart);
    size_t closeOL = hwXml.find(L"</ObjectList>", contentStart);
    size_t contentEnd;
    if (closeOL != std::wstring::npos && (nextOL == std::wstring::npos || closeOL < nextOL))
        contentEnd = closeOL;
    else if (nextOL != std::wstring::npos)
        contentEnd = nextOL;
    else
        contentEnd = hwXml.size();

    std::wstring section = hwXml.substr(contentStart, contentEnd - contentStart);
    size_t pos = 0;
    while (pos < section.size())
    {
        size_t oStart = section.find(L"<o>", pos);
        if (oStart == std::wstring::npos) break;
        size_t oEnd = section.find(L"</o>", oStart);
        if (oEnd == std::wstring::npos) break;

        std::wstring node = section.substr(oStart + 3, oEnd - oStart - 3);
        std::wstring name;
        TryGetTagStringValue(node, L"<nam>", L"</nam>", name);
        if (!name.empty()
            && name != L"AhlbornBridge Virtual Port"
            && name != L"AhlbornBridge Virtual Port (B)"
            && name != L"Hauptwerk Virtual (A)"
            && name != L"Hauptwerk Virtual (B)"
            && name != L"Display Port (A)"
            && name != L"Display Port (B)")
            return name;

        pos = oEnd + 4;
    }

    return {};
}

bool SaveSelectedOutput2DeviceId(UINT deviceId)
{
    std::wstring inputName, input2Name, outputName;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, GetMidiOutputDeviceName(deviceId), routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool LoadSelectedOutput2DeviceId(UINT& deviceId)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;

    std::wstring midiSection;
    if (!TryGetSection(xml, L"Midi", midiSection))
        return false;

    std::wstring devicesSection;
    if (!TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        return false;

    std::wstring name;
    if (!TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", name))
        return false;

    return FindMidiOutputDeviceIndex(name, deviceId);
}

bool InitHauptwerkPaths()
{
    if (s_hauptwerkPathsLoaded)
        return true;

    // 1) Try to load from Settings.xml (already configured).
    std::wstring savedAppPath;
    if (LoadHauptwerkAppPath(savedAppPath) && !savedAppPath.empty())
    {
        // Verify the saved path still exists on disk.
        DWORD savedAttrs = GetFileAttributesW(savedAppPath.c_str());
        bool savedExists = (savedAttrs != INVALID_FILE_ATTRIBUTES) && (savedAttrs & FILE_ATTRIBUTE_DIRECTORY);

        if (savedExists)
        {
            printf("InitHauptwerkPaths: Using saved path: %S\n", savedAppPath.c_str());
            s_rootHauptwerkApp = savedAppPath;

            // Also restore the other cached paths from Settings.xml.
            std::wstring xml;
            if (TryReadSettingsXml(xml))
            {
                std::wstring opts;
                if (TryGetSection(xml, L"Options", opts))
                {
                    TryGetTagStringValue(opts, L"<RootFolder_HauptwerkUserData>", L"</RootFolder_HauptwerkUserData>", s_rootHauptwerkUserData);
                    TryGetTagStringValue(opts, L"<RootFolder_HauptwerkSampleSetsAndComponents>", L"</RootFolder_HauptwerkSampleSetsAndComponents>", s_rootHauptwerkSampleSets);
                    TryGetTagStringValue(opts, L"<RootFolder_HauptwerkInternalWorkingFiles>", L"</RootFolder_HauptwerkInternalWorkingFiles>", s_rootHauptwerkWorkingFiles);
                }
            }
            // Invalidate cached organ data so it is re-read with the
            // restored paths (they may have been cached as empty
            // before InitHauptwerkPaths ran).
            s_standbyOrgansLoaded = false;
            s_installedOrgansLoaded = false;
            s_hauptwerkPathsLoaded = true;
            return true;
        }
        else
        {
            printf("InitHauptwerkPaths: Saved path no longer exists: %S\n", savedAppPath.c_str());
        }
    }

    // 2) Check the default installation path.
    const wchar_t* kDefaultPath = L"C:\\Program Files\\Hauptwerk Virtual Pipe Organ";
    DWORD attrs = GetFileAttributesW(kDefaultPath);
    bool defaultExists = (attrs != INVALID_FILE_ATTRIBUTES) && (attrs & FILE_ATTRIBUTE_DIRECTORY);

    std::wstring appPath;
    if (defaultExists)
    {
        printf("InitHauptwerkPaths: Default path found: %S\n", kDefaultPath);
        appPath = kDefaultPath;
    }
    else
    {
        printf("InitHauptwerkPaths: Default path NOT found. Hauptwerk is not installed.\n");
        s_hauptwerkPathsLoaded = true;
        return false;
    }

    // 3) Store the application path and read FileLocations.
    s_rootHauptwerkApp = appPath;
    ReadHauptwerkFileLocations(appPath);

    // Invalidate cached organ data so it is re-read with the
    // now-configured paths (they may have been cached as empty
    // before the paths were available).
    s_standbyOrgansLoaded = false;
    s_installedOrgansLoaded = false;

    // 4) Persist to Settings.xml by triggering a write.
    RefreshSettingsFile();

    s_hauptwerkPathsLoaded = true;
    printf("InitHauptwerkPaths: Configuration complete.\n");
    return true;
}


bool LoadMidiInput1DeviceEnabled(bool& enabled)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;
    std::wstring midiSection, devicesSection;
    if (!TryGetSection(xml, L"Midi", midiSection) || !TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        return false;
    return TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", enabled);
}

bool LoadMidiInput2DeviceEnabled(bool& enabled)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;
    std::wstring midiSection, devicesSection;
    if (!TryGetSection(xml, L"Midi", midiSection) || !TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        return false;
    return TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", enabled);
}

bool LoadMidiOutput1DeviceEnabled(bool& enabled)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;
    std::wstring midiSection, devicesSection;
    if (!TryGetSection(xml, L"Midi", midiSection) || !TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        return false;
    return TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", enabled);
}

bool LoadMidiOutput2DeviceEnabled(bool& enabled)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;
    std::wstring midiSection, devicesSection;
    if (!TryGetSection(xml, L"Midi", midiSection) || !TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        return false;
    return TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", enabled);
}

bool SaveMidiInput1DeviceEnabled(bool enabled)
{
    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    devEnabled.input1 = enabled;
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool SaveMidiInput2DeviceEnabled(bool enabled)
{
    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    devEnabled.input2 = enabled;
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool SaveMidiOutput1DeviceEnabled(bool enabled)
{
    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    devEnabled.output1 = enabled;
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool SaveMidiOutput2DeviceEnabled(bool enabled)
{
    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    devEnabled.output2 = enabled;
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool SaveStreamDeckSettings(int ccNumber, const std::wstring& midiOut, const std::wstring& midiIn)
{
    s_cachedStreamDeckCC = std::to_wstring(ccNumber);
    s_cachedStreamDeckMidiOut = midiOut;
    s_cachedStreamDeckMidiIn = midiIn;
    s_streamDeckSettingsLoaded = true;

    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool LoadStreamDeckSettings(int& ccNumber, std::wstring& midiOut, std::wstring& midiIn)
{
    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return false;

    std::wstring section;
    if (!TryGetSection(xml, L"StreamDeck", section))
        return false;

    UINT cc = 81;
    TryGetTagValue(section, L"<CC>", L"</CC>", cc);
    ccNumber = static_cast<int>(cc);
    TryGetTagStringValue(section, L"<MidiOut>", L"</MidiOut>", midiOut);
    TryGetTagStringValue(section, L"<MidiIn>", L"</MidiIn>", midiIn);
    return true;
}

bool SaveStreamDeckPipeServerEnabled(bool enabled)
{
    s_cachedStreamDeckPipeServerEnabled = enabled;

    std::wstring inputName, input2Name, outputName, output2Name;
    DeviceEnabledStates devEnabled;
    std::wstring xml;
    if (TryReadSettingsXml(xml))
    {
        std::wstring midiSection, devicesSection;
        if (TryGetSection(xml, L"Midi", midiSection) && TryGetSection(midiSection, L"SettingsDevices", devicesSection))
        {
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice01>", L"</MidiInputDevice01>", inputName);
            TryGetTagStringValue(devicesSection, L"<MidiInputDevice02>", L"</MidiInputDevice02>", input2Name);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice01>", L"</MidiOutputDevice01>", outputName);
            TryGetTagStringValue(devicesSection, L"<MidiOutputDevice02>", L"</MidiOutputDevice02>", output2Name);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice01", devEnabled.input1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiInputDevice02", devEnabled.input2);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice01", devEnabled.output1);
            TryGetTagEnabledAttribute(devicesSection, L"MidiOutputDevice02", devEnabled.output2);
        }
    }
    bool routerEnabled = false;
    LoadMidiRouterEnabled(routerEnabled);
    bool closeSettingsOnDisconnect = false;
    LoadCloseSettingsOnDisconnect(closeSettingsOnDisconnect);
    bool showDebugConsole = true;
    LoadShowDebugConsole(showDebugConsole);
    bool checkForUpdateOnStart = true;
    LoadCheckForUpdateOnStart(checkForUpdateOnStart);
    return WriteSettingsXml(inputName, input2Name, outputName, output2Name, routerEnabled, closeSettingsOnDisconnect, showDebugConsole, checkForUpdateOnStart, devEnabled);
}

bool LoadStreamDeckPipeServerEnabled(bool& enabled)
{
    EnsureStreamDeckSettingsLoaded();
    enabled = s_cachedStreamDeckPipeServerEnabled;
    return true;
}

bool SaveHauptwerkPrioritySettings(const std::wstring& idlePriority, const std::wstring& loadedPriority)
{
    s_cachedHauptwerkIdlePriority   = idlePriority;
    s_cachedHauptwerkLoadedPriority = loadedPriority;

    // Persist immediately via the normal settings write path so the values
    // survive even if the app exits before the next full WriteSettingsXml call.
    bool routerEnabled = false; LoadMidiRouterEnabled(routerEnabled);
    bool closeOnDisconnect = false; LoadCloseSettingsOnDisconnect(closeOnDisconnect);
    bool showConsole = true; LoadShowDebugConsole(showConsole);
    bool checkUpdate = true; LoadCheckForUpdateOnStart(checkUpdate);
    EnsureAssignedDevicesLoaded();
    std::wstring in1, in2, out1, out2;
    if (!s_assignedInputNames.empty())   in1  = s_assignedInputNames[0];
    if (s_assignedInputNames.size() > 1) in2  = s_assignedInputNames[1];
    if (!s_assignedOutputNames.empty())  out1 = s_assignedOutputNames[0];
    if (s_assignedOutputNames.size() > 1) out2 = s_assignedOutputNames[1];
    DeviceEnabledStates devEnabled;
    bool ok = WriteSettingsXml(in1, in2, out1, out2, routerEnabled, closeOnDisconnect, showConsole, checkUpdate, devEnabled);
    // Apply the new priority to Hauptwerk immediately without waiting for the enforcer cycle
    ApplyHauptwerkPriorityNow();
    return ok;
}

bool LoadHauptwerkPrioritySettings(std::wstring& idlePriority, std::wstring& loadedPriority)
{
    EnsureHauptwerkPriorityLoaded();
    idlePriority   = s_cachedHauptwerkIdlePriority;
    loadedPriority = s_cachedHauptwerkLoadedPriority;
    return true;
}

std::vector<OrganStopMapping> LoadOrganStopMappings(const std::wstring& uniqueOrganId)
{
    std::vector<OrganStopMapping> result;
    if (uniqueOrganId.empty())
        return result;

    std::wstring xml;
    if (!TryReadSettingsXml(xml))
        return result;

    std::wstring streamDeckSection;
    if (!TryGetSection(xml, L"StreamDeck", streamDeckSection))
        return result;

    std::wstring mappingsSection;
    if (!TryGetSection(streamDeckSection, L"OrganStopMappings", mappingsSection))
        return result;

    size_t pos = 0;
    while (true)
    {
        size_t organStart = mappingsSection.find(L"<Organ", pos);
        if (organStart == std::wstring::npos)
            break;

        size_t openEnd = mappingsSection.find(L'>', organStart);
        size_t closeStart = mappingsSection.find(L"</Organ>", openEnd);
        if (openEnd == std::wstring::npos || closeStart == std::wstring::npos)
            break;

        std::wstring openTag = mappingsSection.substr(organStart, openEnd - organStart + 1);
        std::wstring organBody = mappingsSection.substr(openEnd + 1, closeStart - openEnd - 1);

        if (openTag.find(L"uniqueOrganId=\"" + uniqueOrganId + L"\"") != std::wstring::npos)
        {
            size_t mpos = 0;
            while (true)
            {
                size_t mstart = organBody.find(L"<o", mpos);
                if (mstart == std::wstring::npos)
                    break;
                size_t mend = organBody.find(L"/>", mstart);
                if (mend == std::wstring::npos)
                    break;

                std::wstring node = organBody.substr(mstart, mend - mstart + 2);
                OrganStopMapping m;

                auto readAttrInt = [&](const wchar_t* attr, int& out) {
                    std::wstring key = std::wstring(attr) + L"=\"";
                    size_t p = node.find(key);
                    if (p == std::wstring::npos) return false;
                    p += key.size();
                    size_t e = node.find(L'\"', p);
                    if (e == std::wstring::npos) return false;
                    out = _wtoi(node.substr(p, e - p).c_str());
                    return true;
                };
                auto readAttrString = [&](const wchar_t* attr, std::wstring& out) {
                    std::wstring key = std::wstring(attr) + L"=\"";
                    size_t p = node.find(key);
                    if (p == std::wstring::npos) return false;
                    p += key.size();
                    size_t e = node.find(L'\"', p);
                    if (e == std::wstring::npos) return false;
                    out = node.substr(p, e - p);
                    return true;
                };

                readAttrInt(L"ch", m.channel);
                readAttrInt(L"cc", m.cc);
                readAttrInt(L"on", m.dataOn);
                readAttrInt(L"off", m.dataOff);
                int midiOutVal = 0;
                if (readAttrInt(L"midiOut", midiOutVal))
                    m.midiOut = (midiOutVal != 0);
                readAttrString(L"ahlborn", m.ahlbornName);
                readAttrString(L"hw", m.hwStopName);

                result.push_back(m);
                mpos = mend + 2;
            }
            break;
        }

        pos = closeStart + 8;
    }

    return result;
}

// ---------------------------------------------------------------------------
// OrganStopMappings — scan OrganConfig + cross-reference AhlbornSwitches
// ---------------------------------------------------------------------------

static std::wstring ReadFileAsWideString(const std::wstring& path)
{
    HANDLE fh = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE)
        return {};
    DWORD fileSize = GetFileSize(fh, nullptr);
    if (fileSize == INVALID_FILE_SIZE || fileSize == 0) { CloseHandle(fh); return {}; }
    std::string raw(fileSize, '\0');
    DWORD bytesRead = 0;
    bool ok = ReadFile(fh, raw.data(), fileSize, &bytesRead, nullptr) != FALSE;
    CloseHandle(fh);
    if (!ok || bytesRead == 0) return {};
    int wideSize = MultiByteToWideChar(CP_UTF8, 0, raw.data(), static_cast<int>(bytesRead), nullptr, 0);
    if (wideSize <= 0) return {};
    std::wstring result(wideSize, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, raw.data(), static_cast<int>(bytesRead), result.data(), wideSize);
    return result;
}

// Extract a named ObjectList section: <ObjectList ObjectType="typeName"> ... </ObjectList>
static bool ExtractObjectListSection(const std::wstring& xml, const std::wstring& typeName, std::wstring& out)
{
    const std::wstring openTag = L"<ObjectList ObjectType=\"" + typeName + L"\">";
    size_t start = xml.find(openTag);
    if (start == std::wstring::npos) return false;
    start += openTag.size();
    size_t end = xml.find(L"</ObjectList>", start);
    if (end == std::wstring::npos) return false;
    out = xml.substr(start, end - start);
    return true;
}

// Parse every <o>…</o> node in an ObjectList section into a map keyed by <a>.
// Each value is the raw content string of that <o> node.
static std::map<int, std::wstring> ParseObjectListNodes(const std::wstring& section)
{
    std::map<int, std::wstring> result;
    size_t pos = 0;
    while (true)
    {
        size_t start = section.find(L"<o>", pos);
        if (start == std::wstring::npos) break;
        size_t end = section.find(L"</o>", start);
        if (end == std::wstring::npos) break;
        std::wstring node = section.substr(start + 3, end - start - 3); // content between <o> and </o>
        // Extract <a> field
        UINT aVal = 0;
        if (TryGetTagValue(node, L"<a>", L"</a>", aVal))
            result[static_cast<int>(aVal)] = node;
        pos = end + 4;
    }
    return result;
}

// Replace only the <Organ uniqueOrganId="...">...</Organ> block for the
// specified organ inside the cached <OrganStopMappings> section, preserving
// mappings of all other organs.
static std::wstring MergeOrganStopMappingsSection(const std::wstring& existing,
                                                  const std::wstring& uniqueOrganId,
                                                  const std::wstring& replacementOrganBlock)
{
    std::wstring merged;
    size_t pos = 0;
    bool replaced = false;

    while (true)
    {
        size_t organStart = existing.find(L"<Organ", pos);
        if (organStart == std::wstring::npos)
            break;

        size_t openEnd = existing.find(L'>', organStart);
        if (openEnd == std::wstring::npos)
            break;

        size_t closeStart = existing.find(L"</Organ>", openEnd);
        if (closeStart == std::wstring::npos)
            break;

        std::wstring openTag = existing.substr(organStart, openEnd - organStart + 1);
        std::wstring block = existing.substr(organStart, closeStart - organStart + 8);

        bool isCurrentOrgan = (openTag.find(L"uniqueOrganId=\"" + uniqueOrganId + L"\"") != std::wstring::npos);
        if (isCurrentOrgan)
        {
            if (!replacementOrganBlock.empty())
            {
                merged += replacementOrganBlock;
                if (replacementOrganBlock.size() < 2 || replacementOrganBlock.substr(replacementOrganBlock.size() - 2) != L"\n")
                    merged += L"\r\n";
            }
            replaced = true;
        }
        else
        {
            merged += block;
            if (block.size() < 2 || block.substr(block.size() - 2) != L"\n")
                merged += L"\r\n";
        }

        pos = closeStart + 8;
    }

    if (!replaced && !replacementOrganBlock.empty())
    {
        merged += replacementOrganBlock;
        if (replacementOrganBlock.size() < 2 || replacementOrganBlock.substr(replacementOrganBlock.size() - 2) != L"\n")
            merged += L"\r\n";
    }

    return merged;
}

// Removes the <Organ id="...">...</Organ> block for the specified organ
// inside the cached <OrganSwitchStates> section, preserving states of all other organs.
static std::wstring RemoveOrganSwitchStatesSection(const std::wstring& existing,
                                                  const std::wstring& uniqueOrganId)
{
    std::wstring result;
    size_t pos = 0;

    while (true)
    {
        size_t organStart = existing.find(L"<Organ", pos);
        if (organStart == std::wstring::npos)
            break;

        size_t openEnd = existing.find(L'>', organStart);
        if (openEnd == std::wstring::npos)
            break;

        size_t closeStart = existing.find(L"</Organ>", openEnd);
        if (closeStart == std::wstring::npos)
            break;

        std::wstring organNode = existing.substr(organStart, closeStart - organStart + 8);
        size_t idPos = organNode.find(L"id=\"");
        bool isTargetOrgan = false;
        if (idPos != std::wstring::npos)
        {
            idPos += 4;
            size_t idEnd = organNode.find(L'\"', idPos);
            if (idEnd != std::wstring::npos)
            {
                std::wstring oid = organNode.substr(idPos, idEnd - idPos);
                if (oid == uniqueOrganId)
                    isTargetOrgan = true;
            }
        }

        if (!isTargetOrgan)
        {
            result += organNode;
            if (organNode.size() < 2 || organNode.substr(organNode.size() - 2) != L"\n")
                result += L"\r\n";
        }

        pos = closeStart + 8;
    }

    return result;
}

int BuildOrganStopMappings(const std::wstring& uniqueOrganId)
{
    // ── Resolve paths ────────────────────────────────────────────────────
    std::wstring userDataRoot = s_rootHauptwerkUserData;
    std::wstring sampleSetsRoot = s_rootHauptwerkSampleSets;

    // Fallback: load from Settings.xml if caches are empty
    if (userDataRoot.empty() || sampleSetsRoot.empty())
    {
        std::wstring xml;
        if (TryReadSettingsXml(xml))
        {
            std::wstring opts;
            if (TryGetSection(xml, L"Options", opts))
            {
                if (userDataRoot.empty())
                    TryGetTagStringValue(opts, L"<RootFolder_HauptwerkUserData>",
                        L"</RootFolder_HauptwerkUserData>", userDataRoot);
                if (sampleSetsRoot.empty())
                    TryGetTagStringValue(opts, L"<RootFolder_HauptwerkSampleSetsAndComponents>",
                        L"</RootFolder_HauptwerkSampleSetsAndComponents>", sampleSetsRoot);
            }
        }
    }
    if (userDataRoot.empty() || sampleSetsRoot.empty())
    {
        printf("[StopMappings] HauptwerkUserData or SampleSets path not configured.\n");
        return 0;
    }
    // Normalise trailing slashes
    auto stripSlash = [](std::wstring& s) {
        if (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    };
    stripSlash(userDataRoot);
    stripSlash(sampleSetsRoot);

    // ── Load OrganConfig file ─────────────────────────────────────────────
    // Pattern: {UserData}\Config0-OrganSettings\OrganID{N}Config.OrganConfig_Hauptwerk_xml
    // The numeric ID is the decimal value of uniqueOrganId (zero-padded to 6 digits).
    if (uniqueOrganId.empty())
    {
        printf("[StopMappings] uniqueOrganId is empty.\n");
        return 0;
    }
    int organIdNum = _wtoi(uniqueOrganId.c_str());
    wchar_t organIdStr[16];
    swprintf_s(organIdStr, L"%06d", organIdNum);
    std::wstring configPath = userDataRoot
        + L"\\Config0-OrganSettings\\OrganID" + organIdStr
        + L"Config.OrganConfig_Hauptwerk_xml";
    printf("[StopMappings] OrganConfig path: %S\n", configPath.c_str());

    std::wstring configXml = ReadFileAsWideString(configPath);
    if (configXml.empty())
    {
        printf("[StopMappings] Cannot read OrganConfig file.\n");
        return 0;
    }

    // ── Extract SwitchInputOutput section ────────────────────────────────
    std::wstring switchInOutSection;
    if (!ExtractObjectListSection(configXml, L"SwitchInputOutput", switchInOutSection))
    {
        printf("[StopMappings] SwitchInputOutput section not found in OrganConfig.\n");
        return 0;
    }
    auto switchInOutNodes = ParseObjectListNodes(switchInOutSection);

    // ── Load AhlbornSwitches from Settings.xml ────────────────────────────
    std::vector<AhlbornSwitchInfo> ahlbornSwitches = LoadAhlbornSwitches();
    if (ahlbornSwitches.empty())
    {
        printf("[StopMappings] AhlbornSwitches list is empty.\n");
        return 0;
    }

    // ── Find Definition file for this organ ──────────────────────────────
    // Scan OrganDefinitions for a .Organ_Hauptwerk_xml whose UniqueOrganID matches.
    std::wstring definitionXml;
    {
        std::wstring searchPath = sampleSetsRoot + L"\\OrganDefinitions\\*";
        WIN32_FIND_DATAW fd = {};
        HANDLE hFind = FindFirstFileW(searchPath.c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE)
        {
            constexpr wchar_t kSuffix[] = L".Organ_Hauptwerk_xml";
            constexpr size_t kSuffixLen = (sizeof(kSuffix) / sizeof(wchar_t)) - 1;
            do
            {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                std::wstring fname(fd.cFileName);
                if (fname.size() <= kSuffixLen) continue;
                if (fname.compare(fname.size() - kSuffixLen, kSuffixLen, kSuffix) != 0) continue;

                std::wstring fullPath = sampleSetsRoot + L"\\OrganDefinitions\\" + fname;
                std::wstring content = ReadFileAsWideString(fullPath);
                if (content.empty()) continue;

                std::wstring uid;
                TryGetTagStringValue(content,
                    L"<Identification_UniqueOrganID>",
                    L"</Identification_UniqueOrganID>", uid);
                if (uid == uniqueOrganId)
                {
                    printf("[StopMappings] Definition file: %S\n", fname.c_str());
                    definitionXml = std::move(content);
                    break;
                }
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }
    }
    if (definitionXml.empty())
    {
        printf("[StopMappings] Definition file not found for uniqueOrganId=%S.\n", uniqueOrganId.c_str());
        return 0;
    }

    // ── Build Switch name lookup from Definition ──────────────────────────
    // ObjectList ObjectType="Switch": map <a> → <b> (stop name)
    std::map<int, std::wstring> hwSwitchNames; // key=<a>, value=<b>
    {
        std::wstring switchSection;
        if (ExtractObjectListSection(definitionXml, L"Switch", switchSection))
        {
            auto nodes = ParseObjectListNodes(switchSection);
            for (auto& kv : nodes)
            {
                std::wstring bVal;
                if (TryGetTagStringValue(kv.second, L"<b>", L"</b>", bVal) && !bVal.empty())
                    hwSwitchNames[kv.first] = bVal;
            }
        }
    }
    printf("[StopMappings] Definition Switch entries: %zu\n", hwSwitchNames.size());

    // ── Match SwitchInputOutput (c==19) against AhlbornSwitches ──────────
    // c==19 in Hauptwerk config means the input is a MIDI CC, and the CC
    // number is always 70 (0x46) for Ahlborn.
    constexpr int kHauptwerkCcType = 19;
    constexpr int kAhlbornCC       = 70;

    std::vector<OrganStopMapping> mappings;

    for (auto& kv : switchInOutNodes)
    {
        const std::wstring& nodeContent = kv.second;

        // Filter: only nodes with <c>19</c>
        UINT cVal = 0;
        if (!TryGetTagValue(nodeContent, L"<c>", L"</c>", cVal)) continue;
        if (static_cast<int>(cVal) != kHauptwerkCcType) continue;

        UINT switchId = static_cast<UINT>(kv.first); // <a>
        UINT hVal = 0, sVal = 0;
        TryGetTagValue(nodeContent, L"<h>", L"</h>", hVal);
        TryGetTagValue(nodeContent, L"<s>", L"</s>", sVal);

        int channel = static_cast<int>(hVal);
        int dataOff = static_cast<int>(sVal) - 1;  // <s> - 1
        int dataOn  = dataOff + 64;

        // Match against AhlbornSwitches: cc==70, h==channel, e==dataOff
        std::wstring ahlbornName;
        for (const auto& sw : ahlbornSwitches)
        {
            if (sw.controlChange == kAhlbornCC
                && sw.channel    == channel
                && sw.valueOff   == dataOff)
            {
                ahlbornName = sw.name;
                break;
            }
        }
        if (ahlbornName.empty()) continue; // no Ahlborn match → skip

        // Resolve Hauptwerk stop name from Definition
        std::wstring hwName;
        auto it = hwSwitchNames.find(static_cast<int>(switchId));
        if (it != hwSwitchNames.end())
            hwName = it->second;

        OrganStopMapping m;
        m.hwStopName   = hwName;
        m.ahlbornName  = ahlbornName;
        m.channel      = channel;
        m.cc           = kAhlbornCC;
        m.dataOn       = dataOn;
        m.dataOff      = dataOff;
        m.midiOut      = (nodeContent.find(L"<i2>") != std::wstring::npos);
        mappings.push_back(m);

        printf("[StopMappings]  ch=%d cc=%d ON=%d OFF=%d  midiOut=%s  Ahlborn='%S'  HW='%S'\n",
            channel, kAhlbornCC, dataOn, dataOff,
            m.midiOut ? "Enabled" : "Disabled",
            ahlbornName.c_str(), hwName.c_str());
    }

    printf("[StopMappings] Total matched: %zu\n", mappings.size());

    // ── Build per-organ XML block and persist ────────────────────────────
    std::wstring organBlock;
    if (!mappings.empty())
    {
        organBlock = L"      <Organ uniqueOrganId=\"" + uniqueOrganId + L"\">\r\n";
        for (const auto& m : mappings)
        {
            organBlock += L"        <o"
                          L" ch=\""      + std::to_wstring(m.channel)  + L"\""
                          L" cc=\""      + std::to_wstring(m.cc)       + L"\""
                          L" on=\""      + std::to_wstring(m.dataOn)   + L"\""
                          L" off=\""     + std::to_wstring(m.dataOff)  + L"\""
                          L" midiOut=\"" + (m.midiOut ? L"1" : L"0")   + L"\""
                          L" ahlborn=\"" + m.ahlbornName               + L"\""
                          L" hw=\""      + m.hwStopName                 + L"\""
                          L"/>\r\n";
        }
        organBlock += L"      </Organ>\r\n";
    }

    EnsureStreamDeckSettingsLoaded();
    s_cachedOrganStopMappings = NormalizeOrganStopMappingsSection(MergeOrganStopMappingsSection(
        s_cachedOrganStopMappings,
        uniqueOrganId,
        organBlock));
    s_organStopMappingsCacheValid = true;

    // Persist to Settings.xml by re-triggering a write with current settings
    bool routerEnabled = false; LoadMidiRouterEnabled(routerEnabled);
    bool closeOnDisconnect = false; LoadCloseSettingsOnDisconnect(closeOnDisconnect);
    bool showConsole = true; LoadShowDebugConsole(showConsole);
    bool checkUpdate = true; LoadCheckForUpdateOnStart(checkUpdate);
    EnsureAssignedDevicesLoaded();
    std::wstring in1, in2, out1, out2;
    if (!s_assignedInputNames.empty())   in1  = s_assignedInputNames[0];
    if (s_assignedInputNames.size() > 1) in2  = s_assignedInputNames[1];
    if (!s_assignedOutputNames.empty())  out1 = s_assignedOutputNames[0];
    if (s_assignedOutputNames.size() > 1) out2 = s_assignedOutputNames[1];
    DeviceEnabledStates devEnabled;
    bool ok = WriteSettingsXml(in1, in2, out1, out2, routerEnabled, closeOnDisconnect, showConsole, checkUpdate, devEnabled);
    printf("[StopMappings] WriteSettingsXml: %s\n", ok ? "OK" : "FAILED");

    return static_cast<int>(mappings.size());
}

bool ResetOrganSwitchInputOutput(const std::wstring& uniqueOrganId)
{
    if (uniqueOrganId.empty())
        return false;

    // ── Resolve paths ────────────────────────────────────────────────────
    std::wstring userDataRoot = s_rootHauptwerkUserData;
    if (userDataRoot.empty())
    {
        std::wstring xml;
        if (TryReadSettingsXml(xml))
        {
            std::wstring opts;
            if (TryGetSection(xml, L"Options", opts))
            {
                TryGetTagStringValue(opts, L"<RootFolder_HauptwerkUserData>",
                    L"</RootFolder_HauptwerkUserData>", userDataRoot);
            }
        }
    }
    if (userDataRoot.empty())
    {
        printf("[ResetStopMappings] HauptwerkUserData path not configured.\n");
        return false;
    }
    if (!userDataRoot.empty() && (userDataRoot.back() == L'\\' || userDataRoot.back() == L'/'))
        userDataRoot.pop_back();

    // ── Locate OrganConfig file ──────────────────────────────────────────
    int organIdNum = _wtoi(uniqueOrganId.c_str());
    wchar_t organIdStr[16];
    swprintf_s(organIdStr, L"%06d", organIdNum);
    std::wstring configPath = userDataRoot
        + L"\\Config0-OrganSettings\\OrganID" + organIdStr
        + L"Config.OrganConfig_Hauptwerk_xml";

    printf("[ResetStopMappings] Target OrganConfig: %S\n", configPath.c_str());

    std::wstring configXml = ReadFileAsWideString(configPath);
    if (configXml.empty())
    {
        printf("[ResetStopMappings] Cannot read OrganConfig file: %S\n", configPath.c_str());
        return false;
    }

    // ── Remove <ObjectList ObjectType="SwitchInputOutput">...</ObjectList> ──
    const std::wstring kOpenTag = L"<ObjectList ObjectType=\"SwitchInputOutput\">";
    const std::wstring kCloseTag = L"</ObjectList>";

    size_t startPos = configXml.find(kOpenTag);
    if (startPos != std::wstring::npos)
    {
        size_t endPos = configXml.find(kCloseTag, startPos + kOpenTag.size());
        if (endPos != std::wstring::npos)
        {
            endPos += kCloseTag.size();
            if (startPos >= 2 && configXml[startPos - 2] == L'\r' && configXml[startPos - 1] == L'\n')
            {
                startPos -= 2;
            }
            else if (startPos >= 1 && configXml[startPos - 1] == L'\n')
            {
                startPos -= 1;
            }

            configXml.erase(startPos, endPos - startPos);
            printf("[ResetStopMappings] Removed SwitchInputOutput ObjectList from XML.\n");
        }
    }
    else
    {
        const std::wstring kSelfClosing = L"<ObjectList ObjectType=\"SwitchInputOutput\"/>";
        size_t selfPos = configXml.find(kSelfClosing);
        if (selfPos != std::wstring::npos)
        {
            size_t endPos = selfPos + kSelfClosing.size();
            if (selfPos >= 2 && configXml[selfPos - 2] == L'\r' && configXml[selfPos - 1] == L'\n')
                selfPos -= 2;
            else if (selfPos >= 1 && configXml[selfPos - 1] == L'\n')
                selfPos -= 1;
            configXml.erase(selfPos, endPos - selfPos);
            printf("[ResetStopMappings] Removed self-closing SwitchInputOutput ObjectList from XML.\n");
        }
    }

    // ── Write back modified OrganConfig file as UTF-8 ─────────────────────
    int utf8Size = WideCharToMultiByte(CP_UTF8, 0, configXml.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (utf8Size <= 0)
    {
        printf("[ResetStopMappings] UTF-8 conversion failed.\n");
        return false;
    }
    std::string utf8(utf8Size - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, configXml.c_str(), -1, utf8.data(), utf8Size, nullptr, nullptr);

    HANDLE fh = CreateFileW(configPath.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE)
    {
        printf("[ResetStopMappings] CreateFileW failed (error %lu).\n", GetLastError());
        return false;
    }
    DWORD written = 0;
    BOOL okWrite = WriteFile(fh, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    CloseHandle(fh);
    if (!okWrite || written != utf8.size())
    {
        printf("[ResetStopMappings] WriteFile failed.\n");
        return false;
    }
    printf("[ResetStopMappings] Successfully updated %S (%lu bytes written).\n", configPath.c_str(), written);

    // ── Clear mappings from Settings.xml cache ────────────────────────────
    EnsureStreamDeckSettingsLoaded();
    s_cachedOrganStopMappings = NormalizeOrganStopMappingsSection(MergeOrganStopMappingsSection(
        s_cachedOrganStopMappings,
        uniqueOrganId,
        L""));
    s_organStopMappingsCacheValid = true;

    // ── Clear switch states from memory and Settings.xml cache ────────────
    EnsureSwitchStateMemLock();
    EnterCriticalSection(&g_switchStateMemLock);
    g_inMemorySwitchStates.erase(uniqueOrganId);
    LeaveCriticalSection(&g_switchStateMemLock);

    EnsureStreamDeckSettingsLoaded();
    s_cachedOrganSwitchStates = RemoveOrganSwitchStatesSection(s_cachedOrganSwitchStates, uniqueOrganId);
    s_organSwitchStatesCacheValid = true;

    bool routerEnabled = false; LoadMidiRouterEnabled(routerEnabled);
    bool closeOnDisconnect = false; LoadCloseSettingsOnDisconnect(closeOnDisconnect);
    bool showConsole = true; LoadShowDebugConsole(showConsole);
    bool checkUpdate = true; LoadCheckForUpdateOnStart(checkUpdate);
    EnsureAssignedDevicesLoaded();
    std::wstring in1, in2, out1, out2;
    if (!s_assignedInputNames.empty())   in1  = s_assignedInputNames[0];
    if (s_assignedInputNames.size() > 1) in2  = s_assignedInputNames[1];
    if (!s_assignedOutputNames.empty())  out1 = s_assignedOutputNames[0];
    if (s_assignedOutputNames.size() > 1) out2 = s_assignedOutputNames[1];
    DeviceEnabledStates devEnabled;
    WriteSettingsXml(in1, in2, out1, out2, routerEnabled, closeOnDisconnect, showConsole, checkUpdate, devEnabled);

    return true;
}

bool EnsureOrganSwitchOutputDevices(const std::wstring& uniqueOrganId)
{
    if (uniqueOrganId.empty())
        return false;

    bool autoAssignEnabled = true;
    LoadAutoAssignSwitchOutputs(autoAssignEnabled);
    if (!autoAssignEnabled)
    {
        printf("[EnsureSwitchOutput] Auto-assign switch outputs is disabled in settings. Skipping patch.\n");
        return true;
    }

    std::wstring settingsXml;
    if (!TryReadSettingsXml(settingsXml))
        return false;

    // Resolve Hauptwerk Virtual (A) output ID_Hw from Settings.xml
    std::wstring defaultHwId;
    std::wstring outDevsSec;
    if (TryGetSection(settingsXml, L"CurrentMidiOutputDevices", outDevsSec))
    {
        size_t pos = 0;
        while (pos < outDevsSec.size())
        {
            size_t dStart = outDevsSec.find(L"<Device", pos);
            if (dStart == std::wstring::npos) break;
            size_t dEnd = outDevsSec.find(L"</Device>", dStart);
            if (dEnd == std::wstring::npos) break;
            std::wstring dBlock = outDevsSec.substr(dStart, dEnd + 9 - dStart);
            pos = dEnd + 9;

            if (dBlock.find(L"Hauptwerk Virtual (A)") != std::wstring::npos)
            {
                TryGetTagStringValue(dBlock, L"<ID_Hw>", L"</ID_Hw>", defaultHwId);
                break;
            }
        }
    }

    if (defaultHwId.empty())
    {
        // Fallback: query directly from Hauptwerk Config.Config_Hauptwerk_xml
        std::map<std::wstring, std::wstring> seenInputs, seenOutputs;
        ReadHauptwerkPreviouslySeenDevices(seenInputs, seenOutputs);
        auto it = seenOutputs.find(L"Hauptwerk Virtual (A)");
        if (it != seenOutputs.end())
            defaultHwId = it->second;
    }

    if (defaultHwId.empty())
    {
        printf("[EnsureSwitchOutput] Hauptwerk Virtual (A) output ID not found; skipping patch.\n");
        return false;
    }

    // Resolve OrganConfig path
    std::wstring userDataRoot = s_rootHauptwerkUserData;
    if (userDataRoot.empty())
    {
        std::wstring opts;
        if (TryGetSection(settingsXml, L"Options", opts))
            TryGetTagStringValue(opts, L"<RootFolder_HauptwerkUserData>", L"</RootFolder_HauptwerkUserData>", userDataRoot);
    }
    if (userDataRoot.empty())
    {
        printf("[EnsureSwitchOutput] HauptwerkUserData root not configured.\n");
        return false;
    }
    if (!userDataRoot.empty() && (userDataRoot.back() == L'\\' || userDataRoot.back() == L'/'))
        userDataRoot.pop_back();

    int organIdNum = _wtoi(uniqueOrganId.c_str());
    wchar_t organFilename[64];
    swprintf_s(organFilename, L"OrganID%06dConfig.OrganConfig_Hauptwerk_xml", organIdNum);
    std::wstring configPath = userDataRoot + L"\\Config0-OrganSettings\\" + organFilename;

    std::wstring configXml = ReadFileAsWideString(configPath);
    if (configXml.empty())
    {
        printf("[EnsureSwitchOutput] Could not read %S\n", configPath.c_str());
        return false;
    }

    const std::wstring kOpenTag = L"<ObjectList ObjectType=\"SwitchInputOutput\">";
    size_t listStart = configXml.find(kOpenTag);
    if (listStart == std::wstring::npos)
    {
        printf("[EnsureSwitchOutput] SwitchInputOutput section not found.\n");
        return false;
    }

    size_t contentStart = listStart + kOpenTag.size();
    size_t listEnd = configXml.find(L"</ObjectList>", contentStart);
    if (listEnd == std::wstring::npos)
        return false;

    std::wstring sectionContent = configXml.substr(contentStart, listEnd - contentStart);
    std::wstring newSectionContent;
    newSectionContent.reserve(sectionContent.size() + 256);

    size_t pos = 0;
    int totalCount = 0;
    int patchedCount = 0;
    int unchangedCount = 0;
    while (pos < sectionContent.size())
    {
        size_t oStart = sectionContent.find(L"<o>", pos);
        if (oStart == std::wstring::npos)
        {
            newSectionContent.append(sectionContent, pos, sectionContent.size() - pos);
            break;
        }

        newSectionContent.append(sectionContent, pos, oStart - pos);

        size_t oEnd = sectionContent.find(L"</o>", oStart);
        if (oEnd == std::wstring::npos)
        {
            newSectionContent.append(sectionContent, oStart, sectionContent.size() - oStart);
            break;
        }

        std::wstring nodeBody = sectionContent.substr(oStart + 3, oEnd - (oStart + 3));
        pos = oEnd + 4;
        totalCount++;

        // If the node has no <c> element, it has no MIDI switch assignment; skip it
        if (nodeBody.find(L"<c>") == std::wstring::npos)
        {
            newSectionContent += L"<o>" + nodeBody + L"</o>";
            unchangedCount++;
        }
        else if (nodeBody.find(L"<j2>") != std::wstring::npos)
        {
            // Already has <j2>; keep untouched
            newSectionContent += L"<o>" + nodeBody + L"</o>";
            unchangedCount++;
        }
        else
        {
            size_t i2Pos = nodeBody.find(L"<i2>");
            size_t a3Pos = nodeBody.find(L"<a3>");
            if (i2Pos != std::wstring::npos && a3Pos != std::wstring::npos && i2Pos < a3Pos)
            {
                // <i2> and <a3> present, insert <j2> between them
                size_t i2End = nodeBody.find(L"</i2>", i2Pos);
                if (i2End != std::wstring::npos)
                {
                    size_t insertAt = i2End + 5;
                    std::wstring modifiedNode = nodeBody.substr(0, insertAt) +
                                                L"<j2>" + defaultHwId + L"</j2>" +
                                                nodeBody.substr(insertAt);
                    newSectionContent += L"<o>" + modifiedNode + L"</o>";
                    patchedCount++;
                }
                else
                {
                    newSectionContent += L"<o>" + nodeBody + L"</o>";
                }
            }
            else
            {
                // Neither or no <j2>, append <i2>1</i2><j2>{id}</j2><a3>1</a3> after </s> or at node end
                size_t sEnd = nodeBody.find(L"</s>");
                if (sEnd != std::wstring::npos)
                {
                    size_t insertAt = sEnd + 4;
                    std::wstring modifiedNode = nodeBody.substr(0, insertAt) +
                                                L"<i2>1</i2><j2>" + defaultHwId + L"</j2><a3>1</a3>" +
                                                nodeBody.substr(insertAt);
                    newSectionContent += L"<o>" + modifiedNode + L"</o>";
                    patchedCount++;
                }
                else
                {
                    std::wstring modifiedNode = nodeBody + L"<i2>1</i2><j2>" + defaultHwId + L"</j2><a3>1</a3>";
                    newSectionContent += L"<o>" + modifiedNode + L"</o>";
                    patchedCount++;
                }
            }
        }
    }

    if (patchedCount == 0)
    {
        printf("[EnsureSwitchOutput] %d node(s) examined: no assigned switch nodes (<c>) needed output patching.\n",
            totalCount);
        return true;
    }

    configXml = configXml.substr(0, contentStart) + newSectionContent + configXml.substr(listEnd);

    int utf8Size = WideCharToMultiByte(CP_UTF8, 0, configXml.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (utf8Size <= 0)
        return false;

    std::string utf8(utf8Size - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, configXml.c_str(), -1, utf8.data(), utf8Size, nullptr, nullptr);

    HANDLE fh = CreateFileW(configPath.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE)
        return false;

    DWORD written = 0;
    BOOL okWrite = WriteFile(fh, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    CloseHandle(fh);

    if (!okWrite || written != utf8.size())
        return false;

    printf("[EnsureSwitchOutput] Successfully patched %d/%d node(s) in %S (j2=%S, %d unchanged with existing j2).\n",
        patchedCount, totalCount, configPath.c_str(), defaultHwId.c_str(), unchangedCount);
    return true;
}

// ---------------------------------------------------------------------------
// Config_patch: ready-made SysFunction ObjectList blocks merged into the organ settings file
// ---------------------------------------------------------------------------

struct ConfigPatchBlock
{
    std::wstring objectType;
    const wchar_t* deviceTag;              // tag holding the MIDI input device hardware ID
    std::map<int, std::wstring> nodes;     // keyed by <a>
};

static std::wstring GetExeDirPath()
{
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring path(buf, n);
    size_t slash = path.find_last_of(L"\\/");
    return (slash == std::wstring::npos) ? std::wstring() : path.substr(0, slash);
}

// Device hardware IDs differ per PC, so the ID the template was exported with (or the
// {BRIDGE_IN} placeholder) is replaced with the local AhlbornBridge Virtual Port (B) ID.
static std::wstring SetConfigPatchNodeDevice(std::wstring node, const wchar_t* deviceTag, const std::wstring& hwId)
{
    const std::wstring placeholder = L"{BRIDGE_IN}";
    for (size_t p = node.find(placeholder); p != std::wstring::npos; p = node.find(placeholder, p + hwId.size()))
        node.replace(p, placeholder.size(), hwId);
    const std::wstring open = std::wstring(L"<") + deviceTag + L">";
    const std::wstring close = std::wstring(L"</") + deviceTag + L">";
    size_t s = node.find(open);
    size_t e = (s == std::wstring::npos) ? std::wstring::npos : node.find(close, s + open.size());
    if (e != std::wstring::npos)
        node.replace(s + open.size(), e - s - open.size(), hwId);
    return node;
}

// Reads <objectType>.xml from %APPDATA%\AhlbornBridge2\Config_patch, falling back to the
// Config_patch folder next to the executable.
static bool LoadConfigPatchBlock(ConfigPatchBlock& block, const std::wstring& hwId)
{
    const std::wstring fileName = L"\\Config_patch\\" + block.objectType + L".xml";
    std::wstring text;
    std::wstring source;
    for (const std::wstring& root : { GetSettingsDirPath(), GetExeDirPath() })
    {
        if (root.empty())
            continue;
        text = ReadFileAsWideString(root + fileName);
        if (!text.empty())
        {
            source = root + fileName;
            break;
        }
    }
    if (text.empty())
        return false;

    std::wstring body;
    if (!ExtractObjectListSection(text, block.objectType, body))
        body = text;

    size_t pos = 0;
    while (true)
    {
        size_t oStart = body.find(L"<o>", pos);
        if (oStart == std::wstring::npos)
            break;
        size_t oEnd = body.find(L"</o>", oStart);
        if (oEnd == std::wstring::npos)
            break;
        pos = oEnd + 4;
        std::wstring node = body.substr(oStart, pos - oStart);
        UINT a = 0;
        if (TryGetTagValue(node, L"<a>", L"</a>", a))
            block.nodes[static_cast<int>(a)] = SetConfigPatchNodeDevice(node, block.deviceTag, hwId);
    }
    printf("[ConfigPatch] %S: %zu node(s) from %S\n", block.objectType.c_str(), block.nodes.size(), source.c_str());
    return !block.nodes.empty();
}

// Replaces the nodes of an ObjectList with the targets that share their <a> id; targets the
// list lacks are appended only when they carry an assignment. Returns false if the list is missing.
static bool MergeObjectListNodes(std::wstring& configXml, const std::wstring& objectType,
                                 const std::map<int, std::wstring>& targets, size_t& changed)
{
    const std::wstring openTag = L"<ObjectList ObjectType=\"" + objectType + L"\">";
    size_t listStart = configXml.find(openTag);
    if (listStart == std::wstring::npos)
        return false;
    size_t contentStart = listStart + openTag.size();
    size_t listEnd = configXml.find(L"</ObjectList>", contentStart);
    if (listEnd == std::wstring::npos)
        return false;

    const std::wstring section = configXml.substr(contentStart, listEnd - contentStart);
    std::wstring merged;
    merged.reserve(section.size() + 1024);
    std::set<int> seen;
    size_t pos = 0;
    while (pos < section.size())
    {
        size_t oStart = section.find(L"<o>", pos);
        size_t oEnd = (oStart == std::wstring::npos) ? std::wstring::npos : section.find(L"</o>", oStart);
        if (oEnd == std::wstring::npos)
        {
            merged.append(section, pos, std::wstring::npos);
            break;
        }
        merged.append(section, pos, oStart - pos);
        pos = oEnd + 4;
        std::wstring node = section.substr(oStart, pos - oStart);
        UINT a = 0;
        auto it = TryGetTagValue(node, L"<a>", L"</a>", a) ? targets.find(static_cast<int>(a)) : targets.end();
        if (it != targets.end())
        {
            seen.insert(it->first);
            if (node != it->second)
            {
                node = it->second;
                ++changed;
            }
        }
        merged += node;
    }

    for (const auto& [a, node] : targets)
    {
        if (seen.count(a) || node == L"<o><a>" + std::to_wstring(a) + L"</a></o>")
            continue;
        if (!merged.empty() && merged.back() == L'\n')
            merged += node + L"\r\n";
        else
            merged += L"\r\n" + node;
        ++changed;
    }

    configXml = configXml.substr(0, contentStart) + merged + configXml.substr(listEnd);
    return true;
}

static std::wstring HashConfigPatch(const std::wstring& text)
{
    unsigned long long h = 1469598103934665603ULL;
    for (wchar_t c : text)
    {
        h ^= static_cast<unsigned long long>(c);
        h *= 1099511628211ULL;
    }
    wchar_t buf[24];
    swprintf_s(buf, L"%016llX", h);
    return buf;
}

static unsigned long long GetFileLastWriteTime64(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
        return 0;
    return (static_cast<unsigned long long>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;
}

static bool WriteWideStringAsUtf8File(const std::wstring& path, const std::wstring& text)
{
    int utf8Size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (utf8Size <= 0)
        return false;
    std::string utf8(utf8Size - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, utf8.data(), utf8Size, nullptr, nullptr);

    HANDLE fh = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    BOOL ok = WriteFile(fh, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    CloseHandle(fh);
    return ok && written == utf8.size();
}

static std::wstring FindOrganConfigPatchRecord(const std::wstring& organKey)
{
    const std::wstring idAttr = L"<Organ id=\"" + organKey + L"\"";
    size_t s = s_cachedOrganConfigPatch.find(idAttr);
    if (s == std::wstring::npos)
        return {};
    size_t e = s_cachedOrganConfigPatch.find(L"/>", s);
    return (e == std::wstring::npos) ? std::wstring() : s_cachedOrganConfigPatch.substr(s, e + 2 - s);
}

// Returns true when the cached section changed.
static bool UpsertOrganConfigPatchRecord(const std::wstring& organKey, const std::wstring& record)
{
    std::wstring& cache = s_cachedOrganConfigPatch;
    const std::wstring line = L"      " + record + L"\r\n";
    size_t s = cache.find(L"<Organ id=\"" + organKey + L"\"");
    if (s == std::wstring::npos)
    {
        cache += line;
        return true;
    }
    size_t lineStart = cache.rfind(L'\n', s);
    lineStart = (lineStart == std::wstring::npos) ? 0 : lineStart + 1;
    size_t lineEnd = cache.find(L'\n', s);
    lineEnd = (lineEnd == std::wstring::npos) ? cache.size() : lineEnd + 1;
    if (cache.compare(lineStart, lineEnd - lineStart, line) == 0)
        return false;
    cache.replace(lineStart, lineEnd - lineStart, line);
    return true;
}

static bool PatchOrganSysFunctionSwitchInputs(const std::wstring& uniqueOrganId, bool dryRun, bool* pending)
{
    if (pending)
        *pending = false;
    if (uniqueOrganId.empty())
        return false;

    std::wstring settingsXml;
    if (!TryReadSettingsXml(settingsXml))
        return false;

    // Resolve "AhlbornBridge Virtual Port (B)" input ID_Hw from Settings.xml
    std::wstring bridgeInputHwId;
    std::wstring inDevsSec;
    if (TryGetSection(settingsXml, L"CurrentMidiInputDevices", inDevsSec))
    {
        size_t pos = 0;
        while (pos < inDevsSec.size())
        {
            size_t dStart = inDevsSec.find(L"<Device", pos);
            if (dStart == std::wstring::npos) break;
            size_t dEnd = inDevsSec.find(L"</Device>", dStart);
            if (dEnd == std::wstring::npos) break;
            std::wstring dBlock = inDevsSec.substr(dStart, dEnd + 9 - dStart);
            pos = dEnd + 9;

            if (dBlock.find(L"AhlbornBridge Virtual Port (B)") != std::wstring::npos)
            {
                TryGetTagStringValue(dBlock, L"<ID_Hw>", L"</ID_Hw>", bridgeInputHwId);
                break;
            }
        }
    }

    if (bridgeInputHwId.empty())
    {
        // Fallback: query directly from Hauptwerk Config.Config_Hauptwerk_xml
        std::map<std::wstring, std::wstring> seenInputs, seenOutputs;
        ReadHauptwerkPreviouslySeenDevices(seenInputs, seenOutputs);
        auto it = seenInputs.find(L"AhlbornBridge Virtual Port (B)");
        if (it != seenInputs.end())
            bridgeInputHwId = it->second;
    }

    if (bridgeInputHwId.empty())
    {
        printf("[EnsureSysFunction] AhlbornBridge Virtual Port (B) input ID not found; skipping patch.\n");
        return false;
    }

    // Resolve OrganConfig path
    std::wstring userDataRoot = s_rootHauptwerkUserData;
    if (userDataRoot.empty())
    {
        std::wstring opts;
        if (TryGetSection(settingsXml, L"Options", opts))
            TryGetTagStringValue(opts, L"<RootFolder_HauptwerkUserData>", L"</RootFolder_HauptwerkUserData>", userDataRoot);
    }
    if (userDataRoot.empty())
    {
        printf("[EnsureSysFunction] HauptwerkUserData root not configured.\n");
        return false;
    }
    if (!userDataRoot.empty() && (userDataRoot.back() == L'\\' || userDataRoot.back() == L'/'))
        userDataRoot.pop_back();

    int organIdNum = _wtoi(uniqueOrganId.c_str());
    wchar_t organFilename[64];
    swprintf_s(organFilename, L"OrganID%06dConfig.OrganConfig_Hauptwerk_xml", organIdNum);
    std::wstring configPath = userDataRoot + L"\\Config0-OrganSettings\\" + organFilename;

    // Ready-made blocks from Config_patch replace both lists; without them only the 12
    // built-in combination nodes of SysFunctionSwitchInputOutput are enforced.
    ConfigPatchBlock blocks[] = {
        { L"SysFunctionSwitchInputOutput", L"g" },
        { L"SysFunctionCCInputOutput", L"d" },
    };
    bool usePatch = false;
    std::wstring fingerprint;
    for (auto& block : blocks)
    {
        if (!LoadConfigPatchBlock(block, bridgeInputHwId))
            continue;
        usePatch = true;
        fingerprint += block.objectType;
        for (const auto& [a, node] : block.nodes)
            fingerprint += node;
    }

    if (!usePatch)
    {
        // a = 541..550: <o><a>{a}</a><c>13</c><g>{bridgeInputHwId}</g><h>16</h><k>{k}</k><f>Y</f></o>  (k = 2..11)
        // a = 581:      <o><a>581</a><c>29</c><g>{bridgeInputHwId}</g><h>16</h><m>72</m><f>Y</f></o>
        // a = 613:      <o><a>613</a><c>10</c><g>{bridgeInputHwId}</g><h>16</h><m>72</m><v>7</v></o>
        std::map<int, std::wstring>& targetNodes = blocks[0].nodes;
        for (int a = 541; a <= 550; ++a)
        {
            int k = a - 541 + 2;
            targetNodes[a] = L"<o><a>" + std::to_wstring(a) + L"</a><c>13</c><g>" + bridgeInputHwId +
                             L"</g><h>16</h><k>" + std::to_wstring(k) + L"</k><f>Y</f></o>";
        }
        targetNodes[581] = L"<o><a>581</a><c>29</c><g>" + bridgeInputHwId + L"</g><h>16</h><m>72</m><f>Y</f></o>";
        targetNodes[613] = L"<o><a>613</a><c>10</c><g>" + bridgeInputHwId + L"</g><h>16</h><m>72</m><v>7</v></o>";
    }

    // The <OrganConfigPatch> record lets an unchanged, already patched file be skipped without
    // reading it; any Hauptwerk save or regeneration changes the write time and forces a check.
    const std::wstring organKey = std::to_wstring(organIdNum);
    const std::wstring patchHash = usePatch ? HashConfigPatch(fingerprint) : std::wstring();
    std::wstring record;
    if (usePatch)
    {
        if (!s_organConfigPatchCacheValid)
        {
            std::wstring opts, sec;
            if (TryGetSection(settingsXml, L"Options", opts) && TryGetSection(opts, L"OrganConfigPatch", sec))
                s_cachedOrganConfigPatch = NormalizeOrganConfigPatchSection(sec);
            s_organConfigPatchCacheValid = true;
        }
        record = FindOrganConfigPatchRecord(organKey);
        unsigned long long writeTime = GetFileLastWriteTime64(configPath);
        if (!record.empty() && writeTime != 0
            && ReadPresetMetaAttr(record, L" patch=\"") == patchHash
            && ReadPresetMetaAttr(record, L" configWrite=\"") == std::to_wstring(writeTime))
        {
            printf("[ConfigPatch] %S unchanged since the last patch (%S); skipped.\n", organFilename, patchHash.c_str());
            return true;
        }
    }

    std::wstring configXml = ReadFileAsWideString(configPath);
    if (configXml.empty())
    {
        // Hauptwerk creates the settings file only when the organ is first loaded.
        if (dryRun)
        {
            if (pending)
                *pending = true;
            printf("[EnsureSysFunction] %S not created yet: patch pending.\n", organFilename);
        }
        else
            printf("[EnsureSysFunction] Could not read %S\n", configPath.c_str());
        return false;
    }

    size_t changed = 0;
    bool anyList = false;
    for (const auto& block : blocks)
    {
        if (block.nodes.empty())
            continue;
        size_t before = changed;
        if (MergeObjectListNodes(configXml, block.objectType, block.nodes, changed))
        {
            anyList = true;
            printf("[EnsureSysFunction] %S: %zu node(s) to update.\n", block.objectType.c_str(), changed - before);
        }
        else
            printf("[EnsureSysFunction] %S section not found in %S.\n", block.objectType.c_str(), organFilename);
    }
    if (!anyList)
        return false;

    if (dryRun)
    {
        if (pending)
            *pending = (changed > 0);
        printf("[EnsureSysFunction] Check %S: %zu node(s) to patch.\n", organFilename, changed);
        return true;
    }

    if (changed > 0)
    {
        if (usePatch)
        {
            // Keep the organ's original settings file once, before it is first patched.
            std::wstring backupDir = GetSettingsDirPath() + L"\\Config_patch\\Backup";
            SHCreateDirectoryExW(nullptr, backupDir.c_str(), nullptr);
            std::wstring backupPath = backupDir + L"\\" + organFilename;
            if (CopyFileW(configPath.c_str(), backupPath.c_str(), TRUE))
                printf("[ConfigPatch] Original settings file saved to %S\n", backupPath.c_str());
        }
        if (!WriteWideStringAsUtf8File(configPath, configXml))
        {
            printf("[EnsureSysFunction] Could not write %S\n", configPath.c_str());
            return false;
        }
        printf("[EnsureSysFunction] Updated %zu node(s) in %S (bridgeInputHwId=%S, source=%S).\n",
            changed, configPath.c_str(), bridgeInputHwId.c_str(), usePatch ? L"Config_patch" : L"built-in");
    }
    else
    {
        printf("[EnsureSysFunction] All sys-function nodes already matched in %S.\n", configPath.c_str());
    }

    if (usePatch)
    {
        std::wstring date = ReadPresetMetaAttr(record, L" date=\"");
        if (changed > 0 || date.empty())
        {
            SYSTEMTIME st;
            GetLocalTime(&st);
            wchar_t buf[32];
            swprintf_s(buf, L"%04u-%02u-%02u %02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
            date = buf;
        }
        std::wstring newRecord = L"<Organ id=\"" + organKey + L"\" patch=\"" + patchHash
            + L"\" configWrite=\"" + std::to_wstring(GetFileLastWriteTime64(configPath))
            + L"\" date=\"" + date + L"\"/>";
        if (UpsertOrganConfigPatchRecord(organKey, newRecord))
            RefreshSettingsFile();
    }
    return true;
}

bool EnsureOrganSysFunctionSwitchInputs(const std::wstring& uniqueOrganId)
{
    return PatchOrganSysFunctionSwitchInputs(uniqueOrganId, false, nullptr);
}

bool IsOrganSysFunctionPatchPending(const std::wstring& uniqueOrganId)
{
    bool pending = false;
    PatchOrganSysFunctionSwitchInputs(uniqueOrganId, true, &pending);
    return pending;
}
