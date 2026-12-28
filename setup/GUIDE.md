# Recompiling a new game

For a person or an LLM working on a game. There are two ways: the generic setup (`setup.c`, the repetitive part) and
the tools by hand. **The setup is experimental and has not been run yet**: it compiles, but no game has been built
with it from start to end.

## The rule

- A fix that helps any game goes to the fork (`ps2xRecomp`, `ps2xRuntime`, ...).
- A fix that only one game needs goes to its profile, `profiles/<SERIAL>/`.
- A profile holds no code, data or art from the game.

## With the setup

Build the kit once (Linux with mingw-w64): `sh setup/make_kit.sh <out folder>`; the variables it needs are at the top of
the script. In the kit folder, run `PS2RecompPlus-Setup.exe`, give it a `.iso` and an empty game folder.

Without clicks (scripts, LLM agents): write `PS2RecompPlus-Setup.ini` beside the exe and run it with `--auto`.

```ini
[setup]
iso=C:\games\game.iso
dest=C:\games\built
compiler=
keep=1
```

Exit code: 0 built, 1 failed, 2 a field is missing or wrong. An empty `compiler` downloads MinGW-w64 once.

The logs are in `<game folder>\logs`. Read `report.md` first: it names the step that stopped and where to fix it.

| Step | Log | Usual cause | Where the fix goes |
|---|---|---|---|
| read the disc | `setup.log` | not a plain `.iso` of a PS2 game | convert the image |
| map the program | `2-analyze.log` | analyzer cannot read the ELF | fork (`ps2xAnalyzer`) |
| generate C++ | `3-recompile.log` | unhandled instruction: often data read as code | profile (function map, stubs); fork if a real instruction is missing |
| compile | `4-compile.log` | the recompiler wrote invalid C++, or a wrong function boundary | fork (`ps2xRecomp`) or profile |
| link | `5-link.log` | undefined reference: missing stub or function not emitted | fork (runtime) or profile |
| run | `log.txt` in the game folder | see below | both |

Change something, run again: steps whose input did not change are kept.

## The profile

`profiles/<SERIAL>/`, created on the first run:

- `config.toml`: the analyzer's result. `stubs = ["name@0x00100000", ...]`, `skip = [...]`, and instruction patches:
  ```toml
  [patches]
  instructions = [ { address = "0x00100000", value = "0x00000000" } ]
  ```
  `input`, `output` and `ghidra_output` are replaced by the setup.
- `functions.csv` (optional): function map exported from Ghidra with
  `ps2xRecomp/tools/ghidra/ExportPS2Functions.java` (Ghidra needs the Emotion Engine extension). On retail games
  this is usually worth doing before fixing functions one by one.
- `*.cpp` (optional): overrides, registered with `PS2_REGISTER_GAME_OVERRIDE` (`ps2xRuntime/include/game_overrides.h`)
  and matched by ELF name, entry point and CRC32. Code loaded at run time (overlays) needs an overlay resolver
  (`PS2Runtime::setOverlayResolver`) and its own recompilation; the setup does not do that yet. `report.md` lists
  other program files found in the disc's root folder.
- `NOTES.md`: what works, what does not, and why each change exists.

## By hand

1. Copy the boot program named in `SYSTEM.CNF` (`BOOT2`) out of the disc.
2. `ps2_analyzer game.elf config.toml`
3. `ps2_recomp config.toml`
4. Move the generated `.cpp` files to `ps2xRuntime/src/runner` and the two generated headers to the include folder.
   Do not commit them.
5. Build `ps2EntryRunner` with CMake and run `ps2EntryRunner <game.elf> <disc.iso>`.

## When it builds but does not run

Building proves little. Start the game, then search `log.txt` for `missing-target` (a jump to an address with no
function), `Unimplemented PS2` (stub or syscall), `[Syscall TODO]`, `[function-table]` and `[IOP/RPC trace:unhandled]`.
The setup copies these to the report on its next run. A black screen, wrong graphics or broken sound may leave nothing
in the log: someone has to look at the game. Fix one cause at a time, the first one first.

## Limits of the setup

Only `.iso` images; only the boot program is recompiled; game folder and setup path without accented characters;
at least 8 GB free; a game that builds may still not be playable.
