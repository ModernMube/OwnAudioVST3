#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

// One "changed" bit per parameter. mark() from any thread, drain() takes every bit exactly once.
class DirtyBits
{
public:
    explicit DirtyBits(int count)
        : _count(count), _words((static_cast<size_t>(count) + 63) / 64),
          _bits(new std::atomic<uint64_t>[_words == 0 ? 1 : _words])
    {
        for (size_t w = 0; w < _words; ++w) _bits[w].store(0, std::memory_order_relaxed);
    }

    int count() const noexcept { return _count; }

    void mark(int index) noexcept
    {
        _bits[static_cast<size_t>(index) >> 6].fetch_or(uint64_t(1) << (index & 63), std::memory_order_release);
        _any.exchange(true, std::memory_order_acq_rel);     // rmw on purpose: a plain store would hide another thread's bit
    }

    bool any() const noexcept { return _any.load(std::memory_order_acquire); }
    bool test(int index) const noexcept
    {
        return (_bits[static_cast<size_t>(index) >> 6].load(std::memory_order_acquire) >> (index & 63)) & 1;
    }

    template <typename Fn>
    void drain(Fn&& fn)
    {
        if (!any() || !_any.exchange(false, std::memory_order_acq_rel)) return;

        for (size_t w = 0; w < _words; ++w)
        {
            if (_bits[w].load(std::memory_order_relaxed) == 0) continue;

            uint64_t bits = _bits[w].exchange(0, std::memory_order_acquire);
            for (int i = static_cast<int>(w * 64); bits != 0; ++i, bits >>= 1)
                if (bits & 1) fn(i);
        }
    }

    void clear() noexcept { drain([](int) {}); }

private:
    int    _count;
    size_t _words;
    std::unique_ptr<std::atomic<uint64_t>[]> _bits;
    std::atomic<bool> _any { false };
};

// Parameter changes on their way to the processor. The last value wins and nothing overflows,
// however many change while the engine stands still.
class ParamInbox
{
public:
    explicit ParamInbox(int count) : _dirty(count), _values(new std::atomic<double>[count > 0 ? static_cast<size_t>(count) : 1]) {}

    void set(int index, double value) noexcept
    {
        _values[static_cast<size_t>(index)].store(value, std::memory_order_relaxed);
        _dirty.mark(index);
    }

    int  count() const noexcept          { return _dirty.count(); }
    bool test(int index) const noexcept   { return _dirty.test(index); }
    bool pending() const noexcept { return _dirty.any(); }
    void clear() noexcept         { _dirty.clear(); }

    // fn(index, value)
    template <typename Fn>
    void drain(Fn&& fn)
    {
        _dirty.drain([&](int i) { fn(i, _values[static_cast<size_t>(i)].load(std::memory_order_relaxed)); });
    }

private:
    DirtyBits _dirty;
    std::unique_ptr<std::atomic<double>[]> _values;
};
