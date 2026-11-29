import { OP, SerialLink, crc32, equal } from "./protocol.mjs";
import { DS_BIOS_CRC32, DSI_BIOS_CRC32, KEY_BYTES, PICO_KEY, backupSave, canCompareSaveCapacity, canRestore, detectSave, dumpRom, readVerifiedSave,
  extractDsiKey, extractKey, forgetPicoKey, hexCRC32, identify, md5, picoKeyStatus, probeSave, readBanner,
  readExtendedHeader, readHeader, resolveSaveGeometry, restoreSave, storePicoKey } from "./cartridge.mjs";

const $ = id => document.getElementById(id);
const set = (id, value) => { $(id).textContent = value; };
const STORAGE_KEY = "pico-ds-dumper.key1.v1";
const DSI_STORAGE_KEY = "pico-ds-dumper.dsi-key1.v1";
const THEME_STORAGE_KEY = "pico-ds-dumper.theme";
const filePickerAvailable = typeof showSaveFilePicker === "function";
const downloadAvailable = "download" in HTMLAnchorElement.prototype && typeof URL.createObjectURL === "function";
const localFileStorage = typeof navigator.storage?.getDirectory === "function" &&
  typeof globalThis.FileSystemFileHandle?.prototype.createWritable === "function";
const romExportAvailable = filePickerAvailable || (downloadAvailable && localFileStorage);
const backupStorageAvailable = filePickerAvailable || localFileStorage;
const saveExportAvailable = filePickerAvailable || downloadAvailable;
const ROM_EXPORTS = {
  full: { mode: "nominal", format: "emulator", extension: ".nds" },
  trimmed: { mode: "trimmed", format: "emulator", extension: ".trim.nds" },
  encrypted: { mode: "nominal", format: "raw", extension: ".nds.enc" },
};
const serialAvailable = "serial" in navigator;
const number = new Intl.NumberFormat("en-US");
const hexWord = n => n.toString(16).padStart(4, "0").toUpperCase();
const mib = n => n ? `${number.format(Number((n / 1048576).toFixed(2)))} MiB` : "–";

const themeSwitch = $("theme-switch");
let savedTheme;
try { savedTheme = localStorage.getItem(THEME_STORAGE_KEY); } catch {}
const selectedTheme = [...themeSwitch.querySelectorAll("input")].find(input => input.value === savedTheme);
if (selectedTheme) {
  selectedTheme.checked = true;
  document.documentElement.dataset.theme = selectedTheme.value;
}
themeSwitch.addEventListener("change", event => {
  const theme = event.target.value;
  document.documentElement.dataset.theme = theme;
  drawScreenGrid();
  try { localStorage.setItem(THEME_STORAGE_KEY, theme); } catch {}
});

const screenGrid = $("screen-grid");
const gridContext = screenGrid.getContext("2d");

function drawScreenGrid() {
  if (!gridContext) return;
  const { width, height } = screenGrid;
  const scale = window.devicePixelRatio || 1;
  const gridStep = Math.max(1, Math.round(18 * scale));
  const scanlineStep = Math.max(1, Math.round(3 * scale));
  const lineWidth = Math.max(1, Math.round(scale));

  gridContext.clearRect(0, 0, width, height);
  gridContext.fillStyle = getComputedStyle(screenGrid).color;
  gridContext.globalAlpha = 0.62;
  for (let y = 0; y < height; y += scanlineStep) gridContext.fillRect(0, y, width, lineWidth);
  gridContext.globalAlpha = 1;
  for (let x = 0; x < width; x += gridStep) gridContext.fillRect(x, 0, lineWidth, height);
  for (let y = 0; y < height; y += gridStep) gridContext.fillRect(0, y, width, lineWidth);
}

function resizeScreenGrid() {
  const { left, top, right, bottom } = screenGrid.getBoundingClientRect();
  const scale = window.devicePixelRatio || 1;
  // Snap both edges so half-pixel centering does not stretch the bitmap.
  const width = Math.round(right * scale) - Math.round(left * scale);
  const height = Math.round(bottom * scale) - Math.round(top * scale);
  if (screenGrid.width !== width) screenGrid.width = width;
  if (screenGrid.height !== height) screenGrid.height = height;
  drawScreenGrid();
}

