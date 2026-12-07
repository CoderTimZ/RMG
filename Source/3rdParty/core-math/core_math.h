/* CORE-MATH's correctly rounded binary64 functions (each the exact result rounded to the nearest double, in the
 * round-to-nearest mode), so they give the same results on every machine. See README.md. */
#ifndef CORE_MATH_H
#define CORE_MATH_H
#ifdef __cplusplus
extern "C" {
#endif
double cr_log(double x);
double cr_log2(double x);
double cr_log10(double x);
double cr_exp(double x);
double cr_sin(double x);
double cr_cos(double x);
double cr_tan(double x);
double cr_asin(double x);
double cr_acos(double x);
double cr_atan2(double y, double x);
double cr_pow(double x, double y);
double core_math_fma(double x, double y, double z);
double core_math_roundeven(double x);
#ifdef __cplusplus
}
#endif
#endif
