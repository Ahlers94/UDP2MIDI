# UDP2MIDI test checklist

Chain under test:

```
send_test.py / nc  --UDP-->  UDP2MIDI.exe  -->  MIDI Yoke 1  -->  MIDI-OX  -->  MIDI Yoke 2  -->  FreqMonster801
```

## Setup (Win9x PC)

1. MIDI Yoke installed and rebooted. Keep total MIDI ports modest (Win95/98 get unhappy with too many).
2. MIDI-OX: *Options > MIDI Devices* -> Input = the Yoke 1 port, Output = the Yoke 2 port. Open *View > Input Monitor*.
3. In MIDI-OX *Options > Data Filter* (or the monitor filter), make sure Clock, Active Sensing and other Real-Time messages are **not** filtered, or the real-time tests will look like failures.
4. FreqMonster801: MIDI input = the Yoke 2 port.
5. Start `UDP2MIDI.exe`, MIDI out = Yoke 1, Apply. Status should read `Net: OK...` and `MIDI: ... (open)`. `UDP2MIDI.ini` appears next to the exe.
6. Press **Reset counters** before each test so the expected numbers below are exact.

From the Mac/Linux box, `HOST` is the Win9x PC's IP: `python send_test.py HOST [PORT] testname`.

## Tests

| # | Action | MIDI-OX should show | UDP2MIDI counters | FreqMonster |
|---|--------|---------------------|-------------------|-------------|
| 1 | `printf '\220\074\144' \| nc -u -w1 HOST 21928`, then `printf '\200\074\000' \| nc -u -w1 HOST 21928` | Note On 60 vel 100, then Note Off 60 | Packets 2, short 2 | note sounds, then stops |
| 2 | `notes` | Prog Chg 0, CC7=100, 4 note on/off pairs, pitch bend up then centre | MIDI errors 0 | 4-note arpeggio |
| 3 | `running` | 5 x Note On (vel 90), then 5 x `90 nn 00` (Note On vel 0) sent with **no** status byte in packet 2 | short +10, dropped 0 | chord on, chord off |
| 4 | `rt` | Note On 62/100 arrives intact with Clock and Active Sensing around it; then Note Off 62 with a Clock in the middle | clock +2, rt +1, dropped 0 | one note |
| 5 | `sysex` | 6-byte SysEx `F0 7E 7F 09 01 F7` | sysex 1 | - |
| 6 | `split` | One 11-byte SysEx `F0 41 10 42 12 40 00 7F 00 41 F7`, and a Clock that arrived mid-SysEx | sysex 1, clock 1, sxAbort 0 | - |
| 7 | `overflow` | Nothing for the 20000-byte SysEx, then Note On/Off 72 | sxOvf 1, dropped ~19,9xx, note still plays | one note |
| 8 | `garbage` | Whatever random bytes happen to form valid messages, then CC123 on ch1 and Note On/Off 65 | dropped and partial rise; no freeze | one note |
| 9 | `header` | 5 note on/off pairs, then CC1=0 once | Seq hdr: **lost 1, late/dup 2** | 5 notes |
| 10 | `clock` | Start, ~96 Clocks over 4 s (24 ppqn at 120 BPM; MIDI-OX tempo readout ~120), Stop | clock ~96, rt +2 | - |
| 11 | `clockburst` in **Immediate**, then **Paced** (Apply between) | Immediate: clocks arrive in back-to-back pairs. Paced: spacing visibly more even in the monitor's timestamp column | Paced: catch-up stays small, q-full 0 | - |
| 12 | Hold a note (`printf '\220\074\144' \| nc ...`, no note-off), press **Panic**, then repeat and use **Ctrl+Alt+P** with MIDI-OX in the foreground | CC 64, 120, 123 = 0 on all 16 channels (48 messages); note stops | MIDI errors 0 | note stops |

## Network and robustness

| # | Action | Expect |
|---|--------|--------|
| 13 | Tick *Join multicast*, group `239.0.0.1`, Apply on two Win9x PCs; `python send_test.py 239.0.0.1 21928 notes` | Both PCs play; Net line says `+ multicast 239.0.0.1` |
| 14 | Subnet broadcast: `python send_test.py 192.168.x.255 21928 notes` | Every listening PC plays (no multicast option needed) |
| 15 | Change port, group, device, mode; Apply; close; relaunch | Settings restored; device re-selected **by name** even if Yoke port order changed |
| 16 | Close UDP2MIDI while a note is held | No stuck note (`midiOutReset`); relaunch binds the same port immediately |
| 17 | Select a MIDI device another app already has open, Apply | `OPEN FAILED: ...` shown, no crash, Panic is harmless |
| 18 | Port already used exclusively by another program | `bind() ... failed, error N` shown; fix port and Apply works |
| 19 | Soak: loop `clock` for ~10 minutes while flooding `overflow` every minute | No growth in System Monitor resources, MIDI errors 0, window stays responsive |
| 20 | Header mode off-path: send `python send_test.py HOST header` with `HeaderMode=0` in the ini | Header is no longer stripped, so its bytes are parsed as MIDI: F4 and 55 are dropped, and the random seq/timestamp bytes may produce a few stray messages or dropped-byte counts. The real notes that follow each header still play, and Seq hdr counters stay at 0 |
| 21 | Launch `UDP2MIDI.exe` a second time | No second window; the first window comes to the front |
| 22 | On the Pentium 133 / K6-2 itself: launch the exe | Window appears with no "illegal operation" dialog (this is the CPU-compatibility check that cannot be done off-hardware) |
| 23 | Change jitter/mode while a clock stream is running, press **Apply** | Stream pauses for an instant and resumes; counters restart cleanly with no stuck notes |
