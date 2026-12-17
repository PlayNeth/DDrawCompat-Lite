#include <algorithm>
#include <cmath>
#include <cstring>
#include <type_traits>

#include <Common/Log.h>
#include <Config/Config.h>
#include <D3dDdi/Device.h>
#include <D3dDdi/DeviceState.h>
#include <D3dDdi/DrawPrimitive.h>
#include <D3dDdi/Log/DeviceFuncsLog.h>
#include <D3dDdi/Resource.h>

namespace
{
	const UINT UNINITIALIZED_STATE = 0xBAADBAAD;
	const HANDLE UNINITIALIZED_HANDLE = reinterpret_cast<HANDLE>(0xBAADBAAD);
	const UINT kTexFNone = 0;
	const UINT kTexFPoint = 1;
	const UINT kTexFLinear = 2;
	const UINT kTexTransformDisable = 0;
	const UINT kTexAddressClamp = 3;

	bool operator==(const D3DDDIARG_SETDEPTHSTENCIL& lhs, const D3DDDIARG_SETDEPTHSTENCIL& rhs)
	{
		return lhs.hZBuffer == rhs.hZBuffer;
	}

	bool operator==(const D3DDDIARG_VIEWPORTINFO& lhs, const D3DDDIARG_VIEWPORTINFO& rhs)
	{
		return lhs.X == rhs.X && lhs.Y == rhs.Y && lhs.Width == rhs.Width && lhs.Height == rhs.Height;
	}

	bool operator==(const RECT& lhs, const RECT& rhs)
	{
		return lhs.left == rhs.left && lhs.top == rhs.top && lhs.right == rhs.right && lhs.bottom == rhs.bottom;
	}

	bool operator==(const D3DDDIARG_ZRANGE& lhs, const D3DDDIARG_ZRANGE& rhs)
	{
		return lhs.MinZ == rhs.MinZ && lhs.MaxZ == rhs.MaxZ;
	}

	bool operator==(const D3DDDIARG_WINFO& lhs, const D3DDDIARG_WINFO& rhs)
	{
		return lhs.WNear == rhs.WNear && lhs.WFar == rhs.WFar;
	}
}

namespace D3dDdi
{
	DeviceState::DeviceState(Device& device)
		: m_device(device)
		, m_pixelShader(UNINITIALIZED_HANDLE)
		, m_vertexShaderDecl(UNINITIALIZED_HANDLE)
		, m_vertexShaderFunc(UNINITIALIZED_HANDLE)
		, m_depthStencil{ UNINITIALIZED_HANDLE }
		, m_scissorRect{}
		, m_viewport{}
		, m_wInfo{ NAN, NAN }
		, m_zRange{ NAN, NAN }
	{
		m_renderState.fill(UNINITIALIZED_STATE);
		m_textures.fill(UNINITIALIZED_HANDLE);
		for (UINT i = 0; i < m_textureStageState.size(); ++i)
		{
			m_textureStageState[i].fill(UNINITIALIZED_STATE);
			m_appTexFilter[i].fill(UNINITIALIZED_STATE);
		}
	}

	HRESULT DeviceState::pfnCreateVertexShaderDecl(
		D3DDDIARG_CREATEVERTEXSHADERDECL* data,
		const D3DDDIVERTEXELEMENT* vertexElements)
	{
		LOG_DEBUG << Compat::array(vertexElements, data->NumVertexElements);
		HRESULT result = m_device.getOrigVtable().pfnCreateVertexShaderDecl(m_device, data, vertexElements);
		if (SUCCEEDED(result))
		{
			m_vertexShaderDecls[data->ShaderHandle].assign(vertexElements, vertexElements + data->NumVertexElements);
		}
		return result;
	}

	HRESULT DeviceState::pfnDeletePixelShader(HANDLE shader)
	{
		return deleteShader(shader, m_pixelShader, m_device.getOrigVtable().pfnDeletePixelShader);
	}

