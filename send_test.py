#!/usr/bin/env python
"""send_test.py - exercise UDP2MIDI. Runs on Python 2.6+ (e.g. Snow Leopard) and 3.x.

usage:  python send_test.py HOST [PORT] [test ...]
tests:  notes running rt sysex split overflow garbage clock clockburst header  (default: all but clock*)

HOST can be a unicast IP, a broadcast address (192.168.1.255) or a multicast group (239.0.0.1).
"""
import random, socket, struct, sys, time

def mk_sock(host):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    if 224 <= int(host.split('.')[0]) <= 239:
        s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 1)
    return s

def send(s, a, data, pause=0.0):
    if isinstance(data, list):
        data = bytes(bytearray(data))
    s.sendto(data, a)
    if pause:
        time.sleep(pause)

def t_notes(s, a):
    """Program change, volume CC, 4 notes, pitch bend on channel 1."""
    send(s, a, [0xC0, 0x00], 0.05)
    send(s, a, [0xB0, 0x07, 100], 0.05)
    for n in (60, 64, 67, 72):
        send(s, a, [0x90, n, 100], 0.25)
        send(s, a, [0x80, n, 0], 0.05)
    send(s, a, [0x90, 60, 100], 0.1)
    send(s, a, [0xE0, 0x00, 0x50], 0.3)
    send(s, a, [0xE0, 0x00, 0x40], 0.1)
    send(s, a, [0x80, 60, 0])

def t_running(s, a):
    """One status byte for 5 notes; the note-offs arrive in a later packet with NO status byte."""
    send(s, a, [0x90, 60, 90, 64, 90, 67, 90, 71, 90, 74, 90], 0.8)
    send(s, a, [60, 0, 64, 0, 67, 0, 71, 0, 74, 0])

def t_rt(s, a):
    """Clock and Active Sensing bytes inside a Note On / Note Off."""
    send(s, a, [0x90, 0xF8, 62, 0xFE, 100], 0.4)
    send(s, a, [0x80, 62, 0xF8, 0])

def t_sysex(s, a):
    """GM System On."""
    send(s, a, [0xF0, 0x7E, 0x7F, 0x09, 0x01, 0xF7], 0.2)

def t_split(s, a):
    """Roland GS Reset split across 3 packets with a clock in the middle."""
    send(s, a, [0xF0, 0x41, 0x10], 0.01)
    send(s, a, [0x42, 0xF8, 0x12, 0x40], 0.01)
    send(s, a, [0x00, 0x7F, 0x00, 0x41, 0xF7], 0.2)

def t_overflow(s, a):
    """20000-byte SysEx (over the cap) then a normal note: overflow counter +1, note still plays."""
    send(s, a, [0xF0, 0x7D])
    for _ in range(20):
        send(s, a, [0x01] * 1000, 0.002)
    send(s, a, [0xF7], 0.05)
    send(s, a, [0x90, 72, 100], 0.3)
    send(s, a, [0x80, 72, 0])

def t_garbage(s, a):
    """Random bytes, then a valid note. Dropped/partial counters rise; the note must still play."""
    r = random.Random(1234)
    for _ in range(10):
        send(s, a, [r.randint(0, 255) for _ in range(r.randint(1, 40))], 0.01)
    send(s, a, [0xF7, 0xB0, 123, 0], 0.05)     # end any stray SysEx, all notes off
    send(s, a, [0x90, 65, 100], 0.3)
    send(s, a, [0x80, 65, 0])

def t_clock(s, a, bpm=120.0, secs=4.0, burst=False):
    """Start, 24 ppqn clock, Stop. burst=True holds every 2nd clock to fake network bunching."""
    period = 60.0 / (bpm * 24)
    send(s, a, [0xFA])
    t0 = time.time()
    for i in range(int(secs / period)):
        target = t0 + i * period
        rem = target - time.time()
        if rem > 0.002:
            time.sleep(rem - 0.001)
        while time.time() < target:
            pass
        if burst and i % 2 == 0:
            continue                       # hold this clock...
        send(s, a, [0xF8])
        if burst:
            send(s, a, [0xF8])             # ...and send it back-to-back with the next
    send(s, a, [0xFC])

def t_header(s, a):
    """Optional header: F4 55 seq(16) timestamp_ms(32). Includes a duplicate and a reordered packet."""
    def pkt(seq, msg):
        ts = int(time.time() * 1000) & 0xFFFFFFFF
        return struct.pack('>BBHI', 0xF4, 0x55, seq & 0xFFFF, ts) + bytes(bytearray(msg))
    seq = 100
    for n in (60, 62, 64, 65, 67):
        send(s, a, pkt(seq, [0x90, n, 100]), 0.15); seq += 1
        send(s, a, pkt(seq, [0x80, n, 0]), 0.05); seq += 1
    dup = pkt(seq - 1, [0x80, 67, 0])
    send(s, a, dup)                                # duplicate -> late/dup +1
    send(s, a, pkt(seq + 1, [0xB0, 1, 0]))         # skips one -> lost +1
    send(s, a, pkt(seq, [0xB0, 1, 0]))             # arrives late -> late/dup +1

TESTS = dict(notes=t_notes, running=t_running, rt=t_rt, sysex=t_sysex, split=t_split,
             overflow=t_overflow, garbage=t_garbage, clock=t_clock,
             clockburst=lambda s, a: t_clock(s, a, burst=True), header=t_header)
DEFAULT = ['notes', 'running', 'rt', 'sysex', 'split', 'overflow', 'garbage', 'header']

if __name__ == '__main__':
    if len(sys.argv) < 2:
        print(__doc__); sys.exit(1)
    host = sys.argv[1]
    args = sys.argv[2:]
    port = 21928
    if args and args[0].isdigit():
        port = int(args.pop(0))
    s, a = mk_sock(host), (host, port)
    for name in (args or DEFAULT):
        print('-> %s' % name)
        TESTS[name](s, a)
        time.sleep(0.5)
