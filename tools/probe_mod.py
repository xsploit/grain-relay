"""Execute isolated Malstr?m modulation and envelope kernels from an installed Rack."""
from pathlib import Path
import argparse
import bisect
import hashlib
import json
import math
import struct
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 're-validation-deps'))
from unicorn import Uc, UC_ARCH_X86, UC_MODE_64
from unicorn.x86_const import (
    UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_R8, UC_X86_REG_R9,
    UC_X86_REG_RIP, UC_X86_REG_RSP, UC_X86_REG_XMM0,
)
from binary import PE, RACK

def f32(value):
    return struct.unpack('<f', struct.pack('<f', value))[0]

def packed_float(value):
    return struct.pack('<f', value)

class Probe:
    def __init__(self, source):
        self.image = PE(source)
        self.base = self.image.base
        self.emulator = Uc(UC_ARCH_X86, UC_MODE_64)
        self.emulator.mem_map(self.base, (self.image.image_size + 4095) & ~4095)
        for name, virtual_size, virtual_start, raw_size, raw_start in self.image.sections:
            if raw_size:
                self.emulator.mem_write(self.base + virtual_start,
                    self.image.data[raw_start:raw_start + raw_size])
        self.stack = 0x40000000
        self.stop = 0x50000000
        self.state = 0x60000000
        self.emulator.mem_map(self.stack, 0x10000)
        self.emulator.mem_map(self.state, 0x10000)
        self.emulator.mem_map(self.stop, 0x1000)

    def call(self, start, *args, halt=None, count=5000000):
        rsp = self.stack + 0x8008
        end = self.stop if halt is None else self.base + halt
        self.emulator.mem_write(rsp, struct.pack('<Q', self.stop))
        self.emulator.reg_write(UC_X86_REG_RSP, rsp)
        for reg, value in zip((UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_R8, UC_X86_REG_R9), args):
            self.emulator.reg_write(reg, value)
        self.emulator.emu_start(self.base + start, end, count=count)
        assert self.emulator.reg_read(UC_X86_REG_RIP) == end, hex(self.emulator.reg_read(UC_X86_REG_RIP))

    def table(self, rva, fmt):
        return struct.unpack(fmt, self.emulator.mem_read(self.base + rva, struct.calcsize(fmt)))

    def curves(self):
        self.call(0xB27270)
        result = []
        for index in range(32):
            address = 0x16B7960 + 16 * index
            flag0, interpolate, _, _, count, points = self.table(address, '<4BIQ')
            knots = list(zip(*[iter(self.table(points - self.base, f'<{2 * count}f'))] * 2))
            assert all(a[0] <= b[0] for a, b in zip(knots, knots[1:]))
            result.append(dict(flag0=flag0, interpolate=bool(interpolate), knots=knots))
        return result

    def verify_curves(self, curves):
        comparisons = 0
        for index, curve in enumerate(curves):
            times = [knot[0] for knot in curve['knots']]
            values = [knot[1] for knot in curve['knots']]
            desc = self.base + 0x16B7960 + 16 * index
            locations = times + [f32((a + b) * .5) for a, b in zip(times, times[1:]) if a < b]
            for phase in locations:
                position = bisect.bisect_right(times, phase) - 1
                expected = values[position]
                if curve['interpolate'] and position + 1 < len(times):
                    offset = f32(phase - times[position])
                    length = f32(times[position + 1] - times[position])
                    gain = f32(offset / length)
                    difference = f32(values[position + 1] - values[position])
                    expected = f32(expected + f32(difference * gain))
                self.emulator.mem_write(self.state, struct.pack('<Qfi', desc, phase, position))
                self.call(0xB12530, self.state, count=300)
                result = self.emulator.reg_read(UC_X86_REG_XMM0) & 0xffffffff
                assert result == struct.unpack('<I', packed_float(expected))[0], (index, phase, hex(result), expected)
                comparisons += 1
        return comparisons

    def coefficients(self, fs):
        self.call(0xB26E30, halt=0xB27045)
        self.emulator.mem_write(self.base + 0x1cb9344, bytes(4))
        self.call(0xB28440, fs, halt=0xB286DE)
        rate = self.table(0x1C5E3A0, '<128f')
        env = self.table(0x1C5DBA0, '<512f')
        return rate, [env[i:i+4] for i in range(0, len(env), 4)]

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--plugin', default=RACK, type=Path)
    parser.add_argument('--export', type=Path)
    args = parser.parse_args()
    p = Probe(args.plugin)
    curves = p.curves()
    comparisons = p.verify_curves(curves)
    payload = {
        'sha256': hashlib.sha256(p.image.data).hexdigest(),
        'curves': curves,
        'periods_ticks': p.table(0x16B7BD0, '<16f'),
        'sample_rates': {},
    }
    print(f'All {comparisons} native LFO evaluations matched across {len(curves)} curves.')
    for fs in (44100, 48000, 96000):
        rates, env = p.coefficients(fs)
        payload['sample_rates'][str(fs)] = dict(rates=rates, env=env)
        print(f'{fs} Hz, LFO phase increments {rates[0]:.9g}, {rates[64]:.9g}, {rates[127]:.9g}')
        print(f'  ADSR coefficients at steps 0/64/127: {env[0]} {env[64]} {env[127]}')
    if args.export:
        args.export.write_text(json.dumps(payload, indent=1), encoding='utf-8')

if __name__ == '__main__':
    main()

