#pragma once

#include <windows.h>

constexpr UINT WM_TRAYICON = WM_APP + 1;
constexpr UINT WM_HAUPTWERK_STOP_MAPPINGS_CHANGED = WM_APP + 2;
constexpr UINT ID_TRAY_SETTINGS = 1001;
constexpr UINT ID_TRAY_EXIT = 1002;
constexpr UINT ID_TRAY_UPDATE = 1003;
constexpr UINT ID_TRAY_TOGGLE_CONSOLE  = 1004;
constexpr UINT ID_TRAY_MIDI_ASSIGN     = 1005;
constexpr UINT ID_TRAY_TOGGLE_ACTIVE_SENSING = 1006;
constexpr UINT ID_TRAY_TOGGLE_BIDULE = 1007;
constexpr UINT ID_TRAY_BIDULE_OSC_TEST = 1008;
constexpr UINT ID_TRAY_SETTINGS_HAUPTWERK = 1009;
constexpr UINT ID_TRAY_QUICK_GUIDE = 1010;
constexpr UINT ID_TRAY_CLEANUP_ORGANS = 1011;


bool CreateTrayIcon(HINSTANCE hInstance, HWND hWnd);
void RemoveTrayIcon(HWND hWnd);
void ShowTrayMenu(HWND hWnd, POINT pt);
LRESULT CALLBACK TrayIconWndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam);
void ShowSettingsWindow(HINSTANCE hInstance, HWND hOwner, int initialTab = -1);
void PopulateMidiInputs(HWND hCombo);
void PopulateMidiOutputs(HWND hCombo);
LRESULT CALLBACK SettingsWndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam);
// Show a fade-out splash window with ahlborn_started.png for a few seconds.
void ShowAhlbornStartedSplash();
// Show a fade-out splash window with ahlborn_closed.png for a few seconds.
void ShowAhlbornClosedSplash();
// Show a short text splash while Hauptwerk is restarting after an audio-device change.
void ShowHauptwerkRestartSplash(const wchar_t* deviceName);
// Update the restart splash progress (0..100) while Hauptwerk restart steps complete.
void UpdateHauptwerkRestartSplashProgress(int percent);
// Close the restart splash when Hauptwerk is ready again or the restart fails.
void CloseHauptwerkRestartSplash();
// Show a short text splash while Bidule is starting after a VST organ load.
void ShowBiduleLaunchSplash();
// Update the Bidule launch splash progress (0..100).
void UpdateBiduleLaunchSplashProgress(int percent);
// Close the Bidule launch splash when the audio engine is ready.
void CloseBiduleLaunchSplash();
bool UpdateTrayIconFromFile(const wchar_t* iconPath);
bool UpdateTrayIconTooltip(const wchar_t* tooltip);
// Organ loading indicator: draws baseIconPath with the red frame of
// frameIconPath recoloured green along the border, clockwise from the top
// centre, by fillPercent (0..100), or a green segment running around the frame
// when fillPercent < 0 (animStep advances it). While shown,
// UpdateTrayIconFromFile / UpdateTrayIconTooltip only record the state, which
// ClearTrayLoadingIndicator restores.
bool SetTrayLoadingIndicator(const wchar_t* baseIconPath, const wchar_t* frameIconPath,
    int fillPercent, int animStep, const wchar_t* tooltip);
void ClearTrayLoadingIndicator();
void ShowTrayBalloon(const wchar_t* title, const wchar_t* message, DWORD infoFlags = 1 /* NIIF_INFO */);
void CloseSettingsWindowIfAutoClose();
void NotifyOrganInfoTitleChanged();
void NotifyHauptwerkStopMappingsChanged();
bool EnsureBiduleVisibleViaTrayToggle();
// Updates the "hide Hauptwerk" checkbox of an open Settings window (any thread).
void SyncHideHauptwerkOnConsolePowerOnCheck(bool enabled);
