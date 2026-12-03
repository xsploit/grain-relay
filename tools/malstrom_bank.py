"""Inspect and decode Malstrom's local factory graintables from Reason 12.5.3."""
from __future__ import annotations

import argparse
from array import array
from dataclasses import dataclass
import hashlib
import os
from pathlib import Path
import struct
import sys
import wave
import zlib

_RESOURCE_MEMBER = "Devices/XWave/WaveForms/Malstrom Waveforms.rmr"
_RESOURCE_PATH = Path("Propellerhead Software/SharedResources/Reason/Reason.rpcp")
_ZIP_HEADER = struct.Struct("<4s5H3I2H")
_RESOURCE_MASK = bytes.fromhex("1b317f2a")
_MASK_TABLES = tuple(bytes(value ^ mask for value in range(256)) for mask in _RESOURCE_MASK)
_WAVE_HEADER_SIZE = 0x272E
_CODEC_MARKER = bytes.fromhex("d0c40200")
_SAMPLE_RATE = 44100
_PREDICTOR_ORDERS = range(5)


def _unmask(data: bytes, offset: int) -> bytes:
    decoded = bytearray(len(data))
    for index in range(len(_RESOURCE_MASK)):
        decoded[index::4] = data[index::4].translate(_MASK_TABLES[(offset + index) % 4])
    return bytes(decoded)


def read_bank(path: Path) -> bytes:
    """Read an XROM, or find and checksum its member in Reason.rpcp."""
    with path.open("rb") as source:
        if source.read(4) == b"FORM":
            source.seek(0)
            return source.read()
    return read_resource_members(path, (_RESOURCE_MEMBER,))[_RESOURCE_MEMBER]


def read_resource_members(path: Path, members: tuple[str, ...]) -> dict[str, bytes]:
    """Read selected local members and verify their decoded size and CRC."""
    pending = {member.encode("ascii"): member for member in members}
    result = {}
    with path.open("rb") as source:
        while header := source.read(_ZIP_HEADER.size):
            offset = source.tell() - len(header)
            masked = not header.startswith(b"PK\x03\x04")
            if masked:
                header = _unmask(header, offset)
            if len(header) != _ZIP_HEADER.size or not header.startswith(b"PK\x03\x04"):
                break
            _, _, flags, method, _, _, crc, compressed, size, name_size, extra_size = _ZIP_HEADER.unpack(header)
            if flags & 9:
                raise ValueError(f"Unsupported resource member flags at offset {offset:#x}")
            name_offset = source.tell()
            name = source.read(name_size)
            if masked:
                name = _unmask(name, name_offset)
            source.seek(extra_size, os.SEEK_CUR)
            if name not in pending:
                source.seek(compressed, os.SEEK_CUR)
                continue
            data_offset = source.tell()
            data = source.read(compressed)
            if masked:
                data = _unmask(data, data_offset)
            if method == 8:
                data = zlib.decompress(data, wbits=-15)
            elif method != 0:
                raise ValueError(f"Unsupported compression method {method}")
            member = pending.pop(name)
            if len(data) != size or zlib.crc32(data) != crc:
                raise ValueError(f"Resource length or CRC-32 check failed for {member}")
            result[member] = data
            if not pending:
                return result
    raise ValueError(f"Could not find {', '.join(pending.values())} in {path}")


@dataclass(frozen=True)
class Graintable:
    name: str
    label: str
    grain_count: int
    loop_start: int
    ping_pong: bool
    sample_count: int
    bitstream: memoryview


def read_graintables(bank: bytes) -> list[Graintable]:
    view = memoryview(bank)
    if len(view) < 12:
        raise ValueError("Truncated XROM header")
    kind, size, form = struct.unpack_from(">4sI4s", view)
    if (kind, size, form) != (b"FORM", len(view) - 8, b"XROM"):
        raise ValueError("Invalid FORM/XROM container")
    entries = []
    offset = 12
    while offset < len(view):
        tag, size = struct.unpack_from(">4sI", view, offset)
        start = offset + 8
        end = start + size
        offset = end + (size & 1)
        if offset > len(view):
            raise ValueError("Truncated XROM chunk")
        if tag != b"XWAV":
            continue
        name_size = struct.unpack_from(">I", view, start)[0]
        header = start + 4 + name_size
        payload = header + _WAVE_HEADER_SIZE
        if payload + len(_CODEC_MARKER) > end:
            raise ValueError("Truncated XWAV metadata")
        name = bytes(view[start + 4:header]).decode("ascii")
        if view[header:header + 4] != bytes.fromhex("91ac003c"):
            raise ValueError(f"Unexpected XWAV metadata version in {name}")
        if view[payload:payload + len(_CODEC_MARKER)] != _CODEC_MARKER:
            raise ValueError(f"Unexpected XWAV codec marker in {name}")
        label = bytes(view[header + 4:header + 0x104]).partition(b"\0")[0].decode("ascii")
        grains, loop_start, ping_pong = struct.unpack_from(">III", view, header + 0x118)
        count = struct.unpack_from(">I", view, payload - 4)[0]
        entries.append(Graintable(name, label, grains, loop_start, bool(ping_pong), count,
                                  view[payload + len(_CODEC_MARKER):end]))
    return entries


