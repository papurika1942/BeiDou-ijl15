#pragma once

// R138 weather port: precompiled-header shim (ezorsia-adapted, NOT the stock
// kaentake pch.h). Forwards to ezorsia's stdafx.h and adds COM support.
#include "stdafx.h"

#include <comdef.h>
#include <comutil.h>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <vector>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <climits>
