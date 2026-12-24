/* arm_neon.h -- The NEON operations native.c uses, one lane at a time, so its console path runs on the PC */

#ifndef NEON_ON_PC_H
#define NEON_ON_PC_H

#include <stdint.h>
#include <string.h>

typedef float float32x4_t __attribute__((vector_size(16)));
typedef float float32x2_t __attribute__((vector_size(8)));
typedef uint32_t uint32x4_t __attribute__((vector_size(16)));
typedef uint8_t uint8x16_t __attribute__((vector_size(16)));
typedef uint64_t uint64x1_t __attribute__((vector_size(8)));
typedef struct { float32x4_t val[4]; } float32x4x4_t;

static inline uint8x16_t vld1q_u8(const uint8_t *p) { uint8x16_t v; memcpy(&v, p, 16); return v; }
static inline void vst1q_u8(uint8_t *p, uint8x16_t v) { memcpy(p, &v, 16); }
#define vreinterpretq_f32_u8(v) ((float32x4_t)(v))
#define vreinterpretq_u8_f32(v) ((uint8x16_t)(v))
#define vreinterpretq_u32_f32(v) ((uint32x4_t)(v))
#define vreinterpret_f32_u64(v) ((float32x2_t)(v))
#define vcreate_u64(x) ((uint64x1_t){ x })
#define vdupq_n_f32(x) ((float32x4_t){ x, x, x, x })
#define vdup_n_f32(x) ((float32x2_t){ x, x })
#define vaddq_f32(a, b) ((a) + (b))
#define vsubq_f32(a, b) ((a) - (b))
#define vmulq_f32(a, b) ((a) * (b))
#define vmulq_lane_f32(a, b, n) ((a) * (b)[n])
#define vmlaq_lane_f32(r, a, b, n) ((r) + (a) * (b)[n])
#define vcvtq_f32_u32(v) __builtin_convertvector(v, float32x4_t)
static inline float32x2_t vget_low_f32(float32x4_t v) { return (float32x2_t){ v[0], v[1] }; }
static inline float32x2_t vget_high_f32(float32x4_t v) { return (float32x2_t){ v[2], v[3] }; }
static inline float32x4_t vcombine_f32(float32x2_t a, float32x2_t b) { return (float32x4_t){ a[0], a[1], b[0], b[1] }; }
static inline float32x2_t vrev64_f32(float32x2_t v) { return (float32x2_t){ v[1], v[0] }; }
// From lane n of the two together
#define vext_f32(a, b, n) ((n) ? (float32x2_t){ (a)[1], (b)[0] } : (a))
static inline void store_lane(float *p, float32x4_t v, int n) { float f = v[n]; memcpy(p, &f, 4); }
#define vst1q_lane_f32 store_lane
static inline float32x4x4_t vld4q_f32(const float *p) {
	float32x4x4_t r;
	for (int i = 0; i < 16; i++) {
		float f;
		memcpy(&f, p + i, 4);
		r.val[i & 3][i >> 2] = f;
	}
	return r;
}

