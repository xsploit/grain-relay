"""Convert a local Malstrom XWV or single-instrument Combinator to a Grain Relay VST3 preset."""
from __future__ import annotations

import argparse
from dataclasses import dataclass
from hashlib import sha256
import json
import math
from pathlib import Path
import re
import struct
from tempfile import NamedTemporaryFile

from cmb_chain import parse_combinator, read_named_properties, xml_properties
from xwv_patch import PARAMETERS, parse_file

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_BANK = Path("Reference.grb")

UNIT = lambda raw: raw / 127
SIGNED = lambda raw: 0.5 + 0.5 * raw / (63 if raw > 0 else 64)
BOOL = lambda raw: float(raw != 0)
CHORUS = "CF-101 Chorus/Flanger"
BV512 = "BV-511 Digital Vocoder"
D11 = "D-11 Foldback Distortion"
COMP01 = "COMP-01 Compressor"
ECHO = "The Echo"
SWEEPER = "se.propellerheads.Sweeper"
QUARTET = "se.propellerheads.Quartet"
AUDIOMATIC = "se.propellerheads.Audiomatic"
AUDIOMATIC_CONTROLS = {
    "Transform": "audiomaticTransform",
    "Input Gain": "audiomaticInput",
    "Volume": "audiomaticOutput",
    "Dry Wet": "audiomaticMix",
}
AUDIOMATIC_PARAMS = ("audiomaticPower", "audiomaticMode", "audiomaticOrder",
                     *AUDIOMATIC_CONTROLS.values())

@dataclass(frozen=True)
class Spec:
    initial: float
    steps: int

FX_TYPES = {
    "Scream 4 Distortion": ("screamEnabled", (
        ("screamDamageOn", BOOL), ("screamDamage", UNIT), ("screamType", None),
        ("screamP1", UNIT), ("screamP2", UNIT), ("screamCut", BOOL),
        ("screamLow", SIGNED), ("screamMid", SIGNED), ("screamHigh", SIGNED),
        ("screamBody", BOOL), ("screamRes", UNIT), ("screamScale", UNIT),
        ("screamAuto", UNIT), ("screamBodyType", None), ("screamMaster", UNIT))),
    CHORUS: ("chorusEnabled", (
        ("chorusDelay", UNIT), ("chorusFeedback", SIGNED), ("chorusRate", UNIT),
        ("chorusDepth", UNIT), ("chorusMode", None), ("chorusSync", BOOL))),
    "PH-90 Phaser": ("phaserEnabled", (
        ("phaserFreq", UNIT), ("phaserWidth", UNIT), ("phaserSplit", UNIT),
        ("phaserRate", UNIT), ("phaserAmount", UNIT), ("phaserFeedback", UNIT),
        ("phaserSync", BOOL))),
    "DDL Digital Delay Line": ("delayEnabled", (
        ("delaySync", BOOL), ("delayTriplet", BOOL), ("delaySteps", lambda raw: (raw - 1) / 15),
        ("delayFeedback", UNIT), ("delayPan", SIGNED), ("delayMix", UNIT))),
    "MClass Stereo StereoImager": ("imagerEnabled", (
        ("imagerLow", SIGNED), ("imagerHigh", SIGNED), ("imagerFrequency", UNIT),
        ("imagerMonitor", None), ("", None))),
    "RV-7 Digital Reverb": ("rv7On", (
        ("rv7Size", SIGNED), ("rv7Damping", SIGNED), ("rv7Decay", UNIT), ("", None), ("rv7Mix", UNIT))),
    "UN-16 Unison": ("unisonOn", (
        ("unisonVoices", None), ("unisonDetune", UNIT), ("unisonMix", UNIT))),
    "MClass Stereo Compressor": ("mCompMode", (
        ("mCompInput", UNIT), ("mCompThreshold", UNIT), ("mCompKnee", BOOL),
        ("mCompRatio", UNIT), ("mCompSolo", BOOL), ("mCompAttack", UNIT),
        ("mCompRelease", UNIT), ("mCompAdapt", BOOL), ("mCompOutput", UNIT))),
    D11: ("d11Enabled", (("d11Amount", UNIT), ("d11Foldback", UNIT))),
    COMP01: ("comp01Mode", (("comp01Ratio", UNIT), ("comp01Threshold", UNIT),
                            ("comp01Attack", UNIT), ("comp01Release", UNIT))),
    "MClass Maximizer": ("limiterEnabled", (
        ("limiterInput", UNIT), ("limiterDetector", BOOL), ("", None),
        ("limiterAttack", None), ("limiterRelease", None), ("limiterOutput", UNIT),
        ("limiterSoftClip", BOOL), ("limiterSoftAmount", UNIT))),
}
FX_ORDER = (
    "Scream 4 Distortion", CHORUS, "PH-90 Phaser",
    "DDL Digital Delay Line", "se.propellerheads.ChannelEQ", "MClass Maximizer",
    "MClass Stereo StereoImager", "RV-7 Digital Reverb", "UN-16 Unison", "RV7000 Reverb",
    "MClass Stereo Compressor", D11, COMP01,
)
FX_POSITION = dict(zip(FX_ORDER, (
    "orderScream", "orderChorus", "orderPhaser", "orderDelay", "orderEq", "orderLimit", "orderImager",
    "rv7Order", "unisonOrder", "rvPlateOrder", "mCompOrder", "d11Order", "comp01Order",
)))
MCLASS_EQ = "MClass High Definition Equalizer"
MCLASS_EQ_SLOTS = 5
SECOND_CHORUS = ("chorus2Enabled", tuple((name.replace("chorus", "chorus2", 1), transform)
                                        for name, transform in FX_TYPES[CHORUS][1]))
SECOND_CHORUS_PARAMS = (SECOND_CHORUS[0], "chorus2Order", *(name for name, _ in SECOND_CHORUS[1]))
BV512_LEVEL_PARAMS = tuple(f"bvBand{i:02}" for i in range(1, 33))
BV512_PARAMS = ("bvEnabled", "bvOrder", "bvBands", "bvShift", *BV512_LEVEL_PARAMS)
VOCODER_PARAMS = ("bvVocoder", "bvEmphasis", "bvAttack", "bvDecay", "bvFreeze", "bvMix", "phaserMonoInput")
BV512_CV_PARAMS = tuple(f"bvCvInput{port:02d}" for port in range(1, 17))
D11_PARAMS = ("d11Enabled", "d11Order", "d11Amount", "d11Foldback")
SWEEPER_DRY_PARAMS = ("sweeperDryOn", "sweeperDryVolume", "sweeperDryOrder")
SWEEPER_FLANGER_FIELDS = (
    ("Freq", "sweeperFreq", float), ("Freq CV Amt", "sweeperFreqCv", float),
    ("Spread", "sweeperSpread", float), ("Feedback", "sweeperFeedback", float),
    ("DryWet", "sweeperWet", float), ("Polarity", "sweeperPolarity", BOOL),
    ("Mute Dry", "sweeperMuteDry", BOOL), ("Stereo Mode", "sweeperStereo", BOOL),
)
SWEEPER_FLANGER_PARAMS = ("sweeperFlanger", "sweeperFreqCvSource",
                          *(name for _, name, _ in SWEEPER_FLANGER_FIELDS))
SWEEPER_PHASER_FIELDS = (
    ("Bandwidth", "sweeperBandwidth", float), ("Phaser Stages", "sweeperPhaserStages", None),
    ("LFO Wave", "sweeperLfoWave", None), ("LFO Rate", "sweeperLfoRate", float),
    ("LFO Freq Mod", "sweeperLfoDepth", float), ("Env Rate", "sweeperEnvelopeRate", float),
    ("Env Freq Mod", "sweeperEnvelopeDepth", float),
)
SWEEPER_CURVE_PARAMS = tuple(f"sweeperCurvePoint{i}" for i in range(1, 6))
ROOM_PARAMS = ("roomMode", "roomOrder", "roomMix", "roomDecay", "roomDamp", "roomHighEq",
               "roomSize", "roomDiffusion", "roomShape", "roomErToLate", "roomErLevel",
               "roomPredelay", "roomModAmount")
CONVOLUTION_PARAMS = ("convolutionMode", "convolutionMix", "convolutionVariant", "convolutionOrder")
QUARTET_CONTROLS = {
    "Chorus Delay": "quartetDelay", "Chorus Depth": "quartetDepth", "Chorus Rate": "quartetRate",
    "Chorus Feedback": "quartetFeedback", "Chorus Width": "quartetWidth", "Chorus DryWet": "quartetMix",
}
QUARTET_PARAMS = ("quartetMode", "quartetStereo", "quartetOrder", *QUARTET_CONTROLS.values())
SYNCHRONOUS = "se.propellerheads.Synchronous"
SYNCHRONOUS_DELAY_CONTROLS = (
    ("Delay  Amount", "synchronousDelayAmount", float),
    ("Delay Feedback", "synchronousDelayFeedback", float),
    ("Delay Synched Time", "synchronousDelayDivision", None),
    ("Master Level", "synchronousDelayMaster", float),
)
SYNCHRONOUS_PARAMS = ("synchronousDelayEnabled", "synchronousDelayOrder",
                      *(target for _, target, _ in SYNCHRONOUS_DELAY_CONTROLS))
