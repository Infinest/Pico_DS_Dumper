#include "cart_rom.h"

#include <string.h>
#include "pico/stdlib.h"
#include "board_config.h"

enum {
    HEADER_AREA = 0x1000, SECURE_START = 0x4000, MAIN_START = 0x8000,
    SECURE_GAP = 0x910, SECURE_BLOCK = 0x1000, SECURE_BLOCK_GAP = 0x18,
    SECURE_RESPONSE = SECURE_GAP + SECURE_BLOCK + 7 * SECURE_BLOCK_GAP,
};
static uint32_t header_area[HEADER_AREA / 4];
static uint8_t secure_area[MAIN_START - SECURE_START];
static uint8_t twl_secure_area[sizeof secure_area];
static uint32_t twl_secure_start;
static uint32_t receive[SECURE_RESPONSE / 4];
static uint32_t rom_buffers[2][CART_ROM_BATCH_BYTES / sizeof(uint32_t)];
static uint32_t *cached_data = rom_buffers[0];
static uint32_t *prefetched_data = rom_buffers[1];
static uint32_t cached_size, prefetched_size;
static uint32_t next_offset;
static uint32_t rom_length;
static uint32_t data_clock;
static uint32_t data_gap;
static uint64_t seed_x, seed_y;

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t reverse_seed(uint64_t seed) {
    uint64_t result = 0;
    for (unsigned bit = 0; bit < 39; ++bit) {
        result = (result << 1) | (seed & 1);
        seed >>= 1;
    }
    return result;
}

static void key2(uint8_t *bytes, size_t count) {
    /* Only bits 0–38 affect the stream. Keep the taps in 32-bit operations. */
    uint32_t x = (uint32_t)seed_x, y = (uint32_t)seed_y;
    uint32_t x_high = seed_x >> 32, y_high = seed_y >> 32;
    for (size_t i = 0; i < count; ++i) {
        uint32_t next_x = (x >> 5 ^ x >> 17 ^ x >> 18 ^ x >> 31 ^ x_high << 1) & 0xff;
        uint32_t next_y = (y >> 5 ^ y >> 23 ^ y >> 18 ^ y >> 31 ^ y_high << 1) & 0xff;
        x_high = x >> 24;
        y_high = y >> 24;
        x = (x << 8) | next_x;
        y = (y << 8) | next_y;
        bytes[i] ^= (uint8_t)(next_x ^ next_y);
    }
    seed_x = ((uint64_t)x_high << 32) | x;
    seed_y = ((uint64_t)y_high << 32) | y;
}

static uint16_t crc16(const uint8_t *bytes, size_t count) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < count; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1) ? 0xA001 : 0);
        }
    }
    return crc;
}

bool cart_rom_open(void) {
    return rom_length != 0;
}

void cart_rom_end(void) {
    cart_bus_close();
    seed_x = seed_y = 0;
    rom_length = next_offset = cached_size = prefetched_size = twl_secure_start = 0;
}

static bool main_read(uint8_t command[8], uint32_t bytes, uint32_t *destination) {
    key2(command, 8);
    if (!cart_bus_exchange(command, data_clock, data_gap, 1, bytes, destination)) {
        return false;
    }
    key2((uint8_t *)destination, bytes);
    return true;
}

static bool read_rom_header(uint32_t chip_id, uint32_t *destination) {
    if (!(chip_id & 0x80000000u)) {
        const uint8_t command[8] = {0};
        return cart_bus_exchange(command, CART_CLOCK_HZ, 0x1fff,
                                 HEADER_AREA / CART_HEADER_SIZE, CART_HEADER_SIZE, destination);
    }
    for (uint32_t offset = 0; offset < HEADER_AREA; offset += CART_HEADER_SIZE) {
        const uint8_t command[8] = {0, 0, 0, offset >> 8, offset};
        if (!cart_bus_exchange(command, CART_CLOCK_HZ, 0x1fff, 1, CART_HEADER_SIZE,
                               destination + offset / sizeof(uint32_t))) return false;
    }
    return true;
}

static bool repeated_prepare(const uint8_t *command, uint32_t clock, uint32_t gap, uint32_t delay) {
    if (!cart_bus_exchange(command, clock, gap, 1, 0, NULL)) return false;
    busy_wait_us_32(delay);
    return true;
}

