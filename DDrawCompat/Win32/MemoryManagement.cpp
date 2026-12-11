#include <Windows.h>
#include <TlHelp32.h>

#include <Common/Hook.h>
#include <Common/Path.h>
#include <Common/Log.h>
#include <Config/Config.h>
#include <Dll/Dll.h>
#include <Win32/MemoryManagement.h>

namespace
{
	// HeapZero: memory from the game's HeapAlloc calls comes zeroed, as fresh heap memory did on
	// Windows 9x, where the games were tested. Today's heap hands back blocks other code freed
	// with their old contents, and games that read before they write crash on it (NFS Porsche
	// Unleashed, Daytona USA Deluxe). Only the game's own calls: its exe's and the DLLs' in its
	// folder (the system's, the driver's and DDrawCompat's own allocations are left alone).
	LPVOID WINAPI heapAlloc(HANDLE hHeap, DWORD dwFlags, SIZE_T dwBytes)
	{
		return HeapAlloc(hHeap, dwFlags | HEAP_ZERO_MEMORY, dwBytes);
	}

	void hookGameHeapAlloc()
	{
		const auto gameDir = Compat::getModulePath(nullptr).parent_path();
		HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
		if (INVALID_HANDLE_VALUE == snapshot)
		{
			Compat::hookIatFunction(GetModuleHandle(nullptr), "HeapAlloc", heapAlloc);
			return;
		}
		MODULEENTRY32W me = {};
		me.dwSize = sizeof(me);
		for (BOOL more = Module32FirstW(snapshot, &me); more; more = Module32NextW(snapshot, &me))
		{
			const std::filesystem::path path(me.szExePath);
			if (me.hModule != Dll::g_currentModule && Compat::isEqual(path.parent_path(), gameDir))
			{
				Compat::hookIatFunction(me.hModule, "HeapAlloc", heapAlloc);
			}
		}
		CloseHandle(snapshot);
	}

	void limitTo2Gb(SIZE_T& mem);

	template <typename T>
	void overridePhysicalMemory(T& total, T& avail)
	{
		if (0 != Config::systemMemory)
		{
			const T size = static_cast<T>(Config::systemMemory) * 1024 * 1024;
			total = size;
			if (avail > size)
			{
				avail = size;
			}
		}
	}

	void WINAPI globalMemoryStatus(LPMEMORYSTATUS lpBuffer)
	{
		LOG_FUNC("GlobalMemoryStatus", lpBuffer);
		CALL_ORIG_FUNC(GlobalMemoryStatus)(lpBuffer);
		overridePhysicalMemory(lpBuffer->dwTotalPhys, lpBuffer->dwAvailPhys);
		if (0 != Config::systemMemory && lpBuffer->dwTotalPhys)
		{
			lpBuffer->dwMemoryLoad = static_cast<DWORD>(
				100 - static_cast<ULONGLONG>(lpBuffer->dwAvailPhys) * 100 / lpBuffer->dwTotalPhys);
		}
		limitTo2Gb(lpBuffer->dwTotalPhys);
		limitTo2Gb(lpBuffer->dwAvailPhys);
		limitTo2Gb(lpBuffer->dwTotalPageFile);
		limitTo2Gb(lpBuffer->dwAvailPageFile);
		limitTo2Gb(lpBuffer->dwTotalVirtual);
		limitTo2Gb(lpBuffer->dwAvailVirtual);
	}

	BOOL WINAPI globalMemoryStatusEx(LPMEMORYSTATUSEX lpBuffer)
	{
		LOG_FUNC("GlobalMemoryStatusEx", lpBuffer);
		BOOL result = CALL_ORIG_FUNC(GlobalMemoryStatusEx)(lpBuffer);
		if (result)
		{
			overridePhysicalMemory(lpBuffer->ullTotalPhys, lpBuffer->ullAvailPhys);
			if (0 != Config::systemMemory && lpBuffer->ullTotalPhys)
			{
				lpBuffer->dwMemoryLoad = static_cast<DWORD>(
					100 - lpBuffer->ullAvailPhys * 100 / lpBuffer->ullTotalPhys);
			}
		}
		return LOG_RESULT(result);
	}

	void limitTo2Gb(SIZE_T& mem)
	{
		if (mem > INT_MAX)
		{
			mem = INT_MAX;
		}
	}
}

namespace Win32
{
	namespace MemoryManagement
	{
		void installHooks()
		{
			HOOK_FUNCTION(kernel32, GlobalMemoryStatus, globalMemoryStatus);
			if (0 != Config::systemMemory)
			{
				HOOK_FUNCTION(kernel32, GlobalMemoryStatusEx, globalMemoryStatusEx);
			}
			if (Config::heapZero)
			{
				hookGameHeapAlloc();
			}
		}
	}
}
