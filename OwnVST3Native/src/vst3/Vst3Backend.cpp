#include "Vst3Backend.h"
#include "core/StateCodec.h"
#include "scan/CacheXml.h"

#include "pluginterfaces/gui/iplugviewcontentscalesupport.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "public.sdk/source/vst/utility/stringconvert.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace
{
#if defined(_WIN32)
    const FIDString kPlatformType = kPlatformTypeHWND;
#elif defined(__APPLE__)
    const FIDString kPlatformType = kPlatformTypeNSView;
#else
    const FIDString kPlatformType = kPlatformTypeX11EmbedWindowID;
#endif

    template <typename T>
    IPtr<T> queryAs(FUnknown* obj)
    {
        T* out = nullptr;
        if (obj && obj->queryInterface(T::iid, reinterpret_cast<void**>(&out)) == kResultOk && out)
            return owned(out);
        return nullptr;
    }

    constexpr int64_t kSettleMs     = 300;      // between two restarts that look alike
    constexpr int64_t kSettleMaxMs  = 60000;
    constexpr int64_t kEngineIdleMs = 100;      // no block for this long: nobody is processing

    int64_t nowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    int busChannels(IComponent* c, BusDirection dir, int32 index)
    {
        BusInfo info {};
        return c->getBusInfo(kAudio, dir, index, info) == kResultOk ? info.channelCount : 0;
    }
}

Vst3ParamTable::Vst3ParamTable(std::vector<Param> list)
    : params(std::move(list)), values(new std::atomic<double>[params.size() + 1]),
      toProcessor(count()), toController(count())
{
    idToIndex.reserve(params.size());
    for (int i = 0; i < count(); ++i)
    {
        idToIndex.emplace(idOf(i), i);
        store(i, 0.0);

        const int32 flags = params[static_cast<size_t>(i)].flags;
        if (bypassIndex < 0 && (flags & ParameterInfo::kIsBypass))         bypassIndex  = i;
        if (programIndex < 0 && (flags & ParameterInfo::kIsProgramChange)) programIndex = i;
    }
}

int Vst3ParamTable::indexOf(ParamID id) const noexcept
{
    const auto it = idToIndex.find(id);
    return it == idToIndex.end() ? -1 : it->second;
}

std::unique_ptr<Vst3Backend> Vst3Backend::load(const std::string& path, int subIndex, BackendHost* host)
{
    std::unique_ptr<Vst3Backend> self(new Vst3Backend(host));
    self->readParameters();
    bool ok = false;

    struct Ctx { Vst3Backend* self; const std::string* path; int subIndex; bool* ok; };
    Ctx ctx { self.get(), &path, subIndex, &ok };

    UiThread::call([&] {
        const bool survived = UiThread::guarded([](void* raw) {
            auto* c = static_cast<Ctx*>(raw);
            try { *c->ok = c->self->loadOnUi(*c->path, c->subIndex); }
            catch (...) { *c->ok = false; }
        }, &ctx);

        if (!survived) ok = false;
        if (!ok) self->unloadOnUi();
    });

    if (!ok) return nullptr;
    return self;
}

Vst3Backend::~Vst3Backend()
{
    UiThread::call([this] { unloadOnUi(); });
}