SYNCHRONOUS_ROOM_CONTROLS = (
    ("DryWet", "synchronousFilterVerbMix"), ("Reverb Amount", "synchronousFilterVerbAmount"),
    ("Reverb Decay", "synchronousFilterVerbDecay"),
)
SYNCHRONOUS_RESONANCE_STEPS = tuple(f"synchronousResonanceStep{index:02d}" for index in range(1, 33))
SYNCHRONOUS_ROOM_PARAMS = ("synchronousFilterVerbEnabled", "synchronousFilterVerbOrder",
                           *(target for _, target in SYNCHRONOUS_ROOM_CONTROLS), *SYNCHRONOUS_RESONANCE_STEPS)
ECHO_CONTROLS = (
    ("Dry-Wet Balance", "echoWet", UNIT), ("Feedback", "echoFeedback", UNIT),
    ("Right Ch Feedback Offset", "echoRightFeedback", lambda raw: (raw + 64) / 127),
    ("Delay Time", "echoTime", UNIT), ("Right Ch Time Offset", "echoRightTime", lambda raw: (raw + 64) / 127),
    ("Sync", "echoSync", BOOL), ("Keep Pitch", "echoKeepPitch", BOOL),
    ("Diffuse On", "echoDiffuse", BOOL), ("Diffuse Spread", "echoDiffuseSpread", UNIT),
    ("Diffuse Amount", "echoDiffuseAmount", UNIT), ("Drive Amount", "echoDrive", UNIT),
    ("Drive Type", "echoTubeDrive", lambda raw: float(raw == 0)),
    ("Filter On", "echoFilter", BOOL), ("Filter Frequency", "echoFrequency", UNIT),
    ("Filter Resonance", "echoResonance", UNIT), ("Ducking", "echoDucking", UNIT),
    ("Filter Frequency Modulation Input", "echoFilterCvAmount", UNIT),
    ("Envelope", "echoEnvelope", lambda raw: (raw + 64) / 127),
    ("Wobble", "echoWobble", UNIT), ("LFO Rate", "echoLfoRate", UNIT), ("LFO Amount", "echoLfoAmount", UNIT),
)
ECHO_PARAMS = ("echoMode", "echoOrder", "echoFilterCvSource",
               *(target for _, target, _ in ECHO_CONTROLS))
ECHO_INPUT_CONTROLS = (
    ("Trig", "echoTrigger", BOOL), ("Roll Enabled", "echoRoll", UNIT),
    ("Delay Time Modulation Input", "echoDelayCvAmount", UNIT),
)
ECHO_CV_PORTS = {0: "echoTriggerCvSource", 1: "echoRollCvSource",
                 2: "echoDelayCvSource", 3: "echoFilterCvSource"}
# Digests of sorted native byte and integer controls for the measured responses.
THEATRE_REAR_VARIANTS = {
    "e37d8926ac39cf1f829c0fa708c74add24503176816d00c447fabb91f072a50b": ("MM05", 0),
    "d53b110b3b186e8119d0ae6ba2d24573da1d5d2ef867256f45777f41e9ea7197": ("MM07", 1),
    "1d1a9e9d4c91772ea09e974401b226d7cdb763c61898252984453ec6fbacf9af": ("MM08", 2),
}
RV7000_ALGORITHMS = ("Small Space", "Room", "Hall", "Arena", "Plate", "Spring", "Echo", "Multi Tap", "Reverse",
                     "Convolution")
NATIVE_OFF_MODES = {"DDL Digital Delay Line", "RV7000 Reverb", "MClass Stereo Compressor", BV512, D11, COMP01}
FX_SWITCHES = (tuple(name for name, _ in FX_TYPES.values())
               + ("eqEnabled", "riffMacroEnabled", "chorus2Enabled", "bvEnabled", "stereoSwapOn", "sweeperDryOn",
                  "roomMode", "convolutionMode", "quartetMode", "synchronousDelayEnabled", "echoMode")
               + tuple(f"mEq{i}On" for i in range(1, MCLASS_EQ_SLOTS + 1)))
AUDIO_CABLE = 0x01000000
AUXILIARY_CABLE = 0x01000002
RACK_MACRO_SOURCES = {
    1: ("rackRotary1", 2), 2: ("rackRotary2", 3), 3: ("rackRotary3", 4), 4: ("rackRotary4", 5),
    33: ("rackSwitch1", 34), 34: ("rackSwitch2", 35), 66: ("modWheel", None),
}
# Values and bit layout mirror src/rack_macros.h. Keep original integer endpoints.
RACK_UNIT, RACK_SIGNED, RACK_CHOICE, RACK_BYPASS, RACK_POWER, RACK_FIXED = range(6)
RACK_SYNTH_DESTINATIONS = {
    1001: ("shapeA", RACK_CHOICE), 1002: ("rateA", RACK_UNIT),
    1006: ("modPitch", RACK_SIGNED), 1008: ("modShift", RACK_SIGNED),
    1011: ("rateB", RACK_UNIT), 1018: ("modMotion", RACK_SIGNED),
    1020: ("indexB", RACK_UNIT), 1032: ("indexA", RACK_UNIT),
    1033: ("motionA", RACK_SIGNED), 1037: ("shiftA", RACK_SIGNED),
    1039: ("decayA", RACK_UNIT), 1045: ("cutoffB", RACK_UNIT),
    1057: ("cutoffA", RACK_UNIT), 1063: ("drive", RACK_UNIT), 1082: ("refLegato", RACK_CHOICE),
}

def rack_destination(device, stage, tag):
    kind = device["type"]
    if kind == "XWave Synth":
        return RACK_SYNTH_DESTINATIONS.get(tag)
    if stage is None:
        return None
    if kind == SYNCHRONOUS:
        if stage["implementation"] == "synchronous_filter_verb" and tag == 3420:
            return ("synchronousFilterVerbMix", RACK_FIXED)
        if stage["implementation"] == "synchronous_delay" and tag == 3160:
            return ("synchronousDelayAmount", RACK_FIXED)
        return None
    simple = {
        BV512: {1000: ("bvEnabled", RACK_POWER), 1008: ("bvMix", RACK_UNIT)},
        "PH-90 Phaser": {1000: ("phaserEnabled", RACK_BYPASS), 1001: ("phaserFreq", RACK_UNIT)},
        "Scream 4 Distortion": {1009: ("screamHigh", RACK_SIGNED), 1010: ("screamBody", RACK_CHOICE),
                               1015: ("screamMaster", RACK_UNIT)},
        SWEEPER: {3150: ("sweeperFeedback", RACK_FIXED), 3186: ("sweeperWet", RACK_FIXED)},
        QUARTET: {3151: ("quartetMix", RACK_FIXED)},
        ECHO: {3171: ("echoWet", RACK_UNIT)},
    }
    if kind == CHORUS:
        prefix = "chorus2" if stage.get("slot") == 2 else "chorus"
        return {1000: (prefix + "Enabled", RACK_BYPASS), 1002: (prefix + "Feedback", RACK_SIGNED)}.get(tag)
    if kind == "RV7000 Reverb":
        algorithm = device["patch_parameters"].get("byte", {}).get(10)
        if algorithm == 9:
            if stage.get("native_variant") == "MM07" and tag in (1002, 1004):
                return {1002: ("convolutionDecay", RACK_UNIT),
                        1004: ("convolutionHighEq", RACK_SIGNED)}[tag]
            return {1001: ("convolutionMix", RACK_UNIT)}.get(tag)
        prefix = {1: "room", 4: "rvPlate"}.get(algorithm)
        if prefix:
            return {1001: (prefix + "Mix", RACK_UNIT), 1002: (prefix + "Decay", RACK_UNIT),
                    1004: (prefix + "HighEq", RACK_SIGNED)}.get(tag)
    if kind == MCLASS_EQ and tag == 1012:
        return f"mEq{stage['slot']}HiGain", RACK_SIGNED
    return simple.get(kind, {}).get(tag)

def number(expression):
    def atom(token):
        raw = token.strip().removesuffix("f")
        if not re.fullmatch(r"[+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?", raw):
            raise ValueError(f"unsupported ParamSpec numeric literal {token!r}")
        return float(raw)
    terms = expression.split("/")
    if len(terms) == 1:
        return atom(terms[0])
    if len(terms) == 2:
        return atom(terms[0]) / atom(terms[1])
    raise ValueError(f"unsupported ParamSpec expression {expression!r}")

def read_specs(path):
    source = re.sub(r"//[^\n]*|/\*.*?\*/", "", path.read_text(encoding="utf-8"), flags=re.S)
    declaration = re.search(r"enum\s+Param\s*:[^{]+\{([^}]*)\}", source)
    table = re.search(r"\bspecs\s*\{\{(.*?)\}\};", source, re.S)
    if declaration is None or table is None:
        raise ValueError("unable to locate Grain Relay Param and ParamSpec declarations")
    names = [name.strip() for name in declaration[1].split(",") if name.strip()]
    if names.pop() != "paramCount" or any(not name.isidentifier() for name in names):
        raise ValueError("Grain Relay Param declarations must be consecutive identifiers")
    entries = re.findall(r'\{\s*"[^"]*"\s*,\s*([^{}]*)\}', table[1])
    if len(entries) != len(names):
        raise ValueError("Grain Relay parameter IDs and specifications differ in count")
    specs = {}
    for name, entry in zip(names, entries):
        fields = entry.split(",")
        specs[name] = Spec(number(fields[0]), int(number(fields[1])) if len(fields) > 1 else 0)
    return specs

