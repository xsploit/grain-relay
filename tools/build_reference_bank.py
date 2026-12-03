"""Build Grain Relay's optional reference bank from your installed Reason files."""
from __future__ import annotations

import argparse
import hashlib
import math
import os
import struct
from pathlib import Path
from tempfile import NamedTemporaryFile

from malstrom_bank import decode_graintable, read_bank, read_graintables
from probe_mod import Probe
from binary import RACK


RACK_SHA = "d7377311517c17326bddebfca44319b8d880b7255d65dc9cf162fd4357c47e5a"
BANK_SHA = "9394aec1daefce3d2851b12e5a6e1d56894c083b2ed27dadf5c5d734bb9a5ff5"


def extended(data: bytes, offset: int) -> float:
    exponent, mantissa = struct.unpack_from(">HQ", data, offset)
    if exponent == 0 and mantissa == 0:
        return 0.0
    sign = -1 if exponent & 0x8000 else 1
    value = math.ldexp(sign * mantissa, (exponent & 0x7FFF) - 16383 - 63)
    return value if abs(value) >= 1e-8 else 0.0


def wave_headers(bank: bytes) -> dict[str, int]:
    result = {}
    pos = 12
    while pos < len(bank):
        tag, size = struct.unpack_from(">4sI", bank, pos)
        pos += 8
        if tag == b"XWAV":
            name_length, = struct.unpack_from(">I", bank, pos)
            result[bank[pos+4:pos+4+name_length].decode("ascii")] = pos + 4 + name_length
        pos += size + (size & 1)
    return result


def encode(bank: bytes, curves: list[dict], out) -> None:
    entries = read_graintables(bank)
    headers = wave_headers(bank)
    out.write(struct.pack("<4sI", b"GRB1", len(entries)))
    for entry in entries:
        start = headers[entry.name]
        samples = decode_graintable(entry)
        out.write(struct.pack("<64siiifffi", entry.name.encode("ascii"), entry.grain_count,
                              entry.loop_start, entry.ping_pong, extended(bank, start + 0x104),
                              extended(bank, start + 0x124), extended(bank, start + 0x10E), len(samples)))
        for i in range(17):
            row = start + 0x12E + 0x23C * i
            lower, length = struct.unpack_from(">ii", bank, row)
            grid, period = struct.unpack_from(">ii", bank, row + 0x1C)
            weights = struct.unpack_from(">256h", bank, row + 0x3C)
            out.write(struct.pack("<iiiifff256h", lower, length, grid, period,
                                  extended(bank, row + 0x12), extended(bank, row + 0x24),
                                  extended(bank, row + 0x2E), *weights))
        out.write(samples.tobytes())
    out.write(struct.pack("<I", len(curves)))
    for curve in curves:
        knots = curve["knots"]
        out.write(struct.pack("<iii", curve["interpolate"], curve["flag0"], len(knots)))
        for phase, value in knots:
            out.write(struct.pack("<ff", phase, value))


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="Path to Reference.grb")
    parser.add_argument("--rack", type=Path, default=RACK)
    parser.add_argument("--source", type=Path, default=Path(os.environ["ProgramData"]) /
                        "Propellerhead Software/SharedResources/Reason/Reason.rpcp")
    options = parser.parse_args()
    if hashlib.sha256(options.rack.read_bytes()).hexdigest() != RACK_SHA:
        parser.error("This importer supports the Reason Rack 12.5.3.8197 Windows x64 build")
    bank = read_bank(options.source)
    if hashlib.sha256(bank).hexdigest() != BANK_SHA:
        parser.error("The installed graintable resource differs from the verified build")
    native = Probe(options.rack)
    curves = native.curves()
    assert native.verify_curves(curves) == 2893
    output = options.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    temp = None
    try:
        with NamedTemporaryFile(dir=output.parent, delete=False) as stream:
            temp = Path(stream.name)
            encode(bank, curves, stream)
        temp.replace(output)
    finally:
        if temp is not None:
            temp.unlink(missing_ok=True)
    print(f"Built 82 graintables and 32 modulation curves in {output}")


if __name__ == "__main__":
    main()
