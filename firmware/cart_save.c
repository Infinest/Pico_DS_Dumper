#include "cart_save.h"
#ifdef NDSCART_ENABLE_ROM
#include "cart_rom.h"
#endif

#include <string.h>
#include "hardware/clocks.h"
#include "hardware/pio.h"
#include "hardware/structs/io_bank0.h"
#include "pico/stdlib.h"
#include "board_config.h"
#include "cart_save.pio.h"

/* No host-supplied SPI command reaches the slot. */
enum { SPI_READ_STATUS = 0x05, SPI_READ_ID = 0x9F, SPI_READ = 0x03 };
static uint8_t active_profile;
static bool infrared;
static bool bluetooth;
static bool keep_reset_released;
enum { IR_BRIDGE_DELAY_US = 63, SAVE_CAPACITY_STEP = 8u * 1024u };
#ifdef NDSCART_ENABLE_RESTORE
typedef struct {
    uint8_t opcode;
    uint8_t ready_status;
    uint16_t chunk_size;
    uint32_t sector_size;
    uint16_t erase_timeout_ms;
    uint8_t erase_opcode;
    bool security_register;
} write_geometry;

/* Page-write flash erases inside opcode 0x0A. EEPROM and FRAM use opcode 0x02. */
static const write_geometry flash_write = {.opcode = 0x0a, .chunk_size = CART_SAVE_PAGE_SIZE};
static const write_geometry fram_write = {.opcode = 0x02, .chunk_size = CART_SAVE_PAGE_SIZE};
static const write_geometry small_eeprom_write = {.opcode = 0x02, .ready_status = 0xf0, .chunk_size = 16};
static const write_geometry mirrored_write = {.opcode = 0x02, .chunk_size = 16};
static const write_geometry resolved_write = {.opcode = 0x02, .chunk_size = CART_SAVE_MIRROR_WORD_BYTES};
static uint8_t resolved_profile;
static uint8_t resolved_header[CART_HEADER_SIZE];
static uint8_t resolved_id[CART_ID_SIZE];
static bool mirror_candidate;
static const write_geometry *active_write;
enum { MX25_SECTOR_SIZE = 4096, MX25_SECTOR_ERASE = 0x20, M25P64_SECTOR_SIZE = 65536 };
static const write_geometry mx25l6445e_write = {
    .opcode = 0x02, .chunk_size = CART_SAVE_PAGE_SIZE, .sector_size = MX25_SECTOR_SIZE,
    .erase_opcode = MX25_SECTOR_ERASE, .erase_timeout_ms = 350, .security_register = true,
};
static const write_geometry m25p64_write = {
    .opcode = 0x02, .chunk_size = CART_SAVE_PAGE_SIZE, .sector_size = M25P64_SECTOR_SIZE,
    .erase_opcode = 0xd8, .erase_timeout_ms = 3200,
};
static const write_geometry mx25l1021e_write = {
    .opcode = 0x02, .chunk_size = 32, .sector_size = MX25_SECTOR_SIZE,
    .erase_opcode = MX25_SECTOR_ERASE, .erase_timeout_ms = 350,
};
static uint8_t nor_sector[M25P64_SECTOR_SIZE];
static uint32_t nor_sector_base;
static uint32_t nor_sector_received;

void cart_save_cancel_write(void) {
    nor_sector_received = 0;
}

#endif

