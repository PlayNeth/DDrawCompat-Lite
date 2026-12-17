#pragma once

#include <array>
#include <map>
#include <unordered_map>
#include <vector>

#include <d3d.h>
#include <d3dnthal.h>
#include <d3dumddi.h>

#include <D3dDdi/DeviceState.h>
#include <D3dDdi/DrawPrimitive.h>

namespace D3dDdi
{
	class Adapter;
	class Resource;

	class Device
	{
	public:
		Device(Adapter& adapter, HANDLE device);
		~Device();

		Device(const Device&) = delete;
		Device(Device&&) = delete;
		Device& operator=(const Device&) = delete;
		Device& operator=(Device&&) = delete;

		operator HANDLE() const { return m_device; }

		HRESULT pfnBlt(const D3DDDIARG_BLT* data);
		HRESULT pfnClear(const D3DDDIARG_CLEAR* data, UINT numRect, const RECT* rect);
		HRESULT pfnColorFill(const D3DDDIARG_COLORFILL* data);
		HRESULT pfnCreateResource(D3DDDIARG_CREATERESOURCE* data);
		HRESULT pfnCreateResource2(D3DDDIARG_CREATERESOURCE2* data);
		HRESULT pfnDestroyDevice();
		HRESULT pfnDestroyResource(HANDLE resource);
		HRESULT pfnDrawIndexedPrimitive2(const D3DDDIARG_DRAWINDEXEDPRIMITIVE2* data,
			UINT indicesSize, const void* indexBuffer, const UINT* flagBuffer);
		HRESULT pfnDrawPrimitive(const D3DDDIARG_DRAWPRIMITIVE* data, const UINT* flagBuffer);
		HRESULT pfnFlush();
		HRESULT pfnFlush1(UINT FlushFlags);
		HRESULT pfnLock(D3DDDIARG_LOCK* data);
		HRESULT pfnOpenResource(D3DDDIARG_OPENRESOURCE* data);
		HRESULT pfnPresent(const D3DDDIARG_PRESENT* data);
		HRESULT pfnPresent1(D3DDDIARG_PRESENT1* data);
		HRESULT pfnSetPalette(const D3DDDIARG_SETPALETTE* data);
		HRESULT pfnSetRenderTarget(const D3DDDIARG_SETRENDERTARGET* data);
		HRESULT pfnSetStreamSource(const D3DDDIARG_SETSTREAMSOURCE* data);
		HRESULT pfnSetStreamSourceUm(const D3DDDIARG_SETSTREAMSOURCEUM* data, const void* umBuffer);
		HRESULT pfnTexBlt(const D3DDDIARG_TEXBLT* data);
		HRESULT pfnTexBlt1(const D3DDDIARG_TEXBLT1* data);
		HRESULT pfnUnlock(const D3DDDIARG_UNLOCK* data);
		HRESULT pfnUpdatePalette(const D3DDDIARG_UPDATEPALETTE* data, const PALETTEENTRY* paletteData);

		// Palettes as 0x00RRGGBB, for palettized texture emulation; nullptr if never set.
		const DWORD* getPalette(UINT paletteHandle) const;

		Adapter& getAdapter() const { return m_adapter; }
		DrawPrimitive& getDrawPrimitive() { return m_drawPrimitive; }
		const D3DDDI_DEVICEFUNCS& getOrigVtable() const { return m_origVtable; }
		Resource* getRenderTarget() const { return m_renderTarget; }
		UINT getRenderTargetSubResourceIndex() const { return m_renderTargetSubResourceIndex; }
		Resource* getResource(HANDLE resource);
		DeviceState& getState() { return m_state; }

		HRESULT createPrivateResource(D3DDDIARG_CREATERESOURCE2& data);
		static void convertPaletteEntries(DWORD* dst, const PALETTEENTRY* src, UINT count);
		static void convertP8Row(DWORD* dst, const BYTE* src, UINT width, const DWORD* palette);
		static void convertP8Buffer(DWORD* dst, UINT dstPitchBytes,
			const BYTE* src, UINT srcPitchBytes, UINT width, UINT height,
			const DWORD* palette, const std::vector<RECT>& gdiWindowRects,
			int gdiOffsetX, int gdiOffsetY, const DWORD* sysPalette, bool isSysPalDifferent);
		HANDLE convertP8ToVidMem(UINT width, UINT height,
			const BYTE* src, UINT srcPitch, const DWORD* palette,
			const std::vector<RECT>& gdiWindowRects, int gdiOffsetX, int gdiOffsetY,
			const DWORD* sysPalette, bool isSysPalDifferent);
		HRESULT presentScaledBlt(const D3DDDIARG_BLT& data, bool srcIsTexture);
		void flushPrimitives() { m_drawPrimitive.flushPrimitives(); }
		void prepareForRendering(HANDLE resource, UINT subResourceIndex, bool isReadOnly);
		void prepareForRendering();

		bool isSrcColorKeySupported() const { return m_isSrcColorKeySupported; }

		static void add(Adapter& adapter, HANDLE device);
		static Device& get(HANDLE device) { return s_devices.find(device)->second; }

		static void enableFlush(bool enable) { s_isFlushEnabled = enable; }
		static Resource* findResource(HANDLE resource);
		static Resource* getGdiResource();
		static void setGdiResourceHandle(HANDLE resource);

	private:
		bool checkSrcColorKeySupport();
		HANDLE createVidMemSurface(UINT width, UINT height, bool asTexture, bool asRenderTarget);
		bool ensureVidMemSurface(HANDLE& res, UINT& curW, UINT& curH, UINT& failW, UINT& failH,
			UINT width, UINT height, bool asTexture, bool asRenderTarget, bool allowTexFallback);
		bool drawSharpBlt(const D3DDDIARG_BLT& data, bool srcIsTexture);
		bool ensureSharpPipeline();
		void releasePresentationResources();

		template <typename Arg>
		HRESULT createResourceImpl(Arg& data);

		D3DDDI_DEVICEFUNCS m_origVtable;
		Adapter& m_adapter;
		HANDLE m_device;
		std::unordered_map<HANDLE, Resource> m_resources;
		Resource* m_renderTarget;
		UINT m_renderTargetSubResourceIndex;
		HANDLE m_sharedPrimary;
		DrawPrimitive m_drawPrimitive;
		DeviceState m_state;
		bool m_isSrcColorKeySupported;
		std::vector<std::array<DWORD, 256>> m_palettes;

		HANDLE m_sharpPs;
		HANDLE m_sharpVDecl;
		bool m_sharpFailed;
		HANDLE m_sharpTex;
		UINT m_sharpTexW;
		UINT m_sharpTexH;
		UINT m_sharpTexFailW;
		UINT m_sharpTexFailH;
		HANDLE m_sharpDst;
		UINT m_sharpDstW;
		UINT m_sharpDstH;
		UINT m_sharpDstFailW;
		UINT m_sharpDstFailH;
		HANDLE m_prescaledRt;
		UINT m_prescaledW;
		UINT m_prescaledH;
		UINT m_prescaledFailW;
		UINT m_prescaledFailH;
		std::vector<DWORD> m_p8Buffer;
		HANDLE m_p8SysMem;
		HANDLE m_p8Vid;
		UINT m_p8W;
		UINT m_p8H;
		UINT m_p8FailW;
		UINT m_p8FailH;

		static std::map<HANDLE, Device> s_devices;
		static bool s_isFlushEnabled;
	};
}
