#include <set>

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
			// Hooked at every creation, but each table once: a second time would take the hooks for the
			// originals (and the hooked functions would call themselves).
			static std::set<const Vtable*> hooked;
			if (hooked.insert(&vtable).second)
			{
				CompatVtable<Vtable>::template hookVtable<DDraw::ScopedThreadLock>(vtable);
			}
		}

		template void hookVtable(const IDirect3DVertexBufferVtbl&);
		template void hookVtable(const IDirect3DVertexBuffer7Vtbl&);
	}
}
