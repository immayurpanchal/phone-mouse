import { execFileSync } from "node:child_process";
import { mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { homedir, networkInterfaces } from "node:os";
import { join } from "node:path";
import qrcode from "qrcode-terminal";
import { display, mouse, volume, type ArrowKey, type Button } from "./mouse";
// Embedded as files so `bun build --compile` packs them into the binary.
import pagePath from "./public/index.html" with { type: "file" };
import keepAwakePath from "./public/keep-awake.mp4" with { type: "file" };

const PORT = Number(process.env.PORT ?? 8787);
const TOKEN = process.env.TOKEN ?? crypto.randomUUID().slice(0, 8);
const page = Bun.file(pagePath);
const keepAwakeVideo = Bun.file(keepAwakePath);

type Message =
  | ["m", number, number] // move by
  | ["s", number, number] // scroll by
  | ["c", Button] // click
  | ["d", Button] // button down
  | ["u", Button] // button up
  | ["b", number] // brightness 0..1 on the display under the cursor
  | ["v", number] // system volume 0..1
  | ["t", string] // type unicode text into the focused app
  | ["k", "backspace", number] // delete backward
  | ["k", "return"] // press return
  | ["k", ArrowKey]; // press an arrow key

const isButton = (v: unknown): v is Button => v === "l" || v === "r";
const isArrow = (v: unknown): v is ArrowKey => v === "left" || v === "right" || v === "down" || v === "up";
const isNum = (v: unknown): v is number => typeof v === "number" && Number.isFinite(v);
const isStr = (v: unknown): v is string => typeof v === "string";

function handle(raw: string) {
  let msg: Message;
  try {
    msg = JSON.parse(raw);
  } catch {
    return;
  }
  if (!Array.isArray(msg)) return;
  const [type, a, b] = msg;
  if (type === "b" && isNum(a)) {
    display.setBrightness(Math.min(1, Math.max(0, a)));
    publishLevels();
    return;
  }
  if (type === "v" && isNum(a)) {
    volume.set(Math.min(1, Math.max(0, a)));
    publishLevels();
    return;
  }
  if (type === "t" && isStr(a)) {
    mouse.typeText(a.slice(0, 20000));
    return;
  }
  if (type === "k" && a === "backspace") {
    mouse.backspace(isNum(b) ? Math.min(2000, Math.max(1, Math.floor(b))) : 1);
    return;
  }
  if (type === "k" && a === "return") {
    mouse.pressReturn();
    return;
  }
  if (type === "k" && isArrow(a)) {
    mouse.pressArrow(a);
    return;
  }
  if ((type === "m" || type === "s") && isNum(a) && isNum(b)) {
    if (type === "m") mouse.move(a, b);
    else mouse.scroll(a, b);
  } else if (isButton(a)) {
    if (type === "c") mouse.click(a);
    else if (type === "d") mouse.down(a);
    else if (type === "u") mouse.up(a);
  }
}

// Wi-Fi (en0) first so the QR code points at the address the phone can reach.
function lanAddresses() {
  return Object.entries(networkInterfaces())
    .sort(([a], [b]) => Number(b === "en0") - Number(a === "en0"))
    .flatMap(([, infos]) => infos ?? [])
    .filter((i) => i.family === "IPv4" && !i.internal)
    .map((i) => i.address);
}

const phones = new Set<Bun.ServerWebSocket<undefined>>();
let lastLevels = "";
let levelPoll: ReturnType<typeof setInterval> | undefined;

function levelMessage() {
  const brightness = display.brightness();
  const level = volume.level();
  const round = (n: number) => Math.round(n * 100) / 100;
  return JSON.stringify([
    "S",
    brightness < 0 ? 0 : round(brightness),
    brightness < 0 ? 0 : 1,
    level < 0 ? 0 : round(level),
    level < 0 ? 0 : 1,
  ]);
}

function publishLevels() {
  if (phones.size === 0) return;
  const message = levelMessage();
  if (message === lastLevels) return;
  lastLevels = message;
  for (const phone of phones) {
    try {
      phone.send(message);
    } catch {
      // The socket can close between the poll and the send.
    }
  }
}

function watchLevels() {
  if (levelPoll) return;
  levelPoll = setInterval(() => {
    if (phones.size === 0) {
      clearInterval(levelPoll);
      levelPoll = undefined;
      lastLevels = "";
      return;
    }
    publishLevels();
  }, 250);
}

if (!mouse.isTrusted(true)) {
  console.warn(
    "\n⚠ Accessibility permission missing. The cursor will not move and typing will not land.\n" +
      "  Allow your terminal app in System Settings → Privacy & Security → Accessibility, then restart.\n",
  );
}

function readText(path: string) {
  try {
    return readFileSync(path, "utf8");
  } catch {
    return "";
  }
}

function run(command: string, args: string[]) {
  try {
    // TRUST_STORES stops mkcert from checking Java's store, which can fail and abort signing.
    execFileSync(command, args, { stdio: "ignore", env: { ...process.env, TRUST_STORES: "system" } });
    return true;
  } catch {
    return false;
  }
}

// Where mkcert keeps its certificate authority, or undefined when mkcert is not installed.
function mkcertRoot() {
  try {
    const dir = execFileSync("mkcert", ["-CAROOT"], { encoding: "utf8", stdio: ["ignore", "pipe", "ignore"] });
    return join(dir.trim(), "rootCA.pem");
  } catch {
    return undefined;
  }
}

// The mic needs a secure page. With mkcert, a phone that trusts its authority shows no warning.
// Without it, a self-signed cert works after accepting one warning.
function localTls(ips: string[]) {
  const names = [...new Set([...ips, "127.0.0.1"])].sort();
  const dir = join(homedir(), ".phone-mouse");
  const keyPath = join(dir, "key.pem");
  const certPath = join(dir, "cert.pem");
  const stampPath = join(dir, "names");
  mkdirSync(dir, { recursive: true });
  let rootPath = mkcertRoot();
  // A new cert is needed when the addresses or the signing authority change.
  const stamp = () => `${rootPath ? readText(rootPath) : "self-signed"}\n${names.join(",")}`;
  if (readText(stampPath) !== stamp()) {
    if (rootPath && !run("mkcert", ["-cert-file", certPath, "-key-file", keyPath, "localhost", ...names])) {
      rootPath = undefined;
    }
    // Checked again so a failing mkcert does not replace a good self-signed cert on every start.
    if (!rootPath && readText(stampPath) !== stamp()) {
      const san = ["DNS:localhost", ...names.map((ip) => `IP:${ip}`)].join(",");
      const created = run("openssl", [
        "req", "-x509", "-newkey", "rsa:2048", "-sha256", "-days", "825", "-nodes",
        "-keyout", keyPath, "-out", certPath,
        "-subj", "/CN=phone-mouse",
        "-addext", `subjectAltName=${san}`,
      ]);
      if (!created) return undefined;
    }
    writeFileSync(stampPath, stamp());
  }
  try {
    return { files: { key: readFileSync(keyPath), cert: readFileSync(certPath) }, rootPath };
  } catch {
    return undefined;
  }
}

const addresses = lanAddresses();
const tls = localTls(addresses);

Bun.serve({
  port: PORT,
  hostname: "0.0.0.0",
  ...(tls ? { tls: tls.files } : {}),
  fetch(req, server) {
    const url = new URL(req.url);
    if (url.pathname === "/ws") {
      if (url.searchParams.get("t") !== TOKEN) return new Response("bad token", { status: 403 });
      return server.upgrade(req) ? undefined : new Response("upgrade failed", { status: 400 });
    }
    if (url.pathname === "/") return new Response(page, { headers: { "content-type": "text/html" } });
    if (url.pathname === "/keep-awake.mp4") return new Response(keepAwakeVideo);
    return new Response("not found", { status: 404 });
  },
  websocket: {
    open(ws) {
      phones.add(ws);
      console.log("phone connected");
      lastLevels = "";
      publishLevels();
      watchLevels();
    },
    message(_ws, data) {
      handle(typeof data === "string" ? data : data.toString());
    },
    close(ws) {
      phones.delete(ws);
      mouse.releaseAll(); // never leave a button stuck down
      console.log("phone disconnected");
    },
  },
});

const scheme = tls ? "https" : "http";
const urls = addresses.map((ip) => `${scheme}://${ip}:${PORT}/?t=${TOKEN}`);
if (urls.length === 0) {
  console.log("No network address found. Connect the Mac to Wi-Fi.");
} else {
  console.log("Scan with your phone (same Wi-Fi):\n");
  qrcode.generate(urls[0], { small: true });
  console.log("Or open:");
  for (const url of urls) console.log(`  ${url}`);
  if (tls?.rootPath) {
    console.log("\nTo stop the certificate warning, install this file on your phone once as a CA certificate:");
    console.log(`  ${tls.rootPath}`);
    console.log("Never share rootCA-key.pem from the same folder.");
  } else if (tls) {
    console.log("\nThe first visit warns about the certificate. Accept it once so the mic can be used.");
    console.log("To remove the warning, install mkcert (brew install mkcert) and restart.");
  } else {
    console.log("\nCould not create a certificate. Typing still works. The mic needs the https page.");
  }
}
