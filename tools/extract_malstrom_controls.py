"""Install Malstrom knob strips from the user's local Reason 12 resource archive."""

import argparse
import os
from pathlib import Path
import struct

from malstrom_bank import _RESOURCE_PATH, read_resource_members


FRAME_SIZES = ((110, 150), (100, 135), (175, 230), (90, 125))
FRAME_COUNT = 63
PREFIX = "Devices/XWave/Bitmaps/HD/"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="destination VST3 Contents/Resources folder")
    parser.add_argument("--source", type=Path, default=Path(os.environ.get("ProgramData", "C:/ProgramData")) / _RESOURCE_PATH)
    args = parser.parse_args()
    names = tuple(f"XWaveKnob{number:02d}.png" for number in range(1, len(FRAME_SIZES) + 1))
    images = read_resource_members(args.source, tuple(PREFIX + name for name in names))
    for name, (width, height) in zip(names, FRAME_SIZES):
        image = images[PREFIX + name]
        if image[:8] != b"\x89PNG\r\n\x1a\n" or struct.unpack_from(">II", image, 16) != (width, height * FRAME_COUNT):
            raise ValueError(f"Unexpected native frame layout in {name}")
    target = args.output / "Malstrom Controls"
    target.mkdir(parents=True, exist_ok=True)
    for name in names:
        (target / name).write_bytes(images[PREFIX + name])
    print(f"Matched and installed {len(names)} native PNG strips with {FRAME_COUNT} frames each.")


if __name__ == "__main__":
    main()
