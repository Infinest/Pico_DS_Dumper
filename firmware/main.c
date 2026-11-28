#include "pico/stdlib.h"
#include "pico/stdio_usb.h"

#include "board_config.h"
#include "usb_protocol.h"
#ifdef NDSCART_ENABLE_HEADER
#include "cart_bus.h"
_Static_assert(NDSC_MAX_PAYLOAD >= CART_HEADER_SIZE + 1, "Header must fit in one frame");
#endif
#ifdef NDSCART_ENABLE_ROM
#include "cart_rom.h"
#include "key_store.h"
_Static_assert(NDSC_MAX_PAYLOAD >= CART_HEADER_SIZE + 5, "ROM block must fit in one frame");
#endif
#ifdef NDSCART_ENABLE_SAVE
#include "cart_save.h"
_Static_assert(NDSC_MAX_PAYLOAD >= CART_HEADER_SIZE + 5, "Save block must fit in one frame");
#endif
#ifdef NDSCART_ENABLE_RESTORE
#include "cart_restore.h"
#endif

#define STRINGIFY_VALUE(x) #x
#define STRINGIFY(x) STRINGIFY_VALUE(x)

static const char info[] =
    "{\"firmware\":\"0.11.0\",\"board\":\"pico2_w\","
    "\"capabilities\":[\"info\",\"bus_status\""
#ifdef NDSCART_ENABLE_HEADER
    ",\"read_header\",\"read_chip_id\""
#endif
#ifdef NDSCART_ENABLE_ROM
    ",\"rom_dump\",\"read_banner\",\"rom_batch\",\"rom_packed\",\"lz4\",\"rom_dsi\""
#endif
#ifdef NDSCART_ENABLE_SAVE
    ",\"save_probe\",\"save_dump\",\"save_profiles\""
#endif
#ifdef NDSCART_ENABLE_RESTORE
    ",\"save_restore\""
#endif
    "],"
#ifdef NDSCART_ENABLE_ROM
    "\"rom_read\":true,\"rom_representation\":\"nds-encrypted-secure-area\","
#else
    "\"rom_read\":false,"
#endif
#ifdef NDSCART_ENABLE_HEADER
    "\"header_read\":true,\"max_block_size\":" STRINGIFY(CART_HEADER_SIZE) ","
    "\"clock_hz_nominal\":" STRINGIFY(CART_CLOCK_HZ) ","
#else
    "\"header_read\":false,\"max_block_size\":0,"
#endif
    "\"pinmap_verified\":false,"
#ifdef NDSCART_ENABLE_RESTORE
    "\"save_write\":true,"
#else
    "\"save_write\":false,"
#endif
    "\"max_frame_payload\":" STRINGIFY(NDSC_MAX_PAYLOAD) ","
    "\"proposed_gpio\":{\"data_base\":" STRINGIFY(CART_DATA_BASE)
    ",\"data_count\":" STRINGIFY(CART_DATA_COUNT)
    ",\"clk\":" STRINGIFY(CART_CLK) ",\"rom_cs\":" STRINGIFY(CART_ROM_CS)
    ",\"reset\":" STRINGIFY(CART_RESET) ",\"save_cs\":" STRINGIFY(CART_SAVE_CS) "}}";

_Static_assert(sizeof(info) <= NDSC_MAX_PAYLOAD, "Info reply exceeds host frame limit");

#define REPLY_LITERAL(opcode, id, json) ndsc_reply(opcode, id, NDSC_OK, json, sizeof(json) - 1)

#if defined(NDSCART_ENABLE_ROM) || defined(NDSCART_ENABLE_SAVE)
static uint32_t echo_offset(uint8_t *block, const uint8_t *payload) {
    uint32_t offset = 0;
    for (unsigned i = 0; i < 4; ++i) {
        block[i] = payload[i];
        offset |= (uint32_t)payload[i] << (8 * i);
    }
    return offset;
}
#endif