static bool spi_transfer(const uint8_t *command, size_t prefix_length, const uint8_t *tx,
                         uint8_t *data, size_t length, bool bias_up) {
    const size_t bridge_prefix = infrared ? 1 : 0;
    const size_t count = bridge_prefix + prefix_length + length;
    PIO pio = pio0;
    int sm = pio_claim_unused_sm(pio, false);
    if (sm < 0) {
        return false;
    }
    int program_offset = pio_add_program(pio, &cart_save_program);
    if (program_offset < 0) {
        pio_sm_unclaim(pio, (uint)sm);
        return false;
    }

    cart_controls_init();
    gpio_put(CART_CLK, false);
    gpio_put(CART_RESET, true);
    gpio_set_pulls(CART_SAVE_MISO, bias_up, !bias_up);
    pio_sm_config config = cart_save_program_get_default_config((uint)program_offset);
    sm_config_set_out_pins(&config, CART_SAVE_MOSI, 1);
    sm_config_set_in_pins(&config, CART_SAVE_MISO);
    sm_config_set_sideset_pins(&config, CART_CLK);
    sm_config_set_out_shift(&config, false, false, 32);
    sm_config_set_in_shift(&config, false, false, 32);
    sm_config_set_clkdiv(&config, (float)clock_get_hz(clk_sys) / (4 * (bluetooth ? CART_CLOCK_HZ : CART_SAVE_CLOCK_HZ)));
    pio_sm_init(pio, (uint)sm, (uint)program_offset, &config);
    pio_interrupt_clear(pio, 1);
    uint32_t outputs = (1u << CART_SAVE_MOSI) | (1u << CART_CLK);
    pio_sm_set_pindirs_with_mask(pio, (uint)sm, outputs, outputs | (1u << CART_SAVE_MISO));
    pio_sm_set_pins_with_mask(pio, (uint)sm, 0, outputs);
    pio_sm_put(pio, (uint)sm, count - 1);
    pio_gpio_init(pio, CART_SAVE_MOSI);
    pio_gpio_init(pio, CART_CLK);
    /* The IR microcontroller needs time to start after cartridge reset.
     * Let weak pulls settle before sampling the high-impedance address phase. */
    const bool probe_address = prefix_length == 1 && command[0] == SPI_READ;
    busy_wait_us_32(infrared ? 5000 : probe_address ? 30 : 2);
    gpio_put(CART_SAVE_CS, false);
    pio_sm_set_enabled(pio, (uint)sm, true);
    absolute_time_t deadline = make_timeout_time_ms(25);
    size_t sent = 0, received = 0;
    while (!time_reached(deadline)) {
        if (sent < count && (!infrared || sent == 0 || received != 0) && !pio_sm_is_tx_fifo_full(pio, (uint)sm)) {
            uint8_t byte = 0;
            if (sent >= bridge_prefix) {
                size_t index = sent - bridge_prefix;
                byte = index < prefix_length ? command[index] :
                       tx ? tx[index - prefix_length] : 0;
            }
            pio_sm_put(pio, (uint)sm, (uint32_t)byte << 24);
            ++sent;
        }
        if (!pio_sm_is_rx_fifo_empty(pio, (uint)sm)) {
            uint8_t byte = (uint8_t)pio_sm_get(pio, (uint)sm);
            if (data && received >= bridge_prefix + prefix_length) {
                data[received - bridge_prefix - prefix_length] = byte;
            }
            ++received;
            /* The bridge switches to the save chip with CS held low. */
            if (infrared && received == 1) busy_wait_us_32(IR_BRIDGE_DELAY_US);
        }
        if (received == count && pio_interrupt_get(pio, 1)) {
            break;
        }
    }
    bool complete = received == count && pio_interrupt_get(pio, 1);
    gpio_put(CART_SAVE_CS, true);
    if (infrared) busy_wait_us_32(IR_BRIDGE_DELAY_US);
    gpio_set_function(CART_SAVE_MOSI, GPIO_FUNC_SIO);
    gpio_set_function(CART_CLK, GPIO_FUNC_SIO);
    gpio_put(CART_CLK, true);
    if (!keep_reset_released)
    {
        gpio_put(CART_RESET, false);
    }
    gpio_disable_pulls(CART_SAVE_MISO);
    pio_sm_set_enabled(pio, (uint)sm, false);
    pio_interrupt_clear(pio, 1);
    pio_remove_program(pio, &cart_save_program, (uint)program_offset);
    pio_sm_unclaim(pio, (uint)sm);
    return complete;
}

static bool exchange(uint8_t opcode, uint32_t offset, uint8_t *data, size_t length, bool bias_up) {
    const uint8_t command[] = {opcode, offset >> 16, offset >> 8, offset};
    size_t prefix_length = opcode == SPI_READ ? sizeof command : 1;
    return spi_transfer(command, prefix_length, NULL, data, length, bias_up);
}

typedef struct {
    uint8_t number;
    uint8_t address_bytes;
    uint32_t capacity;
} save_profile;

static const save_profile save_profiles[] = {
    {CART_SAVE_FLASH_256K, 3, 256u * 1024u},
    {2, 1, 512u},         /* EEPROM, A8 in the opcode */
    {3, 2, 8u * 1024u},   /* EEPROM */
    {4, 2, 64u * 1024u},  /* EEPROM */
    {5, 3, 128u * 1024u}, /* EEPROM */
    {6, 2, 8u * 1024u},   /* FRAM */
    {7, 2, 32u * 1024u},  /* FRAM */
    {8, 3, 128u * 1024u}, /* Flash */
    {9, 3, 512u * 1024u},
    {10, 3, 1024u * 1024u},
    {11, 3, 8192u * 1024u},
    {12, 3, 8192u * 1024u}, /* MX25L6445E with verified 4 KiB erase support */
    {13, 2, 16u * 1024u}, /* Mirrored SPI EEPROM/FRAM */
    {14, 3, 8192u * 1024u}, /* M25P64 with 64 KiB sectors */
    {18, 0, 32u * 1024u}, /* BCM2070B0 Bluetooth cartridge */
    {20, 2, 24u * 1024u}, /* Verified by the mirror test only */
    {21, 2, 40u * 1024u},
    {22, 2, 48u * 1024u},
    {23, 2, 56u * 1024u},
};

static const save_profile *profile_for(uint8_t number) {
    for (size_t i = 0; i < count_of(save_profiles); ++i) {
        if (save_profiles[i].number == number) return &save_profiles[i];
    }
    return NULL;
}

typedef struct {
    uint8_t id[3];
    uint8_t profile;
    bool page_write;
} save_chip;

static const save_chip flash_chips[] = {
    {{0x62, 0x16, 0x00}, CART_SAVE_FLASH_256K, true}, /* LE25FW203A */
    {{0x20, 0x40, 0x11}, 8, true},  /* M45PE10 */
    {{0x20, 0x40, 0x12}, CART_SAVE_FLASH_256K, true}, /* M45PE20 */
    {{0x20, 0x40, 0x13}, 9, true},  /* M45PE40 */
    {{0x20, 0x40, 0x14}, 10, true}, /* M45PE80 */
    {{0xc2, 0x20, 0x17}, 11, false}, /* Macronix 64-Mbit NOR */
    {{0x20, 0x20, 0x17}, 14, false}, /* ST/Numonyx M25P64 */
    {{0x62, 0x11, 0x00}, 9, true},   /* Sanyo LE25FW403A */
    {{0x20, 0x80, 0x13}, 9, true},   /* ST M25PE40 */
    {{0xc2, 0x22, 0x11}, 8, false},  /* Macronix MX25L1021E */
};

