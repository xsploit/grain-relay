from pathlib import Path
import os, struct

RACK = Path(os.environ["CommonProgramFiles"]) / "VST3" / "Reason Studios" / "Reason Rack Plugin.vst3" / "Contents" / "x86_64-win" / "Reason Rack Plugin.vst3"

class PE:
    def __init__(self, path=RACK):
        self.data = Path(path).read_bytes()
        dos = struct.unpack_from("<I", self.data, 60)[0]
        number = struct.unpack_from("<H", self.data, dos + 6)[0]
        optional = dos + 24
        size = struct.unpack_from("<H", self.data, dos + 20)[0]
        self.base = struct.unpack_from("<Q", self.data, optional + 24)[0]
        self.sections = [struct.unpack_from("<8sIIII",self.data, optional + size + n * 40)
                         for n in range(number)]
        self.image_size = struct.unpack_from("<I", self.data, optional + 56)[0]
    def read(self, rva, size):
        for _, virtual_size, virtual_start, raw_size, raw_start in self.sections:
            if virtual_start <= rva and rva + size <= virtual_start + max(virtual_size, raw_size):
                offset = rva - virtual_start
                if offset >= raw_size:
                    return bytes(size)
                return self.data[raw_start+offset:raw_start+min(offset+size,raw_size)].ljust(size,b"\0")
        raise ValueError(hex(rva))
    def unpack(self, fmt, rva):
        return struct.unpack(fmt, self.read(rva, struct.calcsize(fmt)))
