#include "../src/plugin.h"
#include "../src/rack_macros.h"

#include "base/source/fstreamer.h"
#include "public.sdk/source/common/memorystream.h"
#include "public.sdk/source/vst/hosting/connectionproxy.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"
#include "public.sdk/source/vst/vstpresetfile.h"

#include <deque>
#include <fstream>
#include <stdexcept>

using namespace Steinberg;
using namespace Steinberg::Vst;
using namespace relay;

namespace {
void check(bool valid, const char* operation) {
    if (!valid) throw std::runtime_error(operation);
}

class Link final : public ConnectionProxy {
public:
    Link(IConnectionPoint* endpoint, bool deferred)
        : ConnectionProxy(endpoint), deferred_(deferred) {}

    tresult PLUGIN_API notify(IMessage* message) override {
        if (!deferred_) return ConnectionProxy::notify(message);
        queued_.emplace_back(message);
        return kResultOk;
    }

    bool deliver() {
        if (queued_.empty()) return false;
        auto message = std::move(queued_.front());
        queued_.pop_front();
        check(ConnectionProxy::notify(message) == kResultOk,"deliver deferred message");
        return true;
    }

private:
    bool deferred_;
    std::deque<IPtr<IMessage>> queued_;
};

void makeFixture(Processor& processor, const std::filesystem::path& path) {
    MemoryStream component;
    MemoryStream file;
    PresetFile preset(&file);
    preset.setClassID(processorUid);
    check(processor.getState(&component) == kResultOk &&
          component.seek(0,IBStream::kIBSeekSet,nullptr) == kResultOk &&
          preset.writeHeader() && preset.storeComponentState(&component) &&
          preset.writeChunkList(),"write fixture state");
    std::ofstream output(path,std::ios::binary | std::ios::trunc);
    output.write(file.getData(),file.getSize());
    check(bool(output),"write fixture file");
}

void flush(Processor& processor, Param id, float value) {
    ParameterChanges changes;
    int32 index = 0;
    const auto parameter = static_cast<ParamID>(id);
    changes.addParameterData(parameter,index)->addPoint(0,value,index);
    ProcessData data;
    data.inputParameterChanges = &changes;
    check(processor.process(data) == kResultOk,"zero-block automation");
}

void expectProjectValue(Processor& processor, Param param, float expected, const char* operation) {
    MemoryStream state;
    check(processor.getState(&state) == kResultOk &&
          state.seek(3 * sizeof(int32) + param * sizeof(float),IBStream::kIBSeekSet,nullptr) == kResultOk,
          "read project parameter state");
    IBStreamer reader(&state,kLittleEndian);
    float actual = 0.f;
    check(reader.readFloat(actual) && actual == expected,operation);
}

void verifyExport(const std::filesystem::path& path, float expected) {
    std::ifstream file(path,std::ios::binary);
    std::vector<char> bytes((std::istreambuf_iterator<char>(file)),{});
    check(!bytes.empty(),"saved preset is readable");
    MemoryStream stream(bytes.data(),bytes.size());
    PresetFile preset(&stream);
    check(preset.readChunkList(),"saved preset has VST3 header");
    const auto* component = preset.getEntry(kComponentState);
    check(component && component->size >= (4 + gain) * sizeof(float),"saved component data exists");
    MemoryStream chunk(bytes.data() + component->offset,component->size);
    check(chunk.seek((3 + gain) * sizeof(float),IBStream::kIBSeekSet,nullptr) == kResultOk,
          "find exported gain");
    IBStreamer reader(&chunk,kLittleEndian);
    float actual = 0.f;
    check(reader.readFloat(actual) && actual == expected,"export captures processor automation");
}

void writeValues(MemoryStream& stream, float gainValue, int32 count = paramCount) {
    auto values = initialParameters();
    values[gain] = gainValue;
    IBStreamer writer(&stream,kLittleEndian);
    check(writer.writeInt32(0x47524C59) && writer.writeInt32(2) &&
          writer.writeInt32(count),"write component parameters header");
    for (int32 id = 0; id < count; ++id) check(writer.writeFloat(values[id]),"write component parameter");
}

void writeKey(IBStreamer& writer, std::wstring_view key) {
    check(writer.writeInt32(static_cast<int32>(key.size())),"write preset key length");
    for (wchar_t character : key)
        check(writer.writeInt16u(static_cast<uint16>(character)),"write preset key");
}

void writeLegacy(MemoryStream& stream, int32 version) {
    IBStreamer writer(&stream,kLittleEndian);
    check(writer.writeInt32(0x47524446) && writer.writeInt32(version),"write legacy session header");
    writeKey(writer,L"F:Old");
    if (version == 2) writeKey(writer,L"F:Old");
    writeValues(stream,.125f);
    check(writer.writeInt32(0),"write legacy draft count");
}

void run(const std::filesystem::path& directory, bool deferred) {
    const auto presetPath = directory / L"fixture.vstpreset";
    const auto exportPath = directory / (deferred ? L"export-deferred.vstpreset" : L"export-sync.vstpreset");
    std::filesystem::remove(exportPath);
    auto host = owned(new HostApplication);
    auto processor = owned(new Processor);
    auto controller = owned(new Controller);
    check(processor->initialize(host) == kResultOk && controller->initialize(host) == kResultOk,
          "initialize processor and controller");
    auto toProcessor = owned(new Link(controller,deferred));
    auto toController = owned(new Link(processor,deferred));
    check(toProcessor->connect(processor) == kResultOk && toController->connect(controller) == kResultOk,
          "connect through SDK proxy");
    const auto drain = [&] {
        for (int remaining = 128; remaining > 0; --remaining)
            if (!toProcessor->deliver() && !toController->deliver()) return;
        check(false,"bounded deterministic delivery");
    };
    makeFixture(*processor,presetPath);
    ProcessSetup setup {kOffline,kSample32,64,48000.};
    check(processor->setupProcessing(setup) == kResultOk &&
          processor->setActive(true) == kResultOk &&
          processor->setProcessing(true) == kResultOk,"activate processor");
    flush(*processor,gain,.625f);
    controller->edit(subLevel,.25);
    check(controller->openPreset(presetPath,L"F:A"),"enqueue first preset");
    if (deferred) {
        check(controller->activePresetKey().empty(),"controller waits for acknowledgement");
        const auto oldSub = controller->getParamNormalized(subLevel);
        check(!controller->canEditParameters(),"pending selection gates editor controls");
        controller->edit(subLevel,.75);
        check(controller->getParamNormalized(subLevel) == oldSub,"pending selection rejects an editor gesture");
        check(controller->openPreset(presetPath,L"F:B"),"enqueue rapid second preset");
        check(controller->factoryPresetKey() == L"F:B","rapid clicks advance requested cursor");
    }
    drain();
    check(controller->canEditParameters(),"acknowledgement re-enables editor controls");
    check(controller->activePresetKey() == (deferred ? L"F:B" : L"F:A"),"latest operation acknowledged");
    check(controller->returnToWorkingPatch(),"select working patch draft");
    drain();
    check(controller->activePresetKey().empty() &&
          controller->getParamNormalized(gain) == .625 &&
          controller->getParamNormalized(subLevel) == .25,
          "working draft preserves processor automation and unflushed editor gesture");
    if (deferred) {
        check(controller->openPreset(presetPath,L"F:A") &&
              toProcessor->deliver() && toController->deliver(),
              "prepare a delayed preset selection");
        MemoryStream project;
        check(processor->getState(&project) == kResultOk &&
              project.seek(0,IBStream::kIBSeekSet,nullptr) == kResultOk &&
              processor->setState(&project) == kResultOk &&
              project.seek(0,IBStream::kIBSeekSet,nullptr) == kResultOk &&
              controller->setComponentState(&project) == kResultOk,
              "host restores a project with the same active key while selection is in flight");
        drain();
        MemoryStream after;
        check(processor->getState(&after) == kResultOk &&
              after.seek(0,IBStream::kIBSeekSet,nullptr) == kResultOk &&
              controller->setComponentState(&after) == kResultOk,"read back resulting processor state");
        check(controller->activePresetKey().empty() && controller->getParamNormalized(gain) == .625,
              "old selection cannot change the restored project");
    }
    flush(*processor,gain,.3125f);
    check(controller->savePreset(exportPath,L"P:export"),"queue export");
    if (deferred)
        check(!std::filesystem::exists(exportPath),"file write waits for processor capture");
    drain();
    verifyExport(exportPath,.3125f);
    check(controller->activePresetKey() == L"P:export","cursor advances after committed export");
    const auto badPath = directory / L"nonexistent-directory" / L"bad.vstpreset";
    check(controller->savePreset(badPath,L"P:bad") == deferred,
          "file failure is reported synchronously when transport permits");
    drain();
    if (deferred) check(controller->takePresetFailure() == true,"delayed save failure reaches editor");
    check(controller->activePresetKey() == L"P:export","failed export leaves active patch in place");
    MemoryStream modern, modernController;
    check(processor->getState(&modern) == kResultOk &&
          controller->getState(&modernController) == kResultOk,"save marked modern project");
    const auto rewind = [](MemoryStream& stream) {
        check(stream.seek(0,IBStream::kIBSeekSet,nullptr) == kResultOk,"rewind state");
    };
    const auto restore = [&](MemoryStream& stream) {
        rewind(stream);
        check(processor->setState(&stream) == kResultOk,"restore processor state");
        rewind(stream);
        check(controller->setComponentState(&stream) == kResultOk,"restore controller component state");
    };
    {
        const auto olderKey = L"F:Malstrom Monsters\\Partial rack\\SW - MM 01.vstpreset";
        const auto factoryKey = canonicalPresetKey(L"F:Malstrom Monsters\\Complete settings\\SW - MM 01.vstpreset");
        MemoryStream project;
        writeValues(project,.625f,bvCvInput01);
        IBStreamer writer(&project,kLittleEndian);
        check(writer.writeInt32(0x47524446) && writer.writeInt32(2),"write archived project session");
        writeKey(writer,olderKey);
        writeKey(writer,olderKey);
        writeValues(project,.625f,bvCvInput01);
        check(writer.writeInt32(0),"write archived draft count");
        restore(project);
        check(controller->activePresetKey() == factoryKey && controller->factoryPresetKey() == factoryKey &&
              controller->getParamNormalized(gain) == .625 && controller->getParamNormalized(bvCvInput05) == 0.,
              "old MM01 project retains its cursor and sound after the coverage group moves");
        flush(*processor,bvCvInput05,1.f/16);
        check(controller->openPreset(presetPath,L"F:B"),"advance from restored MM01 cursor");
        drain();
        MemoryStream edited;
        check(processor->getState(&edited) == kResultOk,"save project with MM01 CV draft");
        restore(edited);
        check(controller->openPreset(presetPath,factoryKey),"return to MM01 at its new location");
        drain();
        check(controller->getParamNormalized(gain) == .625 && controller->getParamNormalized(bvCvInput05) == 1.f/16,
              "reopened MM01 draft preserves the edited CV route and knob");
    }
    MemoryStream oldComponent;
    writeValues(oldComponent,.875f);
    for (int32 version : {1,2}) {
        restore(modern);
        MemoryStream legacy;
        writeLegacy(legacy,version);
        rewind(legacy);
        check(controller->setState(&legacy) == kResultOk,"receive old controller chunk first on a reused instance");
        restore(oldComponent);
        drain();
        check(controller->activePresetKey() == L"F:Old" &&
              controller->getParamNormalized(gain) == .875,"migrate legacy metadata with component sound");
        MemoryStream migrated;
        check(processor->getState(&migrated) == kResultOk,"save migrated component");
        restore(migrated);
        check(controller->activePresetKey() == L"F:Old","component owns the migrated metadata");
    }
    rewind(modernController);
    check(controller->setState(&modernController) == kResultOk,"receive a marked modern controller chunk");
    restore(oldComponent);
    check(controller->activePresetKey().empty() && controller->getParamNormalized(gain) == .875,
          "marked modern metadata cannot attach to a later legacy component");
    if (deferred) {
        MemoryStream legacy;
        writeLegacy(legacy,2);
        rewind(legacy);
        check(controller->setState(&legacy) == kResultOk,"queue legacy metadata adoption");
        restore(modern);
        drain();
        MemoryStream after;
        check(processor->getState(&after) == kResultOk,"read modern processor after legacy message arrives");
        restore(after);
        check(controller->activePresetKey() == L"P:export" && controller->getParamNormalized(gain) == .3125,
              "delayed legacy message cannot overwrite authoritative modern metadata");
    }
    // Saving a project can precede delivery of the last editor parameter to audio.
    flush(*processor,gain,.25f);
    controller->setParamNormalized(gain,.25f);
    controller->edit(gain,.5f);
    controller->edit(gain,.75f);
    drain();
    expectProjectValue(*processor,gain,.75f,"project saves the last unflushed editor gesture");
    flush(*processor,gain,.5f);
    expectProjectValue(*processor,gain,.75f,"project saves the full partially delivered editor gesture");
    flush(*processor,gain,.75f);
    flush(*processor,gain,.25f);
    expectProjectValue(*processor,gain,.25f,"project keeps host automation after the delivered gesture");
    controller->setParamNormalized(gain,.25f);
    controller->edit(gain,.75f);
    drain();
    flush(*processor,gain,.375f);
    flush(*processor,gain,.25f);
    expectProjectValue(*processor,gain,.25f,"new host automation supersedes an undelivered gesture");
    if (deferred) {
        controller->setParamNormalized(gain,.25f);
        controller->edit(gain,.875f);
        MemoryStream replaced;
        check(processor->getState(&replaced) == kResultOk,"save before deferred editor message");
        restore(replaced);
        drain();
        expectProjectValue(*processor,gain,.25f,"deferred gesture cannot modify a restored project with the same key");
    }
    controller->setParamNormalized(gain,.25f);
    constexpr int dragSteps = 514;
    for (int step = 1; step <= dragSteps; ++step) {
        controller->edit(gain,.25f + step / 2048.f);
        drain();
    }
    expectProjectValue(*processor,gain,.25f + dragSteps / 2048.f,"project saves a long drag without discarding its baseline");
    controller->setParamNormalized(gain,.25f);
    controller->edit(gain,.625f);
    drain();
    MemoryStream unflushed;
    check(processor->getState(&unflushed) == kResultOk,"save component before host parameter delivery");
    restore(unflushed);
    check(controller->getParamNormalized(gain) == .625,"component-only project restore contains the unflushed edit");
    // One cursor and one processor; explicit edits go to the standard performEdit path.
    flush(*processor,gain,.25f);
    controller->setParamNormalized(gain,.25f);
    controller->edit(gain,.5f);
    controller->edit(gain,.75f);
    flush(*processor,gain,.5f);
    check(controller->savePreset(exportPath,L"P:partial"),"save partial gesture");
    drain();
    verifyExport(exportPath,.75f);
    // Deliver the actual final value and subsequent automation in the same callback.
    {
        ParameterChanges changes;
        int32 index = 0;
        const ParamID id = gain;
        auto* queue = changes.addParameterData(id,index);
        queue->addPoint(0,.75,index);
        queue->addPoint(3,.25,index);
        ProcessData data;
        data.inputParameterChanges = &changes;
        check(processor->process(data) == kResultOk,"deliver and automate back in one callback");
    }
    check(controller->savePreset(exportPath,L"P:automated"),"export after automation back");
    drain();
    verifyExport(exportPath,.25f);
    // A previous visit to .75 occurred before this new gesture and cannot acknowledge it.
    controller->setParamNormalized(gain,.25f);
    controller->edit(gain,.75f);
    check(controller->savePreset(exportPath,L"P:newgesture"),"export a repeated local gesture");
    drain();
    verifyExport(exportPath,.75f);
    // Fill the ledger after a new gesture, then restore the original value.
    flush(*processor,gain,.75f);
    for (int n=0;n<12;++n) flush(*processor,gain,(n&1) ? .125f : .375f);
    flush(*processor,gain,.25f);
    check(controller->savePreset(exportPath,L"P:overflow"),"export after receipt history wrapped");
    drain();
    verifyExport(exportPath,.25f);
    MemoryStream rack;
    auto values = initialParameters();
    values[rackRoute1] = float(gain + 1) / rackSelectorScale;
    values[rackMin1] = float(rackRangeBias) / rackRangeScale;
    values[rackMax1] = float(127 + rackRangeBias) / rackRangeScale;
    IBStreamer writer(&rack,kLittleEndian);
    check(writer.writeInt32(0x47524C59) && writer.writeInt32(2) &&
          writer.writeInt32(paramCount),"write rack state");
    for (float v : values) check(writer.writeFloat(v),"write rack parameter");
    check(rack.seek(0,IBStream::kIBSeekSet,nullptr) == kResultOk &&
          processor->setState(&rack) == kResultOk &&
          rack.seek(0,IBStream::kIBSeekSet,nullptr) == kResultOk &&
          controller->setComponentState(&rack) == kResultOk,"restore rack");
    check(controller->setParamNormalized(gain,.25) == kResultOk &&
          controller->setParamNormalized(rackRotary1,.75) == kResultOk &&
          controller->getParamNormalized(gain) == .25,"host callbacks do not derive an ambiguous target");
    flush(*processor,gain,.25f);
    flush(*processor,rackRotary1,.75f);
    controller->pollRackTargets();
    drain();
    if (deferred) controller->pollRackTargets();
    check(controller->getParamNormalized(gain) == 95.f/127.f,
          "editor reconciles authoritative target without an output queue");
    drain();
    controller->edit(rackRotary1,.375f);
    drain();
    expectProjectValue(*processor,rackRotary1,48.f/127.f,"project preserves an unflushed rack rotary");
    expectProjectValue(*processor,gain,48.f/127.f,"project preserves the rotary's mapped unflushed target");
    processor->setProcessing(false);
    processor->setActive(false);
    toProcessor->disconnect();
    toController->disconnect();
    controller->terminate();
    processor->terminate();
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try {
        run(argv[1],false);
        run(argv[1],true);
        puts("PASS synchronous and deferred SDK connections, authoritative drafts, rapid switches and preset exports");
        return 0;
    } catch (const std::exception& error) {
        fprintf(stderr,"%s\n",error.what());
        return 1;
    }
}