static size_t memory_command(uint8_t command[4], uint8_t opcode,
                             const save_profile *profile, uint32_t offset) {
    command[0] = opcode;
    switch (profile->address_bytes) {
    case 1:
        command[0] |= (offset & 0x100) ? 0x08 : 0;
        command[1] = (uint8_t)offset;
        break;
    case 2:
        command[1] = (uint8_t)(offset >> 8);
        command[2] = (uint8_t)offset;
        break;
    case 3:
        command[1] = (uint8_t)(offset >> 16);
        command[2] = (uint8_t)(offset >> 8);
        command[3] = (uint8_t)offset;
        break;
    default:
        return 0;
    }
    return 1 + profile->address_bytes;
}

static bool read_memory(const save_profile *profile, uint32_t offset, uint8_t *data,
                        size_t length, bool bias_up) {
    uint8_t command[4];
    size_t command_length = memory_command(command, SPI_READ, profile, offset);
    return command_length && spi_transfer(command, command_length, NULL, data, length, bias_up);
}

void cart_save_forget(void) {
    active_profile = 0;
    infrared = bluetooth = false;
#ifdef NDSCART_ENABLE_RESTORE
    active_write = NULL;
    mirror_candidate = false;
    cart_save_cancel_write();
#endif
}

#ifdef NDSCART_ENABLE_RESTORE
void cart_save_clear_resolution(void) {
    resolved_profile = 0;
}
#endif

static bool valid_cartridge_header(const uint8_t header[CART_HEADER_SIZE]) {
    uint16_t crc = 0xffff;
    for (size_t i = 0; i < 0x15e; ++i) {
        crc ^= header[i];
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1) ? 0xa001 : 0);
        }
    }
    const uint8_t unit = header[0x12];
    return (unit == 0 || unit == 2 || unit == 3) && crc == (header[0x15e] | (header[0x15f] << 8));
}

/* Observe how many address bytes elapse before the chip drives MISO.
 * Only call this for a status-responding direct-SPI device. */
static uint8_t observed_address_width(void) {
    const uint8_t opcode = SPI_READ;
    uint8_t up[8], down[8];
    if (!spi_transfer(&opcode, 1, NULL, down, sizeof down, false) ||
        !spi_transfer(&opcode, 1, NULL, up, sizeof up, true)) return 0;
    uint8_t width = 0;
    while (width < sizeof up && up[width] == 0xff && down[width] == 0) ++width;
    if (width < 1 || width > 3 || memcmp(up + width, down + width, sizeof up - width)) return 0;
    return width;
}

#ifdef NDSCART_ENABLE_RESTORE
/* MX25L6445E reports its 64-Mbit density and 4-KiB erase opcode in the SFDP basic table. */
static bool supports_nor_restore(void) {
    uint8_t header[16], basic[36], security;
    const uint8_t read_sfdp[] = {0x5a, 0, 0, 0, 0};
    if (!spi_transfer(read_sfdp, sizeof read_sfdp, NULL, header, sizeof header, true) ||
        memcmp(header, "SFDP", 4) || header[5] != 1 || header[8] != 0 || header[10] != 1 || header[11] < 9) {
        return false;
    }
    const uint8_t read_basic[] = {0x5a, header[14], header[13], header[12], 0};
    const uint8_t density[] = {0xff, 0xff, 0xff, 0x03};
    if (!spi_transfer(read_basic, sizeof read_basic, NULL, basic, sizeof basic, true) ||
        memcmp(basic + 4, density, sizeof density) || !exchange(0x2b, 0, &security, 1, true) ||
        (security & 0xf0)) return false; /* Individual protection or previous erase/program error. */
    for (size_t i = 28; i < 36; i += 2) {
        if (basic[i] == 12 && basic[i + 1] == MX25_SECTOR_ERASE) return true;
    }
    return false;
}
#endif

/* BCM2070B0 AUXSPI framing and the Texas save window are documented by PTSM.
 * IRQ is active-low, and GPIO edge latches let us observe short pulses. */
enum { BT_READ_FLASH = 0xfc4d, BT_WRITE_FLASH = 0xfc4c, BT_REPLY_HEADER = 7, BT_MAX_READ = 251 };
static const uint32_t bt_save_base = UINT32_C(0xff00d000);

static bool bt_wait_irq(void) {
    const uint32_t edge = (uint32_t)GPIO_IRQ_EDGE_FALL << (4 * (CART_IRQ % 8));
    const absolute_time_t deadline = make_timeout_time_ms(200);
    while (!time_reached(deadline)) {
        if (io_bank0_hw->intr[CART_IRQ / 8] & edge) return true;
        tight_loop_contents();
    }
    return false;
}

static void bt_begin(void) {
    gpio_init(CART_IRQ);
    gpio_pull_up(CART_IRQ);
    cart_controls_init();
    keep_reset_released = true;
    gpio_put(CART_RESET, true);
    sleep_ms(20);
}

static void bt_end(void) {
    keep_reset_released = false;
    gpio_put(CART_RESET, false);
    gpio_disable_pulls(CART_IRQ);
}

