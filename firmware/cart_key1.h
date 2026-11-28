#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "cart_rom.h"

void cart_key1_begin_payload(const uint8_t *key, const uint8_t game[4], bool dsi,
                             uint8_t payload[CART_ROM_BEGIN_SIZE]);
bool cart_key1_decrypt_area(const uint8_t *key, const uint8_t game[4], uint8_t area[0x800]);
