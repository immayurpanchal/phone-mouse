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
});

export type Button = "l" | "r";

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
};
