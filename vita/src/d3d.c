/* d3d.c -- The busiest functions of the Xbox Direct3D library, written natively
 *
 * They put the same words in the pushbuffer, in the same order, and leave the same registers
 * as the translated code (tools/tests/d3d compares both). What they save is the guest memory
 * and stack traffic around each word. Making room, waiting and freeing stay translated.
 * The approach, and parts of the vertex setup and constant code, come from
 * DestroyAllHumans2-Vita's dah2_d3d.c (MIT).
 */

#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "recomp_types.h"

#define DEVICE 0x2612D8u     // Pointer to the device
#define PUT 0x2612E0u        // The device's first field: where the next command goes
#define LIMIT 0x2612E4u
#define DEVICE_FLAGS 0x2612E8u
#define DIRTY 0x260E38u      // State waiting for the next draw
#define CONSTANTS 0x260220u  // The library's copy of the vertex constants
#define CONSTANTS_END 0x260E20u
#define STREAMS 0x263798u    // Stride, offset and buffer of each vertex stream

void sub_00250C50(void);
void sub_002505B0(void);
void sub_00251D70(void);
void sub_00251FA0(void);
void sub_002520E0(void);
void sub_00254650(void);
void sub_00257970(void);
void sub_00257BE0(void);

#if defined(RECOMP_CTX_REG) && !defined(RECOMP_NO_PROF_HOOKS)
#define RUNNING() (g_recomp_ctx->r_cur)
#define RUN(address) (g_recomp_ctx->r_cur = (address))
#else
#define RUNNING() 0
#define RUN(address) ((void)(address))
#endif

extern int g_fifs_box_wanted; // native.c
void fifs_box_draw(uint32_t indices, uint32_t count);

// Frameless functions hand their caller's frame on
#define ENTER(address) do { RUN(address); g_ebp = g_seh_ebp; } while (0)

typedef uint32_t __attribute__((aligned(1), may_alias)) word;
typedef uint16_t __attribute__((aligned(1), may_alias)) half;

static inline uint32_t *at(uint32_t address) {
	return (uint32_t *)XBOX_PTR(address);
}

static inline void push(uint32_t value) {
	g_esp -= 4;
	MEM32(g_esp) = value;
}

// The return address only fills its slot: nothing reads it
static inline void call(void (*function)(void)) {
	uint32_t self = RUNNING();
	push(0);
	function();
	RUN(self);
}

static __attribute__((noinline)) uint32_t make_space(void) {
	call(sub_002520E0);
	return g_eax;
}

static inline uint32_t put_or_space(uint32_t device) {
	uint32_t put = MEM32(device);
	return __builtin_expect(put < MEM32(device + 4), 1) ? put : make_space();
}

static inline void prefetch(const void *start, uint32_t bytes) {
	if (bytes > 1024)
		bytes = 1024;
	for (uint32_t i = 0; i < bytes; i += 32)
		__builtin_prefetch((const uint8_t *)start + i);
}

// Any of them may be at any address. All is read before the first write
static inline void copy64(void *to, void *also, const void *from) {
#if defined(__ARM_NEON)
	const uint8_t *s = (const uint8_t *)from;
	uint8x16_t a = vld1q_u8(s), b = vld1q_u8(s + 16), c = vld1q_u8(s + 32), d = vld1q_u8(s + 48);
	uint8_t *t = (uint8_t *)to;
	vst1q_u8(t, a);
	vst1q_u8(t + 16, b);
	vst1q_u8(t + 32, c);
	vst1q_u8(t + 48, d);
	if (also) {
		t = (uint8_t *)also;
		vst1q_u8(t, a);
		vst1q_u8(t + 16, b);
		vst1q_u8(t + 32, c);
		vst1q_u8(t + 48, d);
	}
#else
	uint8_t all[64];
	memcpy(all, from, 64);
	memcpy(to, all, 64);
	if (also)
		memcpy(also, all, 64);
#endif
}