	HRESULT DeviceState::pfnDeleteVertexShaderDecl(HANDLE shader)
	{
		const bool isCurrentShader = shader == m_vertexShaderDecl;
		HRESULT result = deleteShader(shader, m_vertexShaderDecl, m_device.getOrigVtable().pfnDeleteVertexShaderDecl);
		if (SUCCEEDED(result))
		{
			m_vertexShaderDecls.erase(shader);
			if (isCurrentShader)
			{
				m_device.getDrawPrimitive().setVertexShaderDecl({});
			}
		}
		return result;
	}

	HRESULT DeviceState::pfnDeleteVertexShaderFunc(HANDLE shader)
	{
		return deleteShader(shader, m_vertexShaderFunc, m_device.getOrigVtable().pfnDeleteVertexShaderFunc);
	}

	HRESULT DeviceState::pfnSetDepthStencil(const D3DDDIARG_SETDEPTHSTENCIL* data)
	{
		if (m_hasDepthStencil && *data == m_depthStencil)
		{
			return S_OK;
		}

		m_device.flushPrimitives();
		HRESULT result = m_device.getOrigVtable().pfnSetDepthStencil(m_device, data);
		if (SUCCEEDED(result))
		{
			m_depthStencil = *data;
			m_hasDepthStencil = true;
		}
		return result;
	}

	HRESULT DeviceState::pfnSetPixelShader(HANDLE shader)
	{
		return setShader(shader, m_pixelShader, m_device.getOrigVtable().pfnSetPixelShader);
	}

	HRESULT DeviceState::pfnSetPixelShaderConst(const D3DDDIARG_SETPIXELSHADERCONST* data, const FLOAT* registers)
	{
		return setShaderConst(data, registers, m_pixelShaderConst, m_device.getOrigVtable().pfnSetPixelShaderConst);
	}

	HRESULT DeviceState::pfnSetPixelShaderConstB(const D3DDDIARG_SETPIXELSHADERCONSTB* data, const BOOL* registers)
	{
		return setShaderConst(data, registers, m_pixelShaderConstB, m_device.getOrigVtable().pfnSetPixelShaderConstB);
	}

	HRESULT DeviceState::pfnSetPixelShaderConstI(const D3DDDIARG_SETPIXELSHADERCONSTI* data, const INT* registers)
	{
		return setShaderConst(data, registers, m_pixelShaderConstI, m_device.getOrigVtable().pfnSetPixelShaderConstI);
	}

	HRESULT DeviceState::pfnSetRenderState(const D3DDDIARG_RENDERSTATE* data)
	{
		HRESULT result = S_OK;
		if (data->State >= D3DDDIRS_WRAP0 && data->State <= D3DDDIRS_WRAP7)
		{
			auto d = *data;
			d.Value &= D3DWRAPCOORD_0 | D3DWRAPCOORD_1 | D3DWRAPCOORD_2 | D3DWRAPCOORD_3;
			result = setStateArray(&d, m_renderState, m_device.getOrigVtable().pfnSetRenderState);
		}
		else
		{
			result = setStateArray(data, m_renderState, m_device.getOrigVtable().pfnSetRenderState);
		}
		if (SUCCEEDED(result) && D3DDDIRS_COLORKEYENABLE == data->State &&
			Config::TexFilter::BILINEAR == Config::texFilter)
		{
			for (UINT stage = 0; stage < m_textures.size(); ++stage)
			{
				updateTexFilter(stage);
			}
		}
		return result;
	}

	HRESULT DeviceState::pfnSetScissorRect(const RECT* data)
	{
		if (m_hasScissorRect && *data == m_scissorRect)
		{
			return S_OK;
		}

		m_device.flushPrimitives();
		HRESULT result = m_device.getOrigVtable().pfnSetScissorRect(m_device, data);
		if (SUCCEEDED(result))
		{
			m_scissorRect = *data;
			m_hasScissorRect = true;
		}
		return result;
	}

	HRESULT DeviceState::pfnSetTexture(UINT stage, HANDLE texture)
	{
		if (stage >= m_textures.size())
		{
			m_device.flushPrimitives();
			return m_device.getOrigVtable().pfnSetTexture(m_device, stage, texture);
		}

		if (texture == m_textures[stage] &&
			texture != UNINITIALIZED_HANDLE)
		{
			return S_OK;
		}

		m_device.flushPrimitives();
		HRESULT result = m_device.getOrigVtable().pfnSetTexture(m_device, stage, texture);
		if (SUCCEEDED(result))
		{
			m_textures[stage] = texture;
			m_textureStageState[stage][D3DDDITSS_DISABLETEXTURECOLORKEY] = UNINITIALIZED_STATE;
			m_textureStageState[stage][D3DDDITSS_TEXTURECOLORKEYVAL] = UNINITIALIZED_STATE;
			updateTexFilter(stage);
		}
		return result;
	}

