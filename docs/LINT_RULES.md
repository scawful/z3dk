# Z3DK Native Lint Rules & Analyzer Retirement Matrix

`z3dk-core` (`src/z3dk_core/lint.cc`) provides native C++ static linting over
assembled 65816 ROM output, source maps, and labels. Rules run inside both
`z3asm` (via `--emit=lint.json`, `--lint-strict`, or `--lint-error`) and
`z3lsp` (live editor diagnostics).

---

## Configuration (`z3dk.toml`) & CLI Enforcement

`z3dk.toml` supports both flat top-level keys (legacy) and structured TOML
tables (`[project]`, `[project.defines]`, `[project.include_paths]`, `[emit]`,
`[lint]`, `[project.lint]`, `[lint.prohibited_memory_ranges]`, `[memory]`,
`[lsp]`). Unrecognized keys are **never silently dropped** — `z3dk::LoadConfigFile`
records them in `Config::unknown_keys` and `z3asm` emits an explicit warning on
`stderr` with `file:line` and the qualified key name.

```toml
[project]
preset = "alttp"          # Optional preset (populates ALTTP slot_table_ranges)
mapper = "lorom"
main = "src/main.asm"
include_paths = ["src", "include"]
symbols = "wla"

[emit]
diagnostics = "diagnostics.json"
lint = "lint.json"
hooks = "hooks.json"

[lint]
strict = false
warn_unknown_width = true
warn_branch_outside_bank = true
warn_org_collision = true
warn_unused_symbols = true
warn_unauthorized_hook = false
warn_stack_balance = true
warn_hook_return = true
warn_unindexed_slot_table = true
warn_forced_width_truncation = true
warn_spawn_unchecked = true
warn_poof_guard_missing = true
warn_cross_file_pushpc = true
warn_bank_full_percent = 95

[lint.prohibited_memory_ranges]
"$7EF300-$7EF304" = "Reserved overlay flags"
```

Inside `[lint]` / `[project.lint]`, shorthand names without the `warn_` prefix
(e.g. `stack_balance = true`, `bank_full_percent = 95`) are also accepted.

### CLI Flags (`z3asm`)

| Flag | Effect |
| :--- | :--- |
| `--emit=lint.json` | Run linter and write structured JSON diagnostics (does not fail exit code on warnings alone). |
| `--lint-strict` | Run linter and fail build (exit 1, diagnostics on `stderr`, ROM not written) on any configured lint diagnostic. |
| `--no-lint-strict` | Override `[lint] strict = true` from `z3dk.toml`. |
| `--lint-error` | Alias for `--lint-strict`; promotes all configured lint diagnostics to errors. |
| `--lint-error=<r1,r2>` | Promote specific comma-separated rule IDs (or `all`) to errors and fail build if any error triggers. |
| `--lint-m-width=<8\|16>` | Override default M accumulator width (bits) for lint decoding. |
| `--lint-x-width=<8\|16>` | Override default X/Y index width (bits) for lint decoding. |
| `--lint-no-unknown-width` | Disable `unknown-width`. |
| `--lint-no-branch` | Disable `branch-outside-bank`. |
| `--lint-no-org` | Disable `org-collision`. |

### Inline Suppressions

Peephole and source-level rules (K1–K3, K22–K23) honor inline comments on the
offending line:

```asm
STA SprMiscF ; lint: allow unindexed-slot-table
LDA.b SprXSpeed ; lint: allow forced-width-truncation
JSL Sprite_SpawnDynamically ; lint: allow spawn-result-unchecked
JSR Sprite_Foo_Draw ; lint: allow poof-guard-missing
pushpc ; lint: allow cross-file-pushpc-pullpc
```

(`spawn-unchecked` is also accepted as an alias for `spawn-result-unchecked`.)

---

## Native C++ Lint Rules (`src/z3dk_core/lint.cc`)

### Structural & 65816 Core Rules

