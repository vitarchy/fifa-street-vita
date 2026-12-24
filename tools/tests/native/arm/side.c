// The video functions of native.c, once with the vector code and once without (-DPLAIN)
#include "guest.h"
#ifdef PLAIN
#undef __ARM_NEON
#define NAME(n) plain_##n
#else
#include <arm_neon.h>
#define NAME(n) neon_##n
#endif
#define sub_00246930 NAME(00246930)
#define sub_00246086 NAME(00246086)
#define sub_002460DB NAME(002460DB)
#define sub_0024614B NAME(0024614B)
#define sub_002461BB NAME(002461BB)
#define sub_002462E7 NAME(002462E7)
#define sub_00246A95 NAME(00246A95)
#define sub_001C1A07 NAME(001C1A07)
#include "video.inc"
