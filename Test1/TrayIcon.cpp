#include "TrayIcon.h"
#include "MidiAssignmentWindow.h"
#include "CachePresetWindow.h"
#include "Midi.h"
#include "Xml.h"
#include "Hauptwerk.h"
#include "AutoUpdate.h"
#include "StreamDeck.h"
#include "StreamDeck_profiler.h"
#include "Version.h"

#include <shellapi.h>
#include <gdiplus.h>
#include <dbt.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shlobj.h>
#include <string>
#include <atomic>
#include <string>
#include <mutex>
#include <vector>
#include <cmath>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "comctl32.lib")

static NOTIFYICONDATAW g_nid = {};
static HICON g_trayIcon = nullptr;
// Serializes access to g_nid / g_trayIcon: the tray icon is updated from several
// worker threads.
static std::recursive_mutex g_trayMutex;
// While the organ loading indicator is shown, normal icon/tooltip updates are only
// recorded and re-applied when the indicator is cleared.
static bool g_trayLoadingOverlay = false;
static std::wstring g_trayStateIconPath;
static std::wstring g_trayStateTooltip;
static const wchar_t kSettingsClassName[] = L"AhlbornBridgeSettingsWindow";
static const wchar_t kLedStripClassName[] = L"AhlbornBridgeMidiLedStrip";
static const wchar_t kSettingsPageClassName[] = L"AhlbornBridgeSettingsPage";
static const wchar_t kOrganMappingsClassName[] = L"AhlbornBridgeOrganMappingsWindow";
static HWND g_settingsHwnd = nullptr;
static HWND g_settingsTabHwnd = nullptr;
static HWND g_settingsMidiPageHwnd = nullptr;
static HWND g_settingsInfoPageHwnd = nullptr;
static HWND g_settingsOrganInfoPageHwnd = nullptr;
static HWND g_settingsHauptwerkPageHwnd = nullptr;
static HWND g_settingsBidulePageHwnd = nullptr;
static HWND g_settingsOrganInfoGroupHwnd = nullptr;
static HWND g_settingsAboutPageHwnd = nullptr;
static HWND g_settingsStreamDeckPageHwnd = nullptr;
static HWND g_feLedHwnd = nullptr;
static HWND g_activeSensingOutputComboHwnd = nullptr;
static HWND g_hauptwerkOrganListHwnd = nullptr;
static HWND g_hauptwerkAudioDeviceComboHwnd = nullptr;
static HWND g_hauptwerkStopListHwnd = nullptr;
static HWND g_hauptwerkResetStopsButtonHwnd = nullptr;
static HWND g_bidulePathEditHwnd = nullptr;
static HWND g_biduleCloseOnUnloadCheckHwnd = nullptr;
static HWND g_biduleHideHwOnAltiverbUiCheckHwnd = nullptr;
static HWND g_biduleOscAddressEditHwnd = nullptr;
static HWND g_biduleOscValueEditHwnd = nullptr;
static HWND g_biduleOscPortEditHwnd = nullptr;
static HWND g_biduleOscStatusTextHwnd = nullptr;
static HWND g_biduleDspPortCheckHwnd = nullptr;
static HWND g_biduleDspPortEditHwnd = nullptr;
static HWND g_biduleLevelPortCheckHwnd = nullptr;
static HWND g_biduleLevelPortEditHwnd = nullptr;
static HWND g_biduleOscOutCheckHwnd = nullptr;
static HWND g_biduleOscOutPortEditHwnd = nullptr;
static HWND g_biduleUdpPortsStatusHwnd = nullptr;
static HWND g_biduleOscMonitorListHwnd = nullptr;
static HWND g_biduleOscMonitorAutoScrollCheckHwnd = nullptr;
static int  g_biduleOscMonitorTotalCount = 0;
static HWND g_sdPipeServerCheckHwnd = nullptr;
static HWND g_settingsProcessMgrPageHwnd = nullptr;
static HWND g_processMgrStatusTextHwnd = nullptr;
static HWND g_processMgrIdlePriorityComboHwnd   = nullptr;
static HWND g_processMgrLoadedPriorityComboHwnd = nullptr;
static HWND g_settingsConsoleMidiPageHwnd = nullptr;
static HWND g_consoleMidiListViewHwnd = nullptr;
static HWND g_consoleMidiAutoScrollCheckHwnd = nullptr;
static HWND g_consoleMidiCountTextHwnd = nullptr;
static int  g_consoleMidiTotalEventCount = 0;
static std::atomic<bool> g_closeSettingsOnDisconnect{ false };

constexpr UINT kLedTimerId = 1;
constexpr UINT kBiduleOscStatusTimerId = 2;
constexpr UINT kLedTimerIntervalMs = 30;
constexpr DWORD kInputRefreshBlinkIntervalMs = 150;
constexpr DWORD kInputRefreshDurationMs = 1200;
constexpr int kAutoCloseCheckId = 201;
constexpr int kShowConsoleCheckId = 202;
constexpr int kCheckForUpdateOnStartCheckId = 203;
constexpr int kSdSendButtonId = 304;
constexpr int kSdPluginUpdateButtonId = 305;
constexpr int kSdSwitchesProfileButtonId = 306;
constexpr int kSdPipeServerCheckId = 307;
constexpr int kSdOrganLoadedProfileButtonId = 308;
constexpr int kMainWindowBehaviorComboId = 401;
constexpr int kMainDebugConsoleComboId = 402;
constexpr int kActiveSensingCheckId = 403;
constexpr int kActiveSensingOutputComboId = 404;
constexpr int kMainUpdateModeComboId = 403;
constexpr int kMainCheckNowButtonId = 404;
constexpr int kHauptwerkOrganListId = 501;
constexpr int kHauptwerkAudioDeviceComboId = 502;
constexpr int kHauptwerkSaveAudioAssignmentButtonId = 503;
constexpr int kHauptwerkClearBiduleProfileButtonId  = 504;
constexpr int kHauptwerkAutoAssignSwitchOutputsCheckId = 505;
constexpr int kHauptwerkRestoreOrganSwitchStatesCheckId = 508;
constexpr int kHauptwerkStopListId = 506;
constexpr int kHauptwerkResetStopsButtonId = 507;
constexpr int kStreamDeckAppAutoStartCheckId = 511;
constexpr int kHideHauptwerkOnConsolePowerOnCheckId = 512;
constexpr int kHauptwerkCachePresetsButtonId = 509;
constexpr int kBiduleBrowseButtonId = 601;
constexpr int kBiduleAutoDetectButtonId = 602;
constexpr int kBiduleCloseOnUnloadCheckId = 603;
constexpr int kBiduleOscSendButtonId = 604;
constexpr int kBiduleHideHwOnAltiverbUiCheckId = 605;
constexpr int kBiduleUdpPortsApplyButtonId = 606;
constexpr int kBiduleDspPortCheckId = 607;
constexpr int kBiduleLevelPortCheckId = 608;
constexpr int kBiduleOscOutCheckId = 609;
constexpr int kBiduleOscMonitorClearButtonId = 610;
constexpr int kBiduleOscMonitorAutoScrollCheckId = 611;
constexpr int kProcessMgrStartButtonId   = 701;
constexpr int kProcessMgrStopButtonId    = 702;
constexpr int kProcessMgrUninstallButtonId = 703;
constexpr int kProcessMgrRefreshButtonId = 704;
constexpr int kProcessMgrIdlePriorityComboId   = 705;
constexpr int kProcessMgrLoadedPriorityComboId = 706;
constexpr int kConsoleMidiClearButtonId = 801;
constexpr int kConsoleMidiAutoScrollCheckId = 802;
constexpr int kOrganMappingsResetButtonId = 901;

namespace
{
    std::vector<InstalledOrganInfo> g_hauptwerkOrgans;
    std::vector<AudioDeviceInfo> g_hauptwerkAudioDevices;

    struct OrganMappingsWindowState
    {
        InstalledOrganInfo organ;
        std::vector<OrganStopMapping> mappings;
        HWND listHwnd = nullptr;
        HWND resetBtnHwnd = nullptr;
        HWND titleHwnd = nullptr;
    };

