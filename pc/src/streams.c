// The streams from the disc: the same fix as vita/src/native.c
#include <string.h>
#include "recomp_types.h"

void sub_00166F09(void);
void sub_00166F18(void);

#define PUSH(v) (g_esp -= 4, MEM32(g_esp) = (v))
#define CALL(from, function) do { PUSH(from); function(); } while (0)

// The next chunk of a stream (request): 0 if there is none yet. The original looks at how much there is and where without the
// lock, and the reading thread writes them in that order: with a core for each, an old place came with a new amount, and
// the search below never ended. One processor hid it on the Xbox
void __wrap_sub_002389C1(void) {
	const uint32_t request = MEM32(g_esp + 4), stream = request ? MEM32(request) : 0;
	uint32_t chunk = 0;
	if (stream && MEM32(stream) == 0x4D525453) {
		PUSH(stream + 4);
		CALL(0x00238A0Cu, sub_00166F09);
		g_esp += 4;
		if (MEM32(request + 8)) {
			chunk = MEM32(request + 12);
			const uint32_t size = MEM32(chunk + 4) & 0xFFFFFF, left = MEM32(request + 8) - size;
			MEM32(chunk + 4) = size;
			MEM32(request + 8) = left;
			if ((int32_t)left > 0) {
				const uint32_t mark = MEM32(request + 4) << 24;
				uint32_t next = chunk + size, word;
				while (((word = MEM32(next + 4)) & 0xFF000000u) != mark)
					next = MEM32(next) == 0xFFFFFFFFu ? MEM32(stream + 0x40) : next + (word & 0xFFFFFF);
				MEM32(request + 12) = next;
			}
		}
		PUSH(stream + 4);
		CALL(0x00238A20u, sub_00166F18);
		g_esp += 4;
	}
	g_eax = chunk;
	g_esp += 4;
}
