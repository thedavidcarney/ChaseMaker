#!/usr/bin/env python3
"""Write an IFTK-shaped build zip for this platform. Local only: never publishes.

    python scripts/package_iftk.py 0.9.3

Writes release/iftk/ChaseMaker-<version>-<win|mac>.zip with the layout
noschmo-catalog/docs/FORMAT.md asks for:

    plugins/ChaseMaker.aex          (Windows)
    plugins/ChaseMaker.plugin/...   (Mac, zipped with ditto: keeps the
                                     bundle's symlinks + code signature)
    support/THIRD_PARTY_LICENSES.txt

IFTK copies support/ to %APPDATA%\\NoSchmo\\chasemaker\\ (Win) or
~/Library/Application Support/NoSchmo/chasemaker/ (Mac). A loose top-level
file would be rejected, so the license goes there.

Run it on the machine that built the plugin: the Mac zip must be made on
the Mac. The validation below mirrors publish.py's validate_zip.
"""
import shutil, subprocess, sys, tempfile, zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
IS_MAC = sys.platform == "darwin"
PLATFORM = "mac" if IS_MAC else "win"
BUILD = ROOT / "build" / ("mac-arm64-release" if IS_MAC else "win-x64-release")
PLUGIN = BUILD / ("ChaseMaker.plugin" if IS_MAC else "ChaseMaker.aex")


def die(msg):
    sys.exit(f"package_iftk: {msg}")


def validate(path):
    names = zipfile.ZipFile(path).namelist()
    tops = {n.split("/")[0] for n in names if not n.startswith("__MACOSX")}
    bad = tops - {"plugins", "scripts", "support"}
    if bad:
        die(f"{path.name}: unexpected top-level entries {sorted(bad)}")
    want = "plugins/chasemaker.plugin/" if IS_MAC else "plugins/chasemaker.aex"
    if not any(n.lower().startswith(want) for n in names):
        die(f"{path.name}: no {want} inside")
    if IS_MAC and not any("_CodeSignature/" in n for n in names):
        die(f"{path.name}: bundle has no _CodeSignature (run codesign first)")
    if any("\\" in n for n in names):
        die(f"{path.name}: backslash in a zip entry name")
    return names


def main():
    # Optional second arg: an already-built ChaseMaker.aex / .plugin (e.g.
    # unpacked from a GitHub release zip) instead of the local build dir.
    if len(sys.argv) not in (2, 3):
        die("usage: package_iftk.py <version> [path/to/ChaseMaker.aex|.plugin]")
    version = sys.argv[1].lstrip("v")
    plugin = Path(sys.argv[2]).resolve() if len(sys.argv) == 3 else PLUGIN
    if plugin.name != PLUGIN.name:
        die(f"expected {PLUGIN.name}, got {plugin.name}")
    if not plugin.exists():
        die(f"build not found: {plugin}")
    out_dir = ROOT / "release" / "iftk"
    out_dir.mkdir(parents=True, exist_ok=True)
    out = out_dir / f"ChaseMaker-{version}-{PLATFORM}.zip"
    if out.exists():
        die(f"{out} already exists; delete it yourself if you mean to rebuild it")

    with tempfile.TemporaryDirectory() as tmp:
        stage = Path(tmp) / "stage"
        (stage / "plugins").mkdir(parents=True)
        (stage / "support").mkdir()
        shutil.copy2(ROOT / "THIRD_PARTY_LICENSES.txt", stage / "support")
        if IS_MAC:
            staged = stage / "plugins" / PLUGIN.name
            subprocess.run(["ditto", str(plugin), str(staged)], check=True)
            # IFTK's own test runs this on the unzipped bundle (same as EXRDemux).
            subprocess.run(["codesign", "-v", "--strict", "--deep", str(staged)], check=True)
            subprocess.run(["ditto", "-c", "-k", "--norsrc", str(stage), str(out)], check=True)
        else:
            shutil.copy2(plugin, stage / "plugins")
            with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
                for p in sorted(stage.rglob("*")):
                    z.write(p, p.relative_to(stage).as_posix())

    for n in validate(out):
        print("  " + n)
    print(f"wrote {out} ({out.stat().st_size:,} bytes)")


if __name__ == "__main__":
    main()
