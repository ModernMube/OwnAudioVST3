#pragma once

#include <cstdint>
#include <functional>

// One UI-thread timer for every loaded plugin, instead of one each. Stops with the last of them.
namespace IdleTicker
{
    using Id = uint64_t;

    Id   add(std::function<void()> fn);
    void remove(Id id);

    // for hosts whose UI loop never runs (a console app on macOS): call it from wherever
    void tick();
}
