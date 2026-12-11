#include <Common/CompatVtable.h>
#include <D3dDdi/AdapterCallbacks.h>
#include <D3dDdi/Visitors/AdapterCallbacksVisitor.h>

template <>
const D3DDDI_ADAPTERCALLBACKS& getOrigVtableOf<D3DDDI_ADAPTERCALLBACKS, HANDLE>(HANDLE /*adapter*/)
{
	return CompatVtable<D3DDDI_ADAPTERCALLBACKS>::s_origVtable;
}

static constexpr void setCompatVtable(D3DDDI_ADAPTERCALLBACKS& /*vtable*/)
{
}

namespace D3dDdi
{
	namespace AdapterCallbacks
	{
		void hookVtable(const D3DDDI_ADAPTERCALLBACKS& vtable, UINT version)
		{
			CompatVtable<D3DDDI_ADAPTERCALLBACKS>::hookCallbackVtable(vtable, version);
		}
	}
}
