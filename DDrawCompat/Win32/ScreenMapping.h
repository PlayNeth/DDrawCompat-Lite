#pragma once

#include <Windows.h>

namespace Win32
{
	namespace ScreenMapping
	{
		// Display = borderless: the game's screen coordinates and sizes in its pretended mode (the
		// cursor, mouse messages, its fullscreen window's rectangle, the monitor's and the desktop
		// window's). Only the game's own calls are translated; Windows' and DirectDraw's keep the real
		// screen.
		void installHooks();

		// The game's fullscreen window (null for none), marked fullscreen for the taskbar so that the
		// taskbar stays below it.
		void setFullscreenWindow(HWND hwnd);

		// A message the game took from its queue (GetMessage, PeekMessage), called from their hooks
		// in WaitFunctions.
		void mapMessage(MSG& msg, const void* caller);

		// A SetWindowPos of the game's fullscreen window, from its hook in Gdi::WinProc.
		void mapWindowPos(HWND hWnd, int& X, int& Y, int& cx, int& cy, UINT uFlags, const void* caller);
	}
}
