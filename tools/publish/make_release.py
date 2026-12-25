"""Packs the Windows release: UN5-Recomp-v<version>-windows-x64.zip.

    python tools/publish/make_release.py <version> [--build out/build/x64-Release/ps2xRuntime] [--crt <VC redist CRT dir>]

Only what the program needs goes in: the two programs, the DLLs they load (found by walking their import tables), the
Microsoft runtime next to them (a PC without it would not start the game), the 100% save, the licences and a README.
Never the game's files (the build folder has an installed game/), settings or memory cards.
"""
import argparse, glob, hashlib, os, struct, zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
PROGRAMS = ("ps2EntryRunner.exe", "UN5Launcher.exe")
README = """UN5-Recomp {v} - Naruto Shippuden: Ultimate Ninja 5 on PC
https://github.com/zMath3usMSF/UN5-Recomp

ENGLISH
1. Extract this whole folder anywhere (not inside "Program Files").
2. Run UN5Launcher.exe and choose the ISO of your own disc: European PAL release, SLES-55605.
3. Wait for the installation and press PLAY. In the game, F1 opens the settings.
You need about 6 GB of free space, 64-bit Windows 10 or 11 and a graphics card with OpenGL 3.3 or newer.
The game's disc is not included. 60 / 120 fps and widescreen are experimental.

PORTUGUES
1. Extraia esta pasta inteira em qualquer lugar (menos em "Arquivos de Programas").
2. Abra o UN5Launcher.exe e escolha a ISO do seu proprio disco: versao europeia PAL, SLES-55605.
3. Espere a instalacao e aperte JOGAR. No jogo, F1 abre as opcoes.
Precisa de uns 6 GB livres, Windows 10 ou 11 de 64 bits e placa de video com OpenGL 3.3 ou mais novo.
O disco do jogo nao vem junto. 60 / 120 fps e widescreen sao experimentais.

Licence: GPL-3.0 (LICENSE.txt). Other components: THIRD-PARTY-NOTICES.md and the licenses folder.
"""


def imports(path):
    d = open(path, "rb").read()
    pe = struct.unpack_from("<I", d, 60)[0]
    sections, opt = struct.unpack_from("<H", d, pe + 6)[0], struct.unpack_from("<H", d, pe + 20)[0]
    o = pe + 24
    table = [struct.unpack_from("<IIII", d, o + opt + 40 * i + 8) for i in range(sections)]

    def off(rva):
        return next(raw + rva - va for vs, va, rs, raw in table if va <= rva < va + max(vs, rs))

    for directory, step, name in ((1, 20, 12), (13, 32, 4)):  # imports, delayed imports
        rva = struct.unpack_from("<I", d, o + 112 + 8 * directory)[0]
        at = off(rva) if rva else None
        while at and struct.unpack_from("<I", d, at + name)[0]:
            n = off(struct.unpack_from("<I", d, at + name)[0])
            yield d[n:n + 80].split(b"\0")[0].decode()
            at += step


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("version")
    ap.add_argument("--build", default=os.path.join(ROOT, "out/build/x64-Release/ps2xRuntime"))
    ap.add_argument("--crt", default=(sorted(glob.glob("C:/Program Files*/Microsoft Visual Studio/*/*/VC/Redist/MSVC/*/x64/*.CRT")) or [""])[-1])
    ap.add_argument("--out", default=os.path.join(ROOT, "out/release"))
    a = ap.parse_args()
    here = {f.lower(): os.path.join(a.build, f) for f in os.listdir(a.build) if f.lower().endswith((".dll", ".exe"))}
    crt = {f.lower(): os.path.join(a.crt, f) for f in os.listdir(a.crt)}
    files, todo = {}, list(PROGRAMS)
    while todo:
        f = todo.pop()
        src = here.get(f.lower()) or crt.get(f.lower())
        if not src or os.path.basename(src) in files:
            continue
        files[os.path.basename(src)] = src
        todo += imports(src)
    save = os.path.join(ROOT, "ps2xRuntime/res/save100")
    for base, _, names in os.walk(save):
        for n in names:
            p = os.path.join(base, n)
            files["save100/" + os.path.relpath(p, save).replace("\\", "/")] = p
    files["LICENSE.txt"] = os.path.join(ROOT, "LICENSE")
    files["THIRD-PARTY-NOTICES.md"] = os.path.join(ROOT, "THIRD-PARTY-NOTICES.md")
    deps = os.path.join(ROOT, "out/deps_local/raylib-5.5")
    for name, p in (("raylib", deps + "/LICENSE"), ("glfw", deps + "/src/external/glfw/LICENSE.md"),
                    ("imgui", os.path.join(a.build, "../_deps/imgui-src/LICENSE.txt"))):
        files["licenses/%s.txt" % name] = p
    texts = os.path.join(ROOT, "tools/publish/licenses")
    for n in os.listdir(texts):
        files["licenses/" + n] = os.path.join(texts, n)
    os.makedirs(a.out, exist_ok=True)
    top = "UN5-Recomp-v%s" % a.version
    out = os.path.join(a.out, top + "-windows-x64.zip")
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        z.writestr(top + "/README.txt", README.format(v=a.version).replace("\n", "\r\n"))
        for name in sorted(files):
            z.write(files[name], top + "/" + name)
            print("%11d %s" % (os.path.getsize(files[name]), name))
    data = open(out, "rb").read()
    print("%s\n%d bytes\nSHA-256 %s" % (out, len(data), hashlib.sha256(data).hexdigest()))


main()