function watchScreenResolution() {
  matchMedia(`(resolution: ${window.devicePixelRatio}dppx)`).addEventListener("change", () => {
    resizeScreenGrid();
    watchScreenResolution();
  }, { once: true });
}

new ResizeObserver(resizeScreenGrid).observe(screenGrid);
window.addEventListener("resize", resizeScreenGrid);
watchScreenResolution();

matchMedia("(prefers-color-scheme: dark)").addEventListener("change", drawScreenGrid);

let link, firmware, header, save, icon, iconNote, probeNote;
let key, dsiKey;
let active;
let lastProgress = { label: "", time: 0 };

function activity(message, detail = "", error = false, retainProgress = false) {
  set("activity", message);
  const setupStatus = $("setup-status");
  setupStatus.textContent = message;
  setupStatus.dataset.error = error;
  setupStatus.hidden = !$("activity-panel").hidden;
  set("detail", detail);
  $("detail").hidden = !detail;
  $("activity-panel").dataset.error = error;
  if (!retainProgress) $("progress").hidden = true;
}

function setupActivity(message) {
  const connected = Boolean(link && firmware);
  let next = "";
  if (!connected) next = "Connect your Pico to check its BIOS keys.";
  else if (!key) next = "Choose your DS BIOS file to continue.";
  activity(next ? message + " " + next : message);
}

function progress(label, done, total, unit = "Bytes", started = null) {
  const time = performance.now();
  if (label === lastProgress.label && done && done < total && time - lastProgress.time < 150) return;
  lastProgress = { label, time };
  const percent = 100 * done / total;
  const details = [unit === null ? `${Math.floor(percent)}%` : `${number.format(done)} / ${number.format(total)} ${unit}`];
  if (started !== null && done) {
    const rate = done / Math.max((time - started) / 1000, .001);
    const seconds = Math.ceil((total - done) / rate);
    details.push(`${number.format(Math.round(rate / 1024))} KiB/s`);
    if (seconds) details.push(`${seconds} s remaining`);
  }
  activity(label, details.join(" · "), false, true);
  $("progress").value = percent;
  $("progress").hidden = false;
}

function supportsSaveVerification() {
  return firmware?.save_write && firmware.capabilities.includes("save_restore") &&
    firmware.firmware.localeCompare("0.10.5", "en", { numeric: true }) >= 0;
}

function canCheckSaveSize() {
  return (save?.canResolve || save?.capacityVerified) && supportsSaveVerification();
}

