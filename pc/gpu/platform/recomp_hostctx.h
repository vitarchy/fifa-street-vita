/* recomp_hostctx.h -- guest address translation the Vita port's renderer expects,
 * on top of xboxrecomp 0.19's single flat offset
 */
#ifndef RECOMP_HOSTCTX_H
#define RECOMP_HOSTCTX_H

#include <stddef.h>
#include <stdint.h>

extern ptrdiff_t xbox_GetMemoryOffset(void);
#define XBOX_HOSTPTR(va) ((uint8_t *)((uintptr_t)xbox_GetMemoryOffset() + (uint32_t)(va)))

#endif
