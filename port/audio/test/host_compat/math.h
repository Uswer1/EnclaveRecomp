/* host_compat/math.h -- math declarations for the freestanding host build
 * (all of these are exported by ucrtbase.dll; the host test links ucrt.lib). */
#ifndef ENCLAVE_HOST_COMPAT_MATH_H
#define ENCLAVE_HOST_COMPAT_MATH_H

double sqrt(double);
double cos(double);
double sin(double);
double tan(double);
double pow(double, double);
double exp(double);
double log(double);
double log10(double);
double floor(double);
double ceil(double);
double fabs(double);
double fmod(double, double);
double ldexp(double, int);

float  sqrtf(float);
float  cosf(float);
float  sinf(float);
float  powf(float, float);
float  expf(float);
float  logf(float);
float  log10f(float);
float  floorf(float);
float  ceilf(float);
float  fabsf(float);
float  fmodf(float, float);
float  ldexpf(float, int);

#define M_PI 3.14159265358979323846

#endif
