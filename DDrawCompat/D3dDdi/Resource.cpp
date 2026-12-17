#include <algorithm>
#include <cstring>
#include <memory>
#include <type_traits>

#include <Common/HResultException.h>
#include <Common/Log.h>
#include <Common/Time.h>
#include <Config/Config.h>
#include <D3dDdi/Adapter.h>
#include <D3dDdi/Device.h>
#include <D3dDdi/KernelModeThunks.h>
#include <D3dDdi/Log/DeviceFuncsLog.h>
#include <D3dDdi/Resource.h>
#include <D3dDdi/Stats.h>
#include <DDraw/Blitter.h>
#include <DDraw/RealPrimarySurface.h>
#include <Gdi/Palette.h>
#include <Gdi/VirtualScreen.h>

namespace
{
	D3DDDI_RESOURCEFLAGS getResourceTypeFlags();
	void splitToTiles(D3DDDIARG_CREATERESOURCE& data, const UINT tileWidth, const UINT tileHeight);

	const UINT g_resourceTypeFlags = getResourceTypeFlags().Value;

	LONG divCeil(LONG n, LONG d)
	{
		return (n + d - 1) / d;
	}

	void fixResourceData(D3dDdi::Device& device, D3DDDIARG_CREATERESOURCE& data)
	{
		if (data.Flags.Primary)
		{
			data.Format = D3DDDIFMT_X8R8G8B8;
		}

		const bool isOffScreenPlain = 0 == (data.Flags.Value & g_resourceTypeFlags);
		if (D3DDDIPOOL_SYSTEMMEM == data.Pool &&
			(isOffScreenPlain || data.Flags.Texture) &&
			1 == data.SurfCount &&
			0 == data.pSurfList[0].Depth &&
			0 != D3dDdi::getFormatInfo(data.Format).bytesPerPixel)
		{
			const auto& caps = device.getAdapter().getD3dExtendedCaps();
			const auto& surfaceInfo = data.pSurfList[0];
			if (0 != caps.dwMaxTextureWidth && surfaceInfo.Width > caps.dwMaxTextureWidth ||
				0 != caps.dwMaxTextureHeight && surfaceInfo.Height > caps.dwMaxTextureHeight)
			{
				splitToTiles(data, caps.dwMaxTextureWidth, caps.dwMaxTextureHeight);
			}
		}
	}

	D3DDDI_RESOURCEFLAGS getResourceTypeFlags()
	{
		D3DDDI_RESOURCEFLAGS flags = {};
		flags.RenderTarget = 1;
		flags.ZBuffer = 1;
		flags.DMap = 1;
		flags.Points = 1;
		flags.RtPatches = 1;
		flags.NPatches = 1;
		flags.Video = 1;
		flags.CaptureBuffer = 1;
		flags.Primary = 1;
		flags.Texture = 1;
		flags.CubeMap = 1;
		flags.VertexBuffer = 1;
		flags.IndexBuffer = 1;
		flags.DecodeRenderTarget = 1;
		flags.DecodeCompressedBuffer = 1;
		flags.VideoProcessRenderTarget = 1;
		flags.Overlay = 1;
		flags.TextApi = 1;
		return flags;
	}

	void heapFree(void* p)
	{
		HeapFree(GetProcessHeap(), 0, p);
	}

	void splitToTiles(D3DDDIARG_CREATERESOURCE& data, const UINT tileWidth, const UINT tileHeight)
	{
		static std::vector<D3DDDI_SURFACEINFO> tiles;
		tiles.clear();

		const UINT bytesPerPixel = D3dDdi::getFormatInfo(data.Format).bytesPerPixel;

		for (UINT y = 0; y < data.pSurfList[0].Height; y += tileHeight)
		{
			for (UINT x = 0; x < data.pSurfList[0].Width; x += tileWidth)
			{
				D3DDDI_SURFACEINFO tile = {};
				tile.Width = min(data.pSurfList[0].Width - x, tileWidth);
				tile.Height = min(data.pSurfList[0].Height - y, tileHeight);
				tile.pSysMem = static_cast<const unsigned char*>(data.pSurfList[0].pSysMem) +
					y * data.pSurfList[0].SysMemPitch + x * bytesPerPixel;
				tile.SysMemPitch = data.pSurfList[0].SysMemPitch;
				tiles.push_back(tile);
			}
		}

		data.SurfCount = tiles.size();
		data.pSurfList = tiles.data();
		data.Flags.Texture = 0;
	}

	D3DDDIARG_CREATERESOURCE2 upgradeResourceData(const D3DDDIARG_CREATERESOURCE& data)
	{
		D3DDDIARG_CREATERESOURCE2 data2 = {};
		reinterpret_cast<D3DDDIARG_CREATERESOURCE&>(data2) = data;
		return data2;
	}
}

namespace D3dDdi
{
	Resource::Data::Data()
		: D3DDDIARG_CREATERESOURCE2{}
	{
	}

	Resource::Data::Data(const D3DDDIARG_CREATERESOURCE& data)
		: Data(upgradeResourceData(data))
	{
	}

	Resource::Data::Data(const D3DDDIARG_CREATERESOURCE2& data)
		: D3DDDIARG_CREATERESOURCE2(data)
	{
		surfaceData.reserve(data.SurfCount);
		for (UINT i = 0; i < data.SurfCount; ++i)
		{
			surfaceData.push_back(data.pSurfList[i]);
		}
		pSurfList = surfaceData.data();
	}

