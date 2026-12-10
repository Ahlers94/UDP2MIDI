/*
 * main.c -- UDP2MIDI: UDP -> Windows MIDI Out bridge for Windows 95 / 98 / ME
 *
 * Receives raw MIDI bytes in UDP datagrams (unicast, broadcast or IPv4
 * multicast), runs them through a stateful MIDI parser and plays the result
 * on a winmm MIDI output port such as "MIDI Yoke 1".
 *
 * APIs used: Win32 at Windows 95 level, winmm (midiOut*, timeGetTime,
 * timeBeginPeriod) and Winsock 1.1 (wsock32.dll). Nothing else.
 *
 * Threads
 *   UI thread       window, settings, status display, opens/closes devices
 *   network thread  select() + recvfrom(), parser, pacing queue, MIDI output
 * Only the network thread touches the parser and the pacing queue, so no
 * locks are needed. The UI asks it for a panic / counter reset through flags.
 *
 * Win9x notes honoured here
 *   - CreateThread must get a non-NULL thread id pointer (Win95)
 *   - NO C RUNTIME IS USED. Only kernel32/user32/gdi32/winmm/wsock32 imports.
       That keeps the .exe free of msvcrt.dll (absent on retail Win95) and of
       any CRT start-up code that may contain CMOV (illegal on Pentium/K6).
       See the u_* helpers below and startup_nocrt.c.
 *   - InterlockedIncrement's return value is unreliable on Win95: never used
 *   - No InterlockedCompareExchange / InterlockedExchangeAdd (not on Win95)
 *   - MIDIHDR + SysEx buffers come from GlobalAlloc(GMEM_MOVEABLE|GMEM_SHARE),
 *     as the original Win32 mmsystem docs required for 16-bit MIDI drivers
 *   - Winsock 1.1 uses IP_ADD_MEMBERSHIP == 5 (Winsock 2 uses 12)
 */
#undef UNICODE
#undef _UNICODE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <winsock.h>
#include "midi_parser.h"

#ifdef _MSC_VER
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "wsock32.lib")
#endif

#define APP_NAME     "UDP2MIDI"
#define APP_CLASS    "Udp2MidiWindow"
#define DEFAULT_PORT 21928
#define MAX_PKT      1536      /* largest datagram accepted (Ethernet MTU)   */
#define QSLOTS       64        /* pacing queue depth, in packets              */
#define SX_SLOTS     4         /* SysEx output buffers that can be in flight  */
#define RX_BURST     256       /* max datagrams drained per wake-up           */
#define MAPPER_DATA  0xFFFFUL  /* combo item data meaning "MIDI Mapper"       */

/* Winsock 1.1 (wsock32.dll) multicast options. Defined locally so a Winsock 2
   header can never slip in the wrong value (12). */
#define WS1_IP_ADD_MEMBERSHIP 5
#define WS1_IP_DROP_MEMBERSHIP 6
typedef struct {
    struct in_addr imr_multiaddr;
    struct in_addr imr_interface;
} WS1_IP_MREQ;

/* Optional 8-byte packet header (see README):
   F4 55 seqHi seqLo ts3 ts2 ts1 ts0   (big-endian, ts in sender ms)
   0xF4 is an undefined MIDI status, so it never starts a valid raw stream. */
#define HDR_LEN    8
#define HDR_MAGIC0 0xF4
#define HDR_MAGIC1 0x55

enum {
    IDC_PORT = 101, IDC_MCAST, IDC_GROUP, IDC_DEVICE, IDC_MODE,
    IDC_JITTER, IDC_APPLY, IDC_PANIC, IDC_RESET, IDC_STATUS
};
#define HOTKEY_PANIC 1
#define TIMER_UI     1

/* ------------------------------------------------------------------ */
/* Settings and counters                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    int  port;
    int  mcastOn;
    char mcastGroup[32];
    char mcastIface[32];
    char devName[MAXPNAMELEN + 1];
    int  devIndex;            /* -1 = MIDI Mapper                         */
    int  paced;               /* 0 = immediate, 1 = paced                 */
    int  jitterMs;            /* header mode: playout delay               */
    int  paceGapMs;           /* min spacing between queued packets       */
    int  maxQueueMs;          /* never hold a packet longer than this     */
    int  headerMode;          /* 1 = auto-detect optional header          */
    int  sysExMax;            /* SysEx size cap, <= MP_SYSEX_MAX          */
} Settings;

typedef struct {             /* written by the network thread only,
                                except midiErrs (both threads)          */
    volatile LONG packets, bytes, truncated;
    volatile LONG seqLost, seqDropped;
    volatile LONG lateResync, catchUp, qFull, qDepth;
    volatile LONG midiErrs, lastMidiErr;
    volatile LONG lastSender;  /* IPv4, network byte order */
} Stats;

static Settings   g_set;
static Stats      g_st;
static MidiParser g_mp;

static HINSTANCE  g_hInst;
static HWND       g_hwnd, g_hStatus;
static HFONT      g_uiFont, g_monoFont;
static char       g_iniPath[MAX_PATH + 8];

static HMIDIOUT   g_hmo = NULL;
static SOCKET     g_sock = INVALID_SOCKET;
static int        g_mcastJoined = 0;
static WS1_IP_MREQ g_mcastReq;
static HANDLE     g_thread = NULL;
static int        g_wsaOk = 0;
static volatile LONG g_stop = 0, g_panicReq = 0, g_resetReq = 0;

static char       g_netMsg[128]  = "not started";
static char       g_midiMsg[128] = "not open";
static char       g_localIps[64] = "unknown";

/* ------------------------------------------------------------------ */
/* Tiny runtime helpers (this program links no C runtime)              */
/* ------------------------------------------------------------------ */

static unsigned u_strlen(const char *s)
{
    unsigned n = 0;
    while (s[n]) n++;
    return n;
}