static bool bt_exchange(uint16_t opcode, const uint8_t *request, size_t request_size,
                        uint8_t *output, size_t length) {
    const uint8_t init[] = {0xff};
    const uint8_t send[] = {1, 0, request_size >> 8, request_size};
    const uint8_t receive[] = {2, 0};
    uint8_t reply[2 + BT_REPLY_HEADER + BT_MAX_READ];
    if (length > BT_MAX_READ) return false;
    gpio_acknowledge_irq(CART_IRQ, GPIO_IRQ_EDGE_FALL);
    if (!spi_transfer(init, sizeof init, NULL, NULL, 0, true) || !bt_wait_irq()) return false;
    gpio_acknowledge_irq(CART_IRQ, GPIO_IRQ_EDGE_FALL);
    if (!spi_transfer(send, sizeof send, request, NULL, request_size, true) || !bt_wait_irq()) return false;
    const uint16_t expected = BT_REPLY_HEADER + length;
    if (!spi_transfer(receive, sizeof receive, NULL, reply, expected + 2, true) ||
        ((reply[0] << 8) | reply[1]) != expected ||
        reply[2] != 4 || reply[3] != 0x0e || reply[4] != 4 + length ||
        reply[6] != (uint8_t)opcode || reply[7] != (opcode >> 8) || reply[8] != 0) return false;
    if (length) memcpy(output, reply + 2 + BT_REPLY_HEADER, length);
    return true;
}

static bool bt_read(uint32_t offset, uint8_t *out, size_t length) {
    while (length) {
        uint8_t count = length > BT_MAX_READ ? BT_MAX_READ : length;
        const uint32_t addr = bt_save_base + offset;
        const uint8_t request[] = {1, BT_READ_FLASH & 0xff, BT_READ_FLASH >> 8, 5,
                                   addr, addr >> 8, addr >> 16, addr >> 24, count};
        if (!bt_exchange(BT_READ_FLASH, request, sizeof request, out, count)) return false;
        offset += count;
        out += count;
        length -= count;
    }
    return true;
}

static bool bt_known_header(const uint8_t header[CART_HEADER_SIZE]) {
    static const struct { char region; char title[2]; } regions[] = {
        {'J', {'J', 'P'}}, {'I', {'I', 'T'}}, {'P', {'U', 'K'}},
        {'S', {'S', 'P'}}, {'D', {'G', 'E'}}, {'F', {'F', 'R'}},
    };
    if (memcmp(header, "TEXAS", 5) || memcmp(header + 0x0c, "UZP", 3)) return false;
    for (size_t i = 0; i < count_of(regions); ++i) {
        if (header[0x0f] == regions[i].region && !memcmp(header + 5, regions[i].title, 2)) return true;
    }
    return false;
}

/* A device with this capacity would mirror each tested address pair. */
static enum ndsc_status compare_save_ranges(const save_profile *profile, uint32_t distance, bool *distinct) {
    uint8_t lower[128], upper[sizeof lower];
    const uint32_t remaining = profile->capacity - distance;
    const uint32_t length = distance < remaining ? distance : remaining;
    *distinct = false;
    for (uint32_t offset = 0; offset < length; offset += sizeof lower) {
        if (!read_memory(profile, offset, lower, sizeof lower, true) ||
            !read_memory(profile, offset + distance, upper, sizeof upper, true)) {
            return NDSC_BUS_ERROR;
        }
        for (size_t i = 0; i < sizeof lower; ++i) {
            if (lower[i] == upper[i]) continue;
            uint8_t low, high;
            if (!read_memory(profile, offset + i, &low, 1, false) ||
                !read_memory(profile, offset + distance + i, &high, 1, false) ||
                low != lower[i] || high != upper[i]) {
                return NDSC_BUS_ERROR;
            }
            *distinct = true;
            return NDSC_OK;
        }
    }
    return NDSC_OK;
}

enum ndsc_status cart_save_probe(uint8_t requested_profile, uint8_t evidence[CART_SAVE_EVIDENCE]) {
    cart_save_forget();
    const bool compare_capacity = requested_profile == CART_SAVE_PROBE_COMPARE_64K;
    const save_profile *requested = profile_for(compare_capacity ? 4 : requested_profile);
    if (requested_profile && (!requested || (requested_profile >= 20 && requested_profile <= 23))) return NDSC_INVALID;
    uint8_t header[CART_HEADER_SIZE];
    uint8_t rom_id[CART_ID_SIZE];
    if (!cart_read_header(header) || !cart_read_id(rom_id)) {
#ifdef NDSCART_ENABLE_RESTORE
        cart_save_clear_resolution();
#endif
        return NDSC_BUS_ERROR;
    }
#ifdef NDSCART_ENABLE_RESTORE
    if (resolved_profile && (memcmp(resolved_header, header, sizeof header) ||
                             memcmp(resolved_id, rom_id, sizeof rom_id))) cart_save_clear_resolution();
#endif
#ifdef NDSCART_ENABLE_ROM
    if ((rom_id[3] & 0x18) == 8 && valid_cartridge_header(header)) {
        uint32_t id = (uint32_t)rom_id[0] | ((uint32_t)rom_id[1] << 8) |
                      ((uint32_t)rom_id[2] << 16) | ((uint32_t)rom_id[3] << 24);
        uint32_t rom_end, save_base, save_size;
        const uint8_t nand = cart_rom_nand_profile(header, id, &rom_end, &save_base, &save_size);
        if (!nand) return NDSC_UNSUPPORTED_CART;
        memset(evidence, 0, CART_SAVE_EVIDENCE);
        memcpy(evidence + 1, rom_id, 3);
        memcpy(evidence + 5, rom_id, 3);
        evidence[8] = nand;
        return NDSC_OK;
    }
#endif
    if (valid_cartridge_header(header) && !(rom_id[3] & 0x18) && bt_known_header(header)) {
        uint8_t sample[4];
        bluetooth = true;
        bt_begin();
        bool read = bt_read(0, sample, sizeof sample);
        bt_end();
        if (!read) return NDSC_BUS_ERROR;
        memset(evidence, 0, CART_SAVE_EVIDENCE);
        evidence[8] = active_profile = 18;
        return NDSC_OK;
    }
    const bool header_infrared = header[0x0c] == 'I';
    const bool rom_id_infrared = (rom_id[2] & 1) != 0;
    if (!valid_cartridge_header(header) || (rom_id[3] & 0x18) ||
        (header[0x12] == 3 && !(rom_id[3] & 0x40)) ||
        !memcmp(header + 0x0c, "UZP", 3)) {
        return NDSC_UNSUPPORTED_CART;
    }

