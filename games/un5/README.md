# games/un5 -- Naruto Shippuden: Ultimate Ninja 5 (PS2, PAL, SLES-55605)

This directory holds only metadata. **No game code, assets or media are stored in this repository.**

| File | What it is |
| --- | --- |
| `config.toml` | Recompiler config (stub bindings and function addresses, exported from Ghidra). |
| `functions.csv` | Function map of the executable: start, end, size. Functions have neutral names (`FUN_<address>`). |
| `vu1_programs.json` | The VU1/VU0 microcode images the game uses, as *(source file, offset, length)* segments of **your own** disc files, plus their hashes. |
| `vu1_programs.py` | Cuts those segments out of your `SLES_556.05` and `PRG/{ADV,BTL,ETC}.BIN`, verifies the hashes and runs `ps2xRuntime/tools/gen_vu1.py`. |

## Building the VU1 recompiler tables (optional, faster rendering)

```
python games/un5/vu1_programs.py --elf <SLES_556.05> --prg <PRG dir>
```

This writes `ps2xRuntime/src/lib/vu/vu1_jit_gen.inc` and `vu1_jit_gen_*.cpp` (git-ignored). Without them the
runtime still builds and runs the VU interpreter instead. The script refuses to continue if a file's sha256 or an
image hash differs from the manifest (wrong region/version of the game).

Words the game writes into microcode at run time are not on the disc; the manifest stores those few 8-byte words
(`patch`) so the images match what the runtime sees.

## Recompiling the game

`ps2_recomp games/un5/config.toml` with `input` pointing at your own `SLES_556.05` generates the C++ for
`ps2xRuntime/src/runner/` (git-ignored). `ps2xRuntime/src/runner/un5_overrides.cpp` and `un5_fps.cpp` are the
hand-written part and are tracked.
