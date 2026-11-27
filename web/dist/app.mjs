import { OP, SerialLink, crc32, equal } from "./protocol.mjs";
import { DS_BIOS_CRC32, DSI_BIOS_CRC32, KEY_BYTES, SAVE_PROFILES, backupSave, canRestore, changedPages, dumpRom,
  extractDsiKey, extractKey, hexCRC32, identify, probeSave, readBanner, readExtendedHeader, readHeader, restoreSave, sha256 } from "./cartridge.mjs";

const $ = id => document.getElementById(id);
const set = (id, value) => { $(id).textContent = value; };
const STORAGE_KEY = "pico-ds-dumper.key1.v1";
const DSI_STORAGE_KEY = "pico-ds-dumper.dsi-key1.v1";
const filePickerAvailable = typeof showSaveFilePicker === "function";
const directoryPickerAvailable = typeof showDirectoryPicker === "function";
const ROM_EXPORTS = {
  full: { mode: "nominal", format: "emulator", extension: ".nds" },
  trimmed: { mode: "trimmed", format: "emulator", extension: ".trim.nds" },
  encrypted: { mode: "nominal", format: "raw", extension: ".nds.enc" },
};
const serialAvailable = "serial" in navigator;
const number = new Intl.NumberFormat("en-US");
const hexWord = n => n.toString(16).padStart(4, "0").toUpperCase();
const mib = n => n ? `${number.format(Number((n / 1048576).toFixed(2)))} MiB` : "–";

let link, firmware, header, save, icon, iconNote, probeNote;
let key, dsiKey;
const saveProfileSelect = $("save-profile");
for (const [number, profile] of Object.entries(SAVE_PROFILES)) {
  if (Number(number) !== 2) saveProfileSelect.add(new Option(profile.label, number));
}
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
  $("activity").closest(".panel").dataset.error = error;
  if (!retainProgress) $("progress").hidden = true;
}