    /* IR games use the Ixxx header class. If only the ROM ID claims IR,
     * identify the direct-SPI device before sending 03h, which would be
     * a RAM write on a real IR bridge without the prefix. */
    infrared = header_infrared;

    uint8_t ids[2][9];
    for (unsigned i = 0; i < 2; ++i) {
        uint8_t *sample = evidence + i * 4;
        if (!exchange(SPI_READ_STATUS, 0, sample, 1, i == 0) ||
            !exchange(SPI_READ_ID, 0, ids[i], sizeof ids[i], i == 0)) {
            return NDSC_BUS_ERROR;
        }
        memcpy(sample + 1, ids[i], 3);
    }
    evidence[8] = 0;
    const bool explorers_of_sky = !infrared && !memcmp(header + 0x0c, "C2S", 3);
    if (evidence[0] != evidence[4] ||
        ((evidence[0] & 3) && !(explorers_of_sky && evidence[0] == 2))) return NDSC_OK;

    const bool stable_id = !memcmp(ids[0], ids[1], 3);
    const uint8_t absent_up[] = {0xff, 0xff, 0xff};
    const uint8_t absent_down[] = {0, 0, 0};
    const bool floating_id = !memcmp(ids[0], absent_up, 3) && !memcmp(ids[1], absent_down, 3);
    if (stable_id) {
        for (size_t i = 0; i < count_of(flash_chips); ++i) {
            const save_chip *chip = &flash_chips[i];
            if (!memcmp(ids[0], chip->id, 3)) {
                active_profile = chip->profile;
#ifdef NDSCART_ENABLE_RESTORE
                if (chip->page_write && evidence[0] == flash_write.ready_status) {
                    active_write = &flash_write;
                }
                if (chip->profile == 11 && !infrared && evidence[0] == 0 &&
                    !memcmp(header + 0x0c, "VAA", 3) && supports_nor_restore()) {
                    active_profile = 12;
                    active_write = &mx25l6445e_write;
                }
                if (chip->profile == 14 && !infrared && evidence[0] == 0 &&
                    !memcmp(header + 0x0c, "VAA", 3)) {
                    active_write = &m25p64_write;
                }
                if (chip->id[0] == 0xc2 && chip->id[1] == 0x22 && chip->id[2] == 0x11 &&
                    evidence[0] == mx25l1021e_write.ready_status) {
                    active_write = &mx25l1021e_write;
                }
#endif
                break;
            }
        }
        const uint8_t fram_manufacturer[] = {0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0xc2};
        if (!memcmp(ids[0], ids[1], sizeof ids[0]) &&
            !memcmp(ids[0], fram_manufacturer, sizeof fram_manufacturer) &&
            ids[0][7] == 0x22 && (ids[0][8] == 0x08 || ids[0][8] == 0x48)) {
            active_profile = 7;
#ifdef NDSCART_ENABLE_RESTORE
            if (evidence[0] == fram_write.ready_status) active_write = &fram_write;
#endif
            for (unsigned i = 0; i < 2; ++i) memcpy(evidence + i * 4 + 1, ids[i] + 6, 3);
        }
    }
    if (rom_id_infrared && !infrared && !active_profile) return NDSC_OK;
    uint8_t width = active_profile ? 0 : observed_address_width();
    if (compare_capacity) {
        if (infrared || width != 2 || !floating_id || evidence[0] != 0) return NDSC_OK;
        /* Exclude every smaller 8 KiB multiple before accepting the full range. */
        for (uint32_t distance = SAVE_CAPACITY_STEP; distance < requested->capacity; distance += SAVE_CAPACITY_STEP) {
            bool distinct;
            enum ndsc_status status = compare_save_ranges(requested, distance, &distinct);
            if (status != NDSC_OK || !distinct) return status;
        }
        active_profile = requested->number | CART_SAVE_EXPERIMENTAL;
        evidence[8] = active_profile;
        return NDSC_OK;
    }
    if (explorers_of_sky && width == 3 && floating_id && (evidence[0] == 0 || evidence[0] == 2)) {
        active_profile = 5;
#ifdef NDSCART_ENABLE_RESTORE
        active_write = &mirrored_write;
#endif
        evidence[8] = active_profile;
        return NDSC_OK;
    }
#ifdef NDSCART_ENABLE_RESTORE
    mirror_candidate = !infrared && width == 2 && floating_id && evidence[0] == 0;
    if (mirror_candidate && resolved_profile && !requested_profile) {
        active_profile = resolved_profile | CART_SAVE_RESOLVED;
        active_write = &resolved_write;
        evidence[8] = active_profile;
        return NDSC_OK;
    }
    if (mirror_candidate && !requested_profile) evidence[8] = CART_SAVE_RESOLVED;
    if (mirror_candidate && requested_profile == 4) {
        memcpy(resolved_header, header, sizeof header);
        memcpy(resolved_id, rom_id, sizeof rom_id);
    }
#endif
    if (width == 1 && floating_id && (evidence[0] & 0xf0) == 0xf0) {
        active_profile = 2;
#ifdef NDSCART_ENABLE_RESTORE
        if (evidence[0] == small_eeprom_write.ready_status) active_write = &small_eeprom_write;
#endif
    }
    if (active_profile) {
        evidence[8] = active_profile;
        return NDSC_OK;
    }

