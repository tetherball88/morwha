# M.O.R.W.H.A — System Architecture Overview

High-level architecture of **M.O.R.W.H.A — Mortals On-Demand: Runtime World-Spawning, Heads & Appearance**.

For third-party C++, Papyrus, and JSON/JSLOT integration details, see [MODDER_API_REFERENCE.md](MODDER_API_REFERENCE.md). For in-game console commands, see [CONSOLE_COMMANDS.md](CONSOLE_COMMANDS.md). For live in-game multi-setup verification and offline sanity validation, see [INGAME_SANITY_TEST_SUITE.md](INGAME_SANITY_TEST_SUITE.md). For chimera mod setup and `MORWHA.ini` configuration, see [CHIMERA_REQUIREMENTS.md](CHIMERA_REQUIREMENTS.md). For the engineering post-mortem on why zero-DPF per-`Actor` vtable reskinning was removed and the runtime CTD audit invariants, see [POSTMORTEM_VISUAL_RESKIN_AND_CTD_AUDIT.md](POSTMORTEM_VISUAL_RESKIN_AND_CTD_AUDIT.md).

---

## 1. Layered Module Architecture

M.O.R.W.H.A is structured as a strict directed acyclic graph (DAG) in `SKSE_Source/`:

1. **`morwha_foundation` (`STATIC`, engine-free)**:
   - Core strong identifiers (`FormRawId`, `Seed64`), value types (`Sex`, `DonorMode`, `TopologyPool`, `AgeBracket`, `FaceMorphVector`, `RgbColor`), and sink-agnostic logging.
2. **`morwha_state` (`STATIC`, engine-free)**:
   - Crash-safe atomic `DynamicNPCRegistry.json` serialization & validation (`DynamicNpcRegistry`), targeted partial-reroll part bitmask & pure spec transplant rules (`RerollPartMask`), JSON spawn/update/grow request parsing (`MortalRequestJson`), cross-save `'MRWH'` `.skse` co-save binary codec (`'LNKS'`) & garbage collector / prefixed test-slot purge planner (`CoSaveCodec`, `RegistryGarbageCollector`), persistent content-fingerprinted eye-iris disk cache (`EyeIrisCache`), `MORWHA.ini` parser (`MorwhaIniConfig`), declarative `ChimeraAccessories` / `FaceAnchors` `.jslot` manifest loaders, and PKZIP / 24-bit `.bmp` diagnostic archive packaging (`DiagnosticZipWriter`).
3. **`morwha_core` (Dual-Mode Opaque `MORWHA-Core` SDK)**:
   - Opaque black-box synthesis, asset-decoding (`.tri` / `.nif` / `.dds`), `.mrst` hybrid-skin generation, age/voice-pool, and chimera library exposed solely through `morwha/core/MorwhaCore.h` (`MORWHA::Core`). Built from sibling `MORWHA-Core` when present locally or linked from the prebuilt `morwha_core.lib` under `SKSE_Source/external/morwha_core/`.
4. **`morwha_engine` (`OBJECT`, CommonLibVR)**:
   - `DpfClient` (`DPF.esp` persistent `TESNPC` slot management), `SkeeOverlayClient` (RaceMenu `IOverrideInterface` head-node cleanup & inspection), `ChildRaceCatalog` (read-only mortal child race indexing across `kChild` & Playable-Child overhauls, reverse child-to-adult race mapping, `.tri` regime, and in-place loose VFS `"TailBone01"`–`"TailBone05"` skeleton splicing verified resident via `BSModelDB::Demand` with zero-restart RAM `NiNode` prototype patching), `HeadPartPoolIndexer` (topology-matched `Vanilla` / `High Poly Head` & child headpart indexing plus per-`(race, sex)` child-native `NAM9`/`NAMA` anchor harvesting for `.tri`-detected `VanillaMorphable` child rigs), `AgeProfileResolver` (`AgeBracket` complexion & sex-checked `Skyrim.esm` adult/child voice resolution), `VfsAssetReader` & `BackgroundPrewarmService` (single-stream DDS mip decoding and background prewarming of eye-iris samples, complexions, and `.tri` morph bases), `DonorPhenotypeExtractor` (live `Actor`, static `TESNPC`, and child-safe juvenile phenotype extraction), `HybridSkinService` & `HybridChildSkinSupport` (`.mrst` adult MSN & child tangent/MSN hybrid skin generation & `FormID`-validated runtime form caching), `MortalHeritageKeywordService` (ESP-less runtime `MORWHA_*` heritage & lore `BGSKeyword` registration/attachment), `GeneticSpecBuilder`, `ChimeraSpecBuilder`, & `AdultMaturationBuilder` (young child + optional parents $\rightarrow$ adult visual extrapolation), `TesNpcHydrator` (in-memory `TESNPC` & live `Actor` hydration, including `TNG_Excluded` / `TNG_Ignored` & `Slot 52` child-safety guards), `MortalSpawner`, `PartialRerollApplier` (targeted in-place headpart, makeup, chimera accessory, ear-morph seed, and clearance-checked face-cluster rerolling), `Mortal3dSyncService` (per-`TESNPC` async main-thread 3D shader/tint/ear-morph/contour/juvenile-horn-scale application across live and dead MORWHA actors), `DiagnosticBundleBuilder` (`mspawn diag` self-contained `.zip` debug bundles), `SanityEngineProbe` (read-only CQS setup-matrix, `TESNPC`, VFS, and 3D scene-graph JSON dump probe), and `SkseSerializationCallbacks` (`'MRWH'` `'LNKS'` co-save hooks).
