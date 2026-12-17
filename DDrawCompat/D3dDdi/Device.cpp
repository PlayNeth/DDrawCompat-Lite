#include <algorithm>
#include <cstring>
#include <sstream>

#include <d3d.h>
#include <emmintrin.h>
#include <winternl.h>
#include <d3dkmthk.h>

#include <Common/CompatVtable.h>
#include <Common/HResultException.h>
#include <Common/Log.h>
#include <Config/Config.h>
#include <D3dDdi/Adapter.h>
#include <D3dDdi/Device.h>
#include <D3dDdi/DeviceFuncs.h>
#include <D3dDdi/Resource.h>
#include <D3dDdi/ScopedCriticalSection.h>

namespace
{
	HANDLE g_gdiResourceHandle = nullptr;
	D3dDdi::Resource* g_gdiResource = nullptr;

	// ps_2_0, sharp bilinear: flat color inside each source pixel, blended with its neighbor only
	// over one screen pixel at the edge (same shader bytecode as dd2d9's kSharpPs).
	const UINT g_sharpPsCode[] = {
		0xffff0200,0x0200001f,0x80000000,0xb00f0000,0x0200001f,0x90000000,
		0xa00f0800,0x05000051,0xa00f0004,0x3f000000,0x00000000,0xbf000000,
		0x00000000,0x02000001,0x800f0000,0xa0550004,0x02000001,0x800f0001,
		0xa0550004,0x02000001,0x800f0002,0xa0550004,0x02000001,0x800f0003,
		0xa0550004,0x03000005,0x80030000,0xb0e40000,0xa0e40000,0x02000013,
		0x80030001,0x80e40000,0x03000002,0x80030000,0x80e40000,0x81e40001,
		0x03000002,0x80030001,0x80e40001,0xa0aa0004,0x0300000b,0x80030002,
		0x80e40001,0xa0e40005,0x0300000a,0x80030002,0x80e40002,0xa0e40001,
		0x03000002,0x80030001,0x80e40001,0x81e40002,0x03000005,0x80030001,
		0x80e40001,0xa0e40002,0x03000002,0x80030001,0x80e40001,0xa0000004,
		0x03000002,0x80030000,0x80e40000,0x80e40001,0x03000005,0x80030003,
		0x80e40000,0xa0e40003,0x03000042,0x800f0000,0x80e40003,0xa0e40800,
		0x02000001,0x800f0800,0x80e40000,0x0000ffff,
	};

	void logSrcColorKeySupportFailure(const char* reason, UINT32 resultCode)
	{
		std::ostringstream oss;
		oss << "Checking source color key support: failed (" << reason;
		if (resultCode)
		{
			oss << ": " << Compat::hex(resultCode);
		}
		oss << ')';

		LOG_ONCE(oss.str().c_str());
	}
}

namespace D3dDdi
{
	Device::Device(Adapter& adapter, HANDLE device)
		: m_origVtable(CompatVtable<D3DDDI_DEVICEFUNCS>::s_origVtable)
		, m_adapter(adapter)
		, m_device(device)
		, m_renderTarget(nullptr)
		, m_renderTargetSubResourceIndex(0)
		, m_sharedPrimary(nullptr)
		, m_drawPrimitive(*this)
		, m_state(*this)
		, m_isSrcColorKeySupported(checkSrcColorKeySupport())  // (declared last: runs with the rest set up)
		, m_sharpPs(nullptr)
		, m_sharpVDecl(nullptr)
		, m_sharpFailed(false)
		, m_sharpTex(nullptr)
		, m_sharpTexW(0)
		, m_sharpTexH(0)
		, m_sharpTexFailW(0)
		, m_sharpTexFailH(0)
		, m_sharpDst(nullptr)
		, m_sharpDstW(0)
		, m_sharpDstH(0)
		, m_sharpDstFailW(0)
		, m_sharpDstFailH(0)
		, m_prescaledRt(nullptr)
		, m_prescaledW(0)
		, m_prescaledH(0)
		, m_prescaledFailW(0)
		, m_prescaledFailH(0)
		, m_p8SysMem(nullptr)
		, m_p8Vid(nullptr)
		, m_p8W(0)
		, m_p8H(0)
		, m_p8FailW(0)
		, m_p8FailH(0)
	{
	}

	Device::~Device()
	{
		releasePresentationResources();
	}