    /* An explicitly chosen geometry is a read-only experiment, never a write credential. */
    if (requested && requested->address_bytes != 1 &&
        requested->address_bytes == width && (floating_id || stable_id) && !(evidence[0] & 0xf0)) {
        uint8_t samples[2][16];
        for (unsigned i = 0; i < 2; ++i) {
            if (!read_memory(requested, requested->capacity - sizeof samples[i], samples[i],
                             sizeof samples[i], i == 0)) return NDSC_BUS_ERROR;
        }
        if (!memcmp(samples[0], samples[1], sizeof samples[0])) {
            active_profile = requested_profile | CART_SAVE_EXPERIMENTAL;
            evidence[8] = active_profile;
        }
    }
    return NDSC_OK;
}

enum ndsc_status cart_save_read(uint8_t profile, uint32_t offset, uint8_t out[CART_HEADER_SIZE]) {
    if (profile != active_profile) return NDSC_LOCKED;
    const save_profile *geometry = profile_for(profile & ~(CART_SAVE_EXPERIMENTAL | CART_SAVE_RESOLVED));
    if (!geometry || (offset & (CART_HEADER_SIZE - 1)) ||
        offset > geometry->capacity - CART_HEADER_SIZE) return NDSC_INVALID;
    if (bluetooth && profile == 18) {
        bt_begin();
        bool read = bt_read(offset, out, CART_HEADER_SIZE);
        bt_end();
        return read ? NDSC_OK : NDSC_BUS_ERROR;
    }
    if (geometry->address_bytes == 1) {
        return read_memory(geometry, offset, out, 256, true) &&
               read_memory(geometry, offset + 256, out + 256, 256, true) ? NDSC_OK : NDSC_BUS_ERROR;
    }
    return read_memory(geometry, offset, out, CART_HEADER_SIZE, true) ? NDSC_OK : NDSC_BUS_ERROR;
}

#ifdef NDSCART_ENABLE_RESTORE
enum { SPI_WRITE_ENABLE = 0x06, SPI_WRITE_DISABLE = 0x04, SPI_BUSY = 1, SPI_WRITE_ENABLED = 2 };

static enum ndsc_status write_chunk(const save_profile *profile, const write_geometry *geometry,
                                    uint32_t offset, const uint8_t *page) {
    const size_t length = geometry->chunk_size;
    const uint8_t ready = geometry->ready_status;
    uint8_t actual[CART_SAVE_PAGE_SIZE];
    uint8_t status;
    if (!exchange(SPI_READ_STATUS, 0, &status, 1, true) ||
        !read_memory(profile, offset, actual, length, true)) {
        return NDSC_BUS_ERROR;
    }
    if (status != ready) {
        return NDSC_RESTORE_FLASH_STATUS;
    }
    if (!memcmp(page, actual, length)) {
        return NDSC_OK;
    }
    if (!exchange(SPI_WRITE_ENABLE, 0, NULL, 0, true) ||
        !exchange(SPI_READ_STATUS, 0, &status, 1, true)) {
        return NDSC_BUS_ERROR;
    }
    if (status != (ready | SPI_WRITE_ENABLED)) {
        return NDSC_RESTORE_FLASH_STATUS;
    }

    uint8_t command[4];
    size_t command_length = memory_command(command, geometry->opcode, profile, offset);
    if (!command_length || !spi_transfer(command, command_length, page, NULL, length, true)) {
        return NDSC_BUS_ERROR;
    }
    absolute_time_t deadline = make_timeout_time_ms(350);
    do {
        sleep_us(500);
        if (!exchange(SPI_READ_STATUS, 0, &status, 1, true)) {
            return NDSC_BUS_ERROR;
        }
        if (!(status & SPI_BUSY)) {
            if (status != ready) {
                return NDSC_RESTORE_FLASH_STATUS;
            }
            if (!read_memory(profile, offset, actual, length, true)) {
                return NDSC_BUS_ERROR;
            }
            return memcmp(page, actual, length) ? NDSC_RESTORE_READBACK : NDSC_OK;
        }
    } while (!time_reached(deadline));
    return NDSC_RESTORE_FLASH_STATUS;
}

/* Each USB write request carries one page. Start a sector on its first page
 * and touch flash only after the complete sector has been received. */