function render() {
  const connected = Boolean(link && firmware);
  const features = firmware?.capabilities || [];
  const ready = connected && Boolean(key);
  $("cartridge-panel").hidden = $("cartridge-actions").hidden = $("activity-panel").hidden = !ready;
  $("setup-status").hidden = ready || !$("setup-status").textContent;
  $("connection-status").dataset.connected = connected;
  set("connection-status", connected ? "USB connected" : "USB disconnected");
  $("bios-panel").hidden = !connected;
  $("connect").hidden = connected;
  $("disconnect").hidden = !connected;
  $("connect").disabled = Boolean(active) || !serialAvailable;
  $("disconnect").disabled = Boolean(active);
  $("refresh").disabled = !ready || Boolean(active);
  $("import-ds-bios").disabled = $("import-dsi-bios").disabled = Boolean(active);
  $("forget-ds-bios").disabled = $("forget-dsi-bios").disabled = Boolean(active);
  $("cancel").hidden = !active?.cancellable;
  $("cancel").disabled = Boolean(active?.controller.signal.aborted);
  $("firmware").hidden = !connected;
  set("firmware", connected ? `Pico 2 W · Firmware ${firmware.firmware}` : "No Pico connected");
  set("ds-bios-status", biosStatus(0, key, "Required to use the cartridge tools."));
  set("dsi-bios-status", biosStatus(1, dsiKey, "Also required when dumping DSi-enhanced ROMs."));
  $("import-ds-bios").hidden = Boolean(key);
  $("import-dsi-bios").hidden = Boolean(dsiKey);
  $("forget-ds-bios").hidden = !key;
  $("forget-dsi-bios").hidden = !dsiKey;
  set("cartridge-title", header?.title || "No cartridge read");
  set("banner-title", icon?.title || iconNote || "");
  $("icon").hidden = !icon;
  $("icon-placeholder").hidden = Boolean(icon);
  if (icon) $("icon").getContext("2d").putImageData(new ImageData(icon.pixels, 32, 32), 0, 0);
  set("game-code", header?.code || "–");
  set("revision", header?.revision ?? "–");
  set("capacity", mib(header?.nominal));
  set("used-size", mib(header?.used));
  set("header-crc", header ? hexWord(header.headerCRC) : "–");
  set("logo-crc", header ? hexWord(header.logoCRC) : "–");
  const expandedSaves = features.includes("save_profiles");
  // Firmware 0.10.4 added IR flash, EEPROM and FRAM writes to the existing restore protocol.
  const extendedRestore = firmware?.firmware?.localeCompare("0.10.4", "en", { numeric: true }) >= 0;
  const readyToRestore = canRestore(header, save, extendedRestore) &&
    (!save?.restoreFirmware || firmware.firmware.localeCompare(save.restoreFirmware, "en", { numeric: true }) >= 0);
  const restoreUpdate = canRestore(header, save) && !readyToRestore ?
    ` · Update to Pico firmware ${save.restoreFirmware ?? "0.10.4"} or later to restore this save.` : "";
  const canResolveSize = canCheckSaveSize();
  const diagnosticBackupAvailable = saveExportAvailable && canResolveSize;
  const canPrepareRestore = canResolveSize && [0, 2, 3].includes(header?.unit);
  const saveSizeHint = diagnosticBackupAvailable ? (backupStorageAvailable ?
    "Save size will be detected during backup or restore." :
    "Save size will be detected during restore. A read-only diagnostic backup is available.") : "";
  const saveCode = header?.code.slice(0, 3);
  const specializedSave = saveCode === "UZP" ? "Bluetooth save access requires Pico firmware 0.10.7 and the cartridge IRQ connected to GP12." :
    ["UOR", "UXB", "USK", "UGD"].includes(saveCode) ? "NAND cartridge save access is not supported yet." : "";
  const nandBiosRequired = save?.nand && header?.unit !== 0 && !dsiKey;
  const chipId = save?.id ? ` · ID ${save.id.toUpperCase()}` : "";
  const restoreHint = save?.readOnly && !canPrepareRestore ? " · Backup only." : "";
  const capacity = save?.size < 1024 ? `${number.format(save.size)} bytes` : `${number.format(save?.size / 1024)} KiB`;
  set("save-status", save?.profile ? (save.experimental ?
    `${save.label} · ${saveSizeHint || "Experimental backup only. Capacity is unverified."}${chipId}` :
    `${save.chip} · ${capacity}${chipId}${restoreUpdate}${restoreHint}${nandBiosRequired ? " · Choose a DSi ARM7 BIOS to back up this save." : ""}`) : probeNote || specializedSave || saveSizeHint || (save ?
      `${save.canSelect ? "Save size could not be verified." : "Save chip not identified."}${chipId}` :
      "Checking the save chip."));
  let romRequirement = "";
  if (!header) romRequirement = "Read a cartridge to dump its ROM.";
  else if (!features.includes("rom_dump")) romRequirement = "This firmware does not support ROM dumping.";
  else if (header.unit === 2 || header.unit === 3) {
    if (!features.includes("rom_dsi")) romRequirement = "Update the Pico firmware to dump DSi-enhanced cartridges.";
    else if (header.unit === 3 && firmware.firmware.localeCompare("0.10.6", "en", { numeric: true }) < 0) romRequirement = "Update the Pico firmware to dump DSi-exclusive cartridges.";
    else if (!header.dsi) romRequirement = "Could not verify the DSi ROM size. Read the cartridge again.";
    else if (!dsiKey) romRequirement = "Game requires DSi ARM7 BIOS to enable ROM export.";
  } else if (header.unit !== 0) romRequirement = "This firmware does not support this cartridge’s ROM mode.";
  $("dump-rom").disabled = !ready || !romExportAvailable || Boolean(romRequirement) || Boolean(active);
  $("backup-save").disabled = !ready || !saveExportAvailable || !(save?.profile || diagnosticBackupAvailable || canCompareSaveCapacity(save, firmware)) || nandBiosRequired || Boolean(active);
  $("restore-pick").disabled = !ready || !features.includes("save_restore") ||
    !firmware?.save_write || nandBiosRequired ||
    !(readyToRestore || canPrepareRestore) ||
    (!expandedSaves && !(header.code === "ASFP" && header.revision === 0 && save.id === "621600")) || Boolean(active);
  const romExport = $("rom-export");
  romExport.disabled = Boolean(active);
  const { mode } = ROM_EXPORTS[romExport.value];
  const totalHint = mib(mode === "trimmed" ? header?.used : header?.nominal) + " total.";
  set("rom-hint", romRequirement || (filePickerAvailable ? totalHint : romExportAvailable ?
    totalHint + " Select Save file after the ROM is read." : "ROM export requires desktop Chrome in this browser."));
}

