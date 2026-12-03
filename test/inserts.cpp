#include "../src/insert_effects.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <numbers>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {

using namespace relay;
constexpr int blockSize = InsertEffects::blockSize;

void checkMixedReturnWithDownstreamDelay() {
    auto effects = std::make_unique<InsertEffects>();
    effects->prepare(48000.);
    auto p = initialParameters();
    p[roomMode] = .5f;
    p[roomMix] = 0.f;
    p[roomDecay] = 0.f;
    p[roomOrder] = 5.f / 15.f;
    p[orderDelay] = 9.f / 15.f;
    p[delayEnabled] = .5f;
    p[delaySync] = 0.f;
    p[delayTime] = 999.f / 1999.f;
    p[delayFeedback] = 0.f;
    p[delayMix] = 1.f;
    p[mixedReturnSource] = 1.f / 7.f;

    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    constexpr int impulseFrame = 8192;
    constexpr int delayedFrame = impulseFrame + 48000;
    for (int frame = 0; frame <= delayedFrame + 2 * blockSize; frame += blockSize) {
        input[0].main = frame == impulseFrame ? Stereo{.5f,-.25f} : Stereo{};
        effects->processBlock(input,output,p,120.,0.);
        if (frame >= delayedFrame && std::ranges::any_of(output,[](Stereo sample) {
            return sample.left > .1f && sample.right > .1f;
        })) return;
    }
    throw std::runtime_error("Mixed return muted a delay after its source Room went idle");
}

void checkAudiomaticOutputGain() {
    using Audiomatic = grainrelay::AudiomaticReference;
    using Power = Audiomatic::Power;
    struct Capture {
        float rate;
        int releaseSlice, settledSlice;
        std::uint32_t firstGain, lastSettlingGain;
    };
    constexpr std::array captures {
        Capture{44100.f,232,566,0x35083a0f,0x3fc7fd2d},
        Capture{48000.f,256,616,0x34e5fa7d,0x3fc7fced},
        Capture{96000.f,480,1152,0x33e5fa7d,0x3fc7f9d2},
    };
    const auto bits = [](float gain) { return std::bit_cast<std::uint32_t>(gain); };
    for (const auto& capture : captures) {
        Audiomatic effect;
        effect.prepare(capture.rate);
        Audiomatic::Controls controls;
        controls.output = .625f;
        controls.mix = 0.f;
        const auto render = [&](Power power) {
            Audiomatic::StereoSlice audio;
            audio[0].fill(1.f);
            audio[1].fill(-.5f);
            effect.render(audio,controls,power);
            return audio;
        };
        for (int i = 0; i < capture.releaseSlice; ++i)
            if (render(Power::on) != Audiomatic::StereoSlice{})
                throw std::runtime_error("Audiomatic emitted audio before its native startup hold ended");
        const auto release = render(Power::on);
        if (release[0][0] != 0.f || bits(release[0][1]) != capture.firstGain ||
            release[1][1] != -.5f * release[0][1])
            throw std::runtime_error("Audiomatic's first ramp slice differed from Reason");
        for (int i = capture.releaseSlice + 1; i < capture.settledSlice - 1; ++i)
            render(Power::on);
        if (bits(render(Power::on)[0].back()) != capture.lastSettlingGain ||
            render(Power::on)[0].front() != 1.5625f)
            throw std::runtime_error("Audiomatic's ramp did not settle on the measured slice");
        controls.output = .25f;
        const auto edited = render(Power::on);
        if (edited[0][0] != 1.5625f || edited[0].back() >= 1.5625f ||
            (capture.rate == 48000.f && bits(edited[0][1]) != 0x3fc7fffd))
            throw std::runtime_error("Audiomatic did not smooth a live output gain change");
        effect.reset();
        if (render(Power::on) != Audiomatic::StereoSlice{})
            throw std::runtime_error("Audiomatic reset did not restart the gain hold of a saved On preset");
        effect.reset();
        for (int i = 0; i < capture.releaseSlice; ++i) {
            Audiomatic::StereoSlice quiet;
            quiet[0].fill(2.e-6f);
            quiet[1].fill(-2.e-6f);
            effect.render(quiet,controls,Power::on);
            if (quiet != Audiomatic::StereoSlice{})
                throw std::runtime_error("Audiomatic woke on its exact silence threshold");
        }
        if (render(Power::on)[0].front() != .25f)
            throw std::runtime_error("Audiomatic did not settle immediately when the first input followed the hold");
    }
    std::cout << "Audiomatic startup and live output gain passed at 44.1, 48 and 96 kHz\n";
}

void checkAudiomaticWake() {
    using Audiomatic = grainrelay::AudiomaticReference;
    struct Capture {
        float rate;
        std::array<std::array<std::uint32_t, 2>, 4> taps;
    };
    constexpr std::array captures {
        Capture{44100.f, {{{0xbe1a3c13,0x3e675a1d}, {0xbb0c3753,0x3b520450},
                           {0x39a762da,0xb9fb0f00}, {0xb921d9e5,0x3972b4b7}}}},
        Capture{48000.f, {{{0xbe164673,0x3e6169ab}, {0xbaa91b0f,0x3afd4926},
                           {0x3970addf,0xb9b486ec}, {0xb90f294a,0x3956ab13}}}},
        Capture{96000.f, {{{0xbdff7480,0x3e3f9760}, {0x3b355082,0xbb87fd50},
                           {0xbac4318f,0x3b12f5a1}, {0x3832e7dc,0xb8862009}}}},
    };
    constexpr int wakeSlice = 4000;
    constexpr std::array offsets {0, 15, 64, 192};
    for (const auto& capture : captures) {
        Audiomatic effect;
        effect.prepare(capture.rate);
        Audiomatic::Controls controls {Audiomatic::Mode::tape, .5f, .5f, .625f, .29690003395080566f};
        for (int slice = 0; slice <= wakeSlice + offsets.back() / Audiomatic::sliceSize; ++slice) {
            Audiomatic::StereoSlice audio {};
            if (slice >= 640 && slice < 656) {
                audio[0].fill(.23f);
                audio[1].fill(-.14f);
            }
            if (slice == wakeSlice - 1) controls.output = .4f;
            if (slice == wakeSlice) {
                audio[0].front() = -.25f;
                audio[1].front() = .375f;
            }
            effect.render(audio, controls, Audiomatic::Power::on);
            if (slice == wakeSlice - 1 && audio != Audiomatic::StereoSlice{})
                throw std::runtime_error("Audiomatic emitted a tail while the native processor slept");
            for (std::size_t tap = 0; tap < offsets.size(); ++tap) {
                if (wakeSlice + offsets[tap] / Audiomatic::sliceSize != slice) continue;
                const auto frame = offsets[tap] % Audiomatic::sliceSize;
                for (std::size_t lane = 0; lane < audio.size(); ++lane)
                    if (std::bit_cast<std::uint32_t>(audio[lane][frame]) != capture.taps[tap][lane])
                        throw std::runtime_error("Audiomatic wake or silent Volume edit differed from Reason");
            }
        }
    }
    std::cout << "Audiomatic Tape wake matched Reason at 44.1, 48 and 96 kHz\n";
}

void checkAudiomaticWetStartup() {
    using Audiomatic = grainrelay::AudiomaticReference;
    struct Capture {
        float rate;
        int wetStart;
    };
    constexpr std::array captures {
        Capture{44100.f,200}, Capture{48000.f,224}, Capture{96000.f,448}, Capture{192000.f,896},
    };
    constexpr std::array modes {Audiomatic::Mode::tape, Audiomatic::Mode::hiFi};
    for (const auto& [rate, wetStart] : captures) {
        for (const auto mode : modes) {
            Audiomatic cold, early, warm;
            for (auto* effect : {&cold, &early, &warm}) effect->prepare(rate);
            const Audiomatic::Controls controls {mode,.5f,.5f,.625f,1.f};
            const int release = wetStart + 32;
            bool warmHistoryAudible = false;
            for (int slice = 0; slice < release + 16; ++slice) {
                Audiomatic::StereoSlice coldAudio{}, earlyAudio{}, warmAudio{};
                if (slice >= wetStart) {
                    for (int frame = 0; frame < Audiomatic::sliceSize; ++frame) {
                        const auto t = static_cast<float>(slice * Audiomatic::sliceSize + frame) / rate;
                        coldAudio[0][frame] = .27f * std::sin(10260.f * t);
                        coldAudio[1][frame] = .21f * std::cos(6240.f * t);
                    }
                    earlyAudio = warmAudio = coldAudio;
                }
                if (slice >= 2 && slice < wetStart - 2) {
                    earlyAudio[0].fill(.93f);
                    earlyAudio[1].fill(-.61f);
                }
                if (slice == release - 1) warmAudio[0].back() = .9f;
                cold.render(coldAudio,controls,Audiomatic::Power::on);
                early.render(earlyAudio,controls,Audiomatic::Power::on);
                warm.render(warmAudio,controls,Audiomatic::Power::on);
                if (slice < release) continue;
                if (coldAudio != earlyAudio)
                    throw std::runtime_error("Audiomatic retained wet history from before the native start");
                warmHistoryAudible |= coldAudio != warmAudio;
            }
            if (!warmHistoryAudible)
                throw std::runtime_error("Audiomatic discarded wet history from the end of the startup mute");
        }
    }
    std::cout << "Audiomatic Tape and Hi-Fi wet startup passed at 44.1, 48, 96 and 192 kHz\n";
}

void checkPlateStartup() {
    using Plate = rv7000_reference::PlateEffect;
    constexpr std::array rates {44100u,48000u,96000u};
    constexpr std::array clearSlices {72,79,157};
    std::array<float,blockSize> left {}, right {};
    left.fill(.2f);
    right.fill(-.1f);
    std::array<float,blockSize> outputL {}, outputR {};
    const auto silent = [&] {
        return std::ranges::all_of(outputL,[](float sample) { return std::abs(sample) <= 1.e-8f; }) &&
               std::ranges::all_of(outputR,[](float sample) { return std::abs(sample) <= 1.e-8f; });
    };
    for (std::size_t rate = 0; rate < rates.size(); ++rate) {
        Plate plate;
        Plate::Settings settings;
        settings.mix = 0;
        plate.prepare(rates[rate],settings);
        const auto process = [&](Plate::Power power) {
            plate.processRackBlock(settings,power,false,left.data(),right.data(),outputL.data(),outputR.data());
        };
        for (int reset = 0; reset < 2; ++reset) {
            plate.resetRack(settings);
            for (int block = 0; block < clearSlices[rate]; ++block) {
                process(Plate::Power::on);
                if (!silent())
                    throw std::runtime_error("Plate emitted audio before native delay clearing finished");
            }
            process(Plate::Power::on);
            if (outputL != left || outputR != right)
                throw std::runtime_error("Plate did not wake at the measured native boundary");
            process(Plate::Power::off);
            if (!silent())
                throw std::runtime_error("Plate Off leaked signal");
            process(Plate::Power::bypass);
            if (outputL != left || outputR != right)
                throw std::runtime_error("Plate Bypass changed its stereo input");
        }
    }
    std::cout << "RV7000 Plate startup, Off, Bypass and reset passed at three sample rates\n";
}

