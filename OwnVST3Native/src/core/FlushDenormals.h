#pragma once

#include <cstdint>

#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
    #define OWNVST3_FTZ_SSE 1
    #include <xmmintrin.h>
#elif defined(_M_ARM64)
    #define OWNVST3_FTZ_MSVC_ARM64 1
    #include <intrin.h>
#elif defined(__aarch64__)
    #define OWNVST3_FTZ_ARM64 1
#endif

// Flush-to-zero while a plugin renders: a decaying reverb tail in denormals can cost a hundredfold.
// Restores what the caller had, also when the plugin left its own mode behind.
class FlushDenormals
{
public:
    FlushDenormals() noexcept : _saved(read()) { write(_saved | kFlush); }
    ~FlushDenormals() { write(_saved); }

    FlushDenormals(const FlushDenormals&) = delete;
    FlushDenormals& operator=(const FlushDenormals&) = delete;

private:
#if defined(OWNVST3_FTZ_SSE)
    using Reg = unsigned int;
    static constexpr Reg kFlush = 0x8040;       // FTZ | DAZ
    static Reg  read() noexcept       { return _mm_getcsr(); }
    static void write(Reg v) noexcept { _mm_setcsr(v); }
#elif defined(OWNVST3_FTZ_MSVC_ARM64)
    using Reg = __int64;
    static constexpr Reg kFlush = 1 << 24;      // FPCR.FZ
    static constexpr int kFpcr  = 0x5A20;       // ARM64_FPCR without all of windows.h
    static Reg  read() noexcept       { return _ReadStatusReg(kFpcr); }
    static void write(Reg v) noexcept { _WriteStatusReg(kFpcr, v); }
#elif defined(OWNVST3_FTZ_ARM64)
    using Reg = uint64_t;
    static constexpr Reg kFlush = 1u << 24;
    static Reg  read() noexcept       { Reg v; __asm__ volatile("mrs %0, fpcr" : "=r"(v)); return v; }
    static void write(Reg v) noexcept { __asm__ volatile("msr fpcr, %0" : : "r"(v)); }
#else
    using Reg = int;
    static constexpr Reg kFlush = 0;
    static Reg  read() noexcept { return 0; }
    static void write(Reg) noexcept {}
#endif

    const Reg _saved;
};
