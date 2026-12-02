/* rans.c - rANS entropy coder (see rans.h). Standard rANS:
 * encode backwards, x in [2^23, 2^32); decode forwards from the
 * 4-byte final state stored at the end of the stream. */
#include "rans.h"
#include <stdlib.h>
#include <string.h>

void rans_freq(const uint8_t *in, size_t n, uint16_t *freq) {
    uint32_t cnt[256] = {0};
    for (size_t i = 0; i < n; i++) cnt[in[i]]++;
    uint32_t total = 0;
    for (int s = 0; s < 256; s++) {
        /* scale counts to PROB_SCALE, present symbols keep >= 1 */
        uint32_t f = n ? (uint32_t)(((uint64_t)cnt[s] * RANS_PROB_SCALE) / n) : 0;
        if (cnt[s] && f == 0) f = 1;
        freq[s] = (uint16_t)f;
        total += f;
    }
    /* Fix the sum to exactly PROB_SCALE by adjusting the largest. */
    int mx = 0;
    for (int s = 1; s < 256; s++) if (freq[s] > freq[mx]) mx = s;
    if (total < RANS_PROB_SCALE) freq[mx] += (uint16_t)(RANS_PROB_SCALE - total);
    else if (total > RANS_PROB_SCALE) {
        uint32_t over = total - RANS_PROB_SCALE;
        /* take from the largest symbol, never below 1 if present */
        uint32_t give = freq[mx] - (cnt[mx] ? 1u : 0u);
        if (give > over) give = over;
        freq[mx] -= (uint16_t)give;
        /* if still over (pathological), trim the next largest */
        for (int s = 0; s < 256 && total - give > RANS_PROB_SCALE; s++) {
            if (s == mx || !cnt[s]) continue;
            uint32_t g = freq[s] - 1;
            uint32_t need = total - give - RANS_PROB_SCALE;
            if (g > need) g = need;
            freq[s] -= (uint16_t)g; give += g;
        }
    }
}

size_t rans_encode_raw(const uint8_t *in, size_t n, const uint16_t *freq,
                       uint8_t *out) {
    uint32_t cum[256];
    uint32_t c = 0;
    for (int s = 0; s < 256; s++) { cum[s] = c; c += freq[s]; }
    uint32_t x = RANS_L;
    /* Encode backwards; emit bytes into a temp tail, then reverse.
     * Simpler: write backwards from the end of a scratch area. We
     * write into out[0..] backwards via a local reverse pass: emit
     * into out in reverse order by filling from the end. Caller
     * guarantees out holds n + 64 bytes, so use the tail. */
    uint8_t *p = out + 2 * n + 64; /* one past the end of scratch */
    /* reserve 4 bytes at the very start of the emitted stream for the
     * final state; emit stream bytes before them. Work backwards: */
    uint8_t *w = p;
    for (size_t i = n; i-- > 0;) {
        uint8_t s = in[i];
        uint32_t f = freq[s];
        /* xmax = (L>>12)*f<<8: keeps post-update state in [L, 2^31) so the
         * decoder renormalisation consumes exactly the bytes emitted here. */
        uint32_t xmax = ((RANS_L >> RANS_PROB_BITS) * f) << 8;
        while (x >= xmax) { *--w = (uint8_t)(x & 0xff); x >>= 8; }
        x = (((x / f) << RANS_PROB_BITS) | ((x % f) + cum[s]));
    }
    /* w..p holds the emitted bytes in order; final state x follows. */
    size_t nbytes = (size_t)(p - w);
    memmove(out + 4, w, nbytes);
    out[0] = (uint8_t)(x & 0xff);
    out[1] = (uint8_t)((x >> 8) & 0xff);
    out[2] = (uint8_t)((x >> 16) & 0xff);
    out[3] = (uint8_t)((x >> 24) & 0xff);
    return nbytes + 4;
}

int rans_decode_raw(const uint8_t *in, size_t in_len, const uint16_t *freq,
                    uint8_t *out, size_t out_len) {
    if (in_len < 4) return -1;
    uint16_t cum[256];
    uint8_t dsym[RANS_PROB_SCALE];
    uint32_t c = 0;
    for (int s = 0; s < 256; s++) {
        cum[s] = (uint16_t)c;
        for (uint32_t k = 0; k < freq[s]; k++) dsym[c + k] = (uint8_t)s;
        c += freq[s];
    }
    if (c != RANS_PROB_SCALE) return -1;
    uint32_t x = (uint32_t)in[0] | ((uint32_t)in[1] << 8) |
                 ((uint32_t)in[2] << 16) | ((uint32_t)in[3] << 24);
    size_t p = 4;
    for (size_t i = 0; i < out_len; i++) {
        uint32_t slot = x & (RANS_PROB_SCALE - 1);
        uint8_t s = dsym[slot];
        out[i] = s;
        uint32_t f = freq[s];
        x = f * (x >> RANS_PROB_BITS) + (slot - cum[s]);
        while (x < RANS_L) {
            if (p >= in_len) return -1;
            x = (x << 8) | in[p++];
        }
    }
    return 0;
}

