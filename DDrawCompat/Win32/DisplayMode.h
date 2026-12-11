#pragma once

#include <Windows.h>

namespace Win32
{
	namespace DisplayMode
	{
		DWORD getBpp();
		ULONG queryDisplaySettingsUniqueness();

		// Display = borderless, while the game's pretended mode is in effect (see DisplayMode.cpp).
		bool isBorderless();
		SIZE getVirtualSize();
		RECT getVirtualMonitorRect();  // the primary monitor, as the game sees it
		RECT getRealMonitorRect();     // the primary monitor, real
		RECT getImageRect();           // where the picture is shown on the real screen
		POINT toVirtual(POINT p);      // real screen coordinates to the game's (identity unless borderless)
		POINT toReal(POINT p);
		RECT toVirtual(const RECT& r);
		RECT toReal(const RECT& r);

		void installHooks();
	}
}
