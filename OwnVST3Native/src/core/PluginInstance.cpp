#include "PluginInstance.h"
#include "BackendFactory.h"
#include "FlushDenormals.h"
#include "ui/UiThread.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace
{
    constexpr int kMaxBypassChannels = 8;
}

PluginInstance::PluginInstance()
{
    UiThread::pinLibrary();
    _host.reconfigured = [this] { setupDryPath(); };
}

PluginInstance::~PluginInstance()
{
    AudioGate::Parked audio(_host.gate), calls(_life);
    _backend.reset();
}

bool PluginInstance::loadPlugin(const char* path)
{
    return loadPluginAt(path, 0);
}

bool PluginInstance::loadPluginAt(const char* path, int subIndex)
{
    if (!path) return false;

    AudioGate::Parked audio(_host.gate), calls(_life);
    _backend.reset();
    _blockSize = 0;
    dropQueued();

    _backend = ownvst3_createBackend(path, std::max(0, subIndex), &_host);
    return _backend != nullptr;
}

bool PluginInstance::initialize(double sampleRate, int blockSize)
{
    if (!_backend || blockSize <= 0 || !(sampleRate > 0)) return false;

    AudioGate::Parked audio(_host.gate);
    bool ok = false;

    // all of it over there, a restart request may want the dry path at the same moment
    UiThread::call([&] {
        _blockSize = 0;
        ok = _backend->prepare(sampleRate, blockSize);
        if (!ok) return;

        _sampleRate = sampleRate;
        _blockSize  = blockSize;
        setupDryPath();
    });

    dropQueued();
    return ok;
}

// UI thread, audio parked
void PluginInstance::setupDryPath()
{
    const int frames = _blockSize;
    if (!_backend || frames <= 0) return;

    const int channels = std::min(kMaxBypassChannels,
        std::max({ 2, _backend->inputChannels(), _backend->outputChannels() }));

    _bypassDelay.prepare(channels, _backend->latencySamples());
    _scratch.allocate(channels + 1, frames);
    _bypassOut.resize(static_cast<size_t>(channels));
    for (int c = 0; c < channels; ++c) _bypassOut[static_cast<size_t>(c)] = _scratch.channel(c);
    _monoMix = _scratch.channel(channels);
}

// Notes and automation meant for before. Audio parked, so this is the only consumer
void PluginInstance::dropQueued()
{
    MidiEventC  ev;
    ParamChange change;
    while (_midiQueue.tryDequeue(ev)) {}
    while (_timedParams.tryDequeue(change)) {}
    _midiOut.clear();
}

const char* PluginInstance::getName()
{
    return ask("", [&](auto& b) { return _strings.store("name", b.meta().name); });
}

const char* PluginInstance::getVendor()
{
    return ask("", [&](auto& b) { return _strings.store("vendor", b.meta().vendor); });
}

const char* PluginInstance::getVersion()
{
    return ask("", [&](auto& b) { return _strings.store("version", b.meta().version); });
}

const char* PluginInstance::getPluginInfo()
{
    return ask("", [&](auto& b) {
        const auto& m = b.meta();
        return _strings.store("info", m.name + " | " + m.vendor + " | " + m.version);
    });
}

const char* PluginInstance::getFormatName()
{
    return ask("", [](auto& b) { return b.formatName(); });
}

const char* PluginInstance::getIdentifier()
{
    return ask("", [&](auto& b) { return _strings.store("identifier", b.identifier()); });
}

bool PluginInstance::isInstrument() const
{
    return ask(false, [](auto& b) { return b.acceptsMidi() && b.inputChannels() == 0 && b.outputChannels() > 0; });
}

bool PluginInstance::isEffect() const
{
    return ask(false, [](auto& b) { return b.inputChannels() > 0 && b.outputChannels() > 0; });
}

bool PluginInstance::isMidiOnly() const
{
    return ask(false, [](auto& b) { return b.acceptsMidi() && b.outputChannels() == 0; });
}

int PluginInstance::getActualInputChannels() const  { return ask(0, [](auto& b) { return b.inputChannels(); }); }
int PluginInstance::getActualOutputChannels() const { return ask(0, [](auto& b) { return b.outputChannels(); }); }
int PluginInstance::getLatencySamples() const       { return ask(0, [&](auto& b) { return _blockSize > 0 ? b.latencySamples() : 0; }); }
int PluginInstance::getParameterCount() const       { return ask(0, [](auto& b) { return b.parameterCount(); }); }

