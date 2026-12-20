# M.O.R.W.H.A — Young Children Dependencies & Ecosystem Guide

M.O.R.W.H.A synthesizes young children (`AgeBracket::Child` / `mkid`) and matures them into adults (`mkid grow` / `GrowUpMortal`) across all three major Skyrim child ecosystems: **Vanilla**, **RS Children**, and **TK / Simple Children**.

> **Pick exactly one child ecosystem** per load order. Do **not** mix RS Children with TK Children, Simple Children, or Kidmer — they use incompatible head/body meshes and normal-map spaces (`996v` model-space vs `1,211v` tangent-space).

---

## 1. Shared Prerequisites (All Ecosystems)

### Required for All Young Children
- **[SKSE64](https://www.nexusmods.com/skyrimspecialedition/mods/30379)** *(SE 1.5.97 or AE 1.6.x)*
- **[Address Library for SKSE Plugins](https://www.nexusmods.com/skyrimspecialedition/mods/32444)**
- **[Dynamic Persistent Forms REthinked (DPF RE)](https://www.nexusmods.com/skyrimspecialedition/mods/183427)** (`DPF.dll` + uncompacted, non-ESL `DPF.esp`)
- **[Face Discoloration Fix](https://www.nexusmods.com/skyrimspecialedition/mods/42441)** (`FaceGenFixes.dll`)

### Additional Requirements for Tier-2 Beast Chimera Young Children (`Man/Mer × Khajiit/Argonian`)
- **M.O.R.W.H.A - Hybrid Skin Stencils** (`MORWHA_SkinStencils_v1.1.0.zip`) — ships `28` dedicated young-child `.mrst` stencils covering both Vanilla/TK (`1,211v` tangent-space `_n.dds`) and RS Children (`996v` model-space `_msn.dds`) faces, bodies, and hands.
- **[XP32 Maximum Skeleton Special Extended (XPMSSE)](https://www.nexusmods.com/skyrimspecialedition/mods/1988)** — supplies `TailBone01`–`TailBone05` on standard `skeleton.nif` / `skeleton_female.nif` (used by Vanilla, TK, Simple Children, and Kidmer). *(Custom child skeletons like RS Children's `skeletonkids.nif` are patched automatically at startup — see Ecosystem #2.)*
- **[RaceMenu](https://www.nexusmods.com/skyrimspecialedition/mods/19080)** (`skee64.dll`) — required for extended `BGSHeadPart` slots (cat ears & horns) on children and adults.
- **Optional Beast Feature Packs** *(same mods as adults — see [CHIMERA_REQUIREMENTS.md](CHIMERA_REQUIREMENTS.md))*:
  - Cat Ears: **[Chooey's Dint Ears Edit](https://www.nexusmods.com/skyrimspecialedition/mods/133451)** (`ChooeyDintEarsEdit.esp`)
  - Reptilian/Dragon Horns: **[Horns Aplenty](https://www.nexusmods.com/skyrimspecialedition/mods/41022)** (`NK_HornSlider.esp`) and/or **[Wearable Horns - SE](https://www.nexusmods.com/skyrimspecialedition/mods/54531)** (`PraedysHorns.esp`)
  - Slit Beast Eyes: **[Feral Eyes](https://www.nexusmods.com/skyrimspecialedition/mods/73325)** / **[The Eyes Of Beauty SSE](https://www.nexusmods.com/skyrimspecialedition/mods/16185)**
  - Sharp Beast Teeth: **[BnP - Teeth Overhaul](https://www.nexusmods.com/skyrimspecialedition/mods/84288)** + **[RSV - Teeth Variance](https://www.nexusmods.com/skyrimspecialedition/mods/81668)** *(texture swap works on canonical child mouths; standalone adult sharp-teeth headpart meshes are automatically skipped on children)*

---

## 2. Ecosystem Comparison at a Glance

| Feature | Vanilla Children | RS Children Ecosystem | TK / Simple Children Ecosystem |
| :--- | :--- | :--- | :--- |
| **3D Facial Morph Genetics (`chargen.tri`)** | No *(vanilla child heads are static)* | **Yes** *(native `996v` or High Poly `3,832v` morphs)* | **Yes** *(TK `1,211v` morphs, auto-bound to Kidmer)* |
| **Human (`Man`) Children** | Built-in (`Skyrim.esm`) | Built-in (*RS Children Overhaul*) | Built-in (*TK Children* / *Simple Children*) |
| **Elf & Orc (`Mer`) Children** | Optional (*Kidmer*) | **1-mod add-on** (*RS Elven & Beast Children*) | Optional (*Kidmer* + *Charming Children*) |
| **Khajiit & Argonian (`Beast`) Children** | Optional (*BeastHHBB*) | **1-mod add-on** (*RS Elven & Beast Children*) | Optional (*BeastHHBB*) |
| **Tier-2 `Man × Beast` Hybrid Children** | **Yes** (`hum_child_van_*`) | **Yes** (`hum_child_rsc_*`, auto-spliced tail bones) | **Yes** (`hum_child_van_*`) |
| **Tier-2 `Mer × Beast` Hybrid Children** | With *Kidmer* | With *RS Elven & Beast Children* | With *Kidmer* |
| **Child Normal-Map Space** | Tangent-space (`_n.dds`) | Model-space (`_msn.dds`) | Tangent-space (`_n.dds`) |
| **Best For** | Zero extra child mods / minimalist lists | Cleanest all-10-races setup | Modernized face detail + Simple/TK modlists |

---

## 3. How Race Coverage & Fail-Closed Rules Work

Vanilla `Skyrim.esm` only includes **4 Human (`Man`) child races**: Nord, Imperial, Breton, and Redguard. It does **not** ship Altmer, Dunmer, Bosmer, Orsimer, Khajiit, or Argonian child races.

M.O.R.W.H.A indexes every installed child race at startup (`kDataLoaded`) and resolves parent pairings cleanly:
- **`Man × Man`**: Always works in all 3 ecosystems.
- **`Man × Beast` (Tier-2 default)**: Pins to the `Man` parent's child race and applies Tier-2 hybrid fur/scale skin, tail, ears/horns, and slit eyes — **works without a Beast child race pack**.
- **`Man × Mer`**: If a Mer child pack is installed, rolls 50/50 between `Man` and `Mer` child races; if no Mer child pack is installed, falls back cleanly to the `Man` parent's child race while keeping parental genetics.
- **`Mer × Beast` (Tier-2 default)**: Pins to the `Mer` parent's child race — requires an installed **Mer child pack** (fails closed cleanly if none is installed).
- **Pure `Mer × Mer` / `Orc × Orc`** (or explicit Mer child spawn): Requires an installed **Mer/Orc child pack** — fails closed instead of spawning a round-eared human child.
- **Pure `Beast × Beast`** (`Khajiit × Khajiit`, `Argonian × Argonian`, `Khajiit × Argonian`) or explicit Beast child spawn: Requires an installed **Beast child pack** — fails closed otherwise.

### Automatic Startup Protections (All 3 Ecosystems)
At `kDataLoaded`, M.O.R.W.H.A automatically handles the most common child-mod edge cases in RAM:
- **Playable-child recognition (read-only on third-party races)**: M.O.R.W.H.A detects both standard `kChild` races and Playable-Child overhauls (such as *RS Children* Playable or *RS Elven and Beast Children*) for its own synthesis catalog without modifying third-party `TESRace` flags or shared skins.
- **The New Gentleman (`TNG`) safety on MORWHA children**: Automatically tags MORWHA-spawned child `TESNPC`s with `TNG_Ignored` + `TNG_Excluded` (and MORWHA's own runtime-cloned child skins with `TNG_Ignored`) and strips `Slot 52` (`kModPelvisSecondary`) addons from MORWHA child NPCs. Third-party race/overhaul compatibility with TNG or other frameworks remains controlled by your load order's own patches.
- **Automatic `.tri` morph binding**: Detects child `kFace`/`kEyes`/`kMisc` head parts lacking a `kChargenMorph` `.tri` (such as *Kidmer*) and binds the installed human child `chargen.tri` whenever vertex topology matches.
- **Diffuse-compensated hair tinting**: Automatically compensates dark or warm-tinted child hair diffuses (such as `Vanilla Hair - Salt and Wind`'s `HairLong.dds`) so a child's hair color matches their parents and their grown-up adult self.
- **Boy vs. girl facial structure & clean skin**: Applies subtle sex-aware jaw/chin/brow proportions so sons and daughters look distinct even on unisex child head meshes, and weights clean skin (~84%) over freckles (~16%) while excluding rough/dirty head variants.

---

## 4. Ecosystem Guides

### Ecosystem 1: Vanilla Children

Use this setup if you do not run any child visual overhaul.

#### Dependencies
| Role | Mod | Plugin(s) | Required? |
| :--- | :--- | :--- | :--- |
| **Human (`Man`) Children** | Base Game (`Skyrim.esm`) | `Skyrim.esm` | Built-in |
| **Elf & Orc (`Mer`) Children** | [Kidmer - Adoptable Elf Children](https://www.nexusmods.com/skyrimspecialedition/mods/949) | `Kidmer - Adoptable Elf Children 1_2.esp` | Optional *(needed for pure Mer/Orc & `Mer × Beast` kids)* |
| **Khajiit & Argonian Children** | [BeastHHBB - Adoptable Beast Children](https://www.nexusmods.com/skyrimspecialedition/mods/38480) *(Optional File)* | `BeastHHBB - Adoptable Beast Children.esp` | Optional *(needed for pure Beast kids)* |

#### Behavior & Limitations
- **No 3D face sculpting on young children**: Vanilla `Skyrim.esm` child head meshes do not ship a `childheadchargen.tri` file (`dynamicChargenTri = 0`). Vanilla children still inherit **skin color, hair color, hairstyle, eye color, height, weight, and Tier-2 chimera hybrid skins/tails/ears/horns**, while keeping the vanilla child head shape.
- **Full genetics unlock on growth**: Stored parent provenance and seeds are preserved — running `mkid grow` (or `GrowUpMortal`) synthesizes the full 3D parental facial structure onto their adult head automatically.
- **Hybrid Skins**: Uses MORWHA's `hum_child_van_*` tangent-space stencils automatically (`childUv=[F=van, M=van]`).

---

### Ecosystem 2: RS Children Ecosystem *(Recommended for All-10-Races Support)*

The cleanest single-ecosystem setup if you want full 3D facial morph genetics across **all 10 vanilla races** (Man, Mer, Orc, Khajiit, and Argonian children) with a consistent art style.

#### Dependencies & Load Order
Install in this exact order (lower items win file conflicts in MO2 / Vortex):

| Order | Role | Mod | Plugin(s) | Required? |
| :--- | :--- | :--- | :--- | :--- |
| **1** | **Base Overhaul (Man Children + `996v` Morphs)** | [RS Children Overhaul](https://www.nexusmods.com/skyrimspecialedition/mods/2650) | `RSkyrimChildren.esm`, `RSChildren.esp` | **Required** |
| **2** | **Mer, Orc, Khajiit & Argonian Children** | [RS Elven and Beast Children](https://www.nexusmods.com/skyrimspecialedition/mods/24901) | `RSChildren.esp` *(replaces base `RSChildren.esp`; keep `RSkyrimChildren.esm` enabled)* | Recommended *(unlocks all 10 races)* |
| **3** | **Optional High Poly Child Head (`3,832v` Morphs)** | [The Younglings - High Poly - RS Children](https://www.nexusmods.com/skyrimspecialedition/mods/179853) | `RSChildrenHP.esp` | Optional *(upgrades Man RS Children to `3,832v` High Poly head, eyes & brows)* |
| **4** | **Modlist Patches** | Your RS Children NPC / quest patches *(e.g. AI Overhaul, USSEP, etc.)* | Patch `.esp`s | As needed by your load order |

#### Setup Notes & Automatic MORWHA Integration
- **High Poly Child Head Auto-Detection (*The Younglings* & similar add-ons)**: M.O.R.W.H.A structurally detects add-on high-poly child headpart plugins (`FRTRI003` `chargen.tri` `>= 2,000` vertices, e.g., `3,832v` `0RCOChildHeadNordHP` + matched HP eyes & brows) into a dedicated child `HighPolyHead` topology pool (`childHPH ready > 0` in `MORWHA.log`), sharing RS Children's mouth, child hairs, and `hum_child_rsc_*` model-space hybrid skin stencils while keeping Mer/Orc/Beast child races cleanly on their `996v` pool. *(Note: `The Younglings`'s custom KS hairs are baked into vanilla NPC `FaceGeom` NIFs rather than registered as `HDPT`s, so MORWHA-spawned kids pick from RS Children's `kHair` pool or any installed child-exclusive `kHair` `HDPT` pack.)*
- **Playable vs. Non-Playable FOMOD**: Both options in *RS Children Overhaul* (and *RS Elven and Beast Children*, which strips `kChild` to make child races playable) are recognized by M.O.R.W.H.A for child synthesis without modifying third-party `TESRace` flags; M.O.R.W.H.A applies `TNG_Ignored` + `TNG_Excluded` directly onto its own spawned child `TESNPC`s.
- **Automatic Child Tail-Bone Splicing**: RS Children ships custom child skeletons (`skeletonkids.nif`) that lack `TailBone01`–`TailBone05`. At `kDataLoaded`, M.O.R.W.H.A automatically splices `TailBone01`–`TailBone05` into a loose VFS override (creating a `.morwha_orig` backup if a loose file already exists) and patches any pre-cached `BSModelDB` prototype in RAM — so animated Khajiit/Argonian tails work on the **very first launch** without restarting.
- **Model-Space Hybrid Skins**: M.O.R.W.H.A detects RS Children's `996v` mesh and `_msn.dds` maps (`childUv=[F=rsc, M=rsc]`) and binds its dedicated `hum_child_rsc_*` stencils automatically.
- **Do Not Mix**: Do not install *TK Children*, *Simple Children*, or *Kidmer* alongside RS Children.

---

### Ecosystem 3: TK / Simple Children Ecosystem

Recommended if your modlist uses **Simple Children** or **TK Children** (`1,211v` tangent-space child heads with full dynamic FaceGen morphs).

#### Option 3A — Simple Children + TK Children *(Recommended)*
Install in this exact order (lower items win file conflicts in MO2 / Vortex):

| Order | Role | Mod | Plugin(s) | Required? |
| :--- | :--- | :--- | :--- | :--- |
| **1** | **Dynamic `1,211v` FaceGen Morphs (`.tri`)** | [TK Children](https://www.nexusmods.com/skyrimspecialedition/mods/5916) | Assets/meshes only *(disable `TKChildren.esm`/`TKChildren.esp` when using Simple Children)* | **Strongly Recommended** *(unlocks 3D facial genetics on Simple Children & Kidmer)* |
| **2** | **Modern Child Heads, Eyes & Hairs** | [Simple Children](https://www.nexusmods.com/skyrimspecialedition/mods/22789) | `SimpleChildren.esp`, `FacegenForKids.esp` | **Required** |
| **3** | **USSEP / AI Overhaul ILS Fix** | [Infinite Loading Screen FIX (USSEP 4.1.8 - Simple Children Patch)](https://www.nexusmods.com/skyrimspecialedition/mods/39517) **or** [Simple Children and AI Overhaul Esp Replacer](https://www.nexusmods.com/skyrimspecialedition/mods/65145) | Patch / replacement `FacegenForKids.esp` | **Required if using USSEP 4.1.8+ / AI Overhaul** |
| **4** | **Elf & Orc (`Mer`) Children** | [Kidmer - Adoptable Elf Children](https://www.nexusmods.com/skyrimspecialedition/mods/949) | `Kidmer - Adoptable Elf Children 1_2.esp` | Optional *(needed for pure Mer/Orc & `Mer × Beast` kids)* |
| **5** | **Simple Children Styling for Kidmer** | [Charming Children - Simple Kidmer Revamped](https://www.nexusmods.com/skyrimspecialedition/mods/123245) | Overwrites `Kidmer - Adoptable Elf Children 1_2.esp` & meshes | Recommended if using Kidmer |
| **6** | **Khajiit & Argonian Children** | [BeastHHBB - Adoptable Beast Children](https://www.nexusmods.com/skyrimspecialedition/mods/38480) *(Optional File)* | `BeastHHBB - Adoptable Beast Children.esp` | Optional *(needed for pure Beast kids)* |
| **7** | **Optional Clothing Retexture** | [RUSTIC CHILDREN](https://www.nexusmods.com/skyrimspecialedition/mods/63353) | Textures only | Optional |

#### Option 3B — Standalone TK Children *(Without Simple Children)*
- Install **[TK Children](https://www.nexusmods.com/skyrimspecialedition/mods/5916)** with both `TKChildren.esm` and `TKChildren.esp` enabled.
- Optionally add **[Kidmer - Adoptable Elf Children](https://www.nexusmods.com/skyrimspecialedition/mods/949)** (Mer/Orc children) and/or **[BeastHHBB - Adoptable Beast Children](https://www.nexusmods.com/skyrimspecialedition/mods/38480)** (Beast children).

#### Setup Notes & Known Pitfalls
- **Why TK Children assets matter with Simple Children**: *Simple Children* uses the `1,211v` TK head mesh, while *TK Children* provides `childheadchargen.tri`, `eyeschildchargen.tri`, and `mouthchildchargen.tri`. Keeping TK Children's assets installed **above** Simple Children in MO2 (so Simple Children wins any shared file conflicts while TK Children's `.tri` files remain active) gives both **Simple Children** and **Kidmer** full 3D parental facial morphing (`patchedChildTris` in `MORWHA.log` confirms automatic binding).
- **Watch out for `Simple Children Retexture` (baked freckles)**: The optional *Simple Children Retexture* download on the *Charming Children* Nexus page bakes heavy freckles directly onto the base clean `textures\actors\character\malechild\headhuman.dds` texture. If that optional retexture is enabled, **all** non-freckled children will still show freckles even though M.O.R.W.H.A picks clean head variants ~84% of the time. Keep *Charming Children - Simple Kidmer Revamped* enabled, and disable *Simple Children Retexture* if you want clean skin on most children.
- **Darkened Hair Retextures (e.g., `Vanilla Hair - Salt and Wind`)**: Fully supported — M.O.R.W.H.A automatically detects dark child hair diffuses (`HairLong.dds`) and applies diffuse-compensated hair tinting so young children's hair matches their parents and grown adult selves.
- **Hybrid Skins & Tails**: Uses standard `skeleton.nif` / `skeleton_female.nif` (XPMSSE provides `TailBone01`–`TailBone05` natively) and MORWHA's `hum_child_van_*` tangent-space stencils (`childUv=[F=van, M=van]`).

---

## 5. Verifying Your Setup In-Game

1. Open the console (`~`) — works from the Main Menu or in-game — and run:
   ```text
   mspawn status
   ```
2. Inspect `Documents\My Games\Skyrim Special Edition\SKSE\MORWHA.log` for these two startup lines:
   - `ChildRaceCatalog: Indexed <N> mortal child race(s) (Man=..., Mer=..., Beast=..., dynamicChargenTri=..., tailBone01=..., ...)`
     - **Man only**: `Mer=0, Beast=0` (expected if no Mer/Beast child pack is installed).
     - **Full 10 races**: `Man>=4, Mer>=4, Beast>=2`.
     - **Dynamic facial morphs active**: `dynamicChargenTri > 0` (`0` on unmodded Vanilla; `> 0` on RS Children and TK / Simple Children).
     - **Tier-2 child tails ready**: `tailBone01 > 0`.
   - `HybridSkinService: ... childUv=[F=van|rsc, M=van|rsc] ... ready=[..., childF=true, childM=true]`
     - Confirms the right child UV family (`van` for Vanilla/TK/Simple, `rsc` for RS Children) and cached child hybrid skins are ready.
3. Quick in-game test commands:
   ```text
   mkid child                  ; Spawn young child of Player + crosshair/selected NPC
   mkid NordArgonian           ; Spawn 3M + 3F young Tier-2 Nord x Argonian chimera children
   mkid AltmerKhajiit          ; Spawn 3M + 3F young Mer x Khajiit children (requires Mer child pack)
   mkid grow                   ; Grow selected young child into an adult (verify child->adult consistency)
   ```