// createView() probe stays on the UI thread (IK plugins)
bool Vst3Backend::loadOnUi(const std::string& path, int subIndex)
{
    std::string error;
    _module = VST3::Hosting::Module::create(path, error);
    if (!_module) return false;

    const auto& factory = _module->getFactory();
    factory.setHostContext(ownvst3_hostApplication());

    std::vector<VST3::Hosting::ClassInfo> audioClasses;
    for (auto& info : factory.classInfos())
        if (info.category() == kVstAudioEffectClass)
            audioClasses.push_back(info);
    if (audioClasses.empty()) return false;

    const auto& cls = audioClasses[subIndex >= 0 && subIndex < static_cast<int>(audioClasses.size()) ? subIndex : 0];

    _identifier    = path;
    _meta.name     = cls.name();
    _meta.vendor   = cls.vendor().empty() ? factory.info().vendor() : cls.vendor();
    _meta.version  = cls.version();
    _meta.category = cls.subCategoriesString();
    _meta.uniqueId = ownvst3_hash31(reinterpret_cast<const uint8_t*>(cls.ID().data()), 16);

    _component = factory.createInstance<IComponent>(cls.ID());
    if (!_component || _component->initialize(ownvst3_hostApplication()) != kResultOk)
    {
        _component = nullptr;
        return false;
    }

    _processor = queryAs<IAudioProcessor>(_component);
    if (!_processor) return false;

    _controller = queryAs<IEditController>(_component);
    _singleComponent = _controller != nullptr;

    if (!_controller)
    {
        TUID cid;
        if (_component->getControllerClassId(cid) == kResultOk)
        {
            _controller = factory.createInstance<IEditController>(VST3::UID::fromTUID(cid));
            if (_controller && _controller->initialize(ownvst3_hostApplication()) != kResultOk)
                _controller = nullptr;
        }
    }

    if (_controller)
    {
        _handler = new ComponentHandler(this);
        _controller->setComponentHandler(_handler);

        if (!_singleComponent)
        {
            _componentCP  = queryAs<IConnectionPoint>(_component);
            _controllerCP = queryAs<IConnectionPoint>(_controller);
            if (_componentCP && _controllerCP)
            {
                _componentCP->connect(_controllerCP);
                _controllerCP->connect(_componentCP);
            }

            VectorStream state;
            if (_component->getState(&state) == kResultOk)
            {
                state.rewind();
                _controller->setComponentState(&state);
            }
        }
    }

    setupBuses(true);
    readParameters();
    buildMidiMap();

    if (_controller)
    {
        if (IPtr<IPlugView> probe = owned(_controller->createView(ViewType::kEditor)))
            _hasEditor = probe->isPlatformTypeSupported(kPlatformType) == kResultTrue;
    }

    _ticker = IdleTicker::add([this] { onIdle(); });
    return true;
}

void Vst3Backend::unloadOnUi()
{
    if (_ticker) { IdleTicker::remove(_ticker); _ticker = 0; }

    closeEditorOnUi();
    stopProcessing();

    if (_componentCP && _controllerCP)
    {
        _componentCP->disconnect(_controllerCP);
        _controllerCP->disconnect(_componentCP);
    }
    _componentCP = nullptr;
    _controllerCP = nullptr;

    if (_handler) _handler->detach();

    if (_controller)
    {
        _controller->setComponentHandler(nullptr);
        if (!_singleComponent) _controller->terminate();
    }
    if (_component) _component->terminate();

    _controller = nullptr;
    _processor  = nullptr;
    _component  = nullptr;

    if (_handler) { _handler->release(); _handler = nullptr; }
    _module = nullptr;
}

// askForStereo: only when loading. After kIoChanged the plugin has said what it wants
void Vst3Backend::setupBuses(bool askForStereo)
{
    const int32 numIn  = _component->getBusCount(kAudio, kInput);
    const int32 numOut = _component->getBusCount(kAudio, kOutput);

    if (askForStereo && (numIn > 0 || numOut > 0))
    {
        std::vector<SpeakerArrangement> inArr(static_cast<size_t>(numIn)), outArr(static_cast<size_t>(numOut));
        for (int32 i = 0; i < numIn; ++i)  _processor->getBusArrangement(kInput, i, inArr[static_cast<size_t>(i)]);
        for (int32 i = 0; i < numOut; ++i) _processor->getBusArrangement(kOutput, i, outArr[static_cast<size_t>(i)]);

        auto wanted = [](std::vector<SpeakerArrangement> v) {
            if (!v.empty()) v[0] = SpeakerArr::kStereo;
            return v;
        };
        auto in2 = wanted(inArr), out2 = wanted(outArr);

        if (_processor->setBusArrangements(in2.data(), numIn, out2.data(), numOut) != kResultTrue)
            _processor->setBusArrangements(inArr.data(), numIn, outArr.data(), numOut);
    }

    for (int32 i = 0; i < numIn; ++i)  _component->activateBus(kAudio, kInput, i, i == 0);
    for (int32 i = 0; i < numOut; ++i) _component->activateBus(kAudio, kOutput, i, i == 0);

    const int32 numEvents = _component->getBusCount(kEvent, kInput);
    for (int32 i = 0; i < numEvents; ++i) _component->activateBus(kEvent, kInput, i, i == 0);

    const int32 numEventsOut = _component->getBusCount(kEvent, kOutput);
    for (int32 i = 0; i < numEventsOut; ++i) _component->activateBus(kEvent, kOutput, i, i == 0);

    readBuses();
}