	void Device::add(Adapter& adapter, HANDLE device)
	{
		s_devices.try_emplace(device, adapter, device);
	}
	bool Device::checkSrcColorKeySupport()
	{
		if (!(m_adapter.getDDrawCaps().CKeyCaps & DDRAW_CKEYCAPS_SRCBLT))
		{
			logSrcColorKeySupportFailure("driver indicates no support", 0);
			return false;
		}

		D3DDDI_SURFACEINFO si = {};
		si.Width = 2;
		si.Height = 1;

		D3DDDIARG_CREATERESOURCE2 cr = {};
		cr.Format = D3DDDIFMT_R5G6B5;
		cr.Pool = D3DDDIPOOL_VIDEOMEMORY;
		cr.pSurfList = &si;
		cr.SurfCount = 1;
		cr.Rotation = D3DDDI_ROTATION_IDENTITY;

		HRESULT result = createPrivateResource(cr);
		if (FAILED(result))
		{
			logSrcColorKeySupportFailure("error creating source resource", result);
			return false;
		}
		auto resourceDeleter = [&](HANDLE resource) { m_origVtable.pfnDestroyResource(m_device, resource); };
		std::unique_ptr<void, std::function<void(HANDLE)>> srcRes(cr.hResource, resourceDeleter);

		cr.hResource = nullptr;
		cr.Flags.RenderTarget = 1;
		result = createPrivateResource(cr);
		if (FAILED(result))
		{
			logSrcColorKeySupportFailure("error creating destination resource", result);
			return false;
		}
		std::unique_ptr<void, std::function<void(HANDLE)>> dstRes(cr.hResource, resourceDeleter);

		D3DDDIARG_LOCK lock = {};
		lock.hResource = srcRes.get();
		result = m_origVtable.pfnLock(m_device, &lock);
		if (FAILED(result))
		{
			logSrcColorKeySupportFailure("error locking source resource", result);
			return false;
		}

		const UINT16 colorKey = 0xFA9F;
		*static_cast<UINT32*>(lock.pSurfData) = colorKey;

		D3DDDIARG_UNLOCK unlock = {};
		unlock.hResource = srcRes.get();
		m_origVtable.pfnUnlock(m_device, &unlock);

		lock = {};
		lock.hResource = dstRes.get();
		result = m_origVtable.pfnLock(m_device, &lock);
		if (FAILED(result))
		{
			logSrcColorKeySupportFailure("error locking destination resource", result);
			return false;
		}

		*static_cast<UINT32*>(lock.pSurfData) = 0xFFFFFFFF;
		unlock.hResource = dstRes.get();
		m_origVtable.pfnUnlock(m_device, &unlock);

		D3DDDIARG_BLT blt = {};
		blt.hSrcResource = srcRes.get();
		blt.SrcRect = { 0, 0, 2, 1 };
		blt.hDstResource = dstRes.get();
		blt.DstRect = { 0, 0, 2, 1 };
		blt.ColorKey = colorKey;
		blt.Flags.SrcColorKey = 1;
		result = m_origVtable.pfnBlt(m_device, &blt);
		if (FAILED(result))
		{
			logSrcColorKeySupportFailure("blt error", result);
			return false;
		}

		lock = {};
		lock.hResource = dstRes.get();
		result = m_origVtable.pfnLock(m_device, &lock);
		if (FAILED(result))
		{
			logSrcColorKeySupportFailure("error locking destination resource after blt", result);
			return false;
		}

		const UINT32 dstPixels = *static_cast<UINT32*>(lock.pSurfData);

		unlock.hResource = dstRes.get();
		m_origVtable.pfnUnlock(m_device, &unlock);

		if (dstPixels != 0xFFFF)
		{
			logSrcColorKeySupportFailure("test result pattern is incorrect", dstPixels);
			return false;
		}

		LOG_ONCE("Checking source color key support: passed");
		return true;
	}

	HRESULT Device::createPrivateResource(D3DDDIARG_CREATERESOURCE2& data)
	{
		if (m_origVtable.pfnCreateResource2)
		{
			return m_origVtable.pfnCreateResource2(m_device, &data);
		}
		return m_origVtable.pfnCreateResource(m_device, reinterpret_cast<D3DDDIARG_CREATERESOURCE*>(&data));
	}

	template <typename Arg>
	HRESULT Device::createResourceImpl(Arg& data)
	{
		try
		{
			Resource resource(*this, data);
			m_resources.emplace(resource, std::move(resource));
			if (data.Flags.VertexBuffer &&
				D3DDDIPOOL_SYSTEMMEM == data.Pool &&
				data.pSurfList[0].pSysMem)
			{
				m_drawPrimitive.addSysMemVertexBuffer(data.hResource,
					static_cast<BYTE*>(const_cast<void*>(data.pSurfList[0].pSysMem)));
			}
			return S_OK;
		}
		catch (const HResultException& e)
		{
			return e.getResult();
		}
	}

