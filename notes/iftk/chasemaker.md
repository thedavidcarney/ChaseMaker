# ChaseMaker

Builds light chases from per-light EXR passes: it works out where each light sits in frame, generates a set of chases, and builds them as AE comps. Reach for it when a scene is rendered as separate lightgroups and you need chases fast.

**Find it:** Window > Chase Maker

## Quick start

1. Drop a multilayer EXR (or PNGs, stills, movie clips) onto the panel, or select footage in the Project panel and click **Add active project item**.
2. In **Sources**, click **Generate chases** for the standard five, then tune them on the **Review** tab.
3. Click **Build checked in AE** (or **Build all chases**). Comps land in a **ChaseMaker** folder at the project root.

## Settings

| Setting | What it does |
|---|---|
| **Sources tab** | |
| Exclude them | Unticks passes whose names look like world, ambient or HDRI. |
| Project FPS | Frame rate for every preview and build. Auto from the active comp; edit to pin it. |
| Animation | Per source: on = rendered animation, built as a seamless loop. Off = stills. |
| Dedupe layers by name | Treats same-named layers from different sources as one light. |
| Whole scene | Generate from every light, or untick and pick tag groups. |
| Generate chases | Makes LR (left to right), BT (bottom to top), CO (center out), 3 Step Chase and Random, all seamless loops. |
| **Staging tab** | |
| On | Includes or excludes a light. Filter by name with Exclude/Include matching. Lights from every source sort as one list. |
| Sort by | Order lights by Centroid, Hotspot, Brightness, Radial Sweep, Distance from Center or Random. |
| Bind selected together | Right-click: lights that always fire as one. |
| **Review tab** (one card per chase) | |
| Zoom | How many cards per row. |
| Hit | Hit 15/30/60/90: how long a light stays lit and its shape. |
| … lit | Random only: how many lights are lit at once. |
| next after … f | Frames until the next light (LR/BT/CO) or group (3 Step) fires. LR/BT/CO default by hit (3/3/8/12 f for Hit 15/30/60/90), 1 f to 75% of the hit; changing the hit resets it. The loop is lights × this. |
| Centroid / Hotspot / Peak | Where a light counts as being: its whole spread, its bright core, or its brightest pixel. |
| **Chase tabs** | |
| Template | Left to Right, Top to Bottom, Center Out (mirrored pairs from the middle), 3 Step Chase (three beats), Random (seamless scatter), Custom. |
| Opacity peak / floor | How bright a light gets on a hit, and where it rests between hits. |
| Gamma peak / base | The gamma envelope of each hit. |
| **Toolbar** | |
| Split Lightgroups on Export | One comp per lightgroup, plus an assemble comp that stacks them with Lighten. |
| Export file / Import file | Saves or loads a .chasemaker.json. The session already saves inside the .aep. |

## Tips

- Install **EXRDemux** from IFTK too. Without it the comps build but every light layer renders wrong; the panel warns you.
- Rebuilding never overwrites: comps get _v02, _v03, and so on.
- Edit stages in a chase tab (drag, right-click Bind) and the chase switches to manual. **Reset to auto** puts it back.
- A whole build is one undo step in AE.