static enum ndsc_status secure_phase(const uint8_t *payload, const uint8_t *header, uint32_t chip_id,
                                     uint8_t *destination) {
    const uint8_t *commands = payload + 7;
    const bool repeated = (chip_id & 0x80000000u) != 0;
    uint32_t secure = read_le32(header + 0x64);
    uint32_t gap = (secure & 0x1fff) + ((secure >> 16) & 0x3f);
    if (gap > 0x1fff || (!repeated && gap != SECURE_GAP)) return NDSC_UNSUPPORTED_CART;
    /* ROM header timeout units are 256 cycles of the 33.514 MHz bus clock. */
    uint32_t pause = (((read_le32(header + 0x6c) >> 16 & 0x3fff) + 3) * 7639 + 999) / 1000;
    uint32_t clock = (secure & (1u << 27)) ? CART_CLOCK_HZ : CART_CLOCK_FAST_HZ;
    uint8_t *rx = (uint8_t *)receive;

    if (!cart_bus_exchange(commands, data_clock, 0, 1, 0, NULL)) return NDSC_BUS_ERROR;
    if (repeated) {
        if (!repeated_prepare(commands + 8, clock, gap, pause) ||
            !cart_bus_exchange(commands + 8, clock, gap, 1, 0, NULL)) return NDSC_BUS_ERROR;
    } else if (!cart_bus_exchange(commands + 8, clock, 0, 1, SECURE_GAP, NULL)) {
        return NDSC_BUS_ERROR;
    }

    const uint8_t seed_bytes[8] = {0xE8, 0x4D, 0x5A, 0xB1, 0x17, 0x8F, 0x99, 0xD5};
    uint32_t nonce = (uint32_t)payload[4] | ((uint32_t)payload[5] << 8) |
                     ((uint32_t)payload[6] << 16);
    seed_x = reverse_seed(((uint64_t)nonce << 15) | 0x6000 | seed_bytes[header[0x13] & 7]);
    seed_y = reverse_seed(UINT64_C(0x5C879B9B05));
    uint32_t dummy = repeated ? 0 : SECURE_GAP;
    if ((repeated && !repeated_prepare(commands + 16, clock, gap, pause)) ||
        !cart_bus_exchange(commands + 16, clock, repeated ? gap : 0, 1, dummy + 4, receive)) {
        return NDSC_BUS_ERROR;
    }
    key2(rx, dummy + 4);
    if (read_le32(rx + dummy) != chip_id) return NDSC_KEY1_ID_MISMATCH;

    for (unsigned block = 0; block < 4; ++block) {
        const uint8_t *command = commands + (3 + block) * 8;
        if (repeated) {
            uint32_t block_gap = secure & 0x1fff;
            if (!repeated_prepare(command, clock, block_gap, pause)) return NDSC_BUS_ERROR;
            for (unsigned page = 0; page < SECURE_BLOCK / CART_HEADER_SIZE; ++page) {
                if (!cart_bus_exchange(command, clock, block_gap, 1, CART_HEADER_SIZE, receive)) return NDSC_BUS_ERROR;
                key2(rx, CART_HEADER_SIZE);
                memcpy(destination + block * SECURE_BLOCK + page * CART_HEADER_SIZE, rx, CART_HEADER_SIZE);
            }
        } else {
            if (!cart_bus_exchange(command, clock, 0, 1, SECURE_RESPONSE, receive)) return NDSC_BUS_ERROR;
            key2(rx, SECURE_RESPONSE);
            for (unsigned page = 0; page < SECURE_BLOCK / CART_HEADER_SIZE; ++page) {
                memcpy(destination + block * SECURE_BLOCK + page * CART_HEADER_SIZE,
                       rx + SECURE_GAP + page * (CART_HEADER_SIZE + SECURE_BLOCK_GAP), CART_HEADER_SIZE);
            }
        }
    }

    if ((repeated && !repeated_prepare(commands + 56, clock, gap, pause)) ||
        !cart_bus_exchange(commands + 56, clock, repeated ? gap : 0, 1, dummy, receive)) {
        return NDSC_BUS_ERROR;
    }
    key2(rx, dummy);

    uint32_t main_id;
    uint8_t main_id_command[8] = {0xb8};
    if (!main_read(main_id_command, 4, &main_id)) return NDSC_BUS_ERROR;
    return main_id == chip_id ? NDSC_OK : NDSC_KEY2_ID_MISMATCH;
}

