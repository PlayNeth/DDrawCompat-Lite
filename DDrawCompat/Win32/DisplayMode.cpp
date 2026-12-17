#include <algorithm>
#include <string>
#include <vector>

#include <intrin.h>

#include <Common/CompatPtr.h>
#include <Common/Hook.h>
#include <Common/Log.h>
#include <Config/Config.h>
#include <DDraw/DirectDraw.h>
#include <DDraw/ScopedThreadLock.h>
#include <Gdi/Gdi.h>
#include <Gdi/VirtualScreen.h>
#include <Win32/DisplayMode.h>
#include <Win32/ScreenMapping.h>
#include <Win32/Thread.h>

BOOL WINAPI DWM8And16Bit_IsShimApplied_CallOut() { return FALSE; }
BOOL WINAPI SE_COM_HookInterface(CLSID*, GUID*, DWORD, DWORD) { return 0; }

namespace
{
	template <typename Char>
	struct EnumParams
	{
		std::basic_string<Char> deviceName;
		DWORD flags;

		bool operator==(const EnumParams& other) const
		{
			return deviceName == other.deviceName && flags == other.flags;
		}

		bool operator!=(const EnumParams& other) const
		{
			return !(*this == other);
		}
	};

	DWORD g_origBpp = 0;
	DWORD g_currentBpp = 0;

	// Display = borderless: the game's mode is only pretended. The real display keeps the desktop's
	// resolution, the picture is scaled to it (aspect kept), and the game is told its own mode
	// wherever it asks for the screen's size or deals in screen coordinates (see ScreenMapping).
	DWORD g_desktopWidth = 0;
	DWORD g_desktopHeight = 0;
	DWORD g_desktopFrequency = 0;
	bool g_isBorderless = false;          // a pretended mode other than the desktop's is in effect
	SIZE g_virtualSize = {};
	RECT g_realMonitorRect = {};          // the primary monitor, real
	ULONG g_virtualModeGeneration = 0;    // added to the display settings uniqueness

	RECT getPrimaryMonitorRect()
	{
		MONITORINFO mi = {};
		mi.cbSize = sizeof(mi);
		CALL_ORIG_FUNC(GetMonitorInfoA)(MonitorFromPoint({}, MONITOR_DEFAULTTOPRIMARY), &mi);
		return mi.rcMonitor;
	}

	bool isPrimaryDevice(const char* deviceName)
	{
		if (!deviceName)
		{
			return true;
		}
		MONITORINFOEXA mi = {};
		mi.cbSize = sizeof(mi);
		CALL_ORIG_FUNC(GetMonitorInfoA)(MonitorFromPoint({}, MONITOR_DEFAULTTOPRIMARY), &mi);
		return 0 == lstrcmpiA(deviceName, mi.szDevice);
	}

	bool isPrimaryDevice(const wchar_t* deviceName)
	{
		if (!deviceName)
		{
			return true;
		}
		MONITORINFOEXW mi = {};
		mi.cbSize = sizeof(mi);
		CALL_ORIG_FUNC(GetMonitorInfoW)(MonitorFromPoint({}, MONITOR_DEFAULTTOPRIMARY), &mi);
		return 0 == lstrcmpiW(deviceName, mi.szDevice);
	}

	BOOL WINAPI dwm8And16BitIsShimAppliedCallOut();
	BOOL WINAPI seComHookInterface(CLSID* clsid, GUID* iid, DWORD unk1, DWORD unk2);

