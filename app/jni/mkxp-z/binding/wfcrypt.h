// AnyPlay: emulation of WF-RGSS wfcrypt.dll (Rijndael, CBC). Verified against Oni & Blade Arc/main.rvdata2.
// Rijndael with variable block (nb words: 4/6/8) and key (nk words: 4/6/8) size.
// Used to emulate WF-RGSS wfcrypt.dll (encrypt/decrypt, CBC). Self-contained.
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
namespace apwf {
static uint8_t SB[256], ISB[256], M9[256], M11[256], M13[256], M14[256];
static bool inited = false;
static uint8_t xt(uint8_t a) { return (uint8_t)((a << 1) ^ ((a & 0x80) ? 0x1b : 0)); }
static uint8_t mul(uint8_t a, uint8_t b) {
    uint8_t r = 0;
    while (b) { if (b & 1) r ^= a; a = xt(a); b >>= 1; }
    return r;
}
static void init() {
    if (inited) return;
    uint8_t p = 1, q = 1;
    do {
        p = p ^ (uint8_t)(p << 1) ^ ((p & 0x80) ? 0x1b : 0);
        q ^= q << 1; q ^= q << 2; q ^= q << 4; if (q & 0x80) q ^= 0x09;
        uint8_t x = q ^ (uint8_t)((q << 1) | (q >> 7)) ^ (uint8_t)((q << 2) | (q >> 6)) ^
                    (uint8_t)((q << 3) | (q >> 5)) ^ (uint8_t)((q << 4) | (q >> 4));
        SB[p] = x ^ 0x63;
    } while (p != 1);
    SB[0] = 0x63;
    for (int i = 0; i < 256; i++) ISB[SB[i]] = (uint8_t)i;
    for (int i = 0; i < 256; i++) { M9[i] = mul((uint8_t)i, 9); M11[i] = mul((uint8_t)i, 11); M13[i] = mul((uint8_t)i, 13); M14[i] = mul((uint8_t)i, 14); }
    inited = true;
}
struct Ctx {
    int nb, nk, nr;
    uint8_t rk[16 * 4 * 8 * 4]; // up to (nr+1)*nb*4 = 15*32 bytes
};
static bool setup(Ctx &c, int nb, int nk, const uint8_t *key) {
    if ((nb != 4 && nb != 6 && nb != 8) || (nk != 4 && nk != 6 && nk != 8)) return false;
    init();
    c.nb = nb; c.nk = nk; c.nr = (nb > nk ? nb : nk) + 6;
    int total = nb * (c.nr + 1);
    uint8_t *w = c.rk;
    memcpy(w, key, nk * 4);
    uint8_t rcon = 1;
    for (int i = nk; i < total; i++) {
        uint8_t t[4]; memcpy(t, w + (i - 1) * 4, 4);
        if (i % nk == 0) {
            uint8_t u = t[0]; t[0] = SB[t[1]] ^ rcon; t[1] = SB[t[2]]; t[2] = SB[t[3]]; t[3] = SB[u];
            rcon = xt(rcon);
        } else if (nk > 6 && i % nk == 4) {
            for (int j = 0; j < 4; j++) t[j] = SB[t[j]];
        }
        for (int j = 0; j < 4; j++) w[i * 4 + j] = w[(i - nk) * 4 + j] ^ t[j];
    }
    return true;
}
static void shifts(int nb, int *s) { s[0] = 0; s[1] = 1; s[2] = nb == 8 ? 3 : 2; s[3] = nb == 8 ? 4 : 3; }
// state layout: s[4*col + row]
static void addrk(const Ctx &c, uint8_t *s, int round) {
    const uint8_t *k = c.rk + round * c.nb * 4;
    for (int i = 0; i < c.nb * 4; i++) s[i] ^= k[i];
}
static void dec_block(const Ctx &c, const uint8_t *in, uint8_t *out) {
    int nb = c.nb, sh[4]; shifts(nb, sh);
    uint8_t s[32], t[32];
    memcpy(s, in, nb * 4);
    addrk(c, s, c.nr);
    for (int round = c.nr - 1; round >= 0; round--) {
        // InvShiftRows
        for (int r = 0; r < 4; r++)
            for (int col = 0; col < nb; col++)
                t[4 * ((col + sh[r]) % nb) + r] = s[4 * col + r];
        for (int i = 0; i < nb * 4; i++) s[i] = ISB[t[i]];
        addrk(c, s, round);
        if (round > 0) {
            for (int col = 0; col < nb; col++) {
                uint8_t *a = s + 4 * col; uint8_t a0 = a[0], a1 = a[1], a2 = a[2], a3 = a[3];
                a[0] = M14[a0] ^ M11[a1] ^ M13[a2] ^ M9[a3];
                a[1] = M9[a0] ^ M14[a1] ^ M11[a2] ^ M13[a3];
                a[2] = M13[a0] ^ M9[a1] ^ M14[a2] ^ M11[a3];
                a[3] = M11[a0] ^ M13[a1] ^ M9[a2] ^ M14[a3];
            }
        }
    }
    memcpy(out, s, nb * 4);
}
static void enc_block(const Ctx &c, const uint8_t *in, uint8_t *out) {
    int nb = c.nb, sh[4]; shifts(nb, sh);
    uint8_t s[32], t[32];
    memcpy(s, in, nb * 4);
    addrk(c, s, 0);
    for (int round = 1; round <= c.nr; round++) {
        for (int i = 0; i < nb * 4; i++) s[i] = SB[s[i]];
        for (int r = 0; r < 4; r++)
            for (int col = 0; col < nb; col++)
                t[4 * col + r] = s[4 * ((col + sh[r]) % nb) + r];
        memcpy(s, t, nb * 4);
        if (round < c.nr) {
            for (int col = 0; col < nb; col++) {
                uint8_t *a = s + 4 * col; uint8_t a0 = a[0], a1 = a[1], a2 = a[2], a3 = a[3];
                a[0] = xt(a0) ^ (xt(a1) ^ a1) ^ a2 ^ a3;
                a[1] = a0 ^ xt(a1) ^ (xt(a2) ^ a2) ^ a3;
                a[2] = a0 ^ a1 ^ xt(a2) ^ (xt(a3) ^ a3);
                a[3] = (xt(a0) ^ a0) ^ a1 ^ a2 ^ xt(a3);
            }
        }
        addrk(c, s, round);
    }
    memcpy(out, s, nb * 4);
}
// CBC, in place. len must be a multiple of nb*4. Returns true on success.
static bool cbc_decrypt(uint8_t *buf, size_t len, int nb, int nk, const uint8_t *iv, const uint8_t *key) {
    Ctx c; if (!setup(c, nb, nk, key)) return false;
    size_t bs = nb * 4; if (len % bs) return false;
    uint8_t prev[32], cur[32], tmp[32];
    memcpy(prev, iv, bs);
    for (size_t o = 0; o < len; o += bs) {
        memcpy(cur, buf + o, bs);
        dec_block(c, cur, tmp);
        for (size_t i = 0; i < bs; i++) buf[o + i] = tmp[i] ^ prev[i];
        memcpy(prev, cur, bs);
    }
    return true;
}
static bool cbc_encrypt(uint8_t *buf, size_t len, int nb, int nk, const uint8_t *iv, const uint8_t *key) {
    Ctx c; if (!setup(c, nb, nk, key)) return false;
    size_t bs = nb * 4; if (len % bs) return false;
    uint8_t prev[32], tmp[32];
    memcpy(prev, iv, bs);
    for (size_t o = 0; o < len; o += bs) {
        for (size_t i = 0; i < bs; i++) tmp[i] = buf[o + i] ^ prev[i];
        enc_block(c, tmp, buf + o);
        memcpy(prev, buf + o, bs);
    }
    return true;
}
}
