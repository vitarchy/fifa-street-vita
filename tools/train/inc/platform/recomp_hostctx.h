/* recomp_hostctx.h -- stands in for the Vita's register file in the desktop training build
 *
 * Same idea as DestroyAllHumans2-Vita's (MIT) without RECOMP_CTX_REG: thread-local registers, owned
 * by xboxrecomp, and guest memory at one offset. The translated code keeps the Vita's control flow.
 */
#ifndef RECOMP_HOSTCTX_H
#define RECOMP_HOSTCTX_H

#include <stddef.h>
#include <stdint.h>

extern ptrdiff_t g_xbox_mem_offset;

static inline __attribute__((always_inline)) uintptr_t xbox_hostaddr(uint32_t va) {
	return (uintptr_t)g_xbox_mem_offset + va;
}

#define RECOMP_CTX_ENTER() do { } while (0)
#define RECOMP_PROF_ENTER(va) ((void)0)
#define RECOMP_PROF_BACK() ((void)0)

// recomp_types.h reaches these two through the register file
extern __thread uint32_t g_eflags, g_mxcsr;
struct recomp_shim { uint32_t *flags, *control; };
static inline struct recomp_shim *recomp_shim(void) {
	static __thread struct recomp_shim s;
	s.flags = &g_eflags;
	s.control = &g_mxcsr;
	return &s;
}
#define g_recomp_ctx recomp_shim()
#define r_eflags flags[0]
#define r_mxcsr control[0]

#endif
