# Contributing

This is a PS2 static-recompilation port of *Naruto Shippuden: Ultimate Ninja 5* built on PS2Recomp.
It ships **no game content**: you need your own legally obtained disc dump to build and run.

Rules for pull requests:

- Never commit game code, assets, disassembly or dumps (ELF, `.BIN`, VU microcode, generated `runner/*.cpp`,
  `vu1_jit_gen*`). Generated files are in `.gitignore` for that reason.
- Patches that touch game behaviour go in `ps2xRuntime/src/runner/un5_*.cpp` or `tools/overlays/*.cpppatch`,
  expressed as addresses plus your own logic.
- By contributing you agree your work is licensed under GPL-3.0.
