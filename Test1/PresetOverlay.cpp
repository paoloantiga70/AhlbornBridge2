#include "PresetOverlay.h"
#include <dwmapi.h>
#include <mutex>
#include <algorithm>

#pragma comment(lib, "dwmapi.lib")

namespace
{
	constexpr UINT WM_APP_OVERLAY_SYNC = WM_APP + 1;
	constexpr UINT_PTR kSyncTimerId = 1;
	constexpr wchar_t kClassName[] = L"AhlbornBridgePresetOverlay";
	// Badge distance from the bottom edge of Hauptwerk's client area (at 100% scaling).
	constexpr int kBottomOffset = 110;

	// Shared with the callers (guarded by g_lock).
	std::mutex g_lock;
	HWND g_target = nullptr;
	std::wstring g_label;
	HWND g_overlay = nullptr;
	bool g_threadStarted = false;

	// Overlay thread only.
	HWINEVENTHOOK g_hooks[2] = {};
	DWORD g_hookedPid = 0;
	std::wstring g_shownLabel;
	std::wstring g_line1;
	std::wstring g_line2;
	UINT g_layoutDpi = 0;
	SIZE g_size{};
	int g_line1Height = 0;
	HFONT g_font1 = nullptr;
	HFONT g_font2 = nullptr;

	void Sync(HWND hWnd);

	int Scale(int value, UINT dpi)
	{
		return MulDiv(value, static_cast<int>(dpi), 96);
	}

	UINT GetDpiForTargetWindow(HWND target)
	{
		using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
		static GetDpiForMonitorFn fn = []() -> GetDpiForMonitorFn {
			HMODULE shcore = LoadLibraryW(L"shcore.dll");
			return shcore ? reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor")) : nullptr;
		}();
		UINT dpiX = 96, dpiY = 96;
		if (fn && SUCCEEDED(fn(MonitorFromWindow(target, MONITOR_DEFAULTTONEAREST), 0 /* MDT_EFFECTIVE_DPI */, &dpiX, &dpiY)) && dpiX > 0)
			return dpiX;
		return 96;
	}

