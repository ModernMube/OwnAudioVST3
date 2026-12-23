#pragma once

#include "MpscQueue.h"
#include "../../include/ownvst3_exports.h"

#include <atomic>
#include <cstdint>
#include <mutex>

// What the plugin wants the host to know, polled through OwnPlugin_PollEvents.
// State-like events are flags and cannot get lost; edits and gestures are queued in order.
class HostEvents
{
public:
    void raise(int type) noexcept { _flags.fetch_or(1u << type, std::memory_order_release); }

    // nobody polling means nobody listening: no stale edits pile up
    void edit(int type, int paramIndex, double value) noexcept
    {
        if (_listening.load(std::memory_order_relaxed)) _queue.tryEnqueue(HostEventC { type, paramIndex, value });
    }

    int poll(HostEventC* out, int max, int latency)
    {
        _listening.store(true, std::memory_order_relaxed);
        if (!out || max <= 0) return 0;

        std::lock_guard<std::mutex> lock(_consumer);

        int n = 0;
        while (n < max && _queue.tryDequeue(out[n])) ++n;

        for (int type = 0; type < 32 && n < max; ++type)
        {
            const uint32_t bit = 1u << type;
            if ((_flags.load(std::memory_order_relaxed) & bit) && (_flags.fetch_and(~bit, std::memory_order_acq_rel) & bit))
                out[n++] = HostEventC { type, -1, type == OWNPLUGIN_EVENT_LATENCY_CHANGED ? static_cast<double>(latency) : 0.0 };
        }
        return n;
    }

private:
    std::atomic<uint32_t>      _flags     { 0 };
    std::atomic<bool>          _listening { false };
    MpscQueue<HostEventC, 512> _queue;
    std::mutex                 _consumer;
};
