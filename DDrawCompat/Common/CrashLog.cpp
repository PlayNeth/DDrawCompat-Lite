#include <cstddef>
#include <cstdio>
#include <cstring>
#include <utility>

#include <intrin.h>

#include <Windows.h>
#include <winternl.h>

#include <Common/CrashLog.h>
#include <Common/Hook.h>
#include <Common/Log.h>
#include <Dll/Dll.h>

// The crash log (ported from dd2d9). The modules are taken from the loader's own list once per
// stack logged and looked up by address in it: a stack has up to a megabyte of values. In the
// crash handler the loader lock is only tried: a thread that crashed holding it (or another one
// holding it) would hang the handler; the list is then read without it, as it is at that moment,
// each part only if it can be read, so the crash log can't fault in place of the game. Nothing
// here allocates: a crash may come with the heap damaged. (snprintf, not sprintf_s: a line too
// long for its buffer is cut, not the process ended.)

namespace
{
	struct StackModule
	{
		ULONG_PTR base;
		ULONG_PTR headersEnd;
		ULONG_PTR end;
		ULONG_PTR code[8][2];  // its executable sections (start, end)
		int codeRanges;        // -1: more than 8, its headers read again as needed
		char name[48];
	};

	const int MAX_MODULES = 512;
	StackModule g_modules[MAX_MODULES];
	int g_moduleCount = 0;
	SRWLOCK g_modulesLock = SRWLOCK_INIT;  // g_modules, for the whole of one stack's logging

	using LdrLockLoaderLockFn = LONG(NTAPI*)(ULONG, ULONG*, ULONG_PTR*);
	using LdrUnlockLoaderLockFn = LONG(NTAPI*)(ULONG, ULONG_PTR);
	LdrLockLoaderLockFn g_ldrLockLoaderLock = nullptr;
	LdrUnlockLoaderLockFn g_ldrUnlockLoaderLock = nullptr;

