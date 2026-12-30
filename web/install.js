import { ESPLoader, Transport } from "./lib/esptool.js";

// What is installed on which chip. min and max: the flash it can use, in MB. fixed: only on that size.
const IMAGES = {
  "s3": { chip: "ESP32-S3", min: 8, max: 16, label: "with PSRAM",
    needs: "8 MB of PSRAM or more" },
  "s3-nopsram": { chip: "ESP32-S3", min: 4, max: 16, label: "without PSRAM", kernel: "ota.bin.gz",
    note: "This one has SSH, files, WiFi, services and small programs. The desktop, USB disks, file "
        + "sharing and large programs such as htop need 8 MB of PSRAM." },
  "s31": { chip: "ESP32-S31", min: 16, max: 16, fixed: true, label: "" },
};
const CONSOLE_BAUD = 115200;
const FLASH_BAUD = 460800;

const $ = (id) => document.getElementById(id);
const say = (text) => { $("status").textContent = text; };

let port;            // the serial port the user chose
let loader;          // set while the board is in its bootloader
let board;           // what connect() found: chip, flash and psram in MB, and the parts of an espix
let term;
let reading;         // the console's two ends of the port, while it is open

async function choosePort() {
  port ??= await navigator.serial.requestPort();
  return port;
}

async function closeConsole() {
  await reading?.stop();
  reading = undefined;
}

async function openConsole() {
  if (reading) return;
  await choosePort();
  await port.open({ baudRate: CONSOLE_BAUD, bufferSize: 65536 });
  // Both lines released: the board runs, and is not held in reset.
  await port.setSignals({ dataTerminalReady: false, requestToSend: false });

  $("term").hidden = false;
  if (!term) {
    term = new Terminal({ cols: 80, rows: 24, fontSize: 13 });
    term.open($("term"));
    term.onData((text) => { reading?.writer.write(new TextEncoder().encode(text)).catch(() => {}); });
  }
  term.focus();

  const reader = port.readable.getReader();
  const writer = port.writable.getWriter();
  const done = (async () => {
    try {
      for (;;) {
        const { value, done } = await reader.read();
        if (done) break;
        term.write(value);
      }
    } catch (e) {
      term.write(`\r\n[${e.message}]\r\n`);
    }
    reader.releaseLock();
    writer.releaseLock();
    await port.close().catch(() => {});
    reading = undefined;
  })();
  reading = { writer, stop: async () => { await reader.cancel().catch(() => {}); await done; } };
}

// The PSRAM inside the chip's package, in MB, which its fuses tell. A separate chip shows nowhere.
async function psramSize() {
  if (loader.chip.CHIP_NAME !== "ESP32-S3") return undefined;
  const block1 = loader.chip.EFUSE_BASE + 0x44;
  const cap = ((await loader.readReg(block1 + 16)) >> 3 & 3) | ((await loader.readReg(block1 + 20)) >> 19 & 1) << 2;
  return [0, 8, 2, 16, 4][cap] ?? 0;
}

// Where the board has what of espix, by its own partition table; undefined when it has none.
async function espixParts() {
  const table = await loader.readFlash(0x8000, 0xc00);
  const view = new DataView(table.buffer, table.byteOffset, table.byteLength);
  const parts = {};
  for (let at = 0; at + 32 <= table.length && view.getUint16(at, true) === 0x50aa; at += 32) {
    const name = String.fromCharCode(...table.slice(at + 12, at + 28)).replace(/\0.*$/s, "");
    parts[name] = { offset: view.getUint32(at + 4, true), size: view.getUint32(at + 8, true) };
  }
  return parts.storage && parts.otadata && parts.ota_1 ? parts : undefined;
}

async function connect() {
  await choosePort();
  await closeConsole();
  say("Connecting…");
  loader = new ESPLoader({ transport: new Transport(port), baudrate: FLASH_BAUD });
  await loader.main();

  const chip = loader.chip.CHIP_NAME;
  const size = await loader.detectFlashSize();
  const names = Object.keys(IMAGES).filter((name) => IMAGES[name].chip === chip);
  if (!names.length) throw new Error(`This is an ${chip}. espix runs on the ESP32-S3 and the ESP32-S31.`);
  if (!size) throw new Error(`The size of this ${chip}'s flash is not known, so espix cannot be installed.`);

  board = { chip, flash: parseInt(size), psram: await psramSize(), parts: await espixParts().catch(() => undefined) };
  const psram = board.psram === undefined ? "" : board.psram ? ` and ${board.psram} MB of PSRAM` : " and no PSRAM";
  say(`Found an ${chip} with ${board.flash} MB of flash${psram}.`);

  const least = Math.min(...names.map((name) => IMAGES[name].min));
  if (board.flash < least) throw new Error(`This ${chip} has ${board.flash} MB of flash. espix needs ${least} MB.`);

  // The larger one needs its PSRAM and its flash. The choice stays, for PSRAM the fuses do not show.
  const image = $("image");
  image.replaceChildren(...names.filter((name) => IMAGES[name].min <= board.flash)
    .map((name) => new Option(`espix for an ${chip} ${IMAGES[name].label}`.trim(), name)));
  if (chip === "ESP32-S3") image.value = board.psram >= 8 && board.flash >= 8 ? "s3" : "s3-nopsram";
  describe();

  $("connect").hidden = true;
  $("choice").hidden = false;
  $("update").hidden = !board.parts;
  $("install").classList.toggle("quiet", !!board.parts);
}

