ChaseMaker (catalog id `chasemaker`, an AEGP panel, `ChaseMaker.aex` / `ChaseMaker.plugin`) has the same problem. Here is every place an old copy can be:

**Windows**
- `{ae}/Plug-ins/ChaseMaker/ChaseMaker.aex`, i.e. `C:\Program Files\Adobe\Adobe After Effects <year>\Support Files\Plug-ins\ChaseMaker\`. Every README since v0.9.0 gave this path, and our CMake post-build deployed there (AE 2025, later 2025 + 2026). A `ChaseMaker.pdb` may sit next to it.
- `{ae}/Plug-ins/ChaseMaker.aex`: the old Windows release zip had the .aex at its top level, so some people may have dropped it straight into `Plug-ins\`.

**Mac**
- `{ae}/Plug-ins/ChaseMaker/ChaseMaker.plugin`, i.e. `/Applications/Adobe After Effects <year>/Plug-ins/ChaseMaker/`. Every README gave this path (the older ones named 2025 only).
- `{ae}/Plug-ins/ChaseMaker.plugin`, same caveat as Windows.

With the `legacy_dirs` idea, that would be:

```json
"legacy_dirs": ["{ae}/Plug-ins", "{ae}/Plug-ins/ChaseMaker"]
```

ChaseMaker was never put in the shared MediaCore folder by hand, so `{shared}` isn't needed for it.

**David is very nervous about IFTK deleting files on teammates' machines**, so for these legacy folders (which IFTK didn't write), please keep it as cautious as you think is right. Some ideas, your call:
- Touch only the exact plugin file (`ChaseMaker.aex` / `ChaseMaker.plugin`), never a folder that still has anything else in it.
- Show the user the exact paths and ask before removing anything, rather than doing it silently on install.
- Move them aside (e.g. into a dated backup folder under `NoSchmo`) instead of deleting, so a wrong match can be undone.
- Leave a stray `ChaseMaker.pdb` and empty folders alone; they're harmless.

David will test it the same way, on his Windows machine, which has v0.9.2 hand-installed in both `AE 2025` and `AE 2026\Support Files\Plug-ins\ChaseMaker\`. Expected result: ChaseMaker shows as "Installed by hand" before the install, and afterwards only `MediaCore\NoSchmo\ChaseMaker.aex` is left.

**Side note, possibly a separate bug (Mac):** `run()` in `core/installer.js` returns from `runElevatedMac` at line 152, before the `xattr -dr com.apple.quarantine` loop at lines 156-158, and the elevated shell script doesn't clear quarantine either. A first install into a root-owned `/Applications/Adobe After Effects <year>/Plug-ins/` needs the password, so it takes that path. If the downloaded files carry quarantine, ad-hoc-signed plugins (ChaseMaker, EXRDemux) won't load after that first install. Adding `xattr -dr com.apple.quarantine <dst>` to the elevated script would cover it.