| Rule ID (`--lint-error`) | Config Key | Default Severity | Description |
| :--- | :--- | :--- | :--- |
| `org-collision` | `warn_org_collision` | Error | Detects overlapping `org` written byte blocks in ROM address space. |
| `prohibited-memory-range` | `prohibited_memory_ranges` | Error | Flags any written block overlapping a configured prohibited SNES address range (inclusive start–end, optional reason). |
| `unauthorized-hook` | `warn_unauthorized_hook` | Warning | Flags writes outside freespace that are not listed in `LintOptions::known_hooks` (FastROM `$80` mirror bit normalized). |
| `bank-capacity` | `warn_bank_full_percent` | Warning | Warns when LoROM bank utilization exceeds the configured percentage threshold (`0` disables; `z3lsp` defaults to `95`). |
| `unknown-width` | `warn_unknown_width` | Warning | Flags immediate M/X instructions executed while M or X width state is unknown (e.g. after `PLP`/`RTI`); respects `; assume m:8\|16 x:8\|16` hints. |
| `branch-outside-bank` | `warn_branch_outside_bank` | Warning | Flags relative branch targets (`BRA`/`BRL`/`Bcc`) that wrap outside `$8000-$FFFF` in the current LoROM bank. |
| `stack-balance` | `warn_stack_balance` | Warning | Tracks exact 65816 push/pull byte counts using live M/X widths (`ByteRange` min/max intervals) across linear code up to `RTS`/`RTL`/`RTI`. Catches M16-push/M8-pull imbalances and underflows; stops cleanly at control-flow merges, callees, `TXS`/`TCS`, `XCE`, or ambiguous immediates. |
| `hook-return` | `warn_hook_return` | Warning | Flags known hook blocks (called via `JSL`/`JML`) that terminate with `RTS` instead of `RTL`. |
| `unused-symbols` | `warn_unused_symbols` | Warning | Reports global labels (excluding `_`-prefixed and `.` sublabels) that are never referenced. |

### Peephole & Source-Level Rules (K1–K3, K22–K23)

| Code | Rule ID | Config Keys | Default Severity | Description |
| :--- | :--- | :--- | :--- | :--- |
| **K1** | `unindexed-slot-table` | `warn_unindexed_slot_table`, `slot_table_ranges`, `slot_table_exempt` | Warning | Flags absolute/long WRAM accesses (`LDA`/`STA`/etc.) into configured per-slot tables without `,X` or `,Y` indexing (which silently touch only slot 0). `preset = "alttp"` populates vanilla 16-slot sprite tables; non-ALTTP projects supply `slot_table_ranges` directly. |
| **K2** | `forced-width-truncation` | `warn_forced_width_truncation` | Warning | Flags `.b`-suffixed memory instructions (excluding immediates and branches) whose resolved symbol or hex literal has low 16 bits `> $FF`, silently truncating to direct page `$00-$FF`. Resolves namespaced labels when suffixes are unambiguous. |
| **K3** | `spawn-result-unchecked` | `warn_spawn_unchecked`, `spawn_routines` | Warning | Flags `JSL` calls to configured spawn routines (default: `Sprite_SpawnDynamically`) whose returned slot in `Y` is used in a `,Y`-indexed store before testing failure (`BMI`/`BPL`/`BCS`/`BCC`, or `CPY` + `BEQ`/`BNE`). |
| **K22** | `poof-guard-missing` | `warn_poof_guard_missing` | Warning | Flags `*_Long` sprite entry points that invoke a `*Draw*` routine before `Sprite_CheckActive`/`Sprite_CheckIfActive` without checking `SprState` against `#$06` (unless `!DeathAnimation = 01`). |
| **K23** | `cross-file-pushpc-pullpc` | `warn_cross_file_pushpc` | Warning | Flags `pushpc`/`pullpc` directives that do not balance within the same source file (ignoring macro definitions), preventing PC leaks when files are toggled or reordered. |

---

## Retirement Matrix: `scripts/static_analyzer.py` & `scripts/oracle_analyzer.py`

Goal: keep `z3dk` a clean, domain-agnostic 65816 SNES SDK by moving every
general-purpose check into `src/z3dk_core/lint.cc` and ejecting game-specific
ROM tables/sentinels back to downstream project repositories.

### `scripts/static_analyzer.py`

| Legacy Python Check | Native C++ Replacement | Status | Notes / Remaining Gap |
| :--- | :--- | :--- | :--- |
| Immediate M/X unknown-width tracking | `unknown-width` (`warn_unknown_width`) | **Replaced** | Linear per-block tracking + `; assume` overrides are native. |
| Routine stack balance & push/pull pairing | `stack-balance` (`warn_stack_balance`) | **Replaced (linear)** | C++ tracks exact M/X transfer byte widths (`lint_test.cc` covers 23 width/stack cases). Multi-branch CFG stack joining remains a future CFG pass if needed. |
| Hook entry/exit M/X ABI contract checks (`hooks.json`) | *None yet* | **Gap (CFG pass)** | `z3asm --emit=hooks.json` already emits `expected_m/x`, `expected_exit_m/x`, `skip_abi`, and `rom.sha256`. Adding a C++ CFG M/X verifier over `hooks.json` retires `static_analyzer.py` completely. |
| Call graph / reachability / recursive calls / orphan code | *None* | **Optional / Non-lint** | Diagnostic exploration tool rather than a build-gating lint; can live in `z3disasm` or standalone tooling if still desired. |