void checkPhaserRackClock() {
    const auto capture = [](int buffer, double tempo, int initial, int seekAt, int seekSamples) {
        PhaserRackClock clock;
        std::array<std::int64_t,24> ticks {};
        int slice = 0;
        for (int host = 0; slice < static_cast<int>(ticks.size()); host += buffer) {
            const int project = initial + host + (host >= seekAt ? seekSamples : 0);
            clock.beginCallback(48000.,tempo,true,project / 48000. * (tempo / 60.),
                                buffer,slice * blockSize - host);
            while (slice < static_cast<int>(ticks.size()) && slice * blockSize < host + buffer)
                ticks[slice++] = clock.nextSlice().absoluteTick.value_or(-1);
        }
        return ticks;
    };
    const auto straight = capture(64,240.,19017,0,0);
    if (capture(65,240.,19017,0,0) != straight || capture(95,240.,19017,0,0) != straight ||
        straight[5] != 24751)
        throw std::runtime_error("PH-90 tempo phase changed with uninterrupted host buffer size");
    const auto sought = capture(65,240.,19017,65,49);
    if (sought[5] != 24737 || sought[16] != 25652 || sought[17] != 25734 ||
        sought[18] != 25818 || sought[19] != 25900)
        throw std::runtime_error("PH-90 uneven-buffer seek did not use the native clock history");
    const auto preroll = capture(95,140.,-950,0,0);
    if (preroll[14] != -1 || preroll[15] != 0 || preroll[16] != 48 || preroll[17] != 96)
        throw std::runtime_error("PH-90 zero-position preroll changed the underlying tick map");
    PhaserRackClock clock;
    clock.beginCallback(48000.,140.,false,1.4,64,0);
    if (const auto time = clock.nextSlice(); time.absoluteTick || time.songTick() != 0)
        throw std::runtime_error("Synchronous cold stop must use the initial song position");
    clock.beginCallback(48000.,140.,true,0.,40000,0);
    for (int frame = 0; frame < 40000; frame += blockSize) clock.nextSlice();
    clock.beginCallback(48000.,140.,false,1.944444444444,64,0);
    if (const auto time = clock.nextSlice(); time.absoluteTick || time.songTick() != 29866)
        throw std::runtime_error("Synchronous must hold the mapped tick on stop");
    clock.beginCallback(48000.,140.,false,3.5,64,0);
    if (clock.nextSlice().songTick() != 29866)
        throw std::runtime_error("Synchronous changed song position during a stopped seek");
    clock.beginCallback(48000.,140.,true,3.5,64,0);
    if (clock.nextSlice().songTick() != 53760)
        throw std::runtime_error("Synchronous must apply the seek at resume");
    std::cout << "PH-90 native rack clock passed uneven buffers, seeks and preroll\n";
}

void checkPhaserControlPoll() {
    constexpr int blocks = 24;
    using Render = std::array<std::array<Stereo,blockSize>,blocks>;
    const auto render = [](double rate, int changeFrom, int changeTo) {
        const auto effects = std::make_unique<InsertEffects>();
        effects->prepare(rate);
        auto settings = initialParameters();
        settings[phaserEnabled] = settings[phaserAmount] = 1.f;
        settings[phaserSync] = 0.f;
        std::array<Engine::Output,blockSize> input {};
        Render result {};
        for (int block = 0; block < blocks; ++block) {
            settings[phaserRate] = block >= changeFrom && block <= changeTo ? 1.f : 20.f / 127.f;
            for (int frame = 0; frame < blockSize; ++frame) {
                const auto sample = .25f * std::sin(.13f * static_cast<float>(block * blockSize + frame));
                input[frame].main = {sample,-sample};
            }
            effects->processBlock(input,result[block],settings,140.,0.);
        }
        return result;
    };
    const auto equal = [](Stereo a, Stereo b) { return a.left == b.left && a.right == b.right; };
    for (const double rate : {44100.,48000.,96000.}) {
        const auto baseline = render(rate,blocks,blocks);
        const auto outsidePoll = render(rate,9,11);
        const auto accepted = render(rate,9,blocks);
        for (int block = 0; block < 5; ++block) {
            if (std::ranges::any_of(baseline[block],[](Stereo frame) { return frame.left != 0.f || frame.right != 0.f; }))
                throw std::runtime_error("PH-90 produced audio before its first control poll");
        }
        if (std::ranges::all_of(baseline[5],[](Stereo frame) { return frame.left == 0.f && frame.right == 0.f; }))
            throw std::runtime_error("PH-90 did not start on the slice after the first control poll");
        bool rateChanged = false;
        for (int block = 0; block < blocks; ++block) {
            if (!std::ranges::equal(baseline[block],outsidePoll[block],equal))
                throw std::runtime_error("PH-90 read a rate edit between control polls");
            if (!std::ranges::equal(baseline[block],accepted[block],equal)) {
                if (block < 13)
                    throw std::runtime_error("PH-90 used the new rate before the slice after its control poll");
                rateChanged = true;
            }
        }
        if (!rateChanged) throw std::runtime_error("PH-90 did not read a rate change spanning its control poll");
    }

    const auto routing = [](int enableOn) {
        const auto effects = std::make_unique<InsertEffects>();
        effects->prepare(48000.);
        auto settings = initialParameters();
        settings[phaserMonoInput] = settings[phaserAmount] = 1.f;
        std::array<Engine::Output,blockSize> input {};
        for (auto& frame : input) frame.main = {.2f,-.1f};
        Render result {};
        for (int block = 0; block < blocks; ++block) {
            settings[phaserEnabled] = block == enableOn || block >= 12 ? 1.f : 0.f;
            settings[phaserFreq] = block < 20 ? 0.f : 1.f;
            effects->processBlock(input,result[block],settings,140.,0.);
        }
        return result;
    };
    const auto bypass = routing(-1);
    const auto ignoredPowerPulse = routing(1);
    const auto acceptedPowerPulse = routing(4);
    const auto dry = [](Stereo frame) { return frame.left == .2f && frame.right == .2f; };
    for (int block = 0; block < 13; ++block) {
        if (!std::ranges::all_of(bypass[block],dry) || !std::ranges::all_of(ignoredPowerPulse[block],dry))
            throw std::runtime_error("PH-90 startup or a skipped power edit changed the split-mono dry route");
    }
    if (!std::ranges::all_of(acceptedPowerPulse[4],dry) || std::ranges::all_of(acceptedPowerPulse[5],dry))
        throw std::runtime_error("PH-90 power edit did not take effect after its control poll");
    if (!dry(bypass[23].back()))
        throw std::runtime_error("PH-90 safety transition did not fade to the split-mono dry route");
    std::cout << "PH-90 startup and rate control polls passed at 44.1, 48 and 96 kHz\n";
}

void checkScreamPowerAndDamageModes() {
    const auto render = [](float power, int mode) {
        auto settings = initialParameters();
        settings[screamEnabled] = power;
        settings[screamDamageOn] = 1.f;
        settings[screamType] = static_cast<float>(mode) / specs[screamType].steps;
        settings[screamP1] = .67f;
        settings[screamP2] = .41f;
        auto effects = std::make_unique<InsertEffects>();
        effects->prepare(48000.);
        std::array<Engine::Output,blockSize> input {};
        std::array<Stereo,blockSize> output {};
        for (int i=0; i<blockSize; ++i)
            input[i].main = {.24f*std::sin(i*.18f),.17f*std::cos(i*.24f)};
        for (int block=0; block<140; ++block)
            effects->processBlock(input,output,settings,140.,0.);
        std::array<float,2*blockSize> result {};
        for (int i=0; i<blockSize; ++i) {
            result[2*i] = output[i].left;
            result[2*i+1] = output[i].right;
        }
        return result;
    };
    const auto bypass = render(0.f,0);
    const auto off = render(.5f,0);
    if (std::ranges::any_of(off,[](float sample) { return sample != 0.f; }) || bypass == off)
        throw std::runtime_error("Scream Off must mute and Bypass must pass signal");
    auto previous = std::vector{bypass,off};
    for (int mode=0; mode<=specs[screamType].steps; ++mode) {
        const auto active = render(1.f,mode);
        if (std::ranges::any_of(active,[](float sample) { return !std::isfinite(sample); }) ||
            std::ranges::find(previous,active) != previous.end())
            throw std::runtime_error("Scream damage mode failed to produce a distinct finite signal: " + std::to_string(mode));
        previous.push_back(active);
    }
    std::cout << "Scream Bypass, Off and all ten Damage modes produce distinct results\n";
}

void checkScreamSleep() {
    auto settings = initialParameters();
    settings[screamEnabled] = settings[screamDamageOn] = 1.f;
    settings[screamType] = 4.f / specs[screamType].steps;
    settings[screamDamage] = 70.f / 127.f;
    settings[screamP1] = 1.f;
    settings[screamP2] = 48.f / 127.f;
    settings[screamCut] = settings[screamBody] = 0.f;

    const auto wake = [&](double rate, int gapBlocks, bool right, int driveBlocks) {
        InsertEffects effects;
        effects.prepare(rate);
        std::array<Engine::Output,blockSize> input {};
        std::array<Stereo,blockSize> output {};
        for (int block = 0; block < 400; ++block)
            effects.processBlock(input,output,settings,140.,0.);
        for (int block = 0; block < driveBlocks; ++block) {
            for (int frame = 0; frame < blockSize; ++frame) {
                const auto phase = static_cast<float>(block * blockSize + frame);
                const float sample = .06f * std::sin(phase * .13f);
                input[frame].main = {sample,-.5f * sample};
            }
            effects.processBlock(input,output,settings,140.,0.);
        }
        input = {};
        for (int block = 0; block < gapBlocks; ++block)
            effects.processBlock(input,output,settings,140.,0.);
        for (const auto frame : output) {
            if (frame.left != 0.f || frame.right != 0.f)
                throw std::runtime_error("Scream remained active after its tail decayed");
        }
        for (auto& frame : input)
            frame.main = right ? Stereo{0.f,.04f} : Stereo{.04f,0.f};
        effects.processBlock(input,output,settings,140.,0.);
        if (std::ranges::none_of(output,[right](Stereo frame) {
                return std::abs(right ? frame.right : frame.left) > .001f;
            }))
            throw std::runtime_error("Scream did not wake when one input channel became active");
        return output;
    };

    for (const double rate : {44100.,48000.,96000.}) {
        for (const bool right : {false,true}) {
            const auto shorter = wake(rate,32,right,12);
            const auto longer = wake(rate,192,right,12);
            const auto cold = wake(rate,32,right,0);
            float warmDifference = 0.f;
            for (int frame = 0; frame < blockSize; ++frame) {
                if (shorter[frame].left != longer[frame].left || shorter[frame].right != longer[frame].right)
                    throw std::runtime_error("Scream Tape history changed while the insert was asleep");
                const auto warmValue = right ? shorter[frame].right : shorter[frame].left;
                const auto coldValue = right ? cold[frame].right : cold[frame].left;
                warmDifference = std::max(warmDifference,std::abs(warmValue - coldValue));
            }
            if (warmDifference < .0001f)
                throw std::runtime_error("Scream Tape reset its history when it woke");
        }
    }

    // A bypassed signal wakes the device but must still pass through unprocessed.
    const auto effects = std::make_unique<InsertEffects>();
    effects->prepare(48000.);
    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    for (int block = 0; block < 400; ++block)
        effects->processBlock(input,output,settings,140.,0.);
    settings[screamEnabled] = 0.f;
    for (auto& frame : input) frame.main = {.02f,-.04f};
    effects->processBlock(input,output,settings,140.,0.);
    if (std::ranges::any_of(output,[](Stereo frame) {
            return frame.left != .02f || frame.right != -.04f;
        })) throw std::runtime_error("Bypassed Scream changed the dry input");
    input = {};
    settings[screamEnabled] = 1.f;
    effects->processBlock(input,output,settings,140.,0.);
    if (std::ranges::none_of(output,[](Stereo frame) {
            return frame.left != 0.f || frame.right != 0.f;
        })) throw std::runtime_error("Signal through bypass failed to wake Scream");

    std::cout << "Scream Tape history survived silence and resumed on either input\n";
}