void Vst3Backend::readBuses()
{
    _hasEventInput = _component->getBusCount(kEvent, kInput) > 0;
    _mainIn  = _component->getBusCount(kAudio, kInput)  > 0 ? busChannels(_component, kInput, 0)  : 0;
    _mainOut = _component->getBusCount(kAudio, kOutput) > 0 ? busChannels(_component, kOutput, 0) : 0;
}

void Vst3Backend::readParameters()
{
    std::vector<Vst3ParamTable::Param> list;
    int programSteps = 0;

    const int32 count = _controller ? _controller->getParameterCount() : 0;
    list.reserve(static_cast<size_t>(count));
    for (int32 i = 0; i < count; ++i)
    {
        ParameterInfo info {};
        if (_controller->getParameterInfo(i, info) != kResultOk) continue;

        list.push_back({ info.id, StringConvert::convert(info.title), info.defaultNormalizedValue, info.flags });
        if (programSteps == 0 && (info.flags & ParameterInfo::kIsProgramChange)) programSteps = info.stepCount;
    }

    auto next = std::make_unique<Vst3ParamTable>(std::move(list));
    next->programSteps = programSteps;
    for (int i = 0; i < next->count(); ++i) next->store(i, _controller->getParamNormalized(next->idOf(i)));

    // what the processor has not seen yet moves over
    if (auto* old = _table.load(std::memory_order_acquire))
        old->toProcessor.drain([&](int i, double v) {
            const int now = next->indexOf(old->idOf(i));
            if (now >= 0) next->toProcessor.set(now, v);
        });

    _inChanges.resize(next->count(), &next->idToIndex);
    _outChanges.resize(next->count(), &next->idToIndex);
    _table.store(next.get(), std::memory_order_release);
    _tables.push_back(std::move(next));
}

// leaves alone what the host changed and the controller has not heard of yet
void Vst3Backend::refreshValues()
{
    if (!_controller) return;
    auto& t = table();
    for (int i = 0; i < t.count(); ++i)
    {
        double seen = t.value(i);
        const double now = _controller->getParamNormalized(t.idOf(i));
        if (!t.toController.test(i))
            t.values[static_cast<size_t>(i)].compare_exchange_strong(seen, now, std::memory_order_relaxed);
    }
}

void Vst3Backend::buildMidiMap()
{
    _midiMap.clear();

    auto mapping = queryAs<IMidiMapping>(_controller);
    if (!mapping) return;

    for (int ch = 0; ch < 16; ++ch)
    {
        for (int ctrl = 0; ctrl < MidiMapTable::kControllers; ++ctrl)
        {
            ParamID id = kNoParamId;
            if (mapping->getMidiControllerAssignment(0, static_cast<int16>(ch), static_cast<CtrlNumber>(ctrl), id) == kResultTrue)
                _midiMap.ids[static_cast<size_t>(ch)][static_cast<size_t>(ctrl)] = id;
        }
    }
}

void Vst3Backend::stopProcessing()
{
    if (_processing && _processor) _processor->setProcessing(false);
    if (_active && _component)     _component->setActive(false);
    _processing = false;
    _active     = false;
}

// Latency is only valid after setActive(true), so whatever asked for it until now is served by this one.
// Plugins like to announce it from in there as well, and that is just what gets read here.
bool Vst3Backend::startProcessing()
{
    constexpr int32 kLatency = kLatencyChanged;
    _restartFlags.fetch_and(~kLatency, std::memory_order_acq_rel);
    _held &= ~kLatency;

    _announced = 0;
    _activating.store(std::this_thread::get_id(), std::memory_order_relaxed);
    _active = _component->setActive(true) == kResultOk;
    if (_active) _processor->setProcessing(true);
    _activating.store(std::thread::id(), std::memory_order_relaxed);
    _processing = _active;

    if (_active) _announced &= ~kLatency;
    if (sameLayout()) _announced &= ~static_cast<int32>(kIoChanged);
    _restartFlags.fetch_or(_announced, std::memory_order_acq_rel);
    if (!_active) return false;

    _latency.store(static_cast<int>(_processor->getLatencySamples()), std::memory_order_relaxed);
    return true;
}

// Do the plugin's buses still look like the ones the buffers were made for?
bool Vst3Backend::sameLayout() const
{
    auto same = [this](BusDirection dir, const std::vector<AudioBusBuffers>& buses, int main) {
        const int32 count = _component->getBusCount(kAudio, dir);
        return count == static_cast<int32>(buses.size()) && (count > 0 ? busChannels(_component, dir, 0) : 0) == main;
    };
    return same(kInput, _inBuses, inputChannels()) && same(kOutput, _outBuses, outputChannels());
}

