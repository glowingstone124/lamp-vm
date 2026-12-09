#!/usr/bin/env python3
"""Exercise RFB KeyEvent -> LampVM's PS/2 controller -> guest IN -> serial."""
import os
import pathlib
import queue
import re
import select
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

MOVI, IN, OUT, ANDI, JZ, INC, CMPI, JNZ, HALT = (
    0x15, 0x18, 0x19, 0x3A, 0x07, 0x37, 0x13, 0x24, 0x05
)
TEXT_BASE = 0x100000
PS2_DATA, PS2_STATUS, SERIAL_TX, SERIAL_RX, IRQ_MASK = 0x60, 0x64, 0x01, 0x03, 0xF2
SERIAL_STATUS = 0x02


def guest_program(n, gate, serial):
    """Tiny guest with interrupts masked and an 8042 data-port loop."""
    code = []

    def emit(op, rd=0, rs1=0, imm=0):
        code.append((op << 56) | (rd << 48) | (rs1 << 40) | imm)

    ports = (SERIAL_TX, PS2_STATUS, PS2_DATA, IRQ_MASK, SERIAL_RX, SERIAL_STATUS)
    for reg, address in enumerate(ports, 8):
        emit(MOVI, reg, imm=address)
    emit(MOVI, 4, imm=1)
    emit(OUT, 4, 11)
    # Finish the guest's controller handshake and drain the mouse ACK.
    emit(MOVI, 4, imm=0xD4)
    emit(OUT, 4, 9)
    emit(MOVI, 4, imm=0xF4)
    emit(OUT, 4, 10)
    emit(IN, 4, 10)
    emit(MOVI, 4, imm=ord("R"))
    emit(OUT, 4, 8)
    emit(MOVI, 5, imm=0)
    if gate:
        serial_gate = TEXT_BASE + 8 * len(code)
        emit(IN, 4, 12)
        emit(CMPI, 4, imm=ord("g"))
        emit(JNZ, imm=serial_gate)

    loop = TEXT_BASE + 8 * len(code)
    ps2_failure = None
    if serial:
        # The guest did initialize PS/2; mixed injection is still wrong.
        emit(IN, 4, 9)
        emit(ANDI, 4, 4, 1)
        ps2_failure = len(code)
        emit(JNZ)
    emit(IN, 4, 13 if serial else 9)
    emit(ANDI, 4, 4, 1)
    emit(JZ, imm=loop)
    emit(IN, 4, 12 if serial else 10)
    emit(OUT, 4, 8)
    emit(INC, 5)
    emit(CMPI, 5, imm=n)
    emit(JNZ, imm=loop)
    emit(HALT)
    if ps2_failure is not None:
        code[ps2_failure] |= TEXT_BASE + 8 * len(code)
        emit(MOVI, 4, imm=0xff)
        emit(OUT, 4, 8)
        emit(HALT)
    end = TEXT_BASE + 8 * len(code)
    return struct.pack("<6I", TEXT_BASE, end - TEXT_BASE, end, 0, end, 0) + bytes().join(
        struct.pack("<Q", inst) for inst in code
    )


def read_exact(read, size):
    data = bytearray()
    while len(data) < size:
        chunk = read(size - len(data))
        if not chunk:
            raise AssertionError(f"unexpected EOF after {data.hex()}")
        data.extend(chunk)
    return bytes(data)


def connect(port):
    client = socket.create_connection(("127.0.0.1", port), timeout=5)
    try:
        version = read_exact(client.recv, 12)
        assert version == b"RFB 003.008\n", version
        client.sendall(version)
        assert read_exact(client.recv, 2) == b"\x01\x01"
        client.sendall(b"\x01")
        assert read_exact(client.recv, 4) == bytes(4)
        client.sendall(b"\x01")
        init = read_exact(client.recv, 24)
        assert struct.unpack("!HH", init[:4]) == (640, 480), init
        read_exact(client.recv, struct.unpack("!I", init[20:24])[0])
    except BaseException:
        client.close()
        raise
    return client


def key_event(keysym, down):
    return struct.pack("!BB2xI", 4, down, keysym)