static inline void copy_words(void *to, const void *from, uint32_t words) {
	word *d = (word *)to;
	const word *s = (const word *)from;
	for (; words >= 16; words -= 16, d += 16, s += 16)
		copy64(d, NULL, s);
	for (; words; words--)
		*d++ = *s++;
}

// Room for a command of that many words. Leaves ecx and edx as the original
static inline uint32_t begin(uint32_t words) {
	uint32_t device = MEM32(DEVICE), put = MEM32(device);
	uint32_t limit = MEM32(device + 4) + 0x200, end = put + words * 4;
	if (__builtin_expect(end < limit, 1)) {
		g_ecx = limit;
		g_edx = end;
		return put;
	}
	uint32_t most = MEM32(0x263A88), some = most >> 1, need = words * 4 + 0x204;
	g_ecx = need;
	push(need > most ? need : most);
	push(need > some ? need : some);
	call(sub_00251FA0);
	return g_eax;
}

// D3DDevice_BeginStateBig(words)
void sub_002520F0(void) {
	uint32_t esp = g_esp;
	ENTER(0x2520F0u);
	g_eax = begin(MEM32(esp + 4));
	g_esp = esp + 8;
}

// Sends what changed since the last draw: vertex formats and addresses here, the rest in 257970
static void flush_state(uint32_t device, uint32_t base) {
	uint32_t dirty = MEM32(DIRTY);
	g_eax = MEM32(DIRTY) = dirty & 0xFFFFFFAF;
	g_ecx = device;
	if (dirty & 0x3FFFFF8F)
		call(sub_00257970);
	if ((dirty & 0x40000000) || (!(dirty & 0x40) && MEM32(device + 0x20) == base))
		return;

	uint32_t shader = MEM32(device + 0x794);
	MEM32(device + 0x20) = base;
	const uint8_t *order = (const uint8_t *)XBOX_PTR(0x2CEB50 + (MEM32(shader + 4) & 0x10));
	uint32_t put = put_or_space(device);
	uint32_t *start = at(put), *out = start;
	const uint8_t *slots = (const uint8_t *)XBOX_PTR(shader), *streams = (const uint8_t *)XBOX_PTR(STREAMS);

	if (dirty & 0x10) {
		*out++ = 0x401760;
		for (int i = 0; i < 16; i++) {
			const word *slot = (const word *)(slots + order[i] * 16 + 0x14);
			*out++ = (*(const word *)(streams + slot[0] * 12) << 8) + slot[2];
		}
	}
	for (uint32_t i = 0, method = 0x41720; i < 16; i++, method += 4) {
		const word *slot = (const word *)(slots + order[i] * 16 + 0x14);
		if (slot[2] == 2)
			continue;
		const word *stream = (const word *)(streams + slot[0] * 12);
		if (!stream[2])
			continue;
		*out++ = method;
		*out++ = stream[0] * base + MEM32(stream[2] + 4) + slot[1] + stream[1];
	}

	put += (uint32_t)(out - start) * 4;
	MEM32(device) = put;
	g_eax = device;
	g_ecx = put;
	// What the last turn of the original's loop leaves
	const word *slot = (const word *)(slots + order[15] * 16 + 0x14);
	if (!base)
		g_edx = shader + order[15] * 16;
	else
		g_edx = slot[2] == 2 ? shader : STREAMS + slot[0] * 12;
}

// CDevice::SetStateVB(this, base vertex)
void sub_002579F0(void) {
	uint32_t esp = g_esp;
	ENTER(0x2579F0u);
	flush_state(g_ecx, MEM32(esp + 4));
	g_esp = esp + 8;
}

