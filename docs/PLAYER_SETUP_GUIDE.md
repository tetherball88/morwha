# M.O.R.W.H.A — Simple Player Guide (Young Children & Beast Chimeras)

A plain-English setup guide for players installing **M.O.R.W.H.A** for young children and beast hybrids (half-Khajiit, half-Argonian, and Khajiit × Argonian).

---

## First: The 4 Base Requirements (Everyone Needs These)

1. **[SKSE64](https://www.nexusmods.com/skyrimspecialedition/mods/30379)** *(Skyrim SE 1.5.97 or AE 1.6.x)*
2. **[Address Library for SKSE Plugins](https://www.nexusmods.com/skyrimspecialedition/mods/32444)**
3. **[Dynamic Persistent Forms REthinked (DPF RE)](https://www.nexusmods.com/skyrimspecialedition/mods/183427)** *(Keep `DPF.esp` enabled — do **not** ESL-flag or compact it)*
4. **[Face Discoloration Fix](https://www.nexusmods.com/skyrimspecialedition/mods/42441)** *(Prevents dark/grey faces)*

Install **M.O.R.W.H.A (Core)** normally in MO2 or Vortex. It has **no `.esp` plugin**.

---

## Part 1: Young Children Setup

> **Golden Rule:** Pick **only ONE** child mod setup below. Never mix **RS Children** with **TK Children**, **Simple Children**, or **Kidmer** — their heads and skins are not compatible with each other.

### Option A — Vanilla (No Child Overhaul)
- **What you need:** Nothing extra for Human kids or Human × Beast hybrid kids.
- **Optional race add-ons:**
  - Elf & Orc kids: **[Kidmer - Adoptable Elf Children](https://www.nexusmods.com/skyrimspecialedition/mods/949)**
  - Khajiit & Argonian kids: **[BeastHHBB - Adoptable Beast Children](https://www.nexusmods.com/skyrimspecialedition/mods/38480)** *(Optional File)*
- **Good to know:** Vanilla Skyrim child heads cannot be sculpted, so young kids inherit skin color, hair, eyes, height, weight, and chimera features — and then inherit their full parental facial structure automatically when they grow up (`mkid grow`).

### Option B — RS Children *(Easiest All-10-Races Setup)*
Install in this order (bottom overwrites top):
1. **[RS Children Overhaul](https://www.nexusmods.com/skyrimspecialedition/mods/2650)** *(Required)*
2. **[RS Elven and Beast Children](https://www.nexusmods.com/skyrimspecialedition/mods/24901)** *(Recommended — adds Elf, Orc, Khajiit, and Argonian children in one mod. Its `RSChildren.esp` replaces the base one; keep `RSkyrimChildren.esm` enabled.)*
3. Any RS Children patches needed by your modlist (USSEP, AI Overhaul, etc.).

- **Good to know:** Both Playable and Non-Playable options work for M.O.R.W.H.A child spawning without modifying third-party race records — M.O.R.W.H.A applies essential status and *The New Gentleman* exclusions directly to its own spawned children (for non-MORWHA children on Playable child overhauls, rely on that overhaul's own compatibility patches if needed) and automatically patches RS Children's skeleton so chimera tails animate on your very first launch.

### Option C — Simple Children + TK Children
Install in this order (bottom overwrites top):
1. **[TK Children](https://www.nexusmods.com/skyrimspecialedition/mods/5916)** *(Strongly recommended even if you use Simple Children — keep its files enabled above Simple Children, and disable `TKChildren.esm`/`TKChildren.esp`. Its face-morph files let Simple Children and Kidmer inherit real parental facial shapes.)*
2. **[Simple Children](https://www.nexusmods.com/skyrimspecialedition/mods/22789)** *(Skip this step if you prefer standalone TK Children — in that case, leave TK's `.esm`/`.esp` enabled.)*
3. **If you use USSEP 4.1.8+ or AI Overhaul:** **[Infinite Loading Screen FIX (Simple Children Patch)](https://www.nexusmods.com/skyrimspecialedition/mods/39517)** *or* **[Simple Children and AI Overhaul Esp Replacer](https://www.nexusmods.com/skyrimspecialedition/mods/65145)**
4. **Optional Elf & Orc kids:** **[Kidmer - Adoptable Elf Children](https://www.nexusmods.com/skyrimspecialedition/mods/949)** + **[Charming Children - Simple Kidmer Revamped](https://www.nexusmods.com/skyrimspecialedition/mods/123245)**
5. **Optional Khajiit & Argonian kids:** **[BeastHHBB - Adoptable Beast Children](https://www.nexusmods.com/skyrimspecialedition/mods/38480)** *(Optional File)*
6. **Optional child clothing retexture:** **[RUSTIC CHILDREN](https://www.nexusmods.com/skyrimspecialedition/mods/63353)**

- **Freckles Tip:** On the *Charming Children* Nexus page, avoid the optional *Simple Children Retexture* file if you don't want every child to have freckles — it paints freckles onto the base clean child skin texture.

### Which Parent Pairings Work Without Extra Child Race Packs?
Skyrim only includes **Human** children (Nord, Imperial, Breton, Redguard) out of the box. Here is what happens for every pairing:

| Parents | Works Without Extra Race Packs? |
| :--- | :--- |
| **Human × Human** | **Yes** |
| **Human × Khajiit / Argonian** *(Tier-2 Hybrid)* | **Yes** *(uses Human child body + hybrid fur/scales, tail, ears/horns)* |
| **Human × Elf / Orc** | **Yes** *(uses Human child if no Elf pack is installed; 50/50 Human or Elf if installed)* |
| **Elf/Orc × Elf/Orc** or **Elf/Orc × Beast** | Needs an **Elf/Orc child pack** (*RS Elven & Beast Children* or *Kidmer*) |
| **Khajiit / Argonian × Khajiit / Argonian** | Needs a **Beast child pack** (*RS Elven & Beast Children* or *BeastHHBB*) |

---

## Part 2: Beast Chimera Requirements (Half-Khajiit, Half-Argonian & Khajiit × Argonian)

M.O.R.W.H.A supports two modes for beast hybrids:
- **Tier 1 (Zero extra mods):** Child simply takes after one parent's race (50/50).
- **Tier 2 (Default — Full Hybrids):** Gives Human/Elf × Beast children fur or scale skin patterns, animated tails, slit eyes, sharp teeth, and cat ears or horns — and gives Khajiit × Argonian children scaly/horned Khajiit or fur-tufted Argonian looks. Works for both **adults and young children**.

### Required for Tier-2 Beast Hybrids
1. **M.O.R.W.H.A - Hybrid Skin Stencils** *(Separate one-time download from the M.O.R.W.H.A page — install as its own mod. Works automatically with CBBE/3BA, BHUNP/UNP, UBE, Vanilla, HIMBO/TNG/SOS, and all 3 child setups — no FOMOD choices needed.)*
2. **[XP32 Maximum Skeleton Special Extended (XPMSSE)](https://www.nexusmods.com/skyrimspecialedition/mods/1988)** *(Needed for animated beast tails — make sure nothing overwrites its skeleton files.)*
3. **[RaceMenu](https://www.nexusmods.com/skyrimspecialedition/mods/19080)** *(Needed so NPCs can display cat ears and horns.)*

### Optional Chimera Feature Mods *(Mix & Match — Auto-Detected)*
Install only the features you want — M.O.R.W.H.A detects them automatically and skips anything you don't install:

- **Cat Ears** *(Half-Khajiit)*: **[Chooey's Dint Ears Edit](https://www.nexusmods.com/skyrimspecialedition/mods/133451)** *(Ears automatically match the character's hair color.)*
- **Reptilian / Dragon Horns** *(Half-Argonian & Khajiit × Argonian)*: **[Horns Aplenty](https://www.nexusmods.com/skyrimspecialedition/mods/41022)** and/or **[Wearable Horns - SE](https://www.nexusmods.com/skyrimspecialedition/mods/54531)** *(Only lizard/dragon horns are used — antlers and cow/goat horns are excluded. Horns tint to match the Argonian parent.)*
- **Slit Beast Eyes**: **[Feral Eyes](https://www.nexusmods.com/skyrimspecialedition/mods/73325)** and/or **[The Eyes Of Beauty SSE](https://www.nexusmods.com/skyrimspecialedition/mods/16185)**
- **Sharp Beast Teeth**: **[BnP - Teeth Overhaul](https://www.nexusmods.com/skyrimspecialedition/mods/84288)** + **[RSV - Teeth Variance](https://www.nexusmods.com/skyrimspecialedition/mods/81668)** and/or **[Sharpened Teeth](https://www.nexusmods.com/skyrimspecialedition/mods/71850)** *(Orcs automatically keep their native tusks.)*
- **Animated Beast Tails**: Built into the base game (just needs **XPMSSE**). For bouncy SMP tails, optionally add **[Faster HDT-SMP](https://www.nexusmods.com/skyrimspecialedition/mods/57339)** + **[HDT SMP Beast Race Tail](https://www.nexusmods.com/skyrimspecialedition/mods/91811)** or **[longer HDT SMP fluffy beast race tail](https://www.nexusmods.com/skyrimspecialedition/mods/111629)**.

### Good to Know
- **First Launch:** The very first time you start Skyrim (or after changing body/skin mods), the main menu will pause for ~10–25 seconds while M.O.R.W.H.A builds your hybrid skin textures once. Every launch after that is instant.
- **Customizing Features:** Want to turn off tails, horns, cat ears, teeth, hybrid skins, or switch to Tier 1? Open `SKSE\Plugins\MORWHA\MORWHA.ini` (auto-created in MO2's `Overwrite` folder), toggle any setting to `false`, and run `mspawn reload` in the console without restarting the game.

---

## Quick Check In-Game

Open the console (`~`) and type:
- `mspawn status` — confirms which child races, chimera packs, and hybrid skins M.O.R.W.H.A detected.
- `mkid child` — spawns a young child of your character and the NPC you are looking at/clicked.
- `mkid grow` — ages a clicked young child into an adult.

---

*Need full technical details or `MORWHA.ini` keys? See [YOUNG_CHILDREN_GUIDE.md](YOUNG_CHILDREN_GUIDE.md) and [CHIMERA_REQUIREMENTS.md](CHIMERA_REQUIREMENTS.md).*
