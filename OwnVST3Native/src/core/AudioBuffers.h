#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

// Planar float channels on 64 byte boundaries whatever the block size, SIMD plugins count on it
class ChannelBuffers
{
public:
    void allocate(int channels, int frames)
    {
        _stride = (static_cast<size_t>(frames) + 15) & ~size_t(15);
        _mem.assign(static_cast<size_t>(channels) * _stride + 16, 0.0f);

        const auto raw = reinterpret_cast<uintptr_t>(_mem.data());
        _first = _mem.data() + (((raw + 63) & ~uintptr_t(63)) - raw) / sizeof(float);
    }

    float* channel(int c) noexcept { return _first + static_cast<size_t>(c) * _stride; }

private:
    std::vector<float> _mem;
    float*             _first  = nullptr;
    size_t             _stride = 0;
};

namespace audio
{
    inline bool isSilent(const float* x, int frames) noexcept
    {
        // in lumps, so it vectorises and a playing track still leaves right away
        for (int i = 0; i < frames;)
        {
            uint32_t any = 0;
            for (const int end = i + 64 < frames ? i + 64 : frames; i < end; ++i)
            {
                uint32_t bits;
                std::memcpy(&bits, x + i, sizeof(bits));
                any |= bits & 0x7fffffffu;
            }
            if (any) return false;
        }
        return true;
    }

    // exponent bits all set: NaN or infinity. integer math, so it vectorises
    inline bool allFinite(const float* x, int frames) noexcept
    {
        uint32_t bad = 0;
        for (int i = 0; i < frames; ++i)
        {
            uint32_t bits;
            std::memcpy(&bits, x + i, sizeof(bits));
            bad |= static_cast<uint32_t>((bits & 0x7f800000u) == 0x7f800000u);
        }
        return bad == 0;
    }
}
