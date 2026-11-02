# phone-mouse

Control the macOS cursor from an Android phone browser over Wi-Fi. No phone app needed.

## Requirements

- macOS (Apple Silicon or Intel)
- [Bun](https://bun.sh) 1.1+ and Xcode Command Line Tools (`xcode-select --install`) to build
- Phone and Mac on the same Wi-Fi

## Download

Grab the zip for your Mac from [Releases](https://github.com/immayurpanchal/phone-mouse/releases/latest)
(`arm64` = Apple Silicon, `x64` = Intel), unzip, then:

```sh
xattr -d com.apple.quarantine phone-mouse   # unblock the unsigned download
./phone-mouse
```

## Run from source

```sh
bun install
bun run start
```

## Build a single executable

```sh
bun run compile          # Apple Silicon → dist/phone-mouse
bun run compile:intel    # Intel → dist/phone-mouse-intel
```

The binary embeds the touchpad page and the native mouse library, so it runs from anywhere
with no Bun install:

```sh
./dist/phone-mouse
```

## Connect the phone

1. Start the server (from source or the binary).
2. Scan the QR code it prints, or open the printed `http://<mac-ip>:8787/?t=<token>` link.
3. Use the touchpad. The page keeps the phone screen on while open.

Options: `TOKEN=abc PORT=9000 ./dist/phone-mouse`. Without `TOKEN`, a new random token is
generated on each start.

## Accessibility permission (first run)

macOS blocks synthetic mouse events until allowed. On first run it prompts; otherwise:

System Settings → Privacy & Security → Accessibility → enable the terminal app you run it from
(Terminal, iTerm, Ghostty…). Restart the server afterwards. Without it the cursor silently
does not move.

## Gestures

- 1 finger: move · tap: left click · tap twice fast: double click
- 2 fingers: scroll · 2-finger tap: right click
- Hold **Left** with one thumb and move on the pad with the other: drag
- Speed slider at the top

## Security

Anyone on the same network with the link (including the token) can control the Mac.
Traffic is plain HTTP/WebSocket, so use it on a trusted home network only.

## How it works

- `native/mouse.c`: CoreGraphics calls (`CGEventPost`), built into a universal `libmouse.dylib`.
- `mouse.ts`: loads the dylib with `bun:ffi` (copied to a temp file when running as a compiled binary).
- `server.ts`: `Bun.serve` serves the touchpad page and a token-checked WebSocket, prints the QR code.
- `public/index.html`: touchpad; batches deltas once per animation frame; keeps the screen awake.