	template <typename Arg>
	Resource::Resource(Device& device, Arg& data, HRESULT(APIENTRY* createResourceFunc)(HANDLE, Arg*))
		: m_device(device)
		, m_handle(nullptr)
		, m_origData(data)
		, m_fixedData(data)
		, m_lockBuffer(nullptr, &heapFree)
		, m_lockResource(nullptr, ResourceDeleter(device))
	{
		if (m_origData.Flags.VertexBuffer &&
			m_origData.Flags.MightDrawFromLocked &&
			D3DDDIPOOL_SYSTEMMEM != m_origData.Pool)
		{
			throw HResultException(E_FAIL);
		}

		if (Config::palettizedTextures &&
			D3DDDIFMT_P8 == m_origData.Format &&
			m_origData.Flags.Texture &&
			!m_origData.Flags.CubeMap &&
			D3DDDIPOOL_SYSTEMMEM != m_origData.Pool)
		{
			initPalettizedTexture();
		}

		fixResourceData(device, reinterpret_cast<D3DDDIARG_CREATERESOURCE&>(m_fixedData));
		if (m_fixedData.pSurfList != m_fixedData.surfaceData.data())
		{
			// Split into tiles: the list was built in a buffer the next split reuses, while this
			// resource keeps reading it (locks, blits), so it gets its own copy.
			m_fixedData.surfaceData.assign(m_fixedData.pSurfList, m_fixedData.pSurfList + m_fixedData.SurfCount);
			m_fixedData.pSurfList = m_fixedData.surfaceData.data();
		}
		m_formatInfo = getFormatInfo(m_fixedData.Format);

		HRESULT result = createResourceFunc(device, reinterpret_cast<Arg*>(&m_fixedData));
		if (FAILED(result) &&
			D3DDDIFMT_P8 == m_fixedData.Format &&
			D3DDDIPOOL_SYSTEMMEM == m_fixedData.Pool &&
			m_fixedData.Flags.Texture)
		{
			// The driver may refuse 8-bit textures even in system memory; such surfaces are only ever
			// read by the CPU (palettized texture emulation), so create them as plain surfaces.
			m_fixedData.Flags.Texture = 0;
			result = createResourceFunc(device, reinterpret_cast<Arg*>(&m_fixedData));
		}
		if (FAILED(result))
		{
			throw HResultException(result);
		}
		m_handle = m_fixedData.hResource;

		if (m_palettized)
		{
			LOG_VERBOSE << "Palettized texture emulated: " << m_origData.pSurfList[0].Width << 'x'
				<< m_origData.pSurfList[0].Height << ", " << m_origData.SurfCount << " level(s)";
			for (UINT i = 0; i < m_palettized->levels.size(); ++i)
			{
				uploadPalettizedLevel(i);
			}
		}

		if (D3DDDIPOOL_SYSTEMMEM == m_fixedData.Pool &&
			0 != m_formatInfo.bytesPerPixel)
		{
			m_lockData.resize(m_fixedData.SurfCount);
			for (UINT i = 0; i < m_fixedData.SurfCount; ++i)
			{
				m_lockData[i].data = const_cast<void*>(m_fixedData.pSurfList[i].pSysMem);
				m_lockData[i].pitch = m_fixedData.pSurfList[i].SysMemPitch;
				m_lockData[i].isSysMemUpToDate = true;
			}
		}

		createLockResource();
		data.hResource = m_fixedData.hResource;
	}

	Resource::Resource(Device& device, D3DDDIARG_CREATERESOURCE& data)
		: Resource(device, data, device.getOrigVtable().pfnCreateResource)
	{
	}

	Resource::Resource(Device& device, D3DDDIARG_CREATERESOURCE2& data)
		: Resource(device, data, device.getOrigVtable().pfnCreateResource2)
	{
	}

	HRESULT Resource::blt(D3DDDIARG_BLT data)
	{
		if (!isValidRect(data.DstSubResourceIndex, data.DstRect))
		{
			return S_OK;
		}

		auto srcResource = m_device.getResource(data.hSrcResource);
		if (m_palettized || (srcResource && srcResource->m_palettized))
		{
			if (srcResource && !srcResource->isValidRect(data.SrcSubResourceIndex, data.SrcRect))
			{
				return S_OK;
			}
			return palettizedBlt(data, srcResource);
		}

		if (srcResource)
		{
			if (!srcResource->isValidRect(data.SrcSubResourceIndex, data.SrcRect))
			{
				return S_OK;
			}

			if (D3DDDIPOOL_SYSTEMMEM == m_fixedData.Pool &&
				D3DDDIPOOL_SYSTEMMEM == srcResource->m_fixedData.Pool)
			{
				return m_device.getOrigVtable().pfnBlt(m_device, &data);
			}
		}

		if (isOversized())
		{
			m_device.prepareForRendering(data.hSrcResource, data.SrcSubResourceIndex, true);
			return splitBlt(data, data.DstSubResourceIndex, data.DstRect, data.SrcRect);
		}
		else if (srcResource)
		{
			if (srcResource->isOversized())
			{
				prepareForRendering(data.DstSubResourceIndex, false);
				return srcResource->splitBlt(data, data.SrcSubResourceIndex, data.SrcRect, data.DstRect);
			}
			else if (m_fixedData.Flags.Primary)
			{
				return presentationBlt(data, *srcResource);
			}
			else
			{
				return sysMemPreferredBlt(data, *srcResource);
			}
		}
		prepareForRendering(data.DstSubResourceIndex, false);
		return m_device.getOrigVtable().pfnBlt(m_device, &data);
	}

	HRESULT Resource::bltLock(D3DDDIARG_LOCK& data)
	{
		LOG_FUNC("Resource::bltLock", data);

		auto& lockData = m_lockData[data.SubResourceIndex];
		++Stats::g_locks;
		auto& stats = getStats();
		++stats.locks;
		stats.readOnlyLocks += data.Flags.ReadOnly;
		stats.writeOnlyLocks += data.Flags.WriteOnly;
		stats.discardLocks += data.Flags.Discard;
		stats.areaLocks += data.Flags.AreaValid;
		const auto& surface = m_fixedData.pSurfList[data.SubResourceIndex];
		if (data.Flags.AreaValid && (lockData.isVidMemUpToDate || !lockData.isSysMemUpToDate))
		{
			const unsigned long long areaBytes = static_cast<unsigned long long>(data.Area.right - data.Area.left) *
				(data.Area.bottom - data.Area.top) * m_formatInfo.bytesPerPixel;
			const unsigned long long fullBytes =
				static_cast<unsigned long long>(surface.Width) * surface.Height * m_formatInfo.bytesPerPixel;
			if (areaBytes * 4 <= fullBytes && (!lockData.isSysMemUpToDate || !data.Flags.ReadOnly))
			{
				// Each such lock costs a full readback and/or a full upload before the next GPU use.
				++Stats::g_smallLocks;
				Stats::g_smallLockBytes += areaBytes;
				Stats::g_smallLockFullBytes += fullBytes *
					((!lockData.isSysMemUpToDate ? 1 : 0) + (!data.Flags.ReadOnly ? 1 : 0));
			}
		}
		if (!lockData.isSysMemUpToDate)
		{
			if (data.Flags.Discard && !data.Flags.ReadOnly && !data.Flags.AreaValid && !data.Flags.RangeValid &&
				!data.Flags.BoxValid)
			{
				// The game discards the old contents of the whole surface, so there is nothing to read back
				// (pending write-only lock pixels are part of those old contents too).
				++Stats::g_discardedReadbacks;
				lockData.isSysMemUpToDate = true;
				lockData.hasPendingKeyedWrites = false;
			}
			else if (lockData.hasPendingKeyedWrites && data.Flags.WriteOnly && !data.Flags.ReadOnly)
			{
				// Another write-only lock before the pending writes were uploaded: keep collecting them.
			}
			else if (DWORD key = 0; !lockData.hasPendingKeyedWrites &&
				data.Flags.WriteOnly && !data.Flags.ReadOnly && getWriteOnlyLockKey(key))
			{
				// The game only writes, so instead of reading the surface back from video memory, fill the
				// system memory copy with an unlikely color. Before the next GPU use, it is uploaded with that
				// color as the source color key, so only the pixels the game wrote replace the video memory.
				DDraw::Blitter::colorFill(lockData.data, lockData.pitch, surface.Width, surface.Height,
					m_formatInfo.bytesPerPixel, key);
				lockData.hasPendingKeyedWrites = true;
				lockData.pendingWritesKey = key;
				++Stats::g_keyedWriteLocks;
			}
			else
			{
				copyToSysMem(data.SubResourceIndex);
			}
		}
		lockData.isVidMemUpToDate &= data.Flags.ReadOnly;
		lockData.qpcLastForcedLock = Time::queryPerformanceCounter();

		unsigned char* ptr = static_cast<unsigned char*>(lockData.data);
		if (data.Flags.AreaValid)
		{
			ptr += data.Area.top * lockData.pitch + data.Area.left * m_formatInfo.bytesPerPixel;
		}

		data.pSurfData = ptr;
		data.Pitch = lockData.pitch;
		++lockData.lockCount;
		return LOG_RESULT(S_OK);
	}

