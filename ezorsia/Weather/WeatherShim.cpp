// R138 weather port: implementations for the few free functions the weather
// sources expect from kaentake's resolution.cpp / inlink.cpp, but which live in
// different places in ezorsia. Compiled with PCH off (see vcxproj).
#include "pch.h"
#include "../Client.h"

// Game canvas dimensions. ezorsia keeps them as Client statics, set by
// config in UpdateGameStartup(); weather uses them for sky/backdrop sizing.
int get_screen_width()  { return Client::m_nGameWidth; }
int get_screen_height() { return Client::m_nGameHeight; }

// Widescreen vertical letterbox compensation. kaentake's resolution.cpp
// computes this from the aspect-ratio correction; our build does not apply a
// separate top offset, so 0 is the correct no-op here.
int get_adjust_cy() { return 0; }
