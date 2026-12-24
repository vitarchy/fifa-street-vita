// vita_gcov.c -- The counts of a run of the port's own code, for GCC to compile it again with them (GCOV=generate in scripts/build.sh)
//
// FIFS_GCOV=<seconds>: that long after the start, ux0:data/fifastreet/gcda/<object>.gcda for each file of GCOV_FILES in
// CMakeLists.txt. They go to pgo/gcda, and every other build uses them
#ifdef FIFS_GCOV_GENERATE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>

struct gcov_info;
extern const struct gcov_info *const __start_gcov_info[], *const __stop_gcov_info[];	// -fprofile-info-section=gcov_info
void __gcov_info_to_gcda(const struct gcov_info *info, void (*filename)(const char *, void *),
	void (*dump)(const void *, unsigned, void *), void *(*allocate)(unsigned, void *), void *arg);

static void open_file(const char *name, void *arg) {
	const char *base = strrchr(name, '/');
	char path[256];
	snprintf(path, sizeof path, "ux0:data/fifastreet/gcda/%s", base ? base + 1 : name);
	*(FILE **)arg = fopen(path, "wb");
	fprintf(stderr, "[GCOV] %s%s\n", path, *(FILE **)arg ? "" : ": cannot be written");
}

static void dump(const void *data, unsigned n, void *arg) {
	if (*(FILE **)arg)
		fwrite(data, 1, n, *(FILE **)arg);
}

static void *allocate(unsigned n, void *arg) {
	return malloc(n);
}

static int writer(SceSize n, void *arg) {
	sceKernelDelayThread(atoi(getenv("FIFS_GCOV")) * 1000000);
	sceIoMkdir("ux0:data/fifastreet/gcda", 0777);
	for (const struct gcov_info *const *info = __start_gcov_info; info != __stop_gcov_info; info++) {
		FILE *f = NULL;
		__gcov_info_to_gcda(*info, open_file, dump, allocate, &f);
		if (f)
			fclose(f);
	}
	fprintf(stderr, "[GCOV] done\n");
	return sceKernelExitDeleteThread(0);
}

void vita_gcov_start(void) {
	if (!getenv("FIFS_GCOV"))
		return;
	SceUID id = sceKernelCreateThread("gcov", writer, 160, 0x10000, 0, 0, NULL);
	if (id >= 0)
		sceKernelStartThread(id, 0, NULL);
}
#else
void vita_gcov_start(void) {
}
#endif
