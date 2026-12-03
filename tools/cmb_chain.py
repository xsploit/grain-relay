"""Read Reason Combinator device settings, macro targets and cables as JSON."""
from __future__ import annotations

import argparse
from hashlib import sha256
import json
import math
from pathlib import Path
import struct
from xml.etree import ElementTree

from xwv_patch import PatchFormatError, be32, form_end, parse_candidate, read_string

CMB_TYPE = "Combinator Of Devices"

CONTROL_NAMES = {
    "CF-101 Chorus/Flanger": ("delay", "feedback", "rate", "amount", "send_mode", "tempo_sync"),
    "PH-90 Phaser": ("frequency", "width", "split", "rate", "amount", "feedback", "tempo_sync"),
    "Scream 4 Distortion": (),
    "MClass Maximizer": (),
    "DDL Digital Delay Line": ("time_unit", "step_length", "steps", "feedback", "pan", "balance", "input_cv_trim"),
}

def chunks(data, start, end):
    while start < end:
        if start + 8 > end:
            raise PatchFormatError("truncated IFF chunk header")
        tag = data[start:start+4]
        size = be32(data, start+4)
        stop = start + 8 + size
        following = stop + (size & 1)
        if following > end:
            raise PatchFormatError("chunk extends beyond its containing group")
        yield tag, start, data[start+8:stop]
        start = following

def read_parm(data):
    if not data:
        return {}
    if len(data) < 7 or data[0] != 0xbc or data[1] not in (1, 2, 3):
        return {"unparsed_hex": data.hex()}
    version = data[1]
    byte_count = be32(data, 2) & 0x00ffffff
    end = 6 + byte_count * 2
    if byte_count > 256 or end >= len(data):
        return {"unparsed_hex": data.hex()}
    byte_values = dict(struct.iter_unpack(">Bb", data[6:end]))
    result = dict(version=version, flags=data[2], byte=byte_values)
    trailing = data[end:]
    if len(trailing) == 1 + trailing[0] * 5:
        if trailing[0]:
            result["integer"] = dict(struct.iter_unpack(">Bi", trailing[1:]))
    elif any(trailing):
        result["trailing_hex"] = trailing.hex()
    return result

def read_named_enum(parameters, property_name):
    """Read a Jukebox enum from a VRTG property wrapper."""
    data = bytes.fromhex(parameters.get("unparsed_hex", ""))
    if not data.startswith(b"VRTG\x00\x00\x00\x05\xbc\x01\x01\x00\x00\x00"):
        return None
    try:
        for tag, _, group in chunks(data, 14, len(data)):
            if tag != b"FORM" or not group.startswith(b"JKDP"):
                continue
            for tag, _, values in chunks(group, 4, len(group)):
                if tag != b"PrpV" or len(values) < 9 or values[:2] != b"\xbc\x01":
                    continue
                count = be32(values, 5)
                offset = 9
                for _ in range(count):
                    scope, length = struct.unpack_from(">IB", values, offset)
                    end = offset + 5 + length
                    kind = values[end]
                    size = {2: 10, 3: 1, 4: 2}[kind]
                    if end + 1 + size > len(values):
                        return None
                    if scope == 0 and kind == 4 and values[offset+5:end] == property_name:
                        return struct.unpack_from(">H", values, end+1)[0]
                    offset = end + 1 + size
    except (IndexError, KeyError, struct.error, PatchFormatError):
        return None
    return None

