#pragma once

// R138 weather port: CMapLoadable / CField / CNpcPool.
// Taken from weather-time-systems/client/integration/wvs-field.h.snippet
// (the weather-augmented merge of kaentake's wvs/field.h). All addresses were
// byte-verified against our BeiDou.exe in the R138 stage-2 check (14/14 hit).
#include "hook.h"
#include "wvs/stage.h"
#include "wvs/wnd.h"
#include "ztl/ztl.h"

class CMapLoadable : public CStage {
public:
    // --- baseline kaentake members ---
    MEMBER_AT(IWzPropertyPtr, 0x2C, m_pPropFieldInfo)
    MEMBER_AT(RECT, 0xF0, m_rcViewRange)
    MEMBER_HOOK(void, 0x00641EF1, RestoreViewRange) // resolution.cpp

    // --- weather additions ---
    // The field body, distinct from m_pPropFieldInfo (+0x2C). Link maps keep
    // +0x2C on themselves but swap +0x30 to the target's body.
    MEMBER_AT(IWzPropertyPtr, 0x30, m_pPropField)

    MEMBER_HOOK(void, 0x00639B3D, LoadMap)      // weather.cpp
    MEMBER_HOOK(void, 0x006399EF, Update)       // weather.cpp (per-frame fade)
    MEMBER_HOOK(void, 0x0063A100, RestoreTile)  // weather.cpp (tile tint capture)
    MEMBER_HOOK(void, 0x0063AA7E, RestoreObj)   // weather.cpp (object tint capture)
    MEMBER_HOOK(void, 0x0063CBBA, RestoreBack)  // weather.cpp (back rebuild)
    MEMBER_HOOK(void*, 0x0063CD4E, MakeBack, int nIndex, void* pProp) // weather.cpp
    MEMBER_HOOK(void*, 0x0063AD16, MakeObj, int nLayer, IWzProperty* pObjProp) // lamps.cpp
};

class CField : public CMapLoadable {
public:
    MEMBER_AT(ZRef<CWnd>, 0x1C8, m_pClock) // ZRef<CClock>
};

class CNpcPool {
public:
    MEMBER_HOOK(void, 0x006D9993, OnNpcEnterField, void* pPacket)
};

inline CField* get_field() {
    return reinterpret_cast<CField*(__cdecl*)()>(0x00437A0C)();
}
