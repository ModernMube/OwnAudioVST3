#include "AuBackend.h"
#include "core/AudioBuffers.h"
#include "core/AuIdentifier.h"
#include "core/ParamInbox.h"
#include "core/StateCodec.h"
#include "scan/CacheXml.h"
#include "ui/EditorWindow.h"
#include "ui/UiThread.h"

#include <TargetConditionals.h>

#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudioKit/CoreAudioKit.h>

#if TARGET_OS_OSX
#import <Cocoa/Cocoa.h>
#include <CoreAudio/HostTime.h>
using PlatformViewController = NSViewController;
using PlatformView           = NSView;
#else
#import <UIKit/UIKit.h>
using PlatformViewController = UIViewController;
using PlatformView           = UIView;
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <thread>
#include <unordered_map>
#include <vector>

// KVO wants an object, this one passes on which key changed
@interface OwnVst3AuObserver : NSObject
@property (nonatomic, copy) void (^changed)(NSString* key);
@end

@implementation OwnVst3AuObserver
- (void)observeValueForKeyPath:(NSString*)key ofObject:(id)object change:(NSDictionary*)change context:(void*)context
{
    (void)object; (void)change; (void)context;
    if (self.changed) self.changed(key);
}
@end

namespace
{
#if TARGET_OS_OSX
    constexpr AudioComponentInstantiationOptions kInstantiation = kAudioComponentInstantiation_LoadInProcess;
#else
    // third-party AUv3 on iOS only ever run out of process
    constexpr AudioComponentInstantiationOptions kInstantiation = 0;
#endif

    constexpr uint32_t kEchoMs = 200;
    constexpr int64_t  kReleaseMs = 500;

    // written before each render, some units read it from their UI as well
    struct HostTime
    {
        std::atomic<double>  sampleRate { 44100.0 };
        std::atomic<double>  bpm        { 120.0 };
        std::atomic<double>  ppq        { 0.0 };
        std::atomic<bool>    playing    { false };
        std::atomic<bool>    changed    { false };
        std::atomic<int64_t> samplePos  { 0 };
    };

