// The registers the Vita header only has in the console's register file
#include <stdint.h>
struct file { uint32_t r_eflags, r_mxcsr; };
extern struct file *g_recomp_ctx;
