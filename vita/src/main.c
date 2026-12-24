/* main.c -- FIFA Street (Xbox) recompilation, PS Vita entry point
 *
 * Boot order and thread set-up follow vita_main.c of DestroyAllHumans2-Vita (MIT).
 */

#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "language.h"
#include "platform/recomp_hostctx.h"

#define GAME_DIR "ux0:data/fifastreet"

extern int xbox_MemoryLayoutInit(const void *xbe_data, size_t xbe_size);
extern ptrdiff_t xbox_GetMemoryOffset(void);
extern void xbox_kernel_init(void);
extern void xbox_path_init(const char *game_dir, const char *save_dir);
extern void xbox_kernel_bridge_init(void);
extern int recomp_dispatch_init(void);
extern void xbe_entry_point(void);
extern ptrdiff_t g_xbox_mem_offset;
extern void vita_log_start(void);
extern void vita_log_sync(void);
extern void vita_prof_start(void);
extern void check_files(const char *dir, const void *xbe, size_t size);
extern void fatal_error(const char *fmt, ...);

// Read by name by the SDK start-up code. Guest code recurses on the host stack
__attribute__((used)) int sceUserMainThreadStackSize = 8 * 1024 * 1024;
__attribute__((used)) int sceUserMainThreadCpuAffinityMask = 0x00040000;
// Guest memory comes from memblocks, this heap is the runtime's own
__attribute__((used)) int _newlib_heap_size_user = 32 * 1024 * 1024;

// libgcc's emulated TLS only keeps one copy per thread when these are linked in
__attribute__((used)) void *const link_pthread_for_tls[] = {
	(void *)&pthread_cancel, (void *)&pthread_once, (void *)&pthread_key_create,
	(void *)&pthread_getspecific, (void *)&pthread_setspecific,
};

static SceUID game_thread;

SceUID vita_game_thread_uid(void) {
	return game_thread;
}

uint64_t host_game_thread_cpu_us(void) {
	SceKernelThreadInfo info = { .size = sizeof(info) };
	if (sceKernelGetThreadInfo(game_thread, &info) < 0)
		return 0;
	return info.runClocks;
}

static void *load_file(const char *path, size_t *size) {
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	*size = ftell(f);
	fseek(f, 0, SEEK_SET);
	void *data = malloc(*size);
	if (data && fread(data, 1, *size, f) != *size) {
		free(data);
		data = NULL;
	}
	fclose(f);
	return data;
}

// KEY=VALUE lines, so a test can change the runtime's settings without a new build
static void load_settings(const char *path) {
	char line[256];
	FILE *f = fopen(path, "r");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		// What a text editor leaves: the mark at the start of the file, spaces around the name and the value
		char *name = line + (memcmp(line, "\xEF\xBB\xBF", 3) ? 0 : 3);
		name += strspn(name, " \t");
		name[strcspn(name, "\r\n")] = 0;
		char *value = strchr(name, '=');
		if (!value || name[0] == '#')
			continue;
		*value++ = 0;
		name[strcspn(name, " \t")] = 0;
		value += strspn(value, " \t");
		for (char *end = value + strlen(value); end > value && strchr(" \t", end[-1]); )
			*--end = 0;
		setenv(name, value, 1);
		fprintf(stderr, "%s=%s\n", name, value);
	}
	fclose(f);
}

// A loop of a fixed length, timed: how fast the core really runs, whatever the system says
static float clock_loop_us(void) {
	uint32_t best = ~0u;
	for (int i = 0; i < 5; i++) {
		uint32_t n = 400000, t = sceKernelGetProcessTimeLow();
		__asm__ volatile("1: subs %0, %0, #1\n bne 1b" : "+r"(n) : : "cc");
		t = sceKernelGetProcessTimeLow() - t;
		if (t < best)
			best = t;
	}
	return best;
}

static float clock_base_us;

static int clock_watch(SceSize args, void *argp) {
	for (int i = 0; i < 4; i++) {
		sceKernelDelayThread(i ? 60 * 1000 * 1000 : 5 * 1000 * 1000);
		fprintf(stderr, "[CLOCK] cpu says %d MHz, runs at %.0f; gpu %d, bus %d, xbar %d\n", scePowerGetArmClockFrequency(),
			400000.0f / clock_loop_us(), scePowerGetGpuClockFrequency(), scePowerGetBusClockFrequency(), scePowerGetGpuXbarClockFrequency());
	}
	return sceKernelExitDeleteThread(0);
}

// lolita500 turns the 444 MHz asked for into 500 (a call with 500 is refused), and the 333 as well: the loop is one cycle a turn, so its time says which one runs
static void clock_check(void) {
	scePowerSetArmClockFrequency(333);
	clock_base_us = clock_loop_us();
	scePowerSetArmClockFrequency(444);
	fprintf(stderr, "[CLOCK] loop %.0f us at 333 MHz, %.0f us at 444: really %.0f MHz\n", clock_base_us, clock_loop_us(), 400000.0f / clock_loop_us());
	SceUID thd = sceKernelCreateThread("clock", clock_watch, 100, 0x4000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
	if (thd >= 0)
		sceKernelStartThread(thd, 0, NULL);
}

int main(int argc, char *argv[]) {
	size_t size;

	RECOMP_CTX_ENTER();
	game_thread = sceKernelGetThreadId();
	sceIoMkdir(GAME_DIR, 0777);
	freopen(GAME_DIR "/boot.log", "w", stderr);
	freopen(GAME_DIR "/stdout.log", "w", stdout);
	setvbuf(stderr, NULL, _IOLBF, 0);
	setvbuf(stdout, NULL, _IOLBF, 0);
	vita_log_start();
	sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
	load_settings(GAME_DIR "/env.txt");

	setenv("RECOMP_PB_EXEC", "1", 0);
	setenv("RECOMP_TITLE_KEVENTS", "1", 0);
	setenv("RECOMP_VBLANK", "1", 0);
	setenv("RECOMP_HEAP_RECLAIM", "1", 0);
	setenv("RECOMP_GPU", "1", 0);

	scePowerSetArmClockFrequency(444);
	scePowerSetBusClockFrequency(222);
	scePowerSetGpuClockFrequency(222);
	scePowerSetGpuXbarClockFrequency(166);
	clock_check();

	vita_prof_start();
	{	// FIFS_PC: program counters of the busy threads (vita_pc.c)
		extern void vita_pc_start(void);
		extern void vita_gcov_start(void);
		vita_pc_start();
		vita_gcov_start();
	}
	void *xbe = load_file(GAME_DIR "/default.xbe", &size);
	check_files(GAME_DIR, xbe, size);
	language_start();
	if (!xbox_MemoryLayoutInit(xbe, size))
		fatal_error("Not enough memory to start.\n\nClose other applications and plugins and try again.");
	g_xbox_mem_offset = xbox_GetMemoryOffset();
	xbox_kernel_init();
	xbox_path_init(GAME_DIR, NULL);
	xbox_kernel_bridge_init();
	recomp_dispatch_init();
	fprintf(stderr, "Entering the game\n");
	xbe_entry_point();
	sceKernelExitProcess(0);
	return 0;
}