	Resource* Device::findResource(HANDLE resource)
	{
		for (auto& device : s_devices)
		{
			auto res = device.second.getResource(resource);
			if (res)
			{
				return res;
			}
		}
		return nullptr;
	}

	Resource* Device::getGdiResource()
	{
		return g_gdiResource;
	}

	Resource* Device::getResource(HANDLE resource)
	{
		auto it = m_resources.find(resource);
		return it != m_resources.end() ? &it->second : nullptr;
	}

	void Device::setGdiResourceHandle(HANDLE resource)
	{
		ScopedCriticalSection lock;
		if ((!resource && !g_gdiResource) ||
			(g_gdiResource && resource == *g_gdiResource))
		{
			return;
		}

		if (g_gdiResource)
		{
			g_gdiResource->setAsGdiResource(false);
		}

		g_gdiResourceHandle = resource;
		g_gdiResource = findResource(resource);

		if (g_gdiResource)
		{
			g_gdiResource->setAsGdiResource(true);
		}
	}

	void Device::prepareForRendering(HANDLE resource, UINT subResourceIndex, bool isReadOnly)
	{
		auto it = m_resources.find(resource);
		if (it != m_resources.end())
		{
			it->second.prepareForRendering(subResourceIndex, isReadOnly);
		}
	}

	void Device::prepareForRendering()
	{
		if (m_renderTarget)
		{
			m_renderTarget->prepareForRendering(m_renderTargetSubResourceIndex, false);
		}
	}

	HRESULT Device::pfnBlt(const D3DDDIARG_BLT* data)
	{
		flushPrimitives();
		auto it = m_resources.find(data->hDstResource);
		if (it != m_resources.end())
		{
			return it->second.blt(*data);
		}
		prepareForRendering(data->hSrcResource, data->SrcSubResourceIndex, true);
		return m_origVtable.pfnBlt(m_device, data);
	}

	HRESULT Device::pfnClear(const D3DDDIARG_CLEAR* data, UINT numRect, const RECT* rect)
	{
		flushPrimitives();
		if (data->Flags & D3DCLEAR_TARGET)
		{
			prepareForRendering();
		}
		return m_origVtable.pfnClear(m_device, data, numRect, rect);
	}

	HRESULT Device::pfnColorFill(const D3DDDIARG_COLORFILL* data)
	{
		flushPrimitives();
		auto it = m_resources.find(data->hResource);
		if (it != m_resources.end())
		{
			return it->second.colorFill(*data);
		}
		return m_origVtable.pfnColorFill(m_device, data);
	}

	HRESULT Device::pfnCreateResource(D3DDDIARG_CREATERESOURCE* data)
	{
		return createResourceImpl(*data);
	}

	HRESULT Device::pfnCreateResource2(D3DDDIARG_CREATERESOURCE2* data)
	{
		return createResourceImpl(*data);
	}

	HRESULT Device::pfnDestroyDevice()
	{
		auto device = m_device;
		auto pfnDestroyDevice = m_origVtable.pfnDestroyDevice;
		s_devices.erase(device);
		return pfnDestroyDevice(device);
	}

	HRESULT Device::pfnDestroyResource(HANDLE resource)
	{
		flushPrimitives();
		if (g_gdiResource && resource == *g_gdiResource)
		{
			D3DDDIARG_LOCK lock = {};
			lock.hResource = *g_gdiResource;
			g_gdiResource->lock(lock);

			D3DDDIARG_UNLOCK unlock = {};
			unlock.hResource = *g_gdiResource;
			g_gdiResource->unlock(unlock);
		}

		if (resource == m_sharedPrimary)
		{
			D3DKMTReleaseProcessVidPnSourceOwners(GetCurrentProcess());
		}

		HRESULT result = m_origVtable.pfnDestroyResource(m_device, resource);
		if (SUCCEEDED(result))
		{
			if (m_renderTarget && resource == *m_renderTarget)
			{
				m_renderTarget = nullptr;  // (left pointing at the destroyed resource, used by the next draw)
			}
			m_resources.erase(resource);
			if (resource == m_sharedPrimary)
			{
				m_sharedPrimary = nullptr;
			}
			if (resource == g_gdiResourceHandle)
			{
				g_gdiResourceHandle = nullptr;
				g_gdiResource = nullptr;
			}
			m_drawPrimitive.removeVertexBuffer(resource);
			m_state.removeResource(resource);
		}

		return result;
	}