// Bus 0 gets real channels. The inactive ones share a single channel per direction: a multi-out
// sampler with 32 stereo outputs would otherwise cost megabytes nobody ever listens to.
void Vst3Backend::allocate(int maxBlockSize)
{
    const int32 numIn  = _component->getBusCount(kAudio, kInput);
    const int32 numOut = _component->getBusCount(kAudio, kOutput);

    size_t pointers = 0;
    auto read = [&](std::vector<AudioBusBuffers>& buses, BusDirection dir, int32 count) {
        buses.assign(static_cast<size_t>(count), AudioBusBuffers {});
        for (int32 i = 0; i < count; ++i)
        {
            auto& bus = buses[static_cast<size_t>(i)];
            bus.numChannels = busChannels(_component, dir, i);
            pointers += static_cast<size_t>(bus.numChannels);
        }
    };
    read(_inBuses, kInput, numIn);
    read(_outBuses, kOutput, numOut);

    const int mainIn  = _inBuses.empty()  ? 0 : _inBuses[0].numChannels;
    const int mainOut = _outBuses.empty() ? 0 : _outBuses[0].numChannels;

    _scratch.allocate(mainIn + mainOut + 2, maxBlockSize);
    _channelPtrs.assign(pointers, nullptr);
    _idleIn = _scratch.channel(mainIn + mainOut);
    float* const idleOut = _scratch.channel(mainIn + mainOut + 1);

    size_t next = 0;
    auto bind = [&](std::vector<AudioBusBuffers>& buses, int firstChannel, float* idle) {
        for (size_t b = 0; b < buses.size(); ++b)
        {
            buses[b].channelBuffers32 = _channelPtrs.data() + next;
            for (int32 c = 0; c < buses[b].numChannels; ++c)
                _channelPtrs[next++] = b == 0 ? _scratch.channel(firstChannel + c) : idle;
        }
    };
    bind(_inBuses, 0, _idleIn);
    bind(_outBuses, mainIn, idleOut);

    _maxBlock = maxBlockSize;
}

bool Vst3Backend::prepare(double sampleRate, int maxBlockSize)
{
    bool ok = false;

    UiThread::call([&] {
        stopProcessing();

        ProcessSetup setup {};
        setup.processMode        = kRealtime;
        setup.symbolicSampleSize = kSample32;
        setup.maxSamplesPerBlock = maxBlockSize;
        setup.sampleRate         = sampleRate;
        if (_processor->setupProcessing(setup) != kResultOk) return;
        _sampleRate = sampleRate;

        readBuses();
        allocate(maxBlockSize);
        ok = startProcessing();
    });

    return ok;
}

bool Vst3Backend::parameterInfo(int index, std::string& name, double& defaultValue)
{
    const auto& t = table();
    if (!t.has(index)) return false;
    name         = t.params[static_cast<size_t>(index)].name;
    defaultValue = t.params[static_cast<size_t>(index)].defaultValue;
    return true;
}

double Vst3Backend::parameterValue(int index) const
{
    const auto& t = table();
    return t.has(index) ? t.value(index) : 0.0;
}

void Vst3Backend::setParameter(int index, double value)
{
    auto* t = &table();
    if (!t->has(index)) return;

    const ParamID id = t->idOf(index);
    for (;;)
    {
        t->store(index, value);
        t->toProcessor.set(index, value);
        t->toController.mark(index);

        // the list was read again meanwhile, and nobody looks into the old one any more
        auto* now = &table();
        if (now == t) return;
        t = now;
        index = t->indexOf(id);
        if (index < 0) return;
    }
}