	HRESULT DeviceState::pfnSetTextureStageState(const D3DDDIARG_TEXTURESTAGESTATE* data)
	{
		if (data->Stage >= m_textureStageState.size())
		{
			m_device.flushPrimitives();
			return m_device.getOrigVtable().pfnSetTextureStageState(m_device, data);
		}

		switch (data->State)
		{
		case D3DDDITSS_MAGFILTER:
		case D3DDDITSS_MINFILTER:
			if (data->Stage < m_textures.size())
			{
				const UINT idx = D3DDDITSS_MAGFILTER == data->State ? 0 : 1;
				m_appTexFilter[data->Stage][idx] = data->Value;
				if (Config::TexFilter::BILINEAR == Config::texFilter && kTexFPoint == data->Value &&
					m_textures[data->Stage] && UNINITIALIZED_HANDLE != m_textures[data->Stage] &&
					!isCutoutStage(data->Stage))
				{
					D3DDDIARG_TEXTURESTAGESTATE tss = *data;
					tss.Value = kTexFLinear;
					return setStateArray(&tss, m_textureStageState[data->Stage], m_device.getOrigVtable().pfnSetTextureStageState);
				}
			}
			break;

		case D3DDDITSS_DISABLETEXTURECOLORKEY:
		{
			m_textureStageState[data->Stage][D3DDDITSS_TEXTURECOLORKEYVAL] = UNINITIALIZED_STATE;
			HRESULT result = setStateArray(data, m_textureStageState[data->Stage], m_device.getOrigVtable().pfnSetTextureStageState);
			if (SUCCEEDED(result) && Config::TexFilter::BILINEAR == Config::texFilter)
			{
				updateTexFilter(data->Stage);
			}
			return result;
		}

		case D3DDDITSS_TEXTURECOLORKEYVAL:
			m_textureStageState[data->Stage][D3DDDITSS_DISABLETEXTURECOLORKEY] = UNINITIALIZED_STATE;
			if (data->Stage < m_textures.size())
			{
				// The color key of an emulated palettized texture is a palette index, but the driver
				// compares it against the converted 32-bit colors.
				auto resource = m_device.getResource(m_textures[data->Stage]);
				if (resource && resource->isPalettizedTexture())
				{
					m_device.flushPrimitives();
					D3DDDIARG_TEXTURESTAGESTATE tss = *data;
					tss.Value = resource->getPalettizedColorKey(data->Value);
					m_textureStageState[data->Stage][D3DDDITSS_TEXTURECOLORKEYVAL] = UNINITIALIZED_STATE;
					HRESULT result = setStateArray(&tss, m_textureStageState[data->Stage], m_device.getOrigVtable().pfnSetTextureStageState);
					if (SUCCEEDED(result) && Config::TexFilter::BILINEAR == Config::texFilter)
					{
						updateTexFilter(data->Stage);
					}
					return result;
				}
			}
			{
				HRESULT result = setStateArray(data, m_textureStageState[data->Stage], m_device.getOrigVtable().pfnSetTextureStageState);
				if (SUCCEEDED(result) && Config::TexFilter::BILINEAR == Config::texFilter)
				{
					updateTexFilter(data->Stage);
				}
				return result;
			}

		default:
			break;
		}
		return setStateArray(data, m_textureStageState[data->Stage], m_device.getOrigVtable().pfnSetTextureStageState);
	}

	HRESULT DeviceState::pfnSetVertexShaderConst(const D3DDDIARG_SETVERTEXSHADERCONST* data, const void* registers)
	{
		return setShaderConst(data, registers, m_vertexShaderConst, m_device.getOrigVtable().pfnSetVertexShaderConst);
	}