static enum ndsc_status start(const uint8_t *payload, size_t size) {
    const uint8_t *header = (const uint8_t *)header_area;
    const uint8_t id_command[8] = {0x90};
    uint32_t chip_id;
    if (!cart_bus_open() || !cart_bus_exchange(id_command, CART_CLOCK_HZ, 0, 1, 4, &chip_id) ||
        !read_rom_header(chip_id, header_area)) {
        return NDSC_BUS_ERROR;
    }

    const bool enhanced = header[0x12] == 2;
    const unsigned id_capacity = chip_id >> 8 & 0xff;
    const unsigned manufacturer = chip_id & 0xff;
    const uint32_t chip_size = id_capacity >= 0xfe ? (256u - id_capacity) << 28 :
                               id_capacity <= 0x7f ? (id_capacity + 1u) << 20 : 0;
    uint32_t nominal = header[0x14] <= 12 ? (128u * 1024u) << header[0x14] : 0;
    uint32_t control = read_le32(header + 0x60);
    if (memcmp(header + 0x0c, payload, 4) || (header[0x12] != 0 && !enhanced) ||
        crc16(header, 0x15e) != (header[0x15e] | header[0x15f] << 8) ||
        chip_id & 0x18000000u || (enhanced && !(chip_id & 0x40000000u)) ||
        (manufacturer != 0xc2 && manufacturer != 0x80) ||
        !nominal || nominal != chip_size || (control & 0x50402000u) != 0x00402000u) {
        return NDSC_UNSUPPORTED_CART;
    }
    data_clock = (control & (1u << 27)) ? CART_CLOCK_HZ : CART_CLOCK_FAST_HZ;
    data_gap = control & 0x1fff;

    enum ndsc_status status = secure_phase(payload, header, chip_id, secure_area);
    if (status != NDSC_OK) return status;
    uint32_t arm9 = read_le32(header + 0x20);
    if (arm9 < SECURE_START || arm9 >= MAIN_START ||
        crc16(secure_area + arm9 - SECURE_START, MAIN_START - arm9) !=
        (header[0x6c] | header[0x6d] << 8)) return NDSC_SECURE_MISMATCH;
    uint32_t length = enhanced ? read_le32(header + 0x80) : nominal;
    if (length < MAIN_START || length > nominal || length % CART_HEADER_SIZE) return NDSC_UNSUPPORTED_CART;
    if (size == CART_ROM_TWL_BEGIN_SIZE) {
        uint32_t arm9i = read_le32(header + 0x1c0);
        uint32_t used = read_le32(header + 0x210);
        if (!enhanced || (header[0x1bf] & 0x80) || (header[0x1c] & 4) ||
            arm9i < length || arm9i > nominal - sizeof twl_secure_area ||
            arm9i % CART_HEADER_SIZE || used < arm9i + sizeof twl_secure_area || used > nominal) {
            return NDSC_UNSUPPORTED_CART;
        }
        /* Hardware reset selects a fresh KEY1 session for the DSi area. */
        cart_bus_close();
        uint32_t twl_id;
        if (!cart_bus_open() || !cart_bus_exchange(id_command, CART_CLOCK_HZ, 0, 1, 4, &twl_id) ||
            twl_id != chip_id) return NDSC_BUS_ERROR;
        status = secure_phase(payload + CART_ROM_BEGIN_SIZE, header, chip_id, twl_secure_area);
        if (status != NDSC_OK) return status;
        twl_secure_start = arm9i;
        length = nominal;
    }
    rom_length = length;
    return NDSC_OK;
}

enum ndsc_status cart_rom_begin(const uint8_t *payload, size_t size) {
    if ((size != CART_ROM_BEGIN_SIZE && size != CART_ROM_TWL_BEGIN_SIZE) || payload[7] != 0x3c ||
        (size == CART_ROM_TWL_BEGIN_SIZE &&
         (payload[CART_ROM_BEGIN_SIZE + 7] != 0x3d || memcmp(payload, payload + CART_ROM_BEGIN_SIZE, 4)))) {
        return NDSC_INVALID;
    }
    cart_rom_end();
    enum ndsc_status status = start(payload, size);
    if (status != NDSC_OK) cart_rom_end();
    return status;
}