int Vst3Backend::process(float* const* in, int numIn, float* const* out, int numOut, int numSamples,
                         const ParamChange* params, int numParams, const MidiEventC* midi, int numMidi,
                         MidiOutBuffer& midiOut, const BlockContext& block)
{
    if (!_processing || numSamples > _maxBlock) return -1;

    _started.fetch_add(1, std::memory_order_acq_rel);
    auto& t = table();
    const size_t bytes = sizeof(float) * static_cast<size_t>(numSamples);

    for (size_t b = 0; b < _inBuses.size(); ++b)
    {
        auto& bus = _inBuses[b];
        bus.silenceFlags = b == 0 ? 0 : ~uint64(0);
        if (b > 0) continue;

        for (int32 c = 0; c < bus.numChannels; ++c)
        {
            float* dst = bus.channelBuffers32[c];
            const bool given = in && c < numIn && in[c];
            if (given) std::memcpy(dst, in[c], bytes);
            else       std::memset(dst, 0, bytes);
            if (c < 64 && (!given || audio::isSilent(dst, numSamples))) bus.silenceFlags |= uint64(1) << c;
        }
    }
    if (_inBuses.size() > 1) std::memset(_idleIn, 0, bytes);

    for (size_t b = 0; b < _outBuses.size(); ++b)
    {
        _outBuses[b].silenceFlags = 0;
        if (b > 0) continue;
        for (int32 c = 0; c < _outBuses[0].numChannels; ++c) std::memset(_outBuses[0].channelBuffers32[c], 0, bytes);
    }

    _inChanges.clear();
    _outChanges.clear();
    _events.clear();
    _outEvents.clear();

    t.toProcessor.drain([&](int i, double v) { _inChanges.add(t.idOf(i), i, 0, v); });

    auto timed = [&](int i, ParamID id, int32 offset, double v) {
        _inChanges.add(id, i, offset, v);
        if (i < 0) return;
        t.store(i, v);
        t.toController.mark(i);
    };

    for (int i = 0; i < numParams; ++i)
        if (t.has(params[i].index)) timed(params[i].index, t.idOf(params[i].index), params[i].sampleOffset, params[i].value);

    for (int i = 0; i < numMidi; ++i)
    {
        Event ev;
        ParamID pid;
        double  value;
        switch (ownvst3_convertMidi(midi[i], numSamples, _midiMap, ev, pid, value))
        {
            case MidiConversion::Event:
                if (acceptsMidi()) _events.addEvent(ev);
                break;
            case MidiConversion::Parameter:
                timed(t.indexOf(pid), pid, ev.sampleOffset, value);
                break;
            case MidiConversion::Program:
                if (t.programIndex >= 0 && t.programSteps > 0)
                    timed(t.programIndex, t.idOf(t.programIndex), ev.sampleOffset, std::min(1.0, value / t.programSteps));
                break;
            default:
                break;
        }
    }

    ProcessContext ctx {};
    ctx.state = ProcessContext::kTempoValid | ProcessContext::kTimeSigValid
              | ProcessContext::kProjectTimeMusicValid | ProcessContext::kBarPositionValid
              | ProcessContext::kContTimeValid;
    if (block.playing) ctx.state |= ProcessContext::kPlaying;
    ctx.sampleRate             = block.sampleRate;
    ctx.projectTimeSamples     = block.samplePos;
    ctx.continousTimeSamples   = block.continuousSamples;
    ctx.tempo                  = block.bpm;
    ctx.timeSigNumerator       = 4;
    ctx.timeSigDenominator     = 4;
    ctx.projectTimeMusic       = block.ppq;
    ctx.barPositionMusic       = std::floor(block.ppq / 4.0) * 4.0;

    ProcessData data {};
    data.processMode            = kRealtime;
    data.symbolicSampleSize     = kSample32;
    data.numSamples             = numSamples;
    data.numInputs              = static_cast<int32>(_inBuses.size());
    data.numOutputs             = static_cast<int32>(_outBuses.size());
    data.inputs                 = _inBuses.empty() ? nullptr : _inBuses.data();
    data.outputs                = _outBuses.empty() ? nullptr : _outBuses.data();
    data.inputParameterChanges  = &_inChanges;
    data.outputParameterChanges = &_outChanges;
    data.inputEvents            = &_events;
    data.outputEvents           = &_outEvents;
    data.processContext         = &ctx;

    _processor->process(data);
    collectOutputParameters();

    _lastBlock.store(nowMs(), std::memory_order_relaxed);
    _blocks.fetch_add(1, std::memory_order_release);

    for (int32 i = 0; i < _outEvents.getEventCount(); ++i)
    {
        MidiEventC m;
        const Event* e = _outEvents.getEventByIndex(i);
        if (e && ownvst3_convertToMidi(*e, m)) midiOut.add(m);
    }

    if (_outBuses.empty()) return 0;

    const int written = std::min(numOut, static_cast<int>(_outBuses[0].numChannels));
    if (out)
        for (int c = 0; c < written; ++c)
            if (out[c]) std::memcpy(out[c], _outBuses[0].channelBuffers32[c], bytes);

    return written;
}

