#include <intrin.h>

#include <Windows.h>

#include <Common/Hook.h>
#include <Common/Log.h>
#include <Gdi/Metrics.h>
#include <Win32/DisplayMode.h>
#include <Win32/Thread.h>

namespace
{
	decltype(&GetSystemMetricsForDpi) g_origGetSystemMetricsForDpi = nullptr;

	// Display = borderless: the screen's size is the game's mode for the game's own calls.
	bool getPretendedMetric(int nIndex, const void* caller, int& result)
	{
		switch (nIndex)
		{
		case SM_CXSCREEN:
		case SM_CYSCREEN:
		case SM_CXVIRTUALSCREEN:
		case SM_CYVIRTUALSCREEN:
		case SM_CXFULLSCREEN:
		case SM_CYFULLSCREEN:
			if (Win32::DisplayMode::isBorderless() && Win32::Thread::isGameCaller(caller))
			{
				const SIZE size = Win32::DisplayMode::getVirtualSize();
				const bool isWidth = SM_CXSCREEN == nIndex || SM_CXVIRTUALSCREEN == nIndex || SM_CXFULLSCREEN == nIndex;
				result = isWidth ? size.cx : size.cy;
				return true;
			}
			break;
		}
		return false;
	}

	int WINAPI getSystemMetrics(int nIndex)
	{
		LOG_FUNC("GetSystemMetrics", nIndex);
		int pretended = 0;
		if (getPretendedMetric(nIndex, _ReturnAddress(), pretended))
		{
			return LOG_RESULT(pretended);
		}
		if (SM_CXSIZE == nIndex)
		{
			nIndex = SM_CYSIZE;
		}
		return LOG_RESULT(CALL_ORIG_FUNC(GetSystemMetrics)(nIndex));
	}

	int WINAPI getSystemMetricsForDpi(int nIndex, UINT dpi)
	{
		LOG_FUNC("GetSystemMetricsForDpi", nIndex, dpi);
		int pretended = 0;
		if (getPretendedMetric(nIndex, _ReturnAddress(), pretended))
		{
			return LOG_RESULT(pretended);
		}
		if (SM_CXSIZE == nIndex)
		{
			nIndex = SM_CYSIZE;
		}
		return LOG_RESULT(g_origGetSystemMetricsForDpi(nIndex, dpi));
	}
}

namespace Gdi
{
	namespace Metrics
	{
		void installHooks()
		{
			HOOK_FUNCTION(user32, GetSystemMetrics, getSystemMetrics);
			Compat::hookFunction("user32", "GetSystemMetricsForDpi",
				reinterpret_cast<void*&>(g_origGetSystemMetricsForDpi), getSystemMetricsForDpi);
		}
	}
}
