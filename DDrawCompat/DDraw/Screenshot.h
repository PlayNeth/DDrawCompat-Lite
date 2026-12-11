#pragma once

#include <ddraw.h>

#include <Common/CompatWeakPtr.h>

namespace DDraw
{
	namespace Screenshot
	{
		// ScreenshotKey: when the key is pressed, saves next to the game's exe what the game drew (its
		// primary surface, in its own mode) and, in fullscreen, what is shown (the real back buffer, as
		// presented: scaled, with the FPS overlay), as DDrawCompat-NNN-game.bmp and -shown.bmp.
		// Called from the presentation, with the DirectDraw lock held.
		void onPresent(CompatWeakPtr<IDirectDrawSurface7> game, CompatWeakPtr<IDirectDrawSurface7> shown);
	}
}
