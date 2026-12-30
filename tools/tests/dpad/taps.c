// Every case prints the button as the game is told, frame by frame
#include <stdio.h>
#include "taps.h"
static int bad;
static void check(const char *what, const char *const *frames, const char *want) {
	Taps t = {0}; char got[32] = {0}; int n = 0;
	for (; frames[n]; n++) {	// each string: the looks at the pad inside one frame
		uint32_t any = 0, all = ~0u, now = 0;
		for (const char *p = frames[n]; *p; p++) { now = *p == '1'; any |= now; all &= now; }
		got[n] = taps(&t, now, any | now, all & now) ? '1' : '0';
	}
	int ok = 1; for (int i = 0; i < n; i++) ok &= got[i] == want[i];
	bad |= !ok;
	printf("%-36s %s %s\n", what, got, ok ? "ok" : want);
}
#define F(...) (const char *const[]){__VA_ARGS__, 0}
int main(void) {
	check("held, one look per frame", F("0", "1", "1", "1", "0"), "01110");
	check("tap inside a long frame", F("0", "00110", "0", "0"), "0100");
	check("let go and pressed again, held", F("1", "1101", "1", "0"), "1010");
	check("let go and pressed again, let go", F("1", "1101", "0", "0"), "1010");
	check("held through a long frame", F("1", "11111", "1", "0"), "1110");
	check("let go inside a long frame", F("1", "11100", "0"), "100");
	return bad;
}