def read_preset_configuration(root):
    plugin_h = (root / "src/plugin.h").read_text(encoding="utf-8")
    plugin_cpp = (root / "src/plugin.cpp").read_text(encoding="utf-8")
    fields = re.search(r"\bprocessorUid\s*\{([^}]+)\}", plugin_h)
    if fields is None:
        raise ValueError("unable to locate Grain Relay processorUid")
    # FUID::from4Int + FUID::toString reconstruct the original four integers on Windows.
    class_id = "".join(f"{int(field.strip(), 0):08X}" for field in fields[1].split(","))
    if len(class_id) != 32:
        raise ValueError("invalid VST3 processor FUID")
    codes = []
    for name in ("stateMagic", "stateVersion"):
        field = re.search(rf"\b{name}\s*=\s*(0x[0-9A-Fa-f]+|\d+)\s*;", plugin_cpp)
        if field is None:
            raise ValueError(f"unable to locate {name}")
        codes.append(int(field[1], 0))
    return class_id, *codes

def read_bank_names(path):
    names = {}
    with path.open("rb") as stream:
        header = stream.read(8)
        if header != struct.pack("<4sI", b"GRB1", 82):
            raise ValueError(f"{path.name} has an unsupported bank version")
        file_size = path.stat().st_size
        for index in range(82):
            row = stream.read(92)
            if len(row) != 92:
                raise ValueError("truncated reference bank header")
            name = row[:64].split(b"\0", 1)[0].decode("ascii")
            frames, = struct.unpack_from("<I", row, 88)
            if not name or name in names or frames == 0:
                raise ValueError("invalid reference bank wave record")
            names[name] = index
            stream.seek(17 * (28 + 512) + 2 * frames, 1)
            if stream.tell() >= file_size:
                raise ValueError("truncated reference bank wave")
        if stream.read(4) != struct.pack("<I", 32):
            raise ValueError("missing reference modulator curves")
    return names