	HRESULT DeviceState::pfnSetVertexShaderConstB(const D3DDDIARG_SETVERTEXSHADERCONSTB* data, const BOOL* registers)
	{
		return setShaderConst(data, registers, m_vertexShaderConstB, m_device.getOrigVtable().pfnSetVertexShaderConstB);
	}

	HRESULT DeviceState::pfnSetVertexShaderConstI(const D3DDDIARG_SETVERTEXSHADERCONSTI* data, const INT* registers)
	{
		return setShaderConst(data, registers, m_vertexShaderConstI, m_device.getOrigVtable().pfnSetVertexShaderConstI);
	}

	HRESULT DeviceState::pfnSetVertexShaderDecl(HANDLE shader)
	{
		HRESULT result = setShader(shader, m_vertexShaderDecl, m_device.getOrigVtable().pfnSetVertexShaderDecl);
		if (SUCCEEDED(result))
		{
			auto it = m_vertexShaderDecls.find(shader);
			if (it != m_vertexShaderDecls.end())
			{
				m_device.getDrawPrimitive().setVertexShaderDecl(it->second);
			}
			else
			{
				m_device.getDrawPrimitive().setVertexShaderDecl({});
			}
		}
		return result;
	}

	HRESULT DeviceState::pfnSetVertexShaderFunc(HANDLE shader)
	{
		return setShader(shader, m_vertexShaderFunc, m_device.getOrigVtable().pfnSetVertexShaderFunc);
	}

	HRESULT DeviceState::pfnSetViewport(const D3DDDIARG_VIEWPORTINFO* data)
	{
		if (m_hasViewport && *data == m_viewport)
		{
			return S_OK;
		}

		m_device.flushPrimitives();
		HRESULT result = m_device.getOrigVtable().pfnSetViewport(m_device, data);
		if (SUCCEEDED(result))
		{
			m_viewport = *data;
			m_hasViewport = true;
		}
		return result;
	}

	HRESULT DeviceState::pfnSetZRange(const D3DDDIARG_ZRANGE* data)
	{
		return setState(data, m_zRange, m_device.getOrigVtable().pfnSetZRange);
	}

	HRESULT DeviceState::pfnUpdateWInfo(const D3DDDIARG_WINFO* data)
	{
		D3DDDIARG_WINFO wInfo = *data;
		if (1.0f == wInfo.WNear && 1.0f == wInfo.WFar)
		{
			wInfo.WNear = 0.0f;
		}
		return setState(&wInfo, m_wInfo, m_device.getOrigVtable().pfnUpdateWInfo);
	}

	HRESULT DeviceState::deleteShader(HANDLE shader, HANDLE& currentShader,
		HRESULT(APIENTRY* origDeleteShaderFunc)(HANDLE, HANDLE))
	{
		if (shader == currentShader)
		{
			m_device.flushPrimitives();
		}

		HRESULT result = origDeleteShaderFunc(m_device, shader);
		if (SUCCEEDED(result) && shader == currentShader)
		{
			currentShader = UNINITIALIZED_HANDLE;
		}
		return result;
	}

	void DeviceState::removeResource(HANDLE resource)
	{
		for (UINT i = 0; i < m_textures.size(); ++i)
		{
			if (m_textures[i] == resource)
			{
				m_textures[i] = UNINITIALIZED_HANDLE;
			}
		}
		if (m_hasDepthStencil && m_depthStencil.hZBuffer == resource)
		{
			m_depthStencil.hZBuffer = nullptr;
		}
	}

	bool DeviceState::isCutoutStage(UINT stage) const
	{
		if (stage >= m_textures.size())
		{
			return false;
		}
		const HANDLE texHandle = m_textures[stage];
		if (!texHandle || UNINITIALIZED_HANDLE == texHandle)
		{
			return false;
		}
		auto resource = m_device.getResource(texHandle);
		if (!resource)
		{
			return false;
		}
		if ((D3DDDIFMT_P8 == resource->getOrigFormat() && !resource->isPalettizedTexture()) ||
			resource->hasAlpha() ||
			resource->hasPalettizedColorKey())
		{
			return true;
		}
		const UINT disableKey = m_textureStageState[stage][D3DDDITSS_DISABLETEXTURECOLORKEY];
		const UINT keyVal = m_textureStageState[stage][D3DDDITSS_TEXTURECOLORKEYVAL];
		const UINT rsKeyEnable = m_renderState[D3DDDIRS_COLORKEYENABLE];
		return (0 == disableKey) ||
			(1 != disableKey && (UNINITIALIZED_STATE != keyVal || 1 == rsKeyEnable));
	}