	template <typename CStr, typename DevMode, typename ChangeDisplaySettingsExFunc, typename EnumDisplaySettingsExFunc>
	LONG changeDisplaySettingsEx(
		ChangeDisplaySettingsExFunc origChangeDisplaySettingsEx,
		EnumDisplaySettingsExFunc origEnumDisplaySettingsEx,
		CStr lpszDeviceName, DevMode* lpDevMode, HWND hwnd, DWORD dwflags, LPVOID lParam)
	{
		DDraw::ScopedThreadLock lock;
		DevMode prevDevMode = {};
		if (!(dwflags & CDS_TEST))
		{
			prevDevMode.dmSize = sizeof(prevDevMode);
			origEnumDisplaySettingsEx(lpszDeviceName, ENUM_CURRENT_SETTINGS, &prevDevMode, 0);
		}

		BOOL result = FALSE;
		const bool isBorderlessChange = lpDevMode && Config::Display::BORDERLESS == Config::display &&
			(DM_PELSWIDTH | DM_PELSHEIGHT) == (lpDevMode->dmFields & (DM_PELSWIDTH | DM_PELSHEIGHT)) &&
			0 != g_desktopWidth && isPrimaryDevice(lpszDeviceName) &&
			DDraw::DirectDraw::getExclusiveWindow();  // (only DirectDraw's fullscreen is presented scaled)
		SIZE virtualSize = {};
		if (lpDevMode)
		{
			// (Only the fields changed are kept: a game's DEVMODE may be an older, shorter one.)
			const DWORD origBpp = lpDevMode->dmBitsPerPel;
			const DWORD origWidth = lpDevMode->dmPelsWidth;
			const DWORD origHeight = lpDevMode->dmPelsHeight;
			const DWORD origFrequency = lpDevMode->dmDisplayFrequency;
			lpDevMode->dmBitsPerPel = 32;
			if (isBorderlessChange)
			{
				// The desktop's resolution and refresh rate instead of the game's: no real mode change.
				virtualSize = { static_cast<LONG>(lpDevMode->dmPelsWidth), static_cast<LONG>(lpDevMode->dmPelsHeight) };
				lpDevMode->dmPelsWidth = g_desktopWidth;
				lpDevMode->dmPelsHeight = g_desktopHeight;
				if (lpDevMode->dmFields & DM_DISPLAYFREQUENCY)
				{
					lpDevMode->dmDisplayFrequency = g_desktopFrequency;
				}
			}
			result = origChangeDisplaySettingsEx(lpszDeviceName, lpDevMode, hwnd, dwflags, lParam);
			lpDevMode->dmBitsPerPel = origBpp;
			lpDevMode->dmPelsWidth = origWidth;
			lpDevMode->dmPelsHeight = origHeight;
			lpDevMode->dmDisplayFrequency = origFrequency;
		}
		else
		{
			result = origChangeDisplaySettingsEx(lpszDeviceName, lpDevMode, hwnd, dwflags, lParam);
		}

		if (DISP_CHANGE_SUCCESSFUL == result && !(dwflags & CDS_TEST))
		{
			if (lpDevMode)
			{
				if (lpDevMode->dmFields & DM_BITSPERPEL)
				{
					g_currentBpp = lpDevMode->dmBitsPerPel;  // (otherwise the color depth is left as it was)
				}
			}
			else
			{
				g_currentBpp = g_origBpp;
			}

			if (!lpDevMode || isPrimaryDevice(lpszDeviceName))
			{
				const bool wasBorderless = g_isBorderless;
				const SIZE prevVirtualSize = g_virtualSize;
				g_isBorderless = isBorderlessChange &&
					(static_cast<DWORD>(virtualSize.cx) != g_desktopWidth || static_cast<DWORD>(virtualSize.cy) != g_desktopHeight);
				g_virtualSize = g_isBorderless ? virtualSize : SIZE{};
				g_realMonitorRect = getPrimaryMonitorRect();
				Win32::ScreenMapping::setFullscreenWindow(lpDevMode && isBorderlessChange ? DDraw::DirectDraw::getExclusiveWindow() : nullptr);
				if (wasBorderless != g_isBorderless ||
					prevVirtualSize.cx != g_virtualSize.cx || prevVirtualSize.cy != g_virtualSize.cy)
				{
					++g_virtualModeGeneration;  // (so that the GDI screen copy and the monitor rectangle follow)
				}
			}

			DevMode currDevMode = {};
			currDevMode.dmSize = sizeof(currDevMode);
			origEnumDisplaySettingsEx(lpszDeviceName, ENUM_CURRENT_SETTINGS, &currDevMode, 0);

			if (currDevMode.dmPelsWidth == prevDevMode.dmPelsWidth &&
				currDevMode.dmPelsHeight == prevDevMode.dmPelsHeight &&
				currDevMode.dmBitsPerPel == prevDevMode.dmBitsPerPel &&
				currDevMode.dmDisplayFrequency == prevDevMode.dmDisplayFrequency &&
				currDevMode.dmDisplayFlags == prevDevMode.dmDisplayFlags)
			{
				HANDLE dwmDxFullScreenTransitionEvent = OpenEventW(
					EVENT_MODIFY_STATE, FALSE, L"DWM_DX_FULLSCREEN_TRANSITION_EVENT");
				SetEvent(dwmDxFullScreenTransitionEvent);
				CloseHandle(dwmDxFullScreenTransitionEvent);
			}

			Gdi::VirtualScreen::update();

			if (lpDevMode && isBorderlessChange)
			{
				const RECT image = Win32::DisplayMode::getImageRect();
				LOG_VERBOSE << "Display mode set: " << virtualSize.cx << 'x' << virtualSize.cy << ", " << g_currentBpp
					<< "-bit, borderless on " << currDevMode.dmPelsWidth << 'x' << currDevMode.dmPelsHeight << ' '
					<< currDevMode.dmBitsPerPel << "-bit " << currDevMode.dmDisplayFrequency << " Hz, picture "
					<< image.right - image.left << 'x' << image.bottom - image.top << " at " << image.left << ',' << image.top;
			}
			else if (lpDevMode)
			{
				LOG_VERBOSE << "Display mode set: " << currDevMode.dmPelsWidth << 'x' << currDevMode.dmPelsHeight
					<< ", " << g_currentBpp << "-bit (emulated on " << currDevMode.dmBitsPerPel << "-bit), "
					<< currDevMode.dmDisplayFrequency << " Hz";
			}
			else
			{
				LOG_VERBOSE << "Display mode restored to the desktop mode";
			}
		}
		else if (!(dwflags & CDS_TEST))
		{
			LOG_VERBOSE << "Display mode change failed: " << result;
		}

		return result;
	}

