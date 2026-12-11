#pragma once

namespace Win32
{
	namespace Thread
	{
		// CpuAffinity: the game's threads are pinned to the configured cores; the threads of the
		// sound, Direct3D, the display driver, recorders and DDrawCompat itself are left on any.
		// Returns whether threads are pinned (then pinNewThread is to be called for each new one).
		bool applyCpuAffinity();
		void pinNewThread();
		void installHooks();

		// Whether a call from `caller` is the game's: its exe's, a DLL's in its folder, or code outside any
		// module; not Windows' own, nor the sound's, the graphics', the driver's or DDrawCompat's.
		bool isGameCaller(const void* caller);
	}
}
