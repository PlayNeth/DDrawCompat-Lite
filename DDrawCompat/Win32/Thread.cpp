#include <cwchar>

#include <intrin.h>

#include <Windows.h>
#include <TlHelp32.h>

#include <Common/Hook.h>
#include <Common/Log.h>
#include <Config/Config.h>
#include <Dll/Dll.h>
#include <Win32/Thread.h>

// A machine of the time had one processor, but the game had it to itself: the sound was mixed in
// the kernel and the picture drawn by the card. Today the sound mixer, the display driver's
// user-mode threads, a recorder's capture and DDrawCompat's own presentation threads run inside
// the game's process, and with the whole process on one core they took it from the game and from
// each other (crackling sound, frames waiting). So each thread is pinned as it starts, not the
// process: one that starts in one of those modules is left on any core, every other (the game's
// own, and Windows' that call it back: winmm's timers and wave callbacks) runs on the CpuAffinity
// cores. A thread that starts somewhere not recognised is pinned.
//
// The game is still told of only those cores by GetProcessAffinityMask, as when the process was
// pinned; a SetProcessAffinityMask of its own moves its threads, not the helpers'.

namespace
{
	DWORD_PTR g_gameMask = 0;     // the game's threads' cores (0: CpuAffinity not applied)
	DWORD_PTR g_processMask = 0;  // the process's own
	bool g_pinning = false;       // set once, in DllMain

	const wchar_t* const g_helperModules[] = {
		L"d3d9.dll", L"d3d8.dll", L"d3d11.dll", L"dxgi.dll", L"d3d12.dll", L"d3d12core.dll", L"vulkan-1.dll",
		L"opengl32.dll", L"dsound.dll", L"mmdevapi.dll", L"audioses.dll", L"xaudio2_7.dll", L"xaudio2_9.dll",
		L"dinput8.dll", L"dinput.dll", L"wined3d.dll", L"winevulkan.dll", L"winepulse.drv", L"winealsa.drv"
	};

	// Display drivers' user-mode parts and recorders' capture hooks, by how their names begin.
	const wchar_t* const g_helperPrefixes[] = {
		L"nvd3dum", L"nvwgf2um", L"nvoglv", L"nvldumd", L"atiumd", L"aticfx", L"atidxx", L"amdxx", L"amdxc",
		L"atio", L"igdumd", L"igd10", L"igd12", L"ig9icd", L"ig7icd", L"graphics-hook"
	};

	const wchar_t* moduleName(HMODULE module, wchar_t (&path)[MAX_PATH])
	{
		const DWORD len = GetModuleFileNameW(module, path, MAX_PATH);
		if (0 == len || len >= MAX_PATH)
		{
			return nullptr;
		}
		const wchar_t* name = wcsrchr(path, L'\\');
		return name ? name + 1 : path;
	}

	// Whether the code at `address` is a helper's: DDrawCompat's own, or one of the modules above.
	bool isHelperCode(const void* address)
	{
		HMODULE module = Compat::getModuleHandleFromAddress(const_cast<void*>(address));
		if (!module)
		{
			return false;
		}
		if (module == Dll::g_currentModule)
		{
			return true;
		}

		wchar_t path[MAX_PATH];
		const wchar_t* name = moduleName(module, path);
		if (!name)
		{
			return false;
		}
		for (auto helper : g_helperModules)
		{
			if (0 == _wcsicmp(name, helper))
			{
				return true;
			}
		}
		for (auto prefix : g_helperPrefixes)
		{
			if (0 == _wcsnicmp(name, prefix, wcslen(prefix)))
			{
				return true;
			}
		}
		return false;
	}