	LONG WINAPI changeDisplaySettingsExA(
		LPCSTR lpszDeviceName, DEVMODEA* lpDevMode, HWND hwnd, DWORD dwflags, LPVOID lParam)
	{
		LOG_FUNC("ChangeDisplaySettingsExA", lpszDeviceName, lpDevMode, hwnd, dwflags, lParam);
		return LOG_RESULT(changeDisplaySettingsEx(
			CALL_ORIG_FUNC(ChangeDisplaySettingsExA),
			CALL_ORIG_FUNC(EnumDisplaySettingsExA),
			lpszDeviceName, lpDevMode, hwnd, dwflags, lParam));
	}

	LONG WINAPI changeDisplaySettingsExW(
		LPCWSTR lpszDeviceName, DEVMODEW* lpDevMode, HWND hwnd, DWORD dwflags, LPVOID lParam)
	{
		LOG_FUNC("ChangeDisplaySettingsExW", lpszDeviceName, lpDevMode, hwnd, dwflags, lParam);
		return LOG_RESULT(changeDisplaySettingsEx(
			CALL_ORIG_FUNC(ChangeDisplaySettingsExW),
			CALL_ORIG_FUNC(EnumDisplaySettingsExW),
			lpszDeviceName, lpDevMode, hwnd, dwflags, lParam));
	}

	void disableDwm8And16BitMitigation()
	{
		auto user32 = GetModuleHandle("user32");
		Compat::removeShim(user32, "ChangeDisplaySettingsA");
		Compat::removeShim(user32, "ChangeDisplaySettingsW");
		Compat::removeShim(user32, "ChangeDisplaySettingsExA");
		Compat::removeShim(user32, "ChangeDisplaySettingsExW");
		Compat::removeShim(user32, "EnumDisplaySettingsA");
		Compat::removeShim(user32, "EnumDisplaySettingsW");
		Compat::removeShim(user32, "EnumDisplaySettingsExA");
		Compat::removeShim(user32, "EnumDisplaySettingsExW");

		HOOK_FUNCTION(apphelp, DWM8And16Bit_IsShimApplied_CallOut, dwm8And16BitIsShimAppliedCallOut);
		HOOK_FUNCTION(apphelp, SE_COM_HookInterface, seComHookInterface);
	}

	BOOL WINAPI dwm8And16BitIsShimAppliedCallOut()
	{
		LOG_FUNC("DWM8And16Bit_IsShimApplied_CallOut");
		return LOG_RESULT(FALSE);
	}