class Conversion:
    def __init__(self, specs, waves):
        self.specs = specs
        self.waves = waves
        self.settings = {name: self.normalize(spec, spec.initial) for name, spec in specs.items()}
        self.mapped = set()
        self.notes = []
        self.routing = None

    @staticmethod
    def normalize(spec, value):
        value = min(1.0, max(0.0, value))
        if spec.steps:
            value = math.floor(value * spec.steps + 0.5) / spec.steps
        return value

    def set(self, name, value, transform=UNIT, optional=False):
        if name not in self.specs:
            if optional:
                self.notes.append(f"Plug-in build lacks parameter {name}.")
                return
            raise ValueError(f"plug-in build lacks required parameter {name}")
        if transform is None:
            steps = self.specs[name].steps
            if not steps:
                raise ValueError(f"{name} needs a discrete ParamSpec")
            value /= steps
        else:
            value = transform(value)
        if not 0.0 <= value <= 1.0:
            raise ValueError(f"{name} mapped outside its range ({value})")
        self.settings[name] = self.normalize(self.specs[name], value)
        self.mapped.add(name)

    def synth(self, patch):
        controls = patch["parameters"]
        self.set("soundSource", 1, None)
        missing = [name for name, raw in zip(PARAMETERS, patch["raw"]) if raw is None]
        if missing:
            self.notes.append(f"XWave controls absent from the patch use Grain Relay defaults: {', '.join(missing)}.")
        for name in controls:
            if name.startswith("parameter_"):
                self.notes.append(f"XWave control {name} has no matching Grain Relay parameter.")

        def assign(source, target, transform=UNIT):
            if source in controls:
                self.set(target, controls[source], transform)

        for side in ("a", "b"):
            cap = side.upper()
            wave = patch[f"wave_{side}"]
            prefix = f"osc_{side}_"
            if wave is None:
                if controls.get(prefix + "on", 1):
                    raise ValueError(f"enabled oscillator {cap} has no wave reference")
                self.notes.append(f"Oscillator {cap} was off and has no wave reference.")
            elif wave not in self.waves:
                raise ValueError(f"wave {wave!r} is missing from the reference bank")
            else:
                self.set(f"refWave{cap}", self.waves[wave], None)
            for key, name, transform in (
                ("on", "refOn", BOOL), ("index", "index", UNIT), ("motion", "motion", SIGNED),
                ("shift", "shift", SIGNED), ("octave", "octave", None),
                ("semitone", "coarse", lambda raw: (raw + 12) / 24),
                ("cent", "fine", lambda raw: (raw + 50) / 100), ("level", "level", UNIT),
                ("attack", "attack", UNIT), ("decay", "decay", UNIT),
                ("sustain", "sustain", UNIT), ("release", "release", UNIT),
            ):
                assign(prefix + key, name + cap, transform)
            prefix = f"mod_{side}_"
            for key, name, transform in (
                ("on", "modOn", BOOL), ("curve", "shape", None), ("rate", "rate", UNIT),
                ("one_shot", "oneShot", BOOL), ("sync", "sync", BOOL), ("target", "scope", None),
            ):
                assign(prefix + key, name + cap, transform)
            prefix = f"filter_{side}_"
            if prefix + "on" in controls and (not controls[prefix + "on"] or prefix + "mode" in controls):
                self.set("fMode" + cap, 1 + controls[prefix + "mode"] if controls[prefix + "on"] else 0, None)
            for key, name, transform in (
                ("freq", "cutoff", UNIT), ("res", "res", UNIT),
                ("env_on", "env", BOOL), ("key_track", "track", BOOL),
            ):
                assign(prefix + key, name + cap, transform)
        if "shaper_on" in controls and (not controls["shaper_on"] or "shaper_mode" in controls):
            self.set("shaper", 1 + controls["shaper_mode"] if controls["shaper_on"] else 0, None)
        for source, target, transform in (
            ("mod_a_to_pitch", "modPitch", SIGNED), ("mod_a_to_index", "modIndex", SIGNED),
            ("mod_a_to_shift", "modShift", SIGNED), ("mod_b_to_level", "modLevel", SIGNED),
            ("mod_b_to_filter", "modCutoff", SIGNED), ("mod_b_to_motion", "modMotion", SIGNED),
            ("mod_b_to_mod_a", "modCross", SIGNED),
            ("filter_env_attack", "attackF", UNIT), ("filter_env_decay", "decayF", UNIT),
            ("filter_env_sustain", "sustainF", UNIT), ("filter_env_release", "releaseF", UNIT),
            ("filter_env_amount", "refEnvAmount", UNIT), ("filter_env_invert", "envInvert", BOOL),
            ("shaper_amount", "drive", UNIT),
            ("velocity_target", "velocityScope", None), ("velocity_to_level_a", "refVelocityA", SIGNED),
            ("velocity_to_level_b", "refVelocityB", SIGNED), ("velocity_to_attack", "velocityAttack", SIGNED),
            ("velocity_to_shift", "velocityShift", SIGNED), ("velocity_to_filter_env", "velocityEnv", SIGNED),
            ("velocity_to_modulator", "velocityMod", SIGNED), ("wheel_target", "wheelScope", None),
            ("wheel_to_index", "wheelIndex", SIGNED), ("wheel_to_shift", "wheelShift", SIGNED),
            ("wheel_to_filter", "wheelFilter", SIGNED), ("wheel_to_modulator", "wheelMod", SIGNED),
            ("route_b_to_filter_b", "routeBFilter", BOOL), ("route_a_to_filter_b", "routeAFilter", BOOL),
            ("route_a_to_shaper", "routeAShaper", BOOL), ("route_filter_b_to_shaper", "routeIntoShaper", BOOL),
            ("polyphony", "voices", lambda raw: (raw - 1) / 15), ("portamento", "glide", UNIT),
            ("legato", "refLegato", BOOL), ("pitch_bend_range", "refBendRange", None),
            ("master_level", "gain", UNIT), ("spread", "spread", UNIT),
        ):
            assign(source, target, transform)

    def effects(self, chain, synth, allow_stereo_approximation=False, *, stereo_alternate=False):
        has_bv = all(name in self.specs for name in BV512_PARAMS)
        has_d11 = all(name in self.specs for name in D11_PARAMS)
        has_chorus_two = all(name in self.specs for name in SECOND_CHORUS_PARAMS)
        can_swap = has_bv and "stereoSwapOn" in self.specs and "stereoSwapOrder" in self.specs
        route = serial_audio_route(chain, synth, can_swap)
        ordered, swap = route if route is not None else (None, None)
        losses = []
        live = [wire for wire in chain["cables"] if wire["flags"] == AUXILIARY_CABLE]
        mapped_cv = []
        mode = "serial"
        vocoder = None
        mono_phaser = None
        if ordered is None and not stereo_alternate and has_bv and all(name in self.specs for name in VOCODER_PARAMS):
            mixed = mono_vocoder_route(chain, synth)
            if mixed is not None:
                ordered, vocoder, mono_phaser = mixed
                mode = "mono_vocoder_rack"
        if ordered is None and (allow_stereo_approximation or stereo_alternate):
            approximation = stereo_approximation_devices(chain, synth, has_bv, has_d11)
            if approximation is not None:
                ordered, losses = approximation
                mode = "stereo_approximation"
                self.notes.append("Stereo approximation using the saved cable order and the available inserts.")
                self.notes.extend(loss["description"] for loss in losses)
        if ordered is None:
            self.routing = {"mode": "synth_only", "cabled_stages": [], "mapped_stages": [], "losses": []}
            self.notes.append("This rack uses routing beyond a single stereo chain. Imported its Malström controls.")
            self.notes.extend(f"Rack device {device['name']!r} ({device['type']}) omitted."
                              for device in chain["devices"] if device["id"] != synth["id"])
            return
        mapped_stages = []
        self.routing = {"mode": mode, "cabled_stages": [stage_identity(device) for device in ordered],
                        "mapped_stages": mapped_stages, "losses": losses}
        seen = set()
        position = 0
        mclass_eq_count = 0
        chorus_two_used = False
        for device in ordered:
            kind = device["type"]
            if swap and swap["before_device"] == device["id"]:
                if position >= 15:
                    self.notes.append("The crossed stereo hop and its following EQ exceed this build's 16 positions.")
                    break
                self.set("stereoSwapOn", 1, BOOL)
                self.set("stereoSwapOrder", position, None)
                self.routing["stereo_swap"] = dict(swap, position=position)
                position += 1
            if position > 15:
                self.notes.append(f"Rack device {device['name']!r} ({kind}) exceeds this build's 16 positions.")
                continue
            if kind == ECHO and kind not in seen and all(name in self.specs for name in ECHO_PARAMS):
                implementation, wires = self.echo(device, chain, synth, position)
                if implementation:
                    mapped_cv.extend(wires)
                    mapped_stages.append(dict(stage_identity(device, position), implementation=implementation))
                    seen.add(kind)
                    position += 1
                    continue
            if kind == SWEEPER and kind not in seen and all(name in self.specs for name in SWEEPER_DRY_PARAMS):
                implementation, wires = self.sweeper(device, chain, synth, position)
                if implementation:
                    mapped_cv.extend(wires)
                    mapped_stages.append(dict(stage_identity(device, position), implementation=implementation))
                    seen.add(kind)
                    position += 1
                    continue
            if kind == QUARTET and all(name in self.specs for name in QUARTET_PARAMS):
                if kind in seen:
                    self.notes.append(f"Repeated Quartet {device['name']!r} omitted. This build has one Quartet Chorus slot.")
                elif self.quartet(device, chain, position):
                    seen.add(kind)
                    stage = dict(stage_identity(device, position), implementation="quartet")
                    stage["saved_mode"] = device["properties"]["custom_properties"]["builtin_onoffbypass"]
                    mapped_stages.append(stage)
                    position += 1
                continue
            if kind == SYNCHRONOUS and all(name in self.specs for name in SYNCHRONOUS_PARAMS):
                if kind in seen:
                    self.notes.append(f"Repeated Synchronous {device['name']!r} omitted. This build has one slot.")
                else:
                    implementation = self.synchronous(device, chain, position)
                    if implementation:
                        mapped_stages.append(dict(stage_identity(device, position), implementation=implementation))
                        seen.add(kind)
                        position += 1
                continue
            if kind == AUDIOMATIC and all(name in self.specs for name in AUDIOMATIC_PARAMS):
                if kind in seen:
                    self.notes.append(f"Repeated Audiomatic {device['name']!r} omitted. This build has one slot.")
                elif self.audiomatic(device, chain, position):
                    mapped_stages.append(dict(stage_identity(device, position), implementation="audiomatic"))
                    seen.add(kind)
                    position += 1
                continue
            supported = (kind != D11 or has_d11) and (kind != COMP01 or "comp01Mode" in self.specs)
            if (kind in FX_TYPES and supported) or kind in {MCLASS_EQ, "RV7000 Reverb"} or (kind == BV512 and has_bv):
                patch = device.get("patch_parameters", {})
                controls = device.get("device_parameters", {})
                if "byte" not in patch or "unparsed_hex" in controls:
                    self.notes.append(f"Unreadable saved controls for {device['name']!r} ({kind}). Stage omitted.")
                    continue
                if controls.get("byte", {}).get(0, 1) == 0 and kind not in NATIVE_OFF_MODES:
                    self.notes.append(f"Off mode for {device['name']!r} ({kind}) is unavailable. Stage bypassed.")
            if kind == MCLASS_EQ and mclass_eq_count < MCLASS_EQ_SLOTS:
                mclass_eq_count += 1
                self.mclass_eq(device, mclass_eq_count, position)
                mapped_stages.append(dict(stage_identity(device, position), slot=mclass_eq_count))
                position += 1
                continue
            if kind == MCLASS_EQ:
                self.notes.append(f"EQ {device['name']!r} omitted. This build has {MCLASS_EQ_SLOTS} MClass EQ slots.")
                continue
            if kind == BV512 and has_bv:
                if kind in seen:
                    self.notes.append(f"Repeated BV512 {device['name']!r} omitted. This build has one BV512 EQ slot.")
                elif self.bv512(device, position, vocoder=device["id"] == vocoder):
                    if device["id"] == vocoder and all(name in self.specs for name in BV512_CV_PARAMS):
                        feedback = self.bv512_self_cv(vocoder, live)
                        if feedback:
                            mapped_cv.extend(feedback)
                            self.routing["bv512_self_cv_timing"] = "current_block"
                    seen.add(kind)
                    mapped_stages.append(stage_identity(device, position))
                    position += 1
                continue
            if (kind == "RV7000 Reverb" and device["patch_parameters"]["byte"].get(10) == 1 and
                    all(name in self.specs for name in ROOM_PARAMS)):
                if "RV7000 Room" in seen:
                    self.notes.append(f"Repeated RV7000 Room {device['name']!r} omitted. This build has one Room slot.")
                elif self.room(device, position):
                    seen.add("RV7000 Room")
                    mapped_stages.append(dict(stage_identity(device, position), implementation="room"))
                    position += 1
                continue
            if (kind == "RV7000 Reverb" and device["patch_parameters"]["byte"].get(10) == 9 and
                    all(name in self.specs for name in CONVOLUTION_PARAMS)):
                if "RV7000 Convolution" in seen:
                    self.notes.append(f"Repeated RV7000 Convolution {device['name']!r} omitted. This build has one Convolution slot.")
                elif variant := self.convolution(device, position, chain.get("theatre_rear_factory_reference", False)):
                    seen.add("RV7000 Convolution")
                    mapped_stages.append(dict(stage_identity(device, position), implementation="convolution",
                                              native_variant=variant))
                    position += 1
                continue
            if kind not in FX_POSITION or not supported:
                saved_mode = device.get("device_parameters", {}).get("byte", {}).get(0)
                if saved_mode == 2:
                    self.notes.append(f"Unsupported rack device {device['name']!r} ({kind}) was saved bypassed.")
                else:
                    self.notes.append(f"Unsupported rack device {device['name']!r} ({kind}) omitted.")
                continue
            if kind in seen:
                if kind == CHORUS and has_chorus_two and not chorus_two_used:
                    self.set("chorus2Order", position, None)
                    self.effect(device, control_slot=SECOND_CHORUS)
                    mapped_stages.append(dict(stage_identity(device, position), slot=2))
                    chorus_two_used = True
                    position += 1
                    continue
                slots = "Both connected slots are in use." if kind == CHORUS and chorus_two_used else (
                    "The first connected instance uses this build's only slot.")
                self.notes.append(f"Repeated stage {device['name']!r} ({kind}) omitted. "
                                  + slots)
                continue
            self.set(FX_POSITION[kind], position, None, optional=True)
            seen.add(kind)
            if self.effect(device):
                if device["id"] == mono_phaser:
                    self.set("phaserMonoInput", 1, BOOL)
                mapped_stages.append(stage_identity(device, position))
            position += 1
        if mapped_cv:
            self.routing["mapped_cv"] = mapped_cv
        unmapped_cv = [wire for wire in live if wire not in mapped_cv]
        if unmapped_cv:
            description = f"The importer does not recreate {len(unmapped_cv)} effect CV connections."
            losses.append(dict(kind="unmapped_cv", cables=unmapped_cv, description=description))
            self.notes.append(description)
        if "mixedReturnSource" in self.specs:
            self.mixed_return(chain, mapped_stages, mode)

    def mixed_return(self, chain, stages, mode):
        wires = [wire for wire in chain["cables"] if wire["destination"] == chain["combinator_id"]
                 and wire["flags"] == AUDIO_CABLE]
        ports = sorted((wire["source_port"], wire["destination_port"], wire["signal"]) for wire in wires)
        if ports != [(0, 2, 1), (1, 3, 1)]:
            return
        level = chain.get("parameters", {}).get("byte", {}).get(78)
        info = dict(ports=[2, 3], level=level)
        self.routing["mixed_return"] = info
        if (mode == "stereo_approximation" or level != 100 or not stages or
                any(wire["source"] != stages[-1]["id"] for wire in wires)):
            return
        last = stages[-1]
        kind = last["type"]
        if kind == "RV7000 Reverb" and last.get("implementation") == "room":
            source = 1
        elif kind == SWEEPER and last.get("implementation") == "flanger":
            source = 2
        elif kind == MCLASS_EQ:
            source = 2 + last["slot"]
        else:
            return
        self.set("mixedReturnSource", source, None)
        info["mapped_source"] = last["id"]

    def mclass_eq(self, device, slot, position):
        prefix = f"mEq{slot}"
        active = device["device_parameters"].get("byte", {}).get(0, 1) == 1
        raw = device["patch_parameters"].get("byte", {})
        frequencies = device["patch_parameters"].get("integer", {})
        self.set(prefix + "On", active, BOOL)
        self.set(prefix + "Order", position, None)
        self.set(prefix + "Cut", raw.get(1, 0), BOOL)
        for i, band in enumerate(("Lo", "P1", "P2", "Hi")):
            control = prefix + band
            offset = 2 + 3 * i
            self.set(control + "On", raw.get(offset, 0), BOOL)
            self.set(control + "Freq", frequencies.get(i, 500), lambda value: value / 1000)
            self.set(control + "Gain", raw.get(offset + 1, 0), SIGNED)
            self.set(control + "Q", raw.get(offset + 2, 64 if i in (1, 2) else 20))

    def echo(self, device, chain, synth, position):
        controls = {}
        for section in ("device_parameters", "patch_parameters"):
            controls.update(read_named_properties(device.get(section, {})))
        mode = controls.get("Enabled")
        cv = [wire for wire in chain["cables"] if wire["flags"] == AUXILIARY_CABLE
              and wire["destination"] == device["id"]]
        ports = {wire["destination_port"] for wire in cv}
        valid_cv = len(ports) == len(cv) and all(ECHO_CV_PORTS.get(port) in self.specs for port in ports)
        valid_cv = valid_cv and all(wire["source"] == synth["id"] and wire["source_port"] in (0, 1, 2) for wire in cv)
        if mode not in (0, 1, 2) or any(prop not in controls for prop, _, _ in ECHO_CONTROLS):
            return None, []
        drive = controls["Drive Type"]
        ping_pong = controls.get("Ping-Pong Mode", 0)
        input_mode = controls.get("Input Mode")
        has_input_modes = "echoInputMode" in self.specs
        has_ping_pong = "echoPingPong" in self.specs and "echoPingPongPan" in self.specs
        has_drive = "echoDriveType" in self.specs
        input_supported = input_mode == 2 or (input_mode in (0, 1) and has_input_modes)
        supported = (valid_cv and input_supported and drive in (0, 1, 2, 3)
                     and (not ping_pong or has_ping_pong) and (drive not in (1, 2) or has_drive))
        if mode == 1 and not supported:
            self.notes.append(f"The Echo {device['name']!r} uses an active configuration outside the measured Echo profiles.")
            return None, []
        self.set("echoMode", {0: 2, 1: 1, 2: 0}[mode], None)
        self.set("echoOrder", position, None)
        for prop, target, transform in ECHO_CONTROLS:
            self.set(target, controls[prop], transform)
        if has_input_modes and input_mode in (0, 1, 2):
            self.set("echoInputMode", 2 - input_mode, None)
        for prop, target, transform in ECHO_INPUT_CONTROLS:
            if prop in controls and target in self.specs:
                self.set(target, controls[prop], transform)
        if has_ping_pong:
            self.set("echoPingPong", ping_pong, BOOL)
            self.set("echoPingPongPan", controls.get("Ping-Pong Pan", 0) + 64, UNIT)
        if drive in (1, 2) and has_drive:
            self.set("echoDriveType", drive + 1, None)
        if valid_cv:
            for wire in cv:
                self.set(ECHO_CV_PORTS[wire["destination_port"]], 1 + wire["source_port"], None)
        algorithm = {0: "tube_delay", 1: "distortion_delay", 2: "overdrive_delay", 3: "gentle_doubler"}.get(drive)
        return {0: "off", 1: algorithm, 2: "bypass"}[mode], cv if valid_cv else []

    def sweeper(self, device, chain, synth, position):
        controls = device.get("properties", {}).get("custom_properties", {})
        cv = [wire for wire in chain["cables"]
              if wire["flags"] == AUXILIARY_CABLE and wire["destination"] == device["id"]]
        valid_cv = len(cv) <= 1 and all(wire["source"] == synth["id"] and
            wire["source_port"] in (0, 1, 2) and wire["destination_port"] == 0 for wire in cv)
        volume = controls.get("Volume")
        if (controls.get("builtin_onoffbypass") != 1 or not isinstance(volume, (int, float))
                or not 0 <= volume <= 1):
            return None, []
        common = (all(name in self.specs for name in SWEEPER_FLANGER_PARAMS)
                  and all(prop in controls for prop, _, _ in SWEEPER_FLANGER_FIELDS) and valid_cv)
        neutral = (controls.get("LFO Amp Mod") == .5 and controls.get("Env Amp Mod") == .5 and
                   controls.get("Trig On") == 0 and controls.get("Rate Mod") == 0)
        curve = controls.get("CurveEnv0")
        phaser = (common and neutral and controls.get("Type") == 0 and
                  controls.get("ModType") == 1 and controls.get("LFO Wave") in (0, 1) and
                  all(controls.get(k) == 0 for k in ("BeatSync", "LFO Sync", "Env Loop")) and
                  all(prop in controls and name in self.specs for prop, name, _ in SWEEPER_PHASER_FIELDS) and
                  all(name in self.specs for name in SWEEPER_CURVE_PARAMS) and
                  isinstance(curve, str) and re.fullmatch("[0-9A-Fa-f]{30}", curve))
        flanger = (common and neutral and controls.get("Type") == 1 and
                   controls.get("LFO Freq Mod") == .5 and controls.get("Env Freq Mod") == .5)
        dry_only = controls.get("DryWet") == 0 and controls.get("Mute Dry") == 0
        if not (phaser or flanger or dry_only):
            return None, []
        self.set("sweeperDryOn", 1, BOOL)
        self.set("sweeperDryVolume", volume, float)
        self.set("sweeperDryOrder", position, None)
        if not (phaser or flanger):
            self.notes.append("Imported the saved Sweeper dry output. The wet effect controls remain unavailable.")
            return "dry_output", []
        self.set("sweeperFlanger", self.specs["sweeperFlanger"].steps if flanger else 1, None)
        fields = SWEEPER_FLANGER_FIELDS + (SWEEPER_PHASER_FIELDS if phaser else ())
        for prop, name, transform in fields:
            self.set(name, controls[prop], transform)
        if phaser:
            for point, name in enumerate(SWEEPER_CURVE_PARAMS):
                raw = int(curve[6*point:6*(point+1)], 16)
                self.set(name, raw / (1 << 24), float)
        if cv:
            self.set("sweeperFreqCvSource", 1+cv[0]["source_port"], None)
        return ("phaser" if phaser else "flanger"), cv

    def effect(self, device, control_slot=None):
        kind = device["type"]
        if kind == "RV7000 Reverb":
            return self.plate(device)
        if kind == "se.propellerheads.ChannelEQ":
            values = device.get("properties", {}).get("custom_properties", {})
            if not values:
                self.notes.append("Unreadable saved Channel EQ controls. Stage omitted.")
                return False
            for prop, name, transform in (
                ("HPF On", "eqHighpass", BOOL), ("HPF Frequency", "eqHighpassFreq", float),
                ("HF Gain", "eqHighShelfGain", float), ("HF Frequency", "eqHighShelfFreq", float),
            ):
                if prop in values:
                    self.set(name, values[prop], transform, optional=True)
            if "HF Gain" in values:
                self.set("eqHighShelf", values["HF Gain"] != 0.5 and not values.get("HF Bell On"), BOOL, optional=True)
            enabled = values.get("builtin_onoffbypass", 1) == 1
            if values.get("builtin_onoffbypass") == 0:
                self.notes.append("Channel EQ Off mode is unavailable. Stage bypassed.")
            self.set("eqEnabled", enabled, BOOL, optional=True)
            if enabled:
                if values.get("LPF On"):
                    self.notes.append("Channel EQ low-pass filter omitted.")
                for band in ("LF", "LMF", "HMF"):
                    if values.get(f"{band} Gain", 0.5) != 0.5:
                        self.notes.append(f"Channel EQ {band} band omitted.")
                if values.get("HF Bell On") and values.get("HF Gain", 0.5) != 0.5:
                    self.notes.append("Channel EQ high-frequency bell omitted.")
                if values.get("E Mode On"):
                    self.notes.append("Channel EQ E mode omitted.")
                if values.get("Gain", 0.5) != 0.5:
                    self.notes.append("Channel EQ output gain omitted.")
            return True
        switch, controls = control_slot or FX_TYPES[kind]
        mode = device["device_parameters"].get("byte", {}).get(0, 1)
        active = mode == 1
        raw = device["patch_parameters"].get("byte", {})
        if kind in (D11, COMP01) and (mode not in (0, 1, 2) or any(
                index not in raw for index in range(1, len(controls)+1))):
            self.notes.append(f"Unreadable saved controls for {device['name']!r} ({kind}). Stage omitted.")
            return False
        for index, (name, transform) in enumerate(controls, 1):
            if name and index in raw:
                self.set(name, raw[index], transform, optional=True)
        if kind == "RV-7 Digital Reverb":
            algorithm = raw.get(4, 0)
            if 0 <= algorithm <= 9:
                self.set("rv7Algorithm", algorithm, None)
            else:
                self.notes.append(f"Unknown RV-7 algorithm {algorithm} omitted.")
                self.set(switch, 0, BOOL, optional=True)
                return False
        if kind == "DDL Digital Delay Line":
            ms = device["patch_parameters"].get("integer", {}).get(0, 500)
            self.set("delayTime", ms, lambda raw: (raw - 1) / 1999, optional=True)
            self.set(switch, {0: 2, 1: 1, 2: 0}.get(mode, 0), None)
            return True
        if kind == "MClass Maximizer" and raw.get(3, 0):
            self.notes.append("The Maximizer lookahead setting is unavailable. Imported the remaining limiter controls.")
        if kind in {"MClass Stereo Compressor", D11, COMP01}:
            self.set(switch, {0: 2, 1: 1, 2: 0}.get(mode, 0), None)
            return True
        if switch == "screamEnabled" and self.specs[switch].steps == 2:
            self.set(switch, {0: 1, 1: 2, 2: 0}.get(mode, 0), None)
            return True
        self.set(switch, active, BOOL, optional=True)
        return True

    def bv512(self, device, position, *, vocoder=False):
        mode = device["device_parameters"].get("byte", {}).get(0, 1)
        raw = device["patch_parameters"].get("byte", {})
        label = f"BV512 {device['name']!r}"
        fft = raw.get(1) == 4 and "bvFft" in self.specs
        eq_supported = raw.get(2) == 1 and (raw.get(1) in range(4) or fft)
        if mode not in (0, 1, 2):
            self.notes.append(f"{label} uses unknown output mode {mode}. Stage omitted.")
            return False
        if not eq_supported and not vocoder:
            unsupported = "Vocoder" if raw.get(2) == 0 else "unknown or unsupported EQ band mode"
            self.notes.append(f"{label} {unsupported} settings omitted.")
            if mode == 1:
                return False
        self.set("bvOrder", position, None)
        if self.specs["bvEnabled"].steps == 2:
            self.set("bvEnabled", {0: 2, 1: 1, 2: 0}[mode], None)
        else:
            self.set("bvEnabled", mode == 1, BOOL)
            if mode == 0:
                self.notes.append(f"BV512 {device['name']!r} Off mode is unavailable. Stage bypassed.")
        if vocoder:
            self.set("bvVocoder", 1, BOOL)
            self.set("bvFreeze", raw.get(7, 0), BOOL)
            for index, name in ((3, "bvEmphasis"), (5, "bvAttack"), (6, "bvDecay"), (8, "bvMix")):
                self.set(name, raw[index], UNIT)
        if eq_supported or vocoder:
            self.set("bvBands", min(raw[1], 3), None)
            self.set("bvFft", fft, BOOL, optional=True)
            if 4 in raw:
                self.set("bvShift", raw[4], SIGNED)
            for index, name in enumerate(BV512_LEVEL_PARAMS, 9):
                if index in raw:
                    self.set(name, raw[index])
        return True

    def bv512_self_cv(self, device_id, cables):
        inputs = {}
        for cable in cables:
            if cable["destination"] == device_id:
                inputs.setdefault(cable["destination_port"], []).append(cable)
        mapped = []
        for destination, incoming in inputs.items():
            if not 0 <= destination < len(BV512_CV_PARAMS) or len(incoming) != 1:
                continue
            cable, = incoming
            source = cable["source_port"]
            if cable["source"] == device_id and 0 <= source < len(BV512_CV_PARAMS):
                self.set(BV512_CV_PARAMS[destination], source + 1, None)
                mapped.append(cable)
        return mapped

    def plate(self, device):
        device_bytes = device["device_parameters"].get("byte", {})
        raw = device["patch_parameters"].get("byte", {})
        mode = device_bytes.get(0, 1)
        algorithm = raw.get(10)
        if algorithm != 4:
            name = RV7000_ALGORITHMS[algorithm] if algorithm is not None and 0 <= algorithm < len(RV7000_ALGORITHMS) else "Unknown"
            self.notes.append(f"RV7000 {name} (algorithm {algorithm}) omitted.")
            if mode == 0:
                self.set("rvPlateMode", 2, None)
                return True
            return False
        self.set("rvPlateMode", {0: 2, 1: 1, 2: 0}.get(mode, 0), None)
        self.set("rvPlateMix", device_bytes.get(1, 28))
        for index, name, transform in (
            (2, "rvPlateDecay", UNIT), (3, "rvPlateDamp", UNIT), (4, "rvPlateHighEq", SIGNED),
            (5, "rvPlateGate", BOOL), (6, "rvPlateEq", BOOL),
            (36, "rvPlateLowDamp", UNIT), (37, "rvPlatePredelay", UNIT),
            (70, "rvPlateGateThreshold", UNIT), (71, "rvPlateGateDecay", UNIT), (72, "rvPlateGateExternal", BOOL),
            (73, "rvPlateGateHighPass", UNIT), (74, "rvPlateGateAttack", UNIT),
            (75, "rvPlateGateHold", UNIT), (76, "rvPlateGateRelease", UNIT),
            (77, "rvPlateEqLowGain", SIGNED), (78, "rvPlateEqLowFreq", UNIT), (79, "rvPlateEqParamGain", SIGNED),
            (80, "rvPlateEqParamFreq", UNIT), (81, "rvPlateEqParamQ", UNIT),
        ):
            if index in raw:
                self.set(name, raw[index], transform)
        if mode == 1 and raw.get(5) and raw.get(72):
            self.notes.append("RV7000 external Gate trigger requires Rack CV, which is unavailable.")
        return True

    def room(self, device, position):
        controls = device["device_parameters"].get("byte", {})
        raw = device["patch_parameters"]["byte"]
        mode = controls.get(0, 1)
        fields = (
            (2, "roomDecay", UNIT), (3, "roomDamp", UNIT), (4, "roomHighEq", SIGNED),
            (18, "roomSize", UNIT), (19, "roomDiffusion", UNIT), (20, "roomShape", None),
            (21, "roomErToLate", UNIT), (22, "roomErLevel", UNIT), (23, "roomPredelay", UNIT),
            (24, "roomModAmount", UNIT),
        )
        if (mode not in (0, 1, 2) or any(index not in raw for index, *rest in fields) or
                raw[20] not in range(4) or (mode == 1 and (raw.get(5) or raw.get(6)))):
            self.notes.append(f"RV7000 Room {device['name']!r} uses unreadable controls or an unsupported gate/EQ setting.")
            return False
        self.set("roomMode", {0: 2, 1: 1, 2: 0}[mode], None)
        self.set("roomOrder", position, None)
        self.set("roomMix", controls.get(1, 24))
        for index, name, transform in fields:
            self.set(name, raw[index], transform)
        return True

    def convolution(self, device, position, factory_reference):
        settings = device["patch_parameters"]
        controls = device["device_parameters"].get("byte", {})
        values = (sorted(settings["byte"].items()), sorted(settings.get("integer", {}).items()))
        digest = sha256(json.dumps(values, separators=(",", ":")).encode("ascii")).hexdigest()
        response = THEATRE_REAR_VARIANTS.get(digest)
        mode = controls.get(0, 1)
        mix = controls.get(1)
        if not factory_reference or not response or mode not in (0, 1, 2) or mix not in range(128):
            self.notes.append(f"RV7000 Convolution {device['name']!r} uses an unverified impulse or response settings.")
            return None
        label, index = response
        self.set("convolutionMode", {0: 2, 1: 1, 2: 0}[mode], None)
        self.set("convolutionOrder", position, None)
        self.set("convolutionMix", mix)
        self.set("convolutionVariant", index, None)
        if index == 1 and "convolutionDecay" in self.specs and "convolutionHighEq" in self.specs:
            self.set("convolutionDecay", settings["byte"][2])
            self.set("convolutionHighEq", settings["byte"][4], SIGNED)
            self.notes.append("Imported Theatre Rear Dry/Wet, Decay and Hi EQ.")
        else:
            self.notes.append("Imported the measured Theatre Rear response with editable Dry/Wet.")
        return label

    def synchronous(self, device, chain, position):
        saved = device.get("properties", {}).get("custom_properties", {})
        raw_song = device.get("device_parameters", {}).get("unparsed_hex", "")
        song = xml_properties(bytes.fromhex(raw_song)).get("custom_properties", {})
        mode = song.get("builtin_onoffbypass", saved.get("builtin_onoffbypass"))
        if mode == 2:
            self.notes.append(f"Synchronous {device['name']!r} is saved bypassed. It passes audio unchanged.")
            return None
        uses_cv = any(wire["flags"] == AUXILIARY_CABLE and wire["destination"] == device["id"]
                      for wire in chain["cables"])
        if mode == 1 and not uses_cv and self.synchronous_filter_verb(saved, position):
            return "synchronous_filter_verb"
        neutral = {
            "Dist On": 0, "Filter On": 0, "Reverb On": 0, "Delay On": 1, "Delay Tempo Sync": 1,
            "Delay Pan": .5, "DryWet": 1, "Delay Ping Pong": 0, "Delay Keep Pitch": 0, "Delay Roll": 0,
            "Delay SendReturn": 0, "Level": .5,
        }
        curve_targets = ("Delay Amount", "Delay Time", "Delay FB", "Level")
        uses_curve = any(saved.get(f"Curve {curve} {target}") != .5
                         for curve in range(1, 4) for target in curve_targets)
        if (mode != 1 or uses_curve or uses_cv
                or any(saved.get(name) != value for name, value in neutral.items())
                or any(name not in saved for name, _, _ in SYNCHRONOUS_DELAY_CONTROLS)):
            self.notes.append(f"Synchronous {device['name']!r} omitted. Its settings or wiring fall outside "
                              "the supported stereo delay and tempo-driven high-pass/reverb configurations.")
            return None
        self.set("synchronousDelayEnabled", 1, BOOL)
        self.set("synchronousDelayOrder", position, None)
        for name, target, transform in SYNCHRONOUS_DELAY_CONTROLS:
            self.set(target, saved[name], transform)
        return "synchronous_delay"

    def synchronous_filter_verb(self, saved, position):
        if not all(name in self.specs for name in SYNCHRONOUS_ROOM_PARAMS):
            return False
        neutral = {
            "Dist On": 0, "Delay On": 0, "Filter On": 1, "Filter Freq": 0, "Filter Reso": 0,
            "Filter Type": 3, "Filter Lag": 0, "Reverb On": 1, "Reverb Size": 1,
            "Reverb Damp": 0, "Reverb SendReturn": 0, "Level": .5, "Level InOut": 0,
            "Master Level": .5, "Master Offset": 32,
        }
        curve_depths = ("Filter Freq", "Filter Reso", "Reverb Amount", "Reverb Decay", "Level")
        for curve in range(1, 4):
            for control, value in zip(("Phase", "Steps", "Speed", "Kill", "Freeze"), (0, 32, 1, 0, 0)):
                neutral[f"Curve {curve} {control}"] = value
            for control in curve_depths:
                full_depth = (curve, control) in ((1, "Filter Freq"), (2, "Filter Reso"))
                neutral[f"Curve {curve} {control}"] = 1 if full_depth else .5
        if any(saved.get(key) != value for key, value in neutral.items()):
            return False
        if not all(isinstance(saved.get(key), (int, float)) and 0 <= saved[key] <= 1
                   for key, _ in SYNCHRONOUS_ROOM_CONTROLS):
            return False
        packed = []
        for index in range(32):
            if saved.get(f"c1_{index}") != 1 or saved.get(f"w1_{index}") != 115:
                return False
            level = saved.get(f"c2_{index}")
            shape = saved.get(f"w2_{index}")
            if (level not in (0, 1) or not isinstance(shape, int) or not 0 <= shape < 128
                    or shape % 16 not in (0, 2, 3, 7)):
                return False
            packed.append(shape + 128 * level)
        self.set("synchronousFilterVerbEnabled", 1, BOOL)
        self.set("synchronousFilterVerbOrder", position, None)
        for key, target in SYNCHRONOUS_ROOM_CONTROLS:
            self.set(target, saved[key], float)
        for target, state in zip(SYNCHRONOUS_RESONANCE_STEPS, packed):
            self.set(target, state, None)
        return True

    def audiomatic(self, device, chain, position):
        values = device.get("properties", {}).get("custom_properties", {})
        raw_song = device.get("device_parameters", {}).get("unparsed_hex", "")
        song = xml_properties(bytes.fromhex(raw_song)).get("custom_properties", {}) if raw_song else {}
        state = song.get("builtin_onoffbypass", values.get("builtin_onoffbypass"))
        mode = values.get("Preset")
        has_cv = any(wire["destination"] == device["id"] and wire["flags"] != AUDIO_CABLE
                     for wire in chain["cables"])
        if (mode not in (0, 1) or state not in (0, 1, 2) or has_cv or
                not all(isinstance(values.get(key), (int, float)) and 0 <= values[key] <= 1
                        for key in AUDIOMATIC_CONTROLS)):
            self.notes.append(f"Audiomatic {device['name']!r} needs a mode or CV route outside Tape and Hi-Fi support.")
            return False
        self.set("audiomaticPower", {0: 2, 1: 1, 2: 0}[state], None)
        self.set("audiomaticMode", mode, None)
        self.set("audiomaticOrder", position, None)
        for key, target in AUDIOMATIC_CONTROLS.items():
            self.set(target, values[key], float)
        return True

    def quartet(self, device, chain, position):
        values = device.get("properties", {}).get("custom_properties", {})
        mode = values.get("builtin_onoffbypass")
        stereo = values.get("Stereo Mode")
        has_cv = any(wire["destination"] == device["id"] and wire["flags"] != AUDIO_CABLE
                     for wire in chain["cables"])
        if (values.get("Effect Select") != 0 or stereo not in (0, 1) or mode not in (0, 1, 2) or has_cv or
                not all(isinstance(values.get(key), (int, float)) and 0 <= values[key] <= 1
                        for key in QUARTET_CONTROLS)):
            self.notes.append(f"Quartet {device['name']!r} uses unsupported saved settings or modulation wiring.")
            return False
        self.set("quartetMode", {0: 2, 1: 1, 2: 0}[mode], None)
        self.set("quartetStereo", stereo, None)
        self.set("quartetOrder", position, None)
        for key, parameter in QUARTET_CONTROLS.items():
            self.set(parameter, values[key], float)
        return True

    def macro(self, chain, synth):
        stages = {stage["id"]: stage for stage in self.routing["mapped_stages"]}
        devices = {device["id"]: device for device in chain["devices"]}
        ids = {name: i for i, name in enumerate(self.specs)}
        saved = chain.get("parameters", {}).get("byte", {})
        mapped = []
        for row in chain.get("programmer", {}).get("devices", []):
            if row["device_id"] == synth["id"] and (
                    not row["receives_notes"] or
                    (row["key_low"], row["key_high"], row["velocity_low"], row["velocity_high"]) != (0, 127, 0, 127)):
                self.notes.append("Combinator note or velocity restrictions are omitted.")
            for mapping in row["mappings"]:
                source, tag = mapping["control"], mapping["parameter"]
                if tag == 4294967295:
                    continue
                device = devices.get(row["device_id"])
                stage = stages.get(row["device_id"])
                destination = rack_destination(device, stage, tag) if device else None
                source_spec = RACK_MACRO_SOURCES.get(source)
                minimum, maximum = mapping["minimum"], mapping["maximum"]
                slot = len(mapped) + 1
                if (destination is None or destination[0] not in ids or source_spec is None or
                        f"rackRoute{slot}" not in ids or (mapping["source_minimum"], mapping["source_maximum"]) != (0, 127) or
                        min(minimum, maximum) < -128 or max(minimum, maximum) + 128 >= 1 << 23):
                    self.notes.append(f"Unmapped Combinator control {source} to device {row['device_id']} parameter {tag}.")
                    continue
                target, value_type = destination
                source_index = tuple(RACK_MACRO_SOURCES).index(source)
                rounded = value_type == RACK_FIXED
                selector = (ids[target] + 1) | (source_index << 10) | (value_type << 13) | (rounded << 16)
                for key, raw in (("Min", minimum), ("Max", maximum)):
                    self.set(f"rack{key}{slot}", (raw + 128) / (1 << 23), float)
                self.set(f"rackRoute{slot}", selector / (1 << 17), float)
                name, index = source_spec
                if index is not None:
                    self.set(name, saved.get(index, 0), BOOL if source >= 33 else UNIT)
                mapped.append(dict(mapping, device_id=row["device_id"], target=target, source=name))
        if mapped:
            self.routing["mapped_macros"] = mapped


