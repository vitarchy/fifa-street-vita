/* sound.c -- DirectSound replaced by the host mixer
 *
 * Object layout and mix bin handling follow dah2_dsound.c of DestroyAllHumans2-Vita (MIT).
 * This game only plays buffers, no streams. All entries are stdcall.
 */

#include <math.h>
#include <psp2/kernel/processmgr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp_types.h"
#include "mixer.h"

#define ARG(n) MEM32(g_esp + 4 + 4 * (n))
#define RET(args, value) do { g_eax = (uint32_t)(value); g_esp += 4 + 4 * (args); } while (0)
#define VOICE(o) ((int)MEM32((o) + 40) - 1)

// FIFS_SOUND_TRACE=<lines>: the calls that move a buffer
static int trace_left = -1;
#define TRACE(...) do { \
	if (trace_left < 0) \
		trace_left = getenv("FIFS_SOUND_TRACE") ? atoi(getenv("FIFS_SOUND_TRACE")) : 0; \
	if (trace_left > 0) { \
		trace_left--; \
		fprintf(stderr, "[SOUND] %u " __VA_ARGS__); \
	} \
} while (0)
#define NOW (uint32_t)(sceKernelGetProcessTimeWide() / 1000)

extern uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);

// Offsets: 4 references, 28 data, 32 size, 40 voice + 1
static uint32_t new_object(void) {
	uint32_t o = xbox_HeapAlloc(64, 16);
	memset((void *)XBOX_PTR(o), 0, 64);
	MEM32(o + 4) = 1;
	return o;
}

static float gain(int32_t volume) {
	return volume >= 0 ? 1.0f : volume <= -10000 ? 0.0f : powf(10.0f, volume / 2000.0f);
}

static void set_mix_bins(uint32_t o, uint32_t bins) {
	float l = 0.0f, r = 0.0f;
	int speakers = 0;
	if (!o || VOICE(o) < 0 || !bins || MEM32(bins) > 16)
		return;
	uint32_t pairs = MEM32(bins + 4);
	for (uint32_t i = 0; i < MEM32(bins) && pairs; i++) {
		float g = gain(MEM32(pairs + 8 * i + 4));
		switch (MEM32(pairs + 8 * i)) {
		case 0: case 4: l += g; speakers = 1; break;
		case 1: case 5: r += g; speakers = 1; break;
		case 2: l += 0.707f * g; r += 0.707f * g; speakers = 1; break;
		}
	}
	if (speakers)
		dah2_voice_mix2d(VOICE(o), l > 1.0f ? 1.0f : l, r > 1.0f ? 1.0f : r);
}

static uint32_t create_buffer(uint32_t desc) {
	uint32_t o = new_object();
	uint32_t bytes = MEM32(desc + 8), wfx = MEM32(desc + 12);
	int voice = wfx ? dah2_voice_new(0, MEM16(wfx), MEM16(wfx + 2), MEM32(wfx + 4), MEM16(wfx + 14), MEM16(wfx + 12)) : -1;
	static int shown;
	if (shown++ < 4 || voice < 0 || MEM16(wfx) != 0x69)
		fprintf(stderr, "[SOUND] buffer %08X voice %d format %X channels %d rate %u bytes %u flags %X\n", o, voice,
			wfx ? MEM16(wfx) : 0, wfx ? MEM16(wfx + 2) : 0, wfx ? MEM32(wfx + 4) : 0, bytes, MEM32(desc + 4));
	MEM32(o + 40) = voice + 1;
	set_mix_bins(o, MEM32(desc + 16));
	if (bytes) {
		uint32_t data = xbox_HeapAlloc(bytes, 32);
		memset((void *)XBOX_PTR(data), 0, bytes);
		MEM32(o + 28) = data;
		MEM32(o + 32) = bytes;
		if (voice >= 0)
			dah2_voice_set_data(voice, (const uint8_t *)XBOX_PTR(data), bytes);
	}
	return o;
}

// The title's own mixer: its buffer, the ring's length and how far past the cursor it writes, in frames
#define RING_BUFFER 0x002F2E00
#define RING_LENGTH 0x002F2E30
#define RING_LEAD   0x002F2E34
#define RING_LEAST  1536

// DirectSoundCreate(guid, out, unknown)
void sub_00267FE8(void) {
	MEM32(ARG(1)) = new_object();
	dah2_audio_start();
	RET(3, 0);
}

