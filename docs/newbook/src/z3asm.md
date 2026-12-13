# Z3ASM Overview

Z3ASM is the Z3DK fork of Asar that adds project-aware configuration, structured
outputs, and IDE support while staying source-compatible with standard Asar.

## Highlights
- **Structured outputs:** JSON diagnostics, sourcemaps, hooks.json, symbols.
- **Project config:** `z3dk.toml` defines includes, emits, and defaults.
- **IDE integration:** `z3lsp` consumes structured diagnostics and source maps.
- **Hook metadata:** hooks.json enables disassembly and ABI analysis.
- **Annotations (comment-only):** `@watch`, `@assert`, `@abi`, `@org-override` tags are parseable.

## Example: z3dk.toml
```toml
preset = "alttp"
mapper = "lorom"
rom_size = 0x200000
include_paths = ["."]
main = "Main.asm"

emit = [
  "diagnostics.json",
  "sourcemap.json",
  "hooks.json",
  "symbols.mlb",
  "annotations.json",
]
```

## Example: invoking z3asm
```bash
z3asm Main.asm game.sfc --emit=hooks.json --emit=annotations.json --emit=sourcemap.json
```

## Comment tags (Asar-safe)
These are ignored by Asar and can be interpreted by z3asm tools:
```
; @hook name=Overworld_SetCameraBounds kind=jsl target=NewOverworld_SetCameraBounds expected_m=16 expected_x=8
; @watch fmt=hex
; @assert MODE == $07
; @org-override
```

### Intentional ORG overrides (`; @org-override`)
The `org-collision` lint rule reports overlapping ROM writes in pass 2. When a
later patch intentionally layers over an earlier write, mark the later write
with the Asar-safe comment tag `; @org-override` (case-insensitive, token
boundary matched). Only collisions whose **later** write carries the marker are
suppressed; marking an earlier write does not silence a later unmarked write.

Supported placements (inline on the directive line, or in the comment block
immediately above it with no intervening blank or code line):
- `org <addr> ; @org-override` — applies until the next `org`, `pushpc`, `pullpc`, `freespace`/`freecode`/`freedata`/`segment`, or `incsrc` return.
- `pushpc ; @org-override` — applies to all writes inside that `pushpc`..`pullpc` block.
- `macro Name(...) ; @org-override` — applies to all expansions of that macro.
- `%Name(...) ; @org-override` — applies to that macro invocation only.

Placing `; @org-override` on an unsupported line (such as `db`, `incsrc`, `if`,
or followed by a blank line or EOF) has no effect and emits
`Wunused_org_override` (`asar-wunused-org-override`).

When a collision involves a macro expansion, `org-collision` reports the macro
call-site `file:line` as the diagnostic location and includes the macro body
`file:line` as a note in the diagnostic message. Consecutive contiguous
macro-split writes from the same file colliding with the same earlier region
are folded into one diagnostic noting `first call file:line, +N more through file:line`.

See also:
- **Differences vs Asar** (`z3asm-differences.md`)
- **Asar 2.0 compatibility** (`z3asm-compat.md`)
