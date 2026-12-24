// host.c -- What the Vita's headers call and the desktop runtime does not have
#include <stdint.h>

void recomp_icall_not_code_log(uint32_t va);

void recomp_icall_not_code_site(uint32_t va, uint32_t site, uint32_t esp) {
	recomp_icall_not_code_log(va);
}