// Whole numbers
typedef int32_t int32x4_t __attribute__((vector_size(16)));
typedef int32_t int32x2_t __attribute__((vector_size(8)));
typedef int64_t int64x2_t __attribute__((vector_size(16)));
typedef int16_t int16x8_t __attribute__((vector_size(16)));
typedef uint16_t uint16x8_t __attribute__((vector_size(16)));
typedef uint8_t uint8x8_t __attribute__((vector_size(8)));
typedef struct { int32x4_t val[2]; } int32x4x2_t;
typedef struct { uint16x8_t val[2]; } uint16x8x2_t;
typedef struct { uint8x16_t val[2]; } uint8x16x2_t;
typedef struct { uint8x16_t val[4]; } uint8x16x4_t;
#define vreinterpretq_s32_u8(v) ((int32x4_t)(v))
#define vreinterpretq_u8_s32(v) ((uint8x16_t)(v))
#define vreinterpretq_u8_u32(v) ((uint8x16_t)(v))
#define vreinterpretq_u8_u16(v) ((uint8x16_t)(v))
#define vreinterpretq_s16_u16(v) ((int16x8_t)(v))
#define vdupq_n_u32(x) ((uint32x4_t){ x, x, x, x })
#define vdupq_n_u16(x) ((uint16x8_t){ x, x, x, x, x, x, x, x })
#define vdupq_n_s16(x) ((int16x8_t){ x, x, x, x, x, x, x, x })
#define vdup_n_u8(x) ((uint8x8_t){ x, x, x, x, x, x, x, x })
static inline int32x4_t vaddq_s32(int32x4_t a, int32x4_t b) { return (int32x4_t)((uint32x4_t)a + (uint32x4_t)b); }
static inline int32x4_t vsubq_s32(int32x4_t a, int32x4_t b) { return (int32x4_t)((uint32x4_t)a - (uint32x4_t)b); }
static inline int32x2_t vget_low_s32(int32x4_t v) { return (int32x2_t){ v[0], v[1] }; }
static inline int32x2_t vget_high_s32(int32x4_t v) { return (int32x2_t){ v[2], v[3] }; }
static inline int32x4_t vcombine_s32(int32x2_t a, int32x2_t b) { return (int32x4_t){ a[0], a[1], b[0], b[1] }; }
static inline int32x4_t vld1q_s32(const int32_t *p) { int32x4_t v; memcpy(&v, p, 16); return v; }
#define vmull_lane_s32(a, b, n) ((int64x2_t){ (int64_t)(a)[0] * (b)[n], (int64_t)(a)[1] * (b)[n] })
// Rounds, shifts and keeps the low half; the sum does not overflow in the processor
static inline int32x2_t vrshrn_n_s64(int64x2_t v, int n) {
	int32x2_t r;
	for (int i = 0; i < 2; i++)
		r[i] = (int32_t)(uint32_t)(uint64_t)(((__int128)v[i] + ((__int128)1 << (n - 1))) >> n);
	return r;
}
static inline int32x4x2_t vtrnq_s32(int32x4_t a, int32x4_t b) {
	return (int32x4x2_t){ { { a[0], b[0], a[2], b[2] }, { a[1], b[1], a[3], b[3] } } };
}
static inline uint8x8_t vld1_u8(const uint8_t *p) { uint8x8_t v; memcpy(&v, p, 8); return v; }
static inline void vst1_u8(uint8_t *p, uint8x8_t v) { memcpy(p, &v, 8); }
#define vmovl_u8(v) __builtin_convertvector(v, uint16x8_t)
#define vmovn_u16(v) __builtin_convertvector(v, uint8x8_t)
static inline uint16x8_t vaddq_u16(uint16x8_t a, uint16x8_t b) { return a + b; }
static inline int16x8_t vaddq_s16(int16x8_t a, int16x8_t b) { return (int16x8_t)((uint16x8_t)a + (uint16x8_t)b); }
static inline int16x8_t vshlq_n_s16(int16x8_t v, int n) { return (int16x8_t)((uint16x8_t)v << n); }
static inline int16x8_t vshrq_n_s16(int16x8_t v, int n) { return v >> n; }
static inline uint16x8_t vceqq_s16(int16x8_t a, int16x8_t b) { return (uint16x8_t)(a == b); }
static inline uint8x8_t vbsl_u8(uint8x8_t mask, uint8x8_t a, uint8x8_t b) { return (mask & a) | (~mask & b); }
static inline uint8x8_t vqmovun_s16(int16x8_t v) {
	uint8x8_t r;
	for (int i = 0; i < 8; i++)
		r[i] = v[i] < 0 ? 0 : v[i] > 255 ? 255 : v[i];
	return r;
}
static inline uint16x8x2_t vzipq_u16(uint16x8_t a, uint16x8_t b) {
	return (uint16x8x2_t){ { { a[0], b[0], a[1], b[1], a[2], b[2], a[3], b[3] }, { a[4], b[4], a[5], b[5], a[6], b[6], a[7], b[7] } } };
}
static inline uint16x8x2_t vld2q_u16(const uint16_t *p) {
	uint16x8x2_t r;
	for (int i = 0; i < 16; i++) {
		uint16_t v;
		memcpy(&v, (const uint8_t *)p + i * 2, 2);
		r.val[i & 1][i >> 1] = v;
	}
	return r;
}
static inline uint8x16x2_t vld2q_u8(const uint8_t *p) {
	uint8x16x2_t r;
	for (int i = 0; i < 32; i++)
		r.val[i & 1][i >> 1] = p[i];
	return r;
}
static inline void vst4q_u8(uint8_t *p, uint8x16x4_t v) {
	uint8_t b[64];
	for (int i = 0; i < 64; i++)
		b[i] = v.val[i & 3][i >> 2];
	memcpy(p, b, 64);
}

// Comparisons, and the rest the pieces off the screen need
typedef uint32_t uint32x2_t __attribute__((vector_size(8)));
typedef uint16_t uint16x4_t __attribute__((vector_size(8)));
typedef struct { float32x4_t val[2]; } float32x4x2_t;
static inline float32x4_t vld1q_f32(const float *p) { float32x4_t v; memcpy(&v, p, 16); return v; }
static inline uint32x4_t vld1q_u32(const uint32_t *p) { uint32x4_t v; memcpy(&v, p, 16); return v; }
static inline void vst1_u16(uint16_t *p, uint16x4_t v) { memcpy(p, &v, 8); }
static inline void vst4q_f32(float *p, float32x4x4_t v) {
	for (int i = 0; i < 16; i++) {
		float f = v.val[i & 3][i >> 2];
		memcpy(p + i, &f, 4);
	}
}
static inline float32x4x2_t vtrnq_f32(float32x4_t a, float32x4_t b) {
	return (float32x4x2_t){ { { a[0], b[0], a[2], b[2] }, { a[1], b[1], a[3], b[3] } } };
}
#define vreinterpretq_u32_u8(v) ((uint32x4_t)(v))
#define vcgtq_f32(a, b) ((uint32x4_t)((a) > (b)))
#define vcltq_f32(a, b) ((uint32x4_t)((a) < (b)))
#define vandq_u32(a, b) ((a) & (b))
#define vorrq_u32(a, b) ((a) | (b))
#define veorq_u32(a, b) ((a) ^ (b))
#define vorr_u32(a, b) ((a) | (b))
#define vabsq_f32(v) ((float32x4_t)((uint32x4_t)(v) & 0x7FFFFFFF))
#define vmovn_u32(v) __builtin_convertvector(v, uint16x4_t)
static inline uint32x2_t vget_low_u32(uint32x4_t v) { return (uint32x2_t){ v[0], v[1] }; }
static inline uint32x2_t vget_high_u32(uint32x4_t v) { return (uint32x2_t){ v[2], v[3] }; }
#define vget_lane_u32(v, n) ((v)[n])
#define vget_lane_f32(v, n) ((v)[n])
static inline float32x2_t vpmin_f32(float32x2_t a, float32x2_t b) {
	return (float32x2_t){ a[0] < a[1] ? a[0] : a[1], b[0] < b[1] ? b[0] : b[1] };
}

#endif