/* Bounded copy, always NUL-terminates (cap >= 1). */
static void u_strlcpy(char *d, const char *s, unsigned cap)
{
    unsigned i = 0;
    if (!cap) return;
    while (i + 1 < cap && s[i]) { d[i] = s[i]; i++; }
    d[i] = 0;
}

static void u_strlcat(char *d, const char *s, unsigned cap)
{
    unsigned n = u_strlen(d);
    if (n + 1 < cap) u_strlcpy(d + n, s, cap - n);
}

static char *u_strrchr(const char *s, int c)
{
    const char *r = 0;
    for (;; s++) {
        if (*s == (char)c) r = s;
        if (!*s) break;
    }
    return (char *)r;
}

static int u_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static int u_atoi(const char *s)
{
    int neg = 0;
    long v = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { neg = 1; s++; } else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') {
        if (v < 100000000L) v = v * 10 + (*s - '0');   /* saturate, never overflow */
        s++;
    }
    return (int)(neg ? -v : v);
}

static void u_memcpy(void *d, const void *s, unsigned n)
{
    unsigned char *dp = (unsigned char *)d;
    const unsigned char *sp = (const unsigned char *)s;
    while (n--) *dp++ = *sp++;
}

static void u_memset(void *d, int c, unsigned n)
{
    unsigned char *dp = (unsigned char *)d;
    while (n--) *dp++ = (unsigned char)c;
}

/* ------------------------------------------------------------------ */
/* INI file (same name as the .exe, in the .exe's directory)           */
/* ------------------------------------------------------------------ */

static void make_ini_path(void)
{
    char *slash, *dot;
    GetModuleFileName(NULL, g_iniPath, MAX_PATH);
    g_iniPath[MAX_PATH - 1] = 0;
    slash = u_strrchr(g_iniPath, '\\');
    dot   = u_strrchr(g_iniPath, '.');
    if (dot && (!slash || dot > slash)) *dot = 0;
    u_strlcat(g_iniPath, ".ini", sizeof(g_iniPath));
}

/* GetPrivateProfileInt can't return negatives, so parse the string. */
static int ini_get_int(const char *sec, const char *key, int def)
{
    char b[32];
    GetPrivateProfileString(sec, key, "", b, sizeof(b), g_iniPath);
    return b[0] ? u_atoi(b) : def;
}

static void ini_put_int(const char *sec, const char *key, int v)
{
    char b[16];
    wsprintf(b, "%d", v);
    WritePrivateProfileString(sec, key, b, g_iniPath);
}

static void clamp_int(int *v, int lo, int hi)
{
    if (*v < lo) *v = lo;
    if (*v > hi) *v = hi;
}

static void settings_clamp(void)
{
    clamp_int(&g_set.port, 1, 65535);
    clamp_int(&g_set.devIndex, -1, 255);
    clamp_int(&g_set.jitterMs, 0, 200);
    clamp_int(&g_set.paceGapMs, 0, 50);
    if (g_set.maxQueueMs < g_set.jitterMs + 5)
        g_set.maxQueueMs = g_set.jitterMs + 5;
    clamp_int(&g_set.maxQueueMs, 5, 1000);
    clamp_int(&g_set.sysExMax, 16, MP_SYSEX_MAX);
}

static void settings_load(void)
{
    g_set.port    = ini_get_int("Network", "Port", DEFAULT_PORT);
    g_set.mcastOn = ini_get_int("Network", "Multicast", 0) ? 1 : 0;
    GetPrivateProfileString("Network", "MulticastGroup", "239.0.0.1",
        g_set.mcastGroup, sizeof(g_set.mcastGroup), g_iniPath);
    GetPrivateProfileString("Network", "MulticastInterface", "0.0.0.0",
        g_set.mcastIface, sizeof(g_set.mcastIface), g_iniPath);
    GetPrivateProfileString("MIDI", "OutDevice", "",
        g_set.devName, sizeof(g_set.devName), g_iniPath);
    g_set.devIndex   = ini_get_int("MIDI", "OutIndex", 0);
    g_set.paced      = ini_get_int("Timing", "Mode", 0) ? 1 : 0;
    g_set.jitterMs   = ini_get_int("Timing", "JitterMs", 5);
    g_set.paceGapMs  = ini_get_int("Timing", "PaceGapMs", 1);
    g_set.maxQueueMs = ini_get_int("Timing", "MaxQueueMs", 40);
    g_set.headerMode = ini_get_int("Parser", "HeaderMode", 1) ? 1 : 0;
    g_set.sysExMax   = ini_get_int("Parser", "SysExMax", MP_SYSEX_MAX);
    settings_clamp();
}

static void settings_save(void)
{
    ini_put_int("Network", "Port", g_set.port);
    ini_put_int("Network", "Multicast", g_set.mcastOn);
    WritePrivateProfileString("Network", "MulticastGroup", g_set.mcastGroup, g_iniPath);
    WritePrivateProfileString("Network", "MulticastInterface", g_set.mcastIface, g_iniPath);
    WritePrivateProfileString("MIDI", "OutDevice", g_set.devName, g_iniPath);
    ini_put_int("MIDI", "OutIndex", g_set.devIndex);
    ini_put_int("Timing", "Mode", g_set.paced);
    ini_put_int("Timing", "JitterMs", g_set.jitterMs);
    ini_put_int("Timing", "PaceGapMs", g_set.paceGapMs);
    ini_put_int("Timing", "MaxQueueMs", g_set.maxQueueMs);
    ini_put_int("Parser", "HeaderMode", g_set.headerMode);
    ini_put_int("Parser", "SysExMax", g_set.sysExMax);
    WritePrivateProfileString(NULL, NULL, NULL, g_iniPath);  /* flush Win9x INI cache */
}

/* ------------------------------------------------------------------ */
/* MIDI output                                                         */
/* ------------------------------------------------------------------ */

typedef struct {
    HGLOBAL   hHdr, hBuf;
    LPMIDIHDR hdr;
    LPSTR     buf;
    int       prepared;
} SxSlot;

