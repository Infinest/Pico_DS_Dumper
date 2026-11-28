#pragma once

#include <stdbool.h>
#include "usb_protocol.h"

enum { CART_KEY_BYTES = 0x1048, CART_KEY_DS = 0, CART_KEY_DSI = 1, CART_KEY_COUNT = 2 };

const uint8_t *key_store_get(unsigned slot);
void key_store_cancel(void);
bool key_store_handle(uint8_t opcode, uint16_t id, const uint8_t *payload, size_t size);
