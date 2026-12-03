#include "../src/parameters.h"
#include "../src/ModulationReference.hpp"
#include "../src/ThreeBandDynamics.hpp"
#include "../src/ScreamBody.hpp"
#include "../src/rack_macros.h"

#include "base/source/fstreamer.h"
#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "public.sdk/source/common/memorystream.h"
#include "public.sdk/source/vst/vstpresetfile.h"
#include "public.sdk/source/vst/hosting/eventlist.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"

#include <windows.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <latch>
#include <numeric>
#include <span>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {
constexpr int blockSize = 128;
constexpr double sampleRate = 48000.0;

void check(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(message);
}

void checkOttOnset() {
    relay::ThreeBandDynamics effect;
    effect.prepare(sampleRate);
    const relay::ThreeBandDynamics::Controls settings {true,1.f,.5f,.75f,.3f,.5f,1.f};
    std::array<float,64> left {}, right {};
    for (int block = 0; block < 1500; ++block)
        effect.processBlock(left,right,settings);
    float peak = 0.f;
    for (int block = 0; block < 40; ++block) {
        for (int j = 0; j < 64; ++j) {
            const int sample = block * 64 + j;
            left[j] = right[j] = sample * 220 / static_cast<int>(sampleRate) % 2 == 0 ? .5f : -.5f;
        }
        effect.processBlock(left,right,settings);
        for (const auto sample : left)
            peak = std::max(peak,std::abs(sample));
    }
    std::cout << "OTT peak after two seconds of silence: " << peak << '\n';
    check(peak < .25f, "OTT reduces gain promptly when a loud attack follows silence");
}

void checkOttBands(int crossover) {
    using Dynamics = relay::ThreeBandDynamics;
    for (int b = 0; b < 3; ++b) {
        const double hz = std::array{55.,650.,9000.}[b];
        const auto render = [&](const Dynamics::Controls& controls, float volume) {
            Dynamics effect;
            effect.prepare(sampleRate);
            std::array<float,64> left {}, right {};
            double energy = 0.;
            for (int block = 0; block < 450; ++block) {
                for (int j = 0; j < 64; ++j)
                    left[j] = right[j] = volume * static_cast<float>(
                        std::sin(2. * std::numbers::pi * hz * (block * 64 + j) / sampleRate));
                effect.processBlock(left,right,controls);
                if (block >= 400)
                    for (const auto s : left) {
                        check(std::isfinite(s),"finite OTT band output");
                        energy += double(s) * s;
                    }
            }
            const auto meter = effect.meters()[b];
            check(std::isfinite(meter.level) && meter.level > 0.f && std::isfinite(meter.gain),"live band meter");
            return energy;
        };
        Dynamics::Controls flat {true,0.f,.5f,0.f,.3f,.5f,1.f};
        flat.crossover = crossover;
        if (crossover != 0) {
            flat.depth = 1.f;
            flat.downward = 0.f;
        }
        auto cut = flat;
        cut.bands[b].gain = 0.f;
        check(render(cut,.2f) < .05 * render(flat,.2f),"independent band gain isolates the selected band");

        Dynamics::Controls both {true,1.f,.5f,.75f,.3f,.5f,1.f};
        both.crossover = crossover;
        auto noDown = both;
        noDown.bands[b].down = false;
        check(render(noDown,.2f) > 4 * render(both,.2f),"independent band downward switch");
        auto noUp = both;
        noUp.bands[b].up = false;
        check(render(noUp,.001f) < .25 * render(both,.001f),"independent band upward switch");
        auto raised = both;
        raised.bands[b].threshold = 1.f;
        check(render(raised,.2f) > 4 * render(both,.2f),"independent band threshold");
    }
}

void checkLowRateScreamBody() {
    for (const double rate : {8000.,11025.,16000.}) {
        for (int model = 0; model < 5; ++model) {
            relay::ScreamBody effect;
            effect.prepare(rate);
            effect.settleControls({127,64,64,model,true});
            std::array<float,64> left {}, right {};
            for (int block = 0; block < 500; ++block) {
                for (int j = 0; j < 64; ++j) {
                    const int tick = block * 64 + j;
                    left[j] = right[j] = block < 250 ? static_cast<float>(.5 * std::sin(345.5751919 * tick / rate)) : 0.f;
                }
                effect.processBlock(left,right);
                for (const auto sample : left)
                    check(std::isfinite(sample) && std::abs(sample) < 8.f,
                        "Scream Body stays bounded at low sample rates and maximum resonance");
            }
        }
    }
}

double rms(const std::vector<float>& audio, int start, int end) {
    double energy = 0;
    for (int i = start; i < end; ++i)
        energy += double(audio[i]) * audio[i];
    return std::sqrt(energy / (end - start));
}

void put(ParameterChanges& changes, ParamID id, double value, int offset = 0) {
    int32 index = 0;
    auto* queue = changes.addParameterData(id, index);
    check(queue && queue->addPoint(offset, value, index) == kResultOk, "parameter point");
}

void addNote(EventList& events, bool down, int offset, int pitch = 57, int id = 0) {
    Event e {};
    e.busIndex = 0;
    e.sampleOffset = offset;
    if (down) {
        e.type = Event::kNoteOnEvent;
        e.noteOn = {0, static_cast<int16>(pitch), 0.f, .87f, 0, id};
    } else {
        e.type = Event::kNoteOffEvent;
        e.noteOff = {0, static_cast<int16>(pitch), .4f, id, 0.f};
    }
    check(events.addEvent(e) == kResultOk, "MIDI event");
}

struct AutomationPoint {
    int frame;
    ParamID id;
    double value;
};

struct TestHost {
    VST3::Hosting::Module::Ptr module;
    IPtr<HostApplication> host {owned(new HostApplication)};
    IPtr<IComponent> component;
    FUnknownPtr<IAudioProcessor> processor;
    IPtr<IEditController> controller;
    FUnknownPtr<IConnectionPoint> processorLink, controllerLink;
    bool activated = false;

    explicit TestHost(const char* path) {
        std::string error;
        module = VST3::Hosting::Module::create(path, error);
        if (!module)
            throw std::runtime_error(error);
        const auto& factory = module->getFactory();
        factory.setHostContext(host);
        for (const auto& info : factory.classInfos()) {
            if (info.category() == kVstAudioEffectClass)
                component = factory.createInstance<IComponent>(info.ID());
            if (info.category() == kVstComponentControllerClass)
                controller = factory.createInstance<IEditController>(info.ID());
        }
        check(component && controller, "factory classes");
        check(component->initialize(host) == kResultOk, "component initialize");
        check(controller->initialize(host) == kResultOk, "controller initialize");
        processor = FUnknownPtr<IAudioProcessor>(component);
        check(processor, "audio processor interface");
        processorLink = FUnknownPtr<IConnectionPoint>(component);
        controllerLink = FUnknownPtr<IConnectionPoint>(controller);
        check(processorLink && controllerLink && processorLink->connect(controllerLink) == kResultOk &&
              controllerLink->connect(processorLink) == kResultOk, "connect processor and controller");
        auto stereo = SpeakerArr::kStereo;
        check(processor->setBusArrangements(nullptr, 0, &stereo, 1) == kResultOk, "stereo arrangement");
        check(component->activateBus(kAudio, kOutput, 0, true) == kResultOk, "audio bus activate");
        check(component->activateBus(kEvent, kInput, 0, true) == kResultOk, "event bus activate");
    }

    ~TestHost() {
        if (activated) {
            processor->setProcessing(false);
            component->setActive(false);
        }
        controllerLink->disconnect(processorLink);
        processorLink->disconnect(controllerLink);
        controller->terminate();
        component->terminate();
    }

    void start(int format = kSample32, double rate = sampleRate) {
        if (activated) {
            check(processor->setProcessing(false) == kResultOk, "stop processing");
            check(component->setActive(false) == kResultOk, "deactivate");
        }
        ProcessSetup setup {kOffline, format, blockSize, rate};
        check(processor->setupProcessing(setup) == kResultOk, "process setup");
        check(component->setActive(true) == kResultOk, "activate");
        check(processor->setProcessing(true) == kResultOk, "start");
        activated = true;
    }

    void flush(ParameterChanges& automation, ParameterChanges* output = nullptr) {
        ProcessData data;
        data.inputParameterChanges = &automation;
        data.outputParameterChanges = output;
        check(processor->process(data) == kResultOk, "parameter flush");
    }

    template<class Float = float>
    std::vector<float> render(int size, bool chord = false, int releaseAt = -1,
                              ParameterChanges* automation = nullptr, double rate = sampleRate,
                              bool transport = true, int pressAt = 17, int callbackSize = blockSize,
                              std::span<const AutomationPoint> timeline = {}, int playingUntil = INT32_MAX,
                              int playingAgain = INT32_MAX, int secondStop = INT32_MAX) {
        std::vector<float> output;
        output.reserve(size);
        MonitorBlock<Float> block;
        for (int start = 0; start < size; start += callbackSize) {
            const int n = std::min(callbackSize, size - start);
            const bool resumed = start >= playingAgain && start < secondStop;
            block.setup(start, n, rate, transport && (start < playingUntil || resumed));
            EventList events;
            if (pressAt >= start && pressAt < start + n) {
                addNote(events, true, pressAt - start);
                if (chord) {
                    addNote(events, true, pressAt - start, 64, 1);
                    addNote(events, true, pressAt - start, 69, 2);
                }
            }
            if (releaseAt >= start && releaseAt < start + n) {
                addNote(events, false, releaseAt - start);
                if (chord) {
                    addNote(events, false, releaseAt - start, 64, 1);
                    addNote(events, false, releaseAt - start, 69, 2);
                }
            }
            block.data.inputEvents = &events;
            ParameterChanges scheduled;
            while (!timeline.empty() && timeline.front().frame < start + n) {
                const auto [frame,id,value] = timeline.front();
                put(scheduled,id,value,frame - start);
                timeline = timeline.subspan(1);
            }
            block.data.inputParameterChanges = start == 0 ? automation : nullptr;
            if (scheduled.getParameterCount() > 0) {
                check(!block.data.inputParameterChanges,"only one source of automation per callback");
                block.data.inputParameterChanges = &scheduled;
            }
            check(processor->process(block.data) == kResultOk, "render");
            for (int i = 0; i < n; ++i) {
                check(std::isfinite(block.left[i]) && std::isfinite(block.right[i]), "finite audio");
                output.push_back(static_cast<float>(0.5 * (block.left[i] + block.right[i])));
            }
        }
        return output;
    }

private:
    template<class Float> struct MonitorBlock {
        std::array<Float, blockSize> left {}, right {};
        Float* channels[2] {left.data(), right.data()};
        AudioBusBuffers bus;
        ProcessContext time {};
        ProcessData data;

        MonitorBlock() {
            bus.numChannels = 2;
            if constexpr (sizeof(Float) == sizeof(double)) {
                bus.channelBuffers64 = channels;
                data.symbolicSampleSize = kSample64;
            } else {
                bus.channelBuffers32 = channels;
                data.symbolicSampleSize = kSample32;
            }
            data.processMode = kOffline;
            data.numOutputs = 1;
            data.outputs = &bus;
            data.processContext = &time;
        }

        void setup(int start, int count, double rate, bool transport) {
            data.numSamples = count;
            time.state = ProcessContext::kTempoValid | ProcessContext::kProjectTimeMusicValid;
            if (transport)
                time.state |= ProcessContext::kPlaying;
            time.sampleRate = rate;
            time.tempo = 120;
            time.projectTimeSamples = start;
            time.projectTimeMusic = (start / rate) * 2;
        }
    };
};

