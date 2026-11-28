#include "usb_protocol.h"

#include <string.h>

#include "pico/stdio.h"
#ifdef NDSCART_ENABLE_ROM
#include "cart_bus.h"
#include "lz4.h"
#endif

enum { VERSION = 1, HEADER_SIZE = 10, CRC_SIZE = 4 };
static const uint8_t magic[] = {'N', 'D', 'S', 'C'};
static uint8_t rx[HEADER_SIZE + NDSC_MAX_PAYLOAD + CRC_SIZE];
static size_t used;
#ifdef NDSCART_ENABLE_ROM
enum { MAX_REPLY_PAYLOAD = CART_ROM_BATCH_BYTES + 5 };
#else
enum { MAX_REPLY_PAYLOAD = NDSC_MAX_PAYLOAD };
#endif
static uint8_t tx[HEADER_SIZE + MAX_REPLY_PAYLOAD + CRC_SIZE];

static uint16_t get16(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t get32(const uint8_t *p) {
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

uint32_t ndsc_crc32(const uint8_t *p, size_t count) {
    static const uint32_t table[16] = {
        0x00000000, 0x1db71064, 0x3b6e20c8, 0x26d930ac,
        0x76dc4190, 0x6b6b51f4, 0x4db26158, 0x5005713c,
        0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c,
        0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c,
    };
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < count; ++i) {
        crc ^= p[i];
        crc = (crc >> 4) ^ table[crc & 15];
        crc = (crc >> 4) ^ table[crc & 15];
    }
    return ~crc;
}

void ndsc_reset(void) {
    used = 0;
}

void ndsc_feed(uint8_t byte, ndsc_handler handler) {
    rx[used++] = byte;
    while (used) {
        size_t prefix = used < sizeof magic ? used : sizeof magic;
        if (memcmp(rx, magic, prefix) == 0) {
            if (used < HEADER_SIZE) {
                return;
            }
            size_t payload = get16(rx + 8);
            if (rx[4] == VERSION && payload <= NDSC_MAX_PAYLOAD) {
                size_t end = HEADER_SIZE + payload;
                size_t frame_size = end + CRC_SIZE;
                if (used < frame_size) {
                    return;
                }
                if (get32(rx + end) == ndsc_crc32(rx, end)) {
                    handler(rx[5], get16(rx + 6), rx + HEADER_SIZE, payload);
                    used -= frame_size;
                    memmove(rx, rx + frame_size, used);
                    continue;
                }
            }
        }
        memmove(rx, rx + 1, --used);
    }
}

#ifdef NDSCART_ENABLE_ROM
/* ROM cache buffers contain aligned words. Mark sectors with one repeated byte. */
static size_t pack_rom(uint8_t *out, const uint32_t *data, size_t size) {
    enum { WORDS_PER_SECTOR = CART_HEADER_SIZE / sizeof(uint32_t) };
    uint8_t map[CART_ROM_BATCH_BYTES / CART_HEADER_SIZE / 8] = {0};
    size_t sectors = size / CART_HEADER_SIZE;
    size_t map_size = (sectors + 7) / 8;
    bool packed = false;
    for (size_t sector = 0; sector < sectors; ++sector) {
        const uint32_t *words = data + sector * WORDS_PER_SECTOR;
        uint32_t repeated = (words[0] & 0xffu) * 0x01010101u;
        size_t word = 0;
        while (word < WORDS_PER_SECTOR && words[word] == repeated) ++word;
        if (word == WORDS_PER_SECTOR) {
            map[sector / 8] |= 1u << (sector % 8);
            packed = true;
        }
    }
    if (!packed) return 0;
    memcpy(out, map, map_size);
    size_t end = map_size;
    for (size_t sector = 0; sector < sectors; ++sector) {
        const uint32_t *words = data + sector * WORDS_PER_SECTOR;
        if (map[sector / 8] & (1u << (sector % 8))) {
            out[end++] = (uint8_t)words[0];
        } else {
            memcpy(out + end, words, CART_HEADER_SIZE);
            end += CART_HEADER_SIZE;
        }
    }
    return end;
}

static size_t compress_rom(uint8_t *out, const void *data, size_t size) {
    enum { SECTORS = 0, LZ4 = 1, MIN_LZ4_INPUT = CART_HEADER_SIZE };
    static LZ4_stream_t state;
    static char compressed[CART_ROM_BATCH_BYTES];

    size_t sectors = pack_rom(out + 1, data, size);
    size_t limit = sectors ? sectors : size - 1;
    /* Once sector encoding leaves at most 512 bytes, further savings are negligible. */
    if (limit > MIN_LZ4_INPUT) {
        int count = LZ4_compress_fast_extState(&state, data, compressed, (int)size, (int)(limit - 1), 1);
        if (count > 0) {
            out[0] = LZ4;
            memcpy(out + 1, compressed, (size_t)count);
            return (size_t)count + 1;
        }
    }
    if (sectors) {
        out[0] = SECTORS;
        return sectors + 1;
    }
    return 0;
}
#endif

static void reply(uint8_t opcode, uint16_t id, enum ndsc_status status,
                  const uint8_t *address, const void *data, size_t size) {
    size_t address_size = address ? 4 : 0;
    size_t payload = size + address_size + 1;
    if (payload > MAX_REPLY_PAYLOAD) {
        return;
    }
    memcpy(tx, magic, sizeof magic);
    tx[4] = VERSION;
    tx[5] = opcode | 0x80;
    tx[6] = (uint8_t)id;
    tx[7] = (uint8_t)(id >> 8);
    tx[HEADER_SIZE] = (uint8_t)status;
    if (address) memcpy(tx + HEADER_SIZE + 1, address, address_size);
    uint8_t *body = tx + HEADER_SIZE + 1 + address_size;
    size_t packed = 0;
#ifdef NDSCART_ENABLE_ROM
    if (opcode == NDSC_ROM_PACKED && size) packed = pack_rom(body, data, size);
    if (opcode == NDSC_ROM_LZ4 && size) packed = compress_rom(body, data, size);
#endif
    if (packed) payload = 1 + address_size + packed;
    else if (size) memcpy(body, data, size);
    tx[8] = (uint8_t)payload;
    tx[9] = (uint8_t)(payload >> 8);
    size_t end = HEADER_SIZE + payload;
    uint32_t crc = ndsc_crc32(tx, end);
    for (unsigned i = 0; i < CRC_SIZE; ++i) {
        tx[end + i] = (uint8_t)(crc >> (i * 8));
    }
    stdio_put_string((const char *)tx, (int)(end + CRC_SIZE), false, false);
    stdio_flush();
}

void ndsc_reply(uint8_t opcode, uint16_t id, enum ndsc_status status,
                const void *data, size_t size) {
    reply(opcode, id, status, NULL, data, size);
}

#ifdef NDSCART_ENABLE_ROM
void ndsc_reply_addressed(uint8_t opcode, uint16_t id, enum ndsc_status status,
                          const uint8_t address[4], const void *data, size_t size) {
    reply(opcode, id, status, address, data, size);
}
#endif