void checkScreamModeTransition() {
    auto settings = initialParameters();
    settings[screamEnabled] = 1.f;
    settings[screamDamageOn] = settings[screamCut] = settings[screamBody] = 0.f;
    settings[screamType] = 4.f / specs[screamType].steps;
    settings[screamMaster] = 85.f / 127.f;
    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    for (auto& frame : input) frame.main = {.125f,-.25f};
    for (const double rate : {44100.,48000.,96000.}) {
        auto effects = std::make_unique<InsertEffects>();
        effects->prepare(rate);
        const auto process = [&] { effects->processBlock(input,output,settings,140.,0.); };
        const auto silent = [&] {
            return std::ranges::all_of(output,[](Stereo sample) {
                return sample.left == 0.f && sample.right == 0.f;
            });
        };
        for (int slice = 0; slice < 70; ++slice) {
            process();
            if (!silent()) throw std::runtime_error("Scream startup mode change leaked audio before the final poll");
        }
        process();
        constexpr float firstGain = 0.25f * 0.5996192693710327f;
        const float expected = input[2].main.left * (firstGain / 32.f);
        if (output[0].left != 0.f || std::abs(output[2].left - expected) > 1.e-8f)
            throw std::runtime_error("Scream startup master ramp differs from the native endpoints");
        for (int slice = 71; slice < 128; ++slice) process();
        const float settled = output[0].left;
        settings[screamType] = 3.f / specs[screamType].steps;
        for (int slice = 128; slice < 134; ++slice) {
            process();
            if (output[0].left != settled)
                throw std::runtime_error("Scream reacted to a live mode edit before the next control poll");
        }
        for (int slice = 134; slice < 206; ++slice) process();
        if (!silent()) throw std::runtime_error("Scream did not mute during the live mode transition");
        process();
        if (std::abs(output[2].left - expected) > 1.e-8f)
            throw std::runtime_error("Scream live mode change resumed on the wrong control poll");
        settings[screamType] = 4.f / specs[screamType].steps;
    }
    std::cout << "Scream startup and live Damage Type switching matched the measured master ramp\n";
}

void checkEqPhaserActivity() {
    auto settings = initialParameters();
    for (const auto slot : orderedInserts(settings)) settings[slot] = 1.f;
    settings[mEq1Order] = 0.f;
    settings[mEq2Order] = .1f;
    settings[orderPhaser] = .2f;
    settings[mEq1On] = settings[mEq2On] = settings[mEq1LoOn] = settings[mEq1LoGain] = 1.f;
    settings[phaserEnabled] = settings[phaserAmount] = 1.f;

    auto effects = std::make_unique<InsertEffects>();
    effects->prepare(48000.);
    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    // The first EQ boosts the silent input above the sample-based wake threshold.
    for (auto& frame : input) frame.main = {1.e-8f,1.e-8f};
    for (int block = 0; block < 64; ++block)
        effects->processBlock(input,output,settings,140.,0.);
    if (std::ranges::any_of(output,[](Stereo frame) { return frame.left != 0.f || frame.right != 0.f; }))
        throw std::runtime_error("Serial MClass EQs kept PH-90 awake with an inactive output");

    input.front().main = {.25f,-.125f};
    effects->processBlock(input,output,settings,140.,0.);
    if (std::ranges::none_of(output,[](Stereo frame) { return std::abs(frame.left) > .01f; }))
        throw std::runtime_error("Serial MClass EQs did not wake PH-90 on a delayed impulse");
    std::cout << "Serial MClass EQs preserved PH-90 sleep and wake activity\n";
}

void checkAudiomaticPower() {
    using Unit = grainrelay::AudiomaticReference;
    using Power = Unit::Power;
    constexpr std::array modes {Power::off,Power::on,Power::bypass};
    constexpr std::array levels {0.f,1.5625f,1.f};
    constexpr int editSlice = 1203;
    Unit::Controls controls;
    controls.mode = Unit::Mode::hiFi;
    controls.mix = 0.f;
    controls.output = .625f;
    for (const auto rate : {44100.f,48000.f,96000.f}) {
        for (std::size_t from = 0; from < modes.size(); ++from) {
            for (std::size_t to = 0; to < modes.size(); ++to) {
                if (from == to) continue;
                Unit effect;
                effect.prepare(rate);
                // Reason completes the first transition even if the control immediately returns.
                constexpr int firstFade = 24 * Unit::sliceSize;
                constexpr int returnFade = (24 + 8 + 24) * Unit::sliceSize;
                for (int slice = 0; slice < editSlice + 65; ++slice) {
                    Unit::StereoSlice audio;
                    audio[0].fill(1.f);
                    audio[1].fill(-.5f);
                    effect.render(audio,controls,slice == editSlice ? modes[to] : modes[from]);
                    if (slice == 0 && from != 1 && audio[0][0] != levels[from])
                        throw std::runtime_error("Audiomatic did not apply its saved power immediately");
                    if (slice < editSlice) continue;
                    for (int frame = 0; frame < Unit::sliceSize; ++frame) {
                        const int elapsed = (slice - editSlice) * Unit::sliceSize + frame;
                        const auto ramp = [](int value) { return std::clamp(value,0,512) / 512.f; };
                        const float mix = ramp(elapsed - firstFade) - ramp(elapsed - returnFade);
                        const float expected = (1.f - mix) * levels[from] + mix * levels[to];
                        if (audio[0][frame] != expected || audio[1][frame] != -.5f * expected)
                            throw std::runtime_error("Audiomatic live power pulse differed from the native fade");
                    }
                }
            }
        }
    }
    std::cout << "Audiomatic saved power and live power pulses passed at 44.1, 48 and 96 kHz\n";
}

void checkScreamSourceActivity() {
    auto settings = initialParameters();
    settings[screamEnabled] = 1.f;
    settings[screamDamageOn] = settings[screamCut] = settings[screamBody] = 0.f;
    for (const auto slot : orderedInserts(settings))
        if (slot != orderScream) settings[slot] = 1.f;
    const auto render = [&](const std::array<Engine::Output,blockSize>& input) {
        auto effects = std::make_unique<InsertEffects>();
        effects->prepare(48000.);
        const std::array<Engine::Output,blockSize> silence {};
        std::array<Stereo,blockSize> output {};
        for (int slice = 0; slice < 128; ++slice)
            effects->processBlock(silence,output,settings,140.,0.);
        effects->processBlock(input,output,settings,140.,0.);
        return output;
    };

    std::array<Engine::Output,blockSize> mixed {};
    for (auto& frame : std::span(mixed).first(blockSize / 2)) frame.referenceSignal = false;
    for (auto& frame : std::span(mixed).last(blockSize / 2)) frame.main = {.1f,-.05f};
    const auto mixedAudio = render(mixed);
    if (mixedAudio.front().left != 0.f || mixedAudio.back().left <= .001f || mixedAudio.back().right >= -.001f)
        throw std::runtime_error("Scream dropped the original oscillator after a mid-slice source change");

    std::array<Engine::Output,blockSize> factory {};
    for (auto& frame : factory) {
        frame.main = {.1f,-.05f};
        frame.referenceSignal = false;
    }
    const auto factoryAudio = render(factory);
    if (std::ranges::any_of(factoryAudio,[](Stereo frame) { return frame.left != 0.f || frame.right != 0.f; }))
        throw std::runtime_error("Scream woke on audio from a silent factory source descriptor");

    for (std::size_t i = 0; i < factory.size(); ++i) {
        const float sample = .0001f * static_cast<float>(i + 1);
        factory[i].main = {sample,-sample};
        factory[i].referenceSignal = true;
    }
    auto original = factory;
    for (auto& frame : original) frame.referenceSignal.reset();
    const auto activeAudio = render(factory);
    const auto originalAudio = render(original);
    if (activeAudio.back().left <= .001f ||
        !std::ranges::equal(activeAudio,originalAudio,[](Stereo a,Stereo b) {
            return a.left == b.left && a.right == b.right;
        }))
        throw std::runtime_error("Scream changed the PCM of a known active source");
    std::cout << "Scream used factory source activity and preserved active PCM and mixed-source automation\n";
}

void checkScreamChorusActivity() {
    InsertEffects effects;
    effects.prepare(48000.);
    auto settings = initialParameters();
    for (const auto slot : orderedInserts(settings)) settings[slot] = 1.f;
    settings[orderScream] = 0.f;
    settings[orderChorus] = 1.f / specs[orderChorus].steps;
    settings[screamEnabled] = settings[chorusEnabled] = 1.f;
    settings[screamDamageOn] = settings[screamCut] = settings[screamBody] = 0.f;
    settings[chorusMode] = 0.f;
    settings[chorusFeedback] = .4f;

    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    const auto process = [&] { effects.processBlock(input,output,settings,140.,0.); };
    const auto audible = [&] {
        return std::ranges::any_of(output,[](Stereo sample) { return sample.left != 0.f || sample.right != 0.f; });
    };
    for (auto& frame : input) {
        frame.referenceSignal = true;
        frame.mainActive = true;
        frame.main = {.00001f,-.00002f};
    }
    for (int slice = 0; slice < 128; ++slice) process();
    if (!audible()) throw std::runtime_error("CF-101 did not follow the awake Scream output");

    // An allocated factory voice can outlast its routed audio.
    for (auto& frame : input) frame.referenceSignal = false;
    for (int slice = 0; slice < 32; ++slice) process();
    if (audible()) throw std::runtime_error("CF-101 stayed awake after Scream and its own tail stopped");

    for (auto& frame : input) frame.referenceSignal = true;
    process();
    if (!audible()) throw std::runtime_error("CF-101 did not wake on the next active Scream slice");
    std::cout << "CF-101 sleeps and wakes with the routed Scream output despite an allocated voice\n";
}

void checkScreamRv7Activity() {
    auto settings = initialParameters();
    for (const auto slot : orderedInserts(settings)) settings[slot] = 1.f;
    settings[orderScream] = 0.f;
    settings[rv7Order] = 1.f / specs[rv7Order].steps;
    settings[soundSource] = settings[rv7On] = 1.f;
    settings[screamEnabled] = 0.f;
    settings[rv7Algorithm] = 1.f / specs[rv7Algorithm].steps;
    settings[rv7Size] = 6.f / 128.f;
    settings[rv7Damping] = 4.f / 128.f;
    settings[rv7Decay] = 0.f;
    settings[rv7Mix] = 12.f / 127.f;

    auto effects = std::make_unique<InsertEffects>();
    effects->prepare(48000.);
    rv7_reference::Hall expected;
    expected.prepare(48000);
    expected.configure({-58,-60,0,12,1});

    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    const auto process = [&] {
        effects->processBlock(input,output,settings,140.,0.,{},nullptr,&settings);
    };
    for (auto& frame : input) frame.referenceSignal = false;
    for (int slice = 0; slice < 256; ++slice) {
        process();
        if (std::ranges::any_of(output,[](Stereo frame) { return frame.left != 0.f || frame.right != 0.f; }))
            throw std::runtime_error("Idle Scream cable let RV-7 render before wake");
    }

    for (std::size_t i = 0; i < input.size(); ++i) {
        input[i].referenceSignal = true;
        input[i].main = {static_cast<float>(i) / 128.f,-.125f};
    }
    process();
    for (std::size_t i = 0; i < input.size(); ++i) {
        const auto [left,right] = expected.process(input[i].main.left,input[i].main.right);
        if (output[i].left != left || output[i].right != right)
            throw std::runtime_error("RV-7 did not keep cold history at its first active Scream slice");
    }

    for (auto& frame : input) {
        frame.main = {};
        frame.referenceSignal = false;
    }
    for (int slice = 0; slice < 16; ++slice) {
        process();
        for (const auto& frame : output) {
            const auto [left,right] = expected.process(1.e-8f,1.e-8f);
            if (frame.left != left || frame.right != right)
                throw std::runtime_error("RV-7 tail missed the idle Scream cable signal");
        }
    }
    std::cout << "RV-7 startup and tail follow the routed Scream cable" << std::endl;
}

