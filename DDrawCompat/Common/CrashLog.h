#pragma once

namespace Compat
{
	namespace CrashLog
	{
		// With logging on: crashes logged with the faulting module, the registers and the stack,
		// and ExitProcess/TerminateProcess with who called them.
		void installHooks();
	}
}