void checkFactoryTransportStop(const char* pluginPath) {
    using namespace relay;
    const auto bank = std::filesystem::path(pluginPath) / "Contents/Resources/Reference.grb";
    if (!std::filesystem::is_regular_file(bank)) return;
    constexpr int stop = 40000;
    constexpr int callback = 95;
    constexpr int release = 40128;
    constexpr int press = 24000;
    constexpr int pedalNoteOff = 36032;
    const auto render = [&](bool stopTransport, bool pedal, bool audition, int pressFrame) {
        TestHost host(pluginPath);
        host.start();
        ParameterChanges parameters;
        put(parameters,soundSource,1.);
        put(parameters,sustainA,1.);
        put(parameters,sustainB,1.);
        put(parameters,syncA,0.);
        put(parameters,syncB,0.);
        put(parameters,damper,pedal ? 1. : 0.);
        constexpr std::array pedalUp {AutomationPoint{release,damper,0.}};
        const auto automation = pedal && !stopTransport ? std::span<const AutomationPoint>(pedalUp) :
            std::span<const AutomationPoint>{};
        const int noteOff = pedal ? pedalNoteOff : stopTransport ? -1 : release;
        return host.render(48000,false,noteOff,&parameters,sampleRate,!audition,pressFrame,callback,
                           automation,stopTransport ? stop : INT32_MAX);
    };
    for (const bool pedal : {false,true}) {
        const auto automatic = render(true,pedal,false,press);
        const auto authored = render(false,pedal,false,press);
        check(automatic == authored,"factory transport stop releases at the next rack slice");
        check(rms(automatic,press+1024,press+4096) > .001,"factory held note is audible before stop");
    }
    check(rms(render(true,false,true,press),release+1024,release+4096) > .001,
          "notes played with stopped transport sustain normally");
    check(render(true,false,false,40090) == render(true,false,false,release),
          "live input during the callback that stops belongs to the first stopped rack slice");
    const auto shortStop = [&](int stopAt, int resumeAt, int releaseAt) {
        TestHost host(pluginPath);
        host.start();
        ParameterChanges parameters;
        put(parameters,soundSource,1.);
        put(parameters,sustainA,1.);
        put(parameters,syncA,0.);
        put(parameters,syncB,0.);
        return host.render(48000,false,releaseAt,&parameters,sampleRate,true,press,31,{},stopAt,resumeAt);
    };
    check(shortStop(40000,40040,-1) == shortStop(INT32_MAX,INT32_MAX,40064),
          "a stop and resume within one slice still release held notes at the rack boundary");
    const auto automatedStop = [&](int keyFrame, std::span<const AutomationPoint> changes,
                                    int secondStop = INT32_MAX, int noteOff = -1) {
        TestHost host(pluginPath);
        host.start();
        ParameterChanges parameters;
        put(parameters,soundSource,1.);
        put(parameters,sustainA,1.);
        put(parameters,sustainB,1.);
        put(parameters,syncA,0.);
        put(parameters,syncB,0.);
        return host.render(56000,false,noteOff,&parameters,sampleRate,true,keyFrame,callback,
                           changes,stop,41135,secondStop);
    };
    constexpr std::array oldSlice {AutomationPoint{40064,soundSource,0.},
                                   AutomationPoint{40080,soundSource,1.}};
    check(automatedStop(40090,oldSlice) == automatedStop(release,oldSlice),
          "the factory note is deferred even if original mode was used earlier in the slice");
    constexpr std::array newSlice {AutomationPoint{release,soundSource,0.},
                                   AutomationPoint{release+64,soundSource,1.}};
    const auto keepPlaying = automatedStop(40090,newSlice);
    const auto stopAgain = automatedStop(40090,newSlice,45030);
    const auto keptRms = rms(keepPlaying,49000,55000);
    const auto stoppedRms = rms(stopAgain,49000,55000);
    check(keptRms > .001 && stoppedRms < .5 * keptRms,
          "a carried factory note keeps its mode when crossing automation at the rack boundary");
    constexpr std::array pedalAtBoundary {AutomationPoint{release,damper,1.}};
    const auto missedNoteOff = automatedStop(40090,pedalAtBoundary);
    const auto carriedNoteOff = automatedStop(40090,pedalAtBoundary,INT32_MAX,40100);
    const auto heldRms = rms(missedNoteOff,49000,55000);
    check(heldRms > .001 && rms(carriedNoteOff,49000,55000) > .9 * heldRms,
          "a carried factory note-off uses the pedal value of the receiving rack slice");
    std::cout << "PASS factory transport stop with uneven buffers, sustain pedal and stopped audition\n";
}

void checkFactoryDamperClock(const char* pluginPath) {
    using namespace relay;
    const auto bank = std::filesystem::path(pluginPath) / "Contents/Resources/Reference.grb";
    if (!std::filesystem::is_regular_file(bank)) return;

    const auto render = [&](bool factory, int callback, std::span<const AutomationPoint> changes) {
        TestHost host(pluginPath);
        host.start();
        ParameterChanges parameters;
        put(parameters,soundSource,factory ? 1. : 0.);
        put(parameters,sustainA,1.);
        put(parameters,sustainB,1.);
        put(parameters,syncA,0.);
        put(parameters,syncB,0.);
        put(parameters,damper,1.);
        return host.render(48000,false,32805,&parameters,sampleRate,true,24000,callback,changes);
    };
    constexpr std::array upAtBoundary {AutomationPoint{35008,damper,0.}};
    constexpr std::array upThenDown {AutomationPoint{35020,damper,0.},AutomationPoint{35044,damper,1.}};
    constexpr std::array downThenUp {AutomationPoint{35020,damper,1.},AutomationPoint{35044,damper,0.}};
    constexpr std::array downNextSlice {AutomationPoint{35044,damper,0.},AutomationPoint{35060,damper,1.}};
    constexpr std::array upWithoutSlice {AutomationPoint{34975,damper,0.}};
    constexpr std::array upInFirstSliceCallback {AutomationPoint{35003,damper,0.}};
    const auto held = render(true,95,{});
    const auto released = render(true,95,upAtBoundary);
    check(rms(held,42000,47000) > .001 && rms(released,42000,47000) < .5 * rms(held,42000,47000),
          "a factory note stays sustained until the rack sees pedal-up");
    check(render(true,95,upThenDown) == held && render(true,95,downThenUp) == released,
          "the last pedal value per rack slice wins before releasing factory notes");
    check(render(true,95,downNextSlice) == released,
          "a pedal-down on the following slice cannot undo an already released note");
    check(render(true,31,upWithoutSlice) == render(true,31,upInFirstSliceCallback),
          "a short host callback still delivers pedal-up to the next rack slice");
    check(render(false,95,upThenDown) != render(false,95,{}),
          "the original oscillators respond to pedal-up at the sample offset");
    std::cout << "PASS factory pedal coalescing and short callbacks with sample-accurate original pedal\n";
}

void checkFactoryCombRouting(const char* pluginPath) {
    using namespace relay;
    const auto bank = std::filesystem::path(pluginPath) / "Contents/Resources/Reference.grb";
    if (!std::filesystem::is_regular_file(bank)) return;

    constexpr int note = 64;
    constexpr int edit = note + 32;
    constexpr int latency = 64;
    for (const auto route : {routeAFilter,routeAShaper}) {
        const auto render = [&](bool enabled, std::span<const AutomationPoint> timeline = {}) {
            TestHost host(pluginPath);
            host.start();
            ParameterChanges setup;
            put(setup,soundSource,1.);
            put(setup,refOnA,1.);
            put(setup,refOnB,0.);
            put(setup,levelA,1.);
            put(setup,attackA,.125);
            put(setup,subLevel,0.);
            put(setup,routeIntoShaper,0.);
            put(setup,routeAFilter,route == routeAFilter ? double(enabled) : 1.);
            put(setup,routeAShaper,route == routeAShaper ? double(enabled) : 1.);
            put(setup,fModeA,route == routeAShaper ? .8 : 0.);
            put(setup,fModeB,.8);
            put(setup,cutoffA,.125);
            put(setup,cutoffB,.125);
            put(setup,shaper,route == routeAShaper ? .4 : 0.);
            host.flush(setup);
            return host.render(256,false,-1,nullptr,sampleRate,true,note,64,timeline);
        };
        const std::array changes {AutomationPoint{edit,route,0.}};
        const auto on = render(true);
        const auto off = render(false);
        const auto switched = render(true,changes);
        const auto offset = edit + latency;
        const auto end = note + 64 + latency;
        check(!std::equal(on.begin() + offset,on.begin() + end,off.begin() + offset),
              "factory comb route affects the tested samples");
        check(std::equal(on.begin(),on.begin() + offset,switched.begin()),
              "factory comb routing remains active until the automation point");
        check(std::equal(off.begin() + offset,off.begin() + end,switched.begin() + offset),
              "factory comb does not keep the previous oscillator route after automation");
    }
}