async function run(work, { cancellable = false } = {}) {
  if (active) return;
  clearExportDownload();
  const operation = { controller: new AbortController(), cancellable };
  active = operation;
  render();
  try {
    await work(operation.controller.signal);
  } catch (error) {
    if (error.name === "AbortError") activity("Operation canceled.");
    else activity(error.message || String(error), "", true);
  } finally {
    active = null;
    render();
  }
}

function clearCartridge() {
  header = save = icon = null;
  iconNote = probeNote = "";
}

function readStoredKey(storageKey) {
  try {
    const stored = JSON.parse(localStorage.getItem(storageKey));
    if (!stored || typeof stored.data !== "string" || stored.data.length !== Math.ceil(KEY_BYTES / 3) * 4) return;
    const bytes = Uint8Array.from(atob(stored.data), char => char.charCodeAt(0));
    if (bytes.length === KEY_BYTES && stored.crc === crc32(bytes)) {
      return bytes;
    }
  } catch {}
}

function keepKey(storageKey, bytes) {
  try {
    localStorage.setItem(storageKey, JSON.stringify({ data: btoa(String.fromCharCode(...bytes)), crc: crc32(bytes) }));
  } catch {
    throw new Error("Chrome could not save the decryption key. Allow site data storage and import the BIOS again.");
  }
}

function biosStatus(slot, current, missing) {
  const name = slot === 0 ? "DS" : "DSi";
  if (!current) return missing;
  if (current === PICO_KEY) return `${name} key saved on the Pico.`;
  return `${name} key saved in this browser.`;
}

function setBiosKey(slot, value) {
  const previous = slot === 0 ? key : dsiKey;
  if (previous instanceof Uint8Array) previous.fill(0);
  if (slot === 0) key = value;
  else dsiKey = value;
}

function clearPicoKeys() {
  if (key === PICO_KEY) setBiosKey(0, null);
  if (dsiKey === PICO_KEY) setBiosKey(1, null);
}

async function synchronizeBiosKeys(candidate, info) {
  const keys = [key, dsiKey];
  const storageKeys = [STORAGE_KEY, DSI_STORAGE_KEY];
  let mask = await picoKeyStatus(candidate);
  info.keyStorage = mask !== null;
  if (info.keyStorage) {
    for (const [slot, bytes] of keys.entries()) {
      if (bytes instanceof Uint8Array && !(mask & (1 << slot))) {
        await storePicoKey(candidate, slot, bytes);
        mask |= 1 << slot;
      }
    }
    for (const [slot, storageKey] of storageKeys.entries()) {
      if (mask & (1 << slot)) {
        try { localStorage.removeItem(storageKey); } catch {}
      }
      setBiosKey(slot, mask & (1 << slot) ? PICO_KEY : null);
    }
  }
}

