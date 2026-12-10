/*
 * midi_parser.c -- see midi_parser.h
 */
#include "midi_parser.h"

/* Number of data bytes after a status byte, or 0xFF for undefined statuses. */
static unsigned char mp_data_len(unsigned char s)
{
    switch (s & 0xF0) {
    case 0x80: case 0x90: case 0xA0: case 0xB0: case 0xE0:
        return 2;                       /* note off/on, poly AT, CC, bend */
    case 0xC0: case 0xD0:
        return 1;                       /* program change, channel AT     */
    }
    switch (s) {
    case 0xF1: return 1;                /* MTC quarter frame              */
    case 0xF2: return 2;                /* song position pointer          */
    case 0xF3: return 1;                /* song select                    */
    case 0xF6: return 0;                /* tune request                   */
    }
    return 0xFF;                        /* F4, F5: undefined              */
}

/* A new status byte arrived: throw away whatever was half-built. */
static void mp_abandon(MidiParser *p)
{
    if (p->have) {
        p->st.incomplete++;
        p->st.droppedBytes += p->have;
        p->have = 0;
    }
    if (p->inSysEx) {
        p->st.sysexAborted++;
        p->st.droppedBytes += p->sysExLen;
        p->inSysEx = 0;
        p->sysExLen = 0;
        p->sysExOverflow = 0;
    }
}

void mp_set_sysex_limit(MidiParser *p, unsigned int limit)
{
    if (limit < 16) limit = 16;
    if (limit > MP_SYSEX_MAX) limit = MP_SYSEX_MAX;
    p->sysExLimit = limit;
}

void mp_init(MidiParser *p, unsigned int sysExLimit,
             MpShortFn onShort, MpSysExFn onSysEx, void *user)
{
    /* No memset: the 8 KB SysEx buffer needs no clearing and this file
       uses no C library at all. */
    p->onShort = onShort;
    p->onSysEx = onSysEx;
    p->user    = user;
    p->data[0] = p->data[1] = 0;
    mp_reset(p);
    mp_clear_stats(p);
    mp_set_sysex_limit(p, sysExLimit);
}

void mp_reset(MidiParser *p)
{
    p->status = 0;
    p->need = 0;
    p->have = 0;
    p->inSysEx = 0;
    p->sysExLen = 0;
    p->sysExOverflow = 0;
}

void mp_clear_stats(MidiParser *p)
{
    p->st.shortMsgs = 0;
    p->st.clocks = 0;
    p->st.realtime = 0;
    p->st.sysex = 0;
    p->st.droppedBytes = 0;
    p->st.incomplete = 0;
    p->st.sysexOverflow = 0;
    p->st.sysexAborted = 0;
}

void mp_byte(MidiParser *p, unsigned char b)
{
    unsigned char n;

    /* ---- System Real-Time: pass straight through, touch no state ---- */
    if (b >= 0xF8) {
        if (b == 0xF9 || b == 0xFD) {   /* undefined: receivers ignore */
            p->st.droppedBytes++;
            return;
        }
        if (b == 0xF8) p->st.clocks++;
        else           p->st.realtime++;
        if (p->onShort) p->onShort(p->user, b, 0, 0, 1);
        return;
    }

    /* ---- SysEx start ---- */
    if (b == 0xF0) {
        mp_abandon(p);                  /* unterminated SysEx / partial msg */
        p->status = 0;                  /* clears Running Status            */
        p->inSysEx = 1;
        p->sysExOverflow = 0;
        p->sysExLen = 0;
        p->sysEx[p->sysExLen++] = 0xF0;
        return;
    }

    /* ---- SysEx end (EOX) ---- */
    if (b == 0xF7) {
        if (p->inSysEx) {
            if (p->sysExOverflow) {
                p->st.droppedBytes += p->sysExLen + 1;
            } else {
                p->sysEx[p->sysExLen++] = 0xF7;         /* room was reserved */
                p->st.sysex++;
                if (p->onSysEx) p->onSysEx(p->user, p->sysEx, p->sysExLen);
            }
            p->inSysEx = 0;
            p->sysExLen = 0;
            p->sysExOverflow = 0;
        } else {
            mp_abandon(p);
            p->st.droppedBytes++;        /* stray EOX */
        }
        p->status = 0;
        return;
    }

    /* ---- Other status bytes: channel 0x80-0xEF, system common 0xF1-0xF6 ---- */
    if (b & 0x80) {
        mp_abandon(p);
        n = mp_data_len(b);
        if (n == 0xFF) {                 /* F4 / F5 undefined */
            p->status = 0;
            p->st.droppedBytes++;
            return;
        }
        if (n == 0) {                    /* F6 tune request: complete now */
            p->status = 0;
            p->st.shortMsgs++;
            if (p->onShort) p->onShort(p->user, b, 0, 0, 1);
            return;
        }
        p->status = b;                   /* F1-F3 also replace (clear) running status */
        p->need = n;
        p->have = 0;
        return;
    }

    /* ---- Data byte ---- */
    if (p->inSysEx) {
        if (p->sysExOverflow) {
            p->st.droppedBytes++;
        } else if (p->sysExLen < p->sysExLimit - 1) {   /* keep 1 byte for F7 */
            p->sysEx[p->sysExLen++] = b;
        } else {
            p->sysExOverflow = 1;
            p->st.sysexOverflow++;
            p->st.droppedBytes++;
        }
        return;
    }

    if (!p->status) {                    /* data with no status to apply */
        p->st.droppedBytes++;
        return;
    }

    p->data[p->have++] = b;
    if (p->have >= p->need) {
        p->st.shortMsgs++;
        if (p->onShort)
            p->onShort(p->user, p->status, p->data[0],
                       (unsigned char)(p->need > 1 ? p->data[1] : 0),
                       1 + p->need);
        p->have = 0;
        if (p->status >= 0xF0)           /* system common: no running status */
            p->status = 0;
        /* channel message: status stays as Running Status */
    }
}

void mp_feed(MidiParser *p, const unsigned char *buf, unsigned int len)
{
    unsigned int i;
    for (i = 0; i < len; i++)
        mp_byte(p, buf[i]);
}