	// Whether a call from `caller` is the game's: not a helper's, nor Windows' own (a system DLL
	// asking for itself, such as the thread pool sizing itself).
	bool isGameCallerUncached(const void* caller)
	{
		HMODULE module = Compat::getModuleHandleFromAddress(const_cast<void*>(caller));
		if (!module)
		{
			return true;  // code outside any module: the game's (unpacked or generated)
		}
		if (isHelperCode(caller))
		{
			return false;
		}

		static wchar_t windowsDir[MAX_PATH] = {};
		static UINT windowsDirLen = 0;
		if (0 == windowsDirLen)
		{
			windowsDirLen = GetSystemWindowsDirectoryW(windowsDir, MAX_PATH);
		}
		wchar_t path[MAX_PATH];
		return moduleName(module, path) && !(windowsDirLen && windowsDirLen < MAX_PATH &&
			0 == _wcsnicmp(path, windowsDir, windowsDirLen) && L'\\' == path[windowsDirLen]);
	}

	void pinThread(HANDLE thread)
	{
		using NtQueryInformationThreadFn = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);
		static const auto queryThread = reinterpret_cast<NtQueryInformationThreadFn>(
			GetProcAddress(GetModuleHandleW(L"ntdll"), "NtQueryInformationThread"));

		void* start = nullptr;
		const int threadQuerySetWin32StartAddress = 9;
		const bool isKnown = queryThread &&
			queryThread(thread, threadQuerySetWin32StartAddress, &start, sizeof(start), nullptr) >= 0 && start;
		const bool isHelper = isKnown && isHelperCode(start);
		if (!isHelper)
		{
			SetThreadAffinityMask(thread, g_gameMask);
		}
		LOG_VERBOSE << "CpuAffinity: thread " << GetThreadId(thread) << " starts at " << start
			<< (isHelper ? ": left on any core" : ": on the game's cores");
	}

	// Pins (or leaves free) every thread of the process but the current one.
	void pinOtherThreads()
	{
		HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
		if (INVALID_HANDLE_VALUE == snapshot)
		{
			return;
		}

		const DWORD processId = GetCurrentProcessId();
		const DWORD currentThreadId = GetCurrentThreadId();
		THREADENTRY32 te = {};
		te.dwSize = sizeof(te);
		for (BOOL more = Thread32First(snapshot, &te); more; more = Thread32Next(snapshot, &te))
		{
			if (te.th32OwnerProcessID == processId && te.th32ThreadID != currentThreadId)
			{
				HANDLE thread = OpenThread(THREAD_QUERY_INFORMATION | THREAD_SET_INFORMATION, FALSE, te.th32ThreadID);
				if (thread)
				{
					pinThread(thread);
					CloseHandle(thread);
				}
			}
		}
		CloseHandle(snapshot);
	}

	BOOL WINAPI getProcessAffinityMask(HANDLE hProcess, PDWORD_PTR lpProcessAffinityMask, PDWORD_PTR lpSystemAffinityMask)
	{
		void* caller = _ReturnAddress();
		const BOOL result = CALL_ORIG_FUNC(GetProcessAffinityMask)(hProcess, lpProcessAffinityMask, lpSystemAffinityMask);
		if (result && lpProcessAffinityMask && GetProcessId(hProcess) == GetCurrentProcessId() && Win32::Thread::isGameCaller(caller))
		{
			*lpProcessAffinityMask = g_gameMask;
		}
		return result;
	}

	BOOL WINAPI setProcessAffinityMask(HANDLE hProcess, DWORD_PTR dwProcessAffinityMask)
	{
		void* caller = _ReturnAddress();
		if (GetProcessId(hProcess) != GetCurrentProcessId() || !Win32::Thread::isGameCaller(caller))
		{
			return CALL_ORIG_FUNC(SetProcessAffinityMask)(hProcess, dwProcessAffinityMask);
		}

		// The game's own choice of cores, for its threads (a mask with a core the process may not
		// use is refused, as Windows refuses it).
		if (0 == dwProcessAffinityMask || (dwProcessAffinityMask & ~g_processMask))
		{
			SetLastError(ERROR_INVALID_PARAMETER);
			return FALSE;
		}
		g_gameMask = dwProcessAffinityMask;
		{
			// Named with its caller: the game itself, or a mod loaded into it.
			wchar_t path[MAX_PATH];
			HMODULE module = Compat::getModuleHandleFromAddress(caller);
			const wchar_t* name = module ? moduleName(module, path) : nullptr;
			LOG_ONCE("CpuAffinity: the game set its own cores: " << Compat::hex(dwProcessAffinityMask) << " (from "
				<< (name ? std::filesystem::path(name).u8string() : std::string("?")) << '+'
				<< Compat::hex(static_cast<DWORD>(static_cast<BYTE*>(caller) - reinterpret_cast<BYTE*>(module))) << ')');
		}

		pinOtherThreads();
		pinThread(GetCurrentThread());
		return TRUE;
	}
}

