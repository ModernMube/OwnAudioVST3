// A plugin that reports how the host treats it. Every switch is a parameter, see the P_ list.

#include "public.sdk/source/main/pluginfactory.h"
#include "public.sdk/source/vst/vstsinglecomponenteffect.h"
#include "base/source/fstreamer.h"
#include "pluginterfaces/base/ustring.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace
{
    constexpr int kParams = 3000;

    // ids are not the index, a host mixing the two up shows
    constexpr ParamID idOf(int index) { return static_cast<ParamID>(1000 + index * 7); }
    constexpr int     indexOf(ParamID id) { return (static_cast<int>(id) - 1000) / 7; }

    enum
    {
        P_Gain,         // out = in * value, sample accurate
        P_Latency,      // new latency = value * 1024, valid after the next setActive(true)
        P_Nan,          // > 0.5: output is NaN
        P_Rename,       // > 0.5: P_Target becomes "Renamed" + kParamTitlesChanged
        P_Edit,         // acts like the user turning P_Target in the editor, then sets dirty
        P_GoMono,       // > 0.5: main buses become mono + kIoChanged
        P_Target,
        P_Program,      // kIsProgramChange, 128 steps
        P_CC1,          // MIDI CC 1 lands here
        P_OutSilent,    // out: silenceFlags covered the whole main input
        P_OutPpq,       // out: projectTimeMusic / 1000
        P_OutCont,      // out: continousTimeSamples / 1e6
        P_OutFlush,     // out: denormals are flushed to zero
        P_OutAligned,   // out: all main channel buffers sit on 64 bytes
        P_OutActivated, // out: setActive(true) count / 100
        P_Echo,         // answers every setActive(true) with one more request: 0.5 from in there, 1 a while later
        P_FirstPlain
    };

    class HostProbe : public SingleComponentEffect, public IMidiMapping
    {
    public:
        explicit HostProbe(bool monoOnly) : _monoOnly(monoOnly)
        {
            _values = std::make_unique<std::atomic<double>[]>(kParams);
            for (int i = 0; i < kParams; ++i) _values[i] = i == P_Gain ? 1.0 : 0.0;
        }

        static FUnknown* stereo(void*) { return static_cast<IAudioProcessor*>(new HostProbe(false)); }
        static FUnknown* mono(void*)   { return static_cast<IAudioProcessor*>(new HostProbe(true)); }

        tresult PLUGIN_API initialize(FUnknown* context) override
        {
            const tresult r = SingleComponentEffect::initialize(context);
            if (r != kResultOk) return r;

            const auto arr = _monoOnly ? SpeakerArr::kMono : SpeakerArr::kStereo;
            addAudioInput(STR16("In"), arr);
            addAudioInput(STR16("Sidechain"), SpeakerArr::kStereo, kAux, 0);
            addAudioOutput(STR16("Out"), arr);
            for (int i = 0; i < 8; ++i) addAudioOutput(STR16("Aux"), SpeakerArr::kStereo, kAux, 0);
            addEventInput(STR16("Midi In"));
            addEventOutput(STR16("Midi Out"));

            for (int i = 0; i < kParams; ++i)
            {
                char name[32];
                std::snprintf(name, sizeof(name), "P%d", i);
                String128 wide;
                UString(wide, 128).fromAscii(name);

                int32 flags = ParameterInfo::kCanAutomate, steps = 0;
                if (i >= P_OutSilent && i <= P_OutActivated) flags = ParameterInfo::kIsReadOnly;
                if (i == P_Program) { flags = ParameterInfo::kIsProgramChange; steps = 127; }
                parameters.addParameter(wide, nullptr, steps, i == P_Gain ? 1.0 : 0.0, flags, idOf(i));
            }
            return kResultOk;
        }

        tresult PLUGIN_API setBusArrangements(SpeakerArrangement* in, int32 numIn, SpeakerArrangement* out, int32 numOut) override
        {
            const auto main = _monoOnly ? SpeakerArr::kMono : SpeakerArr::kStereo;
            if ((numIn > 0 && in[0] != main) || (numOut > 0 && out[0] != main)) return kResultFalse;
            return SingleComponentEffect::setBusArrangements(in, numIn, out, numOut);
        }

        tresult PLUGIN_API setActive(TBool state) override
        {
            if (state)
            {
                _latency = _wantedLatency.load();
                ++_activated;
                if (_echo == 1) getComponentHandler()->restartComponent(kLatencyChanged | kIoChanged);
                if (_goMono)
                {
                    _goMono = false;
                    _monoOnly = true;
                }
            }
            return kResultOk;
        }

        tresult PLUGIN_API setProcessing(TBool) override { return kResultOk; }
        uint32 PLUGIN_API getLatencySamples() override { return static_cast<uint32>(_latency); }

        // the controller side of the switches, UI thread
        tresult PLUGIN_API setParamNormalized(ParamID id, ParamValue v) override
        {
            const tresult r = SingleComponentEffect::setParamNormalized(id, v);
            auto* host = getComponentHandler();
            if (!host || _inSetState) return r;

            switch (indexOf(id))
            {
                case P_Latency:
                {
                    const int next = static_cast<int>(std::lround(v * 1024));
                    if (next == _wantedLatency.exchange(next)) break;
                    host->restartComponent(kLatencyChanged);
                    break;
                }
                case P_Rename:
                    if (v < 0.5) break;
                    if (auto* p = parameters.getParameter(idOf(P_Target)))
                        UString(p->getInfo().title, 128).fromAscii("Renamed");
                    host->restartComponent(kParamTitlesChanged);
                    break;

                case P_Edit:
                {
                    const ParamID target = idOf(P_Target);
                    host->beginEdit(target);
                    SingleComponentEffect::setParamNormalized(target, v);
                    host->performEdit(target, v);
                    host->endEdit(target);

                    IComponentHandler2* h2 = nullptr;
                    if (host->queryInterface(IComponentHandler2::iid, reinterpret_cast<void**>(&h2)) == kResultOk && h2)
                    {
                        h2->setDirty(true);
                        h2->release();
                    }
                    break;
                }
                case P_Echo:
                    _echo = static_cast<int>(std::lround(v * 2));
                    break;

                case P_OutActivated:    // the host brings the count here once audio has run again
                    if (_echo == 2 && _activationsSeen != _activated)
                    {
                        _activationsSeen = _activated;
                        host->restartComponent(kLatencyChanged);
                    }
                    break;

                case P_GoMono:
                    if (v < 0.5 || _monoOnly) break;
                    FCast<AudioBus>(audioInputs[0].get())->setArrangement(SpeakerArr::kMono);
                    FCast<AudioBus>(audioOutputs[0].get())->setArrangement(SpeakerArr::kMono);
                    _goMono = true;
                    host->restartComponent(kIoChanged);
                    break;
            }
            return r;
        }

        tresult PLUGIN_API process(ProcessData& data) override
        {
            struct Point { int32 offset; double value; };
            Point gain[64];
            int   gains = 0;

            if (auto* changes = data.inputParameterChanges)
            {
                for (int32 i = 0; i < changes->getParameterCount(); ++i)
                {
                    auto* q = changes->getParameterData(i);
                    if (!q) continue;
                    const int idx = indexOf(q->getParameterId());

                    for (int32 p = 0; p < q->getPointCount(); ++p)
                    {
                        int32 offset; ParamValue v;
                        if (q->getPoint(p, offset, v) != kResultTrue || idx < 0 || idx >= kParams) continue;
                        if (idx == P_Gain && gains < 64) gain[gains++] = { offset, v };
                        else _values[idx] = v;
                    }
                }
            }
            if (data.numSamples <= 0)
            {
                if (gains) _values[P_Gain] = gain[gains - 1].value;
                return kResultOk;
            }

            auto& in  = data.inputs[0];
            auto& out = data.outputs[0];
            const bool nan = _values[P_Nan] > 0.5;

            double g = _values[P_Gain];
            int next = 0;
            for (int32 s = 0; s < data.numSamples; ++s)
            {
                while (next < gains && gain[next].offset <= s) g = gain[next++].value;
                for (int32 c = 0; c < out.numChannels; ++c)
                    out.channelBuffers32[c][s] = nan ? std::numeric_limits<float>::quiet_NaN()
                                               : c < in.numChannels ? static_cast<float>(in.channelBuffers32[c][s] * g) : 0.0f;
            }
            _values[P_Gain] = g;

            if (data.inputEvents && data.outputEvents)
            {
                for (int32 i = 0; i < data.inputEvents->getEventCount(); ++i)
                {
                    Event e;
                    if (data.inputEvents->getEvent(i, e) != kResultOk) continue;
                    if (e.type == Event::kNoteOnEvent)  e.noteOn.pitch  = static_cast<int16>(e.noteOn.pitch + 12);
                    if (e.type == Event::kNoteOffEvent) e.noteOff.pitch = static_cast<int16>(e.noteOff.pitch + 12);
                    data.outputEvents->addEvent(e);
                }
            }

            bool aligned = true;
            for (int32 c = 0; c < out.numChannels; ++c) aligned &= (reinterpret_cast<uintptr_t>(out.channelBuffers32[c]) & 63) == 0;
            for (int32 c = 0; c < in.numChannels; ++c)  aligned &= (reinterpret_cast<uintptr_t>(in.channelBuffers32[c]) & 63) == 0;

            const uint64 all = (uint64(1) << in.numChannels) - 1;
            volatile float tiny = 1.0e-39f;
            volatile float half = 0.5f;
            const float product = tiny * half;

            report(data, P_OutSilent, (in.silenceFlags & all) == all ? 1.0 : 0.0);
            report(data, P_OutFlush, product == 0.0f ? 1.0 : 0.0);
            report(data, P_OutAligned, aligned ? 1.0 : 0.0);
            report(data, P_OutActivated, _activated / 100.0);
            if (data.processContext)
            {
                report(data, P_OutPpq, data.processContext->projectTimeMusic / 1000.0);
                report(data, P_OutCont, static_cast<double>(data.processContext->continousTimeSamples) / 1.0e6);
            }
            return kResultOk;
        }

        // what the processor got, not what the controller shows
        tresult PLUGIN_API getState(IBStream* stream) override
        {
            IBStreamer s(stream, kLittleEndian);
            for (int i = 0; i < kParams; ++i) s.writeDouble(_values[i]);
            return kResultOk;
        }

        tresult PLUGIN_API setState(IBStream* stream) override
        {
            IBStreamer s(stream, kLittleEndian);
            _inSetState = true;
            for (int i = 0; i < kParams; ++i)
            {
                double v;
                if (!s.readDouble(v)) break;
                _values[i] = v;
                SingleComponentEffect::setParamNormalized(idOf(i), v);
            }
            _inSetState = false;
            return kResultOk;
        }

        tresult PLUGIN_API setComponentState(IBStream*) override { return kResultOk; }

        tresult PLUGIN_API getMidiControllerAssignment(int32, int16, CtrlNumber cc, ParamID& id) override
        {
            if (cc != kCtrlModWheel) return kResultFalse;
            id = idOf(P_CC1);
            return kResultTrue;
        }

        OBJ_METHODS(HostProbe, SingleComponentEffect)
        tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override
        {
            QUERY_INTERFACE(iid, obj, IMidiMapping::iid, IMidiMapping)
            return SingleComponentEffect::queryInterface(iid, obj);
        }
        REFCOUNT_METHODS(SingleComponentEffect)

    private:
        static void report(ProcessData& data, int index, double value)
        {
            if (!data.outputParameterChanges) return;
            int32 slot = 0;
            if (auto* q = data.outputParameterChanges->addParameterData(idOf(index), slot))
                q->addPoint(0, value < 0 ? 0 : value > 1 ? 1 : value, slot);
        }

        std::unique_ptr<std::atomic<double>[]> _values;
        std::atomic<int>  _wantedLatency { 0 };
        std::atomic<int>  _latency       { 0 };
        std::atomic<int>  _activated     { 0 };
        std::atomic<bool> _goMono        { false };
        bool              _monoOnly;
        int               _echo = 0;
        int               _activationsSeen = 0;
        bool              _inSetState = false;
    };
}

BEGIN_FACTORY_DEF("OwnAudio", "https://github.com/ModernMube/OwnAudioVST3", "")

    DEF_CLASS2(INLINE_UID(0x4F776E41, 0x7564696F, 0x50726F62, 0x65000001), PClassInfo::kManyInstances, kVstAudioEffectClass,
               "Probe Stereo", 0, "Fx", "1.0.0", kVstVersionString, HostProbe::stereo)
    DEF_CLASS2(INLINE_UID(0x4F776E41, 0x7564696F, 0x50726F62, 0x65000002), PClassInfo::kManyInstances, kVstAudioEffectClass,
               "Probe Mono", 0, "Fx", "1.0.0", kVstVersionString, HostProbe::mono)

END_FACTORY
