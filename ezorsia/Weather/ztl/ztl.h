#pragma once

// R138 weather port: ztl/ztl.h shim.
// kaentake's ztl.h aggregates its container library (ZArray/ZRef/ZXString/
// ZAllocEx/...) and its COM wrappers (Ztl_variant_t/Ztl_bstr_t), plus a handful
// of small utility templates. ezorsia already ships the container half under
// MapleClientCollectionTypes/ (same MapleStory lineage). This header re-exports
// both halves so the weather sources' `#include "ztl/ztl.h"` just works.

#include "../../MapleClientCollectionTypes/ZAllocEx.h"
#include "../../MapleClientCollectionTypes/ZArray.h"
#include "../../MapleClientCollectionTypes/ZRef.h"
#include "../../MapleClientCollectionTypes/ZXString.h"

// COM value/bstring wrappers + ZComAPI (kaentake/WzLib lineage).
#include "../WzLib/include/WzLib/zcomdef.h"
// Generated WzLib interface headers -> IUnknownPtr / IWzPropertyPtr / ... typedefs.
#include "zcom.h"

#include <windows.h>
#include <new>

// Utility templates weather.cpp / weatherfx.cpp rely on (from kaentake ztl.h).
template <typename T> __forceinline T* construct(T* p) { return new (p) T(); }
template <typename T> __forceinline void destruct(T* p) { if (p) p->~T(); }
template <typename T> __forceinline T zmax(T a, T b) { return b < a ? a : b; }
template <typename T> __forceinline T zmin(T a, T b) { return a < b ? a : b; }
template <typename T> __forceinline T zclamp(T value, T lo, T hi) { return zmax(lo, zmin(hi, value)); }
template <typename T> __forceinline T* zaddressof(T& t) {
    return reinterpret_cast<T*>(&const_cast<char&>(reinterpret_cast<const volatile char&>(t)));
}

class ZException {
public:
    HRESULT m_hr;
    ZException(HRESULT hr) : m_hr(hr) {}
};

// zcom.h in kaentake defines IUnknownPtr etc. as _com_ptr_t typedefs. Those
// come from the generated WzLib interface headers (IWzProperty.h, ...). See
// ztl/zcom.h shim, included by wvs/util.h and the WzLib headers.