static SxSlot g_sx[SX_SLOTS];
static int    g_sxNext = 0;
static int    g_sxOk = 0;        /* all SX_SLOTS allocated */

static void midi_err(MMRESULT r)
{
    InterlockedIncrement((LONG *)&g_st.midiErrs);
    g_st.lastMidiErr = (LONG)r;
}

static int sx_alloc(void)
{
    int i;
    for (i = 0; i < SX_SLOTS; i++) {
        g_sx[i].hHdr = GlobalAlloc(GMEM_MOVEABLE | GMEM_SHARE | GMEM_ZEROINIT, sizeof(MIDIHDR));
        g_sx[i].hBuf = GlobalAlloc(GMEM_MOVEABLE | GMEM_SHARE | GMEM_ZEROINIT, MP_SYSEX_MAX);
        if (!g_sx[i].hHdr || !g_sx[i].hBuf) return 0;
        g_sx[i].hdr = (LPMIDIHDR)GlobalLock(g_sx[i].hHdr);
        g_sx[i].buf = (LPSTR)GlobalLock(g_sx[i].hBuf);
        if (!g_sx[i].hdr || !g_sx[i].buf) return 0;
    }
    return 1;
}

static void sx_free(void)
{
    int i;
    for (i = 0; i < SX_SLOTS; i++) {
        if (g_sx[i].hHdr) { GlobalUnlock(g_sx[i].hHdr); GlobalFree(g_sx[i].hHdr); }
        if (g_sx[i].hBuf) { GlobalUnlock(g_sx[i].hBuf); GlobalFree(g_sx[i].hBuf); }
        u_memset(&g_sx[i], 0, sizeof(g_sx[i]));
    }
}

/* Unprepare a slot whose buffer the driver has finished with.
   Returns 1 if the slot is free for reuse. */
static int sx_reclaim(SxSlot *s)
{
    if (!s->prepared) return 1;
    if (!(s->hdr->dwFlags & MHDR_DONE)) return 0;
    if (g_hmo) midiOutUnprepareHeader(g_hmo, s->hdr, sizeof(MIDIHDR));
    s->prepared = 0;
    return 1;
}

static void midi_short(unsigned char s, unsigned char d1, unsigned char d2)
{
    DWORD msg;
    MMRESULT r;
    if (!g_hmo) return;
    msg = (DWORD)s | ((DWORD)d1 << 8) | ((DWORD)d2 << 16);
    r = midiOutShortMsg(g_hmo, msg);
    if (r == MIDIERR_NOTREADY) {          /* driver busy with SysEx: retry once */
        Sleep(1);
        r = midiOutShortMsg(g_hmo, msg);
    }
    if (r != MMSYSERR_NOERROR) midi_err(r);
}

/* Send one complete SysEx. Copies into a GlobalAlloc'd slot so the parser's
   buffer can be reused immediately. Waits up to 1 s for a free slot (only a
   real 31250-baud port is ever that slow); after that the SysEx is dropped. */
static void midi_long(const unsigned char *d, unsigned int len)
{
    SxSlot *s = NULL;
    DWORD t0;
    int i;
    MMRESULT r;

    if (!g_hmo || !g_sxOk || len == 0 || len > MP_SYSEX_MAX) return;

    t0 = timeGetTime();
    for (;;) {
        for (i = 0; i < SX_SLOTS; i++) {
            SxSlot *c = &g_sx[(g_sxNext + i) % SX_SLOTS];
            if (sx_reclaim(c)) {
                s = c;
                g_sxNext = (g_sxNext + i + 1) % SX_SLOTS;
                break;
            }
        }
        if (s || timeGetTime() - t0 > 1000) break;
        Sleep(1);
    }
    if (!s) { midi_err(MIDIERR_NOTREADY); return; }

    u_memcpy(s->buf, d, len);
    s->hdr->lpData          = s->buf;
    s->hdr->dwBufferLength  = len;
    s->hdr->dwBytesRecorded = len;
    s->hdr->dwUser          = 0;
    s->hdr->dwFlags         = 0;

    r = midiOutPrepareHeader(g_hmo, s->hdr, sizeof(MIDIHDR));
    if (r != MMSYSERR_NOERROR) { midi_err(r); return; }
    s->prepared = 1;

    r = midiOutLongMsg(g_hmo, s->hdr, sizeof(MIDIHDR));
    if (r != MMSYSERR_NOERROR) {
        midi_err(r);
        midiOutUnprepareHeader(g_hmo, s->hdr, sizeof(MIDIHDR));
        s->prepared = 0;
    }
}

static void do_panic(void)
{
    int ch;
    if (!g_hmo) return;
    for (ch = 0; ch < 16; ch++) {
        midi_short((unsigned char)(0xB0 | ch), 64, 0);   /* sustain pedal off */
        midi_short((unsigned char)(0xB0 | ch), 120, 0);  /* All Sound Off     */
        midi_short((unsigned char)(0xB0 | ch), 123, 0);  /* All Notes Off     */
    }
}

static void midi_close(void)
{
    int i;
    DWORD t0;
    if (!g_hmo) return;
    midiOutReset(g_hmo);                 /* note-offs + returns queued SysEx */
    for (i = 0; i < SX_SLOTS; i++) {
        if (!g_sx[i].prepared) continue;
        t0 = timeGetTime();
        while (!(g_sx[i].hdr->dwFlags & MHDR_DONE) && timeGetTime() - t0 < 500)
            Sleep(1);
        midiOutUnprepareHeader(g_hmo, g_sx[i].hdr, sizeof(MIDIHDR));
        g_sx[i].prepared = 0;
    }
    midiOutClose(g_hmo);
    g_hmo = NULL;
    u_strlcpy(g_midiMsg, "closed", sizeof(g_midiMsg));
}