	// Whether `size` bytes at `p` can be read, asked of the memory manager.
	bool isReadable(const void* p, SIZE_T size)
	{
		const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
			PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
		auto addr = reinterpret_cast<ULONG_PTR>(p);
		while (0 != size)
		{
			MEMORY_BASIC_INFORMATION mbi = {};
			if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) || MEM_COMMIT != mbi.State ||
				(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mbi.Protect & readable))
			{
				return false;
			}
			const ULONG_PTR end = reinterpret_cast<ULONG_PTR>(mbi.BaseAddress) + mbi.RegionSize;
			if (end <= addr)
			{
				return false;
			}
			if (end - addr >= size)
			{
				return true;
			}
			size -= end - addr;
			addr = end;
		}
		return true;
	}

	// A module's NT headers, its section table readable too (`check`: each part only if readable).
	const IMAGE_NT_HEADERS* getNtHeaders(const BYTE* base, bool check)
	{
		auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
		if (check && !isReadable(dos, sizeof(*dos)))
		{
			return nullptr;
		}
		if (IMAGE_DOS_SIGNATURE != dos->e_magic || dos->e_lfanew <= 0 || dos->e_lfanew > 0x10000)
		{
			return nullptr;
		}
		auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
		if (check && !isReadable(nt, sizeof(*nt)))
		{
			return nullptr;
		}
		if (IMAGE_NT_SIGNATURE != nt->Signature)
		{
			return nullptr;
		}
		if (check && !isReadable(IMAGE_FIRST_SECTION(nt), nt->FileHeader.NumberOfSections * sizeof(IMAGE_SECTION_HEADER)))
		{
			return nullptr;
		}
		return nt;
	}

	void addModule(const BYTE* base, const UNICODE_STRING& path, bool check)
	{
		const IMAGE_NT_HEADERS* nt = getNtHeaders(base, check);
		if (!nt)
		{
			return;
		}

		StackModule& m = g_modules[g_moduleCount];
		m.base = reinterpret_cast<ULONG_PTR>(base);
		m.headersEnd = m.base + nt->OptionalHeader.SizeOfHeaders;
		m.end = m.base + nt->OptionalHeader.SizeOfImage;
		m.codeRanges = 0;
		const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
		for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
		{
			if (!(section->Characteristics & IMAGE_SCN_MEM_EXECUTE))
			{
				continue;
			}
			if (8 == m.codeRanges)
			{
				m.codeRanges = -1;
				break;
			}
			m.code[m.codeRanges][0] = m.base + section->VirtualAddress;
			m.code[m.codeRanges][1] = m.base + section->VirtualAddress + section->Misc.VirtualSize;
			++m.codeRanges;
		}

		// Its file name, without the folder.
		const int chars = path.Buffer && (!check || isReadable(path.Buffer, path.Length)) ? path.Length / 2 : 0;
		int start = chars;
		while (start > 0 && L'\\' != path.Buffer[start - 1] && L'/' != path.Buffer[start - 1])
		{
			--start;
		}
		const int converted = chars > start ? WideCharToMultiByte(CP_ACP, 0, path.Buffer + start, chars - start,
			m.name, sizeof(m.name) - 1, nullptr, nullptr) : 0;
		int len = converted > 0 ? converted : 0;
		if (0 == len)
		{
			// (A name too long for it, or not in the code page: its first characters, plainly.)
			for (int i = start; i < chars && len < static_cast<int>(sizeof(m.name)) - 1; ++i)
			{
				m.name[len++] = path.Buffer[i] < 0x80 ? static_cast<char>(path.Buffer[i]) : '?';
			}
		}
		m.name[len] = 0;
		if (0 == len)
		{
			snprintf(m.name, sizeof(m.name), "%p", static_cast<const void*>(base));
		}
		++g_moduleCount;
	}

	// The loaded modules, sorted by address. `tryLock`: in the crash handler (see above).
	void takeModules(bool tryLock)
	{
		ULONG disposition = 0;
		ULONG_PTR cookie = 0;
		const bool isLocked = g_ldrLockLoaderLock &&
			g_ldrLockLoaderLock(tryLock ? 2 : 0, &disposition, &cookie) >= 0 && 1 == disposition;
		const bool check = !isLocked;

		g_moduleCount = 0;
		const PEB* peb = NtCurrentTeb()->ProcessEnvironmentBlock;
		const LIST_ENTRY* head = peb && peb->Ldr ? &peb->Ldr->InMemoryOrderModuleList : nullptr;
		if (head && check && !isReadable(head, sizeof(*head)))
		{
			head = nullptr;
		}
		// (Bounded: unlocked, a list changing meanwhile could loop.)
		int steps = 0;
		for (const LIST_ENTRY* entry = head ? head->Flink : nullptr;
			entry && entry != head && g_moduleCount < MAX_MODULES && steps < 4 * MAX_MODULES;
			entry = entry->Flink, ++steps)
		{
			auto data = reinterpret_cast<const LDR_DATA_TABLE_ENTRY*>(
				reinterpret_cast<const BYTE*>(entry) - offsetof(LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks));
			if (check && !isReadable(data, sizeof(*data)))
			{
				break;
			}
			if (data->DllBase)
			{
				addModule(static_cast<const BYTE*>(data->DllBase), data->FullDllName, check);
			}
		}
		if (isLocked)
		{
			g_ldrUnlockLoaderLock(0, cookie);
		}

		for (int i = 1; i < g_moduleCount; ++i)
		{
			for (int j = i; j > 0 && g_modules[j - 1].base > g_modules[j].base; --j)
			{
				std::swap(g_modules[j], g_modules[j - 1]);
			}
		}
	}

	// The module whose image (past its headers) holds `addr`.
	const StackModule* findModule(ULONG_PTR addr)
	{
		int lo = 0;
		int hi = g_moduleCount - 1;
		int found = -1;
		while (lo <= hi)
		{
			const int mid = (lo + hi) / 2;
			if (g_modules[mid].base <= addr)
			{
				found = mid;
				lo = mid + 1;
			}
			else
			{
				hi = mid - 1;
			}
		}
		if (found < 0)
		{
			return nullptr;
		}
		const StackModule& m = g_modules[found];
		return addr >= m.headersEnd && addr < m.end ? &m : nullptr;
	}

	// Whether `addr`, in `m`, looks like a return address: in an executable section, right after a
	// call instruction (E8 rel32, or FF /2 in its register, [reg], disp8, disp32 and SIB forms).
	// Old values on a stack (text, offsets into data) fail it.
	bool looksReturned(const StackModule& m, ULONG_PTR addr)
	{
		bool isCode = false;
		if (m.codeRanges >= 0)
		{
			for (int i = 0; i < m.codeRanges && !isCode; ++i)
			{
				isCode = addr >= m.code[i][0] + 8 && addr < m.code[i][1];
			}
		}
		else if (const IMAGE_NT_HEADERS* nt = getNtHeaders(reinterpret_cast<const BYTE*>(m.base), true))
		{
			// (Read again, after the snapshot: the module may have been unloaded since.)
			const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
			for (WORD i = 0; i < nt->FileHeader.NumberOfSections && !isCode; ++i, ++section)
			{
				isCode = (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) &&
					addr >= m.base + section->VirtualAddress + 8 &&
					addr < m.base + section->VirtualAddress + section->Misc.VirtualSize;
			}
		}
		if (!isCode)
		{
			return false;
		}

		auto p = reinterpret_cast<const BYTE*>(addr);
		if (0xE8 == p[-5])
		{
			return true;
		}
		for (int len = 2; len <= 7; ++len)
		{
			if (0xFF == p[-len] && 2 == ((p[-len + 1] >> 3) & 7))
			{
				return true;
			}
		}
		return false;
	}

	// The module `value` (read off a stack once: it may change under a second read) returns
	// into, if it looks like a return address.
	const StackModule* getReturnModule(ULONG_PTR value)
	{
		const StackModule* m = findModule(value);
		return m && looksReturned(*m, value) ? m : nullptr;
	}

	// Appends "module+0x1234" (or the bare address), with ", " before all but the first, and
	// `suffix`. False when the line is full.
	bool append(char* line, size_t size, size_t& used, int& count, const StackModule* m, ULONG_PTR addr,
		const char* suffix = "")
	{
		const int written = m
			? snprintf(line + used, size - used, "%s%s+0x%lx%s", count ? ", " : "", m->name,
				static_cast<unsigned long>(addr - m->base), suffix)
			: snprintf(line + used, size - used, "%s%p%s", count ? ", " : "", reinterpret_cast<void*>(addr), suffix);
		if (written < 0 || static_cast<size_t>(written) >= size - used)
		{
			line[used] = 0;
			return false;
		}
		used += written;
		++count;
		return true;
	}

	const char* fromEsp(char* out, size_t size, const ULONG_PTR* p, ULONG_PTR esp)
	{
		const ULONG_PTR addr = reinterpret_cast<ULONG_PTR>(p);
		snprintf(out, size, " @esp%c0x%lx", addr < esp ? '-' : '+',
			static_cast<unsigned long>(addr < esp ? esp - addr : addr - esp));
		return out;
	}

	// The stack holding `sp`, [low, top): the thread's own by its limits when `sp` is in it, else
	// the committed region around `sp`. False when `sp` is in neither.
	bool getStackAround(const ULONG_PTR* sp, const ULONG_PTR*& low, const ULONG_PTR*& top)
	{
		auto tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
		low = static_cast<const ULONG_PTR*>(tib->StackLimit);
		top = static_cast<const ULONG_PTR*>(tib->StackBase);
		if (sp >= low && sp < top)
		{
			return true;
		}
		MEMORY_BASIC_INFORMATION mbi = {};
		if (!VirtualQuery(sp, &mbi, sizeof(mbi)) || MEM_COMMIT != mbi.State)
		{
			return false;
		}
		low = static_cast<const ULONG_PTR*>(mbi.BaseAddress);
		top = reinterpret_cast<const ULONG_PTR*>(static_cast<const char*>(mbi.BaseAddress) + mbi.RegionSize);
		return true;
	}

	// The game's exe or DDrawCompat.
	bool isOwnModule(const StackModule* m)
	{
		return m && (m->base == reinterpret_cast<ULONG_PTR>(GetModuleHandle(nullptr)) ||
			m == findModule(reinterpret_cast<ULONG_PTR>(&isOwnModule)));
	}

	// Logs the return addresses from `sp` up, innermost first: up to 24, those of `skip` left out,
	// and an address again right after itself (a loop's) only once. `isAmd`, when given, is set if
	// AMD's hook DLL is among them. Returns whether one of the game's or DDrawCompat's is.
	bool logReturns(const ULONG_PTR* sp, const char* label, const StackModule* skip, bool* isAmd)
	{
		const ULONG_PTR* low = nullptr;
		const ULONG_PTR* top = nullptr;
		if (!getStackAround(sp, low, top))
		{
			Compat::Log() << "  " << label << ": none (the stack pointer is in no stack)";
			return false;
		}

		char line[24 * 64];
		size_t used = 0;
		int count = 0;
		bool isOwn = false;
		ULONG_PTR last = 0;
		for (const ULONG_PTR* p = sp; p < top && count < 24; ++p)
		{
			const ULONG_PTR value = *p;
			const StackModule* m = getReturnModule(value);
			if (!m || m == skip || value == last)
			{
				continue;
			}
			last = value;
			if (!append(line, sizeof(line), used, count, m, value))
			{
				break;
			}
			isOwn = isOwn || isOwnModule(m);
			if (isAmd && 0 == _stricmp(m->name, "amdihk32.dll"))
			{
				*isAmd = true;
			}
		}
		Compat::Log() << "  " << label << ": " << (count ? line : "none");
		return isOwn;
	}

	// `handler`: the crash handler's own frames begin below it.
	void logCrashStack(const EXCEPTION_RECORD* er, const CONTEXT* c, const ULONG_PTR* handler)
	{
		char text[400];
		snprintf(text, sizeof(text), "  registers: eip %08lx esp %08lx ebp %08lx eax %08lx ebx %08lx ecx %08lx edx %08lx esi %08lx edi %08lx",
			c->Eip, c->Esp, c->Ebp, c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi);
		Compat::Log() << text;

		auto sp = reinterpret_cast<const ULONG_PTR*>(c->Esp);
		const StackModule* faulted = findModule(reinterpret_cast<ULONG_PTR>(er->ExceptionAddress));
		bool isAmd = faulted && 0 == _stricmp(faulted->name, "amdihk32.dll");
		const bool isOwn = logReturns(sp, "stack (return addresses, innermost first)", nullptr, &isAmd);

		// A crash in another module (a driver's) whose own calls filled that line before any of
		// the game's or DDrawCompat's: what called into it, past them. The module is the faulting
		// address's, or for a jump to nowhere, the innermost one on the stack.
		const ULONG_PTR* low = nullptr;
		const ULONG_PTR* top = nullptr;
		const bool isInStack = getStackAround(sp, low, top);
		const StackModule* crashed = faulted;
		for (const ULONG_PTR* p = sp; !crashed && isInStack && p < top && p < sp + 512; ++p)
		{
			crashed = getReturnModule(*p);
		}
		if (!isOwn && crashed && !isOwnModule(crashed))
		{
			char label[96];
			snprintf(label, sizeof(label), "stack outside %s (return addresses, innermost first)", crashed->name);
			logReturns(sp, label, crashed, &isAmd);
		}

		// The thread's whole stack by its own limits, not ESP's (after a return through a broken
		// stack, ESP is anywhere): the calls into the game and DDrawCompat found on it, outermost
		// first, each with its place from ESP. The live chain, then older leftovers, down to this
		// handler's own frames (below `handler`: they change as they are read).
		auto tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
		auto base = static_cast<const ULONG_PTR*>(tib->StackBase);
		auto limit = static_cast<const ULONG_PTR*>(tib->StackLimit);
		snprintf(text, sizeof(text), "  thread stack %p-%p", static_cast<const void*>(limit), static_cast<const void*>(base));
		Compat::Log() << text;

		char line[16 * 80];
		char where[24];
		size_t used = 0;
		int count = 0;
		int lines = 0;
		for (const ULONG_PTR* p = base - 1; p >= limit && p > handler && lines < 8; --p)
		{
			const ULONG_PTR value = *p;
			const StackModule* m = getReturnModule(value);
			if (!isOwnModule(m))
			{
				continue;
			}
			if (!append(line, sizeof(line), used, count, m, value, fromEsp(where, sizeof(where), p, c->Esp)))
			{
				break;
			}
			if (16 == count)
			{
				Compat::Log() << "  whole stack, the game's and DDrawCompat's, outermost first (" << ++lines << "): " << line;
				used = 0;
				count = 0;
			}
		}
		if (0 != count)
		{
			Compat::Log() << "  whole stack, the game's and DDrawCompat's, outermost first (" << ++lines << "): " << line;
		}

		// The exception handler chain (FS:[0]), from the crash's own (those of this handler's
		// frames, below `handler`, left out). A record below ESP would be stale.
		used = 0;
		count = 0;
		auto rec = static_cast<const EXCEPTION_REGISTRATION_RECORD*>(tib->ExceptionList);
		for (int i = 0; i < 64 && rec && reinterpret_cast<const ULONG_PTR*>(rec) < handler &&
			reinterpret_cast<const ULONG_PTR*>(rec) >= limit; ++i)
		{
			rec = rec->Next;
		}
		for (int i = 0; i < 12 && rec && reinterpret_cast<ULONG_PTR>(rec) != ~ULONG_PTR(0); ++i)
		{
			auto r = reinterpret_cast<const ULONG_PTR*>(rec);
			if (r < limit || r + 2 > base)
			{
				append(line, sizeof(line), used, count, nullptr, reinterpret_cast<ULONG_PTR>(rec), " (off the stack)");
				break;
			}
			const ULONG_PTR handler = reinterpret_cast<ULONG_PTR>(rec->Handler);
			if (!append(line, sizeof(line), used, count, findModule(handler), handler, fromEsp(where, sizeof(where), r, c->Esp)))
			{
				break;
			}
			rec = rec->Next;
		}
		Compat::Log() << "  exception handlers, innermost first: " << (count ? line : "none");

		if (isAmd)
		{
			Compat::Log() << "  AMD's hook DLL (amdihk32.dll, from Radeon Software) is in this crash: "
				"update the graphics driver";
		}
	}

	LONG CALLBACK crashLogger(EXCEPTION_POINTERS* ep)
	{
		const DWORD code = ep->ExceptionRecord->ExceptionCode;
		const char* what = nullptr;
		switch (code)
		{
		case EXCEPTION_ACCESS_VIOLATION: what = "access violation"; break;
		case EXCEPTION_IN_PAGE_ERROR: what = "in-page error"; break;
		case EXCEPTION_ILLEGAL_INSTRUCTION: what = "illegal instruction"; break;
		case EXCEPTION_PRIV_INSTRUCTION: what = "privileged instruction"; break;
		case EXCEPTION_INT_DIVIDE_BY_ZERO: what = "integer division by zero"; break;
		case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: what = "array bounds exceeded"; break;
		// Visual C++'s throw: a game's own error handling, usually caught. Counted apart, so a game
		// that throws them routinely can't use up the crashes' log lines.
		case 0xE06D7363: what = "C++ exception"; break;
		default: return EXCEPTION_CONTINUE_SEARCH;  // not a crash (or no stack left to log a stack overflow with)
		}

		// DDrawCompat's own throws (a resource the driver refused, as on every startup) are caught by
		// DDrawCompat: not logged, and not counted against the game's. The throw's type information
		// (the third parameter) lies in the throwing module.
		if (0xE06D7363 == code && ep->ExceptionRecord->NumberParameters >= 3 &&
			Compat::getModuleHandleFromAddress(reinterpret_cast<void*>(ep->ExceptionRecord->ExceptionInformation[2])) ==
				Dll::g_currentModule)
		{
			return EXCEPTION_CONTINUE_SEARCH;
		}

		// The same exception seen again (the handlers run once more for an unhandled one under
		// Wine): logged once. At most 5 of each kind.
		static const void* lastAddress = nullptr;
		static ULONG_PTR lastData = 0;
		const ULONG_PTR data = ep->ExceptionRecord->NumberParameters >= 2 ? ep->ExceptionRecord->ExceptionInformation[1] : 0;
		if (0xE06D7363 != code && ep->ExceptionRecord->ExceptionAddress == lastAddress && data == lastData)
		{
			return EXCEPTION_CONTINUE_SEARCH;
		}
		lastAddress = ep->ExceptionRecord->ExceptionAddress;
		lastData = data;
		static LONG crashes = 0;
		static LONG throws = 0;
		if (InterlockedIncrement(0xE06D7363 == code ? &throws : &crashes) > 5)
		{
			return EXCEPTION_CONTINUE_SEARCH;
		}

		// Only tried: a crash while a stack is being logged gets its first line alone, not a hang.
		const bool hasModules = TryAcquireSRWLockExclusive(&g_modulesLock);
		if (hasModules)
		{
			takeModules(true);
		}

		char at[96];
		const ULONG_PTR fault = reinterpret_cast<ULONG_PTR>(ep->ExceptionRecord->ExceptionAddress);
		const StackModule* m = hasModules ? findModule(fault) : nullptr;
		if (m)
		{
			snprintf(at, sizeof(at), "%s+0x%lx", m->name, static_cast<unsigned long>(fault - m->base));
		}
		else
		{
			snprintf(at, sizeof(at), "%p", reinterpret_cast<void*>(fault));
		}
		char detail[64] = "";
		if (EXCEPTION_ACCESS_VIOLATION == code && ep->ExceptionRecord->NumberParameters >= 2)
		{
			const ULONG_PTR kind = ep->ExceptionRecord->ExceptionInformation[0];
			snprintf(detail, sizeof(detail), " %s 0x%08lx", 0 == kind ? "reading" : 8 == kind ? "executing" : "writing",
				static_cast<unsigned long>(ep->ExceptionRecord->ExceptionInformation[1]));
		}
		char text[256];
		snprintf(text, sizeof(text), "Exception 0x%08lx (%s%s) at %s - if the game crashed now, this is where", code, what, detail, at);
		Compat::Log() << text;

		if (hasModules)
		{
			if (0xE06D7363 == code)
			{
				logReturns(reinterpret_cast<const ULONG_PTR*>(ep->ContextRecord->Esp),
					"stack (return addresses, innermost first)", nullptr, nullptr);
			}
			else
			{
				logCrashStack(ep->ExceptionRecord, ep->ContextRecord,
					static_cast<const ULONG_PTR*>(_AddressOfReturnAddress()));
			}
			ReleaseSRWLockExclusive(&g_modulesLock);
		}
		return EXCEPTION_CONTINUE_SEARCH;
	}

	// "<call> from module+0x1234", then the calls that led there: the modules taken once for both.
	void logExit(const char* call, const void* caller, const void* frame)
	{
		AcquireSRWLockExclusive(&g_modulesLock);
		takeModules(false);
		char text[160];
		const StackModule* m = findModule(reinterpret_cast<ULONG_PTR>(caller));
		if (m)
		{
			snprintf(text, sizeof(text), "%s from %s+0x%lx", call, m->name,
				static_cast<unsigned long>(reinterpret_cast<ULONG_PTR>(caller) - m->base));
		}
		else
		{
			snprintf(text, sizeof(text), "%s from %p", call, caller);
		}
		Compat::Log() << text;
		logReturns(static_cast<const ULONG_PTR*>(frame), "stack (return addresses, innermost first)", nullptr, nullptr);
		ReleaseSRWLockExclusive(&g_modulesLock);
	}

	__declspec(noreturn) void WINAPI exitProcess(UINT uExitCode)
	{
		char call[32];
		snprintf(call, sizeof(call), "ExitProcess(0x%x)", uExitCode);
		logExit(call, _ReturnAddress(), _AddressOfReturnAddress());
		CALL_ORIG_FUNC(ExitProcess)(uExitCode);
	}

	BOOL WINAPI terminateProcess(HANDLE hProcess, UINT uExitCode)
	{
		if (GetProcessId(hProcess) == GetCurrentProcessId())
		{
			char call[48];
			snprintf(call, sizeof(call), "TerminateProcess(this process, 0x%x)", uExitCode);
			logExit(call, _ReturnAddress(), _AddressOfReturnAddress());
		}
		return CALL_ORIG_FUNC(TerminateProcess)(hProcess, uExitCode);
	}
}

namespace Compat
{
	namespace CrashLog
	{
		void installHooks()
		{
			if (!Compat::Log::isEnabled())
			{
				return;
			}

			HMODULE ntdll = GetModuleHandleW(L"ntdll");
			g_ldrLockLoaderLock = reinterpret_cast<LdrLockLoaderLockFn>(GetProcAddress(ntdll, "LdrLockLoaderLock"));
			g_ldrUnlockLoaderLock = reinterpret_cast<LdrUnlockLoaderLockFn>(GetProcAddress(ntdll, "LdrUnlockLoaderLock"));
			if (!g_ldrLockLoaderLock || !g_ldrUnlockLoaderLock)
			{
				g_ldrLockLoaderLock = nullptr;
				g_ldrUnlockLoaderLock = nullptr;
			}

			AddVectoredExceptionHandler(0, crashLogger);  // 0: after the handlers registered first
			HOOK_FUNCTION(kernel32, ExitProcess, exitProcess);
			HOOK_FUNCTION(kernel32, TerminateProcess, terminateProcess);
		}
	}
}
