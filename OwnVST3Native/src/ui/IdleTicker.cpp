#include "IdleTicker.h"
#include "UiThread.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <vector>

namespace
{
    constexpr int kIntervalMs = 30;

    struct Slot
    {
        IdleTicker::Id        id;
        std::function<void()> fn;
        bool                  alive = true;
    };

    std::mutex                         s_mutex;
    std::vector<std::shared_ptr<Slot>> s_slots;
    IdleTicker::Id                     s_nextId = 1;
    UiThread::TimerId                  s_timer  = 0;
}

namespace IdleTicker
{
    Id add(std::function<void()> fn)
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        auto slot = std::make_shared<Slot>();
        slot->id = s_nextId++;
        slot->fn = std::move(fn);
        s_slots.push_back(slot);

        if (!s_timer) s_timer = UiThread::startTimer(kIntervalMs, [] { tick(); });
        return slot->id;
    }

    void remove(Id id)
    {
        UiThread::TimerId idle = 0;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            auto it = std::find_if(s_slots.begin(), s_slots.end(), [id](const auto& s) { return s->id == id; });
            if (it == s_slots.end()) return;

            (*it)->alive = false;
            s_slots.erase(it);
            if (s_slots.empty()) { idle = s_timer; s_timer = 0; }
        }
        if (idle) UiThread::stopTimer(idle);
    }

    // a callback may unload plugins, its own included, hence the copy and the alive check
    void tick()
    {
        std::vector<std::shared_ptr<Slot>> now;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            now = s_slots;
        }
        for (auto& s : now)
        {
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                if (!s->alive) continue;
            }
            s->fn();
        }
    }
}