static void midi_open(void)
{
    UINT id = (g_set.devIndex < 0) ? MIDI_MAPPER : (UINT)g_set.devIndex;
    MMRESULT r;
    char err[MAXERRORLENGTH];
    char t[64];

    midi_close();
    r = midiOutOpen(&g_hmo, id, 0, 0, CALLBACK_NULL);
    if (r != MMSYSERR_NOERROR) {
        g_hmo = NULL;
        midiOutGetErrorText(r, err, sizeof(err));
        u_strlcpy(t, err, 61);
        wsprintf(g_midiMsg, "OPEN FAILED: %s", t);
        return;
    }
    u_strlcpy(t, g_set.devName[0] ? g_set.devName : "device", 41);
    wsprintf(g_midiMsg, "%s (open)", t);
}

/* ------------------------------------------------------------------ */
/* Parser callbacks (network thread)                                   */
/* ------------------------------------------------------------------ */

static void on_short(void *u, unsigned char s, unsigned char d1, unsigned char d2, int n)
{
    (void)u; (void)n;
    midi_short(s, d1, d2);
}

static void on_sysex(void *u, const unsigned char *d, unsigned int len)
{
    (void)u;
    midi_long(d, len);
}

/* ------------------------------------------------------------------ */
/* Pacing / jitter queue (network thread only)                         */
/* ------------------------------------------------------------------ */

typedef struct {
    DWORD          due;
    unsigned short len;
    unsigned char  data[MAX_PKT];
} QSlot;

static QSlot g_q[QSLOTS];
static int   g_qHead, g_qCount;

static DWORD g_lastDue, g_lastClockDue, g_tsOffset, g_lastClockArr;
static int   g_haveLast, g_haveClockDue, g_anchored, g_haveClockArr;
static long  g_clockEma16;        /* mean clock interval, ms * 16 */
static int   g_clockSamples;
static int   g_haveSeq;
static unsigned short g_expSeq;

static void pacing_reset(void)
{
    g_qHead = g_qCount = 0;
    g_haveLast = g_haveClockDue = g_anchored = g_haveClockArr = 0;
    g_clockEma16 = 0;
    g_clockSamples = 0;
    g_haveSeq = 0;
    g_st.qDepth = 0;
}

static void q_pop_dispatch(void)
{
    QSlot *s = &g_q[g_qHead];
    mp_feed(&g_mp, s->data, s->len);
    g_qHead = (g_qHead + 1) % QSLOTS;
    g_qCount--;
}

static void q_dispatch(DWORD now, int all)
{
    while (g_qCount) {
        if (!all && (long)(g_q[g_qHead].due - now) > 0) break;
        q_pop_dispatch();
    }
    g_st.qDepth = g_qCount;
}

static void q_push(DWORD due, const unsigned char *p, int n, DWORD now)
{
    QSlot *s;
    if (g_qCount == 0 && (long)(due - now) <= 0) {   /* nothing waiting: play now */
        mp_feed(&g_mp, p, (unsigned)n);
        return;
    }
    if (g_qCount == QSLOTS) {                          /* full: flush the oldest */
        q_pop_dispatch();
        g_st.qFull++;
    }
    s = &g_q[(g_qHead + g_qCount) % QSLOTS];
    s->due = due;
    s->len = (unsigned short)n;
    u_memcpy(s->data, p, (size_t)n);
    g_qCount++;
    g_st.qDepth = g_qCount;
}

/* Sequence check for header packets. Returns 0 to drop a duplicate or a
   slightly-late reordered packet. A big backwards jump = sender restarted. */
static int seq_accept(unsigned short seq)
{
    unsigned short diff;
    if (!g_haveSeq) {
        g_haveSeq = 1;
        g_expSeq = (unsigned short)(seq + 1);
        return 1;
    }
    diff = (unsigned short)(seq - g_expSeq);
    if (diff < 0x8000) {                           /* expected or ahead */
        g_st.seqLost += diff;
        g_expSeq = (unsigned short)(seq + 1);
        return 1;
    }
    if ((unsigned short)(0 - diff) <= 64) {        /* up to 64 behind: dup/late */
        g_st.seqDropped++;
        return 0;
    }
    g_expSeq = (unsigned short)(seq + 1);          /* sender restart: resync */
    return 1;
}

/* Work out when a packet should be played (paced mode only). */
static DWORD pace_due(DWORD now, int hasHdr, DWORD ts, int clockOnly)
{
    DWORD due, lim;
    DWORD gap = (DWORD)g_set.paceGapMs;
    DWORD jit = (DWORD)g_set.jitterMs;

    if (hasHdr) {
        /* Sender timestamps: play at a constant offset from sender time,
           jitterMs behind the fastest packet seen so far. */
        if (!g_anchored) { g_tsOffset = now - ts; g_anchored = 1; }
        due = ts + g_tsOffset + jit;
        if ((long)(due - now) < 0) {
            /* later than the buffer allows: play now, re-anchor offset */
            g_tsOffset = now - ts;
            due = now;
            g_st.lateResync++;
        } else if ((long)(due - now) > (long)(jit + (DWORD)g_set.maxQueueMs)) {
            /* sender clock jumped forward / drifted: re-anchor */
            g_tsOffset = now - ts;
            due = now + jit;
            g_st.lateResync++;
        }
    } else {
        /* Raw bytes: only arrival time is known. Spread out back-to-back
           bursts; for single-clock packets use 3/4 of the measured mean
           clock interval so bunched clocks come out evenly again. */
        due = now;
        if (clockOnly) {
            if (g_haveClockArr) {
                DWORD dt = now - g_lastClockArr;
                if (dt < 250) {
                    if (g_clockSamples == 0) g_clockEma16 = (long)dt * 16;
                    else g_clockEma16 += ((long)dt * 16 - g_clockEma16) / 8;
                    if (g_clockSamples < 100) g_clockSamples++;
                } else {
                    g_clockSamples = 0;  /* stopped / tempo jump: relearn */
                }
            }
            g_lastClockArr = now;
            g_haveClockArr = 1;
            if (g_clockSamples >= 8 && g_haveClockDue) {
                DWORD cg = (DWORD)((g_clockEma16 * 3) / 64);
                if ((long)(due - (g_lastClockDue + cg)) < 0) due = g_lastClockDue + cg;
            }
        }
    }

    if (g_haveLast && (long)(due - (g_lastDue + gap)) < 0)
        due = g_lastDue + gap;

    lim = now + (DWORD)g_set.maxQueueMs;            /* bound total latency */
    if ((long)(due - lim) > 0) {
        due = lim;
        if (g_haveLast && (long)(due - g_lastDue) < 0) due = g_lastDue;
        g_st.catchUp++;
    }

    g_lastDue = due;
    g_haveLast = 1;
    if (clockOnly) { g_lastClockDue = due; g_haveClockDue = 1; }
    return due;
}