// What the chosen image means on this board.
function describe() {
  const name = $("image").value;
  const image = IMAGES[name];
  const notes = [];
  if (image.needs && board.psram < 8) notes.push(`It does not start without ${image.needs}, and this chip has none inside.`);
  if (image.note) notes.push(image.note);
  if (name === "s3-nopsram" && board.psram) notes.push(`The ${board.psram} MB of PSRAM are not used yet.`);
  if (board.flash > image.max) notes.push(`${image.max} of the ${board.flash} MB of flash are used.`);
  if (board.flash < (name === "s3-nopsram" ? 8 : 16)) {
    notes.push("This much flash holds one kernel at a time: should an update over the network not start, come back here.");
  }
  $("note").textContent = notes.join(" ");
}

async function download(name) {
  say("Downloading…");
  const answer = await fetch(name);
  if (answer.status === 404) throw new Error(`This version of espix does not have ${name}.`);
  if (!answer.ok) throw new Error(`Could not download ${name}: ${answer.status}`);
  const body = name.endsWith(".gz") ? answer.body.pipeThrough(new DecompressionStream("gzip")) : answer.body;
  return new Uint8Array(await new Response(body).arrayBuffer());
}

async function write(what, ...files) {
  const bar = $("progress");
  bar.hidden = false;
  await loader.writeFlash({
    fileArray: files,
    flashMode: "keep", flashFreq: "keep", flashSize: "keep",
    eraseAll: false, compress: true,
    reportProgress: (file, written, total) => {
      if (file > 0) return;
      bar.value = written / total;
      say(`${what}… ${Math.floor(100 * written / total)} %. Keep the board connected.`);
    },
  });
}

// One image serves every size of flash: the bootloader, at the start of it, is told the size. It is
// checked by a SHA-256 behind it, over the header, the segments, and a checksum that ends on 16 bytes.
async function tellFlashSize(data, mb) {
  const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
  let end = 24;
  for (let i = 0; i < data[1]; i++) end += 8 + view.getUint32(end + 4, true);
  end = (end + 16) & ~15;
  data[3] = (data[3] & 0x0f) | { 4: 2, 8: 3, 16: 4 }[mb] << 4;
  data.set(new Uint8Array(await crypto.subtle.digest("SHA-256", data.slice(0, end))), end);
}

async function install() {
  const name = $("image").value;
  const image = IMAGES[name];
  const data = await download(`espix-${name}-full.bin`);
  if (!image.fixed) await tellFlashSize(data, Math.min(board.flash, image.max));
  await write("Installing", { data, address: 0 });
  await release();
  say("Installed. The board is starting: go on in its console, below.");
  await openConsole();
}

// The kernel alone, where this board has it, and nothing remembered of how the last one started. The files stay.
async function update() {
  const name = $("image").value;
  const data = await download(`espix-${name}-${IMAGES[name].kernel ?? "ota.bin"}`);
  const { ota_1: slot, otadata } = board.parts;
  if (data.length > slot.size) {
    throw new Error("This version's kernel is larger than the board has room for: on the board, run sudo upgrade.");
  }
  await write("Updating", { data, address: slot.offset },
    { data: new Uint8Array(otadata.size).fill(0xff), address: otadata.offset });
  await release();
  say("Updated, and the board is starting. On the board, sudo upgrade then brings the programs.");
  await openConsole();
}

// Restart the board into espix and give the port back.
async function release() {
  await loader?.after("hard_reset").catch(() => {});
  await loader?.transport.disconnect().catch(() => {});
  loader = undefined;
  $("progress").hidden = true;
  $("choice").hidden = true;
  $("connect").hidden = false;
}

function button(id, action) {
  $(id).addEventListener("click", async () => {
    const all = document.querySelectorAll("button");
    all.forEach((b) => { b.disabled = true; });
    try {
      await action();
    } catch (e) {
      await release();
      say(e.name === "NotFoundError" ? "No port chosen." : e.message);
      port = undefined;
    }
    all.forEach((b) => { b.disabled = false; });
  });
}

if ("serial" in navigator) {
  button("connect", connect);
  button("install", install);
  button("update", update);
  $("image").addEventListener("change", describe);
  button("console", async () => { await release(); say(""); await openConsole(); });
} else {
  $("unsupported").hidden = false;
  document.querySelectorAll("button").forEach((b) => { b.disabled = true; });
}

fetch("version.txt").then((r) => (r.ok ? r.text() : "")).then((v) => {
  if (v) $("version").textContent = `This page installs version ${v.trim()}.`;
});
