import { ESPLoader, Transport } from "./lib/esptool.js";

const IMAGES = { "ESP32-S3": "espix-s3-full.bin", "ESP32-S31": "espix-s31-full.bin" };
const CONSOLE_BAUD = 115200;
const FLASH_BAUD = 460800;

const $ = (id) => document.getElementById(id);
const say = (text) => { $("status").textContent = text; };

let port;            // the serial port the user chose
let loader;          // set while the board is in its bootloader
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

async function connect() {
  await choosePort();
  await closeConsole();
  say("Connecting…");
  loader = new ESPLoader({ transport: new Transport(port), baudrate: FLASH_BAUD });
  await loader.main();

  const chip = loader.chip.CHIP_NAME;
  const flash = await loader.detectFlashSize();
  if (!IMAGES[chip]) throw new Error(`This is an ${chip}. espix runs on the ESP32-S3 and the ESP32-S31.`);
  if (parseInt(flash) < 16) throw new Error(`This ${chip} has ${flash} of flash. espix needs 16MB.`);

  say(`Found an ${chip} with ${flash ?? "an unknown size"} of flash.`);
  $("connect").hidden = true;
  $("install").hidden = false;
}

async function install() {
  const name = IMAGES[loader.chip.CHIP_NAME];
  say("Downloading…");
  const answer = await fetch(name);
  if (!answer.ok) throw new Error(`Could not download ${name}: ${answer.status}`);
  const data = new Uint8Array(await answer.arrayBuffer());

  const bar = $("progress");
  bar.hidden = false;
  await loader.writeFlash({
    fileArray: [{ data, address: 0 }],
    flashMode: "keep", flashFreq: "keep", flashSize: "keep",
    eraseAll: false, compress: true,
    reportProgress: (_, written, total) => {
      bar.value = written / total;
      say(`Installing… ${Math.floor(100 * written / total)} %. Keep the board connected.`);
    },
  });
  await release();
  say("Installed. The board is starting: go on in its console, below.");
  await openConsole();
}

// Restart the board into espix and give the port back.
async function release() {
  await loader?.after("hard_reset").catch(() => {});
  await loader?.transport.disconnect().catch(() => {});
  loader = undefined;
  $("progress").hidden = true;
  $("install").hidden = true;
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
  button("console", async () => { await release(); say(""); await openConsole(); });
} else {
  $("unsupported").hidden = false;
  document.querySelectorAll("button").forEach((b) => { b.disabled = true; });
}

fetch("version.txt").then((r) => (r.ok ? r.text() : "")).then((v) => {
  if (v) $("version").textContent = `This page installs version ${v.trim()}.`;
});
