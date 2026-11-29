import { OP, BLOCK, ROM_BATCH_BYTES, ROM_REQUEST_WINDOW, DeviceError, addressBytes, checkedBlock, crc32, equal, expectEmpty, hex, join, readBlock, viewOf } from "./protocol.mjs";

export const KEY_BYTES = 0x1048;
export const PICO_KEY = Symbol("BIOS key on the Pico");
export const DS_BIOS_CRC32 = 0x1280f0d5;
export const DSI_BIOS_CRC32 = 0x4316cc42;
export const hexCRC32 = crc => crc.toString(16).padStart(8, "0").toUpperCase();
export const SAVE_SIZE = 256 * 1024;
export const SAVE_PROFILES = Object.freeze({
  1: { profile: "flash-256k", label: "256 KiB Flash", size: 256 * 1024, addressBytes: 3 },
  2: { profile: "eeprom-512", label: "512-byte EEPROM", size: 512, addressBytes: 1 },
  3: { profile: "eeprom-8k", label: "8 KiB EEPROM", size: 8 * 1024, addressBytes: 2 },
  4: { profile: "eeprom-64k", label: "64 KiB EEPROM", size: 64 * 1024, addressBytes: 2 },
  5: { profile: "eeprom-128k", label: "128 KiB EEPROM", size: 128 * 1024, addressBytes: 3 },
  6: { profile: "fram-8k", label: "8 KiB FRAM", size: 8 * 1024, addressBytes: 2 },
  7: { profile: "fram-32k", label: "32 KiB FRAM", size: 32 * 1024, addressBytes: 2 },
  8: { profile: "flash-128k", label: "128 KiB Flash", size: 128 * 1024, addressBytes: 3 },
  9: { profile: "flash-512k", label: "512 KiB Flash", size: 512 * 1024, addressBytes: 3 },
  10: { profile: "flash-1m", label: "1 MiB Flash", size: 1024 * 1024, addressBytes: 3 },
  11: { profile: "flash-8m", label: "8 MiB Flash", size: 8192 * 1024, addressBytes: 3 },
  12: { profile: "nor-8m", label: "8 MiB Flash", size: 8192 * 1024, addressBytes: 3, sectorSize: 4096 },
  13: { profile: "spi-16k", label: "16 KiB EEPROM/FRAM", size: 16 * 1024, addressBytes: 2 },
  14: { profile: "nor-m25p64", label: "8 MiB Flash", size: 8192 * 1024, addressBytes: 3, sectorSize: 65536 },
  15: { profile: "nand-8m", size: 8 * 1024 * 1024, nand: true, sectorSize: 2048, readOnlyTail: 0x20000 },
  16: { profile: "nand-16m", size: 16 * 1024 * 1024, nand: true, sectorSize: 2048 },
  17: { profile: "nand-64m", size: 64 * 1024 * 1024, nand: true, sectorSize: 2048 },
  18: { profile: "bluetooth-32k", size: 32 * 1024, bluetooth: true },
  19: { profile: "nand-128m", size: 128 * 1024 * 1024, nand: true, readOnly: true },
  20: { profile: "spi-24k", size: 24 * 1024, addressBytes: 2 },
  21: { profile: "spi-40k", size: 40 * 1024, addressBytes: 2 },
  22: { profile: "spi-48k", size: 48 * 1024, addressBytes: 2 },
  23: { profile: "spi-56k", size: 56 * 1024, addressBytes: 2 },
});
const CHIPS = {
  "621600": { number: 1, name: "LE25FW203A", writable: true },
  "204011": { number: 8, name: "M45PE10", writable: true },
  "204012": { number: 1, name: "M45PE20", writable: true },
  "204013": { number: 9, name: "M45PE40", writable: true },
  "204014": { number: 10, name: "M45PE80", writable: true },
  c22208: { number: 7, name: "FM25V02A", writable: true },
  c22248: { number: 7, name: "FM25V02A", writable: true },
  c22017: { number: 11, name: "Macronix 64-Mbit NOR" },
  "202017": { number: 14, name: "M25P64" },
  "621100": { number: 9, name: "LE25FW403A", writable: true, restoreFirmware: "0.10.8" },
  "208013": { number: 9, name: "M25PE40", writable: true, restoreFirmware: "0.10.8" },
  c22211: { number: 8, name: "MX25L1021E", writable: true, restoreFirmware: "0.10.8", sectorSize: 4096 },
};
const PAGE = 256;
const decoder = new TextDecoder();

export function crc16(bytes) {
  let crc = 0xffff;
  for (const byte of bytes) {
    crc ^= byte;
    for (let bit = 0; bit < 8; bit++) crc = (crc >>> 1) ^ ((crc & 1) ? 0xa001 : 0);
  }
  return crc;
}

