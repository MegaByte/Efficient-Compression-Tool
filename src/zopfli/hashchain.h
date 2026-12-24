/*
 LZ4 HC - High Compression Mode of LZ4
 Copyright (C) 2011-2015, Yann Collet.
 BSD 2-Clause License (http://www.opensource.org/licenses/bsd-license.php)
 Redistribution and use in source and binary forms, with or without
 modification, are permitted provided that the following conditions are
 met:
 * Redistributions of source code must retain the above copyright
 notice, this list of conditions and the following disclaimer.
 * Redistributions in binary form must reproduce the above
 copyright notice, this list of conditions and the following disclaimer
 in the documentation and/or other materials provided with the
 distribution.
 THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 You can contact the author at :
 - LZ4 source repository : https://github.com/Cyan4973/lz4
 - LZ4 public forum : https://groups.google.com/forum/#!forum/lz4c
 */

/*Modified by Felix Hanau*/

#ifndef ZOPFLI_HASHCHAIN_H_
#define ZOPFLI_HASHCHAIN_H_

#include <stdint.h>
#include <string.h>

#include "match.h"

/* Finds earlier positions with the same first kBytes (3 or 4) bytes, except for hash
collisions, at distances below 1 << kWindowLog. Large, so not for the stack. */
template <unsigned kBytes, unsigned kWindowLog, unsigned kHashLog>
class HashChain {
 public:
  explicit HashChain(const unsigned char* base) : base_(base), next_(kWindow) {
    memset(heads_, 0, sizeof(heads_));
    memset(deltas_, 0xFF, sizeof(deltas_));
  }

  /* Adds all positions before p. */
  void InsertUpTo(const unsigned char* p) {
    const uint32_t end = Index(p);
    if (end - next_ > kMaxDist) next_ = end - kMaxDist;
    for (; next_ < end; next_++) {
      uint32_t& head = heads_[Hash(Pointer(next_))];
      const uint32_t delta = next_ - head;
      deltas_[next_ & kMaxDist] = (uint16_t)(delta > kMaxDist ? kMaxDist : delta);
      head = next_;
    }
  }

  /* Positions are used as indexes that start at kWindow, so that 0 is before all of them. */
  uint32_t Index(const unsigned char* p) const { return (uint32_t)(p - base_) + kWindow; }
  const unsigned char* Pointer(uint32_t index) const { return base_ + (index - kWindow); }

  /* The first index that is close enough to p. */
  uint32_t Limit(const unsigned char* p) const {
    const uint32_t index = Index(p);
    return index < 2 * kWindow ? kWindow : index - kMaxDist;
  }

  /* The last added position for the bytes at p, and the one before another one. */
  uint32_t Last(const unsigned char* p) const { return heads_[Hash(p)]; }
  uint32_t Previous(uint32_t index) const { return index - deltas_[index & kMaxDist]; }

 private:
  static constexpr uint32_t kWindow = 1u << kWindowLog;
  static constexpr uint32_t kMaxDist = kWindow - 1;

  static uint32_t Hash(const unsigned char* p) {
    return HashBytes(kBytes == 3 ? ECTLoadLE24(p) : ECTLoadU32(p)) >> (32 - kHashLog);
  }

  uint32_t heads_[1u << kHashLog];
  uint16_t deltas_[kWindow];
  const unsigned char* base_;
  uint32_t next_;
};

#endif  /* ZOPFLI_HASHCHAIN_H_ */
