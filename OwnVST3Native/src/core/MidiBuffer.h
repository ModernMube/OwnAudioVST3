#pragma once

#include "../../include/ownvst3_exports.h"

#include <algorithm>

// What the plugin played during the last block. Audio thread only.
struct MidiOutBuffer
{
    static constexpr int kCapacity = 1024;

    MidiEventC events[kCapacity];
    int        count = 0;
    int        taken = 0;

    void clear() noexcept { count = taken = 0; }

    void add(const MidiEventC& e) noexcept { if (count < kCapacity) events[count++] = e; }

    int read(MidiEventC* out, int max) noexcept
    {
        const int n = std::min(max, count - taken);
        if (!out || n <= 0) return 0;
        std::copy_n(events + taken, n, out);
        taken += n;
        return n;
    }
};

// Stable, in place, and a plain walk over the usual already sorted block
template <typename T>
void sortBySampleOffset(T* events, int count) noexcept
{
    for (int i = 1; i < count; ++i)
    {
        if (events[i - 1].sampleOffset <= events[i].sampleOffset) continue;

        const T e = events[i];
        int j = i;
        for (; j > 0 && events[j - 1].sampleOffset > e.sampleOffset; --j) events[j] = events[j - 1];
        events[j] = e;
    }
}
