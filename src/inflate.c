/*
 * inflate.c - a DEFLATE decompressor (RFC 1951), written from scratch.
 *
 * A DEFLATE stream is a list of blocks. Each block starts with 3 bits:
 *
 *     BFINAL  1 bit   1 if this is the last block
 *     BTYPE   2 bits  0 = stored: raw bytes, no compression
 *                     1 = compressed with the fixed Huffman codes
 *                     2 = compressed with Huffman codes sent in the block
 *                     3 = invalid
 *
 * A compressed block is a list of symbols. Symbols 0..255 are literal
 * bytes, 256 ends the block, and 257..285 start an LZ77 back-reference:
 * "copy LENGTH bytes from DISTANCE bytes back in the output".
 */

#include "inflate.h"

#include <string.h>

#define MAX_CODE_BITS  15   /* no Huffman code is longer than 15 bits */
#define NUM_LITLEN     288  /* literal/length symbols (286 used, 2 reserved) */
#define NUM_DIST       30   /* distance symbols */
#define NUM_CODELEN    19   /* code-length symbols, used in dynamic headers */
#define END_OF_BLOCK   256

/* Everything the decoder needs: where it is in the input and the output. */
typedef struct {
    const uint8_t *in;
    size_t   in_len;
    size_t   in_pos;     /* next input byte to load into bitbuf */
    uint32_t bitbuf;     /* loaded bits not used yet; the next bit is bit 0 */
    int      bitcount;   /* how many bits bitbuf holds */
    int      overrun;    /* set when we try to read past the end of the input */

    uint8_t *out;
    size_t   out_cap;
    size_t   out_len;
} Inflater;

/* ------------------------------------------------------------------------ */
/* Bit reader                                                                */
/* ------------------------------------------------------------------------ */

/*
 * Read n bits (0..16) and return them as a number.
 *
 * DEFLATE uses the bits of each byte from the lowest bit up, and stores
 * numbers lowest bit first. So we add each new byte above the bits we
 * already have, and take bits off the bottom.
 *
 * At the end of the input we add zero bits and set s->overrun, so the
 * callers can stop instead of reading memory that is not there.
 */
static uint32_t get_bits(Inflater *s, int n)
{
    while (s->bitcount < n) {
        uint32_t byte = 0;
        if (s->in_pos < s->in_len)
            byte = s->in[s->in_pos++];
        else
            s->overrun = 1;
        s->bitbuf |= byte << s->bitcount;
        s->bitcount += 8;
    }

    uint32_t value = s->bitbuf & ((1u << n) - 1);
    s->bitbuf >>= n;
    s->bitcount -= n;
    return value;
}

/* ------------------------------------------------------------------------ */
/* Huffman codes                                                             */
/* ------------------------------------------------------------------------ */

/*
 * A canonical Huffman code (RFC 1951 section 3.2.2).
 *
 * In a canonical code, the codes of one length are consecutive numbers,
 * shorter codes come first, and symbols of the same length are in symbol
 * order. So the code length of each symbol is enough to rebuild the code,
 * and we only need two tables to decode it:
 *
 *     count[len]  how many symbols have a code of this length
 *     symbol[]    the symbols, sorted by code length and then by value
 */
typedef struct {
    uint16_t count[MAX_CODE_BITS + 1];
    uint16_t symbol[NUM_LITLEN];
} Huffman;

/*
 * Build a Huffman code from the code length of each symbol (0 = not used).
 * Returns -1 if the lengths ask for more codes than can exist, else 0.
 */
static int build_huffman(Huffman *h, const uint8_t *lengths, int num_symbols)
{
    memset(h->count, 0, sizeof h->count);
    for (int sym = 0; sym < num_symbols; sym++)
        h->count[lengths[sym]]++;
    h->count[0] = 0;  /* symbols with length 0 have no code */

    /* Each extra bit doubles the number of possible codes. If one length
       uses more codes than are still free, the lengths are invalid. */
    int codes_left = 1;
    for (int len = 1; len <= MAX_CODE_BITS; len++) {
        codes_left = codes_left * 2 - h->count[len];
        if (codes_left < 0)
            return -1;
    }

    /* offset[len] = where the symbols with this code length start in symbol[] */
    int offset[MAX_CODE_BITS + 1];
    offset[1] = 0;
    for (int len = 1; len < MAX_CODE_BITS; len++)
        offset[len + 1] = offset[len] + h->count[len];

    for (int sym = 0; sym < num_symbols; sym++)
        if (lengths[sym] != 0)
            h->symbol[offset[lengths[sym]]++] = (uint16_t)sym;

    return 0;
}

