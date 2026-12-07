/* roundeven() (C23: x rounded to the nearest integer, ties to the even one, whatever the rounding mode) for
 * CORE-MATH, as core_math_roundeven (see core_math_config.h): not every C library has it yet. Exact, with integer
 * arithmetic on the double's bits. Part of RMG, not of CORE-MATH. */
#include <stdint.h>
#include <string.h>

double core_math_roundeven(double x)
{
    uint64_t u;
    memcpy(&u, &x, sizeof(u));
    int e = (int)((u >> 52) & 0x7FF);
    uint64_t sign = u & 0x8000000000000000ull;
    if (e >= 0x3FF + 52) /* an integer already (or infinity, or NaN) */
        return x;
    if (e < 0x3FE) /* |x| < 0.5 */
        u = sign;
    else if (e == 0x3FE) /* 0.5 <= |x| < 1: 0.5 goes to 0 (even), the others to 1 */
        u = sign | ((u & 0x000FFFFFFFFFFFFFull) != 0 ? 0x3FF0000000000000ull : 0);
    else
    {
        int fraction = 0x3FF + 52 - e; /* the mantissa's bits below the units, 1..52 */
        uint64_t one = 1ull << fraction, half = one >> 1, below = u & (one - 1);
        u &= ~(one - 1);
        if (below > half || (below == half && (u & one) != 0))
            u += one; /* (a carry into the exponent is the next power of 2, as it should be) */
    }
    memcpy(&x, &u, sizeof(x));
    return x;
}