// 16-bit indices, two to a word, in runs of up to 511 words. The first runs are sized so that the
// later ones start on a cache line
static uint32_t send_indices(uint32_t device, uint32_t put, const uint8_t *from, uint32_t count, uint32_t **end) {
	uint32_t *out = *end;
	uint32_t lead = ((0u - put) >> 2) & 7;
	if (count >= lead * 2 + 0x3E) {
		uint32_t words;
		if (lead) {
			words = lead - 1;
			*out++ = (words << 18) + 0x40001800;
			copy_words(out, from, words);
			out += words;
			from += words * 4;
			count -= words * 2;
			put += lead * 4;
		}
		uint32_t rest = count % 0x3FE;
		words = rest < 0x3E ? 0x1FF : (((rest >> 1) + 1) & ~15u) - 1;
		do {
			*out++ = (words << 18) + 0x40001800;
			memcpy(out, from, words * 4);
			from += words * 4;
			count -= words * 2;
			MEM32(device) = put + words * 4 + 4;
			put = begin(0x204);
			out = at(put);
			words = 0x1FF;
		} while (count >= 0x3FE);
	}

	uint32_t words = count >> 1;
	*out++ = (words << 18) + 0x40001800;
	copy_words(out, from, words);
	out += words;
	put += words * 4 + 4;
	if (count & 1) {
		*out++ = 0x41808;
		*out++ = *(const half *)(from + words * 4);
		put += 8;
	}
	*end = out;
	return put;
}

// On by default (D3D_INDEX_REF=0 turns it off): a draw sends where its indices are and how many, not the indices. The graphics
// thread reads them later, so the game must not change or free them before the frame is drawn
extern int nv2a_pb_idxref_ok(void);
int d3d_index_ref = -1;

static int by_reference(uint32_t device, uint32_t indices, uint32_t count) {
	if (__builtin_expect(d3d_index_ref < 0, 0)) {
		const char *value = getenv("D3D_INDEX_REF");
		d3d_index_ref = !(value && value[0] == '0') && nv2a_pb_idxref_ok();
	}
	// Not in a recorded pushbuffer (flag 4), which is drawn again later on
	return d3d_index_ref && count >= 12 && !(MEM32(device + 8) & 4)
		&& (indices & 0x7FFFFFFF) + count * 2 <= 0x8000000;
}

// Where the positions of the draw being made are, for native.c's boxes (attribute 0 as the shader's declaration has it)
int d3d_positions(uint32_t *address, uint32_t *stride, uint32_t *format) {
	const uint32_t device = MEM32(DEVICE);
	const word *slot = (const word *)XBOX_PTR(MEM32(device + 0x794) + 0x14);
	const word *stream = (const word *)XBOX_PTR(STREAMS + slot[0] * 12);
	if (slot[2] == 2 || !stream[2])
		return 0;
	*stride = stream[0];
	*format = slot[2];
	*address = 0x80000000u | ((stream[0] * MEM32(device + 0x1C) + MEM32(stream[2] + 4) + slot[1] + stream[1]) & 0x7FFFFFFu);
	return 1;
}

// D3DDevice_DrawIndexedVertices(primitive, count, indices)
void sub_0025CBB0(void) {
	uint32_t esp = g_esp;
	uint32_t primitive = MEM32(esp + 4), count = MEM32(esp + 8), indices = MEM32(esp + 12);
	uint32_t device = MEM32(DEVICE);
	ENTER(0x25CBB0u);
	const uint8_t *from = (const uint8_t *)XBOX_PTR(indices);
	if (__builtin_expect(g_fifs_box_wanted, 0))
		fifs_box_draw(indices, count);
	int reference = by_reference(device, indices, count);
	if (!reference)
		prefetch(from, count * 2);

	flush_state(device, MEM32(device + 0x1C));
	MEM32(device + 8) |= 0x800;
	uint32_t put = begin(0x209);
	uint32_t *out = at(put);
	*out++ = 0x417FC;
	*out++ = primitive;
	put += 8;

	if (reference) {
		*out++ = 0x8FFF8;
		*out++ = indices;
		*out++ = count;
		put += 12;
	} else
		put = send_indices(device, put, from, count, &out);
	*out++ = 0x417FC;
	*out++ = 0;
	put += 8;

	uint32_t flags = MEM32(device + 8);
	MEM32(device) = put;
	MEM32(device + 8) = flags & 0xFFFFE7FF;
	g_eax = flags;
	g_ecx = device;
	g_edx = flags & 0xFFFFE7FF;
	if (flags & 0x1000) {
		push(1);
		call(sub_00251D70);
	}
	g_esp = esp + 16;
}