	template <typename Char, typename DevMode, typename EnumDisplaySettingsExFunc>
	BOOL enumDisplaySettingsEx(EnumDisplaySettingsExFunc origEnumDisplaySettingsEx,
		const Char* lpszDeviceName, DWORD iModeNum, DevMode* lpDevMode, DWORD dwFlags, const void* caller)
	{
		if (ENUM_REGISTRY_SETTINGS == iModeNum || !lpDevMode)
		{
			BOOL result = origEnumDisplaySettingsEx(lpszDeviceName, iModeNum, lpDevMode, dwFlags);
			return result;
		}

		if (ENUM_CURRENT_SETTINGS == iModeNum)
		{
			BOOL result = origEnumDisplaySettingsEx(lpszDeviceName, iModeNum, lpDevMode, dwFlags);
			if (result)
			{
				lpDevMode->dmBitsPerPel = g_currentBpp;
				if (g_isBorderless && isPrimaryDevice(lpszDeviceName) && Win32::Thread::isGameCaller(caller))
				{
					lpDevMode->dmPelsWidth = g_virtualSize.cx;
					lpDevMode->dmPelsHeight = g_virtualSize.cy;
				}
			}
			return result;
		}

		thread_local std::vector<DevMode> devModes;
		thread_local EnumParams<Char> lastEnumParams = {};

		EnumParams<Char> currentEnumParams = {
			lpszDeviceName ? lpszDeviceName : std::basic_string<Char>(), dwFlags };

		if (0 == iModeNum || devModes.empty() || currentEnumParams != lastEnumParams)
		{
			devModes.clear();
			lastEnumParams = currentEnumParams;

			DWORD modeNum = 0;
			DevMode dm = {};
			dm.dmSize = sizeof(dm);
			while (origEnumDisplaySettingsEx(lpszDeviceName, modeNum, &dm, dwFlags))
			{
				// Modern drivers list each mode several times (scaling and stereo variants); old games
				// often keep the mode list in a small fixed-size array, so leave out exact duplicates.
				const bool isDuplicate = 32 == dm.dmBitsPerPel && std::any_of(devModes.begin(), devModes.end(),
					[&](const DevMode& m) {
						return m.dmPelsWidth == dm.dmPelsWidth && m.dmPelsHeight == dm.dmPelsHeight &&
							m.dmDisplayFrequency == dm.dmDisplayFrequency && m.dmDisplayFlags == dm.dmDisplayFlags;
					});
				if (32 == dm.dmBitsPerPel && !isDuplicate)
				{
					dm.dmBitsPerPel = 8;
					devModes.push_back(dm);
					dm.dmBitsPerPel = 16;
					devModes.push_back(dm);
					dm.dmBitsPerPel = 32;
					devModes.push_back(dm);
				}
				++modeNum;
			}
		}

		if (iModeNum >= devModes.size())
		{
			return FALSE;
		}

		*lpDevMode = devModes[iModeNum];
		return TRUE;
	}

	BOOL WINAPI enumDisplaySettingsExA(
		LPCSTR lpszDeviceName, DWORD iModeNum, DEVMODEA* lpDevMode, DWORD dwFlags)
	{
		LOG_FUNC("EnumDisplaySettingsExA", lpszDeviceName, iModeNum, lpDevMode, dwFlags);
		return LOG_RESULT(enumDisplaySettingsEx(CALL_ORIG_FUNC(EnumDisplaySettingsExA),
			lpszDeviceName, iModeNum, lpDevMode, dwFlags, _ReturnAddress()));
	}

	BOOL WINAPI enumDisplaySettingsExW(
		LPCWSTR lpszDeviceName, DWORD iModeNum, DEVMODEW* lpDevMode, DWORD dwFlags)
	{
		LOG_FUNC("EnumDisplaySettingsExW", lpszDeviceName, iModeNum, lpDevMode, dwFlags);
		return LOG_RESULT(enumDisplaySettingsEx(CALL_ORIG_FUNC(EnumDisplaySettingsExW),
			lpszDeviceName, iModeNum, lpDevMode, dwFlags, _ReturnAddress()));
	}

	int WINAPI getDeviceCaps(HDC hdc, int nIndex)
	{
		LOG_FUNC("GetDeviceCaps", hdc, nIndex);
		switch (nIndex)
		{
		case HORZRES:
		case VERTRES:
		case DESKTOPHORZRES:
		case DESKTOPVERTRES:
			if (g_isBorderless && Win32::Thread::isGameCaller(_ReturnAddress()) && Gdi::isDisplayDc(hdc))
			{
				return LOG_RESULT(HORZRES == nIndex || DESKTOPHORZRES == nIndex ? g_virtualSize.cx : g_virtualSize.cy);
			}
			break;

		case BITSPIXEL:
			if (Gdi::isDisplayDc(hdc))
			{
				return LOG_RESULT(g_currentBpp);
			}
			break;

		case COLORRES:
			if (8 == g_currentBpp && Gdi::isDisplayDc(hdc))
			{
				return 24;
			}
			break;

		case NUMCOLORS:
		case NUMRESERVED:
			if (8 == g_currentBpp && Gdi::isDisplayDc(hdc))
			{
				return 20;
			}
			break;

		case RASTERCAPS:
			if (8 == g_currentBpp && Gdi::isDisplayDc(hdc))
			{
				return LOG_RESULT(CALL_ORIG_FUNC(GetDeviceCaps)(hdc, nIndex) | RC_PALETTE);
			}
			break;

		case SIZEPALETTE:
			if (8 == g_currentBpp && Gdi::isDisplayDc(hdc))
			{
				return 256;
			}
			break;
		}
		return LOG_RESULT(CALL_ORIG_FUNC(GetDeviceCaps)(hdc, nIndex));
	}

