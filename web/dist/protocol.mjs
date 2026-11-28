const MAGIC = Uint8Array.of(0x4e, 0x44, 0x53, 0x43);
const HEADER = 10;
const MAX_PAYLOAD = 517;
export const BLOCK = 512;
export const ROM_BATCH_BYTES = 32768;
export const ROM_REQUEST_WINDOW = 16;

export const OP = Object.freeze({
  info: 1, status: 2, header: 3, chipId: 4,
  romBegin: 5, romRead: 6, romEnd: 7, saveProbe: 8, saveRead: 9,
  restoreChallenge: 10, restoreArm: 11, restorePage: 12, restoreEnd: 13,
  banner: 14, romBatch: 15, extendedHeader: 16, romPacked: 17, romLz4: 18, restoreResolve: 19, nandRead: 20,
  keyStatus: 21, keyWrite: 22, keyCommit: 23, keyForget: 24,
});

const STATUS = [
  "", "This firmware does not support the command.", "Invalid request.",
  "Cartridge bus or write access is locked.", "Cartridge transfer failed.",
  "Unsupported cartridge profile.", "KEY1 chip ID mismatch.",
  "Secure area CRC mismatch.", "KEY2 chip ID mismatch.",
  "Unexpected flash status, write protection, or a timeout waiting for the chip.",
  "Page readback mismatch.",
  "The required BIOS key is missing from the Pico.",
  "The Pico could not verify its BIOS key flash storage.",
];

export class DeviceError extends Error {
  constructor(status) {
    super(STATUS[status] || `Firmware error ${status}`);
    this.status = status;
  }
}

export class ResponseTimeout extends Error {}

const crcTable = Uint32Array.from({ length: 256 }, (_, value) => {
  for (let bit = 0; bit < 8; bit++) value = (value >>> 1) ^ ((value & 1) ? 0xedb88320 : 0);
  return value;
});

export function crc32(bytes) {
  let crc = 0xffffffff;
  for (const byte of bytes) crc = (crc >>> 8) ^ crcTable[(crc ^ byte) & 255];
  return (crc ^ 0xffffffff) >>> 0;
}

export function join(...arrays) {
  const result = new Uint8Array(arrays.reduce((size, array) => size + array.length, 0));
  let offset = 0;
  for (const array of arrays) {
    result.set(array, offset);
    offset += array.length;
  }
  return result;
}

export function equal(a, b) {
  return a.length === b.length && a.every((byte, i) => byte === b[i]);
}

export function hex(bytes) {
  return [...bytes].map(byte => byte.toString(16).padStart(2, "0")).join("");
}

export const viewOf = bytes => new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);

function payloadLimit(opcode) {
  return opcode === (OP.romBatch | 0x80) || opcode === (OP.romPacked | 0x80) || opcode === (OP.romLz4 | 0x80)
    ? ROM_BATCH_BYTES + 5 : MAX_PAYLOAD;
}

export function makeFrame(opcode, id, payload = new Uint8Array()) {
  if (payload.length > payloadLimit(opcode)) throw new Error("USB payload is too large.");
  const frame = new Uint8Array(HEADER + payload.length + 4);
  const view = viewOf(frame);
  frame.set(MAGIC);
  frame[4] = 1;
  frame[5] = opcode;
  view.setUint16(6, id, true);
  view.setUint16(8, payload.length, true);
  frame.set(payload, HEADER);
  view.setUint32(frame.length - 4, crc32(frame.subarray(0, -4)), true);
  return frame;
}

export class Decoder {
  buffer = new Uint8Array(HEADER + ROM_BATCH_BYTES + 5 + 4);
  used = 0;

  push(bytes, receive) {
    let offset = 0;
    while (offset < bytes.length) {
      const count = Math.min(this.buffer.length - this.used, bytes.length - offset);
      this.buffer.set(bytes.subarray(offset, offset + count), this.used);
      this.used += count;
      offset += count;
      this.drain(receive);
    }
  }

  drain(receive) {
    let start = 0;
    while (this.used - start >= MAGIC.length) {
      if (!MAGIC.every((byte, index) => this.buffer[start + index] === byte)) {
        start++;
        continue;
      }
      const frame = this.buffer.subarray(start, this.used);
      if (frame.length < HEADER) break;
      const view = viewOf(frame);
      const size = view.getUint16(8, true);
      if (frame[4] !== 1 || size > payloadLimit(frame[5])) {
        start++;
        continue;
      }
      const end = HEADER + size;
      if (frame.length < end + 4) break;
      if (view.getUint32(end, true) !== crc32(frame.subarray(0, end))) {
        start++;
        continue;
      }
      receive(frame[5], view.getUint16(6, true), frame.slice(HEADER, end));
      start += end + 4;
    }
    if (start && start < this.used) this.buffer.copyWithin(0, start, this.used);
    this.used -= start;
  }
}

export class SerialLink {
  constructor(port, onLost) {
    this.port = port;
    this.onLost = onLost;
    this.decoder = new Decoder();
    this.requestId = 0;
  }

  async open() {
    await this.port.open({ baudRate: 115200, bufferSize: 65536 });
    try {
      await this.port.setSignals({ dataTerminalReady: true });
      this.reader = this.port.readable.getReader();
      this.writer = this.port.writable.getWriter();
      this.readLoop = this.pump();
    } catch (error) {
      await this.close();
      throw error;
    }
  }