void Vst3Backend::collectOutputParameters()
{
    auto& t = table();
    for (int32 i = 0; i < _outChanges.getParameterCount(); ++i)
    {
        auto& q = _outChanges.queue(i);
        int32 offset;
        ParamValue value;
        if (q.paramIndex() < 0 || q.getPoint(q.getPointCount() - 1, offset, value) != kResultTrue) continue;

        t.store(q.paramIndex(), value);
        t.toController.mark(q.paramIndex());
    }
}

void Vst3Backend::beginEdit(ParamID id)
{
    const int i = table().indexOf(id);
    if (_host && i >= 0) _host->events.edit(OWNPLUGIN_EVENT_GESTURE_BEGIN, i, table().value(i));
}

void Vst3Backend::performEdit(ParamID id, ParamValue value)
{
    auto& t = table();
    const int i = t.indexOf(id);
    if (i < 0) return;

    t.store(i, value);
    t.toProcessor.set(i, value);
    if (_host) _host->events.edit(OWNPLUGIN_EVENT_PARAM_EDITED, i, value);
}

void Vst3Backend::endEdit(ParamID id)
{
    const int i = table().indexOf(id);
    if (_host && i >= 0) _host->events.edit(OWNPLUGIN_EVENT_GESTURE_END, i, table().value(i));
}

void Vst3Backend::restartComponent(int32 flags)
{
    if (_activating.load(std::memory_order_relaxed) == std::this_thread::get_id()) _announced |= flags;
    else _restartFlags.fetch_or(flags, std::memory_order_acq_rel);
}

void Vst3Backend::stateDirty()
{
    if (_host) _host->events.raise(OWNPLUGIN_EVENT_STATE_DIRTY);
}

void Vst3Backend::onIdle()
{
    if (_inIdle) return;        // a plugin with a message loop of its own in there
    _inIdle = true;

    if (_controller)
    {
        auto& t = table();
        t.toController.drain([&](int i) { _controller->setParamNormalized(t.idOf(i), t.value(i)); });
    }

    int32 flags = _restartFlags.exchange(0, std::memory_order_acq_rel);
    if (_held && nowMs() >= _settledAt) flags |= _held;
    if (flags) serveRestart(flags);

    if (_closePending.exchange(false, std::memory_order_acq_rel))
        closeEditorOnUi();

    _inIdle = false;
}

// The spec wants the plugin deactivated for a new latency or bus layout, both read after that.
void Vst3Backend::serveRestart(int32 flags)
{
    constexpr int32 kBuses = kReloadComponent | kIoChanged;
    constexpr int32 kList  = kReloadComponent | kParamTitlesChanged;
    constexpr int32 kMidi  = kList | kMidiCCAssignmentChanged;

    constexpr int32 kCycle = kBuses | kLatencyChanged;

    const int latency = latencySamples(), in = inputChannels(), out = outputChannels();

    // Some plugins answer a restart with the same request. It may as well be a new change, which the
    // plugin need not show before the next setActive(true): so it waits a little, but it is never dropped
    if (_active && (flags & kCycle) && nowMs() < _settledAt
        && static_cast<int>(_processor->getLatencySamples()) == latency && sameLayout())
    {
        _held |= flags & kCycle;
        flags &= ~kCycle;
        if (!flags) return;
    }
    const bool cycle  = _active && (flags & kCycle);
    const bool waited = _held != 0;
    if (flags & kCycle) { flags |= _held; _held = 0; }

    if (cycle || (flags & kMidi))
    {
        std::unique_ptr<AudioGate::Parked> parked;
        if (_host) parked = std::make_unique<AudioGate::Parked>(_host->gate);

        if (cycle)
        {
            stopProcessing();
            if (flags & kBuses)
            {
                setupBuses(false);
                allocate(_maxBlock);
            }
            startProcessing();

            // waited for nothing: an echo, and each one waits twice as long as the one before
            const bool changed = latencySamples() != latency || inputChannels() != in || outputChannels() != out;
            _settleMs  = waited && !changed ? std::min(_settleMs * 2, kSettleMaxMs) : kSettleMs;
            _settledAt = nowMs() + _settleMs;
        }
        if (flags & kList) readParameters();
        if (flags & kMidi) buildMidiMap();
        if (cycle && _host && _host->reconfigured) _host->reconfigured();
    }
    if (!_active && (flags & kBuses)) readBuses();
    if (flags & (kParamValuesChanged | kReloadComponent)) refreshValues();

    if (!_host) return;
    if (latencySamples() != latency)                        _host->events.raise(OWNPLUGIN_EVENT_LATENCY_CHANGED);
    if (inputChannels() != in || outputChannels() != out)   _host->events.raise(OWNPLUGIN_EVENT_BUSES_CHANGED);
    if (flags & (kList | kParamValuesChanged))              _host->events.raise(OWNPLUGIN_EVENT_PARAMS_CHANGED);
}