void checkBv512ScreamActivity() {
    auto settings = initialParameters();
    for (const auto slot : orderedInserts(settings)) settings[slot] = 1.f;
    settings[bvOrder] = 0.f;
    settings[orderScream] = 1.f / specs[orderScream].steps;
    settings[bvFft] = settings[bvVocoder] = 0.f;
    settings[screamEnabled] = 1.f;
    settings[screamDamageOn] = settings[screamCut] = settings[screamBody] = 0.f;
    auto unknownSource = settings;
    unknownSource[comp01Order] = 0.f;
    unknownSource[comp01Mode] = unknownSource[bvEnabled] = 0.f;
    unknownSource[bvOrder] = 1.f / specs[bvOrder].steps;
    unknownSource[orderScream] = 2.f / specs[orderScream].steps;
    for (const int rate : {44100,48000,96000}) {
        auto effects = std::make_unique<InsertEffects>();
        effects->prepare(rate);
        std::array<Engine::Output,blockSize> input {};
        std::array<Stereo,blockSize> output {};
        for (auto& frame : input) {
            frame.main = {.125f,-.25f};
            frame.mainActive = true;
            frame.referenceSignal = true;
        }
        settings[bvEnabled] = .5f;
        for (int slice = 0; slice < 128; ++slice)
            effects->processBlock(input,output,settings,140.,0.);
        for (int slice = 0; slice <= 9; ++slice) {
            if (slice == 4) settings[bvEnabled] = 1.f;
            effects->processBlock(input,output,settings,140.,0.,{},nullptr,nullptr,slice == 3);
            const bool rendered = output.front().left != 0.f && output.front().right != 0.f;
            if (rendered != (slice < 9))
                throw std::runtime_error("BV512 cable clear moved Scream's sleep boundary");
        }
        effects->reset();
        for (int slice = 0; slice < 128; ++slice)
            effects->processBlock(input,output,unknownSource,140.,0.);
        for (auto& frame : input) frame.main = {1.e-8f,1.e-8f};
        for (int slice = 0; slice < 6; ++slice)
            effects->processBlock(input,output,unknownSource,140.,0.);
        if (std::ranges::any_of(output,[](Stereo frame) { return frame.left != 0.f || frame.right != 0.f; }))
            throw std::runtime_error("BV512 treated unknown input activity as known active");
    }
    std::cout << "Scream retains the measured five-slice tail after a BV512 cable clear\n";
}

void checkEchoTiming() {
    grainrelay::EchoRackTempo rackTempo;
    const auto checkTempo = [&](double bpm, int expected) {
        rackTempo.advance(bpm);
        if (rackTempo.bpm() != expected * .001)
            throw std::runtime_error("Echo rack did not publish the measured filtered tempo");
    };
    checkTempo(140.,122000);
    checkTempo(140.,123800);
    checkTempo(140.,125420);
    for (int block = 3; block < 471; ++block)
        rackTempo.advance(140.);
    checkTempo(140.,139999);
    checkTempo(156.,141599);
    checkTempo(156.,143039);
    checkTempo(156.,144335);

    InsertEffects effects;
    effects.prepare(48000.);
    auto settings = initialParameters();
    settings[echoMode] = .5f;
    settings[echoTime] = 10.f / 127.f;
    settings[echoRightTime] = 96.f / 127.f;
    settings[echoSync] = settings[echoKeepPitch] = settings[echoWet] = 1.f;
    settings[echoFeedback] = settings[echoDiffuse] = settings[echoFilter] = settings[echoDucking] = 0.f;
    settings[echoRightFeedback] = 64.f / 127.f;
    settings[echoDrive] = 77.f / 127.f;
    settings[echoTubeDrive] = 1.f;
    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    for (int block = 0; block < 400; ++block)
        effects.processBlock(input,output,settings,140.,0.);
    float leftSum = 0.f, rightSum = 0.f;
    constexpr int impulse = 2048;
    for (int block = 0; block < 136; ++block) {
        input = {};
        if (block == 0) input[0].main = {.00001f,.00001f};
        if (block == impulse / blockSize) input[0].main = {.0625f,.0625f};
        effects.processBlock(input,output,settings,140.,0.);
        if (std::ranges::any_of(output,[](const Stereo& frame) {
            return !std::isfinite(frame.left) || !std::isfinite(frame.right);
        }))
            throw std::runtime_error("Echo produced non-finite output");
        if (block == 1 && !(output[0].left > 0.f && output[0].right > 0.f))
            throw std::runtime_error("Echo startup crossfade missed its previous tap");
        if (block < impulse / blockSize) continue;
        for (int sample = 0; sample < blockSize; ++sample) {
            const int offset = block * blockSize + sample - impulse;
            if (offset == 1285 || offset == 1286)
                leftSum += output[sample].left;
            else if (std::abs(output[sample].left) >= .0001f)
                throw std::runtime_error("Echo left delay fell outside its synced tap");
            if (offset == 6428 || offset == 6429)
                rightSum += output[sample].right;
            else if (std::abs(output[sample].right) >= .0001f)
                throw std::runtime_error("Echo right delay fell outside its synced tap");
        }
    }
    if (leftSum < .105f || leftSum > .12f || rightSum < .105f || rightSum > .12f)
        throw std::runtime_error("Echo synced Tube drive missed its expected range");
    std::cout << "Echo synced stereo taps, startup crossfade and Tube drive passed\n";
}

void checkEchoQuietBypass() {
    grainrelay::EchoGentleReference echo;
    echo.prepare(96000.f);
    grainrelay::EchoGentleReference::Controls controls;
    controls.enabled = 2;
    grainrelay::EchoBlock left {}, right {};
    left[37] = -8.16e-7f;
    right[6] = 1.65e-7f;
    const auto dry = std::array {left,right};
    if (echo.process(left,right,controls) || left != dry[0] || right != dry[1])
        throw std::runtime_error("Unrouted Echo bypass changed the quiet dry signal");

    echo.reset();
    const auto routed = echo.process(left,right,controls,true);
    if (routed != false || left != grainrelay::EchoBlock{} || right != grainrelay::EchoBlock{})
        throw std::runtime_error("Routed Echo bypass lost its native idle gate");
    std::cout << "Echo quiet dry bypass and routed idle gate passed\n";
}

void checkEchoPower() {
    InsertEffects effects;
    effects.prepare(48000.);
    auto settings = initialParameters();
    settings[echoWet] = 1.f;
    settings[echoFeedback] = settings[echoDiffuse] = settings[echoFilter] = settings[echoDucking] = 0.f;
    settings[echoDrive] = 0.f;
    constexpr float dry = .03125f;
    const float wet = dry * std::sqrt(.375f);
    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    for (auto& frame : input)
        frame.main.left = dry;
    effects.processBlock(input,output,settings,140.,0.);
    settings[echoMode] = .5f;
    for (int block = 0; block <= 32; ++block) {
        effects.processBlock(input,output,settings,140.,0.);
        for (int sample = 0; sample < blockSize; ++sample) {
            const auto weight = std::clamp((block * blockSize + sample - 1536) / 512.f,0.f,1.f);
            const auto expected = (1.f - weight) * dry + weight * wet;
            if (!(std::abs(output[sample].left - expected) <= 1e-7f))
                throw std::runtime_error("Echo power transition missed the native dry hold or crossfade");
        }
    }
    std::cout << "Echo power dry hold and crossfade passed\n";
}

void checkEchoPingPong() {
    InsertEffects effects;
    effects.prepare(48000.);
    auto settings = initialParameters();
    settings[echoMode] = .5f;
    settings[echoPingPong] = settings[echoWet] = 1.f;
    settings[echoRightTime] = settings[echoRightFeedback] = settings[echoEnvelope] = 64.f / 127;
    settings[echoFeedback] = 60.f / 127;
    settings[echoTime] = settings[echoKeepPitch] = settings[echoSync] = settings[echoDiffuse] = 0.f;
    settings[echoFilter] = settings[echoDucking] = settings[echoLfoAmount] = settings[echoWobble] = 0.f;
    settings[echoDrive] = 77.f / 127;

    const auto firstRepeats = [&](float pan, float driveType) {
        settings[echoPingPongPan] = pan;
        settings[echoDriveType] = driveType;
        std::array<Engine::Output,blockSize> input {};
        std::array<Stereo,blockSize> output {};
        effects.processBlock(input,output,settings,140.,0.);
        input[0].main.left = .125f;
        effects.processBlock(input,output,settings,140.,0.);
        input = {};
        effects.processBlock(input,output,settings,140.,0.);
        const Stereo first = output.front();
        effects.processBlock(input,output,settings,140.,0.);
        const Stereo second = output.front();
        if (!(first.left == 0.f && first.right > 0.f && second.left > 0.f && second.right == 0.f))
            throw std::runtime_error("Echo Ping-Pong did not alternate wet output and feedback");
        return first.right;
    };
    const float distortion = firstRepeats(1.f, .5f);
    effects.reset();
    const float overdrive = firstRepeats(1.f, .75f);
    if (std::abs(distortion - overdrive) < .01f)
        throw std::runtime_error("Echo Drive selection did not reach the insert");
    effects.reset();
    const float centerAfterRight = firstRepeats(64.f / 127, .5f);
    effects.reset();
    firstRepeats(.125f, .5f);
    effects.reset();
    if (firstRepeats(64.f / 127, .5f) != centerAfterRight)
        throw std::runtime_error("Echo Ping-Pong pan history survived an insert reset");
    std::cout << "Echo Ping-Pong routing, Drive selection and reset passed\n";

    effects.reset();
    settings[echoFeedback] = settings[echoRightFeedback] = settings[echoDriveType] = 1.f;
    settings[echoDrive] = 0.f;
    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    for (auto& frame : input)
        frame.main = {.25f, .25f};
    float peak = 0.f;
    for (int block = 0; block < 6000; ++block) {
        if (block == 3000)
            input = {};
        effects.processBlock(input,output,settings,140.,0.);
        for (const auto& sample : output) {
            if (!std::isfinite(sample.left) || !std::isfinite(sample.right))
                throw std::runtime_error("Echo produced non-finite feedback");
            peak = std::max({peak, std::abs(sample.left), std::abs(sample.right)});
        }
    }
    if (!(peak > 1.f && peak <= 4.f * std::sqrt(.375f)))
        throw std::runtime_error("Echo exceeded the feedback headroom bound");
    std::cout << "Echo maximum feedback stayed bounded at peak " << peak << '\n';
}

