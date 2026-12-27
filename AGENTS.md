# M.O.R.W.H.A — Engineering & Architecture Rules

Project-wide engineering rules for the **M.O.R.W.H.A** SKSE64 runtime NPC synthesis framework.

---

## 0. Scope, Diagnostics & Build Policy

- **Strict Scope Discipline**: Modify **only** files inside `MORWHA Dev` (and sibling `../MORWHA-Core` when explicitly modifying synthesis/chimera domain math). Never modify unrelated sibling mod folders unless requested.
- **Generic Root-Cause Engineering**: Never hardcode per-NPC (`Serana`, `Farkas`, `Player`) or per-mod special cases; rely on structural engine flags, VFS assets, and declarative JSON catalogs.
- **Build & Test Command**:
  `powershell -NoProfile -ExecutionPolicy Bypass -File ".agents/skills/morwha-build-and-test/scripts/build-and-test.ps1" -Target all`
  (add `-Reconfigure` after modifying `CMakeLists.txt`; use `-Target tests` for fast headless unit test runs).
- **In-Game Sanity & Multi-Setup Verification**: Use `morwha_sanity` (`mwsanity`) in-game and `tools/ingame_sanity/verify-morwha-sanity.ps1` offline across Vanilla/TK/RS Children, HPH, and Chimera setups (see [docs/INGAME_SANITY_TEST_SUITE.md](docs/INGAME_SANITY_TEST_SUITE.md)).
- **Locked Target DLL (`SkyrimSE.exe` Open)**: If Skyrim is open, `SKSE/Plugins/MORWHA.dll` is locked by Windows and only the `POST_BUILD` copy fails after `SKSE_Source/build/release/Release/MORWHA.dll` links cleanly. Treat compilation as succeeded.

---

## 1. Dual-Mode Module DAG (`SKSE_Source/`)

- **Pure Engine-Free Layers (`pch_core.h` — zero `<RE/...>`, `<SKSE/...>`, `Windows.h`, `nlohmann/*`, or `spdlog/*`)**:
  1. `morwha_foundation`: Strong IDs (`FormRawId`, `Seed64`), `DomainTypes.h`, callback-sink `Logging`.
  2. `morwha_state`: `SessionEpoch`, `JsonDom`, `DynamicNpcRegistry`, `RerollPartMask`, `MortalRequestJson`, `RegistryGarbageCollector`, `ChimeraAccessoryManifest`, `MorwhaIniConfig`, `FaceAnchorPreset`, `DiagnosticZipWriter`, `'MRWH'` binary `CoSaveCodec` (`'LNKS'`).
  3. `morwha_core` (**Dual-Mode Opaque `MORWHA-Core` SDK**): Built from private `../../MORWHA-Core` when present locally (running `morwha_core_tests.exe` and syncing `MorwhaCore.h` + `morwha_core.lib`), or linked directly from `external/morwha_core/include/morwha/core/MorwhaCore.h` + `external/morwha_core/lib/Release/morwha_core.lib` when building standalone. Owns all pure synthesis, chimera, asset-decoding, and `.mrst` hybrid-skin rules behind `MORWHA::Core`. Zero internal `morwha/domain/*` headers or offline tools live in `MORWHA Dev`.
- **Engine, Application & Bridge OBJECT Modules (`pch_engine.h`)**:
  4. `morwha_engine`: `EngineLogging`, `DpfClient`, `SkeeOverlayClient`, `ChildRaceCatalog`, `HeadPartPoolIndexer`, `FaceAnchorCatalog`, `ChimeraAccessoryCatalog`, `ChimeraMeshTinter`, `HybridSkinService`, `HybridChildSkinSupport`, `MortalHeritageKeywordService`, `AgeProfileResolver`, `VfsAssetReader`, `LiveActorMeshExtractor`, `TriProjectorCache`, `DonorPhenotypeExtractor`, `BeastTintSynthesizer`, `GeneticSpecBuilder`, `ChimeraSpecBuilder`, `ChimeraEngineSupport`, `TesNpcHydrator`, `MortalSpawner`, `PartialRerollApplier`, `Mortal3dSyncService`, `DiagnosticBundleBuilder`, `SkseSerializationCallbacks`.
  5. `morwha_app`: `SynthesisCoordinator`, `AsyncSpawnCoordinator`, `MortalSpawnTypes`, `MortalOverridesApplier`, `SynthesisRegistryMaintenance`.
  6. `morwha_bridge_papyrus`: `PapyrusInterface` (`MORWHA.psc`), `ConsoleCommands` (`mspawn`), `ConsoleKidCommands` (`mkid`), & `ConsoleRacePairSpawner` (dynamic `(Race, Sex)` donor pools for `<RaceARaceB>` batch spawns).
  7. `morwha_bridge_c_api`: `MORWHA_PublicAPI.h` (`extern "C" __declspec(dllexport)` zero-link ABI v1).

---

## 2. Engine & Persistence Invariants

