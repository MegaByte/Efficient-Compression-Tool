/*
Defined-behavior access to integer values at arbitrary byte offsets.
Fixed-size memcpy calls compile to the same unaligned instructions on ECT's
supported targets without violating alignment or aliasing rules.
*/

#ifndef ECT_UNALIGNED_H_
#define ECT_UNALIGNED_H_

#include <stdint.h>
#include <string.h>

static inline uint16_t ECTLoadU16(const void* p) {
  uint16_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}

static inline uint32_t ECTLoadLE24(const void* p) {
  const uint8_t* in = (const uint8_t*)p;
  return (uint32_t)in[0] | ((uint32_t)in[1] << 8)
       | ((uint32_t)in[2] << 16);
}

static inline uint32_t ECTLoadU32(const void* p) {
  uint32_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}

static inline uint64_t ECTLoadU64(const void* p) {
  uint64_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}

static inline void ECTStoreU16(void* p, uint16_t v) {
  memcpy(p, &v, sizeof(v));
}

static inline void ECTStoreU32(void* p, uint32_t v) {
  memcpy(p, &v, sizeof(v));
}

static inline void ECTStoreU64(void* p, uint64_t v) {
  memcpy(p, &v, sizeof(v));
}

static inline void ECTStoreLE32(void* p, uint32_t v) {
  unsigned char* out = (unsigned char*)p;
  out[0] = (unsigned char)v;
  out[1] = (unsigned char)(v >> 8);
  out[2] = (unsigned char)(v >> 16);
  out[3] = (unsigned char)(v >> 24);
}

#endif /* ECT_UNALIGNED_H_ */