// D3D_CONST_MERGE (on by default on the console, 0 turns it off): constants that follow the ones
// just sent join their command, or go without a new load register, while the graphics thread has
// not been told of that command. The hardware moves on to the next register by itself
int d3d_const_merge = -1;
static uint32_t merge_end, merge_header, merge_reg, merge_kicked;
static volatile uint32_t *kicked;

static __attribute__((noinline)) void merge_start(void) {
#if defined(__vita__)
	const char *value = getenv("D3D_CONST_MERGE");
	d3d_const_merge = !(value && value[0] == '0');
#else
	d3d_const_merge = 0;
#endif
	kicked = (volatile uint32_t *)xbox_hostaddr(0xFD800040u);
}

// Vertex constants from a register on, 16 words to a command. Kept in the library's copy if asked
static void send_constants(uint32_t reg, uint32_t source, uint32_t words, int keep) {
	const uint8_t *from = (const uint8_t *)XBOX_PTR(source);
	uint8_t *copy = (uint8_t *)XBOX_PTR(CONSTANTS + reg * 16);
	uint32_t put = MEM32(PUT), limit = MEM32(LIMIT);
	g_ecx = reg;
	if (keep && __builtin_expect(source < CONSTANTS_END + 0x1000 && source + words * 4 > CONSTANTS, 0)) {
		// The library's own copy as the source: word by word, as the original
		for (uint32_t i = 0; i < words; i++)
			((word *)copy)[i] = ((const word *)from)[i];
		keep = 0;
	}
	if (__builtin_expect(put >= limit, 0)) {
		put = make_space();
		limit = MEM32(LIMIT);
		g_ecx = reg;
	}
	uint32_t *start = at(put), *out = start;
	*out++ = 0x41EA4;
	*out++ = reg;
	if (__builtin_expect(d3d_const_merge < 0, 0))
		merge_start();
	// 32 words to a command, the most the hardware takes, while there is room for them
	while (d3d_const_merge && words >= 32 && put + (uint32_t)(out - start) * 4 + 132 < limit) {
		__builtin_prefetch(from + 128);
		__builtin_prefetch(from + 160);
		*out++ = 0x800B80;
		copy64(out, keep ? copy : NULL, from);
		copy64(out + 16, keep ? copy + 64 : NULL, from + 64);
		copy += 128;
		out += 32;
		from += 128;
		words -= 32;
		if (!words) {
			MEM32(PUT) = put + (uint32_t)(out - start) * 4;
			g_eax = 0;
			return;
		}
	}
	while (words >= 16) {
		__builtin_prefetch(from + 128);
		*out++ = 0x400B80;
		copy64(out, keep ? copy : NULL, from);
		copy += 64;
		out += 16;
		from += 64;
		words -= 16;
		if (!words) {
			MEM32(PUT) = put + (uint32_t)(out - start) * 4;
			g_eax = 0;
			return;
		}
		uint32_t now = put + (uint32_t)(out - start) * 4;
		if (words >= 16 && __builtin_expect(now >= limit, 0)) {
			MEM32(PUT) = now;
			put = make_space();
			limit = MEM32(LIMIT);
			start = out = at(put);
		}
	}
	g_eax = *out++ = (words << 18) | 0xB80;
	copy_words(out, from, words);
	if (keep)
		copy_words(copy, from, words);
	MEM32(PUT) = put + (uint32_t)(out + words - start) * 4;
	g_ecx = 0;
}