export function cartridgeHeader(bytes) {
  if (bytes.length !== BLOCK) throw new Error("Invalid cartridge header size.");
  const view = viewOf(bytes);
  const logoCRC = view.getUint16(0x15c, true);
  const headerCRC = view.getUint16(0x15e, true);
  if (crc16(bytes.subarray(0xc0, 0x15c)) !== logoCRC || crc16(bytes.subarray(0, 0x15e)) !== headerCRC) {
    throw new Error("Invalid header or logo CRC. Check the cartridge.");
  }
  const capacity = bytes[0x14];
  const nominal = capacity <= 15 ? 131072 * 2 ** capacity : 0;
  const used = view.getUint32(0x80, true);
  return {
    bytes, title: decoder.decode(bytes.subarray(0, 12)).replace(/\0.*$/, "").trim(),
    code: decoder.decode(bytes.subarray(0x0c, 0x10)), maker: decoder.decode(bytes.subarray(0x10, 0x12)),
    unit: bytes[0x12], revision: bytes[0x1e], nominal, used, headerCRC, logoCRC,
    headerSize: view.getUint32(0x84, true), bannerOffset: view.getUint32(0x68, true),
  };
}

export function extractKey(bios) {
  const checksum = crc32(bios);
  if (bios.length !== 0x4000 || checksum !== DS_BIOS_CRC32) {
    throw new Error(`File with mismatched CRC32 selected (${hexCRC32(checksum)}). Please choose a valid 16 KiB DS ARM7 BIOS.`);
  }
  return new Uint8Array(bios.subarray(0x30, 0x30 + KEY_BYTES));
}

export function extractDsiKey(bios) {
  const checksum = crc32(bios);
  if (bios.length !== 0x10000 || checksum !== DSI_BIOS_CRC32) {
    throw new Error(`File with mismatched CRC32 selected (${hexCRC32(checksum)}). Please choose a valid 64 KiB DSi ARM7 BIOS.`);
  }
  return new Uint8Array(bios.subarray(0xc6d0, 0xc6d0 + KEY_BYTES));
}

function key1Block(table, low, high, first, last, step) {
  for (let i = first; i !== last; i += step) {
    const z = (high ^ table[i]) >>> 0;
    let f = table[0x12 + (z >>> 24)] + table[0x112 + ((z >>> 16) & 255)];
    f = (f ^ table[0x212 + ((z >>> 8) & 255)]) + table[0x312 + (z & 255)];
    high = (low ^ f) >>> 0;
    low = z;
  }
  return [(high ^ table[last]) >>> 0, (low ^ table[last + step]) >>> 0];
}

function encrypt(table, low, high) {
  return key1Block(table, low, high, 0, 16, 1);
}

function byteSwap(word) {
  return ((word >>> 24) | ((word >>> 8) & 0xff00) | ((word << 8) & 0xff0000) | (word << 24)) >>> 0;
}

function deriveKey1(key, header, level = 2) {
  if (key.length !== KEY_BYTES) throw new Error("Invalid saved KEY1 table.");
  const view = viewOf(key);
  const table = Uint32Array.from({ length: KEY_BYTES / 4 }, (_, i) => view.getUint32(i * 4, true));
  const game = viewOf(header.bytes).getUint32(0x0c, true);
  const code = new Uint32Array([game, game >>> 1, game << 1]);
  applyKey1(table, code);
  if (level === 2) applyKey1(table, code);
  return { table, code };
}

function applyKey1(table, code) {
  [code[1], code[2]] = encrypt(table, code[1], code[2]);
  [code[0], code[1]] = encrypt(table, code[0], code[1]);
  for (let i = 0; i < 18; i++) table[i] ^= byteSwap(code[i % 2]);
  let low = 0, high = 0;
  for (let i = 0; i < table.length; i += 2) {
    [low, high] = encrypt(table, low, high);
    table[i] = high;
    table[i + 1] = low;
  }
}

export function decryptSecureArea(prefix, key, header) {
  const offset = viewOf(header.bytes).getUint32(0x20, true);
  if (offset >= 0x8000) return;
  const end = offset + 0x800;
  if (offset < 0x4000 || end > 0x8000 || offset % 8 || end > prefix.length) {
    throw new Error("Unsupported secure area layout. Select Full size, encrypted (.nds.enc) to preserve the dump.");
  }

  const { table, code } = deriveKey1(key, header);
  const area = new Uint8Array(prefix.subarray(offset, end));
  const view = viewOf(area);
  const decryptBlock = position => {
    const [low, high] = key1Block(table, view.getUint32(position, true), view.getUint32(position + 4, true), 17, 1, -1);
    view.setUint32(position, low, true);
    view.setUint32(position + 4, high, true);
  };
  decryptBlock(0);
  code[1] <<= 1;
  code[2] >>>= 1;
  applyKey1(table, code);
  for (let i = 0; i < area.length; i += 8) decryptBlock(i);
  if (decoder.decode(area.subarray(0, 8)) !== "encryObj") {
    throw new Error("Secure area verification failed. Select Full size, encrypted (.nds.enc) to preserve the dump.");
  }
  view.setUint32(0, 0xe7ffdeff, true);
  view.setUint32(4, 0xe7ffdeff, true);
  prefix.set(area, offset);
}

