#pragma once

#include "usb_protocol.h"
#include "cart_bus.h"

#define CART_ROM_BEGIN_SIZE 71
#define CART_ROM_TWL_BEGIN_SIZE (2 * CART_ROM_BEGIN_SIZE)

uint8_t cart_rom_nand_profile(const uint8_t header[CART_HEADER_SIZE], uint32_t chip_id,
                              uint32_t *rom_end, uint32_t *save_base, uint32_t *save_size);
enum ndsc_status cart_rom_nand_read(uint32_t offset, uint32_t block[CART_HEADER_SIZE / 4]);
#ifdef NDSCART_ENABLE_RESTORE
bool cart_rom_nand_can_restore(void);
void cart_rom_nand_cancel_write(void);
enum ndsc_status cart_rom_nand_write_page(uint32_t offset, const uint8_t page[256]);
#endif
enum ndsc_status cart_rom_begin(const uint8_t *payload, size_t size);
enum ndsc_status cart_rom_read(uint32_t offset, uint32_t size, const uint8_t **data);
enum ndsc_status cart_rom_banner(uint8_t page, uint8_t data[CART_HEADER_SIZE]);
bool cart_rom_open(void);
void cart_rom_prefetch(void);
void cart_rom_end(void);
