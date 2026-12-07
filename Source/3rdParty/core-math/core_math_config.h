/* Included before each of CORE-MATH's sources (3rdParty/CMakeLists.txt): their __builtin_fma is musl's exact
 * software fma (fma/fma.c), so the results don't depend on whether the CPU has FMA instructions or on the C library's
 * fma(), and their __builtin_roundeven is roundeven.c's (GCC calls the C library's roundeven() for it on CPUs without
 * SSE4.1, and some C libraries don't have C23's roundeven() yet). */
#ifndef CORE_MATH_CONFIG_H
#define CORE_MATH_CONFIG_H
double core_math_fma(double x, double y, double z);
#define __builtin_fma core_math_fma
double core_math_roundeven(double x);
#define __builtin_roundeven core_math_roundeven
#endif
