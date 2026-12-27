# M.O.R.W.H.A — In-Game Sanity & Multi-Setup Verification Suite

The in-game sanity suite verifies live Skyrim SE engine integration, `DPF.esp` `RE::TESNPC` hydration, VFS asset resolution, 3D `BSFaceGenNiNode` / `NiNode` scene-graph assembly, `Mortal3dSyncService` shader & tint application, multi-setup child overhaul regimes (`Vanilla`, `Simple / TK Children`, `RS Children`, `RS + High Poly Child`, `Kidmer`, `BeastHHBB`, `RS Elven and Beast Children`), Tier-1/Tier-2 chimeras & `.mrst` hybrid skins, partial rerolls, `GrowUpMortal` maturation, `MORWHA_PublicAPI.h` v1 C ABI / JSON parity, and dual-layer persistence (`DynamicNPCRegistry.json` $\leftrightarrow$ `'MRWH'` `'LNKS'` SKSE co-save) end-to-end inside a real game session—complementing the headless pure-C++ unit tests in `morwha_tests.exe` and `morwha_core_tests.exe`.

---

## 1. Suite Components (Zero `.esp` Changes, Zero Collision With M.A.R.A.S)

| Component | Path | Role |
| :--- | :--- | :--- |
| **Native Console Command & Async 3D Waiter** | [`SKSE_Source/modules/bridge_papyrus/src/SanityConsoleCommand.cpp`](../SKSE_Source/modules/bridge_papyrus/src/SanityConsoleCommand.cpp) | Registers `morwha_sanity` (short alias **`mwsanity`**, disjoint from M.A.R.A.S's `maras_sanity` / `msanity`); chains scenario stages across unpaused frames after the console (`~`) closes, waiting for `Is3DLoaded()`, `GetFaceNodeSkinned()`, and `Mortal3dSyncService` drain before capturing read-only JSON dumps and displaying HUD completion notifications. |
| **Scenario Matrix Runner (`S1`–`S5`)** | [`SKSE_Source/modules/bridge_papyrus/src/SanityScenarioRunner.cpp`](../SKSE_Source/modules/bridge_papyrus/src/SanityScenarioRunner.cpp) | Executes deterministic, load-order-adaptive scenarios (`S1` Adults/Topology, `S2` Chimeras/Hybrid Skins, `S3` Multi-Setup Children, `S4` C-API/JSON/Partial-Reroll/`GrowUp`, `S5` 2-Gen Commit-on-Save & Uncommitted Revert/GC Purge) using canonical `Skyrim.esm` donor pools with zero per-NPC hardcoding. |
| **Read-Only Setup & 3D Scene Probe** | [`SKSE_Source/modules/engine/src/SanityEngineProbe.cpp`](../SKSE_Source/modules/engine/src/SanityEngineProbe.cpp) | Emits `morwha_dump_<tag>_<ts>.json` under `Data/SKSE/Plugins/MORWHA/dumps/` containing `meta`, `setupMatrix` (`childSetup`, `adultSetup`, `chimeraSetup`), `registrySpecs`, `activeLinks`, `engineProbe` (per-actor `TESNPC`, skin/outfit, `TNG`/`Slot 52`, live 3D `BSFaceGenNiNode` / `TailBone01` / VFS shader texture & cloned `NiProperty` checks, and `thirdPartyChildRaceTngClean`), and `scenarioContext` under strict CQS. |
| **Offline Multi-Setup Verifier** | [`tools/ingame_sanity/verify-morwha-sanity.ps1`](../tools/ingame_sanity/verify-morwha-sanity.ps1) | Validates shipped JSON/JSLOT/MRST configs, checks all `S1`–`S5` structural & 3D invariants, enforces explicit load-order setup expectations (`-ExpectSetup rs-children`, `tk-children,kidmer,beasthhbb`, etc.), compares pre-save vs. post-load persistence parity, enforces `0 [error]` and `0 unexpected [warning]` lines in `MORWHA.log`, and emits a Markdown verification digest. |

---

## 2. In-Game Quickstart

> **Tip**: Every `morwha_sanity <step>` command also has the short alias **`mwsanity <step>`** (typing bare `mwsanity` prints usage help in the console).

### A. Full End-to-End Run (`S1`–`S5` + Save/Reload Persistence)

1. **Load Any Clean Save in Skyrim SE** (e.g. `coc WhiterunBreezehome` or an existing test save).
2. **Run Pre-Save Scenarios (`S1`–`S5_pre`)**:
   ```text
   mwsanity all_pre
   ```
3. **Close the Console (`~`) for ~5–10 Seconds**:
   - Closing `~` unpauses Skyrim's main loop so each stage (`S1` $\to$ `S2` $\to$ `S3` $\to$ `S4` $\to$ `S5_pre`) streams 3D `BSFaceGenNiNode` meshes, runs `Mortal3dSyncService`, writes its JSON dump, cleans up temporary `S1`–`S4` actors, and leaves the 3 `S5` persistence test mortals staged (`committed = false`).
   - Wait for the top-left HUD notification:
     > `[MORWHA Sanity] All pre-save dumps ready - Save & Reload now!`
4. **Save & Reload** *(Optional: test live `RevertCallback` uncommitted purge)*:
   - Create a **new manual save** (promoting `sanity_s5_*` to `committed = true`).
   - *(Optional)* Open `~`, run `mwsanity s5_stage` (stages an unsaved post-save mortal `sanity_s5_uncommitted`), and close `~` for 1–2s until notified.
   - Immediately **load the manual save** you just created.
5. **Capture Post-Load & GC Dumps**:
   ```text
   mwsanity s5_post
   ```
   - Close `~` for 2–4 seconds until the HUD displays:
     > `[MORWHA Sanity] S5 post-load & GC dumps complete!`
6. **Run the Deterministic Offline Verifier** (from `MORWHA Dev` root):
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File "tools/ingame_sanity/verify-morwha-sanity.ps1" `
     -Scenario all `
     -DumpsDir "<Path\To\SKSE\Plugins\MORWHA\dumps>" `
     -LogPath "$env:USERPROFILE\Documents\My Games\Skyrim Special Edition\SKSE\MORWHA.log" `
     -ReportPath "sanity_digest.md"
   ```

### B. Fast Single-Setup Verification (Swapping RS Children $\leftrightarrow$ Simple/TK $\leftrightarrow$ Kidmer/BeastHHBB)

When switching MO2 profiles to test a specific child overhaul, HPH setup, or chimera configuration without running the full save/reload cycle:

1. In-game console (`~`):
   ```text
   mwsanity kids
   ```
   *(Close `~` for 2–4s until `[MORWHA Sanity] S3 children dump complete!` appears; the spawned test children remain in front of you for visual inspection until you run `mwsanity clean`.)*
2. Verify offline with an explicit `-ExpectSetup` profile so the verifier confirms **both** internal structural invariants **and** that MO2 actually loaded the intended overhaul stack:
   ```powershell
   # Verify RS Children + RS Elven and Beast Children profile
   powershell -NoProfile -ExecutionPolicy Bypass -File "tools/ingame_sanity/verify-morwha-sanity.ps1" `
     -Scenario s3 -ExpectSetup "rs-children,rs-elven-beast" -DumpsDir "<DumpsDir>" -LogPath "<MORWHA.log>"

   # Verify Simple/TK Children + Kidmer + BeastHHBB profile
   powershell -NoProfile -ExecutionPolicy Bypass -File "tools/ingame_sanity/verify-morwha-sanity.ps1" `
     -Scenario s3 -ExpectSetup "tk-children,kidmer,beasthhbb" -DumpsDir "<DumpsDir>" -LogPath "<MORWHA.log>"

   # Verify Vanilla Children (no Mer/Beast child packs -> asserts clean fail-closed rejection)
   powershell -NoProfile -ExecutionPolicy Bypass -File "tools/ingame_sanity/verify-morwha-sanity.ps1" `
     -Scenario s3 -ExpectSetup "vanilla-children,no-mer-beast-children" -DumpsDir "<DumpsDir>" -LogPath "<MORWHA.log>"
   ```

---

## 3. Console Subcommands & Covered Engine Invariants

| Console Command | Short Alias | Emitted Dump Tag(s) | Key Invariants Verified |
| :--- | :--- | :--- | :--- |
| `morwha_sanity` *(or `help`)* | `mwsanity` | *(none)* | Prints subcommand & setup verification help in the Skyrim console. |
| `morwha_sanity env` *(or `status`)* | `mwsanity env` | `env_setup` | Prints detected child regime (`vanilla_static` / `tk_or_simple_morphable` / `rs_children` / `rs_children_hph`), child UV family (`van` vs `rsc`), Mer/Beast child packs, HPH/SMP/SKEE/TNG/DPF status, and Tier-2 chimera readiness; writes `env_setup` dump immediately. |
| `morwha_sanity dump [tag]` | `mwsanity dump [tag]` | `<tag>` *(default: `console_manual`)* | Writes an immediate read-only C++ JSON snapshot of `setupMatrix`, `registrySpecs`, `activeLinks`, and `engineProbe`. |
| `morwha_sanity s1` *(or `adults`)* | `mwsanity s1` / `mwsanity adults` | `s1_adults` | **Adult Synthesis, Age Brackets, Donor Modes & Topology Isolation**: 0-donor `YoungAdult` Female Nord + `Elder` Male Imperial, 1-donor `Player` relative, and 2-donor Man$\times$Mer (`Nord` $\times$ `Altmer`) offspring; verifies non-child race selection, `faceNPC == nullptr`, `!IsRespawn()`, `FaceData::Parts[1] == 0x7F7FFFFF`, valid race/sex `tintIndex` & `interpolationValue <= 100`, matched `.tri` topology (`Vanilla` vs `HighPolyHead`), SMP hair gating, `MORWHA_*` heritage keywords, and live 3D `BSFaceGenNiNode` + VFS-valid bound shader textures. |
| `morwha_sanity s2` *(or `chimeras`)* | `mwsanity s2` / `mwsanity chimeras` | `s2_chimeras` | **Multi-Tier Chimera & Hybrid Skin Matrix**: Man$\times$Khajiit, Mer$\times$Argonian, Beast$\times$Beast (`Khajiit` $\times$ `Argonian`), plus an explicit `Tier 1` fallback control; verifies Tier-2 runtime `0xFF` hybrid skins & accessories when ready (or clean Tier-1 cascade), cloned non-shared `BSLightingShaderProperty` instances on tinted meshes, and strict `TailBone01` $\leftrightarrow$ `Slot::kTail` parity (zero dormant tail addons on non-tail hybrid skins). |
| `morwha_sanity s3` *(or `kids`)* | `mwsanity s3` / `mwsanity kids` | `s3_children` | **Multi-Setup Young Child (`AgeBracket::Child`) Matrix**: spawns Human Male & Female children, Cross-Macro `Nord`$\times$`Khajiit` & `Imperial`$\times$`Argonian` chimera children, and adaptive Pure `Mer`, `Orc`, `Khajiit`, and `Argonian` children (asserting live spawn + `TailBone01`–`TailBone05` when Mer/Beast child packs are installed, or leak-free fail-closed rejection when absent); verifies `van` vs `rsc` skin/MSN & child outfit neck-seam parity, RS base (`996v`) vs RS HPH (`>= 2,000v`) pool isolation, juvenile weight `[25..65]`, zero `kScar`, child `kEyes` `.tri` parity, `TNG_Ignored` + `TNG_Excluded` on child `TESNPC`s, zero `Slot 52` addons, and untouched third-party `TESRace` flags (`thirdPartyChildRaceTngClean`). |
| `morwha_sanity s4` *(or `mutations`)* | `mwsanity s4` / `mwsanity mutations` | `s4_mutations` | **C ABI, JSON API, Partial Rerolls & `GrowUpMortal` Maturation**: exercises `MORWHA_SpawnMortal` / `MORWHA_UpdateMortal` / `MORWHA_GetMortalHeritage`, `SpawnMortalJson` / `UpdateMortalJson`, targeted `RerollPartMask` (`makeup | hair`, asserting unmasked face clusters, sex, race, weight, and height remain invariant), and `GrowUpMortal` on both a MORWHA child and an external `Skyrim.esm` child `TESNPC` (asserting adult race reverse-mapping and removal of `Child` class/outfit/voice/`TNG_Excluded`). |
| `morwha_sanity s5_pre` $\to$ Save (& optional `s5_stage`) & Reload $\to$ `s5_post` | `mwsanity s5_pre` / `s5_stage` / `s5_post` | `s5_pre_save`, *(opt: `s5_staged_uncommitted`)*, `s5_post_load`, `s5_post_gc` | **Dual-Layer Persistence, Transitive 2-Gen Commit-on-Save & Uncommitted Revert/GC Purge**: stages Gen-1 adult `Khajiit` donor + Gen-2 `Gen1`$\times$`Player` offspring (`donorASlotKey` transitive chain + hybrid skin) + `AgeBracket::Child` chimera (`committed == false`); verifies post-save/reload promotion to `committed == true`, `'MRWH'` `'LNKS'` co-save parity, `DPF.esp` `TESNPC` & runtime `0xFF` clone re-hydration after `RevertCallback`, automatic purge of any unsaved `s5_stage` mortal on reload, and post-load `PurgeUncommittedSpecs()` + `RunGarbageCollection()` cleanup. |
| `morwha_sanity all_pre` *(or `all`)* | `mwsanity all_pre` | `s1_adults`, `s2_chimeras`, `s3_children`, `s4_mutations`, `s5_pre_save` | Chains `S1` $\to$ `S2` $\to$ `S3` $\to$ `S4` (cleaning each temporary batch after capturing its 3D dump) $\to$ `S5_pre` across unpaused frames in one command. |
| `morwha_sanity clean` | `mwsanity clean` | *(none)* | Disables & deletes active `0xFF` `"sanity_*"` test actors, unregisters their `'MRWH'` links, and purges unreferenced `"sanity_*"` registry specs & `DPF.esp` slots. |

---

## 4. Offline Verifier CLI & Supported `-ExpectSetup` Tags (`verify-morwha-sanity.ps1`)

```powershell
# Run verifier self-test (validates positive & tampered multi-setup fixtures + strict log checks)
powershell -NoProfile -ExecutionPolicy Bypass -File "tools/ingame_sanity/verify-morwha-sanity.ps1" -SelfTest

# Validate shipped ChimeraAccessories/*.json, FaceAnchors/**/*.jslot, SkinStencils/*.mrst, & version parity (no game needed)
powershell -NoProfile -ExecutionPolicy Bypass -File "tools/ingame_sanity/verify-morwha-sanity.ps1" -Scenario configs
```

| `-ExpectSetup` Tag | Asserted Active Load-Order Setup |
| :--- | :--- |
| `auto` *(default)* | Adapts automatically to the setup reported in `setupMatrix` while enforcing all structural invariants for that regime. |
| `vanilla-children` | `childSetup.detectedRegime == 'vanilla_static'` and `childUvFamily == 'van'` (`faceUsesModelSpaceNormals == false`). |
| `tk-children` *(or `simple-children`)* | `childSetup.detectedRegime == 'tk_or_simple_morphable'`, `childUvFamily == 'van'`, and dynamic `chargen.tri` morphable human children. |
| `rs-children` | `childSetup.detectedRegime` in `('rs_children', 'rs_children_hph')`, `childUvFamily == 'rsc'`, and `faceUsesModelSpaceNormals == true`. |
| `rs-children-hph` | `childSetup.detectedRegime == 'rs_children_hph'` and `childHighPolyHeadIndexed == true`. |
| `kidmer` *(or `mer-children`)* | `childSetup.hasMerChildPack == true` (`merChildRaceCount >= 1`) and `S3` Mer/Orc child spawns succeeded. |
| `beasthhbb` *(or `beast-children`)* | `childSetup.hasBeastChildPack == true` (`beastChildRaceCount >= 1`) and `S3` Khajiit/Argonian child spawns succeeded with live `TailBone01`. |
| `rs-elven-beast` | `childUvFamily == 'rsc'`, `hasMerChildPack == true`, and `hasBeastChildPack == true`. |
| `no-mer-beast-children` | `hasMerChildPack == false` and `hasBeastChildPack == false`, confirming `S3` Mer & Beast child attempts cleanly failed closed. |
| `hph-adult` / `vanilla-adult` | `adultSetup.highPolyHeadIndexed == true` (or `false`). |
| `chimera-tier2` / `chimera-tier1` | Tier-2 `.mrst` hybrid skins ready & active in `S2` (or Tier-1 dominant-parent mode). |
| `smp` / `no-smp` | `adultSetup.hdtSmpLoaded == true` (or `false`, asserting zero SMP hairs selected). |
| `tng` | `adultSetup.tngKeywordsLoaded == true`, enforcing `TNG_Ignored` + `TNG_Excluded` on every spawned child `TESNPC`. |