  async pump() {
    try {
      while (true) {
        const { value, done } = await this.reader.read();
        if (done) break;
        this.decoder.push(value, (opcode, id, payload) => {
          const pending = this.pending;
          const index = pending?.ids.get(id);
          if (index === undefined) return;
          if (index !== pending.replies.length || opcode !== (pending.opcode | 0x80) || !payload.length ||
              (payload[0] && payload.length !== 1)) {
            pending.finish(new Error("Invalid response from the Pico."));
          } else if (payload[0]) {
            pending.finish(new DeviceError(payload[0]));
          } else {
            pending.replies.push(payload.subarray(1));
            if (pending.replies.length === pending.ids.size) pending.finish();
          }
        });
      }
    } catch (error) {
      if (!this.closing) this.disconnectError = error;
    } finally {
      this.reader.releaseLock();
      this.reader = null;
      if (!this.closing) {
        this.disconnectError ||= new Error("USB disconnected.");
        this.pending?.finish(this.disconnectError);
        this.onLost(this.disconnectError);
      }
    }
  }

  request(opcode, payload, timeout = 2000) {
    return this.requestMany(opcode, [payload], timeout).then(([reply]) => reply);
  }

  requestMany(opcode, payloads, timeout = 2000) {
    if (!this.writer || this.closing || this.disconnectError) {
      return Promise.reject(this.disconnectError || new Error("Pico disconnected."));
    }
    if (this.pending) return Promise.reject(new Error("USB connection is busy."));
    if (!payloads.length || payloads.length > ROM_REQUEST_WINDOW) {
      return Promise.reject(new Error("Invalid USB request count."));
    }
    const ids = new Map();
    const frames = payloads.map((payload, index) => {
      this.requestId = this.requestId % 65535 + 1;
      ids.set(this.requestId, index);
      return makeFrame(opcode, this.requestId, payload);
    });
    return new Promise((resolve, reject) => {
      const replies = [];
      const finish = error => {
        if (this.pending !== transaction) return;
        clearTimeout(timer);
        this.pending = null;
        if (error) reject(error);
        else resolve(replies);
      };
      const transaction = { opcode, ids, replies, finish };
      const timer = setTimeout(() => finish(new ResponseTimeout("The Pico did not respond in time.")), timeout);
      this.pending = transaction;
      this.writer.write(frames.length === 1 ? frames[0] : join(...frames)).catch(finish);
    });
  }

  async close() {
    if (this.closing) return;
    this.closing = true;
    this.pending?.finish(new Error("USB connection closed."));
    try { await this.reader?.cancel(); } catch {}
    await this.readLoop;
    this.writer?.releaseLock();
    this.writer = null;
    try { await this.port.close(); } catch {}
  }
}

export function addressBytes(offset) {
  const bytes = new Uint8Array(4);
  viewOf(bytes).setUint32(0, offset, true);
  return bytes;
}

export async function readBlock(link, opcode, offset, options = new Uint8Array(), length = BLOCK) {
  const address = addressBytes(offset);
  for (let attempt = 0; attempt < 3; attempt++) {
    let reply;
    try {
      reply = await link.request(opcode, join(address, options));
    } catch (error) {
      if (error instanceof ResponseTimeout && attempt < 2) continue;
      throw error;
    }
    return checkedBlock(reply, address, length, opcode);
  }
}

function unpackSectors(body, length) {
  const sectors = length / BLOCK;
  const mapSize = Math.ceil(sectors / 8);
  if (body.length <= mapSize || body.length >= length ||
      (sectors % 8 && body[mapSize - 1] >>> (sectors % 8))) return null;

  const data = new Uint8Array(length);
  let cursor = mapSize;
  for (let sector = 0; sector < sectors; sector++) {
    const offset = sector * BLOCK;
    if (body[sector >>> 3] & (1 << (sector % 8))) {
      if (cursor >= body.length) return null;
      data.fill(body[cursor++], offset, offset + BLOCK);
    } else {
      if (cursor + BLOCK > body.length) return null;
      data.set(body.subarray(cursor, cursor + BLOCK), offset);
      cursor += BLOCK;
    }
  }
  return cursor === body.length ? data : null;
}

function unpackLz4(body, length) {
  const out = new Uint8Array(length);
  let input = 0, output = 0;

  function readLength(size) {
    if (size < 15) return size;
    while (input < body.length) {
      const extra = body[input++];
      size += extra;
      if (extra !== 255) return size;
    }
    return -1;
  }

  while (input < body.length) {
    const token = body[input++];
    const literals = readLength(token >>> 4);
    if (literals < 0 || literals > body.length - input || literals > length - output) return null;
    out.set(body.subarray(input, input + literals), output);
    output += literals;
    input += literals;
    if (input === body.length) return output === length ? out : null;
    if (input + 2 > body.length) return null;

    const offset = body[input] | (body[input + 1] << 8);
    input += 2;
    const size = readLength(token & 15);
    if (!offset || offset > output || size < 0 || size + 4 > length - output) return null;
    const end = output + size + 4;
    if (size + 4 <= offset) {
      out.copyWithin(output, output - offset, end - offset);
      output = end;
    } else {
      while (output < end) {
        out[output] = out[output - offset];
        output++;
      }
    }
  }
  return null;
}

export function checkedBlock(reply, address, length, opcode) {
  if (equal(reply.subarray(0, 4), address)) {
    const body = reply.subarray(4);
    if (body.length === length) return body;
    if (length > 0 && length <= ROM_BATCH_BYTES && length % BLOCK === 0 && body.length < length) {
      let data;
      if (opcode === OP.romPacked) {
        data = unpackSectors(body, length);
      } else if (opcode === OP.romLz4) {
        if (body[0] === 0) data = unpackSectors(body.subarray(1), length);
        if (body[0] === 1) data = unpackLz4(body.subarray(1), length);
      }
      if (data) return data;
    }
  }
  const offset = viewOf(address).getUint32(0, true);
  throw new Error(`Invalid block at 0x${offset.toString(16)}`);
}

export async function expectEmpty(link, opcode, payload) {
  if ((await link.request(opcode, payload)).length) throw new Error("Unexpected response data.");
}