    uint32_t nowMs()
    {
        return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    // A v2 bridge that had its allParameterValues observed is never freed, not even after the observer
    // is gone. The event listener tells the same about those.
    NSArray<NSString*>* observedKeys(bool v2)
    {
        return v2 ? @[ @"latency", @"parameterTree" ] : @[ @"latency", @"parameterTree", @"allParameterValues" ];
    }

    // The system's parameter refresher holds a v2 bridge while it works on it. Are we the first to let go,
    // the bridge is freed over there and waits for its own thread forever, and so does every later unload.
    void releaseLater(AUAudioUnit* au)
    {
        au.musicalContextBlock = nil;       // these point into the backend
        au.transportStateBlock = nil;
        if (au.MIDIOutputEventBlock) au.MIDIOutputEventBlock = nil;

        __block AUAudioUnit* kept = au;
        dispatch_queue_t where = UiThread::available() ? dispatch_get_main_queue() : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, kReleaseMs * static_cast<int64_t>(NSEC_PER_MSEC)), where, ^{ kept = nil; });
    }

    // The unit's parameters as they were read. A new list is a new table, the old ones are kept
    // until unload, so readers need no lock.
    struct AuParamTable
    {
        explicit AuParamTable(NSArray<AUParameter*>* list)
            : params(list), values(new std::atomic<double>[list.count + 1]),
              setAt(new std::atomic<uint32_t>[list.count + 1]), inbox(static_cast<int>(list.count))
        {
            for (int i = 0; i < count(); ++i) setAt[static_cast<size_t>(i)] = 0;
        }

        bool sameAs(const AuParamTable& o) const
        {
            return addresses == o.addresses && names == o.names && mins == o.mins && maxs == o.maxs;
        }

        int  count() const noexcept { return inbox.count(); }
        bool has(int i) const noexcept { return i >= 0 && i < count(); }

        double normalize(int i, AUValue v) const
        {
            const double lo = mins[static_cast<size_t>(i)], range = maxs[static_cast<size_t>(i)] - lo;
            return range > 0 ? std::clamp((v - lo) / range, 0.0, 1.0) : 0.0;
        }
        AUValue plain(int i, double v) const
        {
            const auto n = static_cast<size_t>(i);
            return static_cast<AUValue>(mins[n] + v * (static_cast<double>(maxs[n]) - mins[n]));
        }

        NSArray<AUParameter*>* __strong         params;
        std::vector<std::string>                names;
        std::vector<double>                     defaults;
        std::vector<AUParameterAddress>         addresses;
        std::vector<AUValue>                    mins, maxs;
        std::unordered_map<AUParameterAddress, int> byAddress;
        std::unique_ptr<std::atomic<double>[]>  values;
        std::unique_ptr<std::atomic<uint32_t>[]> setAt;     // when the host moved it last, ms
        std::unique_ptr<std::atomic<bool>[]>    touched;    // the user is holding the control
        ParamInbox                              inbox;
    };

    std::string toStd(NSString* s)
    {
        return s ? std::string(s.UTF8String ?: "") : std::string();
    }

    std::string trim(const std::string& s)
    {
        const auto a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return "";
        return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
    }

    bool componentFromBundle(const std::string& path, int subIndex, AuComponentId& out)
    {
        NSBundle* bundle = [NSBundle bundleWithPath:[NSString stringWithUTF8String:path.c_str()]];
        NSArray* list = bundle.infoDictionary[@"AudioComponents"];
        if (![list isKindOfClass:[NSArray class]] || list.count == 0) return false;

        NSDictionary* d = list[(subIndex >= 0 && subIndex < static_cast<int>(list.count)) ? static_cast<NSUInteger>(subIndex) : 0];
        auto code = [&](NSString* key, uint32_t& v) {
            NSString* s = d[key];
            if (![s isKindOfClass:[NSString class]] || s.length != 4) return false;
            const char* c = s.UTF8String;
            v = (static_cast<uint32_t>(static_cast<uint8_t>(c[0])) << 24) | (static_cast<uint32_t>(static_cast<uint8_t>(c[1])) << 16)
              | (static_cast<uint32_t>(static_cast<uint8_t>(c[2])) << 8)  |  static_cast<uint32_t>(static_cast<uint8_t>(c[3]));
            return true;
        };
        return code(@"type", out.type) && code(@"subtype", out.subtype) && code(@"manufacturer", out.manufacturer);
    }

    // JUCE AUs bind to the creating thread, so this has to be the UI thread
    AUAudioUnit* instantiate(const AudioComponentDescription& desc, bool isV3)
    {
        if (!isV3)
        {
            AUAudioUnit* au = nil;
            UiThread::call([&] {
                au = [[AUAudioUnit alloc] initWithComponentDescription:desc
                                                               options:kInstantiation
                                                                 error:nil];
            });
            return au;
        }

        struct Box { AUAudioUnit* au = nil; };
        auto box = std::make_shared<Box>();
        dispatch_semaphore_t done = dispatch_semaphore_create(0);

        auto start = [box, done, desc] {
            [AUAudioUnit instantiateWithComponentDescription:desc
                                                     options:kInstantiation
                                           completionHandler:^(AUAudioUnit* au, NSError*) {
                box->au = au;
                dispatch_semaphore_signal(done);
            }];
        };

        if (UiThread::isCurrent() || !UiThread::available()) start();
        else                                                UiThread::post(start);

        if (pthread_main_np())
        {
            const CFAbsoluteTime until = CFAbsoluteTimeGetCurrent() + 10.0;
            while (dispatch_semaphore_wait(done, DISPATCH_TIME_NOW) != 0 && CFAbsoluteTimeGetCurrent() < until)
                CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
        }
        else
        {
            dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
        }
        return box->au;
    }

    class AuBackend final : public IPluginBackend
    {
    public:
        static std::unique_ptr<AuBackend> load(const std::string& identifier, int subIndex, BackendHost* host)
        {
            AuComponentId id;
            const bool parsed = identifier.rfind("AudioUnit:", 0) == 0
                              ? ownvst3_parseAuIdentifier(identifier, id)
                              : componentFromBundle(identifier, subIndex, id);
            if (!parsed) return nullptr;

            AudioComponentDescription desc { id.type, id.subtype, id.manufacturer, 0, 0 };
            AudioComponent comp = AudioComponentFindNext(nullptr, &desc);
            if (!comp) return nullptr;

            AudioComponentDescription found {};
            AudioComponentGetDescription(comp, &found);

            std::unique_ptr<AuBackend> self(new AuBackend(host));
            self->_au = instantiate(desc, (found.componentFlags & kAudioComponentFlag_IsV3AudioUnit) != 0);
            if (!self->_au) return nullptr;

            self->_identifier = ownvst3_makeAuIdentifier(id);
            self->_type       = id.type;

            UiThread::call([&] {
                self->readMeta(comp, id);
                self->readBuses();
                self->readParameters();
                self->startObserving();

#if TARGET_OS_OSX
                if (@available(macOS 13.0, *)) self->_hasEditor = true;
                else                           self->_hasEditor = self->_au.providesUserInterface;
#else
                // Apple's built-in (v2 bridged) units claim a UI on iOS and then hand over none
                self->_hasEditor = self->_au.providesUserInterface && self->_v2 == nullptr;
#endif
            });

            return self;
        }

        ~AuBackend() override
        {
            *_alive = false;
            UiThread::call([this] {
                stopObserving();
                destroyEditorOnUi();
                detachOnUi();
                _viewControllerKept = nil;
                if (_allocated) [_au deallocateRenderResources];
                if (_v2) releaseLater(_au);
                _au = nil;
            });
        }

        const char*        formatName() const noexcept override { return "AudioUnit"; }
        const std::string& identifier() const noexcept override { return _identifier; }
        const PluginMeta&  meta() const noexcept override { return _meta; }

        bool acceptsMidi() const override
        {
            return _type == ownvst3_fourCC("aumu") || _type == ownvst3_fourCC("aumf") || _type == ownvst3_fourCC("aumi");
        }

        int inputChannels() const override  { return _totalIn; }
        int outputChannels() const override { return _totalOut; }
        int latencySamples() const override { return _latency; }

        bool prepare(double sampleRate, int maxBlockSize) override
        {
            bool ok = false;
            UiThread::call([&] { ok = prepareOnUi(sampleRate, maxBlockSize); });
            return ok;
        }

        bool prepareOnUi(double sampleRate, int maxBlockSize)
        {
            if (_allocated) { [_au deallocateRenderResources]; _allocated = false; }

            setBusFormats(sampleRate);
            readBuses();

            _au.maximumFramesToRender = static_cast<AUAudioFrameCount>(maxBlockSize);

            HostTime* host = &_time;
            _au.musicalContextBlock = ^BOOL(double* tempo, double* tsNum, NSInteger* tsDen, double* beat,
                                            NSInteger* toNextBeat, double* downbeat) {
                const double beats = host->ppq, bpm = host->bpm;
                if (tempo)      *tempo      = bpm;
                if (tsNum)      *tsNum      = 4;
                if (tsDen)      *tsDen      = 4;
                if (beat)       *beat       = beats;
                if (toNextBeat) *toNextBeat = static_cast<NSInteger>(std::lround((std::ceil(beats) - beats) * 60.0 / bpm * host->sampleRate));
                if (downbeat)   *downbeat   = std::floor(beats / 4.0) * 4.0;
                return YES;
            };
            _au.transportStateBlock = ^BOOL(AUHostTransportStateFlags* flags, double* pos, double* cycleStart, double* cycleEnd) {
                if (flags)
                    *flags = static_cast<AUHostTransportStateFlags>((host->playing ? AUHostTransportStateMoving : 0)
                                                                  | (host->changed ? AUHostTransportStateChanged : 0));
                if (pos)        *pos        = static_cast<double>(host->samplePos);
                if (cycleStart) *cycleStart = 0;
                if (cycleEnd)   *cycleEnd   = 0;
                return YES;
            };

            // has to be there before the resources are
            if (_au.MIDIOutputNames.count > 0)
            {
                AuBackend* self = this;
                _au.MIDIOutputEventBlock = ^OSStatus(AUEventSampleTime when, uint8_t, NSInteger length, const uint8_t* bytes) {
                    self->collectMidi(when, length, bytes);
                    return noErr;
                };
            }

            NSError* error = nil;
            if (![_au allocateRenderResourcesAndReturnError:&error]) return false;
            _allocated = true;

            _renderBlock   = _au.renderBlock;
            _scheduleParam = _au.scheduleParameterBlock;
            _scheduleMidi  = _au.scheduleMIDIEventBlock;

            allocateBuffers(maxBlockSize);
            _maxBlock = maxBlockSize;
            _time.sampleRate = sampleRate;
            _latency = latencyNow();
            rereadParameters();        // ranges may follow the sample rate
            return true;
        }

        int parameterCount() const override { return table().count(); }

        bool parameterInfo(int index, std::string& name, double& defaultValue) override
        {
            const auto& t = table();
            if (!t.has(index)) return false;
            name         = t.names[static_cast<size_t>(index)];
            defaultValue = t.defaults[static_cast<size_t>(index)];
            return true;
        }

        double parameterValue(int index) const override
        {
            const auto& t = table();
            return t.has(index) ? t.values[static_cast<size_t>(index)].load(std::memory_order_relaxed) : 0.0;
        }

        void setParameter(int index, double value) override
        {
            auto* t = &table();
            if (!t->has(index)) return;

            const auto address = t->addresses[static_cast<size_t>(index)];
            for (;;)
            {
                t->values[static_cast<size_t>(index)].store(value, std::memory_order_relaxed);
                t->setAt[static_cast<size_t>(index)].store(nowMs(), std::memory_order_relaxed);
                t->inbox.set(index, value);

                // the list was read again meanwhile, and nobody looks into the old one any more
                auto* now = &table();
                if (now == t) return;
                t = now;
                const auto it = t->byAddress.find(address);
                if (it == t->byAddress.end()) return;
                index = it->second;
            }
        }

        int process(float* const* in, int numIn, float* const* out, int numOut, int numSamples,
                    const ParamChange* params, int numParams, const MidiEventC* midi, int numMidi,
                    MidiOutBuffer& midiOut, const BlockContext& ctx) override
        {
            if (!_allocated || !_renderBlock || numSamples > _maxBlock) return -1;

            _started.fetch_add(1, std::memory_order_acq_rel);

            _time.changed   = _time.playing != ctx.playing;
            _time.bpm       = ctx.bpm;
            _time.playing   = ctx.playing;
            _time.samplePos = ctx.samplePos;
            _time.ppq       = ctx.ppq;

            const size_t bytes = sizeof(float) * static_cast<size_t>(numSamples);

            for (int c = 0; c < _totalIn; ++c)
            {
                float* dst = _inPtrs[static_cast<size_t>(c)];
                if (c < numIn && in && in[c]) std::memcpy(dst, in[c], bytes);
                else                          std::memset(dst, 0, bytes);
            }

            if (_scheduleParam)
            {
                auto& t = table();
                auto send = [&](int i, int offset, double v) {
                    _scheduleParam(AUEventSampleTimeImmediate + offset, 0, t.addresses[static_cast<size_t>(i)], t.plain(i, v));
                };
                t.inbox.drain([&](int i, double v) { send(i, 0, v); });

                for (int i = 0; i < numParams; ++i)
                {
                    if (!t.has(params[i].index)) continue;
                    send(params[i].index, params[i].sampleOffset, params[i].value);
                    t.values[static_cast<size_t>(params[i].index)].store(params[i].value, std::memory_order_relaxed);
                    t.setAt[static_cast<size_t>(params[i].index)].store(nowMs(), std::memory_order_relaxed);
                }
            }

            if (_scheduleMidi)
            {
                for (int i = 0; i < numMidi; ++i)
                {
                    const uint8_t type = midi[i].status & 0xF0;
                    if (type < 0x80) continue;
                    const uint8_t bytesOut[3] = { midi[i].status, midi[i].data1, midi[i].data2 };
                    const NSInteger len = (type == 0xC0 || type == 0xD0) ? 2 : 3;
                    const AUEventSampleTime offset = std::clamp(midi[i].sampleOffset, 0, numSamples - 1);
                    _scheduleMidi(AUEventSampleTimeImmediate + offset, 0, len, bytesOut);
                }
            }

            _midiOut    = &midiOut;
            _midiFrames = numSamples;

            AudioTimeStamp ts {};
            ts.mSampleTime = static_cast<Float64>(_renderPos);
            ts.mFlags      = kAudioTimeStampSampleTimeValid;
#if TARGET_OS_OSX
            ts.mHostTime   = AudioGetCurrentHostTime();
            ts.mFlags     |= kAudioTimeStampHostTimeValid;
#endif

            size_t channel = 0;
            for (size_t b = 0; b < _outLists.size(); ++b)
            {
                auto* abl = reinterpret_cast<AudioBufferList*>(_outLists[b].data());
                const size_t first = channel;
                if (b > 0 && first >= static_cast<size_t>(numOut)) break;      // outputs nobody listens to

                for (UInt32 i = 0; i < abl->mNumberBuffers; ++i, ++channel)
                {
                    abl->mBuffers[i].mNumberChannels = 1;
                    abl->mBuffers[i].mDataByteSize   = static_cast<UInt32>(bytes);
                    abl->mBuffers[i].mData           = _outPtrs[channel];
                }

                AudioUnitRenderActionFlags flags = 0;
                const AUAudioUnitStatus status = _renderBlock(&flags, &ts, static_cast<AUAudioFrameCount>(numSamples),
                                                              static_cast<NSInteger>(b), abl, _pullInput);

                for (UInt32 i = 0; i < abl->mNumberBuffers; ++i)
                {
                    float* mine = _outPtrs[first + i];
                    if (status != noErr)                     std::memset(mine, 0, bytes);
                    else if (abl->mBuffers[i].mData != mine) std::memcpy(mine, abl->mBuffers[i].mData, bytes);
                }
            }
            _renderPos += numSamples;
            _midiOut = nullptr;
            _finished.fetch_add(1, std::memory_order_release);

            const int written = std::min<int>(numOut, _totalOut);
            if (out)
                for (int c = 0; c < written; ++c)
                    if (out[c]) std::memcpy(out[c], _outPtrs[static_cast<size_t>(c)], bytes);
            return written;
        }

        bool hasEditor() const override { return _hasEditor; }

        bool openEditor(void* owner) override
        {
#if TARGET_OS_OSX
            if (!UiThread::available()) return false;

            bool ok = false;
            UiThread::call([&] { ok = openEditorOnUi(owner); });
            return ok;
#else
            // no top-level windows of our own on iOS: OwnPlugin_AttachEditorToView
            (void)owner;
            return false;
#endif
        }

        void closeEditor() override
        {
            UiThread::call([this] { closeEditorOnUi(); });
        }

        void resizeEditor(int width, int height) override
        {
#if TARGET_OS_OSX
            UiThread::call([&] { if (_window) _window->setContentSize(width, height); });
#else
            (void)width; (void)height;
#endif
        }

        bool editorSize(int& width, int& height) override
        {
            bool ok = false;
            UiThread::call([&] {
#if TARGET_OS_OSX
                if (_window && _editorOpen)
                {
                    _window->contentSize(width, height);
                    ok = width > 0 && height > 0;
                    return;
                }
#endif
                if (!_embedded) return;
                const CGSize size = _embedded.view.bounds.size;
                width  = static_cast<int>(size.width);
                height = static_cast<int>(size.height);
                ok = width > 0 && height > 0;
            });
            return ok;
        }

        bool isEditorOpen() const override
        {
            return _editorOpen.load(std::memory_order_acquire) || _attached.load(std::memory_order_acquire);
        }

        bool attachEditor(void* parentView) override
        {
            if (!parentView || !_hasEditor || !UiThread::available()) return false;

            UiThread::call([&] {
                detachOnUi();
                destroyEditorOnUi();        // the one view there is moves over

                _embedParent = (__bridge PlatformView*)parentView;
                _attached.store(true, std::memory_order_release);

                const uint64_t generation = ++_embedGeneration;
                withViewController([this, generation](PlatformViewController* vc) {
                    if (generation == _embedGeneration) embedInto(vc);
                });
            });
            return true;
        }

        void detachEditor() override
        {
            UiThread::call([this] { detachOnUi(); });
        }

        bool getState(std::vector<uint8_t>& out) override
        {
            bool ok = false;
            UiThread::call([&] {
                flushParameters();
                NSDictionary* state = _au.fullState;
                if (!state) return;

                NSData* data = [NSPropertyListSerialization dataWithPropertyList:state
                                                                          format:NSPropertyListBinaryFormat_v1_0
                                                                         options:0
                                                                           error:nil];
                if (!data) return;

                const auto* p = static_cast<const uint8_t*>(data.bytes);
                out.assign(p, p + data.length);
                ok = true;
            });
            return ok;
        }

        bool setState(const uint8_t* data, size_t size) override
        {
            if (!StateCodec::looksLikePlist(data, size)) return false;

            bool ok = false;
            UiThread::call([&] {
                NSData* blob = [NSData dataWithBytes:data length:size];
                id plist = [NSPropertyListSerialization propertyListWithData:blob options:NSPropertyListImmutable format:nil error:nil];
                if (![plist isKindOfClass:[NSDictionary class]]) return;

                table().inbox.clear();      // set before, so it belongs to the state being replaced
                _au.fullState = plist;
                refreshValues();
                ok = true;
            });
            return ok;
        }

    private:
        explicit AuBackend(BackendHost* host) : _host(host) {}

        AuParamTable& table() const noexcept { return *_table.load(std::memory_order_acquire); }

        int latencyNow() const { return static_cast<int>(std::lround(_au.latency * _time.sampleRate)); }

        // What was set since the last block goes in directly, and a block under way may still finish
        void flushParameters()
        {
            auto& t = table();
            t.inbox.drain([&](int i, double v) { apply(t, i, t.plain(i, v)); });

            for (int i = 0; i < 100 && _started.load(std::memory_order_acquire) != _finished.load(std::memory_order_acquire); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        void apply(AuParamTable& t, int i, AUValue v)
        {
            const auto n = static_cast<size_t>(i);
            if (_v2) AudioUnitSetParameter(_v2, static_cast<AudioUnitParameterID>(t.addresses[n]), kAudioUnitScope_Global, 0, v, 0);
            else     [t.params[n] setValue:v originator:_paramToken];
        }

        // several messages may come in one go, sysex always alone
        void collectMidi(AUEventSampleTime when, NSInteger length, const uint8_t* bytes)
        {
            auto* out = _midiOut;
            if (!out || !bytes) return;

            // absolute, or "immediate" plus an offset
            const int64_t offset = when - (when >= _renderPos ? _renderPos : AUEventSampleTimeImmediate);
            const auto at = static_cast<int32_t>(std::clamp<int64_t>(offset, 0, _midiFrames - 1));

            for (NSInteger i = 0; i < length;)
            {
                const uint8_t status = bytes[i];
                if (status < 0x80 || status >= 0xF0) return;

                const NSInteger size = (status & 0xE0) == 0xC0 ? 2 : 3;
                if (i + size > length) return;

                MidiEventC e {};
                e.status       = status;
                e.data1        = bytes[i + 1];
                e.data2        = size == 3 ? bytes[i + 2] : 0;
                e.sampleOffset = at;
                out->add(e);
                i += size;
            }
        }

        // What the unit's own window changes. v2 units report through the event listener, v3 ones
        // through their parameter tree.
        void startObserving()
        {
            if (!_host) return;
            auto alive = _alive;

            _observer = [[OwnVst3AuObserver alloc] init];
            _observer.changed = ^(NSString* key) {
                std::string k = toStd(key);
                UiThread::post([this, alive, k] { if (*alive) onChanged(k); });
            };
            _observedKeys = observedKeys(_v2 != nullptr);
            for (NSString* key in _observedKeys) [_au addObserver:_observer forKeyPath:key options:0 context:nullptr];

            observeParameters();
        }

        void stopObserving()
        {
            stopObservingParameters();
            if (_observer)
                for (NSString* key in _observedKeys) [_au removeObserver:_observer forKeyPath:key];
            _observer     = nil;
            _observedKeys = nil;
        }

        void observeParameters()
        {
            if (!_host) return;
            auto alive = _alive;

            if (!_v2)
            {
                _tree = _au.parameterTree;
                _paramToken = [_tree tokenByAddingParameterAutomationObserver:^(NSInteger n, const AUParameterAutomationEvent* events) {
                    if (!*alive) return;
                    for (NSInteger i = 0; i < n; ++i)
                    {
                        const auto type = events[i].eventType;
                        onEdited(events[i].address, events[i].value,
                                 type == AUParameterAutomationEventTypeTouch   ? OWNPLUGIN_EVENT_GESTURE_BEGIN
                               : type == AUParameterAutomationEventTypeRelease ? OWNPLUGIN_EVENT_GESTURE_END : OWNPLUGIN_EVENT_PARAM_EDITED);
                    }
                }];
                return;
            }

            AUEventListenerCreateWithDispatchQueue(&_listener, 1.0f / 30, 1.0f / 60, dispatch_get_main_queue(),
                ^(void*, const AudioUnitEvent* e, UInt64, AudioUnitParameterValue value) {
                    if (!*alive) return;
                    if (e->mEventType == kAudioUnitEvent_PropertyChange)
                    {
                        // later, it may well replace the listener we are being called from
                        const AudioUnitPropertyID id = e->mArgument.mProperty.mPropertyID;
                        const char* what = id == kAudioUnitProperty_Latency       ? "latency"
                                         : id == kAudioUnitProperty_PresentPreset ? "allParameterValues" : "parameterTree";
                        UiThread::post([this, alive, what] { if (*alive) onChanged(what); });
                        return;
                    }
                    onEdited(e->mArgument.mParameter.mParameterID, value,
                             e->mEventType == kAudioUnitEvent_BeginParameterChangeGesture ? OWNPLUGIN_EVENT_GESTURE_BEGIN
                           : e->mEventType == kAudioUnitEvent_EndParameterChangeGesture   ? OWNPLUGIN_EVENT_GESTURE_END : OWNPLUGIN_EVENT_PARAM_EDITED);
                });
            if (!_listener) return;

            AudioUnitEvent e {};
            for (AUParameterAddress address : table().addresses)
            {
                if (address > UINT32_MAX) continue;
                e.mArgument.mParameter = { _v2, static_cast<AudioUnitParameterID>(address), kAudioUnitScope_Global, 0 };
                for (auto type : { kAudioUnitEvent_ParameterValueChange, kAudioUnitEvent_BeginParameterChangeGesture, kAudioUnitEvent_EndParameterChangeGesture })
                {
                    e.mEventType = type;
                    AUEventListenerAddEventType(_listener, nullptr, &e);
                }
            }
            e.mEventType = kAudioUnitEvent_PropertyChange;
            for (AudioUnitPropertyID id : { kAudioUnitProperty_Latency, kAudioUnitProperty_ParameterList, kAudioUnitProperty_PresentPreset })
            {
                e.mArgument.mProperty = { _v2, id, kAudioUnitScope_Global, 0 };
                AUEventListenerAddEventType(_listener, nullptr, &e);
            }
        }

        void stopObservingParameters()
        {
            if (_listener) AUListenerDispose(_listener);
            _listener = nullptr;
            if (_paramToken) [_tree removeParameterObserver:_paramToken];
            _paramToken = nullptr;
            _tree = nil;
        }

        // any thread
        void onEdited(AUParameterAddress address, AUValue value, int event)
        {
            auto& t = table();
            const auto it = t.byAddress.find(address);
            if (it == t.byAddress.end()) return;

            const int i = it->second;
            auto& cached = t.values[static_cast<size_t>(i)];

            auto& held = t.touched[static_cast<size_t>(i)];

            if (event == OWNPLUGIN_EVENT_GESTURE_BEGIN) held = true;
            if (event == OWNPLUGIN_EVENT_GESTURE_END)   held = false;
            if (event == OWNPLUGIN_EVENT_PARAM_EDITED)
            {
                // Values from the host come back this way too, some of them late. Taken for an edit,
                // they would fight with the automation that sent them.
                const double v = t.normalize(i, value);
                const bool echo = !held && (t.inbox.test(i) || nowMs() - t.setAt[static_cast<size_t>(i)] < kEchoMs);
                if (echo || std::abs(v - cached.load(std::memory_order_relaxed)) < 1e-6) return;
                cached.store(v, std::memory_order_relaxed);
            }
            _host->events.edit(event, i, cached.load(std::memory_order_relaxed));
        }

        // UI thread
        void onChanged(const std::string& what)
        {
            if (what == "latency")
            {
                const int now = latencyNow();
                if (!_allocated || now == _latency) return;
                {
                    AudioGate::Parked parked(_host->gate);
                    _latency = now;
                    if (_host->reconfigured) _host->reconfigured();
                }
                _host->events.raise(OWNPLUGIN_EVENT_LATENCY_CHANGED);
                return;
            }

            if (what == "parameterTree")
            {
                rereadParameters();
                return;
            }

            refreshValues();
            _host->events.raise(OWNPLUGIN_EVENT_PARAMS_CHANGED);
        }

        // Also announced with nothing new in it, and starting over would drop edits on their way
        void rereadParameters()
        {
            if (!_host) return;

            auto next = makeTable();
            if (next->sameAs(table()) && (_v2 || _tree == _au.parameterTree)) return;

            stopObservingParameters();
            {
                AudioGate::Parked parked(_host->gate);
                useTable(std::move(next));
            }
            observeParameters();
            _host->events.raise(OWNPLUGIN_EVENT_PARAMS_CHANGED);
        }

        void readMeta(AudioComponent comp, const AuComponentId& id)
        {
            CFStringRef cfName = nullptr;
            if (AudioComponentCopyName(comp, &cfName) == noErr && cfName)
            {
                _meta.name = toStd((__bridge NSString*)cfName);
                CFRelease(cfName);
            }

            const auto colon = _meta.name.find(':');
            if (colon != std::string::npos)
            {
                _meta.vendor = trim(_meta.name.substr(0, colon));
                _meta.name   = trim(_meta.name.substr(colon + 1));
            }
            if (_meta.name.empty())   _meta.name   = toStd(_au.audioUnitName);
            if (_meta.vendor.empty()) _meta.vendor = toStd(_au.manufacturerName);
            if (_meta.vendor.empty()) _meta.vendor = ownvst3_fourCCString(id.manufacturer);

            UInt32 v = 0;
            if (AudioComponentGetVersion(comp, &v) == noErr)
                _meta.version = std::to_string(v >> 16) + "." + std::to_string((v >> 8) & 0xff) + "." + std::to_string(v & 0xff);

            const auto folder = ownvst3_auCategoryFolder(id.type);
            _meta.category = folder.empty() ? "" : folder.substr(0, folder.size() - 1);

            const uint8_t raw[12] = {
                static_cast<uint8_t>(id.type >> 24), static_cast<uint8_t>(id.type >> 16), static_cast<uint8_t>(id.type >> 8), static_cast<uint8_t>(id.type),
                static_cast<uint8_t>(id.subtype >> 24), static_cast<uint8_t>(id.subtype >> 16), static_cast<uint8_t>(id.subtype >> 8), static_cast<uint8_t>(id.subtype),
                static_cast<uint8_t>(id.manufacturer >> 24), static_cast<uint8_t>(id.manufacturer >> 16), static_cast<uint8_t>(id.manufacturer >> 8), static_cast<uint8_t>(id.manufacturer) };
            _meta.uniqueId = ownvst3_hash31(raw, sizeof(raw));
        }

        void setBusFormats(double sampleRate)
        {
            auto apply = [&](AUAudioUnitBusArray* buses) {
                for (NSUInteger i = 0; i < buses.count; ++i)
                {
                    AUAudioUnitBus* bus = buses[i];
                    const AVAudioChannelCount current = bus.format.channelCount;
                    const AVAudioChannelCount wanted  = i == 0 ? 2 : (current ? current : 2);

                    AVAudioFormat* f = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:sampleRate channels:wanted];
                    if (![bus setFormat:f error:nil] && wanted != current && current > 0)
                        [bus setFormat:[[AVAudioFormat alloc] initStandardFormatWithSampleRate:sampleRate channels:current] error:nil];

                    bus.enabled = YES;
                }
            };
            apply(_au.inputBusses);
            apply(_au.outputBusses);
        }

        void readBuses()
        {
            _inChannels.clear();
            _outChannels.clear();
            AUAudioUnitBusArray* ins  = _au.inputBusses;
            AUAudioUnitBusArray* outs = _au.outputBusses;
            for (NSUInteger i = 0; i < ins.count; ++i)  _inChannels.push_back(static_cast<int>(ins[i].format.channelCount));
            for (NSUInteger i = 0; i < outs.count; ++i) _outChannels.push_back(static_cast<int>(outs[i].format.channelCount));

            int in = 0, out = 0;
            for (int c : _inChannels)  in += c;
            for (int c : _outChannels) out += c;
            _totalIn  = in;
            _totalOut = out;
        }

        void readParameters() { useTable(makeTable()); }

        // Apple's units add read-only meters a while after they were initialized. The list a host saw at
        // load time must not depend on who was faster, so those stay out
        NSArray<AUParameter*>* knownParameters() const
        {
            NSArray<AUParameter*>* all = _au.parameterTree.allParameters ?: @[];
            const auto* old = _table.load(std::memory_order_acquire);
            if (!old) return all;

            NSMutableArray<AUParameter*>* known = [NSMutableArray arrayWithCapacity:all.count];
            for (AUParameter* p in all)
                if ((p.flags & kAudioUnitParameterFlag_IsWritable) || old->byAddress.count(p.address)) [known addObject:p];
            return known;
        }

        std::unique_ptr<AuParamTable> makeTable()
        {
            _v2 = nullptr;
            if (@available(macOS 11.0, iOS 14.0, *))
                if ([_au isKindOfClass:[AUAudioUnitV2Bridge class]]) _v2 = ((AUAudioUnitV2Bridge*)_au).audioUnit;

            auto next = std::make_unique<AuParamTable>(knownParameters());
            int i = 0;

            for (AUParameter* p in next->params)
            {
                next->names.push_back(toStd(p.displayName));
                next->addresses.push_back(p.address);
                next->byAddress.emplace(p.address, i);

                AudioUnitParameterInfo info {};
                UInt32 size = sizeof(info);
                const bool v2 = _v2 && AudioUnitGetProperty(_v2, kAudioUnitProperty_ParameterInfo, kAudioUnitScope_Global,
                                                            static_cast<AudioUnitElement>(p.address), &info, &size) == noErr;
                next->mins.push_back(v2 ? info.minValue : p.minValue);
                next->maxs.push_back(v2 ? info.maxValue : p.maxValue);
                next->defaults.push_back(next->normalize(i, v2 ? info.defaultValue : p.value));
                next->values[static_cast<size_t>(i)].store(next->normalize(i, valueOf(*next, i)), std::memory_order_relaxed);
                ++i;
            }

            next->touched.reset(new std::atomic<bool>[next->names.size() + 1]);
            for (int k = 0; k < next->count(); ++k) next->touched[static_cast<size_t>(k)] = false;
            return next;
        }

        void useTable(std::unique_ptr<AuParamTable> next)
        {
            // what the unit has not seen yet moves over
            if (auto* old = _table.load(std::memory_order_acquire))
                old->inbox.drain([&](int k, double v) {
                    const auto it = next->byAddress.find(old->addresses[static_cast<size_t>(k)]);
                    if (it == next->byAddress.end()) return;
                    next->values[static_cast<size_t>(it->second)].store(v, std::memory_order_relaxed);
                    next->inbox.set(it->second, v);
                });

            _table.store(next.get(), std::memory_order_release);
            _tables.push_back(std::move(next));
        }

        AUValue valueOf(const AuParamTable& t, int i) const
        {
            const auto n = static_cast<size_t>(i);
            AudioUnitParameterValue v = 0;
            if (_v2 && AudioUnitGetParameter(_v2, static_cast<AudioUnitParameterID>(t.addresses[n]), kAudioUnitScope_Global, 0, &v) == noErr)
                return v;
            return t.params[n].value;
        }

        void refreshValues()
        {
            auto& t = table();
            for (int i = 0; i < t.count(); ++i)
            {
                auto& cached = t.values[static_cast<size_t>(i)];
                double seen = cached.load(std::memory_order_relaxed);
                const double now = t.normalize(i, valueOf(t, i));
                if (!t.inbox.test(i)) cached.compare_exchange_strong(seen, now, std::memory_order_relaxed);
            }
        }

        void allocateBuffers(int maxBlock)
        {
            const int ins = _totalIn, outs = _totalOut;
            _scratch.allocate(ins + outs, maxBlock);
            _inPtrs.resize(static_cast<size_t>(ins));
            _outPtrs.resize(static_cast<size_t>(outs));
            for (int c = 0; c < ins; ++c)  _inPtrs[static_cast<size_t>(c)]  = _scratch.channel(c);
            for (int c = 0; c < outs; ++c) _outPtrs[static_cast<size_t>(c)] = _scratch.channel(ins + c);

            _inFirst.assign(_inChannels.size(), 0);
            for (size_t b = 1; b < _inChannels.size(); ++b) _inFirst[b] = _inFirst[b - 1] + _inChannels[b - 1];

            _outLists.clear();
            for (int ch : _outChannels)
            {
                std::vector<uint8_t> mem(offsetof(AudioBufferList, mBuffers) + sizeof(AudioBuffer) * static_cast<size_t>(std::max(1, ch)), 0);
                reinterpret_cast<AudioBufferList*>(mem.data())->mNumberBuffers = static_cast<UInt32>(ch);
                _outLists.push_back(std::move(mem));
            }

            AuBackend* self = this;
            _pullInput = ^AUAudioUnitStatus(AudioUnitRenderActionFlags*, const AudioTimeStamp*, AUAudioFrameCount frames,
                                            NSInteger bus, AudioBufferList* data) {
                const size_t bytes = sizeof(float) * frames;
                const bool known = bus >= 0 && static_cast<size_t>(bus) < self->_inChannels.size();

                for (UInt32 i = 0; i < data->mNumberBuffers; ++i)
                {
                    float* src = known && static_cast<int>(i) < self->_inChannels[static_cast<size_t>(bus)]
                               ? self->_inPtrs[static_cast<size_t>(self->_inFirst[static_cast<size_t>(bus)] + static_cast<int>(i))]
                               : nullptr;

                    data->mBuffers[i].mDataByteSize = static_cast<UInt32>(bytes);
                    if (!data->mBuffers[i].mData)
                    {
                        if (src) data->mBuffers[i].mData = src;
                        else     return kAudioUnitErr_NoConnection;
                    }
                    else if (src) std::memcpy(data->mBuffers[i].mData, src, bytes);
                    else          std::memset(data->mBuffers[i].mData, 0, bytes);
                }
                return noErr;
            };
        }

        PlatformViewController* withFallback(PlatformViewController* vc)
        {
#if TARGET_OS_OSX
            if (!vc)
            {
                if (@available(macOS 13.0, *))
                {
                    AUGenericViewController* generic = [[AUGenericViewController alloc] init];
                    generic.auAudioUnit = _au;
                    vc = generic;
                }
            }
#endif
            return vc;
        }

        // A v2 bridge (sforzando) answers a second request with nil, so the first one is kept for good
        void withViewController(std::function<void(PlatformViewController*)> use)
        {
            if (_viewControllerKept) { use(_viewControllerKept); return; }

            auto alive = _alive;
            [_au requestViewControllerWithCompletionHandler:^(AUViewControllerBase* vc) {
                auto keep = [this, alive, vc, use] {
                    if (!*alive) return;
                    if (!_viewControllerKept) _viewControllerKept = withFallback(vc);
                    use(_viewControllerKept);
                };
                if (pthread_main_np()) keep();
                else                   UiThread::post(keep);
            }];
        }

        void embedInto(PlatformViewController* vc)
        {
            if (!vc || !_embedParent) { detachOnUi(); return; }

            _embedded = vc;
            PlatformView* view = vc.view;
            view.frame = _embedParent.bounds;
#if TARGET_OS_OSX
            view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
#else
            view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
#endif
            [_embedParent addSubview:view];
        }

        void detachOnUi()
        {
            ++_embedGeneration;
            _attached.store(false, std::memory_order_release);
            if (_embedded) [_embedded.view removeFromSuperview];
            _embedded    = nil;
            _embedParent = nil;
        }

#if TARGET_OS_OSX
        bool openEditorOnUi(void* owner)
        {
            if (_window)
            {
                if (!_editorOpen.exchange(true, std::memory_order_acq_rel)) _window->setOwner(owner);
                _window->show();
                return true;
            }
            if (!_hasEditor) return false;

            auto alive = _alive;
            EditorWindow::Callbacks cb;
            cb.closeRequested = [this, alive] {
                _editorOpen.store(false, std::memory_order_release);
                if (_host) _host->events.raise(OWNPLUGIN_EVENT_EDITOR_CLOSED);
                UiThread::post([this, alive] { if (*alive) closeEditorOnUi(); });
            };

            _window = EditorWindow::create(_meta.name, 400, 300, true, owner, std::move(cb));
            if (!_window) return false;
            _editorOpen.store(true, std::memory_order_release);

            const uint64_t generation = ++_editorGeneration;
            withViewController([this, generation](PlatformViewController* vc) {
                if (generation == _editorGeneration) embedView(vc);
            });
            return true;
        }

        void embedView(NSViewController* vc)
        {
            if (!_window) return;
            if (!vc) { closeEditorOnUi(); return; }

            _viewController = vc;
            NSView* view = vc.view;

            NSSize size = vc.preferredContentSize;
            if (size.width < 1 || size.height < 1) size = view.frame.size;
            if (size.width < 1 || size.height < 1) size = view.fittingSize;
            if (size.width < 1 || size.height < 1) size = NSMakeSize(400, 300);

            // window first: sized after addSubview, the autoresizing view would grow by the difference
            _window->setContentSize(static_cast<int>(size.width), static_cast<int>(size.height));

            NSView* content = (__bridge NSView*)_window->parentHandle();
            view.frame = NSMakeRect(0, 0, size.width, size.height);
            view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            [content addSubview:view];

            _window->show();
        }

        // Closed means hidden: a v2 unit's view lets go of the unit when it leaves its window, and
        // Apple's own ones take the process down when they are shown again after that.
        void closeEditorOnUi()
        {
            if (!_window || !_viewController) { destroyEditorOnUi(); return; }
            _editorOpen.store(false, std::memory_order_release);
            _window->hide();
        }

        void destroyEditorOnUi()
        {
            ++_editorGeneration;
            _editorOpen.store(false, std::memory_order_release);
            if (_window) _window->prepareForViewRemoval();
            if (_viewController) [_viewController.view removeFromSuperview];
            _viewController = nil;
            _window.reset();
        }
#else
        void closeEditorOnUi() {}
        void destroyEditorOnUi() {}
#endif

        BackendHost* const _host;

        AUAudioUnit* _au = nil;
        std::string  _identifier;
        PluginMeta   _meta;
        uint32_t     _type      = 0;
        bool         _hasEditor = false;
        std::atomic<int> _latency { 0 };

        std::vector<int> _inChannels, _outChannels, _inFirst;
        std::atomic<int> _totalIn { 0 }, _totalOut { 0 };

        AudioUnit                                  _v2 = nullptr;
        std::vector<std::unique_ptr<AuParamTable>> _tables;
        std::atomic<AuParamTable*>                 _table { nullptr };

        OwnVst3AuObserver*       _observer   = nil;
        NSArray<NSString*>*      _observedKeys = nil;
        AUParameterTree*         _tree       = nil;
        AUParameterObserverToken _paramToken = nullptr;
        AUEventListenerRef       _listener   = nullptr;

        bool                       _allocated = false;
        int                        _maxBlock  = 0;
        int64_t                    _renderPos = 0;
        HostTime                   _time;
        std::atomic<uint32_t>      _started { 0 }, _finished { 0 };
        MidiOutBuffer*             _midiOut    = nullptr;
        int                        _midiFrames = 0;
        AURenderBlock              _renderBlock   = nil;
        AUScheduleParameterBlock   _scheduleParam = nil;
        AUScheduleMIDIEventBlock   _scheduleMidi  = nil;
        AURenderPullInputBlock     _pullInput     = nil;
        ChannelBuffers             _scratch;
        std::vector<float*>        _inPtrs, _outPtrs;
        std::vector<std::vector<uint8_t>> _outLists;

#if TARGET_OS_OSX
        std::unique_ptr<EditorWindow>      _window;
        NSViewController*                  _viewController = nil;
#endif
        std::atomic<bool>                  _editorOpen { false };
        uint64_t                           _editorGeneration = 0;

        PlatformViewController*            _viewControllerKept = nil;
        PlatformViewController*            _embedded    = nil;
        PlatformView*                      _embedParent = nil;
        std::atomic<bool>                  _attached { false };
        uint64_t                           _embedGeneration = 0;
        std::shared_ptr<std::atomic<bool>> _alive = std::make_shared<std::atomic<bool>>(true);
    };
}

std::unique_ptr<IPluginBackend> ownvst3_createAuBackend(const std::string& identifier, int subIndex, BackendHost* host)
{
    return AuBackend::load(identifier, subIndex, host);
}
