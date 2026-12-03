"""Read the native Malström control vector from a local XWV or CMB file."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import struct

PARAMETERS = (
    "mod_a_on", "mod_a_curve", "mod_a_rate", "mod_a_one_shot", "mod_a_sync",
    "mod_a_target", "mod_a_to_pitch", "mod_a_to_index", "mod_a_to_shift",
    "mod_b_on", "mod_b_curve", "mod_b_rate", "mod_b_one_shot", "mod_b_sync",
    "mod_b_target", "mod_b_to_level", "mod_b_to_filter", "mod_b_to_mod_a",
    "mod_b_to_motion",
    "osc_b_on", "osc_b_index", "osc_b_motion", "osc_b_octave", "osc_b_semitone",
    "osc_b_cent", "osc_b_shift", "osc_b_attack", "osc_b_decay", "osc_b_sustain",
    "osc_b_release", "osc_b_level",
    "osc_a_on", "osc_a_index", "osc_a_motion", "osc_a_octave", "osc_a_semitone",
    "osc_a_cent", "osc_a_shift", "osc_a_attack", "osc_a_decay", "osc_a_sustain",
    "osc_a_release", "osc_a_level",
    "filter_b_on", "filter_b_mode", "filter_b_freq", "filter_b_res",
    "filter_env_attack", "filter_env_decay", "filter_env_sustain",
    "filter_env_release", "filter_b_key_track", "filter_env_amount",
    "filter_env_invert", "filter_b_env_on",
    "filter_a_on", "filter_a_mode", "filter_a_freq", "filter_a_res",
    "filter_a_env_on", "filter_a_key_track",
    "shaper_on", "shaper_mode", "shaper_amount",
    "velocity_target", "velocity_to_level_b", "velocity_to_level_a",
    "velocity_to_filter_env", "velocity_to_attack", "velocity_to_shift",
    "velocity_to_modulator",
    "wheel_target", "wheel_to_index", "wheel_to_shift", "wheel_to_filter",
    "wheel_to_modulator",
    "route_b_to_filter_b", "route_a_to_filter_b", "route_a_to_shaper",
    "route_filter_b_to_shaper",
    "polyphony", "portamento", "legato", "pitch_bend_range", "master_level",
    "spread",
)
assert len(PARAMETERS) == 86

class PatchFormatError(ValueError):
    pass

def be32(data, offset):
    if offset + 4 > len(data):
        raise PatchFormatError("truncated uint32")
    return struct.unpack_from(">I", data, offset)[0]

def read_string(data, offset):
    size = be32(data, offset)
    start = offset + 4
    end = start + size
    if end > len(data):
        raise PatchFormatError("truncated length-prefixed string")
    raw = data[start:end]
    try:
        return raw.decode("utf-8"), end
    except UnicodeDecodeError:
        return raw.decode("cp1252", errors="replace"), end

def form_end(data, offset, form_type):
    if data[offset:offset+4] != b"FORM" or data[offset+8:offset+12] != form_type:
        raise PatchFormatError("missing expected IFF FORM type")
    size = be32(data, offset + 4)
    end = offset + 8 + size
    if size < 4 or end > len(data):
        raise PatchFormatError("invalid IFF FORM size")
    return end

def form_chunks(data, offset, end):
    chunks = {}
    while offset < end:
        if offset + 8 > end:
            raise PatchFormatError("truncated IFF chunk header")
        tag = data[offset:offset+4]
        size = be32(data, offset + 4)
        stop = offset + 8 + size
        if stop > end or stop + (size & 1) > end:
            raise PatchFormatError("chunk extends beyond its FORM")
        if tag in (b"DESC", b"PARM", b"BODY"):
            if tag in chunks:
                raise PatchFormatError("duplicate patch chunk")
            chunks[tag] = data[offset+8:stop]
        offset = stop + (size & 1)
    return chunks

def parse_parm(data):
    if not data.startswith(b"\xbc\x01"):
        raise PatchFormatError("unsupported PARM version")
    count = be32(data, 2)
    end = 6 + 2 * count
    if count > 256 or end > len(data):
        raise PatchFormatError("invalid PARM count")

    # The optional trailing byte-sized table count is zero in the tested XWave files.
    values = {}
    for identifier, value in struct.iter_unpack(">Bb", data[6:end]):
        if identifier in values:
            raise PatchFormatError("duplicate parameter ID")
        values[identifier] = value
    named = {
        PARAMETERS[k] if k < len(PARAMETERS) else f"parameter_{k:02x}": v
        for k, v in values.items()
    }
    raw = [values.get(k) for k in range(len(PARAMETERS))]
    return raw, named

def parse_wave_names(data):
    if not data.startswith(b"\xbc\x02\x00\x00\x00"):
        raise PatchFormatError("unsupported XWave BODY version")
    cursor = 5
    waves = {}
    for side in ("b", "a"):
        if cursor >= len(data):
            raise PatchFormatError("missing oscillator reference")
        flag = data[cursor]
        cursor += 1
        if flag == 1:
            waves[side], cursor = read_string(data, cursor)
        elif flag == 0:
            waves[side] = None
        else:
            raise PatchFormatError(f"unsupported oscillator reference flag {flag:#x}")
    return waves

def parse_candidate(data, offset):
    end = form_end(data, offset, b"PTCH")
    chunks = form_chunks(data, offset + 12, end)
    desc = chunks.get(b"DESC", b"")
    if not desc.startswith(b"\xbc\x01\x03"):
        return None
    title, marker = read_string(desc, 6)
    device, _ = read_string(desc, marker)
    if device != "XWave Synth":
        return None
    if b"PARM" not in chunks or b"BODY" not in chunks:
        raise PatchFormatError("XWave patch missing its PARM or BODY chunk")
    raw, named = parse_parm(chunks[b"PARM"])
    waves = parse_wave_names(chunks[b"BODY"])
    return dict(offset=offset, title=title, device=device, wave_a=waves["a"], wave_b=waves["b"],
                raw=raw, parameters=named)

def parse_file(path):
    data = path.read_bytes()
    end = form_end(data, 0, b"PTCH")
    if path.suffix.lower() == ".xwv":
        patch = parse_candidate(data, 0)
        if patch is None:
            raise PatchFormatError("file does not contain a native Malstrom patch")
        return [patch]
    patches = []
    offset = 12
    while (offset := data.find(b"FORM", offset, end)) >= 0:
        candidate = offset
        offset += 4
        if data[candidate+8:candidate+16] != b"PTCHDESC":
            continue
        size = be32(data, candidate + 4)
        if candidate + 8 + size > end:
            continue
        patch = parse_candidate(data, candidate)
        if patch is not None:
            patches.append(patch)
    return patches

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files", nargs="+", type=Path)
    parser.add_argument("--raw", action="store_true", help="omit named parameter object")
    args = parser.parse_args()
    result = {}
    for path in args.files:
        try:
            patches = parse_file(path)
        except (ValueError, OSError) as exc:
            parser.error(f"{path.name}: {exc}")
        if args.raw:
            for patch in patches:
                del patch["parameters"]
        result[str(path)] = patches
    print(json.dumps(result, ensure_ascii=True, indent=2))

if __name__ == "__main__":
    main()
