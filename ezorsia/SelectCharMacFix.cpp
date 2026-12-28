#include "stdafx.h"
#include "SelectCharMacFix.h"

// R138c: route the route-B gate probe into the weather logger's client.log.
// Defined in Weather/WeatherLog.cpp (always built). Plain C++ linkage.
void WeatherDiag(const char* sFormat, ...);

#include <cctype>
#include <cstring>
#include <intrin.h>
#include <tlhelp32.h>

// R164: defined at the bottom of this file (after the R163 block) but needed by
// SendPacket_Hook, which lives in the anonymous namespace above it.
// Returns non-zero when the outgoing packet must be swallowed.

// R171: the finisher target patch needs the live standing point, whose helper
// is defined much further down this file.
static bool SpStandPoint(unsigned int self, int* sx, int* sy, int* which);

namespace {
constexpr WORD kOpcodeSelectChar = 0x0013;

struct COutPacket {
    int Loopback;
    union {
        unsigned char* Data;
        void* Unk;
        unsigned short* Header;
    };
    unsigned long Size;
    unsigned int Offset;
    int EncryptedByShanda;
};

using SendPacket_t = void(__fastcall*)(void* pThis, void* edx, COutPacket* packet);
static SendPacket_t g_SendPacket = reinterpret_cast<SendPacket_t>(0x0049637B);

static unsigned short ReadU16(const unsigned char* ptr) {
    return static_cast<unsigned short>(ptr[0] | (ptr[1] << 8));
}

static void WriteU16(unsigned char* ptr, unsigned short value) {
    ptr[0] = static_cast<unsigned char>(value & 0xFF);
    ptr[1] = static_cast<unsigned char>((value >> 8) & 0xFF);
}

static bool TryBuildMacFromHostString(const unsigned char* hostString, std::size_t hostLength, char (&macText)[18]) {
    if (hostString == nullptr || hostLength < 12) {
        return false;
    }

    char hexDigits[12] = {};
    std::size_t hexCount = 0;
    for (std::size_t i = 0; i < hostLength; ++i) {
        const unsigned char ch = hostString[i];
        if (ch == '_') {
            break;
        }
        if (!std::isxdigit(ch) || hexCount >= sizeof(hexDigits)) {
            return false;
        }
        hexDigits[hexCount++] = static_cast<char>(std::toupper(ch));
    }

    if (hexCount != sizeof(hexDigits)) {
        return false;
    }

    sprintf_s(
        macText,
        sizeof(macText),
        "%.2s-%.2s-%.2s-%.2s-%.2s-%.2s",
        hexDigits,
        hexDigits + 2,
        hexDigits + 4,
        hexDigits + 6,
        hexDigits + 8,
        hexDigits + 10);
    return true;
}

static bool RewriteSelectCharMacList(COutPacket* packet) {
    if (packet == nullptr || packet->Data == nullptr || packet->Size < 10) {
        return false;
    }

    unsigned char* data = packet->Data;
    const std::size_t packetSize = packet->Size;
    if (ReadU16(data) != kOpcodeSelectChar) {
        return false;
    }

    const std::size_t macLengthPos = 6;
    if (packetSize < macLengthPos + 2) {
        return false;
    }

    const unsigned short macLength = ReadU16(data + macLengthPos);
    const std::size_t macPos = macLengthPos + 2;
    if (packetSize < macPos + macLength + 2 || macLength < 17) {
        return false;
    }

    const std::size_t hostLengthPos = macPos + macLength;
    const unsigned short hostLength = ReadU16(data + hostLengthPos);
    const std::size_t hostPos = hostLengthPos + 2;
    if (packetSize < hostPos + hostLength) {
        return false;
    }

    char canonicalMac[18] = {};
    if (!TryBuildMacFromHostString(data + hostPos, hostLength, canonicalMac)) {
        return false;
    }

    if (macLength == 17 && std::memcmp(data + macPos, canonicalMac, 17) == 0) {
        return false;
    }

    const std::size_t bytesAfterMacs = packetSize - hostLengthPos;
    const std::size_t newMacLength = 17;
    const std::size_t shrinkBytes = macLength - newMacLength;
    unsigned char* newHostLengthPos = data + macPos + newMacLength;
    if (shrinkBytes > 0) {
        std::memmove(newHostLengthPos, data + hostLengthPos, bytesAfterMacs);
    }

    WriteU16(data + macLengthPos, static_cast<unsigned short>(newMacLength));
    std::memcpy(data + macPos, canonicalMac, newMacLength);
    packet->Size = static_cast<unsigned long>(packetSize - shrinkBytes);
    return true;
}

// ---------------------------------------------------------------------------
// R68 rush probe: log client movement packets (opcode 0x29) so we can see
// whether the Assassinate final blow emits a command=8 (dash) segment and what
// coordinates it carries. Pure observer: never rewrites the packet.
//
// v083 movement packet body (server-side AbstractMovementPacketHandler):
//   [u16 opcode=0x29][9 bytes header][u8 numCommands]
//   per command: [u8 command][segment payload]
//     command 8 (assassinate) => xpos i16, ypos i16, xwobble i16, ywobble i16, newstate u8
// We only log packets that actually contain command 7/8/9 (assaulter /
// assassinate / rush), plus a bounded sample of every opcode for alignment.
// ---------------------------------------------------------------------------
static long g_rushProbe = 0;
// R136: the N1/N2 move-element dumps share g_rushProbe with the PKT/SEG
// packet dumps.  N2 fires hundreds of lines per lunge and floods DebugView,
// pushing the one packet that matters (the assassinate cmd-8 segment) out of
// the ring buffer.  Give the node dumps their own gate, OFF by default, so
// assassinRushProbe=1 yields only the clean PKT/SEG/MOVE lines.  The caves stay
// installed (byte-for-byte as before) and merely return early.
static long g_nodeProbe = 0;
static long g_rushNoRush = 0;             // R74: 0=off; 1=cancel assassinate dash
// R75: op=0x29 carries NO pre-dash start (sx==x AND px==x proven on-server:
// both cmd0 and the latched local coord equal the endpoint by send time).
// R76: the only stable origin is the PREVIOUS dash endpoint: standing
// assassinate dashes step a constant -150 in x (434->284, 422->272), so the
// last dash's endpoint == this dash's start. Cache it; the plausible guard
// rejects a stale origin after real walking.
static short g_prevLocalX = 0, g_prevLocalY = 0;   // R75 evidence (== endpoint)
static bool  g_hasPrevLocal = false;
static short g_lastDashX = 0, g_lastDashY = 0;     // R76: previous dash endpoint
static bool  g_hasLastDash = false;
static volatile long s_rushSamples = 0;   // bounded opcode-sample counter
static volatile long s_rushHits = 0;      // bounded command-7/8/9 counter
static volatile long s_segPkts = 0;       // R110: every-movement-packet dump counter
unsigned int g_rushActorThis = 0;         // R70: saved at 0x9C8964 entry by RushActorSaveCave
volatile long g_rushCaveTicks = 0;        // R71: cave execution counter (self-evidence)

// R154: vertical gate for a lunge. Historically all lunge gates required a
// FLAT move (|dy|<=2..4), matching only ground-level captures. A lunge on
// staggered/adjacent platforms has the same |dx|=150 (WZ lt.x) but a real dy
// (measured -61px on a cross-platform landing), so it bypassed EVERY clamp and
// teleported up. This widens only the vertical gate; |dx|=150 + type-3 remain
// the identity. Config assassinLungeMaxDy (default 200) lets the误伤 surface be
// tightened live without a rebuild.
static int g_lungeMaxDy = 200;

// R84: enqueue-point source diagnosis. MoveEnqueueCave is hung INSIDE 0x68a88d
// (the function that serializes movement commands into the client prediction
// queue) at 0x68a89b, and captures ecx=this plus the three stack args at the
// moment of enqueue -- unlike R80 which reads the residual queue at send time.
volatile unsigned int g_enqThis = 0;
volatile unsigned int g_enqArg1 = 0;
volatile unsigned int g_enqArg2 = 0;
volatile unsigned int g_enqArg3 = 0;
volatile long g_enqTicks = 0;
// R84 B-point: 0x68a9d2 (right after `call 0x416563`) captures the decoded
// value that is ADDED to the node coordinate -- this is where a WZ-derived
// field (candidate: |lt.x|) gets applied to the predicted move.
volatile int g_enqDecoded = 0;
volatile long g_enqDecodeTicks = 0;

static void ProbeRushPacket(COutPacket* packet, unsigned int callerVA) {
    if (g_rushProbe == 0 || packet == nullptr || packet->Data == nullptr) {
        return;
    }
    const unsigned char* d = packet->Data;
    const unsigned long size = packet->Size;
    if (size < 12) {
        return;
    }
    const unsigned short opcode = ReadU16(d);
    const unsigned int tick = GetTickCount();

    // R75: capture the actor's live coordinate at EVERY movement packet.
    // px/py below is the value latched at the PREVIOUS packet; for a dash
    // packet that is the last known pre-rush position (this+0x1E4 is already
    // the endpoint by the time we see the dash). Pure observation, no writes.
    const short prevX = g_prevLocalX;
    const short prevY = g_prevLocalY;
    const bool  hadPrev = g_hasPrevLocal;
    if (opcode == 0x29) {
        const unsigned int act = g_rushActorThis;
        if (act > 0x10000 && act < 0x7FFFFFF0) {
            __try {
                const int* lp = reinterpret_cast<const int*>(act);
                g_prevLocalX = static_cast<short>(lp[0x1E4 / 4]);
                g_prevLocalY = static_cast<short>(lp[0x1E8 / 4]);
                g_hasPrevLocal = true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
    }

    // Body starts at d+11: 2-byte opcode + 9-byte header, then numCommands.
    const unsigned long bodyPos = 11;
    const unsigned char numCommands = d[bodyPos];
    if (numCommands == 0 || numCommands > 40) {
        // R136: previously a 0x29 packet with numCommands==0 was silently
        // dropped here -- exactly the shape a cancelled dash could take. Log
        // it (bounded) so "no PKT line for the lunge" can never be mistaken
        // for "no packet was sent".
        if (opcode == 0x29) {
            if (InterlockedIncrement(&s_segPkts) <= 400) {
                char line[128];
                wsprintfA(line, "[rush] PKT#%d t=%u n=%u size=%lu NOSEG\r\n",
                          static_cast<int>(s_segPkts), tick, numCommands, size);
                OutputDebugStringA(line);
            }
        } else if (InterlockedIncrement(&s_rushSamples) <= 40) {
            // Bounded opcode sample so an unexpected opcode can still be discovered.
            char line[128];
            wsprintfA(line, "[rush] SAMPLE op=%04X size=%lu t=%u\r\n",
                      opcode, size, tick);
            OutputDebugStringA(line);
        }
        return;
    }

    // Walk segments; only emit when a dash-like command (7/8/9) is present.
    //
    // R110: every segment is also recorded (cmd/x/y/duration) so the whole
    // packet can be dumped. The point is to settle a question R74 opened but
    // never proved: is command 8 the Assassinate lunge, or just the ordinary
    // move segment? A walking-only run answers it immediately.
    struct SegRec { unsigned char cmd; short x; short y; unsigned short dur; };
    SegRec segs[40];
    unsigned char segCount = 0;
    unsigned long pos = bodyPos + 1;
    bool hasDash = false;
    unsigned char cmds[40];
    unsigned char cmdCount = 0;
    int dashCmd = -1;
    short dashX = 0, dashY = 0;
    short startX = 0, startY = 0;
    bool gotStart = false;
    unsigned long dashXOff = 0;    // R74: byte offset of dash x in the packet
    unsigned long startXOff = 0;   // R74: byte offset of start x (cmd 0/5/17)
    for (unsigned char i = 0; i < numCommands && pos < size; ++i) {
        const unsigned char cmd = d[pos++];
        if (cmdCount < 40) cmds[cmdCount++] = cmd;
        SegRec rec;
        rec.cmd = cmd;
        rec.x = 0;
        rec.y = 0;
        rec.dur = 0;
        if (cmd == 8 || cmd == 7 || cmd == 9) {
            hasDash = true;
            dashCmd = cmd;
            if (pos + 8 <= size) {
                dashXOff = pos;
                dashX = static_cast<short>(d[pos] | (d[pos + 1] << 8));
                dashY = static_cast<short>(d[pos + 2] | (d[pos + 3] << 8));
                rec.x = dashX;
                rec.y = dashY;
            }
            // 7/8/9 segment payload = 9 bytes (x,y,xwobble,ywobble,newstate).
            pos += 9;
        } else if (cmd == 0 || cmd == 5 || cmd == 17) {
            if (pos + 4 <= size) {
                rec.x = static_cast<short>(d[pos] | (d[pos + 1] << 8));
                rec.y = static_cast<short>(d[pos + 2] | (d[pos + 3] << 8));
                if (pos + 12 <= size) {
                    rec.dur = static_cast<unsigned short>(d[pos + 11] | (d[pos + 12] << 8));
                }
            }
            if (!gotStart && pos + 4 <= size) {
                startXOff = pos;
                startX = static_cast<short>(d[pos] | (d[pos + 1] << 8));
                startY = static_cast<short>(d[pos + 2] | (d[pos + 3] << 8));
                gotStart = true;
            }
            pos += 13;   // x,y,xwob,ywob,fh,newstate,duration
        } else if (cmd == 1 || cmd == 2 || cmd == 6 || cmd == 12 || cmd == 13
                   || cmd == 16 || cmd == 18 || cmd == 19 || cmd == 20 || cmd == 22) {
            if (pos + 6 <= size) {
                rec.x = static_cast<short>(d[pos] | (d[pos + 1] << 8));
                rec.y = static_cast<short>(d[pos + 2] | (d[pos + 3] << 8));
                rec.dur = static_cast<unsigned short>(d[pos + 5] | (d[pos + 6] << 8));
            }
            pos += 7;    // relative: x,y (4) + newstate (1) + duration (2)
        } else if (cmd == 3 || cmd == 4 || cmd == 11 || cmd == 14) {
            if (pos + 4 <= size) {
                rec.x = static_cast<short>(d[pos] | (d[pos + 1] << 8));
                rec.y = static_cast<short>(d[pos + 2] | (d[pos + 3] << 8));
            }
            pos += 9;    // teleport / chair / jump-down: x,y,xwob,ywob,newstate
        } else if (cmd == 10) {
            pos += 1;    // change equip
        } else {
            break;       // unknown command: stop walking, keep the header info
        }
        if (segCount < 40) segs[segCount++] = rec;
    }

    // R110: dump every movement packet, walking included. Bounded so a long
    // session cannot flood DebugView.
    if (opcode == 0x29 && InterlockedIncrement(&s_segPkts) <= 400) {
        char pl[200];
        const int pn = static_cast<int>(s_segPkts);
        wsprintfA(pl, "[rush] PKT#%d t=%u n=%u size=%lu dash=%d\r\n",
                  pn, tick, numCommands, size, hasDash ? 1 : 0);
        OutputDebugStringA(pl);
        for (unsigned char i = 0; i < segCount; ++i) {
            wsprintfA(pl, "[rush] SEG %d.%u cmd=%u x=%d y=%d dur=%u\r\n",
                      pn, i, segs[i].cmd, segs[i].x, segs[i].y, segs[i].dur);
            OutputDebugStringA(pl);
        }
    }
    if (!hasDash) {
        return;
    }
    if (InterlockedIncrement(&s_rushHits) > 60) {
        return;          // hard cap so the log stays readable
    }
    char line[320];
    char cmdStr[121];
    cmdStr[0] = 0;
    for (unsigned char i = 0; i < cmdCount; ++i) {
        char tmp[8];
        wsprintfA(tmp, "%u,", cmds[i]);
        strncat_s(cmdStr, sizeof(cmdStr), tmp, _TRUNCATE);
    }
    wsprintfA(line, "[rush] MOVE op=%04X n=%u t=%u cmds=%s dash=%d x=%d y=%d sx=%d sy=%d gotS=%d px=%d py=%d hasP=%d lx=%d ly=%d hasL=%d size=%lu caller=%08X ctick=%ld\r\n",
              opcode, numCommands, tick, cmdStr, dashCmd, dashX, dashY,
              startX, startY, gotStart ? 1 : 0,
              prevX, prevY, hadPrev ? 1 : 0,
              g_lastDashX, g_lastDashY, g_hasLastDash ? 1 : 0,
              size, callerVA, g_rushCaveTicks);
    OutputDebugStringA(line);

    // R84: enqueue-point source evidence. Print the slot captured INSIDE
    // 0x68a88d at the moment the move command was queued, plus the decoded
    // value from 0x416563 that is added to the node coordinate (0x68a9d7
    // `movsx ecx,[node+0x10]; add ecx,eax`). If |decoded| tracks |lt.x|
    // (was 150, then 120, now 10/15) this is the application point where the
    // WZ-derived rush field lands on the predicted move -- the "thing that
    // reads lt and applies it to the last hit" the owner asked about.
    if (dashCmd == 8 && s_rushHits <= 10) {
        char el[256];
        wsprintfA(el, "[rush] ENQ ticks=%ld dtick=%ld this=%08X a1=%08X a2=%08X a3=%08X dec=%d\r\n",
                  g_enqTicks, g_enqDecodeTicks, g_enqThis, g_enqArg1,
                  g_enqArg2, g_enqArg3, g_enqDecoded);
        OutputDebugStringA(el);

        // Dump the two non-scalar args as memory windows. a2/a3 are the
        // `push ebx` values from the caller; a1 is `lea eax,[ebp-0x28]` (the
        // move-command buffer whose [+0x10]-offset nodes 0x68a88d walks).
        __try {
            const unsigned int slots[3] = { g_enqArg1, g_enqArg2, g_enqArg3 };
            for (int si = 0; si < 3; ++si) {
                const unsigned int p = slots[si];
                if (p <= 0x10000 || p >= 0x7FFFFFF0) continue;
                const int* w = reinterpret_cast<const int*>(p);
                char ml[240];
                wsprintfA(ml, "[rush] ENQ a%d[%08X] +00=%d +04=%d +08=%d +0C=%d +10=%d +14=%d +18=%d +1C=%d\r\n",
                          si + 1, p, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
                OutputDebugStringA(ml);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            OutputDebugStringA("[rush] ENQ arg memory unreadable\r\n");
        }
    }

    // R77: dump the 9-byte packet header (d+2..d+10) as raw bytes + i16 words.
    // Static: this header is filled from this+0x30/0x48/0x60/0x78 via fild/fstp
    // float conversion in 0x9cb992; never measured before. If any word tracks
    // the pre-rush origin it removes the need for cross-packet caching.
    {
        char hh[192];
        const unsigned char* h = d + 2;
        wsprintfA(hh, "[rush] HEADER %02X%02X %02X%02X %02X%02X %02X%02X %02X w=%d,%d,%d,%d want=%d,%d\r\n",
                  h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[8],
                  static_cast<short>(ReadU16(h)), static_cast<short>(ReadU16(h + 2)),
                  static_cast<short>(ReadU16(h + 4)), static_cast<short>(ReadU16(h + 6)),
                  dashX, dashY);
        OutputDebugStringA(hh);
    }

    // R76 scheme B (source-level): cancel the Assassinate dash.
    // R74 sx and R75 latched-local were both proven == endpoint (no origin in
    // the packet at send time). R76 origin = PREVIOUS dash endpoint (lx/ly),
    // cached across packets: standing assassinate steps a constant -150 in x,
    // so the last dash endpoint is this dash's start. Guard:
    //   - hasL (never act on the very first dash, no origin yet);
    //   - dx/dy non-zero but a modest dash step (<=512 px), so a stale origin
    //     after genuine walking cannot teleport the player.
    // BOTH sides must agree: rewrite the dash endpoint in the packet AND the
    // local authoritative coordinate to the same origin => no rubber-band.
    // Default g_rushNoRush=0 => pure observation, zero gameplay change.
    if (dashCmd == 8) {
        const short originX = g_lastDashX;
        const short originY = g_lastDashY;
        const int dx = static_cast<int>(dashX) - static_cast<int>(originX);
        const int dy = static_cast<int>(dashY) - static_cast<int>(originY);
        const bool plausible = g_hasLastDash && (dx != 0 || dy != 0)
                            && dx >= -512 && dx <= 512 && dy >= -512 && dy <= 512;
        if (g_rushNoRush != 0 && plausible && dashXOff != 0) {
            char nl[256];
            wsprintfA(nl, "[rush] NORUSH dash=%d,%d origin=%d,%d dx=%d dy=%d off=%lu\r\n",
                      dashX, dashY, originX, originY, dx, dy, dashXOff);
            OutputDebugStringA(nl);
            // Rewrite packet dash endpoint = cached origin (both x and y).
            WriteU16(const_cast<unsigned char*>(d) + dashXOff, static_cast<unsigned short>(originX));
            WriteU16(const_cast<unsigned char*>(d) + dashXOff + 2, static_cast<unsigned short>(originY));

            // Roll local coordinate back to the same origin so client/server agree.
            const unsigned int actor = g_rushActorThis;
            if (actor > 0x10000 && actor < 0x7FFFFFF0) {
                __try {
                    int* local = reinterpret_cast<int*>(actor);
                    local[0x1E4 / 4] = static_cast<int>(originX);
                    local[0x1E8 / 4] = static_cast<int>(originY);
                    char al2[160];
                    wsprintfA(al2, "[rush] NORUSH localNow=%d,%d\r\n",
                              local[0x1E4 / 4], local[0x1E8 / 4]);
                    OutputDebugStringA(al2);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                    OutputDebugStringA("[rush] NORUSH local write FAILED\r\n");
                }
            }
        }
        // R78: cache where the actor ACTUALLY lands after this dash. When the
        // switch rewrites packet+local back to origin, the actor stays at
        // origin -- caching the raw endpoint instead makes the NEXT dash's
        // origin one step ahead of the real position (+150 drift per dash).
        // When off / rewrite skipped, the actor really is at the endpoint, so
        // cache that. Maintained even with the switch off so the first on-dash
        // already has a valid origin.
        if (g_rushNoRush != 0 && plausible && dashXOff != 0) {
            g_lastDashX = originX;   // rolled back: actor sits at origin
            g_lastDashY = originY;
        } else {
            g_lastDashX = dashX;     // no rewrite: actor sits at endpoint
            g_lastDashY = dashY;
        }
        g_hasLastDash = true;
    }

    // R71: unconditional self-evidence. Previously the ACTOR line was gated
    // by `actor > 0x10000`, so a cave that never stored ecx produced silence.
    // Now always print the raw pointer and the cave tick count, so one run
    // distinguishes: cave never ran (ticks=0) / cave ran but ecx=0 / valid.
    {
        char hl[128];
        wsprintfA(hl, "[rush] ACTOR raw=%08X ctick=%ld\r\n",
                  g_rushActorThis, g_rushCaveTicks);
        OutputDebugStringA(hl);
    }
    const unsigned int actor = g_rushActorThis;
    if (actor > 0x10000 && actor < 0x7FFFFFF0) {
        __try {
            const int* p = reinterpret_cast<const int*>(actor);
            char al[192];
            wsprintfA(al, "[rush] FIELDS this=%08X +20=%d +40=%d +60=%d +78=%d +258=%d\r\n",
                      actor, p[8], p[16], p[24], p[30], p[150]);
            OutputDebugStringA(al);

            // R73: the R72 static guess (this+0x60/+0x78) reads garbage, so
            // stop guessing. Scan this very object for the EXACT endpoint the
            // current packet carries (dashX/dashY from this packet). Whichever
            // offset holds it is the real local-coordinate slot. Check int32
            // AND double; bounded to 0x800 bytes / 24 hits to stay log-safe.
            const unsigned char* base = reinterpret_cast<const unsigned char*>(actor);
            char sl[176];
            int hits = 0;
            for (unsigned int off = 0; off + 8 <= 0x800 && hits < 24; off += 4) {
                const int iv = *reinterpret_cast<const int*>(base + off);
                const double dv = *reinterpret_cast<const double*>(base + off);
                if (iv == static_cast<int>(dashX) || iv == static_cast<int>(dashY) ||
                    dv == static_cast<double>(dashX) || dv == static_cast<double>(dashY)) {
                    wsprintfA(sl, "[rush] HIT off=+%03X i=%d d=%.3f want=%d,%d\r\n",
                              off, iv, dv, static_cast<int>(dashX), static_cast<int>(dashY));
                    OutputDebugStringA(sl);
                    ++hits;
                }
            }
            if (hits == 0) {
                OutputDebugStringA("[rush] HIT none +0..+7F8 (this is not the coord object)\r\n");
            }

            // R80: dump the movement-command queue that 0x68a88d serializes.
            // [this+0x20] holds the intrusive-list head pointer; 0x68a88d reads
            // nodes with [node+0xc]=count, [node+0x10]=coord, and re-encodes the
            // timestamp via 0x416563/0x4165b1. THIS is the client-side prediction
            // path that actually moves the character on screen -- unlike the
            // packet endpoint and this+0x1E4 we rewrote (both proved inert).
            // Pure observation: bounded to the first 6 dash packets.
            if (s_rushHits <= 6) {
                const unsigned int qh = *reinterpret_cast<const unsigned int*>(base + 0x20);
                char ql[256];
                wsprintfA(ql, "[rush] QUEUE head=%08X this=%08X want=%d,%d\r\n",
                          qh, actor, static_cast<int>(dashX), static_cast<int>(dashY));
                OutputDebugStringA(ql);
                if (qh > 0x10000 && qh < 0x7FFFFFF0) {
                    const unsigned char* qb = reinterpret_cast<const unsigned char*>(qh) - 0x20;
                    for (int row = 0; row < 5; ++row) {
                        const int* qi = reinterpret_cast<const int*>(qb + row * 16);
                        wsprintfA(ql, "[rush] QMEM %+03X %08X %08X %08X %08X\r\n",
                                  static_cast<int>(row * 16) - 0x20,
                                  static_cast<unsigned>(qi[0]), static_cast<unsigned>(qi[1]),
                                  static_cast<unsigned>(qi[2]), static_cast<unsigned>(qi[3]));
                        OutputDebugStringA(ql);
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            OutputDebugStringA("[rush] FIELDS/HIT unreadable\r\n");
        }
    }
}

// R72: FIX hook point. R70 hung this cave at 0x9C8964 believing it was the
// move-packet sender's entry; it is NOT - 0x9C8964 belongs to function
// 0x9c857e, while the actual send call (0x9cbb81 call 0x49637b, caller
// 0x9CBB86) lives in a DIFFERENT function 0x9cb992 (12.8KB away), whose entry
// uses an SEH prologue that R70's func-boundary tool missed. Result: cave
// never ran (ctick=0).
// Real function 0x9cb992 layout (verified by capstone dump):
//   0x9cb9a0  mov edi, ecx             ; edi = this (character object)
//   0x9cb9a2  lea ecx, [edi+0x1ac]     ; <-- clean 6-byte window for the cave
//   0x9cb9c5  lea esi, [edi+0x20]      ; esi = coord struct = this+0x20
//   [esi+0x40]=this+0x60 write x ; [esi+0x58]=this+0x78 write y
//   [edi+0x258] selects move branch (3/4 = special).
// New cave overwrites the 6-byte lea @0x9cb9a2 (after SEH prologue, edi=this
// ready), saves edi, re-emits the lea, resumes at 0x9cb9a8. pushfd/popfd keep
// EFLAGS bit-identical so no downstream branch is disturbed.
extern "C" void DashTopClamp(unsigned int actor);   // R132

extern "C" __declspec(naked) void RushActorSaveCave(void) {
    __asm {
        pushfd
        pushad
        inc  g_rushCaveTicks          ; R71: self-evidence - cave actually ran
        push edi
        call DashTopClamp             ; R132: pull +0x20 back before this frame
        add  esp, 4                   ;       builds the path / 0x29 packet
        mov  g_rushActorThis, edi     ; edi = this @0x9cb9a0
        popad
        popfd
        lea  ecx, [edi + 0x1ac]       ; replay original 6 bytes @0x9cb9a2
        push 0x009CB9A8
        ret
    }
}

// R84 A-point: inside 0x68a88d (movement-command enqueue). ecx=this; the
// three stdcall args sit at [ebp+8]/[+0xc]/[+0x10] (SEH frame already built by
// the 0xa60b98 prologue at 0x68a892). Capture, then replay the 6 overwritten
// bytes `xor edx,edx; push esi; push edi; mov ebx,ecx`, resume at 0x68a8a1.
extern "C" __declspec(naked) void MoveEnqueueCave(void) {
    __asm {
        pushfd
        inc  g_enqTicks
        mov  eax, [ebp + 0x10]        ; arg3 (caller push ebx @0x9cbb66)
        mov  g_enqArg3, eax
        mov  eax, [ebp + 0x0C]        ; arg2 (caller push ebx @0x9cbb67)
        mov  g_enqArg2, eax
        mov  eax, [ebp + 0x08]        ; arg1 (caller push eax=&[ebp-0x28] @0x9cbb6b)
        mov  g_enqArg1, eax
        mov  g_enqThis, ecx
        popfd
        xor  edx, edx                 ; replay @0x68a89b
        push esi                      ; replay @0x68a89d
        push edi                      ; replay @0x68a89e
        mov  ebx, ecx                 ; replay @0x68a89f
        push 0x0068A8A1
        ret
    }
}

// R84 B-point: right after `call 0x416563` in 0x68a88d. EAX holds the decoded
// value that 0x68a9d7 adds to the node coordinate (`movsx ecx,[node+0x10];
// add ecx,eax`). Capture EAX, replay the 5 overwritten bytes
// `pop ecx; pop ecx; mov ecx,[ebp-0x14]`, resume at 0x68a9d7.
extern "C" __declspec(naked) void MoveDecodeCave(void) {
    __asm {
        pushfd
        inc  g_enqDecodeTicks
        mov  g_enqDecoded, eax
        popfd
        pop  ecx                      ; replay @0x68a9d2
        pop  ecx                      ; replay @0x68a9d3
        mov  ecx, [ebp - 0x14]        ; replay @0x68a9d4
        // NOTE: eax holds the value returned by call 0x416563 (the residual
        // that 0x68a9db is about to add). "mov eax,imm / jmp eax" - the old
        // form - destroyed it, so every probe-on run added 0x0068A9D7 into
        // the encoder. push imm32 + ret jumps without touching any register.
        push 0x0068A9D7
        ret
    }
}

// ---------------------------------------------------------------------------
// R109 probe: the DISPLACEMENT BODY itself.
//
// R84/R85 only ever captured the decoded value returned by `call 0x416563`
// (which measured 0) and never printed `word [node+0x10]` - the actual word
// array that is added into the prediction accumulator. Both application points
// read that same field:
//   0x68a8ce  movsx ecx, word [eax+0x10] ; add [ebx+0x5c], ecx   (7 bytes)
//   0x68a9d7  movsx ecx, word [ecx+0x10] ; add ecx, eax          (6 bytes)
// This probe prints it (plus node+0x0c, the accumulator, the gate at
// [queue+0x40] and the raw command struct) and changes NOTHING: the original
// instructions are replayed verbatim afterwards.
// ---------------------------------------------------------------------------
volatile long g_nodeWTicks = 0;
volatile long g_nodeW2Ticks = 0;
static volatile long s_nodeWLogged = 0;
static int s_cmdLines = 0;               // R111a: sample the command struct only a few times
// R111a: incremented by the 0x68a9b6 clamp cave. The N2 line prints it, and N2
// sits 0x1C bytes downstream in the SAME iteration, so "cc stays 0 while N2
// prints" proves the clamp cave is not running (not installed / wrong site).
volatile long g_clampCalls = 0;
volatile int g_dashClampOn = 0;          // R111 clamp: 1 = rewrite, 0 = log only

static bool ProbeBytesMatch(unsigned int va, const unsigned char* exp, int n) {
    __try {
        for (int i = 0; i < n; ++i) {
            if (*reinterpret_cast<const unsigned char*>(va + i) != exp[i]) return false;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void ProbeNodeWords(const char* tag, const void* node, const void* queue, int extra) {
    if (InterlockedIncrement(&s_nodeWLogged) > 1500) return;
    __try {
        const int n = reinterpret_cast<int>(node);
        const int q = reinterpret_cast<int>(queue);
        int cnt = -1, w = 0, w2 = 0, w3 = 0, w4 = 0, acc = -1, gate = -1;
        int ty = -1, ex = 0, ey = 0;
        if (n > 0x10000) {
            // R111a: node is the move-path ELEMENT, and +0 is its type byte
            // (0x68a922 does `cmp byte [esi],0`). Printing type/x/y is what
            // tells us whether a type-3 element ever reaches this loop at all.
            ty  = *reinterpret_cast<const unsigned char*>(n);
            ex  = *reinterpret_cast<const short*>(n + 0x02);
            ey  = *reinterpret_cast<const short*>(n + 0x04);
            cnt = *reinterpret_cast<const short*>(n + 0x0C);
            w   = *reinterpret_cast<const short*>(n + 0x10);
            w2  = *reinterpret_cast<const short*>(n + 0x12);
            w3  = *reinterpret_cast<const short*>(n + 0x14);
            w4  = *reinterpret_cast<const short*>(n + 0x16);
        }
        if (q > 0x10000) {
            acc  = *reinterpret_cast<const int*>(q + 0x5C);
            gate = *reinterpret_cast<const int*>(q + 0x40);
        }
        // NOTE: wsprintfA has no '%+d' flag - it prints the literal "+d" and
        // leaves every following argument unconsumed, which is exactly what the
        // first capture showed (all 300 lines identical garbage).
        char line[256];
        // R111a: site is the first byte of the clamp hook (must be 0xE9 once it
        // is armed) and mode is the parsed assassinateDashClamp. N2 runs in the
        // same loop as the clamp cave, so if site!=E9 while N2 prints, the
        // clamp simply was not installed -- no need for the startup log.
        const unsigned int site = *reinterpret_cast<const unsigned char*>(0x0068A9B6);
        wsprintfA(line,
                  "[rush] %s t=%u node=%08X ty=%d x=%d y=%d cnt=%d w=%d acc=%d gate=%08X v=%d cc=%d site=%02X mode=%d\r\n",
                  tag, static_cast<unsigned>(GetTickCount()), n, ty, ex, ey,
                  cnt, w, acc, gate, extra,
                  static_cast<int>(g_clampCalls), site, static_cast<int>(g_dashClampOn));
        OutputDebugStringA(line);

        // Raw command struct (arg1 of 0x68a88d, latched at 0x68a89b) - first 32B.
        // R111a: the 2nd capture showed it carries no dash flag at all, so it is
        // only sampled a few times now instead of on every element.
        const int a1 = static_cast<int>(g_enqArg1);
        if (a1 > 0x10000 && s_cmdLines < 8) {
            const int* d = reinterpret_cast<const int*>(a1);
            ++s_cmdLines;
            wsprintfA(line, "[rush] %s CMD %08X %08X %08X %08X %08X %08X %08X %08X\r\n",
                      tag, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
            OutputDebugStringA(line);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { }
}

extern "C" void MoveNodeProbe(const void* node, const void* queue) {
    if (g_rushProbe == 0 || g_nodeProbe == 0) return;   // R136: node gate
    InterlockedIncrement(&g_nodeWTicks);
    ProbeNodeWords("N1", node, queue, 0);
}

extern "C" void MoveNode2Probe(const void* node, int decoded, const void* queue) {
    if (g_rushProbe == 0 || g_nodeProbe == 0) return;   // R136: node gate
    InterlockedIncrement(&g_nodeW2Ticks);
    ProbeNodeWords("N2", node, queue, decoded);
}

// 0x68a8ce: overwrite 7 bytes (movsx ecx,[eax+0x10] / add [ebx+0x5c],ecx),
// resume at 0x68a8d5.
extern "C" __declspec(naked) void MoveNodeCave(void) {
    __asm {
        pushfd
        pushad
        push ebx                      ; 2nd arg (right-most pushes first)
        push eax                      ; 1st arg: node
        call MoveNodeProbe
        add  esp, 8
        popad
        popfd
        movsx ecx, word ptr [eax + 0x10]
        add  [ebx + 0x5c], ecx
        push 0x0068A8D5          ; eax is the list node, 0x68a8d5 reads it
        ret
    }
}

// 0x68a9d7: overwrite 6 bytes (movsx ecx,[ecx+0x10] / add ecx,eax),
// resume at 0x68a9dd. NOTE: R84's MoveDecodeCave already covers 0x68a9d2..d6
// and resumes exactly at 0x68a9d7, so the two caves chain cleanly.
extern "C" __declspec(naked) void MoveNode2Cave(void) {
    __asm {
        pushfd
        pushad
        push ebx                      ; 3rd arg: queue object (still this at 0x68a9d7)
        push eax                      ; 2nd arg: decoded value from 0x416563
        push ecx                      ; 1st arg: node ([ebp-0x14])
        call MoveNode2Probe
        add  esp, 12
        popad
        popfd
        movsx ecx, word ptr [ecx + 0x10]
        add  ecx, eax
        push 0x0068A9DD
        ret
    }
}

// ---------------------------------------------------------------------------
// R111/R112: assassinate final-hit lunge clamp (path element level).
//
// History of this comment: R111 claimed 0x68a88d (CMovePath::Flush) walks the
// path elements, clones them and serialises the clones into the 0x29 packet,
// and hooked 0x68a9b6 to rewrite the source element. The 2026-11-19 22:45
// capture disproved that -- the cave ran (site=E9, mode=1, cc 1..151) but saw
// only type-0 elements at x = 1274/1095/943/766, a 4-slot ring that never
// matches the packet. Reason: Flush checks its 3rd argument at 0x68a973 and
// jumps to 0x68aa0e when it is zero, which is exactly what the move-packet
// sender does (0x9cbb66 pushes two zeros). The 0x68a9b6 loop only runs on the
// other branch, which that packet never takes.
//
// The real serialiser is 0x68a563 -- see MoveSegClampCave below.
//
// Element layout, read off 0x68a922..0x68a959 and the serializer itself:
//
//   +0x00  byte   command type  (0 = walk, 8 = dash marker, 3 = teleport)
//   +0x02  short  x
//   +0x04  short  y
//   +0x06  short  x wobble
//   +0x08  short  y wobble
//   +0x0a  byte   stance / new state
//   +0x0c  short
//   +0x10  short  duration budget (always sums to 1080 per packet)
//
// 2026-11-19 capture (walking vs assassinate back to back) shows the lunge is a
// *single* type-3 element of exactly +150 px, always emitted right after a
// type-8 element and never present in a walking packet:
//
//   c0(676,-1825,d120) c8(676,-1825) c3(826,-1826) c0(826,...) c0(826,...)
//
// Clamping only the packet bytes would make client and server disagree, which
// is the 闪回 that killed R68~R79. Clamping the element itself keeps both in
// sync because the packet and the local executor read the same element.
// ---------------------------------------------------------------------------
static volatile long s_clampHits = 0;
static int s_prevX = 0;
static int s_prevY = 0;
static int s_havePrev = 0;
// R114: the lunge is NOT carried by the type-3 element alone.
//
// The 2026-11-19 22:50 capture shows every assassinate packet as
//   0(start) 8(marker) 3(start+/-150) 0(=lunge target) 0(=lunge target)
// e.g. PKT#19  c3 x=835, then c0 x=835 dur=30, then c0 x=835 dur=300.
// R112 rewired the type-3 element and the packet really left as
//   SEG 19.2 cmd=3 x=685 / SEG 19.3 cmd=0 x=835 dur=30 / 19.4 x=835 dur=300
// so the 150 px came straight back as a 30 ms walk (5000 px/s) -- the lunge the
// owner still saw. Only clamping both halves removes it.
//
// So after a clamp we keep rewriting the trailing type-0 elements that still
// carry the original target. Every capture has exactly two of them (the 30 ms
// step plus the standing segment), hence the budget of 2. Any other element
// ends the carry, so a leftover budget can never bleed into the next packet.
static int s_holdFromX = 0;
static int s_holdFromY = 0;
static int s_holdToX = 0;
static int s_holdToY = 0;
static int s_holdLeft = 0;

// R115: R76 already had a "cancel the dash on both sides" path (the NORUSH
// switch) that rewrote the packet AND actor+0x1E4/+0x1E8 -- but its switch
// defaulted to 0 and was never flown, so the field was never proven.
//
// The R114 capture settles the question R76 could not: the packet really is
// rewritten (SEG shows cmd=3 x=685 and the CV marks) and the avatar still
// lunges, with no rubber-band. So the serialised element is NOT what the local
// executor moves along -- writing it can only ever fix the server side.
// Drive the authoritative coordinate too, and print all four candidate fields
// (0x1DC/0x1E0 came from the R72 HIT scan, 0x1E4/0x1E8 from R76) so the next
// capture says which pair is live instead of guessing.
static void ClampTouchActor(int x, int y) {
    const unsigned int actor = g_rushActorThis;
    if (actor <= 0x10000 || actor >= 0x7FFFFFF0) {
        OutputDebugStringA("[rush] CLAMP actor missing\r\n");
        return;
    }
    __try {
        int* a = reinterpret_cast<int*>(actor);
        char line[224];
        wsprintfA(line, "[rush] CLAMP a=%08X d8=%d dC=%d e0=%d e4=%d want=%d,%d\r\n",
                  actor, a[0x1DC / 4], a[0x1E0 / 4], a[0x1E4 / 4], a[0x1E8 / 4], x, y);
        OutputDebugStringA(line);
        a[0x1E4 / 4] = x;
        a[0x1E8 / 4] = y;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        OutputDebugStringA("[rush] CLAMP actor write FAILED\r\n");
    }
}

extern "C" void ClampSegElemImpl(const void* elem) {
    if (elem == 0) return;
    unsigned char* e = const_cast<unsigned char*>(static_cast<const unsigned char*>(elem));
    const long n = InterlockedIncrement(&g_clampCalls);
    const int type = e[0];
    int x = *reinterpret_cast<const short*>(e + 2);
    int y = *reinterpret_cast<const short*>(e + 4);
    const int dx = s_havePrev ? (x - s_prevX) : 0;
    const int dy = s_havePrev ? (y - s_prevY) : 0;
    const int adx = (dx < 0) ? -dx : dx;
    bool held = false;

    // R114: drag the landing segments back to the clamped coordinate.
    if (s_holdLeft > 0) {
        if (type == 0 && x == s_holdFromX && y == s_holdFromY) {
            *reinterpret_cast<short*>(e + 2) = static_cast<short>(s_holdToX);
            *reinterpret_cast<short*>(e + 4) = static_cast<short>(s_holdToY);
            x = s_holdToX;
            y = s_holdToY;
            --s_holdLeft;
            held = true;
            InterlockedIncrement(&s_clampHits);
            ClampTouchActor(x, y);
        } else {
            s_holdLeft = 0;
        }
    }

    if (s_havePrev && type == 3) {
        // A lunge in either direction: |dx| == 150 (the WZ attack range), dy
        // flat. R112 only accepted +100..+220, so 5 of the 6 captured packets
        // (all dx = -150, walking left) were never touched.
        const bool lunge = (adx >= 100 && adx <= 220 &&
                            dy >= -g_lungeMaxDy && dy <= g_lungeMaxDy);
        if (lunge && g_dashClampOn) {
            s_holdFromX = x;
            s_holdFromY = y;
            s_holdToX = s_prevX;
            s_holdToY = s_prevY;
            s_holdLeft = 2;
            *reinterpret_cast<short*>(e + 2) = static_cast<short>(s_prevX);
            *reinterpret_cast<short*>(e + 4) = static_cast<short>(s_prevY);
            x = s_prevX;
            y = s_prevY;
            held = true;
            InterlockedIncrement(&s_clampHits);
            ClampTouchActor(x, y);
        }
    }

    // Keep the log cheap: walking packets are serialised many times a second,
    // and a wsprintfA on every element is a real main-thread cost.
    if (n <= 200 || type == 3 || held) {
        char line[168];
        wsprintfA(line, "[rush] S n=%d t=%d x=%d y=%d dx=%d dy=%d a=%02X c=%d w=%d m=%d%s%s\r\n",
                  static_cast<int>(n), type, x, y, dx, dy,
                  static_cast<int>(e[0x0A]),
                  static_cast<int>(*reinterpret_cast<const short*>(e + 0x0C)),
                  static_cast<int>(*reinterpret_cast<const short*>(e + 0x10)),
                  static_cast<int>(g_dashClampOn),
                  (s_havePrev && type == 3) ? " T3" : "",
                  held ? " CV" : "");
        OutputDebugStringA(line);
    } else if ((n % 400) == 0) {
        char line[96];
        wsprintfA(line, "[rush] S alive n=%d hits=%d\r\n",
                  static_cast<int>(n), static_cast<int>(s_clampHits));
        OutputDebugStringA(line);
    }

    s_prevX = x;
    s_prevY = y;
    s_havePrev = 1;
}

extern "C" void ClampSegElemReset(void) {
    s_havePrev = 0;
    s_holdLeft = 0;
}

// R112: the real serialiser is 0x68a563, not the Flush clone loop.
//
// Flush (0x68a88d) branches on its third argument: the 0x29 move packet send at
// 0x9cbb6c pushes (packet,0,0), so arg3 == 0 and control jumps to 0x68aa0e,
// which calls 0x68a563(path, packet). Every segment of the packet is written
// there: 0x68a5f3 reads the element type byte, writes it as the command code,
// then a jump table at 0x68a7cc dispatches on that type to emit the payload.
//
// The 0x68a9b6 clone loop R111 hooked belongs to the *arg3 != 0* branch, which
// the move packet never takes. The 2026-11-19 22:45 capture proves it: the cave
// ran 151 times (site=E9, mode=1) and every element it saw was type 0 with
// x cycling 1274/1095/943/766 -- a 4-slot ring unrelated to the packet, whose
// segments read 676/826/976/1126/1276/1426.
//
// So clamp at the serialiser instead. edi = element, and rewriting x/y here
// happens before the switch reads them, so the packet and the local executor
// (same element memory) both see the clamped value.
//
// Site 0x68a5f3 is exactly 5 bytes of instructions:
//     8A 07        mov  al,[edi]
//     89 4D 08     mov  [ebp+8],ecx
// so the 5-byte jmp replaces them one for one and the resume point 0x68a5f8 is
// clean. Both instructions are replayed after the C call.
extern "C" __declspec(naked) void MoveSegClampCave(void) {
    __asm {
        pushfd
        pushad
        push edi                      ; 1st arg: element being serialised
        call ClampSegElemImpl
        add  esp, 4
        popad
        popfd
        mov  al, byte ptr [edi]       ; replay 0x68a5f3
        mov  dword ptr [ebp + 8], ecx ; replay 0x68a5f5
        push 0x0068A5F8
        ret
    }
}

void RushProbeSetImpl(bool enable) {
    g_rushProbe = enable ? 1 : 0;
    if (enable) {
        InterlockedExchange(&s_rushSamples, 0);
        InterlockedExchange(&s_rushHits, 0);
        InterlockedExchange(&s_segPkts, 0);
        // R115: the dash clamp may have installed this cave already.
        if (*reinterpret_cast<unsigned char*>(0x009CB9A2) != 0xE9) {
            Memory::CodeCave(&RushActorSaveCave, 0x009CB9A2, 6);   // R72: real send func 0x9cb992
        }
        // R84: enqueue-point source caves (pure observation).
        Memory::CodeCave(&MoveEnqueueCave, 0x0068A89B, 6);     // this + 3 args
        Memory::CodeCave(&MoveDecodeCave, 0x0068A9D2, 5);      // 0x416563 decoded value
        // R109: displacement-body probe. Both sites are verified against the
        // stock bytes first; a mismatch means a different client build, so the
        // cave is skipped instead of detouring into the unknown.
        static const unsigned char kNode1[7] = { 0x0F, 0xBF, 0x48, 0x10, 0x01, 0x4B, 0x5C };
        static const unsigned char kNode2[6] = { 0x0F, 0xBF, 0x49, 0x10, 0x03, 0xC8 };
        if (ProbeBytesMatch(0x0068A8CE, kNode1, 7)) {
            Memory::CodeCave(&MoveNodeCave, 0x0068A8CE, 2);
        } else {
            OutputDebugStringA("[rush] N1 site mismatch, skipped\r\n");
        }
        if (ProbeBytesMatch(0x0068A9D7, kNode2, 6)) {
            Memory::CodeCave(&MoveNode2Cave, 0x0068A9D7, 1);
        } else {
            OutputDebugStringA("[rush] N2 site mismatch, skipped\r\n");
        }
    }
}

// R167 diag: raw dump of the close-range attack packet (0x2C).
//
// Open question: after three normal hits the assassination finisher runs its
// OWN PDamage call (R57) -- does it also send its own 0x2C, and which mob oid
// does that packet carry? If the finisher's oid is the corpse it just killed,
// "no damage to the other mobs in range" needs no server-side fix: the client
// simply never aims at them. A dump is the only way to tell.
static volatile long g_atkProbe = 0;
static volatile long s_atkLines = 0;

static void ProbeAttackPacket(COutPacket* packet, unsigned int retVA) {
    if (g_atkProbe == 0 || packet == nullptr || packet->Data == nullptr) {
        return;
    }
    const unsigned char* d = packet->Data;
    const unsigned long size = packet->Size;
    if (size < 4 || ReadU16(d) != 0x2C) {
        return;
    }
    if (InterlockedIncrement(&s_atkLines) > 40) {
        return;
    }
    char line[300];
    int n = wsprintfA(line, "[ATK] #%d size=%lu ret=%08X t=%u d=",
                      static_cast<int>(s_atkLines), size, retVA,
                      static_cast<unsigned int>(GetTickCount()));
    const unsigned long cap = size < 44 ? size : 44;
    for (unsigned long i = 0; i < cap && n < 230; ++i) {
        n += wsprintfA(line + n, "%02X", d[i]);
    }
    wsprintfA(line + n, "\r\n");
    OutputDebugStringA(line);
}

// ---------------------------------------------------------------------------
// R171: multi-target finisher, client-side (option A).
//
// The finisher's own 0x2C packet has count byte 0x01 = 0 targets / 1 damage:
// the client killed the locked mob with the first three hits and then builds a
// header-only packet. The server therefore sees numAttacked=0 and settles
// nothing. Rather than fight the (still unidentified) finisher builder, fix
// the finished packet at the send hook:
//   d[3]      count byte        0x01 -> 0x11 (1 target / 1 damage)
//   d[25..28] target oid        live nearby mob (ROL(obj+0x180,5) ^ obj+0x17C)
//   d[29..42] 14 skipped bytes  zeroed (server calls skip(14))
//   d[43..46] damage            last damage the client itself reported
//   Size/Offset                 29 -> 55 (COutPacket buffer is 0x100 bytes)
// Only skill 4221001 with EXACTLY 0 targets is touched; every other packet is
// byte-identical. The oid source is 0x678476 (same enumerator the skill uses),
// with a +/-300px box around the live standing point. Oids seen on earlier
// 0x13 packets of the same skill are excluded (those are the corpses).
// ---------------------------------------------------------------------------
static volatile long g_finisherMulti = 0;
static unsigned int s_finisherDeadOids[8];
static int s_finisherDeadCount = 0;
static unsigned int s_finisherDamage = 1;
static volatile long s_finisherLines = 0;
static volatile long s_finisherSeq = 0;
// R172: the exact player object seen by the landing-search cave.  g_rushActorThis
// is the CVecCtrl saved at 0x9CB9A2, NOT the player: feeding it to SpStandPoint
// makes it dereference [cvc+0x11A4] and fail with "no standing point".
static unsigned int g_finisherSelf = 0;

static unsigned int FReadU32(const unsigned char* p) {
    return static_cast<unsigned int>(p[0]) |
           (static_cast<unsigned int>(p[1]) << 8) |
           (static_cast<unsigned int>(p[2]) << 16) |
           (static_cast<unsigned int>(p[3]) << 24);
}

static void FWriteU32(unsigned char* p, unsigned int v) {
    p[0] = static_cast<unsigned char>(v & 0xFF);
    p[1] = static_cast<unsigned char>((v >> 8) & 0xFF);
    p[2] = static_cast<unsigned char>((v >> 16) & 0xFF);
    p[3] = static_cast<unsigned char>((v >> 24) & 0xFF);
}

static bool FSafeReadU32(unsigned int addr, unsigned int* out) {
    __try {
        *out = *reinterpret_cast<const unsigned int*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool FReadMobOid(unsigned int obj, unsigned int* oid) {
    if (obj < 0x10000 || obj > 0x7FFFFFF0) return false;
    unsigned int src = 0, raw = 0;
    __try {
        src = *reinterpret_cast<const unsigned int*>(obj + 0x17C);
        raw = *reinterpret_cast<const unsigned int*>(obj + 0x180);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    // 0x4E8152 (used by the real packet builder at 0x9529D5): oid = ROL(raw,5) ^ src.
    // [obj+0x184] is only the rolling checksum, not the oid itself.
    const unsigned int v = ((raw << 5) | (raw >> 27)) ^ src;
    if ((v >> 24) != 0x3B || v < 0x3B900000) return false;
    *oid = v;
    return true;
}

// R175: 0x678476 returns 0 for every box shape, including a map-sized one,
// so its filter chain / box format cannot be reproduced from the send hook.
// The enumerator itself starts at [mgr+0x28] (ecx=[0xBEBFA4], 0x67847D) and
// reads each object from [node+4] (0x6784A6); its advance sequence is a
// conditional-sbb pair that is fragile to guess.  Instead scan a bounded
// window of dwords around that head and accept any pointer whose +0x17C/+0x180
// pair decodes into the 0x3B9Axxxx mob oid range (0x4E8152: ROL(raw,5)^src).
// A random dword passing that test is effectively impossible, so this is safe.
// Corpse oids cached from the first three hits are excluded.
// R177: oid alone is not enough -- the player object uses the same encoded
// oid layout and its oid is numerically lower than freshly spawned mobs, so
// it wins the scan and the server silently ignores it (getMonsterByOid==null).
// Self-calibrate the real mob vtable from the objects whose oids were just
// cached from the client's own 3-hit packets, then require that vtable and
// reject the player object pointer captured by the landing cave.
static unsigned int s_mobVtable = 0;
static volatile long s_candLines = 0;
// R178: oid-only scan picked a non-monster object (3B9ACAA1, vt=00AF8270)
// because the corpse object was already gone from the window when the finisher
// was sent.  Cache nearby *validated* oids while the first three hits are
// still being serialised, and learn the mob class from the real object chain.
static unsigned int s_nearbyOids[32];
static int s_nearbyX[32];
static int s_nearbyY[32];
static int s_nearbyCount = 0;

static void FScanMobList(unsigned int* chosen, unsigned int* chosenObj,
                         unsigned int* dbgHead, int* dbgSeen,
                         unsigned int* dbgFirstOid) {
    *chosen = 0; *chosenObj = 0; *dbgHead = 0; *dbgSeen = 0; *dbgFirstOid = 0;
    unsigned int mgr = 0;
    if (!FSafeReadU32(0x0BEBFA4, &mgr)) return;
    if (mgr < 0x10000 || mgr > 0x7FFFFFF0) return;
    unsigned int head = 0;
    if (!FSafeReadU32(mgr + 0x28, &head)) return;
    *dbgHead = head;
    const unsigned int bases[2] = { mgr + 0x28, head };
    for (int w = 0; w < 2; ++w) {
        if (bases[w] < 0x10000 || bases[w] > 0x7FFFFFF0) continue;
        for (int off = 0; off < 0x1000; off += 4) {
            unsigned int obj = 0;
            if (!FSafeReadU32(bases[w] + off, &obj)) break;
            ++*dbgSeen;
            unsigned int oid = 0;
            if (!FReadMobOid(obj, &oid)) continue;
            if (*dbgFirstOid == 0) *dbgFirstOid = oid;
            unsigned int vt = 0;
            FSafeReadU32(obj, &vt);
            bool corpse = false;
            for (int k = 0; k < s_finisherDeadCount; ++k) {
                if (s_finisherDeadOids[k] == oid) { corpse = true; break; }
            }
            if (corpse) {
                // Known mob object: learn its class pointer once.
                if (s_mobVtable == 0 && vt >= 0x400000 && vt < 0xB00000)
                    s_mobVtable = vt;
            }
            const bool isPlayer = (obj == g_finisherSelf);
            const bool vtBad = (s_mobVtable != 0 && vt != s_mobVtable);
            if (InterlockedIncrement(&s_candLines) <= 24) {
                char line[160];
                wsprintfA(line,
                    "[MT] cand oid=%08X obj=%08X vt=%08X c=%d p=%d v=%d\r\n",
                    oid, obj, vt, corpse ? 1 : 0, isPlayer ? 1 : 0,
                    vtBad ? 1 : 0);
                OutputDebugStringA(line);
            }
            if (corpse || isPlayer || vtBad) continue;
            *chosen = oid;
            *chosenObj = obj;
            return;
        }
    }
}

// R178: walk the object chain exactly the way 0x678476 does.  The enumerator
// does NOT use a flat array: node = [mgr+0x28], object = [node+4], and the
// next node is [node-0x0C] + 0x10 (0x6784AF..0x6784CF, the neg/sbb pair just
// tests the pointer for zero).  The old 0x1000-dword window only ever saw one
// object with a decodable oid, which explains the 3B9ACAA1 false positive.
// [obj+4]/[obj+0x20] are the plain world x/y the client itself feeds to
// 0x957B74 as a dash landing point (0x94DD82, 0x94E076).
struct FCandidate { unsigned int oid, obj, vt; int x, y; };

static int FCollectObjects(FCandidate* out, int max) {
    int n = 0;
    unsigned int mgr = 0;
    if (!FSafeReadU32(0x0BEBFA4, &mgr)) return 0;
    if (mgr < 0x10000 || mgr > 0x7FFFFFF0) return 0;
    unsigned int node = 0;
    if (!FSafeReadU32(mgr + 0x28, &node)) return 0;
    for (int guard = 0; guard < 512 && node >= 0x10000 && node <= 0x7FFFFFF0;
         ++guard) {
        unsigned int obj = 0;
        if (!FSafeReadU32(node + 4, &obj)) break;
        if (obj >= 0x10000 && obj <= 0x7FFFFFF0) {
            unsigned int vt = 0, src = 0, raw = 0, chk = 0;
            if (FSafeReadU32(obj, &vt) &&
                FSafeReadU32(obj + 0x17C, &src) &&
                FSafeReadU32(obj + 0x180, &raw) &&
                FSafeReadU32(obj + 0x184, &chk)) {
                // 0x4E8152: oid = ROL(raw,5) ^ src, and
                // chk == ROR(src ^ 0xBAADF00D, 5) + raw.
                const unsigned int oid = ((raw << 5) | (raw >> 27)) ^ src;
                const unsigned int x = src ^ 0xBAADF00D;
                const unsigned int check = ((x >> 5) | (x << 27)) + raw;
                unsigned int ux = 0, uy = 0;
                FSafeReadU32(obj + 4, &ux);
                FSafeReadU32(obj + 0x20, &uy);
                const int xx = static_cast<int>(ux);
                const int yy = static_cast<int>(uy);
                if (check == chk && (oid >> 24) == 0x3B &&
                    oid >= 0x3B900000 && n < max &&
                    xx > -50000 && xx < 50000 && yy > -50000 && yy < 50000) {
                    out[n].oid = oid;
                    out[n].obj = obj;
                    out[n].vt = vt;
                    out[n].x = xx;
                    out[n].y = yy;
                    ++n;
                }
            }
        }
        unsigned int link = 0;
        if (!FSafeReadU32(node - 0x0C, &link)) break;
        node = link ? link + 0x10 : 0;
    }
    return n;
}

static bool FIsDeadOid(unsigned int oid) {
    for (int k = 0; k < s_finisherDeadCount; ++k) {
        if (s_finisherDeadOids[k] == oid) return true;
    }
    return false;
}

// Called on every genuine 3-hit packet, while the mobs are still in the chain.
static void LearnMobIdentity(int corpseOid) {
    FCandidate c[96];
    const int n = FCollectObjects(c, 96);
    if (n <= 0) return;

    unsigned int fromCorpse = 0;
    for (int i = 0; i < n; ++i) {
        if (c[i].oid == static_cast<unsigned int>(corpseOid) &&
            c[i].vt >= 0x400000 && c[i].vt < 0xB00000) {
            fromCorpse = c[i].vt;
            break;
        }
    }
    // Fallback: the class with the most instances in the chain is the mob
    // class on a normal training map (players/NPCs are one or two objects).
    unsigned int freqVt = 0;
    int freqBest = 0;
    for (int i = 0; i < n; ++i) {
        if (c[i].vt < 0x400000 || c[i].vt >= 0xB00000) continue;
        int f = 0;
        for (int j = 0; j < n; ++j) if (c[j].vt == c[i].vt) ++f;
        if (f > freqBest) { freqBest = f; freqVt = c[i].vt; }
    }
    if (s_mobVtable == 0) s_mobVtable = fromCorpse ? fromCorpse : freqVt;

    s_nearbyCount = 0;
    for (int i = 0; i < n && s_nearbyCount < 32; ++i) {
        if (c[i].vt != s_mobVtable) continue;
        if (c[i].obj == g_finisherSelf || FIsDeadOid(c[i].oid)) continue;
        const int k = s_nearbyCount++;
        s_nearbyOids[k] = c[i].oid;
        s_nearbyX[k] = c[i].x;
        s_nearbyY[k] = c[i].y;
    }
    // R179: dump the first few live candidates with their plain coordinates.
    // The server drops any target outside the skill attack box, so "first oid
    // in the chain" is not enough -- it may be a mob on another part of the
    // map whose oid is still valid in the global object chain.
    {
        static volatile long s_idLines = 0;
        if (InterlockedIncrement(&s_idLines) <= 3) {
            for (int i = 0; i < n && i < 8; ++i) {
                char q[120];
                wsprintfA(q, "[MT] c%d %08X (%d,%d)\r\n", i, c[i].oid,
                          c[i].x, c[i].y);
                OutputDebugStringA(q);
            }
        }
    }
    unsigned int selfVt = 0;
    if (g_finisherSelf) FSafeReadU32(g_finisherSelf, &selfVt);
    char line[180];
    wsprintfA(line,
        "[MT] id n=%d corpse=%d mobvt=%08X freq=%08X/%d cache=%d selfvt=%08X\r\n",
        n, fromCorpse ? 1 : 0, s_mobVtable, freqVt, freqBest, s_nearbyCount,
        selfVt);
    OutputDebugStringA(line);
}

// int EnumNearby(box{4}, out{8}, maxCount) -- 0x678476, ecx=[0xBEBFA4], ret 0x20.
static int FEnumNearby(const int box[4], void** out, int maxCount) {
    int n = 0;
    __asm {
        push    0
        push    0
        push    0
        push    0
        push    0
        mov     eax, maxCount
        push    eax
        mov     eax, out
        push    eax
        lea     eax, box
        push    eax
        mov     ecx, dword ptr [0BEBFA4h]
        mov     eax, 0678476h
        call    eax
        mov     n, eax
    }
    return n;
}

static void FLog(const char* fmt, int a, unsigned int b, int c, int d,
                 int e = 0, int f = 0, int g = 0) {
    if (InterlockedIncrement(&s_finisherLines) > 40) return;
    char line[200];
    int n = wsprintfA(line, fmt, a, b, c, d, e, f, g);
    wsprintfA(line + n, "\r\n");
    OutputDebugStringA(line);
}

// ---------------------------------------------------------------------------
// R173: capture the search box the GAME itself builds.  Our own
// {sx-300,sy-300,sx+300,sy+300} box always returns 0 from 0x678476 even with a
// valid standing point, so the box words are evidently not raw world pixels.
// Hook the two real call sites with a read-only probe: replay the exact call,
// remember the box, log box + returned count, then return to the original
// caller.  No game memory is written except by the original call itself.
// ---------------------------------------------------------------------------
static int g_enumBox[4] = { 0, 0, 0, 0 };
static int g_enumSite = 0;
static int g_enumGoodBox[4] = { 0, 0, 0, 0 };
static int g_enumGoodSite = 0;
static volatile long g_enumLines = 0;

extern "C" void EnumBoxCapture(int* box, int site) {
    for (int i = 0; i < 4; ++i) g_enumBox[i] = box[i];
    g_enumSite = site;
}

extern "C" void EnumBoxProbe(unsigned int site, int ret) {
    // Keep only a box that actually produced a hit; a later 0-target finisher
    // must not overwrite it with the very box we are trying to diagnose.
    if (ret > 0) {
        for (int i = 0; i < 4; ++i) g_enumGoodBox[i] = g_enumBox[i];
        g_enumGoodSite = static_cast<int>(site);
    }
    if (InterlockedIncrement(&g_enumLines) > 30) return;
    char line[200];
    unsigned int mgr = FReadU32(reinterpret_cast<const unsigned char*>(0x0BEBFA4));
    unsigned int head = 0, first = 0;
    __try {
        if (mgr > 0x10000) {
            head = *reinterpret_cast<const unsigned int*>(mgr + 0x28);
            if (head > 0x10000) first = *reinterpret_cast<const unsigned int*>(head + 4);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    int n = wsprintfA(line,
        "[EB] s=%u n=%d box=(%d,%d,%d,%d) mgr=%08X head=%08X first=%08X\r\n",
        site, ret, g_enumBox[0], g_enumBox[1], g_enumBox[2], g_enumBox[3],
        mgr, head, first);
    wsprintfA(line + n, "\r\n");
    OutputDebugStringA(line);
}

extern "C" __declspec(naked) void EnumCave1(void) {
    __asm {
        push    0951255h              ; emulated return of the replaced call
        pushfd
        pushad
        lea     eax, [ebp - 0x6C]     ; box at the 0x951250 call site
        push    eax
        push    1
        call    EnumBoxCapture
        add     esp, 8
        popad
        popfd
        mov     eax, 0678476h         ; the original call, ret 0x20 cleans args
        call    eax
        push    eax
        pushfd
        pushad
        mov     eax, [esp + 24h]      ; saved result (pushfd+pushad = 0x24)
        push    eax
        push    1
        call    EnumBoxProbe
        add     esp, 8
        popad
        popfd
        pop     eax
        ret
    }
}

extern "C" __declspec(naked) void EnumCave2(void) {
    __asm {
        push    09515E5h              ; emulated return of the replaced call
        pushfd
        pushad
        lea     eax, [ebp - 0xD0]     ; box at the 0x9515E0 call site
        push    eax
        push    2
        call    EnumBoxCapture
        add     esp, 8
        popad
        popfd
        mov     eax, 0678476h
        call    eax
        push    eax
        pushfd
        pushad
        mov     eax, [esp + 24h]
        push    eax
        push    2
        call    EnumBoxProbe
        add     esp, 8
        popad
        popfd
        pop     eax
        ret
    }
}

static void TrackFinisherPacket(COutPacket* packet) {
    if (g_finisherMulti == 0 || packet == nullptr || packet->Data == nullptr) return;
    if (packet->Size < 51) return;
    const unsigned char* d = packet->Data;
    if (ReadU16(d) != 0x002C || FReadU32(d + 4) != 0x00406849) return;
    // Do not treat our own injected 0x11 packet as a fresh corpse record.
    if (d[3] == 0x11 || (d[3] >> 4) == 0) return;
    const unsigned int oid = FReadU32(d + 25);
    if (oid == 0) return;
    for (int i = 0; i < s_finisherDeadCount; ++i) {
        if (s_finisherDeadOids[i] == oid) return;
    }
    s_finisherDeadOids[s_finisherDeadCount & 7] = oid;
    if (s_finisherDeadCount < 8) ++s_finisherDeadCount;
    s_finisherDamage = FReadU32(d + 43);
    if (s_finisherDamage == 0 || s_finisherDamage > 1000000) s_finisherDamage = 1;
    // R178: learn the mob class and snapshot live oids while the chain is
    // still intact.  By the time the finisher packet is sent the corpse has
    // already been removed, which is why n2 never learned a vtable.
    LearnMobIdentity(static_cast<int>(oid));
}

static void PatchFinisherPacket(COutPacket* packet) {
    if (g_finisherMulti == 0 || packet == nullptr || packet->Data == nullptr) return;
    if (packet->Size < 29 || packet->Size > 0x100 - 18) return;
    unsigned char* d = packet->Data;
    if (ReadU16(d) != 0x002C || FReadU32(d + 4) != 0x00406849) return;
    if (d[3] != 0x01) return;   // only a 0-target / 1-damage finisher

    // R172: the old [ATK] dump was switched off with the rest of the probe
    // keys. Keep one bounded line for every 0-target finisher packet so the
    // patch can be verified without re-enabling any diagnostic config key.
    {
        static volatile long s_mtPktLines = 0;
        const long pn = InterlockedIncrement(&s_mtPktLines);
        if (pn <= 20) {
            char line[160];
            wsprintfA(line, "[MT] pkt#%ld size=%lu d3=%02X self=%08X cvc=%08X\r\n",
                      pn, packet->Size, d[3], g_finisherSelf, g_rushActorThis);
            OutputDebugStringA(line);
        }
    }

    const int seq = static_cast<int>(InterlockedIncrement(&s_finisherSeq));
    int sx = 0, sy = 0, which = -1;
    unsigned int src = g_finisherSelf;
    bool got = SpStandPoint(src, &sx, &sy, &which);
    if (!got) {
        // 0x9CB9A2 saves the CVecCtrl in EDI, not the player object.
        // SpStandPoint now recognises that shape as well, so this is only a
        // second chance for a stale g_finisherSelf.
        src = g_rushActorThis;
        got = SpStandPoint(src, &sx, &sy, &which);
    }
    if (!got) {
        FLog("[MT] #%d no standing point self=%08X cvc=%08X", seq,
             g_finisherSelf, g_rushActorThis, 0);
        return;
    }
    const int box[4] = { sx - 300, sy - 300, sx + 300, sy + 300 };
    unsigned int chosen = 0;
    int nTotal = 0;
    auto tryBox = [&](const int* b, int tag) {
        void* objs[8] = { nullptr };
        const int n = FEnumNearby(b, objs, 8);
        nTotal += n;
        FLog("[MT] #%d enum t=%d n=%d box=(%d,%d,%d,%d)", seq, tag, n,
             b[0], b[1], b[2], b[3]);
        for (int i = 0; i < n && i < 8 && chosen == 0; ++i) {
            unsigned int oid = 0;
            if (!FReadMobOid(reinterpret_cast<unsigned int>(objs[i]), &oid)) continue;
            bool isCorpse = false;
            for (int k = 0; k < s_finisherDeadCount; ++k) {
                if (s_finisherDeadOids[k] == oid) { isCorpse = true; break; }
            }
            if (isCorpse) continue;
            chosen = oid;
        }
    };
    // R173: prefer the exact box words the game used for a successful hit;
    // the hand-built world-pixel box is only a fallback.
    if (g_enumGoodSite != 0) tryBox(g_enumGoodBox, 2);
    if (chosen == 0) tryBox(box, 1);
    // R174: the game negates the x component of the search box before handing
    // it to 0x678476 (0x9511FC: mov eax,[ebp-0x6C] / neg eax / push eax).
    // Our raw world-pixel box therefore sits outside the enumerator's space.
    // Try every sign variant in this one run instead of another round-trip.
    if (chosen == 0) {
        auto tryWorld = [&](int tag, int ax, int ay) {
            int b[4] = { ax - 300, ay - 300, ax + 300, ay + 300 };
            if (b[0] > b[2]) { int t = b[0]; b[0] = b[2]; b[2] = t; }
            if (b[1] > b[3]) { int t = b[1]; b[1] = b[3]; b[3] = t; }
            tryBox(b, tag);
        };
        if (chosen == 0) tryWorld(3, -sx,  sy);
        if (chosen == 0) tryWorld(4,  sx, -sy);
        if (chosen == 0) tryWorld(5, -sx, -sy);
    }
    if (chosen == 0) {
        // Diagnostic only: a box far larger than the map.  m2 showed n=0 even
        // here, so 0x678476 itself cannot enumerate from the send hook.
        const int wide[4] = { -0x100000, -0x100000, 0x100000, 0x100000 };
        void* objs[8] = { nullptr };
        const int n = FEnumNearby(wide, objs, 8);
        FLog("[MT] #%d wide n=%d st=(%d,%d)", seq, n, sx, sy);
    }
    // R178: first choice is the oid snapshot taken while the first three
    // hits were still alive; it cannot be polluted by a stale/NPC object
    // because it was filtered by the learned mob vtable at capture time.
    // R179: the server applies isWithinAttackBox()/distance checks before
    // damaging any oid in the packet.  The chain contains every mob in the
    // process, not just this map/this room, so pick the candidate actually
    // standing next to the finisher instead of the first oid in the list.
    if (chosen == 0) {
        int best = -1, bestD = 0x7FFFFFFF;
        for (int i = 0; i < s_nearbyCount; ++i) {
            if (FIsDeadOid(s_nearbyOids[i])) continue;
            const int dx = s_nearbyX[i] >= sx ? s_nearbyX[i] - sx : sx - s_nearbyX[i];
            const int dy = s_nearbyY[i] >= sy ? s_nearbyY[i] - sy : sy - s_nearbyY[i];
            const int d = dx + dy;
            if (d < bestD) { bestD = d; best = i; }
        }
        if (best >= 0 && bestD <= 450) chosen = s_nearbyOids[best];
        FLog("[MT] #%d cache n=%d pick=%08X at=(%d,%d) d=%d mobvt=%08X", seq,
             s_nearbyCount, chosen,
             best >= 0 ? s_nearbyX[best] : 0,
             best >= 0 ? s_nearbyY[best] : 0,
             best >= 0 ? bestD : -1, s_mobVtable);
    }
    // Second choice: walk the real 0x678476 node chain at send time.
    if (chosen == 0) {
        FCandidate c[96];
        const int n = FCollectObjects(c, 96);
        int best = -1, bestD = 0x7FFFFFFF;
        for (int i = 0; i < n; ++i) {
            if (c[i].vt != s_mobVtable || c[i].obj == g_finisherSelf) continue;
            if (FIsDeadOid(c[i].oid)) continue;
            const int dx = c[i].x >= sx ? c[i].x - sx : sx - c[i].x;
            const int dy = c[i].y >= sy ? c[i].y - sy : sy - c[i].y;
            const int d = dx + dy;
            if (d < bestD) { bestD = d; best = i; }
        }
        if (best >= 0 && bestD <= 450) chosen = c[best].oid;
        FLog("[MT] #%d chain n=%d pick=%08X at=(%d,%d) d=%d mobvt=%08X", seq,
             n, chosen, best >= 0 ? c[best].x : 0,
             best >= 0 ? c[best].y : 0, best >= 0 ? bestD : -1, s_mobVtable);
    }
    // R175: 0x678476 is unusable here.  Scan the object-manager window and
    // decode oids directly from obj+0x17C/+0x180 (0x4E8152).
    if (chosen == 0) {
        unsigned int dbgHead = 0, dbgFirst = 0, chosenObj = 0;
        int dbgSeen = 0;
        FScanMobList(&chosen, &chosenObj, &dbgHead, &dbgSeen, &dbgFirst);
        FLog("[MT] #%d scan head=%08X seen=%d first=%08X chosen=%08X obj=%08X",
             seq, dbgHead, dbgSeen, dbgFirst, chosen, chosenObj);
        FLog("[MT] #%d pick vt=%08X self=%08X mobvt=%08X", seq,
             chosenObj ? FReadU32(reinterpret_cast<const unsigned char*>(chosenObj)) : 0,
             g_finisherSelf, s_mobVtable);
        FLog("[MT] #%d dead=%08X %08X %08X %08X", seq,
             s_finisherDeadOids[0], s_finisherDeadOids[1],
             s_finisherDeadOids[2], s_finisherDeadOids[3]);
    }
    if (chosen == 0) {
        FLog("[MT] #%d no live oid n=%d st=(%d,%d) src=%08X", seq, nTotal,
             sx, sy, src);
        return;
    }

    // Server parseDamage (AbstractDealDamageHandler.java:869-991):
    //   oid readInt (4) + skip(14) + numDamage readInt (4) + skip(4) = 26 bytes
    //   per target.  The 0-target packet is 29 bytes, so 1 target x 1 hit is
    //   55 bytes.  Setting 47 makes Netty's skipBytes(4) throw and the whole
    //   handler abort before applyAttack() -- this was why the injected oid
    //   never produced damage.  Cross-check with real packets:
    //   0x41 -> 29+26*4=133, 0x61 -> 29+26*6=185, 0x13 -> 29+34=63.
    d[3] = 0x11;
    FWriteU32(d + 25, chosen);
    memset(d + 29, 0, 22);          // skip(14) + damage placeholder + tail skip(4)
    FWriteU32(d + 43, s_finisherDamage);
    memset(d + 47, 0, 8);           // tail skip(4) + 4 spare bytes
    packet->Size = 55;
    packet->Offset = 55;
    FLog("[MT] #%d oid=%08X dmg=%u st=(%d,%d) src=%08X w=%d", seq, chosen,
         s_finisherDamage, sx, sy, src, which);
}

static void __fastcall SendPacket_Hook(void* pThis, void* edx, COutPacket* packet) {
    // _ReturnAddress is the site inside the trampoline-caller that invoked
    // SendPacket; that call site identifies which code path built this move.
    // R181 rollback: finisher multi-target injection abandoned (R167..R180).
    // TrackFinisherPacket/PatchFinisherPacket are no longer called; R166
    // assassinFinisherInPlace stays intact.
    ProbeRushPacket(packet, static_cast<unsigned int>(reinterpret_cast<size_t>(_ReturnAddress())));
    ProbeAttackPacket(packet, static_cast<unsigned int>(reinterpret_cast<size_t>(_ReturnAddress())));
    RewriteSelectCharMacList(packet);
    g_SendPacket(pThis, edx, packet);
}
}

void SetRushProbe(bool enable) {
    RushProbeSetImpl(enable);
}

// ---------------------------------------------------------------------------
// R116: clamp at the *creation* site, not at the serialiser.
//
// R111-R115 all rewrote the element that the move packet encoder (0x68a563)
// walks. The 2026-11-19 23:2x capture finally shows why that can never work:
// at the moment the type-3 element is encoded the player object is ALREADY at
// the destination (a[0x1DC]=1284 = the element x), so the local walk has
// already happened and the packet is only a *report* of it. Rewriting the queue
// there fixes the server's copy and nothing else -- which is also exactly why
// no version ever produced a rubber-band.
//
// The queue is filled by two functions and only by these two:
//   0x0068AD06  AddItemRaw(type, a, b, c, x, y, c6, c8, stance)  -- ret 0x24
//   0x0068AB85  AddItem with de-duplication                      -- ret 0x28
// Both write the element as: [0]=type, [2]=x, [4]=y. Hooking just after the y
// store means the element is complete but has not been executed yet, so
// rewriting it here changes what the local walker will do.
//
// The rule is stateless and deliberately narrow: a type-3 element whose x is
// exactly +-150 from the player object and whose y is on the same row. That is
// the assassinate lunge signature; normal walking never emits type 3 at all.
static volatile long s_srcCalls = 0;
static volatile long s_srcHits = 0;
static volatile unsigned int g_srcCaller = 0;   // return address inside AddItem's caller

// R123: the lunge target lives in the *encrypted* doubles at player+0x20 (x) and
// player+0x38 (y).  R122 proved the encoding, so we can write it back:
//   out[i] = ROL(raw[i],5) ^ src[i]   =>   raw[i] = ROR(out[i] ^ src[i],5)
//   prev   = ROR(src[i] ^ prev,5) + raw[i]   (0xBAADF00D seed)  == checksum
// src stays untouched, only raw and the checksum are rewritten, so the client's
// own integrity check (cmp prev,[p+0x10]) still passes.
static double DecCoord(const unsigned char* p, bool* ok) {
    unsigned int out[2];
    unsigned int prev = 0xBAADF00Du;
    for (int i = 0; i < 2; ++i) {
        const unsigned int src = *reinterpret_cast<const unsigned int*>(p + i * 4);
        const unsigned int raw = *reinterpret_cast<const unsigned int*>(p + 8 + i * 4);
        unsigned int t = (raw << 5) | (raw >> 27);
        t ^= src;
        out[i] = t;
        const unsigned int u = src ^ prev;
        const unsigned int v = (u >> 5) | (u << 27);
        prev = v + raw;
    }
    if (ok) *ok = (prev == *reinterpret_cast<const unsigned int*>(p + 0x10));
    double d;
    memcpy(&d, out, 8);
    return d;
}

static int RoundI(double d) { return static_cast<int>(d < 0 ? d - 0.5 : d + 0.5); }

static void StoreCoord(unsigned char* q, double v) {
    unsigned int out[2];
    memcpy(out, &v, 8);
    unsigned int prev = 0xBAADF00Du;
    unsigned int raw[2];
    for (int i = 0; i < 2; ++i) {
        const unsigned int src = *reinterpret_cast<const unsigned int*>(q + i * 4);
        unsigned int r = out[i] ^ src;
        r = (r >> 5) | (r << 27);              // ROR 5
        raw[i] = r;
        const unsigned int u = src ^ prev;
        const unsigned int v2 = (u >> 5) | (u << 27);
        prev = v2 + r;
    }
    *reinterpret_cast<unsigned int*>(q + 8) = raw[0];
    *reinterpret_cast<unsigned int*>(q + 0x0C) = raw[1];
    *reinterpret_cast<unsigned int*>(q + 0x10) = prev;   // checksum
}

// R123: pull the lunge destination back.  limit = g_dashMax pixels of travel
// kept; 0 means "do not move at all".  Both sides are rewritten in the same
// breath so the packet and the local walker agree -- that is what every earlier
// attempt missed and why nothing ever rubber-banded.
static int g_dashMax = 0;
// R133: read-only by default.  The external WAND_EXT offsets must be proven on
// this build before a write is allowed; flipping assassinDashApply in the ini
// enables the write without rebuilding the dll.
static int g_dashApply = 0;
static volatile long s_dashClamped = 0;
static volatile long s_dashHeld = 0;
static volatile long s_seDump = 0;

// R124: the dash is not one element.  Every capture so far is
//     3(start +/-150)  0(target, dur=30)  0(target, dur=300)
// The 2026-11-20 01:2x capture (assassinDashMax=0, TG fired, t1 i stayed at the
// origin) still flashed the avatar ~75 px forward for a single frame and ate a
// touch hit in that frame.  75 px is exactly what the 30 ms trailing segment
// covers in one 60 Hz frame at its 5000 px/s rate -- clamping the type-3 head
// alone leaves the two trailing segments carrying the original 150 px target.
// Hold those on the clamped target as well, matched by position so an ordinary
// walking element can never be dragged into it.
static int g_dashToX = 0;      // clamped target we enforced
static int g_dashToY = 0;
static int g_dashSrcX = 0;     // original element target, used to recognise the tail
static int g_dashSrcY = 0;
static int g_dashHoldLeft = 0;
static int g_dashOriginX = 0;  // where the player stood when the dash was built
static int g_dashOriginY = 0;
static volatile DWORD g_dashWinUntil = 0;   // R125: band clamp deadline (ms)

void SetAssassinDashMax(int px) {
    g_dashMax = (px < 0) ? 0 : (px > 150 ? 150 : px);
    if (g_dashMax >= 150) g_dashHoldLeft = 0;
}

void SetAssassinDashApply(int on) { g_dashApply = on ? 1 : 0; }

void SetAssassinLungeMaxDy(int px) {
    g_lungeMaxDy = (px < 0) ? 0 : (px > 400 ? 400 : px);
}

static int ClampAxis(int v, int lim) {
    if (v > lim) return lim;
    if (v < -lim) return -lim;
    return v;
}

// R125: is this element a piece of the dash that just started?  A dash is
// "origin -> origin +- 150"; anything sitting inside that span, on the same
// side, past the clamp limit, and flat in y belongs to it.  Used by both the
// element-creation hook and the serialiser hook so a segment created *before*
// the type-3 head (or re-used from the previous frame) is still caught.
static bool InDashBand(int x, int y) {
    const DWORD until = g_dashWinUntil;
    if (until == 0 || GetTickCount() > until) return false;
    const int span = g_dashSrcX - g_dashOriginX;
    if (span == 0) return false;
    const int dxo = x - g_dashOriginX;
    const int dyo = y - g_dashOriginY;
    if (dyo > 32 || dyo < -32) return false;
    if (span > 0) {
        if (dxo <= g_dashMax) return false;
        if (dxo > span + 10) return false;
    } else {
        if (dxo >= -g_dashMax) return false;
        if (dxo < span - 10) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// R128: stop clamping after the horse has left the barn.
//
// Every capture so far shows the same shape: the elements and the packet are
// clean, +0x20 decodes to the origin, and yet the avatar still slides 27/48/66
// px for one frame.  Those numbers are 5..13 ms of a 150 px / 30 ms dash, i.e.
// the walker had already committed part of the step *before* we rewrote the
// destination.  Clamping at element creation is therefore always one frame too
// late -- there is nothing left to clamp, the movement already happened.
//
// The only place earlier than the walker is the store itself: 0x5393B6 is the
// encrypted-coordinate setter (`out=ROL(raw,5)^src`, `prev=ROR(src^prev,5)+raw`,
// return value = the checksum).  Hooking its entry lets us look at the value
// *before* it lands and refuse a 150 px jump outright, which means the dash
// never exists in the first place.
static volatile long s_encLines = 0;
static volatile long s_aiLines = 0;

// R130: the local path builder hands AddItem three ftolated ints.  Every clamp
// so far rewrote the element *after* it existed and watched it come back as a
// different value (HL saw 1250 while SL saw 1286), which means the position is
// recomputed upstream each frame.  Print what AddItem is actually asked for --
// if it is not the clamped target, +0x20 is not the source we have been editing.
// R134: this is where the 150px is still live.  The caller ftol'd +0x20 and
// PUSHed it before any of our clamps ran, so rewriting +0x20 later cannot help.
// Fix the stack arguments themselves, using the element-set bbox as origin
// (the bbox held the true standing point in R131/R132/R133 captures).
// The fix runs before the 24-line log budget so a late attack is still fixed.
static volatile long g_addItemFixOn = 0;
static int g_addItemFixX = 0, g_addItemFixY = 0;
static bool WriteTargetPair(unsigned int actor, int tx, int ty,
                            int* rxOut, int* ryOut, bool* k1Out, bool* k2Out);
extern "C" void AddItemArgImpl(unsigned int ax, unsigned int ay, unsigned int az,
                               unsigned int mv) {
    g_addItemFixOn = 0;
    const int x = static_cast<int>(ax), y = static_cast<int>(ay);
    const unsigned int actor = g_rushActorThis;
    if (g_dashClampOn && g_dashMax < 150 &&
        actor > 0x10000 && actor < 0x7FFFFFF0) {
        const int ox = *reinterpret_cast<const int*>(actor + 0x1DC);
        const int oy = *reinterpret_cast<const int*>(actor + 0x1E0);
        if (ox > -100000 && ox < 100000 && oy > -100000 && oy < 100000) {
            const int dx = x - ox, dy = y - oy;
            const int adx = (dx < 0) ? -dx : dx, ady = (dy < 0) ? -dy : dy;
            if (adx >= 148 && adx <= 152 && ady <= g_lungeMaxDy) {
                g_addItemFixX = ox + ClampAxis(dx, g_dashMax);
                g_addItemFixY = oy + ClampAxis(dy, g_dashMax);
                // R135: R134 fixed only the stack argument, but the walker
                // reads the ENCRYPTED pair at +0x20/+0x38.  With the element
                // now clean (SRC dx=0), TG no longer fires, so +0x20 stayed at
                // the 150px landing point and the avatar did a clean lunge.
                // Write BOTH in the same breath; verify the decode-before-write
                // value is really the lunge so an ordinary click is untouched.
                bool preOK1 = false, preOK2 = false;
                const int px = RoundI(DecCoord(reinterpret_cast<unsigned char*>(actor) + 0x20, &preOK1));
                const int py = RoundI(DecCoord(reinterpret_cast<unsigned char*>(actor) + 0x38, &preOK2));
                int rx = 0, ry = 0;
                bool v1 = false, v2 = false;
                const bool wrote = WriteTargetPair(actor, g_addItemFixX, g_addItemFixY,
                                                    &rx, &ry, &v1, &v2);
                g_addItemFixOn = wrote ? 1 : 0;
                static volatile long s_aicl = 0;
                if (InterlockedIncrement(&s_aicl) <= 24) {
                    char line[240];
                    wsprintfA(line,
                              "[rush] AI-CL from=(%d,%d) -> (%d,%d) origin=(%d,%d) +20=(%d,%d)->(%d,%d) %s%s\r\n",
                              x, y, g_addItemFixX, g_addItemFixY, ox, oy,
                              px, py, rx, ry, wrote ? "" : "REJECT ",
                              (preOK1 && (adx >= 148)) ? "LUNGE" : "?");
                    OutputDebugStringA(line);
                }
            }
        }
    }
    const long n = InterlockedIncrement(&s_aiLines);
    if (n > 24) return;
    char line[176];
    wsprintfA(line, "[rush] AI x=%d y=%d z=%d mv=%08X%s\r\n",
              x, y, static_cast<int>(az), mv, g_addItemFixOn ? " FIX" : "");
    OutputDebugStringA(line);
}

// 0x0052EFD5 is `E8 AB BB 15 00` (call 0x68AB85), five bytes, clean boundary.
extern "C" __declspec(naked) void AddItemArgCave(void) {
    __asm {
        pushfd
        pushad
        ; pushad(32)+pushfd(4)=0x24, so the caller's first argument sits at
        ; [esp+0x24].  R130 read 0x38 and therefore printed y as "x" (the log
        ; showed AI x=-1585, which is the row's y, not the column's x).
        mov     eax, [esp + 34h]     ; ftol(player+0x20) -- argument x
        mov     ebx, [esp + 38h]     ; ftol(player+0x38) -- argument y
        mov     edx, [esp + 3Ch]     ; the third ftol
        mov     ecx, [esp + 18h]     ; CMovePath this (saved ecx by pushad)
        push    ecx
        push    edx
        push    ebx
        push    eax
        call    AddItemArgImpl
        add     esp, 16
        ; R134: rewrite the ftol'd arguments on the caller stack BEFORE the
        ; stolen `call 0x68AB85` consumes them.  Offsets are unchanged because
        ; `add esp,16` restored the four pushed log arguments.
        cmp     dword ptr [g_addItemFixOn], 0
        je      short AI_NOFIX
        mov     eax, [g_addItemFixX]
        mov     [esp + 34h], eax      ; argument x
        mov     eax, [g_addItemFixY]
        mov     [esp + 38h], eax      ; argument y
AI_NOFIX:
        popad
        popfd
        mov     eax, 0068AB85h       ; replay the stolen call (thiscall)
        call    eax
        mov     eax, 0052EFDAh
        push    eax
        ret
    }
}

// ---------------------------------------------------------------------------
// R163 route C1 (retired 2026-11-24, R166): this used to hold the finisher in
// place at the position writer 0x9B5E7F.  It fixed the visual glitch but left
// the landing point ("dash state" block +0x2b18/2b20/2b24) still saying "I am
// 150px ahead", so the client kept reporting touch damage.  R165 moved the veto
// to the landing-search exit, which fixes both at once, so the arm cave
// (0x952E03), the setter cave (0x9B5E7F) and their [SP]/[LK] probes are gone.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// R165/R166 (final): the assassin finisher (4221001) always lands on the spot.
//
// The landing pipeline is one pair feeding three consumers:
//
//   00950DA5  lea   eax,[ebp-0xb0]      ; out = landing x/y
//   00950DB4  call  0096CB93            ; search 150px ahead for a footing
//   00950DB9  test  eax,eax
//   00950DBB  je    00950AE8            ; no footing => the whole tick returns 0
//   00952D9D  mov   eax,[ebp-0xb0]      ; landing x
//   00952DA6  mov   [ebx+0x2b20],eax    ; character "dash state": landing x
//   00952DB2  mov   [ebx+0x2b24],eax    ;                       landing y
//   00952DC1  mov   dword [ebx+0x2b18],1
//
// Consumers of that pair:
//   * 0x9B5E7F  writes CVecCtrl (+0x20/+0x38) and records the type-3 element that
//               becomes cmd=3 in the move packet  (the visible teleport/flash);
//   * 0x94E5E5  one tick later, when now >= [+0x2b28]: calls CVecCtrl vtbl+0x40
//               with the pair and copies it into the plaintext logical point
//               self+0x116C/+0x1170, then clears +0x2b18;
//   * the client's own touch-damage verdict reads the dash state, so holding only
//     the CVecCtrl write (R163) still got us hit by mobs standing 150px ahead.
//
// Rewriting the pair at the search exit therefore fixes four symptoms at once:
// teleport, flash-back, "no terrain => no finisher", and the phantom touch hit.
// Only 4221001 is touched, and only through this one call site.
// ---------------------------------------------------------------------------
static volatile long g_landEnable = 1;
static int g_landRet = 0;

// int __cdecl 0x96CB93(this /*ecx*/, a1, a2, int* out)   -- callee pops 0xC
extern "C" int LandSearchRaw(unsigned int self, int a1, int a2, int* out) {
    int r = 0;
    __asm {
        mov     ecx, self
        push    out
        push    a2
        push    a1
        mov     eax, 0096CB93h
        call    eax
        mov     r, eax          // ret 0xC already removed our three pushes
    }
    return r;
}

// Resolve the character's live standing point.  'self' is the object sitting in
// ebx at 0x950DB4 (the same one 0x952DBB feeds into [self+0x11A4]).  The live
// point decodes at +0x20/+0x38 of a CVecCtrl reached through that member, with
// the base either (cv-0xC) or cv, so try both and keep the first sane pair.
static bool SpStandPoint(unsigned int self, int* sx, int* sy, int* which) {
    *which = -1;
    if (self < 0x10000 || self > 0x7FFFFFF0) return false;
    // Try one 0x14-byte encrypted pair at +0x20 / +0x38, including its rolling
    // checksum. 'tag' is logged so a wrong-source hit is visible immediately.
    auto tryCand = [&](unsigned int cand, int tag) -> bool {
        if (cand < 0x10000 || cand > 0x7FFFFFF0) return false;
        if (IsBadReadPtr(reinterpret_cast<const void*>(cand), 0x4C)) return false;
        bool okx = false, oky = false;
        const int vx = RoundI(DecCoord(reinterpret_cast<unsigned char*>(cand) + 0x20, &okx));
        const int vy = RoundI(DecCoord(reinterpret_cast<unsigned char*>(cand) + 0x38, &oky));
        if (!okx || !oky) return false;
        if (vx < -100000 || vx > 100000 || vy < -100000 || vy > 100000) return false;
        *sx = vx; *sy = vy; *which = tag;
        return true;
    };
    // Player object: CVecCtrl = [player+0x11A4]-0xC (or the value itself).
    if (!IsBadReadPtr(reinterpret_cast<const void*>(self + 0x11A4), 4)) {
        const unsigned int cv = *reinterpret_cast<const unsigned int*>(self + 0x11A4);
        if (tryCand(cv - 0xC, 0) || tryCand(cv, 1)) return true;
    }
    // R172: 0x9CB9A2 saves EDI, which IS the CVecCtrl.  Decode it directly.
    return tryCand(self, 2);
}

// 'frame' is the caller's ebp (function 0x950747):
//   1. [ebp+0x14] is the skill id -- only 4221001 is ever rewritten;
//   2. the out pair always lives at [ebp-0xb0], so a sane pointer must fall in
//      [ebp-0x300, ebp].  Anything else is not the call we think it is (R165/h2
//      black-screened by writing through exactly such a pointer).
extern "C" int LandFallback(unsigned int self, int a1, int a2, int* out, unsigned int frame) {
    const int r = LandSearchRaw(self, a1, a2, out);
    if (!g_landEnable || frame <= 0x10000) return r;
    if (IsBadReadPtr(reinterpret_cast<const void*>(frame + 0x14), 4)) return r;
    if (*reinterpret_cast<const int*>(frame + 0x14) != 0x406849) return r;
    g_finisherSelf = self;   // R172: exact player object for the packet-layer retarget
    const unsigned int uo = reinterpret_cast<unsigned int>(out);
    if (uo < frame - 0x300 || uo > frame) return r;
    int sx = 0, sy = 0, which = -1;
    if (!SpStandPoint(self, &sx, &sy, &which)) return r;
    // Keep the heading: 1px in the original direction keeps every downstream
    // "which way am I facing" computation well defined while the distance
    // travelled becomes invisible.  This also ignores the WZ lt=(-150) lunge.
    const int dir = (r != 0 && out[0] < sx) ? -1 : 1;
    out[0] = sx + dir;
    out[1] = sy;
    return 1;   // a landing always exists: the tick never early-returns
}

// 0x00950DB4 is `E8 DA BD 01 00` (call 0x96CB93), 5 bytes.  At cave entry the
// three arguments pushed by 0x950DAB..0x950DB1 are on the stack:
//   [esp+0] = arg1, [esp+4] = arg2, [esp+8] = out, [esp+0xC] = caller's return.
// pushfd(4)+pushad(32) = 0x24, so they sit at [esp+24h]/[esp+28h]/[esp+2Ch].
// (Reading one slot higher -- the h2 bug -- turns 'out' into a wild pointer.)
extern "C" __declspec(naked) void LandCave(void) {
    __asm {
        pushfd
        pushad
        mov     eax, [esp + 24h]      ; arg1
        mov     edx, [esp + 28h]      ; arg2
        mov     esi, [esp + 2Ch]      ; out
        push    ebp                   ; 5th arg: caller frame
        push    esi                   ; out
        push    edx                   ; a2
        push    eax                   ; a1
        push    ebx                   ; self = the character object
        call    LandFallback
        add     esp, 20
        mov     [g_landRet], eax
        popad
        popfd
        add     esp, 12               ; equivalent of the callee's ret 0xC
        mov     edx, [g_landRet]
        mov     eax, 00950DB9h
        push    eax
        mov     eax, edx
        ret
    }
}

void SetAssassinFinisherInPlace(int on) {
    g_landEnable = on ? 1 : 0;
    g_finisherMulti = on ? 1 : 0;
    if (!on) {
        OutputDebugStringA("[LF] finisher-in-place off\r\n");
        return;
    }
    // R171: only need the player pointer for the +/-300px search box.
    // DashTopClamp() is a no-op while g_dashClampOn is 0, so this cave just
    // records EDI each frame and replays its six original bytes.
    static const unsigned char kActor[6] = { 0x8D, 0x8F, 0xAC, 0x01, 0x00, 0x00 };
    if (*reinterpret_cast<const unsigned char*>(0x009CB9A2) != 0xE9 &&
        ProbeBytesMatch(0x009CB9A2, kActor, 6)) {
        Memory::CodeCave(&RushActorSaveCave, 0x009CB9A2, 6);
        OutputDebugStringA("[MT] actor cave @9CB9A2\r\n");
    }
    // R173: read-only probes on the two real 0x678476 call sites so we can see
    // the box words the client itself uses (our own box returns 0 every time).
    static const unsigned char kEnum1[5] = { 0xE8, 0x21, 0x72, 0xD2, 0xFF };
    static const unsigned char kEnum2[5] = { 0xE8, 0x91, 0x6E, 0xD2, 0xFF };
    if (ProbeBytesMatch(0x00951250, kEnum1, 5)) {
        Memory::CodeCave(&EnumCave1, 0x00951250, 5);
        OutputDebugStringA("[EB] cave1 @951250\r\n");
    } else {
        OutputDebugStringA("[EB] site1 mismatch, NOT installed\r\n");
    }
    if (ProbeBytesMatch(0x009515E0, kEnum2, 5)) {
        Memory::CodeCave(&EnumCave2, 0x009515E0, 5);
        OutputDebugStringA("[EB] cave2 @9515E0\r\n");
    } else {
        OutputDebugStringA("[EB] site2 mismatch, NOT installed\r\n");
    }
    static const unsigned char kLand[5] = { 0xE8, 0xDA, 0xBD, 0x01, 0x00 };
    if (*reinterpret_cast<const unsigned char*>(0x00950DB4) != 0xE9 &&
        ProbeBytesMatch(0x00950DB4, kLand, 5)) {
        Memory::CodeCave(&LandCave, 0x00950DB4, 5);
        OutputDebugStringA("[LF] finisher-in-place @950DB4 (4221001)\r\n");
    } else {
        OutputDebugStringA("[LF] site mismatch, NOT installed\r\n");
    }
}

// ---------------------------------------------------------------------------
// R167 diag (READ ONLY): who moves the player during a "translation dash"?
//
// Owner reports that 1121006 / 21100002 / 5101002 sometimes snap the character
// BACK to a nearby mob. The server cannot be the cause: MovePlayerHandler ->
// updatePosition() applies whatever the client sent, with no distance or
// terrain validation at all (grep of AbstractMovementPacketHandler has no
// coordinate check). So the pull-back is client-side.
//
// Two probes, both pure readers:
//   [DT] 0x950747  the dash tick itself. That function's 4th argument is the
//                  skill id; every dash/assassinate branch lives behind it.
//                  Seeing [DT] sk=1121006 proves the skill enters this tick.
//   [MV] 0x9B5E7F  the CVecCtrl setter that carries the landing point (R163).
//                  A jump of more than 40px in x (or 60px in y) against the
//                  previous write for the same object is logged with from->to,
//                  the live standing point and the caller's return address.
//                  Walking never trips that threshold, so only dashes show up.
//
// If a dash logs  (+150-ish forward)  then  (-n back to a mob)  the second
// write names the culprit and its caller; if there is only one write, the
// pull-back is a prediction/confirmation artefact and the packet side owns it.
// ---------------------------------------------------------------------------
static volatile long g_mvOn = 0;
static volatile long g_mvLines = 0;
static volatile unsigned int g_mvSelf = 0;
static volatile int g_mvX = 0;
static volatile int g_mvY = 0;

extern "C" void PosWriteProbe(unsigned int owner, int x, int y, unsigned int retVA) {
    if (g_mvOn == 0) {
        return;
    }
    const unsigned int self = owner - 0xC;
    const int ox = g_mvX;
    const int oy = g_mvY;
    const bool same = (self == g_mvSelf);
    g_mvSelf = self;
    g_mvX = x;
    g_mvY = y;
    if (!same) {
        return;   // first write for this object: nothing to compare against
    }
    const int dx = x - ox;
    const int dy = y - oy;
    // 8px / 12px: on j2 the threshold was 40/60 and every logged jump was a
    // forward dash (+130 / +212 / +337 in x).  A pull-back towards a nearby mob
    // is typically 20-50px, so it was being filtered out.  Walking moves a few
    // px per tick and still stays below this.
    if (dx > -8 && dx < 8 && dy > -12 && dy < 12) {
        return;
    }
    if (InterlockedIncrement(&g_mvLines) > 400) {
        return;
    }
    int sx = 0, sy = 0, which = -1;
    const bool got = SpStandPoint(self, &sx, &sy, &which);
    char line[220];
    wsprintfA(line, "[MV] #%d (%d,%d)->(%d,%d) d=(%d,%d) st=(%d,%d) w=%d ret=%08X\r\n",
              static_cast<int>(g_mvLines), ox, oy, x, y, dx, dy,
              got ? sx : 0, got ? sy : 0, which, retVA);
    OutputDebugStringA(line);
}

// Cave entry stack (after pushfd 4 + pushad 32 = 0x24):
//   [esp+24h] = caller return address, [esp+28h] = arg1 (this+0xC),
//   [esp+2Ch] = x, [esp+30h] = y.
extern "C" __declspec(naked) void PosWriteCave(void) {
    __asm {
        pushfd
        pushad
        mov     eax, [esp + 28h]      ; owner (this + 0xC)
        mov     edx, [esp + 2Ch]      ; x
        mov     esi, [esp + 30h]      ; y
        mov     ecx, [esp + 24h]      ; caller return address
        push    ecx
        push    esi
        push    edx
        push    eax
        call    PosWriteProbe
        add     esp, 16
        popad
        popfd
        ; Replay the five covered bytes -- 55 8B EC 51 51
        ;   push ebp / mov ebp,esp / push ecx / push ecx
        ; and only THEN resume at 0x9B5E84.  j1 jumped straight there, so ebp
        ; was still the caller's frame and the very next instruction
        ; (`mov ebx,[ebp+8]` -> `and dword [ebx+0x104],0`) wrote through a
        ; garbage pointer: that is the crash the owner hit twice.
        push    ebp
        mov     ebp, esp
        push    ecx
        push    ecx
        push    009B5E84h             ; 0x9B5E7F + 5, first untouched byte
        ret
    }
}

static volatile long g_dtOn = 0;
static volatile long g_dtLines = 0;

extern "C" void DashTickProbe(unsigned int skillId) {
    if (g_dtOn == 0) {
        return;
    }
    switch (skillId) {
    case 0x00406849u:   // 4221001 Assassinate
    case 0x00111AEEu:   // 1121006
    case 0x0141F5E2u:   // 21100002
    case 0x004DD5CAu:   // 5101002
        break;
    default:
        return;         // any other dash variant stays silent
    }
    if (InterlockedIncrement(&g_dtLines) > 150) {
        return;
    }
    char line[128];
    wsprintfA(line, "[DT] #%d sk=%d t=%u\r\n",
              static_cast<int>(g_dtLines), static_cast<int>(skillId),
              static_cast<unsigned int>(GetTickCount()));
    OutputDebugStringA(line);
}

// Cave entry stack: [esp+0] = return address, then arg1..arg4 at +4..+10.
// pushfd + pushad shifts them by 0x24, so arg4 (the skill id at [ebp+0x14])
// sits at [esp+34h].  The six covered bytes are
//   0x950747  push ebp / mov ebp,esp / mov eax,[ebp+8]
// and 0x95074D continues with `add eax,0FFFFFF33h / cmp eax,1Dh / ja tbl`,
// i.e. the replayed value in eax is consumed immediately.  Resuming therefore
// must NOT clobber eax: j1 used `mov eax,95074Dh / jmp eax`, which destroyed
// it, sent the switch index out of range and crashed the client on the first
// dash.  `push imm32 / ret` changes no register.
extern "C" __declspec(naked) void DashTickCave(void) {
    __asm {
        pushfd
        pushad
        mov     eax, [esp + 34h]
        push    eax
        call    DashTickProbe
        add     esp, 4
        popad
        popfd
        push    ebp
        mov     ebp, esp
        mov     eax, [ebp + 8]
        push    0095074Dh
        ret
    }
}

void SetAssassinDashDiag(int posProbe, int dashProbe, int atkProbe) {
    g_mvOn = posProbe ? 1 : 0;
    g_dtOn = dashProbe ? 1 : 0;
    g_atkProbe = atkProbe ? 1 : 0;
    InterlockedExchange(&g_mvLines, 0);
    InterlockedExchange(&g_dtLines, 0);
    InterlockedExchange(&s_atkLines, 0);
    if (g_mvOn) {
        static const unsigned char kPos[5] = { 0x55, 0x8B, 0xEC, 0x51, 0x51 };
        if (ProbeBytesMatch(0x009B5E7F, kPos, 5)) {
            Memory::CodeCave(&PosWriteCave, 0x009B5E7F, 5);
            OutputDebugStringA("[MV] pos-write probe @9B5E7F\r\n");
        } else {
            OutputDebugStringA("[MV] 9B5E7F mismatch, NOT installed\r\n");
        }
    }
    if (g_dtOn) {
        // Six bytes: `55 8B EC` + `8B 45 08`.  The cave replays all six and
        // resumes at 0x95074D, so the patch must cover all six too -- covering
        // five left an orphan `08` behind at 0x95074C.
        static const unsigned char kTick[6] = { 0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08 };
        if (ProbeBytesMatch(0x00950747, kTick, 6)) {
            Memory::CodeCave(&DashTickCave, 0x00950747, 6);
            OutputDebugStringA("[DT] dash-tick probe @950747\r\n");
        } else {
            OutputDebugStringA("[DT] 950747 mismatch, NOT installed\r\n");
        }
    }
    if (atkProbe) {
        OutputDebugStringA("[ATK] packet dump armed (op=0x2C)\r\n");
    }
}

// ---------------------------------------------------------------------------
// R168 diag (READ ONLY): the two remaining questions, both resolved statically
// to one code site each, so one more dump per site is enough.
//
// (1) Where does a "translation dash" get its landing point?
//     0x957B74  start-move: ret 0x14 (5 args), args 3/4 are the landing point.
//               It ends at 0x958099/0x9580B1 with
//                  [player+0x2b20] = a3,  [player+0x2b24] = f(a3)-1
//               i.e. the "pending landing point" that 0x94E5xx later applies.
//     Two of its four call sites (0x94DD91, 0x94E084) hand it the *target
//     object's* own coordinates ([obj+4] / [obj+0x20]) -- that is the
//     "pulled back to the nearest mob" the owner reports.
//     0x94E6D3 is the per-frame stepper that actually calls 0x9B5E7F, which is
//     why every [MV] line reads ret=0094E85F.  There is no second writer, so
//     the pull-back is a landing-point *choice*, not a correction.
//     [DASH] logs the chosen point, the five arguments, the player's plaintext
//     standing point and the first object of the nearby-object list that
//     0x678476 produced (that list is where the target comes from).
//
// (2) The finisher's 0x2C really carries numAttacked = 0 (R167 section 7).  The
//     packet is built at 0x9529D3..0x952BD2: 4-byte skill id encoded at
//     0x9529EF, then the *count byte* [edi+4] at 0x952A00, then the oid array
//     [edi+0x18] in the loop at 0x952B1D.  So 0x9529F4 is the repair point:
//     one instruction before the count byte is written.  [AD] dumps the whole
//     record there for both the 3-hit and the finisher packet.
// ---------------------------------------------------------------------------
static volatile long g_sceneOn = 0;
static volatile long s_dashLines = 0;
static volatile long s_adLines = 0;

static int RdI(unsigned int addr) {
    if (IsBadReadPtr(reinterpret_cast<const void*>(addr), 4)) return -1;
    return *reinterpret_cast<const int*>(addr);
}

static int RdB(unsigned int addr) {
    if (IsBadReadPtr(reinterpret_cast<const void*>(addr), 1)) return -1;
    return *reinterpret_cast<const unsigned char*>(addr);
}

static void DumpDwords(const char* tag, unsigned int base, int count, int room) {
    char buf[320];
    int n = wsprintfA(buf, "%s", tag);
    for (int i = 0; i < count && n < room; ++i) {
        n += wsprintfA(buf + n, " %08X", static_cast<unsigned>(RdI(base + i * 4)));
    }
    wsprintfA(buf + n, "\r\n");
    OutputDebugStringA(buf);
}

extern "C" void DashDestProbe(unsigned int self, unsigned int frame, int dx, int dy) {
    if (g_sceneOn == 0) return;
    if (InterlockedIncrement(&s_dashLines) > 80) return;
    const int curx = RdI(self + 0x116C);
    const int cury = RdI(self + 0x1170);
    char line[300];
    wsprintfA(line,
              "[DASH] #%d sk=%d a=(%d,%d,%d,%d,%d) cur=(%d,%d) dest=(%d,%d) cnt?=%d t=%u\r\n",
              static_cast<int>(s_dashLines), RdI(self + 0x2B30),
              RdI(frame + 8), RdI(frame + 0xC), RdI(frame + 0x10),
              RdI(frame + 0x14), RdI(frame + 0x18),
              curx, cury, dx, dy, RdI(frame - 0x14),
              static_cast<unsigned>(GetTickCount()));
    OutputDebugStringA(line);
    const unsigned m0 = static_cast<unsigned>(RdI(frame - 0x8C));
    if (m0 != 0 && m0 != 0xFFFFFFFFu && !IsBadReadPtr(reinterpret_cast<const void*>(m0), 0x60)) {
        DumpDwords("[DASH]   m0:", m0, 20, 250);
    }
}

extern "C" void AttackDataProbe(unsigned int rec) {
    if (g_sceneOn == 0) return;
    if (InterlockedIncrement(&s_adLines) > 80) return;
    char line[280];
    wsprintfA(line, "[AD] #%d rec=%08X obj=%08X packed=%02X b4=%02X b8=%02X bc=%02X w10=%04X t=%u\r\n",
              static_cast<int>(s_adLines), rec, static_cast<unsigned>(RdI(rec)),
              RdB(rec + 4) & 0xFF, RdB(rec + 4) & 0xFF, RdB(rec + 8) & 0xFF,
              RdB(rec + 0xC) & 0xFF, RdI(rec + 0x10) & 0xFFFF,
              static_cast<unsigned>(GetTickCount()));
    OutputDebugStringA(line);
    DumpDwords("[AD]   oid[0..5]:", rec + 0x18, 6, 250);
}

// Cave entry stack: pushfd(4) + pushad(32) = 0x24 on top of the caller frame.
// Registers are untouched by pushad, so ebp/esi/edi are still live; they are
// restored by popad before the replay, so the two replayed instructions see
// exactly the machine state the original two lines would have.
extern "C" __declspec(naked) void DashDestCave(void) {
    __asm {
        pushfd
        pushad
        push    edi                     ; dest y (already terrain-corrected)
        push    dword ptr [ebp - 28h]   ; dest x
        push    ebp
        push    esi                     ; player / CUserLocal
        call    DashDestProbe
        add     esp, 16
        popad
        popfd
        mov     eax, dword ptr [ebp - 28h]   ; replay 0x958096
        mov     dword ptr [esi + 2B20h], eax ; replay 0x958099
        push    0095809Fh                    ; 0x958096 + 9
        ret
    }
}

extern "C" __declspec(naked) void AttackDataCave(void) {
    __asm {
        pushfd
        pushad
        push    edi                     ; attack-data record (0x98 bytes)
        call    AttackDataProbe
        add     esp, 4
        popad
        popfd
        xor     eax, eax                ; replay 0x9529F4
        mov     al, byte ptr [edi + 4]  ; replay 0x9529F6 (count<<4 | damage)
        push    009529F9h
        ret
    }
}

void SetAssassinSceneProbe(int enable) {
    g_sceneOn = enable ? 1 : 0;
    InterlockedExchange(&s_dashLines, 0);
    InterlockedExchange(&s_adLines, 0);
    if (!enable) return;
    // 0x958096: 8B 45 D8            mov eax,[ebp-0x28]
    // 0x958099: 89 86 20 2B 00 00   mov [esi+0x2b20],eax
    static const unsigned char kDash[9] = { 0x8B, 0x45, 0xD8, 0x89, 0x86, 0x20, 0x2B, 0x00, 0x00 };
    if (ProbeBytesMatch(0x00958096, kDash, 9)) {
        Memory::CodeCave(&DashDestCave, 0x00958096, 9);
        OutputDebugStringA("[DASH] landing-point probe @958096\r\n");
    } else {
        OutputDebugStringA("[DASH] 958096 mismatch, NOT installed\r\n");
    }
    // 0x9529F4: 33 C0 8A 47 04      xor eax,eax / mov al,[edi+4]
    static const unsigned char kAd[5] = { 0x33, 0xC0, 0x8A, 0x47, 0x04 };
    if (ProbeBytesMatch(0x009529F4, kAd, 5)) {
        Memory::CodeCave(&AttackDataCave, 0x009529F4, 5);
        OutputDebugStringA("[AD] attack-data probe @9529F4\r\n");
    } else {
        OutputDebugStringA("[AD] 9529F4 mismatch, NOT installed\r\n");
    }
}

// R138c: assassin route-B gate probe -- READ ONLY, never writes game memory.
//
// Question to settle on the live client (delivery doc section 4.2, gate (3)):
// is the element immediately preceding every type-3/+150 lunge also type-8?
// That is static-provable in the 0x29 send packet (R111 "c8,c3") but was never
// proven at the AddItem construction site. This probe records the last 8
// AddItem calls (type/x/y) at the unified AddItem entry 0x68AB85 and, whenever
// a type-3 arrives, prints its predecessor's type. No stack arg / no element /
// no coordinate is rewritten: mode A (already accepted) stays byte-identical.
// ---------------------------------------------------------------------------
extern "C" void AddItemBGateCave(void);  // defined naked below; no __declspec on the declaration
struct BGateCall { unsigned char type; short x, y; };
static BGateCall g_bgRing[8] = {};
static int g_bgPos = 0;
static volatile int g_bgOn = 0;
static volatile long g_bgLines = 0;

// R152 route-B no-lunge: when g_bgDashMode==2 and the current AddItem is the
// assassin final-hit type-3/+150 segment (preceded by type-8, |dx| within the
// configurable window, |dy|<=4), rewrite its stack x/y to the predecessor's
// coordinates (= the dash origin) BEFORE the element is built. CMovePath then
// never contains the 150px segment, so the walker has nothing to run -> no
// lunge, no visual snap-back. Only stack args are touched (R97-safe); no game
// memory / element / packet is written. Default mode 0 keeps probe-only behavior.
static volatile int g_bgDashMode = 0;      // 0=off, 2=rewrite to origin
static volatile int g_bgMinDist = 100;     // |dx| window low  (config assassinDashMinDist)
static volatile int g_bgMaxDist = 220;     // |dx| window high (config assassinDashMaxDist)
static volatile int g_bgRequireWindow = 1; // 1=gate on window; 0=prev.type==8 only
static short g_bgRewriteX = 0;             // Impl -> cave: rewritten x
static short g_bgRewriteY = 0;             // Impl -> cave: rewritten y
static volatile long g_bgRewrites = 0;     // count of applied rewrites (log throttle)

void SetAssassinDashMode(int mode, int minDist, int maxDist, int requireWindow) {
    g_bgDashMode = (mode == 2) ? 2 : 0;
    g_bgMinDist = minDist;
    g_bgMaxDist = maxDist;
    g_bgRequireWindow = requireWindow ? 1 : 0;
    InterlockedExchange(&g_bgRewrites, 0);
}

void SetAssassinBGateProbe(int on) {
    g_bgOn = on ? 1 : 0;
    g_bgPos = 0;
    InterlockedExchange(&g_bgLines, 0);
    if (!g_bgOn) return;
    static const unsigned char kBgEnt[6] = { 0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x2C };
    if (*reinterpret_cast<const unsigned char*>(0x0068AB85) == 0xE9) {
        WeatherDiag("[B-gate] 0x68AB85 already E9, probe NOT installed\n");
        return;
    }
    if (ProbeBytesMatch(0x0068AB85, kBgEnt, 6)) {
        Memory::CodeCave(&AddItemBGateCave, 0x0068AB85, 6);
        WeatherDiag("[B-gate] armed @0x68AB85 (6B replay, resume 68AB8B)\n");
    } else {
        WeatherDiag("[B-gate] site mismatch, NOT installed\n");
    }
}

// Returns 1 when the cave must rewrite this call's stack x/y (B mode hit),
// 0 otherwise. Rewritten values are published via g_bgRewriteX/Y for the cave.
extern "C" int AddItemBGateImpl(unsigned int type, int x, int y, unsigned int cp) {
    g_bgRewriteX = static_cast<short>(x);   // default: keep original
    g_bgRewriteY = static_cast<short>(y);
    if (!g_bgOn) return 0;
    const unsigned char t = static_cast<unsigned char>(type);
    g_bgRing[g_bgPos & 7].type = t;
    g_bgRing[g_bgPos & 7].x = static_cast<short>(x);
    g_bgRing[g_bgPos & 7].y = static_cast<short>(y);
    ++g_bgPos;
    if (t != 3) return 0;
    const BGateCall prev = g_bgRing[(g_bgPos - 2) & 7];
    const int dx = x - static_cast<int>(prev.x);
    const int dy = y - static_cast<int>(prev.y);
    const int adx = (dx < 0) ? -dx : dx;
    const int ady = (dy < 0) ? -dy : dy;
    const bool inWindow = (adx >= g_bgMinDist && adx <= g_bgMaxDist && ady <= 4);
    const bool gate = (prev.type == 8) && (g_bgRequireWindow ? inWindow : true);
    const long n = InterlockedIncrement(&g_bgLines);
    if (n <= 32) {
        WeatherDiag("[B-gate] n=%ld type=3 x=%d y=%d cp=%08X prevType=%u prev=(%d,%d) d=(%d,%d)%s%s%s\n",
                    n, x, y, cp, prev.type, prev.x, prev.y, dx, dy,
                    inWindow ? " WINDOW" : "",
                    gate ? " GATE" : "",
                    (g_bgDashMode == 2 && gate) ? " =>ORIGIN" : "");
    }
    if (g_bgDashMode == 2 && gate) {
        // Rewrite to the type-8 predecessor's coordinates (dash origin). The
        // type-8 marker is zero-displacement and equals the segment start, so
        // the type-3 hit segment becomes a zero-length segment in-place.
        g_bgRewriteX = prev.x;
        g_bgRewriteY = prev.y;
        InterlockedIncrement(&g_bgRewrites);
        return 1;
    }
    return 0;
}

// AddItem entry: prolog bytes 55 8b ec 8b 45 2c are replayed verbatim; resume
// at 0x68AB8B (add [ecx+0x5c],eax). On entry [esp]=ret, [esp+4]=type,
// [esp+0x14]=x, [esp+0x18]=y, ecx=CMovePath. After pushfd+pushad (+0x24):
// type=[esp+0x28], x=[esp+0x38], y=[esp+0x3c], ecx=[esp+0x18].
extern "C" __declspec(naked) void AddItemBGateCave(void) {
    __asm {
        pushfd
        pushad
        movzx eax, byte ptr [esp+28h]     ; type
        movsx ebx, word ptr [esp+38h]     ; x
        movsx edx, word ptr [esp+3Ch]     ; y
        mov   ecx, [esp+18h]              ; CMovePath this
        push  ecx                         ; arg4 cp
        push  edx                         ; arg3 y
        push  ebx                         ; arg2 x
        push  eax                         ; arg1 type
        call  AddItemBGateImpl            ; eax=1 -> rewrite x/y on stack
        add   esp, 16                     ; esp back to pushad-frame base
        test  eax, eax
        jz    short bg_no_rewrite
        mov   cx, word ptr [g_bgRewriteX]
        mov   word ptr [esp+38h], cx      ; overwrite original x arg (=[ebp+0x18] after replay)
        mov   cx, word ptr [g_bgRewriteY]
        mov   word ptr [esp+3Ch], cx      ; overwrite original y arg (=[ebp+0x1c] after replay)
    bg_no_rewrite:
        popad
        popfd
        push  ebp                         ; replay 55
        mov   ebp, esp                    ; replay 8b ec
        mov   eax, [ebp+2Ch]              ; replay 8b 45 2c
        push  0068AB8Bh
        ret
    }
}

extern "C" void EncSetImpl(unsigned int self, unsigned int* slot) {
    const unsigned int actor = g_rushActorThis;
    if (!(actor > 0x10000 && actor < 0x7FFFFFF0)) return;
    const int off = static_cast<int>(self) - static_cast<int>(actor);
    // 0x20/0x38 are the destination pair the lunge writes; 0x50/0x68 are the
    // second pair the same builder hands to AddItem, logged but not touched.
    if (off != 0x20 && off != 0x38 && off != 0x50 && off != 0x68) return;

    unsigned char* rec = reinterpret_cast<unsigned char*>(self);
    bool ok = false;
    const double cur = DecCoord(rec, &ok);
    if (!ok) return;

    double nv;
    memcpy(&nv, slot, 8);
    const int ci = RoundI(cur);
    const int ni = RoundI(nv);
    int d = ni - ci;

    const bool lunge = (d >= 140 && d <= 160) || (d <= -140 && d >= -160);
    const bool clampable = (off == 0x20 || off == 0x38);
    // R131: a 150 px jump does not have to arrive as one store.  Inside the
    // 400 ms dash window a >=30 px step is already far beyond a walk frame
    // (100..200 px/s => 2..3 px), so refuse it as well.  Outside the window
    // nothing changes, which keeps teleports and map changes untouched.
    const DWORD wu = g_dashWinUntil;
    const bool inDash = (wu != 0 && GetTickCount() <= wu);
    const bool wide = inDash && clampable && (d >= 30 || d <= -30);
    const bool refuse = (lunge || wide) && clampable && g_dashClampOn;
    if (refuse) {
        memcpy(slot, &cur, 8);                   // the store becomes a no-op
    }

    if (lunge || wide || d >= 4 || d <= -4) {
        const long n = InterlockedIncrement(&s_encLines);
        if (n <= 24) {
            char line[176];
            wsprintfA(line, "[rush] CW o=%03X was=%d new=%d%s%s\r\n",
                      off, ci, ni, inDash ? " D" : "",
                      refuse ? " HOLD" : "");
            OutputDebugStringA(line);
        }
    }
}

// 0x005393B6: `55 8B EC 83 EC 10` push ebp / mov ebp,esp / sub esp,0x10
// The stolen six bytes end exactly at 0x5393BB, so execution MUST resume at
// 0x5393BC (`lea eax,[ecx+8]`).  R128 resumed at 0x5393BF and skipped it, which
// left eax garbage and made every later `mov [eax+esi],ebx` write through a bad
// base -- that is what killed the client right after character select.
extern "C" __declspec(naked) void EncSetCave(void) {
    __asm {
        pushfd
        pushad
        ; Cheap filter first: this setter has 191 callers and only the local
        ; player's destination pair needs any work.  Everything else replays
        ; untouched, so a stray call can never reach the C side.
        mov     eax, ecx
        mov     edx, g_rushActorThis
        sub     eax, edx
        cmp     eax, 20h
        je      hit
        cmp     eax, 38h
        je      hit
        cmp     eax, 50h
        je      hit
        cmp     eax, 68h
        jne     replay
    hit:
        push    ecx
        lea     eax, [esp + 2Ch]     ; the double sits at the caller's [esp+4]
        push    eax
        call    EncSetImpl
        add     esp, 8
    replay:
        popad
        popfd
        push    ebp
        mov     ebp, esp
        sub     esp, 10h
        push    005393BCh
        ret
    }
}

// Write the encrypted destination pair and prove it decodes back.  On any
// mismatch both records are restored, so a bad re-encode never stays in memory.
static bool WriteTargetPair(unsigned int actor, int tx, int ty,
                            int* rxOut, int* ryOut, bool* k1Out, bool* k2Out) {
    unsigned char* p = reinterpret_cast<unsigned char*>(actor);
    unsigned char bx[0x14], by[0x14];
    memcpy(bx, p + 0x20, 0x14);
    memcpy(by, p + 0x38, 0x14);
    StoreCoord(p + 0x20, static_cast<double>(tx));
    StoreCoord(p + 0x38, static_cast<double>(ty));

    bool k1 = false, k2 = false;
    const int rx = RoundI(DecCoord(p + 0x20, &k1));
    const int ry = RoundI(DecCoord(p + 0x38, &k2));
    if (rxOut) *rxOut = rx;
    if (ryOut) *ryOut = ry;
    if (k1Out) *k1Out = k1;
    if (k2Out) *k2Out = k2;

    if (!k1 || !k2 || rx != tx || ry != ty) {
        memcpy(p + 0x20, bx, 0x14);
        memcpy(p + 0x38, by, 0x14);
        return false;
    }
    return true;
}

// R132: the dash destination is planted in +0x20 *before* this frame builds
// either a path element or the 0x29 move packet.  Every clamp we own (element
// at 0x68AD57, serialiser at 0x68A5F3, AddItem at 0x52EFD5) runs after that,
// which is why a single frame always escapes -- that frame is the flash, and it
// is also the packet that lets the server believe we really moved.
// 0x9cb9a2 (cave RushActorSaveCave) is the top of that per-frame update, so it
// is the earliest hook we own: pull the destination back here instead.
// Guard is deliberately narrow (+-150 +/-2, y flat) and one-shot per write, so
// ordinary click-to-move is untouched except for an exact 150 px horizontal
// click, which assassinDashMax=150 disables entirely.
// R133: `pos` now comes from CUserLocal+0x116C/0x1170 (plain ints) instead of
// the element bbox at +0x1DC; `PV` logs the raw fields every time `dest`
// changes, and writing stays off until assassinDashApply=1.
extern "C" void DashTopClamp(unsigned int actor) {
    if (!g_dashClampOn) return;
    if (g_dashMax >= 150) return;
    if (actor < 0x10000 || actor > 0x7FFFFFF0) return;
    if (IsBadReadPtr(reinterpret_cast<const void*>(actor), 0x230)) return;

    // R133: the external v83 table says the standing point is a PLAIN int pair
    // on CUserLocal, while the encrypted +0x20/+0x38 record belongs to
    // CVecCtrl ([CUserLocal+0x11A4]-0xC). R132 used an element bbox as `pos`
    // and never matched. Read the authoritative fields first; no write until
    // assassinDashApply=1 has been proven on a live client.
    const unsigned int player = 0x00BEBF98u;
    if (IsBadReadPtr(reinterpret_cast<const void*>(player), 0x1200)) return;
    const unsigned char* pl = reinterpret_cast<const unsigned char*>(player);
    const int px = *reinterpret_cast<const int*>(pl + 0x116C);
    const int py = *reinterpret_cast<const int*>(pl + 0x1170);
    const unsigned int vec = *reinterpret_cast<const unsigned int*>(pl + 0x11A4) - 0xCu;
    if (px > 100000 || px < -100000 || py > 100000 || py < -100000) return;

    unsigned char* p = reinterpret_cast<unsigned char*>(actor);
    bool k1 = false, k2 = false;
    const int dx = RoundI(DecCoord(p + 0x20, &k1));
    const int dy = RoundI(DecCoord(p + 0x38, &k2));
    if (!k1 || !k2) return;

    const int ex = dx - px;
    const int ey = dy - py;
    const int aex = (ex < 0) ? -ex : ex;
    const int aey = (ey < 0) ? -ey : ey;
    const bool hit = (aex >= 148 && aex <= 152 && aey <= g_lungeMaxDy);

    // One PV line whenever the destination changes, plus a slow heartbeat, so
    // the dash frame stays visible even when the attack comes long after init.
    static volatile long s_pvLastX = 0x7FFFFFFF, s_pvLastY = 0x7FFFFFFF;
    static volatile long s_pvTick = 0, s_pvLines = 0;
    const long tick = InterlockedIncrement(&s_pvTick);
    const long oldX = InterlockedExchange(&s_pvLastX, static_cast<long>(dx));
    const long oldY = InterlockedExchange(&s_pvLastY, static_cast<long>(dy));
    const bool fresh = (oldX != static_cast<long>(dx) || oldY != static_cast<long>(dy));
    if (InterlockedIncrement(&s_pvLines) <= 400 && (fresh || (tick % 240) == 0)) {
        char line[256];
        wsprintfA(line,
                  "[rush] PV a=%08X v=%08X %s pl=%08X pos=(%d,%d) dest=(%d,%d) bb=(%d,%d) t=%d\r\n",
                  actor, vec, vec == actor ? "EQ" : "NE", player,
                  px, py, dx, dy,
                  *reinterpret_cast<const int*>(p + 0x1DC),
                  *reinterpret_cast<const int*>(p + 0x1E0), tick);
        OutputDebugStringA(line);
    }

    if (!hit) return;
    // A mismatch means our object assumption is wrong for this build: log it,
    // never write. EQ is the only safe condition for using `actor` as CVecCtrl.
    if (vec != actor) {
        static volatile long s_mis = 0;
        if (InterlockedIncrement(&s_mis) <= 12) {
            char line[200];
            wsprintfA(line, "[rush] DT-SKIP vec-mismatch a=%08X v=%08X pos=(%d,%d) dest=(%d,%d)\r\n",
                      actor, vec, px, py, dx, dy);
            OutputDebugStringA(line);
        }
        return;
    }

    const int tx = px + ClampAxis(ex, g_dashMax);
    const int ty = py + ClampAxis(ey, g_dashMax);
    int rx = tx, ry = ty;
    const char* tag = " PROBE-ONLY";
    if (g_dashApply) {
        bool v1 = false, v2 = false;
        const bool ok = WriteTargetPair(actor, tx, ty, &rx, &ry, &v1, &v2);
        tag = ok ? "" : " REJECTED";
    }
    static volatile long s_dt = 0;
    if (InterlockedIncrement(&s_dt) <= 40) {
        char line[220];
        wsprintfA(line, "[rush] DT pos=(%d,%d) dest=(%d,%d) -> (%d,%d) rb=(%d,%d)%s\r\n",
                  px, py, dx, dy, tx, ty, rx, ry, tag);
        OutputDebugStringA(line);
    }
}

static void ClampLungeTarget(void* elemPtr, unsigned int actor) {
    unsigned char* e = static_cast<unsigned char*>(elemPtr);
    unsigned char* p = reinterpret_cast<unsigned char*>(actor);
    const int x = *reinterpret_cast<const short*>(e + 2);
    const int y = *reinterpret_cast<const short*>(e + 4);
    const int ax = *reinterpret_cast<const int*>(p + 0x1DC);
    const int ay = *reinterpret_cast<const int*>(p + 0x1E0);

    const int lim = g_dashMax;
    const int tx = ax + ClampAxis(x - ax, lim);
    const int ty = ay + ClampAxis(y - ay, lim);

    const long n = InterlockedIncrement(&s_dashClamped);
    int rx = 0, ry = 0;
    bool k1 = false, k2 = false;

    if (!WriteTargetPair(actor, tx, ty, &rx, &ry, &k1, &k2)) {
        g_dashHoldLeft = 0;
        if (n <= 8) {
            char line[192];
            wsprintfA(line, "[rush] TG #%d REJECTED want=(%d,%d) rb=(%d,%d) ck=%d%d\r\n",
                      static_cast<int>(n), tx, ty, rx, ry, k1 ? 1 : 0, k2 ? 1 : 0);
            OutputDebugStringA(line);
        }
        return;
    }

    // 1) the element the server will see  2) done above: the local destination
    *reinterpret_cast<short*>(e + 2) = static_cast<short>(tx);
    *reinterpret_cast<short*>(e + 4) = static_cast<short>(ty);

    g_dashToX = tx;
    g_dashToY = ty;
    g_dashSrcX = x;
    g_dashSrcY = y;
    g_dashOriginX = ax;
    g_dashOriginY = ay;
    g_dashHoldLeft = (lim < 150) ? 3 : 0;
    g_dashWinUntil = (lim < 150) ? (GetTickCount() + 400) : 0;
    InterlockedExchange(&s_dashHeld, 0);      // per-cast log budget
    InterlockedExchange(&s_seDump, 0);
    InterlockedExchange(&s_encLines, 0);
    InterlockedExchange(&s_aiLines, 0);

    if (n <= 8) {
        char line[208];
        wsprintfA(line, "[rush] TG #%d from=(%d,%d) to=(%d,%d) rb=(%d,%d) lim=%d win=400\r\n",
                  static_cast<int>(n), x, y, tx, ty, rx, ry, lim);
        OutputDebugStringA(line);
    }
}

// A trailing segment of the same dash.  Exact destination match first (the two
// type-0 elements carry the original target verbatim), then the band test so an
// interpolated or re-used segment is still pulled back.
static void HoldTrailingElem(void* elemPtr, unsigned int actor) {
    unsigned char* e = static_cast<unsigned char*>(elemPtr);
    const int type = e[0];
    const int x = *reinterpret_cast<const short*>(e + 2);
    const int y = *reinterpret_cast<const short*>(e + 4);
    const int dx = x - g_dashSrcX;
    const int dy = y - g_dashSrcY;
    const bool exact = (dx <= 2 && dx >= -2 &&
                        dy <= g_lungeMaxDy && dy >= -g_lungeMaxDy);
    const bool band = !exact && InDashBand(x, y);
    if (!exact && !band) {
        g_dashHoldLeft = 0;
        return;
    }

    const int tx = g_dashOriginX + ClampAxis(x - g_dashOriginX, g_dashMax);
    const int ty = g_dashOriginY + ClampAxis(y - g_dashOriginY, g_dashMax);

    int rx = 0, ry = 0;
    bool k1 = false, k2 = false;
    if (!WriteTargetPair(actor, tx, ty, &rx, &ry, &k1, &k2)) {
        g_dashHoldLeft = 0;
        return;
    }
    *reinterpret_cast<short*>(e + 2) = static_cast<short>(tx);
    *reinterpret_cast<short*>(e + 4) = static_cast<short>(ty);
    --g_dashHoldLeft;

    const long n = InterlockedIncrement(&s_dashHeld);
    if (n <= 10) {
        char line[208];
        wsprintfA(line, "[rush] HL #%d t=%d from=(%d,%d) to=(%d,%d) left=%d%s\r\n",
                  static_cast<int>(n), type, x, y, tx, ty, g_dashHoldLeft,
                  exact ? "" : " band");
        OutputDebugStringA(line);
    }
}


// R125: serialiser safety net.  Whatever created the trailing segments, every
// one of them passes 0x68a5f3 right before the packet is built.  Clamp there as
// well -- the element memory is the same one the local executor reads, so this
// repairs the packet even when the element was created before the type-3 head.
// The encrypted destination pair is NOT touched here: the send is in progress.
static void DumpElem(const char* tag, const unsigned char* e,
                     volatile long* counter, long cap);
static bool DashWindowOpen();

static void SegWindowImpl(void* elem) {
    unsigned char* e = static_cast<unsigned char*>(elem);
    if (DashWindowOpen()) DumpElem("SE", e, &s_seDump, 8);
    if (e[0] == 3) return;                       // head handled at creation
    const int x = *reinterpret_cast<const short*>(e + 2);
    const int y = *reinterpret_cast<const short*>(e + 4);
    if (!InDashBand(x, y)) return;
    const int tx = g_dashOriginX + ClampAxis(x - g_dashOriginX, g_dashMax);
    const int ty = g_dashOriginY + ClampAxis(y - g_dashOriginY, g_dashMax);
    *reinterpret_cast<short*>(e + 2) = static_cast<short>(tx);
    *reinterpret_cast<short*>(e + 4) = static_cast<short>(ty);
    static volatile long s_sl = 0;
    const long n = InterlockedIncrement(&s_sl);
    if (n <= 10) {
        char line[192];
        wsprintfA(line, "[rush] SL #%d t=%d from=(%d,%d) to=(%d,%d)\r\n",
                  static_cast<int>(n), e[0], x, y, tx, ty);
        OutputDebugStringA(line);
    }
}

// R127: print every element of the dash, both where it is created (AE) and
// where it is serialised (SE), with all the fields the protocol uses.  The two
// lists side by side are the only way to see which node the walker is actually
// stepping along, and whether it ever reaches the packet.
static void DumpElem(const char* tag, const unsigned char* e,
                     volatile long* counter, long cap) {
    const long n = InterlockedIncrement(counter);
    if (n > cap) return;
    char line[176];
    wsprintfA(line, "[rush] %s #%d t=%d x=%d y=%d a=%02X c=%d w=%d p6=%d p8=%d\r\n",
              tag, static_cast<int>(n), static_cast<int>(e[0]),
              static_cast<int>(*reinterpret_cast<const short*>(e + 2)),
              static_cast<int>(*reinterpret_cast<const short*>(e + 4)),
              static_cast<int>(e[0x0A]),
              static_cast<int>(*reinterpret_cast<const short*>(e + 0x0C)),
              static_cast<int>(*reinterpret_cast<const short*>(e + 0x10)),
              static_cast<int>(*reinterpret_cast<const short*>(e + 6)),
              static_cast<int>(*reinterpret_cast<const short*>(e + 8)));
    OutputDebugStringA(line);
}

static bool DashWindowOpen() {
    const DWORD until = g_dashWinUntil;
    return until != 0 && GetTickCount() <= until;
}

// Site 0x68a5f3: `8A 07` mov al,[edi] / `89 4D 08` mov [ebp+8],ecx.
extern "C" __declspec(naked) void SegWindowCave(void) {
    __asm {
        pushfd
        pushad
        push edi
        call SegWindowImpl
        add  esp, 4
        popad
        popfd
        mov  al, byte ptr [edi]
        mov  dword ptr [ebp + 8], ecx
        push 0x0068A5F8
        ret
    }
}

static void ScanArm(unsigned int actor);
static void DrArm(unsigned int actor);

extern "C" void LungeSourceImpl(void* elem) {
    if (elem == 0) return;
    unsigned char* e = static_cast<unsigned char*>(elem);
    const int type = e[0];
    const long n = InterlockedIncrement(&s_srcCalls);
    int x = *reinterpret_cast<const short*>(e + 2);
    int y = *reinterpret_cast<const short*>(e + 4);

    const unsigned int actor = g_rushActorThis;
    const bool haveActor = (actor > 0x10000 && actor < 0x7FFFFFF0);
    int ax = 0, ay = 0;
    if (haveActor) {
        ax = *reinterpret_cast<const int*>(actor + 0x1DC);
        ay = *reinterpret_cast<const int*>(actor + 0x1E0);
    }
    const int dx = haveActor ? (x - ax) : 0;
    const int dy = haveActor ? (y - ay) : 0;

    bool clamped = false;
    const bool lungeHit = haveActor && (dx == 150 || dx == -150) &&
                          dy >= -g_lungeMaxDy && dy <= g_lungeMaxDy;

    if (type == 3) {
        // The element exists, the player has not moved yet.  From here on, any
        // store into the authoritative coordinate pair faults and names itself.
        if (lungeHit) {
            clamped = true;
            InterlockedIncrement(&s_srcHits);
        }
        if (haveActor && g_dashClampOn) {
            // R123: the destination is the encrypted pair at +0x20/+0x38, not
            // the element (R116) and not the bounding box (R121).  Pull it back
            // BEFORE the walker picks it up, and rewrite the element with the
            // same value so the server and the client agree.
            // R124: and keep holding the tail segments that still carry the
            // unclamped target -- see HoldTrailingElem.
            if (lungeHit) ClampLungeTarget(elem, actor);
            else g_dashHoldLeft = 0;          // some other dash, don't carry over
            ScanArm(actor);
        } else if (!haveActor) {
            static volatile long once = 0;
            if (InterlockedIncrement(&once) == 1) {
                OutputDebugStringA("[rush] SD waiting for actor (play once more)\r\n");
            }
        }
    } else if (g_dashHoldLeft > 0 && haveActor && g_dashClampOn) {
        HoldTrailingElem(elem, actor);
    }

    if (type == 3 || clamped || n <= 40) {
        char line[192];
        wsprintfA(line, "[rush] SRC n=%d t=%d x=%d y=%d ax=%d ay=%d dx=%d dy=%d p=(%d,%d) c=%08X%s\r\n",
                  static_cast<int>(n), type, x, y, ax, ay, dx, dy,
                  static_cast<int>(*reinterpret_cast<const short*>(e + 2)),
                  static_cast<int>(*reinterpret_cast<const short*>(e + 4)),
                  g_srcCaller, clamped ? (g_dashMax < 150 ? " CL" : " MT") : "");
        OutputDebugStringA(line);
    }
}

// ---------------------------------------------------------------------------
// R119: stop guessing offsets -- diff the object instead.
//
// R118 fired on actor+0x30/+0x50/+0x60/+0x78 and every one of them held moving
// garbage (the armed snapshot was 143270202 / 1787374989 / 342805626 / ...), so
// those are not coordinates at all.  Two rounds of "pick the field that looks
// right" produced nothing; a diff cannot be wrong about *which* field moved.
//
// A tiny worker thread samples the player object while a lunge is in flight and
// reports every dword that jumps by +-150 (the lunge distance that R98 measured
// 1:1 against the WZ attack box).  No debug registers, no suspended threads, no
// writes to game memory -- it can only read.
// ---------------------------------------------------------------------------
static const int kScanLen = 0x400;
static unsigned char g_scanSnap[kScanLen];
static DWORD g_scanActor = 0;
static DWORD g_scanUntil = 0;
static volatile LONG g_scanArmed = 0;
static volatile LONG g_scanThreadStarted = 0;

static volatile LONG g_scanReported[kScanLen / 4];

// R121: the player dwords that moved turned out to be the move path's bounding
// box (min/max of the elements), so the *sprite* coordinate lives elsewhere --
// in a sub-object reached through a pointer.  Follow one level of pointers and
// diff those too, and accept doubles as well as ints: a rendered position is
// often a double, and 1325.0 -> 1175.0 is a -150 the int scan cannot see.
static const int kSubMax = 16;
static const int kSubLen = 0x100;
static DWORD g_subPtr[kSubMax];
static unsigned char g_subSnap[kSubMax][kSubLen];
static int g_subCnt = 0;
static volatile LONG g_subReported[kSubMax][kSubLen / 4];

static bool ScanReadable(DWORD p) {
    return p > 0x10000 && p < 0x7FFF0000 && !IsBadReadPtr((const void*)p, 4);
}

static void ScanReport(const char* tag, int idx, DWORD ptr, int off,
                       int a, int b, const char* kind) {
    char line[176];
    wsprintfA(line, "[rush] %s i=%d p=%08X off=%03X %s %d->%d (%d)\r\n",
              tag, idx, ptr, off, kind, a, b, b - a);
    OutputDebugStringA(line);
}

// Scan one block for +-150 moves, in both int and double form.
static void ScanBlock(const char* tag, int idx, DWORD ptr,
                      const unsigned char* before, const unsigned char* now,
                      int len, volatile LONG* flags, bool final) {
    for (int i = 0; i * 4 + 4 <= len; ++i) {
        if (flags[i]) continue;
        const int a = *reinterpret_cast<const int*>(before + i * 4);
        const int b = *reinterpret_cast<const int*>(now + i * 4);
        const int d = b - a;
        if (d >= 140 && d <= 160) {
            flags[i] = 1;
            ScanReport(tag, idx, ptr, i * 4, a, b, "int");
            continue;
        }
        if (d <= -140 && d >= -160) {
            flags[i] = 1;
            ScanReport(tag, idx, ptr, i * 4, a, b, "int");
            continue;
        }
        if (i * 4 + 8 <= len) {
            const double da = *reinterpret_cast<const double*>(before + i * 4);
            const double db = *reinterpret_cast<const double*>(now + i * 4);
            const double dd = db - da;
            if (dd >= 140.0 && dd <= 160.0) {
                flags[i] = 1;
                char line[176];
                wsprintfA(line, "[rush] %s i=%d p=%08X off=%03X dbl %.1f->%.1f\r\n",
                          tag, idx, ptr, i * 4, da, db);
                OutputDebugStringA(line);
            } else if (dd <= -140.0 && dd >= -160.0) {
                flags[i] = 1;
                char line[176];
                wsprintfA(line, "[rush] %s i=%d p=%08X off=%03X dbl %.1f->%.1f\r\n",
                          tag, idx, ptr, i * 4, da, db);
                OutputDebugStringA(line);
            }
        }
    }
    (void)final;
}

// R122: the four 24-byte records at player+0x20/+0x38/+0x50/+0x68 are NOT
// plain doubles.  0x52EF17 -- the routine that hands the coordinates to
// AddItem(0x68AB85) -- reads each of them through 0x539338, which turns out to
// be an obfuscated accessor, not a coordinate helper:
//
//   src = dword[p+0] , dword[p+4]        raw = dword[p+8] , dword[p+0xC]
//   out[i] = ROL(raw[i],5) ^ src[i]
//   prev   = ROR(src[i] ^ prev, 5) + raw[i]      (prev starts 0xBAADF00D)
//   assert prev == dword[p+0x10]                 (0xA60BB7 on mismatch)
//
// 0xA6151B is ROL(v, n&31) and 0xA61014 is ROR(v, n&31); the 0xBAADF00D seed
// is the MSVC debug fill.  So the on-screen coordinate is stored encrypted and
// a raw byte diff can never see the +-150 -- which is exactly why every int and
// double scan since R119 came back empty while +0x1DC kept reporting.  Decode
// here instead: pure arithmetic, no call into the game.
static void DumpCoordSet(const char* tag, unsigned int actor) {
    if (!ScanReadable(actor) || IsBadReadPtr((const void*)actor, 0x200)) return;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(actor);
    bool k0 = false, k1 = false, k2 = false, k3 = false;
    const int d0 = RoundI(DecCoord(p + 0x20, &k0));
    const int d1 = RoundI(DecCoord(p + 0x38, &k1));
    const int d2 = RoundI(DecCoord(p + 0x50, &k2));
    const int d3 = RoundI(DecCoord(p + 0x68, &k3));
    char line[240];
    wsprintfA(line,
        "[rush] CX %s a=%08X i=(%d,%d) d=(%d,%d,%d,%d) ck=%d%d%d%d\r\n",
        tag, actor,
        *reinterpret_cast<const int*>(p + 0x1DC),
        *reinterpret_cast<const int*>(p + 0x1E0),
        d0, d1, d2, d3, k0 ? 1 : 0, k1 ? 1 : 0, k2 ? 1 : 0, k3 ? 1 : 0);
    OutputDebugStringA(line);
}

static void TrackInit(unsigned int actor);

static void ScanSnapshot(unsigned int actor) {
    if (!ScanReadable(actor) || IsBadReadPtr((const void*)actor, kScanLen)) return;
    g_scanActor = actor;
    memcpy(g_scanSnap, (const void*)actor, kScanLen);
    for (int i = 0; i < kScanLen / 4; ++i) g_scanReported[i] = 0;

    // Collect one level of child objects: any dword in the player that looks
    // like a heap pointer and is safely readable.
    g_subCnt = 0;
    for (int i = 0; i < kScanLen / 4 && g_subCnt < kSubMax; ++i) {
        const DWORD v = *reinterpret_cast<const DWORD*>(g_scanSnap + i * 4);
        if (v < 0x10000 || v >= 0x7FFF0000) continue;
        if (v & 3) continue;
        if (IsBadReadPtr((const void*)v, kSubLen)) continue;
        if (v == actor) continue;
        bool dup = false;
        for (int k = 0; k < g_subCnt; ++k) if (g_subPtr[k] == v) dup = true;
        if (dup) continue;
        g_subPtr[g_subCnt] = v;
        memcpy(g_subSnap[g_subCnt], (const void*)v, kSubLen);
        for (int k = 0; k < kSubLen / 4; ++k) g_subReported[g_subCnt][k] = 0;
        ++g_subCnt;
    }

    g_scanUntil = GetTickCount() + 1200;
    InterlockedExchange(&g_scanArmed, 1);
    char line[128];
    wsprintfA(line, "[rush] SD snap a=%08X len=%d sub=%d\r\n", actor, kScanLen, g_subCnt);
    OutputDebugStringA(line);
    DumpCoordSet("t0", actor);   // before the walker moves us
    TrackInit(actor);
}

// R125: the +-150 filter below can never see a *partial* move.  If the client
// really does travel ~80 px for one frame and snap back, the field lands on a
// value the filter ignores.  Track the five known offsets on their own so the
// next capture answers "did the avatar actually move, or is it only drawing".
static const int kTrackOff[4] = { 0x1DC, 0x1E0, 0x1E4, 0x1E8 };
static int g_trackPrev[4] = { 0, 0, 0, 0 };
static volatile long g_trackLines = 0;

// R126: 1DC/1E4 never budge, yet the owner still sees a flash.  So the drawn
// sprite does NOT follow the network coordinate -- something else moves for one
// frame and comes back, and any "jump by exactly +-150" filter will miss a 48 px
// excursion.  Record min/max of every dword in the player object across the
// whole 1.2 s window and report the ones whose total swing is a plausible
// one-frame displacement.  A diff cannot be wrong about *which* field moved.
static int g_rngMin[kScanLen / 4];
static int g_rngMax[kScanLen / 4];
static int g_rngOn[kScanLen / 4];
static int g_subMin[kSubMax][kSubLen / 4];
static int g_subMax[kSubMax][kSubLen / 4];

static void RangeInit(unsigned int actor) {
    const int* p = reinterpret_cast<const int*>(actor);
    for (int i = 0; i < kScanLen / 4; ++i) {
        g_rngMin[i] = p[i];
        g_rngMax[i] = p[i];
        g_rngOn[i] = 1;
    }
    for (int s = 0; s < g_subCnt; ++s) {
        const int* q = reinterpret_cast<const int*>(g_subPtr[s]);
        for (int k = 0; k < kSubLen / 4; ++k) {
            g_subMin[s][k] = q[k];
            g_subMax[s][k] = q[k];
        }
    }
}

static void RangeUpdate(unsigned int actor) {
    const int* p = reinterpret_cast<const int*>(actor);
    for (int i = 0; i < kScanLen / 4; ++i) {
        const int v = p[i];
        if (v < g_rngMin[i]) g_rngMin[i] = v;
        if (v > g_rngMax[i]) g_rngMax[i] = v;
    }
    for (int s = 0; s < g_subCnt; ++s) {
        const int* q = reinterpret_cast<const int*>(g_subPtr[s]);
        for (int k = 0; k < kSubLen / 4; ++k) {
            const int v = q[k];
            if (v < g_subMin[s][k]) g_subMin[s][k] = v;
            if (v > g_subMax[s][k]) g_subMax[s][k] = v;
        }
    }
}

static bool RangeLine(const char* tag, int idx, int off, int lo, int hi) {
    if (lo > 100000 || lo < -100000 || hi > 100000 || hi < -100000) return false;
    const int r = hi - lo;
    if (r < 16 || r > 400) return false;
    char line[168];
    if (idx < 0)
        wsprintfA(line, "[rush] MX off=%03X %d..%d (%d)\r\n", off, lo, hi, r);
    else
        wsprintfA(line, "[rush] MX%s s=%d off=%03X %d..%d (%d)\r\n", tag, idx, off, lo, hi, r);
    OutputDebugStringA(line);
    return true;
}

static void RangeReport() {
    long n = 0;
    for (int i = 0; i < kScanLen / 4; ++i) {
        if (!g_rngOn[i]) continue;
        if (RangeLine("", -1, i * 4, g_rngMin[i], g_rngMax[i])) if (++n >= 30) break;
    }
    for (int s = 0; s < g_subCnt && n < 60; ++s) {
        for (int k = 0; k < kSubLen / 4; ++k) {
            if (RangeLine("s", s, k * 4, g_subMin[s][k], g_subMax[s][k])) if (++n >= 60) break;
        }
    }
}

static void TrackInit(unsigned int actor) {
    InterlockedExchange(&g_trackLines, 0);
    for (int i = 0; i < 4; ++i) g_trackPrev[i] = 0;
    if (actor == 0 || IsBadReadPtr((const void*)actor, 0x220)) return;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(actor);
    for (int i = 0; i < 4; ++i)
        g_trackPrev[i] = *reinterpret_cast<const int*>(p + kTrackOff[i]);
    RangeInit(actor);
}

static void TrackCoords(unsigned int actor) {
    if (actor == 0 || IsBadReadPtr((const void*)actor, 0x220)) return;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(actor);
    RangeUpdate(actor);
    for (int i = 0; i < 4; ++i) {
        const int v = *reinterpret_cast<const int*>(p + kTrackOff[i]);
        if (v == g_trackPrev[i]) continue;
        const int was = g_trackPrev[i];
        g_trackPrev[i] = v;
        if (was == 0) continue;
        if (InterlockedIncrement(&g_trackLines) > 40) continue;
        char line[160];
        wsprintfA(line, "[rush] TR off=%03X %d->%d (%+d)\r\n",
                  kTrackOff[i], was, v, v - was);
        OutputDebugStringA(line);
    }
}

static DWORD WINAPI ScanThread(LPVOID) {
    for (;;) {
        if (g_scanArmed) {
            const DWORD now = GetTickCount();
            const bool last = (now > g_scanUntil);
            ScanBlock("SD", 0, g_scanActor, g_scanSnap,
                      reinterpret_cast<const unsigned char*>(g_scanActor),
                      kScanLen, g_scanReported, last);
            for (int s = 0; s < g_subCnt; ++s) {
                ScanBlock("S2", s, g_subPtr[s], g_subSnap[s],
                          reinterpret_cast<const unsigned char*>(g_subPtr[s]),
                          kSubLen, g_subReported[s], last);
            }
            TrackCoords(g_scanActor);
            if (last) {
                InterlockedExchange(&g_scanArmed, 0);
                DumpCoordSet("t1", g_scanActor);   // 1.2s later, walker done
                RangeReport();                     // R126: who swung, and by how much
                OutputDebugStringA("[rush] SD window closed\r\n");
            }
        }
        Sleep(6);
    }
    return 0;
}

static void ScanArm(unsigned int actor) {
    if (InterlockedCompareExchange(&g_scanThreadStarted, 1, 0) == 0) {
        HANDLE h = CreateThread(0, 0, &ScanThread, 0, 0, 0);
        if (h) CloseHandle(h);
        OutputDebugStringA("[rush] SD thread up\r\n");
    }
    ScanSnapshot(actor);
}

// ---------------------------------------------------------------------------
// R120: we finally know WHERE the coordinate is -- now ask who stores it.
//
// R119's diff found exactly three dwords that jump by +-150 during a lunge:
//   +0x1DC  1220 -> 1370      (x, matches the element's x exactly)
//   +0x1E4  1220 -> 1370      (x, second copy)
//   +0x208  150  -> 300       (a distance accumulator, 2 x 150)
// so the earlier verdict "player+0x1DC is only CMovePath bookkeeping" was too
// strong: it IS the live coordinate pair, R117 simply caught the one store that
// comes from decoding an incoming packet (0x68A5AA), not the lunge itself.
//
// 44 instructions in the whole exe store to those four fields, so listing them
// statically cannot pick the lunge.  Arm a 4-byte write breakpoint on the pair
// at the moment the type-3 element is created (player still at the start) and
// let the CPU name the instruction.  Current thread only -- suspending the whole
// process is what killed R117 with a freeze and a fade-out.
// ---------------------------------------------------------------------------
static DWORD g_drAddr[4] = { 0, 0, 0, 0 };
static int   g_drV0[4] = { 0, 0, 0, 0 };
static int   g_drLast[4] = { 0, 0, 0, 0 };
static DWORD g_drTick = 0;
static volatile LONG g_drArmed = 0;
static volatile LONG g_drHits = 0;
static volatile LONG g_drReady = 0;

// L0..L3 on (b0,b2,b4,b6 = 0x55) + RW=01 (write) + LEN=11 (4 bytes) per slot.
static const DWORD kDr7 = 0x00000055u | 0x000D0000u | 0x00D00000u |
                          0x0D000000u | 0xD0000000u;

static LONG WINAPI CoordWriteVeh(PEXCEPTION_POINTERS p) {
    if (p->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = p->ContextRecord;
    const DWORD hit = c->Dr6 & 0xF;
    if (hit == 0) return EXCEPTION_CONTINUE_SEARCH;

    const DWORD eip = (DWORD)(DWORD_PTR)p->ExceptionRecord->ExceptionAddress;
    const long n = InterlockedIncrement(&g_drHits);
    int slot = 0;
    while (slot < 3 && !(hit & (1u << slot))) ++slot;
    // A data breakpoint traps *after* the store, so eip is the next
    // instruction and the writer begins within 15 bytes before it.
    if (n <= 16) {
        const int v = *reinterpret_cast<const int*>(g_drAddr[slot]);
        char line[176];
        wsprintfA(line, "[rush] DW #%d eip=%08X s=%d v=%d step=%d sum=%d\r\n",
                  static_cast<int>(n), eip, slot, v,
                  v - g_drLast[slot], v - g_drV0[slot]);
        OutputDebugStringA(line);
        g_drLast[slot] = v;
    }
    c->Dr6 = 0;
    if (n >= 16) {
        c->Dr0 = c->Dr1 = c->Dr2 = c->Dr3 = 0;
        c->Dr7 = 0;
        InterlockedExchange(&g_drArmed, 0);
        OutputDebugStringA("[rush] DW off (16)\r\n");
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

static void DrDisarm() {
    CONTEXT c;
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (GetThreadContext(GetCurrentThread(), &c)) {
        c.Dr0 = c.Dr1 = c.Dr2 = c.Dr3 = 0;
        c.Dr6 = 0;
        c.Dr7 = 0;
        SetThreadContext(GetCurrentThread(), &c);
    }
    InterlockedExchange(&g_drArmed, 0);
}

static void DrArm(unsigned int actor) {
    const DWORD now = GetTickCount();
    if (InterlockedExchange(&g_drArmed, 1) != 0) {
        if (now - g_drTick > 1200) {          // never leak a breakpoint
            DrDisarm();
            char line[96];
            wsprintfA(line, "[rush] DW off (timeout) hits=%d\r\n",
                      static_cast<int>(g_drHits));
            OutputDebugStringA(line);
        }
        return;
    }
    if (InterlockedCompareExchange(&g_drReady, 1, 0) == 0)
        AddVectoredExceptionHandler(1, &CoordWriteVeh);

    g_drAddr[0] = actor + 0x1DC;   // x, primary
    g_drAddr[1] = actor + 0x1E0;   // y, primary
    g_drAddr[2] = actor + 0x1E4;   // x, second copy
    g_drAddr[3] = actor + 0x1E8;   // y, second copy
    for (int i = 0; i < 4; ++i) {
        g_drV0[i] = g_drLast[i] = *reinterpret_cast<const int*>(g_drAddr[i]);
    }
    g_drTick = now;
    InterlockedExchange(&g_drHits, 0);

    CONTEXT c;
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (!GetThreadContext(GetCurrentThread(), &c)) {
        OutputDebugStringA("[rush] DW GetThreadContext FAILED\r\n");
        InterlockedExchange(&g_drArmed, 0);
        return;
    }
    c.Dr0 = g_drAddr[0];
    c.Dr1 = g_drAddr[1];
    c.Dr2 = g_drAddr[2];
    c.Dr3 = g_drAddr[3];
    c.Dr6 = 0;
    c.Dr7 = kDr7;
    SetThreadContext(GetCurrentThread(), &c);
    {
        char line[144];
        wsprintfA(line, "[rush] DW arm a=%08X x=%d y=%d\r\n",
                  actor, g_drV0[0], g_drV0[1]);
        OutputDebugStringA(line);
    }
}

// ---------------------------------------------------------------------------
// 0x0068ACE0:  66 89 46 06   mov word ptr [esi+6], ax    (dedup AddItem)
//              66 8B 45 24   mov ax, word ptr [ebp+0x24]
extern "C" __declspec(naked) void PathAddFillCaveA(void) {
    __asm {
        pushfd
        pushad
        mov     eax, dword ptr [ebp + 4] ; caller's return address (AddItem frame)
        mov     g_srcCaller, eax
        push    esi                      ; element just filled (type/x/y are set)
        call    LungeSourceImpl
        add     esp, 4
        popad
        popfd
        mov     word ptr [esi + 6], ax   ; replay 0x68ACE0
        mov     ax, word ptr [ebp + 24h] ; replay 0x68ACE4
        push    0068ACE8h
        ret
    }
}

// 0x0068AD57:  66 8B 45 20   mov ax, word ptr [ebp+0x20]   (AddItemRaw)
//              66 89 46 06   mov word ptr [esi+6], ax
extern "C" __declspec(naked) void PathAddFillCaveB(void) {
    __asm {
        pushfd
        pushad
        mov     eax, dword ptr [ebp + 4]
        mov     g_srcCaller, eax
        push    esi
        call    LungeSourceImpl
        add     esp, 4
        popad
        popfd
        mov     ax, word ptr [ebp + 20h] ; replay 0x68AD57
        mov     word ptr [esi + 6], ax   ; replay 0x68AD5B
        push    0068AD5Fh
        ret
    }
}

// R111: independent of the probe switch -- this one changes behaviour, so it
// has its own key and its own byte verification.
void SetAssassinDashClamp(int mode) {
    g_dashClampOn = (mode == 0) ? 0 : 1;
    ClampSegElemReset();
    InterlockedExchange(&g_clampCalls, 0);
    InterlockedExchange(&s_clampHits, 0);
    InterlockedExchange(&s_srcCalls, 0);
    InterlockedExchange(&s_srcHits, 0);
    if (mode == 0) {
        OutputDebugStringA("[rush] CLAMP off\r\n");
        return;
    }

    // Both paths need the player object pointer; the R72 cave fills it and is
    // guarded by a byte check so the probe and the clamp can share it.
    if (*reinterpret_cast<unsigned char*>(0x009CB9A2) != 0xE9) {
        Memory::CodeCave(&RushActorSaveCave, 0x009CB9A2, 6);
        OutputDebugStringA("[rush] CLAMP actor cave armed @009CB9A2\r\n");
    }

    if (mode == 1) {
        // R116: element creation sites. Exactly 8 bytes each, both replayed
        // instruction by instruction, both ending on a clean boundary.
        static const unsigned char kFillA[8] = { 0x66, 0x89, 0x46, 0x06, 0x66, 0x8B, 0x45, 0x24 };
        static const unsigned char kFillB[8] = { 0x66, 0x8B, 0x45, 0x20, 0x66, 0x89, 0x46, 0x06 };
        char line[160];
        if (ProbeBytesMatch(0x0068ACE0, kFillA, 8)) {
            Memory::CodeCave(&PathAddFillCaveA, 0x0068ACE0, 3);
        } else {
            OutputDebugStringA("[rush] SRC site A mismatch, NOT installed\r\n");
        }
        if (ProbeBytesMatch(0x0068AD57, kFillB, 8)) {
            Memory::CodeCave(&PathAddFillCaveB, 0x0068AD57, 3);
        } else {
            OutputDebugStringA("[rush] SRC site B mismatch, NOT installed\r\n");
        }
        // R125: second line of defence at the real serialiser, so a trailing
        // segment that was created before the head is still clamped on the way
        // out.  Same 5-byte site R111-R115 used, different body.
        static const unsigned char kSegW[5] = { 0x8A, 0x07, 0x89, 0x4D, 0x08 };
        if (ProbeBytesMatch(0x0068A5F3, kSegW, 5)) {
            Memory::CodeCave(&SegWindowCave, 0x0068A5F3, 0);
        } else {
            OutputDebugStringA("[rush] SL site mismatch, NOT installed\r\n");
        }
        // R128: the encrypted-coordinate setter.  Earliest possible veto point
        // for the +-150 lunge -- everything downstream (element, packet,
        // +0x20) is already too late, because the walker has moved by then.
        static const unsigned char kEnc[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x10 };
        if (*reinterpret_cast<const unsigned char*>(0x005393B6) != 0xE9 &&
            ProbeBytesMatch(0x005393B6, kEnc, 6)) {
            Memory::CodeCave(&EncSetCave, 0x005393B6, 6);
            OutputDebugStringA("[rush] CW armed @5393B6\r\n");
        } else {
            OutputDebugStringA("[rush] CW site mismatch, NOT installed\r\n");
        }
        // R130: what AddItem is actually asked for.  Observation only.
        static const unsigned char kAddCall[5] = { 0xE8, 0xAB, 0xBB, 0x15, 0x00 };
        if (*reinterpret_cast<const unsigned char*>(0x0052EFD5) != 0xE9 &&
            ProbeBytesMatch(0x0052EFD5, kAddCall, 5)) {
            Memory::CodeCave(&AddItemArgCave, 0x0052EFD5, 5);
            OutputDebugStringA("[rush] AI armed @52EFD5\r\n");
        } else {
            OutputDebugStringA("[rush] AI site mismatch, NOT installed\r\n");
        }
        wsprintfA(line, "[rush] SRC armed mode=%d A=%02X B=%02X\r\n", mode,
                  *reinterpret_cast<const unsigned char*>(0x0068ACE0),
                  *reinterpret_cast<const unsigned char*>(0x0068AD57));
        OutputDebugStringA(line);
        return;
    }

    // mode 2: legacy serialiser clamp (R111-R115). Kept for comparison only --
    // it provably cannot stop the local walk, because the queue is encoded after
    // the movement already happened.
    static const unsigned char kSeg[5] = { 0x8A, 0x07, 0x89, 0x4D, 0x08 };
    if (!ProbeBytesMatch(0x0068A5F3, kSeg, 5)) {
        const unsigned char* b = reinterpret_cast<const unsigned char*>(0x0068A5F3);
        char line[128];
        wsprintfA(line, "[rush] S site mismatch %02X %02X %02X %02X %02X, clamp NOT installed\r\n",
                  b[0], b[1], b[2], b[3], b[4]);
        OutputDebugStringA(line);
        return;
    }
    Memory::CodeCave(&MoveSegClampCave, 0x0068A5F3, 0);
    {
        const unsigned int now = *reinterpret_cast<const unsigned char*>(0x0068A5F3);
        char line[128];
        wsprintfA(line, "[rush] S armed mode=%d site=%02X -> %08X\r\n",
                  mode, now, reinterpret_cast<unsigned int>(&MoveSegClampCave));
        OutputDebugStringA(line);
    }
}

void SetRushNoRush(int enable) {
    g_rushNoRush = enable ? 1 : 0;
}

void HookSelectCharMacFix(bool enable) {
    Memory::SetHook(enable, reinterpret_cast<void**>(&g_SendPacket), SendPacket_Hook);
}
