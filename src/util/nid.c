#include "nid.h"
#include "sha1.h"
#include <string.h>

static const char k_alpha[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
/* Suffixe : 16 octets binaires 51 8D 64 A6 35 DE D8 C1 E6 B0 39 B1 C3 E5 52 30. */
static const uint8_t k_suffix[16] = {
    0x51, 0x8D, 0x64, 0xA6, 0x35, 0xDE, 0xD8, 0xC1,
    0xE6, 0xB0, 0x39, 0xB1, 0xC3, 0xE5, 0x52, 0x30 };

static int alpha_index(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '-') return 63;
    return -1;
}

uint64_t nid_hash(const char *name)
{
    sha1_ctx c;
    uint8_t d[20];
    sha1_init(&c);
    sha1_update(&c, name, strlen(name));
    sha1_update(&c, k_suffix, sizeof k_suffix);
    sha1_final(&c, d);
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = v << 8 | d[i];   /* little-endian */
    return v;
}

void nid_encode(uint64_t v, char out[12])
{
    /* 10 groupes de 6 bits depuis le poids fort, puis 4 bits décalés de 2. */
    for (int i = 0; i < 10; i++)
        out[i] = k_alpha[(v >> (58 - 6 * i)) & 63];
    out[10] = k_alpha[(v & 15) << 2];
    out[11] = 0;
}

bool nid_decode(const char *s, uint64_t *v)
{
    uint64_t r = 0;
    for (int i = 0; i < 10; i++) {
        int x = alpha_index(s[i]);
        if (x < 0) return false;
        r = r << 6 | (uint64_t)x;
    }
    int x = alpha_index(s[10]);
    if (x < 0) return false;
    *v = r << 4 | (uint64_t)(x >> 2);
    return true;
}

void nid_of(const char *name, char out[12]) { nid_encode(nid_hash(name), out); }

bool nid_decode_small(const char *s, int len, uint32_t *v)
{
    uint32_t r = 0;
    if (len <= 0 || len > 5) return false;
    for (int i = 0; i < len; i++) {
        int x = alpha_index(s[i]);
        if (x < 0) return false;
        r = r << 6 | (uint32_t)x;
    }
    *v = r;
    return true;
}
