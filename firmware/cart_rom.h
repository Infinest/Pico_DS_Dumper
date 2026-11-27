#pragma once

#include "usb_protocol.h"
#include "cart_bus.h"

#define CART_ROM_BEGIN_SIZE 71
#define CART_ROM_TWL_BEGIN_SIZE (2 * CART_ROM_BEGIN_SIZE)

enum ndsc_status cart_rom_begin(const uint8_t *payload, size_t size);
enum ndsc_status cart_rom_read(uint32_t offset, uint32_t size, const uint8_t **data);
enum ndsc_status cart_rom_banner(uint8_t page, uint8_t data[CART_HEADER_SIZE]);
bool cart_rom_open(void);
void cart_rom_prefetch(void);
void cart_rom_end(void);
