# MVP TODO

Open work for the MVP on `simplified_implementation`. Each entry has the date it was added. When an item is done, it moves to [completed_fixes.md](completed_fixes.md) with the date it was completed. The old code's list is `ephemeral_docs/TODO.md`.

## Build and test commands

**Added:** 2026-12-09

Document, next to the CMake files, the commands that build and test the MVP: the macOS toolchain settings, the `lint` target (A34), the ASan and UBSan build, the TSan build, and how to run the U, S, W and X tests ([MVP_tests.md](MVP_tests.md)). Write them once the MVP sources build.

## Markdown lint in the MVP documents

**Added:** 2026-12-09

`MVP_architecture.md`: pseudo-code fences have no language tag (use `text`), and several tables are flagged for pipe spacing (MD040, MD060). Cosmetic.

## `.claude/AGENTS.md` points at the old guidelines

**Added:** 2026-12-09

`.claude/AGENTS.md` names `src/external_docs/coding_guidelines.md`. On this branch the rules are [MVP_coding_guidelines.md](MVP_coding_guidelines.md); decide whether AGENTS.md should point there.

## `lint` has no compile commands for the MVP sources before Phase 6

**Added:** 2026-12-09

The `lint` target runs clang-tidy with `-p` on the build's `compile_commands.json`, but until `lib.c` exists the MVP `.c` files are compiled only by being `#include`d into `mvp_unit.c`, so they have no entries of their own. In Phase 1, either lint `mvp_unit.c` (which pulls them in) or give clang-tidy the include paths directly.