static enum ndsc_status write_nor_sector_page(const save_profile *profile, const write_geometry *geometry,
                                              uint32_t offset, const uint8_t page[CART_SAVE_PAGE_SIZE]) {
    const size_t sector_size = geometry->sector_size;
    if (!nor_sector_received) {
        if (offset % sector_size) return NDSC_INVALID;
        nor_sector_base = offset;
    }
    if (offset != nor_sector_base + nor_sector_received) return NDSC_INVALID;
    memcpy(nor_sector + nor_sector_received, page, CART_SAVE_PAGE_SIZE);
    nor_sector_received += CART_SAVE_PAGE_SIZE;
    if (nor_sector_received < sector_size) return NDSC_OK;
    cart_save_cancel_write();

    bool erase = false;
    uint8_t current[CART_SAVE_PAGE_SIZE];
    for (size_t pos = 0; pos < sector_size && !erase; pos += sizeof current) {
        if (!read_memory(profile, nor_sector_base + pos, current, sizeof current, true)) return NDSC_BUS_ERROR;
        for (size_t i = 0; i < sizeof current; ++i) {
            if ((current[i] & nor_sector[pos + i]) != nor_sector[pos + i]) {
                erase = true;
                break;
            }
        }
    }
    if (erase) {
        uint8_t status, security = 0;
        if (!exchange(SPI_READ_STATUS, 0, &status, 1, true) ||
            (geometry->security_register && !exchange(0x2b, 0, &security, 1, true))) {
            return NDSC_BUS_ERROR;
        }
        if (status || (security & 0xf0)) return NDSC_RESTORE_FLASH_STATUS;
        if (!exchange(SPI_WRITE_ENABLE, 0, NULL, 0, true) || !exchange(SPI_READ_STATUS, 0, &status, 1, true)) {
            return NDSC_BUS_ERROR;
        }
        if (status != SPI_WRITE_ENABLED) return NDSC_RESTORE_FLASH_STATUS;
        uint8_t command[4];
        size_t length = memory_command(command, geometry->erase_opcode, profile, nor_sector_base);
        if (!spi_transfer(command, length, NULL, NULL, 0, true)) return NDSC_BUS_ERROR;
        absolute_time_t deadline = make_timeout_time_ms(geometry->erase_timeout_ms);
        do {
            if (time_reached(deadline)) return NDSC_RESTORE_FLASH_STATUS;
            sleep_us(500);
            if (!exchange(SPI_READ_STATUS, 0, &status, 1, true)) return NDSC_BUS_ERROR;
        } while (status & SPI_BUSY);
        if (geometry->security_register && !exchange(0x2b, 0, &security, 1, true)) return NDSC_BUS_ERROR;
        if (status || (security & 0xf0)) return NDSC_RESTORE_FLASH_STATUS;
        for (size_t pos = 0; pos < sector_size; pos += sizeof current) {
            if (!read_memory(profile, nor_sector_base + pos, current, sizeof current, true)) return NDSC_BUS_ERROR;
            for (size_t i = 0; i < sizeof current; ++i) {
                if (current[i] != 0xff) return NDSC_RESTORE_READBACK;
            }
        }
    }
    for (size_t pos = 0; pos < sector_size; pos += geometry->chunk_size) {
        enum ndsc_status status = write_chunk(profile, geometry, nor_sector_base + pos, nor_sector + pos);
        if (status != NDSC_OK) return status;
    }
    return NDSC_OK;
}

bool cart_save_can_resolve(void) {
    return mirror_candidate && active_profile == (4 | CART_SAVE_EXPERIMENTAL);
}

/* The four-byte word ends on an 8 KiB boundary and stays inside one page. */
enum { MIRROR_WORD_ADDRESS = SAVE_CAPACITY_STEP - CART_SAVE_MIRROR_WORD_BYTES };

static enum ndsc_status sample_mirror_words(const save_profile *profile, const uint8_t *originals,
                                             const uint8_t *pattern, uint8_t *mirrors) {
    *mirrors = 0;
    for (size_t i = 0; i < CART_SAVE_MIRROR_STEPS; ++i) {
        uint8_t word[CART_SAVE_MIRROR_WORD_BYTES];
        const uint8_t *original = originals + i * sizeof word;
        const uint32_t address = MIRROR_WORD_ADDRESS + i * SAVE_CAPACITY_STEP;
        if (!read_memory(profile, address, word, sizeof word, true)) return NDSC_BUS_ERROR;
        if (!memcmp(word, original, sizeof word)) continue;
        /* Change only where this word originally matched the anchor. */
        if (memcmp(word, pattern, sizeof word) || memcmp(original, originals, sizeof word)) {
            return NDSC_RESTORE_READBACK;
        }
        *mirrors |= 1u << i;
    }
    return NDSC_OK;
}

static enum ndsc_status restore_mirror_word(const save_profile *profile, const uint8_t *originals) {
    const absolute_time_t deadline = make_timeout_time_ms(350);
    uint8_t status;
    do {
        if (!exchange(SPI_READ_STATUS, 0, &status, 1, true)) return NDSC_BUS_ERROR;
        if (!(status & SPI_BUSY)) break;
        sleep_us(500);
    } while (!time_reached(deadline));
    if (status == SPI_WRITE_ENABLED && !exchange(SPI_WRITE_DISABLE, 0, NULL, 0, true)) {
        return NDSC_BUS_ERROR;
    }
    enum ndsc_status result = write_chunk(profile, &resolved_write, MIRROR_WORD_ADDRESS, originals);
    if (result != NDSC_OK) return result;
    uint8_t unchanged;
    return sample_mirror_words(profile, originals, originals, &unchanged);
}

