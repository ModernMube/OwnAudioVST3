#pragma once

#include "core/IPluginBackend.h"
#include "core/AudioBuffers.h"
#include "core/ParamInbox.h"
#include "HostContext.h"
#include "MidiToVst.h"
#include "ParamChanges.h"
#include "ui/EditorWindow.h"
#include "ui/IdleTicker.h"
#include "ui/UiThread.h"

#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include "public.sdk/source/vst/hosting/eventlist.h"
#include "public.sdk/source/vst/hosting/module.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// The plugin's parameter list as it was read. A changed list is a new table, the old ones stay
// around until unload, so whoever still reads one needs no lock.
struct Vst3ParamTable
{
    struct Param
    {
        Steinberg::Vst::ParamID id;
        std::string             name;
        double                  defaultValue;
        Steinberg::int32        flags;
    };

    explicit Vst3ParamTable(std::vector<Param> list);

    int  count() const noexcept { return static_cast<int>(params.size()); }
    bool has(int index) const noexcept { return index >= 0 && index < count(); }
    int  indexOf(Steinberg::Vst::ParamID id) const noexcept;
    Steinberg::Vst::ParamID idOf(int index) const noexcept { return params[static_cast<size_t>(index)].id; }

    double value(int index) const noexcept { return values[static_cast<size_t>(index)].load(std::memory_order_relaxed); }
    void   store(int index, double v) noexcept { values[static_cast<size_t>(index)].store(v, std::memory_order_relaxed); }

    const std::vector<Param>               params;
    FixedParameterChanges::IdMap           idToIndex;
    std::unique_ptr<std::atomic<double>[]> values;
    ParamInbox toProcessor;
    DirtyBits  toController;
    int        bypassIndex  = -1;
    int        programIndex = -1;
    int        programSteps = 0;
};

class Vst3Backend final : public IPluginBackend, private Vst3HostCallbacks
{
public:
    static std::unique_ptr<Vst3Backend> load(const std::string& path, int subIndex, BackendHost* host);
    ~Vst3Backend() override;

    const char*        formatName() const noexcept override { return "VST3"; }
    const std::string& identifier() const noexcept override { return _identifier; }
    const PluginMeta&  meta() const noexcept override { return _meta; }

    bool acceptsMidi() const override { return _hasEventInput.load(std::memory_order_relaxed); }
    int  inputChannels() const override { return _mainIn.load(std::memory_order_relaxed); }
    int  outputChannels() const override { return _mainOut.load(std::memory_order_relaxed); }
    int  latencySamples() const override { return _latency.load(std::memory_order_relaxed); }

    bool prepare(double sampleRate, int maxBlockSize) override;

    int    parameterCount() const override { return table().count(); }
    bool   parameterInfo(int index, std::string& name, double& defaultValue) override;
    double parameterValue(int index) const override;
    void   setParameter(int index, double value) override;
    int    bypassParameter() const override { return table().bypassIndex; }

    int process(float* const* in, int numIn, float* const* out, int numOut, int numSamples,
                const ParamChange* params, int numParams, const MidiEventC* midi, int numMidi,
                MidiOutBuffer& midiOut, const BlockContext& ctx) override;

    bool hasEditor() const override { return _hasEditor; }
    bool openEditor(void* ownerWindow) override;
    void closeEditor() override;
    void resizeEditor(int width, int height) override;
    bool editorSize(int& width, int& height) override;
    bool isEditorOpen() const override { return _editorOpen.load(std::memory_order_acquire); }

    bool getState(std::vector<uint8_t>& out) override;
    bool setState(const uint8_t* data, size_t size) override;

private:
    explicit Vst3Backend(BackendHost* host) : _host(host) {}

    bool loadOnUi(const std::string& path, int subIndex);
    void unloadOnUi();
    void setupBuses(bool askForStereo);
    void readBuses();
    void readParameters();
    void refreshValues();
    void buildMidiMap();
    void allocate(int maxBlockSize);
    bool startProcessing();
    void stopProcessing();
    void onIdle();
    void serveRestart(Steinberg::int32 flags);
    bool sameLayout() const;
    void flushParameters();
    void collectOutputParameters();

    void openEditorOnUi(void* owner, bool& ok);
    void closeEditorOnUi();
    void onUserResize(int width, int height);
    void applyContentScale();

    Vst3ParamTable& table() const noexcept { return *_table.load(std::memory_order_acquire); }

    void beginEdit(Steinberg::Vst::ParamID id) override;
    void performEdit(Steinberg::Vst::ParamID id, Steinberg::Vst::ParamValue value) override;
    void endEdit(Steinberg::Vst::ParamID id) override;
    void restartComponent(Steinberg::int32 flags) override;
    void stateDirty() override;
    bool resizeView(Steinberg::IPlugView* view, Steinberg::ViewRect* rect) override;

    BackendHost* const _host;

    VST3::Hosting::Module::Ptr                       _module;
    Steinberg::IPtr<Steinberg::Vst::IComponent>      _component;
    Steinberg::IPtr<Steinberg::Vst::IAudioProcessor> _processor;
    Steinberg::IPtr<Steinberg::Vst::IEditController> _controller;
    Steinberg::IPtr<Steinberg::Vst::IConnectionPoint> _componentCP, _controllerCP;
    bool              _singleComponent = false;
    ComponentHandler* _handler         = nullptr;

    std::string _identifier;
    PluginMeta  _meta;
    bool        _hasEditor = false;
    std::atomic<bool> _hasEventInput { false };
    std::atomic<int>  _mainIn  { 0 };
    std::atomic<int>  _mainOut { 0 };
    std::atomic<int>  _latency { 0 };

    std::vector<std::unique_ptr<Vst3ParamTable>> _tables;
    std::atomic<Vst3ParamTable*>                 _table { nullptr };
    MidiMapTable                                 _midiMap;

    ChannelBuffers                               _scratch;
    float*                                       _idleIn = nullptr;     // what every inactive input bus reads
    std::vector<float*>                          _channelPtrs;
    std::vector<Steinberg::Vst::AudioBusBuffers> _inBuses, _outBuses;
    FixedParameterChanges                        _inChanges, _outChanges;
    Steinberg::Vst::EventList                    _events { 1024 }, _outEvents { 1024 };
    std::atomic<uint32_t>                        _started { 0 }, _blocks { 0 };
    std::atomic<int64_t>                         _lastBlock { INT64_MIN / 2 };
    double                                       _sampleRate = 44100.0;
    int  _maxBlock   = 0;
    bool _active     = false;
    bool _processing = false;

    Steinberg::IPtr<Steinberg::IPlugView> _view;
    PlugFrame*                            _frame = nullptr;
    std::unique_ptr<EditorWindow>         _window;
    std::atomic<bool>                     _editorOpen   { false };
    std::atomic<bool>                     _closePending { false };
    bool                                  _inResize     = false;
    bool                                  _attached     = false;

    std::atomic<Steinberg::int32> _restartFlags { 0 };
    std::atomic<std::thread::id>  _activating { std::thread::id() };    // the thread that is in setActive(true) right now
    Steinberg::int32              _announced = 0;    // what the plugin asked for from in there
    Steinberg::int32              _held      = 0;    // asked for too soon, served once _settledAt has passed
    int64_t                       _settledAt = INT64_MIN;
    int64_t                       _settleMs  = 0;
    bool                          _inIdle   = false;
    IdleTicker::Id                _ticker = 0;
};
