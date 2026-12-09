#include "stdafx.h"
#include "SelectCharMacFix.h"

#include <cctype>
#include <cstring>
#include <intrin.h>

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
        // Bounded opcode sample so an unexpected opcode can still be discovered.
        if (opcode != 0x29 && InterlockedIncrement(&s_rushSamples) <= 40) {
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
extern "C" __declspec(naked) void RushActorSaveCave(void) {
    __asm {
        pushfd
        inc  g_rushCaveTicks          ; R71: self-evidence - cave actually ran
        mov  g_rushActorThis, edi     ; edi = this @0x9cb9a0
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
    if (g_rushProbe == 0) return;
    InterlockedIncrement(&g_nodeWTicks);
    ProbeNodeWords("N1", node, queue, 0);
}

extern "C" void MoveNode2Probe(const void* node, int decoded, const void* queue) {
    if (g_rushProbe == 0) return;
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

extern "C" void ClampSegElemImpl(const void* elem) {
    if (elem == 0) return;
    unsigned char* e = const_cast<unsigned char*>(static_cast<const unsigned char*>(elem));
    const long n = InterlockedIncrement(&g_clampCalls);
    const int type = e[0];
    int x = *reinterpret_cast<const short*>(e + 2);
    int y = *reinterpret_cast<const short*>(e + 4);
    const int dx = s_havePrev ? (x - s_prevX) : 0;
    const int dy = s_havePrev ? (y - s_prevY) : 0;

    // R111a: the first capture produced ZERO 'ELEM' lines even though the loop
    // at 0x68a9b6 is entered on every element, so the previous version only
    // logging type==3 could not tell "cave not armed" from "type 3 never
    // reaches this loop". Log the first 300 elements unconditionally, then a
    // heartbeat, so the next capture answers it outright.
    if (n <= 600) {
        char line[160];
        wsprintfA(line, "[rush] S n=%d t=%d x=%d y=%d dx=%d dy=%d a=%02X c=%d w=%d m=%d%s\r\n",
                  static_cast<int>(n), type, x, y, dx, dy,
                  static_cast<int>(e[0x0A]),
                  static_cast<int>(*reinterpret_cast<const short*>(e + 0x0C)),
                  static_cast<int>(*reinterpret_cast<const short*>(e + 0x10)),
                  static_cast<int>(g_dashClampOn),
                  (s_havePrev && type == 3) ? " T3" : "");
        OutputDebugStringA(line);
    } else if ((n % 400) == 0) {
        char line[96];
        wsprintfA(line, "[rush] S alive n=%d hits=%d\r\n",
                  static_cast<int>(n), static_cast<int>(s_clampHits));
        OutputDebugStringA(line);
    }

    if (s_havePrev && type == 3) {
        // A forward lunge: horizontal, bounded, essentially flat. 法师传送 and
        // friends use the same element type, so the window is deliberately
        // narrow and every non-matching case is logged for review.
        const bool lunge = (dx >= 100 && dx <= 220 && dy >= -4 && dy <= 4);
        if (lunge && g_dashClampOn) {
            *reinterpret_cast<short*>(e + 2) = static_cast<short>(s_prevX);
            *reinterpret_cast<short*>(e + 4) = static_cast<short>(s_prevY);
            x = s_prevX;
            y = s_prevY;
            InterlockedIncrement(&s_clampHits);
        }
    }
    s_prevX = x;
    s_prevY = y;
    s_havePrev = 1;
}

extern "C" void ClampSegElemReset(void) {
    s_havePrev = 0;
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
        Memory::CodeCave(&RushActorSaveCave, 0x009CB9A2, 6);   // R72: real send func 0x9cb992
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

static void __fastcall SendPacket_Hook(void* pThis, void* edx, COutPacket* packet) {
    // _ReturnAddress is the site inside the trampoline-caller that invoked
    // SendPacket; that call site identifies which code path built this move.
    ProbeRushPacket(packet, static_cast<unsigned int>(reinterpret_cast<size_t>(_ReturnAddress())));
    RewriteSelectCharMacList(packet);
    g_SendPacket(pThis, edx, packet);
}
}

void SetRushProbe(bool enable) {
    RushProbeSetImpl(enable);
}

// R111: independent of the probe switch -- this one changes behaviour, so it
// has its own key and its own byte verification.
void SetAssassinDashClamp(int mode) {
    g_dashClampOn = (mode == 0) ? 0 : 1;
    ClampSegElemReset();
    InterlockedExchange(&g_clampCalls, 0);
    InterlockedExchange(&s_clampHits, 0);
    static const unsigned char kSeg[5] = { 0x8A, 0x07, 0x89, 0x4D, 0x08 };
    if (!ProbeBytesMatch(0x0068A5F3, kSeg, 5)) {
        const unsigned char* b = reinterpret_cast<const unsigned char*>(0x0068A5F3);
        char line[128];
        wsprintfA(line, "[rush] S site mismatch %02X %02X %02X %02X %02X, clamp NOT installed\r\n",
                  b[0], b[1], b[2], b[3], b[4]);
        OutputDebugStringA(line);
        return;
    }
    // Exactly 5 bytes of original code, so the 5-byte jmp replaces them one for
    // one and the resume point 0x68a5f8 is left untouched.
    Memory::CodeCave(&MoveSegClampCave, 0x0068A5F3, 0);
    {
        // Read the site back: 0xE9 means the jmp really landed. Without this the
        // capture cannot distinguish "not armed" from "armed but never reached".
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
