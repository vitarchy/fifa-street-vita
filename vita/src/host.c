/* host.c -- the few symbols the runtime expects from the port
 *
 * Port I/O as in xboxrecomp 0.19 (kernel_hal.c, MIT): 0x80C0 reports the video field.
 */

#include <psp2/kernel/processmgr.h>
#include <stdint.h>

// Guest address of D3D's push buffer watch slot, for the reference port's game only
volatile uint32_t g_dah2_watch_slot;

double dah2_now(void) {
	return sceKernelGetProcessTimeWide() / 1000000.0;
}

// Refreshes each frame stays up. TODO: read it from this game's present parameters
int dah2_present_interval(void) {
	return 1;
}

uint32_t xbox_PortIn(uint32_t port, int width) {
	static uint32_t reads;
	return (port & 0xFFFF) == 0x80C0 ? (reads++ & 1) << 5 : 0;
}

void xbox_PortOut(uint32_t port, uint32_t value, int width) {
}