// Room for constants that another thread will write (src/native.c): a command for every 32 words. NULL near the end of the buffer
uint8_t *d3d_room_for_constants(uint32_t reg, uint32_t words, uint8_t **copy) {
	const uint32_t put = MEM32(PUT), size = 8 + words * 4 + (words + 31) / 32 * 4;
	if (put + size + 256 >= MEM32(LIMIT) || d3d_const_merge != 1)
		return NULL;
	uint32_t *out = at(put);
	out[0] = 0x41EA4;
	out[1] = reg;
	*copy = MEM8(DEVICE_FLAGS) & 0x10 ? NULL : (uint8_t *)XBOX_PTR(CONSTANTS + reg * 16);
	MEM32(PUT) = put + size;
	return (uint8_t *)(out + 2);
}

// Same for exactly one or four constants, which the original sends as a single block
static inline void send_block(uint32_t reg, uint32_t source, uint32_t words) {
	uint32_t put;
	if (__builtin_expect(d3d_const_merge < 0, 0))
		merge_start();
	if (d3d_const_merge) {
		put = MEM32(PUT);
		if (put == merge_end && reg == merge_reg && *kicked == merge_kicked && put + words * 4 + 4 < MEM32(LIMIT)) {
			uint32_t *out = at(put), *header = at(merge_header), had = *header >> 18;
			const word *from = (const word *)XBOX_PTR(source);
			word *copy = (word *)XBOX_PTR(CONSTANTS + reg * 16);
			if (had + words <= 32)
				*header = ((had + words) << 18) | 0xB80;
			else {
				merge_header = put;
				*out++ = (words << 18) | 0xB80;
				put += 4;
			}
			if (words == 16)
				copy64(out, copy, from);
			else
				for (uint32_t i = 0; i < words; i++)
					copy[i] = out[i] = from[i];
			put += words * 4;
			MEM32(PUT) = merge_end = put;
			merge_reg = reg + words / 4;
			g_eax = put;
			g_ecx = CONSTANTS + reg * 16;
			g_edx = source;
			return;
		}
	}
	while (__builtin_expect((put = MEM32(PUT) + words * 4 + 12) >= MEM32(LIMIT), 0))
		make_space();
	MEM32(PUT) = put;
	uint32_t *out = at(put - words * 4 - 12);
	const word *from = (const word *)XBOX_PTR(source);
	word *copy = (word *)XBOX_PTR(CONSTANTS + reg * 16);
	out[0] = 0x41EA4;
	out[1] = reg;
	out[2] = (words << 18) | 0xB80;
	if (words == 16)
		copy64(out + 3, copy, from);
	else
		for (uint32_t i = 0; i < words; i++)
			copy[i] = out[3 + i] = from[i];
	if (d3d_const_merge) {
		merge_end = put;
		merge_header = put - words * 4 - 4;
		merge_reg = reg + words / 4;
		merge_kicked = *kicked;
	}
	g_eax = put;
	g_ecx = CONSTANTS + reg * 16;
	g_edx = source;
}

// D3DDevice_SetVertexShaderConstant1(register in ecx, data in edx)
void sub_00254B50(void) {
	uint32_t esp = g_esp;
	ENTER(0x254B50u);
	send_block(g_ecx, g_edx, 4);
	g_esp = esp + 4;
}

// D3DDevice_SetVertexShaderConstant4(register in ecx, data in edx)
void sub_00254BB0(void) {
	uint32_t esp = g_esp;
	ENTER(0x254BB0u);
	send_block(g_ecx, g_edx, 16);
	g_esp = esp + 4;
}

// D3DDevice_SetVertexShaderConstantNotInlineFast(register in ecx, data in edx, words)
void sub_00254C60(void) {
	uint32_t esp = g_esp;
	ENTER(0x254C60u);
	send_constants(g_ecx, g_edx, MEM32(esp + 4), 0);
	g_esp = esp + 8;
}