static void handle_packet(const unsigned char *p, int n, DWORD now)
{
    int hasHdr = 0;
    DWORD ts = 0;

    if (g_set.headerMode && n >= HDR_LEN && p[0] == HDR_MAGIC0 && p[1] == HDR_MAGIC1) {
        unsigned short seq = (unsigned short)((p[2] << 8) | p[3]);
        ts = ((DWORD)p[4] << 24) | ((DWORD)p[5] << 16) | ((DWORD)p[6] << 8) | (DWORD)p[7];
        p += HDR_LEN;
        n -= HDR_LEN;
        if (!seq_accept(seq)) return;
        hasHdr = 1;
    }
    if (n <= 0) return;

    if (!g_set.paced) {
        mp_feed(&g_mp, p, (unsigned)n);           /* immediate, lowest latency */
        return;
    }
    q_push(pace_due(now, hasHdr, ts, n == 1 && p[0] == 0xF8), p, n, now);
}

/* ------------------------------------------------------------------ */
/* Network thread                                                      */
/* ------------------------------------------------------------------ */

static void reset_counters(void)
{
    LONG sender = g_st.lastSender;
    u_memset((void *)&g_st, 0, sizeof(g_st));
    g_st.lastSender = sender;
    g_st.qDepth = g_qCount;
    mp_clear_stats(&g_mp);
}

static DWORD WINAPI worker_proc(LPVOID arg)
{
    static unsigned char buf[MAX_PKT];
    struct sockaddr_in from;
    int fromLen, len, n, r;
    fd_set rf;
    struct timeval tv;
    DWORD now;
    long wait;

    (void)arg;
    while (!g_stop) {
        if (InterlockedExchange((LONG *)&g_resetReq, 0)) reset_counters();
        if (InterlockedExchange((LONG *)&g_panicReq, 0)) do_panic();

        now = timeGetTime();
        q_dispatch(now, 0);

        wait = 50;                                 /* ms: also stop-flag latency */
        if (g_qCount) {
            long d = (long)(g_q[g_qHead].due - now);
            if (d < wait) wait = (d < 0) ? 0 : d;
        }
        FD_ZERO(&rf);
        FD_SET(g_sock, &rf);
        tv.tv_sec  = 0;
        tv.tv_usec = wait * 1000L;
        r = select(0, &rf, NULL, NULL, &tv);
        if (r == SOCKET_ERROR) { Sleep(10); continue; }
        if (r == 0) continue;

        for (n = 0; n < RX_BURST && !g_stop; n++) {
            fromLen = sizeof(from);
            len = recvfrom(g_sock, (char *)buf, sizeof(buf), 0,
                           (struct sockaddr *)&from, &fromLen);
            if (len == SOCKET_ERROR) {
                int e = WSAGetLastError();
                if (e == WSAEMSGSIZE) { g_st.truncated++; continue; }  /* oversize: skip */
                if (e != WSAEWOULDBLOCK) Sleep(1);
                break;
            }
            g_st.packets++;
            g_st.bytes += len;
            g_st.lastSender = (LONG)from.sin_addr.s_addr;
            handle_packet(buf, len, timeGetTime());
        }
    }
    q_dispatch(0, 1);          /* play anything still queued (e.g. note-offs) */
    return 0;
}

static void get_local_ips(void)
{
    char host[128];
    struct hostent *he;
    struct in_addr a;
    int i;

    g_localIps[0] = 0;
    if (gethostname(host, sizeof(host)) == 0 && (he = gethostbyname(host)) != NULL) {
        for (i = 0; he->h_addr_list[i] && i < 3; i++) {
            u_memcpy(&a, he->h_addr_list[i], 4);
            if (i) u_strlcat(g_localIps, ", ", sizeof(g_localIps));
            u_strlcat(g_localIps, inet_ntoa(a), sizeof(g_localIps));
        }
    }
    if (!g_localIps[0]) u_strlcpy(g_localIps, "unknown", sizeof(g_localIps));
}

static void net_close(void)
{
    if (g_sock != INVALID_SOCKET) {
        if (g_mcastJoined) {
            setsockopt(g_sock, IPPROTO_IP, WS1_IP_DROP_MEMBERSHIP,
                       (char *)&g_mcastReq, sizeof(g_mcastReq));
            g_mcastJoined = 0;
        }
        closesocket(g_sock);
        g_sock = INVALID_SOCKET;
    }
}

