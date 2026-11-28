#pragma once

#include <stddef.h>
#include <stdint.h>

enum ndsc_opcode {
    NDSC_INFO = 1, NDSC_BUS_STATUS, NDSC_READ_HEADER, NDSC_READ_ID,
    NDSC_ROM_BEGIN, NDSC_ROM_READ, NDSC_ROM_END, NDSC_SAVE_PROBE, NDSC_SAVE_READ,
    NDSC_RESTORE_CHALLENGE, NDSC_RESTORE_ARM, NDSC_RESTORE_PAGE, NDSC_RESTORE_END,
    NDSC_ROM_BANNER, NDSC_ROM_BATCH, NDSC_READ_EXTENDED_HEADER, NDSC_ROM_PACKED, NDSC_ROM_LZ4, NDSC_RESTORE_RESOLVE, NDSC_NAND_READ,
    NDSC_KEY_STATUS, NDSC_KEY_WRITE, NDSC_KEY_COMMIT, NDSC_KEY_FORGET
};
enum ndsc_status {
    NDSC_OK, NDSC_UNKNOWN, NDSC_INVALID, NDSC_LOCKED, NDSC_BUS_ERROR,
    NDSC_UNSUPPORTED_CART, NDSC_KEY1_ID_MISMATCH, NDSC_SECURE_MISMATCH, NDSC_KEY2_ID_MISMATCH,
    NDSC_RESTORE_FLASH_STATUS, NDSC_RESTORE_READBACK,
    NDSC_KEY_MISSING, NDSC_KEY_STORAGE_ERROR
};

#if defined(NDSCART_ENABLE_ROM) || defined(NDSCART_ENABLE_SAVE)
#define NDSC_MAX_PAYLOAD 517
#else
#define NDSC_MAX_PAYLOAD 513
#endif

#ifdef NDSCART_ENABLE_ROM
#define CART_ROM_BATCH_BYTES 32768u
void ndsc_reply_addressed(uint8_t opcode, uint16_t id, enum ndsc_status status,
                          const uint8_t address[4], const void *data, size_t size);
#endif

typedef void (*ndsc_handler)(uint8_t opcode, uint16_t id, const uint8_t *payload, size_t size);

void ndsc_feed(uint8_t byte, ndsc_handler handler);
void ndsc_reset(void);
uint32_t ndsc_crc32(const uint8_t *data, size_t size);
void ndsc_reply(uint8_t opcode, uint16_t id, enum ndsc_status status,
                const void *data, size_t size);