async function refreshIcon() {
  icon = null;
  if (!header.bannerOffset) { iconNote = "This cartridge has no banner."; return; }
  if (!firmware.capabilities.includes("read_banner")) {
    iconNote = "Update the Pico firmware to read the game icon.";
    return;
  }
  try {
    icon = await readBanner(link, key, header);
    iconNote = "";
  } catch (error) {
    iconNote = `Game icon unavailable. ${error.message}`;
  }
}

async function refreshCartridge() {
  clearCartridge();
  activity("Reading cartridge…");
  render();
  header = await readHeader(link);
  let dsiHeaderError;
  if ((header.unit === 2 || header.unit === 3) && firmware.capabilities.includes("rom_dsi")) {
    try { header = await readExtendedHeader(link, header); }
    catch (error) { dsiHeaderError = error; }
  }
  render();
  await refreshIcon();
  if (!link || !firmware) throw new Error("Pico disconnected");
  if (firmware.capabilities.includes("save_probe")) {
    try {
      save = await probeSave(link, header);
      if (!save.profile && header.code.startsWith("C2S") &&
          firmware.firmware.localeCompare("0.10.9", "en", { numeric: true }) < 0) {
        probeNote = "Update to Pico firmware 0.10.9 or later to access this cartridge’s save.";
      }
      const ranger2 = ["YP2P", "YP2E", "YP2J"].includes(header.code);
      if (ranger2 && save.canSelect && firmware.capabilities.includes("save_profiles")) {
        save = await probeSave(link, header, 1);
      }
    }
    catch (error) {
      probeNote = header.code.startsWith("UZP") ?
        "The Bluetooth controller did not respond. Check the cartridge IRQ connection to GP12." :
        `Could not identify the save chip. ${error.message}`;
    }
  } else {
    probeNote = "This firmware does not support save chip detection.";
  }
  if (dsiHeaderError) activity(dsiHeaderError.message, "", true);
  else activity("Header and logo CRCs verified.");
}

$("disconnect").addEventListener("click", () => run(async () => {
  const current = link;
  if (!current) return;
  link = firmware = null;
  clearPicoKeys();
  clearCartridge();
  await current.close();
  setupActivity("Pico disconnected.");
}));

$("connect").addEventListener("click", () => run(async () => {
  const port = await navigator.serial.requestPort({ filters: [{ usbVendorId: 0x2e8a, usbProductId: 0x0009 }] });
  const candidate = new SerialLink(port, error => {
    if (link !== candidate) return;
    link = firmware = null;
    clearPicoKeys();
    clearCartridge();
    active?.controller.abort(new Error("Pico disconnected. Check the USB connection."));
    void candidate.close();
    activity(error.message || "Pico disconnected.", "", true);
    render();
  });
  await candidate.open();
  try {
    const info = await identify(candidate);
    await synchronizeBiosKeys(candidate, info);
    firmware = info;
  } catch (error) { await candidate.close(); throw error; }
  link = candidate;
  if (key) await refreshCartridge();
  else setupActivity("Pico connected.");
}));