static int net_open(void)
{
    struct sockaddr_in sa;
    int one = 1, rcv = 65536;
    u_long nb = 1;
    char t[24];

    if (!g_wsaOk) { u_strlcpy(g_netMsg, "Winsock 1.1 not available", sizeof(g_netMsg)); return 0; }
    get_local_ips();

    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_sock == INVALID_SOCKET) {
        wsprintf(g_netMsg, "socket() failed, error %d", WSAGetLastError());
        return 0;
    }
    setsockopt(g_sock, SOL_SOCKET, SO_REUSEADDR, (char *)&one, sizeof(one));
    setsockopt(g_sock, SOL_SOCKET, SO_RCVBUF, (char *)&rcv, sizeof(rcv));

    u_memset(&sa, 0, sizeof(sa));
    sa.sin_family      = AF_INET;
    sa.sin_port        = htons((u_short)g_set.port);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);   /* unicast + broadcast */
    if (bind(g_sock, (struct sockaddr *)&sa, sizeof(sa)) == SOCKET_ERROR) {
        wsprintf(g_netMsg, "bind() to port %d failed, error %d", g_set.port, WSAGetLastError());
        net_close();
        return 0;
    }

    u_strlcpy(g_netMsg, "OK, unicast + broadcast", sizeof(g_netMsg));
    if (g_set.mcastOn) {
        unsigned long grp = inet_addr(g_set.mcastGroup);
        unsigned long ifc = inet_addr(g_set.mcastIface);
        if (grp == INADDR_NONE || (ntohl(grp) & 0xF0000000UL) != 0xE0000000UL) {
            u_strlcpy(t, g_set.mcastGroup, 21);
            wsprintf(g_netMsg, "OK, but '%s' is not a multicast IP", t);
        } else {
            if (ifc == INADDR_NONE) ifc = htonl(INADDR_ANY);
            u_memset(&g_mcastReq, 0, sizeof(g_mcastReq));
            g_mcastReq.imr_multiaddr.s_addr = grp;
            g_mcastReq.imr_interface.s_addr = ifc;
            if (setsockopt(g_sock, IPPROTO_IP, WS1_IP_ADD_MEMBERSHIP,
                           (char *)&g_mcastReq, sizeof(g_mcastReq)) == SOCKET_ERROR)
                wsprintf(g_netMsg, "OK, but multicast join failed (err %d)", WSAGetLastError());
            else {
                g_mcastJoined = 1;
                u_strlcpy(t, g_set.mcastGroup, 21);
                wsprintf(g_netMsg, "OK, + multicast %s", t);
            }
        }
    }

    ioctlsocket(g_sock, FIONBIO, &nb);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Start / stop the whole bridge (UI thread)                           */
/* ------------------------------------------------------------------ */

static void bridge_stop(void)
{
    if (g_thread) {
        g_stop = 1;
        if (WaitForSingleObject(g_thread, 5000) == WAIT_TIMEOUT)
            TerminateThread(g_thread, 1);   /* last resort: worker wedged in a driver */
        CloseHandle(g_thread);
        g_thread = NULL;
    }
    net_close();
    midi_close();
}

static void bridge_start(void)
{
    DWORD tid;      /* Win95 requires a valid thread-id pointer */

    bridge_stop();
    mp_reset(&g_mp);
    mp_set_sysex_limit(&g_mp, (unsigned)g_set.sysExMax);
    pacing_reset();

    midi_open();             /* opened even if the network fails, so Panic works */
    if (!net_open()) return;

    g_stop = 0;
    g_thread = CreateThread(NULL, 0, worker_proc, NULL, 0, &tid);
    if (!g_thread) {
        u_strlcpy(g_netMsg, "could not start network thread", sizeof(g_netMsg));
        net_close();
        return;
    }
    SetThreadPriority(g_thread, THREAD_PRIORITY_HIGHEST);
}

static void request_panic(void)
{
    if (g_thread) InterlockedExchange((LONG *)&g_panicReq, 1);
    else          do_panic();
}

static void request_reset(void)
{
    if (g_thread) InterlockedExchange((LONG *)&g_resetReq, 1);
    else          reset_counters();
}

/* ------------------------------------------------------------------ */
/* UI                                                                  */
/* ------------------------------------------------------------------ */

static HWND add_ctl(DWORD ex, const char *cls, const char *text, DWORD style,
                    int x, int y, int w, int h, int id, HFONT font)
{
    HWND c = CreateWindowEx(ex, cls, text, WS_CHILD | WS_VISIBLE | style,
                            x, y, w, h, g_hwnd, (HMENU)(DWORD)id, g_hInst, NULL);
    if (c) SendMessage(c, WM_SETFONT, (WPARAM)font, FALSE);
    return c;
}

static void build_ui(void)
{
    HWND h;

    g_uiFont = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    g_monoFont = CreateFont(-12, 0, 0, 0, FW_NORMAL, 0, 0, 0, ANSI_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                            FIXED_PITCH | FF_MODERN, "Courier New");
    if (!g_monoFont) g_monoFont = (HFONT)GetStockObject(ANSI_FIXED_FONT);

    add_ctl(0, "STATIC", "UDP port:", SS_LEFT, 10, 14, 70, 16, -1, g_uiFont);
    add_ctl(WS_EX_CLIENTEDGE, "EDIT", "", WS_TABSTOP | ES_NUMBER | ES_AUTOHSCROLL,
            85, 10, 60, 22, IDC_PORT, g_uiFont);
    add_ctl(0, "BUTTON", "Join multicast:", WS_TABSTOP | BS_AUTOCHECKBOX,
            165, 10, 110, 22, IDC_MCAST, g_uiFont);
    add_ctl(WS_EX_CLIENTEDGE, "EDIT", "", WS_TABSTOP | ES_AUTOHSCROLL,
            280, 10, 140, 22, IDC_GROUP, g_uiFont);

    add_ctl(0, "STATIC", "MIDI out:", SS_LEFT, 10, 44, 70, 16, -1, g_uiFont);
    /* On Win9x the combo height includes the drop-down list */
    add_ctl(0, "COMBOBOX", "", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST,
            85, 40, 335, 240, IDC_DEVICE, g_uiFont);

    add_ctl(0, "STATIC", "Timing:", SS_LEFT, 10, 74, 70, 16, -1, g_uiFont);
    h = add_ctl(0, "COMBOBOX", "", WS_TABSTOP | CBS_DROPDOWNLIST,
                85, 70, 180, 100, IDC_MODE, g_uiFont);
    SendMessage(h, CB_ADDSTRING, 0, (LPARAM)"Immediate (low latency)");
    SendMessage(h, CB_ADDSTRING, 0, (LPARAM)"Paced (jitter queue)");
    add_ctl(0, "STATIC", "Jitter ms:", SS_LEFT, 285, 74, 60, 16, -1, g_uiFont);
    add_ctl(WS_EX_CLIENTEDGE, "EDIT", "", WS_TABSTOP | ES_NUMBER,
            350, 70, 70, 22, IDC_JITTER, g_uiFont);

    add_ctl(0, "BUTTON", "&Apply / Restart", WS_TABSTOP | BS_PUSHBUTTON,
            10, 102, 130, 26, IDC_APPLY, g_uiFont);
    add_ctl(0, "BUTTON", "&Panic (Ctrl+Alt+P)", WS_TABSTOP | BS_PUSHBUTTON,
            150, 102, 150, 26, IDC_PANIC, g_uiFont);
    add_ctl(0, "BUTTON", "&Reset counters", WS_TABSTOP | BS_PUSHBUTTON,
            310, 102, 110, 26, IDC_RESET, g_uiFont);

    g_hStatus = add_ctl(WS_EX_STATICEDGE, "STATIC", "", SS_LEFT | SS_NOPREFIX,
                        10, 138, 410, 196, IDC_STATUS, g_monoFont);
}

