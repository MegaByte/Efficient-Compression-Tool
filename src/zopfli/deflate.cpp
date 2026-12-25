/*
Copyright 2011 Google Inc. All Rights Reserved.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.

Author: lode.vandevenne@gmail.com (Lode Vandevenne)
Author: jyrki.alakuijala@gmail.com (Jyrki Alakuijala)
*/

/*Modified by Felix Hanau*/

#include "deflate.h"

#include <assert.h>
#include <stdint.h>

#include <algorithm>

#include "blocksplitter.h"
#include "lz77.h"
#include "refine.h"
#include "squeeze.h"
#include "tree.h"
#include "../parallel.h"

namespace {

class BitWriter {
 public:
  void Write(unsigned value, unsigned numbits) {
    buffer_ |= (uint64_t)value << used_;
    for (used_ += numbits; used_ >= 8; used_ -= 8) {
      bytes_.push_back((unsigned char)buffer_);
      buffer_ >>= 8;
    }
  }

  /* Adds zeros up to the end of the byte. */
  void Align() { Write(0, (8 - used_) & 7); }

  /* Only after Align(). */
  void WriteBytes(const unsigned char* in, size_t size) { bytes_.insert(bytes_.end(), in, in + size); }

  std::vector<unsigned char>& bytes() { return bytes_; }

 private:
  std::vector<unsigned char> bytes_;
  uint64_t buffer_ = 0;
  unsigned used_ = 0;
};

/* Sets the codes for the lengths. Deflate needs their bits in the reverse order. */
void GetCodes(const unsigned* lengths, unsigned n, unsigned* codes) {
  unsigned counts[16] = {0};
  unsigned next[16] = {0};
  for (unsigned i = 0; i < n; i++) counts[lengths[i]]++;
  counts[0] = 0;
  for (unsigned length = 1; length < 16; length++) next[length] = (next[length - 1] + counts[length - 1]) << 1;
  for (unsigned i = 0; i < n; i++) {
    unsigned code = lengths[i] ? next[lengths[i]]++ : 0;
    codes[i] = 0;
    for (unsigned bit = 0; bit < lengths[i]; bit++, code >>= 1) codes[i] = codes[i] << 1 | (code & 1);
  }
}

void WriteTree(const TreeEncoding& tree, BitWriter* writer) {
  unsigned codes[19];
  GetCodes(tree.lengths, 19, codes);
  writer->Write(tree.hlit, 5);
  writer->Write(tree.hdist, 5);
  writer->Write(tree.hclen, 4);
  for (unsigned i = 0; i < tree.hclen + 4; i++) writer->Write(tree.lengths[kCodeLengthOrder[i]], 3);
  for (unsigned i = 0; i < tree.numsymbols; i++) {
    const unsigned symbol = tree.symbols[i];
    writer->Write(codes[symbol], tree.lengths[symbol]);
    if (symbol >= 16) writer->Write(tree.extra[i], symbol == 16 ? 2 : symbol == 17 ? 3 : 7);
  }
}

void WriteBlock(const Block& block, bool final, BitWriter* writer) {
  writer->Write(final, 1);
  writer->Write(block.fixed ? 1 : 2, 2);
  if (!block.fixed) WriteTree(block.tree, writer);

  unsigned litlens[kNumLitLens];
  unsigned dists[kNumDists];
  const CodeLengths& lengths = block.lengths;
  GetCodes(lengths.litlens, kNumLitLens, litlens);
  GetCodes(lengths.dists, kNumDists, dists);
  for (const LZ77Token t : block.tokens) {
    const unsigned symbol = t.dist ? GetLengthSymbol(t.litlen) : t.litlen;
    assert(lengths.litlens[symbol]);
    writer->Write(litlens[symbol], lengths.litlens[symbol]);
    if (!t.dist) continue;
    writer->Write(GetLengthExtraBitsValue(t.litlen), GetLengthExtraBits(t.litlen));
    const unsigned dist = GetDistSymbol(t.dist);
    assert(lengths.dists[dist]);
    writer->Write(dists[dist], lengths.dists[dist]);
    writer->Write(GetDistExtraBitsValue(t.dist), GetDistExtraBits(t.dist));
  }
  writer->Write(litlens[256], lengths.litlens[256]);
}

enum { MAX_STORED = 65535 };

/* The size of blocks without compression, in the worst case for the alignment. */
size_t GetStoredSize(size_t size) {
  return size * 8 + (size + MAX_STORED - 1) / MAX_STORED * 40;
}

void WriteStored(const unsigned char* in, size_t size, bool final, BitWriter* writer) {
  while (size) {
    const unsigned part = std::min<size_t>(size, MAX_STORED);
    size -= part;
    writer->Write(final && !size, 3);
    writer->Align();
    writer->Write(part | (part ^ 0xFFFF) << 16, 32);
    writer->WriteBytes(in, part);
    in += part;
  }
}

/* Finds the tokens for a block of the input. For state and last, see OptimalParse. */
Block ParseBlock(const ZopfliOptions& options, const unsigned char* in, const InputBlock& input, ParserState* state, bool last) {
  Block block;
  const size_t size = input.end - input.start;
  block.start = input.start;
  if (size <= options.skipdynamic) {
    block.tokens = OptimalParseFixed(in, input.start, input.end, state, last);
    return block;
  }
  block.tokens = OptimalParse(options, in, input.start, input.end, input.stats, state, last);
  /* The fixed code can be better for few symbols. */
  if (block.tokens.size() < options.trystatic) {
    LZ77Store fixed = OptimalParseFixed(in, input.start, input.end, 0, true);
    if (GetFixedBlockSize(fixed.data(), fixed.size()) <=
        GetDynamicBlockSize(block.tokens.data(), block.tokens.size(), options.searchext)) {
      block.tokens.swap(fixed);
    }
  }
  return block;
}

/* Writes blocks that end at the position end. The last one ends at insize. */
void WriteBlocks(const std::vector<Block>& blocks, const unsigned char* in, size_t end, size_t insize, BitWriter* writer) {
  for (size_t i = 0; i < blocks.size(); i++) {
    const Block& block = blocks[i];
    const size_t blockend = i + 1 < blocks.size() ? blocks[i + 1].start : end;
    assert(VerifyLZ77(block.tokens.data(), block.tokens.size(), in, block.start, blockend));
    if (GetStoredSize(blockend - block.start) < block.size) {
      WriteStored(&in[block.start], blockend - block.start, blockend == insize, writer);
    } else {
      WriteBlock(block, blockend == insize, writer);
    }
  }
}

}  // namespace

