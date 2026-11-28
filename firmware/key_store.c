#include "key_store.h"

#include <string.h>
#include "hardware/flash.h"
#include "hardware/regs/addressmap.h"
#include "pico/flash.h"
#include "pico/stdlib.h"

enum {
    SLOT_BYTES = 2 * FLASH_SECTOR_SIZE,
    TABLE_BYTES = ((CART_KEY_BYTES + FLASH_PAGE_SIZE - 1) / FLASH_PAGE_SIZE) * FLASH_PAGE_SIZE,
    RECORD_MAGIC = 0x3159454b, /* KEY1 */
};

_Static_assert(NDSCART_KEY_STORE_OFFSET % FLASH_SECTOR_SIZE == 0, "Key store must be sector aligned");
_Static_assert(NDSCART_KEY_STORE_OFFSET + CART_KEY_COUNT * SLOT_BYTES <= PICO_FLASH_SIZE_BYTES,
               "Key store exceeds the physical board flash");
_Static_assert(FLASH_PAGE_SIZE + TABLE_BYTES <= SLOT_BYTES, "Key table exceeds slot capacity");

typedef struct {
    uint32_t magic, slot, crc;
} key_record;

static uint8_t staging[TABLE_BYTES];
static size_t received;
static unsigned staging_slot;

static uint32_t flash_offset(unsigned slot) {
    return NDSCART_KEY_STORE_OFFSET + slot * SLOT_BYTES;
}

const uint8_t *key_store_get(unsigned slot) {
    if (slot >= CART_KEY_COUNT) return NULL;
    const uint8_t *record = (const uint8_t *)(uintptr_t)(XIP_BASE + flash_offset(slot));
    key_record header;
    memcpy(&header, record, sizeof header);
    const uint8_t *table = record + FLASH_PAGE_SIZE;
    if (header.magic != RECORD_MAGIC || header.slot != slot ||
        header.crc != ndsc_crc32(table, CART_KEY_BYTES)) return NULL;
    return table;
}

void key_store_cancel(void) {
    if (received) memset(staging, 0, sizeof staging);
    received = 0;
}

typedef struct {
    uint32_t offset;
    const uint8_t *header;
} flash_operation;

static void update_flash(void *arg) {
    const flash_operation *operation = arg;
    flash_range_erase(operation->offset, SLOT_BYTES);
    if (operation->header) {
        flash_range_program(operation->offset + FLASH_PAGE_SIZE, staging, TABLE_BYTES);
        /* Commit the record only after writing the table. */
        flash_range_program(operation->offset, operation->header, FLASH_PAGE_SIZE);
    }
}

static enum ndsc_status commit(unsigned slot, uint32_t expected_crc) {
    if (received != CART_KEY_BYTES || staging_slot != slot ||
        expected_crc != ndsc_crc32(staging, CART_KEY_BYTES)) return NDSC_INVALID;
    if (key_store_get(slot)) return NDSC_LOCKED;

    uint8_t header[FLASH_PAGE_SIZE];
    memset(header, 0xff, sizeof header);
    const key_record record = { RECORD_MAGIC, slot, expected_crc };
    memcpy(header, &record, sizeof record);
    flash_operation operation = { flash_offset(slot), header };
    if (flash_safe_execute(update_flash, &operation, 1000) != PICO_OK) return NDSC_KEY_STORAGE_ERROR;
    const uint8_t *saved = key_store_get(slot);
    return saved && !memcmp(saved, staging, CART_KEY_BYTES) ? NDSC_OK : NDSC_KEY_STORAGE_ERROR;
}

static enum ndsc_status forget(unsigned slot) {
    const uint32_t offset = flash_offset(slot);
    const uint8_t *bytes = (const uint8_t *)(uintptr_t)(XIP_BASE + offset);
    flash_operation operation = { offset, NULL };
    if (flash_safe_execute(update_flash, &operation, 1000) != PICO_OK) return NDSC_KEY_STORAGE_ERROR;
    for (size_t i = 0; i < SLOT_BYTES; ++i) {
        if (bytes[i] != 0xff) return NDSC_KEY_STORAGE_ERROR;
    }
    return NDSC_OK;
}

bool key_store_handle(uint8_t opcode, uint16_t id, const uint8_t *payload, size_t size) {
    if (opcode < NDSC_KEY_STATUS || opcode > NDSC_KEY_FORGET) return false;
    enum ndsc_status status = NDSC_INVALID;
    uint8_t mask = 0;
    bool report = false;
    if (opcode == NDSC_KEY_STATUS && size == 0) {
        for (unsigned slot = 0; slot < CART_KEY_COUNT; ++slot) {
            if (key_store_get(slot)) mask |= 1u << slot;
        }
        status = NDSC_OK;
        report = true;
    } else if (size && payload[0] < CART_KEY_COUNT) {
        const unsigned slot = payload[0];
        if (opcode == NDSC_KEY_WRITE && size > 3) {
            const size_t offset = payload[1] | (size_t)payload[2] << 8;
            const size_t count = size - 3;
            if (offset == 0) {
                key_store_cancel();
                staging_slot = slot;
            }
            if (slot == staging_slot && offset == received && count <= CART_KEY_BYTES - received) {
                memcpy(staging + received, payload + 3, count);
                received += count;
                status = NDSC_OK;
            }
        } else if (opcode == NDSC_KEY_COMMIT && size == 5) {
            const uint32_t crc = (uint32_t)payload[1] | (uint32_t)payload[2] << 8 |
                                 (uint32_t)payload[3] << 16 | (uint32_t)payload[4] << 24;
            status = commit(slot, crc);
        } else if (opcode == NDSC_KEY_FORGET && size == 1) {
            status = forget(slot);
        }
    }
    if (opcode != NDSC_KEY_WRITE || status != NDSC_OK) key_store_cancel();
    ndsc_reply(opcode, id, status, report ? &mask : NULL, report ? 1 : 0);
    return true;
}