// The processor has to know every value before its state is worth saving. A running engine brings
// them along by itself, otherwise they go in with an empty block, the flush of the spec.
void Vst3Backend::flushParameters()
{
    auto& t = table();
    if (!_processing) return;

    if (nowMs() - _lastBlock.load(std::memory_order_relaxed) < kEngineIdleMs)
    {
        const int64_t until = nowMs() + kEngineIdleMs;
        auto wait = [until](auto&& pending) {
            while (pending() && nowMs() < until) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        };
        wait([&] { return t.toProcessor.pending(); });
        wait([&] { return _started.load(std::memory_order_acquire) != _blocks.load(std::memory_order_acquire); });
    }
    if (!t.toProcessor.pending()) return;

    std::unique_ptr<AudioGate::Parked> parked;
    if (_host) parked = std::make_unique<AudioGate::Parked>(_host->gate);

    _inChanges.clear();
    _outChanges.clear();
    _events.clear();
    _outEvents.clear();
    t.toProcessor.drain([&](int i, double v) { _inChanges.add(t.idOf(i), i, 0, v); });

    ProcessContext ctx {};
    ctx.sampleRate = _sampleRate;

    ProcessData data {};
    data.processMode            = kRealtime;
    data.symbolicSampleSize     = kSample32;
    data.inputParameterChanges  = &_inChanges;
    data.outputParameterChanges = &_outChanges;
    data.inputEvents            = &_events;
    data.outputEvents           = &_outEvents;
    data.processContext         = &ctx;
    _processor->process(data);

    collectOutputParameters();
}

bool Vst3Backend::openEditor(void* ownerWindow)
{
    if (!UiThread::available()) return false;

    bool ok = false;
    UiThread::call([&] { openEditorOnUi(ownerWindow, ok); });
    return ok;
}

// content scale only after attached(), TDR Nova crashes otherwise
void Vst3Backend::openEditorOnUi(void* owner, bool& ok)
{
    if (_window) { _window->show(); ok = true; return; }
    if (!_controller || !_hasEditor) return;

    _view = owned(_controller->createView(ViewType::kEditor));
    if (!_view || _view->isPlatformTypeSupported(kPlatformType) != kResultTrue) { _view = nullptr; return; }

    _frame = new PlugFrame(this);
    _view->setFrame(_frame);

    ViewRect rect {};
    if (_view->getSize(&rect) != kResultOk || rect.getWidth() <= 0 || rect.getHeight() <= 0)
        rect = ViewRect(0, 0, 400, 300);

    EditorWindow::Callbacks cb;
    cb.resized        = [this](int w, int h) { onUserResize(w, h); };
    cb.closeRequested = [this] {
        _editorOpen.store(false, std::memory_order_release);
        _closePending.store(true, std::memory_order_release);
        if (_host) _host->events.raise(OWNPLUGIN_EVENT_EDITOR_CLOSED);
    };
    cb.scaleChanged   = [this] { applyContentScale(); };

    _window = EditorWindow::create(_meta.name, rect.getWidth(), rect.getHeight(),
                                   _view->canResize() == kResultTrue, owner, std::move(cb));

    if (!_window || _view->attached(_window->parentHandle(), kPlatformType) != kResultOk)
    {
        closeEditorOnUi();
        return;
    }
    _attached = true;

    applyContentScale();

    if (_view->getSize(&rect) == kResultOk && rect.getWidth() > 0 && rect.getHeight() > 0)
    {
        int w = 0, h = 0;
        _window->contentSize(w, h);
        if (w != rect.getWidth() || h != rect.getHeight())
            _window->setContentSize(rect.getWidth(), rect.getHeight());
    }

    _window->show();
    _editorOpen.store(true, std::memory_order_release);
    ok = true;
}