def stage_identity(device, position=None):
    stage = {key: device[key] for key in ("id", "name", "type")}
    saved_mode = device.get("device_parameters", {}).get("byte", {}).get(0)
    if saved_mode is not None:
        stage["saved_mode"] = saved_mode
    if position is not None:
        stage["position"] = position
    return stage


def stereo_ports(at_return):
    straight = [(0, 0), (1, 1)]
    return (straight, [(0, 2), (1, 3)]) if at_return else (straight,)


def serial_audio_route(chain, synth, allow_stereo_swap=False):
    devices = {device["id"]: device for device in chain["devices"]}
    end = chain["combinator_id"]
    wires = chain["cables"]
    if any(wire["flags"] != AUDIO_CABLE or wire["signal"] not in (0, 1) for wire in wires):
        return None
    current = synth["id"]
    seen = {current}
    mapping = []
    swap = None
    visited = 0
    while current != end:
        outgoing = [wire for wire in wires if wire["source"] == current]
        if len(outgoing) != 2:
            return None
        dest = outgoing[0]["destination"]
        if dest in seen or outgoing[1]["destination"] != dest:
            return None
        ports = sorted((wire["source_port"], wire["destination_port"]) for wire in outgoing)
        if ports not in stereo_ports(dest == end):
            device = devices.get(dest)
            raw = device.get("patch_parameters", {}).get("byte", {}) if device else {}
            controls = device.get("device_parameters", {}) if device else {}
            if (not allow_stereo_swap or swap is not None or ports != [(0, 1), (1, 0)] or
                    device is None or device["type"] != BV512 or dest == end or
                    raw.get(2) != 1 or raw.get(1) not in range(4) or "unparsed_hex" in controls or
                    controls.get("byte", {}).get(0, 1) not in (0, 1, 2)):
                return None
            swap = {"before_device": dest, "cables": outgoing}
        seen.add(dest)
        if dest != end:
            if dest not in devices:
                return None
            mapping.append(devices[dest])
        current = dest
        visited += len(outgoing)
    return (mapping, swap) if visited == len(wires) else None


