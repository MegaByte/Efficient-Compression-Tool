//
//  huffman.h
//  Efficient Compression Tool
//

#ifndef ZOPFLI_HUFFMAN_H_
#define ZOPFLI_HUFFMAN_H_

#include <stddef.h>

/*
Calculates the lengths of the best Huffman code with a limit for the length.
counts: how often each of the n symbols occurs, 288 at most. Those that do not occur get the
length 0, and a single symbol gets 1.
maxbits: the limit, up to 15. There must be enough codes of this length for all symbols.
*/
void GetHuffmanCode(const size_t* counts, unsigned n, unsigned maxbits, unsigned* lengths);

#endif  /* ZOPFLI_HUFFMAN_H_ */
