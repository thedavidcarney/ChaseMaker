# ChaseMaker → IFTK: notes for the catalog issue

Written 2026-11-19. These are inputs for the issue to Noah's Claude. Nothing here
has been sent, published or added to the catalog.

## Catalog entry (tools/chasemaker.json, fields Noah sets)

```json
{
  "id": "chasemaker",
  "name": "ChaseMaker",
  "host": "ae",
  "channel": "release",
  "description": "Builds light chases in AE from per-light EXR passes (needs EXRDemux)."
}
```

- `name` must be `ChaseMaker`, with no space. `publish.py` renames the build to
  `<name>.aex` / `<name>.plugin`, and the file has always been `ChaseMaker.aex`.
  (The panel's own title is "Chase Maker", which is a separate thing.)
- Version: **0.9.2**, the latest GitHub release (tag `v0.9.2`). The IFTK zips
  repackage that release's binaries byte-for-byte. Nothing was rebuilt.
- Guide: `notes/iftk/chasemaker.md` → `guides/chasemaker.md`.
- Thumbnail: `notes/iftk/chasemaker.jpg` → `thumbnails/chasemaker.jpg`, final
  size 640×531 (approved by David 2026-11-19; copy as-is, no resize). Three
  labelled frames of chases on a neutral lightwall render.
- Builds: `release/iftk/ChaseMaker-0.9.2-win.zip` and `-mac.zip`, from
  `scripts/package_iftk.py 0.9.2 <unpacked release plugin>`. The Mac zip was
  made on the Mac with ditto, and the ad-hoc signature verifies after unzipping. Layout: `plugins/ChaseMaker.aex|.plugin` and
  `support/THIRD_PARTY_LICENSES.txt`. Already in the final layout, so `publish.py`
  should take them as ready zips.
- **Dependency:** ChaseMaker applies the `tdcarney EXRDemux` effect to every layer
  it builds. The catalog has no dependency field, and EXRDemux isn't in the
  catalog yet, so the two should ship together. EXRDemux has its own handover
  note.

## Old copies IFTK should find and remove

AE scans `Plug-ins` recursively, so a copy in any subfolder loads. Today
`aePluginDirs` (`core/hosts.js:112-117`) only checks the `NoSchmo` folders.

**Windows**
- `C:\Program Files\Adobe\Adobe After Effects <year>\Support Files\Plug-ins\ChaseMaker\ChaseMaker.aex`
  (plus `ChaseMaker.pdb` next to it). Every README since v0.9.0 gave this path,
  and the dev build deployed here until 2026-11-19 (2025 and 2026). Teammates
  will have 2025 and/or 2026.
- Possible hand-install variant: `...\Support Files\Plug-ins\ChaseMaker.aex` or
  any other subfolder of `Plug-ins` (users unzipping the old zip, which had the
  .aex at its top level).

**Mac**
- `/Applications/Adobe After Effects <year>/Plug-ins/ChaseMaker/ChaseMaker.plugin`.
  Every README since v0.9.0 gave this path (older ones named 2025 only).
- Same "any subfolder of `Plug-ins`" caveat.

Suggested approach (Noah decides): match by file name (`ChaseMaker.aex` /
`ChaseMaker.plugin`) anywhere under each AE's `Plug-ins` folder and the shared
MediaCore folder. An empty `ChaseMaker` folder left behind is harmless.

## Mac load check (2026-11-19)

v0.9.2 in AE 2026 on an Apple Silicon Mac: the plugin registered, the panel
opened, the Metal renderer started, and AE stayed responsive. That's from the
plugin's own load log. The full chase flow wasn't run on Mac, and David
accepted the load check as enough.

## Mac signing and quarantine

- The Mac build is ad-hoc signed (`codesign --sign -`), not notarized; `spctl`
  rejects it, which is expected. AE loads it once quarantine is cleared.
- IFTK strips quarantine after a normal install (`core/installer.js:156-158`).
  **Gap:** when the install needs the admin password, `run()` returns from
  `runElevatedMac` early (`installer.js:152`), so the xattr loop never runs, and
  `runElevatedMac` (`installer.js:83-101`) doesn't strip it either. A first
  install into a root-owned `/Applications/Adobe After Effects <year>/Plug-ins/`
  usually goes down that path. Whether the downloaded zip is quarantined at all
  depends on the app's download path. Worth checking on Noah's Mac, and adding
  `xattr -dr com.apple.quarantine` to the elevated script.

## Windows: shared MediaCore folder loads into every AE

IFTK installs into `C:\Program Files\Adobe\Common\Plug-ins\7.0\MediaCore\NoSchmo\`,
which every AE version loads, not just 2025/2026. ChaseMaker supports AE 2025 and
2026 only; 2024 support was dropped. A machine that still has AE 2023/2024
installed will load it there too. **Decided (David, 2026-11-19): no version
guard.** Nobody on the team should run AE 2024 or older; if they do, ChaseMaker
may fail to load or crash there. That's accepted. Optional for Noah: a
"min AE 2025" catalog field would keep the Mac per-version install out of older
AEs.

## What ChaseMaker writes outside its own files (safe on update and uninstall)

| What | Where |
|---|---|
| Preferences (contact-sheet zoom only) | Win `%APPDATA%\ChaseMaker\prefs.json`, Mac `~/Library/Application Support/ChaseMaker/prefs.json` |
| Sessions | inside the `.aep` (item comment), plus any `.chasemaker.json` the user exports |
| Built comps | inside the `.aep` (one `ChaseMaker` folder) |
| Diagnostic log | `%TEMP%` / `$TMPDIR` `chasemaker_load.log` |

None of this is in the zip, so an update never replaces it, and an uninstall
leaves only the tiny prefs file. The plugin has no self-update and no network
access.