// DirectSoundCreateBuffer(desc, out)
void sub_0026802F(void) {
	MEM32(ARG(1)) = create_buffer(ARG(0));
	RET(2, 0);
}

// IDirectSound_CreateSoundBuffer(this, desc, out, unknown)
void sub_00267DFE(void) {
	MEM32(ARG(2)) = create_buffer(ARG(1));
	if (ARG(2) == RING_BUFFER) {	// (the game allocates, hands over and clears the ring by the size it keeps in esi)
		MEM32(RING_LENGTH) *= 3;
		g_esi *= 3;
	}
	RET(4, 0);
}

// IDirectSound_Release
void sub_0026614B(void) {
	RET(1, 0);
}

// IDirectSoundBuffer_Release
void sub_00266161(void) {
	uint32_t o = ARG(0);
	if (o && MEM32(o + 4) && !--MEM32(o + 4) && VOICE(o) >= 0) {
		dah2_voice_free(VOICE(o));
		MEM32(o + 40) = 0;
	}
	RET(1, o ? MEM32(o + 4) : 0);
}

// IDirectSound_DownloadEffectsImage(this, image, size, location, out). 32 effect maps over a scratch block
void sub_00266D6F(void) {
	static uint32_t desc;
	if (!desc) {
		uint32_t scratch = xbox_HeapAlloc(0x10000, 16);
		memset((void *)XBOX_PTR(scratch), 0, 0x10000);
		desc = xbox_HeapAlloc(8 + 32 * 32, 16);
		MEM32(desc) = 32;
		MEM32(desc + 4) = 0x10000;
		for (uint32_t i = 0; i < 32 * 8; i++)
			MEM32(desc + 8 + 4 * i) = i & 1 ? 0x1000 : scratch;
	}
	if (ARG(4))
		MEM32(ARG(4)) = desc;
	RET(5, 0);
}

// Effects, envelopes and filters: accepted and ignored
void sub_00266D96(void) { RET(6, 0); }
void sub_00266DC0(void) { RET(3, 0); }
void sub_00266DE0(void) { RET(2, 0); }
void sub_00266DFC(void) { RET(2, 0); }
void sub_00267E22(void) { RET(3, 0); }

// fifastreet: the guard of EA's music engine, and how often it had to be waited for (native.c)
#define MUSIC_GUARD 0x002FC244
extern uint32_t guard_waits, guard_lost;

// fifastreet: the game's music manager (its update is 0xCB9B0) counts the updates in which neither of
// its two streams has a piece queued, and past 60 in a row (one second) it gives up and starts another
// song. Coming back from a match it has three orders to give first, one every 16 updates, which leaves the
// stream 0.2 s to open its file: not enough here, so it went from song to song without end. The count is
// kept down until a song that has not been heard yet has had MUSIC_WAIT ms (FIFS_MUSIC_WAIT); after one that
// ended the next still comes in a second. FIFS_MUSIC_TRACE=1 tells what goes on
#define MUSIC_WAIT    5000
#define MUSIC_MANAGER 0x002E2A7C
#define MUSIC_PLAYER  0x002E2A80
static void music_watch(void) {
	static int trace = -1, waiting = 1;
	static uint32_t wait, before, since, song[2] = {~0u, ~0u}, stream[2], longest;
	if (trace < 0) {
		const char *s = getenv("FIFS_MUSIC_WAIT");
		trace = getenv("FIFS_MUSIC_TRACE") != NULL;
		wait = s ? strtoul(s, NULL, 0) : MUSIC_WAIT;
	}
	uint32_t manager = trace || wait ? MEM32(MUSIC_MANAGER) : 0, player = manager ? MEM32(MUSIC_PLAYER) : 0;
	if (!player)
		return;
	uint32_t count = MEM32(manager + 0x1BC), now = NOW;
	if (count && !before)
		since = now;
	// The songs of the menus and of the match
	if (song[0] != MEM32(manager + 0x180) || song[1] != MEM32(manager + 0x184)) {
		song[0] = MEM32(manager + 0x180);
		song[1] = MEM32(manager + 0x184);
		waiting = 1;
		if (trace)
			fprintf(stderr, "[MUSIC] %u song: menus %d, match %d\n", now, song[0], song[1]);
	}
	// The two streams: 1 is playing
	for (int i = 0; i < 2; i++) {
		uint32_t o = MEM32(player + 0x18 + 0x10 * i), state = o ? MEM32(o + 0x1C) : 0;
		if (state == stream[i])
			continue;
		stream[i] = state;
		if (state == 1)
			waiting = 0;
		if (trace)
			fprintf(stderr, "[MUSIC] %u stream %d: %u, %u updates without one\n", now, i, state, count);
	}
	if (trace && count < before && before >= 58)
		fprintf(stderr, "[MUSIC] %u no stream for 61 updates (%u ms): the game starts another song\n", now, now - since);
	else if (trace && !count && before && now - since > longest)
		fprintf(stderr, "[MUSIC] %u a stream started after %u updates without one (%u ms, the longest yet)\n", now, before, longest = now - since);
	// The engine's guard: anything but 0 here for long means that it is stuck
	static uint32_t held;
	held = MEM32(MUSIC_GUARD) ? held + 1 : 0;
	if (trace && held == 50)
		fprintf(stderr, "[MUSIC] %u the engine's guard stays at %d\n", now, (int)MEM32(MUSIC_GUARD));
	static uint32_t told;
	if (trace && guard_waits + guard_lost != told) {
		told = guard_waits + guard_lost;
		fprintf(stderr, "[MUSIC] %u the engine's guard: waited for %u times, given up %u\n", now, guard_waits, guard_lost);
	}
	if (waiting && count > 40 && now - since < wait)
		MEM32(manager + 0x1BC) = count = 30;
	before = count;
}