def serial_audio_devices(chain, synth):
    route = serial_audio_route(chain, synth)
    return route[0] if route is not None else None


def mono_vocoder_route(chain, synth):
    devices = {device["id"]: device for device in chain["devices"]}
    cables = chain["cables"]
    if any(wire["flags"] not in (AUDIO_CABLE, AUXILIARY_CABLE) or wire["signal"] not in (0, 1) for wire in cables):
        return None
    audio = [wire for wire in cables if wire["flags"] == AUDIO_CABLE]
    end = chain["combinator_id"]
    current = synth["id"]
    seen = {current}
    visited = 0
    ordered = []
    vocoder = mono_eq = phaser = None
    while current != end:
        outgoing = [wire for wire in audio if wire["source"] == current]
        if not outgoing:
            return None
        target = outgoing[0]["destination"]
        if target in seen or any(wire["destination"] != target for wire in outgoing):
            return None
        ports = sorted((wire["source_port"],wire["destination_port"]) for wire in outgoing)
        device = devices.get(target)
        kind = device["type"] if device else None
        if ports == [(0, 0), (1, 2)] and kind == BV512 and vocoder is None:
            raw = device.get("patch_parameters", {}).get("byte", {})
            power = device.get("device_parameters", {}).get("byte", {}).get(0)
            if power != 1 or raw.get(1) not in range(5) or raw.get(2) != 0 or not all(index in raw for index in (3,4,5,6,8,9,10,11,12)):
                return None
            vocoder = target
        elif current == vocoder:
            if ports != [(0, 0)] or kind != MCLASS_EQ:
                return None
            mono_eq = target
        elif current == mono_eq:
            if ports != [(0, 0)] or kind != "PH-90 Phaser":
                return None
            phaser = target
        elif ports not in stereo_ports(target == end):
            return None
        if target != end:
            if device is None:
                return None
            ordered.append(device)
        current = target
        seen.add(current)
        visited += len(outgoing)
    return (ordered, vocoder, phaser) if vocoder and mono_eq and phaser and visited == len(audio) else None


