# Third-party notices

This project is built on [PS2Recomp](https://github.com/ran-j/PS2Recomp) (GPL-3.0) by Ran-j and contributors, and
is distributed under **GPL-3.0** (see `LICENSE`). Git history of the upstream project lists its authors.

- The 60/120 fps patch (`tools/overlays/un5_fps.cpppatch`) is generalised from the `ELF_60FPS` / `BTL_60FPS`
  codes of the "UN6 Functions" community cheat set. Credit to their authors.
- `ps2xRuntime/include/thirdparty/xxhash.h` is xxHash 0.8.3 by Yann Collet (BSD 2-Clause, license in the file
  header). It hashes textures the same way PCSX2 does, so PCSX2 HD texture packs load unchanged.
- `ps2xRuntime` and `ps2xStudio` bundle or fetch libraries with their own licenses (raylib, Dear ImGui, FFmpeg,
  etc.); see each component's license.

Nothing here is game content: Naruto Shippuden is the property of its respective owners (CyberConnect2,
Namco Bandai, Kishimoto/Shueisha/TV Tokyo). The game is recompiled from the user's own disc.
