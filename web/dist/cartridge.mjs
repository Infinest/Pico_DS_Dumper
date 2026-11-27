import { OP, BLOCK, ROM_BATCH_BYTES, ROM_REQUEST_WINDOW, DeviceError, addressBytes, checkedBlock, crc32, equal, expectEmpty, hex, join, readBlock, viewOf } from "./protocol.mjs";
import { SHA256 } from "./sha256.mjs";

export const KEY_BYTES = 0x1048;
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
});
const CHIPS = {
  "621600": { number: 1, name: "LE25FW203A", writable: true },
  "204011": { number: 8, name: "M45PE10", writable: true },
  "204012": { number: 1, name: "M45PE20", writable: true },
  "204013": { number: 9, name: "M45PE40", writable: true },
  "204014": { number: 10, name: "M45PE80", writable: true },
  c22208: { number: 7, name: "FM25V02A" },
  c22248: { number: 7, name: "FM25V02A" },
  c22017: { number: 11, name: "Macronix 64-Mbit NOR" },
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
  if (bios.length !== 0x4000 || crc32(bios) !== DS_BIOS_CRC32) {
    throw new Error(`Choose a 16 KiB DS ARM7 BIOS with CRC32 ${hexCRC32(DS_BIOS_CRC32)}.`);
  }
  return new Uint8Array(bios.subarray(0x30, 0x30 + KEY_BYTES));
}

