// taps.h -- Presses shorter than a frame of the menus
//
// The game looks at the pad once per frame, so a tap that starts and ends inside a long one was never seen. The console keeps its last
// looks: a button pressed in any of them counts for one frame, and one let go and pressed again is let go for one frame first
#include <stdint.h>

typedef struct {
	uint32_t said;		// the buttons as the game was last told
	uint32_t owed;		// pressed again inside the frame: told in the next one
} Taps;

// now: the buttons in the newest look; any: pressed in some look since the last frame; all: pressed in every one of them
static uint32_t taps(Taps *t, uint32_t now, uint32_t any, uint32_t all) {
	const uint32_t again = t->said & any & ~all & now;
	const uint32_t out = ((now | (any & ~t->said)) & ~again) | t->owed;
	t->owed = again;
	return t->said = out;
}
