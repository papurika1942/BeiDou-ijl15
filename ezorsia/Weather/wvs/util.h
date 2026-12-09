#pragma once
#include "ztl/ztl.h"

inline IWzGr2DPtr& get_gr() {
    return *reinterpret_cast<IWzGr2DPtr*>(0x00BF14EC);
}

inline IWzResManPtr& get_rm() {
    return *reinterpret_cast<IWzResManPtr*>(0x00BF14E8);
}

inline IWzNameSpacePtr& get_root() {
    return *reinterpret_cast<IWzNameSpacePtr*>(0x00BF14E0);
}

inline int get_int32(const Ztl_variant_t& v, int nDefault) {
    // R138: accept a const ref so callers can pass the temporary returned by
    // IWzProperty::item[L"..."]. ZComVariantChangeType takes VARIANT* but does
    // not modify the source, so a const_cast here is safe.
    Ztl_variant_t& src = const_cast<Ztl_variant_t&>(v);
    Ztl_variant_t vInt;
    if (V_VT(&src) == VT_EMPTY || V_VT(&src) == VT_ERROR || FAILED(ZComAPI::ZComVariantChangeType(&vInt, &src, 0, VT_I4))) {
        return nDefault;
    } else {
        return V_I4(&vInt);
    }
}

// implementation in resolution.cpp
int get_screen_width();
int get_screen_height();
int get_adjust_cy();

// implementation in inlink.cpp
IUnknownPtr* __cdecl get_unknown_hook(IUnknownPtr* result, Ztl_variant_t& v);
inline IUnknownPtr get_unknown(Ztl_variant_t& v) {
    IUnknownPtr pUnk;
    get_unknown_hook(std::addressof(pUnk), v);
    return pUnk;
}