/*
 * midi_parser.h -- stateful, byte-at-a-time MIDI 1.0 stream parser
 *
 * Feed it any slicing of a MIDI byte stream (one byte, one UDP packet, half a
 * SysEx...) and it calls you back with complete messages:
 *
 *   - Channel voice/mode messages 0x80-0xEF with Running Status
 *   - System Common 0xF1-0xF6 (clears Running Status, per the MIDI spec)
 *   - System Real-Time 0xF8-0xFF, emitted the instant they arrive, even in
 *     the middle of another message or a SysEx, without disturbing it
 *   - SysEx 0xF0 ... 0xF7, collected in a FIXED buffer (no malloc), so a
 *     malformed stream can never grow memory. Oversized SysEx is discarded.
 *
 * Plain C89, no OS dependencies, no C library calls at all.
 */
#ifndef MIDI_PARSER_H
#define MIDI_PARSER_H

#ifdef __cplusplus
extern "C" {
#endif

#ifndef MP_SYSEX_MAX
#define MP_SYSEX_MAX 8192   /* hard cap for one SysEx message, F0..F7 inclusive */
#endif

/* status = status byte, d1/d2 = data bytes (0 if unused),
   nbytes = total message length (1, 2 or 3) */
typedef void (*MpShortFn)(void *user, unsigned char status,
                          unsigned char d1, unsigned char d2, int nbytes);

/* data = complete SysEx including the leading F0 and trailing F7 */
typedef void (*MpSysExFn)(void *user, const unsigned char *data, unsigned int len);

typedef struct MpStats {
    unsigned long shortMsgs;     /* channel + system common messages emitted   */
    unsigned long clocks;        /* 0xF8 timing clocks emitted                 */
    unsigned long realtime;      /* other real-time bytes (FA FB FC FE FF)     */
    unsigned long sysex;         /* complete SysEx messages emitted            */
    unsigned long droppedBytes;  /* bytes discarded for any reason             */
    unsigned long incomplete;    /* messages cut short by a new status byte    */
    unsigned long sysexOverflow; /* SysEx messages longer than the cap         */
    unsigned long sysexAborted;  /* SysEx cut off by a non-real-time status    */
} MpStats;

typedef struct MidiParser {
    unsigned char status;     /* status of the message being assembled. For
                                 channel messages this is also the Running
                                 Status. 0 = none.                           */
    unsigned char need;       /* data bytes this status needs (0..2)          */
    unsigned char have;       /* data bytes collected so far                  */
    unsigned char data[2];

    int           inSysEx;        /* between F0 and F7                        */
    int           sysExOverflow;  /* current SysEx exceeded the limit         */
    unsigned int  sysExLen;
    unsigned int  sysExLimit;     /* <= MP_SYSEX_MAX                          */

    MpShortFn     onShort;
    MpSysExFn     onSysEx;
    void         *user;

    MpStats       st;
    unsigned char sysEx[MP_SYSEX_MAX];
} MidiParser;

void mp_init(MidiParser *p, unsigned int sysExLimit,
             MpShortFn onShort, MpSysExFn onSysEx, void *user);
void mp_set_sysex_limit(MidiParser *p, unsigned int sysExLimit);
void mp_reset(MidiParser *p);        /* forget partial messages; keeps stats */
void mp_clear_stats(MidiParser *p);
void mp_byte(MidiParser *p, unsigned char b);
void mp_feed(MidiParser *p, const unsigned char *buf, unsigned int len);

#ifdef __cplusplus
}
#endif

#endif /* MIDI_PARSER_H */