export function extractDsiKey(bios) {
  if (bios.length !== 0x10000 || crc32(bios) !== DSI_BIOS_CRC32) {
    throw new Error(`Choose a 64 KiB DSi ARM7 BIOS with CRC32 ${hexCRC32(DSI_BIOS_CRC32)}.`);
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

async function withRom(link, key, header, work, dsiKey) {
  let complete = false;
  try {
    const ntr = beginPayload(key, header);
    await expectEmpty(link, OP.romBegin, dsiKey ? join(ntr, beginPayload(dsiKey, header, undefined, true)) : ntr);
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

export async function dumpRom(link, key, header, mode, writable, progress, signal, batch = false, format = "raw", dsiKey, packed = false) {
  if (header.unit === 2 && (!header.dsi || !dsiKey)) throw new Error("DSi firmware support and an ARM7i BIOS key are required.");
  if ((header.unit !== 0 && header.unit !== 2) || header.used < 0x8000 || header.used > header.nominal ||
      header.headerSize < BLOCK || header.headerSize > header.used) throw new Error("Invalid ROM size.");
  const length = mode === "trimmed" ? header.used : header.nominal;
  const batchOpcode = packed ? OP.romPacked : OP.romBatch;
  const hash = new SHA256();
  const buffer = new Uint8Array(batch ? ROM_BATCH_BYTES * ROM_REQUEST_WINDOW : ROM_BATCH_BYTES);
  let buffered = 0;
  await withRom(link, key, header, async () => {
    const blockSize = batch ? ROM_BATCH_BYTES : BLOCK;
    const maxRequests = batch ? ROM_REQUEST_WINDOW : 1;
    for (let offset = 0; offset < length;) {
      signal.throwIfAborted();
      const count = Math.min(maxRequests, Math.ceil((length - offset) / blockSize));
      const sizes = Array.from({ length: count }, (_, index) =>
        Math.min(blockSize, Math.ceil((length - offset - index * blockSize) / BLOCK) * BLOCK));
      let blocks;
      if (count > 1) {
        const addresses = sizes.map((_, index) => addressBytes(offset + index * blockSize));
        const requests = sizes.map((size, index) => join(addresses[index], Uint8Array.of(size / BLOCK)));
        const replies = await link.requestMany(batchOpcode, requests, 3000);
        blocks = replies.map((reply, index) => checkedBlock(reply, addresses[index], sizes[index], packed));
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
        const block = data.subarray(0, Math.min(data.length, length - offset));
        buffer.set(block, buffered);
        buffered += block.length;
        offset += block.length;
      }

      if (buffered === buffer.length || offset === length) {
        const chunk = buffer.subarray(0, buffered);
        if (format === "emulator" && offset === buffered) decryptSecureArea(chunk, key, header);
        hash.update(chunk);
        await writable.write(chunk);
        buffered = 0;
        progress(offset, length);
      }
    }
  }, header.dsi ? dsiKey : undefined);
  signal.throwIfAborted();
  return { size: length, hash: hash.digest() };
}

export async function probeSave(link, header, requested = 0) {
  if (!equal((await readHeader(link)).bytes, header.bytes)) throw new Error("The cartridge changed.");
  const unknown = { profile: null, status: "", id: null, size: null, evidence: null, canSelect: false };
  let data;
  try { data = await link.request(OP.saveProbe, requested ? Uint8Array.of(requested) : undefined); }
  catch (error) {
    if (error instanceof DeviceError && error.status === 5) return unknown;
    throw error;
  }
  if (data.length !== 9) throw new Error("Invalid save chip probe response.");
  const id = hex(data.subarray(1, 4));
  const stableId = equal(data.subarray(1, 4), data.subarray(5, 8));
  const floatingId = id === "ffffff" && hex(data.subarray(5, 8)) === "000000";
  const idle = data[0] === data[4] && !(data[0] & 3);
  const evidence = { pullUp: hex(data.subarray(0, 4)), pullDown: hex(data.subarray(4, 8)) };
  const status = hex(data.subarray(0, 1));
  const observedId = stableId && !["ffffff", "000000"].includes(id) ? id : null;
  const canSelect = idle && !(data[0] & 0xf0) && (stableId || floatingId);
  if (!data[8]) return { ...unknown, evidence, status, id: observedId, canSelect };

  const number = data[8] & 0x7f;
  const experimental = Boolean(data[8] & 0x80);
  const geometry = SAVE_PROFILES[number], chip = CHIPS[id];
  const coherent = experimental ? canSelect && number === requested :
    number === 2 ? floatingId && (data[0] & 0xf0) === 0xf0 :
      stableId && chip?.number === number;
  if (!idle || !geometry || !coherent) throw new Error("Inconsistent save chip profile.");
  return { ...geometry, number: data[8], requested, chip: experimental ? geometry.label : chip?.name ?? geometry.label,
    id: observedId, status, evidence, experimental, canSelect: experimental && canSelect,
    writable: !experimental && Boolean(chip?.writable) && data[0] === 0 };
}

export function canRestore(header, save) {
  return header?.unit === 0 && !header.code.startsWith("I") && Boolean(save?.writable);
}

async function verifyProfile(link, header, save) {
  const actual = await probeSave(link, header, save.requested);
  if (JSON.stringify(actual) !== JSON.stringify(save)) throw new Error("The save chip profile changed.");
}

async function readSave(link, save, progress, signal) {
  if (!save?.profile || !save.number || save.size % BLOCK) throw new Error("Unknown save profile.");
  const bytes = new Uint8Array(save.size);
  for (let offset = 0; offset < bytes.length; offset += BLOCK) {
    signal.throwIfAborted();
    bytes.set(await readBlock(link, OP.saveRead, offset, Uint8Array.of(save.number)), offset);
    progress(offset + BLOCK, bytes.length);
  }
  signal.throwIfAborted();
  return bytes;
}

export async function sha256(bytes) {
  return hex(new Uint8Array(await crypto.subtle.digest("SHA-256", bytes)));
}

export async function backupSave(link, header, save, progress, signal) {
  await verifyProfile(link, header, save);
  const first = await readSave(link, save, (done, total) => progress(done, total * 2), signal);
  await verifyProfile(link, header, save);
  const second = await readSave(link, save, (done, total) => progress(total + done, total * 2), signal);
  await verifyProfile(link, header, save);
  if (!equal(first, second)) throw new Error("The two save reads differ.");
  const hash = await sha256(first);
  return { bytes: first, hash, metadata: {
    game_code: header.code, rom_revision: header.revision, chip: save.chip,
    backup_profile: save.profile, jedec_id: save.id?.toUpperCase() ?? null, address_bytes: save.addressBytes,
    backup_size: first.length, independent_reads: 2, sha256: hash, experimental: save.experimental,
    created_at: new Date().toISOString(), evidence: save.evidence,
  } };
}

export function changedPages(previous, desired) {
  const pages = [];
  for (let offset = 0; offset < previous.length; offset += PAGE) {
    if (!equal(previous.subarray(offset, offset + PAGE), desired.subarray(offset, offset + PAGE))) pages.push(offset);
  }
  return pages;
}

export async function restoreSave(link, header, save, backup, desired, progress, signal) {
  if (!canRestore(header, save) || backup.length !== save.size || desired.length !== save.size) {
    throw new Error("Invalid restore profile or save file size.");
  }
  await verifyProfile(link, header, save);
  if (!equal(backup, await readSave(link, save, () => {}, signal))) {
    throw new Error("The save changed after the backup.");
  }
  const pages = changedPages(backup, desired);
  if (pages.length) {
    let complete = false;
    try {
      signal.throwIfAborted();
      const token = await link.request(OP.restoreChallenge);
      if (token.length !== 8) throw new Error("Invalid write authorization.");
      await expectEmpty(link, OP.restoreArm, token);
      for (const [index, offset] of pages.entries()) {
        signal.throwIfAborted();
        try {
          await expectEmpty(link, OP.restorePage,
            join(token, addressBytes(offset), desired.subarray(offset, offset + PAGE)));
        } catch (error) {
          throw new Error(`Restore stopped at page 0x${offset.toString(16)}. ${error.message}`, { cause: error });
        }
        progress("Writing save", index + 1, pages.length, "pages");
      }
      await expectEmpty(link, OP.restoreEnd);
      complete = true;
    } finally {
      if (!complete) {
        try { await expectEmpty(link, OP.restoreEnd); } catch {}
      }
    }
  }
  await verifyProfile(link, header, save);
  const actual = await readSave(link, save, (done, total) => progress("Verifying save", done, total, "Bytes"), signal);
  if (!equal(desired, actual)) {
    const offset = desired.findIndex((byte, i) => byte !== actual[i]);
    throw new Error(`Full save readback differs at 0x${offset.toString(16)}`);
  }
  return { pages: pages.length, hash: await sha256(actual) };
}