bool PluginInstance::getParameterAt(int index, VST3ParameterC* outParam)
{
    if (!outParam) return false;

    return ask(false, [&](auto& b) {
        std::string name;
        double def = 0.0;
        if (!b.parameterInfo(index, name, def)) return false;

        outParam->id           = index;
        outParam->name         = _strings.store("param_" + std::to_string(index), name);
        outParam->minValue     = 0.0;
        outParam->maxValue     = 1.0;
        outParam->defaultValue = def;
        outParam->currentValue = b.parameterValue(index);
        return true;
    });
}

void PluginInstance::setParameter(int paramId, double value)
{
    if (std::isnan(value)) return;
    ask(false, [&](auto& b) { b.setParameter(paramId, std::clamp(value, 0.0, 1.0)); return true; });
}

bool PluginInstance::setParameterAt(int paramId, double value, int sampleOffset)
{
    if (std::isnan(value)) return false;
    return ask(false, [&](auto& b) {
        return paramId >= 0 && paramId < b.parameterCount()
            && _timedParams.tryEnqueue(ParamChange { paramId, std::max(0, sampleOffset), std::clamp(value, 0.0, 1.0) });
    });
}

double PluginInstance::getParameter(int paramId) const
{
    return ask(0.0, [&](auto& b) { return b.parameterValue(paramId); });
}

bool PluginInstance::processAudio(float** inputs, float** outputs, int numChannels, int numSamples)
{
    AudioGate::Pass pass(_host.gate);
    if (!pass) return false;

    FlushDenormals ftz;
    return processBody(inputs, outputs, numChannels, numSamples);
}

bool PluginInstance::processBody(float** inputs, float** outputs, int numChannels, int numSamples)
{
    if (!_backend || numSamples <= 0 || numSamples > _blockSize || numChannels < 0)
        return false;

    int numParams = 0;
    while (numParams < kQueue && _timedParams.tryDequeue(_pendingParams[numParams]))
    {
        auto& p = _pendingParams[numParams++];
        p.sampleOffset = std::min(p.sampleOffset, numSamples - 1);
    }
    sortBySampleOffset(_pendingParams, numParams);

    int numMidi = 0;
    while (numMidi < kQueue && _midiQueue.tryDequeue(_pendingMidi[numMidi])) ++numMidi;
    sortBySampleOffset(_pendingMidi, numMidi);
    _midiOut.clear();

    const bool bypass    = _bypassed.load(std::memory_order_relaxed);
    const int  bypassIdx = _backend->bypassParameter();
    const int  delayed   = std::min(numChannels, static_cast<int>(_bypassOut.size()));

    // A mono plugin on a stereo track hears both sides and answers on both
    const bool toMono = _backend->inputChannels() == 1 && inputs && numChannels > 1 && inputs[0] && inputs[1];

    // the plugin's own bypass would give the mono sum back, so that one is ours as well
    const bool ownBypass = bypassIdx < 0 || toMono;

    if (bypassIdx >= 0 && bypass != _bypassActive) _backend->setParameter(bypassIdx, bypass ? 1.0 : 0.0);
    _bypassActive = bypass;

    if (ownBypass && inputs) _bypassDelay.process(inputs, _bypassOut.data(), delayed, numSamples);

    if (toMono)
        for (int i = 0; i < numSamples; ++i) _monoMix[i] = 0.5f * (inputs[0][i] + inputs[1][i]);

    auto& t = _transport;
    if (_rewind.exchange(false, std::memory_order_acq_rel)) { t.samplePos = 0; t.ppq = 0.0; }
    t.sampleRate = _sampleRate;
    t.bpm        = _bpm.load(std::memory_order_relaxed);
    t.playing    = _playing.load(std::memory_order_relaxed);

    const bool viaDelay = bypass && ownBypass;
    const int  written  = _backend->process(toMono ? &_monoMix : inputs, toMono ? 1 : numChannels,
                                            viaDelay ? nullptr : outputs, numChannels, numSamples,
                                            _pendingParams, numParams, _pendingMidi, numMidi, _midiOut, t);
    if (written < 0) return false;

    if (outputs)
    {
        const size_t bytes = sizeof(float) * static_cast<size_t>(numSamples);
        int  from   = written;
        bool broken = false;

        if (viaDelay)
        {
            for (int c = 0; c < delayed; ++c)
            {
                if (!outputs[c]) continue;
                if (inputs) std::memcpy(outputs[c], _bypassOut[static_cast<size_t>(c)], bytes);
                else        std::memset(outputs[c], 0, bytes);
            }
            from = delayed;
        }
        else
        {
            for (int c = 0; c < written; ++c)
                broken |= outputs[c] && !audio::allFinite(outputs[c], numSamples);

            if (written == 1 && numChannels > 1 && outputs[0] && outputs[1])
            {
                std::memcpy(outputs[1], outputs[0], bytes);
                from = 2;
            }
        }

        for (int c = from; c < numChannels; ++c)
            if (outputs[c] && inputs && inputs[c] && outputs[c] != inputs[c])
                std::memcpy(outputs[c], inputs[c], bytes);

        // one NaN in the mixer and everything behind it stays silent for good
        if (broken)
            for (int c = 0; c < numChannels; ++c)
                if (outputs[c]) std::memset(outputs[c], 0, bytes);
    }

    t.continuousSamples += numSamples;
    if (t.playing)
    {
        t.samplePos += numSamples;
        t.ppq       += numSamples / t.sampleRate * t.bpm / 60.0;
    }
    return true;
}

