#pragma once

#include "IPluginBackend.h"
#include "AudioBuffers.h"
#include "DelayLine.h"
#include "MpscQueue.h"
#include "StringCache.h"
#include "../../include/ownvst3_exports.h"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

// what a VST3PluginHandle points at
class PluginInstance
{
public:
    PluginInstance();
    ~PluginInstance();

    bool loadPlugin(const char* path);
    bool loadPluginAt(const char* path, int subIndex);
    bool initialize(double sampleRate, int blockSize);

    const char* getName();
    const char* getVendor();
    const char* getVersion();
    const char* getPluginInfo();
    const char* getFormatName();
    const char* getIdentifier();
    bool        isInstrument() const;
    bool        isEffect() const;
    bool        isMidiOnly() const;
    int         getActualInputChannels() const;
    int         getActualOutputChannels() const;
    int         getLatencySamples() const;

    int    getParameterCount() const;
    bool   getParameterAt(int index, VST3ParameterC* outParam);
    void   setParameter(int paramId, double value);
    bool   setParameterAt(int paramId, double value, int sampleOffset);
    double getParameter(int paramId) const;

    bool processAudio(float** inputs, float** outputs, int numChannels, int numSamples);
    bool processMidi(const MidiEventC* events, int count);
    int  readMidiOutput(MidiEventC* out, int max);
    int  pollEvents(HostEventC* out, int max);

    void setTempo(double bpm);
    void setTransportState(bool playing);
    void resetTransportPosition();
    void setBypass(bool bypassed);

    bool createEditor(void* ownerWindowHandle);
    void closeEditor();
    void resizeEditor(int width, int height);
    bool hasEditor() const;
    bool getEditorSize(int& width, int& height);
    bool isEditorOpen() const;
    bool attachEditor(void* parentView);
    void detachEditor();

    bool getState(uint8_t** outData, int* outLength);
    bool setState(const uint8_t* data, int length);

private:
    static constexpr int kQueue = 1024;

    bool processBody(float** inputs, float** outputs, int numChannels, int numSamples);
    void setupDryPath();
    void dropQueued();

    // Runs fn(backend) unless it is just being loaded or destroyed. Only for calls that cannot block
    template <typename T, typename Fn>
    T ask(T otherwise, Fn&& fn) const
    {
        AudioGate::Pass pass(_life);
        return pass && _backend ? fn(*_backend) : otherwise;
    }

    BackendHost                     _host;      // the backend points into it, so it goes last
    mutable AudioGate               _life;
    std::unique_ptr<IPluginBackend> _backend;

    MpscQueue<ParamChange, kQueue> _timedParams;
    MpscQueue<MidiEventC, kQueue>  _midiQueue;

    ParamChange   _pendingParams[kQueue];
    MidiEventC    _pendingMidi[kQueue];
    MidiOutBuffer _midiOut;

    DelayLine           _bypassDelay;
    ChannelBuffers      _scratch;
    std::vector<float*> _bypassOut;
    float*              _monoMix = nullptr;

    double           _sampleRate = 44100.0;
    std::atomic<int> _blockSize { 0 };

    std::atomic<double> _bpm      { 120.0 };
    std::atomic<bool>   _playing  { false };
    std::atomic<bool>   _rewind   { false };
    std::atomic<bool>   _bypassed { false };

    // audio thread
    BlockContext _transport;
    bool         _bypassActive = false;

    StringCache _strings;
};