    LRESULT CALLBACK OrganMappingsWindowProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        auto* state = reinterpret_cast<OrganMappingsWindowState*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));

        switch (message)
        {
        case WM_CREATE:
        {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            auto* createState = reinterpret_cast<OrganMappingsWindowState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(createState));
            state = createState;

            RECT rc = {};
            GetClientRect(hWnd, &rc);

            std::wstring titleText = L"Stop assignments for: " + state->organ.name;
            state->titleHwnd = CreateWindowW(L"STATIC", titleText.c_str(),
                WS_CHILD | WS_VISIBLE,
                12, 12, rc.right - 220, 24,
                hWnd, nullptr, nullptr, nullptr);

            state->resetBtnHwnd = CreateWindowW(L"BUTTON", L"Reset stop assignments",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                rc.right - 192, 8, 180, 26,
                hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kOrganMappingsResetButtonId)), nullptr, nullptr);

            state->listHwnd = CreateWindowW(WC_LISTVIEWW, nullptr,
                WS_CHILD | WS_VISIBLE | WS_BORDER | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                12, 42, rc.right - 24, rc.bottom - 54,
                hWnd, nullptr, nullptr, nullptr);

            ListView_SetExtendedListViewStyle(state->listHwnd, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);

            LVCOLUMNW col = {};
            col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
            col.pszText = const_cast<LPWSTR>(L"Ahlborn Stop");  col.cx = 170; ListView_InsertColumn(state->listHwnd, 0, &col);
            col.pszText = const_cast<LPWSTR>(L"Hauptwerk Stop"); col.cx = 300; ListView_InsertColumn(state->listHwnd, 1, &col);
            col.pszText = const_cast<LPWSTR>(L"Ch");            col.cx = 40;  ListView_InsertColumn(state->listHwnd, 2, &col);
            col.pszText = const_cast<LPWSTR>(L"CC");            col.cx = 40;  ListView_InsertColumn(state->listHwnd, 3, &col);
            col.pszText = const_cast<LPWSTR>(L"ON");            col.cx = 50;  ListView_InsertColumn(state->listHwnd, 4, &col);
            col.pszText = const_cast<LPWSTR>(L"OFF");           col.cx = 50;  ListView_InsertColumn(state->listHwnd, 5, &col);
            col.pszText = const_cast<LPWSTR>(L"Midi Out");      col.cx = 85;  ListView_InsertColumn(state->listHwnd, 6, &col);

            for (int i = 0; i < static_cast<int>(state->mappings.size()); ++i)
            {
                const auto& m = state->mappings[i];
                LVITEMW item = {};
                item.mask = LVIF_TEXT;
                item.iItem = i;
                item.pszText = const_cast<LPWSTR>(m.ahlbornName.c_str());
                ListView_InsertItem(state->listHwnd, &item);
                ListView_SetItemText(state->listHwnd, i, 1, const_cast<LPWSTR>(m.hwStopName.c_str()));

                std::wstring ch  = std::to_wstring(m.channel);
                std::wstring cc  = std::to_wstring(m.cc);
                std::wstring on  = std::to_wstring(m.dataOn);
                std::wstring off = std::to_wstring(m.dataOff);
                const wchar_t* midiOutText = m.midiOut ? L"Enabled" : L"Disabled";
                ListView_SetItemText(state->listHwnd, i, 2, const_cast<LPWSTR>(ch.c_str()));
                ListView_SetItemText(state->listHwnd, i, 3, const_cast<LPWSTR>(cc.c_str()));
                ListView_SetItemText(state->listHwnd, i, 4, const_cast<LPWSTR>(on.c_str()));
                ListView_SetItemText(state->listHwnd, i, 5, const_cast<LPWSTR>(off.c_str()));
                ListView_SetItemText(state->listHwnd, i, 6, const_cast<LPWSTR>(midiOutText));
            }
            return 0;
        }
        case WM_SIZE:
            if (state)
            {
                RECT rc = {};
                GetClientRect(hWnd, &rc);
                if (state->titleHwnd)
                {
                    MoveWindow(state->titleHwnd, 12, 12, (rc.right > 230 ? rc.right - 220 : 100), 24, TRUE);
                }
                if (state->resetBtnHwnd)
                {
                    MoveWindow(state->resetBtnHwnd, (rc.right > 200 ? rc.right - 192 : 10), 8, 180, 26, TRUE);
                }
                if (state->listHwnd)
                {
                    MoveWindow(state->listHwnd, 12, 42, rc.right - 24, rc.bottom - 54, TRUE);
                }
            }
            return 0;
        case WM_COMMAND:
        {
            if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kOrganMappingsResetButtonId)
            {
                if (!state) return 0;

                // Find 1-based installed organ index from g_hauptwerkOrgans
                int organOneBased = -1;
                for (int i = 0; i < static_cast<int>(g_hauptwerkOrgans.size()); ++i)
                {
                    if (g_hauptwerkOrgans[i].uniqueOrganId == state->organ.uniqueOrganId)
                    {
                        organOneBased = i + 1;
                        break;
                    }
                }

                bool wasLoaded = (organOneBased > 0 && g_currentLoadedInstalledOrganIndex.load() == organOneBased);

                std::wstring confirmMsg = L"Are you sure you want to delete all stop assignments for:\n"
                    + state->organ.name + L"?\n\n"
                    + L"This will remove the SwitchInputOutput section from Hauptwerk's configuration.";
                if (wasLoaded)
                {
                    confirmMsg += L"\n\nThe organ is currently loaded and will be reloaded so Hauptwerk can recreate the section.";
                }

                int answer = MessageBoxW(hWnd, confirmMsg.c_str(), L"Reset stop assignments", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
                if (answer != IDYES)
                    return 0;

                // If this organ is currently loaded, unload it first and wait for unload to complete
                // so Hauptwerk does not overwrite the configuration file during unload.
                if (wasLoaded)
                {
                    EnqueueUnloadOrgan();
                    for (int w = 0; w < 100 && g_currentLoadedInstalledOrganIndex.load() > 0; ++w)
                    {
                        Sleep(100);
                    }
                }

                bool ok = ResetOrganSwitchInputOutput(state->organ.uniqueOrganId);
                if (!ok)
                {
                    MessageBoxW(hWnd, L"Failed to reset the organ configuration file.", L"Reset stop assignments", MB_OK | MB_ICONERROR);
                    return 0;
                }

                // Clear the list view and in-memory mappings
                state->mappings.clear();
                ListView_DeleteAllItems(state->listHwnd);

                // Only reload if the organ was actually loaded
                if (wasLoaded && organOneBased > 0)
                {
                    EnqueueLoadInstalledOrgan(organOneBased);
                    MessageBoxW(hWnd, L"Stop assignments reset successfully.\nHauptwerk organ reload has been requested.", L"Reset stop assignments", MB_OK | MB_ICONINFORMATION);
                }
                else
                {
                    MessageBoxW(hWnd, L"Stop assignments reset successfully.", L"Reset stop assignments", MB_OK | MB_ICONINFORMATION);
                }
                return 0;
            }
            break;
        }
        case WM_CLOSE:
            DestroyWindow(hWnd);
            return 0;
        case WM_DESTROY:
            delete state;
            SetWindowLongPtrW(hWnd, GWLP_USERDATA, 0);
            return 0;
        default:
            break;
        }

        return DefWindowProcW(hWnd, message, wParam, lParam);
    }

    void ShowOrganStopMappingsWindow(HWND hOwner, const InstalledOrganInfo& organ)
    {
        // Refresh mappings and ensure midiOut attributes match the current OrganConfig
        BuildOrganStopMappings(organ.uniqueOrganId);
        std::vector<OrganStopMapping> mappings = LoadOrganStopMappings(organ.uniqueOrganId);

        WNDCLASSW wc = {};
        if (!GetClassInfoW(GetModuleHandleW(nullptr), kOrganMappingsClassName, &wc))
        {
            wc.lpfnWndProc = OrganMappingsWindowProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = kOrganMappingsClassName;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
            RegisterClassW(&wc);
        }

        auto* state = new OrganMappingsWindowState();
        state->organ = organ;
        state->mappings = std::move(mappings);

        std::wstring wndTitle = L"Organ stop assignments - " + organ.name;
        HWND hWnd = CreateWindowW(
            kOrganMappingsClassName,
            wndTitle.c_str(),
            WS_OVERLAPPEDWINDOW | WS_VISIBLE,
            CW_USEDEFAULT, CW_USEDEFAULT, 760, 420,
            hOwner,
            nullptr,
            GetModuleHandleW(nullptr),
            state);

        if (!hWnd)
        {
            delete state;
            MessageBoxW(hOwner, L"Unable to open the stop assignments window.", L"Hauptwerk", MB_OK | MB_ICONERROR);
            return;
        }

        ShowWindow(hWnd, SW_SHOW);
        UpdateWindow(hWnd);
    }

    void HandleMidiDeviceChange(HWND hWnd)
    {
        RefreshMidiDeviceStatus();
        RefreshSettingsFile();
        RefreshMidiAssignmentWindowIfOpen();
        if (g_feLedHwnd)
        {
            InvalidateRect(g_feLedHwnd, nullptr, FALSE);
        }
    }

    void UpdateOrganInfoGroupTitle();

    void RefreshBiduleSettingsUI()
    {
        if (g_bidulePathEditHwnd)
        {
            std::wstring bidulePath = DetectBiduleExePath();
            SetWindowTextW(g_bidulePathEditHwnd, bidulePath.c_str());
        }

        if (g_biduleCloseOnUnloadCheckHwnd)
        {
            bool closeOnUnload = true;
            LoadBiduleCloseOnUnload(closeOnUnload);
            SendMessageW(g_biduleCloseOnUnloadCheckHwnd, BM_SETCHECK,
                closeOnUnload ? BST_CHECKED : BST_UNCHECKED, 0);
        }

        if (g_biduleHideHwOnAltiverbUiCheckHwnd)
        {
            bool hideHw = true;
            LoadBiduleHideHauptwerkOnAltiverbUi(hideHw);
            SendMessageW(g_biduleHideHwOnAltiverbUiCheckHwnd, BM_SETCHECK,
                hideHw ? BST_CHECKED : BST_UNCHECKED, 0);
        }

        if (g_biduleDspPortCheckHwnd || g_biduleLevelPortCheckHwnd || g_biduleOscOutCheckHwnd)
        {
            LoadBiduleOscPorts();

            if (g_biduleDspPortCheckHwnd)
                SendMessageW(g_biduleDspPortCheckHwnd, BM_SETCHECK,
                    IsBiduleDspPortEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
            if (g_biduleDspPortEditHwnd)
                SetWindowTextW(g_biduleDspPortEditHwnd, std::to_wstring(GetBiduleDspPort()).c_str());

            if (g_biduleLevelPortCheckHwnd)
                SendMessageW(g_biduleLevelPortCheckHwnd, BM_SETCHECK,
                    IsBiduleLevelPortEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
            if (g_biduleLevelPortEditHwnd)
                SetWindowTextW(g_biduleLevelPortEditHwnd, std::to_wstring(GetBiduleLevelPort()).c_str());

            if (g_biduleOscOutCheckHwnd)
                SendMessageW(g_biduleOscOutCheckHwnd, BM_SETCHECK,
                    IsBiduleOscOutEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
            if (g_biduleOscOutPortEditHwnd)
                SetWindowTextW(g_biduleOscOutPortEditHwnd, std::to_wstring(GetBiduleOscOutPort()).c_str());
        }
    }

    void RefreshStreamDeckSettingsUI()
    {
        if (g_sdPipeServerCheckHwnd)
        {
            bool pipeServerEnabled = true;
            LoadStreamDeckPipeServerEnabled(pipeServerEnabled);
            SendMessageW(g_sdPipeServerCheckHwnd, BM_SETCHECK,
                pipeServerEnabled ? BST_CHECKED : BST_UNCHECKED, 0);
        }
    }

    bool PickBiduleExecutable(HWND hOwner, std::wstring& path)
    {
        wchar_t fileName[MAX_PATH] = {};
        OPENFILENAMEW ofn = {};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = hOwner;
        ofn.lpstrFile = fileName;
        ofn.nMaxFile = _countof(fileName);
        ofn.lpstrFilter = L"Executable files (*.exe)\0*.exe\0All files (*.*)\0*.*\0";
        ofn.nFilterIndex = 1;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
        ofn.lpstrTitle = L"Select Bidule executable";
        if (!GetOpenFileNameW(&ofn))
            return false;

        path = fileName;
        return true;
    }

    void RefreshHauptwerkAudioAssignmentsUI()
    {
        g_hauptwerkOrgans = LoadInstalledOrganInfos();
        g_hauptwerkAudioDevices = LoadAudioOutputDevices();

        if (g_hauptwerkOrganListHwnd)
        {
            ListView_DeleteAllItems(g_hauptwerkOrganListHwnd);
            for (int i = 0; i < static_cast<int>(g_hauptwerkOrgans.size()); ++i)
            {
                const auto& organ = g_hauptwerkOrgans[i];
                LVITEMW item = {};
                item.mask = LVIF_TEXT;
                item.iItem = i;
                item.pszText = const_cast<LPWSTR>(organ.name.c_str());
                ListView_InsertItem(g_hauptwerkOrganListHwnd, &item);

                ListView_SetItemText(g_hauptwerkOrganListHwnd, i, 1, const_cast<LPWSTR>(organ.id.c_str()));
                ListView_SetItemText(g_hauptwerkOrganListHwnd, i, 2, const_cast<LPWSTR>(organ.uniqueOrganId.c_str()));
                std::wstring channels = organ.numberChannels > 0 ? std::to_wstring(organ.numberChannels) : L"";
                ListView_SetItemText(g_hauptwerkOrganListHwnd, i, 3, const_cast<LPWSTR>(channels.c_str()));

                std::wstring deviceName;
                for (const auto& device : g_hauptwerkAudioDevices)
                {
                    if (device.id == organ.outputDeviceId)
                    {
                        deviceName = device.name;
                        break;
                    }
                }
                ListView_SetItemText(g_hauptwerkOrganListHwnd, i, 4, const_cast<LPWSTR>(deviceName.c_str()));
                ListView_SetItemText(g_hauptwerkOrganListHwnd, i, 5, const_cast<LPWSTR>(organ.biduleProfile.c_str()));
            }
        }

        if (g_hauptwerkAudioDeviceComboHwnd)
        {
            SendMessageW(g_hauptwerkAudioDeviceComboHwnd, CB_RESETCONTENT, 0, 0);
            for (const auto& device : g_hauptwerkAudioDevices)
                SendMessageW(g_hauptwerkAudioDeviceComboHwnd, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(device.name.c_str()));
            SendMessageW(g_hauptwerkAudioDeviceComboHwnd, CB_SETCURSEL, 0, 0);
        }

        if (g_hauptwerkStopListHwnd)
        {
            ListView_DeleteAllItems(g_hauptwerkStopListHwnd);
        }
    }

    void SyncHauptwerkAudioComboToSelection()
    {
        if (!g_hauptwerkOrganListHwnd || !g_hauptwerkAudioDeviceComboHwnd)
            return;

        int sel = ListView_GetNextItem(g_hauptwerkOrganListHwnd, -1, LVNI_SELECTED);
        if (sel < 0 || sel >= static_cast<int>(g_hauptwerkOrgans.size()))
            return;

        const auto& organ = g_hauptwerkOrgans[sel];
        for (int i = 0; i < static_cast<int>(g_hauptwerkAudioDevices.size()); ++i)
        {
            if (g_hauptwerkAudioDevices[i].id == organ.outputDeviceId)
            {
                SendMessageW(g_hauptwerkAudioDeviceComboHwnd, CB_SETCURSEL, i, 0);
                return;
            }
        }
    }

    void RefreshHauptwerkStopMappingsUI()
    {
        if (!g_hauptwerkStopListHwnd)
            return;

        ListView_DeleteAllItems(g_hauptwerkStopListHwnd);

        if (!g_hauptwerkOrganListHwnd)
            return;

        int sel = ListView_GetNextItem(g_hauptwerkOrganListHwnd, -1, LVNI_SELECTED);
        if (sel < 0 || sel >= static_cast<int>(g_hauptwerkOrgans.size()))
            return;

        const auto& organ = g_hauptwerkOrgans[sel];
        BuildOrganStopMappings(organ.uniqueOrganId);
        std::vector<OrganStopMapping> mappings = LoadOrganStopMappings(organ.uniqueOrganId);

        for (int i = 0; i < static_cast<int>(mappings.size()); ++i)
        {
            const auto& m = mappings[i];
            LVITEMW item = {};
            item.mask = LVIF_TEXT;
            item.iItem = i;
            item.pszText = const_cast<LPWSTR>(m.ahlbornName.c_str());
            ListView_InsertItem(g_hauptwerkStopListHwnd, &item);
            ListView_SetItemText(g_hauptwerkStopListHwnd, i, 1, const_cast<LPWSTR>(m.hwStopName.c_str()));

            std::wstring ch  = std::to_wstring(m.channel);
            std::wstring cc  = std::to_wstring(m.cc);
            std::wstring on  = std::to_wstring(m.dataOn);
            std::wstring off = std::to_wstring(m.dataOff);
            const wchar_t* midiOutText = m.midiOut ? L"Enabled" : L"Disabled";
            ListView_SetItemText(g_hauptwerkStopListHwnd, i, 2, const_cast<LPWSTR>(ch.c_str()));
            ListView_SetItemText(g_hauptwerkStopListHwnd, i, 3, const_cast<LPWSTR>(cc.c_str()));
            ListView_SetItemText(g_hauptwerkStopListHwnd, i, 4, const_cast<LPWSTR>(on.c_str()));
            ListView_SetItemText(g_hauptwerkStopListHwnd, i, 5, const_cast<LPWSTR>(off.c_str()));
            ListView_SetItemText(g_hauptwerkStopListHwnd, i, 6, const_cast<LPWSTR>(midiOutText));
        }
    }

    bool EnsureGdiplusStarted()
    {
        static ULONG_PTR token = 0;
        static bool started = false;
        if (started)
        {
            return true;
        }

        Gdiplus::GdiplusStartupInput input;
        if (Gdiplus::GdiplusStartup(&token, &input, nullptr) != Gdiplus::Ok)
        {
            return false;
        }

        started = true;
        return true;
    }

    bool EnsureLedStripClass(HINSTANCE hInstance)
    {
        WNDCLASSW wc = {};
        if (GetClassInfoW(hInstance, kLedStripClassName, &wc))
        {
            return true;
        }

        wc.lpfnWndProc = [](HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam) -> LRESULT
        {
            switch (message)
            {
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT:
            {
                PAINTSTRUCT ps = {};
                HDC hdc = BeginPaint(hWnd, &ps);
                RECT rect = {};
                GetClientRect(hWnd, &rect);
                HDC memDc = CreateCompatibleDC(hdc);
                HBITMAP memBitmap = CreateCompatibleBitmap(hdc, rect.right - rect.left, rect.bottom - rect.top);
                HBITMAP oldBitmap = reinterpret_cast<HBITMAP>(SelectObject(memDc, memBitmap));
                FillRect(memDc, &rect, reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1));

                constexpr int ledSize = 12;
                constexpr int spacing = 4;
                constexpr int margin = 4;
                int y = margin;
                LONG_PTR controlId = GetWindowLongPtrW(hWnd, GWLP_ID);
                bool isFe = controlId == 106;
                if (isFe)
                {
                    RECT ledRect{ margin, y, margin + ledSize, y + ledSize };
                    COLORREF color = RGB(0, 0, 0);
                    switch (GetFeStatus())
                    {
                    case FeStatus::Active:
                        color = RGB(0, 200, 0);
                        break;
                    case FeStatus::Interrupted:
                    {
                        constexpr DWORD kBlinkIntervalMs = 300;
                        DWORD tick = GetTickCount();
                        bool showGreen = (tick / kBlinkIntervalMs) % 2 == 0;
                        color = showGreen ? RGB(0, 200, 0) : RGB(220, 0, 0);
                        break;
                    }
                    case FeStatus::None:
                    default:
                        color = RGB(0, 0, 0);
                        break;
                    }

                    HBRUSH brush = CreateSolidBrush(color);
                    HBRUSH oldBrush = reinterpret_cast<HBRUSH>(SelectObject(memDc, brush));
                    Ellipse(memDc, ledRect.left, ledRect.top, ledRect.right, ledRect.bottom);
                    SelectObject(memDc, oldBrush);
                    DeleteObject(brush);
                }

                BitBlt(hdc, 0, 0, rect.right - rect.left, rect.bottom - rect.top, memDc, 0, 0, SRCCOPY);
                SelectObject(memDc, oldBitmap);
                DeleteObject(memBitmap);
                DeleteDC(memDc);

                EndPaint(hWnd, &ps);
                return 0;
            }
            default:
                break;
            }

            return DefWindowProcW(hWnd, message, wParam, lParam);
        };
        wc.hInstance = hInstance;
        wc.lpszClassName = kLedStripClassName;
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);

        return RegisterClassW(&wc) != 0;
    }

    bool EnsureSettingsPageClass(HINSTANCE hInstance)
    {
        WNDCLASSW wc = {};
        if (GetClassInfoW(hInstance, kSettingsPageClassName, &wc))
        {
            return true;
        }

        wc.lpfnWndProc = [](HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam) -> LRESULT
        {
            switch (message)
            {
            case WM_COMMAND:
            case WM_NOTIFY:
            {
                HWND parent = GetParent(hWnd);
                if (parent)
                {
                    return SendMessageW(parent, message, wParam, lParam);
                }
                break;
            }
            default:
                break;
            }

            return DefWindowProcW(hWnd, message, wParam, lParam);
        };
        wc.hInstance = hInstance;
        wc.lpszClassName = kSettingsPageClassName;
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);

        return RegisterClassW(&wc) != 0;
    }

    void RefreshMidiComboSelections(HWND hWnd)
    {
        HWND owner = g_settingsMidiPageHwnd ? g_settingsMidiPageHwnd : hWnd;
        HWND hCombo = GetDlgItem(owner, 101);
        if (hCombo)
        {
            int currentSel = static_cast<int>(SendMessageW(hCombo, CB_GETCURSEL, 0, 0));
            PopulateMidiInputs(hCombo);
            UINT savedDeviceId = 0;
            int count = static_cast<int>(SendMessageW(hCombo, CB_GETCOUNT, 0, 0));
            if (count > 0 && LoadSelectedDeviceId(savedDeviceId) && savedDeviceId < static_cast<UINT>(count))
            {
                SendMessageW(hCombo, CB_SETCURSEL, static_cast<WPARAM>(savedDeviceId), 0);
            }
            else if (currentSel >= 0 && currentSel < count)
            {
                SendMessageW(hCombo, CB_SETCURSEL, static_cast<WPARAM>(currentSel), 0);
            }
        }

        HWND hCombo2 = GetDlgItem(owner, 109);
        if (hCombo2)
        {
            int currentSel = static_cast<int>(SendMessageW(hCombo2, CB_GETCURSEL, 0, 0));
            PopulateMidiInputs(hCombo2);
            UINT savedDeviceId2 = 0;
            int count2 = static_cast<int>(SendMessageW(hCombo2, CB_GETCOUNT, 0, 0));
            if (count2 > 0 && LoadSelectedInput2DeviceId(savedDeviceId2) && savedDeviceId2 < static_cast<UINT>(count2))
            {
                SendMessageW(hCombo2, CB_SETCURSEL, static_cast<WPARAM>(savedDeviceId2), 0);
            }
            else if (currentSel >= 0 && currentSel < count2)
            {
                SendMessageW(hCombo2, CB_SETCURSEL, static_cast<WPARAM>(currentSel), 0);
            }
        }

        HWND hOutputCombo = GetDlgItem(owner, 102);
        if (hOutputCombo)
        {
            int currentSel = static_cast<int>(SendMessageW(hOutputCombo, CB_GETCURSEL, 0, 0));
            PopulateMidiOutputs(hOutputCombo);
            UINT savedOutputDeviceId = 0;
            int outputCount = static_cast<int>(SendMessageW(hOutputCombo, CB_GETCOUNT, 0, 0));
            if (outputCount > 0 && LoadSelectedOutputDeviceId(savedOutputDeviceId)
                && savedOutputDeviceId < static_cast<UINT>(outputCount))
            {
                SendMessageW(hOutputCombo, CB_SETCURSEL, static_cast<WPARAM>(savedOutputDeviceId), 0);
            }
            else if (currentSel >= 0 && currentSel < outputCount)
            {
                SendMessageW(hOutputCombo, CB_SETCURSEL, static_cast<WPARAM>(currentSel), 0);
            }
        }

        HWND hOutput2Combo = GetDlgItem(owner, 111);
        if (hOutput2Combo)
        {
            int currentSel = static_cast<int>(SendMessageW(hOutput2Combo, CB_GETCURSEL, 0, 0));
            PopulateMidiOutputs(hOutput2Combo);
            UINT savedOutput2DeviceId = 0;
            int output2Count = static_cast<int>(SendMessageW(hOutput2Combo, CB_GETCOUNT, 0, 0));
            if (output2Count > 0 && LoadSelectedOutput2DeviceId(savedOutput2DeviceId)
                && savedOutput2DeviceId < static_cast<UINT>(output2Count))
            {
                SendMessageW(hOutput2Combo, CB_SETCURSEL, static_cast<WPARAM>(savedOutput2DeviceId), 0);
            }
            else if (currentSel >= 0 && currentSel < output2Count)
            {
                SendMessageW(hOutput2Combo, CB_SETCURSEL, static_cast<WPARAM>(currentSel), 0);
            }
        }
    }

    void UpdateOrganInfoGroupTitle()
    {
        if (!g_settingsOrganInfoGroupHwnd)
        {
            return;
        }
        static std::wstring lastTitle;
        std::wstring title;
        if (!g_hauptwerkOrganTitle.empty())
        {
            title = L"Organ - ";
            title += g_hauptwerkOrganTitle;
        }

        if (title == lastTitle)
        {
            return;
        }

        lastTitle = title;
        SetWindowTextW(g_settingsOrganInfoGroupHwnd, title.c_str());
    }
}

