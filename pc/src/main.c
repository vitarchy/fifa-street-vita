/* main.c -- FIFA Street (Xbox) recompilation, desktop host used for bring-up
 *
 * Boot order from xboxrecomp's new-game template (MIT). The crash report follows
 * main_linux.c of DestroyAllHumans2-Vita (MIT).
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <execinfo.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

#include <xbox/xboxrecomp.h>

#define ENTRY_POINT 0x0015BAAE
#define CODE_START 0x00011000
#define CODE_END 0x00277164

// D3D's device is static in this XBE; it keeps there the pointer to the word the GPU
// writes its progress to, and every fence wait polls that word
#define D3D_DEVICE 0x002612E0
#define D3D_SEMAPHORE_PTR (D3D_DEVICE + 0x30)

// DirectSound resets the whole audio unit, with a 10 ms stall, whenever the word this
// points to is not the DSP program's alive mark. No DSP program runs here
#define DSOUND_ALIVE_PTR 0x0026F060
#define DSOUND_ALIVE_MARK 0x00CCCCCC

typedef struct MCPXAPUState MCPXAPUState;
extern MCPXAPUState *mcpx_apu_init_standalone(uint8_t *ram_ptr);
extern MCPXAPUState *g_apu_state;
extern void nv2a_pb_set_semaphore_target(uint32_t guest_va);
extern void xbox_OhciInit(void);
extern int xbox_PosixMmioFault(void *context, uintptr_t fault);
extern void xbe_entry_point(void);
extern int recomp_dispatch_init(void);
extern void xbox_path_init(const char *game_dir, const char *save_dir);
extern ptrdiff_t g_xbox_mem_offset;
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern __thread uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi;

static void crash_handler(int sig, siginfo_t *info, void *context) {
	// Sound and USB registers are unmapped on purpose; the runtime emulates the access and resumes
	if ((sig == SIGSEGV || sig == SIGBUS) && xbox_PosixMmioFault(context, (uintptr_t)info->si_addr))
		return;
	uintptr_t rip = ((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP];
	Dl_info symbol;
	fprintf(stderr, "\n[CRASH] signal %d, guest address 0x%08X\n", sig, (uint32_t)((uintptr_t)info->si_addr - g_xbox_mem_offset));
	if (dladdr((void *)rip, &symbol) && symbol.dli_sname)
		fprintf(stderr, "  in %s+0x%lX\n", symbol.dli_sname, (unsigned long)(rip - (uintptr_t)symbol.dli_saddr));
	fprintf(stderr, "  eax %08X ecx %08X edx %08X ebx %08X esi %08X edi %08X esp %08X\n", g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi, g_esp);
	fprintf(stderr, "  last indirect calls:");
	for (int i = 0; i < 16; i++)
		fprintf(stderr, " %08X", g_icall_trace[(g_icall_trace_idx + i) & 15]);
	// Lifted calls push their guest return address, so the chain is on the guest stack
	fprintf(stderr, "\n  guest return addresses:");
	const uint32_t *stack = (const uint32_t *)(g_xbox_mem_offset + g_esp);
	for (int i = 0, shown = 0; g_esp && i < 512 && shown < 24; i++) {
		if (stack[i] >= CODE_START && stack[i] < CODE_END) {
			fprintf(stderr, " %08X", stack[i]);
			shown++;
		}
	}
	fprintf(stderr, "\n");
	_exit(128 + sig);
}

// SIGUSR1 sent to one thread prints where it is (tools/session.sh stacks)
static void stack_handler(int sig, siginfo_t *info, void *context) {
	void *frames[40];
	char line[4096];
	int n = backtrace(frames, 40);
	int length = snprintf(line, sizeof(line), "[STACK] %d eax %08X ecx %08X esi %08X edi %08X ebx %08X esp %08X:", gettid(), g_eax, g_ecx, g_esi, g_edi, g_ebx, g_esp);
	for (int i = 2; i < n && length < (int)sizeof(line) - 100; i++) {
		Dl_info symbol;
		if (dladdr(frames[i], &symbol) && symbol.dli_sname)
			length += snprintf(line + length, sizeof(line) - length, " %.60s", symbol.dli_sname);
	}
	line[length++] = '\n';
	write(2, line, length);
}

static void *hardware_thread(void *arg) {
	volatile uint32_t *pointer = (volatile uint32_t *)(g_xbox_mem_offset + D3D_SEMAPHORE_PTR);
	volatile uint32_t *alive = (volatile uint32_t *)(g_xbox_mem_offset + DSOUND_ALIVE_PTR);
	uint32_t current = 0;
	for (;;) {
		if (*alive)
			*(volatile uint32_t *)(g_xbox_mem_offset + *alive) = DSOUND_ALIVE_MARK;
		if (*pointer != current) {
			current = *pointer;
			nv2a_pb_set_semaphore_target(current);
			fprintf(stderr, "[HOST] GPU semaphore at 0x%08X\n", current);
		}
		usleep(100);
	}
	return NULL;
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

// Runtime switches this game cannot do without; the environment still wins
static void set_defaults(void) {
	setenv("RECOMP_PB_EXEC", "1", 0);
	setenv("RECOMP_GPU", "1", 0);
	setenv("RECOMP_VBLANK", "paced", 0);
	setenv("RECOMP_AC97_READY", "1", 0);
	setenv("RECOMP_USB", "1", 0);
	// The XDK's multimedia timer thread waits on an event it builds on its own stack;
	// without this no timer ever fires and the movies stay on their first frame
	setenv("RECOMP_TITLE_KEVENTS", "1", 0);
	// D3D sleeps on such an event too, until the graphics interrupt says the GPU got there
	setenv("RECOMP_PGRAPH_TRAP", "1", 0);
	// With that interrupt on, the pad driver loses its polling unless only one of
	// interrupts, DPCs and raised code runs at a time, as on the console's single CPU
	setenv("RECOMP_DISPATCH_GATE", "1", 0);
	// Contiguous memory is given back between matches (without it the arena runs out after five to ten of them)
	setenv("RECOMP_HEAP_RECLAIM", "1", 0);
}

int main(int argc, char *argv[]) {
	const char *game_dir = argc > 1 ? argv[1] : "game";
	const char *save_dir = argc > 2 ? argv[2] : NULL;
	static char signal_stack[65536];
	stack_t stack = { .ss_sp = signal_stack, .ss_size = sizeof(signal_stack) };
	struct sigaction action = { .sa_sigaction = crash_handler, .sa_flags = SA_SIGINFO | SA_ONSTACK };
	char path[1024];
	size_t size;

	set_defaults();
	setvbuf(stdout, NULL, _IONBF, 0);
	sigaltstack(&stack, NULL);
	sigaction(SIGSEGV, &action, NULL);
	sigaction(SIGBUS, &action, NULL);
	sigaction(SIGILL, &action, NULL);
	sigaction(SIGFPE, &action, NULL);

	struct sigaction stack_action = { .sa_sigaction = stack_handler, .sa_flags = SA_SIGINFO | SA_RESTART };
	void *unused[1];
	backtrace(unused, 1); // Loads the unwinder outside the signal handler
	sigaction(SIGUSR1, &stack_action, NULL);

	snprintf(path, sizeof(path), "%s/default.xbe", game_dir);
	void *xbe = load_file(path, &size);
	if (!xbe || !xbox_MemoryLayoutInit(xbe, size)) {
		fprintf(stderr, "Cannot load %s\n", path);
		return 1;
	}
	g_xbox_mem_offset = xbox_GetMemoryOffset();
	if (getenv("RECOMP_AC97_READY"))
		g_apu_state = mcpx_apu_init_standalone((uint8_t *)xbox_GetMemoryBase());
	xbox_OhciInit(); // Does nothing unless RECOMP_USB is set
	xbox_kernel_init();
	xbox_path_init(game_dir, save_dir);
	xbox_kernel_bridge_init();
	g_esp = XBOX_STACK_TOP;
	recomp_dispatch_init();
	pthread_t thread;
	pthread_create(&thread, NULL, hardware_thread, NULL);
	xbox_WatchdogStart();
	printf("Entering the game at 0x%08X\n", ENTRY_POINT);
	xbe_entry_point();
	printf("The game returned\n");
	return 0;
}