def stereo_approximation_devices(chain, synth, has_bv=False, has_d11=False):
    devices = {device["id"]: device for device in chain["devices"]}
    supported = FX_POSITION.keys() | {MCLASS_EQ}
    if has_bv:
        supported.add(BV512)
    if not has_d11:
        supported.discard(D11)
    end = chain["combinator_id"]
    wires = chain["cables"]
    if any(wire["flags"] not in (AUDIO_CABLE, AUXILIARY_CABLE) or wire["signal"] not in (0, 1) for wire in wires):
        return None
    audio = [wire for wire in wires if wire["flags"] == AUDIO_CABLE]
    auxiliary = [wire for wire in wires if wire["flags"] == AUXILIARY_CABLE]

    reachable = {end}
    while True:
        upstream = {wire["source"] for wire in audio if wire["destination"] in reachable}
        if upstream <= reachable:
            break
        reachable.update(upstream)
    current = synth["id"]
    if current not in reachable:
        return None

    losses = []
    if auxiliary:
        losses.append({"kind": "auxiliary_cables", "cables": auxiliary,
                       "description": f"Omitted {len(auxiliary)} auxiliary CV cable records."})
    seen = {current}
    ordered = []
    retained = []
    while current != end:
        outgoing = [wire for wire in audio if wire["source"] == current]
        if len(outgoing) != 2:
            break
        dest = outgoing[0]["destination"]
        if (dest in seen or dest not in reachable or outgoing[1]["destination"] != dest or
                (dest != end and dest not in devices)):
            break
        if sum(wire["destination"] == dest for wire in audio) != 2:
            break
        ports = sorted((wire["source_port"], wire["destination_port"]) for wire in outgoing)
        if ports not in stereo_ports(dest == end):
            device = devices.get(dest)
            if ports != [(0, 1), (1, 0)] or device is None or device["type"] in supported:
                break
            losses.append({"kind": "crossed_stereo", "cables": outgoing,
                           "description": f"Using straight stereo through the omitted {device['name']!r} "
                                          "stage in place of its crossed input cables."})
        retained.extend(outgoing)
        if dest != end:
            ordered.append(devices[dest])
        seen.add(dest)
        current = dest

    if not any(device["type"] in supported for device in ordered):
        return None
    remainder = [wire for wire in audio if wire not in retained]
    if current == end and remainder:
        return None
    if remainder:
        losses.append({"kind": "unmapped_audio_path", "cables": remainder,
                       "description": f"The audio after {ordered[-1]['name']!r} uses routing outside a single "
                                      "stereo chain. Kept the preceding stereo path and returned it directly."})
    for device in chain["devices"]:
        if device["id"] not in seen:
            losses.append({"kind": "unmapped_device", "device": stage_identity(device),
                           "description": f"Rack device {device['name']!r} ({device['type']}) is outside the "
                                          "retained stereo path and was omitted."})
    return ordered, losses


