"""Make dist/Faceship.zip: the source code (git-tracked files only), Faceship.exe and START HERE.txt.

Never includes game files: only files committed to git go in (generated/, build/ and
anything made from a disc are ignored by git), and the zip is refused if anything that
looks like game data slipped in.
usage: python tools/make_faceship_zip.py <path to clang++.exe>
"""
import io, os, subprocess, sys, zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DIST = os.path.join(ROOT, "dist")
BANNED_EXT = (".dol", ".bin", ".wbfs", ".iso", ".rvz", ".gcz", ".wia", ".arc", ".szs", ".rarc",
              ".brstm", ".bcsv", ".bmd", ".bdl", ".btk", ".brk", ".bck", ".tpl", ".bti", ".bmp", ".png", ".wav", ".sav")
BANNED_DIRS = ("generated/", "build/", "textures/", "textures_dump/", "screenshots/", "cheats/")

def main():
    clang = sys.argv[1] if len(sys.argv) > 1 else "clang++"
    os.makedirs(DIST, exist_ok=True)
    exe = os.path.join(DIST, "Faceship.exe")
    subprocess.check_call([clang, "-O2", "-static", "-std=c++17", os.path.join(ROOT, "faceship", "faceship.cpp"), "-o", exe,
                           "-lole32", "-lshell32", "-lbcrypt", "-luuid", "-ladvapi32"])
    files = subprocess.check_output(["git", "ls-files", "-z"], cwd=ROOT).decode().split("\0")
    files = [f for f in files if f]
    bad = [f for f in files if f.lower().endswith(BANNED_EXT) or f.startswith(BANNED_DIRS)]
    if bad:
        sys.exit("Refusing to make the zip: these look like game files or build output: %s" % bad)
    out = os.path.join(DIST, "Faceship.zip")
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
        for f in files:
            z.write(os.path.join(ROOT, f), "Faceship/" + f)
        z.write(exe, "Faceship/Faceship.exe")
    print("%s: %d files, %.1f MB" % (out, len(files) + 1, os.path.getsize(out) / 1e6))

if __name__ == "__main__":
    main()