export function beginPayload(key, header, random = () => crypto.getRandomValues(new Uint32Array(5)), dsi = false) {
  const { table } = deriveKey1(key, header, dsi ? 1 : 2);

  const [ri, rj, rc, rl, rn] = random();
  const i = ri & 0xfff, j = rj & 0xfff, l = rl & 0xffff, nonce = rn & 0xffffff;
  let counter = rc & 0xfffff;
  const bytes = new Uint8Array(71);
  bytes.set(header.bytes.subarray(0x0c, 0x10));
  bytes.set([nonce, nonce >>> 8, nonce >>> 16], 4);
  const output = viewOf(bytes);
  output.setBigUint64(7, (dsi ? 0x3dn : 0x3cn) << 56n | BigInt(i) << 44n | BigInt(j) << 32n | BigInt(counter) << 8n);
  const pair = (i << 12) | j;
  const commands = [[4, l, nonce], [1, l, pair], ...[4, 5, 6, 7].map(block => [2, block, pair]), [10, l, pair]];
  commands.forEach(([op, argument, value], index) => {
    const word = BigInt(op) << 60n | BigInt(argument) << 44n | BigInt(value) << 20n | BigInt(counter);
    const [low, high] = encrypt(table, Number(word & 0xffffffffn), Number(word >> 32n));
    output.setUint32(15 + index * 8, high);
    output.setUint32(19 + index * 8, low);
    counter = (counter + 1) & 0xfffff;
  });
  return bytes;
}

export async function identify(link) {
  const info = JSON.parse(decoder.decode(await link.request(OP.info)));
  if (info.board !== "pico2_w" || !Array.isArray(info.capabilities)) throw new Error("Pico DS Dumper firmware not recognized.");
  return info;
}

export async function picoKeyStatus(link) {
  let result;
  try { result = await link.request(OP.keyStatus); }
  catch (error) {
    if (error instanceof DeviceError && error.status === 1) return null;
    throw error;
  }
  if (result.length !== 1 || result[0] & ~3) throw new Error("Invalid Pico BIOS key status.");
  return result[0];
}

export async function storePicoKey(link, slot, bytes) {
  if ((slot !== 0 && slot !== 1) || bytes.length !== KEY_BYTES) throw new Error("Invalid BIOS key table.");
  for (let offset = 0; offset < bytes.length; offset += BLOCK) {
    const payload = join(Uint8Array.of(slot, offset & 0xff, offset >>> 8), bytes.subarray(offset, offset + BLOCK));
    try { await expectEmpty(link, OP.keyWrite, payload); }
    finally { payload.fill(0); }
  }
  const commit = new Uint8Array(5);
  commit[0] = slot;
  viewOf(commit).setUint32(1, crc32(bytes), true);
  await expectEmpty(link, OP.keyCommit, commit);
}

export function forgetPicoKey(link, slot) {
  return expectEmpty(link, OP.keyForget, Uint8Array.of(slot));
}

export async function readHeader(link) {
  return cartridgeHeader(await link.request(OP.header));
}

export async function readExtendedHeader(link, header) {
  const data = await link.request(OP.extendedHeader);
  if (data.length !== BLOCK) throw new Error("Invalid DSi extended header size.");
  const view = viewOf(header.bytes);
  const arm9i = view.getUint32(0x1c0, true);
  const used = viewOf(data).getUint32(0x10, true);
  if (arm9i < header.used || arm9i % BLOCK || used < arm9i + 0x4000 || used > header.nominal) {
    throw new Error("Invalid DSi ROM layout.");
  }
  return { ...header, used, dsi: true, extendedBytes: data };
}

async function withRom(link, key, header, work, dsiKey, decrypt = false) {
  let complete = false;
  try {
    let payload;
    if (key === PICO_KEY) {
      if (dsiKey && dsiKey !== PICO_KEY) throw new Error("Store the DSi BIOS key on the Pico first.");
      const flags = (dsiKey ? 1 : 0) | (decrypt ? 2 : 0);
      payload = join(header.bytes.subarray(0x0c, 0x10), Uint8Array.of(flags));
    } else {
      const ntr = beginPayload(key, header);
      payload = dsiKey ? join(ntr, beginPayload(dsiKey, header, undefined, true)) : ntr;
    }
    await expectEmpty(link, OP.romBegin, payload);
    const result = await work();
    await expectEmpty(link, OP.romEnd);
    complete = true;
    return result;
  } finally {
    if (!complete) {
      try { await expectEmpty(link, OP.romEnd); } catch {}
    }
  }
}