static void handle(uint8_t opcode, uint16_t id, const uint8_t *payload, size_t size) {
#ifdef NDSCART_ENABLE_RESTORE
    if ((opcode >= NDSC_RESTORE_CHALLENGE && opcode <= NDSC_RESTORE_END) ||
        opcode == NDSC_RESTORE_RESOLVE) {
#ifdef NDSCART_ENABLE_ROM
        if (cart_rom_open() && (!cart_rom_nand_can_restore() || opcode == NDSC_RESTORE_RESOLVE ||
                                (opcode == NDSC_RESTORE_CHALLENGE && size != 0))) {
            ndsc_reply(opcode, id, NDSC_LOCKED, NULL, 0);
            return;
        }
#endif
        if (cart_restore_handle(opcode, id, payload, size)) {
            return;
        }
    }
    if (opcode != NDSC_INFO && opcode != NDSC_BUS_STATUS) {
        cart_restore_forget();
    }
#endif
#ifdef NDSCART_ENABLE_SAVE
    if (opcode == NDSC_SAVE_PROBE || opcode == NDSC_SAVE_READ) {
        uint8_t block[CART_HEADER_SIZE + 4];
        enum ndsc_status status = NDSC_INVALID;
        size_t reply_size = 0;
#ifdef NDSCART_ENABLE_ROM
        if (cart_rom_open()) {
            ndsc_reply(opcode, id, NDSC_LOCKED, NULL, 0);
            return;
        }
#endif
        if (opcode == NDSC_SAVE_PROBE && size <= 1) {
            status = cart_save_probe(size ? payload[0] : 0, block);
            reply_size = status == NDSC_OK ? CART_SAVE_EVIDENCE : 0;
        } else if (opcode == NDSC_SAVE_READ && size == 5) {
            uint32_t offset = echo_offset(block, payload);
            status = cart_save_read(payload[4], offset, block + 4);
            reply_size = status == NDSC_OK ? sizeof block : 0;
        }
        ndsc_reply(opcode, id, status, block, reply_size);
        return;
    }
#endif
#ifdef NDSCART_ENABLE_ROM
    if (opcode >= NDSC_KEY_STATUS && opcode <= NDSC_KEY_FORGET) {
        if (cart_rom_open()) ndsc_reply(opcode, id, NDSC_LOCKED, NULL, 0);
        else key_store_handle(opcode, id, payload, size);
        return;
    }
    key_store_cancel();
    if (opcode == NDSC_NAND_READ) {
        uint8_t address[4];
        uint32_t block[CART_HEADER_SIZE / 4];
        enum ndsc_status status = NDSC_INVALID;
        if (size == sizeof address) status = cart_rom_nand_read(echo_offset(address, payload), block);
        if (status == NDSC_OK) ndsc_reply_addressed(opcode, id, status, address, block, sizeof block);
        else ndsc_reply(opcode, id, status, NULL, 0);
        return;
    }
    bool batched = opcode == NDSC_ROM_BATCH || opcode == NDSC_ROM_PACKED || opcode == NDSC_ROM_LZ4;
    if (opcode == NDSC_ROM_BEGIN || opcode == NDSC_ROM_READ || opcode == NDSC_ROM_END ||
        opcode == NDSC_ROM_BANNER || batched) {
        uint8_t block[CART_HEADER_SIZE];
        enum ndsc_status status = NDSC_INVALID;
        const void *reply = NULL;
        size_t reply_size = 0;
        bool addressed = false;
        if (opcode == NDSC_ROM_BEGIN) {
#ifdef NDSCART_ENABLE_SAVE
            cart_save_forget();
#endif
            status = cart_rom_begin(payload, size);
        } else if ((opcode == NDSC_ROM_READ && size == 4) ||
                   (batched && size == 5)) {
            uint32_t offset = echo_offset(block, payload);
            uint32_t length = opcode == NDSC_ROM_READ ? CART_HEADER_SIZE : (uint32_t)payload[4] * CART_HEADER_SIZE;
            const uint8_t *data = NULL;
            status = cart_rom_read(offset, length, &data);
            if (status == NDSC_OK) {
                reply = data;
                reply_size = length;
                addressed = true;
            }
        } else if (opcode == NDSC_ROM_END && size == 0) {
            cart_rom_end();
            status = NDSC_OK;
        } else if (opcode == NDSC_ROM_BANNER && size == 1) {
            status = cart_rom_banner(payload[0], block);
            reply = block;
            reply_size = status == NDSC_OK ? sizeof block : 0;
        }
        if (addressed) {
            ndsc_reply_addressed(opcode, id, status, block, reply, reply_size);
            if (batched && reply_size == CART_ROM_BATCH_BYTES && stdio_usb_connected()) {
                cart_rom_prefetch();
            }
        } else {
            ndsc_reply(opcode, id, status, reply, reply_size);
        }
        return;
    }
#elif !defined(NDSCART_ENABLE_SAVE)
    (void)payload;
#endif
    if (size) {
        ndsc_reply(opcode, id, NDSC_INVALID, NULL, 0);
        return;
    }
    switch (opcode) {
    case NDSC_INFO:
        REPLY_LITERAL(opcode, id, info);
        break;
    case NDSC_BUS_STATUS:
#ifdef NDSCART_ENABLE_ROM
        if (cart_rom_open()) {
            REPLY_LITERAL(opcode, id, "{\"state\":\"rom_session\",\"outputs_enabled\":true,"
                          "\"data_outputs_enabled\":false,\"clock_enabled\":false}");
            break;
        }
#endif
#ifdef NDSCART_ENABLE_HEADER
        if (cart_controls_enabled()) {
            REPLY_LITERAL(opcode, id, "{\"state\":\"reset_held\",\"outputs_enabled\":true,"
                          "\"data_outputs_enabled\":false,\"clock_enabled\":false}");
        } else {
            REPLY_LITERAL(opcode, id, "{\"state\":\"idle\",\"outputs_enabled\":false,"
                          "\"clock_enabled\":false}");
        }
#else
        REPLY_LITERAL(opcode, id, "{\"state\":\"locked\",\"outputs_enabled\":false,"
                      "\"clock_enabled\":false,\"reason\":\"header_build_disabled\"}");
#endif
        break;
    case NDSC_READ_HEADER:
    case NDSC_READ_ID:
    case NDSC_READ_EXTENDED_HEADER:
#ifdef NDSCART_ENABLE_HEADER
    {
#ifdef NDSCART_ENABLE_ROM
        if (cart_rom_open()) {
            ndsc_reply(opcode, id, NDSC_LOCKED, NULL, 0);
            break;
        }
#endif
        uint8_t data[CART_HEADER_SIZE];
        bool is_id = opcode == NDSC_READ_ID;
        bool ok = is_id ? cart_read_id(data) : opcode == NDSC_READ_EXTENDED_HEADER ?
                  cart_read_extended_header(data) : cart_read_header(data);
        if (ok) {
            ndsc_reply(opcode, id, NDSC_OK, data, is_id ? CART_ID_SIZE : CART_HEADER_SIZE);
        } else {
            ndsc_reply(opcode, id, NDSC_BUS_ERROR, NULL, 0);
        }
        break;
    }
#else
        ndsc_reply(opcode, id, NDSC_LOCKED, NULL, 0);
        break;
#endif
    default:
        ndsc_reply(opcode, id, NDSC_UNKNOWN, NULL, 0);
        break;
    }
}

int main(void) {
    stdio_init_all();
    absolute_time_t last_byte = get_absolute_time();
    while (true) {
        int byte = getchar_timeout_us(10000);
        absolute_time_t now = get_absolute_time();
        if (!stdio_usb_connected()) {
            ndsc_reset();
#ifdef NDSCART_ENABLE_RESTORE
            cart_restore_forget();
            cart_save_clear_resolution();
#endif
#ifdef NDSCART_ENABLE_SAVE
            cart_save_forget();
#endif
#ifdef NDSCART_ENABLE_ROM
            cart_rom_end();
            key_store_cancel();
#endif
            continue;
        }
        if (absolute_time_diff_us(last_byte, now) >= 250000) {
            ndsc_reset();
        }
        if (byte >= 0) {
            ndsc_feed((uint8_t)byte, handle);
            last_byte = now;
        }
    }
}
