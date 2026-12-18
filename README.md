# DDrawCompat-Lite

A fork of DDrawCompat v0.3.2 (with narzoul's Windows 11 24H2 fix) kept intentionally small. **Windows only:** because DDrawCompat hooks Windows' native DirectDraw, WDDM driver interfaces and GDI rather than translating calls to another API, it does not work under Wine or Proton on Linux (use a translating wrapper such as [dd2d9](https://github.com/PlayNeth/dd2d9) there instead). Settings are read from an optional `DDrawCompat.ini` (see the sample in the repository root), using the same key names and value syntax as later DDrawCompat versions where they exist:

| Setting | Values (default first) | Notes |
|---|---|---|
| Logging | `off`, `on`, `verbose` | No log file unless enabled; when on, crashes and the way the game exits are logged too; `verbose` adds mode/surface/device details and a frame rate summary |
| FpsCounter | `off`, `on` | Overlay with current FPS, average, 1% and 0.1% lows (fullscreen) |
| PalettizedTextures | `off`, `on` | Emulates 8-bit palettized textures for games that need them (when on, games that could use either may pick 8-bit) |
| FastWriteOnlyLocks | `on`, `off` | Skips reading the screen back from the GPU when a game only writes to it (large speedup in games like NFS: Porsche) |
| DialogColors | `on`, `off` | Keeps standard window colors in dialogs over 8-bit fullscreen games |
| AlternatePixelCenter | `off`, `on`, `custom(N)` | Shifts pre-transformed vertices by -0.5 or N/100 pixel; points and lines are left alone |
| VSync | `app`, `off`, `on(N)` | Overrides the game's flip interval |
| FpsLimiter | `off`, `flipstart(N)`, `flipend(N)` | Caps the flip rate to N FPS |
| CpuAffinity | `1`, `app`, `all`, core list | Cores the game's own threads run on (v0.3.2 put the whole process on core 1); sound, graphics driver and recorder threads are left on any core |
| Display | `switch`, `borderless` | Fullscreen: real display mode changes, or the desktop's mode kept with the game's picture scaled to it, no mode change at all. With `borderless` the game is still told its own mode: screen size, monitor and desktop rectangles, its fullscreen window, the cursor and mouse messages |
| Stretch | `aspect`, `fill`, `integer` | How the image fits the monitor under `Display = borderless`: aspect ratio kept, stretched to fill, or scaled by whole integers |
| DisplayFilter | `sharp`, `bilinear`, `point` | Scaling filter used when scaling the image (`sharp` keeps pixel blocks crisp at non-integer scales) |
| TexFilter | `game`, `bilinear` | Draws 3D point-filtered textures with bilinear filtering; color-keyed and alpha-channel cut-outs keep the game's filtering |
| DpiAware | `on`, `off` | The game handles the display's scaling itself, so on a display scaled to 125% or more it sees the real screen and is shown 1:1 instead of stretched and blurred. Left alone when the game's manifest or compatibility settings set it |
| ScreenshotKey | `off`, `printscreen`, `scrolllock`, `pause`, `f1`..`f12` | Saves the frame next to the game's exe as two BMP files: what the game drew (`DDrawCompat-NNN-game.bmp`) and what is shown on screen (`-shown.bmp`, fullscreen only). For when recorders can't capture the game |
| HeapZero | `on`, `off` | The game's heap allocations come zeroed, as on Windows 9x (fixes crashes in games that read memory before writing it) |
| CpuSpeed | `2000`, `app`, MHz | Fakes the registry `~MHz` value only |
| VideoMemory | `256`, `app`, MB | Fakes DirectDraw `GetCaps`/`GetAvailableVidMem` |
| SystemMemory | `1024`, `app`, MB | Fakes `GlobalMemoryStatus(Ex)` physical memory |

The reported-hardware defaults are values a DirectX 7 era game expects, low enough to avoid the overflows such games hit on modern systems. Set them to `app` to report real values.

---

# DDrawCompat

### Introduction
DDrawCompat is a DLL wrapper aimed at fixing compatibility and performance issues with games based on DirectDraw and Direct3D 1-7. Partially supports GDI as well. There is no API conversion involved, most of the rendering is still done by the native DirectDraw/Direct3D 1-7 and GDI libraries.

### Requirements
- Windows Vista, 7, 8, 10 or 11 (**not supported on Linux / Wine / Proton**, as DDrawCompat depends on Windows' native DirectDraw runtime and WDDM user-mode/kernel-mode DDI rather than performing API translation)

Additional requirements **for Windows Vista and 7 only**:
- WDDM-compatible graphics driver - the legacy XPDM drivers are no longer supported (since v0.3.0)
- Desktop Composition must be enabled (especially for windowed mode applications)

### Installation

Download the latest binary release from the [releases](https://github.com/narzoul/DDrawCompat/releases) page (avoid the attachments with "debug" in the file name unless you know what you're doing). Unzip the file and copy the extracted ddraw.dll to the target game's install directory, next to where the main executable (.exe) file is located.

If there is already an existing ddraw.dll file there, it is probably another DirectDraw wrapper intended to fix some issues with the game. You can try to replace it with DDrawCompat's ddraw.dll, but make sure you create a backup of the original file first.

Once you start the game, a log file should be created in the same directory with the name DDrawCompat-*exename*.log (or ddraw.log in versions prior to v0.3.0). If no log file is created, then DDrawCompat was not picked up by the game - check the [Wiki](https://github.com/narzoul/DDrawCompat/wiki) for possible solutions.

### Uninstallation
Delete DDrawCompat's ddraw.dll file from the game's directory. You can also delete any leftover log files (DDrawCompat-\*.log or ddraw.log).

### Configuration
See the settings table at the top and the sample `DDrawCompat.ini`.

### Development
DDrawCompat-Lite is built with LLVM's Clang in Visual Studio (the "C++ Clang tools for Windows" component, platform toolset `ClangCL`), against the Windows SDK and WDK headers.

Additional dependencies:
- Windows 10 SDK & DDK (see WindowsTargetPlatformVersion in [DDrawCompat.vcxproj](DDrawCompat/DDrawCompat.vcxproj) for the exact version)
- Git for Windows (optional, needed for proper DLL versioning)

### How this fork is made
Upstream DDrawCompat v0.3.2 is narzoul's work. The additions in DDrawCompat-Lite are developed with AI assistance for studying Windows and DirectDraw behaviour and writing the fork's code, while I direct the work, review the changes, build in CI (`ClangCL` against Windows SDK/WDK 10.0.19041) and test them in real games and benchmarks on Windows.

### License
Source code is licensed under the [BSD Zero Clause License](LICENSE.txt).

Binary releases starting with v0.3.0 are licensed under the same, and no longer carry a separate license file in the release archive.

Older binary releases are licensed under the Microsoft Research Shared Source License Agreement (Non-commercial Use Only) - see license.txt in those release archives for the details.