const BANNER_LENGTHS = { 1: 0x840, 2: 0x940, 3: 0xa40, 0x103: 0xa40 };

export function bannerImage(bytes) {
  const view = viewOf(bytes);
  const version = view.getUint16(0, true);
  const size = BANNER_LENGTHS[version];
  if (!size || size !== bytes.length) throw new Error("Unsupported banner format.");
  for (let variant = 1; variant <= Math.min(version, 3); variant++) {
    if (view.getUint16(variant * 2, true) !== crc16(bytes.subarray(0x20, BANNER_LENGTHS[variant]))) {
      throw new Error("Invalid banner CRC.");
    }
  }
  const palette = Array.from({ length: 16 }, (_, index) => {
    const color = view.getUint16(0x220 + index * 2, true);
    return [color & 31, (color >>> 5) & 31, (color >>> 10) & 31].map(c => (c << 3) | (c >>> 2));
  });
  const pixels = new Uint8ClampedArray(32 * 32 * 4);
  for (let y = 0; y < 32; y++) {
    for (let x = 0; x < 32; x++) {
      const tile = (y >>> 3) * 4 + (x >>> 3);
      const pair = bytes[0x20 + tile * 32 + (y & 7) * 4 + ((x & 7) >>> 1)];
      const index = (pair >>> ((x & 1) * 4)) & 15;
      pixels.set([...palette[index], index ? 255 : 0], (y * 32 + x) * 4);
    }
  }
  const utf16 = new TextDecoder("utf-16le");
  const title = language => utf16.decode(bytes.subarray(0x240 + 256 * language, 0x340 + 256 * language))
    .split("\0", 1)[0].trim();
  return { pixels, title: title(1) || title(0) || title(3) };
}

export async function readBanner(link, key, header) {
  const offset = header.bannerOffset;
  if (!offset) return null;
  if (offset < 0x8000 || offset + 0x840 > header.nominal) throw new Error("Banner address is outside the ROM.");
  return withRom(link, key, header, async () => {
    const pages = [];
    const start = offset % BLOCK;
    await readPage(0);
    if (start === BLOCK - 1) await readPage(1);
    const version = viewOf(join(...pages)).getUint16(start, true);
    const size = BANNER_LENGTHS[version];
    if (!size || offset + size > header.nominal) throw new Error("Unsupported banner format.");
    for (let i = pages.length; i < Math.ceil((start + size) / BLOCK); i++) await readPage(i);
    return bannerImage(join(...pages).subarray(start, start + size));

    async function readPage(page) {
      const bytes = await link.request(OP.banner, Uint8Array.of(page));
      if (bytes.length !== BLOCK) throw new Error("Incomplete banner block.");
      pages.push(bytes);
    }
  });
}

