# Z3DK Hook Manifest (hooks.json)

This file defines a lightweight format for describing ROM hooks so that tools
like `z3disasm` can annotate patched regions during disassembly.

## Generating Hooks

`z3asm` can emit a `hooks.json` file alongside other structured outputs:

```bash
z3asm my_patch.asm rom.sfc --emit=hooks.json
```

The emitted hooks come from the assembled write blocks, so code in disabled
`if` branches or files that are not included never appears.

How each entry is built:

- **One entry per org.** A write block is split wherever a source line is the
  first write after an `org` (same file, or an `org` followed by `incsrc`).
- **Address** is the value written in the `org` (for example `$02C0C3`, not the
  FastROM mirror `$82C0C3`). Simple sums like `org $0DB266+$22` are evaluated.
- **Kind and target** come from the first statement: `jsl`/`jml`/`jsr`/`jmp`
  with its operand, `data` for `db`/`dw`/`dl`/`dd`/`incbin`/`fill`/`pad`/`skip`,
  otherwise `patch`. Macro-generated code falls back to the first opcode byte.
- **Name** is `@hook name=`, else the target, else the label at the address,
  else `hook_XXXXXX`.
- **ABI data** comes from `@hook` keys and `@abi m8x8` / `@abi long` /
  `@no_return` comments on the org line and up to 19 lines after it (stopping
  at the next org). `jsl`/`jml` hooks inherit exit widths from entry widths.
- **skip_abi** is true for `data`, `jmp`, `jml`, data-style labels, and unnamed
  patches. Explicit entry widths set it back to false. `@hook skip_abi=` wins.
- **Source** is relative to the working directory; **module** is its first
  path component unless `@hook module=` is set.

## Format

```json
{
  "version": 1,
  "rom": {
    "path": "Roms/oos168x.sfc",
    "sha256": "optional",
    "size": 0
  },
  "hooks": [
    {
      "name": "Overworld_SetCameraBounds",
      "address": "0x02C0C3",
      "size": 4,
      "kind": "jsl",
      "target": "NewOverworld_SetCameraBounds",
      "source": "Core/Overworld/Camera.asm:42",
      "note": "Replaces vanilla bounds logic"
    }
  ]
}
```

## Field Reference

- `version` (number): Manifest schema version (currently `1`).
- `rom.path` (string, optional): ROM filename for context.
- `rom.sha256` (string, optional): SHA-256 of the assembled ROM bytes for
  verification. Omitted when assembly failed or no ROM path was given.
- `rom.size` (number, optional): Byte length of those ROM bytes.
- `hooks` (array): List of hook entries.

Hook entry fields:

- `name` (string): Human-readable hook name.
- `address` (string|number): SNES address of the hook (24-bit hex).
- `size` (number, optional): Byte length of the hook region.
- `kind` (string, optional): Hook type (e.g., `jsl`, `jml`, `patch`).
- `target` (string, optional): Target routine/label name.
- `source` (string, optional): Source file and line for the hook.
- `note` (string, optional): Extra context for tooling.
- `expected_m` (number, optional): Expected M flag width at hook entry (8 or 16).
- `expected_x` (number, optional): Expected X flag width at hook entry (8 or 16).
- `expected_exit_m` (number, optional): Expected M width on routine exit (8 or 16).
- `expected_exit_x` (number, optional): Expected X width on routine exit (8 or 16).
- `module` (string, optional): High-level module name (derived from file path).
- `skip_abi` (bool, optional): Mark entry as data/placeholder or non-returning hook (e.g., `data`, `jmp`, `jml`, or anonymous `hook_XXXXXX`) to skip ABI checks.
- `abi_class` (string, optional): ABI convention hint (e.g., `long_entry` to signal the callee normalizes M/X internally).

## Annotations (Oracle generator)
The Oracle hooks generator can read inline annotations:
- `; @abi long_entry`
- `; @abi m8x8` / `; @abi m16x8` / `; @abi m8x16` / `; @abi m16x16`
- `; @no_return`

These are emitted into `hooks.json` as `abi_class`, `expected_m`, `expected_x`, or `skip_abi`.

Tools may use `expected_m` / `expected_x` to warn about register-width drift
when hooks return to vanilla code paths.

Tools should ignore unknown fields to allow extension.