class _BitReader:
    def __init__(self, data: memoryview):
        self._bytes = iter(data)
        self._buffer = 0
        self._available = 0
        self.consumed = 0

    def read(self, count: int) -> int:
        while self._available < count:
            self._buffer = (self._buffer << 8) | next(self._bytes)
            self._available += 8
        self._available -= count
        value = self._buffer >> self._available
        self._buffer ^= value << self._available
        self.consumed += count
        return value


def _read_residual(reader: _BitReader, divisor: int) -> int:
    value = 0
    run = 0
    while reader.read(1) == 0:
        value += divisor
        run += 1
        if run == 7:
            divisor *= 4
            run = 0
    remainder_bits = divisor.bit_length() - 1
    cutoff = (2 << remainder_bits) - divisor
    remainder = reader.read(remainder_bits)
    if remainder >= cutoff:
        remainder = remainder * 2 + reader.read(1) - cutoff
    value += remainder
    return -(value // 2) - 1 if value & 1 else value // 2


def decode_graintable(entry: Graintable) -> array:
    reader = _BitReader(entry.bitstream)
    history = [0] * 5
    average = [0xA00] * 5
    samples = array("h")
    try:
        for _ in range(entry.sample_count):
            order = min(_PREDICTOR_ORDERS, key=average.__getitem__)
            divisor = ((average[order] + 12) * 3) >> 7
            residual = _read_residual(reader, divisor)
            for index in range(order, 5):
                previous = history[index]
                history[index] = residual
                residual -= previous
            for index in range(order - 1, -1, -1):
                history[index] += history[index + 1]
            for index in _PREDICTOR_ORDERS:
                doubled = history[index] * 2
                magnitude = ~doubled if doubled < 0 else doubled
                average[index] += magnitude - (average[index] >> 5)
            samples.append(((history[0] + 32768) & 65535) - 32768)
    except StopIteration as exc:
        raise ValueError(f"Truncated bitstream in {entry.name}") from exc

    padding = len(entry.bitstream) * 8 - reader.consumed
    if not 0 <= padding <= 31:
        raise ValueError(f"Unexpected bitstream padding in {entry.name}: {padding} bits")
    if sys.byteorder != "little":
        samples.byteswap()
    return samples


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=Path(os.environ.get("ProgramData", "C:/ProgramData")) / _RESOURCE_PATH,
                        help="Path to Reason.rpcp or an extracted Malstrom Waveforms.rmr")
    action = parser.add_mutually_exclusive_group()
    action.add_argument("--verify", action="store_true", help="Decode and count samples in every graintable")
    action.add_argument("--wav", metavar="NAME", help="Export one graintable's backing samples to a WAV file")
    parser.add_argument("--output", type=Path, help="Destination WAV path, required with --wav")
    args = parser.parse_args()
    if bool(args.wav) != bool(args.output):
        parser.error("--wav and --output must be used together")

    try:
        bank = read_bank(args.source)
        entries = read_graintables(bank)
        if args.wav:
            matches = [item for item in entries if args.wav.casefold() in (item.name.casefold(), item.label.casefold(),
                       item.label.rsplit(":", 1)[-1].casefold())]
            if len(matches) != 1:
                raise ValueError(f"Expected one graintable named {args.wav!r}, found {len(matches)}")
            entry = matches[0]
            pcm = decode_graintable(entry)
            with args.output.open("xb") as output, wave.open(output, "wb") as wav:
                wav.setparams((1, 2, _SAMPLE_RATE, len(pcm), "NONE", "not compressed"))
                wav.writeframes(pcm.tobytes())
            print(f"{entry.label}: {len(pcm):,} samples written to {args.output}")
        elif args.verify:
            total = sum(len(decode_graintable(entry)) for entry in entries)
            print(f"Decoded {len(entries)} graintables, {total:,} mono samples at {_SAMPLE_RATE:,} Hz")
            print(f"Bank SHA-256 {hashlib.sha256(bank).hexdigest()}")
        else:
            for entry in entries:
                pattern = "ping-pong" if entry.ping_pong else "forward"
                print(f"{entry.name:20} {entry.label:30} {entry.grain_count:5} grains  {pattern:9}  {entry.sample_count:8,} samples")
            print(f"{len(entries)} graintables")
    except (OSError, ValueError, struct.error, zlib.error) as exc:
        parser.exit(1, f"{exc}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
