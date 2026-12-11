#include <Common/Log.h>
#include <D3dDdi/Device.h>
#include <D3dDdi/DynamicBuffer.h>

namespace
{
	D3DDDI_RESOURCEFLAGS getIndexBufferFlag()
	{
		D3DDDI_RESOURCEFLAGS flags = {};
		flags.IndexBuffer = 1;
		return flags;
	}

	D3DDDI_RESOURCEFLAGS getVertexBufferFlag()
	{
		D3DDDI_RESOURCEFLAGS flags = {};
		flags.VertexBuffer = 1;
		return flags;
	}
}

namespace
{
	// Devices are created several times at startup; log each buffer type and pool result only once.
	bool g_isLogged[16] = {};

#define LOG_VERBOSE_ONCE(msg, slot) \
	if (!Compat::Log::isVerbose() || g_isLogged[(slot) & 15]) {} else { g_isLogged[(slot) & 15] = true; Compat::Log() << msg; }
}

namespace D3dDdi
{
	DynamicBuffer::DynamicBuffer(Device& device, UINT size, D3DDDIFORMAT format, D3DDDI_RESOURCEFLAGS resourceFlag)
		: m_device(device)
		, m_resource(nullptr, [&](HANDLE vb) { device.getOrigVtable().pfnDestroyResource(device, vb); })
		, m_size(size)
		, m_format(format)
		, m_resourceFlag(resourceFlag)
		, m_stride(0)
		, m_pos(0)
	{
		resize(size);
	}

	void* DynamicBuffer::lock(UINT size)
	{
		D3DDDIARG_LOCK lock = {};
		lock.hResource = m_resource.get();
		lock.Range.Offset = m_pos;
		lock.Range.Size = size;
		lock.Flags.RangeValid = 1;

		if (0 == m_pos)
		{
			lock.Flags.Discard = 1;
		}
		else
		{
			lock.Flags.WriteOnly = 1;
			lock.Flags.NoOverwrite = 1;
		}

		HRESULT result = m_device.getOrigVtable().pfnLock(m_device, &lock);
		if (FAILED(result))
		{
			return nullptr;
		}
		return lock.pSurfData;
	}

	INT DynamicBuffer::load(const void* src, UINT count)
	{
		UINT size = count * m_stride;
		if (size > m_size)
		{
			return -1;  // (more than the whole buffer: the caller draws from system memory instead)
		}
		if (m_pos + size > m_size)
		{
			m_pos = 0;
		}

		UINT pos = m_pos;
		auto dst = lock(size);
		if (!dst)
		{
			return -1;
		}

		memcpy(dst, src, size);
		unlock();
		m_pos += size;
		return pos / m_stride;
	}

	void DynamicBuffer::resize(UINT size)
	{
		m_size = 0;
		if (0 == size)
		{
			m_resource.reset();
			return;
		}

		D3DDDI_SURFACEINFO surfaceInfo = {};
		surfaceInfo.Width = size;
		surfaceInfo.Height = 1;

		m_resource.reset();

		// Some drivers (e.g. Intel) reject dynamic buffers in the default video memory pool, so the
		// AGP/system-visible (non-local) and local pools are tried too before giving up.
		const D3DDDI_POOL pools[] = { D3DDDIPOOL_VIDEOMEMORY, D3DDDIPOOL_NONLOCALVIDMEM, D3DDDIPOOL_LOCALVIDMEM };
		const char* name = m_resourceFlag.IndexBuffer ? "Dynamic index buffer" : "Dynamic vertex buffer";
		for (auto pool : pools)
		{
			D3DDDIARG_CREATERESOURCE2 cr = {};
			cr.Format = m_format;
			cr.Pool = pool;
			cr.pSurfList = &surfaceInfo;
			cr.SurfCount = 1;
			cr.Flags = m_resourceFlag;
			cr.Flags.Dynamic = 1;
			cr.Flags.WriteOnly = 1;
			cr.Rotation = D3DDDI_ROTATION_IDENTITY;

			const HRESULT result = m_device.createPrivateResource(cr);
			if (SUCCEEDED(result))
			{
				m_resource.reset(cr.hResource);
				m_size = size;
				LOG_VERBOSE_ONCE(name << " created in pool " << static_cast<int>(pool) << ", " << size << " bytes",
					m_resourceFlag.IndexBuffer);
				return;
			}
			LOG_VERBOSE_ONCE(name << " creation failed in pool " << static_cast<int>(pool) << ": " << Compat::hex(result),
				m_resourceFlag.IndexBuffer + 2 * pool);
		}
	}

	void DynamicBuffer::setStride(UINT stride)
	{
		m_stride = stride;
		m_pos = (m_pos + stride - 1) / stride * stride;
	}

	void DynamicBuffer::unlock()
	{
		D3DDDIARG_UNLOCK unlock = {};
		unlock.hResource = m_resource.get();
		m_device.getOrigVtable().pfnUnlock(m_device, &unlock);
	}

	DynamicIndexBuffer::DynamicIndexBuffer(Device& device, UINT size)
		: DynamicBuffer(device, size, D3DDDIFMT_INDEX16, getIndexBufferFlag())
	{
		m_stride = 2;
	}

	DynamicVertexBuffer::DynamicVertexBuffer(Device& device, UINT size)
		: DynamicBuffer(device, size, D3DDDIFMT_VERTEXDATA, getVertexBufferFlag())
	{
	}
}