export async function dumpRom(link, key, header, mode, writable, progress, signal, batch = false, format = "raw", dsiKey, batchOpcode = OP.romBatch) {
  if ((header.unit === 2 || header.unit === 3) && (!header.dsi || !dsiKey)) throw new Error("DSi firmware support and an ARM7i BIOS key are required.");
  if (![0, 2, 3].includes(header.unit) || header.used < 0x8000 || header.used > header.nominal ||
      header.headerSize < BLOCK || header.headerSize > header.used) throw new Error("Invalid ROM size.");
  let length = mode === "trimmed" ? header.used : header.nominal;
  // Some DS titles store a Download Play authentication record beyond used ROM size.
  const auth = mode === "trimmed" && header.unit === 0 && length + 0x88 <= header.nominal ?
    new Uint8Array(0x88) : null;
  const readLength = length + (auth?.length ?? 0);
  const hash = new MD5();
  const buffer = new Uint8Array(batch ? ROM_BATCH_BYTES * ROM_REQUEST_WINDOW : ROM_BATCH_BYTES);
  let buffered = 0;
  await withRom(link, key, header, async () => {
    const blockSize = batch ? ROM_BATCH_BYTES : BLOCK;
    const maxRequests = batch ? ROM_REQUEST_WINDOW : 1;
    for (let offset = 0; offset < readLength;) {
      signal.throwIfAborted();
      const count = Math.min(maxRequests, Math.ceil((readLength - offset) / blockSize));
      const sizes = Array.from({ length: count }, (_, index) =>
        Math.min(blockSize, Math.ceil((readLength - offset - index * blockSize) / BLOCK) * BLOCK));
      let blocks;
      if (count > 1) {
        const addresses = sizes.map((_, index) => addressBytes(offset + index * blockSize));
        const requests = sizes.map((size, index) => join(addresses[index], Uint8Array.of(size / BLOCK)));
        const replies = await link.requestMany(batchOpcode, requests, 3000);
        blocks = replies.map((reply, index) => checkedBlock(reply, addresses[index], sizes[index], batchOpcode));
      } else {
        blocks = [batch ?
          await readBlock(link, batchOpcode, offset, Uint8Array.of(sizes[0] / BLOCK), sizes[0]) :
          await readBlock(link, OP.romRead, offset)];
      }

      signal.throwIfAborted();
      for (const data of blocks) {
        if (!offset && !equal(data.subarray(0, BLOCK), header.bytes)) throw new Error("The cartridge changed.");
        if (header.dsi && offset <= BLOCK && offset + data.length >= 2 * BLOCK &&
            !equal(data.subarray(BLOCK - offset, 2 * BLOCK - offset), header.extendedBytes)) {
          throw new Error("The DSi cartridge header changed.");
        }
        if (offset < 0x4000 && offset + data.length > 0x1000 &&
            data.subarray(Math.max(0, 0x1000 - offset), 0x4000 - offset).some(Boolean)) {
          throw new Error("Unexpected ROM padding.");
        }
        const block = data.subarray(0, Math.max(0, Math.min(data.length, length - offset)));
        buffer.set(block, buffered);
        buffered += block.length;
        if (auth && offset + data.length > length) {
          const start = Math.max(offset, length);
          const end = Math.min(offset + data.length, readLength);
          auth.set(data.subarray(start - offset, end - offset), start - length);
        }
        offset += Math.min(data.length, readLength - offset);
      }

      if (buffered && (buffered === buffer.length || offset >= length)) {
        const chunk = buffer.subarray(0, buffered);
        if (format === "emulator" && key !== PICO_KEY && Math.min(offset, length) === buffered) {
          decryptSecureArea(chunk, key, header);
        }
        hash.update(chunk);
        await writable.write(chunk);
        buffered = 0;
        progress(Math.min(offset, length), length);
      }
    }
    if (auth?.[0] === 0x61 && auth[1] === 0x63) {
      signal.throwIfAborted();
      hash.update(auth);
      await writable.write(auth);
      length += auth.length;
      progress(length, length);
    }
  }, header.dsi ? dsiKey : undefined, format === "emulator");
  signal.throwIfAborted();
  return { size: length, hash: hash.digest() };
}

const COMPARE_64K = 0x44;
const MIRROR_PROFILES = [3, 13, 20, 7, 21, 22, 23, 4];
const MIRROR_STEP = 8 * 1024;
const MIRROR_WORD_BYTES = 4;