std::vector<unsigned char> ZopfliDeflate(const ZopfliOptions& options, const unsigned char* in, size_t insize) {
  BitWriter writer;
  if (!insize) {
    writer.Write(1 | 1 << 1, 10);
    writer.Align();
    return writer.bytes();
  }

  const unsigned threads = insize < options.noblocksplit ? 1 : std::max(options.multithreading, 1u);
  size_t splitsize = ZOPFLI_MASTER_BLOCK_SIZE;
  if (!options.isPNG && options.numiterations == 1) splitsize /= 5;
  /* With threads, there is only one part, so that they always have work. */
  const size_t partsize = threads > 1 ? insize : splitsize;

  for (size_t start = 0; start < insize; start += std::min(partsize, insize - start)) {
    const size_t end = start + std::min(partsize, insize - start);
    std::vector<Block> blocks;
    for (unsigned round = 0; round <= options.twice; round++) {
      /* Split according to a fast parser, and then according to the previous round. */
      std::vector<std::vector<InputBlock> > split((end - start + splitsize - 1) / splitsize);
      RunJobs(split.size(), threads, [&](size_t i) {
        const size_t from = start + i * splitsize;
        const size_t to = std::min(end, from + splitsize);
        if (!round) {
          split[i] = SplitInput(options, LZ77Symbols(options, in, from, to), from, to);
        } else {
          LZ77Store tokens;
          for (const Block& block : blocks) {
            if (block.start >= from && block.start < to) tokens.insert(tokens.end(), block.tokens.begin(), block.tokens.end());
          }
          split[i] = SplitInput(options, LZ77Symbols(tokens.data(), tokens.size()), from, to);
        }
      });
      std::vector<InputBlock> inputs;
      for (const std::vector<InputBlock>& s : split) inputs.insert(inputs.end(), s.begin(), s.end());

      /* Without threads, each block can use what is known from the previous one. */
      ParserState state;
      std::vector<Block> parsed(inputs.size());
      RunJobs(inputs.size(), threads, [&](size_t i) {
        parsed[i] = ParseBlock(options, in, inputs[i], threads > 1 ? 0 : &state, i + 1 == inputs.size());
        assert(VerifyLZ77(parsed[i].tokens.data(), parsed[i].tokens.size(), in, inputs[i].start, inputs[i].end));
      });
      blocks.swap(parsed);
    }

    RefineBlocks(options, in, &blocks);
    WriteBlocks(blocks, in, end, insize, &writer);
  }
  writer.Align();
  return std::move(writer.bytes());
}

std::vector<unsigned char> ZopfliDeflate(const ZopfliOptions& options, const unsigned char* in, size_t insize, const LZ77Store& tokens) {
  if (tokens.empty()) return ZopfliDeflate(options, in, insize);
  std::vector<size_t> splits = SplitTokens(options, LZ77Symbols(tokens.data(), tokens.size()));
  splits.push_back(tokens.size());
  std::vector<Block> blocks(splits.size());
  size_t token = 0, start = 0;
  for (size_t i = 0; i < splits.size(); i++) {
    blocks[i].start = start;
    blocks[i].tokens.assign(tokens.begin() + token, tokens.begin() + splits[i]);
    start += GetByteSize(blocks[i].tokens.data(), blocks[i].tokens.size());
    token = splits[i];
  }
  assert(start == insize);
  RefineBlocks(options, in, &blocks);
  BitWriter writer;
  WriteBlocks(blocks, in, insize, insize, &writer);
  writer.Align();
  return std::move(writer.bytes());
}
