#include <Common/CompatVtable.h>
#include <DDraw/ScopedThreadLock.h>
#include <Direct3d/Direct3dVertexBuffer.h>
#include <Direct3d/Visitors/Direct3dVertexBufferVtblVisitor.h>

template <typename Vtable>
static constexpr void setCompatVtable(Vtable& /*vtable*/)
{
}

namespace Direct3d
{
	namespace Direct3dVertexBuffer
	{
		template <typename Vtable>
		void hookVtable(const Vtable& vtable)
		{
			CompatVtable<Vtable>::template hookVtable<DDraw::ScopedThreadLock>(vtable);
		}

		template void hookVtable(const IDirect3DVertexBufferVtbl&);
		template void hookVtable(const IDirect3DVertexBuffer7Vtbl&);
	}
}