// D3DDevice_SetVertexShaderConstantNotInline(register in ecx, data in edx, words)
void sub_00254D40(void) {
	uint32_t esp = g_esp;
	ENTER(0x254D40u);
	send_constants(g_ecx, g_edx, MEM32(esp + 4), !(MEM8(DEVICE_FLAGS) & 0x10));
	g_esp = esp + 8;
}

// The engine's (register, data, constants). Leaves its arguments for the caller to drop
void sub_001A0790(void) {
	uint32_t esp = g_esp, reg = MEM32(esp + 4) + 0x60, count = MEM32(esp + 12);
	ENTER(0x1A0790u);
	g_edx = MEM32(esp + 8);
	if (count == 1)
		send_block(reg, g_edx, 4);
	else if (count == 4)
		send_block(reg, g_edx, 16);
	else
		send_constants(reg, g_edx, count * 4, !(MEM8(DEVICE_FLAGS) & 0x10));
	g_eax = MEM32(0x2F3B28);
	g_esp = esp + 4;
}

// Drops a reference held by the device
static inline void release(uint32_t resource, uint32_t fence) {
	MEM32(resource + 8) = fence;
	uint32_t common = MEM32(resource) - 0x80000;
	MEM32(resource) = common;
	g_ecx = g_edx = common;
	if (__builtin_expect(!(common & 0x78FFFF), 0)) {
		push(resource);
		call(sub_00257BE0);
	}
}

static inline void set_stream(uint32_t index, uint32_t buffer, uint32_t stride) {
	uint32_t device = MEM32(DEVICE);
	word *stream = (word *)XBOX_PTR(STREAMS + index * 12);
	if (buffer)
		MEM32(buffer) += 0x80000;
	if (stream[2])
		release(stream[2], MEM32(device + 0x2C));
	uint32_t dirty = MEM32(DIRTY) | (stream[0] == stride ? 0x40 : 0x70);
	stream[0] = stride;
	stream[2] = buffer;
	MEM32(DIRTY) = dirty;
	g_eax = stride;
	g_ecx = dirty;
}

// D3DDevice_SetStreamSource(stream, buffer, stride)
void sub_00254D80(void) {
	uint32_t esp = g_esp;
	ENTER(0x254D80u);
	set_stream(MEM32(esp + 4), MEM32(esp + 8), MEM32(esp + 12));
	g_esp = esp + 16;
}

// The engine's (stream, vertex buffer), which remembers the last one of each stream
void sub_001A07D0(void) {
	uint32_t esp = g_esp, index = MEM32(esp + 4), object = MEM32(esp + 8);
	uint32_t buffer = MEM32(object), stride = MEM32(object + 8);
	ENTER(0x1A07D0u);
	// Their reference counts are rarely in the cache: both on their way at once
	__builtin_prefetch((void *)XBOX_PTR(buffer), 1);
	__builtin_prefetch((void *)XBOX_PTR(((const word *)XBOX_PTR(STREAMS + index * 12))[2]), 1);
	g_eax = index;
	g_ecx = buffer;
	g_edx = object;
	if (MEM32(0x2F4A60 + index * 4) != buffer || MEM32(0x2F4AA0 + index * 4) != stride) {
		MEM32(0x2F4A60 + index * 4) = buffer;
		MEM32(0x2F4AA0 + index * 4) = stride;
		set_stream(index, buffer, stride);
	}
	g_esp = esp + 4;
}

