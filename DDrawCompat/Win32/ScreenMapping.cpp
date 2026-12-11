#include <intrin.h>

#include <Windows.h>
#include <ShObjIdl.h>

#include <Common/Hook.h>
#include <Common/Log.h>
#include <DDraw/DirectDraw.h>
#include <DDraw/Surfaces/PrimarySurface.h>
#include <Win32/DisplayMode.h>
#include <Win32/ScreenMapping.h>
#include <Win32/Thread.h>

namespace
{
	// Whether a call is to be translated: the pretended mode is in effect and the caller is the game.
	bool isMapped(const void* caller)
	{
		return Win32::DisplayMode::isBorderless() && Win32::Thread::isGameCaller(caller);
	}

	// The game's fullscreen window: the one it gave DirectDraw exclusive mode with (known before its
	// primary surface is: games size it right after the mode change), else the primary's.
	bool isDeviceWindow(HWND hwnd)
	{
		return hwnd && (hwnd == DDraw::DirectDraw::getExclusiveWindow() || hwnd == DDraw::PrimarySurface::getDeviceWindow());
	}

	bool isPrimaryMonitor(HMONITOR monitor)
	{
		return monitor == MonitorFromPoint({}, MONITOR_DEFAULTTOPRIMARY);
	}

	// A mouse message's coordinates (client coordinates, or screen ones for the wheels) and its
	// point (screen coordinates) to the game's screen.
	void mapMouseMessage(MSG& msg)
	{
		if (msg.message < WM_MOUSEFIRST || msg.message > WM_MOUSELAST)
		{
			return;
		}
		msg.pt = Win32::DisplayMode::toVirtual(msg.pt);
		if (!isDeviceWindow(msg.hwnd))
		{
			return;
		}

		POINT p = { static_cast<short>(LOWORD(msg.lParam)), static_cast<short>(HIWORD(msg.lParam)) };
		if (WM_MOUSEWHEEL == msg.message || WM_MOUSEHWHEEL == msg.message)
		{
			p = Win32::DisplayMode::toVirtual(p);
		}
		else
		{
			POINT origin = {};
			ClientToScreen(msg.hwnd, &origin);
			const POINT virtualOrigin = Win32::DisplayMode::toVirtual(origin);
			p.x += origin.x;
			p.y += origin.y;
			p = Win32::DisplayMode::toVirtual(p);
			p.x -= virtualOrigin.x;
			p.y -= virtualOrigin.y;
		}
		msg.lParam = MAKELPARAM(static_cast<WORD>(p.x), static_cast<WORD>(p.y));
	}

	BOOL WINAPI clipCursor(const RECT* lpRect)
	{
		LOG_FUNC("ClipCursor", lpRect);
		if (lpRect && isMapped(_ReturnAddress()))
		{
			const RECT r = Win32::DisplayMode::toReal(*lpRect);
			return LOG_RESULT(CALL_ORIG_FUNC(ClipCursor)(&r));
		}
		const RECT realMonitor = Win32::DisplayMode::getRealMonitorRect();
		if (lpRect && Win32::DisplayMode::isBorderless() && EqualRect(lpRect, &realMonitor))
		{
			// DirectDraw's exclusive mode keeps the cursor on the screen: the game's screen is the picture.
			const RECT image = Win32::DisplayMode::getImageRect();
			return LOG_RESULT(CALL_ORIG_FUNC(ClipCursor)(&image));
		}
		return LOG_RESULT(CALL_ORIG_FUNC(ClipCursor)(lpRect));
	}

	BOOL WINAPI getClipCursor(LPRECT lpRect)
	{
		LOG_FUNC("GetClipCursor", lpRect);
		BOOL result = CALL_ORIG_FUNC(GetClipCursor)(lpRect);
		if (result && lpRect && isMapped(_ReturnAddress()))
		{
			*lpRect = Win32::DisplayMode::toVirtual(*lpRect);
		}
		return LOG_RESULT(result);
	}

	BOOL WINAPI getClientRect(HWND hWnd, LPRECT lpRect)
	{
		LOG_FUNC("GetClientRect", hWnd, lpRect);
		BOOL result = CALL_ORIG_FUNC(GetClientRect)(hWnd, lpRect);
		if (result && lpRect && isDeviceWindow(hWnd) && isMapped(_ReturnAddress()))
		{
			// The client area's screen rectangle, mapped, back at the origin.
			RECT r = *lpRect;
			MapWindowPoints(hWnd, HWND_DESKTOP, reinterpret_cast<POINT*>(&r), 2);
			r = Win32::DisplayMode::toVirtual(r);
			*lpRect = { 0, 0, r.right - r.left, r.bottom - r.top };
		}
		return LOG_RESULT(result);
	}