enum ndsc_status cart_save_resolve(const uint8_t originals[CART_SAVE_MIRROR_BYTES], uint8_t *detected) {
    if (!cart_save_can_resolve()) return NDSC_LOCKED;
    const save_profile *profile = profile_for(4);
    static const uint8_t profiles[CART_SAVE_MIRROR_STEPS] = {3, 13, 20, 7, 21, 22, 23, 4};
    static const uint8_t pattern_masks[] = {0xff, 0x55};
    uint8_t mirrors[count_of(pattern_masks)] = {0};

    cart_save_clear_resolution();
    keep_reset_released = true;
    uint8_t unchanged;
    enum ndsc_status result = sample_mirror_words(profile, originals, originals, &unchanged);
    if (result == NDSC_OK) {
        for (size_t pass = 0; pass < count_of(pattern_masks); ++pass) {
            uint8_t pattern[CART_SAVE_MIRROR_WORD_BYTES];
            for (size_t i = 0; i < sizeof pattern; ++i) pattern[i] = originals[i] ^ pattern_masks[pass];
            result = write_chunk(profile, &resolved_write, MIRROR_WORD_ADDRESS, pattern);
            if (result != NDSC_OK) break;
            result = sample_mirror_words(profile, originals, pattern, &mirrors[pass]);
            if (result != NDSC_OK) break;
        }
        /* Even a failed transfer may have initiated a write. Restore once, then verify. */
        enum ndsc_status restore = restore_mirror_word(profile, originals);
        if (restore != NDSC_OK) result = restore;
    }
    keep_reset_released = false;
    gpio_put(CART_RESET, false);
    if (result != NDSC_OK) return result;
    if (mirrors[0] != mirrors[1] || !(mirrors[0] & 1u)) return NDSC_RESTORE_READBACK;

    size_t period = 1;
    while (period < CART_SAVE_MIRROR_STEPS && !(mirrors[0] & (1u << period))) ++period;
    uint8_t expected = 0;
    for (size_t i = 0; i < CART_SAVE_MIRROR_STEPS; i += period) expected |= 1u << i;
    if (mirrors[0] != expected) return NDSC_RESTORE_READBACK;

    *detected = resolved_profile = profiles[period - 1];
    return NDSC_OK;
}

static enum ndsc_status bt_write_page(uint32_t offset, const uint8_t page[CART_SAVE_PAGE_SIZE]) {
    enum { BT_WRITE_CHUNK = 128 };
    uint8_t actual[CART_SAVE_PAGE_SIZE];
    bt_begin();
    enum ndsc_status result = NDSC_BUS_ERROR;
    if (!bt_read(offset, actual, sizeof actual)) goto done;
    for (size_t i = 0; i < CART_SAVE_PAGE_SIZE; i += BT_WRITE_CHUNK) {
        if (!memcmp(actual + i, page + i, BT_WRITE_CHUNK)) continue;
        const uint32_t addr = bt_save_base + offset + i;
        uint8_t request[8 + BT_WRITE_CHUNK] = {
            1, BT_WRITE_FLASH & 0xff, BT_WRITE_FLASH >> 8, BT_WRITE_CHUNK,
            addr, addr >> 8, addr >> 16, addr >> 24,
        };
        memcpy(request + 8, page + i, BT_WRITE_CHUNK);
        if (!bt_exchange(BT_WRITE_FLASH, request, sizeof request, NULL, 0)) goto done;
    }
    if (!bt_read(offset, actual, sizeof actual)) goto done;
    result = memcmp(page, actual, sizeof actual) ? NDSC_RESTORE_READBACK : NDSC_OK;
done:
    bt_end();
    return result;
}

bool cart_save_can_restore(void) {
    return active_write != NULL || (bluetooth && active_profile == 18);
}

enum ndsc_status cart_save_write_page(uint32_t offset,
                                          const uint8_t page[CART_SAVE_PAGE_SIZE]) {
    const write_geometry *geometry = active_write;
    const save_profile *profile = profile_for(active_profile & ~CART_SAVE_RESOLVED);
    if ((!geometry && !bluetooth) || !profile) return NDSC_LOCKED;
    if ((offset & (CART_SAVE_PAGE_SIZE - 1)) || offset > profile->capacity - CART_SAVE_PAGE_SIZE) {
        return NDSC_INVALID;
    }
    if (bluetooth && active_profile == 18) return bt_write_page(offset, page);
    keep_reset_released = true;
    enum ndsc_status result = NDSC_OK;
    if (profile->number == 5) {
        uint8_t status;
        if (!exchange(SPI_READ_STATUS, 0, &status, 1, true) ||
            (status == SPI_WRITE_ENABLED && !exchange(SPI_WRITE_DISABLE, 0, NULL, 0, true))) {
            result = NDSC_BUS_ERROR;
        }
    }
    if (result == NDSC_OK && geometry->sector_size) {
        result = write_nor_sector_page(profile, geometry, offset, page);
    } else if (result == NDSC_OK) {
        for (size_t pos = 0; pos < CART_SAVE_PAGE_SIZE; pos += geometry->chunk_size) {
            result = write_chunk(profile, geometry, offset + pos, page + pos);
            if (result != NDSC_OK) break;
        }
    }
    if (result != NDSC_OK) {
        uint8_t status;
        if (exchange(SPI_READ_STATUS, 0, &status, 1, true) &&
            status == (geometry->ready_status | SPI_WRITE_ENABLED)) {
            exchange(SPI_WRITE_DISABLE, 0, NULL, 0, true);
        }
    }
    keep_reset_released = false;
    gpio_put(CART_RESET, false);
    return result;
}
#endif
