#include <cstdio>
#include <string>
#include <vector>

#include <Windows.h>

#include <Common/CompatPtr.h>
#include <Common/Log.h>
#include <Common/Path.h>
#include <Config/Config.h>
#include <DDraw/Screenshot.h>
#include <Gdi/Palette.h>

namespace
{
	// A channel of a pixel format by its mask: where it starts and how many bits it has.
	struct Channel
	{
		DWORD mask;
		unsigned shift;
		unsigned bits;

		explicit Channel(DWORD m) : mask(m), shift(0), bits(0)
		{
			if (0 == m)
			{
				return;
			}
			while (!(m & 1)) { m >>= 1; ++shift; }
			while (m & 1) { m >>= 1; ++bits; }
		}

		BYTE get(DWORD pixel) const
		{
			if (0 == bits)
			{
				return 0;
			}
			const DWORD v = (pixel & mask) >> shift;
			return static_cast<BYTE>(bits >= 8 ? v >> (bits - 8) : (v << (8 - bits)) | (v >> (2 * bits > 8 ? 2 * bits - 8 : 0)));
		}
	};

	// Saves a surface as a 24-bit BMP. Returns whether it was written.
	bool save(CompatWeakPtr<IDirectDrawSurface7> surface, const std::filesystem::path& path)
	{
		DDSURFACEDESC2 desc = {};
		desc.dwSize = sizeof(desc);
		if (FAILED(surface->Lock(surface, nullptr, &desc, DDLOCK_READONLY | DDLOCK_WAIT, nullptr)))
		{
			return false;
		}

		const UINT width = desc.dwWidth;
		const UINT height = desc.dwHeight;
		const auto& pf = desc.ddpfPixelFormat;
		const UINT bpp = pf.dwRGBBitCount;
		const UINT rowSize = (width * 3 + 3) & ~3u;
		std::vector<BYTE> pixels(static_cast<size_t>(rowSize) * height);

		std::vector<PALETTEENTRY> palette;
		if (pf.dwFlags & DDPF_PALETTEINDEXED8)
		{
			palette = Gdi::Palette::getHardwarePalette();
		}
		const Channel red(pf.dwRBitMask), green(pf.dwGBitMask), blue(pf.dwBBitMask);

		const bool isSupported = (8 == bpp && palette.size() >= 256) || 16 == bpp || 24 == bpp || 32 == bpp;
		for (UINT y = 0; isSupported && y < height; ++y)
		{
			const BYTE* src = static_cast<const BYTE*>(desc.lpSurface) + static_cast<size_t>(y) * desc.lPitch;
			BYTE* dst = pixels.data() + static_cast<size_t>(height - 1 - y) * rowSize;  // (BMP rows go bottom up)
			for (UINT x = 0; x < width; ++x, dst += 3)
			{
				if (8 == bpp)
				{
					const PALETTEENTRY& e = palette[src[x]];
					dst[0] = e.peBlue;
					dst[1] = e.peGreen;
					dst[2] = e.peRed;
					continue;
				}

				DWORD pixel = 0;
				memcpy(&pixel, src + x * (bpp / 8), bpp / 8);
				dst[0] = blue.get(pixel);
				dst[1] = green.get(pixel);
				dst[2] = red.get(pixel);
			}
		}
		surface->Unlock(surface, nullptr);
		if (!isSupported)
		{
			return false;
		}

		BITMAPFILEHEADER fh = {};
		BITMAPINFOHEADER ih = {};
		ih.biSize = sizeof(ih);
		ih.biWidth = width;
		ih.biHeight = height;
		ih.biPlanes = 1;
		ih.biBitCount = 24;
		ih.biCompression = BI_RGB;
		ih.biSizeImage = static_cast<DWORD>(pixels.size());
		fh.bfType = 0x4D42;  // "BM"
		fh.bfOffBits = sizeof(fh) + sizeof(ih);
		fh.bfSize = fh.bfOffBits + ih.biSizeImage;

		FILE* f = nullptr;
		if (0 != _wfopen_s(&f, path.c_str(), L"wb") || !f)
		{
			return false;
		}
		const bool isWritten = 1 == fwrite(&fh, sizeof(fh), 1, f) && 1 == fwrite(&ih, sizeof(ih), 1, f) &&
			pixels.size() == fwrite(pixels.data(), 1, pixels.size(), f);
		fclose(f);
		return isWritten;
	}
}

namespace DDraw
{
	namespace Screenshot
	{
		void onPresent(CompatWeakPtr<IDirectDrawSurface7> game, CompatWeakPtr<IDirectDrawSurface7> shown)
		{
			if (0 == Config::screenshotKey)
			{
				return;
			}

			// On the key's press, not while it's held.
			static bool wasDown = false;
			const bool isDown = 0 != (GetAsyncKeyState(Config::screenshotKey) & 0x8000);
			const bool isPressed = isDown && !wasDown;
			wasDown = isDown;
			if (!isPressed)
			{
				return;
			}

			// The first free number, so earlier screenshots are kept.
			const auto dir = Compat::getModulePath(nullptr).parent_path();
			static unsigned next = 1;
			std::filesystem::path gamePath;
			std::filesystem::path shownPath;
			for (; next < 10000; ++next)
			{
				wchar_t name[48];
				swprintf(name, 48, L"DDrawCompat-%03u-game.bmp", next);
				gamePath = dir / name;
				swprintf(name, 48, L"DDrawCompat-%03u-shown.bmp", next);
				shownPath = dir / name;
				if (GetFileAttributesW(gamePath.c_str()) == INVALID_FILE_ATTRIBUTES &&
					GetFileAttributesW(shownPath.c_str()) == INVALID_FILE_ATTRIBUTES)
				{
					break;
				}
			}

			const bool isGameSaved = game && save(game, gamePath);
			const bool isShownSaved = shown && save(shown, shownPath);
			Compat::Log() << "Screenshot " << next << ": game picture " << (isGameSaved ? "saved" : "not saved")
				<< ", shown picture " << (isShownSaved ? "saved" : shown ? "not saved" : "not taken (windowed)");
			++next;
		}
	}
}
