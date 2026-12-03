#include "web_editor_config.h"

#include "editor_support.h"
#include "MotionFilter.hpp"
#include "rack_macros.h"
#include "ReferenceBank.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

namespace relay::web {
namespace {
template<Param First, Param Last>
constexpr auto range() {
    std::array<Param, Last-First+1> ids{};
    for (std::size_t i=0; i<ids.size(); ++i)
        ids[i] = static_cast<Param>(First+i);
    return ids;
}

template<std::size_t... N>
constexpr auto join(const std::array<Param,N>&... groups) {
    std::array<Param,(N+...)> ids{};
    std::size_t offset{};
    auto append = [&](const auto& group) {
        std::ranges::copy(group,ids.begin()+offset);
        offset += group.size();
    };
    (append(groups),...);
    return ids;
}

constexpr std::array oscA {refOnA,waveA,refWaveA,octaveA,coarseA,fineA,patternA,indexA,motionA,shiftA,levelA};
constexpr std::array oscB {refOnB,waveB,refWaveB,octaveB,coarseB,fineB,patternB,indexB,motionB,shiftB,levelB};
constexpr std::array filterA {fModeA,cutoffA,resA,envA,trackA};
constexpr std::array filterB {fModeB,cutoffB,resB,envB,trackB};
constexpr std::array routing {shaper,drive,spread,route,shaperPosition,routeAFilter,routeAShaper,routeBFilter,routeIntoShaper};
constexpr std::array sub {subLevel,subOctave};
constexpr std::array voice {gain,glide,voices,refLegato};
constexpr std::array modA {shapeA,rateA,syncA,oneShotA,scopeA,targetA,depthA,modOnA,modPitch,modIndex,modShift};
constexpr std::array modB {shapeB,rateB,riffMacro,syncB,oneShotB,scopeB,targetB,depthB,modOnB,modLevel,modCutoff,modMotion,modCross};
constexpr std::array velocities {velocity,velocityScope,velocityAttack,velocityShift,velocityEnv,velocityMod,refVelocityA,refVelocityB};
constexpr std::array wheel {wheelDepth,wheelScope,wheelIndex,wheelShift,wheelFilter,wheelMod,modWheel};
constexpr std::array extra {refEnvAmount,envInvert,refBendRange,riffMacroEnabled,riffMacroMin,riffMacroMax,mixedReturnSource};
constexpr std::array referenceOnly {refOnA,refOnB,refWaveA,refWaveB,coarseA,coarseB,fineA,fineB,refLegato,
    routeAFilter,routeAShaper,routeBFilter,routeIntoShaper,modOnA,modOnB,modPitch,modIndex,modShift,modLevel,
    modCutoff,modMotion,modCross,velocityScope,velocityAttack,velocityShift,velocityEnv,velocityMod,
    refVelocityA,refVelocityB,wheelScope,wheelIndex,wheelShift,wheelFilter,wheelMod,refEnvAmount,envInvert,refBendRange,
    riffMacro,riffMacroEnabled,riffMacroMin,riffMacroMax};
constexpr std::array originalOnly {waveA,waveB,patternA,patternB,route,shaperPosition,targetA,targetB,depthA,depthB,velocity,wheelDepth};
constexpr std::array referenceSwitches {envA,envB};
constexpr std::array source {soundSource};
constexpr auto envelopeA = range<attackA,releaseA>();
constexpr auto envelopeB = range<attackB,releaseB>();
constexpr auto envelopeF = range<attackF,releaseF>();
constexpr auto rotaries = range<rackRotary1,rackSwitch2>();
constexpr auto routes = range<rackRoute1,rackMax11>();

struct Group {
    std::wstring_view key;
    std::wstring_view name;
    std::span<const Param> params;
};
constexpr std::array groups {
    Group{L"source",L"Source Bank",source},
    Group{L"oscA",L"Oscillator A",oscA}, Group{L"oscB",L"Oscillator B",oscB},
    Group{L"filterA",L"Filter A",filterA}, Group{L"filterB",L"Filter B",filterB},
    Group{L"shaper",L"Shaper & Routing",routing}, Group{L"sub",L"Clean Sub",sub}, Group{L"voice",L"Voicing",voice},
    Group{L"envA",L"Envelope A",envelopeA}, Group{L"envB",L"Envelope B",envelopeB}, Group{L"envF",L"Filter Envelope",envelopeF},
    Group{L"modA",L"Modulator A",modA}, Group{L"modB",L"Modulator B",modB},
    Group{L"velocity",L"Velocity",velocities}, Group{L"wheel",L"Mod Wheel",wheel},
    Group{L"rotaries",L"Combinator Macros",rotaries}, Group{L"routes",L"Imported Macro Routes",routes},
    Group{L"other",L"Performance & Routing",extra}
};

constexpr std::array scream {screamDamageOn,screamType,screamDamage,screamP1,screamP2,screamMaster,
    screamCut,screamLow,screamMid,screamHigh,screamBody,screamBodyType,screamRes,screamScale,screamAuto};
constexpr std::array chorus {chorusMode,chorusSync,chorusRate,chorusDelay,chorusDepth,chorusFeedback};
constexpr std::array chorus2 {chorus2Mode,chorus2Sync,chorus2Rate,chorus2Delay,chorus2Depth,chorus2Feedback};
constexpr std::array phaser {phaserMonoInput,phaserFreq,phaserWidth,phaserSplit,phaserFeedback,phaserSync,phaserRate,phaserAmount};
constexpr std::array delay {delaySync,delaySteps,delayTriplet,delayTime,delayFeedback,delayPan,delayMix};
constexpr auto channelEq = range<eqHighpass,eqHighShelfFreq>();
constexpr auto stereo = range<imagerLow,imagerMonitor>();
constexpr auto maximizer = join(range<limiterInput,limiterRelease>(),std::array{limiterDetector});
constexpr auto eq1 = range<mEq1Cut,mEq1HiQ>();
constexpr auto eq2 = range<mEq2Cut,mEq2HiQ>();
constexpr auto eq3 = range<mEq3Cut,mEq3HiQ>();
constexpr auto eq4 = range<mEq4Cut,mEq4HiQ>();
constexpr auto eq5 = range<mEq5Cut,mEq5HiQ>();
constexpr std::array rv7 {rv7Algorithm,rv7Size,rv7Damping,rv7Decay,rv7Mix};
constexpr auto unison = range<unisonVoices,unisonMix>();
constexpr std::array plate {rvPlateMix,rvPlateDecay,rvPlatePredelay,rvPlateDamp,rvPlateLowDamp,rvPlateHighEq,
    rvPlateGate,rvPlateGateThreshold,rvPlateGateAttack,rvPlateGateDecay,rvPlateGateHighPass,rvPlateGateHold,
    rvPlateGateRelease,rvPlateGateExternal,rvPlateEq,rvPlateEqLowGain,rvPlateEqLowFreq,rvPlateEqParamGain,
    rvPlateEqParamFreq,rvPlateEqParamQ};
constexpr std::array mcomp {mCompInput,mCompThreshold,mCompRatio,mCompKnee,mCompOutput,
    mCompAttack,mCompRelease,mCompAdapt,mCompSolo};
constexpr auto bv = join(std::array{bvVocoder,bvFft,bvBands,bvShift,bvEmphasis,bvAttack,bvDecay,bvFreeze,bvMix,bvCenter},
    range<bvBand01,bvBand32>(),range<bvCvInput01,bvCvInput16>());
constexpr std::array d11 {d11Amount,d11Foldback};
constexpr std::array sweeper {sweeperFlanger,sweeperFreq,sweeperSpread,sweeperFeedback,sweeperWet,sweeperDryVolume,
    sweeperFreqCvSource,sweeperFreqCv,sweeperPolarity,sweeperMuteDry,sweeperStereo,sweeperPhaserStages,
    sweeperBandwidth,sweeperLfoWave,sweeperLfoRate,sweeperLfoDepth,sweeperEnvelopeRate,sweeperEnvelopeDepth};
constexpr std::array comp01 {comp01Ratio,comp01Threshold,comp01Attack,comp01Release};
constexpr std::array room {roomMix,roomDecay,roomDamp,roomHighEq,roomShape,roomSize,roomDiffusion,roomPredelay,
    roomModAmount,roomErToLate,roomErLevel};
constexpr std::array convolution {convolutionVariant,convolutionMix,convolutionDecay,convolutionHighEq};
constexpr std::array quartet {quartetDelay,quartetDepth,quartetRate,quartetFeedback,quartetStereo,quartetWidth,quartetMix};
constexpr std::array synchDelay {synchronousDelayDivision,synchronousDelayAmount,synchronousDelayFeedback,synchronousDelayMaster};
constexpr std::array echo {echoTime,echoSync,echoKeepPitch,echoRightTime,echoWet,echoPingPong,echoPingPongPan,
    echoInputMode,echoTrigger,echoRoll,echoTriggerCvSource,echoRollCvSource,echoDelayCvSource,echoDelayCvAmount,
    echoEnvelope,echoWobble,echoLfoRate,echoLfoAmount,echoFilter,echoFrequency,echoResonance,
    echoDiffuse,echoDiffuseSpread,echoDiffuseAmount,echoFeedback,echoRightFeedback,echoDrive,echoDriveType,
    echoDucking,echoFilterCvSource,echoFilterCvAmount,echoTubeDrive};
constexpr auto audiomatic = range<audiomaticMode,audiomaticMix>();
constexpr auto synchReverb = join(std::array{synchronousFilterVerbMix,synchronousFilterVerbAmount,synchronousFilterVerbDecay},
    range<synchronousResonanceStep01,synchronousResonanceStep32>());
constexpr auto ott = join(std::array{ottCrossover,ottInput,ottDepth,ottThreshold,ottUpward,ottDownward,ottTime,ottGain,ottMix},
    range<ottLowThreshold,ottHighDown>());

constexpr std::array effectModules {
    Module{L"Scream 4",screamEnabled,orderScream,scream},
    Module{L"CF-101 Chorus",chorusEnabled,orderChorus,chorus},
    Module{L"PH-90 Phaser",phaserEnabled,orderPhaser,phaser},
    Module{L"DDL-1 Delay",delayEnabled,orderDelay,delay},
    Module{L"Channel EQ",eqEnabled,orderEq,channelEq},
    Module{L"Stereo Imager",imagerEnabled,orderImager,stereo},
    Module{L"Maximizer",limiterEnabled,orderLimit,maximizer},
    Module{L"MClass EQ 1",mEq1On,mEq1Order,eq1},
    Module{L"MClass EQ 2",mEq2On,mEq2Order,eq2},
    Module{L"MClass EQ 3",mEq3On,mEq3Order,eq3},
    Module{L"MClass EQ 4",mEq4On,mEq4Order,eq4},
    Module{L"MClass EQ 5",mEq5On,mEq5Order,eq5},
    Module{L"RV-7 Reverb",rv7On,rv7Order,rv7},
    Module{L"UN-16 Unison",unisonOn,unisonOrder,unison},
    Module{L"RV7000 Plate",rvPlateMode,rvPlateOrder,plate},
    Module{L"MClass Compressor",mCompMode,mCompOrder,mcomp},
    Module{L"CF-101 Chorus 2",chorus2Enabled,chorus2Order,chorus2},
    Module{L"BV512",bvEnabled,bvOrder,bv},
    Module{L"Stereo Swap",stereoSwapOn,stereoSwapOrder,{}},
    Module{L"D-11 Foldback",d11Enabled,d11Order,d11},
    Module{L"Sweeper",sweeperDryOn,sweeperDryOrder,sweeper},
    Module{L"COMP-01",comp01Mode,comp01Order,comp01},
    Module{L"RV7000 Room",roomMode,roomOrder,room},
    Module{L"RV7000 Theatre Rear",convolutionMode,convolutionOrder,convolution},
    Module{L"Quartet Chorus",quartetMode,quartetOrder,quartet},
    Module{L"Synchronous Delay",synchronousDelayEnabled,synchronousDelayOrder,synchDelay},
    Module{L"The Echo",echoMode,echoOrder,echo},
    Module{L"Audiomatic",audiomaticPower,audiomaticOrder,audiomatic},
    Module{L"Synchronous Filter Verb",synchronousFilterVerbEnabled,synchronousFilterVerbOrder,synchReverb},
    Module{L"OTT",ottEnabled,paramCount,ott}
};

constexpr auto moduleOrders = orderedInserts(initialParameters());
static_assert(effectModules.size() == moduleOrders.size()+1 && effectModules.back().order == paramCount);
static_assert(std::ranges::all_of(moduleOrders,[](Param id) {
    return specs[id].steps == 15 && std::ranges::count(effectModules,id,&Module::order) == 1;
}));

struct Exposure { bool visible{}, editable{}; };
constexpr auto exposure = [] {
    std::array<Exposure,paramCount> flags{};
    for (const auto& group : groups) {
        for (const auto id : group.params)
            flags[id] = {true,group.key != L"routes" && id != mixedReturnSource};
    }
    for (const auto& module : effectModules) {
        flags[module.power] = {true,true};
        if (module.order != paramCount) flags[module.order] = {true,false};
        for (const auto id : module.params) flags[id] = {true,true};
    }
    return flags;
}();
static_assert([] {
    for (std::size_t i=0; i<specs.size(); ++i)
        if (!specs[i].hidden && !exposure[i].visible) return false;
    return true;
}(), "Every public Grain Relay parameter must be exposed by its WebView editor.");

template<class Range>
void writeIds(std::wostream& out, const Range& ids) {
    out << L'[';
    bool first = true;
    for (const auto id : ids) {
        if (!first) out << L',';
        first = false;
        out << id;
    }
    out << L']';
}

bool useSelect(Param id) {
    const auto steps = specs[id].steps;
    return (steps > 0 && steps <= 32) || id == refWaveA || id == refWaveB;
}

}

std::span<const Module> modules() { return effectModules; }

bool visible(Param id) { return id < exposure.size() && exposure[id].visible; }
bool editable(Param id) { return id < exposure.size() && exposure[id].editable; }

void quote(std::wostream& out, std::wstring_view value) {
    out << L'"';
    for (const auto c : value) {
        switch (c) {
            case L'"': out << L"\\\""; break;
            case L'\\': out << L"\\\\"; break;
            case L'\n': out << L"\\n"; break;
            case L'\r': out << L"\\r"; break;
            case L'\t': out << L"\\t"; break;
            default: if (c >= L' ') out << c; break;
        }
    }
    out << L'"';
}

std::wstring makeConfig(Controller& controller, std::span<const PresetLabel> presets) {
    std::wostringstream out;
    out.imbue(std::locale::classic());
    out << std::boolalpha << std::setprecision(std::numeric_limits<float>::max_digits10)
        << LR"({"type":"config","params":{)";
    constexpr auto values = initialParameters();
    bool first = true;
    for (std::size_t index=0; index<specs.size(); ++index) {
        const auto id = static_cast<Param>(index);
        if (!visible(id)) continue;
        if (!first) out << L',';
        first = false;
        const auto& spec = specs[id];
        out << L'"' << id << LR"(":{"label":)";
        quote(out,std::wstring(spec.label.begin(),spec.label.end()));
        out << LR"(,"steps":)" << static_cast<unsigned>(spec.steps)
            << LR"(,"defaultValue":)" << spec.initial << LR"(,"bipolar":)" << spec.bipolar;
        if (!editable(id)) out << LR"(,"readOnly":true)";
        if (id == echoTrigger) out << LR"(,"momentary":true)";
        if (spec.steps && !useSelect(id)) out << LR"(,"numeric":true)";
        if (useSelect(id)) {
            out << LR"(,"choices":[)";
            for (unsigned option=0; option<=spec.steps; ++option) {
                if (option) out << L',';
                const auto value = static_cast<double>(option)/spec.steps;
                quote(out,id == echoDriveType ? displayValue(id,value) : editorDisplayValue(controller,values,false,id,value));
            }
            out << L']';
        }
        if (id == shapeA || id == shapeB) {
            out << LR"(,"referenceChoices":[)";
            for (unsigned option=0; option<=spec.steps; ++option) {
                if (option) out << L',';
                quote(out,L"Curve " + std::to_wstring(option+1));
            }
            out << L']';
        }
        out << L'}';
    }

    out << LR"(},"groups":[)";
    first = true;
    for (const auto& group : groups) {
        if (!first) out << L',';
        first = false;
        out << LR"({"key":)";
        quote(out,group.key);
        out << LR"(,"name":)";
        quote(out,group.name);
        out << LR"(,"params":)";
        writeIds(out,group.params);
        out << L'}';
    }
    out << LR"(],"modules":[)";
    first = true;
    for (const auto& module : effectModules) {
        if (!first) out << L',';
        first = false;
        out << LR"({"name":)";
        quote(out,module.name);
        out << LR"(,"power":)" << module.power << LR"(,"order":)";
        if (module.order == paramCount) out << L"null";
        else out << module.order;
        out << LR"(,"on":)" << (module.power == screamEnabled ? 1.f : 1.f/specs[module.power].steps)
            << LR"(,"params":)";
        writeIds(out,module.params);
        out << L'}';
    }
    out << LR"(],"context":{"source":)" << soundSource
        << LR"(,"referenceAvailable":)" << ReferenceBank::get().available() << LR"(,"refOnly":)";
    writeIds(out,referenceOnly);
    out << LR"(,"originalOnly":)";
    writeIds(out,originalOnly);
    out << LR"(,"referenceSwitches":)";
    writeIds(out,referenceSwitches);
    out << LR"(,"rateMacroEnabled":)" << riffMacroEnabled << LR"(,"rateMacro":)" << riffMacro
        << LR"(,"rateB":)" << rateB
        << LR"(},"routeEncoding":{"selectorScale":)" << rackSelectorScale
        << LR"(,"rangeScale":)" << rackRangeScale << LR"(,"rangeBias":)" << rackRangeBias
        << LR"(,"targetMask":)" << rackTargetMask << LR"(,"sources":)";
    writeIds(out,rackMacroSources);
    out << LR"(},"presets":[)";
    first = true;
    for (const auto& preset : presets) {
        if (!first) out << L',';
        first = false;
        out << LR"({"name":)";
        quote(out,preset.name);
        out << LR"(,"group":)";
        quote(out,preset.group);
        out << L'}';
    }
    out << L"]}";
    return out.str();
}

void writeFilterPreview(std::wostream& out, const Parameters& values, bool sideB) {
    const auto mode = static_cast<FilterMode>(choice(values,sideB ? fModeB : fModeA));
    out << L'[';
    if (mode != FilterMode::amplitudeModulation) {
        static const auto frequencies = [] {
            std::array<double,128> result{};
            for (std::size_t i=0; i<result.size(); ++i)
                result[i] = 30.0*std::pow(600.0,static_cast<double>(i)/(result.size()-1));
            return result;
        }();
        MotionFilter filter;
        filter.prepare(48000.);
        filter.set(mode,MotionFilter::cutoffOctaves(values[sideB ? cutoffB : cutoffA]),
            values[sideB ? resB : resA]);
        for (std::size_t i=0; i<frequencies.size(); ++i) {
            if (i) out << L',';
            const auto magnitude = std::max(0.00001,filter.responseMagnitude(frequencies[i]));
            out << std::clamp((20.0*std::log10(magnitude)+12.0)/30.0,-1.0,1.0);
        }
    }
    out << L']';
}

bool moveModule(Controller& controller, std::size_t from, std::size_t to) {
    if (from >= effectModules.size() || to >= effectModules.size() || !controller.canEditParameters())
        return false;
    const auto sourceId = effectModules[from].order;
    const auto targetId = effectModules[to].order;
    if (sourceId == paramCount || targetId == paramCount) return false;
    if (sourceId == targetId) return true;

    Parameters values{};
    for (const auto id : moduleOrders) values[id] = static_cast<float>(controller.getParamNormalized(id));
    auto order = orderedInserts(values);
    auto position = std::ranges::find(order,sourceId);
    auto target = std::ranges::find(order,targetId);
    if (position < target) std::rotate(position,position+1,target+1);
    else std::rotate(target,position,position+1);

    // A descending Param ID cannot share a rank with its predecessor.
    // Compute the allowed upper bound from right to left, then keep each
    // saved rank as close as possible while preserving the exact new order.
    std::array<int,moduleOrders.size()> maximum{};
    maximum.back() = specs[sourceId].steps;
    for (std::size_t i=order.size()-1; i>0; --i)
        maximum[i-1] = maximum[i] - (order[i-1] > order[i]);
    if (maximum.front() < 0) return false;

    const bool grouped = controller.startGroupEdit() == Steinberg::kResultOk;
    int minimum = 0;
    for (std::size_t i=0; i<order.size(); ++i) {
        const auto id = order[i];
        const auto before = choice(values,id);
        const auto after = std::clamp(before,minimum,maximum[i]);
        if (after != before) {
            controller.beginEdit(id);
            controller.edit(id,static_cast<double>(after)/specs[id].steps);
            controller.endEdit(id);
        }
        minimum = after + (i+1 < order.size() && id > order[i+1]);
    }
    if (grouped) controller.finishGroupEdit();
    return true;
}
}
