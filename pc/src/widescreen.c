/* widescreen.c -- Loading screens over the whole picture on a widescreen set
 *
 * The same code as at the end of vita/src/system.c: keep both in step. The console
 * build drops the two generated functions; this one links them too, so their callers
 * are sent here by the linker (--wrap in CMakeLists.txt).
 */

#include <string.h>

#include "recomp_types.h"

#define sub_00089420 __wrap_sub_00089420
#define sub_000DD660 __wrap_sub_000DD660
#define RECOMP_PROF_BACK() ((void)0)

extern void sub_000F7410(void);
extern void sub_000FFA10(void);
extern void sub_001CC280(void);

// ---- Loading screens over the whole picture ----
// With the widescreen setting on, the front end's Flash movies lay themselves out on a stage
// 854 wide that is squeezed into the 640 of the picture. The loading screens never learnt to:
// they stay 640 wide in the middle of that stage and come out as a 4:3 box. While one is up,
// the two places that turn the stage into pixels are told the set is 4:3, and it fills the picture

#define FE_MANAGER 0x002dea58 // Pointer to the front end manager in use
#define DISPLAY 0x002eceb8
#define PUSH(v) (g_esp -= 4, MEM32(g_esp) = (v))
#define CALL(from, function) do { PUSH(from); function(); RECOMP_PROF_BACK(); } while (0)

// The manager whose newest movie is a loading screen
static uint32_t loading_manager;

// Front end manager: a movie (name) has been loaded. Keeps the size of the stage and where it goes
void sub_00089420(void) {
	uint32_t manager = g_ecx, name = MEM32(g_esp + 4), display;
	loading_manager = 0;
	if (strstr((const char *)XBOX_PTR(name), "LOADING")) {
		// Sound event 4, the loading music
		PUSH(1);
		PUSH(4);
		CALL(0x00089444u, sub_000F7410);
		g_ecx = g_eax;
		CALL(0x0008944bu, sub_000FFA10);
		MEM8(manager + 0xc01) = 1;
		loading_manager = manager;
	}
	PUSH(manager + 0xbc8);
	PUSH(manager + 0xbc4);
	CALL(0x00089465u, sub_001CC280);
	g_esp += 8;
	if ((int32_t)MEM32(manager + 0xbc4) > 0 && (int32_t)MEM32(manager + 0xbc8) > 0)
		MEM8(manager + 0xbcd) = 1;
	else {
		MEM32(manager + 0xbc4) = 854;
		MEM32(manager + 0xbc8) = 480;
	}
	display = MEM32(DISPLAY);
	MEMF(manager + 0xbbc) = (int32_t)(MEM32(display + 0xb4) - MEM32(manager + 0xbc4)) * 0.5f;
	MEMF(manager + 0xbc0) = (int32_t)(MEM32(display + 0xb8) - MEM32(manager + 0xbc8)) * 0.5f;
	g_esp += 8;
}

// Settings, value by index: 0 is widescreen. Asked from 0x127b60 (stage to pixels) and from
// 0x154d40 (rectangle of the progress bar, placed before its screen is up: always) it is off for a loading screen
void sub_000DD660(void) {
	uint32_t settings = g_ecx, index = MEM32(g_esp + 4), from = MEM32(g_esp);
	g_eax = index == 0 ? MEM32(settings + 0x9ec) : index == 1 ? MEM32(settings + 0x9f0) : index == 2 ? MEM8(settings + 0x194) : 0;
	if (index == 0 && (from == 0x00154d7b || (from == 0x00127b92 && loading_manager && loading_manager == MEM32(FE_MANAGER))))
		g_eax = 0;
	g_esp += 8;
}
