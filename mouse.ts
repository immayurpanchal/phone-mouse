import { dlopen } from "bun:ffi";
import { tmpdir } from "node:os";
import { join } from "node:path";
import embeddedLib from "./native/libmouse.dylib" with { type: "file" };

// In a compiled binary the dylib lives in Bun's virtual filesystem, which dlopen can't read,
// so copy it to a real temp file first.
async function resolveLibPath() {
  if (!embeddedLib.includes("$bunfs")) return embeddedLib;
  const bytes = await Bun.file(embeddedLib).bytes();
  // Name by content hash: reuse across runs, and never overwrite a dylib another instance has loaded.
  const out = join(tmpdir(), `phone-mouse-${Bun.hash(bytes).toString(16)}.dylib`);
  if (!(await Bun.file(out).exists())) await Bun.write(out, bytes);
  return out;
}

const lib = dlopen(await resolveLibPath(), {
  is_trusted: { args: ["i32"], returns: "i32" },
  move_by: { args: ["f64", "f64"], returns: "void" },
  button_down: { args: ["i32"], returns: "void" },
  button_up: { args: ["i32"], returns: "void" },
  release_all: { args: [], returns: "void" },
  scroll_by: { args: ["f64", "f64"], returns: "void" },
  display_brightness: { args: [], returns: "f64" },
  display_set_brightness: { args: ["f64"], returns: "i32" },
  output_volume: { args: [], returns: "f64" },
  output_set_volume: { args: ["f64"], returns: "i32" },
  type_text: { args: ["cstring"], returns: "void" },
  type_key: { args: ["i32", "i32"], returns: "void" },
});

export type Button = "l" | "r";
export type ArrowKey = "left" | "right" | "down" | "up";

const arrowCode: Record<ArrowKey, number> = { left: 2, right: 3, down: 4, up: 5 };

const buttonCode = (b: Button) => (b === "r" ? 1 : 0);

export const mouse = {
  isTrusted: (prompt: boolean) => lib.symbols.is_trusted(prompt ? 1 : 0) === 1,
  move: (dx: number, dy: number) => lib.symbols.move_by(dx, dy),
  down: (b: Button) => lib.symbols.button_down(buttonCode(b)),
  up: (b: Button) => lib.symbols.button_up(buttonCode(b)),
  click: (b: Button) => {
    lib.symbols.button_down(buttonCode(b));
    lib.symbols.button_up(buttonCode(b));
  },
  releaseAll: () => lib.symbols.release_all(),
  scroll: (dx: number, dy: number) => lib.symbols.scroll_by(dx, dy),
  typeText: (text: string) => {
    if (text) lib.symbols.type_text(text);
  },
  backspace: (count: number) => lib.symbols.type_key(0, count),
  pressReturn: () => lib.symbols.type_key(1, 1),
  pressArrow: (dir: ArrowKey) => lib.symbols.type_key(arrowCode[dir], 1),
};

// Brightness is 0..1 for the display under the cursor, or -1 when that display cannot change.
export const display = {
  brightness: () => lib.symbols.display_brightness(),
  setBrightness: (level: number) => lib.symbols.display_set_brightness(level) === 1,
};

// Volume is 0..1 for the default output, or -1 when there is no output device.
export const volume = {
  level: () => lib.symbols.output_volume(),
  set: (level: number) => lib.symbols.output_set_volume(level) === 1,
};