def check(executable, image, engine, backlog=False, serial=False):
    # The final F12 halts the guest with the second socket still open.
    if serial:
        events = [
            (ord("A"), 1), (ord("A"), 0), (ord("X"), 0),
            (0xFF0D, 1), (0xFF0D, 0), (0xFF08, 1), (0xFF09, 1), (0xFF1B, 1),
            (0xFFE3, 1), (0xFFE4, 1), (0xFFE3, 0), (ord("c"), 1), (0xFFE4, 0),
            (ord("c"), 1), (0xFF52, 1),
            (0xFFE3, 1),  # disconnect must clear modifier state
        ]
        expected_first = b"A\n\x7f\t\x1b\x03c"
        expected_disconnect = b""
    elif backlog:
        # A controller FIFO holds 511 bytes, with four slots reserved for
        # replies. Keep its reader gated until we reconnect to force the
        # disconnect releases to be deferred rather than silently dropped.
        events = [(ord("a"), 1)] * 505 + [(0xFFE4, 1)]
        expected_first = b"\x1e" * 505 + bytes.fromhex("e0 1d")
        expected_disconnect = bytes.fromhex("9e e0 9d")
    else:
        events = [
            (ord("a"), 1),
            (ord("A"), 0),  # shift-state alias of the same physical key
            (ord("A"), 0),  # duplicate break is ignored
            (0xFF52, 1),  # E0 Up
            (0xFF52, 0),
            (0x010000E9, 1),  # unsupported Unicode is harmless
            (0xFFE4, 1),  # hold E0 right Control until disconnect
        ]
        expected_first = bytes.fromhex("1e 9e e0 48 e0 c8 e0 1d")
        expected_disconnect = bytes.fromhex("e0 9d")
    expected_last = b"z" if serial else bytes.fromhex("58")
    image.write_bytes(guest_program(len(expected_first + expected_disconnect + expected_last),
                                    backlog, serial))
    env = dict(os.environ, LAMP_VM_LOG="1", LAMP_VM_VNC_PORT="0",
               LAMP_VNC_KEYBOARD="serial" if serial else "ps2",
               SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy")
    with subprocess.Popen(
        [executable, "run", str(image), "--engine", engine, "--net", "null"],
        cwd=image.parent, env=env, stdin=subprocess.PIPE,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    ) as proc:
        listen = queue.Queue()
        diagnostics = []

        def collect_stderr():
            for line in proc.stderr:
                diagnostics.append(line)
                match = re.search(rb"VNC server listening on 127\.0\.0\.1:(\d+)", line)
                if match:
                    listen.put(int(match[1]))
            listen.put(None)

        reader = threading.Thread(target=collect_stderr, daemon=True)
        reader.start()
        output = proc.stdout.fileno()

        def from_guest(size):
            deadline = time.monotonic() + 5

            def read(n):
                remaining = max(0, deadline - time.monotonic())
                if not select.select([output], [], [], remaining)[0]:
                    raise AssertionError("guest serial read timed out")
                return os.read(output, n)

            return read_exact(read, size)

        try:
            port = listen.get(timeout=5)
            assert port, "loopback RFB listener did not start"
            assert from_guest(1) == b"R"
            with connect(port) as client:
                # Split the first RFB KeyEvent across writes, and coalesce
                # the others, to verify that message framing does not matter.
                first = key_event(*events[0])
                client.sendall(first[:3])
                client.sendall(first[3:] + b"".join(key_event(*event) for event in events[1:]))
                if not backlog:
                    got = from_guest(len(expected_first))
                    assert got == expected_first, (got.hex(), expected_first.hex())
            if not backlog:
                got = from_guest(len(expected_disconnect))
                assert got == expected_disconnect, (got.hex(), expected_disconnect.hex())
            with connect(port) as client:
                if backlog:
                    proc.stdin.write(b"g")
                    proc.stdin.flush()
                    expected = expected_first + expected_disconnect
                    got = from_guest(len(expected))
                    assert got == expected, (got.hex(), expected.hex())
                client.sendall(key_event(ord("z") if serial else 0xFFC9, 1))
                got = from_guest(len(expected_last))
                assert got == expected_last, (got.hex(), expected_last.hex())
                assert proc.wait(timeout=3) == 0, "guest halted but VNC did not shut down"
        except BaseException:
            proc.kill()
            proc.wait()
            reader.join(timeout=1)
            sys.stderr.buffer.write(b"".join(diagnostics))
            raise


if __name__ == "__main__":
    executable = str(pathlib.Path(sys.argv[1]).resolve())
    engine = sys.argv[2] if len(sys.argv) > 2 else "classic"
    with tempfile.TemporaryDirectory(prefix="lampvm-vnc-keyboard-") as directory:
        image = pathlib.Path(directory) / "keys.bin"
        check(executable, image, engine)
        check(executable, image, engine, backlog=True)
        check(executable, image, engine, serial=True)
    print(f"VNC ({engine}): PS/2 press/release, FIFO backpressure, legacy serial, and shutdown passed")
