#include "cart_bus.h"

#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/pio.h"
#include "pico/stdlib.h"

#include "board_config.h"
#include "cart_bus.pio.h"

_Static_assert(CART_DATA_COUNT == 8, "DS bus requires eight contiguous data pins");
_Static_assert(CART_ROM_CS == CART_CLK + 1, "PIO side-set requires consecutive CLK and ROM CS");

#define DATA_MASK (((1u << CART_DATA_COUNT) - 1u) << CART_DATA_BASE)
#define PIO_CTRL_MASK ((1u << CART_CLK) | (1u << CART_ROM_CS))
#define IDLE_HIGH_MASK (PIO_CTRL_MASK | (1u << CART_SAVE_CS))
#define CTRL_MASK (IDLE_HIGH_MASK | (1u << CART_RESET))

_Static_assert((DATA_MASK & CTRL_MASK) == 0, "Data and control GPIO overlap");
_Static_assert(((DATA_MASK | CTRL_MASK) & (1u << CART_IRQ)) == 0, "IRQ must remain an input");
_Static_assert(CART_RESET != CART_SAVE_CS &&
               ((1u << CART_RESET | 1u << CART_SAVE_CS) & PIO_CTRL_MASK) == 0,
               "Control GPIO overlap");

static bool controls_enabled;
static int state_machine = -1;
static int dma_channel = -1;
static uint program_offset;

bool cart_controls_enabled(void) {
    return controls_enabled;
}

void cart_controls_init(void) {
    if (controls_enabled) {
        return;
    }
    gpio_init_mask(DATA_MASK | CTRL_MASK);
    for (uint pin = 0; pin < 32 && pin < NUM_BANK0_GPIOS; ++pin) {
        if (((DATA_MASK | CTRL_MASK) >> pin) & 1u) {
            gpio_disable_pulls(pin);
        }
    }
    gpio_put_masked(CTRL_MASK, IDLE_HIGH_MASK);
    gpio_set_dir_out_masked(CTRL_MASK);
    controls_enabled = true;
}

static void select_sio(void) {
    gpio_set_function(CART_ROM_CS, GPIO_FUNC_SIO);
    gpio_set_function(CART_CLK, GPIO_FUNC_SIO);
    for (uint pin = CART_DATA_BASE; pin < CART_DATA_BASE + CART_DATA_COUNT; ++pin) {
        gpio_set_function(pin, GPIO_FUNC_SIO);
    }
}