bool PluginInstance::processMidi(const MidiEventC* events, int count)
{
    if (!events || count <= 0) return false;

    return ask(false, [&](auto&) {
        for (int i = 0; i < count; ++i)
            if (!_midiQueue.tryEnqueue(events[i])) return false;
        return true;
    });
}

int PluginInstance::readMidiOutput(MidiEventC* out, int max)
{
    AudioGate::Pass pass(_host.gate);
    return pass ? _midiOut.read(out, max) : 0;
}

int PluginInstance::pollEvents(HostEventC* out, int max)
{
    return _host.events.poll(out, max, getLatencySamples());
}

void PluginInstance::setTempo(double bpm)
{
    if (bpm > 0 && std::isfinite(bpm)) _bpm.store(bpm, std::memory_order_relaxed);
}

void PluginInstance::setTransportState(bool playing) { _playing.store(playing, std::memory_order_relaxed); }
void PluginInstance::resetTransportPosition()        { _rewind.store(true, std::memory_order_release); }
void PluginInstance::setBypass(bool bypassed)        { _bypassed.store(bypassed, std::memory_order_relaxed); }

bool PluginInstance::createEditor(void* ownerWindowHandle)
{
    if (!_backend || !_backend->hasEditor()) return false;
    return _backend->openEditor(ownerWindowHandle);
}

void PluginInstance::closeEditor()
{
    if (_backend) _backend->closeEditor();
}

void PluginInstance::resizeEditor(int width, int height)
{
    if (_backend && width > 0 && height > 0) _backend->resizeEditor(width, height);
}

bool PluginInstance::hasEditor() const
{
    return ask(false, [](auto& b) { return b.hasEditor(); });
}

bool PluginInstance::getEditorSize(int& width, int& height)
{
    return _backend && _backend->editorSize(width, height);
}

bool PluginInstance::isEditorOpen() const
{
    return ask(false, [](auto& b) { return b.isEditorOpen(); });
}

bool PluginInstance::attachEditor(void* parentView)
{
    if (!_backend || !_backend->hasEditor()) return false;
    return _backend->attachEditor(parentView);
}

void PluginInstance::detachEditor()
{
    if (_backend) _backend->detachEditor();
}

bool PluginInstance::getState(uint8_t** outData, int* outLength)
{
    if (!_backend || !outData || !outLength) return false;

    std::vector<uint8_t> state;
    if (!_backend->getState(state) || state.empty()) return false;

    *outLength = static_cast<int>(state.size());
    *outData   = new uint8_t[state.size()];
    std::memcpy(*outData, state.data(), state.size());
    return true;
}

bool PluginInstance::setState(const uint8_t* data, int length)
{
    if (!_backend || !data || length <= 0) return false;
    return _backend->setState(data, static_cast<size_t>(length));
}