	HRESULT Device::pfnDrawIndexedPrimitive2(const D3DDDIARG_DRAWINDEXEDPRIMITIVE2* data,
		UINT /*indicesSize*/, const void* indexBuffer, const UINT* flagBuffer)
	{
		prepareForRendering();
		return m_drawPrimitive.drawIndexed(*data, static_cast<const UINT16*>(indexBuffer), flagBuffer);
	}

	HRESULT Device::pfnDrawPrimitive(const D3DDDIARG_DRAWPRIMITIVE* data, const UINT* flagBuffer)
	{
		prepareForRendering();
		return m_drawPrimitive.draw(*data, flagBuffer);
	}

	HRESULT Device::pfnFlush()
	{
		if (!s_isFlushEnabled)
		{
			return S_OK;
		}
		flushPrimitives();
		return m_origVtable.pfnFlush(m_device);
	}

	HRESULT Device::pfnFlush1(UINT FlushFlags)
	{
		if (!s_isFlushEnabled && 0 == FlushFlags)
		{
			return S_OK;
		}
		flushPrimitives();
		return m_origVtable.pfnFlush1(m_device, FlushFlags);
	}

	HRESULT Device::pfnLock(D3DDDIARG_LOCK* data)
	{
		flushPrimitives();
		auto it = m_resources.find(data->hResource);
		if (it != m_resources.end())
		{
			return it->second.lock(*data);
		}
		return m_origVtable.pfnLock(m_device, data);
	}

	HRESULT Device::pfnOpenResource(D3DDDIARG_OPENRESOURCE* data)
	{
		HRESULT result = m_origVtable.pfnOpenResource(m_device, data);
		if (SUCCEEDED(result) && data->Flags.Fullscreen)
		{
			m_sharedPrimary = data->hResource;
		}
		return result;
	}

	HRESULT Device::pfnPresent(const D3DDDIARG_PRESENT* data)
	{
		flushPrimitives();
		prepareForRendering(data->hSrcResource, data->SrcSubResourceIndex, true);
		return m_origVtable.pfnPresent(m_device, data);
	}

	HRESULT Device::pfnPresent1(D3DDDIARG_PRESENT1* data)
	{
		flushPrimitives();
		for (UINT i = 0; i < data->SrcResources; ++i)
		{
			prepareForRendering(data->phSrcResources[i].hResource, data->phSrcResources[i].SubResourceIndex, true);
		}
		return m_origVtable.pfnPresent1(m_device, data);
	}

	HRESULT Device::pfnSetRenderTarget(const D3DDDIARG_SETRENDERTARGET* data)
	{
		flushPrimitives();
		HRESULT result = m_origVtable.pfnSetRenderTarget(m_device, data);
		if (SUCCEEDED(result) && 0 == data->RenderTargetIndex)
		{
			m_renderTarget = getResource(data->hRenderTarget);
			m_renderTargetSubResourceIndex = data->SubResourceIndex;
		}
		return result;
	}

	HRESULT Device::pfnSetStreamSource(const D3DDDIARG_SETSTREAMSOURCE* data)
	{
		return m_drawPrimitive.setStreamSource(*data);
	}

	HRESULT Device::pfnSetStreamSourceUm(const D3DDDIARG_SETSTREAMSOURCEUM* data, const void* umBuffer)
	{
		return m_drawPrimitive.setStreamSourceUm(*data, umBuffer);
	}

	HRESULT Device::pfnUnlock(const D3DDDIARG_UNLOCK* data)
	{
		flushPrimitives();
		auto it = m_resources.find(data->hResource);
		if (it != m_resources.end())
		{
			return it->second.unlock(*data);
		}
		return m_origVtable.pfnUnlock(m_device, data);
	}

	const DWORD* Device::getPalette(UINT paletteHandle) const
	{
		return paletteHandle < m_palettes.size() ? m_palettes[paletteHandle].data() : nullptr;
	}

	HRESULT Device::pfnSetPalette(const D3DDDIARG_SETPALETTE* data)
	{
		flushPrimitives();
		auto resource = getResource(data->hResource);
		if (resource && resource->isPalettizedTexture())
		{
			resource->setPaletteHandle(data->PaletteHandle);
			return S_OK;
		}
		return m_origVtable.pfnSetPalette(m_device, data);
	}

	HRESULT Device::pfnTexBlt(const D3DDDIARG_TEXBLT* data)
	{
		flushPrimitives();
		auto resource = getResource(data->hDstResource);
		if (resource && resource->isPalettizedTexture())
		{
			return resource->palettizedTexBlt(data->DstPoint, data->hSrcResource, data->SrcRect);
		}
		return m_origVtable.pfnTexBlt(m_device, data);
	}