### `scripts/oracle_analyzer.py`

| Legacy Python Bucket | Native C++ Replacement | Status | Notes / Retirement Action |
| :--- | :--- | :--- | :--- |
| `width_stack_imbalances` (M16 push / M8 pull corruption) | `stack-balance` (`warn_stack_balance`) | **Retired / Replaced** | Fully superseded by byte-range tracking in `lint.cc` + `z3dk_lint_test`. |
| `phb_plb_issues` (unbalanced `PHB`/`PLB`) | `stack-balance` (`warn_stack_balance`) | **Replaced (linear)** | `PHB`/`PLB` tracked as 1-byte pushes/pulls; branch-aware pairing is a minor CFG gap. |
| `hook_violations` (writes outside allowed hook/freespace regions) | `unauthorized-hook` + `org-collision` | **Replaced** | FastROM `$80` mirror bit normalized in `IsHookAddress()`. |
| `rtl_rts_issues` (hook returning `RTS` instead of `RTL`, JSL->RTS mismatch) | `hook-return` (`warn_hook_return`) | **Partially Replaced** | Direct hook `RTS` is native; cross-routine `JSL`->`RTS` / `JSR`->`RTL` target verification is a small follow-up check in `lint.cc`. |
| `mx_mismatches`, `hook_state_drift`, `hook_abi_issues`, `rep_without_sep` | `unknown-width` (`warn_unknown_width`) | **Partially Replaced** | Linear width checks are native; inter-procedural hook entry/exit M/X ABI CFG verification is the main remaining general-purpose C++ pass needed before deleting `static_analyzer.py` + `oracle_analyzer.py`. |
| `jsl_target_issues` (`JSL`/`JML` into unmapped/zeroed ROM bytes) | *None yet* | **Gap (small C++ check)** | General-purpose 65816 check over `AssembleResult::rom_data`; straightforward addition to `lint.cc`. |
| `sprite_table_overflow` (bank `$0D` `$0DB080-$0DB818` past `$F2`, pointer tables `$069283`/`$06865B`) | `prohibited_memory_ranges` (`z3dk.toml`) | **Move to Project Config** | Expressible declaratively as prohibited address ranges in the game's `z3dk.toml` (or game-specific CI); does not belong hardcoded in `z3dk`. |
| `hook_target_owner_issues` (module/bank ownership policy) | Downstream CI over `hooks.json` | **Move to Project Repo** | `z3asm --emit=hooks.json` now binds hooks to `rom.sha256` and emits `module`/`source`; game-specific bank ownership rules belong in the game repo. |
| `potential_hangs` (hardcoded `APU_SyncWait` address) & `color_issues` (`BedCutscene_ColorFix`) | *None (Oracle-specific)* | **Remove from SDK** | Hardcoded Oracle of Secrets addresses; delete with `scripts/oracle_analyzer.py` once Oracle migrates CI to `z3asm --lint-strict` + project-local checks. |
| Slot-table / `.b` truncation / spawn / poof / cross-file `pushpc` audits (K1–K3, K22–K23) | `unindexed-slot-table`, `forced-width-truncation`, `spawn-result-unchecked`, `poof-guard-missing`, `cross-file-pushpc-pullpc` | **Native in C++** | Previously required ad-hoc grep/Python scripts; now enforced natively via `z3asm --lint-strict` / `--lint-error`. |

### Deletion Checklist for Legacy Python Analyzers

`scripts/static_analyzer.py`, `scripts/oracle_analyzer.py`,
`scripts/oracle_analyzer_delta.py`, `scripts/oracle_analyzer_ci_delta.py`, and
`scripts/oracle_validate.py` can be deleted from `z3dk` once:
1. Downstream projects (e.g. Oracle of Secrets) update `z3dk.toml` to the
   validated schema and wire `z3asm --lint-strict` / `--lint-error=<rules>` in CI.
2. Any remaining general-purpose checks still relied upon in CI (hook entry/exit
   M/X ABI CFG verifier, `jsl_target_issues`, cross-routine `JSL`->`RTS`) are
   ported to `src/z3dk_core/lint.cc`.
3. Game-specific checks (`sprite_table_overflow` sentinels, `hook_target_owner`,
   `potential_hangs`, `color_issues`) are moved to project-local CI or replaced
   with `[lint.prohibited_memory_ranges]`.