void checkFactoryModulatorControlClock(const char* pluginPath) {
    using namespace relay;
    const auto bank = std::filesystem::path(pluginPath) / "Contents/Resources/Reference.grb";
    if (!std::filesystem::is_regular_file(bank)) return;

    constexpr int boundary = 30720;
    constexpr double firstShape = 11. / 31.;
    constexpr double secondShape = 10. / 31.;
    const auto render = [&](std::span<const AutomationPoint> edits, bool pitch = false, int callback = 64) {
        TestHost host(pluginPath);
        host.start();
        ParameterChanges setup;
        put(setup,soundSource,1.);
        put(setup,refOnA,1.);
        put(setup,refOnB,0.);
        put(setup,attackA,0.);
        put(setup,sustainA,1.);
        put(setup,shapeA,firstShape);
        put(setup,modOnA,1.);
        put(setup,syncA,1.);
        put(setup,rateA,76. / 127.);
        put(setup,modPitch,pitch ? .5 : 1.);
        const auto target = pitch ? modPitch : shapeA;
        const auto mode = pitch ? RackMacroValue::signedByte : RackMacroValue::choice;
        const auto route = (target + 1u) | static_cast<unsigned>(mode) << 13;
        put(setup,rackRoute1,static_cast<double>(route) / rackSelectorScale);
        put(setup,rackMin1,static_cast<double>((pitch ? 0 : 11) + rackRangeBias) / rackRangeScale);
        put(setup,rackMax1,static_cast<double>((pitch ? 63 : 10) + rackRangeBias) / rackRangeScale);
        host.flush(setup);
        return host.render(34000,false,-1,nullptr,sampleRate,true,24000,callback,edits);
    };
    constexpr std::array direct {AutomationPoint{boundary,shapeA,secondShape}};
    constexpr std::array directAfter {AutomationPoint{boundary + 64,shapeA,secondShape}};
    constexpr std::array macro {AutomationPoint{boundary,rackRotary1,1.}};
    constexpr std::array macroBefore {AutomationPoint{boundary - 64,rackRotary1,1.}};
    const auto baseline = render({});
    const auto early = render(direct);
    const auto late = render(directAfter);
    check(early != late && late != baseline,"factory shape changes on the next descriptor poll");
    check(std::equal(early.begin(),early.begin() + boundary + 128,baseline.begin()),
          "the shape refresh uses the previous curve for the current slice");
    check(render(macro) == late && render(macroBefore) == early,
          "same-boundary macro writes occur after the factory descriptor poll");
    std::cout << "PASS factory shape control clock and direct versus Combinator ordering\n";

    const auto checkPitch = [&](int callback, int poll, int editBoundary) {
        const std::array before{AutomationPoint{editBoundary - 1,modPitch,1.}};
        const std::array at{AutomationPoint{editBoundary,modPitch,1.}};
        const std::array mapped{AutomationPoint{editBoundary,rackRotary1,1.}};
        const auto unchanged = render({},true,callback);
        const auto firstPoll = render(before,true,callback);
        const auto nextPoll = render(at,true,callback);
        constexpr int latency = 64;
        const auto lateStart = nextPoll.begin() + poll + 512 + latency;
        check(firstPoll != nextPoll && nextPoll != unchanged,"factory pitch depth waits one control cycle");
        check(std::equal(nextPoll.begin(),lateStart,unchanged.begin()),
              "pitch-depth edits on the polling slice leave the held note unchanged until the next poll");
        check(render(mapped,true,callback) == nextPoll,
              "direct and mapped pitch-depth edits share the same polling boundary");
    };
    checkPitch(64,boundary,boundary);
    checkPitch(31,boundary,30690);
    checkPitch(95,boundary,30685);
    checkPitch(95,boundary + 512,boundary + 512);
    std::cout << "PASS held factory pitch-depth control clock for aligned and uneven callbacks\n";
}

void loadFactoryControlPreset(TestHost& host, const std::filesystem::path& path) {
    std::ifstream preset(path,std::ios::binary);
    std::vector<char> bytes((std::istreambuf_iterator<char>(preset)),std::istreambuf_iterator<char>());
    check(!bytes.empty(),"read factory control fixture preset");
    MemoryStream state(bytes.data(),bytes.size());
    PresetFile reader(&state);
    check(reader.readChunkList() &&
        PresetFile::loadPreset(&state,reader.getClassID(),host.component,host.controller),
        "load factory control fixture preset");
}

void checkFactorySmoothedControlClock(const char* pluginPath) {
    using namespace relay;
    const auto presets = std::filesystem::path(pluginPath) / "Contents/Resources/Presets/Malstrom Monsters";
    if (!std::filesystem::is_directory(presets)) return;
    constexpr int poll = 30720;
    constexpr int latency = 64;
    const auto checkRack = [&](const char* file, Param rotary,
                               std::initializer_list<std::pair<Param,double>> targets,
                               double rotaryValue = 1., int callback = 64) {
        const auto render = [&](std::span<const AutomationPoint> edits) {
            TestHost host(pluginPath);
            host.start();
            loadFactoryControlPreset(host,presets / file);
            return host.render(37000,false,-1,nullptr,sampleRate,true,24000,callback,edits);
        };
        std::vector<AutomationPoint> direct;
        for (const auto& [target,value] : targets)
            direct.push_back({poll,target,value});
        const std::array mapped {AutomationPoint{poll,rotary,rotaryValue}};
        const auto baseline = render({});
        const auto onPoll = render(direct);
        // With 95-frame callbacks the sample immediately before this poll belongs to its callback.
        for (auto& edit : direct) edit.frame -= callback == 64 ? 1 : 64;
        const auto beforePoll = render(direct);
        check(onPoll == render(mapped),"the same control poll receives direct and mapped factory edits");
        check(std::equal(onPoll.begin(),onPoll.begin() + poll + 512 + latency,baseline.begin()),
              "a factory edit at the polling boundary waits for the next poll");
        check(beforePoll != onPoll && onPoll != baseline,"held notes respond to the assigned factory edit");
    };
    checkRack("Partial rack/SW - MM 07.vstpreset",rackRotary2,{{cutoffA,114. / 127.},{cutoffB,1.}});
    checkRack("Partial rack/SW - MM 08.vstpreset",rackRotary2,{{shiftA,.5 + .5 * 50. / 63.}});
    checkRack("Partial rack/SW - MM 09.vstpreset",rackRotary1,{{indexA,1.}});
    std::cout << "PASS held factory Index, Shift and filter cutoff clocks with the shipped rack presets\n";
    checkRack("Complete settings/SW - MM 01.vstpreset",rackRotary1,{{motionA,.5 - .5 * 21. / 64.}});
    checkRack("Complete settings/SW - MM 03.vstpreset",rackRotary2,{{modShift,.5}},0.);
    checkRack("Partial rack/SW - MM 09.vstpreset",rackRotary2,{{drive,1.}});
    checkRack("Partial rack/SW - MM 11.vstpreset",rackRotary2,{{modMotion,.5 + .5 * 48. / 63.}});
    std::cout << "PASS held factory Motion, modulation and shaper clocks with the shipped rack presets\n";
    for (const auto callback : {64,95})
        checkRack("Partial rack/SW - MM 05.vstpreset",rackRotary2,{{rateB,84. / 127.},{decayA,49. / 127.}},1.,callback);
    std::cout << "PASS held factory Modulator B Rate and Oscillator A Decay clocks on aligned and uneven callbacks\n";
}

void checkFactoryMClassEqClock(const char* pluginPath) {
    using namespace relay;
    const auto preset = std::filesystem::path(pluginPath) /
        "Contents/Resources/Presets/Malstrom Monsters/Complete settings/SW - MM 01.vstpreset";
    if (!std::filesystem::is_regular_file(preset)) return;
    constexpr int poll = 31040;
    constexpr int latency = 64;
    constexpr double highGain = .5 + .5 * 36. / 63.;
    for (int callback : {64,95}) {
        const auto render = [&](std::span<const AutomationPoint> edits) {
            TestHost host(pluginPath);
            host.start();
            loadFactoryControlPreset(host,preset);
            return host.render(35000,false,-1,nullptr,sampleRate,true,24000,callback,edits);
        };
        const auto baseline = render({});
        const std::array early {AutomationPoint{poll - 64,mEq1HiGain,highGain}};
        const std::array inside {AutomationPoint{poll + 23,mEq1HiGain,highGain}};
        const std::array late {AutomationPoint{callback == 64 ? 31104 : 31065,mEq1HiGain,highGain}};
        const auto firstPoll = render(early);
        const auto nextPoll = render(late);
        check(firstPoll == render(inside) && firstPoll != nextPoll && nextPoll != baseline,
              "MClass EQ uses the automation received by the callback owning its poll");
        check(std::equal(firstPoll.begin(),firstPoll.begin() + poll + latency,baseline.begin()) &&
              std::equal(nextPoll.begin(),nextPoll.begin() + poll + 512 + latency,baseline.begin()),
              "MClass EQ band changes wait for selector five");
    }
    std::cout << "PASS factory MClass EQ clock with aligned and uneven callbacks\n";
}

void checkFactoryVocoderMixClock(const char* pluginPath) {
    using namespace relay;
    const auto presets = std::filesystem::path(pluginPath) / "Contents/Resources/Presets/Malstrom Monsters";
    if (!std::filesystem::is_directory(presets)) return;
    constexpr int poll = 30976;
    constexpr int latency = 64;
    for (const auto callback : {64,95}) {
        const auto render = [&](std::span<const AutomationPoint> edits) {
            TestHost host(pluginPath);
            host.start();
            loadFactoryControlPreset(host,presets / "Complete settings/SW - MM 01.vstpreset");
            return host.render(35000,false,-1,nullptr,sampleRate,true,24000,callback,edits);
        };
        const auto baseline = render({});
        const std::array early {AutomationPoint{poll - 128,bvMix,1.}};
        const std::array inside {AutomationPoint{poll + 24,bvMix,1.}};
        const std::array wheel {AutomationPoint{poll + 24,modWheel,1.}};
        const std::array after {AutomationPoint{poll + 64,bvMix,1.}};
        const auto onPoll = render(early);
        const auto nextPoll = render(after);
        check(onPoll == render(inside) && onPoll == render(wheel),
              "factory BV512 receives direct and mapped writes assigned to the polling slice");
        check(std::equal(onPoll.begin(),onPoll.begin() + poll + latency,baseline.begin()) && onPoll != baseline,
              "factory BV512 first change reaches the measured mix poll");
        check(std::equal(nextPoll.begin(),nextPoll.begin() + poll + 512 + latency,baseline.begin()) && nextPoll != baseline,
              "a factory BV512 write on the following slice waits for the next poll");
        if (callback == 95) {
            constexpr int carriedPoll = poll + 512;
            // The callback at 31540 starts with the end of the polling slice.
            const std::array beforeBoundary {AutomationPoint{31539,bvMix,1.}};
            const std::array afterBoundary {AutomationPoint{31540,bvMix,1.}};
            const auto carried = render(afterBoundary);
            check(render(beforeBoundary) == nextPoll && carried != baseline &&
                std::equal(carried.begin(),carried.begin() + carriedPoll + 512 + latency,baseline.begin()),
                "a new callback cannot change the carried part of a factory BV512 slice");
        }
    }
    std::cout << "PASS factory BV512 Mix clock, direct and mapped edits with aligned and uneven callbacks\n";
}