void PopulateMidiInputs(HWND hCombo)
{
    SendMessageW(hCombo, CB_RESETCONTENT, 0, 0);

    UINT numDevs = midiInGetNumDevs();
    if (numDevs == 0)
    {
        SendMessageW(hCombo, CB_ADDSTRING, 0, (LPARAM)L"(No MIDI inputs found)");
        SendMessageW(hCombo, CB_SETCURSEL, 0, 0);
        return;
    }

    MIDIINCAPS caps = {};
    for (UINT i = 0; i < numDevs; ++i)
    {
        if (midiInGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
        {
            std::wstring n = caps.szPname;
            if (n == L"AhlbornBridge Virtual Port" || n == L"AhlbornBridge Virtual Port (B)"
                || n == L"Hauptwerk Virtual (A)" || n == L"Hauptwerk Virtual (B)")
                continue;
            SendMessageW(hCombo, CB_ADDSTRING, 0, (LPARAM)caps.szPname);
        }
    }

    SendMessageW(hCombo, CB_SETCURSEL, 0, 0);
}

void PopulateMidiOutputs(HWND hCombo)
{
    SendMessageW(hCombo, CB_RESETCONTENT, 0, 0);

    UINT numDevs = midiOutGetNumDevs();
    if (numDevs == 0)
    {
        SendMessageW(hCombo, CB_ADDSTRING, 0, (LPARAM)L"(No MIDI outputs found)");
        SendMessageW(hCombo, CB_SETCURSEL, 0, 0);
        return;
    }

    MIDIOUTCAPS caps = {};
    for (UINT i = 0; i < numDevs; ++i)
    {
        if (midiOutGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
        {
            std::wstring n = caps.szPname;
            if (n == L"AhlbornBridge Virtual Port" || n == L"AhlbornBridge Virtual Port (B)"
                || n == L"Hauptwerk Virtual (A)" || n == L"Hauptwerk Virtual (B)")
                continue;
            SendMessageW(hCombo, CB_ADDSTRING, 0, (LPARAM)caps.szPname);
        }
    }

    SendMessageW(hCombo, CB_SETCURSEL, 0, 0);
}

void SelectSettingsTab(int tabIndex)
{
    if (!g_settingsTabHwnd || !IsWindow(g_settingsTabHwnd) || tabIndex < 0)
        return;

    int count = TabCtrl_GetItemCount(g_settingsTabHwnd);
    if (tabIndex >= count)
        return;

    TabCtrl_SetCurSel(g_settingsTabHwnd, tabIndex);

    if (g_settingsMidiPageHwnd)
        ShowWindow(g_settingsMidiPageHwnd, tabIndex == 0 ? SW_SHOW : SW_HIDE);
    if (g_settingsInfoPageHwnd)
        ShowWindow(g_settingsInfoPageHwnd, tabIndex == 1 ? SW_SHOW : SW_HIDE);
    if (g_settingsOrganInfoPageHwnd)
        ShowWindow(g_settingsOrganInfoPageHwnd, tabIndex == 2 ? SW_SHOW : SW_HIDE);
    if (g_settingsHauptwerkPageHwnd)
        ShowWindow(g_settingsHauptwerkPageHwnd, tabIndex == 3 ? SW_SHOW : SW_HIDE);
    if (g_settingsBidulePageHwnd)
        ShowWindow(g_settingsBidulePageHwnd, tabIndex == 4 ? SW_SHOW : SW_HIDE);
    if (g_settingsStreamDeckPageHwnd)
    {
        ShowWindow(g_settingsStreamDeckPageHwnd, tabIndex == 5 ? SW_SHOW : SW_HIDE);
        if (tabIndex == 5)
            RefreshStreamDeckSettingsUI();
    }
    if (g_settingsProcessMgrPageHwnd)
    {
        ShowWindow(g_settingsProcessMgrPageHwnd, tabIndex == 6 ? SW_SHOW : SW_HIDE);
        if (tabIndex == 6 && g_settingsHwnd)
            SendMessageW(g_settingsHwnd, WM_COMMAND,
                MAKEWPARAM(kProcessMgrRefreshButtonId, BN_CLICKED),
                reinterpret_cast<LPARAM>(GetDlgItem(g_settingsProcessMgrPageHwnd, kProcessMgrRefreshButtonId)));
    }
    if (g_settingsConsoleMidiPageHwnd)
        ShowWindow(g_settingsConsoleMidiPageHwnd, tabIndex == 7 ? SW_SHOW : SW_HIDE);
    if (g_settingsAboutPageHwnd)
        ShowWindow(g_settingsAboutPageHwnd, tabIndex == 8 ? SW_SHOW : SW_HIDE);

    if (tabIndex == 2)
        UpdateOrganInfoGroupTitle();
}

LRESULT CALLBACK SettingsWndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message)
    {
    case WM_CREATE:
    {
        RECT clientRect = {};
        GetClientRect(hWnd, &clientRect);
        const int margin = 8;
        g_settingsTabHwnd = CreateWindowW(WC_TABCONTROLW, nullptr,
            WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
            margin, margin,
            clientRect.right - clientRect.left - (margin * 2),
            clientRect.bottom - clientRect.top - (margin * 2),
            hWnd, nullptr, nullptr, nullptr);

        TCITEMW tabItem = {};
        tabItem.mask = TCIF_TEXT;
        tabItem.pszText = const_cast<wchar_t*>(L"MIDI");
        TabCtrl_InsertItem(g_settingsTabHwnd, 0, &tabItem);
        tabItem.pszText = const_cast<wchar_t*>(L"Main");
        TabCtrl_InsertItem(g_settingsTabHwnd, 1, &tabItem);
        tabItem.pszText = const_cast<wchar_t*>(L"Organ Info...");
        TabCtrl_InsertItem(g_settingsTabHwnd, 2, &tabItem);
        tabItem.pszText = const_cast<wchar_t*>(L"Hauptwerk");
        TabCtrl_InsertItem(g_settingsTabHwnd, 3, &tabItem);
        tabItem.pszText = const_cast<wchar_t*>(L"Bidule");
        TabCtrl_InsertItem(g_settingsTabHwnd, 4, &tabItem);
        tabItem.pszText = const_cast<wchar_t*>(L"Stream Deck");
        TabCtrl_InsertItem(g_settingsTabHwnd, 5, &tabItem);
        tabItem.pszText = const_cast<wchar_t*>(L"Process Mgr");
        TabCtrl_InsertItem(g_settingsTabHwnd, 6, &tabItem);
        tabItem.pszText = const_cast<wchar_t*>(L"Console MIDI");
        TabCtrl_InsertItem(g_settingsTabHwnd, 7, &tabItem);
        tabItem.pszText = const_cast<wchar_t*>(L"About");
        TabCtrl_InsertItem(g_settingsTabHwnd, 8, &tabItem);

        RECT tabRect = {};
        GetClientRect(g_settingsTabHwnd, &tabRect);
        TabCtrl_AdjustRect(g_settingsTabHwnd, FALSE, &tabRect);
        MapWindowPoints(g_settingsTabHwnd, hWnd, reinterpret_cast<LPPOINT>(&tabRect), 2);

        g_settingsMidiPageHwnd = CreateWindowW(kSettingsPageClassName, nullptr, WS_CHILD | WS_VISIBLE,
            tabRect.left, tabRect.top,
            tabRect.right - tabRect.left, tabRect.bottom - tabRect.top,
            hWnd, nullptr, nullptr, nullptr);

        g_settingsInfoPageHwnd = CreateWindowW(kSettingsPageClassName, nullptr, WS_CHILD,
            tabRect.left, tabRect.top,
            tabRect.right - tabRect.left, tabRect.bottom - tabRect.top,
            hWnd, nullptr, nullptr, nullptr);

        g_settingsOrganInfoPageHwnd = CreateWindowW(kSettingsPageClassName, nullptr, WS_CHILD,
            tabRect.left, tabRect.top,
            tabRect.right - tabRect.left, tabRect.bottom - tabRect.top,
            hWnd, nullptr, nullptr, nullptr);

        g_settingsHauptwerkPageHwnd = CreateWindowW(kSettingsPageClassName, nullptr, WS_CHILD,
            tabRect.left, tabRect.top,
            tabRect.right - tabRect.left, tabRect.bottom - tabRect.top,
            hWnd, nullptr, nullptr, nullptr);

        g_settingsAboutPageHwnd = CreateWindowW(kSettingsPageClassName, nullptr, WS_CHILD,
            tabRect.left, tabRect.top,
            tabRect.right - tabRect.left, tabRect.bottom - tabRect.top,
            hWnd, nullptr, nullptr, nullptr);

        g_settingsBidulePageHwnd = CreateWindowW(kSettingsPageClassName, nullptr, WS_CHILD,
            tabRect.left, tabRect.top,
            tabRect.right - tabRect.left, tabRect.bottom - tabRect.top,
            hWnd, nullptr, nullptr, nullptr);

        g_settingsStreamDeckPageHwnd = CreateWindowW(kSettingsPageClassName, nullptr, WS_CHILD,
            tabRect.left, tabRect.top,
            tabRect.right - tabRect.left, tabRect.bottom - tabRect.top,
            hWnd, nullptr, nullptr, nullptr);

        g_settingsProcessMgrPageHwnd = CreateWindowW(kSettingsPageClassName, nullptr, WS_CHILD,
            tabRect.left, tabRect.top,
            tabRect.right - tabRect.left, tabRect.bottom - tabRect.top,
            hWnd, nullptr, nullptr, nullptr);

        g_settingsConsoleMidiPageHwnd = CreateWindowW(kSettingsPageClassName, nullptr, WS_CHILD,
            tabRect.left, tabRect.top,
            tabRect.right - tabRect.left, tabRect.bottom - tabRect.top,
            hWnd, nullptr, nullptr, nullptr);

        // --- Process Manager page controls ---
        {
            // Service controls group
            CreateWindowW(L"BUTTON", L"Process Manager Service", WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
                10, 8, 740, 160, g_settingsProcessMgrPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC",
                L"AhlbornBridge Process Manager controls Hauptwerk process priority.",
                WS_CHILD | WS_VISIBLE,
                24, 32, 700, 18, g_settingsProcessMgrPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC", nullptr,
                WS_CHILD | WS_VISIBLE | SS_ETCHEDHORZ,
                24, 58, 700, 2, g_settingsProcessMgrPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC", L"Service status:",
                WS_CHILD | WS_VISIBLE | SS_RIGHT,
                24, 74, 140, 20, g_settingsProcessMgrPageHwnd, nullptr, nullptr, nullptr);

            g_processMgrStatusTextHwnd = CreateWindowW(L"STATIC", L"...",
                WS_CHILD | WS_VISIBLE,
                174, 74, 400, 20, g_settingsProcessMgrPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Refresh Status",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                174, 104, 120, 24, g_settingsProcessMgrPageHwnd, (HMENU)kProcessMgrRefreshButtonId, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Start Service",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                310, 104, 120, 24, g_settingsProcessMgrPageHwnd, (HMENU)kProcessMgrStartButtonId, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Stop Service",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                446, 104, 120, 24, g_settingsProcessMgrPageHwnd, (HMENU)kProcessMgrStopButtonId, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Uninstall Service",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                582, 104, 140, 24, g_settingsProcessMgrPageHwnd, (HMENU)kProcessMgrUninstallButtonId, nullptr, nullptr);

            // Priority settings group
            CreateWindowW(L"BUTTON", L"Hauptwerk Priority", WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
                10, 178, 740, 100, g_settingsProcessMgrPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC", L"Idle (no organ):",
                WS_CHILD | WS_VISIBLE | SS_RIGHT,
                24, 204, 140, 20, g_settingsProcessMgrPageHwnd, nullptr, nullptr, nullptr);

            g_processMgrIdlePriorityComboHwnd = CreateWindowW(L"COMBOBOX", nullptr,
                WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                174, 200, 160, 120, g_settingsProcessMgrPageHwnd, (HMENU)kProcessMgrIdlePriorityComboId, nullptr, nullptr);

            CreateWindowW(L"STATIC", L"Organ loaded:",
                WS_CHILD | WS_VISIBLE | SS_RIGHT,
                24, 244, 140, 20, g_settingsProcessMgrPageHwnd, nullptr, nullptr, nullptr);

            g_processMgrLoadedPriorityComboHwnd = CreateWindowW(L"COMBOBOX", nullptr,
                WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                174, 240, 160, 120, g_settingsProcessMgrPageHwnd, (HMENU)kProcessMgrLoadedPriorityComboId, nullptr, nullptr);

            // Populate both combos with the same priority levels
            const wchar_t* kPriorityLevels[] = { L"NORMAL", L"ABOVE_NORMAL", L"HIGH", L"REALTIME" };
            for (const wchar_t* lvl : kPriorityLevels)
            {
                SendMessageW(g_processMgrIdlePriorityComboHwnd,   CB_ADDSTRING, 0, (LPARAM)lvl);
                SendMessageW(g_processMgrLoadedPriorityComboHwnd, CB_ADDSTRING, 0, (LPARAM)lvl);
            }

            // Load persisted values and select them
            std::wstring idlePri, loadedPri;
            LoadHauptwerkPrioritySettings(idlePri, loadedPri);
            auto selectCombo = [](HWND hCombo, const std::wstring& value)
            {
                int count = (int)SendMessageW(hCombo, CB_GETCOUNT, 0, 0);
                for (int i = 0; i < count; ++i)
                {
                    wchar_t buf[32] = {};
                    SendMessageW(hCombo, CB_GETLBTEXT, i, (LPARAM)buf);
                    if (value == buf) { SendMessageW(hCombo, CB_SETCURSEL, i, 0); return; }
                }
                SendMessageW(hCombo, CB_SETCURSEL, 0, 0);
            };
            selectCombo(g_processMgrIdlePriorityComboHwnd,   idlePri);
            selectCombo(g_processMgrLoadedPriorityComboHwnd, loadedPri);
        }

        // --- Stream Deck page controls ---
        {
            CreateWindowW(L"BUTTON", L"Stream Deck Profile", WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
                10, 8, 300, 100, g_settingsStreamDeckPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC",
                L"Create a Stream Deck profile with one\n"
                L"button for each installed organ.",
                WS_CHILD | WS_VISIBLE,
                22, 32, 270, 36, g_settingsStreamDeckPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Create Profile",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                22, 76, 120, 24, g_settingsStreamDeckPageHwnd, (HMENU)kSdSendButtonId, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Switches Profile", WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
                320, 8, 300, 100, g_settingsStreamDeckPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC",
                L"Create a Stream Deck profile with one\n"
                L"button for each Ahlborn switch.",
                WS_CHILD | WS_VISIBLE,
                332, 32, 270, 36, g_settingsStreamDeckPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Create Switches Profile",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                332, 76, 160, 24, g_settingsStreamDeckPageHwnd, (HMENU)kSdSwitchesProfileButtonId, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Create OrganLoaded Profile",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                332, 108, 200, 24, g_settingsStreamDeckPageHwnd, (HMENU)kSdOrganLoadedProfileButtonId, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Plugin Update", WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
                10, 116, 300, 80, g_settingsStreamDeckPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC",
                L"Check GitHub for a newer version of the\n"
                L"AhlbornBridge Stream Deck plugin.",
                WS_CHILD | WS_VISIBLE,
                22, 140, 270, 36, g_settingsStreamDeckPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Check for Update",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                22, 176, 140, 24, g_settingsStreamDeckPageHwnd, (HMENU)kSdPluginUpdateButtonId, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Pipe Server Settings", WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
                10, 204, 300, 60, g_settingsStreamDeckPageHwnd, nullptr, nullptr, nullptr);

            g_sdPipeServerCheckHwnd = CreateWindowW(L"BUTTON", L"Enable Stream Deck pipe server",
                WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                22, 228, 270, 20, g_settingsStreamDeckPageHwnd, (HMENU)kSdPipeServerCheckId, nullptr, nullptr);
        }

        {
            CreateWindowW(L"BUTTON", L"Bidule Integration", WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
                10, 8, 740, 300, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC", L"Executable:",
                WS_CHILD | WS_VISIBLE | SS_RIGHT,
                24, 42, 100, 20, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            g_bidulePathEditHwnd = CreateWindowW(L"EDIT", nullptr,
                WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL | ES_READONLY,
                136, 38, 430, 24, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Browse...",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                580, 38, 90, 24, g_settingsBidulePageHwnd, (HMENU)kBiduleBrowseButtonId, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Auto-detect",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                580, 72, 90, 24, g_settingsBidulePageHwnd, (HMENU)kBiduleAutoDetectButtonId, nullptr, nullptr);

            CreateWindowW(L"STATIC",
                L"Bidule is launched automatically when the selected organ uses Hauptwerk VST Link.",
                WS_CHILD | WS_VISIBLE,
                136, 76, 410, 18, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            g_biduleCloseOnUnloadCheckHwnd = CreateWindowW(L"BUTTON", L"Close Bidule automatically on Unload organ",
                WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                136, 114, 360, 20, g_settingsBidulePageHwnd, (HMENU)kBiduleCloseOnUnloadCheckId, nullptr, nullptr);

            CreateWindowW(L"STATIC",
                L"If Bidule is not found automatically, choose Bidule.exe manually here.",
                WS_CHILD | WS_VISIBLE,
                136, 146, 430, 18, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC", L"OSC address:",
                WS_CHILD | WS_VISIBLE | SS_RIGHT,
                24, 180, 100, 20, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            g_biduleOscAddressEditHwnd = CreateWindowW(L"EDIT", L"/play",
                WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL,
                136, 176, 220, 24, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC", L"Value:",
                WS_CHILD | WS_VISIBLE | SS_RIGHT,
                24, 210, 100, 20, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            g_biduleOscValueEditHwnd = CreateWindowW(L"EDIT", L"true",
                WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL,
                136, 206, 430, 24, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC", L"Port:",
                WS_CHILD | WS_VISIBLE | SS_RIGHT,
                24, 240, 100, 20, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            g_biduleOscPortEditHwnd = CreateWindowW(L"EDIT", L"3210",
                WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL,
                136, 236, 80, 24, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Send OSC",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                230, 236, 100, 24, g_settingsBidulePageHwnd, (HMENU)kBiduleOscSendButtonId, nullptr, nullptr);

            g_biduleOscStatusTextHwnd = CreateWindowW(L"STATIC", L"",
                WS_CHILD | WS_VISIBLE,
                342, 240, 224, 20, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            g_biduleHideHwOnAltiverbUiCheckHwnd = CreateWindowW(L"BUTTON",
                L"Hide Hauptwerk window while Altiverb plugin UI is open",
                WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                24, 272, 430, 20, g_settingsBidulePageHwnd, (HMENU)kBiduleHideHwOnAltiverbUiCheckId, nullptr, nullptr);

            RefreshBiduleSettingsUI();
        }

        {
            CreateWindowW(L"BUTTON", L"UDP Ports (OSC)", WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
                10, 316, 740, 160, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC",
                L"Enable or disable each UDP port and change its value. Input ports are restarted on Apply.",
                WS_CHILD | WS_VISIBLE,
                24, 338, 700, 18, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            // DSP input port (Altiverb DSP parameters)
            g_biduleDspPortCheckHwnd = CreateWindowW(L"BUTTON", L"DSP input (Altiverb parameters)",
                WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                24, 366, 300, 20, g_settingsBidulePageHwnd, (HMENU)kBiduleDspPortCheckId, nullptr, nullptr);

            CreateWindowW(L"STATIC", L"Port:", WS_CHILD | WS_VISIBLE | SS_RIGHT,
                330, 368, 40, 18, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            g_biduleDspPortEditHwnd = CreateWindowW(L"EDIT", L"5000",
                WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL | ES_NUMBER,
                376, 364, 70, 24, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            // Level input port (real-time audio meter levels)
            g_biduleLevelPortCheckHwnd = CreateWindowW(L"BUTTON", L"Level input (audio meter levels)",
                WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                24, 394, 300, 20, g_settingsBidulePageHwnd, (HMENU)kBiduleLevelPortCheckId, nullptr, nullptr);

            CreateWindowW(L"STATIC", L"Port:", WS_CHILD | WS_VISIBLE | SS_RIGHT,
                330, 396, 40, 18, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            g_biduleLevelPortEditHwnd = CreateWindowW(L"EDIT", L"5001",
                WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL | ES_NUMBER,
                376, 392, 70, 24, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            // OSC output port (commands sent to Bidule)
            g_biduleOscOutCheckHwnd = CreateWindowW(L"BUTTON", L"OSC output (commands to Bidule)",
                WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                24, 422, 300, 20, g_settingsBidulePageHwnd, (HMENU)kBiduleOscOutCheckId, nullptr, nullptr);

            CreateWindowW(L"STATIC", L"Port:", WS_CHILD | WS_VISIBLE | SS_RIGHT,
                330, 424, 40, 18, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            g_biduleOscOutPortEditHwnd = CreateWindowW(L"EDIT", L"3210",
                WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL | ES_NUMBER,
                376, 420, 70, 24, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Apply",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                470, 420, 90, 24, g_settingsBidulePageHwnd, (HMENU)kBiduleUdpPortsApplyButtonId, nullptr, nullptr);

            g_biduleUdpPortsStatusHwnd = CreateWindowW(L"STATIC", L"",
                WS_CHILD | WS_VISIBLE,
                24, 450, 700, 18, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            RefreshBiduleSettingsUI();
        }

        {
            // --- OSC Monitor (incoming OSC traffic on the DSP/Level ports) ---
            CreateWindowW(L"BUTTON", L"OSC Monitor", WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
                10, 484, 740, 250, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC",
                L"Real-time log of incoming OSC messages received from Bidule on the DSP (5000) and Level (5001) ports.",
                WS_CHILD | WS_VISIBLE,
                24, 506, 710, 18, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            g_biduleOscMonitorListHwnd = CreateWindowW(WC_LISTVIEWW, nullptr,
                WS_CHILD | WS_VISIBLE | WS_BORDER | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                24, 528, 710, 164, g_settingsBidulePageHwnd, nullptr, nullptr, nullptr);

            ListView_SetExtendedListViewStyle(g_biduleOscMonitorListHwnd, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);

            LVCOLUMNW col = {};
            col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
            col.pszText = const_cast<LPWSTR>(L"Time");    col.cx = 90;  ListView_InsertColumn(g_biduleOscMonitorListHwnd, 0, &col);
            col.pszText = const_cast<LPWSTR>(L"Port");    col.cx = 55;  ListView_InsertColumn(g_biduleOscMonitorListHwnd, 1, &col);
            col.pszText = const_cast<LPWSTR>(L"Address"); col.cx = 330; ListView_InsertColumn(g_biduleOscMonitorListHwnd, 2, &col);
            col.pszText = const_cast<LPWSTR>(L"Arguments"); col.cx = 215; ListView_InsertColumn(g_biduleOscMonitorListHwnd, 3, &col);

            CreateWindowW(L"BUTTON", L"Clear Log",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                24, 700, 100, 26, g_settingsBidulePageHwnd, (HMENU)kBiduleOscMonitorClearButtonId, nullptr, nullptr);

            g_biduleOscMonitorAutoScrollCheckHwnd = CreateWindowW(L"BUTTON", L"Auto-scroll to latest",
                WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                140, 704, 170, 20, g_settingsBidulePageHwnd, (HMENU)kBiduleOscMonitorAutoScrollCheckId, nullptr, nullptr);
            SendMessageW(g_biduleOscMonitorAutoScrollCheckHwnd, BM_SETCHECK, BST_CHECKED, 0);

            RefreshBiduleSettingsUI();
        }

        {
            CreateWindowW(L"BUTTON", L"About AhlbornBridge", WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
                10, 8, 300, 120, g_settingsAboutPageHwnd, nullptr, nullptr, nullptr);

            wchar_t versionBuf[128] = {};
            wsprintfW(versionBuf, L"Version: %hs", APP_VERSION);
            CreateWindowW(L"STATIC", versionBuf, WS_CHILD | WS_VISIBLE,
                22, 32, 270, 20, g_settingsAboutPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC", L"\x00A9 2025 paoloantiga70", WS_CHILD | WS_VISIBLE,
                22, 56, 270, 20, g_settingsAboutPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC", L"github.com/paoloantiga70/AhlbornBridge", WS_CHILD | WS_VISIBLE,
                22, 80, 270, 20, g_settingsAboutPageHwnd, nullptr, nullptr, nullptr);
        }

        // --- Console MIDI monitor page controls ---
        {
            CreateWindowW(L"BUTTON", L"Physical Console MIDI Output Monitor", WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
                10, 8, 740, 740, g_settingsConsoleMidiPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC",
                L"Real-time log of MIDI CC messages transmitted to the physical organ console (SwitchCC restore and HwMirror).",
                WS_CHILD | WS_VISIBLE,
                24, 30, 700, 18, g_settingsConsoleMidiPageHwnd, nullptr, nullptr, nullptr);

            g_consoleMidiListViewHwnd = CreateWindowW(WC_LISTVIEWW, nullptr,
                WS_CHILD | WS_VISIBLE | WS_BORDER | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                24, 54, 710, 640, g_settingsConsoleMidiPageHwnd, nullptr, nullptr, nullptr);

            ListView_SetExtendedListViewStyle(g_consoleMidiListViewHwnd, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);

            LVCOLUMNW col = {};
            col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
            col.pszText = const_cast<LPWSTR>(L"Time");        col.cx = 75;  ListView_InsertColumn(g_consoleMidiListViewHwnd, 0, &col);
            col.pszText = const_cast<LPWSTR>(L"Source");      col.cx = 80;  ListView_InsertColumn(g_consoleMidiListViewHwnd, 1, &col);
            col.pszText = const_cast<LPWSTR>(L"Target Port"); col.cx = 175; ListView_InsertColumn(g_consoleMidiListViewHwnd, 2, &col);
            col.pszText = const_cast<LPWSTR>(L"Ch");          col.cx = 38;  ListView_InsertColumn(g_consoleMidiListViewHwnd, 3, &col);
            col.pszText = const_cast<LPWSTR>(L"CC#");         col.cx = 45;  ListView_InsertColumn(g_consoleMidiListViewHwnd, 4, &col);
            col.pszText = const_cast<LPWSTR>(L"Val");         col.cx = 45;  ListView_InsertColumn(g_consoleMidiListViewHwnd, 5, &col);
            col.pszText = const_cast<LPWSTR>(L"Switch / Register Name"); col.cx = 175; ListView_InsertColumn(g_consoleMidiListViewHwnd, 6, &col);
            col.pszText = const_cast<LPWSTR>(L"Status");      col.cx = 70;  ListView_InsertColumn(g_consoleMidiListViewHwnd, 7, &col);

            CreateWindowW(L"BUTTON", L"Clear Log",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                24, 702, 100, 26, g_settingsConsoleMidiPageHwnd, (HMENU)kConsoleMidiClearButtonId, nullptr, nullptr);

            g_consoleMidiAutoScrollCheckHwnd = CreateWindowW(L"BUTTON", L"Auto-scroll to latest",
                WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                140, 706, 170, 20, g_settingsConsoleMidiPageHwnd, (HMENU)kConsoleMidiAutoScrollCheckId, nullptr, nullptr);
            SendMessageW(g_consoleMidiAutoScrollCheckHwnd, BM_SETCHECK, BST_CHECKED, 0);

            g_consoleMidiCountTextHwnd = CreateWindowW(L"STATIC", L"Total events: 0",
                WS_CHILD | WS_VISIBLE | SS_RIGHT,
                480, 708, 250, 20, g_settingsConsoleMidiPageHwnd, nullptr, nullptr, nullptr);
        }

        RECT organRect = {};
        GetClientRect(g_settingsOrganInfoPageHwnd, &organRect);
        g_settingsOrganInfoGroupHwnd = CreateWindowW(L"BUTTON", nullptr, WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
            organRect.left, organRect.top,
            organRect.right - organRect.left, organRect.bottom - organRect.top,
            g_settingsOrganInfoPageHwnd, nullptr, nullptr, nullptr);
        UpdateOrganInfoGroupTitle();

        {
            CreateWindowW(L"BUTTON", L"Hauptwerk Integration", WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
                10, 8, 740, 710, g_settingsHauptwerkPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC", L"Installed organs audio output",
                WS_CHILD | WS_VISIBLE,
                24, 32, 260, 20, g_settingsHauptwerkPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC",
                L"Select an organ, then assign the audio output device to be written into Output_Device.",
                WS_CHILD | WS_VISIBLE,
                24, 52, 680, 18, g_settingsHauptwerkPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC", nullptr,
                WS_CHILD | WS_VISIBLE | SS_ETCHEDHORZ,
                24, 78, 700, 2, g_settingsHauptwerkPageHwnd, nullptr, nullptr, nullptr);

            g_hauptwerkOrganListHwnd = CreateWindowW(WC_LISTVIEWW, nullptr,
                WS_CHILD | WS_VISIBLE | WS_BORDER | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                24, 88, 700, 130, g_settingsHauptwerkPageHwnd, (HMENU)kHauptwerkOrganListId, nullptr, nullptr);

            ListView_SetExtendedListViewStyle(g_hauptwerkOrganListHwnd, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);

            LVCOLUMNW col = {};
            col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
            col.pszText = const_cast<LPWSTR>(L"Organ"); col.cx = 180; ListView_InsertColumn(g_hauptwerkOrganListHwnd, 0, &col);
            col.pszText = const_cast<LPWSTR>(L"ID"); col.cx = 50; ListView_InsertColumn(g_hauptwerkOrganListHwnd, 1, &col);
            col.pszText = const_cast<LPWSTR>(L"Unique ID"); col.cx = 120; ListView_InsertColumn(g_hauptwerkOrganListHwnd, 2, &col);
            col.pszText = const_cast<LPWSTR>(L"Channels"); col.cx = 70; ListView_InsertColumn(g_hauptwerkOrganListHwnd, 3, &col);
            col.pszText = const_cast<LPWSTR>(L"Audio Device"); col.cx = 180; ListView_InsertColumn(g_hauptwerkOrganListHwnd, 4, &col);
            col.pszText = const_cast<LPWSTR>(L"Bidule Profile"); col.cx = 220; ListView_InsertColumn(g_hauptwerkOrganListHwnd, 5, &col);

            CreateWindowW(L"STATIC", L"Assigned Stops:",
                WS_CHILD | WS_VISIBLE,
                24, 226, 120, 20, g_settingsHauptwerkPageHwnd, nullptr, nullptr, nullptr);

            g_hauptwerkResetStopsButtonHwnd = CreateWindowW(L"BUTTON", L"Reset stop assignments",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                544, 222, 180, 24, g_settingsHauptwerkPageHwnd, (HMENU)kHauptwerkResetStopsButtonId, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Cache Presets...",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                354, 222, 180, 24, g_settingsHauptwerkPageHwnd, (HMENU)kHauptwerkCachePresetsButtonId, nullptr, nullptr);

            g_hauptwerkStopListHwnd = CreateWindowW(WC_LISTVIEWW, nullptr,
                WS_CHILD | WS_VISIBLE | WS_BORDER | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                24, 248, 700, 360, g_settingsHauptwerkPageHwnd, (HMENU)kHauptwerkStopListId, nullptr, nullptr);

            ListView_SetExtendedListViewStyle(g_hauptwerkStopListHwnd, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);

            LVCOLUMNW stopCol = {};
            stopCol.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
            stopCol.pszText = const_cast<LPWSTR>(L"Ahlborn Stop");   stopCol.cx = 145; ListView_InsertColumn(g_hauptwerkStopListHwnd, 0, &stopCol);
            stopCol.pszText = const_cast<LPWSTR>(L"Hauptwerk Stop"); stopCol.cx = 240; ListView_InsertColumn(g_hauptwerkStopListHwnd, 1, &stopCol);
            stopCol.pszText = const_cast<LPWSTR>(L"Ch");             stopCol.cx = 40;  ListView_InsertColumn(g_hauptwerkStopListHwnd, 2, &stopCol);
            stopCol.pszText = const_cast<LPWSTR>(L"CC");             stopCol.cx = 40;  ListView_InsertColumn(g_hauptwerkStopListHwnd, 3, &stopCol);
            stopCol.pszText = const_cast<LPWSTR>(L"ON");             stopCol.cx = 50;  ListView_InsertColumn(g_hauptwerkStopListHwnd, 4, &stopCol);
            stopCol.pszText = const_cast<LPWSTR>(L"OFF");            stopCol.cx = 50;  ListView_InsertColumn(g_hauptwerkStopListHwnd, 5, &stopCol);
            stopCol.pszText = const_cast<LPWSTR>(L"Midi Out");       stopCol.cx = 85;  ListView_InsertColumn(g_hauptwerkStopListHwnd, 6, &stopCol);

            CreateWindowW(L"STATIC", L"Assign device:",
                WS_CHILD | WS_VISIBLE | SS_RIGHT,
                24, 622, 120, 20, g_settingsHauptwerkPageHwnd, nullptr, nullptr, nullptr);

            g_hauptwerkAudioDeviceComboHwnd = CreateWindowW(L"COMBOBOX", nullptr,
                WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                156, 618, 410, 220, g_settingsHauptwerkPageHwnd, (HMENU)kHauptwerkAudioDeviceComboId, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Save assignment",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                584, 618, 140, 24, g_settingsHauptwerkPageHwnd, (HMENU)kHauptwerkSaveAudioAssignmentButtonId, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Clear Bidule Profiles...",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                584, 648, 140, 24, g_settingsHauptwerkPageHwnd, (HMENU)kHauptwerkClearBiduleProfileButtonId, nullptr, nullptr);

            bool autoAssignSwitchOutputs = true;
            LoadAutoAssignSwitchOutputs(autoAssignSwitchOutputs);
            HWND hAutoAssignCheck = CreateWindowW(L"BUTTON",
                L"Auto-assign Hauptwerk Virtual (A) to organ switch outputs on load",
                WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                24, 678, 540, 20, g_settingsHauptwerkPageHwnd,
                (HMENU)kHauptwerkAutoAssignSwitchOutputsCheckId, nullptr, nullptr);
            SendMessageW(hAutoAssignCheck, BM_SETCHECK, autoAssignSwitchOutputs ? BST_CHECKED : BST_UNCHECKED, 0);

            bool restoreOrganSwitchStates = true;
            LoadRestoreOrganSwitchStates(restoreOrganSwitchStates);
            HWND hRestoreStatesCheck = CreateWindowW(L"BUTTON",
                L"Restore saved organ switch states on load",
                WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                24, 702, 540, 20, g_settingsHauptwerkPageHwnd,
                (HMENU)kHauptwerkRestoreOrganSwitchStatesCheckId, nullptr, nullptr);
            SendMessageW(hRestoreStatesCheck, BM_SETCHECK, restoreOrganSwitchStates ? BST_CHECKED : BST_UNCHECKED, 0);

            bool hideHauptwerkOnConsolePowerOn = true;
            LoadHideHauptwerkOnConsolePowerOn(hideHauptwerkOnConsolePowerOn);
            HWND hHideHwCheck = CreateWindowW(L"BUTTON",
                L"Hide Hauptwerk on console power-on until an organ is loaded",
                WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                24, 726, 540, 20, g_settingsHauptwerkPageHwnd,
                (HMENU)kHideHauptwerkOnConsolePowerOnCheckId, nullptr, nullptr);
            SendMessageW(hHideHwCheck, BM_SETCHECK, hideHauptwerkOnConsolePowerOn ? BST_CHECKED : BST_UNCHECKED, 0);

            bool streamDeckAppAutoStart = true;
            LoadStreamDeckAppAutoStart(streamDeckAppAutoStart);
            HWND hSdAutoStartCheck = CreateWindowW(L"BUTTON",
                L"Auto-start and close the Elgato Stream Deck app with AhlbornBridge",
                WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                24, 750, 540, 20, g_settingsHauptwerkPageHwnd,
                (HMENU)kStreamDeckAppAutoStartCheckId, nullptr, nullptr);
            SendMessageW(hSdAutoStartCheck, BM_SETCHECK, streamDeckAppAutoStart ? BST_CHECKED : BST_UNCHECKED, 0);

            {
                // Bidule profiles deleted by hand must not stay associated. The loaded
                // organ is skipped: Bidule saves its profile again at unload.
                std::vector<InstalledOrganInfo> organs = LoadInstalledOrganInfos();
                int loaded = g_currentLoadedInstalledOrganIndex.load();
                for (int i = 0; i < static_cast<int>(organs.size()); ++i)
                    if (i + 1 != loaded)
                        ReconcileOrganBiduleProfiles(organs[i].uniqueOrganId);
            }
            RefreshHauptwerkAudioAssignmentsUI();
        }

        {
            const int leftLabel = 26;
            const int leftControl = 248;
            const int controlWidth = 320;
            const int rowHeight = 24;
            const int rowGap = 44;
            const int baseY = 58;

            CreateWindowW(L"STATIC", L"Main preferences",
                WS_CHILD | WS_VISIBLE,
                24, 16, 220, 20, g_settingsInfoPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC",
                L"Configure the default behavior of AhlbornBridge in a single place.",
                WS_CHILD | WS_VISIBLE,
                24, 36, 470, 18, g_settingsInfoPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC", nullptr,
                WS_CHILD | WS_VISIBLE | SS_ETCHEDHORZ,
                24, 64, 700, 2, g_settingsInfoPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC", L"Settings window behavior:",
                WS_CHILD | WS_VISIBLE | SS_RIGHT,
                leftLabel, baseY + 8, 206, 20, g_settingsInfoPageHwnd, nullptr, nullptr, nullptr);

            HWND hWindowBehaviorCombo = CreateWindowW(L"COMBOBOX", nullptr,
                WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                leftControl, baseY, controlWidth, 200,
                g_settingsInfoPageHwnd, (HMENU)kMainWindowBehaviorComboId, nullptr, nullptr);
            SendMessageW(hWindowBehaviorCombo, CB_ADDSTRING, 0, (LPARAM)L"Keep preferences window open");
            SendMessageW(hWindowBehaviorCombo, CB_ADDSTRING, 0, (LPARAM)L"Close automatically when all MIDI devices disconnect");

            bool closeOnDisconnect = false;
            LoadCloseSettingsOnDisconnect(closeOnDisconnect);
            g_closeSettingsOnDisconnect = closeOnDisconnect;
            SendMessageW(hWindowBehaviorCombo, CB_SETCURSEL, closeOnDisconnect ? 1 : 0, 0);

            CreateWindowW(L"STATIC", L"Debug console visibility:",
                WS_CHILD | WS_VISIBLE | SS_RIGHT,
                leftLabel, baseY + rowGap + 8, 206, 20, g_settingsInfoPageHwnd, nullptr, nullptr, nullptr);

            HWND hDebugConsoleCombo = CreateWindowW(L"COMBOBOX", nullptr,
                WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                leftControl, baseY + rowGap, controlWidth, 200,
                g_settingsInfoPageHwnd, (HMENU)kMainDebugConsoleComboId, nullptr, nullptr);
            SendMessageW(hDebugConsoleCombo, CB_ADDSTRING, 0, (LPARAM)L"Show debug console window");
            SendMessageW(hDebugConsoleCombo, CB_ADDSTRING, 0, (LPARAM)L"Hide debug console window");

            bool showConsole = true;
            LoadShowDebugConsole(showConsole);
            SendMessageW(hDebugConsoleCombo, CB_SETCURSEL, showConsole ? 0 : 1, 0);

            CreateWindowW(L"STATIC", L"Application update checks:",
                WS_CHILD | WS_VISIBLE | SS_RIGHT,
                leftLabel, baseY + (rowGap * 2) + 8, 206, 20, g_settingsInfoPageHwnd, nullptr, nullptr, nullptr);

            HWND hUpdateModeCombo = CreateWindowW(L"COMBOBOX", nullptr,
                WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                leftControl, baseY + (rowGap * 2), controlWidth, 200,
                g_settingsInfoPageHwnd, (HMENU)kMainUpdateModeComboId, nullptr, nullptr);
            SendMessageW(hUpdateModeCombo, CB_ADDSTRING, 0, (LPARAM)L"Check GitHub for updates at startup");
            SendMessageW(hUpdateModeCombo, CB_ADDSTRING, 0, (LPARAM)L"Check manually only");

            bool checkForUpdateOnStart = true;
            LoadCheckForUpdateOnStart(checkForUpdateOnStart);
            SendMessageW(hUpdateModeCombo, CB_SETCURSEL, checkForUpdateOnStart ? 0 : 1, 0);

            CreateWindowW(L"STATIC", L"Current application version:",
                WS_CHILD | WS_VISIBLE | SS_RIGHT,
                leftLabel, baseY + (rowGap * 3) + 8, 206, 20, g_settingsInfoPageHwnd, nullptr, nullptr, nullptr);

            wchar_t versionText[128] = {};
            wsprintfW(versionText, L"%hs", APP_VERSION);
            CreateWindowW(L"STATIC", versionText,
                WS_CHILD | WS_VISIBLE,
                leftControl + 6, baseY + (rowGap * 3) + 8, 180, 20, g_settingsInfoPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC", L"Update source:",
                WS_CHILD | WS_VISIBLE | SS_RIGHT,
                leftLabel, baseY + (rowGap * 4) + 8, 206, 20, g_settingsInfoPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"STATIC", L"GitHub Releases - paoloantiga70/AhlbornBridge2",
                WS_CHILD | WS_VISIBLE,
                leftControl + 6, baseY + (rowGap * 4) + 8, 360, 20, g_settingsInfoPageHwnd, nullptr, nullptr, nullptr);

            CreateWindowW(L"BUTTON", L"Check for Update Now",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                leftControl, baseY + (rowGap * 5), 170, rowHeight,
                g_settingsInfoPageHwnd, (HMENU)kMainCheckNowButtonId, nullptr, nullptr);

            CreateWindowW(L"STATIC",
                L"This first tab uses a cleaner Hauptwerk-style aligned layout. The other tabs can follow the same model.",
                WS_CHILD | WS_VISIBLE,
                24, baseY + (rowGap * 6), 700, 18, g_settingsInfoPageHwnd, nullptr, nullptr, nullptr);
        }

        CreateWindowW(L"BUTTON", L"FE (Active sensing)", WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
            10, 10, 500, 106, g_settingsMidiPageHwnd, nullptr, nullptr, nullptr);

        g_feLedHwnd = CreateWindowW(kLedStripClassName, nullptr, WS_CHILD | WS_VISIBLE,
            22, 30, 20, 20, g_settingsMidiPageHwnd, (HMENU)106, nullptr, nullptr);

        CreateWindowW(L"STATIC", L"FE", WS_CHILD | WS_VISIBLE,
            48, 32, 120, 16, g_settingsMidiPageHwnd, nullptr, nullptr, nullptr);

        {
            bool activeSensingEnabled = true;
            LoadActiveSensingEnabled(activeSensingEnabled);
            g_activeSensingEnabled.store(activeSensingEnabled);
            HWND hActiveSensingCheck = CreateWindowW(L"BUTTON", L"Enable Active Sensing sender (0xFE every 200 ms)",
                WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                22, 52, 460, 18, g_settingsMidiPageHwnd, (HMENU)kActiveSensingCheckId, nullptr, nullptr);
            SendMessageW(hActiveSensingCheck, BM_SETCHECK, activeSensingEnabled ? BST_CHECKED : BST_UNCHECKED, 0);
        }

        {
            CreateWindowW(L"STATIC", L"Output port:",
                WS_CHILD | WS_VISIBLE | SS_RIGHT,
                22, 80, 100, 18, g_settingsMidiPageHwnd, nullptr, nullptr, nullptr);

            g_activeSensingOutputComboHwnd = CreateWindowW(L"COMBOBOX", nullptr,
                WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                128, 76, 370, 200, g_settingsMidiPageHwnd,
                (HMENU)kActiveSensingOutputComboId, nullptr, nullptr);

            // Populate with all available MIDI output devices
            std::wstring savedOutputName;
            LoadActiveSensingOutputName(savedOutputName);
            if (savedOutputName.empty())
                savedOutputName = L"Default App Loopback (A)";

            UINT numOutDevs = midiOutGetNumDevs();
            int selIdx = 0;
            for (UINT i = 0; i < numOutDevs; ++i)
            {
                MIDIOUTCAPS caps = {};
                if (midiOutGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
                {
                    int idx = static_cast<int>(SendMessageW(g_activeSensingOutputComboHwnd,
                        CB_ADDSTRING, 0, (LPARAM)caps.szPname));
                    if (std::wstring(caps.szPname) == savedOutputName)
                        selIdx = idx;
                }
            }
            SendMessageW(g_activeSensingOutputComboHwnd, CB_SETCURSEL, selIdx, 0);
        }

        SetTimer(hWnd, kLedTimerId, kLedTimerIntervalMs, nullptr);
        return 0;
    }
    case WM_COMMAND:
    {
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kActiveSensingCheckId)
        {
            HWND hCheck = reinterpret_cast<HWND>(lParam);
            if (!hCheck)
                hCheck = GetDlgItem(g_settingsMidiPageHwnd ? g_settingsMidiPageHwnd : hWnd, kActiveSensingCheckId);
            bool enabled = SendMessageW(hCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
            SaveActiveSensingEnabled(enabled);
            return 0;
        }
        if (HIWORD(wParam) == CBN_SELCHANGE && LOWORD(wParam) == kActiveSensingOutputComboId)
        {
            HWND hCombo = reinterpret_cast<HWND>(lParam);
            if (!hCombo) hCombo = g_activeSensingOutputComboHwnd;
            if (hCombo)
            {
                int sel = static_cast<int>(SendMessageW(hCombo, CB_GETCURSEL, 0, 0));
                if (sel != CB_ERR)
                {
                    wchar_t buf[256] = {};
                    SendMessageW(hCombo, CB_GETLBTEXT, sel, (LPARAM)buf);
                    SaveActiveSensingOutputName(buf);
                }
            }
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kAutoCloseCheckId)
        {
            HWND hCheck = reinterpret_cast<HWND>(lParam);
            if (!hCheck)
            {
                hCheck = GetDlgItem(g_settingsInfoPageHwnd ? g_settingsInfoPageHwnd : hWnd, kAutoCloseCheckId);
            }

            bool enabled = SendMessageW(hCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
            g_closeSettingsOnDisconnect = enabled;
            SaveCloseSettingsOnDisconnect(enabled);
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kShowConsoleCheckId)
        {
            HWND hCheck = reinterpret_cast<HWND>(lParam);
            if (!hCheck)
            {
                hCheck = GetDlgItem(g_settingsInfoPageHwnd ? g_settingsInfoPageHwnd : hWnd, kShowConsoleCheckId);
            }

            bool show = SendMessageW(hCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
            HWND hConsoleWnd = GetConsoleWindow();
            if (hConsoleWnd)
            {
                ShowWindow(hConsoleWnd, show ? SW_SHOW : SW_HIDE);
            }
            SaveShowDebugConsole(show);
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kCheckForUpdateOnStartCheckId)
        {
            HWND hCheck = reinterpret_cast<HWND>(lParam);
            if (!hCheck)
            {
                hCheck = GetDlgItem(g_settingsInfoPageHwnd ? g_settingsInfoPageHwnd : hWnd, kCheckForUpdateOnStartCheckId);
            }

            bool enabled = SendMessageW(hCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
            SaveCheckForUpdateOnStart(enabled);
            return 0;
        }
        if (HIWORD(wParam) == CBN_SELCHANGE && LOWORD(wParam) == kMainWindowBehaviorComboId)
        {
            HWND hCombo = reinterpret_cast<HWND>(lParam);
            if (!hCombo)
            {
                hCombo = GetDlgItem(g_settingsInfoPageHwnd ? g_settingsInfoPageHwnd : hWnd, kMainWindowBehaviorComboId);
            }

            int selectedIndex = static_cast<int>(SendMessageW(hCombo, CB_GETCURSEL, 0, 0));
            bool enabled = (selectedIndex == 1);
            g_closeSettingsOnDisconnect = enabled;
            SaveCloseSettingsOnDisconnect(enabled);
            return 0;
        }
        if (HIWORD(wParam) == CBN_SELCHANGE && LOWORD(wParam) == kMainDebugConsoleComboId)
        {
            HWND hCombo = reinterpret_cast<HWND>(lParam);
            if (!hCombo)
            {
                hCombo = GetDlgItem(g_settingsInfoPageHwnd ? g_settingsInfoPageHwnd : hWnd, kMainDebugConsoleComboId);
            }

            int selectedIndex = static_cast<int>(SendMessageW(hCombo, CB_GETCURSEL, 0, 0));
            bool show = (selectedIndex != 1);
            HWND hConsoleWnd = GetConsoleWindow();
            if (hConsoleWnd)
            {
                ShowWindow(hConsoleWnd, show ? SW_SHOW : SW_HIDE);
            }
            SaveShowDebugConsole(show);
            return 0;
        }
        if (HIWORD(wParam) == CBN_SELCHANGE && LOWORD(wParam) == kMainUpdateModeComboId)
        {
            HWND hCombo = reinterpret_cast<HWND>(lParam);
            if (!hCombo)
            {
                hCombo = GetDlgItem(g_settingsInfoPageHwnd ? g_settingsInfoPageHwnd : hWnd, kMainUpdateModeComboId);
            }

            int selectedIndex = static_cast<int>(SendMessageW(hCombo, CB_GETCURSEL, 0, 0));
            SaveCheckForUpdateOnStart(selectedIndex != 1);
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kMainCheckNowButtonId)
        {
            CheckForUpdateInteractive(hWnd);
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kSdSendButtonId)
        {
            // Stop Stream Deck so we can safely write profile files
            system("taskkill /f /im StreamDeck.exe >nul 2>&1");
            Sleep(2000);

            // Installed profiles are reinstalled from the regenerated packages;
            // without one, only the packages are created (Stream Deck imports them).
            bool ok = SyncStreamDeckOrganProfiles(true) || CreateStreamDeckProfileFromSettings();

            // Restart Stream Deck to pick up the new/updated profile
            Sleep(1000);
            ShellExecuteW(nullptr, L"open",
                L"C:\\Program Files\\Elgato\\StreamDeck\\StreamDeck.exe",
                nullptr, nullptr, SW_HIDE);

            if (ok)
                MessageBoxW(hWnd, L"Stream Deck profile created!\nStream Deck has been restarted.", L"Stream Deck", MB_OK | MB_ICONINFORMATION);
            else
                MessageBoxW(hWnd, L"Failed to create Stream Deck profile.\nCheck that organs are installed.", L"Stream Deck", MB_OK | MB_ICONERROR);
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kSdSwitchesProfileButtonId)
        {
            system("taskkill /f /im StreamDeck.exe >nul 2>&1");
            Sleep(2000);

            bool ok = CreateStreamDeckSwitchesProfile();

            Sleep(1000);
            ShellExecuteW(nullptr, L"open",
                L"C:\\Program Files\\Elgato\\StreamDeck\\StreamDeck.exe",
                nullptr, nullptr, SW_HIDE);

            if (ok)
                MessageBoxW(hWnd, L"Switches profile created!\nStream Deck has been restarted.", L"Stream Deck", MB_OK | MB_ICONINFORMATION);
            else
                MessageBoxW(hWnd, L"Failed to create Switches profile.\nCheck that switches are configured in Settings.xml.", L"Stream Deck", MB_OK | MB_ICONERROR);
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kSdOrganLoadedProfileButtonId)
        {
            system("taskkill /f /im StreamDeck.exe >nul 2>&1");
            Sleep(2000);

            bool ok = CreateStreamDeckOrganLoadedProfile();

            Sleep(1000);
            ShellExecuteW(nullptr, L"open",
                L"C:\\Program Files\\Elgato\\StreamDeck\\StreamDeck.exe",
                nullptr, nullptr, SW_HIDE);

            if (ok)
                MessageBoxW(hWnd, L"OrganLoaded profile created!\nStream Deck has been restarted.", L"Stream Deck", MB_OK | MB_ICONINFORMATION);
            else
                MessageBoxW(hWnd, L"Failed to create OrganLoaded profile.", L"Stream Deck", MB_OK | MB_ICONERROR);
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kSdPluginUpdateButtonId)
        {
            CheckForPluginUpdateInteractive(hWnd);
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kSdPipeServerCheckId)
        {
            BOOL isChecked = SendMessage(g_sdPipeServerCheckHwnd, BM_GETCHECK, 0, 0) == BST_CHECKED;
            bool enabled = isChecked != FALSE;
            SaveStreamDeckPipeServerEnabled(enabled);

            if (enabled)
                StartStreamDeckPipeServer();
            else
                StopStreamDeckPipeServer();

            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kHauptwerkCachePresetsButtonId)
        {
            ShowCachePresetWindow((HINSTANCE)GetWindowLongPtrW(hWnd, GWLP_HINSTANCE), hWnd);
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kHauptwerkSaveAudioAssignmentButtonId)
        {
            if (!g_hauptwerkOrganListHwnd || !g_hauptwerkAudioDeviceComboHwnd)
                return 0;

            int selectedOrgan = ListView_GetNextItem(g_hauptwerkOrganListHwnd, -1, LVNI_SELECTED);
            int selectedDevice = static_cast<int>(SendMessageW(g_hauptwerkAudioDeviceComboHwnd, CB_GETCURSEL, 0, 0));
            if (selectedOrgan < 0 || selectedOrgan >= static_cast<int>(g_hauptwerkOrgans.size()) ||
                selectedDevice == CB_ERR || selectedDevice >= static_cast<int>(g_hauptwerkAudioDevices.size()))
            {
                MessageBoxW(hWnd, L"Select an organ and an audio device first.", L"Hauptwerk", MB_OK | MB_ICONWARNING);
                return 0;
            }

            const auto& organ = g_hauptwerkOrgans[selectedOrgan];
            const auto& device = g_hauptwerkAudioDevices[selectedDevice];
            if (SaveInstalledOrganOutputDevice(organ.uniqueOrganId, device.id))
            {
                RefreshHauptwerkAudioAssignmentsUI();
                ListView_SetItemState(g_hauptwerkOrganListHwnd, selectedOrgan, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
                SyncHauptwerkAudioComboToSelection();

                // If this organ is currently loaded, offer to reload it with the new audio device.
                int organOneBased = selectedOrgan + 1;
                if (g_currentLoadedInstalledOrganIndex.load() == organOneBased)
                {
                    int answer = MessageBoxW(hWnd,
                        L"This organ is currently loaded.\nUnload and reload it now to apply the new audio device?",
                        L"Hauptwerk", MB_YESNO | MB_ICONQUESTION);
                    if (answer == IDYES)
                    {
                        // EnqueueLoadInstalledOrgan already handles unload+wait internally
                        // when an organ is currently loaded. No need to enqueue a separate unload.
                        EnqueueLoadInstalledOrgan(organOneBased);
                    }
                }
            }
            else
            {
                MessageBoxW(hWnd, L"Failed to save the organ audio assignment.", L"Hauptwerk", MB_OK | MB_ICONERROR);
            }
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kHauptwerkClearBiduleProfileButtonId)
        {
            if (!g_hauptwerkOrganListHwnd) return 0;
            int selectedOrgan = ListView_GetNextItem(g_hauptwerkOrganListHwnd, -1, LVNI_SELECTED);
            if (selectedOrgan < 0 || selectedOrgan >= static_cast<int>(g_hauptwerkOrgans.size()))
            {
                MessageBoxW(hWnd, L"Select an organ first.", L"Hauptwerk", MB_OK | MB_ICONWARNING);
                return 0;
            }
            const auto& organ = g_hauptwerkOrgans[selectedOrgan];
            const std::wstring uid = organ.uniqueOrganId;
            const wchar_t* title = L"Clear Bidule Profiles";

            if (g_currentLoadedInstalledOrganIndex.load() == selectedOrgan + 1)
            {
                MessageBoxW(hWnd, L"This organ is loaded: Bidule saves its profile again when the organ is unloaded.\n\n"
                                  L"Unload the organ first.", title, MB_OK | MB_ICONINFORMATION);
                return 0;
            }

            std::vector<std::wstring> files = ListOrganBiduleProfileFiles(uid);
            bool deleteFiles = false;
            if (!files.empty())
            {
                std::wstring msg = L"Bidule profiles of '" + organ.name + L"':\n\n";
                for (const auto& f : files)
                {
                    size_t sep = f.find_last_of(L"\\/");
                    msg += L"    " + (sep == std::wstring::npos ? f : f.substr(sep + 1)) + L"\n";
                }
                msg += L"\nYes: delete all these files (with their backups and remembered gains).\n"
                       L"No: only remove the association and keep the files.\n\n"
                       L"The organ then starts from the Default template; its profile is saved again at unload.";
                int answer = MessageBoxW(hWnd, msg.c_str(), title, MB_YESNOCANCEL | MB_ICONQUESTION | MB_DEFBUTTON3);
                if (answer == IDCANCEL)
                    return 0;
                deleteFiles = (answer == IDYES);
            }
            else if (organ.biduleProfile.empty())
            {
                MessageBoxW(hWnd, L"This organ has no Bidule profiles.", title, MB_OK | MB_ICONINFORMATION);
                return 0;
            }

            int deleted = ClearOrganBiduleProfiles(uid, deleteFiles);
            if (deleteFiles && deleted < static_cast<int>(files.size()))
                MessageBoxW(hWnd, L"Some profile files could not be deleted (in use?).", title, MB_OK | MB_ICONWARNING);
            RefreshHauptwerkAudioAssignmentsUI();
            ListView_SetItemState(g_hauptwerkOrganListHwnd, selectedOrgan, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kHauptwerkResetStopsButtonId)
        {
            if (!g_hauptwerkOrganListHwnd) return 0;
            int selectedOrgan = ListView_GetNextItem(g_hauptwerkOrganListHwnd, -1, LVNI_SELECTED);
            if (selectedOrgan < 0 || selectedOrgan >= static_cast<int>(g_hauptwerkOrgans.size()))
            {
                MessageBoxW(hWnd, L"Select an organ first.", L"Reset stop assignments", MB_OK | MB_ICONWARNING);
                return 0;
            }

            const auto& organ = g_hauptwerkOrgans[selectedOrgan];
            int organOneBased = selectedOrgan + 1;
            bool wasLoaded = (organOneBased > 0 && g_currentLoadedInstalledOrganIndex.load() == organOneBased);

            std::wstring confirmMsg = L"Are you sure you want to delete all stop assignments for:\n"
                + organ.name + L"?\n\n"
                + L"This will remove the SwitchInputOutput section from Hauptwerk's configuration.";
            if (wasLoaded)
            {
                confirmMsg += L"\n\nThe organ is currently loaded and will be reloaded so Hauptwerk can recreate the section.";
            }

            int answer = MessageBoxW(hWnd, confirmMsg.c_str(), L"Reset stop assignments", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
            if (answer != IDYES)
                return 0;

            if (wasLoaded)
            {
                EnqueueUnloadOrgan();
                for (int w = 0; w < 100 && g_currentLoadedInstalledOrganIndex.load() > 0; ++w)
                {
                    Sleep(100);
                }
            }

            bool ok = ResetOrganSwitchInputOutput(organ.uniqueOrganId);
            if (!ok)
            {
                MessageBoxW(hWnd, L"Failed to reset the organ configuration file.", L"Reset stop assignments", MB_OK | MB_ICONERROR);
                return 0;
            }

            if (g_hauptwerkStopListHwnd)
            {
                ListView_DeleteAllItems(g_hauptwerkStopListHwnd);
            }

            if (wasLoaded && organOneBased > 0)
            {
                EnqueueLoadInstalledOrgan(organOneBased);
                MessageBoxW(hWnd, L"Stop assignments reset successfully.\nHauptwerk organ reload has been requested.", L"Reset stop assignments", MB_OK | MB_ICONINFORMATION);
            }
            else
            {
                MessageBoxW(hWnd, L"Stop assignments reset successfully.", L"Reset stop assignments", MB_OK | MB_ICONINFORMATION);
            }
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kHauptwerkAutoAssignSwitchOutputsCheckId)
        {
            HWND hCheck = reinterpret_cast<HWND>(lParam);
            if (!hCheck)
                hCheck = GetDlgItem(g_settingsHauptwerkPageHwnd ? g_settingsHauptwerkPageHwnd : hWnd, kHauptwerkAutoAssignSwitchOutputsCheckId);
            bool enabled = SendMessageW(hCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
            SaveAutoAssignSwitchOutputs(enabled);
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kHauptwerkRestoreOrganSwitchStatesCheckId)
        {
            HWND hCheck = reinterpret_cast<HWND>(lParam);
            if (!hCheck)
                hCheck = GetDlgItem(g_settingsHauptwerkPageHwnd ? g_settingsHauptwerkPageHwnd : hWnd, kHauptwerkRestoreOrganSwitchStatesCheckId);
            bool enabled = SendMessageW(hCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
            SaveRestoreOrganSwitchStates(enabled);
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kHideHauptwerkOnConsolePowerOnCheckId)
        {
            HWND hCheck = reinterpret_cast<HWND>(lParam);
            if (!hCheck)
                hCheck = GetDlgItem(g_settingsHauptwerkPageHwnd ? g_settingsHauptwerkPageHwnd : hWnd, kHideHauptwerkOnConsolePowerOnCheckId);
            bool enabled = SendMessageW(hCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
            SaveHideHauptwerkOnConsolePowerOn(enabled);
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kStreamDeckAppAutoStartCheckId)
        {
            HWND hCheck = reinterpret_cast<HWND>(lParam);
            if (!hCheck)
                hCheck = GetDlgItem(g_settingsHauptwerkPageHwnd ? g_settingsHauptwerkPageHwnd : hWnd, kStreamDeckAppAutoStartCheckId);
            bool enabled = SendMessageW(hCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
            SaveStreamDeckAppAutoStart(enabled);
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kBiduleBrowseButtonId)
        {
            std::wstring bidulePath;
            if (PickBiduleExecutable(hWnd, bidulePath))
            {
                SaveBidulePath(bidulePath);
                RefreshBiduleSettingsUI();
            }
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kBiduleAutoDetectButtonId)
        {
            std::wstring bidulePath = DetectBiduleExePath();
            if (bidulePath.empty())
            {
                MessageBoxW(hWnd, L"Bidule was not found automatically. Use Browse to select Bidule.exe.", L"Bidule", MB_OK | MB_ICONINFORMATION);
            }
            RefreshBiduleSettingsUI();
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kBiduleCloseOnUnloadCheckId)
        {
            HWND hCheck = reinterpret_cast<HWND>(lParam);
            if (!hCheck)
                hCheck = g_biduleCloseOnUnloadCheckHwnd;
            bool enabled = SendMessageW(hCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
            SaveBiduleCloseOnUnload(enabled);
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kBiduleHideHwOnAltiverbUiCheckId)
        {
            HWND hCheck = reinterpret_cast<HWND>(lParam);
            if (!hCheck)
                hCheck = g_biduleHideHwOnAltiverbUiCheckHwnd;
            bool enabled = SendMessageW(hCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
            SaveBiduleHideHauptwerkOnAltiverbUi(enabled);
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kBiduleOscSendButtonId)
        {
            wchar_t addrBuf[128] = {};
            wchar_t valueBuf[1024] = {};
            wchar_t portBuf[32] = {};
            if (g_biduleOscAddressEditHwnd) GetWindowTextW(g_biduleOscAddressEditHwnd, addrBuf, static_cast<int>(_countof(addrBuf)));
            if (g_biduleOscValueEditHwnd) GetWindowTextW(g_biduleOscValueEditHwnd, valueBuf, static_cast<int>(_countof(valueBuf)));
            if (g_biduleOscPortEditHwnd) GetWindowTextW(g_biduleOscPortEditHwnd, portBuf, static_cast<int>(_countof(portBuf)));

            unsigned short port = 3210;
            int parsed = _wtoi(portBuf);
            if (parsed > 0 && parsed <= 65535)
                port = static_cast<unsigned short>(parsed);

            if (SendBiduleOscStringCommand(addrBuf, valueBuf, port))
            {
                if (g_biduleOscStatusTextHwnd)
                    SetWindowTextW(g_biduleOscStatusTextHwnd, L"OSC command sent.");
            }
            else
            {
                if (g_biduleOscStatusTextHwnd)
                    SetWindowTextW(g_biduleOscStatusTextHwnd, L"Failed to send OSC command.");
            }
            SetTimer(hWnd, kBiduleOscStatusTimerId, 3000, nullptr);
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kBiduleUdpPortsApplyButtonId)
        {
            auto readPort = [](HWND hEdit, int fallback) -> int {
                if (!hEdit) return fallback;
                wchar_t buf[16] = {};
                GetWindowTextW(hEdit, buf, static_cast<int>(_countof(buf)));
                int v = _wtoi(buf);
                return (v > 0 && v <= 65535) ? v : fallback;
            };

            bool dspEnabled   = g_biduleDspPortCheckHwnd   && SendMessageW(g_biduleDspPortCheckHwnd,   BM_GETCHECK, 0, 0) == BST_CHECKED;
            bool levelEnabled = g_biduleLevelPortCheckHwnd && SendMessageW(g_biduleLevelPortCheckHwnd, BM_GETCHECK, 0, 0) == BST_CHECKED;
            bool oscOutEnabled= g_biduleOscOutCheckHwnd    && SendMessageW(g_biduleOscOutCheckHwnd,    BM_GETCHECK, 0, 0) == BST_CHECKED;

            int dspPort   = readPort(g_biduleDspPortEditHwnd, 5000);
            int levelPort = readPort(g_biduleLevelPortEditHwnd, 5001);
            int oscOutPort= readPort(g_biduleOscOutPortEditHwnd, 3210);

            bool saved = SaveBiduleOscPorts(dspEnabled, dspPort, levelEnabled, levelPort, oscOutEnabled, oscOutPort);

            // Restart the input listeners so the new ports/enable flags apply now.
            StopOscListeners();
            StartOscListeners();

            if (g_biduleUdpPortsStatusHwnd)
                SetWindowTextW(g_biduleUdpPortsStatusHwnd,
                    saved ? L"Ports applied and listeners restarted." : L"Failed to save port settings.");
            SetTimer(hWnd, kBiduleOscStatusTimerId, 3000, nullptr);
            RefreshBiduleSettingsUI();
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kProcessMgrRefreshButtonId)
        {
            if (g_processMgrStatusTextHwnd)
            {
                bool installed = false;
                SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
                if (scm)
                {
                    SC_HANDLE svc = OpenServiceW(scm, L"AhlbornBridgeProcessManager",
                        SERVICE_QUERY_STATUS);
                    if (svc)
                    {
                        installed = true;
                        SERVICE_STATUS ss = {};
                        QueryServiceStatus(svc, &ss);
                        const wchar_t* state = L"Unknown";
                        switch (ss.dwCurrentState)
                        {
                        case SERVICE_RUNNING:       state = L"Running"; break;
                        case SERVICE_STOPPED:       state = L"Stopped"; break;
                        case SERVICE_START_PENDING: state = L"Starting..."; break;
                        case SERVICE_STOP_PENDING:  state = L"Stopping..."; break;
                        case SERVICE_PAUSED:        state = L"Paused"; break;
                        }
                        SetWindowTextW(g_processMgrStatusTextHwnd, state);
                        CloseServiceHandle(svc);
                    }
                    else
                    {
                        SetWindowTextW(g_processMgrStatusTextHwnd, L"Not installed");
                    }
                    CloseServiceHandle(scm);
                }
                else
                {
                    SetWindowTextW(g_processMgrStatusTextHwnd, L"Cannot open SCM");
                }

                // Update the install/uninstall button label to reflect current state
                HWND hBtn = GetDlgItem(g_settingsProcessMgrPageHwnd, kProcessMgrUninstallButtonId);
                if (hBtn)
                    SetWindowTextW(hBtn, installed ? L"Uninstall Service" : L"Install Service");
            }
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kProcessMgrStartButtonId)
        {
            // Check if service is already registered (no elevation needed for query)
            bool alreadyInstalled = false;
            {
                SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
                if (scm)
                {
                    SC_HANDLE svc = OpenServiceW(scm, L"AhlbornBridgeProcessManager", SERVICE_QUERY_STATUS);
                    if (svc) { alreadyInstalled = true; CloseServiceHandle(svc); }
                    CloseServiceHandle(scm);
                }
            }

            SHELLEXECUTEINFOW sei = {};
            sei.cbSize = sizeof(sei);
            sei.fMask  = SEE_MASK_NOCLOSEPROCESS;
            sei.lpVerb = L"runas";
            sei.nShow  = SW_HIDE;

            std::wstring svcExe;
            if (alreadyInstalled)
            {
                // Service registered but stopped – just start it
                sei.lpFile       = L"sc.exe";
                sei.lpParameters = L"start AhlbornBridgeProcessManager";
            }
            else
            {
                // Not installed yet – install (which also starts it)
                wchar_t exePath[MAX_PATH] = {};
                GetModuleFileNameW(nullptr, exePath, MAX_PATH);
                wchar_t* lastSlash = wcsrchr(exePath, L'\\');
                if (lastSlash) *lastSlash = L'\0';
                svcExe           = std::wstring(exePath) + L"\\ProcessManagerService.exe";
                sei.lpFile       = svcExe.c_str();
                sei.lpParameters = L"--install";
            }

            if (!ShellExecuteExW(&sei))
            {
                DWORD err = GetLastError();
                if (err != ERROR_CANCELLED)
                    MessageBoxW(hWnd, L"Could not start the service (elevation required).",
                        L"Process Manager", MB_OK | MB_ICONERROR);
            }
            else
            {
                if (sei.hProcess) { WaitForSingleObject(sei.hProcess, 5000); CloseHandle(sei.hProcess); }
                Sleep(500);
                SendMessageW(hWnd, WM_COMMAND,
                    MAKEWPARAM(kProcessMgrRefreshButtonId, BN_CLICKED),
                    reinterpret_cast<LPARAM>(GetDlgItem(g_settingsProcessMgrPageHwnd, kProcessMgrRefreshButtonId)));
            }
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kProcessMgrStopButtonId)
        {
            // Stopping requires admin; use sc.exe with runas elevation
            SHELLEXECUTEINFOW sei = {};
            sei.cbSize    = sizeof(sei);
            sei.fMask     = SEE_MASK_NOCLOSEPROCESS;
            sei.lpVerb    = L"runas";
            sei.lpFile    = L"sc.exe";
            sei.lpParameters = L"stop AhlbornBridgeProcessManager";
            sei.nShow     = SW_HIDE;
            if (!ShellExecuteExW(&sei))
            {
                DWORD err = GetLastError();
                if (err != ERROR_CANCELLED)
                    MessageBoxW(hWnd, L"Could not stop the service (elevation required).",
                        L"Process Manager", MB_OK | MB_ICONERROR);
            }
            else
            {
                if (sei.hProcess) { WaitForSingleObject(sei.hProcess, 15000); CloseHandle(sei.hProcess); }
                Sleep(1000);
                SendMessageW(hWnd, WM_COMMAND,
                    MAKEWPARAM(kProcessMgrRefreshButtonId, BN_CLICKED),
                    reinterpret_cast<LPARAM>(GetDlgItem(g_settingsProcessMgrPageHwnd, kProcessMgrRefreshButtonId)));
            }
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kProcessMgrUninstallButtonId)
        {
            // Determine current state
            bool installed = false;
            {
                SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
                if (scm)
                {
                    SC_HANDLE svc = OpenServiceW(scm, L"AhlbornBridgeProcessManager", SERVICE_QUERY_STATUS);
                    if (svc) { installed = true; CloseServiceHandle(svc); }
                    CloseServiceHandle(scm);
                }
            }

            wchar_t exePath[MAX_PATH] = {};
            GetModuleFileNameW(nullptr, exePath, MAX_PATH);
            wchar_t* lastSlash = wcsrchr(exePath, L'\\');
            if (lastSlash) *lastSlash = L'\0';
            std::wstring svcExe = std::wstring(exePath) + L"\\ProcessManagerService.exe";

            SHELLEXECUTEINFOW sei = {};
            sei.cbSize = sizeof(sei);
            sei.fMask  = SEE_MASK_NOCLOSEPROCESS;
            sei.lpVerb = L"runas";
            sei.lpFile = svcExe.c_str();
            sei.nShow  = SW_HIDE;

            if (installed)
            {
                int answer = MessageBoxW(hWnd,
                    L"Uninstall the AhlbornBridge Process Manager service?\n\n"
                    L"Hauptwerk will no longer run at REALTIME priority.",
                    L"Process Manager", MB_YESNO | MB_ICONQUESTION);
                if (answer != IDYES) return 0;
                sei.lpParameters = L"--uninstall";
            }
            else
            {
                sei.lpParameters = L"--install";
            }

            if (!ShellExecuteExW(&sei))
            {
                DWORD err = GetLastError();
                if (err != ERROR_CANCELLED)
                    MessageBoxW(hWnd,
                        installed ? L"Could not uninstall the service (elevation required)."
                                  : L"Could not install the service (elevation required).",
                        L"Process Manager", MB_OK | MB_ICONERROR);
            }
            else
            {
                if (sei.hProcess) { WaitForSingleObject(sei.hProcess, 15000); CloseHandle(sei.hProcess); }
                Sleep(1000);
                SendMessageW(hWnd, WM_COMMAND,
                    MAKEWPARAM(kProcessMgrRefreshButtonId, BN_CLICKED),
                    reinterpret_cast<LPARAM>(GetDlgItem(g_settingsProcessMgrPageHwnd, kProcessMgrRefreshButtonId)));
            }
            return 0;
        }
        // Priority combo changes — save immediately
        if (HIWORD(wParam) == CBN_SELCHANGE &&
            (LOWORD(wParam) == kProcessMgrIdlePriorityComboId ||
             LOWORD(wParam) == kProcessMgrLoadedPriorityComboId))
        {
            auto getComboText = [](HWND hCombo) -> std::wstring
            {
                int sel = (int)SendMessageW(hCombo, CB_GETCURSEL, 0, 0);
                if (sel == CB_ERR) return L"HIGH";
                wchar_t buf[32] = {};
                SendMessageW(hCombo, CB_GETLBTEXT, sel, (LPARAM)buf);
                return buf;
            };
            std::wstring idlePri   = getComboText(g_processMgrIdlePriorityComboHwnd);
            std::wstring loadedPri = getComboText(g_processMgrLoadedPriorityComboHwnd);
            SaveHauptwerkPrioritySettings(idlePri, loadedPri);
            printf("[ProcessMgr] Priority settings saved: idle=%S loaded=%S\n",
                idlePri.c_str(), loadedPri.c_str());
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kConsoleMidiClearButtonId)
        {
            ClearConsoleMidiMonitorEvents();
            if (g_consoleMidiListViewHwnd)
            {
                ListView_DeleteAllItems(g_consoleMidiListViewHwnd);
            }
            g_consoleMidiTotalEventCount = 0;
            if (g_consoleMidiCountTextHwnd)
            {
                SetWindowTextW(g_consoleMidiCountTextHwnd, L"Total events: 0");
            }
            return 0;
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kBiduleOscMonitorClearButtonId)
        {
            ClearOscMonitorEvents();
            if (g_biduleOscMonitorListHwnd)
                ListView_DeleteAllItems(g_biduleOscMonitorListHwnd);
            g_biduleOscMonitorTotalCount = 0;
            return 0;
        }
        break;
    }
        if (wParam == DBT_DEVICEARRIVAL || wParam == DBT_DEVICEREMOVECOMPLETE || wParam == DBT_DEVNODES_CHANGED)
        {
            HandleMidiDeviceChange(hWnd);
        }
        return 0;
    case WM_GETMINMAXINFO:
    {
        // Enforce a sensible minimum size so controls remain usable.
        MINMAXINFO* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize.x = 780;
        mmi->ptMinTrackSize.y = 640;
        return 0;
    }
    case WM_SIZE:
    {
        if (g_settingsTabHwnd && IsWindow(g_settingsTabHwnd))
        {
            RECT clientRect = {};
            GetClientRect(hWnd, &clientRect);
            const int margin = 8;
            MoveWindow(g_settingsTabHwnd,
                margin, margin,
                clientRect.right - clientRect.left - (margin * 2),
                clientRect.bottom - clientRect.top - (margin * 2),
                TRUE);

            RECT tabRect = {};
            GetClientRect(g_settingsTabHwnd, &tabRect);
            TabCtrl_AdjustRect(g_settingsTabHwnd, FALSE, &tabRect);
            MapWindowPoints(g_settingsTabHwnd, hWnd, reinterpret_cast<LPPOINT>(&tabRect), 2);

            HWND pages[] = {
                g_settingsMidiPageHwnd, g_settingsInfoPageHwnd, g_settingsOrganInfoPageHwnd,
                g_settingsHauptwerkPageHwnd, g_settingsBidulePageHwnd, g_settingsStreamDeckPageHwnd,
                g_settingsProcessMgrPageHwnd, g_settingsConsoleMidiPageHwnd, g_settingsAboutPageHwnd
            };
            for (HWND page : pages)
            {
                if (page && IsWindow(page))
                    MoveWindow(page,
                        tabRect.left, tabRect.top,
                        tabRect.right - tabRect.left, tabRect.bottom - tabRect.top,
                        TRUE);
            }
        }
        return 0;
    }
    case WM_NOTIFY:
        if (reinterpret_cast<LPNMHDR>(lParam)->hwndFrom == g_hauptwerkOrganListHwnd
            && reinterpret_cast<LPNMHDR>(lParam)->code == LVN_ITEMCHANGED)
        {
            auto* nmlv = reinterpret_cast<LPNMLISTVIEW>(lParam);
            if ((nmlv->uChanged & LVIF_STATE) && (nmlv->uNewState & LVIS_SELECTED))
            {
                SyncHauptwerkAudioComboToSelection();
                RefreshHauptwerkStopMappingsUI();
            }
            return 0;
        }
        if (reinterpret_cast<LPNMHDR>(lParam)->hwndFrom == g_hauptwerkOrganListHwnd
            && reinterpret_cast<LPNMHDR>(lParam)->code == NM_DBLCLK)
        {
            auto* activate = reinterpret_cast<LPNMITEMACTIVATE>(lParam);
            int itemIndex = activate ? activate->iItem : -1;
            if (itemIndex < 0)
                itemIndex = ListView_GetNextItem(g_hauptwerkOrganListHwnd, -1, LVNI_SELECTED);

            if (itemIndex >= 0 && itemIndex < static_cast<int>(g_hauptwerkOrgans.size()))
                ShowOrganStopMappingsWindow(hWnd, g_hauptwerkOrgans[itemIndex]);
            return 0;
        }
        if (reinterpret_cast<LPNMHDR>(lParam)->code == TCN_SELCHANGE
            && reinterpret_cast<LPNMHDR>(lParam)->hwndFrom == g_settingsTabHwnd)
        {
            int sel = TabCtrl_GetCurSel(g_settingsTabHwnd);
            SelectSettingsTab(sel);
            return 0;
        }
        break;
    case WM_TIMER:
        if (wParam == kLedTimerId)
        {
            if (g_feLedHwnd)
            {
                InvalidateRect(g_feLedHwnd, nullptr, FALSE);
            }
            UpdateOrganInfoGroupTitle();

            if (g_consoleMidiListViewHwnd)
            {
                auto events = PopConsoleMidiMonitorEvents();
                if (!events.empty())
                {
                    SendMessageW(g_consoleMidiListViewHwnd, WM_SETREDRAW, FALSE, 0);
                    for (const auto& ev : events)
                    {
                        wchar_t timeBuf[32] = {};
                        wsprintfW(timeBuf, L"%02u:%02u:%02u.%03u",
                            ev.timestamp.wHour, ev.timestamp.wMinute,
                            ev.timestamp.wSecond, ev.timestamp.wMilliseconds);

                        wchar_t chBuf[16] = {};
                        wsprintfW(chBuf, L"%d", ev.channel);

                        wchar_t ccBuf[16] = {};
                        wsprintfW(ccBuf, L"%d", ev.controlChange);

                        wchar_t valBuf[16] = {};
                        wsprintfW(valBuf, L"%d", ev.value);

                        const wchar_t* statusText = (ev.value >= 64) ? L"ON" : L"OFF";

                        LVITEMW lvi = {};
                        lvi.mask = LVIF_TEXT;
                        lvi.iItem = ListView_GetItemCount(g_consoleMidiListViewHwnd);
                        lvi.pszText = timeBuf;
                        int itemIdx = ListView_InsertItem(g_consoleMidiListViewHwnd, &lvi);
                        if (itemIdx >= 0)
                        {
                            ListView_SetItemText(g_consoleMidiListViewHwnd, itemIdx, 1, const_cast<LPWSTR>(ev.source.c_str()));
                            ListView_SetItemText(g_consoleMidiListViewHwnd, itemIdx, 2, const_cast<LPWSTR>(ev.targetDev.c_str()));
                            ListView_SetItemText(g_consoleMidiListViewHwnd, itemIdx, 3, chBuf);
                            ListView_SetItemText(g_consoleMidiListViewHwnd, itemIdx, 4, ccBuf);
                            ListView_SetItemText(g_consoleMidiListViewHwnd, itemIdx, 5, valBuf);
                            ListView_SetItemText(g_consoleMidiListViewHwnd, itemIdx, 6, const_cast<LPWSTR>(ev.switchName.c_str()));
                            ListView_SetItemText(g_consoleMidiListViewHwnd, itemIdx, 7, const_cast<LPWSTR>(statusText));
                        }
                        g_consoleMidiTotalEventCount++;
                    }

                    // Keep total rows in ListView reasonable (max 1000)
                    constexpr int kMaxListRows = 1000;
                    int curCount = ListView_GetItemCount(g_consoleMidiListViewHwnd);
                    if (curCount > kMaxListRows)
                    {
                        int removeCount = curCount - kMaxListRows;
                        for (int i = 0; i < removeCount; ++i)
                        {
                            ListView_DeleteItem(g_consoleMidiListViewHwnd, 0);
                        }
                    }

                    SendMessageW(g_consoleMidiListViewHwnd, WM_SETREDRAW, TRUE, 0);
                    InvalidateRect(g_consoleMidiListViewHwnd, nullptr, TRUE);

                    if (g_consoleMidiAutoScrollCheckHwnd &&
                        SendMessageW(g_consoleMidiAutoScrollCheckHwnd, BM_GETCHECK, 0, 0) == BST_CHECKED)
                    {
                        int lastIdx = ListView_GetItemCount(g_consoleMidiListViewHwnd) - 1;
                        if (lastIdx >= 0)
                        {
                            ListView_EnsureVisible(g_consoleMidiListViewHwnd, lastIdx, FALSE);
                        }
                    }

                    if (g_consoleMidiCountTextHwnd)
                    {
                        wchar_t countBuf[64] = {};
                        wsprintfW(countBuf, L"Total events: %d", g_consoleMidiTotalEventCount);
                        SetWindowTextW(g_consoleMidiCountTextHwnd, countBuf);
                    }
                }
            }

            if (g_biduleOscMonitorListHwnd)
            {
                auto oscEvents = PopOscMonitorEvents();
                if (!oscEvents.empty())
                {
                    SendMessageW(g_biduleOscMonitorListHwnd, WM_SETREDRAW, FALSE, 0);
                    for (const auto& ev : oscEvents)
                    {
                        wchar_t timeBuf[32] = {};
                        wsprintfW(timeBuf, L"%02u:%02u:%02u.%03u",
                            ev.timestamp.wHour, ev.timestamp.wMinute,
                            ev.timestamp.wSecond, ev.timestamp.wMilliseconds);

                        wchar_t portBuf[16] = {};
                        wsprintfW(portBuf, L"%u", static_cast<unsigned>(ev.port));

                        LVITEMW lvi = {};
                        lvi.mask = LVIF_TEXT;
                        lvi.iItem = ListView_GetItemCount(g_biduleOscMonitorListHwnd);
                        lvi.pszText = timeBuf;
                        int itemIdx = ListView_InsertItem(g_biduleOscMonitorListHwnd, &lvi);
                        if (itemIdx >= 0)
                        {
                            ListView_SetItemText(g_biduleOscMonitorListHwnd, itemIdx, 1, portBuf);
                            ListView_SetItemText(g_biduleOscMonitorListHwnd, itemIdx, 2, const_cast<LPWSTR>(ev.address.c_str()));
                            ListView_SetItemText(g_biduleOscMonitorListHwnd, itemIdx, 3, const_cast<LPWSTR>(ev.args.c_str()));
                        }
                        g_biduleOscMonitorTotalCount++;
                    }

                    constexpr int kMaxOscListRows = 1000;
                    int curCount = ListView_GetItemCount(g_biduleOscMonitorListHwnd);
                    if (curCount > kMaxOscListRows)
                    {
                        int removeCount = curCount - kMaxOscListRows;
                        for (int i = 0; i < removeCount; ++i)
                            ListView_DeleteItem(g_biduleOscMonitorListHwnd, 0);
                    }

                    SendMessageW(g_biduleOscMonitorListHwnd, WM_SETREDRAW, TRUE, 0);
                    InvalidateRect(g_biduleOscMonitorListHwnd, nullptr, TRUE);

                    if (g_biduleOscMonitorAutoScrollCheckHwnd &&
                        SendMessageW(g_biduleOscMonitorAutoScrollCheckHwnd, BM_GETCHECK, 0, 0) == BST_CHECKED)
                    {
                        int lastIdx = ListView_GetItemCount(g_biduleOscMonitorListHwnd) - 1;
                        if (lastIdx >= 0)
                            ListView_EnsureVisible(g_biduleOscMonitorListHwnd, lastIdx, FALSE);
                    }
                }
            }
        }
        else if (wParam == kBiduleOscStatusTimerId)
        {
            KillTimer(hWnd, kBiduleOscStatusTimerId);
            if (g_biduleOscStatusTextHwnd)
                SetWindowTextW(g_biduleOscStatusTextHwnd, L"");
            if (g_biduleUdpPortsStatusHwnd)
                SetWindowTextW(g_biduleUdpPortsStatusHwnd, L"");
        }
        return 0;
    case WM_HAUPTWERK_STOP_MAPPINGS_CHANGED:
        RefreshHauptwerkStopMappingsUI();
        return 0;
    case WM_CLOSE:
        DestroyWindow(hWnd);
        return 0;
    case WM_DESTROY:
        KillTimer(hWnd, kLedTimerId);
        KillTimer(hWnd, kBiduleOscStatusTimerId);
        g_feLedHwnd = nullptr;
        g_activeSensingOutputComboHwnd = nullptr;
        g_settingsTabHwnd = nullptr;
        g_settingsMidiPageHwnd = nullptr;
        g_settingsInfoPageHwnd = nullptr;
        g_settingsOrganInfoPageHwnd = nullptr;
        g_settingsHauptwerkPageHwnd = nullptr;
        g_settingsBidulePageHwnd = nullptr;
        g_settingsOrganInfoGroupHwnd = nullptr;
        g_settingsAboutPageHwnd = nullptr;
        g_settingsStreamDeckPageHwnd = nullptr;
        g_settingsProcessMgrPageHwnd = nullptr;
        g_settingsConsoleMidiPageHwnd = nullptr;
        g_consoleMidiListViewHwnd = nullptr;
        g_consoleMidiAutoScrollCheckHwnd = nullptr;
        g_consoleMidiCountTextHwnd = nullptr;
        g_biduleOscMonitorListHwnd = nullptr;
        g_biduleOscMonitorAutoScrollCheckHwnd = nullptr;
        g_hauptwerkOrganListHwnd = nullptr;
        g_hauptwerkAudioDeviceComboHwnd = nullptr;
        g_hauptwerkStopListHwnd = nullptr;
        g_hauptwerkResetStopsButtonHwnd = nullptr;
        g_bidulePathEditHwnd = nullptr;
        g_biduleCloseOnUnloadCheckHwnd = nullptr;
        g_biduleHideHwOnAltiverbUiCheckHwnd = nullptr;
        g_sdPipeServerCheckHwnd = nullptr;
        g_biduleOscAddressEditHwnd = nullptr;
        g_biduleOscValueEditHwnd = nullptr;
        g_biduleOscPortEditHwnd = nullptr;
        g_biduleOscStatusTextHwnd = nullptr;
        g_biduleDspPortCheckHwnd = nullptr;
        g_biduleDspPortEditHwnd = nullptr;
        g_biduleLevelPortCheckHwnd = nullptr;
        g_biduleLevelPortEditHwnd = nullptr;
        g_biduleOscOutCheckHwnd = nullptr;
        g_biduleOscOutPortEditHwnd = nullptr;
        g_biduleUdpPortsStatusHwnd = nullptr;
        g_settingsHwnd = nullptr;
        return 0;
    default:
        break;
    }

    return DefWindowProcW(hWnd, message, wParam, lParam);
}

bool CreateTrayIcon(HINSTANCE hInstance, HWND hWnd)
{
    g_nid = {};
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = hWnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    lstrcpyW(g_nid.szTip, L"AHLBORN 250 SL (OFF)");
    g_trayStateTooltip = g_nid.szTip;

    if (Shell_NotifyIconW(NIM_ADD, &g_nid) == FALSE)
    {
        return false;
    }

    // Prefer per-user icons in %APPDATA%\AhlbornBridge2\Icons\A_Disabled.png when available.
    wchar_t appdataBuf[MAX_PATH] = {};
    std::wstring iconPath;
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, appdataBuf)))
    {
        iconPath = std::wstring(appdataBuf) + L"\\AhlbornBridge2\\Icons\\A_Disabled.png";
    }

    if (!iconPath.empty())
    {
        UpdateTrayIconFromFile(iconPath.c_str());
    }
    else
    {
        // Fallback to legacy path if AppData not available.
        UpdateTrayIconFromFile(L"C:\\App\\icons\\A_Disabled.png");
    }
    return true;
}

void RemoveTrayIcon(HWND hWnd)
{
    if (g_nid.hWnd != nullptr)
    {
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        g_nid.hWnd = nullptr;
    }

    if (g_trayIcon)
    {
        DestroyIcon(g_trayIcon);
        g_trayIcon = nullptr;
    }
}

bool UpdateTrayIconFromFile(const wchar_t* iconPath)
{
    if (!g_nid.hWnd || !iconPath)
    {
        return false;
    }

    std::lock_guard<std::recursive_mutex> lock(g_trayMutex);
    g_trayStateIconPath = iconPath;
    if (g_trayLoadingOverlay)
        return true;

    if (!EnsureGdiplusStarted())
    {
        return false;
    }

    Gdiplus::Bitmap bitmap(iconPath);
    if (bitmap.GetLastStatus() != Gdiplus::Ok)
    {
        return false;
    }

    HICON hIcon = nullptr;
    if (bitmap.GetHICON(&hIcon) != Gdiplus::Ok || !hIcon)
    {
        return false;
    }

    if (g_trayIcon)
    {
        DestroyIcon(g_trayIcon);
    }

    g_trayIcon = hIcon;
    g_nid.hIcon = g_trayIcon;
    g_nid.uFlags |= NIF_ICON;
    return Shell_NotifyIconW(NIM_MODIFY, &g_nid) != FALSE;
}

namespace
{
    // Tray icon images decoded once and scaled to the indicator size, so the
    // indicator can be redrawn several times per second without decoding the
    // 512 px source PNGs every frame. Never freed on purpose: destroying GDI+
    // objects during process exit is unsafe.
    constexpr int kTrayIndicatorSize = 32;

    Gdiplus::Bitmap* GetScaledTrayImage(const wchar_t* path)
    {
        struct Entry { std::wstring path; Gdiplus::Bitmap* bmp; };
        static std::vector<Entry> cache;
        for (auto& e : cache)
            if (_wcsicmp(e.path.c_str(), path) == 0)
                return e.bmp;

        Gdiplus::Bitmap src(path);
        if (src.GetLastStatus() != Gdiplus::Ok)
            return nullptr;
        auto* scaled = new Gdiplus::Bitmap(kTrayIndicatorSize, kTrayIndicatorSize, PixelFormat32bppPARGB);
        {
            Gdiplus::Graphics g(scaled);
            g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
            g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
            g.Clear(Gdiplus::Color(0, 0, 0, 0));
            g.DrawImage(&src, 0, 0, kTrayIndicatorSize, kTrayIndicatorSize);
        }
        cache.push_back({ path, scaled });
        return scaled;
    }

    // The red console frame of srcPath recoloured to the "organ loaded" green,
    // everything else transparent, scaled to the indicator size. Cached and
    // never freed, like GetScaledTrayImage.
    Gdiplus::Bitmap* GetGreenFrameImage(const wchar_t* srcPath)
    {
        struct Entry { std::wstring path; Gdiplus::Bitmap* bmp; };
        static std::vector<Entry> cache;
        for (auto& e : cache)
            if (_wcsicmp(e.path.c_str(), srcPath) == 0)
                return e.bmp;

        Gdiplus::Bitmap src(srcPath);
        if (src.GetLastStatus() != Gdiplus::Ok)
            return nullptr;
        const UINT w = src.GetWidth();
        const UINT h = src.GetHeight();
        if (w == 0 || h == 0)
            return nullptr;

        Gdiplus::Bitmap green(w, h, PixelFormat32bppARGB);
        Gdiplus::Rect rc(0, 0, static_cast<INT>(w), static_cast<INT>(h));
        Gdiplus::BitmapData in{};
        Gdiplus::BitmapData out{};
        if (src.LockBits(&rc, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &in) != Gdiplus::Ok)
            return nullptr;
        if (green.LockBits(&rc, Gdiplus::ImageLockModeWrite, PixelFormat32bppARGB, &out) != Gdiplus::Ok)
        {
            src.UnlockBits(&in);
            return nullptr;
        }
        // Only reddish pixels near the edges belong to the frame.
        const UINT band = (w < h ? w : h) / 8;
        for (UINT y = 0; y < h; ++y)
        {
            const DWORD* s = reinterpret_cast<const DWORD*>(
                static_cast<const BYTE*>(in.Scan0) + static_cast<INT_PTR>(y) * in.Stride);
            DWORD* d = reinterpret_cast<DWORD*>(
                static_cast<BYTE*>(out.Scan0) + static_cast<INT_PTR>(y) * out.Stride);
            for (UINT x = 0; x < w; ++x)
            {
                UINT edgeX = x < w - 1 - x ? x : w - 1 - x;
                UINT edgeY = y < h - 1 - y ? y : h - 1 - y;
                DWORD px = s[x];
                DWORD result = 0;
                const int a = static_cast<int>((px >> 24) & 0xFF);
                const int r = static_cast<int>((px >> 16) & 0xFF);
                const int g = static_cast<int>((px >> 8) & 0xFF);
                const int b = static_cast<int>(px & 0xFF);
                const int gb = g > b ? g : b;
                if ((edgeX < band || edgeY < band) && a > 0 && r >= 120 && r - gb >= 80)
                {
                    // Swap red and green; the blue lift matches the online "A" green.
                    const int nb = b > r / 2 ? b : r / 2;
                    result = (static_cast<DWORD>(a) << 24) | (static_cast<DWORD>(gb) << 16) |
                             (static_cast<DWORD>(r) << 8) | static_cast<DWORD>(nb);
                }
                d[x] = result;
            }
        }
        green.UnlockBits(&out);
        src.UnlockBits(&in);

        auto* scaled = new Gdiplus::Bitmap(kTrayIndicatorSize, kTrayIndicatorSize, PixelFormat32bppPARGB);
        {
            Gdiplus::Graphics g(scaled);
            g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
            g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
            g.Clear(Gdiplus::Color(0, 0, 0, 0));
            g.DrawImage(&green, 0, 0, kTrayIndicatorSize, kTrayIndicatorSize);
        }
        cache.push_back({ srcPath, scaled });
        return scaled;
    }

    // Point at distance d along the border of a size x size square, measured
    // clockwise from the top centre.
    Gdiplus::PointF FramePoint(float d, float size)
    {
        const float perimeter = 4.0f * size;
        d = std::fmod(d, perimeter);
        if (d < 0.0f)
            d += perimeter;
        const float half = size / 2.0f;
        if (d < half)
            return Gdiplus::PointF(half + d, 0.0f);
        d -= half;
        if (d < size)
            return Gdiplus::PointF(size, d);
        d -= size;
        if (d < size)
            return Gdiplus::PointF(size - d, size);
        d -= size;
        if (d < size)
            return Gdiplus::PointF(0.0f, size - d);
        d -= size;
        return Gdiplus::PointF(d, 0.0f);
    }

    // Wedge from the centre covering the border between perimeter distances
    // from and to (to - from <= perimeter).
    void AddFrameWedge(Gdiplus::GraphicsPath& path, float from, float to, float size)
    {
        const float half = size / 2.0f;
        std::vector<Gdiplus::PointF> pts;
        pts.push_back(Gdiplus::PointF(half, half));
        pts.push_back(FramePoint(from, size));
        // Corners sit at half + k * size along the perimeter.
        float corner = half + std::ceil((from - half) / size) * size;
        if (corner <= from)
            corner += size;
        for (; corner < to; corner += size)
            pts.push_back(FramePoint(corner, size));
        pts.push_back(FramePoint(to, size));
        path.AddPolygon(pts.data(), static_cast<INT>(pts.size()));
    }
}

bool SetTrayLoadingIndicator(const wchar_t* baseIconPath, const wchar_t* frameIconPath,
    int fillPercent, int animStep, const wchar_t* tooltip)
{
    if (!g_nid.hWnd || !baseIconPath || !frameIconPath)
        return false;

    std::lock_guard<std::recursive_mutex> lock(g_trayMutex);
    if (!EnsureGdiplusStarted())
        return false;

    Gdiplus::Bitmap* base = GetScaledTrayImage(baseIconPath);
    Gdiplus::Bitmap* greenFrame = GetGreenFrameImage(frameIconPath);
    if (!base || !greenFrame)
        return false;

    const int size = kTrayIndicatorSize;
    const float fsize = static_cast<float>(size);
    const float perimeter = 4.0f * fsize;
    Gdiplus::Bitmap frame(size, size, PixelFormat32bppARGB);
    {
        Gdiplus::Graphics g(&frame);
        g.Clear(Gdiplus::Color(0, 0, 0, 0));
        g.DrawImage(base, 0, 0, size, size);

        float from = 0.0f;
        float to = 0.0f;
        if (fillPercent >= 0)
        {
            // Determinate: the frame turns green clockwise from the top centre.
            int pct = fillPercent > 100 ? 100 : fillPercent;
            to = perimeter * static_cast<float>(pct) / 100.0f;
        }
        else
        {
            // Indeterminate: a quarter of the frame runs around clockwise,
            // one lap every 16 steps.
            from = std::fmod(static_cast<float>(animStep) * fsize / 4.0f, perimeter);
            to = from + fsize;
        }
        if (to > from)
        {
            Gdiplus::GraphicsPath path;
            AddFrameWedge(path, from, to, fsize);
            Gdiplus::TextureBrush brush(greenFrame, Gdiplus::WrapModeClamp);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            g.FillPath(&brush, &path);
        }
    }

    HICON hIcon = nullptr;
    if (frame.GetHICON(&hIcon) != Gdiplus::Ok || !hIcon)
        return false;

    if (g_trayIcon)
        DestroyIcon(g_trayIcon);
    g_trayIcon = hIcon;
    g_trayLoadingOverlay = true;
    g_nid.hIcon = g_trayIcon;
    g_nid.uFlags |= NIF_ICON;
    if (tooltip)
    {
        wcsncpy_s(g_nid.szTip, tooltip, _TRUNCATE);
        g_nid.uFlags |= NIF_TIP;
    }
    return Shell_NotifyIconW(NIM_MODIFY, &g_nid) != FALSE;
}

void ClearTrayLoadingIndicator()
{
    std::lock_guard<std::recursive_mutex> lock(g_trayMutex);
    if (!g_trayLoadingOverlay)
        return;
    g_trayLoadingOverlay = false;
    const std::wstring iconPath = g_trayStateIconPath;
    const std::wstring tooltip = g_trayStateTooltip;
    if (!iconPath.empty())
        UpdateTrayIconFromFile(iconPath.c_str());
    if (!tooltip.empty())
        UpdateTrayIconTooltip(tooltip.c_str());
}

void CloseSettingsWindowIfAutoClose()
{
    if (!g_closeSettingsOnDisconnect.load())
    {
        return;
    }

    HWND settingsHwnd = g_settingsHwnd;
    if (settingsHwnd && IsWindow(settingsHwnd))
    {
        PostMessageW(settingsHwnd, WM_CLOSE, 0, 0);
    }
}

bool UpdateTrayIconTooltip(const wchar_t* tooltip)
{
    if (!g_nid.hWnd || !tooltip)
    {
        return false;
    }

    std::lock_guard<std::recursive_mutex> lock(g_trayMutex);
    g_trayStateTooltip = tooltip;
    if (g_trayLoadingOverlay)
        return true;

    wcsncpy_s(g_nid.szTip, tooltip, _TRUNCATE);
    g_nid.uFlags |= NIF_TIP;
    return Shell_NotifyIconW(NIM_MODIFY, &g_nid) != FALSE;
}

void ShowTrayBalloon(const wchar_t* title, const wchar_t* message, DWORD infoFlags)
{
    if (!g_nid.hWnd)
    {
        printf("[Tray] ShowTrayBalloon skipped: g_nid.hWnd is NULL\n");
        return;
    }

    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(NOTIFYICONDATAW);
    nid.hWnd = g_nid.hWnd;
    nid.uID = g_nid.uID;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = infoFlags;
    wcsncpy_s(nid.szInfoTitle, title ? title : L"", _countof(nid.szInfoTitle) - 1);
    wcsncpy_s(nid.szInfo, message ? message : L"", _countof(nid.szInfo) - 1);
    nid.uTimeout = 10000; // 10s

    BOOL ok = Shell_NotifyIconW(NIM_MODIFY, &nid);
    printf("[Tray] ShowTrayBalloon: title='%S' res=%d err=%lu\n",
           title ? title : L"", ok ? 1 : 0, ok ? 0 : GetLastError());
}

void NotifyOrganInfoTitleChanged()
{
    if (!g_settingsHwnd || !IsWindow(g_settingsHwnd))
    {
        return;
    }

    UpdateOrganInfoGroupTitle();
}

void NotifyHauptwerkStopMappingsChanged()
{
    if (!g_settingsHwnd || !IsWindow(g_settingsHwnd))
    {
        return;
    }

    PostMessageW(g_settingsHwnd, WM_HAUPTWERK_STOP_MAPPINGS_CHANGED, 0, 0);
}

void SyncHideHauptwerkOnConsolePowerOnCheck(bool enabled)
{
    HWND page = g_settingsHauptwerkPageHwnd;
    if (!page || !IsWindow(page))
        return;
    HWND hCheck = GetDlgItem(page, kHideHauptwerkOnConsolePowerOnCheckId);
    if (hCheck)
        PostMessageW(hCheck, BM_SETCHECK, enabled ? BST_CHECKED : BST_UNCHECKED, 0);
}

bool EnsureBiduleVisibleViaTrayToggle()
{
    if (IsBiduleWindowVisible())
        return true;

    HWND trayHwnd = g_nid.hWnd;
    if (!trayHwnd || !IsWindow(trayHwnd))
        return false;

    SendMessageW(trayHwnd, WM_COMMAND, ID_TRAY_TOGGLE_BIDULE, 0);
    return IsBiduleWindowVisible();
}

void ShowTrayMenu(HWND hWnd, POINT pt)
{
    HMENU hMenu = CreatePopupMenu();
    if (!hMenu)
        return;

    bool showConsole = true;
    LoadShowDebugConsole(showConsole);

    AppendMenuW(hMenu, MF_STRING, ID_TRAY_SETTINGS, L"Settings");
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_SETTINGS_HAUPTWERK, L"Settings: Hauptwerk");
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_MIDI_ASSIGN, L"Assign MIDI devices\u2026");
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_CLEANUP_ORGANS, L"Clean up uninstalled organs\u2026");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING | (g_activeSensingEnabled.load() ? MF_CHECKED : MF_UNCHECKED),
        ID_TRAY_TOGGLE_ACTIVE_SENSING, L"Active Sensing sender");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    if (IsProcessRunningByName(L"bidule.exe") || IsProcessRunningByName(L"Bidule.exe"))
    {
        AppendMenuW(hMenu, MF_STRING, ID_TRAY_TOGGLE_BIDULE,
            IsBiduleWindowVisible() ? L"Bidule: Hide" : L"Bidule: Show");
        AppendMenuW(hMenu, MF_STRING, ID_TRAY_BIDULE_OSC_TEST, L"Bidule: OSC Test /open");
    }
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_QUICK_GUIDE, L"Quick Guide");
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_UPDATE, L"Check for Updates");
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_TOGGLE_CONSOLE,
        showConsole ? L"Hide debug console" : L"Show debug console");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_EXIT, L"Exit");

    SetForegroundWindow(hWnd);
    TrackPopupMenu(hMenu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN,
        pt.x, pt.y, 0, hWnd, nullptr);

    DestroyMenu(hMenu);
}

// Forward declaration for helper implemented in Midi.cpp so we can
// close Hauptwerk cleanly when the tray application exits.
void CloseHauptwerkProcess();

// Flips the Active Sensing sender, persists it and keeps the Stream Deck key
// and an open Settings checkbox in sync (tray menu and Ctrl+Shift+F11).
static void ToggleActiveSensing(const char* source)
{
	bool enabled = !g_activeSensingEnabled.load();
	SaveActiveSensingEnabled(enabled);
	NotifyStreamDeckActiveSensingState(enabled);
	if (g_settingsMidiPageHwnd && IsWindow(g_settingsMidiPageHwnd))
	{
		HWND hCheck = GetDlgItem(g_settingsMidiPageHwnd, kActiveSensingCheckId);
		if (hCheck)
			SendMessageW(hCheck, BM_SETCHECK, enabled ? BST_CHECKED : BST_UNCHECKED, 0);
	}
	printf("[ActiveSensing] %s (%s).\n", enabled ? "ENABLED" : "DISABLED", source);
}

// Unified window procedure for the hidden tray window. It handles tray
// icon clicks, settings/exit commands and graceful shutdown of
// MIDI/Hauptwerk resources.
LRESULT CALLBACK TrayIconWndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	switch (message)
	{
	case WM_TRAYICON:
		// Left-click (single or double) on tray icon: always attempt to
		// launch (or bring to front) Hauptwerk using the same helper used
		// by the watchdog. Start the tray flashing animation before
		// launching so we visually indicate startup while Hauptwerk is
		// initialising, even if the Ahlborn console is disconnected.
		if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK)
		{
			TriggerTrayIconStartupFlash();
			bool started = LaunchHauptwerkAndDismissWelcome();
			if (!started && g_hauptwerkMainWindow == nullptr)
			{
				// Launch failed and no existing Hauptwerk window exists.
					// Stop the flash immediately and show the error icon.
					StopTrayIconFlashing();
					wchar_t appdata[MAX_PATH] = {};
					if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, appdata)))
					{
						std::wstring errIcon = std::wstring(appdata) + L"\\AhlbornBridge2\\Icons\\A_Error.png";
						UpdateTrayIconFromFile(errIcon.c_str());
					}
					UpdateTrayIconTooltip(L"Hauptwerk launch failed");
				g_trayIconImageStatus = TrayIconImageStatus::Error;
			}
			return 0;
		}

		// Right-click or context menu opens the tray menu.
		if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU)
		{
			POINT pt;
			GetCursorPos(&pt);
			ShowTrayMenu(hWnd, pt);
		}
		// Click on balloon notification: open Bidule window for editing
		else if (LOWORD(lParam) == NIN_BALLOONUSERCLICK || lParam == NIN_BALLOONUSERCLICK)
		{
			printf("[Tray] NIN_BALLOONUSERCLICK received -> invoking ShowBiduleWindow\n");
			ShowBiduleWindow();
		}
		return 0;

	case WM_COMMAND:
		switch (LOWORD(wParam))
		{
		case ID_TRAY_SETTINGS:
			ShowSettingsWindow((HINSTANCE)GetWindowLongPtrW(hWnd, GWLP_HINSTANCE), hWnd);
			return 0;
		case ID_TRAY_SETTINGS_HAUPTWERK:
			ShowSettingsWindow((HINSTANCE)GetWindowLongPtrW(hWnd, GWLP_HINSTANCE), hWnd, 3);
			return 0;
		case ID_TRAY_MIDI_ASSIGN:
			ShowMidiAssignmentWindow((HINSTANCE)GetWindowLongPtrW(hWnd, GWLP_HINSTANCE), hWnd);
			return 0;
		case ID_TRAY_UPDATE:
			CheckForUpdateInteractive(hWnd);
			return 0;
		case ID_TRAY_CLEANUP_ORGANS:
			CleanUpUninstalledOrganFiles(hWnd);
			return 0;
		case ID_TRAY_QUICK_GUIDE:
		{
			wchar_t exePath[MAX_PATH] = {};
			GetModuleFileNameW(nullptr, exePath, MAX_PATH);
			std::wstring guide(exePath);
			size_t slash = guide.find_last_of(L"\\/");
			guide = (slash == std::wstring::npos ? std::wstring() : guide.substr(0, slash + 1)) + L"QuickGuide.html";
			if (GetFileAttributesW(guide.c_str()) == INVALID_FILE_ATTRIBUTES ||
				reinterpret_cast<INT_PTR>(ShellExecuteW(hWnd, L"open", guide.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
			{
				MessageBoxW(hWnd, (L"Quick guide not found:\n" + guide).c_str(), L"AhlbornBridge2", MB_OK | MB_ICONWARNING);
			}
			return 0;
		}
		case ID_TRAY_TOGGLE_CONSOLE:
		{
			bool showConsole = true;
			LoadShowDebugConsole(showConsole);
			showConsole = !showConsole;
			HWND hConsoleWnd = GetConsoleWindow();
			if (hConsoleWnd)
			{
				ShowWindow(hConsoleWnd, showConsole ? SW_SHOW : SW_HIDE);
			}
			SaveShowDebugConsole(showConsole);
			return 0;
		}
		case ID_TRAY_TOGGLE_ACTIVE_SENSING:
			ToggleActiveSensing("tray menu");
			return 0;
		case ID_TRAY_TOGGLE_BIDULE:
		{
			ToggleBiduleWindowVisibility();
			return 0;
		}
		case ID_TRAY_BIDULE_OSC_TEST:
		{
			std::wstring testPath = L"C:\\Users\\paolo\\AppData\\Roaming\\AhlbornBridge2\\BiduleProfiles\\OSC_Test.bidule";
			if (SendBiduleOscOpenProfile(testPath))
				MessageBoxW(hWnd, L"OSC test sent: /open OSC_Test.bidule", L"Bidule OSC", MB_OK | MB_ICONINFORMATION);
			else
				MessageBoxW(hWnd, L"OSC test failed. Check Bidule OSC server/port and file path.", L"Bidule OSC", MB_OK | MB_ICONWARNING);
			return 0;
		}
		case ID_TRAY_EXIT:
			// User requested application exit from tray menu.
			DestroyWindow(hWnd);
			return 0;
		default:
			break;
		}
		break;

	case WM_CLOSE:
		// Hide the helper window instead of destroying it when receiving
		// a generic close request.
		ShowWindow(hWnd, SW_HIDE);
		return 0;

	case WM_DEVICECHANGE:
		printf("WM_DEVICECHANGE received: wParam=0x%llX\n", static_cast<unsigned long long>(wParam));
		if (wParam == DBT_DEVICEARRIVAL || wParam == DBT_DEVICEREMOVECOMPLETE || wParam == DBT_DEVNODES_CHANGED)
		{
			// Do NOT Sleep here — it blocks the message pump and causes
			// Windows to drop subsequent WM_DEVICECHANGE messages.
			// Instead, use a one-shot timer so the refresh runs after
			// the MIDI subsystem has had time to update its device list.
			SetTimer(hWnd, 9999, 600, nullptr);
		}
		return 0;

	case WM_TIMER:
		if (wParam == 9999)
		{
			KillTimer(hWnd, 9999);
			printf("Device change timer fired — refreshing.\n");
			RefreshMidiDeviceStatus();
			RefreshSettingsFile();
			printf("Settings XML refreshed after device change.\n");
		}
		return 0;

	case WM_HOTKEY:
		if (wParam == 1) // kHotkeyIdClearConsole
		{
			HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
			if (hConsole != INVALID_HANDLE_VALUE)
			{
				CONSOLE_SCREEN_BUFFER_INFO csbi = {};
				GetConsoleScreenBufferInfo(hConsole, &csbi);
				DWORD totalCells = csbi.dwSize.X * csbi.dwSize.Y;
				DWORD written = 0;
				COORD origin = { 0, 0 };
				FillConsoleOutputCharacterW(hConsole, L' ', totalCells, origin, &written);
				FillConsoleOutputAttribute(hConsole, csbi.wAttributes, totalCells, origin, &written);
				SetConsoleCursorPosition(hConsole, origin);
			}
			printf("Console cleared (Ctrl+Shift+F12).\n");
		}
		else if (wParam == 2) // kHotkeyIdToggleActiveSensing
		{
			ToggleActiveSensing("Ctrl+Shift+F11");
		}
		return 0;

	case WM_DESTROY:
		UnregisterHotKey(hWnd, 1);
		UnregisterHotKey(hWnd, 2);
		// Gracefully stop background MIDI processing and close Hauptwerk
		// before exiting.
		running = false;
		StopOrganFolderWatcher();
		StopStreamDeckPipeServer();
		StopOscListeners();
		{
			bool streamDeckAutoStart = true;
			LoadStreamDeckAppAutoStart(streamDeckAutoStart);
			if (streamDeckAutoStart)
				CloseStreamDeckApp();
		}
		FlushOrganSwitchStatesToDisk();
		ClosePhysicalOutputForSwitches();
		if (hMidiIn)
		{
			midiInStop(hMidiIn);
			midiInClose(hMidiIn);
			hMidiIn = nullptr;
		}
		CloseHauptwerkProcess();
		RemoveTrayIcon(hWnd);
		CleanupMidiLocks();
		PostQuitMessage(0);
		return 0;

	default:
		break;
	}

	return DefWindowProcW(hWnd, message, wParam, lParam);
}

void ShowSettingsWindow(HINSTANCE hInstance, HWND hOwner, int initialTab)
{
    if (g_settingsHwnd && IsWindow(g_settingsHwnd))
    {
        if (initialTab >= 0)
            SelectSettingsTab(initialTab);
        SetForegroundWindow(g_settingsHwnd);
        return;
    }

    INITCOMMONCONTROLSEX icc = {};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_TAB_CLASSES;
    InitCommonControlsEx(&icc);

    WNDCLASSW wc = {};
    wc.lpfnWndProc = SettingsWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = kSettingsClassName;

    RegisterClassW(&wc);
    EnsureLedStripClass(hInstance);
    EnsureSettingsPageClass(hInstance);

    g_settingsHwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW,
        kSettingsClassName,
        L"General Preferences",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_MAXIMIZEBOX | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 780, 820,
        hOwner,
        nullptr,
        hInstance,
        nullptr);

    if (g_settingsHwnd)
    {
        if (initialTab >= 0)
            SelectSettingsTab(initialTab);
        ShowWindow(g_settingsHwnd, SW_SHOW);
        UpdateWindow(g_settingsHwnd);
    }
}

// ---------------------------------------------------------------------------
// Ahlborn Splash (generic splash window)
// ---------------------------------------------------------------------------
namespace {
    static std::atomic<bool> g_splashActive{ false };
    static std::atomic<HWND> g_textSplashHwnd{ nullptr };
    static std::atomic<int> g_textSplashProgress{ 0 };
    static std::wstring g_textSplashLine1;
    static std::wstring g_textSplashLine2;

    static std::wstring BuildSplashImagePath(const wchar_t* filename)
    {
        PWSTR path = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &path)) && path != nullptr)
        {
            std::wstring result(path);
            CoTaskMemFree(path);
            result += L"\\AhlbornBridge2\\Icons\\";
            result += filename;
            return result;
        }
        return {};
    }

    struct SplashThreadParam
    {
        HINSTANCE hInstance;
        std::wstring imagePath;
        int totalMs;
        bool bottomRight;
        int holdMs;
        int fadeInMs;
        int fadeOutMs;
    };

    struct TextSplashThreadParam
    {
        HINSTANCE hInstance;
        std::wstring line1;
        std::wstring line2;
    };

    static LRESULT CALLBACK SplashWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        switch (msg)
        {
        case WM_ERASEBKGND: return 1;
        case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hWnd, &ps);
            EndPaint(hWnd, &ps);
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hWnd, msg, wParam, lParam);
    }

    static DWORD WINAPI SplashThread(LPVOID param)
    {
        auto* p = reinterpret_cast<SplashThreadParam*>(param);
        HINSTANCE hInst = p->hInstance;
        std::wstring imgPath = std::move(p->imagePath);
        int totalMs = p->totalMs;
        bool bottomRight = p->bottomRight;
        int holdMs = p->holdMs;
        int fadeInMs = p->fadeInMs;
        int fadeOutMs = p->fadeOutMs;
        delete p;

        if (imgPath.empty())
        {
            g_splashActive = false;
            return 0;
        }

        // Load image with GDI+ to get its real size.
        Gdiplus::GdiplusStartupInput gsi;
        ULONG_PTR gdipToken = 0;
        Gdiplus::GdiplusStartup(&gdipToken, &gsi, nullptr);

        Gdiplus::Bitmap* bmp = Gdiplus::Bitmap::FromFile(imgPath.c_str());
        if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok)
        {
            delete bmp;
            Gdiplus::GdiplusShutdown(gdipToken);
            g_splashActive = false;
            return 0;
        }

        int imgW = static_cast<int>(bmp->GetWidth())  / 2;
        int imgH = static_cast<int>(bmp->GetHeight()) / 2;

        // Register a minimal window class for the splash.
        constexpr wchar_t kSplashClass[] = L"AhlbornSplashWnd";
        WNDCLASSEXW wc = {};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = SplashWndProc;
        wc.hInstance     = hInst;
        wc.lpszClassName = kSplashClass;
        RegisterClassExW(&wc);

        int screenW = GetSystemMetrics(SM_CXSCREEN);
        int screenH = GetSystemMetrics(SM_CYSCREEN);
        int x = 0;
        int y = 0;
        if (bottomRight)
        {
            RECT workArea{};
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
            constexpr int kToastMargin = 20;
            x = workArea.right - imgW - kToastMargin;
            y = workArea.bottom - imgH - kToastMargin;
            if (x < workArea.left) x = workArea.left;
            if (y < workArea.top) y = workArea.top;
        }
        else
        {
            // Centre on primary monitor.
            x = (screenW - imgW) / 2;
            y = (screenH - imgH) / 2;
        }

        HWND hWnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kSplashClass, L"", WS_POPUP,
            x, y, imgW, imgH,
            nullptr, nullptr, hInst, nullptr);

        if (!hWnd)
        {
            delete bmp;
            Gdiplus::GdiplusShutdown(gdipToken);
            g_splashActive = false;
            return 0;
        }

        // Build a memory DC with the image pre-painted (ARGB).
        HDC hdcScreen = GetDC(nullptr);
        HDC hdcMem    = CreateCompatibleDC(hdcScreen);

        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = imgW;
        bmi.bmiHeader.biHeight      = -imgH;
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        HBITMAP hBitmap = CreateDIBSection(hdcMem, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HBITMAP hOldBmp = reinterpret_cast<HBITMAP>(SelectObject(hdcMem, hBitmap));

        {
            Gdiplus::Graphics g(hdcMem);
            g.DrawImage(bmp, 0, 0, imgW, imgH);
        }
        delete bmp;

        POINT ptSrc = { 0, 0 };
        SIZE  szWnd = { imgW, imgH };
        POINT ptDst = { x, y };

        constexpr int kFadeSteps = 10;

        if (fadeInMs <= 0)
        {
            BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
            UpdateLayeredWindow(hWnd, hdcScreen, &ptDst, &szWnd, hdcMem, &ptSrc, 0, &bf, ULW_ALPHA);
            ShowWindow(hWnd, SW_SHOWNOACTIVATE);
        }
        else
        {
            int fadeInStepDelayMs = (fadeInMs > 0) ? (fadeInMs / kFadeSteps) : 12;
            if (fadeInStepDelayMs < 1) fadeInStepDelayMs = 1;
            for (int i = 0; i <= kFadeSteps; ++i)
            {
                BYTE alpha = static_cast<BYTE>((255 * i) / kFadeSteps);
                BLENDFUNCTION bf = { AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA };
                UpdateLayeredWindow(hWnd, hdcScreen, &ptDst, &szWnd, hdcMem, &ptSrc, 0, &bf, ULW_ALPHA);
                ShowWindow(hWnd, SW_SHOWNOACTIVATE);
                Sleep(fadeInStepDelayMs);
            }
        }

        // Hold the splash for the requested duration, then close it.
        if (holdMs > 0)
            Sleep(holdMs);
        else if (totalMs > 0)
            Sleep(totalMs);

        if (fadeOutMs <= 0)
        {
            BLENDFUNCTION bf = { AC_SRC_OVER, 0, 0, AC_SRC_ALPHA };
            UpdateLayeredWindow(hWnd, hdcScreen, &ptDst, &szWnd, hdcMem, &ptSrc, 0, &bf, ULW_ALPHA);
            ShowWindow(hWnd, SW_SHOWNOACTIVATE);
        }
        else
        {
            int fadeOutStepDelayMs = (fadeOutMs > 0) ? (fadeOutMs / kFadeSteps) : 12;
            if (fadeOutStepDelayMs < 1) fadeOutStepDelayMs = 1;
            for (int i = kFadeSteps; i >= 0; --i)
            {
                BYTE alpha = static_cast<BYTE>((255 * i) / kFadeSteps);
                BLENDFUNCTION bf = { AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA };
                UpdateLayeredWindow(hWnd, hdcScreen, &ptDst, &szWnd, hdcMem, &ptSrc, 0, &bf, ULW_ALPHA);
                ShowWindow(hWnd, SW_SHOWNOACTIVATE);
                Sleep(fadeOutStepDelayMs);
            }
        }

        DestroyWindow(hWnd);

        // Drain any messages posted to this thread.
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {}

        SelectObject(hdcMem, hOldBmp);
        DeleteObject(hBitmap);
        DeleteDC(hdcMem);
        ReleaseDC(nullptr, hdcScreen);
        Gdiplus::GdiplusShutdown(gdipToken);

        g_splashActive = false;
        return 0;
    }

    static void ShowSplash(const wchar_t* filename, int totalMs = 4000, bool bottomRight = false, int holdMs = 0, int fadeInMs = 96, int fadeOutMs = 96)
    {
        bool expected = false;
        if (!g_splashActive.compare_exchange_strong(expected, true))
            return;

        auto* p = new SplashThreadParam{ GetModuleHandleW(nullptr), BuildSplashImagePath(filename), totalMs, bottomRight, holdMs, fadeInMs, fadeOutMs };
        HANDLE h = CreateThread(nullptr, 0, SplashThread, p, 0, nullptr);
        if (h) CloseHandle(h);
        else
        {
            delete p;
            g_splashActive = false;
        }
    }

    static void PaintTextSplash(HWND hWnd)
    {
        HDC hdc = GetDC(hWnd);
        RECT rc{};
        GetClientRect(hWnd, &rc);
        HBRUSH bg = CreateSolidBrush(RGB(24, 28, 34));
        FillRect(hdc, &rc, bg);
        DeleteObject(bg);

        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, RGB(240, 240, 240));

        HFONT hTitleFont = CreateFontW(28, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
            DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        HFONT hBodyFont = CreateFontW(18, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
            DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

        HFONT hOld = reinterpret_cast<HFONT>(SelectObject(hdc, hTitleFont));
        RECT titleRc{ 24, 18, rc.right - 24, 54 };
        DrawTextW(hdc, g_textSplashLine1.c_str(), -1, &titleRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        SelectObject(hdc, hBodyFont);
        RECT bodyRc{ 24, 56, rc.right - 24, 92 };
        DrawTextW(hdc, g_textSplashLine2.c_str(), -1, &bodyRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        RECT barOuter{ 24, 104, rc.right - 24, 124 };
        HBRUSH barBg = CreateSolidBrush(RGB(52, 58, 66));
        FillRect(hdc, &barOuter, barBg);
        DeleteObject(barBg);

        int progress = g_textSplashProgress.load();
        RECT barFill = barOuter;
        barFill.right = barOuter.left + ((barOuter.right - barOuter.left) * progress / 100);
        HBRUSH barFillBrush = CreateSolidBrush(RGB(0, 170, 255));
        FillRect(hdc, &barFill, barFillBrush);
        DeleteObject(barFillBrush);

        wchar_t pct[16] = {};
        wsprintfW(pct, L"%d%%", progress);
        SetTextColor(hdc, RGB(220, 220, 220));
        RECT pctRc{ barOuter.right - 52, 126, barOuter.right, 146 };
        DrawTextW(hdc, pct, -1, &pctRc, DT_RIGHT | DT_SINGLELINE);

        SelectObject(hdc, hOld);
        DeleteObject(hTitleFont);
        DeleteObject(hBodyFont);
        ReleaseDC(hWnd, hdc);
    }

    static DWORD WINAPI TextSplashThread(LPVOID param)
    {
        auto* p = reinterpret_cast<TextSplashThreadParam*>(param);
        HINSTANCE hInst = p->hInstance;
        g_textSplashLine1 = std::move(p->line1);
        g_textSplashLine2 = std::move(p->line2);
        g_textSplashProgress = 10;
        delete p;

        constexpr wchar_t kSplashClass[] = L"AhlbornTextSplashWnd";
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = [](HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) -> LRESULT
        {
            switch (msg)
            {
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT:
            {
                PAINTSTRUCT ps{};
                BeginPaint(hWnd, &ps);
                EndPaint(hWnd, &ps);
                PaintTextSplash(hWnd);
                return 0;
            }
            case WM_CLOSE:
                DestroyWindow(hWnd);
                return 0;
            case WM_DESTROY:
                g_textSplashHwnd = nullptr;
                PostQuitMessage(0);
                return 0;
            default:
                return DefWindowProcW(hWnd, msg, wParam, lParam);
            }
        };
        wc.hInstance = hInst;
        wc.hbrBackground = CreateSolidBrush(RGB(24, 28, 34));
        wc.lpszClassName = kSplashClass;
        RegisterClassExW(&wc);

        const int wndW = 520;
        const int wndH = 150;
        int screenW = GetSystemMetrics(SM_CXSCREEN);
        int screenH = GetSystemMetrics(SM_CYSCREEN);
        int x = (screenW - wndW) / 2;
        int y = (screenH - wndH) / 2;

        HWND hWnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kSplashClass, L"", WS_POPUP,
            x, y, wndW, wndH,
            nullptr, nullptr, hInst, nullptr);
        if (!hWnd)
        {
            g_splashActive = false;
            return 0;
        }

        g_textSplashHwnd = hWnd;

        ShowWindow(hWnd, SW_SHOWNOACTIVATE);
        UpdateWindow(hWnd);

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0)
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        g_splashActive = false;
        return 0;
    }
} // namespace

void ShowAhlbornStartedSplash()
{
    // Total 2s: show immediately for 1s, then fade out during the second 1s.
    ShowSplash(L"ahlborn_started.png", 0, false, 1000, 0, 1000);
}

void ShowAhlbornClosedSplash()
{
    // Total 2s: show immediately for 1s, then fade out during the second 1s.
    ShowSplash(L"ahlborn_closed.png", 0, false, 1000, 0, 1000);
}

void ShowHauptwerkRestartSplash(const wchar_t* deviceName)
{
    bool expected = false;
    if (!g_splashActive.compare_exchange_strong(expected, true))
        return;

    std::wstring deviceLine = L"Audio device: ";
    deviceLine += (deviceName && *deviceName) ? deviceName : L"(unknown)";
    auto* p = new TextSplashThreadParam{ GetModuleHandleW(nullptr), L"Restarting Hauptwerk...", std::move(deviceLine) };
    HANDLE h = CreateThread(nullptr, 0, TextSplashThread, p, 0, nullptr);
    if (h) CloseHandle(h);
    else
    {
        delete p;
        g_splashActive = false;
    }
}

void UpdateHauptwerkRestartSplashProgress(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    g_textSplashProgress = percent;
    HWND hWnd = g_textSplashHwnd.load();
    if (hWnd && IsWindow(hWnd))
        InvalidateRect(hWnd, nullptr, TRUE);
}

void CloseHauptwerkRestartSplash()
{
    HWND hWnd = g_textSplashHwnd.load();
    if (hWnd && IsWindow(hWnd))
        PostMessageW(hWnd, WM_CLOSE, 0, 0);
    else
        g_splashActive = false;
}

void ShowBiduleLaunchSplash()
{
    bool expected = false;
    if (!g_splashActive.compare_exchange_strong(expected, true))
        return;

    auto* p = new TextSplashThreadParam{ GetModuleHandleW(nullptr), L"Starting Bidule...", L"Preparing audio engine..." };
    HANDLE h = CreateThread(nullptr, 0, TextSplashThread, p, 0, nullptr);
    if (h) CloseHandle(h);
    else
    {
        delete p;
        g_splashActive = false;
    }
}

void UpdateBiduleLaunchSplashProgress(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    g_textSplashProgress = percent;
    HWND hWnd = g_textSplashHwnd.load();
    if (hWnd && IsWindow(hWnd))
        InvalidateRect(hWnd, nullptr, TRUE);
}

void CloseBiduleLaunchSplash()
{
    CloseHauptwerkRestartSplash();
}
