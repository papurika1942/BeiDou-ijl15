#pragma once

// R138 weather port: ztl/zcom.h shim.
// kaentake's original includes WzLib/IWz*.h and installs a PCOM create-object
// hook against the client's global fn table at 0x00BF0CC0. We keep the same
// interface headers (generated locally -- see _tools/gen_wzlib_headers.bat),
// but resolve the include path to ezorsia/Weather/WzLib/include/WzLib.

#include "../WzLib/include/WzLib/IWzArchive.h"
#include "../WzLib/include/WzLib/IWzSeekableArchive.h"
#include "../WzLib/include/WzLib/IWzSerialize.h"
#include "../WzLib/include/WzLib/IWzProperty.h"
#include "../WzLib/include/WzLib/IWzNameSpace.h"
#include "../WzLib/include/WzLib/IWzWritableNameSpace.h"
#include "../WzLib/include/WzLib/IWzPackage.h"
#include "../WzLib/include/WzLib/IWzFileSystem.h"
#include "../WzLib/include/WzLib/IWzResMan.h"
#include "../WzLib/include/WzLib/IWzUOL.h"
#include "../WzLib/include/WzLib/IWzCanvas.h"
#include "../WzLib/include/WzLib/IWzSound.h"
#include "../WzLib/include/WzLib/IWzShape2D.h"
#include "../WzLib/include/WzLib/IWzConvex2D.h"
#include "../WzLib/include/WzLib/IWzVector2D.h"
#include "../WzLib/include/WzLib/IWzGr2DLayer.h"
#include "../WzLib/include/WzLib/IWzGr2D.h"

// The client keeps the PCOM API table at this fixed VA (same binary family as
// kaentake; the 14/14 address check in R138 covers this). Keep the exact
// semantics: table[0] = PcCreateObject, table[4] = PcSetRootNameSpace.
inline FARPROC* _g_ppfnPCOMAPIs = reinterpret_cast<FARPROC*>(0x00BF0CC0);

template <typename T>
void __cdecl PcCreateObject(const wchar_t* sUOL, T& pObj, IUnknown* pUnkOuter) {
    pObj = nullptr;
    if (!_g_ppfnPCOMAPIs[0]) {
        _com_issue_error(CO_E_NOTINITIALIZED);
    }
    _com_util::CheckError(
        reinterpret_cast<HRESULT(__cdecl*)(const wchar_t*, const GUID*, T&, void*)>(
            _g_ppfnPCOMAPIs[0])(sUOL, &__uuidof(T), pObj, pUnkOuter));
}

inline void PcSetRootNameSpace(IUnknown* pNameSpace) {
    _com_util::CheckError(
        reinterpret_cast<HRESULT(__cdecl*)(IUnknown**, int)>(
            _g_ppfnPCOMAPIs[4])(&pNameSpace, 1));
}