	void DeviceState::updateTexFilter(UINT stage)
	{
		if (Config::TexFilter::BILINEAR != Config::texFilter || stage >= m_textures.size())
		{
			return;
		}
		const HANDLE texHandle = m_textures[stage];
		if (!texHandle || UNINITIALIZED_HANDLE == texHandle)
		{
			return;
		}
		const bool cutout = isCutoutStage(stage);
		const D3DDDITEXTURESTAGESTATETYPE states[2] = { D3DDDITSS_MAGFILTER, D3DDDITSS_MINFILTER };
		for (UINT i = 0; i < 2; ++i)
		{
			UINT appVal = m_appTexFilter[stage][i];
			if (UNINITIALIZED_STATE == appVal)
			{
				appVal = kTexFPoint;
			}
			const UINT want = (!cutout && kTexFPoint == appVal) ? kTexFLinear : appVal;
			if (want != m_textureStageState[stage][states[i]])
			{
				D3DDDIARG_TEXTURESTAGESTATE tss = {};
				tss.Stage = stage;
				tss.State = states[i];
				tss.Value = want;
				setStateArray(&tss, m_textureStageState[stage], m_device.getOrigVtable().pfnSetTextureStageState);
			}
		}
	}

	bool DeviceState::drawTexturedQuad(HANDLE dstRt, UINT dstSubIndex, UINT dstW, UINT dstH,
		HANDLE srcTex, HANDLE ps, HANDLE vdecl, const float* psConsts, UINT psConstCount,
		float u0, float v0, float u1, float v1)
	{
		m_device.flushPrimitives();
		const auto& orig = m_device.getOrigVtable();

		Resource* prevRt = m_device.getRenderTarget();
		const UINT prevRtSub = m_device.getRenderTargetSubResourceIndex();
		D3DDDIARG_SETRENDERTARGET rtArg = {};
		rtArg.hRenderTarget = dstRt;
		rtArg.SubResourceIndex = dstSubIndex;
		if (FAILED(orig.pfnSetRenderTarget(m_device, &rtArg)))
		{
			return false;
		}

		const D3DDDIARG_SETDEPTHSTENCIL prevDs = m_depthStencil;
		const bool hadDs = m_hasDepthStencil && prevDs.hZBuffer && UNINITIALIZED_HANDLE != prevDs.hZBuffer;
		if (hadDs)
		{
			D3DDDIARG_SETDEPTHSTENCIL nullDs = {};
			orig.pfnSetDepthStencil(m_device, &nullDs);
			m_depthStencil.hZBuffer = nullptr;
		}

		const D3DDDIARG_VIEWPORTINFO prevVp = m_viewport;
		const bool hadVp = m_hasViewport;
		D3DDDIARG_VIEWPORTINFO vp = { 0, 0, dstW, dstH };
		orig.pfnSetViewport(m_device, &vp);
		m_viewport = vp;
		m_hasViewport = true;

		const D3DDDIARG_ZRANGE prevZr = m_zRange;
		const bool hadZr = !std::isnan(prevZr.MinZ);
		D3DDDIARG_ZRANGE zr = { 0.0f, 1.0f };
		orig.pfnSetZRange(m_device, &zr);
		m_zRange = zr;

		const HANDLE prevPs = m_pixelShader;
		if (prevPs != ps)
		{
			orig.pfnSetPixelShader(m_device, ps);
			m_pixelShader = ps;
		}

		const HANDLE prevVsDecl = m_vertexShaderDecl;
		if (prevVsDecl != vdecl)
		{
			orig.pfnSetVertexShaderDecl(m_device, vdecl);
			m_vertexShaderDecl = vdecl;
		}

		const HANDLE prevVsFunc = m_vertexShaderFunc;
		if (prevVsFunc != nullptr)
		{
			orig.pfnSetVertexShaderFunc(m_device, nullptr);
			m_vertexShaderFunc = nullptr;
		}

		const std::size_t prevConstSize = m_pixelShaderConst.size();
		std::vector<ShaderConstF> savedConsts;
		if (psConstCount > 0)
		{
			if (psConstCount > m_pixelShaderConst.size())
			{
				ShaderConstF unset;
				std::memset(&unset, 0xFF, sizeof(unset));
				m_pixelShaderConst.resize(psConstCount, unset);
			}
			savedConsts.assign(m_pixelShaderConst.begin(), m_pixelShaderConst.begin() + psConstCount);
			D3DDDIARG_SETPIXELSHADERCONST psc = { 0, psConstCount };
			orig.pfnSetPixelShaderConst(m_device, &psc, psConsts);
			memcpy(m_pixelShaderConst.data(), psConsts, psConstCount * sizeof(ShaderConstF));
		}

		const UINT rsPairs[][2] = {
			{ D3DDDIRS_ZENABLE, FALSE },
			{ D3DDDIRS_ZWRITEENABLE, FALSE },
			{ D3DDDIRS_ZFUNC, D3DCMP_ALWAYS },
			{ D3DDDIRS_CULLMODE, D3DCULL_NONE },
			{ D3DDDIRS_ALPHABLENDENABLE, FALSE },
			{ D3DDDIRS_ALPHATESTENABLE, FALSE },
			{ D3DDDIRS_FOGENABLE, FALSE },
			{ D3DDDIRS_STENCILENABLE, FALSE },
			{ D3DDDIRS_SCISSORTESTENABLE, FALSE },
			{ D3DDDIRS_COLORWRITEENABLE, 0xF },
			{ D3DDDIRS_FILLMODE, D3DFILL_SOLID },
			{ D3DDDIRS_SRGBWRITEENABLE, FALSE },
			{ D3DDDIRS_CLIPPLANEENABLE, 0 },
			{ D3DDDIRS_WRAP0, 0 },
			{ D3DDDIRS_SPECULARENABLE, FALSE },
			{ D3DDDIRS_COLORKEYENABLE, FALSE },
			{ D3DDDIRS_DITHERENABLE, FALSE }
		};
		UINT savedRs[sizeof(rsPairs) / sizeof(rsPairs[0])];
		for (std::size_t i = 0; i < sizeof(rsPairs) / sizeof(rsPairs[0]); ++i)
		{
			const UINT state = rsPairs[i][0];
			const UINT val = rsPairs[i][1];
			savedRs[i] = m_renderState[state];
			if (val != m_renderState[state])
			{
				D3DDDIARG_RENDERSTATE arg = { static_cast<D3DDDIRENDERSTATETYPE>(state), val };
				orig.pfnSetRenderState(m_device, &arg);
				m_renderState[state] = val;
			}
		}

		HANDLE prevTex[4] = {};
		for (UINT s = 0; s < 4; ++s)
		{
			prevTex[s] = m_textures[s];
			const HANDLE wantTex = (0 == s) ? srcTex : nullptr;
			if (m_textures[s] != wantTex && (0 == s || (UNINITIALIZED_HANDLE != m_textures[s] && nullptr != m_textures[s])))
			{
				orig.pfnSetTexture(m_device, s, wantTex);
				m_textures[s] = wantTex;
			}
		}

		const UINT tssPairs[][2] = {
			{ D3DDDITSS_TEXCOORDINDEX, 0 },
			{ D3DDDITSS_TEXTURETRANSFORMFLAGS, kTexTransformDisable },
			{ D3DDDITSS_ADDRESSU, kTexAddressClamp },
			{ D3DDDITSS_ADDRESSV, kTexAddressClamp },
			{ D3DDDITSS_MAGFILTER, kTexFLinear },
			{ D3DDDITSS_MINFILTER, kTexFLinear },
			{ D3DDDITSS_MIPFILTER, kTexFNone },
			{ D3DDDITSS_SRGBTEXTURE, FALSE },
			{ D3DDDITSS_DISABLETEXTURECOLORKEY, TRUE }
		};
		UINT savedTss[sizeof(tssPairs) / sizeof(tssPairs[0])];
		for (std::size_t i = 0; i < sizeof(tssPairs) / sizeof(tssPairs[0]); ++i)
		{
			const UINT state = tssPairs[i][0];
			const UINT val = tssPairs[i][1];
			savedTss[i] = m_textureStageState[0][state];
			if (val != m_textureStageState[0][state])
			{
				D3DDDIARG_TEXTURESTAGESTATE arg = { 0, static_cast<D3DDDITEXTURESTAGESTATETYPE>(state), val };
				orig.pfnSetTextureStageState(m_device, &arg);
				m_textureStageState[0][state] = val;
			}
		}

		const float x0 = -0.5f;
		const float y0 = -0.5f;
		const float x1 = static_cast<float>(dstW) - 0.5f;
		const float y1 = static_cast<float>(dstH) - 0.5f;
		const float verts[4][6] = {
			{ x0, y0, 0.0f, 1.0f, u0, v0 },
			{ x1, y0, 0.0f, 1.0f, u1, v0 },
			{ x0, y1, 0.0f, 1.0f, u0, v1 },
			{ x1, y1, 0.0f, 1.0f, u1, v1 }
		};
		D3DDDIARG_SETSTREAMSOURCEUM ss = { 0, sizeof(verts[0]) };
		orig.pfnSetStreamSourceUm(m_device, &ss, verts);
		D3DDDIARG_DRAWPRIMITIVE dp = { D3DPT_TRIANGLESTRIP, 0, 2 };
		const HRESULT drawResult = orig.pfnDrawPrimitive(m_device, &dp, nullptr);

		m_device.getDrawPrimitive().restoreStreamSource();

		for (UINT s = 0; s < 4; ++s)
		{
			const HANDLE restoreTex = (UNINITIALIZED_HANDLE == prevTex[s]) ? nullptr : prevTex[s];
			if (restoreTex != m_textures[s])
			{
				orig.pfnSetTexture(m_device, s, restoreTex);
				m_textures[s] = (UNINITIALIZED_HANDLE == prevTex[s]) ? nullptr : prevTex[s];
			}
		}
		for (std::size_t i = 0; i < sizeof(tssPairs) / sizeof(tssPairs[0]); ++i)
		{
			const UINT state = tssPairs[i][0];
			if (UNINITIALIZED_STATE != savedTss[i] && savedTss[i] != m_textureStageState[0][state])
			{
				D3DDDIARG_TEXTURESTAGESTATE arg = { 0, static_cast<D3DDDITEXTURESTAGESTATETYPE>(state), savedTss[i] };
				orig.pfnSetTextureStageState(m_device, &arg);
				m_textureStageState[0][state] = savedTss[i];
			}
		}
		for (std::size_t i = 0; i < sizeof(rsPairs) / sizeof(rsPairs[0]); ++i)
		{
			const UINT state = rsPairs[i][0];
			if (UNINITIALIZED_STATE != savedRs[i] && savedRs[i] != m_renderState[state])
			{
				D3DDDIARG_RENDERSTATE arg = { static_cast<D3DDDIRENDERSTATETYPE>(state), savedRs[i] };
				orig.pfnSetRenderState(m_device, &arg);
				m_renderState[state] = savedRs[i];
			}
		}
		if (psConstCount > 0 && prevConstSize > 0)
		{
			const UINT restoreCount = static_cast<UINT>((std::min)(static_cast<std::size_t>(psConstCount), prevConstSize));
			D3DDDIARG_SETPIXELSHADERCONST psc = { 0, restoreCount };
			orig.pfnSetPixelShaderConst(m_device, &psc, &savedConsts[0][0]);
			memcpy(m_pixelShaderConst.data(), savedConsts.data(), restoreCount * sizeof(ShaderConstF));
		}
		if (UNINITIALIZED_HANDLE != prevVsFunc && prevVsFunc != m_vertexShaderFunc)
		{
			orig.pfnSetVertexShaderFunc(m_device, prevVsFunc);
			m_vertexShaderFunc = prevVsFunc;
		}
		if (UNINITIALIZED_HANDLE != prevVsDecl && prevVsDecl != m_vertexShaderDecl)
		{
			orig.pfnSetVertexShaderDecl(m_device, prevVsDecl);
			m_vertexShaderDecl = prevVsDecl;
		}
		if (UNINITIALIZED_HANDLE != prevPs && prevPs != m_pixelShader)
		{
			orig.pfnSetPixelShader(m_device, prevPs);
			m_pixelShader = prevPs;
		}
		if (hadZr)
		{
			orig.pfnSetZRange(m_device, &prevZr);
			m_zRange = prevZr;
		}
		if (hadVp)
		{
			orig.pfnSetViewport(m_device, &prevVp);
			m_viewport = prevVp;
		}
		if (hadDs)
		{
			orig.pfnSetDepthStencil(m_device, &prevDs);
			m_depthStencil = prevDs;
		}
		if (prevRt)
		{
			D3DDDIARG_SETRENDERTARGET prevRtArg = { 0, *prevRt, prevRtSub };
			orig.pfnSetRenderTarget(m_device, &prevRtArg);
		}
		return SUCCEEDED(drawResult);
	}