	BOOL WINAPI getCursorPos(LPPOINT lpPoint)
	{
		BOOL result = CALL_ORIG_FUNC(GetCursorPos)(lpPoint);
		if (result && lpPoint && isMapped(_ReturnAddress()))
		{
			*lpPoint = Win32::DisplayMode::toVirtual(*lpPoint);
		}
		return result;
	}

	template <typename MonitorInfo, typename GetMonitorInfoFunc>
	BOOL getMonitorInfo(GetMonitorInfoFunc origGetMonitorInfo, HMONITOR hMonitor, MonitorInfo* lpmi, const void* caller)
	{
		BOOL result = origGetMonitorInfo(hMonitor, lpmi);
		if (result && lpmi && isPrimaryMonitor(hMonitor) && isMapped(caller))
		{
			lpmi->rcMonitor = Win32::DisplayMode::getVirtualMonitorRect();
			lpmi->rcWork = lpmi->rcMonitor;
		}
		return result;
	}

	BOOL WINAPI getMonitorInfoA(HMONITOR hMonitor, LPMONITORINFO lpmi)
	{
		LOG_FUNC("GetMonitorInfoA", hMonitor, lpmi);
		return LOG_RESULT(getMonitorInfo(CALL_ORIG_FUNC(GetMonitorInfoA), hMonitor, lpmi, _ReturnAddress()));
	}

	BOOL WINAPI getMonitorInfoW(HMONITOR hMonitor, LPMONITORINFO lpmi)
	{
		LOG_FUNC("GetMonitorInfoW", hMonitor, lpmi);
		return LOG_RESULT(getMonitorInfo(CALL_ORIG_FUNC(GetMonitorInfoW), hMonitor, lpmi, _ReturnAddress()));
	}

	BOOL WINAPI getWindowRect(HWND hWnd, LPRECT lpRect)
	{
		// (Not in the debug log: writing a window to the log asks for its rectangle, here again.)
		BOOL result = CALL_ORIG_FUNC(GetWindowRect)(hWnd, lpRect);
		if (result && lpRect && isMapped(_ReturnAddress()))
		{
			if (GetDesktopWindow() == hWnd)
			{
				*lpRect = Win32::DisplayMode::getVirtualMonitorRect();
			}
			else if (isDeviceWindow(hWnd))
			{
				*lpRect = Win32::DisplayMode::toVirtual(*lpRect);
			}
		}
		return result;
	}

	BOOL WINAPI moveWindow(HWND hWnd, int X, int Y, int nWidth, int nHeight, BOOL bRepaint)
	{
		LOG_FUNC("MoveWindow", hWnd, X, Y, nWidth, nHeight, bRepaint);
		if (isDeviceWindow(hWnd) && Win32::DisplayMode::isBorderless())
		{
			// The fullscreen window covers the whole monitor, bars included, whoever moves it (see mapWindowPos).
			const RECT r = Win32::DisplayMode::getRealMonitorRect();
			return LOG_RESULT(CALL_ORIG_FUNC(MoveWindow)(hWnd, r.left, r.top, r.right - r.left, r.bottom - r.top, bRepaint));
		}
		return LOG_RESULT(CALL_ORIG_FUNC(MoveWindow)(hWnd, X, Y, nWidth, nHeight, bRepaint));
	}

	BOOL WINAPI setCursorPos(int X, int Y)
	{
		LOG_FUNC("SetCursorPos", X, Y);
		if (isMapped(_ReturnAddress()))
		{
			const POINT p = Win32::DisplayMode::toReal(POINT{ X, Y });
			return LOG_RESULT(CALL_ORIG_FUNC(SetCursorPos)(p.x, p.y));
		}
		return LOG_RESULT(CALL_ORIG_FUNC(SetCursorPos)(X, Y));
	}

}

namespace
{
	// The game's fullscreen window marked as such for the taskbar (ITaskbarList2::MarkFullscreenWindow),
	// so that the taskbar stays below it as it does after a real mode change. On a thread of its own,
	// in COM's multithreaded apartment: the game's threads keep whatever COM state they have.
	HWND g_fullscreenWanted = nullptr;
	HANDLE g_taskbarEvent = nullptr;