void checkEchoWarmRestart() {
    InsertEffects effects;
    effects.prepare(48000.);
    auto settings = initialParameters();
    settings[echoSync] = settings[echoKeepPitch] = settings[echoDiffuse] = 1.f;
    settings[echoTubeDrive] = settings[echoFilter] = 1.f;
    for (const auto [parameter, rawValue] : std::array{
        std::pair{echoTime,10}, std::pair{echoRightTime,64}, std::pair{echoWet,43},
        std::pair{echoFeedback,12}, std::pair{echoRightFeedback,64}, std::pair{echoDiffuseSpread,22},
        std::pair{echoDiffuseAmount,127}, std::pair{echoDrive,77}, std::pair{echoFrequency,48},
        std::pair{echoResonance,28}, std::pair{echoDucking,127}, std::pair{echoEnvelope,64},
        std::pair{echoWobble,69}, std::pair{echoLfoRate,23}, std::pair{echoLfoAmount,127}})
        settings[parameter] = rawValue / 127.f;

    // Native MM01 Warm Echo, driven by the Reason rack's measured 140 BPM startup.
    struct Capture { int block, sample; Stereo expected; };
    constexpr Capture captures[] {
        {281,15,{.00219503790f,-.00160554401f}},
        {285,53,{-.08780597150f,-.00059566757f}},
        {290,2,{-.10670676082f,.00358180609f}},
        {323,51,{-.11834439635f,.07676251233f}}
    };
    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    for (int block = 0; block <= captures[3].block; ++block) {
        settings[echoMode] = block >= 192 && block < 257 ? 1.f : .5f;
        for (int sample = 0; sample < blockSize; ++sample) {
            const int frame = block * blockSize + sample;
            input[sample].main = {(frame % 127 - 63) / 256.f,(frame % 89 - 44) / 256.f};
        }
        effects.processBlock(input,output,settings,140.,0.);
        if (block >= 224 && block < 281 && std::ranges::any_of(output,[](const Stereo& sample) {
            return sample.left != 0.f || sample.right != 0.f;
        }))
            throw std::runtime_error("Echo Off exposed its feedback path");
        for (const auto& capture : captures) {
            if (block != capture.block) continue;
            const auto sample = output[capture.sample];
            if (!(std::abs(sample.left - capture.expected.left) <= 1e-7f &&
                  std::abs(sample.right - capture.expected.right) <= 1e-7f))
                throw std::runtime_error("Echo warm restart differed from Reason");
        }
    }
    std::cout << "Echo warm Off stayed silent and matched native restart samples\n";
}

void checkEchoInputModes() {
    InsertEffects effects;
    effects.prepare(48000.);
    auto settings = initialParameters();
    settings[echoMode] = .5f;
    settings[echoWet] = 1.f;
    for (const auto id : {echoTime,echoFeedback,echoDrive,echoDiffuse,echoFilter,echoDucking})
        settings[id] = 0.f;
    settings[echoRightTime] = settings[echoRightFeedback] = settings[echoEnvelope] = 64.f / 127;

    constexpr float dry = .03125f;
    const float wet = dry * std::sqrt(.375f);
    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    for (auto& sample : input)
        sample.main.left = dry;
    const auto render = [&](int blocks) {
        for (int block = 0; block < blocks; ++block)
            effects.processBlock(input,output,settings,140.,0.);
        return output.back().left;
    };
    const auto same = [](float actual, float expected) { return std::abs(actual - expected) < 5e-5f; };

    settings[echoInputMode] = .5f;
    if (render(24) != 0.f)
        throw std::runtime_error("Echo Triggered leaked audio while released");
    settings[echoTrigger] = 1.f;
    if (!same(render(96),wet))
        throw std::runtime_error("Echo Triggered failed to open its delay input");
    settings[echoTriggerCvSource] = 1.f / 3;
    input.front().cv.modA = -.25f;
    if (!same(render(96),.75f * wet))
        throw std::runtime_error("Echo Trigger CV did not sum with its front-panel button");
    settings[echoTrigger] = 0.f;
    if (!same(render(96),-.25f * wet))
        throw std::runtime_error("Echo Trigger CV did not preserve input polarity");

    effects.reset();
    settings[echoInputMode] = 1.f;
    if (render(12) != dry)
        throw std::runtime_error("Echo Roll neutral was not dry");
    settings[echoRollCvSource] = 2.f / 3;
    input.front().cv.modB = 1.f;
    if (!(render(256) > dry * 2.f))
        throw std::runtime_error("Echo Roll CV failed to hold feedback and change the mix");
    input.front().cv.modB = 0.f;
    if (render(384) != dry)
        throw std::runtime_error("Echo Roll release failed to restore the dry signal");
    std::cout << "Echo input modes and bipolar synth CV passed\n";
}

void checkFrequencyJump(const char* label, double rate, Parameters settings, Param control,
                        float upwardLimit, float downwardLimit) {
    InsertEffects effects;
    effects.prepare(rate);
    double phase = 0;
    const double advance = 2 * std::numbers::pi * 55 / rate;
    const auto render = [&](double seconds) {
        float peak = 0;
        for (int block = 0; block < static_cast<int>(seconds * rate / blockSize); ++block) {
            std::array<Engine::Output, blockSize> input {};
            std::array<Stereo, blockSize> output {};
            for (auto& frame : input) {
                const float sample = static_cast<float>(0.5 * std::sin(phase));
                phase += advance;
                frame.main = {sample, sample};
            }
            effects.processBlock(input, output, settings, 140., std::numeric_limits<double>::quiet_NaN());
            for (const auto& frame : output) {
                if (!std::isfinite(frame.left) || !std::isfinite(frame.right))
                    throw std::runtime_error("non-finite insert output");
                peak = std::max({peak, std::abs(frame.left), std::abs(frame.right)});
            }
        }
        return peak;
    };

    settings[control] = 0;
    render(3);
    settings[control] = 1;
    const float upwardPeak = render(2);
    settings[control] = 0;
    const float downwardPeak = render(2);
    std::cout << label << " at " << rate << " Hz. Up " << upwardPeak << ", down " << downwardPeak << '\n';
    if (upwardPeak > upwardLimit || downwardPeak > downwardLimit)
        throw std::runtime_error("frequency step exceeded the insert's peak limit");
}

void captureOttCrossovers(const std::filesystem::path& folder) {
    std::filesystem::create_directories(folder);
    for (const int rate : {44100,48000,96000}) {
        for (int clean = 0; clean < 2; ++clean) {
            for (int band = 0; band < 3; ++band) {
                ThreeBandDynamics effect;
                effect.prepare(rate);
                ThreeBandDynamics::Controls controls {true,1.f,.5f,0.f,.3f,.5f,1.f};
                controls.crossover = 1 + clean;
                controls.downward = 0.f;
                for (int i = 0; i < 3; ++i)
                    controls.bands[i].gain = i == band ? .5f / ThreeBandDynamics::xferBandGain[i] : 0.f;
                const auto name = "ir_" + std::to_string(clean) + "_" + std::to_string(band) + "_" +
                                  std::to_string(rate) + ".f32";
                std::ofstream output(folder / name,std::ios::binary);
                for (int block = 0; block < 256; ++block) {
                    std::array<float,blockSize> left {}, right {};
                    if (block == 0) left.front() = right.front() = 1.f;
                    effect.processBlock(left,right,controls);
                    output.write(reinterpret_cast<const char*>(left.data()),sizeof(left));
                }
                if (!output) throw std::runtime_error("OTT impulse capture write failed");
            }
        }
    }
}

void checkVocoderRouting() {
    InsertEffects effects;
    effects.prepare(48000.);
    auto settings = initialParameters();
    settings[bvEnabled] = .5f;
    settings[bvVocoder] = 1.f;
    settings[bvBands] = 0.f;
    settings[bvMix] = 0.f;
    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    for (std::size_t i = 0; i < input.size(); ++i)
        input[i].main = {.25f*std::sin(float(i)*.1f),.2f*std::cos(float(i)*.16f)};
    const auto render = [&] { effects.processBlock(input,output,settings,120.,0.); };
    render();
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (output[i].left != input[i].main.right || output[i].right != 0.f)
            throw std::runtime_error("BV512 zero mix must route its modulator to the left-only output");
    }
    settings[bvMix] = 1.f;
    settings[bvCenter] = 1.f;
    bool processed = false;
    for (int block = 0; block < 32; ++block) {
        render();
        for (std::size_t i = 0; i < input.size(); ++i) {
            const auto& frame = output[i];
            if (!std::isfinite(frame.left) || frame.left != frame.right)
                throw std::runtime_error("BV512 centered output must be finite and equal on both channels");
            processed |= std::abs(frame.left) > .001f && std::abs(frame.left-input[i].main.right) > .001f;
        }
    }
    if (!processed) throw std::runtime_error("BV512 wet must render its voiced carrier");
    settings[bvEnabled] = 0.f;
    for (int block = 0; block < 4; ++block) render();
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (output[i].left != input[i].main.left || output[i].right != input[i].main.right)
            throw std::runtime_error("BV512 bypass must restore stereo input");
    }
    std::cout << "BV512 stereo input routing, wet output, and bypass passed\n";
}

void checkBv512PowerClock() {
    constexpr std::array requested {1,1,0,1,1,2,2,2,2,2,2,2,2,0,0,0,0,0,0,0,0,1,1,1,1,1,1,1,1};
    for (const int rate : {44100,48000,96000}) {
        InsertEffects rack;
        rack.prepare(rate);
        auto settings = initialParameters();
        settings[bvShift] = .5f;
        for (auto band = bvBand01; band <= bvBand32; band = static_cast<Param>(band + 1))
            settings[band] = 0.f;
        settings[bvBand01] = 1.f;
        grainrelay::Bv512EqReference reference;
        reference.prepare(rate);
        grainrelay::Bv512EqReference::Controls controls;
        controls.levels[0] = 127;
        controls.bands = choice(settings,bvBands);
        constexpr std::array effective {1,1,2,0,1};
        for (std::size_t slice = 0; slice < requested.size(); ++slice) {
            settings[bvEnabled] = (2 - requested[slice]) / 2.f;
            std::array<Engine::Output,blockSize> input {};
            grainrelay::Bv512EqReference::Block left {}, right {};
            input.front().main = {.25f,-.125f};
            left.front() = input.front().main.left;
            right.front() = input.front().main.right;
            for (auto& frame : input) frame.mainActive = true;
            controls.mode = effective[(slice + 4) / 8];
            reference.configure(controls);
            reference.processRackBlock(left,right,{true,true});
            std::array<Stereo,blockSize> output {};
            rack.processBlock(input,output,settings,120.,0.);
            for (std::size_t frame = 0; frame < output.size(); ++frame) {
                if (controls.mode == 0 && (output[frame].left != 1.e-8f || output[frame].right != 1.e-8f))
                    throw std::runtime_error("BV512 Off must emit native rack silence on both channels");
                if (output[frame].left != left[frame] || output[frame].right != right[frame])
                    throw std::runtime_error("BV512 power moved outside its rack poll");
            }
        }
    }
    std::cout << "BV512 saved start, power poll, and warm re-entry passed at all three fixture rates\n";
}

void checkPhaserBv512Activity() {
    auto settings = initialParameters();
    for (const auto slot : orderedInserts(settings)) settings[slot] = 1.f;
    settings[orderPhaser] = 0.f;
    settings[bvOrder] = .125f;
    settings[phaserEnabled] = 0.f;
    settings[bvEnabled] = .5f;
    grainrelay::Bv512EqReference::Controls controls {1, choice(settings,bvBands), 0};
    for (std::size_t band = 0; band < controls.levels.size(); ++band)
        controls.levels[band] = static_cast<int>(std::round(settings[bvBand01 + band] * 127.f));

    const auto checkLanes = [&](int rate, int heldChannel, bool splitMono) {
        settings[phaserMonoInput] = splitMono ? 1.f : 0.f;
        auto rack = std::make_unique<InsertEffects>();
        rack->prepare(rate);
        grainrelay::Bv512EqReference reference;
        reference.prepare(rate);
        reference.configure(controls);
        for (int slice = 0; slice <= 128; ++slice) {
            const bool pulse = slice == 0 || slice == 128;
            const bool leftActive = pulse || heldChannel == 0;
            const bool rightActive = pulse || heldChannel == 1;
            std::array<Engine::Output,blockSize> input {};
            grainrelay::Bv512EqReference::Block left {}, right {};
            input.front().main = {leftActive ? .25f : 0.f,rightActive ? -.125f : 0.f};
            left.front() = input.front().main.left;
            right.front() = splitMono ? left.front() : input.front().main.right;
            reference.processRackBlock(left,right,{leftActive,splitMono ? leftActive : rightActive});
            std::array<Stereo,blockSize> output {};
            rack->processBlock(input,output,settings,140.,0.);
            for (std::size_t frame = 0; frame < output.size(); ++frame)
                if (output[frame].left != left[frame] || output[frame].right != right[frame])
                    throw std::runtime_error("BV512 did not follow each PH-90 output through sleep and wake");
        }
    };
    for (const int rate : {44100,48000,96000}) {
        for (const int heldChannel : {-1,0,1})
            checkLanes(rate,heldChannel,false);
        checkLanes(rate,1,true);
    }
    std::cout << "BV512 followed individual bypassed PH-90 lanes through sleep and wake at all three rates\n";
}

