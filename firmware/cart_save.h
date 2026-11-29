#pragma once

#include "cart_bus.h"
#include "usb_protocol.h"

#define CART_SAVE_EVIDENCE 9
#define CART_SAVE_FLASH_256K 1
#define CART_SAVE_EXPERIMENTAL 0x80
#define CART_SAVE_RESOLVED 0x40
#define CART_SAVE_PROBE_COMPARE_64K 0x44

enum ndsc_status cart_save_probe(uint8_t requested_profile, uint8_t evidence[CART_SAVE_EVIDENCE]);
enum ndsc_status cart_save_read(uint8_t profile, uint32_t offset, uint8_t out[CART_HEADER_SIZE]);
void cart_save_forget(void);

#ifdef NDSCART_ENABLE_RESTORE
#define CART_SAVE_PAGE_SIZE 256
#define CART_SAVE_MIRROR_WORD_BYTES 4
#define CART_SAVE_MIRROR_STEPS 8
#define CART_SAVE_MIRROR_BYTES (CART_SAVE_MIRROR_WORD_BYTES * CART_SAVE_MIRROR_STEPS)
void cart_save_cancel_write(void);
void cart_save_clear_resolution(void);
bool cart_save_can_resolve(void);
enum ndsc_status cart_save_resolve(const uint8_t originals[CART_SAVE_MIRROR_BYTES], uint8_t *detected);
bool cart_save_can_restore(void);
enum ndsc_status cart_save_write_page(uint32_t offset,
                                          const uint8_t page[CART_SAVE_PAGE_SIZE]);
#endif
