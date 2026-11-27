#pragma once

#include "usb_protocol.h"
#include <stdbool.h>

bool cart_restore_handle(uint8_t opcode, uint16_t id, const uint8_t *payload, size_t size);
void cart_restore_forget(void);