void checkVocoderModes() {
    InsertEffects effects;
    effects.prepare(48000.);
    auto settings = initialParameters();
    settings[bvEnabled] = .5f;
    settings[bvFft] = 1.f;
    settings[bvMix] = 0.f;
    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    std::array<float,2> peak {};
    std::array<int,2> peakFrame {};
    input[16].main.left = .5f;
    input[32].main.right = -.25f;
    for (int block = 0; block < 32; ++block) {
        effects.processBlock(input,output,settings,120.,0.);
        input = {};
        for (int i = 0; i < blockSize; ++i) {
            const std::array values{std::abs(output[i].left),std::abs(output[i].right)};
            for (std::size_t channel = 0; channel < values.size(); ++channel)
                if (values[channel] > peak[channel]) {
                    peak[channel] = values[channel];
                    peakFrame[channel] = block * blockSize + i;
                }
        }
    }
    if (peak[0] <= .01f || peak[1] <= .01f || peakFrame != std::array{976,992})
        throw std::runtime_error("BV512 FFT EQ must put each input's impulse in its own delayed channel");

    settings[bvVocoder] = 1.f;
    for (int i = 0; i < blockSize; ++i) {
        input[i].main.left = .12f * std::cos(i*.4f);
        input[i].main.right = .13f * std::sin(i*.7f);
    }
    for (int selected = 0; selected < 5; ++selected) {
        settings[bvFft] = selected == 4 ? 1.f : 0.f;
        settings[bvBands] = std::min(selected,3) / 3.f;
        effects.processBlock(input,output,settings,120.,0.);
        for (int i = 0; i < blockSize; ++i)
            if (output[i].left != input[i].main.right || output[i].right != 0.f)
                throw std::runtime_error("BV512 vocoder dry must use the right input in every band mode");
    }
    std::cout << "BV512 FFT stereo EQ delay and all vocoder dry paths passed\n";
}

void checkVocoderMixClock() {
    constexpr int slices = 20;
    for (const int rate : {44100,48000,96000}) {
        for (const float fft : {0.f,1.f}) {
            const auto render = [=](int wetStart, int wetEnd, int enableAt = 0) {
                InsertEffects rack;
                rack.prepare(rate);
                auto settings = initialParameters();
                settings[bvVocoder] = 1.f;
                settings[bvFft] = fft;
                std::array<Engine::Output,blockSize> input {};
                std::array<Stereo,blockSize> output {};
                std::array<std::array<float,blockSize>,slices> left {};
                for (std::size_t i = 0; i < input.size(); ++i)
                    input[i].main = {.25f*std::sin(float(i)*.1f),.2f*std::cos(float(i)*.16f)};
                for (int slice = 0; slice < slices; ++slice) {
                    settings[bvEnabled] = slice >= enableAt ? .5f : 0.f;
                    settings[bvMix] = slice >= wetStart && slice < wetEnd ? 1.f : 0.f;
                    rack.processBlock(input,output,settings,120.,0.);
                    for (std::size_t frame = 0; frame < output.size(); ++frame)
                        left[slice][frame] = output[frame].left;
                }
                return left;
            };
            const auto dry = render(slices,slices);
            const auto beforePoll = render(3,slices);
            const auto onPoll = render(4,slices);
            const auto afterPoll = render(5,slices);
            if (render(0,slices).front() == dry.front() || render(5,12) != dry || beforePoll != onPoll ||
                !std::equal(dry.begin(),dry.begin() + 4,onPoll.begin()) || onPoll[4] == dry[4] ||
                !std::equal(dry.begin(),dry.begin() + 12,afterPoll.begin()) || afterPoll[12] == dry[12])
                throw std::runtime_error("BV512 wet mix moved outside its rack poll or missed saved startup");
            const auto savedWet = render(0,slices,12);
            if (render(1,slices,12) != savedWet || render(slices,slices,12)[12] == savedWet[12])
                throw std::runtime_error("BV512 wet mix was lost when the vocoder returned from bypass");
        }
    }
    std::cout << "BV512 vocoder Mix startup and live poll passed in both processing modes at three rates\n";
}

void captureVocoderCv(int rate, const std::filesystem::path& inputPath,
                      const std::filesystem::path& outputPath) {
    std::ifstream inputFile(inputPath,std::ios::binary);
    std::ofstream outputFile(outputPath,std::ios::binary);
    const auto read = [&](auto& data) {
        return bool(inputFile.read(reinterpret_cast<char*>(data.data()),sizeof(data)));
    };
    std::array<std::int8_t,16> routes;
    if (!read(routes)) throw std::runtime_error("Missing BV512 CV route fixture");
    InsertEffects effects;
    effects.prepare(rate);
    auto settings = initialParameters();
    settings[bvEnabled] = .5f;
    for (std::size_t port = 0; port < routes.size(); ++port) {
        if (routes[port] < -1 || routes[port] >= 16) throw std::runtime_error("Invalid BV512 CV source");
        settings[bvCvInput01 + port] = (routes[port] + 1) / 16.f;
    }
    std::array<std::int8_t,41> controls;
    std::array<float,blockSize> carrier, modulator;
    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    while (read(controls) && read(carrier) && read(modulator)) {
        settings[bvBands] = std::min(int(controls[1]),3) / 3.f;
        settings[bvFft] = controls[1] == 4 ? 1.f : 0.f;
        settings[bvVocoder] = controls[2] == 0 ? 1.f : 0.f;
        settings[bvEmphasis] = controls[3] / 127.f;
        settings[bvShift] = .5f + .5f * controls[4] / (controls[4] > 0 ? 63.f : 64.f);
        settings[bvAttack] = controls[5] / 127.f;
        settings[bvDecay] = controls[6] / 127.f;
        settings[bvFreeze] = controls[7] != 0 ? 1.f : 0.f;
        settings[bvMix] = controls[8] / 127.f;
        for (std::size_t band = 0; band < 32; ++band)
            settings[bvBand01 + band] = controls[9 + band] / 127.f;
        for (int sample = 0; sample < blockSize; ++sample)
            input[sample].main = {carrier[sample], modulator[sample]};
        effects.processBlock(input,output,settings,120.,0.);
        for (const auto& frame : output) {
            outputFile.write(reinterpret_cast<const char*>(&frame.left),sizeof(frame.left));
            outputFile.write(reinterpret_cast<const char*>(&frame.right),sizeof(frame.right));
        }
    }
    if (!inputFile.eof() || !outputFile) throw std::runtime_error("BV512 CV capture I/O failed");
}

void checkSweeperDryOutput() {
    InsertEffects effects;
    effects.prepare(48000.);
    auto settings = initialParameters();
    settings[sweeperDryOn] = 1.f;
    settings[sweeperDryVolume] = .65630006790161133f;
    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    for (auto& frame : input) frame.main = {.16f,-.25f};
    for (int block = 0; block < 18; ++block) {
        effects.processBlock(input,output,settings,120.,0.);
        if (block < 16 && (output.front().left != 0.f || output.back().right != 0.f))
            throw std::runtime_error("Sweeper cold start must mute its first 16 blocks");
        if (block == 16 && (output.front().left != 0.f || output.back().right != -.25f*1.6959972381591797f))
            throw std::runtime_error("Sweeper dry ramp endpoint mismatch");
        if (block == 17 && (output.front().left != .16f*1.7229177951812744f ||
                            output.back().right != -.25f*1.7229177951812744f))
            throw std::runtime_error("Sweeper dry steady gain mismatch");
    }
    std::cout << "Sweeper dry stereo gain, warmup, and ramp passed\n";
}

void checkSweeperCvRouting(double rate) {
    InsertEffects effects;
    effects.prepare(rate);
    auto settings = initialParameters();
    settings[sweeperDryOn] = settings[sweeperFlanger] = 1.f;
    settings[sweeperSpread] = .4f;
    settings[sweeperFeedback] = .2f;
    const auto compare = [&](float wet,float trim) {
        constexpr int blocks = 80;
        std::array<Stereo,blocks * blockSize> reference {};
        settings[sweeperWet] = wet;
        settings[sweeperFreqCv] = trim;
        float largestDifference = 0.f;
        for (const int connected : {0,1}) {
            settings[sweeperFreqCvSource] = connected / 3.f;
            effects.reset();
            for (int block = 0; block < blocks; ++block) {
                std::array<Engine::Output,blockSize> input {};
                std::array<Stereo,blockSize> output {};
                const float cv = .85f * std::sin(block * .19f);
                for (int i = 0; i < blockSize; ++i) {
                    const float sample = static_cast<float>(block * blockSize + i);
                    input[i].main = {.3f * std::sin(sample * .091f),.3f * std::cos(sample * .051f)};
                    input[i].cv.modA = cv;
                }
                effects.processBlock(input,output,settings,120.,0.);
                for (int i = 0; i < blockSize; ++i) {
                    const auto& frame = output[i];
                    auto& saved = reference[block * blockSize + i];
                    if (!std::isfinite(frame.left) || !std::isfinite(frame.right) ||
                        std::max(std::abs(frame.left),std::abs(frame.right)) > 2.f)
                        throw std::runtime_error("Sweeper CV output exceeded its finite peak limit");
                    if (!connected) saved = frame;
                    else largestDifference = std::max({largestDifference,std::abs(frame.left - saved.left),
                        std::abs(frame.right - saved.right)});
                }
            }
        }
        return largestDifference;
    };
    if (compare(1.f,.65f) < .05f || compare(1.f,0.f) != 0.f || compare(0.f,.65f) != 0.f)
        throw std::runtime_error("Sweeper frequency responds to CV only with audible wet and CV trim");
    std::cout << "Sweeper live frequency CV, trim, and dry path passed at " << rate << " Hz\n";
}

void checkSynchronousRackClock() {
    InsertEffects effects;
    effects.prepare(48000.);
    grainrelay::SynchronousFilterVerbReference reference;
    reference.prepare(48000);
    grainrelay::SynchronousFilterVerbReference::Controls controls;
    controls.dryWet = .75f;
    controls.resonanceCurve[1] = 128;
    controls.resonanceCurve[31] = 128;
    auto settings = initialParameters();
    settings[synchronousFilterVerbEnabled] = 1.f;
    settings[synchronousFilterVerbMix] = controls.dryWet;
    settings[synchronousFilterVerbAmount] = settings[synchronousFilterVerbDecay] = 0.f;
    settings[synchronousResonanceStep02] = settings[synchronousResonanceStep32] = 128.f / 255.f;

    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    for (std::size_t i = 0; i < input.size(); ++i)
        input[i].main = {std::sin(static_cast<float>(i) * .2f) * .2f, .1f};

    const auto check = [&](double beat, const PhaserTempoFrame& tempo, std::int64_t expectedTick) {
        effects.processBlock(input,output,settings,140.,beat,std::nullopt,&tempo);
        reference.configure(controls,expectedTick);
        for (std::size_t i = 0; i < input.size(); ++i) {
            auto [left,right] = input[i].main;
            reference.process(left,right);
            if (output[i].left != left || output[i].right != right)
                throw std::runtime_error("Synchronous filter selected the wrong rack clock tick");
        }
    };
    check(.25 - .1 / 15360.,{3840,0.},3840);
    check(8. - .1 / 15360.,{122880,0.},122880);
    check(.25,{},3840);
    check(3.5,{std::nullopt,0.,3840},3840);
    std::cout << "Synchronous filter rack tick, timeline wrap and missing tick fallback passed\n";
}

