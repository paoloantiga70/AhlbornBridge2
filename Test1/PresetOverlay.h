#pragma once
#include <windows.h>
#include <string>

// Shows 'label' ("Preset NN" or "Preset NN - name") in a small click-through
// badge at the bottom-left corner of Hauptwerk's main window. The badge follows
// the window (move, resize, minimize, hide) and stays just above it in z-order.
// A null window or an empty label hides it. Cheap when nothing changes.
void SetHauptwerkPresetOverlay(HWND hauptwerkMain, const std::wstring& label);
