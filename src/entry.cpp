#include "plugin.h"
#include "public.sdk/source/main/pluginfactory.h"

using namespace Steinberg;

BEGIN_FACTORY_DEF("Grain Relay", "", "")
DEF_CLASS2(INLINE_UID_FROM_FUID(relay::processorUid), PClassInfo::kManyInstances,
    kVstAudioEffectClass, "Grain Relay", Vst::kDistributable,
    "Instrument|Synth", GRAIN_RELAY_VERSION, kVstVersionString, relay::Processor::createInstance)
DEF_CLASS2(INLINE_UID_FROM_FUID(relay::controllerUid), PClassInfo::kManyInstances,
    kVstComponentControllerClass, "Grain Relay Controller", 0,
    "", GRAIN_RELAY_VERSION, kVstVersionString, relay::Controller::createInstance)
END_FACTORY
