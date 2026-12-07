/*
 * RMG-GameMods - the scripts' random numbers: Xoshiro256++, seeded through SplitMix64, as its authors recommend
 * (https://prng.di.unimi.it/). Only integer arithmetic, so every machine gets the same numbers from the same seed.
 *
 * The game has one seed (the netplay host's, for everyone). Each script module gets a stream of its own, seeded from
 * the game's seed and its name (Stream), so turning one feature on or off doesn't change any other feature's numbers.
 */
#ifndef RMG_GAMEMODS_RANDOM_HPP
#define RMG_GAMEMODS_RANDOM_HPP

#include <cmath>
#include <cstdint>
#include <string>

#include "core_math.h"

namespace Random
{
inline uint64_t SplitMix64(uint64_t& state)
{
    uint64_t z = (state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

// FNV-1a: a name as a number (the same on every machine)
inline uint64_t HashName(const std::string& name)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (unsigned char c : name)
        h = (h ^ c) * 0x100000001B3ull;
    return h;
}

struct Xoshiro256pp
{
    uint64_t s[4];

    static uint64_t rotl(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }

    // The state SplitMix64 makes from a seed (never all zeros, which would only give zeros)
    void Seed(uint64_t seed)
    {
        uint64_t state = seed;
        for (uint64_t& e : s)
            e = SplitMix64(state);
    }

    uint64_t Next()
    {
        uint64_t result = rotl(s[0] + s[3], 23) + s[0];
        uint64_t t = s[1] << 17;
        s[2] ^= s[0];
        s[3] ^= s[1];
        s[1] ^= s[2];
        s[0] ^= s[3];
        s[2] ^= t;
        s[3] = rotl(s[3], 45);
        return result;
    }

    // An integer from 0 to n - 1, every one equally likely (n > 0): numbers past the last whole multiple of n are
    // drawn again rather than folded in, which would make the low ones likelier
    uint64_t Below(uint64_t n)
    {
        uint64_t limit = (0 - n) % n; // (2^64 mod n: the numbers under it are the ones past the last whole multiple)
        while (true)
        {
            uint64_t x = Next();
            if (x >= limit)
                return x % n;
        }
    }

    // lo..hi, every one equally likely (lo <= hi)
    int64_t Range(int64_t lo, int64_t hi)
    {
        uint64_t span = static_cast<uint64_t>(hi) - static_cast<uint64_t>(lo);
        if (span == UINT64_MAX)
            return static_cast<int64_t>(Next());
        return static_cast<int64_t>(static_cast<uint64_t>(lo) + Below(span + 1));
    }

    // [0, 1), in steps of 2^-53 (the top 53 bits: exact)
    double Float() { return static_cast<double>(Next() >> 11) * 0x1p-53; }

    // A normal distribution's number (mean 0, standard deviation 1), by Box-Muller with CORE-MATH's log and cos (the
    // same on every machine): one number per call, from two uniform ones
    double Normal()
    {
        double u = 1.0 - Float(); // (0, 1]: log(0) is out
        double v = Float();
        return std::sqrt(-2.0 * cr_log(u)) * cr_cos(2.0 * 3.141592653589793 * v);
    }
};

// A module's stream: from the game's seed and the module's name
inline Xoshiro256pp Stream(uint64_t gameSeed, const std::string& module)
{
    Xoshiro256pp r;
    r.Seed(gameSeed ^ HashName(module));
    return r;
}
} // namespace Random

#endif
