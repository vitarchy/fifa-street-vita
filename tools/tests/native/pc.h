// What recomp_types.h expects of the console's register file
#include <stdint.h>
extern struct pc_context {
	uint32_t r_eflags, r_mxcsr;
} *g_recomp_ctx;
unsigned int sceKernelGetProcessTimeLow(void);
