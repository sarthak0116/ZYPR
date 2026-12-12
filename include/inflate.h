/*
 * inflate.h - a DEFLATE decompressor (RFC 1951), written from scratch.
 */
#ifndef INFLATE_H
#define INFLATE_H

#include <stddef.h>
#include <stdint.h>

/*
 * Decompress the raw DEFLATE stream in[0 .. in_len) into out[0 .. out_cap).
 *
 * Returns 0 on success and stores the number of bytes written in *out_len.
 * Returns -1 if the stream is corrupt, ends too early, or does not fit in out.
 */
int inflate(const uint8_t *in, size_t in_len,
            uint8_t *out, size_t out_cap, size_t *out_len);

#endif