static uint32_t page_key2[CART_HEADER_SIZE / sizeof(uint32_t)];

static void prepare_page_key2(void) {
    memset(page_key2, 0, sizeof page_key2);
    key2((uint8_t *)page_key2, sizeof page_key2);
}

static bool read_data(uint32_t offset, uint32_t *destination) {
    uint8_t command[8] = {0xB7, offset >> 24, offset >> 16, offset >> 8, offset};
    key2(command, sizeof command);
    /* PIO and DMA receive the encrypted page while the CPU generates its keystream. */
    if (!cart_bus_read_page(command, data_clock, data_gap, destination, prepare_page_key2)) {
        cart_rom_end();
        return false;
    }
    for (size_t i = 0; i < count_of(page_key2); ++i) destination[i] ^= page_key2[i];
    return true;
}

enum ndsc_status cart_rom_banner(uint8_t page, uint8_t data[CART_HEADER_SIZE]) {
    if (!cart_rom_open()) {
        return NDSC_LOCKED;
    }
    const uint8_t *header = (const uint8_t *)header_area;
    uint32_t banner = read_le32(header + 0x68);
    if (page > 6 || banner < MAIN_START || banner >= rom_length) {
        return NDSC_INVALID;
    }
    uint32_t offset = (banner & ~(CART_HEADER_SIZE - 1u)) + page * CART_HEADER_SIZE;
    if (offset > rom_length - CART_HEADER_SIZE) {
        return NDSC_INVALID;
    }
    uint32_t words[CART_HEADER_SIZE / sizeof(uint32_t)];
    if (!read_data(offset, words)) {
        return NDSC_BUS_ERROR;
    }
    memcpy(data, words, CART_HEADER_SIZE);
    return NDSC_OK;
}

static enum ndsc_status read_range(uint32_t offset, uint32_t size, uint8_t *data) {
    while (size) {
        const uint32_t step = CART_HEADER_SIZE;
        if (offset < HEADER_AREA) {
            memcpy(data, (const uint8_t *)header_area + offset, step);
        } else if (offset < SECURE_START) {
            memset(data, 0, step);
        } else if (offset < MAIN_START) {
            memcpy(data, secure_area + offset - SECURE_START, step);
        } else if (twl_secure_start && offset >= twl_secure_start && offset - twl_secure_start < sizeof twl_secure_area) {
            memcpy(data, twl_secure_area + offset - twl_secure_start, step);
        } else {
            if (!read_data(offset, (uint32_t *)data)) return NDSC_BUS_ERROR;
        }
        data += step;
        offset += step;
        size -= step;
    }
    return NDSC_OK;
}

enum ndsc_status cart_rom_read(uint32_t offset, uint32_t size, const uint8_t **data) {
    if (!cart_rom_open()) return NDSC_LOCKED;
    if (!size || size > CART_ROM_BATCH_BYTES || (size & (CART_HEADER_SIZE - 1u)) ||
        (offset & (CART_HEADER_SIZE - 1u)) || size > rom_length || offset > rom_length - size) {
        return NDSC_INVALID;
    }
    if (size != cached_size || offset != next_offset - cached_size) {
        if (offset != next_offset) return NDSC_INVALID;
        if (prefetched_size == size) {
            uint32_t *previous = cached_data;
            cached_data = prefetched_data;
            prefetched_data = previous;
        } else {
            enum ndsc_status status = read_range(offset, size, (uint8_t *)cached_data);
            if (status != NDSC_OK) return status;
        }
        prefetched_size = 0;
        next_offset += size;
        cached_size = size;
    }
    *data = (const uint8_t *)cached_data;
    return NDSC_OK;
}

void cart_rom_prefetch(void) {
    if (!cart_rom_open() || prefetched_size || rom_length - next_offset < CART_ROM_BATCH_BYTES) return;
    if (read_range(next_offset, CART_ROM_BATCH_BYTES, (uint8_t *)prefetched_data) == NDSC_OK) {
        prefetched_size = CART_ROM_BATCH_BYTES;
    }
}