// DirectSoundDoWork: the game calls it about 50 times a second
void sub_00266F28(void) { music_watch(); RET(0, 0); }

// IDirectSoundBuffer_SetMixBinVolumes and SetMixBins(this, bins)
void sub_00266E18(void) { set_mix_bins(ARG(0), ARG(1)); RET(2, 0); }
void sub_00267336(void) { set_mix_bins(ARG(0), ARG(1)); RET(2, 0); }

// IDirectSoundBuffer_Play(this, reserved, reserved, flags)
void sub_00266E34(void) {
	TRACE("play %d flags %X\n", NOW, VOICE(ARG(0)), ARG(3));
	uint32_t o = ARG(0), flags = ARG(3);
	if (o && VOICE(o) >= 0)
		dah2_voice_play(VOICE(o), flags & 1, (flags & 2) != 0);
	RET(4, 0);
}

static void stop(uint32_t o) {
	TRACE("stop %d\n", NOW, o ? VOICE(o) : -1);
	if (o && VOICE(o) >= 0)
		dah2_voice_stop(VOICE(o));
}

// IDirectSoundBuffer_Stop(this) and StopEx(this, time, flags)
void sub_00266E58(void) { stop(ARG(0)); RET(1, 0); }
void sub_00266E70(void) { stop(ARG(0)); RET(4, 0); }

// IDirectSoundBuffer_Pause(this, pause)
void sub_00266E94(void) {
	TRACE("pause %d %u\n", NOW, VOICE(ARG(0)), ARG(1));
	if (ARG(0) && VOICE(ARG(0)) >= 0)
		dah2_voice_pause(VOICE(ARG(0)), ARG(1) & 1);
	RET(2, 0);
}

// IDirectSoundBuffer_SetLoopRegion(this, start, bytes)
void sub_00266EB0(void) {
	TRACE("loop %d from %u bytes %u\n", NOW, VOICE(ARG(0)), ARG(1), ARG(2));
	if (ARG(0) && VOICE(ARG(0)) >= 0)
		dah2_voice_loop(VOICE(ARG(0)), ARG(1), ARG(2));
	RET(3, 0);
}

// IDirectSoundBuffer_GetStatus(this, out): 1 playing, 4 looping
void sub_00266ED0(void) {
	int state = ARG(0) && VOICE(ARG(0)) >= 0 ? dah2_voice_playing(VOICE(ARG(0))) : 0;
	if (ARG(1))
		MEM32(ARG(1)) = state == 3 ? 5 : state;
	RET(2, 0);
}