// D3DDevice_SetTexture(stage, texture)
void sub_002538A0(void) {
	uint32_t esp = g_esp, stage = MEM32(esp + 4), texture = MEM32(esp + 8);
	uint32_t device = MEM32(DEVICE), old = MEM32(device + 0xF88 + stage * 4);
	ENTER(0x2538A0u);
	g_esp = esp - 20;
	if (old)
		release(old, MEM32(device + 0x2C));
	MEM32(device + 0xF88 + stage * 4) = texture;

	if (!texture) {
		uint32_t put = put_or_space(device);
		uint32_t *out = at(put);
		g_edx = out[0] = (stage << 6) + 0x41B0C;
		out[1] = 0;
		MEM32(device) = put + 8;
		MEM32(device + 0xC + stage * 4) = 0x80000000;
		g_eax = MEM32(DIRTY) |= 0x4800;
		g_esp = esp + 12;
		return;
	}

	MEM32(texture) += 0x80000;
	uint32_t put = put_or_space(device);
	uint32_t *start = at(put), *out = start;
	uint32_t format = MEM32(texture + 12), size = MEM32(texture + 16);
	*out++ = (stage << 6) + 0x81B00;
	g_edx = *out++ = MEM32(texture + 4);
	*out++ = format;
	if (size) {
		*out++ = (stage << 6) + 0x41B10;
		g_edx = *out++ = ((size >> 24) + 1) << 22;
		*out++ = (stage << 6) + 0x41B1C;
		*out++ = (((size & 0xFFF) + 1) << 16) | (((size >> 12) & 0xFFF) + 1);
	}

	// Only what the rest of the state depends on: color key, alpha and format class
	uint32_t kind = format & 0x20F4;
	g_eax = kind;
	g_ecx = MEM32(device + 0xC + stage * 4);
	if (g_ecx != kind) {
		if (kind & 0x2000) {
			kind &= ~0x2000u;
			if ((format & 0xFF00) >= 0x2A00 && (format & 0xFF00) <= 0x3100)
				kind |= 0x40000000;
		}
		MEM32(device + 0xC + stage * 4) = kind;
		g_ecx = MEM32(DIRTY) |= 0x4000;
		g_eax = old;
		if (!old) {
			*out++ = (stage << 6) + 0x41B0C;
			*out++ = MEM32(device + 0x774 + stage * 4);
			g_eax = MEM32(DIRTY) |= 0x800;
		}
	}
	MEM32(device) = put + (uint32_t)(out - start) * 4;
	g_esp = esp + 12;
}

// D3DDevice_LoadVertexShader(shader, address)
void sub_00254E10(void) {
	uint32_t esp = g_esp, shader = MEM32(esp + 4) - 1, address = MEM32(esp + 8);
	uint32_t device = MEM32(DEVICE);
	ENTER(0x254E10u);
	if (!(MEM8(device + 8) & 0x10)) {
		push(address);
		push(shader);
		call(sub_00254650);
	}
	uint32_t words = MEM32(shader + 12), put = begin(words + 2);
	uint32_t *out = at(put);
	out[0] = 0x41E9C;
	out[1] = address;
	copy_words(out + 2, at(shader + 0x114), words);
	MEM32(device) = put + words * 4 + 8;
	g_eax = put;
	g_ecx = 0;
	g_edx = put + words * 4 + 8;
	g_esp = esp + 12;
}

