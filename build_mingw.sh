#!/bin/sh
# Build UDP2MIDI.exe for Pentium (586) / K6-2 and up, Windows 95/98/ME.
# Needs a MinGW-w64 or mingw.org cross/native GCC targeting 32-bit Windows.
# No C runtime is linked (see startup_nocrt.c).
CC=${CC:-i686-w64-mingw32-gcc}
STRIP=${STRIP:-i686-w64-mingw32-strip}
 
$CC -std=gnu89 -Wall -Wextra -Os \
    -march=i586 -mtune=pentium -mno-sse -mno-mmx \
    -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns \
    -fno-asynchronous-unwind-tables -fno-unwind-tables -fno-stack-protector \
    -fno-ident -fno-stack-check \
    -DWINVER=0x0400 -D_WIN32_WINNT=0x0400 \
    main.c midi_parser.c startup_nocrt.c -o UDP2MIDI.exe \
    -nostdlib -nostartfiles -e _WinMainCRTStartup \
    -Wl,--subsystem,windows:4.0 \
    -Wl,--major-os-version,4 -Wl,--minor-os-version,0 \
    -Wl,--major-subsystem-version,4 -Wl,--minor-subsystem-version,0 \
    -Wl,--file-alignment,512 -Wl,--section-alignment,4096 \
    -Wl,--disable-dynamicbase -Wl,--disable-nxcompat \
    -lkernel32 -luser32 -lgdi32 -lwinmm -lwsock32 \
  && $STRIP UDP2MIDI.exe
 
