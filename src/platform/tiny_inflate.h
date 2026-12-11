// tiny_inflate.h — self-contained RFC 1951 (DEFLATE) + RFC 1950 (zlib) inflate.
// Based on the structure of Mark Adler's "puff" reference inflater (public domain / zlib
// license). Used by the DirectStorage HLE to decompress zlib-wrapped streamed requests.
// Not optimized for speed; correctness and zero-dependency are the goals.
#pragma once
#include <cstdint>
#include <cstring>

namespace tinf {

struct State {
    uint8_t*        out;      // output buffer
    unsigned long   outlen;   // available space
    unsigned long   outcnt;   // bytes written
    const uint8_t*  in;       // input buffer
    unsigned long   inlen;    // available input
    unsigned long   incnt;    // bytes read
    int             bitbuf;   // bit accumulator
    int             bitcnt;   // bits in accumulator
};

struct Huffman {
    short* count;   // number of symbols of each length
    short* symbol;  // canonically ordered symbols
};

static int getbits(State* s, int need) {
    long val = s->bitbuf;
    while (s->bitcnt < need) {
        if (s->incnt == s->inlen) return -1;         // out of input
        val |= (long)(s->in[s->incnt++]) << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = (int)(val >> need);
    s->bitcnt -= need;
    return (int)(val & ((1L << need) - 1));
}

static int stored(State* s) {
    s->bitbuf = 0;
    s->bitcnt = 0;
    if (s->incnt + 4 > s->inlen) return 2;
    unsigned len = s->in[s->incnt++];
    len |= (unsigned)s->in[s->incnt++] << 8;
    // skip the one's-complement length
    s->incnt += 2;
    if (s->incnt + len > s->inlen) return 2;
    while (len--) {
        if (s->outcnt == s->outlen) return 1;
        s->out[s->outcnt++] = s->in[s->incnt++];
    }
    return 0;
}

static int decode(State* s, const Huffman* h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; ++len) {
        int bit = getbits(s, 1);
        if (bit < 0) return -10;
        code |= bit;
        int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -9; // ran out of codes
}

static int construct(Huffman* h, const short* length, int n) {
    for (int len = 0; len <= 15; ++len) h->count[len] = 0;
    for (int sym = 0; sym < n; ++sym) h->count[length[sym]]++;
    if (h->count[0] == n) return 0; // all zero-length — complete but empty
    int left = 1;
    for (int len = 1; len <= 15; ++len) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return left; // over-subscribed
    }
    short offs[16];
    offs[1] = 0;
    for (int len = 1; len < 15; ++len) offs[len + 1] = offs[len] + h->count[len];
    for (int sym = 0; sym < n; ++sym)
        if (length[sym] != 0) h->symbol[offs[length[sym]]++] = (short)sym;
    return left; // 0 = complete
}

static int codes(State* s, const Huffman* lencode, const Huffman* distcode) {
    static const short lens[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static const short lext[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static const short dists[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    static const short dext[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    int sym;
    do {
        sym = decode(s, lencode);
        if (sym < 0) return sym;
        if (sym < 256) {
            if (s->outcnt == s->outlen) return 1;
            s->out[s->outcnt++] = (uint8_t)sym;
        } else if (sym > 256) {
            sym -= 257;
            if (sym >= 29) return -10;
            int bits = getbits(s, lext[sym]);
            if (bits < 0) return -10;
            int len = lens[sym] + bits;
            sym = decode(s, distcode);
            if (sym < 0) return sym;
            if (sym >= 30) return -10;
            int bits2 = getbits(s, dext[sym]);
            if (bits2 < 0) return -10;
            unsigned long dist = dists[sym] + bits2;
            if (dist > s->outcnt) return -11; // distance too far back
            while (len--) {
                if (s->outcnt == s->outlen) return 1;
                s->out[s->outcnt] = s->out[s->outcnt - dist];
                s->outcnt++;
            }
        }
    } while (sym != 256);
    return 0;
}

static int fixed(State* s) {
    static short lencnt[16], lensym[288], distcnt[16], distsym[30];
    static int built = 0;
    static Huffman lencode, distcode;
    if (!built) {
        short lengths[288];
        int sym = 0;
        for (; sym < 144; ++sym) lengths[sym] = 8;
        for (; sym < 256; ++sym) lengths[sym] = 9;
        for (; sym < 280; ++sym) lengths[sym] = 7;
        for (; sym < 288; ++sym) lengths[sym] = 8;
        lencode.count = lencnt; lencode.symbol = lensym;
        construct(&lencode, lengths, 288);
        for (sym = 0; sym < 30; ++sym) lengths[sym] = 5;
        distcode.count = distcnt; distcode.symbol = distsym;
        construct(&distcode, lengths, 30);
        built = 1;
    }
    return codes(s, &lencode, &distcode);
}

static int dynamic(State* s) {
    static const short order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
    short lengths[288 + 32];
    short lencnt[16], lensym[288], distcnt[16], distsym[32];
    Huffman lencode{lencnt, lensym}, distcode{distcnt, distsym};

    int nlen = getbits(s, 5); if (nlen < 0) return -10; nlen += 257;
    int ndist = getbits(s, 5); if (ndist < 0) return -10; ndist += 1;
    int ncode = getbits(s, 4); if (ncode < 0) return -10; ncode += 4;
    if (nlen > 286 || ndist > 30) return -3;

    for (int i = 0; i < ncode; ++i) {
        int v = getbits(s, 3); if (v < 0) return -10;
        lengths[order[i]] = (short)v;
    }
    for (int i = ncode; i < 19; ++i) lengths[order[i]] = 0;

    int err = construct(&lencode, lengths, 19);
    if (err != 0) return -4;

    int index = 0;
    while (index < nlen + ndist) {
        int sym = decode(s, &lencode);
        if (sym < 0) return sym;
        if (sym < 16) {
            lengths[index++] = (short)sym;
        } else {
            int len = 0;
            if (sym == 16) {
                if (index == 0) return -5;
                len = lengths[index - 1];
                int r = getbits(s, 2); if (r < 0) return -10; sym = 3 + r;
            } else if (sym == 17) {
                int r = getbits(s, 3); if (r < 0) return -10; sym = 3 + r;
            } else {
                int r = getbits(s, 7); if (r < 0) return -10; sym = 11 + r;
            }
            if (index + sym > nlen + ndist) return -6;
            while (sym--) lengths[index++] = (short)len;
        }
    }
    if (index != nlen + ndist) return -6;

    err = construct(&lencode, lengths, nlen);
    if (err && (err < 0 || nlen != lencode.count[0] + lencode.count[1])) return -7;
    err = construct(&distcode, lengths + nlen, ndist);
    if (err && (err < 0 || ndist != distcode.count[0] + distcode.count[1])) return -8;

    return codes(s, &lencode, &distcode);
}

// Inflate raw DEFLATE. Returns 0 on success; *destlen set to bytes produced.
static int puff(uint8_t* dest, unsigned long* destlen, const uint8_t* source, unsigned long sourcelen) {
    State s;
    s.out = dest; s.outlen = *destlen; s.outcnt = 0;
    s.in = source; s.inlen = sourcelen; s.incnt = 0;
    s.bitbuf = 0; s.bitcnt = 0;
    int err;
    do {
        int last = getbits(&s, 1);
        if (last < 0) { err = -10; break; }
        int type = getbits(&s, 2);
        if (type < 0) { err = -10; break; }
        err = (type == 0) ? stored(&s) :
              (type == 1) ? fixed(&s)  :
              (type == 2) ? dynamic(&s) : -1;
        if (err != 0) break;
        if (last) break;
    } while (1);
    *destlen = s.outcnt;
    return err;
}

// zlib (RFC 1950) wrapper: 2-byte header, DEFLATE body, 4-byte adler32 (we ignore the checksum).
// Returns 0 on success; *destlen set to bytes produced.
inline int zlib_uncompress(void* dest, unsigned long* destlen, const void* source, unsigned long sourcelen) {
    if (sourcelen < 2) return -20;
    const uint8_t* src = static_cast<const uint8_t*>(source);
    const uint8_t cmf = src[0], flg = src[1];
    if ((cmf & 0x0F) != 8) return -21;              // not DEFLATE
    if (((cmf << 8) | flg) % 31 != 0) return -22;   // header check
    unsigned hdr = 2;
    if (flg & 0x20) hdr += 4;                        // preset dictionary (unsupported source)
    if (hdr >= sourcelen) return -23;
    return puff(static_cast<uint8_t*>(dest), destlen, src + hdr, sourcelen - hdr);
}

} // namespace tinf