	HRESULT Device::pfnTexBlt1(const D3DDDIARG_TEXBLT1* data)
	{
		flushPrimitives();
		auto resource = getResource(data->hDstResource);
		if (resource && resource->isPalettizedTexture())
		{
			return resource->palettizedTexBlt(data->DstPoint, data->hSrcResource, data->SrcRect);
		}
		return m_origVtable.pfnTexBlt1(m_device, data);
	}

	HRESULT Device::pfnUpdatePalette(const D3DDDIARG_UPDATEPALETTE* data, const PALETTEENTRY* paletteData)
	{
		flushPrimitives();
		if (data->PaletteHandle >= m_palettes.size())
		{
			m_palettes.resize(data->PaletteHandle + 1);
		}

		auto& palette = m_palettes[data->PaletteHandle];
		const UINT count = (data->StartIndex < palette.size())
			? (std::min)(data->NumEntries, static_cast<UINT>(palette.size() - data->StartIndex)) : 0;
		convertPaletteEntries(palette.data() + data->StartIndex, paletteData, count);

		for (auto& resource : m_resources)
		{
			if (resource.second.isPalettizedTexture() && resource.second.getPaletteHandle() == data->PaletteHandle)
			{
				resource.second.onPaletteUpdated();
			}
		}

		return m_origVtable.pfnUpdatePalette(m_device, data, paletteData);
	}

	void Device::releasePresentationResources()
	{
		auto destroyRes = [&](HANDLE& res)
		{
			if (res)
			{
				m_origVtable.pfnDestroyResource(m_device, res);
				res = nullptr;
			}
		};
		if (m_sharpPs)
		{
			m_origVtable.pfnDeletePixelShader(m_device, m_sharpPs);
			m_sharpPs = nullptr;
		}
		if (m_sharpVDecl)
		{
			m_origVtable.pfnDeleteVertexShaderDecl(m_device, m_sharpVDecl);
			m_sharpVDecl = nullptr;
		}
		destroyRes(m_sharpTex);
		destroyRes(m_sharpDst);
		destroyRes(m_prescaledRt);
		destroyRes(m_p8Vid);
		destroyRes(m_p8SysMem);
		m_p8Buffer.clear();
	}

	HANDLE Device::createVidMemSurface(UINT width, UINT height, bool asTexture, bool asRenderTarget)
	{
		D3DDDI_SURFACEINFO si = {};
		si.Width = width;
		si.Height = height;

		D3DDDIARG_CREATERESOURCE2 cr = {};
		cr.Format = D3DDDIFMT_X8R8G8B8;
		cr.Pool = D3DDDIPOOL_VIDEOMEMORY;
		cr.pSurfList = &si;
		cr.SurfCount = 1;
		cr.Rotation = D3DDDI_ROTATION_IDENTITY;
		cr.Flags.Texture = asTexture ? 1 : 0;
		cr.Flags.RenderTarget = asRenderTarget ? 1 : 0;
		if (FAILED(createPrivateResource(cr)))
		{
			return nullptr;
		}
		return cr.hResource;
	}

	bool Device::ensureVidMemSurface(HANDLE& res, UINT& curW, UINT& curH, UINT& failW, UINT& failH,
		UINT width, UINT height, bool asTexture, bool asRenderTarget, bool allowTexFallback)
	{
		if (res && curW == width && curH == height)
		{
			return true;
		}
		if (failW == width && failH == height)
		{
			return false;
		}
		if (res)
		{
			m_origVtable.pfnDestroyResource(m_device, res);
			res = nullptr;
			curW = curH = 0;
		}
		res = createVidMemSurface(width, height, asTexture, asRenderTarget);
		if (!res && allowTexFallback && asTexture && asRenderTarget)
		{
			res = createVidMemSurface(width, height, true, false);
		}
		if (!res)
		{
			failW = width;
			failH = height;
			return false;
		}
		curW = width;
		curH = height;
		return true;
	}

