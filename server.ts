import { networkInterfaces } from "node:os";
import qrcode from "qrcode-terminal";
import { mouse, type Button } from "./mouse";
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
  | ["u", Button]; // button up

const isButton = (v: unknown): v is Button => v === "l" || v === "r";
const isNum = (v: unknown): v is number => typeof v === "number" && Number.isFinite(v);

function handle(raw: string) {
  let msg: Message;
  try {
    msg = JSON.parse(raw);
  } catch {
    return;
  }
  if (!Array.isArray(msg)) return;
  const [type, a, b] = msg;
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

if (!mouse.isTrusted(true)) {
  console.warn(
    "\n⚠ Accessibility permission missing. The cursor will not move.\n" +
      "  Allow your terminal app in System Settings → Privacy & Security → Accessibility, then restart.\n",
  );
}

Bun.serve({
  port: PORT,
  hostname: "0.0.0.0",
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
    open() {
      console.log("phone connected");
    },
    message(_ws, data) {
      handle(typeof data === "string" ? data : data.toString());
    },
    close() {
      mouse.releaseAll(); // never leave a button stuck down
      console.log("phone disconnected");
    },
  },
});

const urls = lanAddresses().map((ip) => `http://${ip}:${PORT}/?t=${TOKEN}`);
if (urls.length === 0) {
  console.log("No network address found. Connect the Mac to Wi-Fi.");
} else {
  console.log("Scan with your phone (same Wi-Fi):\n");
  qrcode.generate(urls[0], { small: true });
  console.log("Or open:");
  for (const url of urls) console.log(`  ${url}`);
}
