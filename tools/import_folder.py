"""Convert Reason patch folders into a categorized Grain Relay preset library."""

import argparse
from collections import Counter
import json
from pathlib import Path
import struct

from import_patch import (
    DEFAULT_BANK,
    ROOT,
    convert,
    preset_bytes,
    read_bank_names,
    read_preset_configuration,
    read_specs,
    write_atomic,
)


def import_library(packs, output, bank, source_root=ROOT, *, stereo_approximations=False):
    specs = read_specs(source_root / "src/parameters.h")
    waves = read_bank_names(bank)
    configuration = read_preset_configuration(source_root)
    manifest = []
    for label, folder in packs:
        inputs = []
        for path in folder.rglob("*"):
            relative = path.relative_to(folder)
            if (path.suffix.lower() not in {".cmb", ".xwv"} or not path.is_file()
                    or path.name.startswith("._") or "__MACOSX" in relative.parts):
                continue
            inputs.append(relative)
        names = Counter(relative.with_suffix("").as_posix().casefold() for relative in inputs)
        for relative in sorted(inputs, key=lambda path: str(path).casefold()):
            path = folder / relative
            row = {"pack": label, "input": relative.as_posix()}
            try:
                settings, report = convert(path, specs, waves)
            except (ValueError, struct.error) as error:
                row.update(coverage="Unsupported", notes=[str(error)])
            else:
                notes = report["notes"]
                routing_mode = report.get("routing", {}).get("mode")
                synth_only = routing_mode == "synth_only"
                coverage = "Synth only" if synth_only else "Partial rack" if notes else "Complete settings"
                stem = relative.with_suffix("")
                if names[stem.as_posix().casefold()] > 1:
                    stem = stem.with_name(f"{stem.name} ({relative.suffix[1:].lower()})")
                preset = Path(label, coverage) / stem.with_name(stem.name + ".vstpreset")
                report_path = Path(label) / stem.with_name(stem.name + ".json")
                write_atomic(output / "Presets" / preset, preset_bytes(settings, *configuration))
                write_atomic(output / "Conversion reports" / report_path,
                             (json.dumps(report, indent=2) + "\n").encode("utf-8"))
                row.update(coverage=coverage, preset=preset.as_posix(),
                           report=report_path.as_posix(), notes=notes)
                if stereo_approximations and routing_mode in {"synth_only", "mono_vocoder_rack"}:
                    try:
                        alternate, alternate_report = convert(path, specs, waves, stereo_alternate=True)
                    except (ValueError, struct.error) as error:
                        row["approximation_error"] = str(error)
                    else:
                        alternate_routing = alternate_report["routing"]
                        if alternate_routing["mode"] == "stereo_approximation" and alternate_routing["mapped_stages"]:
                            alternate_stem = stem.with_name(f"{stem.name} (Stereo approximation)")
                            alternate_preset = Path(label, "Stereo approximation") / alternate_stem.with_name(
                                alternate_stem.name + ".vstpreset")
                            alternate_path = Path(label, "Stereo approximation") / alternate_stem.with_name(
                                alternate_stem.name + ".json")
                            write_atomic(output / "Presets" / alternate_preset,
                                         preset_bytes(alternate, *configuration))
                            write_atomic(output / "Conversion reports" / alternate_path,
                                         (json.dumps(alternate_report, indent=2) + "\n").encode("utf-8"))
                            row["stereo_approximation"] = dict(preset=alternate_preset.as_posix(),
                                                               report=alternate_path.as_posix(),
                                                               notes=alternate_report["notes"])
            manifest.append(row)
    write_atomic(output / "Import coverage.json", (json.dumps(manifest, indent=2) + "\n").encode("utf-8"))
    return manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--pack", action="append", nargs=2, metavar=("NAME", "FOLDER"), required=True)
    parser.add_argument("--bank", type=Path, default=DEFAULT_BANK)
    parser.add_argument("--stereo-approximations", action="store_true",
                        help="also write separately labeled presets for usable stereo paths in complex racks")
    args = parser.parse_args()
    packs = [(label, Path(folder).resolve()) for label, folder in args.pack]
    if len(packs) != len({label.casefold() for label, _ in packs}):
        parser.error("each pack needs a different name")
    for label, folder in packs:
        if (not label or label in {".", ".."} or any(c in label for c in '/\\:<>"|?*')
                or not folder.is_dir() or args.output.resolve().is_relative_to(folder)):
            parser.error("use a simple pack name, an existing input folder and a separate output folder")
    try:
        rows = import_library(packs, args.output, args.bank, stereo_approximations=args.stereo_approximations)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    print(dict(Counter(row["coverage"] for row in rows)))
    if args.stereo_approximations:
        print(f"Stereo approximations: {sum('stereo_approximation' in row for row in rows)}")


if __name__ == "__main__":
    main()