	BOOL WINAPI seComHookInterface(CLSID* clsid, GUID* iid, DWORD unk1, DWORD unk2)
	{
		LOG_FUNC("SE_COM_HookInterface", clsid, iid, unk1, unk2);
		if (clsid && (CLSID_DirectDraw == *clsid || CLSID_DirectDraw7 == *clsid))
		{
			return LOG_RESULT(0);
		}
		return LOG_RESULT(CALL_ORIG_FUNC(SE_COM_HookInterface)(clsid, iid, unk1, unk2));
	}
}

namespace Win32
{
	namespace DisplayMode
	{
		DWORD getBpp()
		{
			return g_currentBpp;
		}

		ULONG queryDisplaySettingsUniqueness()
		{
			static auto ddQueryDisplaySettingsUniqueness = reinterpret_cast<ULONG(APIENTRY*)()>(
				GetProcAddress(GetModuleHandle("gdi32"), "GdiEntry13"));
			return ddQueryDisplaySettingsUniqueness() + g_virtualModeGeneration;
		}

		bool isBorderless()
		{
			return g_isBorderless;
		}

		SIZE getVirtualSize()
		{
			return g_virtualSize;
		}

		RECT getVirtualMonitorRect()
		{
			const RECT& r = g_realMonitorRect;
			return { r.left, r.top, r.left + g_virtualSize.cx, r.top + g_virtualSize.cy };
		}

		RECT getRealMonitorRect()
		{
			return g_realMonitorRect;
		}

		RECT getImageRect()
		{
			// The pretended mode scaled to the real monitor according to Config::stretch, centered.
			const RECT& r = g_realMonitorRect;
			const LONG realWidth = r.right - r.left;
			const LONG realHeight = r.bottom - r.top;
			if (!g_isBorderless || 0 == g_virtualSize.cx || 0 == g_virtualSize.cy ||
				Config::Stretch::FILL == Config::stretch)
			{
				return r;
			}
			LONG width = realWidth;
			LONG height = realHeight;
			if (Config::Stretch::INTEGER == Config::stretch &&
				realWidth >= g_virtualSize.cx && realHeight >= g_virtualSize.cy)
			{
				const LONGLONG scale = (std::min)(realWidth / g_virtualSize.cx, realHeight / g_virtualSize.cy);
				width = static_cast<LONG>(g_virtualSize.cx * scale);
				height = static_cast<LONG>(g_virtualSize.cy * scale);
			}
			else if (static_cast<LONGLONG>(realWidth) * g_virtualSize.cy > static_cast<LONGLONG>(realHeight) * g_virtualSize.cx)
			{
				width = static_cast<LONG>(static_cast<LONGLONG>(realHeight) * g_virtualSize.cx / g_virtualSize.cy);
			}
			else
			{
				height = static_cast<LONG>(static_cast<LONGLONG>(realWidth) * g_virtualSize.cy / g_virtualSize.cx);
			}
			const LONG left = r.left + (realWidth - width) / 2;
			const LONG top = r.top + (realHeight - height) / 2;
			return { left, top, left + width, top + height };
		}

		POINT toVirtual(POINT p)
		{
			// A real screen point to the pretended screen: the picture's pixels to the game's, points on
			// the bars around the picture to the nearest edge.
			const RECT image = getImageRect();
			const RECT screen = getVirtualMonitorRect();
			const LONG width = image.right - image.left;
			const LONG height = image.bottom - image.top;
			if (!g_isBorderless || width <= 0 || height <= 0)
			{
				return p;
			}
			LONG x = static_cast<LONG>(static_cast<LONGLONG>(p.x - image.left) * g_virtualSize.cx / width);
			LONG y = static_cast<LONG>(static_cast<LONGLONG>(p.y - image.top) * g_virtualSize.cy / height);
			x = std::clamp<LONG>(x, 0, g_virtualSize.cx - 1);
			y = std::clamp<LONG>(y, 0, g_virtualSize.cy - 1);
			return { screen.left + x, screen.top + y };
		}