$("refresh").addEventListener("click", () => run(refreshCartridge));
$("cancel").addEventListener("click", () => {
  active?.controller.abort();
  render();
});
for (const type of ["ds", "dsi"]) {
  const dsi = type === "dsi";
  const slot = Number(dsi);
  const storageKey = dsi ? DSI_STORAGE_KEY : STORAGE_KEY;
  const input = $(`${type}-bios-file`);
  set(`${type}-bios-crc`, hexCRC32(dsi ? DSI_BIOS_CRC32 : DS_BIOS_CRC32));
  $(`import-${type}-bios`).addEventListener("click", () => input.click());
  input.addEventListener("change", () => {
    const file = input.files[0];
    input.value = "";
    if (!file) return;
    void run(async () => {
      const port = link;
      if (!port) return;
      const extract = dsi ? extractDsiKey : extractKey;
      const bios = new Uint8Array(await file.arrayBuffer());
      let bytes;
      let location;
      try {
        if (link !== port) return;
        bytes = extract(bios);
        if (firmware?.keyStorage) {
          await storePicoKey(port, slot, bytes);
          if (link !== port) return;
          setBiosKey(slot, PICO_KEY);
          location = "saved on the Pico";
        } else {
          keepKey(storageKey, bytes);
          setBiosKey(slot, bytes);
          bytes = null;
          location = "saved in this browser";
        }
      } finally {
        bytes?.fill(0);
        bios.fill(0);
      }
      if (key && link && firmware) await refreshCartridge();
      else setupActivity(`${dsi ? "DSi" : "DS"} key ${location}.`);
    });
  });
  $(`forget-${type}-bios`).addEventListener("click", () => run(async () => {
    const current = dsi ? dsiKey : key;
    if (current === PICO_KEY) await forgetPicoKey(link, slot);
    try { localStorage.removeItem(storageKey); } catch {}
    setBiosKey(slot, null);
    if (!dsi) clearCartridge();
    setupActivity(`${dsi ? "DSi" : "DS"} key removed.`);
  }));
}

const filename = value => value.replace(/[^a-zA-Z0-9_ -]/g, "_").trim() || "cartridge";
const basename = target => `${filename(target.title)} (${filename(target.code)})`;

function clearExportDownload() {
  const download = $("export-download");
  const url = download.getAttribute("href");
  download.hidden = true;
  download.removeAttribute("href");
  download.removeAttribute("download");
  if (url) URL.revokeObjectURL(url);
}

function offerDownload(name, file) {
  const download = $("export-download");
  download.href = URL.createObjectURL(file);
  download.download = name;
  download.hidden = false;
}

async function temporaryRomFile() {
  const root = await navigator.storage.getDirectory();
  const directory = await root.getDirectoryHandle("rom-exports", { create: true });
  // Keep recent files available because the browser owns the download after the click.
  const expiredBefore = Date.now() - 24 * 60 * 60 * 1000;
  for await (const [name, handle] of directory.entries()) {
    if (handle.kind !== "file" || !/^rom-[0-9a-f-]{36}\.tmp$/.test(name)) continue;
    try {
      if ((await handle.getFile()).lastModified < expiredBefore) await directory.removeEntry(name);
    } catch (error) {
      if (error.name !== "NotFoundError") throw error;
    }
  }
  const name = `rom-${crypto.randomUUID()}.tmp`;
  const handle = await directory.getFileHandle(name, { create: true });
  return { handle, remove: () => directory.removeEntry(name) };
}

$("rom-export").addEventListener("change", render);
$("dump-rom").addEventListener("click", () => run(async signal => {
  const port = link, target = header;
  const { mode, format, extension } = ROM_EXPORTS[$("rom-export").value];
  const features = firmware.capabilities;
  const batchOpcode = features.includes("lz4") ? OP.romLz4 :
    features.includes("rom_packed") ? OP.romPacked : OP.romBatch;
  // A compound picker filter can make the Windows dialog append the suffix twice.
  const pickerExtension = extension.slice(extension.lastIndexOf("."));
  const name = `${basename(target)}${extension}`;
  let temporary, writer;
  let downloadReady = false;
  try {
    const file = filePickerAvailable ? await showSaveFilePicker({ suggestedName: name,
      types: [{ description: "Nintendo DS ROM", accept: { "application/octet-stream": [pickerExtension] } }] }) :
      (temporary = await temporaryRomFile()).handle;
    signal.throwIfAborted();
    if (!equal(target.bytes, (await readHeader(port)).bytes)) throw new Error("The cartridge changed.");
    writer = await file.createWritable();
    const started = performance.now();
    progress("Reading ROM…", 0, mode === "trimmed" ? target.used : target.nominal, null, started);
    const result = await dumpRom(port, key, target, mode, writer,
      (done, total) => progress("Reading ROM…", done, total, null, started), signal,
      features.includes("rom_batch"), format, dsiKey, batchOpcode);
    await writer.close();
    if (temporary) {
      const completed = await file.getFile();
      signal.throwIfAborted();
      if (completed.size !== result.size) throw new Error("The temporary ROM file has an unexpected size.");
      offerDownload(name, completed);
      downloadReady = true;
      activity(`Ready to save · ${name} · ${number.format(result.size)} Bytes`, `MD5 ${result.hash}`, false, true);
    } else {
      activity(`Saved ${file.name} · ${number.format(result.size)} Bytes`, `MD5 ${result.hash}`, false, true);
    }
  } catch (error) {
    try { await writer?.abort(); } catch {}
    throw error;
  } finally {
    if (temporary && !downloadReady) await temporary.remove().catch(() => {});
  }
}, { cancellable: true }));

