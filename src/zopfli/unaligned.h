/*
Defined-behaviour unaligned memory access.

The LZ77 match finders and the bit writer deliberately read (and on x86 write)
32/64-bit words at arbitrary byte offsets. Spelling that as *(uint64_t*)p is
undefined behaviour: it violates the type's alignment requirement, and UBSan
reports it on every call. memcpy of a fixed, sizeof-known length is the
well-defined way to say the same thing - every compiler that matters lowers
these to the single unaligned load/store instruction the cast produced, so this
is a correctness fix with no code-generation cost.

Only for little-endian hosts, exactly as the original casts were: the values are
used as raw byte-window comparisons and hash inputs.
*/

#ifndef ZOPFLI_UNALIGNED_H_
#define ZOPFLI_UNALIGNED_H_

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline uint32_t ZopfliLoadU32(const void* p) {
  uint32_t v;
  memcpy(&v, p, sizeof v);
  return v;
}

static inline uint64_t ZopfliLoadU64(const void* p) {
  uint64_t v;
  memcpy(&v, p, sizeof v);
  return v;
}

static inline void ZopfliStoreU32(void* p, uint32_t v) {
  memcpy(p, &v, sizeof v);
}

#ifdef __cplusplus
}
#endif

#endif /* ZOPFLI_UNALIGNED_H_ */