	HRESULT Resource::bltUnlock(const D3DDDIARG_UNLOCK& data)
	{
		LOG_FUNC("Resource::bltUnlock", data);
		if (0 != m_lockData[data.SubResourceIndex].lockCount)
		{
			--m_lockData[data.SubResourceIndex].lockCount;
		}
		return LOG_RESULT(S_OK);
	}

	void Resource::clipRect(UINT subResourceIndex, RECT& rect)
	{
		rect.left = std::max<LONG>(rect.left, 0);
		rect.top = std::max<LONG>(rect.top, 0);
		rect.right = std::min<LONG>(rect.right, m_fixedData.pSurfList[subResourceIndex].Width);
		rect.bottom = std::min<LONG>(rect.bottom, m_fixedData.pSurfList[subResourceIndex].Height);
	}

	HRESULT Resource::colorFill(D3DDDIARG_COLORFILL data)
	{
		LOG_FUNC("Resource::colorFill", data);
		clipRect(data.SubResourceIndex, data.DstRect);
		if (data.DstRect.left >= data.DstRect.right || data.DstRect.top >= data.DstRect.bottom)
		{
			return S_OK;
		}

		if (m_palettized)
		{
			auto& level = m_palettized->levels[data.SubResourceIndex];
			DDraw::Blitter::colorFill(level.indices.data() + data.DstRect.top * level.pitch + data.DstRect.left,
				level.pitch, data.DstRect.right - data.DstRect.left, data.DstRect.bottom - data.DstRect.top,
				1, data.Color & 0xFF);
			uploadPalettizedLevel(data.SubResourceIndex);
			return LOG_RESULT(S_OK);
		}

		if (m_lockResource)
		{
			auto& lockData = m_lockData[data.SubResourceIndex];
			if (lockData.isSysMemUpToDate)
			{
				auto dstBuf = static_cast<BYTE*>(lockData.data) +
					data.DstRect.top * lockData.pitch + data.DstRect.left * m_formatInfo.bytesPerPixel;

				DDraw::Blitter::colorFill(dstBuf, lockData.pitch,
					data.DstRect.right - data.DstRect.left, data.DstRect.bottom - data.DstRect.top,
					m_formatInfo.bytesPerPixel, colorConvert(m_formatInfo, data.Color));

				m_lockData[data.SubResourceIndex].isVidMemUpToDate = false;
				return LOG_RESULT(S_OK);
			}
		}
		prepareForRendering(data.SubResourceIndex, false);
		return LOG_RESULT(m_device.getOrigVtable().pfnColorFill(m_device, &data));
	}

	HRESULT Resource::copySubResource(HANDLE dstResource, HANDLE srcResource, UINT subResourceIndex,
		const DWORD* srcColorKey)
	{
		LOG_FUNC("Resource::copySubResource", dstResource, srcResource, subResourceIndex);
		RECT rect = {};
		rect.right = m_fixedData.pSurfList[subResourceIndex].Width;
		rect.bottom = m_fixedData.pSurfList[subResourceIndex].Height;

		D3DDDIARG_BLT data = {};
		data.hSrcResource = srcResource;
		data.SrcSubResourceIndex = subResourceIndex;
		data.SrcRect = rect;
		data.hDstResource = dstResource;
		data.DstSubResourceIndex = subResourceIndex;
		data.DstRect = rect;
		if (srcColorKey)
		{
			data.Flags.SrcColorKey = 1;
			data.ColorKey = *srcColorKey;
		}

		const long long qpcStart = Time::queryPerformanceCounter();
		HRESULT result = m_device.getOrigVtable().pfnBlt(m_device, &data);
		if (FAILED(result))
		{
			LOG_ONCE("ERROR: Resource::copySubResource failed: " << Compat::hex(result));
		}

		D3DDDIARG_LOCK lock = {};
		lock.hResource = m_lockResource.get();
		lock.SubResourceIndex = subResourceIndex;
		lock.Flags.NotifyOnly = 1;
		m_device.getOrigVtable().pfnLock(m_device, &lock);

		D3DDDIARG_UNLOCK unlock = {};
		unlock.hResource = m_lockResource.get();
		unlock.SubResourceIndex = subResourceIndex;
		unlock.Flags.NotifyOnly = 1;
		m_device.getOrigVtable().pfnUnlock(m_device, &unlock);

		// Timed up to here: the lock of the system memory copy is where a readback waits for the GPU.
		const bool isReadback = dstResource == m_lockResource.get();
		const unsigned long long bytes = static_cast<unsigned long long>(rect.right) * rect.bottom * m_formatInfo.bytesPerPixel;
		const long long qpcTime = Time::queryPerformanceCounter() - qpcStart;
		for (auto transfer : { isReadback ? &Stats::g_readbacks : &Stats::g_uploads,
			isReadback ? &getStats().readbacks : &getStats().uploads })
		{
			++transfer->count;
			transfer->bytes += bytes;
			transfer->qpcTime += qpcTime;
		}

		return LOG_RESULT(result);
	}