async function writeFile(handle, contents) {
  const writer = await handle.createWritable();
  try {
    await writer.write(contents);
    await writer.close();
  } catch (error) {
    try { await writer.abort(); } catch {}
    throw error;
  }
}

async function verifyBackupFile(handle, backup) {
  const actual = new Uint8Array(await (await handle.getFile()).arrayBuffer());
  if (!equal(actual, backup.bytes) || md5(actual) !== backup.hash) {
    throw new Error("Could not verify the saved backup.");
  }
}

const SAVE_FILE_TYPES = [{ description: "Nintendo DS Save", accept: { "application/octet-stream": [".sav"] } }];

async function createLocalBackupFile(target) {
  const name = `${basename(target)}.before-write-${crypto.randomUUID()}.sav`;
  const root = await navigator.storage.getDirectory();
  const directory = await root.getDirectoryHandle("save-backups", { create: true });
  return directory.getFileHandle(name, { create: true });
}

async function persistBackup(file, backup) {
  await writeFile(file, backup.bytes);
  await verifyBackupFile(file, backup);
}

async function backUpSave(signal) {
  const port = link, target = header;
  const checkSize = canCheckSaveSize();
  const name = `${basename(target)}${checkSize && !backupStorageAvailable ? ".diagnostic" : ""}.sav`;
  const file = filePickerAvailable ? await showSaveFilePicker({
    suggestedName: name, types: SAVE_FILE_TYPES,
  }) : null;
  signal.throwIfAborted();
  const profile = checkSize ? await probeSave(port, target, 4) :
    save?.profile ? save : await detectSave(port, target, firmware);
  if (!profile.profile) throw new Error("Save size could not be verified.");
  const started = performance.now();
  const backup = await backupSave(port, target, profile,
    (done, total) => progress("Reading save…", done, total, null, started), signal, { key, dsiKey });
  signal.throwIfAborted();

  let contents = backup.bytes;
  if (checkSize && backupStorageAvailable) {
    const recovery = file ?? await createLocalBackupFile(target);
    await persistBackup(recovery, backup);
    try {
      save = await checkSaveSize(port, target, profile, backup.bytes, signal);
    } catch (error) {
      if (!file && downloadAvailable) offerDownload(`${basename(target)}.diagnostic.sav`, await recovery.getFile());
      throw new Error(`Save size detection stopped. Backup: ${recovery.name}. ${error.message}`, { cause: error });
    }
    contents = backup.bytes.subarray(0, save.size);
  }
  signal.throwIfAborted();
  const hash = contents.length === backup.bytes.length ? backup.hash : md5(contents);
  if (!file) {
    offerDownload(name, new Blob([contents], { type: "application/octet-stream" }));
    activity(`Ready to save · ${name}`, `MD5 ${hash}`, false, true);
    return;
  }
  if (!checkSize || contents.length !== backup.bytes.length) {
    await persistBackup(file, { bytes: contents, hash });
  }
  activity(`Saved ${file.name} and verified it byte for byte.`, `MD5 ${hash}`, false, true);
}

