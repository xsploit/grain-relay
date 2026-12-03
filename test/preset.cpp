#include "../src/plugin.h"
#include "public.sdk/source/vst/vstpresetfile.h"

#define main originalHostMain
#include "host.cpp"
#undef main

void saveStereo(TestHost& host, std::filesystem::path path, int samples, int releaseAt) {
    path.replace_extension(".wav");
    std::ofstream wave(path, std::ios::binary);
    const uint32 bytes = static_cast<uint32>(samples * 2 * sizeof(float));
    wave.write("RIFF", 4); writeValue(wave, bytes + 36);
    wave.write("WAVEfmt ", 8); writeValue(wave, uint32(16));
    writeValue(wave, uint16(3)); writeValue(wave, uint16(2));
    writeValue(wave, uint32(sampleRate)); writeValue(wave, uint32(sampleRate * 8));
    writeValue(wave, uint16(8)); writeValue(wave, uint16(32));
    wave.write("data", 4); writeValue(wave, bytes);
    std::array<float, blockSize> left {}, right {};
    float* channels[] {left.data(), right.data()};
    AudioBusBuffers bus;
    bus.numChannels = 2;
    bus.channelBuffers32 = channels;
    ProcessContext context {};
    context.state = ProcessContext::kTempoValid | ProcessContext::kProjectTimeMusicValid | ProcessContext::kPlaying;
    context.sampleRate = sampleRate;
    context.tempo = 120;
    ProcessData process;
    process.numOutputs = 1;
    process.outputs = &bus;
    process.processContext = &context;
    process.processMode = kOffline;
    process.symbolicSampleSize = kSample32;
    for (int cursor = 0; cursor < samples; cursor += blockSize) {
        EventList events;
        process.numSamples = std::min(blockSize, samples - cursor);
        if (cursor == 0)
            addNote(events, true, 17);
        if (releaseAt >= cursor && releaseAt < cursor + process.numSamples)
            addNote(events, false, releaseAt - cursor);
        process.inputEvents = &events;
        context.projectTimeSamples = cursor;
        context.projectTimeMusic = (cursor / sampleRate) * 2;
        check(host.processor->process(process) == kResultOk, "render stereo");
        for (int i = 0; i < process.numSamples; ++i) {
            check(std::isfinite(left[i]) && std::isfinite(right[i]), "finite stereo audio");
            writeValue(wave, left[i]);
            writeValue(wave, right[i]);
        }
    }
    check(bool(wave), "write stereo WAV render");
}

int main(int argc, char** argv) {
    try {
        check(argc >= 3, "pass plugin and preset paths");
        constexpr int32 soundMagic = 0x47524C59;
        constexpr int32 soundVersion = 2;
        constexpr int32 sessionMagic = 0x47524446;
        constexpr int32 sessionVersion = 2;
        constexpr auto stateBytes = (3 + relay::paramCount) * sizeof(float);
        constexpr auto emptySessionBytes = stateBytes + 5 * sizeof(int32);
        TestHost host(argv[1]);
        for (int index = 2; index < argc; ++index) {
            std::ifstream file(argv[index], std::ios::binary);
            const std::vector<char> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            check(data.size() > 48, "preset file read");
            MemoryStream stream(const_cast<char*>(data.data()), data.size());
            PresetFile reader(&stream);
            check(reader.readChunkList(), "parse chunk list with Steinberg SDK");
            check(reader.getClassID() == relay::processorUid, "Steinberg Windows class ID");
            const auto* chunk = reader.getEntry(kComponentState);
            check(chunk && chunk->offset == 48, "component chunk");
            int32 storedCount = 0;
            check(chunk->size >= 3 * sizeof(float) && chunk->size <= data.size() - chunk->offset,
                  "component chunk length");
            std::memcpy(&storedCount,data.data()+chunk->offset+2*sizeof(int32),sizeof(storedCount));
            check(storedCount > 0 && storedCount <= relay::paramCount &&
                  chunk->size == (3 + storedCount) * sizeof(float), "stored parameter count");
            check(PresetFile::loadPreset(&stream, relay::processorUid, host.component, host.controller),
                  "load preset into plugin and controller");
            MemoryStream saved;
            check(host.component->getState(&saved) == kResultOk, "read loaded processor state");
            check(saved.getSize() == stateBytes + emptySessionBytes, "loaded sound and empty session lengths");
            check(saved.seek(0, IBStream::kIBSeekSet, nullptr) == kResultOk, "seek to saved sound header");
            IBStreamer savedFields(&saved, kLittleEndian);
            int32 magic = 0, version = 0, count = 0;
            check(savedFields.readInt32(magic) && magic == soundMagic &&
                  savedFields.readInt32(version) && version == soundVersion &&
                  savedFields.readInt32(count) && count == relay::paramCount, "saved sound header");
            check(saved.seek(stateBytes, IBStream::kIBSeekSet, nullptr) == kResultOk, "seek to session trailer");
            int32 activeKeyLength = 0, factoryKeyLength = 0;
            check(savedFields.readInt32(magic) && magic == sessionMagic &&
                  savedFields.readInt32(version) && version == sessionVersion &&
                  savedFields.readInt32(activeKeyLength) && activeKeyLength == 0 &&
                  savedFields.readInt32(factoryKeyLength) && factoryKeyLength == 0, "saved empty session header");
            const auto* savedBytes = static_cast<const char*>(saved.getData());
            check(memcmp(savedBytes,savedBytes + stateBytes + 4 * sizeof(int32),stateBytes) == 0,
                  "session sound matches recalled processor state");
            check(saved.seek(-static_cast<int64>(sizeof(int32)), IBStream::kIBSeekEnd, nullptr) == kResultOk &&
                  savedFields.readInt32(count) && count == 0, "saved session has no drafts");
            if (storedCount == relay::paramCount)
                check(memcmp(savedBytes,data.data()+chunk->offset,chunk->size) == 0, "exact state round trip");
            for (ParamID id = 0; id < relay::paramCount; ++id) {
                const auto offset = (3 + id) * sizeof(float);
                float stored = relay::specs[id].initial, actual = 0.f;
                if (id < static_cast<ParamID>(storedCount))
                    std::memcpy(&stored,data.data()+chunk->offset+offset,sizeof(stored));
                std::memcpy(&actual,savedBytes+offset,sizeof(actual));
                check(actual == stored, "exact processor state recall and new defaults");
                check(host.controller->getParamNormalized(id) == stored, "exact controller state recall");
            }
            host.start();
            const auto rendered = host.render(72000, false, 51000);
            check(std::all_of(rendered.begin(), rendered.end(), [](float s) { return std::isfinite(s); }),
                  "finite imported render");
            check(rms(rendered, 1000, 50000) > 0.0001, "audible imported preset");
            host.start();
            saveStereo(host, argv[index], 72000, 51000);
            std::cout << "PASS " << argv[index] << " SDK class and chunk, exact state recall, audio RMS "
                      << rms(rendered, 1000, 50000) << '\n';
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