void checkSynchronousRackSleep() {
    grainrelay::SynchronousFilterVerbReference filter;
    filter.prepare(48000);
    grainrelay::SynchronousFilterVerbReference::Controls controls;
    constexpr float idle = 1.e-8f;
    grainrelay::RackVoiceGate::Block left{}, right{};
    for (int block = 0; block < 999; ++block) {
        filter.processRackBlock(left,right,controls,48 * block,idle);
        if (left.front() != 0.f || right.front() != 0.f)
            throw std::runtime_error("Synchronous stopped before the native cold countdown ended");
    }
    filter.processRackBlock(left,right,controls,47952,idle);
    if (left.front() != idle || right.front() != idle)
        throw std::runtime_error("Synchronous wrote audio on the final quiet countdown slice");
    left.fill(0.f);
    right.fill(0.f);
    right.front() = -2.e-6f;
    filter.processRackBlock(left,right,controls,48000,idle);
    if (left.front() != idle || right.front() != idle)
        throw std::runtime_error("Synchronous woke at the inclusive silence threshold");
    left.fill(0.f);
    right.fill(0.f);
    right.front() = -3.e-6f;
    filter.processRackBlock(left,right,controls,48048,idle);
    if (left.front() != 0.f || right.front() != -3.e-6f)
        throw std::runtime_error("Synchronous did not open both lanes for audible stereo input");
    std::cout << "Synchronous rack idle countdown and stereo wake passed\n";
}

void checkSynchronousFeedback() {
    InsertEffects effects;
    effects.prepare(48000.);
    auto settings = initialParameters();
    settings[synchronousDelayEnabled] = 1.f;
    settings[synchronousDelayAmount] = 1.f;
    settings[synchronousDelayFeedback] = .85f;
    settings[synchronousDelayDivision] = 0.f;
    settings[synchronousDelayMaster] = .5f;
    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    float peak = 0.f;
    for (int block = 0; block < 6000; ++block) {
        for (int i = 0; i < blockSize; ++i) {
            const float sample = static_cast<float>((block * blockSize + i) % 750);
            input[i].main = {.125f * std::sin(sample * (.00837758041f)),0.f};
        }
        effects.processBlock(input,output,settings,120.,0.);
        for (const auto& sample : output) {
            if (!std::isfinite(sample.left) || sample.right != 0.f)
                throw std::runtime_error("Synchronous delay must retain finite independent stereo");
            peak = std::max(peak,std::abs(sample.left));
        }
    }
    if (peak < 3.5f || peak > 4.1251f)
        throw std::runtime_error("Synchronous delay unity feedback must reach bounded headroom");
    input = {};
    settings[synchronousDelayEnabled] = 0.f;
    effects.processBlock(input,output,settings,120.,0.);
    settings[synchronousDelayEnabled] = 1.f;
    effects.processBlock(input,output,settings,120.,0.);
    for (const auto& sample : output)
        if (sample.left != 0.f || sample.right != 0.f)
            throw std::runtime_error("Synchronous delay must clear its feedback when bypassed");
    std::cout << "Synchronous 8-second unity feedback, bounded write and bypass passed at peak " << peak << '\n';
}

void checkChorusBypass() {
    InsertEffects effects;
    effects.prepare(48000.);
    auto settings = initialParameters();
    settings[chorusEnabled] = settings[chorus2Enabled] = 1.f;
    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    input.front().main = {.5f,-.3f};
    effects.processBlock(input,output,settings,120.,0.);
    settings[chorusEnabled] = settings[chorus2Enabled] = 0.f;
    input = {};
    for (int block = 0; block < 750; ++block)
        effects.processBlock(input,output,settings,120.,0.);
    settings[chorusEnabled] = settings[chorus2Enabled] = 1.f;
    for (int block = 0; block < 80; ++block) {
        effects.processBlock(input,output,settings,120.,0.);
        for (const auto& sample : output)
            if (std::max(std::abs(sample.left),std::abs(sample.right)) > 1e-6f)
                throw std::runtime_error("CF-101 must not replay old audio after bypass");
    }
    std::cout << "Both CF-101 bypass paths cleared their delay contents\n";
}

void checkChorusRackClock() {
    constexpr ChorusReference::Parameters settings {78,-58,66,6,false,true};
    for (const float rate : {44100.f,48000.f,96000.f}) {
        ChorusRackEffect running, stopped;
        running.reset(rate);
        stopped.reset(rate);
        for (int block = 0; block < 160; ++block) {
            ChorusRackEffect::StereoBlock signal {};
            const bool noteActive = block >= 50;
            if (noteActive) {
                for (int i = 0; i < blockSize; ++i) {
                    const auto frame = static_cast<float>(block * blockSize + i);
                    signal[0][i] = std::sin(frame * .019f) * .125f;
                    signal[1][i] = std::sin(frame * .047f) * .25f;
                }
            }
            auto alternate = signal;
            const std::int64_t tick = block * 47;
            const auto pausedTick = block >= 20 && block < 100 ? std::nullopt : std::optional{tick};
            running.process(signal,settings,true,noteActive,{tick,47.});
            stopped.process(alternate,settings,true,noteActive,{pausedTick,47.});
            if (signal != alternate)
                throw std::runtime_error("CF-101 stopped transport lost the continuous delay modulation clock");
        }
    }
    std::cout << "CF-101 stopped transport preserves the delay modulation clock at all three fixture rates\n";
}

void checkQuartetStartup() {
    for (const double rate : {44100., 48000., 96000.}) {
        InsertEffects effects;
        effects.prepare(rate);
        auto settings = initialParameters();
        settings[quartetMode] = .5f;
        settings[quartetMix] = 0.f;
        std::array<Engine::Output,blockSize> input {};
        std::array<Stereo,blockSize> output {};
        for (auto& frame : input) frame.main = {.25f, -.125f};
        for (int block = 0; block <= 16; ++block) {
            effects.processBlock(input,output,settings,120.,0.);
            const Stereo expected = block < 16 ? Stereo{} : input.front().main;
            for (const auto& sample : output)
                if (sample.left != expected.left || sample.right != expected.right)
                    throw std::runtime_error("Prepared Quartet must start on the seventeenth slice");
        }
    }
    std::cout << "Quartet prepared-rate startup passed at all three fixture rates\n";
}

void checkQuartetWake() {
    struct Capture {
        int rate;
        std::array<int,2> peakOffset;
        std::array<std::uint32_t,2> peakBits;
    };
    constexpr std::array captures {
        Capture{44100,{216,232},{0x3dda2fa8,0x3dc7c758}},
        Capture{48000,{234,253},{0x3dcea962,0x3db86988}},
        Capture{96000,{457,518},{0x3da9e2f9,0x3d7f6e0b}},
    };
    constexpr quartet_reference::ChorusControls settings {
        .14059996604919434f,.09380006790161133f,0.f,.5625f,1.f,.6094000339508057f,false
    };
    constexpr int impulseFrame = 131072;
    for (const auto& capture : captures) {
        quartet_reference::RackChorus chorus;
        chorus.prepare(capture.rate);
        std::array<std::uint32_t,2> peaks {};
        for (int frame = 0; frame < impulseFrame + 1024; frame += blockSize) {
            std::array<quartet_reference::RackChorus::Block,2> input {};
            if (frame == impulseFrame) input[0][0] = .5f;
            chorus.process(input[0],input[1],settings);
            for (std::size_t channel = 0; channel < input.size(); ++channel) {
                const int offset = impulseFrame + capture.peakOffset[channel] - frame;
                if (offset >= 0 && offset < blockSize)
                    peaks[channel] = std::bit_cast<std::uint32_t>(input[channel][offset]);
            }
        }
        if (peaks != capture.peakBits)
            throw std::runtime_error("Quartet delay taps differ from Reason after waking from sleep");
    }
    std::cout << "Quartet wake impulse matched Reason at 44.1, 48 and 96 kHz\n";
}

void checkSweeperPhaserStartup() {
    for (const double rate : {44100., 48000., 96000.}) {
        InsertEffects effects;
        effects.prepare(rate);
        auto settings = initialParameters();
        settings[sweeperDryOn] = 1.f;
        settings[sweeperFlanger] = .5f;
        std::array<Engine::Output,blockSize> input {};
        std::array<Stereo,blockSize> output {};
        for (auto& frame : input) frame.main = {.25f, -.125f};
        for (int block = 0; block <= 16; ++block) {
            effects.processBlock(input,output,settings,120.,0.);
            for (int frame = 0; frame < blockSize; ++frame) {
                const float gain = block < 16 ? 0.f : frame / 64.f;
                if (output[frame].left != gain * .25f || output[frame].right != gain * -.125f)
                    throw std::runtime_error("Prepared Sweeper Phaser must ramp on the seventeenth slice");
            }
        }
    }
    std::cout << "Sweeper Phaser prepared-rate startup passed at all three fixture rates\n";
}

void checkTheatreResponse(const std::filesystem::path& assets, const std::filesystem::path& native) {
    struct Response { const char* name; int decay; int highEq; };
    constexpr std::array responses {
        Response{"base",47,5}, Response{"decay-00",0,5}, Response{"decay-87",87,5},
        Response{"hi-eq-minus64",47,-64}, Response{"hi-eq-plus63",47,63},
        Response{"rotary-32",87*32/127,32-64}, Response{"rotary-96",87*96/127,96-64},
        Response{"rotary-127",87,63}
    };
    for (const auto rate : {44100,48000,96000}) {
        InsertEffects effects;
        effects.prepare(rate,assets);
        auto p = initialParameters();
        p[convolutionMode] = .5f;
        p[convolutionVariant] = .5f;
        p[convolutionMix] = 1.f;
        for (const auto& response : responses) {
            std::array<Engine::Output,blockSize> input {};
            std::array<Stereo,blockSize> output {};
            std::vector<Stereo> reference(rate);
            const auto path = native / (std::string(response.name) + "-" + std::to_string(rate) + ".f32");
            std::ifstream capture(path,std::ios::binary);
            const auto offset = (rate / 4 + 64) * sizeof(Stereo);
            capture.seekg(offset);
            if (!capture.read(reinterpret_cast<char*>(reference.data()), reference.size() * sizeof(Stereo)))
                throw std::runtime_error("could not read native impulse " + path.string());
            effects.reset();
            p[convolutionDecay] = response.decay / 127.f;
            p[convolutionHighEq] = .5f + .5f * response.highEq / (response.highEq > 0 ? 63 : 64);
            for (auto frame = 0; frame < rate / 4; frame += blockSize)
                effects.processBlock(input,output,p,120.,0.);
            input[0].main = {.5f,0.f};
            float peakError = 0.f;
            for (int frame = 0; frame < rate; frame += blockSize) {
                effects.processBlock(input,output,p,120.,0.);
                input[0].main = {};
                for (int i = 0; i < blockSize && frame+i < rate; ++i) {
                    const auto expected = reference[frame+i];
                    const auto found = output[i];
                    if (!std::isfinite(found.left) || !std::isfinite(found.right))
                        throw std::runtime_error("non-finite Theatre Rear output");
                    peakError = std::max({peakError,std::abs(expected.left-found.left),
                                                      std::abs(expected.right-found.right)});
                }
            }
            std::cout << "Theatre " << rate << " Hz " << response.name << " peak error " << peakError << '\n';
            if (peakError > 2e-7f)
                throw std::runtime_error("editable Theatre Rear did not match the native response");
        }
    }
}

