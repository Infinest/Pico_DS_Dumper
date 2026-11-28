#pragma once

#include <stdbool.h>
#include <stdint.h>

#define CART_HEADER_SIZE 512
#define CART_ID_SIZE 4

bool cart_read_header(uint8_t header[CART_HEADER_SIZE]);
bool cart_read_extended_header(uint8_t page[CART_HEADER_SIZE]);
bool cart_read_id(uint8_t id[CART_ID_SIZE]);
bool cart_controls_enabled(void);
void cart_controls_init(void);
bool cart_bus_open(void);
void cart_bus_close(void);
bool cart_bus_exchange(const uint8_t command[8], uint32_t clock, uint32_t gap,
                       uint32_t blocks, uint32_t block_size, uint32_t *destination);
bool cart_bus_write_page(const uint8_t command[8], uint32_t clock, uint32_t gap,
                         const uint8_t data[CART_HEADER_SIZE]);
bool cart_bus_read_page(const uint8_t command[8], uint32_t clock, uint32_t gap,
                        uint32_t *destination, void (*while_receiving)(void));