	// Converts PALETTEENTRY (R, G, B, flags) entries to 0x00RRGGBB, 4 entries at a time with SSE2.
	void Device::convertPaletteEntries(DWORD* dst, const PALETTEENTRY* src, UINT count)
	{
		UINT i = 0;
		if (count >= 4)
		{
			const __m128i maskR = _mm_set1_epi32(0x000000FF);
			const __m128i maskG = _mm_set1_epi32(0x0000FF00);
			const __m128i maskB = _mm_set1_epi32(0x00FF0000);
			for (; i + 4 <= count; i += 4)
			{
				const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
				const __m128i r = _mm_slli_epi32(_mm_and_si128(v, maskR), 16);
				const __m128i g = _mm_and_si128(v, maskG);
				const __m128i b = _mm_srli_epi32(_mm_and_si128(v, maskB), 16);
				_mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), _mm_or_si128(_mm_or_si128(r, g), b));
			}
		}
		for (; i < count; ++i)
		{
			dst[i] = (src[i].peRed << 16) | (src[i].peGreen << 8) | src[i].peBlue;
		}
	}

	// Converts a row of 8-bit palette indices to 32-bit colors, 4 pixels per step.
	void Device::convertP8Row(DWORD* dst, const BYTE* src, UINT width, const DWORD* palette)
	{
		UINT x = 0;
		for (; x + 4 <= width; x += 4)
		{
			DWORD indices = 0;
			memcpy(&indices, src + x, sizeof(indices));
			dst[x] = palette[indices & 0xFF];
			dst[x + 1] = palette[(indices >> 8) & 0xFF];
			dst[x + 2] = palette[(indices >> 16) & 0xFF];
			dst[x + 3] = palette[indices >> 24];
		}
		for (; x < width; ++x)
		{
			dst[x] = palette[src[x]];
		}
	}

	void Device::convertP8Buffer(DWORD* dst, UINT dstPitchBytes,
		const BYTE* src, UINT srcPitchBytes, UINT width, UINT height,
		const DWORD* palette, const std::vector<RECT>& gdiWindowRects,
		int gdiOffsetX, int gdiOffsetY, const DWORD* sysPalette, bool isSysPalDifferent)
	{
		BYTE* dstBytes = reinterpret_cast<BYTE*>(dst);
		for (UINT y = 0; y < height; ++y)
		{
			convertP8Row(reinterpret_cast<DWORD*>(dstBytes + y * dstPitchBytes),
				src + y * srcPitchBytes, width, palette);
		}

		if (!isSysPalDifferent || gdiWindowRects.empty())
		{
			return;
		}

		const LONG w = static_cast<LONG>(width);
		const LONG h = static_cast<LONG>(height);
		for (const auto& r : gdiWindowRects)
		{
			const LONG left = (std::max)(r.left - gdiOffsetX, 0L);
			const LONG right = (std::min)(r.right - gdiOffsetX, w);
			if (left >= right)
			{
				continue;
			}
			const LONG top = (std::max)(r.top - gdiOffsetY, 0L);
			const LONG bottom = (std::min)(r.bottom - gdiOffsetY, h);
			for (LONG y = top; y < bottom; ++y)
			{
				convertP8Row(reinterpret_cast<DWORD*>(dstBytes + y * dstPitchBytes) + left,
					src + y * srcPitchBytes + left,
					static_cast<UINT>(right - left), sysPalette);
			}
		}
	}

	HANDLE Device::convertP8ToVidMem(UINT width, UINT height,
		const BYTE* src, UINT srcPitch, const DWORD* palette,
		const std::vector<RECT>& gdiWindowRects, int gdiOffsetX, int gdiOffsetY,
		const DWORD* sysPalette, bool isSysPalDifferent)
	{
		if (0 == width || 0 == height)
		{
			return nullptr;
		}
		if ((!m_p8SysMem || !m_p8Vid || m_p8W != width || m_p8H != height))
		{
			if (m_p8FailW == width && m_p8FailH == height)
			{
				return nullptr;
			}
			if (m_p8Vid) { m_origVtable.pfnDestroyResource(m_device, m_p8Vid); m_p8Vid = nullptr; }
			if (m_p8SysMem) { m_origVtable.pfnDestroyResource(m_device, m_p8SysMem); m_p8SysMem = nullptr; }
			m_p8W = m_p8H = 0;

			m_p8Buffer.resize(static_cast<std::size_t>(width) * height);
			D3DDDI_SURFACEINFO si = {};
			si.Width = width;
			si.Height = height;
			si.pSysMem = m_p8Buffer.data();
			si.SysMemPitch = width * sizeof(DWORD);

			D3DDDIARG_CREATERESOURCE2 cr = {};
			cr.Format = D3DDDIFMT_X8R8G8B8;
			cr.Pool = D3DDDIPOOL_SYSTEMMEM;
			cr.pSurfList = &si;
			cr.SurfCount = 1;
			cr.Rotation = D3DDDI_ROTATION_IDENTITY;
			if (FAILED(createPrivateResource(cr)))
			{
				m_p8Buffer.clear();
				m_p8FailW = width;
				m_p8FailH = height;
				return nullptr;
			}
			m_p8SysMem = cr.hResource;

			m_p8Vid = createVidMemSurface(width, height, true, true);
			if (!m_p8Vid)
			{
				m_p8Vid = createVidMemSurface(width, height, true, false);
			}
			if (!m_p8Vid)
			{
				m_origVtable.pfnDestroyResource(m_device, m_p8SysMem);
				m_p8SysMem = nullptr;
				m_p8Buffer.clear();
				m_p8FailW = width;
				m_p8FailH = height;
				return nullptr;
			}
			m_p8W = width;
			m_p8H = height;
		}

		D3DDDIARG_LOCK lock = {};
		lock.hResource = m_p8SysMem;
		lock.Flags.NotifyOnly = 1;
		m_origVtable.pfnLock(m_device, &lock);

		convertP8Buffer(m_p8Buffer.data(), width * sizeof(DWORD), src, srcPitch, width, height,
			palette, gdiWindowRects, gdiOffsetX, gdiOffsetY, sysPalette, isSysPalDifferent);

		D3DDDIARG_UNLOCK unlock = {};
		unlock.hResource = m_p8SysMem;
		unlock.Flags.NotifyOnly = 1;
		m_origVtable.pfnUnlock(m_device, &unlock);

		const RECT rect = { 0, 0, static_cast<LONG>(width), static_cast<LONG>(height) };
		D3DDDIARG_BLT blt = {};
		blt.hSrcResource = m_p8SysMem;
		blt.SrcRect = rect;
		blt.hDstResource = m_p8Vid;
		blt.DstRect = rect;
		blt.Flags.Point = 1;
		if (FAILED(m_origVtable.pfnBlt(m_device, &blt)))
		{
			return nullptr;
		}
		return m_p8Vid;
	}

	bool Device::ensureSharpPipeline()
	{
		if (m_sharpFailed)
		{
			return false;
		}
		if (!m_sharpPs)
		{
			D3DDDIARG_CREATEPIXELSHADER ps = {};
			ps.CodeSize = sizeof(g_sharpPsCode);
			if (FAILED(m_origVtable.pfnCreatePixelShader(m_device, &ps, g_sharpPsCode)))
			{
				LOG_ONCE("DisplayFilter=sharp: pixel shader unavailable, using two-pass prescale fallback");
				m_sharpFailed = true;
				return false;
			}
			m_sharpPs = ps.ShaderHandle;
		}
		if (!m_sharpVDecl)
		{
			const D3DDDIVERTEXELEMENT elems[2] = {
				{ 0, 0, 3, 0, 9, 0 },   // FLOAT4 POSITIONT
				{ 0, 16, 1, 0, 5, 0 }   // FLOAT2 TEXCOORD0
			};
			D3DDDIARG_CREATEVERTEXSHADERDECL vd = {};
			vd.NumVertexElements = 2;
			if (FAILED(m_origVtable.pfnCreateVertexShaderDecl(m_device, &vd, elems)))
			{
				LOG_ONCE("DisplayFilter=sharp: vertex shader decl unavailable, using two-pass prescale fallback");
				m_origVtable.pfnDeletePixelShader(m_device, m_sharpPs);
				m_sharpPs = nullptr;
				m_sharpFailed = true;
				return false;
			}
			m_sharpVDecl = vd.ShaderHandle;
		}
		return true;
	}

	bool Device::drawSharpBlt(const D3DDDIARG_BLT& data, bool srcIsTexture)
	{
		if (!ensureSharpPipeline())
		{
			return false;
		}
		const UINT sw = static_cast<UINT>(data.SrcRect.right - data.SrcRect.left);
		const UINT sh = static_cast<UINT>(data.SrcRect.bottom - data.SrcRect.top);
		const UINT dw = static_cast<UINT>(data.DstRect.right - data.DstRect.left);
		const UINT dh = static_cast<UINT>(data.DstRect.bottom - data.DstRect.top);

		HANDLE texSrc = nullptr;
		if (srcIsTexture && 0 == data.SrcSubResourceIndex && 0 == data.SrcRect.left && 0 == data.SrcRect.top)
		{
			texSrc = data.hSrcResource;
		}
		else
		{
			if (!ensureVidMemSurface(m_sharpTex, m_sharpTexW, m_sharpTexH, m_sharpTexFailW, m_sharpTexFailH,
				sw, sh, true, true, true))
			{
				return false;
			}
			D3DDDIARG_BLT copy = {};
			copy.hSrcResource = data.hSrcResource;
			copy.SrcSubResourceIndex = data.SrcSubResourceIndex;
			copy.SrcRect = data.SrcRect;
			copy.hDstResource = m_sharpTex;
			copy.DstRect = { 0, 0, static_cast<LONG>(sw), static_cast<LONG>(sh) };
			copy.Flags.Point = 1;
			if (FAILED(m_origVtable.pfnBlt(m_device, &copy)))
			{
				return false;
			}
			texSrc = m_sharpTex;
		}

		if (!ensureVidMemSurface(m_sharpDst, m_sharpDstW, m_sharpDstH, m_sharpDstFailW, m_sharpDstFailH,
			dw, dh, false, true, false))
		{
			return false;
		}

		const float fw = static_cast<float>(sw);
		const float fh = static_cast<float>(sh);
		const float sx = static_cast<float>(dw) / fw;
		const float sy = static_cast<float>(dh) / fh;
		const float rx = 0.5f - 0.5f / sx;
		const float ry = 0.5f - 0.5f / sy;
		const float c[6][4] = {
			{ fw, fh, 0.0f, 0.0f },
			{ rx, ry, 0.0f, 0.0f },
			{ sx, sy, 0.0f, 0.0f },
			{ 1.0f / fw, 1.0f / fh, 0.0f, 0.0f },
			{ 0.5f, 0.0f, -0.5f, 0.0f },
			{ -rx, -ry, 0.0f, 0.0f }
		};
		if (!m_state.drawTexturedQuad(m_sharpDst, 0, dw, dh, texSrc, m_sharpPs, m_sharpVDecl,
			&c[0][0], 6, 0.0f, 0.0f, 1.0f, 1.0f))
		{
			return false;
		}

		D3DDDIARG_BLT finalBlt = data;
		finalBlt.hSrcResource = m_sharpDst;
		finalBlt.SrcSubResourceIndex = 0;
		finalBlt.SrcRect = { 0, 0, static_cast<LONG>(dw), static_cast<LONG>(dh) };
		finalBlt.Flags.Point = 1;
		return SUCCEEDED(m_origVtable.pfnBlt(m_device, &finalBlt));
	}

	HRESULT Device::presentScaledBlt(const D3DDDIARG_BLT& data, bool srcIsTexture)
	{
		const LONG sw = data.SrcRect.right - data.SrcRect.left;
		const LONG sh = data.SrcRect.bottom - data.SrcRect.top;
		const LONG dw = data.DstRect.right - data.DstRect.left;
		const LONG dh = data.DstRect.bottom - data.DstRect.top;
		if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0)
		{
			return S_OK;
		}

		if (data.Flags.SrcColorKey || data.Flags.DstColorKey ||
			data.Flags.MirrorLeftRight || data.Flags.MirrorUpDown || data.Flags.Rotate)
		{
			return m_origVtable.pfnBlt(m_device, &data);
		}

		D3DDDIARG_BLT blt = data;
		if ((dw == sw && dh == sh) || Config::DisplayFilter::POINT == Config::displayFilter)
		{
			blt.Flags.Point = 1;
			return m_origVtable.pfnBlt(m_device, &blt);
		}

		if (Config::DisplayFilter::SHARP == Config::displayFilter && dw > sw && dh > sh)
		{
			if (drawSharpBlt(data, srcIsTexture))
			{
				return S_OK;
			}
			const UINT scale = (std::max)(
				static_cast<UINT>((dw + sw - 1) / sw),
				static_cast<UINT>((dh + sh - 1) / sh));
			const UINT pw = static_cast<UINT>(sw) * scale;
			const UINT ph = static_cast<UINT>(sh) * scale;
			if (scale >= 2 && ensureVidMemSurface(m_prescaledRt, m_prescaledW, m_prescaledH,
				m_prescaledFailW, m_prescaledFailH, pw, ph, false, true, false))
			{
				const RECT preRect = { 0, 0, static_cast<LONG>(pw), static_cast<LONG>(ph) };
				D3DDDIARG_BLT preBlt = {};
				preBlt.hSrcResource = data.hSrcResource;
				preBlt.SrcSubResourceIndex = data.SrcSubResourceIndex;
				preBlt.SrcRect = data.SrcRect;
				preBlt.hDstResource = m_prescaledRt;
				preBlt.DstRect = preRect;
				preBlt.Flags.Point = 1;
				if (SUCCEEDED(m_origVtable.pfnBlt(m_device, &preBlt)))
				{
					blt.hSrcResource = m_prescaledRt;
					blt.SrcSubResourceIndex = 0;
					blt.SrcRect = preRect;
					blt.Flags.Point = 0;
					return m_origVtable.pfnBlt(m_device, &blt);
				}
			}
		}

		blt.Flags.Point = 0;
		return m_origVtable.pfnBlt(m_device, &blt);
	}

	std::map<HANDLE, Device> Device::s_devices;
	bool Device::s_isFlushEnabled = true;
}
