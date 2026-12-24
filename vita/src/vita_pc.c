// vita_pc.c -- Where the threads really are: program counters taken from the fourth core (needs CapUnlocker)
//
// FIFS_PC=<seconds to start at>: from then on, for FIFS_PC_SECS (20), the game's thread, the executor's and the GL
// queue's are stopped once a millisecond, just long enough to read their registers. ux0:data/fifastreet/pcs.bin,
// read by tools/pc.py. The method (suspend for VM, the context's layout found with a thread that spins in a known
// place) is the one described in NFSUG2_VITA (MIT)
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp_types.h"

int sceKernelSuspendThreadForVM(SceUID id);
int sceKernelResumeThreadForVM(SceUID id);
int sceKernelGetThreadContextForVM(SceUID id, void *cpu, void *vfp);
extern SceUID __real_sceKernelCreateThread(const char *name, SceKernelThreadEntry entry, int prio, SceSize stack, SceUInt attr, int mask, const SceKernelThreadOptParam *opt);

enum { ZONES = 3 };
static volatile SceUID target[ZONES];	// game, executor, GL queue
static uint32_t cpu[128], vfp[512], size, vsize, word;
static volatile uint32_t spin = 1, spun;

__attribute__((noinline, used)) void pc_anchor(void) {
	while (spin)
		;
}

static int spinner(SceSize n, void *arg) {
	spun = 1;
	pc_anchor();
	return 0;
}

// Every thread the port makes comes through here (win32_compat.c)
void vita_pc_thread(SceUID id, const char *name, int mask) {
	if (name && !strcmp(name, "glq"))
		target[2] = id;
	else if (mask == 0x20000 && !target[1])
		target[1] = id;
}

static int context(SceUID id) {
	cpu[0] = size;
	vfp[0] = vsize;
	return sceKernelGetThreadContextForVM(id, cpu, vsize ? vfp : NULL);
}

static int calibrate(void) {
	SceUID id = __real_sceKernelCreateThread("pc_spin", spinner, 160, 0x1000, 0, 0x80000, NULL);
	int rc = -1;
	if (id < 0 || sceKernelStartThread(id, 0, NULL) < 0)
		return -1;
	for (int i = 0; i < 100 && !word; i++) {
		sceKernelDelayThread(5000);
		if (!spun || sceKernelSuspendThreadForVM(id) < 0)
			continue;
		for (int v = 0; v < 2 && rc < 0; v++)
			for (uint32_t s = 4; s <= sizeof cpu; s += 4) {
				size = s;
				vsize = v ? 0 : 268;
				if ((rc = context(id)) >= 0)
					break;
			}
		sceKernelResumeThreadForVM(id);
		for (uint32_t k = 2; rc >= 0 && k < size / 4 && !word; k++)
			if ((cpu[k] & ~1u) - ((uint32_t)pc_anchor & ~1u) < 16)
				word = k;
	}
	spin = 0;
	fprintf(stderr, "[PC] context: rc %08X, %u and %u bytes, pc at word %u\n", rc, size, vsize, word);
	return word ? 0 : -1;
}

// What the game's thread waits in: the return addresses on its own stack, the nearest ones first
#define DEEP 6
static uint32_t *game_esp;
static struct wait_site {
	uint32_t from[DEEP], times;
} sites[64];

static void note_wait(void) {
	uint32_t from[DEEP] = {0}, found = 0;
	const uint32_t esp = *game_esp;
	for (uint32_t at = esp; at < esp + 0x600 && found < DEEP; at += 4) {
		const uint32_t v = MEM32(at);
		if (v > 0x11010 && v < 0x277000 && (MEM8(v - 5) == 0xE8 || MEM8(v - 6) == 0xFF || MEM8(v - 2) == 0xFF || MEM8(v - 3) == 0xFF))
			from[found++] = v;
	}
	for (uint32_t i = 0; i < 64; i++)
		if (!sites[i].times || !memcmp(sites[i].from, from, sizeof from)) {
			memcpy(sites[i].from, from, sizeof from);
			sites[i].times++;
			return;
		}
}

// FIFS_PC_STACK=1: with each sample of the game's thread, every return address on its own stack, for tools/calls.py: the
// time of a function with all it calls. ux0:data/fifastreet/stacks.bin: how many, the program counter, the addresses
#define STACK_WORDS (4 * 1024 * 1024 / 4)
static uint32_t *stacks, stack_words;

static void note_stack(uint32_t pc) {
	if (!stacks || stack_words + 66 > STACK_WORDS)
		return;
	uint32_t *out = &stacks[stack_words], n = 0;
	const uint32_t esp = *game_esp;
	for (uint32_t at = esp; at < esp + 0x3000 && n < 64 && at < 0x4000000 - 4; at += 4) {
		const uint32_t v = MEM32(at);
		if (v > 0x11010 && v < 0x277000 && (MEM8(v - 5) == 0xE8 || MEM8(v - 6) == 0xFF || MEM8(v - 2) == 0xFF || MEM8(v - 3) == 0xFF))
			out[2 + n++] = v;
	}
	out[0] = n;
	out[1] = pc;
	stack_words += 2 + n;
}

