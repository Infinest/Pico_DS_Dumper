#pragma once

/* Proposed GPIO allocation. Firmware leaves every cartridge GPIO unconfigured. */
#define CART_DATA_BASE 0
#define CART_DATA_COUNT 8
#define CART_CLK 8
#define CART_ROM_CS 9
#define CART_RESET 10
#define CART_SAVE_CS 11
#define CART_CLOCK_HZ 4188750
#define CART_CLOCK_FAST_HZ 6702000
#define CART_SAVE_MISO (CART_DATA_BASE + 6)
#define CART_SAVE_MOSI (CART_DATA_BASE + 7)
#define CART_SAVE_CLOCK_HZ 1000000
#define CART_IRQ 12 /* Input only. Required for Bluetooth cartridge saves. */