	void BuildLayout(HWND hWnd, const std::wstring& label, UINT dpi)
	{
		size_t sep = label.find(L" - ");
		g_line1 = (sep == std::wstring::npos) ? label : label.substr(0, sep);
		g_line2 = (sep == std::wstring::npos) ? std::wstring() : label.substr(sep + 3);

		if (g_font1) DeleteObject(g_font1);
		if (g_font2) DeleteObject(g_font2);
		g_font1 = CreateFontW(-Scale(17, dpi), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
			DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
		g_font2 = CreateFontW(-Scale(10, dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
			DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");

		SIZE s1{}, s2{};
		HDC dc = GetDC(hWnd);
		HGDIOBJ old = SelectObject(dc, g_font1);
		GetTextExtentPoint32W(dc, g_line1.c_str(), static_cast<int>(g_line1.size()), &s1);
		if (!g_line2.empty())
		{
			SelectObject(dc, g_font2);
			GetTextExtentPoint32W(dc, g_line2.c_str(), static_cast<int>(g_line2.size()), &s2);
		}
		SelectObject(dc, old);
		ReleaseDC(hWnd, dc);

		const int accent = Scale(4, dpi);
		const int padX = Scale(10, dpi);
		const int padY = Scale(5, dpi);
		g_line1Height = s1.cy;
		g_size.cx = accent + padX * 2 + (std::max)(s1.cx, s2.cx);
		g_size.cy = padY * 2 + s1.cy + (g_line2.empty() ? 0 : s2.cy);
		g_layoutDpi = dpi;

		SetWindowPos(hWnd, nullptr, 0, 0, g_size.cx, g_size.cy, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
		const int radius = Scale(8, dpi);
		SetWindowRgn(hWnd, CreateRoundRectRgn(0, 0, g_size.cx + 1, g_size.cy + 1, radius, radius), TRUE);
		InvalidateRect(hWnd, nullptr, TRUE);
	}

	void Paint(HWND hWnd)
	{
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(hWnd, &ps);
		RECT rc{};
		GetClientRect(hWnd, &rc);

		HBRUSH bg = CreateSolidBrush(RGB(28, 28, 28));
		FillRect(dc, &rc, bg);
		DeleteObject(bg);

		const UINT dpi = g_layoutDpi ? g_layoutDpi : 96;
		const int accent = Scale(4, dpi);
		RECT accentRc{ 0, 0, accent, rc.bottom };
		HBRUSH accentBrush = CreateSolidBrush(RGB(46, 204, 113));
		FillRect(dc, &accentRc, accentBrush);
		DeleteObject(accentBrush);

		SetBkMode(dc, TRANSPARENT);
		const int x = accent + Scale(10, dpi);
		int y = Scale(5, dpi);
		HGDIOBJ old = SelectObject(dc, g_font1);
		SetTextColor(dc, RGB(255, 255, 255));
		TextOutW(dc, x, y, g_line1.c_str(), static_cast<int>(g_line1.size()));
		if (!g_line2.empty())
		{
			y += g_line1Height;
			SelectObject(dc, g_font2);
			SetTextColor(dc, RGB(190, 190, 190));
			TextOutW(dc, x, y, g_line2.c_str(), static_cast<int>(g_line2.size()));
		}
		SelectObject(dc, old);
		EndPaint(hWnd, &ps);
	}

	void CALLBACK WinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG, DWORD, DWORD)
	{
		if (idObject != OBJID_WINDOW)
			return;
		HWND target = nullptr;
		HWND overlay = nullptr;
		{
			std::lock_guard<std::mutex> guard(g_lock);
			target = g_target;
			overlay = g_overlay;
		}
		// Foreground changes of any Hauptwerk window reorder the main window.
		if (overlay && (event == EVENT_SYSTEM_FOREGROUND || hwnd == target))
			Sync(overlay);
	}

	// Follows the Hauptwerk process with WinEvent hooks, so the badge moves and
	// reorders immediately instead of waiting for the timer.
	void HookProcess(DWORD pid)
	{
		if (pid == g_hookedPid)
			return;
		for (auto& hook : g_hooks)
		{
			if (hook)
				UnhookWinEvent(hook);
			hook = nullptr;
		}
		g_hookedPid = pid;
		if (pid == 0)
			return;
		const DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
		g_hooks[0] = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_MINIMIZEEND, nullptr, WinEventProc, pid, 0, flags);
		g_hooks[1] = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_LOCATIONCHANGE, nullptr, WinEventProc, pid, 0, flags);
	}

	void Sync(HWND hWnd)
	{
		HWND target = nullptr;
		std::wstring label;
		{
			std::lock_guard<std::mutex> guard(g_lock);
			target = g_target;
			label = g_label;
		}

		bool targetAlive = (target != nullptr && IsWindow(target));
		DWORD pid = 0;
		if (targetAlive)
			GetWindowThreadProcessId(target, &pid);
		HookProcess(pid);

		bool show = targetAlive && !label.empty() && IsWindowVisible(target) && !IsIconic(target);
		if (show)
		{
			BOOL cloaked = FALSE;
			if (SUCCEEDED(DwmGetWindowAttribute(target, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked)
				show = false;
		}
		RECT client{};
		if (show)
			show = GetClientRect(target, &client) && client.right > 0 && client.bottom > 0;

		UINT dpi = 96;
		if (show)
		{
			dpi = GetDpiForTargetWindow(target);
			if (label != g_shownLabel || dpi != g_layoutDpi)
			{
				g_shownLabel = label;
				BuildLayout(hWnd, label, dpi);
			}
			const int margin = Scale(10, dpi);
			if (g_size.cx + 2 * margin > client.right || g_size.cy + margin + Scale(kBottomOffset, dpi) > client.bottom)
				show = false;
		}
		if (!show)
		{
			if (IsWindowVisible(hWnd))
				ShowWindow(hWnd, SW_HIDE);
			return;
		}

		POINT bottomLeft{ client.left, client.bottom };
		ClientToScreen(target, &bottomLeft);
		const int margin = Scale(10, dpi);
		const int x = bottomLeft.x + margin;
		const int y = bottomLeft.y - Scale(kBottomOffset, dpi) - g_size.cy;

		RECT current{};
		GetWindowRect(hWnd, &current);
		if (IsWindowVisible(hWnd) && current.left == x && current.top == y &&
			GetWindow(hWnd, GW_HWNDNEXT) == target)
			return;

		// Directly above Hauptwerk: after the window that precedes it (its own
		// dialogs stay above the badge), never inside the topmost band.
		HWND insertAfter = GetWindow(target, GW_HWNDPREV);
		if (insertAfter == hWnd)
			insertAfter = GetWindow(hWnd, GW_HWNDPREV);
		if (GetWindowLongW(target, GWL_EXSTYLE) & WS_EX_TOPMOST)
			insertAfter = HWND_TOPMOST;
		else if (!insertAfter || (GetWindowLongW(insertAfter, GWL_EXSTYLE) & WS_EX_TOPMOST))
			insertAfter = HWND_TOP;
		SetWindowPos(hWnd, insertAfter, x, y, g_size.cx, g_size.cy, SWP_NOACTIVATE | SWP_SHOWWINDOW);
	}

	LRESULT CALLBACK OverlayWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
	{
		switch (msg)
		{
		case WM_PAINT:
			Paint(hWnd);
			return 0;
		case WM_TIMER:
		case WM_APP_OVERLAY_SYNC:
			Sync(hWnd);
			return 0;
		case WM_NCHITTEST:
			return HTTRANSPARENT;
		case WM_MOUSEACTIVATE:
			return MA_NOACTIVATE;
		default:
			return DefWindowProcW(hWnd, msg, wParam, lParam);
		}
	}

	DWORD WINAPI OverlayThread(LPVOID)
	{
		// Physical coordinates and crisp text on scaled monitors.
		using SetThreadDpiAwarenessContextFn = DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);
		auto setDpiContext = reinterpret_cast<SetThreadDpiAwarenessContextFn>(
			GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext"));
		if (setDpiContext)
			setDpiContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

		HINSTANCE hInstance = GetModuleHandleW(nullptr);
		WNDCLASSEXW wc{};
		wc.cbSize = sizeof(wc);
		wc.lpfnWndProc = OverlayWndProc;
		wc.hInstance = hInstance;
		wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
		wc.lpszClassName = kClassName;
		RegisterClassExW(&wc);

		HWND hWnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
			kClassName, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, hInstance, nullptr);
		if (!hWnd)
		{
			std::lock_guard<std::mutex> guard(g_lock);
			g_threadStarted = false;
			return 0;
		}
		SetLayeredWindowAttributes(hWnd, 0, 235, LWA_ALPHA);
		{
			std::lock_guard<std::mutex> guard(g_lock);
			g_overlay = hWnd;
		}
		// Fallback for changes the hooks do not report.
		SetTimer(hWnd, kSyncTimerId, 250, nullptr);
		Sync(hWnd);

		MSG msg;
		while (GetMessageW(&msg, nullptr, 0, 0) > 0)
		{
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		return 0;
	}
}

void SetHauptwerkPresetOverlay(HWND hauptwerkMain, const std::wstring& label)
{
	HWND overlay = nullptr;
	bool startThread = false;
	{
		std::lock_guard<std::mutex> guard(g_lock);
		if (g_target == hauptwerkMain && g_label == label)
			return;
		g_target = hauptwerkMain;
		g_label = label;
		overlay = g_overlay;
		if (!g_threadStarted && !label.empty())
		{
			g_threadStarted = true;
			startThread = true;
		}
	}
	if (startThread)
	{
		HANDLE hThread = CreateThread(nullptr, 0, OverlayThread, nullptr, 0, nullptr);
		if (hThread)
		{
			CloseHandle(hThread);
		}
		else
		{
			std::lock_guard<std::mutex> guard(g_lock);
			g_threadStarted = false;
		}
	}
	else if (overlay)
	{
		PostMessageW(overlay, WM_APP_OVERLAY_SYNC, 0, 0);
	}
}