		POINT toReal(POINT p)
		{
			// The pretended screen's pixel to the middle of its scaled pixels on the real screen.
			const RECT image = getImageRect();
			const RECT screen = getVirtualMonitorRect();
			if (!g_isBorderless || 0 == g_virtualSize.cx || 0 == g_virtualSize.cy)
			{
				return p;
			}
			const LONGLONG x = (2LL * (p.x - screen.left) + 1) * (image.right - image.left) / (2LL * g_virtualSize.cx);
			const LONGLONG y = (2LL * (p.y - screen.top) + 1) * (image.bottom - image.top) / (2LL * g_virtualSize.cy);
			return { image.left + static_cast<LONG>(x), image.top + static_cast<LONG>(y) };
		}

		RECT toVirtual(const RECT& r)
		{
			// Edges, not pixels: the bottom-right edge maps through the last pixel inside it.
			const POINT topLeft = toVirtual(POINT{ r.left, r.top });
			const POINT bottomRight = toVirtual(POINT{ r.right - 1, r.bottom - 1 });
			return { topLeft.x, topLeft.y, (std::max)(bottomRight.x + 1, topLeft.x), (std::max)(bottomRight.y + 1, topLeft.y) };
		}

		RECT toReal(const RECT& r)
		{
			const RECT image = getImageRect();
			const RECT screen = getVirtualMonitorRect();
			if (!g_isBorderless || 0 == g_virtualSize.cx || 0 == g_virtualSize.cy)
			{
				return r;
			}
			auto edge = [](LONG v, LONG origin, LONG size, LONG imageOrigin, LONG imageSize) {
				return imageOrigin + static_cast<LONG>(static_cast<LONGLONG>(v - origin) * imageSize / size);
			};
			return {
				edge(r.left, screen.left, g_virtualSize.cx, image.left, image.right - image.left),
				edge(r.top, screen.top, g_virtualSize.cy, image.top, image.bottom - image.top),
				edge(r.right, screen.left, g_virtualSize.cx, image.left, image.right - image.left),
				edge(r.bottom, screen.top, g_virtualSize.cy, image.top, image.bottom - image.top) };
		}

		void installHooks()
		{
			DEVMODEA devMode = {};
			devMode.dmSize = sizeof(devMode);
			EnumDisplaySettingsEx(nullptr, ENUM_CURRENT_SETTINGS, &devMode, 0);
			g_origBpp = devMode.dmBitsPerPel;
			g_currentBpp = g_origBpp;

			// Borderless keeps the desktop's own mode (the registry's: the one Windows restores).
			DEVMODEA desktopMode = {};
			desktopMode.dmSize = sizeof(desktopMode);
			if (EnumDisplaySettingsEx(nullptr, ENUM_REGISTRY_SETTINGS, &desktopMode, 0) &&
				0 != desktopMode.dmPelsWidth && 0 != desktopMode.dmPelsHeight)
			{
				g_desktopWidth = desktopMode.dmPelsWidth;
				g_desktopHeight = desktopMode.dmPelsHeight;
				g_desktopFrequency = desktopMode.dmDisplayFrequency;
			}
			else
			{
				g_desktopWidth = devMode.dmPelsWidth;
				g_desktopHeight = devMode.dmPelsHeight;
				g_desktopFrequency = devMode.dmDisplayFrequency;
			}
			g_realMonitorRect = getPrimaryMonitorRect();
			if (Config::Display::BORDERLESS == Config::display)
			{
				LOG_VERBOSE << "Display: borderless, on the desktop's " << g_desktopWidth << 'x' << g_desktopHeight << ' '
					<< g_desktopFrequency << " Hz";
			}

			if (32 != devMode.dmBitsPerPel)
			{
				devMode.dmBitsPerPel = 32;
				ChangeDisplaySettings(&devMode, 0);
			}

			HOOK_FUNCTION(user32, ChangeDisplaySettingsExA, changeDisplaySettingsExA);
			HOOK_FUNCTION(user32, ChangeDisplaySettingsExW, changeDisplaySettingsExW);
			HOOK_FUNCTION(user32, EnumDisplaySettingsExA, enumDisplaySettingsExA);
			HOOK_FUNCTION(user32, EnumDisplaySettingsExW, enumDisplaySettingsExW);
			HOOK_FUNCTION(gdi32, GetDeviceCaps, getDeviceCaps);

			disableDwm8And16BitMitigation();
		}
	}
}
