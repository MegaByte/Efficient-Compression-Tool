//
//  treesearch.h
//  Efficient Compression Tool
//

#ifndef ZOPFLI_TREESEARCH_H_
#define ZOPFLI_TREESEARCH_H_

#include "tree.h"

/*
Looks for code lengths that make a block smaller, considering the size of the symbols and
of the encoded lengths at the same time. tree is the encoding of the lengths. If there are
better ones, this changes both and returns true.
The counts of all symbols without a code have to be 0.
*/
bool ImproveCodeLengths(const SymbolCounts& counts, bool applecompat, CodeLengths* lengths, TreeEncoding* tree);

#endif  /* ZOPFLI_TREESEARCH_H_ */
