#include <intrin.h>

#include <Windows.h>
#include <timeapi.h>

#include <Common/Hook.h>
#include <Common/Time.h>
#include <Config/Config.h>
#include <Win32/ScreenMapping.h>
#include <Win32/WaitFunctions.h>

namespace
{
	void mitigateBusyWaiting()
	{
		// Querying the thread cycle time is a kernel call, while the hooked functions (timers, message
		// polling) can be called thousands of times per frame. Checking every 64th call is enough to
		// detect busy-waiting loops.
		thread_local unsigned callCount = 0;
		if (0 != (++callCount & 63))
		{
			return;
		}

		thread_local ULONG64 ctLastThreadSwitch = Time::queryThreadCycleTime();
		ULONG64 ctNow = Time::queryThreadCycleTime();
		if (ctNow - ctLastThreadSwitch >= Config::threadSwitchCycleTime)
		{
			Sleep(0);
			ctLastThreadSwitch = ctNow;
		}
	}

	template <auto func, typename Result, typename... Params>
	Result WINAPI mitigatedBusyWaitingFunc(Params... params)
	{
		mitigateBusyWaiting();
		return Compat::g_origFuncPtr<func>(params...);
	}

	// The message functions also translate the game's mouse messages under Display = borderless.
	template <auto func>
	BOOL WINAPI getMessage(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax)
	{
		mitigateBusyWaiting();
		BOOL result = Compat::g_origFuncPtr<func>(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax);
		if (-1 != result && lpMsg)
		{
			Win32::ScreenMapping::mapMessage(*lpMsg, _ReturnAddress());
		}
		return result;
	}

	template <auto func>
	BOOL WINAPI peekMessage(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax, UINT wRemoveMsg)
	{
		mitigateBusyWaiting();
		BOOL result = Compat::g_origFuncPtr<func>(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, wRemoveMsg);
		if (result && lpMsg)
		{
			Win32::ScreenMapping::mapMessage(*lpMsg, _ReturnAddress());
		}
		return result;
	}
}

#define MITIGATE_BUSY_WAITING(module, func) \
		Compat::hookFunction<&func>(#module, #func, &mitigatedBusyWaitingFunc<&func>)

namespace Win32
{
	namespace WaitFunctions
	{
		void installHooks()
		{
			Compat::hookFunction<&GetMessageA>("user32", "GetMessageA", &getMessage<&GetMessageA>);
			Compat::hookFunction<&GetMessageW>("user32", "GetMessageW", &getMessage<&GetMessageW>);
			MITIGATE_BUSY_WAITING(kernel32, GetTickCount);
			MITIGATE_BUSY_WAITING(user32, MsgWaitForMultipleObjects);
			MITIGATE_BUSY_WAITING(user32, MsgWaitForMultipleObjectsEx);
			Compat::hookFunction<&PeekMessageA>("user32", "PeekMessageA", &peekMessage<&PeekMessageA>);
			Compat::hookFunction<&PeekMessageW>("user32", "PeekMessageW", &peekMessage<&PeekMessageW>);
			MITIGATE_BUSY_WAITING(kernel32, SignalObjectAndWait);
			MITIGATE_BUSY_WAITING(winmm, timeGetTime);
			MITIGATE_BUSY_WAITING(kernel32, WaitForSingleObjectEx);
			MITIGATE_BUSY_WAITING(kernel32, WaitForMultipleObjectsEx);
		}
	}
}