export async function probeSave(link, header, requested = 0) {
  if (!equal((await readHeader(link)).bytes, header.bytes)) throw new Error("The cartridge changed.");
  const unknown = { profile: null, status: "", id: null, size: null, evidence: null, canSelect: false };
  let data;
  try {
    const payload = requested ? Uint8Array.of(requested) : undefined;
    data = await link.request(OP.saveProbe, payload, requested === COMPARE_64K ? 6000 : undefined);
  }
  catch (error) {
    if (error instanceof DeviceError && error.status === 5) return unknown;
    throw error;
  }
  if (data.length !== 9) throw new Error("Invalid save chip probe response.");
  const id = hex(data.subarray(1, 4));
  const stableId = equal(data.subarray(1, 4), data.subarray(5, 8));
  const floatingId = id === "ffffff" && hex(data.subarray(5, 8)) === "000000";
  const explorersOfSky = data[8] === 5 && header.code.startsWith("C2S") && floatingId &&
    (data[0] === 0 || data[0] === 2);
  const idle = data[0] === data[4] && (!(data[0] & 3) || explorersOfSky);
  // The 128 KiB EEPROM can present a latched WEL bit before an authorized restore.
  const statusSamples = explorersOfSky ? Uint8Array.from(data, (byte, i) => i === 0 || i === 4 ? byte & ~2 : byte) : data;
  const evidence = { pullUp: hex(statusSamples.subarray(0, 4)), pullDown: hex(statusSamples.subarray(4, 8)) };
  const status = hex(statusSamples.subarray(0, 1));
  const observedId = stableId && !["ffffff", "000000"].includes(id) ? id : null;
  const canSelect = idle && !(data[0] & 0xf0) && (stableId || floatingId);
  if (!data[8]) return { ...unknown, evidence, status, id: observedId, canSelect };

  if (data[8] === 0x40 && floatingId && data[0] === 0 && idle) {
    return { ...unknown, evidence, status, canSelect, canResolve: true };
  }
  const number = data[8] & 0x3f;
  const resolved = Boolean(data[8] & 0x40);
  const experimental = Boolean(data[8] & 0x80);
  const geometry = SAVE_PROFILES[number], chip = CHIPS[id];
  const capacityVerified = requested === COMPARE_64K && data[8] === 0x84;
  if (geometry?.bluetooth) {
    if (!/^UZP[JIPSDF]$/.test(header.code) || data.subarray(0, 8).some(Boolean) || experimental || resolved) {
      throw new Error("Inconsistent Bluetooth cartridge profile.");
    }
    return { ...geometry, number, requested: 0, chip: "BCM2070B0 Bluetooth flash", evidence, status, writable: true };
  }
  if (geometry?.nand) {
    const code = { 15: "UXB", 16: "UOR", 17: "USK", 19: "UGDA" }[number];
    if (!idle || !stableId || !/^ec7f0[01]$/.test(id) || !header.code.startsWith(code) || resolved || experimental) {
      throw new Error("Inconsistent NAND cartridge profile.");
    }
    return { ...geometry, number, requested: 0, chip: "Cartridge NAND", evidence, status, writable: !geometry.readOnly };
  }
  const coherent = experimental ? canSelect && !resolved &&
    (capacityVerified ? floatingId && data[0] === 0 : number === requested) :
    resolved ? floatingId && data[0] === 0 && MIRROR_PROFILES.includes(number) :
    number === 2 ? floatingId && (data[0] & 0xf0) === 0xf0 :
      explorersOfSky || (stableId && (chip?.number === number || (number === 12 && id === "c22017")));
  if (!idle || !geometry || !coherent) throw new Error("Inconsistent save chip profile.");
  return { ...geometry, ...(chip?.sectorSize && { sectorSize: chip.sectorSize }),
    ...(chip?.restoreFirmware && { restoreFirmware: chip.restoreFirmware }),
    number: data[8], requested, chip: resolved || capacityVerified ? "SPI EEPROM/FRAM" : experimental ? geometry.label : chip?.name ?? geometry.label,
    id: observedId, status, evidence, experimental: experimental && !capacityVerified,
    ...(capacityVerified && { capacityVerified, readOnly: true }),
    canSelect: experimental && !capacityVerified && canSelect,
    canResolve: experimental && !capacityVerified && geometry.addressBytes === 2 && floatingId && data[0] === 0,
    writable: resolved || (explorersOfSky && idle) || (!experimental && (number === 2 ? data[0] === 0xf0 : (Boolean(chip?.writable) || number === 12 || (number === 14 && header.code.startsWith("VAA"))) && data[0] === 0)) };
}

export function canCompareSaveCapacity(save, firmware) {
  return !save?.profile && save?.canSelect && save.evidence?.pullUp === "00ffffff" &&
    save.evidence?.pullDown === "00000000" && firmware.capabilities.includes("save_profiles") &&
    firmware.firmware.localeCompare("0.11.5", "en", { numeric: true }) >= 0;
}

export async function detectSave(link, header, firmware) {
  const save = await probeSave(link, header);
  if (!canCompareSaveCapacity(save, firmware)) return save;
  const result = await probeSave(link, header, COMPARE_64K);
  return result.capacityVerified ? result : save;
}

export function canRestore(header, save, extended = true) {
  if (!save?.writable || save.experimental || ![0, 2, 3].includes(header?.unit)) return false;
  return extended || (header.unit === 0 && !header.code.startsWith("I") && ![2, 5, 7, 12, 14, 15, 16, 17, 18].includes(save.number) && !(save.number & 0x40) && !save.restoreFirmware);
}

async function verifyProfile(link, header, save) {
  const actual = await probeSave(link, header, save.requested);
  if (JSON.stringify(actual) !== JSON.stringify(save)) throw new Error("The save chip profile changed.");
}

async function readSave(link, save, progress, signal, romKeys) {
  if (save?.nand) {
    if (!romKeys?.key || (romKeys.header.unit !== 0 && !romKeys.dsiKey)) {
      throw new Error("An ARM7 BIOS key is required for this NAND save.");
    }
    return withRom(link, romKeys.key, romKeys.header, () => readSaveBlocks(link, save, progress, signal),
      romKeys.header.unit === 0 ? undefined : romKeys.dsiKey);
  }
  return readSaveBlocks(link, save, progress, signal);
}

async function readSaveBlocks(link, save, progress, signal) {
  if (!save?.profile || !save.number || save.size % BLOCK) throw new Error("Unknown save profile.");
  const bytes = new Uint8Array(save.size);
  for (let offset = 0; offset < bytes.length; offset += BLOCK) {
    signal.throwIfAborted();
    const opcode = save.nand ? OP.nandRead : OP.saveRead;
    const options = save.nand ? undefined : Uint8Array.of(save.number);
    bytes.set(await readBlock(link, opcode, offset, options), offset);
    progress(offset + BLOCK, bytes.length);
  }
  signal.throwIfAborted();
  return bytes;
}