// FIFS_WAITS=1: no thread is stopped, only looked at: every 10 s, how much each one waited, and the game's thread in what
static int waits(SceSize n, void *arg) {
	static struct { uint32_t type, id, times; } on[ZONES][16];
	sceKernelDelayThread(30 * 1000000);     // (the game's memory is not there yet)
	for (;;) {
		uint32_t rounds = 0, waiting[ZONES] = {0};
		memset(sites, 0, sizeof sites);
		memset(on, 0, sizeof on);
		const uint64_t end = sceKernelGetProcessTimeWide() + 10000000;
		for (; sceKernelGetProcessTimeWide() < end; rounds++) {
			for (uint32_t z = 0; z < ZONES; z++) {
				SceKernelThreadInfo info;
				info.size = sizeof info;
				if (!target[z] || sceKernelGetThreadInfo(target[z], &info) < 0 || !(info.status & (SCE_THREAD_WAITING | SCE_THREAD_STANDBY)))
					continue;
				waiting[z]++;
				if (!z)
					note_wait();
				for (uint32_t i = 0; i < 16; i++)
					if (!on[z][i].times || (on[z][i].type == info.waitType && on[z][i].id == (uint32_t)info.waitId)) {
						on[z][i].type = info.waitType;
						on[z][i].id = info.waitId;
						on[z][i].times++;
						break;
					}
			}
			sceKernelDelayThread(1000);
		}
		for (uint32_t z = 0; z < ZONES; z++) {
			fprintf(stderr, "[WAITS] thread %u: %u%%", z, waiting[z] * 100 / rounds);
			for (uint32_t i = 0; i < 16; i++)
				if (on[z][i].times * 50 > rounds)
					fprintf(stderr, " | type %X id %X %u%%", on[z][i].type, on[z][i].id, on[z][i].times * 100 / rounds);
			fprintf(stderr, "\n");
		}
		for (uint32_t i = 0; i < 64; i++)
			if (sites[i].times * 50 > rounds)
				fprintf(stderr, "[WAITS] game %u%% in %X < %X < %X < %X < %X < %X\n", sites[i].times * 100 / rounds, sites[i].from[0], sites[i].from[1],
					sites[i].from[2], sites[i].from[3], sites[i].from[4], sites[i].from[5]);
	}
	return 0;
}

static int sampler(SceSize n, void *arg) {
	const char *value = getenv("FIFS_PC_SECS");
	uint32_t secs = value ? atoi(value) : 20, max = secs * 1000 * ZONES, used = 0, failed = 0;
	uint32_t *out = malloc(max * 8 + 16);
	sceKernelDelayThread(atoi(getenv("FIFS_PC")) * 1000000);
	if (!out || calibrate() < 0)
		return sceKernelExitDeleteThread(0);
	if (getenv("FIFS_PC_STACK"))
		stacks = malloc(STACK_WORDS * 4);
	uint64_t end = sceKernelGetProcessTimeWide() + secs * 1000000ull;
	while (sceKernelGetProcessTimeWide() < end && used + ZONES <= max) {
		for (uint32_t z = 0; z < ZONES; z++) {
			SceKernelThreadInfo info;
			info.size = sizeof info;
			if (!target[z] || sceKernelGetThreadInfo(target[z], &info) < 0)
				continue;
			uint32_t *at = &out[4 + used * 2];
			if (info.status & (SCE_THREAD_WAITING | SCE_THREAD_STANDBY)) {
				if (!z) {
					note_wait();
					note_stack(0);
				}
				at[0] = z;
				at[1] = 0;
				used++;
				continue;
			}
			if (sceKernelSuspendThreadForVM(target[z]) < 0) {
				failed++;
				continue;
			}
			int rc = context(target[z]);
			if (!z && rc >= 0)
				note_stack(cpu[word] & ~1u);
			sceKernelResumeThreadForVM(target[z]);
			if (rc < 0) {
				failed++;
				continue;
			}
			at[0] = z | (cpu[word - 1] & ~3u);	// who called, to within a word
			at[1] = cpu[word] & ~1u;
			used++;
		}
		sceKernelDelayThread(1000);
	}
	out[0] = 0x31534350;	// PCS1
	out[1] = used;
	out[2] = (uint32_t)pc_anchor & ~1u;
	out[3] = secs;
	FILE *f = fopen("ux0:data/fifastreet/pcs.bin", "wb");
	if (f) {
		fwrite(out, 8, used + 2, f);
		fclose(f);
	}
	if (stacks && (f = fopen("ux0:data/fifastreet/stacks.bin", "wb"))) {
		fwrite(stacks, 4, stack_words, f);
		fclose(f);
		fprintf(stderr, "[PC] stacks: %u KB\n", stack_words / 256);
	}
	free(stacks);
	fprintf(stderr, "[PC] %u samples in %u s, %u failed\n", used, secs, failed);
	for (uint32_t i = 0; i < 64 && sites[i].times; i++)
		if (sites[i].times >= used / ZONES / 500)
			fprintf(stderr, "[PCW] %u waits in %X < %X < %X < %X < %X < %X\n", sites[i].times, sites[i].from[0], sites[i].from[1],
				sites[i].from[2], sites[i].from[3], sites[i].from[4], sites[i].from[5]);
	free(out);
	return sceKernelExitDeleteThread(0);
}

// On the game's thread, at the start
void vita_pc_start(void) {
	target[0] = sceKernelGetThreadId();
	game_esp = (uint32_t *)&g_esp;
	if (!getenv("FIFS_PC") && !getenv("FIFS_WAITS"))
		return;
	SceUID id = __real_sceKernelCreateThread("pc_sampler", getenv("FIFS_PC") ? sampler : waits, 100, 0x4000, 0, 0x80000, NULL);
	if (id >= 0)
		sceKernelStartThread(id, 0, NULL);
	else
		fprintf(stderr, "[PC] no thread on the fourth core: %08X\n", id);
}