function setupActivity(message) {
  const connected = Boolean(link && firmware);
  let next = "";
  if (!connected && !key) next = "Choose your DS BIOS file to continue and connect your Pico.";
  else if (!connected) next = "Connect your Pico to continue.";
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

function render() {
  const connected = Boolean(link && firmware);
  const features = firmware?.capabilities || [];
  const ready = connected && Boolean(key);
  set("page-title", ready ? "Cartridge" : "Setup");
  $("cartridge-panel").hidden = $("cartridge-actions").hidden = $("activity-panel").hidden = !ready;
  $("setup-status").hidden = ready || !$("setup-status").textContent;
  $("connection-status").dataset.connected = connected;
  set("connection-status", connected ? "USB connected" : "USB disconnected");
  set("connect", connected ? "Disconnect Pico" : "Connect Pico");
  $("connect").disabled = Boolean(active) || !serialAvailable;
  $("refresh").disabled = !ready || Boolean(active);
  $("import-ds-bios").disabled = $("import-dsi-bios").disabled = Boolean(active);
  $("forget-ds-bios").disabled = $("forget-dsi-bios").disabled = Boolean(active);
  $("cancel").hidden = !active?.cancellable;
  $("cancel").disabled = Boolean(active?.controller.signal.aborted);
  set("firmware", connected ? `Pico 2 W · Firmware ${firmware.firmware}` : "No Pico connected");
  set("ds-bios-status", key ? "DS key saved in this browser." : "Required to use the cartridge tools.");
  set("dsi-bios-status", dsiKey ? "DSi key saved in this browser." : "Also required when dumping DSi-enhanced ROMs.");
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
  $("save-profile-controls").hidden = !expandedSaves || !save?.canSelect;
  saveProfileSelect.disabled = Boolean(active);
  const chipId = save?.id ? ` · ID ${save.id.toUpperCase()}` : "";
  const capacity = save?.size < 1024 ? `${number.format(save.size)} bytes` : `${number.format(save?.size / 1024)} KiB`;
  set("save-status", save?.profile ? (save.experimental ?
    `${save.label} · Experimental backup only. Capacity is unverified.${chipId}` :
    `${save.chip} · ${capacity}${chipId}`) : probeNote || (save ?
      `${save.canSelect ? "Capacity could not be identified. Select a profile for a read-only test." : "Save chip not identified."}${chipId}` :
      "Checking the save chip."));
  let romRequirement = "";
  if (!header) romRequirement = "Read a cartridge to dump its ROM.";
  else if (!features.includes("rom_dump")) romRequirement = "This firmware does not support ROM dumping.";
  else if (header.unit === 2) {
    if (!features.includes("rom_dsi")) romRequirement = "Update the Pico firmware to dump DSi-enhanced cartridges.";
    else if (!header.dsi) romRequirement = "Could not verify the DSi ROM size. Read the cartridge again.";
    else if (!dsiKey) romRequirement = "Use “Choose DSi BIOS file” to enable ROM export for this cartridge.";
  } else if (header.unit !== 0) romRequirement = "This firmware does not support this cartridge’s ROM mode.";
  $("dump-rom").disabled = !ready || !filePickerAvailable || Boolean(romRequirement) || Boolean(active);
  $("backup-save").disabled = !ready || !filePickerAvailable || !save?.profile || Boolean(active);
  $("restore-pick").disabled = !ready || !directoryPickerAvailable || !features.includes("save_restore") ||
    !firmware?.save_write || !canRestore(header, save) ||
    (!expandedSaves && !(header.code === "ASFP" && header.revision === 0 && save.id === "621600")) || Boolean(active);
  const romExport = $("rom-export");
  romExport.disabled = Boolean(active);
  const { mode } = ROM_EXPORTS[romExport.value];
  set("rom-hint", romRequirement || mib(mode === "trimmed" ? header?.used : header?.nominal) + " total.");
}

async function run(work, { cancellable = false } = {}) {
  if (active) return;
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
  saveProfileSelect.value = "0";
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
    bytes.fill(0);
    throw new Error("Chrome could not save the decryption key. Allow site data storage and import the BIOS again.");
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
  if (header.unit === 2 && firmware.capabilities.includes("rom_dsi")) {
    try { header = await readExtendedHeader(link, header); }
    catch (error) { dsiHeaderError = error; }
  }
  render();
  await refreshIcon();
  if (!link || !firmware) throw new Error("Pico disconnected");
  if (firmware.capabilities.includes("save_probe")) {
    try {
      save = await probeSave(link, header);
      const ranger2 = ["YP2P", "YP2E", "YP2J"].includes(header.code);
      if (ranger2 && save.canSelect && firmware.capabilities.includes("save_profiles")) {
        save = await probeSave(link, header, 1);
        saveProfileSelect.value = "1";
      }
    }
    catch (error) { probeNote = `Could not identify the save chip. ${error.message}`; }
  } else {
    probeNote = "This firmware does not support save chip detection.";
  }
  if (dsiHeaderError) activity(dsiHeaderError.message, "", true);
  else activity("Header and logo CRCs verified.");
}

$("connect").addEventListener("click", () => run(async () => {
  if (link) {
    const current = link;
    link = firmware = null;
    clearCartridge();
    await current.close();
    setupActivity("Pico disconnected.");
    return;
  }
  const port = await navigator.serial.requestPort({ filters: [{ usbVendorId: 0x2e8a, usbProductId: 0x0009 }] });
  const candidate = new SerialLink(port, error => {
    if (link !== candidate) return;
    link = firmware = null;
    clearCartridge();
    active?.controller.abort(new Error("Pico disconnected. Check the USB connection."));
    void candidate.close();
    activity(error.message || "Pico disconnected.", "", true);
    render();
  });
  await candidate.open();
  try { firmware = await identify(candidate); }
  catch (error) { await candidate.close(); throw error; }
  link = candidate;
  if (key) await refreshCartridge();
  else setupActivity("Pico connected.");
}));

$("refresh").addEventListener("click", () => run(refreshCartridge));
saveProfileSelect.addEventListener("change", () => run(async () => {
  const requested = Number(saveProfileSelect.value);
  save = null;
  probeNote = "";
  save = await probeSave(link, header, requested);
  activity(save.profile ? "Save profile ready." : "Could not confirm the selected save profile.");
}));
$("cancel").addEventListener("click", () => {
  active?.controller.abort();
  render();
});
for (const type of ["ds", "dsi"]) {
  const dsi = type === "dsi";
  const input = $(`${type}-bios-file`);
  set(`${type}-bios-crc`, hexCRC32(dsi ? DSI_BIOS_CRC32 : DS_BIOS_CRC32));
  $(`import-${type}-bios`).addEventListener("click", () => input.click());
  input.addEventListener("change", () => {
    const file = input.files[0];
    input.value = "";
    if (!file) return;
    void run(async () => {
      const extract = dsi ? extractDsiKey : extractKey;
      if (file.size !== (dsi ? 0x10000 : 0x4000)) {
        throw new Error(dsi ? "Choose a 64 KiB DSi ARM7 BIOS file." : "Choose a 16 KiB DS ARM7 BIOS file.");
      }
      const bios = new Uint8Array(await file.arrayBuffer());
      try {
        const bytes = extract(bios);
        keepKey(dsi ? DSI_STORAGE_KEY : STORAGE_KEY, bytes);
        if (dsi) {
          dsiKey?.fill(0);
          dsiKey = bytes;
        } else {
          key?.fill(0);
          key = bytes;
        }
      } finally { bios.fill(0); }
      if (key && link && firmware) await refreshCartridge();
      else setupActivity(dsi ? "DSi key saved." : "DS key saved.");
    });
  });
  $(`forget-${type}-bios`).addEventListener("click", () => run(() => {
    localStorage.removeItem(dsi ? DSI_STORAGE_KEY : STORAGE_KEY);
    if (dsi) {
      dsiKey?.fill(0);
      dsiKey = null;
    } else {
      key?.fill(0);
      key = null;
      clearCartridge();
    }
    setupActivity(dsi ? "DSi key removed from this browser." : "DS key removed from this browser.");
  }));
}

const filename = value => value.replace(/[^a-zA-Z0-9_ -]/g, "_").trim() || "cartridge";
const basename = target => `${filename(target.title)} (${filename(target.code)})`;

$("rom-export").addEventListener("change", render);
$("dump-rom").addEventListener("click", () => run(async signal => {
  const port = link, target = header;
  const { mode, format, extension } = ROM_EXPORTS[$("rom-export").value];
  const features = firmware.capabilities;
  const batchOpcode = features.includes("lz4") ? OP.romLz4 :
    features.includes("rom_packed") ? OP.romPacked : OP.romBatch;
  // A compound picker filter can make the Windows dialog append the suffix twice.
  const pickerExtension = extension.slice(extension.lastIndexOf("."));
  const file = await showSaveFilePicker({ suggestedName: `${basename(target)}${extension}`,
    types: [{ description: "Nintendo DS ROM", accept: { "application/octet-stream": [pickerExtension] } }] });
  if (!equal(target.bytes, (await readHeader(port)).bytes)) throw new Error("The cartridge changed.");
  const writer = await file.createWritable();
  const started = performance.now();
  try {
    progress("Reading ROM…", 0, mode === "trimmed" ? target.used : target.nominal, null, started);
    const result = await dumpRom(port, key, target, mode, writer,
      (done, total) => progress("Reading ROM…", done, total, null, started), signal,
      features.includes("rom_batch"), format, dsiKey, batchOpcode);
    await writer.close();
    activity(`Saved ${file.name} · ${number.format(result.size)} Bytes`, `SHA-256 ${result.hash}`, false, true);
  } catch (error) {
    try { await writer.abort(); } catch {}
    throw error;
  }
}, { cancellable: true }));

async function requireNewFile(directory, name) {
  try {
    await directory.getFileHandle(name);
    throw new Error(`The file ${name} already exists.`);
  } catch (error) {
    if (error.name !== "NotFoundError") throw error;
  }
}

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

function saveBackupName(target, suffix) {
  const date = new Date().toISOString().replace(/[:.]/g, "-");
  return `${basename(target)} ${suffix} ${date}.sav`;
}

async function verifyBackupFile(handle, backup) {
  const actual = new Uint8Array(await (await handle.getFile()).arrayBuffer());
  if (!equal(actual, backup.bytes) || await sha256(actual) !== backup.hash) {
    throw new Error("Could not verify the saved backup.");
  }
}

async function storeBackup(directory, target, backup, suffix, signal) {
  const name = saveBackupName(target, suffix);
  const metadataName = `${name}.json`;
  await requireNewFile(directory, name);
  await requireNewFile(directory, metadataName);
  signal.throwIfAborted();
  const file = await directory.getFileHandle(name, { create: true });
  await writeFile(file, backup.bytes);
  const metaFile = await directory.getFileHandle(metadataName, { create: true });
  await writeFile(metaFile, JSON.stringify(backup.metadata, null, 2) + "\n");
  await verifyBackupFile(file, backup);
  const metadata = JSON.parse(await (await metaFile.getFile()).text());
  if (metadata.sha256 !== backup.hash) {
    throw new Error("Could not verify the saved backup.");
  }
  signal.throwIfAborted();
  return { name, directory: directory.name };
}

$("backup-save").addEventListener("click", () => run(async signal => {
  const port = link, target = header, profile = save;
  const file = await showSaveFilePicker({
    suggestedName: `${basename(target)}.sav`,
    types: [{ description: "Nintendo DS Save", accept: { "application/octet-stream": [".sav"] } }],
  });
  signal.throwIfAborted();
  const started = performance.now();
  progress("Reading save…", 0, profile.size, null, started);
  const result = await backupSave(port, target, profile,
    (done, total) => progress("Reading save…", done, total, null, started), signal);
  signal.throwIfAborted();
  await writeFile(file, result.bytes);
  await verifyBackupFile(file, result);
  activity(`Saved ${file.name} and verified it byte for byte.`, `SHA-256 ${result.hash}`, false, true);
}, { cancellable: true }));

function displayRestoreDetails(entries) {
  $("restore-details").replaceChildren(...entries.map(([field, value]) => {
    const group = document.createElement("div");
    const name = document.createElement("dt");
    const data = document.createElement("dd");
    name.textContent = field;
    data.textContent = value;
    group.append(name, data);
    return group;
  }));
}

function confirmRestore(port, target, profile, file, desired, targetHash, signal) {
  signal.throwIfAborted();
  const dialog = $("restore-dialog");
  const confirm = $("restore-confirm");
  const apply = $("restore-apply");
  const cancel = $("restore-cancel");
  const choose = $("restore-backup");
  const events = new AbortController();
  const options = { signal: events.signal };
  const confirmation = `RESTORE ${target.code}`;
  $("restore-token").textContent = confirmation;
  const details = [
    ["Target", `${target.title} · ${target.code} · Revision ${target.revision} · ${profile.chip}`],
    ["Input file", `${file.name} · ${number.format(desired.length)} Bytes`],
    ["Input SHA-256", targetHash],
  ];
  let backup, committedBackup, collecting = false;
  displayRestoreDetails(details);
  confirm.disabled = apply.disabled = true;
  cancel.disabled = choose.disabled = false;
  choose.hidden = false;
  confirm.value = dialog.returnValue = "";
  set("restore-status", "The tool reads the current save twice and backs it up before writing.");
  dialog.showModal();

  return new Promise((resolve, reject) => {
    function finish(error) {
      events.abort();
      if (error) reject(error);
      else resolve(dialog.returnValue === "apply" && committedBackup && confirm.value === confirmation
        ? { backup, location: committedBackup } : null);
    }
    signal.addEventListener("abort", () => {
      events.abort();
      dialog.close();
      reject(signal.reason);
    }, options);
    dialog.addEventListener("close", () => finish(), options);
    dialog.addEventListener("cancel", event => { if (collecting) event.preventDefault(); }, options);
    confirm.addEventListener("input", () => {
      apply.disabled = !committedBackup || confirm.value !== confirmation;
    }, options);
    choose.addEventListener("click", async () => {
      if (collecting) return;
      collecting = true;
      choose.disabled = cancel.disabled = true;
      try {
        const directory = await showDirectoryPicker({ mode: "readwrite", id: "ndscart-backups" });
        backup = await backupSave(port, target, profile, (done, total) => {
          if (done % (64 * 1024) === 0) set("restore-status", `Backup read: ${number.format(done)} / ${number.format(total)} Bytes`);
        }, signal);
        committedBackup = await storeBackup(directory, target, backup, "Before restore", signal);
        displayRestoreDetails([...details, ["Fresh backup", `${committedBackup.directory}/${committedBackup.name}`],
          ["Backup SHA-256", backup.hash], ["Pages to change", String(changedPages(backup.bytes, desired).length)]]);
        set("restore-status", "Backup saved and verified.");
        choose.hidden = true;
        confirm.disabled = false;
        confirm.focus();
      } catch (error) {
        if (!signal.aborted) set("restore-status", error.name === "AbortError" ? "No backup folder selected." : error.message);
      } finally {
        collecting = false;
        choose.disabled = cancel.disabled = false;
      }
    }, options);
  });
}

$("restore-pick").addEventListener("click", () => $("restore-file").click());
$("restore-file").addEventListener("change", event => {
  const file = event.target.files[0];
  event.target.value = "";
  if (!file) return;
  void run(async signal => {
    const port = link, target = header, profile = save;
    if (!canRestore(target, profile) || file.size !== profile.size) throw new Error(`The .sav file must be exactly ${number.format(profile.size)} bytes.`);
    const desired = new Uint8Array(await file.arrayBuffer());
    const choice = await confirmRestore(port, target, profile, file, desired, await sha256(desired), signal);
    if (!choice) { activity("Restore canceled."); return; }
    const location = `${choice.location.directory}/${choice.location.name}`;
    try {
      activity("Checking the cartridge and its current save again…");
      const result = await restoreSave(port, target, profile, choice.backup.bytes, desired,
        (label, done, total, unit) => progress(label, done, total, unit), signal);
      activity(`Save verified · ${number.format(result.pages)} pages changed`,
        `SHA-256 ${result.hash} · Backup ${location}`, false, true);
    } catch (error) {
      activity(error.name === "AbortError" ? "Restore canceled. Check the current save on the cartridge." : error.message,
        `Backup: ${location}`, true);
    }
  }, { cancellable: true });
});

window.addEventListener("beforeunload", event => {
  if (active?.cancellable) event.preventDefault();
});
if (!serialAvailable || !filePickerAvailable) {
  set("support", !serialAvailable ? "Open this tool in Chrome over localhost or HTTPS to connect over USB." :
    "Open this tool in Chrome over localhost or HTTPS to save files to your device.");
  $("support").hidden = false;
}
key = readStoredKey(STORAGE_KEY);
dsiKey = readStoredKey(DSI_STORAGE_KEY);
render();
