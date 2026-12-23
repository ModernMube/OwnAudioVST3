#include "MidiToVst.h"

#include <algorithm>
#include <cstring>

using namespace Steinberg;
using namespace Steinberg::Vst;

MidiConversion ownvst3_convertMidi(const MidiEventC& in, int blockSize, const MidiMapTable& map,
                                   Event& event, ParamID& param, double& value) noexcept
{
    const int type    = in.status & 0xF0;
    const int channel = in.status & 0x0F;
    const int d1      = in.data1 & 0x7F;
    const int d2      = in.data2 & 0x7F;

    auto mapped = [&](int controller, double v) {
        param = map.lookup(channel, controller);
        value = v;
        return param == kNoParamId ? MidiConversion::None : MidiConversion::Parameter;
    };

    std::memset(&event, 0, sizeof(event));
    event.busIndex     = 0;
    event.sampleOffset = std::clamp(in.sampleOffset, 0, std::max(0, blockSize - 1));
    event.flags        = Event::kIsLive;

    switch (type)
    {
        case 0x90:
            if (d2 > 0)
            {
                event.type             = Event::kNoteOnEvent;
                event.noteOn.channel   = static_cast<int16>(channel);
                event.noteOn.pitch     = static_cast<int16>(d1);
                event.noteOn.velocity  = d2 / 127.0f;
                event.noteOn.noteId    = -1;
                return MidiConversion::Event;
            }
            [[fallthrough]];

        case 0x80:
            event.type              = Event::kNoteOffEvent;
            event.noteOff.channel   = static_cast<int16>(channel);
            event.noteOff.pitch     = static_cast<int16>(d1);
            event.noteOff.velocity  = type == 0x80 ? d2 / 127.0f : 0.0f;
            event.noteOff.noteId    = -1;
            return MidiConversion::Event;

        case 0xA0:
            event.type                  = Event::kPolyPressureEvent;
            event.polyPressure.channel  = static_cast<int16>(channel);
            event.polyPressure.pitch    = static_cast<int16>(d1);
            event.polyPressure.pressure = d2 / 127.0f;
            event.polyPressure.noteId   = -1;
            return MidiConversion::Event;

        case 0xB0:
            return mapped(d1, d2 / 127.0);

        case 0xC0:
            value = d1;
            return MidiConversion::Program;

        case 0xD0:
            return mapped(kAfterTouch, d1 / 127.0);

        case 0xE0:
            return mapped(kPitchBend, ((d2 << 7) | d1) / 16383.0);

        default:
            return MidiConversion::None;
    }
}

bool ownvst3_convertToMidi(const Event& in, MidiEventC& out) noexcept
{
    auto seven = [](float v) { return static_cast<uint8_t>(std::clamp(static_cast<int>(v * 127.0f + 0.5f), 0, 127)); };
    auto make  = [&](int status, int channel, int d1, int d2) {
        out.status       = static_cast<uint8_t>(status | (channel & 0x0F));
        out.data1        = static_cast<uint8_t>(d1 & 0x7F);
        out.data2        = static_cast<uint8_t>(d2 & 0x7F);
        out._reserved    = 0;
        out.sampleOffset = in.sampleOffset;
        return true;
    };

    switch (in.type)
    {
        case Event::kNoteOnEvent:       // velocity 0 would read as a note off
            return make(0x90, in.noteOn.channel, in.noteOn.pitch, std::max<int>(1, seven(in.noteOn.velocity)));

        case Event::kNoteOffEvent:
            return make(0x80, in.noteOff.channel, in.noteOff.pitch, seven(in.noteOff.velocity));

        case Event::kPolyPressureEvent:
            return make(0xA0, in.polyPressure.channel, in.polyPressure.pitch, seven(in.polyPressure.pressure));

        case Event::kLegacyMIDICCOutEvent:
        {
            const auto& cc = in.midiCCOut;
            switch (cc.controlNumber)
            {
                case kAfterTouch:        return make(0xD0, cc.channel, cc.value, 0);
                case kPitchBend:         return make(0xE0, cc.channel, cc.value, cc.value2);
                case kCtrlProgramChange: return make(0xC0, cc.channel, cc.value, 0);
                case kCtrlPolyPressure:  return make(0xA0, cc.channel, cc.value, cc.value2);
                default:                 return cc.controlNumber < 128 && make(0xB0, cc.channel, cc.controlNumber, cc.value);
            }
        }
        default:
            return false;
    }
}
