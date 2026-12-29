# phone-mouse

Control the macOS cursor from an Android phone browser over Wi-Fi. No phone app needed.

## Requirements

- macOS (Apple Silicon or Intel). Linux and Windows are not supported: the cursor, keyboard, brightness, and volume use macOS system frameworks.
- [Bun](https://bun.sh) 1.1+ and Xcode Command Line Tools (`xcode-select --install`) to build from source
- Phone and Mac on the same Wi-Fi

## Download

Grab the zip for your Mac from [Releases](https://github.com/immayurpanchal/phone-mouse/releases/latest)
(`arm64` = Apple Silicon, `x64` = Intel). No GitHub account is required to download a release.
Tagged releases are built by GitHub Actions.

1. Unzip the download.
2. Double-click **Start Phone Mouse**. Terminal opens and the app starts. You do not type a command.
3. If the Mac says it cannot be opened, right-click **Start Phone Mouse**, choose Open, then click Open. This is once.
4. Leave the Terminal window open and scan the QR code with your phone. Same Wi-Fi, no account.
5. If the cursor does not move, allow it under System Settings → Privacy & Security → Accessibility, then start it again.

The same steps are in `HOW TO OPEN.txt` inside the zip.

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
2. Scan the QR code it prints, or open the printed `https://<mac-ip>:8787/?t=<token>` link.
3. Accept the certificate warning once. That secure page is what allows the mic.
4. Use the touchpad. The page keeps the phone screen on while open.

Options: `TOKEN=abc PORT=9000 ./dist/phone-mouse`. Without `TOKEN`, a new random token is
generated on each start.

## Remove the certificate warning (optional)

1. On the Mac, run `brew install mkcert`, then start Phone Mouse. It prints the path to `rootCA.pem`.
2. Copy `rootCA.pem` to your phone with a USB cable or your own cloud drive.
3. On Android, open Settings, search for **CA certificate**, and install the file. Menu names
   differ between phones. If the file cannot be selected, rename it to `rootCA.crt`.
4. Restart the browser on the phone and open the link again.

Your phone now trusts any certificate signed by this authority. Keep `rootCA-key.pem`, in the same
folder on the Mac, private: anyone who has it can impersonate websites to your phone. To undo,
remove the certificate from the phone's user credentials.

## Accessibility permission (first run)

macOS blocks synthetic mouse events until allowed. On first run it prompts; otherwise:

System Settings → Privacy & Security → Accessibility → enable the terminal app you run it from
(Terminal, iTerm, Ghostty…). Restart the server afterwards. Without it the cursor silently
does not move.

## Gestures

- 1 finger: move · tap: left click · tap twice fast: double click
- 2 fingers: scroll · 2-finger tap: right click
- Hold **Left** with one thumb and move on the pad with the other: drag
- Arrow keys (↑ ↓ ← →): tap to press once, hold to repeat
- Text field and mic: draft on the phone. **Send** types it into the focused app and clears the field
- Mic: tap Stop to end dictation. The phrase stays in the field until you send it
- Speed, brightness, and volume sliders at the top

## Security

Anyone on the same network with the link (including the token) can control the Mac.
The page is HTTPS with a certificate this Mac generates in `~/.phone-mouse`, signed by mkcert
when it is installed. Accept a browser warning only for your own computer, and only use it on a
trusted home network.

## License

[MIT](LICENSE)

## How it works

- `native/mouse.c` and `native/controls.c`: mouse, typing, brightness, and volume, built into a universal `libmouse.dylib`.
- `mouse.ts`: loads the dylib with `bun:ffi` (copied to a temp file when running as a compiled binary).
- `server.ts`: `Bun.serve` serves the touchpad page and a token-checked WebSocket, prints the QR code.
- `public/index.html`: touchpad; batches deltas once per animation frame; keeps the screen awake.