namespace Win32
{
	namespace Thread
	{
		bool applyCpuAffinity()
		{
			if (0 == Config::cpuAffinity)
			{
				return false;
			}

			DWORD_PTR processMask = 0;
			DWORD_PTR systemMask = 0;
			GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask);
			DWORD_PTR mask = Config::cpuAffinity & processMask;
			if (0 == mask)
			{
				mask = processMask & (~processMask + 1);
				unsigned long core = 0;
				_BitScanForward(&core, static_cast<unsigned long>(mask));
				Compat::Log() << "CpuAffinity: none of the configured cores can be used, using core " << core + 1;
			}
			if (mask == processMask)
			{
				LOG_VERBOSE << "CpuAffinity: all the process's cores (" << Compat::hex(mask) << "): nothing to pin";
				return false;
			}

			g_gameMask = mask;
			g_processMask = processMask;
			g_pinning = true;
			LOG_VERBOSE << "CPU affinity mask for the game's threads: " << Compat::hex(mask)
				<< " (process: " << Compat::hex(processMask) << ", system: " << Compat::hex(systemMask) << ')';

			// This thread (the game's, loading DDrawCompat), then the others there already are.
			pinThread(GetCurrentThread());
			pinOtherThreads();
			return true;
		}

		bool isGameCaller(const void* caller)
		{
			// Asked on every hooked call that translates for the game (cursor, messages): the answer is
			// kept per module, by its address range, so that a repeat costs no kernel call.
			struct Entry { ULONG_PTR begin; ULONG_PTR end; bool isGame; };
			static Entry cache[8] = {};
			static unsigned next = 0;
			static SRWLOCK lock = SRWLOCK_INIT;  // (user mode only when uncontended)
			const ULONG_PTR address = reinterpret_cast<ULONG_PTR>(caller);
			AcquireSRWLockShared(&lock);
			for (const auto& e : cache)
			{
				if (address - e.begin < e.end - e.begin)
				{
					const bool isGame = e.isGame;
					ReleaseSRWLockShared(&lock);
					return isGame;
				}
			}
			ReleaseSRWLockShared(&lock);

			const bool isGame = isGameCallerUncached(caller);
			HMODULE module = Compat::getModuleHandleFromAddress(const_cast<void*>(caller));
			if (module)
			{
				auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
				auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const BYTE*>(module) + dos->e_lfanew);
				AcquireSRWLockExclusive(&lock);
				Entry& e = cache[next++ % 8];
				e.begin = reinterpret_cast<ULONG_PTR>(module);
				e.end = e.begin + nt->OptionalHeader.SizeOfImage;
				e.isGame = isGame;
				ReleaseSRWLockExclusive(&lock);
			}
			return isGame;
		}

		void pinNewThread()
		{
			if (g_pinning)
			{
				pinThread(GetCurrentThread());
			}
		}

		void installHooks()
		{
			if (g_pinning)
			{
				HOOK_FUNCTION(kernel32, GetProcessAffinityMask, getProcessAffinityMask);
				HOOK_FUNCTION(kernel32, SetProcessAffinityMask, setProcessAffinityMask);
			}
		}
	}
}
