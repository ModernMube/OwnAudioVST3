// Everything at once through the C API: audio, parameters, MIDI, state, restarts, re-initialising, unloading.
// usage: ownvst3_stress <hostprobe.vst3> [seconds]. Meant for the sanitizer builds, see README.

#include "ownvst3_exports.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#endif

namespace
{
    constexpr int kMaxBlock = 512;

    // see the P_ list in HostProbe.cpp
    enum { P_Latency = 1, P_Rename = 3, P_Edit = 4, P_FirstPlain = 16, P_Count = 3000 };

    std::atomic<bool> s_stop { false };
    std::atomic<int>  s_failures { 0 };

    void check(bool ok, const char* what)
    {
        if (!ok && s_failures++ < 10) std::printf("FAILED %s\n", what);
    }

    void audio(VST3PluginHandle p, std::atomic<int>& wet)
    {
        std::vector<float> mem(4 * kMaxBlock, 0.25f);
        float* in[2]  = { mem.data(), mem.data() + kMaxBlock };
        float* out[2] = { mem.data() + 2 * kMaxBlock, mem.data() + 3 * kMaxBlock };
        MidiEventC midi[64];

        for (int i = 0; !s_stop; ++i)
        {
            AudioBufferC b { in, out, 2, 1 + (i * 37) % kMaxBlock };
            if (VST3Plugin_ProcessAudio(p, &b)) ++wet;
            for (int s = 0; s < b.numSamples; ++s) check(std::isfinite(out[0][s]) && std::isfinite(out[1][s]), "finite output");
            OwnPlugin_ReadMidiOutput(p, midi, 64);
            if (i % 16 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    }

    void run(const char* path, int seconds)
    {
        VST3PluginHandle p = VST3Plugin_Create();
        check(VST3Plugin_LoadPlugin(p, path) && VST3Plugin_Initialize(p, 48000, kMaxBlock), "load");
        if (s_failures) return;

        std::atomic<int> wet { 0 };
        std::vector<std::thread> threads;
        auto loop = [&](int pauseUs, std::function<void(int)> fn) {
            threads.emplace_back([pauseUs, fn] {
                for (int i = 0; !s_stop; ++i)
                {
                    fn(i);
                    if (pauseUs) std::this_thread::sleep_for(std::chrono::microseconds(pauseUs));
                }
            });
        };

        threads.emplace_back([&] { audio(p, wet); });
        loop(5, [p](int i) { VST3Plugin_SetParameter(p, P_FirstPlain + i % (P_Count - P_FirstPlain), (i % 100) / 100.0); });
        loop(50, [p](int i) {
            const MidiEventC e { static_cast<uint8_t>(i & 1 ? 0x90 : 0x80), 60, 100, 0, i % 64 };
            VST3Plugin_ProcessMidi(p, &e, 1);
            OwnPlugin_SetParameterAt(p, 0, 1.0, i % 64);
            VST3Plugin_SetTempo(p, 60 + i % 120);
            VST3Plugin_SetBypass(p, (i / 100) & 1);
        });
        loop(20000, [p](int i) {
            VST3Plugin_SetParameter(p, P_Latency, (i % 8) / 16.0);
            VST3Plugin_SetParameter(p, P_Rename, i & 1);
            VST3Plugin_SetParameter(p, P_Edit, (i % 10) / 10.0);
        });
        loop(1000, [p](int) {
            HostEventC e[32];
            OwnPlugin_PollEvents(p, e, 32);
            VST3ParameterC info {};
            VST3Plugin_GetParameterAt(p, 6, &info);
            VST3Plugin_GetLatencySamples(p);
        });
        loop(7000, [p](int) {
            uint8_t* data = nullptr;
            int      size = 0;
            check(VST3Plugin_GetState(p, &data, &size), "GetState");
            check(VST3Plugin_SetState(p, data, size), "SetState");
            VST3Plugin_FreeStateData(data);
        });
        loop(30000, [p](int i) { check(VST3Plugin_Initialize(p, i & 1 ? 48000 : 44100, kMaxBlock), "Initialize"); });
        loop(0, [path](int) {
            VST3PluginHandle other = VST3Plugin_Create();
            check(VST3Plugin_LoadPlugin(other, path) && VST3Plugin_Initialize(other, 48000, 64), "second instance");
            VST3Plugin_Destroy(other);
        });

        std::this_thread::sleep_for(std::chrono::seconds(seconds));
        s_stop = true;
        for (auto& t : threads) t.join();

        check(wet > 0, "any block processed");
        std::printf("%d blocks, %d failures\n", wet.load(), s_failures.load());
        VST3Plugin_Destroy(p);
    }
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: ownvst3_stress <hostprobe.vst3> [seconds]\n"); return 2; }

    std::atomic<bool> done { false };
    std::thread worker([&] { run(argv[1], argc > 2 ? std::atoi(argv[2]) : 5); done = true; });

    // the main thread is the plugin's UI thread on macOS
    while (!done)
    {
#if defined(__APPLE__)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
#endif
    }
    worker.join();
    return s_failures ? 1 : 0;
}