void checkTheatreMixClock(const std::filesystem::path& assets) {
    // Opposing stereo cancels at the convolution input and exposes the dry gain.
    constexpr int editFrame = 24576;
    constexpr int pollFrame = editFrame + 192;
    constexpr std::array<float, 4> nativeDry {0.17279124f,0.17789796f,0.18266693f,0.18712044f};
    for (const auto rate : {44100,48000,96000}) {
        InsertEffects effects;
        effects.prepare(rate,assets);
        for (const auto [variant,rack] : std::array{std::pair{1,false},std::pair{0,true},
                                                  std::pair{1,true},std::pair{2,true}}) {
            effects.reset();
            auto p = initialParameters();
            p[soundSource] = rack ? 1.f : 0.f;
            p[convolutionMode] = .5f;
            p[convolutionVariant] = variant / 2.f;
            p[convolutionMix] = 42.f / 127.f;
            std::array<Engine::Output,blockSize> input {};
            for (auto& sample : input) sample.main = {.25f,-.25f};
            std::array<Stereo,blockSize> output {};
            for (int frame = rack ? 0 : blockSize; frame < pollFrame + 4 * blockSize; frame += blockSize) {
                if (frame == editFrame - 768) p[convolutionMix] = 1.f;
                if (frame == editFrame - 704) p[convolutionMix] = 42.f / 127.f;
                if (frame == editFrame) p[convolutionMix] = 0.f;
                effects.processBlock(input,output,p,120.,0.);
                if (frame < editFrame - 768) continue;
                const float expected = frame < pollFrame ? 0.16732283f :
                    nativeDry[static_cast<std::size_t>((frame - pollFrame) / blockSize)];
                for (const auto& sample : output) {
                    if (std::abs(sample.left - expected) > 1.e-7f || std::abs(sample.right + expected) > 1.e-7f)
                        throw std::runtime_error("Theatre Rear dry/wet poll differs from native");
                }
            }
        }
    }
}

void checkTheatreRackStart(int rate, const std::filesystem::path& assets,
        const std::filesystem::path& inputPath, const std::filesystem::path& nativePath,
        int variant, int wet, int decay, int highEq) {
    InsertEffects effects;
    effects.prepare(rate,assets);
    auto p = initialParameters();
    p[soundSource] = 1.f;
    p[convolutionMode] = .5f;
    p[convolutionVariant] = variant / 2.f;
    p[convolutionMix] = wet / 127.f;
    p[convolutionDecay] = decay / 127.f;
    p[convolutionHighEq] = .5f + .5f * highEq / (highEq > 0 ? 63 : 64);

    for (float directSub : {0.f,.03125f}) {
        effects.reset();
        std::ifstream source(inputPath,std::ios::binary);
        std::ifstream reference(nativePath,std::ios::binary);
        if (!source || !reference) throw std::runtime_error("could not open Theatre rack captures");
        std::array<Stereo,blockSize> stereo {}, native {}, output {};
        std::array<Engine::Output,blockSize> input {};
        float peakError = 0.f;
        int frames = 0;
        while (reference.read(reinterpret_cast<char*>(native.data()),sizeof(native))) {
            if (!source.read(reinterpret_cast<char*>(stereo.data()),sizeof(stereo)))
                throw std::runtime_error("short input in Theatre rack capture");
            for (std::size_t i = 0; i < input.size(); ++i) {
                input[i].main = stereo[i];
                input[i].directSub = directSub;
            }
            effects.processBlock(input,output,p,120.,0.);
            for (std::size_t i = 0; i < output.size(); ++i) {
                if (!std::isfinite(output[i].left) || !std::isfinite(output[i].right))
                    throw std::runtime_error("non-finite output in Theatre rack capture");
                peakError = std::max({peakError,std::abs((native[i].left + directSub) - output[i].left),
                    std::abs((native[i].right + directSub) - output[i].right)});
            }
            frames += blockSize;
        }
        std::cout << "Theatre rack " << variant << " at " << rate << " Hz, " << frames
                  << " frames, direct sub " << directSub << ", peak error " << peakError << '\n';
        if (!reference.eof() || reference.gcount() != 0 || frames == 0 || peakError > 2.e-7f)
            throw std::runtime_error("Theatre rack startup differs from the native capture");
    }
}

void captureTheatreLive(int rate, const std::filesystem::path& assets,
        const std::filesystem::path& inputPath, const std::filesystem::path& eventsPath,
        const std::filesystem::path& capturePath, int initialDecay, int initialEq, int prerollBlocks, int wet,
        const char* powerSchedule) {
    struct Event { int frame, offset, decay, eq; };
    std::ifstream events(eventsPath);
    std::vector<Event> edits;
    Event event;
    while (events >> event.frame >> event.offset >> event.decay >> event.eq)
        edits.push_back(event);
    if (!events.eof()) throw std::runtime_error("invalid live reverb event file");
    struct PowerPoint { int frame, id; float value; };
    std::vector<PowerPoint> powerPoints;
    if (powerSchedule) {
        std::ifstream schedule(powerSchedule);
        PowerPoint point;
        while (schedule >> point.frame >> point.id >> point.value) powerPoints.push_back(point);
        if (!schedule.eof()) throw std::runtime_error("invalid reverb power schedule");
    }
    std::ifstream source(inputPath,std::ios::binary);
    std::ofstream destination(capturePath,std::ios::binary | std::ios::trunc);
    if (!source || !destination) throw std::runtime_error("could not open live reverb capture files");

    InsertEffects effects;
    effects.prepare(rate,assets);
    auto p = initialParameters();
    p[convolutionMode] = p[convolutionVariant] = .5f;
    p[convolutionMix] = wet / 127.f;
    const auto setResponse = [&](int decay, int highEq) {
        if (decay >= 0) p[convolutionDecay] = decay / 127.f;
        if (highEq >= -64)
            p[convolutionHighEq] = .5f + .5f * highEq / (highEq > 0 ? 63 : 64);
    };
    setResponse(initialDecay,initialEq);
    std::array<Engine::Output,blockSize> input {};
    std::array<Stereo,blockSize> output {};
    for (int block = 0; block < prerollBlocks; ++block)
        effects.processBlock(input,output,p,120.,0.);

    std::array<Stereo,blockSize> stereo {};
    std::vector<double> callbackMicros;
    std::size_t next = 0, nextPower = 0;
    auto power = rv7000_reference::TheatrePower::on;
    for (int frame = 0; source.read(reinterpret_cast<char*>(stereo.data()),sizeof(stereo)); frame += blockSize) {
        while (next < edits.size() && edits[next].frame == frame) {
            setResponse(edits[next].decay,edits[next].eq);
            ++next;
        }
        while (nextPower < powerPoints.size() && powerPoints[nextPower].frame <= frame + blockSize) {
            const auto& point = powerPoints[nextPower++];
            switch (point.id) {
                case 1000: power = static_cast<rv7000_reference::TheatrePower>(std::lround(2.f * (1.f - point.value))); break;
                case 1001: p[convolutionMix] = point.value; break;
                case 1002: p[convolutionDecay] = point.value; break;
                case 1004: setResponse(-1,static_cast<int>(std::lround(127.f * point.value)) - 64); break;
                default: throw std::runtime_error("unrecognized reverb power schedule parameter");
            }
            if (point.frame == 0 && point.id == 1000) p[convolutionMode] = 1.f - point.value;
        }
        for (std::size_t i = 0; i < stereo.size(); ++i) input[i].main = stereo[i];
        const auto start = std::chrono::steady_clock::now();
        effects.processBlock(input,output,p,120.,0.,power);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        callbackMicros.push_back(std::chrono::duration<double,std::micro>(elapsed).count());
        destination.write(reinterpret_cast<const char*>(output.data()),sizeof(output));
    }
    if (source.gcount() != 0 || !source.eof() || !destination || next != edits.size() ||
        nextPower != powerPoints.size() || callbackMicros.empty())
        throw std::runtime_error("incomplete live reverb test stream");
    std::ranges::sort(callbackMicros);
    const double budget = 1.e6 * blockSize / rate;
    const auto overruns = std::ranges::count_if(callbackMicros,[budget](double micros) { return micros > budget; });
    std::cout << rate << " Hz, " << callbackMicros.size() << " insert blocks, p99 "
        << callbackMicros[callbackMicros.size() * 99 / 100] << " us, max " << callbackMicros.back()
        << " us, " << overruns << " above " << budget << " us." << std::endl;
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 5 && std::string_view(argv[1]) == "--bv-cv") {
            captureVocoderCv(std::stoi(argv[2]),argv[3],argv[4]);
            return 0;
        }
        if (argc == 4 && std::string_view(argv[1]) == "--theatre") {
            checkTheatreResponse(argv[2],argv[3]);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--theatre-mix") {
            checkTheatreMixClock(argv[2]);
            return 0;
        }
        if (argc == 10 && std::string_view(argv[1]) == "--theatre-rack-start") {
            checkTheatreRackStart(std::stoi(argv[2]),argv[3],argv[4],argv[5],
                std::stoi(argv[6]),std::stoi(argv[7]),std::stoi(argv[8]),std::stoi(argv[9]));
            return 0;
        }
        if (argc >= 9 && argc <= 12 && std::string_view(argv[1]) == "--theatre-live") {
            const int prerollBlocks = argc >= 10 ? std::stoi(argv[9]) : 256;
            const int wet = argc >= 11 ? std::stoi(argv[10]) : 127;
            captureTheatreLive(std::stoi(argv[2]),argv[3],argv[4],argv[5],argv[6],
                              std::stoi(argv[7]),std::stoi(argv[8]),prerollBlocks,wet,argc == 12 ? argv[11] : nullptr);
            return 0;
        }
        if (argc == 2) captureOttCrossovers(argv[1]);
        checkMixedReturnWithDownstreamDelay();
        checkVocoderRouting();
        checkBv512PowerClock();
        checkPhaserBv512Activity();
        checkVocoderMixClock();
        checkVocoderModes();
        checkSweeperDryOutput();
        for (const double rate : {44100.,48000.,96000.}) checkSweeperCvRouting(rate);
        checkSynchronousFeedback();
        checkSynchronousRackClock();
        checkSynchronousRackSleep();
        checkChorusBypass();
        checkChorusRackClock();
        checkQuartetStartup();
        checkQuartetWake();
        checkSweeperPhaserStartup();
        checkScreamPowerAndDamageModes();
        checkScreamSleep();
        checkScreamModeTransition();
        checkScreamSourceActivity();
        checkScreamChorusActivity();
        checkScreamRv7Activity();
        checkBv512ScreamActivity();
        checkEqPhaserActivity();
        checkAudiomaticOutputGain();
        checkAudiomaticWake();
        checkAudiomaticWetStartup();
        checkAudiomaticPower();
        checkPlateStartup();
        checkPhaserControlPoll();
        checkPhaserRackClock();
        checkEchoTiming();
        checkEchoQuietBypass();
        checkEchoPower();
        checkEchoPingPong();
        checkEchoWarmRestart();
        checkEchoInputModes();
        auto channelEq = relay::initialParameters();
        channelEq[relay::eqEnabled] = 1;
        channelEq[relay::eqHighpass] = 1;
        auto phaser = relay::initialParameters();
        phaser[relay::phaserEnabled] = 1;
        phaser[relay::phaserSync] = 0;
        auto mClass = relay::initialParameters();
        mClass[relay::mEq1On] = 1;
        mClass[relay::mEq1LoOn] = 1;
        mClass[relay::mEq1P1On] = 1;
        mClass[relay::mEq1P1Gain] = 1;
        mClass[relay::mEq1LoGain] = 1;
        for (double rate : {44100., 96000.}) {
            checkFrequencyJump("Channel EQ", rate, channelEq, relay::eqHighpassFreq, 0.6f, 0.6f);
            checkFrequencyJump("PH-90", rate, phaser, relay::phaserFreq, 0.8f, 0.8f);
            checkFrequencyJump("MClass EQ P1 (+18 dB)", rate, mClass, relay::mEq1P1Freq, 5.8f, 8.3f);
        }
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
