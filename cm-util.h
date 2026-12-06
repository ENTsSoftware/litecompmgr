#pragma once

#include <sys/time.h>
#include <time.h>
#include <string.h>

extern struct timespec _program_start_time;

#define likely(x)       __builtin_expect(!!(x), 1)
#define unlikely(x)     __builtin_expect(!!(x), 0)

#define ACCESS_ONCE(x) (*(volatile typeof(x) *)&(x))

#define READ_ONCE(x) \
({ typeof(x) ___x = ACCESS_ONCE(x); ___x; })

#define WRITE_ONCE(x, val) \
do { ACCESS_ONCE(x) = (val); } while (0)

/* Milliseconds since program start.  64-bit on purpose: with an int this
   overflows after ~24.8 days and a long-running compositor would stop
   painting (or park its event loop for weeks). */
static inline long long
get_time_in_milliseconds(void) {
  struct timespec tv;
  clock_gettime(CLOCK_MONOTONIC, &tv);
  return (long long)(tv.tv_sec - _program_start_time.tv_sec) * 1000
       + (tv.tv_nsec - _program_start_time.tv_nsec) / 1000000;
}

// normalize double to range 0-1
static inline double normalize_d(double d) {
  if (d > 1.0)
    return 1.0;
  if (d < 0.0)
    return 0.0;

  return d;
}