// D3DDevice_SetPixelShader(shader)
void sub_0025DF60(void) {
	uint32_t esp = g_esp, shader = MEM32(esp + 4);
	uint32_t device = MEM32(DEVICE), old = MEM32(device + 0x784), dirty = MEM32(DIRTY);
	ENTER(0x25DF60u);
	g_esp = esp - 16;
	MEM32(device + 0x784) = shader;
	if (!shader) {
		MEM32(DIRTY) = dirty | 0x4800 | (MEM32(device + 0x788) ? 0x2000 : 0);
		push(MEM32(0x261290));
		call(sub_002505B0);
		uint32_t put = put_or_space(device);
		g_edx = put;
		g_ecx = device;
		call(sub_00250C50);
		at(g_eax)[0] = 0x41E78;
		at(g_eax)[1] = 0x210000;
		MEM32(device) = g_eax += 8;
		g_ecx = old;
		g_esp = esp + 8;
		return;
	}

	uint32_t definition = MEM32(shader + 8);
	const word *d = (const word *)XBOX_PTR(definition);
	uint32_t final = d[9] | d[8];
	if (!final && MEM32(device + 0x788))
		dirty |= 0x2000;
	MEM32(DIRTY) = dirty | 0x4000;
	MEM32(device + 0x788) = final;
	MEM32(device + 0x78C) = d[59] & 0x100;
	MEM32(device + 0x790) = d[54];
	uint32_t put = put_or_space(device);
	if (!(MEM8(device + 8) & 0x10)) {
		copy_words(at(0x261040), d, 57);
		MEM32(0x261260) = d[54];
	}
	if (!old) {
		g_edx = put;
		g_ecx = device;
		call(sub_00250C50);
		put = g_eax;
	}
	uint32_t *out = at(put);
	out[0] = 0x200260;
	copy_words(out + 1, d, 8);
	out[9] = 0x800A60;
	copy_words(out + 10, d + 10, 32);
	out[42] = 0x417F8;
	out[43] = d[42];
	out[44] = 0x81E20;
	out[45] = d[43];
	out[46] = d[44];
	out[47] = 0x241E40;
	copy_words(out + 48, d + 45, 9);
	out[57] = 0x81E74;
	g_edx = out[58] = d[55];
	out[59] = d[56];
	put += 0xF0;
	g_ecx = old;
	if (final) {
		out[60] = 0x80288;
		g_edx = out[61] = d[8];
		out[62] = d[9];
		put += 12;
	}
	MEM32(device) = g_eax = put;
	g_esp = esp + 8;
}

// A color channel as the original's minps, maxps, mulps and cvtss2si. NaN takes the limit
static inline uint32_t channel(float value) {
	value = value < 1.0f ? value : 1.0f;
	value = value > 0.0f ? value : 0.0f;
	value *= 255.0f;
#if defined(__arm__)
	union { float f; uint32_t i; } r;
	__asm__("vcvtr.s32.f32 %0, %1" : "=t"(r.f) : "t"(value));
	return r.i;
#else
	return (uint32_t)(int32_t)nearbyintf(value);
#endif
}

// Sends the color to every combiner stage that names this register
static inline uint32_t *send_color(uint32_t *out, uint32_t used, uint32_t state, uint32_t method, uint32_t color, int stages) {
	for (int i = 0; i < stages; i++, used >>= 4, state += 4, method += 4)
		if (!(used & 15)) {
			MEM32(state) = color;
			*out++ = method;
			*out++ = color;
		}
	return out;
}

// D3DDevice_SetPixelShaderConstant(register, data, count)
void sub_0025E160(void) {
	uint32_t esp = g_esp, reg = MEM32(esp + 4), source = MEM32(esp + 8), count = MEM32(esp + 12);
	uint32_t device = MEM32(DEVICE), definition = MEM32(MEM32(device + 0x784) + 8);
	ENTER(0x25E160u);
	g_esp = esp - 24;
	g_ecx = definition;
	for (; count; count--, reg++, source += 16) {
		uint32_t color = channel(MEMF(source)) << 16 | channel(MEMF(source + 4)) << 8
			| channel(MEMF(source + 8)) | channel(MEMF(source + 12)) << 24;
		MEM32(device + 0x8E4 + reg * 4) = color;
		uint32_t put = put_or_space(device);
		uint32_t *start = at(put), *out = start;
		uint32_t mark = MEM32(0x2DBE30 + reg * 4);
		out = send_color(out, mark ^ MEM32(definition + 0xE4), 0x261068, 0x40A60, color, 8);
		out = send_color(out, mark ^ MEM32(definition + 0xE8), 0x261088, 0x40A80, color, 8);
		out = send_color(out, mark ^ MEM32(definition + 0xEC), 0x2610EC, 0x41E20, color, 2);
		if (!reg) {
			*out++ = 0xC181C;
			copy_words(out, at(source), 3);
			out += 3;
		}
		MEM32(device) = put + (uint32_t)(out - start) * 4;
		g_ecx = source + 16;
	}
	g_eax = 0;
	g_edx = device;
	g_esp = esp + 16;
}