void checkFactoryVocoderMixQueues(const char* pluginPath) {
    using namespace relay;
    const auto preset = std::filesystem::path(pluginPath) /
        "Contents/Resources/Presets/Malstrom Monsters/Complete settings/SW - MM 01.vstpreset";
    if (!std::filesystem::is_regular_file(preset)) return;
    constexpr int poll = 30976, nextPoll = poll + 512;
    const auto render = [&](int callback, std::span<const AutomationPoint> edits,
                            std::optional<float> savedMix = std::nullopt) {
        TestHost host(pluginPath);
        host.start();
        loadFactoryControlPreset(host,preset);
        auto audio = host.render(35000,false,-1,nullptr,sampleRate,true,24000,callback,edits);
        if (savedMix) {
            MemoryStream state;
            check(host.component->getState(&state) == kResultOk,"save the explicit BV512 Mix automation");
            state.seek(0,IBStream::kIBSeekSet,nullptr);
            check(host.controller->setComponentState(&state) == kResultOk &&
                  host.controller->getParamNormalized(bvMix) == *savedMix,
                  "render-only BV512 interpolation must preserve the explicit saved value");
        }
        return audio;
    };
    for (int callback : {95,128}) {
        const std::array pulseReference {AutomationPoint{poll,bvMix,2. / 127.},
                                         AutomationPoint{nextPoll,bvMix,0.}};
        const std::array reversalReference {AutomationPoint{poll,bvMix,125. / 127.},
                                            AutomationPoint{nextPoll,bvMix,0.}};
        const auto pulse = render(callback,pulseReference);
        const auto reversed = render(callback,reversalReference);
        for (auto id : {bvMix,modWheel}) {
            const std::array ramp {AutomationPoint{poll + 1,id,1.},AutomationPoint{poll + 64,id,0.}};
            check(render(callback,ramp,0.f) == pulse,
                  "factory BV512 samples direct and mapped ramps at the end of the owned slice");
            const std::array reversal {AutomationPoint{poll,id,0.},AutomationPoint{poll + 64,id,1.},
                                       AutomationPoint{poll + 127,id,0.}};
            check(render(callback,reversal,0.f) == reversed,
                  "factory BV512 uses the points bracketing each sampled slice");
        }
        const std::array overlap {
            AutomationPoint{poll + 1,modWheel,1.},AutomationPoint{poll + 40,bvMix,67. / 127.},
            AutomationPoint{poll + 64,modWheel,0.}};
        const std::array overlapReference {AutomationPoint{poll,bvMix,67. / 127.},
                                           AutomationPoint{nextPoll,bvMix,0.}};
        check(render(callback,overlap,0.f) == render(callback,overlapReference),
              "factory BV512 direct writes take precedence over a mapped ramp in their slice");
        const std::array directRamp {
            AutomationPoint{poll + 1,bvMix,1.},AutomationPoint{poll + 40,modWheel,67. / 127.},
            AutomationPoint{poll + 64,bvMix,0.}};
        check(render(callback,directRamp,0.f) == pulse,
              "factory BV512 direct ramps take precedence over a mapped write in their slice");
    }
    for (auto id : {bvMix,modWheel}) {
        const std::array edits {AutomationPoint{poll + 1,id,64. / 127.},
                                AutomationPoint{poll + 34,id,1.}};
        const std::array audible {AutomationPoint{poll,bvMix,64. / 127.}};
        check(render(31,edits,1.f) == render(31,audible),
              "factory BV512 audio drops a write in a callback with no new rack slice");
    }
    const auto afterBoundary = [&](bool flush, bool edit) {
        TestHost host(pluginPath);
        host.start();
        loadFactoryControlPreset(host,preset);
        host.render(poll + 64,false,-1,nullptr,sampleRate,true,24000,64);
        const std::array wheel {AutomationPoint{0,modWheel,1.}};
        if (flush) {
            ParameterChanges change;
            put(change,modWheel,1.,0);
            host.flush(change);
        }
        const std::span<const AutomationPoint> edits = edit && !flush ?
            std::span<const AutomationPoint>(wheel) : std::span<const AutomationPoint>();
        return host.render(2048,false,-1,nullptr,sampleRate,true,-1,64,edits);
    };
    const auto dryBoundary = afterBoundary(false,false);
    const auto flushedBoundary = afterBoundary(true,true);
    check(flushedBoundary == afterBoundary(false,true) && flushedBoundary != dryBoundary &&
          std::equal(flushedBoundary.begin(),flushedBoundary.begin() + 512,dryBoundary.begin()),
          "BV512 parameter flush preserves the preceding owned slice and applies at the next poll");
    std::cout << "PASS factory BV512 multipoint queues, direct priority and explicit state recall\n";
}

void checkFactoryBv512PowerFlush(const char* pluginPath) {
    using namespace relay;
    const auto preset = std::filesystem::path(pluginPath) /
        "Contents/Resources/Presets/Malstrom Monsters/Partial rack/SW - MM 07.vstpreset";
    if (!std::filesystem::is_regular_file(preset)) return;
    constexpr int poll = 30976;
    const auto render = [&](double value, bool flush) {
        TestHost host(pluginPath);
        host.start();
        loadFactoryControlPreset(host,preset);
        // The poll's slice is still in the processor's 64-frame output buffer.
        host.render(poll + 64,false,-1,nullptr,sampleRate,true,24000,64);
        const std::array edit {AutomationPoint{0,bvEnabled,value}};
        if (flush) {
            ParameterChanges change;
            put(change,bvEnabled,value,0);
            host.flush(change);
        }
        const auto audio = host.render(1536,false,-1,nullptr,sampleRate,true,-1,64,
            flush ? std::span<const AutomationPoint>() : std::span<const AutomationPoint>(edit));
        MemoryStream state;
        check(host.component->getState(&state) == kResultOk,"save explicit BV512 power");
        state.seek(0,IBStream::kIBSeekSet,nullptr);
        check(host.controller->setComponentState(&state) == kResultOk &&
              host.controller->getParamNormalized(bvEnabled) == normalise(bvEnabled,value),
              "BV512 power detent sampling preserves the explicit project state");
        return audio;
    };
    const auto on = render(.5,false);
    const auto bypass = render(0.,false);
    check(bypass != on && std::equal(bypass.begin(),bypass.begin() + 512,on.begin()),
          "BV512 power preserves the buffered slice and changes at the next poll");
    check(render(.25,true) == bypass && render(.75,true) == on &&
          render(.25,false) == bypass && render(.75,false) == on,
          "BV512 parameter-only writes and audio queues round native power ties alike");
    std::cout << "PASS factory BV512 power flush, native detents, and explicit state recall\n";
}

void checkFactoryEqAndTheatreQueues(const char* pluginPath) {
    using namespace relay;
    const auto presets = std::filesystem::path(pluginPath) / "Contents/Resources/Presets/Malstrom Monsters";
    if (!std::filesystem::is_directory(presets)) return;
    constexpr int callback = 95;
    const auto signedByte = [](int raw) { return .5 + (raw - 64.) / (raw <= 64 ? 128. : 126.); };
    const auto checkRack = [&](const char* file, int poll, Param rotary,
                               std::initializer_list<std::pair<Param,bool>> targets) {
        const auto render = [&](std::span<const AutomationPoint> edits) {
            TestHost host(pluginPath);
            host.start();
            loadFactoryControlPreset(host,presets / file);
            return host.render(39000,false,-1,nullptr,sampleRate,true,24000,callback,edits);
        };
        const auto baseline = render({});
        for (const auto& [target,isSigned] : targets) {
            const auto value = [=](int raw) { return isSigned ? signedByte(raw) : raw / 127.; };
            const std::array ramp {AutomationPoint{poll + 1,target,value(127)},
                                   AutomationPoint{poll + 64,target,value(84)}};
            const std::array detents {AutomationPoint{poll + 63,target,value(85)},ramp[1]};
            const auto expected = render(detents);
            check(expected != baseline && render(ramp) == expected,
                  "factory EQ and Theatre direct automation samples the owned rack slice");
            if (!isSigned) continue;
            const std::array crossing {AutomationPoint{poll + 1,target,value(0)},
                                       AutomationPoint{poll + 70,target,value(84)}};
            const std::array crossingDetents {AutomationPoint{poll + 63,target,value(75)},crossing[1]};
            check(render(crossing) == render(crossingDetents),
                  "factory signed effect automation interpolates on the native byte axis");
            for (const auto& [lower,expectedByte] : {std::pair{63,63},std::pair{64,65}}) {
                const std::array tie {AutomationPoint{poll + 62,target,value(lower)},
                                      AutomationPoint{poll + 64,target,value(lower + 1)}};
                const std::array tieDetents {AutomationPoint{poll + 63,target,value(expectedByte)},tie[1]};
                check(render(tie) == render(tieDetents),
                      "factory signed effect automation rounds half detents away from signed zero");
            }
        }
        const std::array mapped {AutomationPoint{poll + 1,rotary,1.}, AutomationPoint{poll + 64,rotary,84. / 127.}};
        const std::array detents {AutomationPoint{poll + 63,rotary,85. / 127.},mapped[1]};
        const auto expected = render(detents);
        check(expected != baseline && render(mapped) == expected,
              "factory EQ and Theatre mapped automation follows the measured rack slice");
    };
    checkRack("Complete settings/SW - MM 01.vstpreset",31552,rackRotary3,{{mEq1HiGain,true}});
    checkRack("Partial rack/SW - MM 07.vstpreset",31936,rackRotary4,
              {{convolutionMix,false},{convolutionDecay,false},{convolutionHighEq,true}});
    std::cout << "PASS factory MClass EQ and Theatre Rear direct and mapped automation queues\n";
}

void checkTheatrePower(const char* pluginPath) {
    using namespace relay;
    const auto assets = std::filesystem::path(pluginPath) / "Contents/Resources/Theatre Rear";
    if (!std::filesystem::is_directory(assets)) return;

    constexpr int poll = 24768;
    constexpr int resume = poll + 512 + 5056;
    constexpr int length = resume + 512;
    const auto run = [&](int callbackSize, double variant,std::span<const AutomationPoint> timeline = {}) {
        TestHost host(pluginPath);
        host.start();
        ParameterChanges setup;
        put(setup,convolutionVariant,variant);
        put(setup,convolutionMode,.5);
        put(setup,convolutionMix,42. / 127);
        put(setup,subLevel,0);
        put(setup,sustainA,1);
        put(setup,sustainB,1);
        host.flush(setup);
        return host.render(length,false,-1,nullptr,sampleRate,true,17,callbackSize,timeline);
    };

    constexpr std::array missed {AutomationPoint{poll - 64,convolutionMode,1.},
                                 AutomationPoint{poll,convolutionMode,.5}};
    constexpr std::array caught {AutomationPoint{poll,convolutionMode,1.},
                                 AutomationPoint{poll + 64,convolutionMode,.5}};
    for (int callbackSize : {19,64,128}) {
        const auto steady = run(callbackSize,.5);
        const auto ignored = run(callbackSize,.5,missed);
        const auto stopped = run(callbackSize,.5,caught);
        check(rms(steady,poll,resume) > .001,"audible Theatre Rear fixture before power switch");
        check(steady == ignored,"Theatre Rear ignores a power pulse between control polls");
        check(std::equal(steady.begin(),steady.begin() + poll,stopped.begin()),
              "Theatre Rear automation does not mute the preceding output block");
        check(rms(stopped,poll,resume) == 0.,"Theatre Rear mutes on its poll and waits through restart");
        check(rms(stopped,resume,resume + 64) > .001,"Theatre Rear returns dry on the measured block");
    }
    for (double initial : {.0,.5}) {
        const std::array changed {AutomationPoint{poll,convolutionVariant,.5 - initial},
                                  AutomationPoint{poll,convolutionMode,1.}};
        const auto steady = run(64,initial);
        const auto switched = run(64,initial,changed);
        check(rms(steady,poll,poll + 128) > .001,"audible outgoing Theatre Rear response");
        check(std::equal(steady.begin(),steady.begin() + poll + 64,switched.begin()),
              "new Theatre Rear response power leaves buffered old audio intact");
        check(rms(switched,poll + 64,length) == 0.,"an explicitly Off destination starts silent");
    }
}