def read_named_properties(parameters):
    """Read number, boolean and enumeration values in a VRTG property list."""
    data = bytes.fromhex(parameters.get("unparsed_hex", ""))
    if not data.startswith(b"VRTG\x00\x00\x00\x05\xbc\x01\x01\x00\x00\x00"):
        return {}
    try:
        group, = [payload for tag, _, payload in chunks(data, 14, len(data))
                  if tag == b"FORM" and payload.startswith(b"JKDP")]
        values, = [payload for tag, _, payload in chunks(group, 4, len(group)) if tag == b"PrpV"]
        if len(values) < 9 or values[:2] != b"\xbc\x01":
            return {}
        result = {}
        offset = 9
        for _ in range(be32(values, 5)):
            scope, length = struct.unpack_from(">IB", values, offset)
            end = offset + 5 + length
            kind = values[end]
            name = values[offset+5:end].decode("ascii")
            if scope != 0 or name in result:
                return {}
            fmt = {2: ">HQ", 3: ">B", 4: ">H"}[kind]
            decoded = struct.unpack_from(fmt, values, end+1)
            if kind == 2:
                exponent, mantissa = decoded
                number = math.ldexp(mantissa, (exponent & 0x7FFF) - 16383 - 63)
                result[name] = -number if exponent & 0x8000 else number
            elif kind == 3 and decoded[0] in (0, 1):
                result[name] = bool(decoded[0])
            elif kind == 4:
                result[name] = decoded[0]
            else:
                return {}
            offset = end + 1 + struct.calcsize(fmt)
        return result if offset == len(values) else {}
    except (IndexError, KeyError, OverflowError, ValueError, struct.error, PatchFormatError):
        return {}

def read_desc(desc, offset):
    if not desc.startswith(b"\xbc"):
        raise PatchFormatError("unsupported DESC marker")
    title, cursor = read_string(desc, offset)
    return title, cursor

def xml_properties(body):
    if not body.startswith(b"<?xml"):
        return {}
    try:
        root = ElementTree.fromstring(body)
    except ElementTree.ParseError as exc:
        raise PatchFormatError("malformed Rack Extension properties") from exc
    properties = {}
    for obj in root.findall("Properties/Object"):
        values = {}
        for element in obj.findall("Value"):
            kind = element.get("type")
            value = (element.text or "").strip()
            if kind == "number":
                number = float(value)
                value = int(number) if number.is_integer() else number
            values[element.get("property")] = value
        properties[obj.get("name")] = values
    return properties

def parse_device(payload, file_data, form_payload_offset):
    by_tag = {
        (tag, sub[:4] if tag == b"FORM" else b""): (offset, sub)
        for tag, offset, sub in chunks(payload, 4, len(payload))
    }
    if (b"DESC", b"") not in by_tag:
        raise PatchFormatError("device missing DESC")
    _, desc = by_tag[(b"DESC", b"")]
    device_id = be32(desc, 6)
    name, cursor = read_desc(desc, 10)
    kind, _ = read_string(desc, cursor + 9)
    device_parameters = read_parm(by_tag.get((b"PARM", b""), (0, b""))[1])
    result = dict(id=device_id, name=name, type=kind, device_parameters=device_parameters)
    if (b"TRIM", b"") in by_tag:
        trim = by_tag[(b"TRIM", b"")][1]
        if trim.startswith(b"\xbc\x04") and 6 + 2 * be32(trim, 2) == len(trim):
            result["trim"] = dict(struct.iter_unpack(">BB", trim[6:]))
    if (b"FORM", b"PTCH") not in by_tag:
        return result
    patch_offset, patch_payload = by_tag[(b"FORM", b"PTCH")]
    fields = {tag: sub for tag, _, sub in chunks(patch_payload, 4, len(patch_payload))}
    title, _ = read_desc(fields.get(b"DESC", b""), 6)
    result["patch_title"] = title
    result["patch_parameters"] = read_parm(fields.get(b"PARM", b""))
    names = CONTROL_NAMES.get(kind, ())
    if names:
        raw = result["patch_parameters"].get("byte", {})
        result["controls"] = {name: raw[index] for index, name in enumerate(names, 1) if index in raw}
    if kind == "XWave Synth":
        result["xwave"] = parse_candidate(file_data, form_payload_offset + patch_offset)
    elif properties := xml_properties(fields.get(b"BODY", b"")):
        result["properties"] = properties
    return result

