/* guest.h -- What the video functions of native.c need from the runtime, for the test that runs them as ARM code */

#ifndef GUEST_H
#define GUEST_H

#include <stddef.h>
#include <stdint.h>

// One window of guest memory for each side
#define WINDOW 0x300000u
#define WINDOW_SIZE 0x20000u
extern uint8_t *guest;
extern uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebp, g_seh_ebp;

typedef uint8_t recomp_m8;
typedef uint16_t __attribute__((aligned(1), may_alias)) recomp_m16;
typedef uint32_t __attribute__((aligned(1), may_alias)) recomp_m32;
#define U8(p, o) (*(recomp_m8 *)((p) + (o)))
#define U16(p, o) (*(recomp_m16 *)((p) + (o)))
#define U32(p, o) (*(recomp_m32 *)((p) + (o)))
#define HOST(va) (guest + ((va) - WINDOW))
#define MEM32(va) U32(HOST(va), 0)
#define RECOMP_PROF_ENTER(va) ((void)0)
void *memset(void *to, int value, size_t n);

#endif
