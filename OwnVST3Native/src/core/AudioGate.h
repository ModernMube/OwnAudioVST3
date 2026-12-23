#pragma once

#include <atomic>
#include <chrono>
#include <thread>

// Keeps short calls (the audio callback, mostly) out while something is rebuilt. enter() never waits.
// park() nests and takes no lock: the parked side may hand work to the UI thread, which may park too.
class AudioGate
{
public:
    // seq_cst on both sides, "I am in" and "you are out" must not pass each other
    bool enter() noexcept
    {
        _inside.fetch_add(1, std::memory_order_seq_cst);
        if (_parked.load(std::memory_order_seq_cst) == 0) return true;
        leave();
        return false;
    }

    void leave() noexcept { _inside.fetch_sub(1, std::memory_order_release); }

    void park() noexcept
    {
        _parked.fetch_add(1, std::memory_order_seq_cst);
        for (int spins = 0; _inside.load(std::memory_order_seq_cst) != 0; ++spins)
        {
            if (spins < 64) std::this_thread::yield();
            else            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    }

    void unpark() noexcept { _parked.fetch_sub(1, std::memory_order_seq_cst); }

    class Pass
    {
    public:
        explicit Pass(AudioGate& gate) noexcept : _gate(gate), _in(gate.enter()) {}
        ~Pass() { if (_in) _gate.leave(); }
        explicit operator bool() const noexcept { return _in; }

        Pass(const Pass&) = delete;
        Pass& operator=(const Pass&) = delete;

    private:
        AudioGate& _gate;
        const bool _in;
    };

    class Parked
    {
    public:
        explicit Parked(AudioGate& gate) noexcept : _gate(gate) { _gate.park(); }
        ~Parked() { _gate.unpark(); }

        Parked(const Parked&) = delete;
        Parked& operator=(const Parked&) = delete;

    private:
        AudioGate& _gate;
    };

private:
    std::atomic<int> _inside { 0 };
    std::atomic<int> _parked { 0 };
};