def read_cables(payload):
    cables = []
    for tag, _, data in chunks(payload, 4, len(payload)):
        if tag != b"CNCT":
            continue
        if len(data) != 26 or data[:2] != b"\xbc\x02":
            raise PatchFormatError("unsupported CNCT record")
        flags, destination, destination_port, source, source_port, signal = struct.unpack_from(">6I", data, 2)
        cables.append(dict(source=source, source_port=source_port, destination=destination,
                           destination_port=destination_port, signal=signal, flags=flags))
    return cables

def read_programmer(body, device_ids):
    prefix = b"\xbc\x05\x00\x00\x00" * 2
    if not body.startswith(prefix):
        return {}
    count = be32(body, len(prefix))
    cursor = len(prefix) + 4
    if count > 1024:
        raise PatchFormatError("unsupported programmer device count")
    rows = []
    for _ in range(count):
        if cursor + 18 > len(body):
            raise PatchFormatError("truncated programmer row")
        device_id, key_low, key_high, vel_low, vel_high, notes = struct.unpack_from(">IBBBBB", body, cursor)
        if device_id not in device_ids:
            raise PatchFormatError("programmer references missing device")
        count = be32(body, cursor + 14)
        cursor += 18
        if count > 4096 or cursor + count * 24 > len(body):
            raise PatchFormatError("unsupported macro mapping count")
        mappings = []
        for _ in range(count):
            control, parameter, low, high, source_low, source_high = struct.unpack_from(">IIiiii", body, cursor)
            cursor += 24
            mappings.append(dict(control=control, parameter=parameter, minimum=low, maximum=high,
                                 source_minimum=source_low, source_maximum=source_high))
        rows.append(dict(device_id=device_id, receives_notes=bool(notes), key_low=key_low,
                         key_high=key_high, velocity_low=vel_low, velocity_high=vel_high, mappings=mappings))
    return dict(devices=rows)

def parse_combinator(path):
    data = path.read_bytes()
    end = form_end(data, 0, b"PTCH")
    top_entries = list(chunks(data, 12, end))
    top = {tag: sub for tag, _, sub in top_entries if tag != b"CAT "}
    title, cursor = read_desc(top.get(b"DESC", b""), 6)
    kind, _ = read_string(top[b"DESC"], cursor)
    if kind != CMB_TYPE:
        raise PatchFormatError("expected a Reason Combinator patch")
    result = dict(title=title, type=kind, devices=[], cables=[])
    if b"CODJ" in top:
        result["combinator_id"] = be32(top[b"CODJ"], 5)
    elif b"CODI" in top and len(top[b"CODI"]) == 1:
        result["combinator_id"] = top[b"CODI"][0]
    if b"PARM" in top:
        result["parameters"] = read_parm(top[b"PARM"])
    for tag, offset, payload in top_entries:
        if tag != b"CAT ":
            continue
        if payload[:4] == b"DEVL":
            for child_tag, child_offset, child_payload in chunks(payload, 4, len(payload)):
                if child_tag == b"FORM" and child_payload[:4] == b"DEVI":
                    result["devices"].append(parse_device(child_payload, data, offset + 16 + child_offset))
        elif payload[:4] == b"REFS":
            references = [sub for child, _, sub in chunks(payload, 4, len(payload)) if child == b"REFE"]
            if len(references) == 1 and sha256(references[0]).hexdigest() == (
                    "2c839de40d373067f1a404e758cb8c0187e898b5712c0f20733586a672735c09"):
                result["theatre_rear_factory_reference"] = True
        elif payload[:4] == b"CCTL":
            result["cables"].extend(read_cables(payload))
    result["programmer"] = read_programmer(top.get(b"BODY", b""), {d["id"] for d in result["devices"]})
    return result

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files", nargs="+", type=Path)
    args = parser.parse_args()
    result = {}
    for path in args.files:
        try:
            result[path.name] = parse_combinator(path)
        except (ValueError, OSError) as exc:
            parser.error(f"{path.name}: {exc}")
    print(json.dumps(result, ensure_ascii=True, indent=2))

if __name__ == "__main__":
    main()