	HRESULT DeviceState::setShader(HANDLE shader, HANDLE& currentShader,
		HRESULT(APIENTRY* origSetShaderFunc)(HANDLE, HANDLE))
	{
		if (shader == currentShader &&
			shader != UNINITIALIZED_HANDLE)
		{
			return S_OK;
		}

		m_device.flushPrimitives();
		HRESULT result = origSetShaderFunc(m_device, shader);
		if (SUCCEEDED(result))
		{
			currentShader = shader;
		}
		return result;
	}

	template <typename SetShaderConstData, typename ShaderConst, typename Registers>
	HRESULT DeviceState::setShaderConst(const SetShaderConstData* data, const Registers* registers,
		std::vector<ShaderConst>& shaderConst,
		HRESULT(APIENTRY* origSetShaderConstFunc)(HANDLE, const SetShaderConstData*, const Registers*))
	{
		if (0 == data->Count)
		{
			return origSetShaderConstFunc(m_device, data, registers);  // (&shaderConst[Register] may be past the end)
		}

		if (data->Register + data->Count > shaderConst.size())
		{
			// New entries hold a pattern a game won't write (a NaN for floats, 0xBABABABA for integers),
			// not zero: the driver's own starting values aren't known, so a first write of zeros must
			// still reach it.
			ShaderConst unset;
			std::memset(&unset, std::is_same_v<ShaderConst, ShaderConstF> ? 0xFF : 0xBA, sizeof(unset));
			shaderConst.resize(data->Register + data->Count, unset);
		}

		if (0 == memcmp(&shaderConst[data->Register], registers, data->Count * sizeof(ShaderConst)))
		{
			return S_OK;
		}

		m_device.flushPrimitives();
		HRESULT result = origSetShaderConstFunc(m_device, data, registers);
		if (SUCCEEDED(result))
		{
			memcpy(&shaderConst[data->Register], registers, data->Count * sizeof(ShaderConst));
		}
		return result;
	}

	template <typename StateData>
	HRESULT DeviceState::setState(const StateData* data, StateData& currentState,
		HRESULT(APIENTRY* origSetState)(HANDLE, const StateData*))
	{
		if (*data == currentState)
		{
			return S_OK;
		}

		m_device.flushPrimitives();
		HRESULT result = origSetState(m_device, data);
		if (SUCCEEDED(result))
		{
			currentState = *data;
		}
		return result;
	}

	template <typename StateData, UINT size>
	HRESULT DeviceState::setStateArray(const StateData* data, std::array<UINT, size>& currentState,
		HRESULT(APIENTRY* origSetState)(HANDLE, const StateData*))
	{
		if (data->State >= static_cast<INT>(currentState.size()))
		{
			m_device.flushPrimitives();
			return origSetState(m_device, data);
		}

		if (data->Value == currentState[data->State] &&
			data->Value != UNINITIALIZED_STATE)
		{
			return S_OK;
		}

		m_device.flushPrimitives();
		HRESULT result = origSetState(m_device, data);
		if (SUCCEEDED(result))
		{
			currentState[data->State] = data->Value;
		}
		return result;
	}
}