void checkFactoryTheatreMixClock(const char* pluginPath) {
    using namespace relay;
    const auto bundle = std::filesystem::path(pluginPath);
    const auto preset = bundle / "Contents/Resources/Presets/Malstrom Monsters/Partial rack/SW - MM 05.vstpreset";
    if (!std::filesystem::is_regular_file(preset)) return;
    constexpr int poll = 30912;
    constexpr int latency = 64;
    for (const int callback : {64,95}) {
        const auto render = [&](std::span<const AutomationPoint> edits) {
            TestHost host(pluginPath);
            host.start();
            loadFactoryControlPreset(host,preset);
            return host.render(35000,false,-1,nullptr,sampleRate,true,24000,callback,edits);
        };
        const auto baseline = render({});
        const std::array early {AutomationPoint{poll - 192,convolutionMix,1.}};
        const std::array inside {AutomationPoint{poll + 24,convolutionMix,1.}};
        const std::array wheel {AutomationPoint{poll + 24,modWheel,1.}};
        const std::array after {AutomationPoint{callback == 95 ? 30970 : poll + 64,convolutionMix,1.}};
        const auto onPoll = render(early);
        const auto nextPoll = render(after);
        check(onPoll == render(inside) && onPoll == render(wheel),
              "factory fixed Theatre Rear polls direct and mapped Mix on the same slice");
        check(std::equal(onPoll.begin(),onPoll.begin() + poll + latency,baseline.begin()) && onPoll != baseline,
              "fixed Theatre Rear does not change before its Mix poll");
        check(std::equal(nextPoll.begin(),nextPoll.begin() + poll + 512 + latency,baseline.begin()) && nextPoll != baseline,
              "the following slice cannot change the current fixed Theatre Rear Mix poll");
    }
    std::cout << "PASS factory fixed Theatre Rear Mix clock and direct and mapped edits on aligned and uneven callbacks\n";
}

void checkFactoryTheatreResponseClock(const char* pluginPath) {
    using namespace relay;
    const auto preset = std::filesystem::path(pluginPath) /
        "Contents/Resources/Presets/Malstrom Monsters/Partial rack/SW - MM 07.vstpreset";
    if (!std::filesystem::is_regular_file(preset)) return;
    constexpr int poll = 30912;
    constexpr int firstResponse = 32128 + 64;
    const auto close = [](float left, float right) { return std::abs(left - right) <= 1.e-6f; };
    for (const int callback : {64,95}) {
        const auto render = [&](std::span<const AutomationPoint> edits) {
            TestHost host(pluginPath);
            host.start();
            loadFactoryControlPreset(host,preset);
            return host.render(36000,false,-1,nullptr,sampleRate,true,24000,callback,edits);
        };
        const std::array early {AutomationPoint{poll - 192,convolutionHighEq,1.}};
        const std::array late {AutomationPoint{poll + 63,convolutionHighEq,1.}};
        const std::array following {AutomationPoint{poll + 64,convolutionHighEq,1.}};
        const auto baseline = render({});
        const auto onPoll = render(early);
        const auto nextPoll = render(following);
        check(std::equal(onPoll.begin(),onPoll.begin() + firstResponse,baseline.begin(),close) &&
              !std::equal(onPoll.begin(),onPoll.end(),baseline.begin(),close),
              "factory Theatre response partitions follow the first audible input slice");
        check(onPoll != nextPoll && render(late) == (callback == 64 ? onPoll : nextPoll),
              "factory Theatre response edits follow the callback that owns the polling slice");
    }
    std::cout << "PASS factory Theatre Rear response clock and first-input convolution phase\n";
}

void checkRestoreDuringAutomation(const char* pluginPath) {
    using namespace relay;
    TestHost host(pluginPath);
    host.start();
    MemoryStream replacement;
    auto values = initialParameters();
    values[gain] = .75f;
    IBStreamer writer(&replacement,kLittleEndian);
    check(writer.writeInt32(0x47524C59) && writer.writeInt32(2) &&
          writer.writeInt32(paramCount),"write replacement header");
    for (const auto value : values)
        check(writer.writeFloat(value),"write replacement parameter");
    replacement.seek(0,IBStream::kIBSeekSet,nullptr);

    struct BlockedChanges final : ParameterChanges {
        std::latch entered {1}, resume {1};
        int32 PLUGIN_API getParameterCount() override {
            if (!entered.try_wait()) entered.count_down();
            resume.wait();
            return ParameterChanges::getParameterCount();
        }
    } changes;
    put(changes,gain,.25);
    ProcessData data;
    data.inputParameterChanges = &changes;
    tresult processed = kResultFalse;
    std::thread audio([&] { processed = host.processor->process(data); });
    changes.entered.wait();
    const auto restored = host.component->setState(&replacement);
    changes.resume.count_down();
    audio.join();
    check(restored == kResultOk && processed == kResultOk,"restore while automation callback is in flight");

    const auto checkGain = [&](float expected) {
        MemoryStream saved;
        check(host.component->getState(&saved) == kResultOk,"save after in-flight restore");
        saved.seek(0,IBStream::kIBSeekSet,nullptr);
        check(host.controller->setComponentState(&saved) == kResultOk &&
              host.controller->getParamNormalized(gain) == expected,"save captures the latest processor generation");
    };
    checkGain(.75f);
    ParameterChanges next;
    host.flush(next);
    checkGain(.75f);
    put(next,gain,.5);
    host.flush(next);
    checkGain(.5f);
}

void checkRackMacroState(const char* pluginPath) {
    using namespace relay;
    auto settings = initialParameters();
    settings[cutoffA] = .833f;
    const auto map = [&](Param slot,unsigned source,Param target,RackMacroValue type,int minimum,int maximum) {
        const auto selector = (target + 1u) | source << 10 | static_cast<unsigned>(type) << 13 | 1u << 16;
        settings[slot] = static_cast<float>(selector) / rackSelectorScale;
        settings[slot + 1] = static_cast<float>(minimum + rackRangeBias) / rackRangeScale;
        settings[slot + 2] = static_cast<float>(maximum + rackRangeBias) / rackRangeScale;
    };
    map(rackRoute1,0,cutoffA,RackMacroValue::unit,114,30);
    map(rackRoute2,0,indexA,RackMacroValue::unit,0,127);
    map(rackRoute3,4,refLegato,RackMacroValue::choice,0,1);
    map(rackRoute4,6,bvMix,RackMacroValue::unit,0,127);
    map(rackRoute5,3,sweeperWet,RackMacroValue::fixed,0,4194304);
    map(rackRoute6,3,sweeperFeedback,RackMacroValue::fixed,0,1310720);
    map(rackRoute7,1,shapeA,RackMacroValue::choice,11,10);
    map(rackRoute8,1,screamBody,RackMacroValue::choice,0,1);
    map(rackRoute9,1,phaserEnabled,RackMacroValue::bypass,2,1);
    map(rackRoute10,1,bvEnabled,RackMacroValue::power,2,1);
    settings[shapeA] = 10.f / specs[shapeA].steps;
    settings[screamBody] = 1.f;
    settings[phaserEnabled] = 1.f;
    settings[bvEnabled] = .5f;
    MemoryStream preset;
    IBStreamer writer(&preset,kLittleEndian);
    check(writer.writeInt32(0x47524C59) && writer.writeInt32(2) && writer.writeInt32(paramCount),
          "write macro fixture state header");
    for (const auto value : settings)
        check(writer.writeFloat(value),"write macro fixture parameter");
    const auto rewind = [](MemoryStream& stream) { stream.seek(0,IBStream::kIBSeekSet,nullptr); };
    TestHost host(pluginPath);
    rewind(preset);
    check(host.component->setState(&preset) == kResultOk,"recall macro fixture processor state");
    rewind(preset);
    check(host.controller->setComponentState(&preset) == kResultOk,"recall macro fixture editor state");
    check(host.controller->getParamNormalized(cutoffA) == settings[cutoffA],
          "load preserves the saved target until a macro moves");
    const auto checkTargets = [](IEditController& editor) {
        check(editor.getParamNormalized(cutoffA) == 72.f/127 &&
              editor.getParamNormalized(indexA) == 64.f/127,"rotary drives both ascending and descending ranges");
        check(editor.getParamNormalized(refLegato) == 1.f && editor.getParamNormalized(bvMix) == 41.f/127,
              "switch and mod wheel drive their own targets");
        check(editor.getParamNormalized(sweeperWet) == 2113665.f/4194304 &&
              editor.getParamNormalized(sweeperFeedback) == 660520.f/4194304,
              "MM01 Flanger rotary preserves independent fixed-point Wet and Feedback ranges");
        check(editor.getParamNormalized(shapeA) == 11.f / specs[shapeA].steps &&
              editor.getParamNormalized(screamBody) == 0.f &&
              editor.getParamNormalized(phaserEnabled) == 0.f && editor.getParamNormalized(bvEnabled) == 0.f,
              "legacy stepped and power assignments truncate at the middle rotary detent");
    };
    ParameterChanges automation;
    for (const auto [source,value] : {std::pair{rackRotary1,64.f/127},std::pair{rackRotary2,64.f/127},
                                     std::pair{rackSwitch1,1.f},
                                     std::pair{modWheel,41.f/127},std::pair{rackRotary4,64.f/127}}) {
        int32 queueIndex = 0, pointIndex = 0;
        const auto id = static_cast<ParamID>(source);
        check(host.controller->setParamNormalized(id,value) == kResultOk,"move a macro source in the editor");
        check(automation.addParameterData(id,queueIndex)->addPoint(0,value,pointIndex) == kResultOk,
              "queue the same macro for processor automation");
    }
    check(host.controller->getParamNormalized(cutoffA) == settings[cutoffA],
          "untimestamped controller callbacks do not guess target updates");
    ParameterChanges mapped;
    host.flush(automation,&mapped);
    for (int32 i = 0; i < mapped.getParameterCount(); ++i) {
        auto* queue = mapped.getParameterData(i);
        int32 offset = -1;
        ParamValue value = 0;
        check(queue && queue->getPoint(0,offset,value) == kResultOk && offset == 0 &&
              host.controller->setParamNormalized(queue->getParameterId(),value) == kResultOk,
              "host forwards canonical mapped target");
    }
    checkTargets(*host.controller);
    MemoryStream saved;
    check(host.component->getState(&saved) == kResultOk,"save edited macro and target state");
    TestHost restored(pluginPath);
    rewind(saved);
    check(restored.component->setState(&saved) == kResultOk,"restore edited macro processor state");
    rewind(saved);
    check(restored.controller->setComponentState(&saved) == kResultOk,"restore edited macro editor state");
    checkTargets(*restored.controller);
    check(restored.controller->getParamNormalized(rackRotary1) == 64.f/127 &&
          restored.controller->getParamNormalized(rackRoute4) == settings[rackRoute4],
          "project recall preserves current macro positions and assignments");
    for (const bool targetFirst : {true,false}) {
        ParameterChanges simultaneous;
        if (targetFirst) put(simultaneous,cutoffA,.25);
        put(simultaneous,rackRotary1,.75);
        if (!targetFirst) put(simultaneous,cutoffA,.25);
        host.flush(simultaneous);
        MemoryStream state;
        check(host.component->getState(&state) == kResultOk,"save simultaneous automation");
        rewind(state);
        check(host.controller->setComponentState(&state) == kResultOk &&
              host.controller->getParamNormalized(cutoffA) == .25,
              "explicit target automation wins over a macro at the same offset regardless of queue order");
    }
    ParameterChanges sequential;
    put(sequential,rackRotary1,1.f,10);
    put(sequential,cutoffA,.25);
    host.flush(sequential);
    MemoryStream state;
    check(host.component->getState(&state) == kResultOk,"save sequential automation");
    rewind(state);
    check(host.controller->setComponentState(&state) == kResultOk &&
          host.controller->getParamNormalized(cutoffA) == 30.f/127,
          "zero-sample flush applies direct and macro automation in timestamp order");
    std::cout << "PASS saved rack macros, multi-target ranges, button and wheel automation, and state round trip\n";
}