	void Resource::copyToSysMem(UINT subResourceIndex)
	{
		if (m_lockData[subResourceIndex].hasPendingKeyedWrites)
		{
			copyToVidMem(subResourceIndex);
		}
		copySubResource(m_lockResource.get(), m_handle, subResourceIndex);
		m_lockData[subResourceIndex].isSysMemUpToDate = true;
	}

	void Resource::copyToVidMem(UINT subResourceIndex)
	{
		auto& lockData = m_lockData[subResourceIndex];
		if (lockData.hasPendingKeyedWrites)
		{
			// Only the pixels written during write-only locks; the rest still holds the key color. The key
			// is the one used for the fill, even if the conditions for using it have changed since.
			copySubResource(m_handle, m_lockResource.get(), subResourceIndex, &lockData.pendingWritesKey);
			lockData.hasPendingKeyedWrites = false;
			lockData.isVidMemUpToDate = true;
			return;
		}
		copySubResource(m_handle, m_lockResource.get(), subResourceIndex);
		m_lockData[subResourceIndex].isVidMemUpToDate = true;
	}

	void Resource::createGdiLockResource()
	{
		auto gdiSurfaceDesc(Gdi::VirtualScreen::getSurfaceDesc(D3dDdi::KernelModeThunks::getMonitorRect()));
		if (!gdiSurfaceDesc.lpSurface)
		{
			return;
		}

		D3DDDI_SURFACEINFO surfaceInfo = {};
		surfaceInfo.Width = gdiSurfaceDesc.dwWidth;
		surfaceInfo.Height = gdiSurfaceDesc.dwHeight;
		surfaceInfo.pSysMem = gdiSurfaceDesc.lpSurface;
		surfaceInfo.SysMemPitch = gdiSurfaceDesc.lPitch;

		m_lockData.resize(m_fixedData.SurfCount);
		createSysMemResource({ surfaceInfo });
		if (m_lockResource)
		{
			m_lockData[0].isVidMemUpToDate = false;
		}
		else
		{
			m_lockData.clear();
		}
	}

	void Resource::createLockResource()
	{
		D3DDDI_RESOURCEFLAGS flags = {};
		flags.Value = g_resourceTypeFlags;
		flags.RenderTarget = 0;
		if (D3DDDIPOOL_SYSTEMMEM == m_fixedData.Pool ||
			0 == m_formatInfo.bytesPerPixel ||
			0 != (m_fixedData.Flags.Value & flags.Value))
		{
			return;
		}

		std::vector<D3DDDI_SURFACEINFO> surfaceInfo(m_fixedData.SurfCount);
		for (UINT i = 0; i < m_fixedData.SurfCount; ++i)
		{
			surfaceInfo[i].Width = m_fixedData.pSurfList[i].Width;
			surfaceInfo[i].Height = m_fixedData.pSurfList[i].Height;
			surfaceInfo[i].SysMemPitch = (surfaceInfo[i].Width * m_formatInfo.bytesPerPixel + 3) & ~3;
			if (i != 0)
			{
				std::uintptr_t offset = reinterpret_cast<std::uintptr_t>(surfaceInfo[i - 1].pSysMem) +
					((surfaceInfo[i - 1].SysMemPitch * surfaceInfo[i - 1].Height + 15) & ~15);
				surfaceInfo[i].pSysMem = reinterpret_cast<void*>(offset);
			}
		}

		std::uintptr_t bufferSize = reinterpret_cast<std::uintptr_t>(surfaceInfo.back().pSysMem) +
			surfaceInfo.back().SysMemPitch * surfaceInfo.back().Height + 8;
		m_lockBuffer.reset(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bufferSize));
		if (!m_lockBuffer)
		{
			return;  // (out of memory: no system memory copy, as when the driver refuses one)
		}

		BYTE* bufferStart = static_cast<BYTE*>(m_lockBuffer.get());
		if (0 == reinterpret_cast<std::uintptr_t>(bufferStart) % 16)
		{
			bufferStart += 8;
		}

		for (UINT i = 0; i < m_fixedData.SurfCount; ++i)
		{
			surfaceInfo[i].pSysMem = bufferStart + reinterpret_cast<uintptr_t>(surfaceInfo[i].pSysMem);
		}

