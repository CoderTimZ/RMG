# CORE-MATH (part of it)

Correctly rounded binary64 math functions from [CORE-MATH](https://core-math.gitlabpages.inria.fr/)
(<https://gitlab.inria.fr/core-math/core-math>, commit e2e6db2d8dcbef1d586b0c7f10935822d0958d3e), under the MIT
license in `LICENSE`. Each function returns the exact result rounded to the nearest double, so it gives the same
result on every CPU, operating system and C library. RMG's Lua build uses them for the `^` operator
(`../lua-config/LuaConfig.h`) and the Game Mods for their `math` library, since netplay needs every machine to compute
the same values.

- `log`, `log2`, `log10`, `exp`, `sin`, `cos`, `tan`, `asin`, `acos`, `atan2`, `pow`: CORE-MATH's
  `src/binary64/<name>/` (the function and the headers it includes), unchanged.
- `fma/fma.c`: musl's `src/math/fma.c` (musl's MIT license in `fma/COPYRIGHT`), renamed `core_math_fma`. CORE-MATH
  needs an exact fused multiply-add; `core_math_config.h`, included before each source, points its `__builtin_fma` at
  this one, so the results don't depend on whether the CPU has FMA instructions or on the C library's `fma()`.
- `roundeven.c`: C23's `roundeven()` (exact, by the double's bits), as `core_math_roundeven`, which
  `core_math_config.h` points CORE-MATH's `__builtin_roundeven` at: on a CPU without SSE4.1, GCC calls the C
  library's `roundeven()` for it, which not every C library has yet (MinGW's doesn't).
- `core_math.h`: declarations for C and C++.