static uint32_t command_word(const uint8_t *bytes) {
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static bool exchange(const uint8_t command[8], uint32_t clock, uint32_t gap,
                     uint32_t blocks, uint32_t block_size, uint32_t *destination,
                     void (*while_receiving)(void)) {
    if (state_machine < 0 || (clock != CART_CLOCK_HZ && clock != CART_CLOCK_FAST_HZ) ||
        blocks == 0 || blocks > 16 || block_size > 8192 || (block_size & 3u) ||
        (!block_size && blocks != 1) || gap > 0x1FFF) {
        return false;
    }
    PIO pio = pio0;
    uint sm = (uint)state_machine;
    uint dma = (uint)dma_channel;
    pio_sm_config config = cart_bus_program_get_default_config(program_offset);
    sm_config_set_out_pins(&config, CART_DATA_BASE, CART_DATA_COUNT);
    sm_config_set_in_pins(&config, CART_DATA_BASE);
    sm_config_set_sideset_pins(&config, CART_CLK);
    sm_config_set_out_shift(&config, true, false, 32);
    sm_config_set_in_shift(&config, true, true, 32);
    sm_config_set_clkdiv(&config, (float)clock_get_hz(clk_sys) / (4 * clock));
    pio_sm_init(pio, sm, program_offset, &config);
    pio_interrupt_clear(pio, 0);

    /* Forced PIO instructions run while SIO owns the external signals. */
    pio_sm_set_pindirs_with_mask(pio, sm, PIO_CTRL_MASK, PIO_CTRL_MASK | DATA_MASK);
    pio_sm_exec(pio, sm, pio_encode_nop() | pio_encode_sideset(2, 3));
    pio_sm_put(pio, sm, command_word(command));
    pio_sm_put(pio, sm, command_word(command + 4));
    pio_sm_put(pio, sm, gap);
    pio_sm_put(pio, sm, ((uint32_t)block_size << 16) | (blocks - 1));

    uint32_t discard;
    if (block_size) {
        dma_channel_config dma_config = dma_channel_get_default_config(dma);
        channel_config_set_transfer_data_size(&dma_config, DMA_SIZE_32);
        channel_config_set_read_increment(&dma_config, false);
        channel_config_set_write_increment(&dma_config, destination != NULL);
        channel_config_set_dreq(&dma_config, pio_get_dreq(pio, sm, false));
        dma_channel_configure(dma, &dma_config, destination ? destination : &discard,
                              &pio->rxf[sm], blocks * block_size / sizeof(uint32_t), true);
    }

    for (uint pin = CART_DATA_BASE; pin < CART_DATA_BASE + CART_DATA_COUNT; ++pin) {
        pio_gpio_init(pio, pin);
    }
    pio_gpio_init(pio, CART_CLK);
    pio_gpio_init(pio, CART_ROM_CS);
    pio_sm_set_enabled(pio, sm, true);

    absolute_time_t timeout = make_timeout_time_ms(25);
    if (while_receiving) while_receiving();
    bool complete = false;
    while (!time_reached(timeout)) {
        if (pio_interrupt_get(pio, 0) && !dma_channel_is_busy(dma)) {
            complete = true;
            break;
        }
        tight_loop_contents();
    }
    /* Switch to the preloaded inactive /CS and CLK and to input data pins. */
    select_sio();
    pio_sm_set_enabled(pio, sm, false);
    if (!complete) {
        dma_channel_abort(dma);
    }
    pio_interrupt_clear(pio, 0);
    return complete;
}

bool cart_bus_exchange(const uint8_t command[8], uint32_t clock, uint32_t gap,
                       uint32_t blocks, uint32_t block_size, uint32_t *destination) {
    return exchange(command, clock, gap, blocks, block_size, destination, NULL);
}

bool cart_bus_read_page(const uint8_t command[8], uint32_t clock, uint32_t gap,
                        uint32_t *destination, void (*while_receiving)(void)) {
    return exchange(command, clock, gap, 1, CART_HEADER_SIZE, destination, while_receiving);
}

bool cart_bus_write_page(const uint8_t command[8], uint32_t clock, uint32_t gap,
                         const uint8_t data[CART_HEADER_SIZE]) {
    if (state_machine < 0 || gap > 0x1fff ||
        (clock != CART_CLOCK_HZ && clock != CART_CLOCK_FAST_HZ)) return false;
    PIO pio = pio1;
    int sm = pio_claim_unused_sm(pio, false);
    if (sm < 0) return false;
    int offset = pio_add_program(pio, &cart_bus_write_program);
    if (offset < 0) {
        pio_sm_unclaim(pio, (uint)sm);
        return false;
    }
    const uint dma = (uint)dma_channel;
    pio_sm_config config = cart_bus_write_program_get_default_config((uint)offset);
    sm_config_set_out_pins(&config, CART_DATA_BASE, CART_DATA_COUNT);
    sm_config_set_sideset_pins(&config, CART_CLK);
    sm_config_set_out_shift(&config, true, false, 32);
    sm_config_set_clkdiv(&config, (float)clock_get_hz(clk_sys) / (4 * clock));
    pio_sm_init(pio, (uint)sm, (uint)offset, &config);
    pio_interrupt_clear(pio, 0);
    pio_sm_set_pindirs_with_mask(pio, (uint)sm, PIO_CTRL_MASK, PIO_CTRL_MASK | DATA_MASK);
    pio_sm_exec(pio, (uint)sm, pio_encode_nop() | pio_encode_sideset(2, 3));

    uint32_t words[5 + CART_HEADER_SIZE / 4] = {
        command_word(command), command_word(command + 4), gap, CART_HEADER_SIZE - 1,
    };
    for (size_t i = 0; i < CART_HEADER_SIZE / 4; ++i) words[i + 4] = command_word(data + i * 4);
    dma_channel_config cfg = dma_channel_get_default_config(dma);
    channel_config_set_transfer_data_size(&cfg, DMA_SIZE_32);
    channel_config_set_read_increment(&cfg, true);
    channel_config_set_write_increment(&cfg, false);
    channel_config_set_dreq(&cfg, pio_get_dreq(pio, (uint)sm, true));
    dma_channel_configure(dma, &cfg, &pio->txf[sm], words, count_of(words), true);
    for (uint pin = CART_DATA_BASE; pin < CART_DATA_BASE + CART_DATA_COUNT; ++pin) pio_gpio_init(pio, pin);
    pio_gpio_init(pio, CART_CLK);
    pio_gpio_init(pio, CART_ROM_CS);
    pio_sm_set_enabled(pio, (uint)sm, true);

    const absolute_time_t deadline = make_timeout_time_ms(25);
    while (!pio_interrupt_get(pio, 0) && !time_reached(deadline)) tight_loop_contents();
    const bool complete = pio_interrupt_get(pio, 0) && !dma_channel_is_busy(dma);
    select_sio();
    pio_sm_set_enabled(pio, (uint)sm, false);
    if (!complete) dma_channel_abort(dma);
    pio_interrupt_clear(pio, 0);
    pio_remove_program(pio, &cart_bus_write_program, (uint)offset);
    pio_sm_unclaim(pio, (uint)sm);
    return complete;
}

bool cart_bus_open(void) {
    if (state_machine >= 0) {
        return false;
    }
    PIO pio = pio0;
    int sm = pio_claim_unused_sm(pio, false);
    if (sm < 0) {
        return false;
    }
    int dma = dma_claim_unused_channel(false);
    int offset = pio_add_program(pio, &cart_bus_program);
    if (dma < 0 || offset < 0) {
        if (dma >= 0) {
            dma_channel_unclaim(dma);
        }
        if (offset >= 0) {
            pio_remove_program(pio, &cart_bus_program, (uint)offset);
        }
        pio_sm_unclaim(pio, (uint)sm);
        return false;
    }

    cart_controls_init();
    sleep_ms(20);
    gpio_put(CART_RESET, true);
    sleep_ms(20);
    state_machine = sm;
    dma_channel = dma;
    program_offset = (uint)offset;

    const uint8_t dummy[8] = {0x9F};
    if (!cart_bus_exchange(dummy, CART_CLOCK_HZ, 0, 16, CART_HEADER_SIZE, NULL)) {
        cart_bus_close();
        return false;
    }
    return true;
}

void cart_bus_close(void) {
    if (state_machine < 0) {
        return;
    }
    gpio_put(CART_RESET, false);
    pio_remove_program(pio0, &cart_bus_program, program_offset);
    pio_sm_unclaim(pio0, (uint)state_machine);
    dma_channel_unclaim((uint)dma_channel);
    state_machine = -1;
    dma_channel = -1;
}

static bool read_unencrypted(uint8_t opcode, uint32_t offset, uint32_t gap, uint8_t *data, uint32_t size) {
    if (!cart_bus_open()) {
        return false;
    }
    const uint8_t command[8] = {opcode, offset >> 24, offset >> 16, offset >> 8, offset};
    uint32_t words[CART_HEADER_SIZE / sizeof(uint32_t)];
    bool ok = cart_bus_exchange(command, CART_CLOCK_HZ, gap, 1, size, words);
    cart_bus_close();
    if (ok) {
        for (size_t i = 0; i < size; ++i) {
            data[i] = (uint8_t)(words[i / 4] >> ((i % 4) * 8));
        }
    }
    return ok;
}

bool cart_read_header(uint8_t header[CART_HEADER_SIZE]) {
    return read_unencrypted(0x00, 0, 0x1FFF, header, CART_HEADER_SIZE);
}

bool cart_read_id(uint8_t id[CART_ID_SIZE]) {
    return read_unencrypted(0x90, 0, 0, id, CART_ID_SIZE);
}

bool cart_read_extended_header(uint8_t page[CART_HEADER_SIZE]) {
    return read_unencrypted(0x00, CART_HEADER_SIZE, 0x1fff, page, CART_HEADER_SIZE);
}