		createSysMemResource(surfaceInfo);
		if (!m_lockResource)
		{
			m_lockBuffer.reset();
			m_lockData.clear();
		}
	}

	void Resource::createSysMemResource(const std::vector<D3DDDI_SURFACEINFO>& surfaceInfo)
	{
		LOG_FUNC("Resource::createSysMemResource", Compat::array(surfaceInfo.data(), surfaceInfo.size()));
		D3DDDIARG_CREATERESOURCE2 data = {};
		data.Format = m_fixedData.Format;
		data.Pool = D3DDDIPOOL_SYSTEMMEM;
		data.pSurfList = surfaceInfo.data();
		data.SurfCount = surfaceInfo.size();
		data.Rotation = D3DDDI_ROTATION_IDENTITY;

		HRESULT result = m_device.createPrivateResource(data);
		if (SUCCEEDED(result))
		{
			m_lockResource.reset(data.hResource);
			m_lockData.resize(surfaceInfo.size());
			auto qpcLastForcedLock = Time::queryPerformanceCounter() - Time::msToQpc(Config::evictionTimeout);
			for (std::size_t i = 0; i < surfaceInfo.size(); ++i)
			{
				m_lockData[i].data = const_cast<void*>(surfaceInfo[i].pSysMem);
				m_lockData[i].pitch = surfaceInfo[i].SysMemPitch;
				m_lockData[i].qpcLastForcedLock = qpcLastForcedLock;
				m_lockData[i].isSysMemUpToDate = true;
				m_lockData[i].isVidMemUpToDate = true;
			}
		}

#ifdef DEBUGLOGS
		LOG_RESULT(m_lockResource.get());
#endif
	}

	void* Resource::getLockPtr(UINT subResourceIndex)
	{
		return m_lockData.empty() ? nullptr : m_lockData[subResourceIndex].data;
	}

	bool Resource::isOversized() const
	{
		return m_fixedData.SurfCount != m_origData.SurfCount;
	}

	bool Resource::isValidRect(UINT subResourceIndex, const RECT& rect)
	{
		return rect.left >= 0 && rect.top >= 0 && rect.left < rect.right && rect.top < rect.bottom &&
			rect.right <= static_cast<LONG>(m_fixedData.pSurfList[subResourceIndex].Width) &&
			rect.bottom <= static_cast<LONG>(m_fixedData.pSurfList[subResourceIndex].Height);
	}

	HRESULT Resource::lock(D3DDDIARG_LOCK& data)
	{
		if (m_palettized)
		{
			auto& level = m_palettized->levels[data.SubResourceIndex];
			BYTE* ptr = level.indices.data();
			if (data.Flags.AreaValid)
			{
				ptr += data.Area.top * level.pitch + data.Area.left;
			}
			data.pSurfData = ptr;
			data.Pitch = level.pitch;
			if (!data.Flags.ReadOnly)
			{
				level.isDirty = true;
			}
			return S_OK;
		}

		if (isOversized())
		{
			if (0 != data.SubResourceIndex ||
				data.Flags.RangeValid || data.Flags.AreaValid || data.Flags.BoxValid)
			{
				LOG_ONCE("WARNING: Unsupported lock of oversized resource: " << data);
				return m_device.getOrigVtable().pfnLock(m_device, &data);
			}
			return splitLock(data, m_device.getOrigVtable().pfnLock);
		}

		if (m_lockResource)
		{
			return bltLock(data);
		}

		return m_device.getOrigVtable().pfnLock(m_device, &data);
	}

	void Resource::prepareForGdiRendering(bool isReadOnly)
	{
		if (!m_lockResource)
		{
			return;
		}

		if (!m_lockData[0].isSysMemUpToDate)
		{
			copyToSysMem(0);
		}
		m_lockData[0].isVidMemUpToDate &= isReadOnly;
		m_lockData[0].qpcLastForcedLock = Time::queryPerformanceCounter();
	}

	void Resource::prepareForRendering(UINT subResourceIndex, bool isReadOnly)
	{
		if (m_lockResource && 0 == m_lockData[subResourceIndex].lockCount)
		{
			if (!m_lockData[subResourceIndex].isVidMemUpToDate)
			{
				copyToVidMem(subResourceIndex);
			}
			m_lockData[subResourceIndex].isSysMemUpToDate &= isReadOnly;
		}
	}

	HRESULT Resource::presentationBlt(const D3DDDIARG_BLT& data, Resource& srcResource)
	{
		if (D3DDDIFMT_P8 == srcResource.m_origData.Format)
		{
			if (data.SrcSubResourceIndex >= srcResource.m_lockData.size() ||
				!srcResource.m_lockData[data.SrcSubResourceIndex].data)
			{
				return m_device.presentScaledBlt(data, false);
			}

			auto entries(Gdi::Palette::getHardwarePalette());
			DWORD pal[256] = {};
			if (entries.size() >= 256)
			{
				Device::convertPaletteEntries(pal, entries.data(), 256);
			}

			// Windows drawn by GDI (dialogs etc.) are shown with GDI's own system palette, which keeps
			// the standard static colors even when the game has overwritten them.
			const auto gdiWindowRects(&srcResource == Device::getGdiResource()
				? Gdi::Palette::getGdiWindowRects() : std::vector<RECT>());
			DWORD sysPal[256] = {};
			bool isDifferent = false;
			if (!gdiWindowRects.empty())
			{
				auto sysEntries(Gdi::Palette::getSystemPalette());
				if (sysEntries.size() >= 256)
				{
					Device::convertPaletteEntries(sysPal, sysEntries.data(), 256);
					isDifferent = (0 != memcmp(sysPal, pal, sizeof(pal)));
				}
			}

			if (data.SrcRect.left < 0 || data.SrcRect.top < 0 ||
				data.SrcRect.right <= data.SrcRect.left || data.SrcRect.bottom <= data.SrcRect.top ||
				data.DstRect.right <= data.DstRect.left || data.DstRect.bottom <= data.DstRect.top ||
				data.DstSubResourceIndex >= m_fixedData.SurfCount)
			{
				return S_OK;
			}

			auto& srcLockData = srcResource.m_lockData[data.SrcSubResourceIndex];
			const UINT sw = static_cast<UINT>(data.SrcRect.right - data.SrcRect.left);
			const UINT sh = static_cast<UINT>(data.SrcRect.bottom - data.SrcRect.top);
			const UINT dw = static_cast<UINT>(data.DstRect.right - data.DstRect.left);
			const UINT dh = static_cast<UINT>(data.DstRect.bottom - data.DstRect.top);
			const BYTE* srcPtr = static_cast<const BYTE*>(srcLockData.data) +
				data.SrcRect.top * srcLockData.pitch + data.SrcRect.left;

			if (dw != sw || dh != sh)
			{
				HANDLE p8Vid = m_device.convertP8ToVidMem(sw, sh, srcPtr, srcLockData.pitch, pal,
					gdiWindowRects, data.SrcRect.left, data.SrcRect.top, sysPal, isDifferent);
				if (p8Vid)
				{
					D3DDDIARG_BLT scaledData = data;
					scaledData.hSrcResource = p8Vid;
					scaledData.SrcSubResourceIndex = 0;
					scaledData.SrcRect = { 0, 0, static_cast<LONG>(sw), static_cast<LONG>(sh) };
					return m_device.presentScaledBlt(scaledData, true);
				}
			}

			D3DDDIARG_LOCK lock = {};
			lock.hResource = m_handle;
			lock.SubResourceIndex = data.DstSubResourceIndex;
			HRESULT result = m_device.getOrigVtable().pfnLock(m_device, &lock);
			if (FAILED(result))
			{
				return result;
			}

			const LONG dstW = static_cast<LONG>(m_fixedData.pSurfList[data.DstSubResourceIndex].Width);
			const LONG dstH = static_cast<LONG>(m_fixedData.pSurfList[data.DstSubResourceIndex].Height);
			const LONG dstLeft = (std::max)(data.DstRect.left, 0L);
			const LONG dstTop = (std::max)(data.DstRect.top, 0L);
			const LONG dstRight = (std::min)(data.DstRect.left + static_cast<LONG>(sw), dstW);
			const LONG dstBottom = (std::min)(data.DstRect.top + static_cast<LONG>(sh), dstH);
			if (dstLeft < dstRight && dstTop < dstBottom)
			{
				const UINT skipX = static_cast<UINT>(dstLeft - data.DstRect.left);
				const UINT skipY = static_cast<UINT>(dstTop - data.DstRect.top);
				DWORD* dstPtr = reinterpret_cast<DWORD*>(
					static_cast<BYTE*>(lock.pSurfData) + dstTop * lock.Pitch) + dstLeft;
				Device::convertP8Buffer(dstPtr, lock.Pitch,
					srcPtr + skipY * srcLockData.pitch + skipX, srcLockData.pitch,
					static_cast<UINT>(dstRight - dstLeft), static_cast<UINT>(dstBottom - dstTop),
					pal, gdiWindowRects, data.SrcRect.left + static_cast<LONG>(skipX),
					data.SrcRect.top + static_cast<LONG>(skipY), sysPal, isDifferent);
			}

			D3DDDIARG_UNLOCK unlock = {};
			unlock.hResource = m_handle;
			unlock.SubResourceIndex = data.DstSubResourceIndex;
			return m_device.getOrigVtable().pfnUnlock(m_device, &unlock);
		}

		if (srcResource.m_lockResource &&
			(srcResource.m_lockData[data.SrcSubResourceIndex].isSysMemUpToDate ||
				srcResource.m_lockData[data.SrcSubResourceIndex].hasPendingKeyedWrites))
		{
			srcResource.copyToVidMem(data.SrcSubResourceIndex);
		}
		return m_device.presentScaledBlt(data, false);
	}

	void Resource::setAsGdiResource(bool isGdiResource)
	{
		// Pixels from write-only locks exist only in the system memory copy that is about to be replaced.
		for (UINT i = 0; i < m_lockData.size(); ++i)
		{
			if (m_lockResource && m_lockData[i].hasPendingKeyedWrites && 0 == m_lockData[i].lockCount)
			{
				copyToVidMem(i);
			}
		}

		m_lockResource.reset();
		m_lockData.clear();
		m_lockBuffer.reset();
		if (isGdiResource)
		{
			createGdiLockResource();
		}
		else
		{
			createLockResource();
		}
	}

	HRESULT Resource::splitBlt(D3DDDIARG_BLT& data, UINT& subResourceIndex, RECT& rect, RECT& otherRect)
	{
		LOG_FUNC("Resource::splitBlt", data, subResourceIndex, rect, otherRect);

		if (0 != subResourceIndex ||
			data.SrcRect.right - data.SrcRect.left != data.DstRect.right - data.DstRect.left ||
			data.SrcRect.bottom - data.SrcRect.top != data.DstRect.bottom - data.DstRect.top ||
			data.Flags.MirrorLeftRight ||
			data.Flags.MirrorUpDown ||
			data.Flags.Rotate)
		{
			LOG_ONCE("WARNING: Unsupported blt of oversized resource: " << data);
			return LOG_RESULT(m_device.getOrigVtable().pfnBlt(m_device, &data));
		}

		const auto& caps = m_device.getAdapter().getD3dExtendedCaps();
		const auto tilesPerRow = divCeil(m_origData.pSurfList[0].Width, caps.dwMaxTextureWidth);

		const RECT origRect = rect;
		const POINT otherRectOffset = { otherRect.left - rect.left, otherRect.top - rect.top };

		POINT tilePos = {};
		tilePos.y = rect.top / static_cast<LONG>(caps.dwMaxTextureHeight);

		RECT tileRect = {};
		tileRect.top = tilePos.y * caps.dwMaxTextureHeight;
		tileRect.bottom = tileRect.top + caps.dwMaxTextureHeight;

		while (tileRect.top < origRect.bottom)
		{
			tilePos.x = origRect.left / static_cast<LONG>(caps.dwMaxTextureWidth);
			tileRect.left = tilePos.x * caps.dwMaxTextureWidth;
			tileRect.right = tileRect.left + caps.dwMaxTextureWidth;

			while (tileRect.left < origRect.right)
			{
				IntersectRect(&rect, &tileRect, &origRect);
				otherRect = rect;
				OffsetRect(&otherRect, otherRectOffset.x, otherRectOffset.y);
				OffsetRect(&rect, -tileRect.left, -tileRect.top);
				subResourceIndex = tilePos.y * tilesPerRow + tilePos.x;

				HRESULT result = m_device.getOrigVtable().pfnBlt(m_device, &data);
				if (FAILED(result))
				{
					return LOG_RESULT(result);
				}

				++tilePos.x;
				tileRect.left += caps.dwMaxTextureWidth;
				tileRect.right += caps.dwMaxTextureWidth;
			}

			++tilePos.y;
			tileRect.top += caps.dwMaxTextureHeight;
			tileRect.bottom += caps.dwMaxTextureHeight;
		}

		return LOG_RESULT(S_OK);
	}

	bool Resource::getWriteOnlyLockKey(DWORD& key) const
	{
		// Only for plain RGB formats, and for surfaces with their own system memory copy. The GDI surface's
		// copy is the virtual screen; in fullscreen modes all GDI access to it first uploads the pending
		// writes and reads it back, and it is not presented directly, so it can be used there too.
		// (Flipping games lock it as their back buffer every other frame.)
		if (!Config::fastWriteOnlyLocks || !m_device.isSrcColorKeySupported() ||
			!m_lockBuffer && !(this == Device::getGdiResource() && DDraw::RealPrimarySurface::isFullScreen()))
		{
			return false;
		}
		switch (m_fixedData.Format)
		{
		case D3DDDIFMT_X8R8G8B8: key = 0x00F10DE3; return true;
		case D3DDDIFMT_R5G6B5: key = 0xF06B; return true;
		case D3DDDIFMT_X1R5G5B5: key = 0x7835; return true;
		default: return false;
		}
	}

	Stats::Entry& Resource::getStats()
	{
		if (!m_stats)
		{
			const auto& flags = m_fixedData.Flags;
			char key[128] = {};
			snprintf(key, sizeof(key), "%ux%u format %u%s%s%s%s%s", m_fixedData.pSurfList[0].Width, m_fixedData.pSurfList[0].Height,
				static_cast<UINT>(m_fixedData.Format),
				flags.Primary ? " primary" : "", flags.RenderTarget ? " render target" : "",
				flags.Texture ? " texture" : "", flags.ZBuffer ? " z-buffer" : "", flags.Overlay ? " overlay" : "");
			m_stats = &Stats::getEntry(key);
		}
		return *m_stats;
	}

	HRESULT Resource::sysMemPreferredBlt(const D3DDDIARG_BLT& data, Resource& srcResource)
	{
		if (m_fixedData.Format == srcResource.m_fixedData.Format &&
			!m_lockData.empty() &&
			!srcResource.m_lockData.empty())
		{
			auto& dstLockData = m_lockData[data.DstSubResourceIndex];
			auto& srcLockData = srcResource.m_lockData[data.SrcSubResourceIndex];

			bool isSysMemBltPreferred = true;
			auto now = Time::queryPerformanceCounter();
			if (D3DDDIFMT_P8 != m_fixedData.Format)
			{
				if (data.Flags.MirrorLeftRight || data.Flags.MirrorUpDown ||
					(data.Flags.SrcColorKey && !m_device.isSrcColorKeySupported()))
				{
					dstLockData.qpcLastForcedLock = now;
					srcLockData.qpcLastForcedLock = now;
				}
				else
				{
					isSysMemBltPreferred = dstLockData.isSysMemUpToDate &&
						Time::qpcToMs(now - dstLockData.qpcLastForcedLock) <= Config::evictionTimeout;
				}
			}

			if (isSysMemBltPreferred)
			{
				if (!dstLockData.isSysMemUpToDate)
				{
					copyToSysMem(data.DstSubResourceIndex);
				}
				dstLockData.isVidMemUpToDate = false;

				if (!srcLockData.isSysMemUpToDate)
				{
					srcResource.copyToSysMem(data.SrcSubResourceIndex);
				}

				auto dstBuf = static_cast<BYTE*>(dstLockData.data) +
					data.DstRect.top * dstLockData.pitch + data.DstRect.left * m_formatInfo.bytesPerPixel;
				auto srcBuf = static_cast<const BYTE*>(srcLockData.data) +
					data.SrcRect.top * srcLockData.pitch + data.SrcRect.left * m_formatInfo.bytesPerPixel;

				DDraw::Blitter::blt(
					dstBuf,
					dstLockData.pitch,
					data.DstRect.right - data.DstRect.left,
					data.DstRect.bottom - data.DstRect.top,
					srcBuf,
					srcLockData.pitch,
					(1 - 2 * data.Flags.MirrorLeftRight) * (data.SrcRect.right - data.SrcRect.left),
					(1 - 2 * data.Flags.MirrorUpDown) * (data.SrcRect.bottom - data.SrcRect.top),
					m_formatInfo.bytesPerPixel,
					data.Flags.DstColorKey ? reinterpret_cast<const DWORD*>(&data.ColorKey) : nullptr,
					data.Flags.SrcColorKey ? reinterpret_cast<const DWORD*>(&data.ColorKey) : nullptr);

				return S_OK;
			}
		}

		prepareForRendering(data.DstSubResourceIndex, false);
		srcResource.prepareForRendering(data.SrcSubResourceIndex, true);
		return m_device.getOrigVtable().pfnBlt(m_device, &data);
	}

	template <typename Arg>
	HRESULT Resource::splitLock(Arg& data, HRESULT(APIENTRY *lockFunc)(HANDLE, Arg*))
	{
		LOG_FUNC("Resource::splitLock", data, lockFunc);
		typename std::remove_const<Arg>::type tmpData = data;
		HRESULT result = lockFunc(m_device, &data);
		if (SUCCEEDED(result))
		{
			for (UINT i = 1; i < m_fixedData.SurfCount; ++i)
			{
				tmpData.SubResourceIndex = i;
				lockFunc(m_device, &tmpData);
			}
		}
		return LOG_RESULT(result);
	}

	HRESULT Resource::unlock(const D3DDDIARG_UNLOCK& data)
	{
		if (m_palettized)
		{
			if (m_palettized->levels[data.SubResourceIndex].isDirty)
			{
				uploadPalettizedLevel(data.SubResourceIndex);
			}
			return S_OK;
		}

		if (isOversized())
		{
			if (0 != data.SubResourceIndex)
			{
				LOG_ONCE("WARNING: Unsupported unlock of oversized resource: " << data);
				return m_device.getOrigVtable().pfnUnlock(m_device, &data);
			}
			return splitLock(data, m_device.getOrigVtable().pfnUnlock);
		}
		else if (m_lockResource)
		{
			return bltUnlock(data);
		}

		return m_device.getOrigVtable().pfnUnlock(m_device, &data);
	}

	DWORD Resource::getPalettizedColorKey(UINT index)
	{
		index &= 0xFF;
		if (static_cast<int>(index) != m_palettized->colorKeyIndex)
		{
			m_palettized->colorKeyIndex = index;
			for (UINT i = 0; i < m_palettized->levels.size(); ++i)
			{
				uploadPalettizedLevel(i);
			}
		}
		const DWORD* palette = m_device.getPalette(m_palettized->paletteHandle);
		return palette ? (palette[index] & 0xFFFFFF) : 0;
	}

	bool Resource::getIndexData(UINT subResourceIndex, BYTE*& data, UINT& pitch, UINT& width, UINT& height)
	{
		if (m_palettized)
		{
			if (subResourceIndex >= m_palettized->levels.size())
			{
				return false;
			}
			auto& level = m_palettized->levels[subResourceIndex];
			data = level.indices.data();
			pitch = level.pitch;
			width = level.width;
			height = level.height;
			return true;
		}

		if (D3DDDIFMT_P8 != m_fixedData.Format || isOversized() ||
			subResourceIndex >= m_lockData.size() || !m_lockData[subResourceIndex].data)
		{
			return false;
		}

		auto& lockData = m_lockData[subResourceIndex];
		if (m_lockResource && !lockData.isSysMemUpToDate)
		{
			copyToSysMem(subResourceIndex);
		}
		data = static_cast<BYTE*>(lockData.data);
		pitch = lockData.pitch;
		width = m_fixedData.pSurfList[subResourceIndex].Width;
		height = m_fixedData.pSurfList[subResourceIndex].Height;
		return true;
	}

	UINT Resource::getPaletteHandle() const
	{
		return m_palettized ? m_palettized->paletteHandle : 0;
	}

	void Resource::initPalettizedTexture()
	{
		m_palettized = std::make_unique<PalettizedData>();
		m_palettized->paletteHandle = 0;
		m_palettized->colorKeyIndex = -1;
		m_palettized->levels.resize(m_origData.SurfCount);

		for (UINT i = 0; i < m_origData.SurfCount; ++i)
		{
			const auto& surface = m_origData.pSurfList[i];
			auto& level = m_palettized->levels[i];
			level.width = surface.Width;
			level.height = surface.Height;
			level.pitch = (surface.Width + 3) & ~3;
			level.indices.assign(level.pitch * level.height, 0);
			level.isDirty = false;

			if (surface.pSysMem)
			{
				for (UINT y = 0; y < level.height; ++y)
				{
					memcpy(level.indices.data() + y * level.pitch,
						static_cast<const BYTE*>(surface.pSysMem) + y * surface.SysMemPitch, level.width);
				}
			}

			m_fixedData.surfaceData[i].pSysMem = nullptr;
			m_fixedData.surfaceData[i].SysMemPitch = 0;
		}

		m_fixedData.Format = D3DDDIFMT_X8R8G8B8;
	}

	void Resource::onPaletteUpdated()
	{
		for (UINT i = 0; i < m_palettized->levels.size(); ++i)
		{
			uploadPalettizedLevel(i);
		}
	}

	HRESULT Resource::palettizedBlt(const D3DDDIARG_BLT& data, Resource* srcResource)
	{
		BYTE* dst = nullptr;
		UINT dstPitch = 0;
		UINT dstWidth = 0;
		UINT dstHeight = 0;
		BYTE* src = nullptr;
		UINT srcPitch = 0;
		UINT srcWidth = 0;
		UINT srcHeight = 0;

		if (!srcResource ||
			!getIndexData(data.DstSubResourceIndex, dst, dstPitch, dstWidth, dstHeight) ||
			!srcResource->getIndexData(data.SrcSubResourceIndex, src, srcPitch, srcWidth, srcHeight))
		{
			LOG_ONCE("WARNING: Unsupported blt involving an emulated palettized texture");
			return m_device.getOrigVtable().pfnBlt(m_device, &data);
		}

		DDraw::Blitter::blt(
			dst + data.DstRect.top * dstPitch + data.DstRect.left,
			dstPitch,
			data.DstRect.right - data.DstRect.left,
			data.DstRect.bottom - data.DstRect.top,
			src + data.SrcRect.top * srcPitch + data.SrcRect.left,
			srcPitch,
			(1 - 2 * data.Flags.MirrorLeftRight) * (data.SrcRect.right - data.SrcRect.left),
			(1 - 2 * data.Flags.MirrorUpDown) * (data.SrcRect.bottom - data.SrcRect.top),
			1,
			data.Flags.DstColorKey ? reinterpret_cast<const DWORD*>(&data.ColorKey) : nullptr,
			data.Flags.SrcColorKey ? reinterpret_cast<const DWORD*>(&data.ColorKey) : nullptr);

		if (m_palettized)
		{
			uploadPalettizedLevel(data.DstSubResourceIndex);
		}
		else if (m_lockResource)
		{
			m_lockData[data.DstSubResourceIndex].isVidMemUpToDate = false;
		}
		return S_OK;
	}

	HRESULT Resource::palettizedTexBlt(const POINT& dstPoint, HANDLE srcResourceHandle, const RECT& srcRect)
	{
		auto srcResource = m_device.getResource(srcResourceHandle);
		BYTE* src = nullptr;
		UINT srcPitch = 0;
		UINT srcWidth = 0;
		UINT srcHeight = 0;
		if (!srcResource || !srcResource->getIndexData(0, src, srcPitch, srcWidth, srcHeight))
		{
			LOG_ONCE("WARNING: Unsupported texture load into an emulated palettized texture");
			return E_FAIL;
		}

		// If the source has more mip levels than the destination, start from the source level
		// that matches the destination's top level (as IDirect3DDevice7::Load does).
		const UINT srcLevelCount = srcResource->m_palettized
			? srcResource->m_palettized->levels.size() : srcResource->m_fixedData.SurfCount;
		UINT srcLevelOffset = 0;
		if (0 == srcRect.left && 0 == srcRect.top &&
			static_cast<UINT>(srcRect.right) == srcWidth && static_cast<UINT>(srcRect.bottom) == srcHeight)
		{
			while (srcLevelOffset + 1 < srcLevelCount && srcWidth > m_palettized->levels[0].width)
			{
				++srcLevelOffset;
				if (!srcResource->getIndexData(srcLevelOffset, src, srcPitch, srcWidth, srcHeight))
				{
					return E_FAIL;
				}
			}
		}

		for (UINT i = 0; i < m_palettized->levels.size() && i + srcLevelOffset < srcLevelCount; ++i)
		{
			if (!srcResource->getIndexData(i + srcLevelOffset, src, srcPitch, srcWidth, srcHeight))
			{
				break;
			}

			const UINT shift = i + srcLevelOffset;
			RECT rect = { srcRect.left >> shift, srcRect.top >> shift, srcRect.right >> shift, srcRect.bottom >> shift };
			rect.right = std::min<LONG>(std::max<LONG>(rect.right, rect.left + 1), static_cast<LONG>(srcWidth));
			rect.bottom = std::min<LONG>(std::max<LONG>(rect.bottom, rect.top + 1), static_cast<LONG>(srcHeight));

			auto& level = m_palettized->levels[i];
			const LONG x = dstPoint.x >> i;
			const LONG y = dstPoint.y >> i;
			const LONG width = std::min<LONG>(rect.right - rect.left, static_cast<LONG>(level.width) - x);
			const LONG height = std::min<LONG>(rect.bottom - rect.top, static_cast<LONG>(level.height) - y);
			if (width <= 0 || height <= 0)
			{
				break;
			}

			for (LONG row = 0; row < height; ++row)
			{
				memcpy(level.indices.data() + (y + row) * level.pitch + x,
					src + (rect.top + row) * srcPitch + rect.left, width);
			}
			uploadPalettizedLevel(i);
		}
		return S_OK;
	}

	void Resource::setPaletteHandle(UINT paletteHandle)
	{
		if (paletteHandle != m_palettized->paletteHandle)
		{
			m_palettized->paletteHandle = paletteHandle;
			onPaletteUpdated();
		}
	}

	void Resource::uploadPalettizedLevel(UINT subResourceIndex)
	{
		auto& level = m_palettized->levels[subResourceIndex];
		level.isDirty = false;

		DWORD palette[256] = {};
		const DWORD* devicePalette = m_device.getPalette(m_palettized->paletteHandle);
		if (devicePalette)
		{
			memcpy(palette, devicePalette, sizeof(palette));
		}

		// Keep the color key unique: other entries with the same color would become transparent too.
		const int key = m_palettized->colorKeyIndex;
		if (key >= 0)
		{
			for (int i = 0; i < 256; ++i)
			{
				if (i != key && palette[i] == palette[key])
				{
					palette[i] ^= 1;
				}
			}
		}

		D3DDDIARG_LOCK lock = {};
		lock.hResource = m_handle;
		lock.SubResourceIndex = subResourceIndex;
		HRESULT result = m_device.getOrigVtable().pfnLock(m_device, &lock);
		if (FAILED(result))
		{
			LOG_ONCE("ERROR: Failed to lock an emulated palettized texture: " << Compat::hex(result));
			return;
		}

		for (UINT y = 0; y < level.height; ++y)
		{
			Device::convertP8Row(reinterpret_cast<DWORD*>(static_cast<BYTE*>(lock.pSurfData) + y * lock.Pitch),
				level.indices.data() + y * level.pitch, level.width, palette);
		}

		D3DDDIARG_UNLOCK unlock = {};
		unlock.hResource = m_handle;
		unlock.SubResourceIndex = subResourceIndex;
		m_device.getOrigVtable().pfnUnlock(m_device, &unlock);
	}
}