int rans_encode(const uint8_t *in, size_t n, uint8_t **out, size_t *out_len) {
    uint16_t freq[256];
    rans_freq(in, n, freq);
    uint8_t *buf = malloc(520 + 2 * n + 64);
    if (!buf) return -1;
    memcpy(buf, "RANS", 4);
    buf[4] = (uint8_t)(n & 0xff);
    buf[5] = (uint8_t)((n >> 8) & 0xff);
    buf[6] = (uint8_t)((n >> 16) & 0xff);
    buf[7] = (uint8_t)((n >> 24) & 0xff);
    for (int s = 0; s < 256; s++) {
        buf[8 + 2 * s] = (uint8_t)(freq[s] & 0xff);
        buf[8 + 2 * s + 1] = (uint8_t)((freq[s] >> 8) & 0xff);
    }
    size_t m = rans_encode_raw(in, n, freq, buf + 520);
    *out = buf;
    *out_len = 520 + m;
    return 0;
}

int rans_decode(const uint8_t *in, size_t n, uint8_t **out, size_t *out_len) {
    if (n < 520 || memcmp(in, "RANS", 4) != 0) return -1;
    uint32_t orig = (uint32_t)in[4] | ((uint32_t)in[5] << 8) |
                    ((uint32_t)in[6] << 16) | ((uint32_t)in[7] << 24);
    uint16_t freq[256];
    for (int s = 0; s < 256; s++)
        freq[s] = (uint16_t)(in[8 + 2 * s] | (in[8 + 2 * s + 1] << 8));
    uint8_t *buf = malloc(orig ? orig : 1);
    if (!buf) return -1;
    if (rans_decode_raw(in + 520, n - 520, freq, buf, orig) != 0) {
        free(buf);
        return -1;
    }
    *out = buf;
    *out_len = orig;
    return 0;
}

/* ---- general-alphabet layer (uint16_t symbols) ---- */
void rans_freq_n(const uint16_t *in, size_t n, int nsym, uint16_t *freq) {
    uint32_t cnt[1024] = {0};
    for (size_t i = 0; i < n; i++) cnt[in[i]]++;
    uint32_t total = 0;
    for (int s = 0; s < nsym; s++) {
        uint32_t f = n ? (uint32_t)(((uint64_t)cnt[s] * RANS_PROB_SCALE) / n) : 0;
        if (cnt[s] && f == 0) f = 1;
        freq[s] = (uint16_t)f;
        total += f;
    }
    int mx = 0;
    for (int s = 1; s < nsym; s++) if (freq[s] > freq[mx]) mx = s;
    if (total < RANS_PROB_SCALE) freq[mx] += (uint16_t)(RANS_PROB_SCALE - total);
    else if (total > RANS_PROB_SCALE) {
        uint32_t over = total - RANS_PROB_SCALE;
        uint32_t give = freq[mx] - (cnt[mx] ? 1u : 0u);
        if (give > over) give = over;
        freq[mx] -= (uint16_t)give;
        for (int s = 0; s < nsym && total - give > RANS_PROB_SCALE; s++) {
            if (s == mx || !cnt[s]) continue;
            uint32_t g = freq[s] - 1;
            uint32_t need = total - give - RANS_PROB_SCALE;
            if (g > need) g = need;
            freq[s] -= (uint16_t)g; give += g;
        }
    }
}

size_t rans_encode_raw_n(const uint16_t *in, size_t n, const uint16_t *freq,
                         int nsym, uint8_t *out) {
    uint32_t cum[1024];
    uint32_t c = 0;
    for (int s = 0; s < nsym; s++) { cum[s] = c; c += freq[s]; }
    uint32_t x = RANS_L;
    uint8_t *p = out + 2 * n + 64;
    uint8_t *w = p;
    for (size_t i = n; i-- > 0;) {
        uint16_t s = in[i];
        uint32_t f = freq[s];
        uint32_t xmax = ((RANS_L >> RANS_PROB_BITS) * f) << 8;
        while (x >= xmax) { *--w = (uint8_t)(x & 0xff); x >>= 8; }
        x = (((x / f) << RANS_PROB_BITS) | ((x % f) + cum[s]));
    }
    size_t nbytes = (size_t)(p - w);
    memmove(out + 4, w, nbytes);
    out[0] = (uint8_t)(x & 0xff);
    out[1] = (uint8_t)((x >> 8) & 0xff);
    out[2] = (uint8_t)((x >> 16) & 0xff);
    out[3] = (uint8_t)((x >> 24) & 0xff);
    return nbytes + 4;
}

int rans_decode_raw_n(const uint8_t *in, size_t in_len, const uint16_t *freq,
                      int nsym, uint16_t *out, size_t out_len) {
    if (in_len < 4) return -1;
    uint16_t cum[1024];
    uint16_t dsym[RANS_PROB_SCALE];
    uint32_t c = 0;
    for (int s = 0; s < nsym; s++) {
        cum[s] = (uint16_t)c;
        for (uint32_t k = 0; k < freq[s]; k++) dsym[c + k] = (uint16_t)s;
        c += freq[s];
    }
    if (c != RANS_PROB_SCALE) return -1;
    uint32_t x = (uint32_t)in[0] | ((uint32_t)in[1] << 8) |
                 ((uint32_t)in[2] << 16) | ((uint32_t)in[3] << 24);
    size_t p = 4;
    for (size_t i = 0; i < out_len; i++) {
        uint32_t slot = x & (RANS_PROB_SCALE - 1);
        uint16_t s = dsym[slot];
        out[i] = s;
        uint32_t f = freq[s];
        x = f * (x >> RANS_PROB_BITS) + (slot - cum[s]);
        while (x < RANS_L) {
            if (p >= in_len) return -1;
            x = (x << 8) | in[p++];
        }
    }
    return 0;
}
