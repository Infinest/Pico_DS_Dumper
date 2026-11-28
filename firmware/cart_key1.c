#include "cart_key1.h"

#include <string.h>
#include "pico/rand.h"
#include "key_store.h"

static uint32_t table[CART_KEY_BYTES / sizeof(uint32_t)];

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void write_le32(uint8_t *p, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) p[i] = value >> (8 * i);
}

static void write_be64(uint8_t *p, uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) p[i] = value >> (56 - 8 * i);
}

static void key1_block(uint32_t *low, uint32_t *high, bool decrypt) {
    uint32_t l = *low, h = *high;
    const int end = decrypt ? 1 : 16;
    const int step = decrypt ? -1 : 1;
    for (int i = decrypt ? 17 : 0; i != end; i += step) {
        const uint32_t z = h ^ table[i];
        uint32_t f = table[0x12 + (z >> 24)] + table[0x112 + ((z >> 16) & 0xff)];
        f = (f ^ table[0x212 + ((z >> 8) & 0xff)]) + table[0x312 + (z & 0xff)];
        h = l ^ f;
        l = z;
    }
    *low = h ^ table[end];
    *high = l ^ table[end + step];
}

static void apply_key1(uint32_t code[3]) {
    key1_block(&code[1], &code[2], false);
    key1_block(&code[0], &code[1], false);
    for (unsigned i = 0; i < 18; ++i) table[i] ^= __builtin_bswap32(code[i % 2]);
    uint32_t low = 0, high = 0;
    for (unsigned i = 0; i < CART_KEY_BYTES / sizeof(uint32_t); i += 2) {
        key1_block(&low, &high, false);
        table[i] = high;
        table[i + 1] = low;
    }
}

static void derive_key1(const uint8_t *key, const uint8_t game[4], bool dsi, uint32_t code[3]) {
    for (unsigned i = 0; i < CART_KEY_BYTES / sizeof(uint32_t); ++i) table[i] = read_le32(key + 4 * i);
    code[0] = read_le32(game);
    code[1] = code[0] >> 1;
    code[2] = code[0] << 1;
    apply_key1(code);
    if (!dsi) apply_key1(code);
}

void cart_key1_begin_payload(const uint8_t *key, const uint8_t game[4], bool dsi,
                             uint8_t payload[CART_ROM_BEGIN_SIZE]) {
    uint32_t code[3];
    derive_key1(key, game, dsi, code);
    const uint32_t i = get_rand_32() & 0xfff, j = get_rand_32() & 0xfff;
    uint32_t counter = get_rand_32() & 0xfffff;
    const uint32_t l = get_rand_32() & 0xffff, nonce = get_rand_32() & 0xffffff;
    memcpy(payload, game, 4);
    for (unsigned n = 0; n < 3; ++n) payload[4 + n] = nonce >> (8 * n);

    write_be64(payload + 7, (uint64_t)(dsi ? 0x3d : 0x3c) << 56 |
               (uint64_t)i << 44 | (uint64_t)j << 32 | (uint64_t)counter << 8);
    const uint32_t pair = i << 12 | j;
    const uint8_t operations[] = {4, 1, 2, 2, 2, 2, 10};
    const uint32_t arguments[] = {l, l, 4, 5, 6, 7, l};
    for (unsigned n = 0; n < sizeof operations; ++n) {
        const uint32_t value = n == 0 ? nonce : pair;
        const uint64_t command = (uint64_t)operations[n] << 60 | (uint64_t)arguments[n] << 44 |
                                 (uint64_t)value << 20 | counter;
        uint32_t low = command, high = command >> 32;
        key1_block(&low, &high, false);
        write_be64(payload + 15 + 8 * n, (uint64_t)high << 32 | low);
        counter = (counter + 1) & 0xfffff;
    }
    memset(table, 0, sizeof table);
}

static void decrypt_block(uint8_t *block) {
    uint32_t low = read_le32(block), high = read_le32(block + 4);
    key1_block(&low, &high, true);
    write_le32(block, low);
    write_le32(block + 4, high);
}

bool cart_key1_decrypt_area(const uint8_t *key, const uint8_t game[4], uint8_t area[0x800]) {
    uint32_t code[3];
    derive_key1(key, game, false, code);
    decrypt_block(area);
    code[1] <<= 1;
    code[2] >>= 1;
    apply_key1(code);
    for (unsigned i = 0; i < 0x800; i += 8) decrypt_block(area + i);
    memset(table, 0, sizeof table);
    if (memcmp(area, "encryObj", 8)) return false;
    write_le32(area, 0xe7ffdeff);
    write_le32(area + 4, 0xe7ffdeff);
    return true;
}
