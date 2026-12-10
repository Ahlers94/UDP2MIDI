# UDP2MIDI

A Windows 95/98/ME receiver that takes raw MIDI bytes over UDP (unicast, broadcast or IPv4 multicast) and plays them out a Windows multimedia MIDI port such as **MIDI Yoke 1**. It lets a Mac or Linux box (e.g. Snow Leopard) feed one or more old PCs with FM/OPL3 or wavetable cards over ordinary Ethernet.

```text
[Yamaha DJX] -(MIDI)-> [M-Audio Fast Track Ultra] -(USB)-> [Mac OS X]
                                                              |
                                                   (UDP over Ethernet)
                                                              v
[OPL3 / FM card] <- [FreqMonster801] <- [MIDI-OX] <- [MIDI Yoke 1] <- [UDP2MIDI.exe on Win9x]
```

## Target hardware and status

* **CPU:** Pentium 133 and K6-2 are supported targets. The `build_mingw.sh` build uses `-march=i586 -mno-sse -mno-mmx` and the binary contains no `CMOV`, `NOPL`, SSE, MMX, `CPUID` or `CMPXCHG` instructions (checked by disassembly). It runs on any 486-class-or-later instruction set.
* **OS:** Windows 95 / 98 / ME. Uses only Win95-level Win32, `winmm`, and Winsock 1.1 (`wsock32.dll`).
* **No C runtime.** The program calls no C library function, so the MinGW build has **no `msvcrt.dll` dependency** (retail Win95 doesn't ship it) and no CRT start-up code. Imports are only `kernel32`, `user32`, `gdi32`, `winmm`, `wsock32`. Size is about 19 KB.
* **Memory:** about 130 KB of static data. Fine for a 16 MB machine.
* **Tested here:** compiles warning-free as strict C89; parser unit-tested on the host; instruction set and imports verified from the finished `.exe`. **Not yet run on real Win9x hardware or real MIDI Yoke**: use `TESTING.md` to confirm.

## Features

* **Stateful MIDI 1.0 parser (`midi_parser.c`)**: Running Status (also across packets), System Common (clears Running Status), System Real-Time passed straight through even in the middle of other messages or SysEx, fixed-buffer SysEx (default cap 8192 bytes, never allocates), malformed input counted and discarded.
* **Network:** default UDP port `21928`. Binding to all interfaces receives unicast and subnet broadcast; optional IPv4 multicast group join so several PCs can tap one stream. `SO_REUSEADDR`, non-blocking socket, `select()` loop on its own thread so the window stays responsive.
* **Timing:** *Immediate* (default, lowest latency) or *Paced*. See "Paced mode" below.
* **Output:** pick a `winmm` device by name (preferred, survives Yoke port reordering) or index, or the MIDI Mapper. SysEx goes through `midiOutPrepareHeader` / `midiOutLongMsg` using `GlobalAlloc(GMEM_MOVEABLE|GMEM_SHARE)` buffers.
* **Panic:** the **Panic** button or global **Ctrl+Alt+P** sends CC 64 (sustain off), CC 120 (all sound off) and CC 123 (all notes off) on all 16 channels.
* **Diagnostics:** bound port, local IPs, last sender, selected device, packets, bytes, parsed/clock/real-time/SysEx counts, dropped bytes, MIDI driver errors.
* **Persistence:** `UDP2MIDI.ini` next to the `.exe` (same base name as the exe).
* **Single instance:** a second launch just brings the first window forward.

## Files

| File | Purpose |
|------|---------|
| `main.c` | Win32 GUI, Winsock receiver thread, pacing queue, `winmm` output |
| `midi_parser.c/.h` | Standalone C89 parser, no libc, no OS calls |
| `startup_nocrt.c` | MinGW-only entry point + `memset/memcpy/memmove` (replaces the CRT start-up) |
| `build_mingw.sh` | Pentium/K6-safe MinGW build |
| `send_test.py` | Python 2.6+/3.x sender for all the test cases |
| `TESTING.md` | Test checklist: UDP -> MIDI Yoke -> MIDI-OX -> FreqMonster801 |

## Building

### MinGW (recommended; cross-compile from Linux/macOS or build on Windows)

```sh
sh build_mingw.sh          # produces UDP2MIDI.exe
```

Override the compiler with `CC=... STRIP=... sh build_mingw.sh` if your triplet differs (e.g. `i586-mingw32msvc-gcc`). The script is the only supported MinGW recipe: **do not** build with the default start-up files. Current MinGW-w64 CRT start-up code contains `CMOV`, which crashes a Pentium 133 or K6-2 before the window appears, and a normal link also pulls in `msvcrt.dll`. The script avoids both with `-nostdlib -nostartfiles` plus `startup_nocrt.c`, and pins the PE version fields to 4.0 so Win9x accepts the file.

After building you can re-verify:

```sh
i686-w64-mingw32-objdump -d -M intel UDP2MIDI.exe | grep -E "cmov|nopl|nopw|xmm|cpuid|cmpxchg"   # must print nothing
i686-w64-mingw32-objdump -p UDP2MIDI.exe | grep "DLL Name"                                        # no msvcrt
```

### Open Watcom and MSVC 6 (not built or run in this environment)

Neither needs `startup_nocrt.c`: they link their own CRT, which is 386/586-clean. The code uses no C library functions and no CRT thread API, so there are no multithread-runtime requirements.

```bat
wcl386 -bt=nt -l=nt_win -5r -ox -bm -w3 main.c midi_parser.c wsock32.lib winmm.lib user32.lib gdi32.lib -fe=UDP2MIDI.exe
```

```bat
cl /nologo /O2 /G5 /MT /W3 main.c midi_parser.c /FeUDP2MIDI.exe /link /subsystem:windows,4.0 wsock32.lib winmm.lib user32.lib gdi32.lib kernel32.lib
```

(`-l=nt_win` is Watcom's GUI target; `-5r`/`/G5` tune for Pentium. If your Watcom install lacks a switch, adjust; these two lines are the ones to verify first if something fails.)

## Setup on Windows 9x

1. Install **MIDI Yoke** (and **MIDI-OX**), reboot. Keep the number of Yoke ports modest on Win95/98.
2. Run `UDP2MIDI.exe`:
   * **UDP port:** `21928`, or any free port.
   * **Join multicast:** tick and enter a group (e.g. `239.0.0.1`) when several PCs should share one stream. Leave unticked for unicast or subnet broadcast (`192.168.x.255`).
   * **MIDI out:** your Yoke port.
   * **Timing:** Immediate unless you have a reason (below).
   * Press **Apply / Restart**. (Apply stops the receiver, applies the settings, and restarts it.)
3. In MIDI-OX set input = that Yoke port and output = another Yoke port; point FreqMonster801 (or your synth host) at the second port.

## Packet format

* **Default: raw MIDI bytes** straight in the UDP payload. Netcat, Python, Max/MSP, Pd or a relay all work as-is. Messages and SysEx may span packets.
* **Optional 8-byte header**, auto-detected, big-endian:

  | Bytes | Meaning |
  |-------|---------|
  | `F4 55` | magic. `F4` is an undefined MIDI status, so it never occurs in a valid stream |
  | `seq` (u16) | packet counter. Duplicates and late packets (up to 64 behind) are dropped; gaps are counted as lost; a big backwards jump is treated as a sender restart |
  | `ts` (u32) | sender clock in milliseconds, used by Paced mode |

  Set `HeaderMode=0` in the ini to disable detection.

## Paced mode: what it does and doesn't do

* **With header timestamps:** packets are played at a constant offset from the sender's clock, `JitterMs` behind the earliest packet. This genuinely removes network jitter, at the cost of that much extra latency. Late packets are played immediately and the offset is raised (counted as "late").
* **With raw bytes (no header):** only arrival times are known, so it cannot truly de-jitter. It spaces back-to-back packets by `PaceGapMs`, and for single-clock packets it spaces bunched clocks to about 3/4 of the measured clock interval. No packet is ever held longer than `MaxQueueMs`.
* Use Immediate on a wired LAN. Try Paced for clock-heavy streams or Wi-Fi, ideally from a sender that adds the header.

## `UDP2MIDI.ini`

```ini
[Network]
Port=21928
Multicast=0
MulticastGroup=239.0.0.1
MulticastInterface=0.0.0.0     ; set to this PC's IP on multi-homed machines
[MIDI]
OutDevice=MIDI Yoke:  1        ; matched by name first
OutIndex=0                     ; fallback; -1 = MIDI Mapper
[Timing]
Mode=0                         ; 0 = Immediate, 1 = Paced
JitterMs=5                     ; header timestamps: playout delay
PaceGapMs=1                    ; min spacing between queued packets
MaxQueueMs=40                  ; hard cap on added latency
[Parser]
HeaderMode=1                   ; 1 = auto-detect F4 55 header, 0 = off
SysExMax=8192                  ; 16..8192
```

## Testing

See **`TESTING.md`** for the full checklist. Quick start from a Mac/Linux box:

```sh
python send_test.py 192.168.1.50                       # default suite
python send_test.py 192.168.1.50 21928 clock clockburst
python send_test.py 239.0.0.1 21928 notes running      # multicast
```

Watch the status panel: packets should climb, `MIDI errors` should stay 0, and the expected counters for each test are listed in `TESTING.md`.

## Known limits

* IPv4 only; UDP payload up to 1536 bytes (larger datagrams are counted as "oversize" and skipped).
* SysEx cap 8192 bytes; longer messages are discarded and counted, never truncated or leaked.
* If a real 31250-baud port is still busy sending SysEx, further SysEx waits up to 1 s for a free buffer, then is dropped (counted as a MIDI error).