5. **`morwha_app` (`OBJECT`)**:
   - `SynthesisCoordinator`, `AsyncSpawnCoordinator`, `MortalOverridesApplier`, and `SynthesisRegistryMaintenance` — orchestrating `kDataLoaded` readiness, synchronous & non-blocking async `SpawnMortal` / `UpdateMortal` / `RerollMortal` / `GrowUpMortal`, archetype/AI/RPG overrides, commit-on-save staging, and cross-save garbage collection.
6. **`morwha_bridge_papyrus` & `morwha_bridge_c_api` (`OBJECT`)**:
   - Native `MORWHA.psc` bindings (`PapyrusInterface`), `morwha_spawn` (`mspawn`), `morwha_kid` (`mkid`), and `morwha_sanity` (`mwsanity`) console interfaces (`ConsoleCommands`, `ConsoleKidCommands`, `ConsoleGrowCommand`, `SanityConsoleCommand`, `SanityScenarioRunner`), and the zero-link `MORWHA_PublicAPI.h` v1 C ABI.

---

## 2. Persistence & Save Lifecycle

1. **Boot Garbage Collection & Slot Hydration (`kDataLoaded`)**:
   - Loads `Data/SKSE/Plugins/MORWHA/MORWHA.ini` (creating defaults if absent), indexes headparts and declarative chimera/anchor catalogs, loads `DynamicNPCRegistry.json` (falling back to `.bak` if interrupted), prunes uncommitted/orphaned `DPF.esp` slots across active `.ess`-paired `.skse` saves (`RegistryGarbageCollector`), and hydrates surviving `RE::TESNPC` records in memory before save loading begins.
2. **Commit-on-Save Staging & Session Revert**:
   - Mid-session spawns write `committed = false` to `DynamicNPCRegistry.json` as a write-ahead record for `DPF_Cache.bin`.
   - Saving the game (`SaveCallback`) writes active `SpawnedMortalLink` entries to the `'MRWH'` co-save and promotes referenced `slotKey`s (plus transitive `donorASlotKey` / `donorBSlotKey` ancestors) to `committed = true`.
   - Reloading or exiting without saving (`OnSessionRevert`) releases uncommitted `DPF.esp` slots via `DPF::ReleaseByOwnerKey` and prunes them from `DynamicNPCRegistry.json`.
3. **Async 3D Sync (`Mortal3dSyncService`) & Zero-Vtable-Hook Invariant**:
   - Every MORWHA mortal owns a dedicated `DPF.esp` `RE::TESNPC` hydrated on Skyrim's main thread; `MORWHA.dll` installs **zero engine vtable hooks** and never mutates shared third-party `TESNPC` templates.
   - `Mortal3dSyncService` applies per-NPC hair/skin/chimera shader tints and idempotent mixed-heritage ear-morph / inherited lip-sculpt / female mandible-contour / juvenile mouth-neutralization deltas (`"FOD"` `BSFaceGenBaseMorphExtraData` + `BSDynamicTriShape`) on the main thread via `SKSE::TaskInterface` once `Is3DLoaded()` and `GetFaceNodeSkinned()` finish streaming on unpaused frames (cloning any shared `BSModelDB` `NiProperty` / `BSLightingShaderProperty` before mutation), without burning `BGSColorForm` FormID slots or triggering redundant neck-seam resets.
   - Runtime dynamic `0xFFxxxxxx` clone forms (`HybridSkinService`, `ChimeraAccessoryCatalog`, `TesNpcHydrator`) are cached by `RE::FormID`, validated via `RE::TESForm::LookupByID<T>` && `!IsDeleted()` on every access, and purged/recreated cleanly across `RevertCallback` / `LoadGame`.
