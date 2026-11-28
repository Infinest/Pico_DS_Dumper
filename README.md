# Pico DS Dumper

Read Nintendo DS and DSi cartridges with a Raspberry Pi Pico 2 W and a wired cartridge slot. The web app displays the game header and icon, dumps ROMs, and backs up and restores supported cartridge saves.

## Get started

1. Connect a Pico 2 W running the dumper firmware to your computer over USB.
2. Open [Pico DS Dumper](https://infinest.github.io/Pico_DS_Dumper/) in any browser that supports the [Web Serial API](https://developer.mozilla.org/de/docs/Web/API/Web_Serial_API#browser-kompatibilit%C3%A4t).
3. Click **Connect Pico** and select your Pico in the browser's serial port picker.
4. Use **Choose DS BIOS file** if the DS key is missing. Use **Choose DSi BIOS file** when a game requires the DSi key.

## BIOS requirements

The **DS ARM7 BIOS is required** to use the cartridge tools. The **DSi ARM7 BIOS is additionally required** to dump DSi-enhanced and DSi-exclusive ROMs.

| BIOS | Common filenames | Size | CRC32 |
| --- | --- | --- | --- |
| DS ARM7 BIOS | `bios7.bin`, `NDS_Bios7.bin` | 16 KiB | `1280F0D5` |
| DSi ARM7 BIOS | `dsi_bios7.bin`, `NDS_Bios7i.bin` | 64 KiB | `4316CC42` |

The web app validates the BIOS files locally and sends the extracted keys to the Pico over USB. The Pico stores the two keys separately and retains them across normal UF2 updates. ROM and save data stay on your device.

## Cartridge tools

- **Dump ROM** exports a full decrypted `.nds`, a trimmed decrypted `.trim.nds`, or a full encrypted `.nds.enc`.
- **Back up save** exports a verified `.sav` file.
- **Restore save** writes a `.sav` file to a supported cartridge and verifies it byte for byte. Use **Back up save** first if you want to keep the current save.

## Wiring

Connect a 17-contact Nintendo DS Slot-1 socket to the Pico 2 W using the default assignments below. The Pico pin numbers refer to the board header. Identify the contacts on your socket before wiring, since the solder side may mirror the cartridge contact side. [DS Slot-1 pinout](https://problemkaputt.de/gbatek.htm#auxdsgamecardslot) · [Pico 2 W pinout](https://pip-assets.raspberrypi.com/categories/1088-raspberry-pi-pico-2-w/documents/RP-008305-DS-1-pico-2-w-pinout.pdf)

| Slot-1 contact | Signal | Pico 2 W connection | Pico header pin |
| --- | --- | --- | --- |
| 1 and 17 | Ground | GND | 3 and 18 |
| 2 | Clock | GP8 | 11 |
| 3 | Leave open | — | — |
| 4 | ROM chip select | GP9 | 12 |
| 5 | Reset | GP10 | 14 |
| 6 | Save chip select | GP11 | 15 |
| 7 | Cartridge IRQ | GP12 (input only) | 16 |
| 8 | 3.3 V supply | 3V3(OUT) | 36 |
| 9–16 | D0–D7, in order | GP0–GP7, in order | 1, 2, 4, 5, 6, 7, 9, 10 |

The firmware's GPIO assignments are defined in [board_config.h](firmware/board_config.h).

## Build and flash the firmware

Install [Pico SDK 2.2.0](https://github.com/raspberrypi/pico-sdk/releases/tag/2.2.0) with its submodules, the Arm GNU toolchain, and CMake. Set `PICO_SDK_PATH` to the SDK directory.

```sh
cmake -S . -B build -DPICO_BOARD=pico2_w -DNDSCART_ENABLE_HEADER=ON -DNDSCART_ENABLE_ROM=ON -DNDSCART_ENABLE_SAVE=ON -DNDSCART_ENABLE_RESTORE=ON
cmake --build build --parallel
```

Hold **BOOTSEL** while connecting the Pico over USB, then copy `build/ndscart.uf2` to the BOOTSEL drive. For read-only firmware, configure the build with `-DNDSCART_ENABLE_RESTORE=OFF`.
