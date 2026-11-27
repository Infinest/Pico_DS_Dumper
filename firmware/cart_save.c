#include "cart_save.h"

#include <string.h>
#include "hardware/clocks.h"
#include "hardware/pio.h"
#include "pico/stdlib.h"
#include "board_config.h"
#include "cart_save.pio.h"

/* No host-supplied SPI command reaches the slot. */
enum { SPI_READ_STATUS = 0x05, SPI_READ_ID = 0x9F, SPI_READ = 0x03 };
static uint8_t active_profile;
static bool infrared;
enum { IR_BRIDGE_DELAY_US = 63 };
static uint32_t page_write_capacity;
#ifdef NDSCART_ENABLE_RESTORE
static bool keep_reset_released;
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
    sm_config_set_clkdiv(&config, (float)clock_get_hz(clk_sys) / (4 * CART_SAVE_CLOCK_HZ));
    pio_sm_init(pio, (uint)sm, (uint)program_offset, &config);
    pio_interrupt_clear(pio, 1);
    uint32_t outputs = (1u << CART_SAVE_MOSI) | (1u << CART_CLK);
    pio_sm_set_pindirs_with_mask(pio, (uint)sm, outputs, outputs | (1u << CART_SAVE_MISO));
    pio_sm_set_pins_with_mask(pio, (uint)sm, 0, outputs);
    pio_sm_put(pio, (uint)sm, count - 1);
    pio_gpio_init(pio, CART_SAVE_MOSI);
    pio_gpio_init(pio, CART_CLK);
    /* The IR microcontroller needs time to start after cartridge reset. */
    busy_wait_us_32(infrared ? 5000 : 2);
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
#ifdef NDSCART_ENABLE_RESTORE
    if (!keep_reset_released)
#endif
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
};

static bool read_memory(const save_profile *profile, uint32_t offset, uint8_t *data,
                        size_t length, bool bias_up) {
    uint8_t command[4] = {SPI_READ};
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
        return false;
    }
    return spi_transfer(command, 1 + profile->address_bytes, NULL, data, length, bias_up);
}

void cart_save_forget(void) {
    active_profile = 0;
    infrared = false;
    page_write_capacity = 0;
}

static bool valid_ds_header(const uint8_t header[CART_HEADER_SIZE]) {
    uint16_t crc = 0xffff;
    for (size_t i = 0; i < 0x15e; ++i) {
        crc ^= header[i];
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1) ? 0xa001 : 0);
        }
    }
    return (header[0x12] == 0 || header[0x12] == 2) && crc == (header[0x15e] | (header[0x15f] << 8));
}

/* Observe how many address bytes elapse before the chip drives MISO.
 * Only call this for a status-responding direct-SPI device. */
static uint8_t observed_address_width(void) {
    const uint8_t opcode = SPI_READ;
    uint8_t up[8], down[8];
    if (!spi_transfer(&opcode, 1, NULL, up, sizeof up, true) ||
        !spi_transfer(&opcode, 1, NULL, down, sizeof down, false)) return 0;
    uint8_t width = 0;
    while (width < sizeof up && up[width] == 0xff && down[width] == 0) ++width;
    if (width < 1 || width > 3 || memcmp(up + width, down + width, sizeof up - width)) return 0;
    return width;
}

enum ndsc_status cart_save_probe(uint8_t requested_profile, uint8_t evidence[CART_SAVE_EVIDENCE]) {
    cart_save_forget();
    const save_profile *requested = profile_for(requested_profile);
    if (requested_profile && !requested) return NDSC_INVALID;
    uint8_t header[CART_HEADER_SIZE];
    uint8_t rom_id[CART_ID_SIZE];
    if (!cart_read_header(header) || !cart_read_id(rom_id)) return NDSC_BUS_ERROR;
    if (!valid_ds_header(header) || (rom_id[3] & 0x18) ||
        (header[0x0c] == 'I' && !(rom_id[2] & 1)) || !memcmp(header + 0x0c, "UZP", 3)) {
        return NDSC_UNSUPPORTED_CART;
    }

    infrared = (rom_id[2] & 1) != 0;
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
    if (evidence[0] != evidence[4] || (evidence[0] & 3)) return NDSC_OK;

