# Win9x_MIDI-Ethernet_Bridge (`UDP2MIDI`)

A Windows 95/98/ME UDP-to-MIDI receiver for routing Mac MIDI over Ethernet into MIDI Yoke and classic sound cards.

## Overview

`UDP2MIDI` is a lightweight Win32 C89 bridge targeting **Windows 95, Windows 98, and Windows ME**. It listens for raw MIDI byte streams over UDP (unicast, subnet broadcast, or IPv4 multicast), parses them through a stateful MIDI 1.0 stream engine, and dispatches the resulting messages into a Windows multimedia (`winmm.dll`) MIDI output port such as **MIDI Yoke 1**.

By sending MIDI over standard 10/100 Mbps Ethernet instead of physical MIDI DIN cables, a modern or vintage Mac (such as Mac OS X 10.6 Snow Leopard) can broadcast live controller and sequencer data simultaneously to one or more 30+ year old PCs equipped with FM/OPL3 or wavetable sound cards.

### Typical Signal & Network Chain

```text
[Yamaha DJX] ──(MIDI)──> [M-Audio Fast Track Ultra] ──(USB)──> [Mac OS X Snow Leopard]
                                                                       │
                                                            (UDP over Ethernet)
                                                                       ▼
[OPL3 / FM Sound Card] <── [FreqMonster801] <── [MIDI-OX] <── [MIDI Yoke 1] <── [UDP2MIDI.exe (Win9x)]
```

## Features

* **Windows 95+ Native Compatibility:** Uses strictly Win95-level Win32 APIs, Winsock 1.1 (`wsock32.dll`), and `winmm.dll` (including `GlobalAlloc(GMEM_MOVEABLE | GMEM_SHARE)` buffers for 16-bit multimedia MIDI driver compatibility).
* **Full Stateful MIDI 1.0 Parser (`midi_parser.c`):**
  * Channel Voice & Mode messages (`0x80`–`0xEF`) with **Running Status** across packet boundaries.
  * System Common messages (`0xF1`–`0xF6`), clearing Running Status per the MIDI specification.
  * System Real-Time messages (`0xF8` MIDI Clock, `0xFA` Start, `0xFB` Continue, `0xFC` Stop, `0xFE` Active Sensing, `0xFF` Reset) dispatched immediately even when interleaved inside multi-byte messages or SysEx dumps.
  * Fixed-buffer System Exclusive (`0xF0`…`0xF7`) handling with overflow protection (zero dynamic `malloc`).
* **Unicast, Broadcast & Multicast:** Default UDP port `21928`; supports subnet broadcast and IPv4 multicast (`224.0.0.0`–`239.255.255.255`) so multiple Windows 9x machines can tap into the same MIDI stream simultaneously.
* **Immediate or Jitter-Paced Output:** Switch between lowest-latency immediate dispatch and a timestamp/clock-smoothing jitter queue, plus support for an optional 8-byte sequence/timestamp header (`F4 55 <seq:16> <ts_ms:32>`).
* **Global Panic Hotkey:** Press `Ctrl+Alt+P` (or click **Panic**) at any time to send Sustain Off (`CC 64`), All Sound Off (`CC 120`), and All Notes Off (`CC 123`) across all 16 MIDI channels.
* **Automatic `.ini` Persistence:** Saves port, multicast group, MIDI output device name/index, and timing settings to `UDP2MIDI.ini` in the executable directory.

## Repository Files

* `main.c` — Win32 GUI, Winsock 1.1 receiver thread, pacing/jitter queue, and `winmm` MIDI output.
* `midi_parser.h` / `midi_parser.c` — Standalone, OS-independent C89 MIDI 1.0 byte-stream parser.
* `send_test.py` — Python 2.6+ / 3.x test harness (runs on Snow Leopard or modern systems) to verify notes, running status, real-time clock interleaving, split SysEx, overflow recovery, and sequence headers.

## How to Build

There are **zero third-party dependencies**—only standard C runtime headers, Win32 headers, `wsock32.lib`, and `winmm.lib`.

### Option 1: Cross-Compile from Linux or macOS (MinGW-w64)

This is the fastest way to produce a clean Windows 95/98/ME 32-bit executable from a modern machine:

```bash
i686-w64-mingw32-gcc -O2 -Wall -Wextra -std=c89 \
  main.c midi_parser.c -o UDP2MIDI.exe \
  -lwsock32 -lwinmm -lgdi32 -mwindows
```

*(Optional)* Strip debug symbols to shrink the binary:

```bash
i686-w64-mingw32-strip UDP2MIDI.exe
```

### Option 2: Open Watcom C/C++ (Classic Win9x / DOS-hosted)

If compiling natively on Windows 9x or with Open Watcom:

```bat
wcl386 -bt=nt -l=win32 -ox -w3 main.c midi_parser.c wsock32.lib winmm.lib user32.lib gdi32.lib -fe=UDP2MIDI.exe
```

### Option 3: Microsoft Visual C++ 6.0 (Native Windows 9x)

From a Visual C++ 6.0 command prompt (after running `VCVARS32.BAT`):

```bat
cl /O2 /W3 main.c midi_parser.c /FeUDP2MIDI.exe /link wsock32.lib winmm.lib user32.lib gdi32.lib /subsystem:windows
```

## Setup & Usage on Windows 9x

1. **Install Virtual MIDI Routing:** Install **MIDI Yoke** (and optionally **MIDI-OX**) on your Windows 9x machine and reboot so the virtual ports register with Windows multimedia MIDI.
2. **Launch `UDP2MIDI.exe`:**
   * **UDP port:** Leave at `21928` (or pick a free port).
   * **Join multicast:** Check and enter a multicast group (e.g., `239.0.0.1`) if broadcasting to multiple vintage PCs at once; leave unchecked for direct unicast or subnet broadcast (`192.168.1.255`).
   * **MIDI out:** Select `MIDI Yoke 1`.
   * **Timing:** Start with `Immediate (low latency)` on a local wired switch, or `Paced (jitter queue)` if using Wi-Fi bridges or heavy MIDI clock streams.
   * Click **Apply / Restart**.
3. **Route to Your FM Synth Software:**
   * Open **MIDI-OX**, set **MIDI Input** to `MIDI Yoke 1` and **MIDI Output** to `MIDI Yoke 2` (optional, useful for monitoring/filtering).
   * Launch **FreqMonster801** (or your DOS/Win9x synth host) and select `MIDI Yoke 2` (or `MIDI Yoke 1` directly) as its MIDI input.

## Testing from Mac / Linux (`send_test.py`)

Run the included test script from your Mac (works out of the box with Snow Leopard's built-in Python 2.6) targeting your Windows 9x PC's IP address, subnet broadcast, or multicast group:

```bash
# Run default test suite (notes, running status, real-time clock, SysEx, split SysEx, overflow, garbage, sequence header)
python send_test.py 192.168.1.50

# Test 120 BPM MIDI Clock and bunched clock bursts
python send_test.py 192.168.1.50 21928 clock clockburst

# Broadcast to multiple Windows 9x machines on a multicast group
python send_test.py 239.0.0.1 21928 notes running
```

Watch the status panel in `UDP2MIDI.exe` to confirm packets increment, `MIDI errors` stays at `0`, and your FM sound card plays the test notes.
