#!/usr/bin/env python3
"""The CLI must stop reading its host pipe while the guest RX FIFO is full."""
import os
import pathlib
import struct
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True

from vnc_keyboard_test import ANDI, CMPI, HALT, IN, INC, JNZ, JZ, MOVI, OUT, TEXT_BASE

SUBI = 0x39


def guest_program(n):
    code = []

    def emit(op, rd=0, rs1=0, imm=0):
        code.append((op << 56) | (rd << 48) | (rs1 << 40) | imm)

    for reg, addr in enumerate((0x01, 0x02, 0x03), 8):
        emit(MOVI, reg, imm=addr)
    # At 1 MHz, this spin gives the host time to fill the 255-byte guest FIFO.
    emit(MOVI, 3, imm=150_000)
    wait = TEXT_BASE + 8 * len(code)
    emit(SUBI, 3, 3, 1)
    emit(JNZ, imm=wait)
    emit(MOVI, 5, imm=0)
    loop = TEXT_BASE + 8 * len(code)
    emit(IN, 4, 9)
    emit(ANDI, 4, 4, 1)
    emit(JZ, imm=loop)
    emit(IN, 4, 10)
    emit(OUT, 4, 8)
    emit(INC, 5)
    emit(CMPI, 5, imm=n)
    emit(JNZ, imm=loop)
    emit(HALT)
    end = TEXT_BASE + 8 * len(code)
    return struct.pack("<6I", TEXT_BASE, end - TEXT_BASE, end, 0, end, 0) + b"".join(
        struct.pack("<Q", inst) for inst in code
    )


if __name__ == "__main__":
    executable = str(pathlib.Path(sys.argv[1]).resolve())
    engine = sys.argv[2] if len(sys.argv) > 2 else "classic"
    payload = bytes(range(256)) * 4 + b"\r"
    expected = payload.replace(b"\r", b"\n")
    with tempfile.TemporaryDirectory(prefix="lampvm-serial-input-") as directory:
        image = pathlib.Path(directory) / "serial.bin"
        image.write_bytes(guest_program(len(expected)))
        env = dict(os.environ, LAMP_VM_LOG="0", LAMP_VM_VNC_PORT="0",
                   SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy")
        result = subprocess.run(
            [executable, "run", str(image), "--engine", engine, "--net", "null", "--cpu-mhz", "1"],
            cwd=image.parent, input=payload, capture_output=True, timeout=6, env=env, check=True,
        )
        assert result.stdout == expected, (len(result.stdout), result.stderr)
    print(f"Serial input ({engine}): {len(expected)} ordered host bytes reached the guest")