def convert(path, specs, waves, *, stereo_approximation=False, stereo_alternate=False):
    conversion = Conversion(specs, waves)
    for switch in FX_SWITCHES:
        if switch in specs:
            conversion.set(switch, 0, BOOL)
    if path.suffix.lower() == ".xwv":
        patch, = parse_file(path)
        conversion.synth(patch)
        chain = None
        title = patch["title"]
    elif path.suffix.lower() == ".cmb":
        chain = parse_combinator(path)
        synths = [device for device in chain["devices"] if device["type"] == "XWave Synth" and device.get("xwave")]
        if len(synths) != 1:
            raise ValueError("conversion requires one Malström instrument in the Combinator")
        synth, = synths
        conversion.synth(synth["xwave"])
        conversion.effects(chain, synth, stereo_approximation, stereo_alternate=stereo_alternate)
        conversion.macro(chain, synth)
        title = chain["title"]
        if conversion.routing["mode"] == "stereo_approximation":
            title += " (Stereo approximation)"
    else:
        raise ValueError("expected a native .xwv or .cmb file")
    report = {
        "input": path.name, "title": title, "notes": list(dict.fromkeys(conversion.notes)),
        "normalized": {name: value for name, value in conversion.settings.items() if name in conversion.mapped},
    }
    if chain is not None:
        report["rack"] = chain
        report["routing"] = conversion.routing
    return conversion.settings, report

def preset_bytes(settings, class_id, magic, version):
    component = struct.pack("<III", magic, version, len(settings))
    component += struct.pack(f"<{len(settings)}f", *settings.values())
    header = struct.pack("<4sI32sQ", b"VST3", 1, class_id.encode("ascii"), 48 + len(component))
    return header + component + struct.pack("<4sI4sQQ", b"List", 1, b"Comp", 48, len(component))

def write_atomic(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    with NamedTemporaryFile(dir=path.parent, delete=False) as stream:
        temporary = Path(stream.name)
    try:
        temporary.write_bytes(data)
        temporary.replace(path)
    finally:
        temporary.unlink(missing_ok=True)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path)
    parser.add_argument("output", type=Path, help="destination .vstpreset")
    parser.add_argument("--bank", type=Path, default=DEFAULT_BANK, help="local Reference.grb used by the plug-in")
    parser.add_argument("--report", type=Path, help="also write a JSON conversion report")
    parser.add_argument("--stereo-approximation", action="store_true",
                        help="keep supported inserts from a complex rack's verified stereo audio path")
    parser.add_argument("--source-root", type=Path, default=ROOT, help=argparse.SUPPRESS)
    args = parser.parse_args()
    try:
        if args.output.suffix.lower() != ".vstpreset":
            raise ValueError("output must have the .vstpreset suffix")
        targets = [args.input.resolve(), args.output.resolve(), args.bank.resolve()]
        if args.report:
            targets.append(args.report.resolve())
        if len(targets) != len(set(targets)):
            raise ValueError("input, bank, preset and report must be distinct files")
        specs = read_specs(args.source_root / "src/parameters.h")
        settings, report = convert(args.input, specs, read_bank_names(args.bank),
                                   stereo_approximation=args.stereo_approximation)
        preset = preset_bytes(settings, *read_preset_configuration(args.source_root))
        write_atomic(args.output, preset)
        if args.report:
            write_atomic(args.report, (json.dumps(report, ensure_ascii=True, indent=2) + "\n").encode("utf-8"))
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    print(f"Converted {report['title']} to {args.output}")
    for note in report["notes"]:
        print(f"- {note}")

if __name__ == "__main__":
    main()