export async function readVerifiedSave(link, header, save, progress, signal, keys) {
  const romKeys = keys && { ...keys, header };
  await verifyProfile(link, header, save);
  const first = await readSave(link, save, (done, total) => progress(done, total * 2), signal, romKeys);
  await verifyProfile(link, header, save);
  const second = await readSave(link, save, (done, total) => progress(total + done, total * 2), signal, romKeys);
  await verifyProfile(link, header, save);
  if (!equal(first, second)) throw new Error("The two save reads differ.");
  return first;
}

export async function backupSave(link, header, save, progress, signal, keys) {
  const bytes = await readVerifiedSave(link, header, save, progress, signal, keys);
  const hash = md5(bytes);
  return { bytes, hash, metadata: {
    game_code: header.code, rom_revision: header.revision, chip: save.chip,
    backup_profile: save.profile, jedec_id: save.id?.toUpperCase() ?? null, address_bytes: save.addressBytes,
    backup_size: bytes.length, independent_reads: 2, md5: hash, experimental: save.experimental,
    ...(save.capacityVerified && { capacity_source: "read-only mirror comparison" }),
    created_at: new Date().toISOString(), evidence: save.evidence,
  } };
}

export async function resolveSaveGeometry(link, header, profile, snapshot, signal, fourByteTest) {
  if (profile.number !== 0x84 || snapshot.length !== profile.size) throw new Error("Invalid save snapshot.");
  await verifyProfile(link, header, profile);
  if (!equal(snapshot, await readSave(link, profile, () => {}, signal))) {
    throw new Error("The save changed before the size test.");
  }
  let originals;
  if (fourByteTest) {
    originals = new Uint8Array(MIRROR_PROFILES.length * MIRROR_WORD_BYTES);
    for (let i = 0; i < MIRROR_PROFILES.length; ++i) {
      const end = (i + 1) * MIRROR_STEP;
      originals.set(snapshot.subarray(end - MIRROR_WORD_BYTES, end), i * MIRROR_WORD_BYTES);
    }
  } else {
    originals = Uint8Array.from([0x1fff, 0x3fff, 0x7fff, 0xffff], offset => snapshot[offset]);
  }
  signal.throwIfAborted();
  let verified = false;
  try {
    const token = await link.request(OP.restoreChallenge, Uint8Array.of(4));
    if (token.length !== 8) throw new Error("Invalid write authorization.");
    signal.throwIfAborted();
    await expectEmpty(link, OP.restoreArm, token);
    signal.throwIfAborted();
    const result = await link.request(OP.restoreResolve, join(token, originals), 6000);
    const supported = fourByteTest ? MIRROR_PROFILES : [3, 4, 7, 13];
    if (result.length !== 1 || !supported.includes(result[0]) ||
        (profile.capacityVerified && SAVE_PROFILES[result[0]].size !== profile.size)) {
      throw new Error("Invalid detected save size.");
    }
    await verifyProfile(link, header, profile);
    const verificationSignal = new AbortController().signal;
    if (!equal(snapshot, await readSave(link, profile, () => {}, verificationSignal))) {
      throw new Error("The full save readback differs from the original data.");
    }
    signal.throwIfAborted();
    const save = await probeSave(link, header);
    if (save.number !== (0x40 | result[0])) throw new Error("Could not confirm the detected save size.");
    if (!equal(snapshot.subarray(save.size), snapshot.subarray(0, snapshot.length - save.size))) {
      throw new Error("The original save data does not mirror at the detected size.");
    }
    verified = true;
    return save;
  } finally {
    try { await expectEmpty(link, OP.restoreEnd, verified ? undefined : Uint8Array.of(1)); } catch {}
  }
}

export function changedPages(previous, desired) {
  const pages = [];
  for (let offset = 0; offset < previous.length; offset += PAGE) {
    if (!equal(previous.subarray(offset, offset + PAGE), desired.subarray(offset, offset + PAGE))) pages.push(offset);
  }
  return pages;
}