	DWORD WINAPI taskbarThreadProc(LPVOID)
	{
		static const GUID clsidTaskbarList = { 0x56FDF344, 0xFD6D, 0x11D0, { 0x95, 0x8A, 0x00, 0x60, 0x97, 0xC9, 0xA0, 0x90 } };
		static const GUID iidTaskbarList2 = { 0x602D4995, 0xB13A, 0x429B, { 0xA6, 0x6E, 0x19, 0x35, 0xE4, 0x4F, 0x43, 0x17 } };
		CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		ITaskbarList2* taskbar = nullptr;
		if (FAILED(CoCreateInstance(clsidTaskbarList, nullptr, CLSCTX_INPROC_SERVER, iidTaskbarList2,
			reinterpret_cast<void**>(&taskbar))) || FAILED(taskbar->lpVtbl->HrInit(taskbar)))
		{
			Compat::Log() << "Display: the taskbar couldn't be told about the borderless fullscreen window";
			if (taskbar)
			{
				taskbar->lpVtbl->Release(taskbar);
			}
			return 0;
		}

		HWND marked = nullptr;
		for (;;)
		{
			WaitForSingleObject(g_taskbarEvent, INFINITE);
			HWND wanted = static_cast<HWND>(InterlockedCompareExchangePointer(
				reinterpret_cast<PVOID*>(&g_fullscreenWanted), nullptr, nullptr));
			if (wanted == marked)
			{
				continue;
			}
			if (marked && IsWindow(marked))
			{
				taskbar->lpVtbl->MarkFullscreenWindow(taskbar, marked, FALSE);
			}
			marked = wanted;
			if (marked)
			{
				taskbar->lpVtbl->MarkFullscreenWindow(taskbar, marked, TRUE);
			}
		}
	}
}

namespace Win32
{
	namespace ScreenMapping
	{
		void setFullscreenWindow(HWND hwnd)
		{
			if (!g_taskbarEvent)  // (called with DirectDraw's lock held: once)
			{
				g_taskbarEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
				HANDLE thread = g_taskbarEvent ? CreateThread(nullptr, 0, taskbarThreadProc, nullptr, 0, nullptr) : nullptr;
				if (thread)
				{
					CloseHandle(thread);
				}
			}
			InterlockedExchangePointer(reinterpret_cast<PVOID*>(&g_fullscreenWanted), hwnd);
			if (g_taskbarEvent)
			{
				SetEvent(g_taskbarEvent);
			}
		}

		void mapMessage(MSG& msg, const void* caller)
		{
			if (isMapped(caller))
			{
				mapMouseMessage(msg);
			}
		}

		void mapWindowPos(HWND hWnd, int& X, int& Y, int& cx, int& cy, UINT uFlags, const void* caller)
		{
			// Whoever moves it: the game, and DirectDraw too, which sizes the window to the mode it asked
			// for (the game's) after each mode change.
			(void)caller;
			if (!isDeviceWindow(hWnd) || (SWP_NOMOVE | SWP_NOSIZE) == (uFlags & (SWP_NOMOVE | SWP_NOSIZE)) ||
				!Win32::DisplayMode::isBorderless())
			{
				return;
			}

			// Whatever size the game gives its fullscreen window, it keeps covering the whole monitor, the
			// bars around the picture included: a click on a bar would otherwise reach the desktop behind it,
			// which takes the focus from the game (DirectDraw then minimizes it). The game still sees its
			// window as its whole screen (GetWindowRect), and mouse positions on the bars clamp to the
			// picture's edge.
			const RECT r = Win32::DisplayMode::getRealMonitorRect();
			X = r.left;
			Y = r.top;
			cx = r.right - r.left;
			cy = r.bottom - r.top;
		}

		void installHooks()
		{
			HOOK_FUNCTION(user32, ClipCursor, clipCursor);
			HOOK_FUNCTION(user32, GetClipCursor, getClipCursor);
			HOOK_FUNCTION(user32, GetClientRect, getClientRect);
			HOOK_FUNCTION(user32, GetCursorPos, getCursorPos);
			HOOK_FUNCTION(user32, GetMonitorInfoA, getMonitorInfoA);
			HOOK_FUNCTION(user32, GetMonitorInfoW, getMonitorInfoW);
			HOOK_FUNCTION(user32, GetWindowRect, getWindowRect);
			HOOK_FUNCTION(user32, MoveWindow, moveWindow);
			HOOK_FUNCTION(user32, SetCursorPos, setCursorPos);
		}
	}
}