static void fill_devices(void)
{
    HWND cb = GetDlgItem(g_hwnd, IDC_DEVICE);
    UINT n = midiOutGetNumDevs(), i;
    MIDIOUTCAPS caps;
    char line[MAXPNAMELEN + 16];
    int idx, sel = -1, byIndex = -1, mapperIdx;

    SendMessage(cb, CB_RESETCONTENT, 0, 0);
    for (i = 0; i < n; i++) {
        if (midiOutGetDevCaps(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) continue;
        wsprintf(line, "%u: %s", i, caps.szPname);
        idx = (int)SendMessage(cb, CB_ADDSTRING, 0, (LPARAM)line);
        SendMessage(cb, CB_SETITEMDATA, idx, (LPARAM)i);
        /* name wins over index: Yoke indices shift when ports are added */
        if (sel < 0 && g_set.devName[0] && !lstrcmpi(caps.szPname, g_set.devName)) sel = idx;
        if ((int)i == g_set.devIndex) byIndex = idx;
    }
    mapperIdx = (int)SendMessage(cb, CB_ADDSTRING, 0, (LPARAM)"MIDI Mapper");
    SendMessage(cb, CB_SETITEMDATA, mapperIdx, (LPARAM)MAPPER_DATA);

    if (sel < 0 && !lstrcmpi(g_set.devName, "MIDI Mapper")) sel = mapperIdx;
    if (sel < 0 && g_set.devIndex < 0) sel = mapperIdx;
    if (sel < 0) sel = byIndex;
    if (sel < 0) sel = 0;
    SendMessage(cb, CB_SETCURSEL, sel, 0);
}

static void settings_to_ui(void)
{
    SetDlgItemInt(g_hwnd, IDC_PORT, (UINT)g_set.port, FALSE);
    CheckDlgButton(g_hwnd, IDC_MCAST, g_set.mcastOn ? BST_CHECKED : BST_UNCHECKED);
    SetDlgItemText(g_hwnd, IDC_GROUP, g_set.mcastGroup);
    EnableWindow(GetDlgItem(g_hwnd, IDC_GROUP), g_set.mcastOn);
    fill_devices();
    SendDlgItemMessage(g_hwnd, IDC_MODE, CB_SETCURSEL, g_set.paced ? 1 : 0, 0);
    SetDlgItemInt(g_hwnd, IDC_JITTER, (UINT)g_set.jitterMs, FALSE);
}

static void settings_from_ui(void)
{
    BOOL ok;
    UINT v;
    LRESULT sel;
    DWORD data;
    MIDIOUTCAPS caps;

    v = GetDlgItemInt(g_hwnd, IDC_PORT, &ok, FALSE);
    if (ok && v > 0 && v < 65536) g_set.port = (int)v;
    g_set.mcastOn = (IsDlgButtonChecked(g_hwnd, IDC_MCAST) == BST_CHECKED);
    GetDlgItemText(g_hwnd, IDC_GROUP, g_set.mcastGroup, sizeof(g_set.mcastGroup));

    sel = SendDlgItemMessage(g_hwnd, IDC_DEVICE, CB_GETCURSEL, 0, 0);
    if (sel != CB_ERR) {
        data = (DWORD)SendDlgItemMessage(g_hwnd, IDC_DEVICE, CB_GETITEMDATA, (WPARAM)sel, 0);
        if (data == MAPPER_DATA) {
            g_set.devIndex = -1;
            u_strlcpy(g_set.devName, "MIDI Mapper", sizeof(g_set.devName));
        } else {
            g_set.devIndex = (int)data;
            if (midiOutGetDevCaps((UINT)data, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
                lstrcpyn(g_set.devName, caps.szPname, sizeof(g_set.devName));
        }
    }
    g_set.paced = (SendDlgItemMessage(g_hwnd, IDC_MODE, CB_GETCURSEL, 0, 0) == 1);
    v = GetDlgItemInt(g_hwnd, IDC_JITTER, &ok, FALSE);
    if (ok) g_set.jitterMs = (int)v;
    settings_clamp();
    settings_to_ui();   /* show clamped values */
}

static void update_status(void)
{
    static char prev[1200];
    char s[1200], e[MAXERRORLENGTH], e2[40], *p = s;
    struct in_addr a;
    const MpStats *m = &g_mp.st;

    p += wsprintf(p, "Listen : UDP %d, all interfaces\r\n", g_set.port);
    p += wsprintf(p, "This PC: %s\r\n", g_localIps);
    p += wsprintf(p, "Net    : %s\r\n", g_netMsg);
    a.s_addr = (unsigned long)g_st.lastSender;
    p += wsprintf(p, "Sender : %s\r\n", g_st.lastSender ? inet_ntoa(a) : "(none yet)");
    p += wsprintf(p, "MIDI   : %s\r\n", g_midiMsg);
    if (g_set.paced)
        p += wsprintf(p, "Mode   : Paced, jitter %d ms, queued %ld\r\n",
                     g_set.jitterMs, (long)g_st.qDepth);
    else
        p += wsprintf(p, "Mode   : Immediate (low latency)\r\n");
    p += wsprintf(p, "Packets: %lu  bytes %lu  oversize %lu\r\n",
                 (unsigned long)g_st.packets, (unsigned long)g_st.bytes,
                 (unsigned long)g_st.truncated);
    p += wsprintf(p, "Seq hdr: lost %lu  late/dup %lu\r\n",
                 (unsigned long)g_st.seqLost, (unsigned long)g_st.seqDropped);
    p += wsprintf(p, "Msgs   : short %lu  clock %lu  rt %lu  sysex %lu\r\n",
                 m->shortMsgs, m->clocks, m->realtime, m->sysex);
    p += wsprintf(p, "Dropped: bytes %lu  partial %lu  sxOvf %lu  sxAbort %lu\r\n",
                 m->droppedBytes, m->incomplete, m->sysexOverflow, m->sysexAborted);
    p += wsprintf(p, "Pacing : late %lu  catch-up %lu  q-full %lu\r\n",
                 (unsigned long)g_st.lateResync, (unsigned long)g_st.catchUp,
                 (unsigned long)g_st.qFull);
    if (g_st.midiErrs) midiOutGetErrorText((MMRESULT)g_st.lastMidiErr, e, sizeof(e));
    else               u_strlcpy(e, "none", sizeof(e));
    u_strlcpy(e2, e, 37);
    wsprintf(p, "MIDI errors: %lu (last: %s)", (unsigned long)g_st.midiErrs, e2);

    if (u_strcmp(s, prev)) {             /* avoid flicker */
        SetWindowText(g_hStatus, s);
        u_strlcpy(prev, s, sizeof(prev));
    }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_CREATE:
        g_hwnd = hwnd;
        build_ui();
        settings_to_ui();
        bridge_start();
        SetTimer(hwnd, TIMER_UI, 250, NULL);
        RegisterHotKey(hwnd, HOTKEY_PANIC, MOD_CONTROL | MOD_ALT, 'P');  /* global */
        update_status();
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDOK:                      /* Enter key */
        case IDC_APPLY:
            bridge_stop();              /* worker reads g_set live: stop it first */
            settings_from_ui();
            settings_save();
            bridge_start();
            update_status();
            return 0;
        case IDC_PANIC:
            request_panic();
            return 0;
        case IDC_RESET:
            request_reset();
            return 0;
        case IDC_MCAST:
            EnableWindow(GetDlgItem(hwnd, IDC_GROUP),
                         IsDlgButtonChecked(hwnd, IDC_MCAST) == BST_CHECKED);
            return 0;
        case IDCANCEL:                  /* Esc: don't close */
            return 0;
        }
        break;

    case WM_HOTKEY:
        if (wParam == HOTKEY_PANIC) request_panic();
        return 0;

    case WM_TIMER:
        update_status();
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, TIMER_UI);
        UnregisterHotKey(hwnd, HOTKEY_PANIC);
        bridge_stop();
        settings_save();                /* the applied settings */
        if (g_monoFont && g_monoFont != (HFONT)GetStockObject(ANSI_FIXED_FONT))
            DeleteObject(g_monoFont);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR cmdLine, int nShow)
{
    WNDCLASS wc;
    MSG msg;
    WSADATA wsa;
    RECT rc;
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    HWND hwnd;
    HANDLE hMutex;

    (void)hPrev; (void)cmdLine;
    g_hInst = hInst;

    /* One copy only: two would fight over the port, the .ini and the MIDI port. */
    hMutex = CreateMutex(NULL, FALSE, "UDP2MIDI_single_instance");
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindow(APP_CLASS, NULL);
        if (other) {
            ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
        }
        CloseHandle(hMutex);
        return 0;
    }

    make_ini_path();
    settings_load();

    if (WSAStartup(MAKEWORD(1, 1), &wsa) == 0) g_wsaOk = 1;
    timeBeginPeriod(1);                /* 1 ms timeGetTime / Sleep / select */
    mp_init(&g_mp, (unsigned)g_set.sysExMax, on_short, on_sysex, NULL);
    g_sxOk = sx_alloc();
    if (!g_sxOk) {
        sx_free();
        MessageBox(NULL, "Could not allocate SysEx buffers; SysEx output disabled.",
                   APP_NAME, MB_ICONWARNING);
    }

    u_memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.hIcon         = LoadIcon(NULL, IDI_APPLICATION);
    wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = APP_CLASS;
    if (!RegisterClass(&wc)) return 1;

    rc.left = 0; rc.top = 0; rc.right = 430; rc.bottom = 344;
    AdjustWindowRect(&rc, style, FALSE);
    hwnd = CreateWindow(APP_CLASS, APP_NAME " - UDP to MIDI bridge", style,
                        CW_USEDEFAULT, CW_USEDEFAULT,
                        rc.right - rc.left, rc.bottom - rc.top,
                        NULL, NULL, hInst, NULL);
    if (!hwnd) return 1;
    ShowWindow(hwnd, nShow);
    UpdateWindow(hwnd);

    while (GetMessage(&msg, NULL, 0, 0) > 0) {
        if (!IsDialogMessage(hwnd, &msg)) {      /* Tab between controls */
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
    }

    sx_free();
    timeEndPeriod(1);
    if (g_wsaOk) WSACleanup();
    if (hMutex) CloseHandle(hMutex);
    return (int)msg.wParam;
}