// The title's mixer kept a ring of 50 ms written 20 ms past the play cursor. Its thread often comes back
// later than that here, and what was heard was the ring's old sound: a click at each end, several a second.
// The ring is three times as long, and the lead grows as soon as the thread is late and then comes down
// slowly, so that the match's sounds are not held back for nothing. FIFS_SOUND_LEAD=<frames> fixes it
static void ring_lead(uint32_t cursor) {
	static int fixed = -1;
	static uint32_t last, before, start, late, longest, calls, since, need_now, need_past;
	static int hold = -1;
	if (hold < 0)
		hold = !(getenv("FIFS_SOUND_HOLD") && atoi(getenv("FIFS_SOUND_HOLD")) == 0);
	if (fixed < 0)
		fixed = getenv("FIFS_SOUND_LEAD") ? atoi(getenv("FIFS_SOUND_LEAD")) : 0;
	const uint32_t most = MEM32(RING_LENGTH) - 336, now = NOW, gap = last ? now - last : 0;
	uint32_t lead = MEM32(RING_LEAD);
	last = now;
	// What the next grain reads has to be there as well: 11 ms more than the wait
	const uint32_t need = (gap + 11) * 48;
	if (gap > longest)
		longest = gap;
	late += need > lead;
	// The lead went down again a few seconds after each late one, and the next was just as late (3 every 10 s in the menus). It keeps now to
	// what the last 15 to 30 s asked for (FIFS_SOUND_HOLD=0: as before). Not what a load does: over 100 ms is not remembered, the kicks would sound late
	if (now - since > 15000) {
		need_past = now - since > 30000 ? 0 : need_now;
		need_now = 0;
		since = now;
	}
	if (need > need_now && need <= 100 * 48)
		need_now = need;
	const uint32_t kept = need_now > need_past ? need_now : need_past, least = hold && kept + 240 > RING_LEAST ? (kept + 240) & ~15u : RING_LEAST;
	if (fixed)
		lead = fixed;
	else if (need > lead)
		lead = (need + 240) & ~15u;
	else if (lead > least && cursor != before && !(++calls & 15))	// (only with the cursor ahead: the end never goes back)
		lead -= 16;
	before = cursor;
	if (lead < RING_LEAST && !fixed)
		lead = RING_LEAST;
	MEM32(RING_LEAD) = lead < most ? lead : most;
	if (now - start > 10000) {
		if (late)
			fprintf(stderr, "[SOUND] refilled too late %u times in 10 s (longest wait %u ms); now %u ms ahead\n", late, longest, lead / 48);
		start = now;
		late = longest = 0;
	}
}

// IDirectSoundBuffer_GetCurrentPosition(this, play, write)
void sub_00266EEC(void) {
	uint32_t cursor = ARG(0) && VOICE(ARG(0)) >= 0 ? dah2_voice_get_cursor(VOICE(ARG(0))) : 0;
	if (ARG(0) == MEM32(RING_BUFFER))
		ring_lead(cursor);
	TRACE("cursor %d %u\n", NOW, ARG(0) ? VOICE(ARG(0)) : -1, cursor);
	if (ARG(1))
		MEM32(ARG(1)) = cursor;
	if (ARG(2))
		MEM32(ARG(2)) = cursor;
	RET(3, 0);
}

// IDirectSoundBuffer_SetCurrentPosition(this, offset)
void sub_00266F0C(void) {
	TRACE("seek %d to %u\n", NOW, VOICE(ARG(0)), ARG(1));
	if (ARG(0) && VOICE(ARG(0)) >= 0)
		dah2_voice_set_cursor(VOICE(ARG(0)), ARG(1));
	RET(2, 0);
}

// IDirectSoundBuffer_SetFrequency(this, hertz)
void sub_0026731A(void) {
	TRACE("frequency %d %u\n", NOW, VOICE(ARG(0)), ARG(1));
	if (ARG(0) && VOICE(ARG(0)) >= 0)
		dah2_voice_frequency(VOICE(ARG(0)), ARG(1));
	RET(2, 0);
}

// IDirectSoundBuffer_SetBufferData(this, data, bytes)
void sub_00267868(void) {
	TRACE("data %d %08X bytes %u\n", NOW, VOICE(ARG(0)), ARG(1), ARG(2));
	uint32_t o = ARG(0), data = ARG(1), bytes = ARG(2);
	if (o) {
		MEM32(o + 28) = data;
		MEM32(o + 32) = bytes;
		if (VOICE(o) >= 0)
			dah2_voice_set_data(VOICE(o), data ? (const uint8_t *)XBOX_PTR(data) : NULL, data ? bytes : 0);
	}
	RET(3, 0);
}