export async function restoreSave(link, header, save, desired, progress, signal, keys, original) {
  const romKeys = keys && { ...keys, header };
  if (!canRestore(header, save) || desired.length !== save.size) {
    throw new Error("Invalid restore profile or save file size.");
  }
  await verifyProfile(link, header, save);
  const current = await readSave(link, save, () => {}, signal, romKeys);
  if (original && !equal(current, original)) throw new Error("The save changed after the size test.");
  const pages = changedPages(current, desired);
  if (save.readOnlyTail && pages.at(-1) >= save.size - save.readOnlyTail) {
    throw new Error("This file changes the cartridge’s read-only NAND region.");
  }
  if (pages.length) {
    if (save.nand) {
      await withRom(link, keys.key, header, writePages, header.unit === 0 ? undefined : keys.dsiKey);
    } else {
      await writePages();
    }
  }
  await verifyProfile(link, header, save);
  const actual = await readSave(link, save, (done, total) => progress("Verifying save", done, total, "Bytes"), signal, romKeys);
  if (!equal(desired, actual)) {
    const offset = desired.findIndex((byte, i) => byte !== actual[i]);
    throw new Error(`Full save readback differs at 0x${offset.toString(16)}`);
  }
  return { pages: pages.length, hash: md5(actual) };

  async function writePages() {
    let complete = false;
    try {
      signal.throwIfAborted();
      const token = await link.request(OP.restoreChallenge);
      if (token.length !== 8) throw new Error("Invalid write authorization.");
      await expectEmpty(link, OP.restoreArm, token);
      const sectors = save.sectorSize ?
        [...new Set(pages.map(offset => offset - offset % save.sectorSize))] : pages;
      const offsets = save.sectorSize ?
        sectors.flatMap(base => Array.from({ length: save.sectorSize / PAGE }, (_, i) => base + i * PAGE)) : pages;
      for (const [index, offset] of offsets.entries()) {
        signal.throwIfAborted();
        try {
          const payload = join(token, addressBytes(offset), desired.subarray(offset, offset + PAGE));
          if (save.sectorSize || save.bluetooth) {
            if ((await link.request(OP.restorePage, payload, 9000)).length) throw new Error("Unexpected restore response.");
          } else {
            await expectEmpty(link, OP.restorePage, payload);
          }
        } catch (error) {
          throw new Error(`Restore stopped at page 0x${offset.toString(16)}. ${error.message}`, { cause: error });
        }
        progress("Writing save", index + 1, offsets.length, "pages");
      }
      await expectEmpty(link, OP.restoreEnd);
      complete = true;
    } finally {
      if (!complete) {
        try { await expectEmpty(link, OP.restoreEnd); } catch {}
      }
    }
  }
}

// MD5 compression and padding as specified in RFC 1321.
const SHIFTS = [7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21];
const CONSTANTS = Uint32Array.from({ length: 64 }, (_, i) =>
  Math.floor(0x100000000 * Math.abs(Math.sin(i + 1))));

export class MD5 {
  state = new Uint32Array([0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476]);
  buffer = new Uint8Array(64);
  words = new Uint32Array(16);
  bytes = 0;
  used = 0;

  compress(view, offset) {
    const words = this.words;
    for (let i = 0; i < 16; i++) words[i] = view.getUint32(offset + 4 * i, true);
    const state = this.state;
    let a = state[0], b = state[1], c = state[2], d = state[3];
    for (let i = 0; i < 64; i++) {
      let mix, index;
      if (i < 16) {
        mix = (b & c) | (~b & d);
        index = i;
      } else if (i < 32) {
        mix = (d & b) | (~d & c);
        index = (5 * i + 1) % 16;
      } else if (i < 48) {
        mix = b ^ c ^ d;
        index = (3 * i + 5) % 16;
      } else {
        mix = c ^ (b | ~d);
        index = (7 * i) % 16;
      }
      const shift = SHIFTS[(i >>> 4) * 4 + i % 4];
      const sum = a + mix + CONSTANTS[i] + words[index];
      a = d;
      d = c;
      c = b;
      b = (b + ((sum << shift) | (sum >>> (32 - shift)))) | 0;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
  }

  update(bytes) {
    if (this.finished) throw new Error("MD5 digest has already been finalized.");
    this.bytes += bytes.length;
    let offset = 0;
    if (this.used) {
      offset = Math.min(64 - this.used, bytes.length);
      this.buffer.set(bytes.subarray(0, offset), this.used);
      this.used += offset;
      if (this.used < 64) return;
      this.compress(new DataView(this.buffer.buffer), 0);
      this.used = 0;
    }
    const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    while (offset + 64 <= bytes.length) {
      this.compress(view, offset);
      offset += 64;
    }
    this.buffer.set(bytes.subarray(offset));
    this.used = bytes.length - offset;
  }

  digest() {
    if (this.finished) throw new Error("MD5 digest has already been finalized.");
    const tail = new Uint8Array(this.used < 56 ? 64 : 128);
    tail.set(this.buffer.subarray(0, this.used));
    tail[this.used] = 0x80;
    const view = new DataView(tail.buffer);
    view.setUint32(tail.length - 8, this.bytes * 8, true);
    view.setUint32(tail.length - 4, Math.floor(this.bytes / 0x20000000), true);
    for (let offset = 0; offset < tail.length; offset += 64) this.compress(view, offset);
    this.finished = true;
    const digest = new Uint8Array(16);
    const output = new DataView(digest.buffer);
    this.state.forEach((word, i) => output.setUint32(i * 4, word, true));
    return Array.from(digest, byte => byte.toString(16).padStart(2, "0")).join("");
  }
}

export function md5(bytes) {
  const hash = new MD5();
  hash.update(bytes);
  return hash.digest();
}