template<class T> void writeValue(std::ofstream& f, const T& value) {
    f.write(reinterpret_cast<const char*>(&value), sizeof(T));
}

void writeWave(const std::filesystem::path& path, const std::vector<float>& samples) {
    std::ofstream f(path, std::ios::binary);
    const uint32 bytes = static_cast<uint32>(samples.size() * 2);
    f.write("RIFF", 4); writeValue(f, bytes + 36);
    f.write("WAVEfmt ", 8); writeValue(f, uint32(16));
    writeValue(f, uint16(1)); writeValue(f, uint16(1));
    writeValue(f, uint32(sampleRate)); writeValue(f, uint32(sampleRate * 2));
    writeValue(f, uint16(2)); writeValue(f, uint16(16)); f.write("data", 4);
    writeValue(f, bytes);
    for (float sample : samples)
        writeValue(f, int16(std::lround(std::clamp(sample, -1.f, 1.f) * 32767.f)));
    check(bool(f), "write render");
}

void preview(TestHost& host, const std::filesystem::path& file, bool localBank, const char* bundle) {
    auto& controller = *host.controller;
    auto view = owned(controller.createView(ViewType::kEditor));
    check(view && view->isPlatformTypeSupported(kPlatformTypeHWND) == kResultOk, "Win32 editor");
    ViewRect size {};
    check(view->getSize(&size) == kResultOk, "editor size");
    HWND parent = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0,
        size.getWidth(), size.getHeight(), nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    check(parent != nullptr, "editor parent");
    check(view->attached(parent, kPlatformTypeHWND) == kResultOk, "editor attached");
    HWND child = GetWindow(parent, GW_CHILD);
    check(child && view->canResize() == kResultOk, "editor child and resize");
    const auto capture = [&](const std::filesystem::path& path) {
        if (path.empty()) return;
        BITMAPINFO info {};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = size.getWidth();
        info.bmiHeader.biHeight = -size.getHeight();
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        void* pixels = nullptr;
        HBITMAP image = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        HDC dc = CreateCompatibleDC(nullptr);
        check(dc && image, "editor capture buffer");
        auto old = SelectObject(dc, image);
        SendMessageW(child, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT);
        GdiFlush();
        const DWORD bytes = size.getWidth() * size.getHeight() * 4;
        std::ofstream out(path, std::ios::binary);
        BITMAPFILEHEADER header {0x4d42, bytes + 54, 0, 0, 54};
        writeValue(out, header);
        writeValue(out, info.bmiHeader);
        out.write(static_cast<const char*>(pixels), bytes);
        SelectObject(dc, old);
        DeleteDC(dc);
        DeleteObject(image);
        check(bool(out), "editor capture file");
    };
    const auto capturePage = [&](const wchar_t* suffix) {
        if (!file.empty()) capture(file.parent_path() / (file.stem().wstring()+suffix+L".bmp"));
    };
    const int designWidth = size.getWidth();
    const int designHeight = size.getHeight();
    const auto point = [&](int x, int y) {
        return MAKELPARAM(MulDiv(x,size.getWidth(),designWidth),MulDiv(y,size.getHeight(),designHeight));
    };
    const auto click = [&](int x, int y, WPARAM modifiers=0) {
        SendMessageW(child, WM_LBUTTONDOWN, MK_LBUTTON | modifiers, point(x,y));
        SendMessageW(child, WM_LBUTTONUP, 0, point(x,y));
    };
    const auto drag = [&](int x, int y, int dx, int dy) {
        SendMessageW(child, WM_LBUTTONDOWN, MK_LBUTTON, point(x,y));
        SendMessageW(child, WM_MOUSEMOVE, MK_LBUTTON, point(x+dx,y+dy));
        SendMessageW(child, WM_LBUTTONUP, 0, point(x+dx,y+dy));
    };
    const auto dragUp = [&](int x, int y) { drag(x,y,0,-36); };
    const auto rackRowCenter = [](std::size_t row) {
        constexpr auto rows = relay::orderedInserts(relay::initialParameters()).size() + 1;
        constexpr auto rowHeight = std::min(24,(702 - 124) / static_cast<int>(rows));
        return 124 + rowHeight * static_cast<int>(row) + (rowHeight - 3) / 2;
    };
    const auto set = [&](relay::Param id, double value) {
        check(controller.setParamNormalized(id,value) == kResultOk, "set editor host parameter");
        SendMessageW(child,WM_TIMER,1,0);
    };
    capture(file);
    if (controller.getParamNormalized(relay::bvVocoder) >= .5) {
        click(584,34);
        auto insertParameters = relay::initialParameters();
        for (auto id : relay::orderedInserts(insertParameters))
            insertParameters[id] = static_cast<float>(controller.getParamNormalized(id));
        const auto order = relay::orderedInserts(insertParameters);
        const auto slot = std::ranges::find(order,relay::bvOrder)-order.begin();
        click(110,rackRowCenter(slot));
        capturePage(L"-vocoder");
        click(365,34);
    }
    set(relay::indexA,.25);
    drag(246,354,55,0);
    check(controller.getParamNormalized(relay::indexA) > .4, "Index slider edits host parameter");
    click(246,354,MK_CONTROL);
    check(controller.getParamNormalized(relay::indexA) == relay::specs[relay::indexA].initial, "slider resets");
    set(relay::motionA,.25);
    dragUp(235,393);
    check(controller.getParamNormalized(relay::motionA) > .45, "Motion dial edits host parameter");

    const double before = controller.getParamNormalized(relay::soundSource);
    const auto wave = localBank && before >= .5 ? relay::refWaveA : relay::waveA;
    set(wave,0);
    click(391,140);
    check(controller.getParamNormalized(wave) == 1, "previous graintable wraps to the last entry");
    click(425,140);
    check(controller.getParamNormalized(wave) == 0, "next graintable wraps back to the first entry");
    const auto attackA = controller.getParamNormalized(relay::attackA);
    set(relay::attackB,0);
    click(157,508);
    dragUp(60,652);
    check(controller.getParamNormalized(relay::attackB) > .2 &&
          controller.getParamNormalized(relay::attackA) == attackA, "Amp B tab edits its own envelope");
    click(70,508);
    if (localBank && before >= .5) {
        const auto route = controller.getParamNormalized(relay::routeAFilter);
        click(904,492);
        check(controller.getParamNormalized(relay::routeAFilter) != route, "routing switch edits oscillator A path");
        click(904,492);
        set(relay::riffMacroEnabled,1);
        set(relay::riffMacro,0);
        dragUp(619,650);
        check(controller.getParamNormalized(relay::riffMacro) > .2, "Synth page Mod B uses the active macro");
    }
    click(803,37);
    check(controller.getParamNormalized(relay::soundSource) != before, "source switch edits host parameter");
    if (before >= .5) capturePage(L"-original");
    click(803,37);
    click(469,35);
    capturePage(L"-modulation");
    set(relay::rateA,.25);
    dragUp(88,300);
    check(controller.getParamNormalized(relay::rateA) > .4, "modulation page edits rate");
    if (localBank && before >= .5) {
        set(relay::riffMacroEnabled,1);
        set(relay::riffMacro,0);
        dragUp(649,300);
        check(controller.getParamNormalized(relay::riffMacro) > .2, "Mod B dial edits active rate macro");
        set(relay::riffMacroEnabled,0);
        set(relay::rateB,0);
        dragUp(649,300);
        check(controller.getParamNormalized(relay::rateB) > .2, "Mod B dial edits rate when macro is off");
    }

    click(584,34);
    capturePage(L"-effects");
    set(relay::orderScream,2.0/15);
    set(relay::rvPlateOrder,0);
    auto insertParameters = relay::initialParameters();
    for (auto id : relay::orderedInserts(insertParameters))
        insertParameters[id] = static_cast<float>(controller.getParamNormalized(id));
    const auto order = relay::orderedInserts(insertParameters);
    const auto plateSlot = std::ranges::find(order,relay::rvPlateOrder)-order.begin();
    click(110,rackRowCenter(plateSlot));
    const double gate = controller.getParamNormalized(relay::rvPlateGate);
    click(389,372);
    check(controller.getParamNormalized(relay::rvPlateGate) != gate, "rack follows insert position and can edit Plate Gate");
    const auto echoSlot = std::ranges::find(order,relay::echoOrder)-order.begin();
    click(110,rackRowCenter(echoSlot));
    const auto echoTriggerPoint = point(480,315);
    for (const auto release : {WM_LBUTTONUP,WM_CANCELMODE}) {
        SendMessageW(child,WM_LBUTTONDOWN,MK_LBUTTON,echoTriggerPoint);
        check(controller.getParamNormalized(relay::echoTrigger) == 1., "Echo Trigger opens while held");
        SendMessageW(child,release,0,echoTriggerPoint);
        check(controller.getParamNormalized(relay::echoTrigger) == 0., "Echo Trigger closes on release or cancellation");
    }
    const double ott = controller.getParamNormalized(relay::ottEnabled);
    click(110,rackRowCenter(order.size()));
    click(1044,117);
    check(controller.getParamNormalized(relay::ottEnabled) != ott, "rack edits post-insert OTT state");
    click(52,rackRowCenter(order.size()));
    check(controller.getParamNormalized(relay::ottEnabled) == ott, "rack row powers OTT without opening the insert");
    set(relay::ottHighThreshold,.5);
    dragUp(812,612);
    check(controller.getParamNormalized(relay::ottHighThreshold) > .7 &&
          controller.getParamNormalized(relay::ottLowThreshold) == .5, "OTT threshold edits only the selected band");
    const auto downward = controller.getParamNormalized(relay::ottLowDown);
    click(1040,393);
    check(controller.getParamNormalized(relay::ottLowDown) != downward, "OTT band downward switch");
    set(relay::ottHighThreshold,.5);
    set(relay::ottLowDown,downward);
    set(relay::ottCrossover,.5);
    set(relay::ottTime,.5);
    set(relay::gain,.5);
    set(relay::ottEnabled,1);
    host.start();
    ParameterChanges meterSettings;
    for (ParamID id = 0; id < relay::paramCount; ++id) {
        const auto parameter = static_cast<relay::Param>(id);
        put(meterSettings,parameter,controller.getParamNormalized(id));
    }
    const auto meterAudio = host.render(16384,false,-1,&meterSettings);
    check(rms(meterAudio,8192,16384) > .001, "audible input for the editor meter capture");
    SendMessageW(child,WM_TIMER,1,0);
    capturePage(L"-ott");

    size = {0,0,700,450};
    check(view->checkSizeConstraint(&size) == kResultOk && view->onSize(&size) == kResultOk &&
          size.getWidth() < designWidth, "editor supports a smaller host window");
    click(359,34);
    capturePage(L"-compact");
    set(relay::subLevel,0);
    dragUp(57,145);
    check(controller.getParamNormalized(relay::subLevel) > .2, "scaled clean-sub dial edits host parameter");
    const auto catalog = std::filesystem::path(bundle)/L"Contents"/L"Resources"/L"Presets";
    const bool hasCatalog = std::filesystem::is_directory(catalog);
    MemoryStream savedEditor, savedSound;
    if (hasCatalog) {
        click(1128,35);
        ParameterChanges processorOnly;
        put(processorOnly,relay::ottHighThreshold,.75);
        host.flush(processorOnly);
        const auto oldSub = controller.getParamNormalized(relay::subLevel);
        const int direction = oldSub >= .5 ? 18 : -18;
        drag(57,145,0,direction);
        const auto intermediateSub = controller.getParamNormalized(relay::subLevel);
        drag(57,145,0,direction);
        const auto pendingSub = controller.getParamNormalized(relay::subLevel);
        check(pendingSub != intermediateSub && intermediateSub != oldSub,
              "edit the same preset knob twice before host automation reaches the processor");
        ParameterChanges partiallyDelivered;
        put(partiallyDelivered,relay::subLevel,intermediateSub);
        host.flush(partiallyDelivered);
        click(1128,35);
        check(controller.getParamNormalized(relay::ottHighThreshold) != .75, "visiting another preset loads its own sound");
        set(relay::ottHighThreshold,.125);
        ParameterChanges delivered;
        put(delivered,relay::ottHighThreshold,.125);
        host.flush(delivered);
        click(1093,35);
        check(controller.getParamNormalized(relay::ottHighThreshold) == .75 &&
              controller.getParamNormalized(relay::subLevel) == pendingSub,
              "preset A restores processor-only automation and the last partially delivered editor gesture");
        check(controller.getState(&savedEditor) == kResultOk && host.component->getState(&savedSound) == kResultOk,
            "save project component and preset drafts");
    }
    check(view->removed() == kResultOk, "editor removed");
    if (hasCatalog) {
        const auto nextPreset = [&](IEditController& target, IPlugView& targetView) {
            HWND targetChild = GetWindow(parent,GW_CHILD);
            check(targetChild != nullptr,"reopened editor child");
            ViewRect targetSize {};
            check(targetView.getSize(&targetSize) == kResultOk,"reopened editor size");
            const auto next = MAKELPARAM(MulDiv(1128,targetSize.getWidth(),designWidth),
                                         MulDiv(35,targetSize.getHeight(),designHeight));
            SendMessageW(targetChild,WM_LBUTTONDOWN,MK_LBUTTON,next);
            SendMessageW(targetChild,WM_LBUTTONUP,0,next);
            check(target.getParamNormalized(relay::ottHighThreshold) == .125,
                "reopening keeps the next preset's draft and navigation position");
        };
        auto sameEditor = owned(controller.createView(ViewType::kEditor));
        check(sameEditor && sameEditor->attached(parent,kPlatformTypeHWND) == kResultOk,"reopen same instance editor");
        check(controller.getParamNormalized(relay::ottHighThreshold) == .75,"editor close preserves the edited knob");
        nextPreset(controller,*sameEditor);
        check(sameEditor->removed() == kResultOk,"remove the reopened editor");
        const auto* savedBytes = static_cast<const char*>(savedEditor.getData());
        std::vector<char> staleBytes(savedBytes,savedBytes + savedEditor.getSize());
        staleBytes[3 * sizeof(int32)] = 'P';
        MemoryStream staleEditor(staleBytes.data(),staleBytes.size());
        for (const int loadController : {0,1,2}) {
            TestHost reopened(bundle);
            savedEditor.seek(0,IBStream::kIBSeekSet,nullptr);
            if (loadController == 1)
                check(reopened.controller->setState(&savedEditor) == kResultOk,"restore controller chunk first");
            savedSound.seek(0,IBStream::kIBSeekSet,nullptr);
            check(reopened.component->setState(&savedSound) == kResultOk,"restore project sound");
            savedSound.seek(0,IBStream::kIBSeekSet,nullptr);
            check(reopened.controller->setComponentState(&savedSound) == kResultOk,"restore controller parameters");
            if (loadController == 2) {
                check(reopened.controller->setState(&staleEditor) == kResultOk,"restore stale controller chunk last");
                MemoryStream controllerState;
                check(reopened.controller->getState(&controllerState) == kResultOk &&
                      controllerState.getSize() == savedEditor.getSize() &&
                      std::memcmp(controllerState.getData(),savedBytes,savedEditor.getSize()) == 0,
                      "component state owns the cursor and drafts");
            }
            check(reopened.controller->getParamNormalized(relay::ottHighThreshold) == .75,"project restores active draft");
            auto reopenedView = owned(reopened.controller->createView(ViewType::kEditor));
            check(reopenedView && reopenedView->attached(parent,kPlatformTypeHWND) == kResultOk,"reopen drafted project editor");
            nextPreset(*reopened.controller,*reopenedView);
            MemoryStream restoredB;
            check(reopened.component->getState(&restoredB) == kResultOk,"read processor after recalling project draft");
            float threshold = 0.f;
            std::memcpy(&threshold,static_cast<const char*>(restoredB.getData()) +
                3*sizeof(int32)+relay::ottHighThreshold*sizeof(float),sizeof(threshold));
            check(threshold == .125f,"project draft is applied to the processor");
            check(reopenedView->removed() == kResultOk,"reopened editor removed");
        }
        std::cout << "PASS preset cursor, edited knob, reopened editor, and component-only project restore\n";
    }
    DestroyWindow(parent);
}
} // namespace