    const bool stable_id = !memcmp(ids[0], ids[1], 3);
    const uint8_t absent_up[] = {0xff, 0xff, 0xff};
    const uint8_t absent_down[] = {0, 0, 0};
    const bool floating_id = !memcmp(ids[0], absent_up, 3) && !memcmp(ids[1], absent_down, 3);
    if (stable_id) {
        for (size_t i = 0; i < count_of(flash_chips); ++i) {
            const save_chip *chip = &flash_chips[i];
            if (!memcmp(ids[0], chip->id, 3)) {
                active_profile = chip->profile;
                if (!infrared && chip->page_write && evidence[0] == 0) {
                    page_write_capacity = profile_for(chip->profile)->capacity;
                }
                break;
            }
        }
        const uint8_t fram_manufacturer[] = {0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0xc2};
        if (!memcmp(ids[0], ids[1], sizeof ids[0]) &&
            !memcmp(ids[0], fram_manufacturer, sizeof fram_manufacturer) &&
            ids[0][7] == 0x22 && (ids[0][8] == 0x08 || ids[0][8] == 0x48)) {
            active_profile = 7;
            for (unsigned i = 0; i < 2; ++i) memcpy(evidence + i * 4 + 1, ids[i] + 6, 3);
        }
    }
    uint8_t width = active_profile ? 0 : observed_address_width();
    if (width == 1 && floating_id && (evidence[0] & 0xf0) == 0xf0) active_profile = 2;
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
    const save_profile *geometry = profile_for(profile & ~CART_SAVE_EXPERIMENTAL);
    if (!geometry || (offset & (CART_HEADER_SIZE - 1)) ||
        offset > geometry->capacity - CART_HEADER_SIZE) return NDSC_INVALID;
    if (geometry->address_bytes == 1) {
        return read_memory(geometry, offset, out, 256, true) &&
               read_memory(geometry, offset + 256, out + 256, 256, true) ? NDSC_OK : NDSC_BUS_ERROR;
    }
    return read_memory(geometry, offset, out, CART_HEADER_SIZE, true) ? NDSC_OK : NDSC_BUS_ERROR;
}

#ifdef NDSCART_ENABLE_RESTORE
enum { SPI_WRITE_ENABLE = 0x06, SPI_WRITE_DISABLE = 0x04, SPI_PAGE_WRITE = 0x0A,
       LE25_READY = 0, LE25_BUSY = 1, LE25_WRITE_ENABLED = 2 };

static enum ndsc_status write_page(uint32_t offset, const uint8_t page[CART_SAVE_PAGE_SIZE]) {
    uint8_t actual[CART_SAVE_PAGE_SIZE];
    uint8_t status;
    if (!exchange(SPI_READ_STATUS, 0, &status, 1, true) ||
        !exchange(SPI_READ, offset, actual, sizeof actual, true)) {
        return NDSC_BUS_ERROR;
    }
    if (status != LE25_READY) {
        return NDSC_RESTORE_FLASH_STATUS;
    }
    if (!memcmp(page, actual, sizeof actual)) {
        return NDSC_OK;
    }
    if (!exchange(SPI_WRITE_ENABLE, 0, NULL, 0, true) ||
        !exchange(SPI_READ_STATUS, 0, &status, 1, true)) {
        return NDSC_BUS_ERROR;
    }
    if (status != LE25_WRITE_ENABLED) {
        return NDSC_RESTORE_FLASH_STATUS;
    }

    const uint8_t command[] = {SPI_PAGE_WRITE, offset >> 16, offset >> 8, offset};
    if (!spi_transfer(command, sizeof command, page, NULL, CART_SAVE_PAGE_SIZE, true)) {
        return NDSC_BUS_ERROR;
    }
    absolute_time_t deadline = make_timeout_time_ms(350);
    do {
        sleep_us(500);
        if (!exchange(SPI_READ_STATUS, 0, &status, 1, true)) {
            return NDSC_BUS_ERROR;
        }
        if (!(status & LE25_BUSY)) {
            if (status != LE25_READY) {
                return NDSC_RESTORE_FLASH_STATUS;
            }
            if (!exchange(SPI_READ, offset, actual, sizeof actual, true)) {
                return NDSC_BUS_ERROR;
            }
            return memcmp(page, actual, sizeof actual) ? NDSC_RESTORE_READBACK : NDSC_OK;
        }
    } while (!time_reached(deadline));
    return NDSC_RESTORE_FLASH_STATUS;
}

bool cart_save_can_restore(void) {
    return page_write_capacity != 0;
}

enum ndsc_status cart_save_write_page(uint32_t offset,
                                          const uint8_t page[CART_SAVE_PAGE_SIZE]) {
    if (!cart_save_can_restore()) return NDSC_LOCKED;
    if ((offset & (CART_SAVE_PAGE_SIZE - 1)) || offset > page_write_capacity - CART_SAVE_PAGE_SIZE) {
        return NDSC_INVALID;
    }
    keep_reset_released = true;
    enum ndsc_status result = write_page(offset, page);
    if (result != NDSC_OK) {
        uint8_t status;
        if (exchange(SPI_READ_STATUS, 0, &status, 1, true) && status == LE25_WRITE_ENABLED) {
            exchange(SPI_WRITE_DISABLE, 0, NULL, 0, true);
        }
    }
    keep_reset_released = false;
    gpio_put(CART_RESET, false);
    return result;
}
#endif