/*
 * Read one Huffman-coded symbol.
 *
 * Huffman codes are sent first bit first, so we read one bit at a time
 * and add it to the end of `code`. At each length the codes are the
 * numbers first .. first + count - 1. If `code` is one of them we have
 * our symbol; if not, the first code of the next length is
 * (first + count) * 2, and we read another bit.
 *
 * Returns the symbol, or -1 if the bits are not a valid code.
 */
static int decode_symbol(Inflater *s, const Huffman *h)
{
    int code  = 0;  /* the bits read so far */
    int first = 0;  /* the first code of the current length */
    int index = 0;  /* where the symbols of the current length start */

    for (int len = 1; len <= MAX_CODE_BITS; len++) {
        code |= (int)get_bits(s, 1);
        int count = h->count[len];
        if (code - first < count)
            return h->symbol[index + (code - first)];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

/* ------------------------------------------------------------------------ */
/* Block types                                                               */
/* ------------------------------------------------------------------------ */

/*
 * Stored block (BTYPE 0). Skip to the next byte boundary, then read
 *
 *     LEN   2 bytes   how many raw bytes follow
 *     NLEN  2 bytes   LEN with every bit flipped, as a check
 *     LEN raw bytes, copied to the output as they are
 */
static int stored_block(Inflater *s)
{
    /* get_bits never keeps a whole byte in bitbuf. The bits left are the
       rest of the current byte, which we skip. */
    s->bitbuf = 0;
    s->bitcount = 0;

    if (s->in_len - s->in_pos < 4)
        return -1;
    const uint8_t *p = s->in + s->in_pos;
    unsigned len  = p[0] | ((unsigned)p[1] << 8);
    unsigned nlen = p[2] | ((unsigned)p[3] << 8);
    s->in_pos += 4;
    if (len != (~nlen & 0xFFFF))
        return -1;

    if (s->in_len - s->in_pos < len || s->out_cap - s->out_len < len)
        return -1;
    memcpy(s->out + s->out_len, s->in + s->in_pos, len);
    s->in_pos += len;
    s->out_len += len;
    return 0;
}

/*
 * Length symbols 257..285: the smallest length for each symbol, and how
 * many extra bits follow to say how much to add to it (RFC 1951 3.2.5).
 */
static const uint16_t LENGTH_BASE[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
static const uint8_t LENGTH_EXTRA[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};

/* Distance symbols 0..29, in the same way. */
static const uint16_t DIST_BASE[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
    8193, 12289, 16385, 24577
};
static const uint8_t DIST_EXTRA[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

/*
 * Decode the symbols of a compressed block up to END_OF_BLOCK. This is
 * where LZ77 is undone: literals are written out, and back-references
 * copy bytes we wrote earlier.
 */
static int decode_symbols(Inflater *s, const Huffman *litlen, const Huffman *dist)
{
    for (;;) {
        int sym = decode_symbol(s, litlen);
        if (sym < 0 || s->overrun)
            return -1;

        if (sym < 256) {
            /* A literal byte. */
            if (s->out_len == s->out_cap)
                return -1;
            s->out[s->out_len++] = (uint8_t)sym;
        } else if (sym == END_OF_BLOCK) {
            return 0;
        } else {
            /* A back-reference: a length, then a distance. */
            sym -= 257;
            if (sym >= 29)
                return -1;
            size_t length = LENGTH_BASE[sym] + get_bits(s, LENGTH_EXTRA[sym]);

            int dsym = decode_symbol(s, dist);
            if (dsym < 0 || dsym >= 30)
                return -1;
            size_t distance = DIST_BASE[dsym] + get_bits(s, DIST_EXTRA[dsym]);

            if (s->overrun || distance > s->out_len ||
                length > s->out_cap - s->out_len)
                return -1;

            /* Copy one byte at a time, because the copy can overlap the
               bytes it is writing: distance 1, length 5 repeats the last
               byte five times. */
            uint8_t *to = s->out + s->out_len;
            const uint8_t *from = to - distance;
            for (size_t i = 0; i < length; i++)
                to[i] = from[i];
            s->out_len += length;
        }
    }
}

/* Fixed Huffman block (BTYPE 1): the codes are given in RFC 1951 3.2.6. */
static int fixed_block(Inflater *s)
{
    uint8_t lengths[NUM_LITLEN];
    int sym = 0;
    for (; sym < 144; sym++) lengths[sym] = 8;
    for (; sym < 256; sym++) lengths[sym] = 9;
    for (; sym < 280; sym++) lengths[sym] = 7;
    for (; sym < 288; sym++) lengths[sym] = 8;
    Huffman litlen;
    build_huffman(&litlen, lengths, NUM_LITLEN);

    for (sym = 0; sym < NUM_DIST; sym++)
        lengths[sym] = 5;
    Huffman dist;
    build_huffman(&dist, lengths, NUM_DIST);

    return decode_symbols(s, &litlen, &dist);
}

/*
 * Dynamic Huffman block (BTYPE 2). The block first describes its own
 * codes (RFC 1951 3.2.7):
 *
 *     HLIT   5 bits   number of literal/length code lengths - 257
 *     HDIST  5 bits   number of distance code lengths - 1
 *     HCLEN  4 bits   number of code-length code lengths - 4
 *     HCLEN x 3 bits  the lengths of the "code-length code", in a fixed order
 *
 * Then come the code lengths for the literal/length and distance codes,
 * written with that code-length code. Symbols 0..15 are a length, and
 * 16, 17 and 18 repeat a length to keep long runs short.
 */
static int dynamic_block(Inflater *s)
{
    static const uint8_t CODELEN_ORDER[NUM_CODELEN] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };

    int num_litlen  = (int)get_bits(s, 5) + 257;
    int num_dist    = (int)get_bits(s, 5) + 1;
    int num_codelen = (int)get_bits(s, 4) + 4;
    if (num_litlen > 286 || num_dist > NUM_DIST)
        return -1;

    /* Step 1: the code-length code. */
    uint8_t codelen_lengths[NUM_CODELEN] = {0};
    for (int i = 0; i < num_codelen; i++)
        codelen_lengths[CODELEN_ORDER[i]] = (uint8_t)get_bits(s, 3);
    Huffman codelen;
    if (build_huffman(&codelen, codelen_lengths, NUM_CODELEN) != 0)
        return -1;

    /* Step 2: the literal/length and distance code lengths, one after the
       other in a single list. */
    uint8_t lengths[286 + NUM_DIST];
    int total = num_litlen + num_dist;
    int i = 0;
    while (i < total) {
        int sym = decode_symbol(s, &codelen);
        if (sym < 0 || s->overrun)
            return -1;

        if (sym < 16) {
            lengths[i++] = (uint8_t)sym;
            continue;
        }

        uint8_t value = 0;
        int repeat;
        if (sym == 16) {            /* repeat the previous length 3..6 times */
            if (i == 0)
                return -1;
            value = lengths[i - 1];
            repeat = 3 + (int)get_bits(s, 2);
        } else if (sym == 17) {     /* 3..10 zeros */
            repeat = 3 + (int)get_bits(s, 3);
        } else {                    /* 18: 11..138 zeros */
            repeat = 11 + (int)get_bits(s, 7);
        }
        if (i + repeat > total)
            return -1;
        while (repeat-- > 0)
            lengths[i++] = value;
    }

    /* Without a code for END_OF_BLOCK the block could never end. */
    if (lengths[END_OF_BLOCK] == 0)
        return -1;

    /* Step 3: build both codes and decode the data. */
    Huffman litlen, dist;
    if (build_huffman(&litlen, lengths, num_litlen) != 0 ||
        build_huffman(&dist, lengths + num_litlen, num_dist) != 0)
        return -1;

    return decode_symbols(s, &litlen, &dist);
}

/* ------------------------------------------------------------------------ */
/* Entry point                                                               */
/* ------------------------------------------------------------------------ */

int inflate(const uint8_t *in, size_t in_len,
            uint8_t *out, size_t out_cap, size_t *out_len)
{
    Inflater s = {0};
    s.in = in;
    s.in_len = in_len;
    s.out = out;
    s.out_cap = out_cap;

    int last_block = 0;
    while (!last_block) {
        last_block = (int)get_bits(&s, 1);
        int type = (int)get_bits(&s, 2);
        if (s.overrun)
            return -1;

        int result;
        switch (type) {
        case 0:  result = stored_block(&s);  break;
        case 1:  result = fixed_block(&s);   break;
        case 2:  result = dynamic_block(&s); break;
        default: result = -1;                break;  /* type 3 is invalid */
        }
        if (result != 0)
            return -1;
    }

    *out_len = s.out_len;
    return 0;
}