int main(int argc, char** argv) {
    try {
        SetEnvironmentVariableW(L"GRAIN_RELAY_NATIVE_EDITOR",L"1");
        check(argc >= 2, "pass the Grain Relay.vst3 bundle path");
        checkRackMacroState(argv[1]);
        checkFactoryCombRouting(argv[1]);
        checkFactoryModulatorControlClock(argv[1]);
        checkFactorySmoothedControlClock(argv[1]);
        checkFactoryMClassEqClock(argv[1]);
        checkFactoryVocoderMixClock(argv[1]);
        checkFactoryVocoderMixQueues(argv[1]);
        checkFactoryBv512PowerFlush(argv[1]);
        checkFactoryEqAndTheatreQueues(argv[1]);
        checkFactoryTheatreMixClock(argv[1]);
        checkFactoryTheatreResponseClock(argv[1]);
        checkFactoryTransportStop(argv[1]);
        checkFactoryDamperClock(argv[1]);
        checkTheatrePower(argv[1]);
        checkOttOnset();
        for (const auto crossover : {0,1,2})
            checkOttBands(crossover);
        checkLowRateScreamBody();
        TestHost h(argv[1]);
        checkRestoreDuringAutomation(argv[1]);
        check(h.controller->getParameterCount() == relay::paramCount, "all parameters exposed");
        h.start();
        MemoryStream defaults;
        check(h.component->getState(&defaults) == kResultOk, "save default state");
        {
            auto* data = static_cast<const char*>(defaults.getData());
            std::vector<char> legacy(data, data + defaults.getSize());
            const int32 version = 1;
            const float on = 1.f;
            const auto stateOffset = [](relay::Param id) { return 3 * sizeof(int32) + id * sizeof(float); };
            const int32 count = relay::ottEnabled;
            legacy.resize(stateOffset(relay::ottEnabled));
            memcpy(legacy.data() + 2 * sizeof(int32), &count, sizeof(count));
            memcpy(legacy.data() + sizeof(int32), &version, sizeof(version));
            memcpy(legacy.data() + stateOffset(relay::delayEnabled), &on, sizeof(on));
            memcpy(legacy.data() + stateOffset(relay::rv7Algorithm), &on, sizeof(on));
            MemoryStream oldState(legacy.data(), legacy.size());
            check(h.component->setState(&oldState) == kResultOk, "load version 1 processor state");
            oldState.seek(0, IBStream::kIBSeekSet, nullptr);
            check(h.controller->setComponentState(&oldState) == kResultOk, "load version 1 controller state");
            MemoryStream upgraded;
            check(h.component->getState(&upgraded) == kResultOk, "save upgraded state");
            for (const auto id : {relay::delayEnabled, relay::rv7Algorithm}) {
                const float expected = id == relay::delayEnabled ? .5f : 1.f / 9.f;
                float value = 0;
                memcpy(&value, static_cast<const char*>(upgraded.getData()) + stateOffset(id), sizeof(value));
                check(value == expected && h.controller->getParamNormalized(id) == expected,
                    "version 1 DDL On and RV-7 Large Hall retain their choices");
            }
            defaults.seek(0, IBStream::kIBSeekSet, nullptr);
            check(h.component->setState(&defaults) == kResultOk, "restore default processor state after migration");
        }
        const auto plain = h.render(24000, false, 9000);
        check(rms(plain, 0, 81) == 0 && rms(plain, 200, 5000) > 0.005, "sample-offset note and audible audio");
        check(rms(plain, 22000, 24000) < rms(plain, 3000, 5000) * .05, "note release");

        h.start();
        ParameterChanges wet;
        put(wet, relay::ottEnabled, 1);
        const auto compressed = h.render(24000, false, 9000, &wet);
        check(compressed != plain && rms(compressed, 200, 5000) > .002, "OTT shapes audible instrument audio");
        MemoryStream ottState;
        check(h.component->getState(&ottState) == kResultOk, "save OTT state");
        ottState.seek(0, IBStream::kIBSeekSet, nullptr);
        check(h.controller->setComponentState(&ottState) == kResultOk &&
            h.controller->getParamNormalized(relay::ottEnabled) == 1.0, "recall enabled OTT state");
        h.start();
        ParameterChanges mixOff;
        put(mixOff, relay::ottMix, 0);
        const auto uncompressed = h.render(24000, false, 9000, &mixOff);
        check(uncompressed == plain, "zero OTT mix recalls the exact dry instrument audio");
        defaults.seek(0, IBStream::kIBSeekSet, nullptr);
        check(h.component->setState(&defaults) == kResultOk, "restore default processor state after OTT test");

        h.start();
        ParameterChanges echo;
        constexpr float savedPan = 91.f / 127;
        constexpr float savedRoll = 83.f / 127;
        constexpr float savedDelayTrim = 39.f / 127;
        put(echo, relay::echoMode, .5f);
        put(echo, relay::echoPingPong, 1.);
        put(echo, relay::echoPingPongPan, savedPan);
        put(echo, relay::echoDriveType, .75);
        put(echo, relay::echoInputMode, 1.);
        put(echo, relay::echoTrigger, 1.);
        put(echo, relay::echoRoll, savedRoll);
        put(echo, relay::echoTriggerCvSource, 1.);
        put(echo, relay::echoRollCvSource, 2.f / 3);
        put(echo, relay::echoDelayCvSource, 1.f / 3);
        put(echo, relay::echoDelayCvAmount, savedDelayTrim);
        h.render(2048, false, 1024, &echo);
        MemoryStream echoState;
        check(h.component->getState(&echoState) == kResultOk, "save active Echo state");
        TestHost reopenedEcho(argv[1]);
        echoState.seek(0, IBStream::kIBSeekSet, nullptr);
        check(reopenedEcho.component->setState(&echoState) == kResultOk, "restore active Echo processor state");
        echoState.seek(0, IBStream::kIBSeekSet, nullptr);
        check(reopenedEcho.controller->setComponentState(&echoState) == kResultOk &&
            reopenedEcho.controller->getParamNormalized(relay::echoMode) == .5 &&
            reopenedEcho.controller->getParamNormalized(relay::echoPingPong) == 1. &&
            reopenedEcho.controller->getParamNormalized(relay::echoPingPongPan) == savedPan &&
            reopenedEcho.controller->getParamNormalized(relay::echoDriveType) == .75 &&
            reopenedEcho.controller->getParamNormalized(relay::echoInputMode) == 1. &&
            reopenedEcho.controller->getParamNormalized(relay::echoTrigger) == 1. &&
            reopenedEcho.controller->getParamNormalized(relay::echoRoll) == savedRoll &&
            reopenedEcho.controller->getParamNormalized(relay::echoTriggerCvSource) == 1. &&
            reopenedEcho.controller->getParamNormalized(relay::echoRollCvSource) == 2.f / 3 &&
            reopenedEcho.controller->getParamNormalized(relay::echoDelayCvSource) == 1.f / 3 &&
            reopenedEcho.controller->getParamNormalized(relay::echoDelayCvAmount) == savedDelayTrim,
            "Echo power, Ping-Pong, pan, Drive, input mode and CV restore in a fresh host");
        defaults.seek(0, IBStream::kIBSeekSet, nullptr);
        check(h.component->setState(&defaults) == kResultOk, "restore default processor state after Echo test");

        h.start();
        ParameterChanges sub;
        put(sub, relay::delayEnabled, 1);
        put(sub, relay::subLevel, 1);
        put(sub, relay::attackA, 0);
        put(sub, relay::sustainA, 1);
        put(sub, relay::releaseA, 0);
        const auto subOnly = h.render(24000, false, 9000, &sub);
        check(rms(subOnly, 0, 82) == 0 && subOnly[82] > 0, "clean sub has the fixed insert latency");
        check(rms(subOnly, 200, 5000) > .1, "clean sub bypasses a muted insert");
        int cycles = 0;
        for (int i = 1001; i <= 5800; ++i)
            cycles += subOnly[i - 1] <= 0 && subOnly[i] > 0;
        check(cycles == 11, "clean sub follows A3 one octave down at 110 Hz");
        check(rms(subOnly, 22000, 24000) == 0, "clean sub follows note release");
        h.start();
        ParameterChanges muteOtt;
        put(muteOtt, relay::delayEnabled, 0);
        put(muteOtt, relay::ottEnabled, 1);
        put(muteOtt, relay::ottGain, 0);
        check(h.render(24000, false, 9000, &muteOtt) == subOnly, "clean sub bypasses OTT bit for bit");
        defaults.seek(0, IBStream::kIBSeekSet, nullptr);
        check(h.component->setState(&defaults) == kResultOk, "restore default processor state after sub test");

        for (int mode = 0; mode < 6; ++mode) {
            h.start();
            ParameterChanges p;
            put(p, relay::fModeA, mode / 5.0);
            put(p, relay::fModeB, mode / 5.0);
            put(p, relay::cutoffA, .55);
            put(p, relay::resA, .70);
            put(p, relay::shaper, mode / 5.0);
            put(p, relay::drive, .48);
            const auto sound = h.render(12000, true, -1, &p);
            check(rms(sound, 1500, 11000) > .0003, "filter/shaper combination audible");
            if (mode > 0)
                check(!std::equal(sound.begin() + 100, sound.end(), plain.begin() + 100), "different filter/shaper output");
        }

        h.start();
        ParameterChanges reference;
        put(reference, relay::soundSource, 1);
        put(reference, relay::refWaveA, 4.0/81);
        put(reference, relay::refOnB, 0);
        put(reference, relay::fModeA, .8);
        put(reference, relay::cutoffA, .54);
        put(reference, relay::resA, .65);
        put(reference, relay::shapeA, 11.0/31);
        put(reference, relay::shapeB, 20.0/31);
        put(reference, relay::syncA, 1);
        put(reference, relay::syncB, 1);
        put(reference, relay::modIndex, .84);
        put(reference, relay::modLevel, .91);
        put(reference, relay::levelA, .73);
        put(reference, relay::gain, .80);
        const auto referenceAudio = h.render(120000, false, 110000, &reference);
        auto bankFile = std::filesystem::path(argv[1]) / "Contents" / "Resources" / "Reference.grb";
        const bool localBank = std::filesystem::is_regular_file(bankFile);
        if (localBank)
            check(rms(referenceAudio, 1000, 90000) > .001, "local bank audio and modulation");
        else
            check(rms(referenceAudio, 0, 120000) == 0, "explicit missing bank silence");

        MemoryStream saved;
        check(h.component->getState(&saved) == kResultOk, "save current state");
        saved.seek(0, IBStream::kIBSeekSet, nullptr);
        check(h.controller->setComponentState(&saved) == kResultOk, "controller state restore");
        check(h.controller->getParamNormalized(relay::soundSource) == 1.0 &&
              h.controller->getParamNormalized(relay::refOnB) == 0.0, "controller recalls reference settings");
        if (localBank) {
            constexpr int releaseAt = 17 + 64 * 150;
            constexpr int rampStart = 64 * 151;
            h.start();
            ParameterChanges envelope;
            put(envelope, relay::refOnB, 0);
            put(envelope, relay::routeAFilter, 0);
            put(envelope, relay::routeAShaper, 0);
            put(envelope, relay::fModeA, 0);
            put(envelope, relay::modOnA, 0);
            put(envelope, relay::modOnB, 0);
            put(envelope, relay::attackA, 0);
            put(envelope, relay::sustainA, 1);
            put(envelope, relay::releaseA, 10. / 127.);
            const auto held = h.render(12000, false, -1, &envelope);
            h.start();
            const auto released = h.render(12000, false, releaseAt);
            h.start();
            const auto delivered = h.render(12000,false,64 * 151,nullptr,sampleRate,true,64,64);
            h.start();
            const auto split = h.render(12000, false, 64 * 150 + 63, nullptr, sampleRate, true, 63, 19);
            check(split == delivered && split != released,
                  "factory note-on and note-off cannot reach the rack slice that precedes their callback");
            check(rms(held, rampStart, rampStart + 16 * 64) > .001, "held envelope test signal");
            const float decay = modulation_reference::envelopeCoefficients(10,sampleRate).decayRelease;
            float target = 1.f;
            for (int block = 0; block < 16; ++block) {
                float amplitude = target;
                target *= decay;
                const float increment = (target - amplitude) / 32.f;
                for (int pair = 0; pair < 32; ++pair) {
                    const int at = rampStart + block * 64 + pair * 2;
                    check(std::abs(released[at] - held[at] * amplitude) < 1.e-6f &&
                          std::abs(released[at+1] - held[at+1] * amplitude) < 1.e-6f,
                        "reference release follows paired 64-sample ramps");
                    amplitude += increment;
                }
            }

            h.start();
            ParameterChanges subRelease;
            put(subRelease, relay::delayEnabled, 1);
            put(subRelease, relay::subLevel, 1);
            put(subRelease, relay::releaseA, 80. / 127.);
            const auto subHeld = h.render(48000, false, -1, &subRelease);
            h.start();
            const auto subReleased = h.render(48000, false, releaseAt);
            const auto heldLevel = rms(subHeld, 33600, 38400);
            const auto releaseLevel = rms(subReleased, 33600, 38400);
            const float longDecay = modulation_reference::envelopeCoefficients(80,sampleRate).decayRelease;
            const auto expected = std::pow(double(longDecay),(36000 - rampStart) / 64.0);
            std::cout << "Malstrom sub release ratio: " << releaseLevel / heldLevel << '\n';
            check(heldLevel > .1 && std::abs(releaseLevel / heldLevel - expected) < .01,
                "clean sub uses the Malstrom block release curve");

            h.start();
            ParameterChanges modB;
            put(modB, relay::delayEnabled, 0);
            put(modB, relay::subLevel, 0);
            put(modB, relay::refOnA, 0);
            put(modB, relay::refOnB, 1);
            put(modB, relay::routeBFilter, 0);
            put(modB, relay::modOnB, 1);
            put(modB, relay::modLevel, .94);
            put(modB, relay::scopeB, 0);
            const auto bOnly = h.render(12000, false, -1, &modB);
            h.start();
            ParameterChanges modBoth;
            put(modBoth, relay::scopeB, .5);
            const auto both = h.render(12000, false, -1, &modBoth);
            h.start();
            ParameterChanges modA;
            put(modA, relay::scopeB, 1);
            const auto aOnly = h.render(12000, false, -1, &modA);
            check(bOnly == both && bOnly != aOnly,
                "oscillator B responds to Mod B routed to B or Both");
        }
        defaults.seek(0, IBStream::kIBSeekSet, nullptr);
        check(h.component->setState(&defaults) == kResultOk, "restore default processor state");
        h.start(kSample64, 96000);
        const auto doubleAudio = h.render<double>(12000, true, -1, nullptr, 96000);
        check(rms(doubleAudio, 17, 12000) > .005, "96 kHz double precision VST buffer");

        h.start();
        defaults.seek(0, IBStream::kIBSeekSet, nullptr);
        check(h.component->setState(&defaults) == kResultOk, "processor state again");
        ParameterChanges midBlock;
        put(midBlock, relay::gain, 0, 53);
        const auto muted = h.render(180, false, -1, &midBlock);
        check(rms(muted, 84, 117) > 0 && rms(muted, 117, 180) == 0, "sample-offset parameter point");

        if (argc >= 5) {
            std::ifstream preset(argv[4],std::ios::binary);
            std::vector<char> data((std::istreambuf_iterator<char>(preset)),std::istreambuf_iterator<char>());
            check(!data.empty(), "read editor preview preset");
            MemoryStream stream(data.data(),data.size());
            PresetFile reader(&stream);
            check(reader.readChunkList() && reader.restoreComponentState(h.controller),
                  "load real preset settings into editor");
        }
        preview(h, argc >= 4 ? std::filesystem::path(argv[3]) : std::filesystem::path {},localBank,argv[1]);
        if (argc >= 3)
            writeWave(argv[2], localBank ? referenceAudio : plain);
        std::cout << "PASS VST3 factory, stereo, MIDI and automation offsets, filters, shapers, "
                     "reference bank and release ramps, OTT, clean sub, state recall, "
                     "96 kHz/64-bit buffers and Win32 editor\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << '\n';
        return 1;
    }
}
