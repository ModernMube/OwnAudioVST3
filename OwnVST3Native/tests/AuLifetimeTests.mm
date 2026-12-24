// Apple's own units through the C API: does an unloaded one really go, and does a preset change arrive.
// Everything on the main thread, which is the plugins' UI thread. Exit code = failures.

#include "ownvst3_exports.h"

#import <AudioToolbox/AudioToolbox.h>
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

#include <cmath>
#include <cstdio>
#include <vector>

namespace
{
    constexpr const char* kReverb = "AudioUnit:Effects/aufx,mrev,appl";

    int s_failures = 0;

    void check(bool ok, const char* what)
    {
        std::printf("%s %s\n", ok ? "ok    " : "FAILED", what);
        if (!ok) ++s_failures;
    }

    // Every bridge the library makes, held weakly. The init is hooked with plain pointers, ARC stays out of it
    NSHashTable<AUAudioUnitV2Bridge*>* s_bridges;
    using InitFn = void* (*)(void*, SEL, AudioComponentDescription, AudioComponentInstantiationOptions, void*);
    InitFn s_init;

    void* hookedInit(void* self, SEL cmd, AudioComponentDescription desc, AudioComponentInstantiationOptions options, void* error)
    {
        void* made = s_init(self, cmd, desc, options, error);
        if (made) [s_bridges addObject:(__bridge AUAudioUnitV2Bridge*)made];
        return made;
    }

    void watchBridges()
    {
        s_bridges = [NSHashTable weakObjectsHashTable];
        Method init = class_getInstanceMethod([AUAudioUnitV2Bridge class], @selector(initWithComponentDescription:options:error:));
        s_init = reinterpret_cast<InitFn>(method_getImplementation(init));
        method_setImplementation(init, reinterpret_cast<IMP>(hookedInit));
    }

    void pump(double seconds)
    {
        @autoreleasepool { CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, false); }
    }

    VST3PluginHandle load(const char* id)
    {
        VST3PluginHandle p = VST3Plugin_Create();
        check(VST3Plugin_LoadPlugin(p, id) && VST3Plugin_Initialize(p, 48000, 512), id);
        return p;
    }

    std::vector<double> values(VST3PluginHandle p)
    {
        std::vector<double> v;
        for (int i = 0; i < VST3Plugin_GetParameterCount(p); ++i) v.push_back(VST3Plugin_GetParameter(p, i));
        return v;
    }

    bool parametersChanged(VST3PluginHandle p)
    {
        HostEventC e[64];
        bool seen = false;
        while (const int n = OwnPlugin_PollEvents(p, e, 64))
            for (int i = 0; i < n; ++i) seen |= e[i].type == OWNPLUGIN_EVENT_PARAMS_CHANGED;
        return seen;
    }

    void unloadedUnitsAreFreed()
    {
        for (const char* id : { "AudioUnit:Effects/aufx,nbeq,appl", "AudioUnit:Effects/aufx,dely,appl", kReverb })
            for (int i = 0; i < 5; ++i)
                @autoreleasepool
                {
                    VST3PluginHandle p = load(id);
                    pump(0.01);
                    check(s_bridges.allObjects.count > 0, "the bridge is seen");
                    VST3Plugin_Destroy(p);
                }

        for (int i = 0; i < 40; ++i)
        {
            pump(0.05);
            @autoreleasepool { if (s_bridges.allObjects.count == 0) break; }
        }
        @autoreleasepool
        {
            std::printf("%lu left\n", static_cast<unsigned long>(s_bridges.allObjects.count));
            check(s_bridges.allObjects.count == 0, "nothing of an unloaded unit stays");
        }
    }

    // Unloaded while the system still reads its parameters: let go of too early, a unit hangs the process
    // within a few thousand rounds. That shows as the test's timeout
    void unloadingAtOnceDoesNotHang()
    {
        const char* units[] = { "AudioUnit:Effects/aufx,lmtr,appl", "AudioUnit:Effects/aufx,dcmp,appl", "AudioUnit:Effects/aufx,mcmp,appl",
                                "AudioUnit:Effects/aufx,nbeq,appl", "AudioUnit:Effects/aufx,dely,appl", kReverb };
        const CFAbsoluteTime until = CFAbsoluteTimeGetCurrent() + 8.0;
        int rounds = 0, loaded = 0;

        for (; CFAbsoluteTimeGetCurrent() < until; ++rounds)
        {
            VST3PluginHandle p = VST3Plugin_Create();
            @autoreleasepool { loaded += VST3Plugin_LoadPlugin(p, units[rounds % 6]) && VST3Plugin_Initialize(p, 48000, 4096); }
            @autoreleasepool { VST3Plugin_Destroy(p); }
            pump(0);
        }
        std::printf("%d rounds\n", rounds);
        check(loaded == rounds, "every round loaded");
    }

    void presetsArrive()
    {
        VST3PluginHandle p = load(kReverb);
        pump(0.3);
        parametersChanged(p);
        const auto before = values(p);

        uint8_t* state = nullptr;
        int      size  = 0;
        check(VST3Plugin_GetState(p, &state, &size), "GetState");

        // what the plugin's own preset menu does, the host is not asked
        @autoreleasepool
        {
            AUAudioUnitV2Bridge* bridge = s_bridges.allObjects.lastObject;
            AUAudioUnitPreset*   other  = bridge.factoryPresets.lastObject;
            AUPreset preset { static_cast<SInt32>(other.number), (__bridge CFStringRef)other.name };
            check(AudioUnitSetProperty(bridge.audioUnit, kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0,
                                       &preset, sizeof(preset)) == noErr, "preset set in the plugin");
        }
        pump(0.3);
        check(parametersChanged(p), "a preset of the plugin's own is announced");
        check(values(p) != before, "and its values are seen");

        check(VST3Plugin_SetState(p, state, size), "SetState");
        VST3Plugin_FreeStateData(state);
        pump(0.3);
        check(parametersChanged(p), "a loaded state is announced");

        const auto after = values(p);
        bool same = after.size() == before.size();
        for (size_t i = 0; same && i < after.size(); ++i) same = std::abs(after[i] - before[i]) < 1e-4;
        check(same, "and brings the old values back");
        VST3Plugin_Destroy(p);
    }
}

int main()
{
    @autoreleasepool { watchBridges(); }
    presetsArrive();
    unloadingAtOnceDoesNotHang();
    unloadedUnitsAreFreed();
    std::printf("%d failures\n", s_failures);
    return s_failures;
}