$("backup-save").addEventListener("click", () => run(backUpSave, { cancellable: true }));

async function checkSaveSize(port, target, profile, snapshot, signal) {
  signal.throwIfAborted();
  activity("Checking save size…", "Keep the Pico connected.");
  const fourByteTest = firmware.firmware.localeCompare("0.11.6", "en", { numeric: true }) >= 0;
  return resolveSaveGeometry(port, target, profile, snapshot, signal, fourByteTest);
}

function confirmRestore(signal) {
  signal.throwIfAborted();
  const dialog = $("restore-dialog");
  const events = new AbortController();
  const options = { signal: events.signal };
  dialog.returnValue = "";
  dialog.showModal();

  return new Promise((resolve, reject) => {
    dialog.addEventListener("close", () => {
      events.abort();
      resolve(dialog.returnValue === "write");
    }, options);
    signal.addEventListener("abort", () => {
      events.abort();
      dialog.close();
      reject(signal.reason);
    }, options);
  });
}

$("restore-pick").addEventListener("click", () => $("restore-file").click());
$("restore-file").addEventListener("change", event => {
  const file = event.target.files[0];
  event.target.value = "";
  if (!file) return;
  void run(async signal => {
    const port = link, target = header;
    const checkSize = canCheckSaveSize();
    if (checkSize) {
      if (file.size < 8192 || file.size > 65536 || file.size % 8192) {
        throw new Error("This save must be 8–64 KiB in 8 KiB steps.");
      }
    } else if (!canRestore(target, save)) {
      throw new Error("Restore is unavailable for this save profile.");
    } else if (file.size !== save.size) {
      throw new Error(`The .sav file must be exactly ${number.format(save.size)} bytes.`);
    }
    const desired = new Uint8Array(await file.arrayBuffer());
    if (!await confirmRestore(signal)) { activity("Restore canceled."); return; }
    try {
      let profile = save;
      let original;
      if (checkSize) {
        const diagnostic = await probeSave(port, target, 4);
        const snapshot = await readVerifiedSave(port, target, diagnostic,
          (done, total) => progress("Reading save for size detection…", done, total), signal);
        profile = await checkSaveSize(port, target, diagnostic, snapshot, signal);
        save = profile;
        original = snapshot.subarray(0, profile.size);
      }
      if (desired.length !== profile.size) {
        throw new Error(`The .sav file must be exactly ${number.format(profile.size)} bytes.`);
      }
      signal.throwIfAborted();
      const result = await restoreSave(port, target, profile, desired,
        (label, done, total, unit) => progress(label, done, total, unit), signal, { key, dsiKey }, original);
      activity(`Save verified · ${number.format(result.pages)} pages changed`,
        `MD5 ${result.hash}`, false, true);
    } catch (error) {
      if (error.name === "AbortError") {
        activity("Restore canceled.");
        return;
      }
      throw new Error(`Restore stopped. ${error.message}`, { cause: error });
    }
  }, { cancellable: true });
});

window.addEventListener("beforeunload", event => {
  if (active?.cancellable) event.preventDefault();
});
if (!serialAvailable || !romExportAvailable) {
  let message;
  if (!window.isSecureContext) {
    message = "Open the HTTPS version of Pico DS Dumper in desktop Chrome to connect and save files.";
  } else if (!serialAvailable && !romExportAvailable) {
    message = "This browser doesn’t support the Web Serial API or ROM export. Use desktop Chrome.";
  } else if (!serialAvailable) {
    message = "This browser doesn’t support the Web Serial API. Use desktop Chrome.";
  } else {
    message = "This browser can’t export ROM dumps. Use desktop Chrome for ROM export.";
  }
  set("support", message);
  $("support").hidden = false;
}
key = readStoredKey(STORAGE_KEY);
dsiKey = readStoredKey(DSI_STORAGE_KEY);
render();