void Vst3Backend::applyContentScale()
{
#if !defined(__APPLE__)
    if (!_window || !_attached) return;
    if (auto scale = queryAs<IPlugViewContentScaleSupport>(_view))
        scale->setContentScaleFactor(static_cast<IPlugViewContentScaleSupport::ScaleFactor>(_window->scaleFactor()));
#endif
}

void Vst3Backend::closeEditor()
{
    UiThread::call([this] { closeEditorOnUi(); });
}

void Vst3Backend::closeEditorOnUi()
{
    _editorOpen.store(false, std::memory_order_release);
    _closePending.store(false, std::memory_order_release);

    if (_window) _window->prepareForViewRemoval();

    if (_view)
    {
        if (_attached) _view->removed();
        _view->setFrame(nullptr);
        _view = nullptr;
    }
    if (_frame)
    {
        _frame->detach();
        _frame->release();
        _frame = nullptr;
    }
    _window.reset();
    _attached = false;
}

void Vst3Backend::resizeEditor(int width, int height)
{
    UiThread::call([&] {
        if (!_window || !_view) return;

        ViewRect r(0, 0, width, height);
        if (_view->canResize() == kResultTrue) _view->checkSizeConstraint(&r);

        _inResize = true;
        _window->setContentSize(r.getWidth(), r.getHeight());
        _view->onSize(&r);
        _inResize = false;
    });
}

bool Vst3Backend::editorSize(int& width, int& height)
{
    bool ok = false;
    UiThread::call([&] {
        if (!_window) return;
        _window->contentSize(width, height);
        ok = width > 0 && height > 0;
    });
    return ok;
}

bool Vst3Backend::resizeView(IPlugView* view, ViewRect* rect)
{
    if (!_window || view != _view.get()) return false;
    if (_inResize) return true;

    _inResize = true;
    _window->setContentSize(rect->getWidth(), rect->getHeight());
    view->onSize(rect);
    _inResize = false;
    return true;
}

void Vst3Backend::onUserResize(int width, int height)
{
    if (!_view || _inResize) return;

    ViewRect r(0, 0, width, height);
    if (_view->canResize() == kResultTrue)
    {
        _view->checkSizeConstraint(&r);
    }
    else
    {
        _view->getSize(&r);
    }

    _inResize = true;
    if (r.getWidth() != width || r.getHeight() != height)
        _window->setContentSize(r.getWidth(), r.getHeight());
    _view->onSize(&r);
    _inResize = false;
}

bool Vst3Backend::getState(std::vector<uint8_t>& out)
{
    bool ok = false;

    UiThread::call([&] {
        if (!_component) return;
        flushParameters();

        StateCodec::Vst3State state;

        VectorStream cs;
        if (_component->getState(&cs) == kResultOk)
        {
            state.hasComponent = true;
            state.component    = std::move(cs.data());
        }

        if (_controller)
        {
            VectorStream es;
            if (_controller->getState(&es) == kResultOk)
            {
                state.hasController = true;
                state.controller    = std::move(es.data());
            }
        }

        out = StateCodec::writeVst3(state);
        ok  = true;
    });

    return ok;
}

bool Vst3Backend::setState(const uint8_t* data, size_t size)
{
    bool ok = false;

    UiThread::call([&] {
        if (!_component) return;

        // anything set before belongs to the state that is being replaced
        auto forgetPending = [this] { table().toProcessor.clear(); table().toController.clear(); };

        StateCodec::Vst3State state;
        if (StateCodec::readVst3(data, size, state))
        {
            forgetPending();
            if (state.hasComponent)
            {
                VectorStream cs(state.component.data(), state.component.size());
                _component->setState(&cs);
                if (_controller)
                {
                    cs.rewind();
                    _controller->setComponentState(&cs);
                }
            }
            if (state.hasController && _controller)
            {
                VectorStream es(state.controller.data(), state.controller.size());
                _controller->setState(&es);
            }
            ok = true;
        }
        else if (!StateCodec::hasVst3Header(data, size))
        {
            forgetPending();
            VectorStream cs(data, size);
            _component->setState(&cs);
            if (_controller)
            {
                cs.rewind();
                _controller->setComponentState(&cs);
                cs.rewind();
                _controller->setState(&cs);
            }
            ok = true;
        }

        if (ok) refreshValues();
    });

    return ok;
}
