#pragma once

// R138 weather port: ztl/zstr.h shim. weatherfx.cpp includes it; ezorsia's
// ZXString lives in MapleClientCollectionTypes and is already pulled in by
// ztl/ztl.h. This header exists only to satisfy the include path.
#include "ztl.h"