1. **`RE::TESNPC::FaceData::Parts` Indices**: `kNose = 0`, `kUnknown = 1` (`0x7F7FFFFF`), `kEyes = 2`, `kMouth = 3`. Discrete `parts[0/2/3]` (`NAMA`) values and `MPAV` bit indices are **1-based** with respect to `FRTRI003` morph names (`k >= 1` $\rightarrow$ `NoseType{k}`/`EyesType{k}`/`LipType{k}`; `0` = unmorphed rest shape on beast races).
2. **`RE::TESNPC::Layer` (`tintLayers`)**: Opacity uses `std::uint16_t interpolationValue` (`0..100`), resolved per `(TESRace*, Sex)` from `TESRace::FaceRelatedData::TintAsset`.
3. **Dual-Layer Persistence & Commit-on-Save Staging**:
   - `DPF.esp` must remain uncompacted and non-ESL.
   - Global NPC specs persist atomically in `Data/SKSE/Plugins/MORWHA/DynamicNPCRegistry.json`; per-save actor bindings persist in the `'MRWH'` SKSE co-save.
   - Mid-session spawns stage with `committed = false`, promote to `committed = true` (with transitive donor retention) on `SaveCallback`, purge uncommitted slots on session revert, and garbage-collect unreferenced slots across `.ess`-paired `.skse` co-saves before `kDataLoaded` hydration.
   - Every hydrated `RE::TESNPC` executes `InitItem()` before `PlaceObjectAtMe`, sets `faceNPC = nullptr`, and clears `kRespawn`.
   - **Zero Engine Vtable Hooks & Immutable Shared `TESNPC`s**: Never install `RE::Character`, `RE::TESNPC`, `RE::BSFaceGenNiNode`, or `QueuedHead` vtable hooks and never temporarily swap or mutate fields on shared static `RE::TESNPC` templates (see `docs/POSTMORTEM_VISUAL_RESKIN_AND_CTD_AUDIT.md`). Every MORWHA mortal owns a dedicated `DPF.esp` `RE::TESNPC` hydrated on Skyrim's main thread.
   - **Dynamic `0xFFxxxxxx` Runtime Form Liveness & Revert Safety**: Never retain unvalidated raw `0xFFxxxxxx` `RE::TESForm*` pointers (`TESObjectARMO`, `TESObjectARMA`, `BGSHeadPart`, `BGSTextureSet`, `BGSListForm`) across `Revert` / `LoadGame`. Track runtime clones by `RE::FormID` validated on every lookup via `RE::TESForm::LookupByID<T>(id)` && `!IsDeleted()`, clear transient caches on `RevertCallback`, keep `TESObjectARMA::additionalRaces` `BSTArray` buffers immutable after `InitItem()`, and clone shared `BSModelDB` `NiProperty` instances (`GetRefCount() > 1`) before mutation.
4. **Matched-Topology HeadPart Pools & Young Child (`AgeBracket::Child`) Support**: Keep `Vanilla` and `High Poly Head` face/brow/beard/scar headparts isolated by vertex topology (including structural add-on high-poly child headpart pools detected via child-exclusive `kFace` `FRTRI003` `>= 2,000v` `chargen.tri`, keeping matched HP child eyes/brows isolated from low-poly base child pools while sharing child mouth/hairs and model-space `ChildRsc` stencils), gate SMP hair parts on `hdtSMP64.dll`, keep `AgeBracket::Auto` strictly adult, and synthesize mortal child actors (`AgeBracket::Child = 5` / `mkid`) across Vanilla, Simple+TK, and RS Children — recognizing both `RACE_DATA::Flag::kChild` races and Playable-Child overhauls (`IsEffectiveChildRace`, excluding them from adult pools and preferring highest load-order candidates per stem), isolating child headpart and morph-preset pools from mixed adult+child `FormList`s and adult `morphRace` fallbacks (including `.tri` signature parity on child `kEyes` so mixed-list adult `FemaleEyes*` never bypass child `.tri` cloning, race-specific `kMisc` mouth ranking across all `faceRelatedData->headParts` entries, and `"child"` suffix stripping in `NormalizeRaceKey`), gating child `kHair` by 3D skull-dome clearance and `TESNPC` ownership-graph sex usage, validating child `BGSOutfit` `TESObjectARMA` race/slot and `.nif` `SkinTint` (`ChildVanilla` vs. `ChildRsc`) neck-seam parity, regressing juvenile weight into `[25..65]` with softened juvenile mouth/underbite guardrails and zero procedural child battle scars, keeping third-party `TESRace` flags and shared skins strictly read-only while enforcing `TheNewGentleman` / `Schlongs of Skyrim` exclusions on MORWHA's own spawned child `TESNPC`s (`TNG_Ignored` + `TNG_Excluded` + optional `SOS_ExcludeFaction`), cloning cached `Slot 52`-stripped (and on `Man`/`Mer` non-tail mortals, `Slot::kTail`-stripped) runtime `TESObjectARMO` skins (`MORWHA_ChildSkin_*` / `MORWHA_TailFreeSkin_*`) whenever an effective base skin carries `Slot 52`, `TNG_*`/`SOS_*` markers, or `DefaultRace`-leaked `NakedTail*` addons, and stripping any pelvis-only `Slot 52` worn items from live MORWHA child actors, failing closed when Mer/Beast child packs are absent, cloning UV-layout-compatible (`AreEyeMeshUvLayoutsCompatible`) child `kEyes` `BGSTextureSet`s, stripping adult `.tri`s on child ear/horn clones, stripping dormant `Slot::kTail` addons off non-tail hybrid skins, splicing `TailBone01`–`TailBone05` into tail-less child skeletons as in-place loose VFS overrides (`Data/Meshes/<raceSkeletonPath>`) verified resident via `BSModelDB::Demand` (with zero-restart RAM `NiNode` attachment onto pre-cached `BSModelDB` prototypes on first launch, fail-closed rollback, and zero `TESRace::skeletonModels` mutation) at `kDataLoaded`, and gating Tier-2 tails on `"TailBone01"`.
