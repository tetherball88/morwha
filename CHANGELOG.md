# Changelog

## v1.1.0

### Added
- **Add-On High-Poly Child Head Support**: Automatically detects add-on high-poly child head packs (such as *The Younglings - High Poly - RS Children*) into a dedicated high-poly child head, eye, and brow pool while continuing to share child mouths, hairstyles, and model-space hybrid skins cleanly—keeping low-poly and high-poly child assets isolated so meshes never mismatch.
- **Custom Playable & Humanoid-Head Beast Race Support**: Added generic custom-race child fallback, vampire-twin handling, and full child-to-adult maturation support for custom playable subraces and humanoid-head beast races (such as *KZ Style* Khajiit and Argonian subraces), preserving parental skin and hair colors, proper racial Khajiit and Argonian voices, and beast tail skins when children grow up.
- **In-Game Setup Verification Suite (`morwha_sanity` / `mwsanity`)**: Added a built-in console verification suite for testing adults, beast chimeras, child setups, partial rerolls, child maturation, and save/reload persistence across different modlists without affecting your existing characters.

### Improved
- **16-Anchor 3D Procedural Face Variety & Adult Dimorphism**: Doubled the built-in procedural face anchor library to 16 sculpted male and female face anchors with 3D recombination, added natural adult female jaw and chin contour variety (including softer heart-shaped/V-taper chins), refined male-vs-female facial proportion guardrails, and broadened independent racial nose, eye, and lip preset sampling for noticeably more varied, natural-looking generated faces.
- **True Lip Shape & Vivid Hair Color Inheritance**: Improved two-parent lip shape heritability and cross-race lip, eye, and nose preset blending so offspring inherit parental mouth fullness and shape more accurately across mixed-race pairings (while keeping resting lips cleanly sealed), and fixed vivid/saturated parental hair colors washing out during inheritance.

### Fixed
- **Save-Load, Revert & Shared-Asset Crash Prevention**: Hardened runtime dynamic form tracking, session-revert cleanup, shared eye-alpha material handling, and face-animation synchronization to prevent crashes across save reloads, game reverts, and heavy cosmetic modlists.
- **Child *The New Gentleman* & Non-Beast Tail Isolation**: Spawned children now automatically receive isolated body skins free of adult pelvis slots and stray non-beast tail addons—and strip any stray adult pelvis items—without altering third-party race records or shared adult skins, preventing child body and tail visual glitches.
- **Ongoing-Save Compatibility, Voices & 3D Refresh Timing**: Fixed race conditions where newly spawned or reloaded characters could briefly lose 3D face or hair updates after a mid-session reload, improved graceful fallback when an original parent record is no longer present during spawning or child maturation, fixed young adult Khajiit and Argonian characters receiving human voices (automatically healing previously affected characters on load), fixed dark-lash eye mask and brow-placement glitches, and prevented Khajiit/Argonian cross-species child race mismatches.

---

## v1.0.5

### Changed
- **Simplified, Deterministic Child Race Detection**: Removed the heavy multi-pass startup heuristics (headpart, FormList, skin, and name-pattern guesswork) in favor of straightforward Skyrim race checks—recognizing standard Child-flagged humanoid races, vanilla child races, and playable child-sized races that carry child default voices or child character-creation presets (such as *RS Elven and Beast Children*). Maintaining complex guesswork to compensate for every misconfigured third-party plugin creates brittle edge cases and regressions; it is not MORWHA's responsibility to fix or guess around broken mods—if a third-party mod strips child flags and authors a child race to look like an adult across its flags and properties, that mod needs to fix its own records.

### Fixed
- **Hybrid Child Skin, Tail & Ear Flickering with *The New Gentleman***: Stopped MORWHA from copying adult pelvis slot flags or *The New Gentleman* keywords off playable-child base skins when generating child hybrid/chimera skins, fixing constant flickering on beast-hybrid children (such as Nord-Khajiit children) and ensuring playable child races stay indexed regardless of plugin load order.
- **Freeze Protection Against Malformed Race Plugins**: Guarded all race armor-inheritance checks against circular race references so malformed third-party plugins with self-referencing race records can never freeze Skyrim during startup or runtime spawning.
- **Adult-Sized Flashback Child Races Excluded from Spawning**: Prevented adult-height flashback or quest child races (such as *Sa'chil*'s young flashback race) from entering MORWHA's spawnable child race pool while keeping them excluded from adult spawns.

---

## v1.0.4

### Changed
- **MORWHA No Longer Modifies Any Race Flags or Restores Stripped Child Flags Globally**: MORWHA now treats all vanilla and modded race records and shared body skins as strictly read-only and **never** alters Skyrim's Child race flag in memory. Previously, MORWHA attempted to globally restore the Child race flag and apply adult-mod exclusions across all child races whose Child flag had been removed by playable-child overhauls—doing that globally was out of scope for MORWHA and caused unintended side effects on other mods. MORWHA now applies child protections (essential status and *The New Gentleman* exclusions) strictly to **MORWHA's own spawned children**; if you use a playable-child overhaul that removes Skyrim's Child flag from races, rely on that overhaul's own compatibility patches for non-MORWHA children when needed.

### Fixed
- **Quest Enemies, Bosses & Wildlife No Longer Misidentified as Children**: Fixed a bug in v1.0.3 where certain modded quest enemies, bosses, and juvenile wildlife (such as in *Vigilant*, *Penitus Oculatus*, *Glenmoril*, and animal overhauls) could be misclassified as children and become unkillable in combat.
- **Adult Body & *The New Gentleman* Skins No Longer Blocked**: Fixed shared adult body skins being accidentally tagged with child safety exclusions, restoring normal *The New Gentleman* behavior on adult NPCs.
- **Playable Child Overhaul Detection, Custom Races & Spawned Child Protection**: Fixed playable child race packs (such as *RS Elven and Beast Children* and playable *RS Children* setups) failing to register as available child races when installed alongside certain quest mods or causing custom playable/petite adult races to lose adult head and body detection, and made MORWHA-spawned children essential by default so they remain protected from combat damage on playable child overhauls until grown into adults.
- **Automatic Repair for Adult NPCs Stuck with Child Age Settings**: Existing saves where an adult MORWHA NPC was accidentally assigned a child age setting in v1.0.3 are now automatically repaired on load, restoring their adult voice, outfit, and reroll behavior.

---

## v1.0.3

### Fixed
- **Much Faster Game Startup on Large Modlists**: Reworked how MORWHA scans installed races and headparts when Skyrim launches. Previously, large load orders with thousands of plugins and big hair/cosmetic packs could stall for 1–2 minutes before reaching the main menu; startup scanning now finishes in a fraction of a second with identical NPC results.
- **On-Demand Hair Checking**: Stopped reading every installed hair mesh during game launch just to filter out bald/receding hairstyles. Bald-hair filtering now only runs when a hairstyle is actually picked for a spawned or rerolled NPC, and child races no longer scan adult hair packs unless they have no dedicated child hairs of their own.
- **Startup Timing in Logs**: Added clear startup timing details to `MORWHA.log` so any future load-time issues are easy to spot.

---

## v1.0.2

### Fixed
- **3D Child Eye-Socket Alignment & Unisex Overhaul Eye Pools**: Anchored child eye pools on each winning child race's `primaryEye`, added 3D head orbital-socket probing (`ProbeHeadEyeSocketRightCenter` / `IsEyeMeshAlignedWithHeadSocket`) to reject forehead- or cheek-displaced adult/vanilla eyeballs on child overhaul heads (automatically repairing misaligned or empty child eye pools from socket-aligned sibling child pools on unisex female-derived setups such as *RS Children*), and marked runtime-cloned child eye headparts valid for both male and female child actors.
- **Non-Emissive Mortal Child Eye Preference**: Added active emissive glow detection on `EyeMeshProbe` and prioritized non-emissive winning-plugin eyes across child `primaryEye` selection, canonical eye signature harvesting, and sibling pool repair so glowing vampire/supernatural eyes are never picked as default mortal child eyes.
- **Canonical Child Race Priority & Adult-Head Custom Child Race Filtering**: Tiered child race load-order ranking so canonical `Skyrim.esm` human child races (`0002C659`–`0002C65C`) and races belonging to the active child overhaul plugin family always outrank late-loading ESL follower/quest duplicate child races (for both exact-stem matches and custom `Man` macro-group fallbacks), and skipped non-canonical custom child races that reuse adult humanoid head meshes (`MaleHead.nif` / `FemaleHead.nif` / `*HeadCustomizations.tri`).

---

## v1.0.1

### Fixed
- **Live 3D Head Mesh Extraction (`LiveActorMeshExtractor`)**: Added `BSShaderMaterial::Feature::kFaceGen` (`4`) recognition alongside `kFaceGenRGBTint` fallback, passed the actor's equipped `kFace` headpart EditorID into `FinalizeExtractedHeadScene`, and expanded accessory mesh exclusions (`Maw`, `Teeth`, `Tongue`, `Scalp`, `Hairline`, `Throat`, `Gums`) so oral/scalp mods (e.g. `DeepFit.esp`, modded hair scalps) can no longer shadow the Player's High Poly Head during 3D facial projection.
- **DPF `TESNPC` Sub-Struct Isolation (`TesNpcHydrator`)**: Tracked MORWHA-owned `FaceData`, `HeadRelatedData`, and `tintLayers` heap allocations per `FormID`, detaching any unowned/shared DPF template pointers before writing so newly hydrated spawns never overwrite existing spawns' facial morphs or presets in memory.
- **Cross-Sex & Child-to-Adult Humanoid Skin Brightness Normalization**: Added forehead/cheek diffuse luminance calibration (`±6%` deadband so vanilla and matched skin packs remain untouched) across 1-donor, 2-donor, and young-to-adult maturation paths so modlists with darker Male skin diffuses and brighter Female/Child diffuses produce natural, balanced skin tones without darkening male offspring.
- **Diffuse-Compensated Hair Tinting & Hairline Parity**: Sampled opaque hair strand pixels (`a >= 160` with translucent fallback) so soft fade-to-black hairline textures no longer over-brighten, unified diffuse sampling per unique texture path across hair sub-meshes (keeping hairlines/hairbands matched to the main hair), and added a hue-preserving soft highlight knee (`1.20 → 1.55`) so bright blondes never blow out to HDR neon on darker hair textures.
- **0-Donor Procedural Hair Color Filtering**: Filtered unnatural/neon rainbow `availableHairColors` swatches (e.g. from `DartHairColorsAll`) during 0-donor procedural spawns while leaving 1-donor and 2-donor parental hair inheritance completely untouched.
- **Player Live 3D Eye Iris Stability**: Preferred static eye NIF `corneaUv` coordinates on live-extracted scenes when vertex counts match, eliminating gaze/blink jitter in sampled iris RGB across consecutive spawns.
- **Skyrim SE 1.5.97 / RaceMenu Pre-v2 SKEE Override Safety**: Version-gated `SKEE::IOverrideInterface` connection to `kPluginVersion2` so pre-v2 RaceMenu setups cleanly disable SKEE override calls instead of risking a vtable mismatch crash.

---

## v1.0.0

First stable release of **M.O.R.W.H.A — Mortals On-Demand: Runtime World-Spawning, Heads & Appearance**, graduating the `v0.1.x`–`v0.2.x` alpha series into a complete, freeze-free ESP-less runtime NPC synthesis framework for Skyrim SE, AE, and VR.

### Highlights (v1.0.0 Stable Release)
- **ESP-Less Runtime NPC & FaceGen Synthesis**: Generates visually unique, persistent `RE::TESNPC` records and in-memory FaceGen heads at runtime across `Vanilla` and `High Poly Head` topologies—zero static dummy `ActorBase` pools, zero prebaked head `.nif`/`.dds` exports, and zero `.esp` plugin slots (backed by commit-on-save `DPF.esp` staging, `DynamicNPCRegistry.json`, `'MRWH'` co-save bindings, and automatic cross-save garbage collection).
- **Procedural, Relative & Two-Parent Heredity**: Supports zero-donor procedural mortals, one-donor relatives, and two-donor offspring with skin/hair/iris inheritance, diffuse-compensated hair tinting, `Man × Mer` pointed-ear morphs, age-graded complexions (`YoungAdult`, `Mature`, `MiddleAged`, `Elder`), tiered Oklab skin-harmonized adult female makeup (`[Makeup]` INI & live console controls), and targeted in-place partial rerolls (`mspawn reroll <parts...>`).
- **Young Children & Young-to-Adult Maturation (`mkid` & `mkid grow`)**: Full runtime synthesis of mortal young children (`AgeBracket::Child`) across **Vanilla**, **Simple + TK Children**, and **RS Children Overhaul** (plus optional *Kidmer*, *BeastHHBB*, and *RS Elven and Beast Children* packs and playable-child overhauls), with `The New Gentleman` child-safety guards, automatic loose-VFS `"TailBone01"`–`"TailBone05"` child skeleton splicing, and young-to-adult maturation (`GrowUpMortal` / `MORWHA_GrowUpMortal`) for both MORWHA and external children.
- **2-Tier Beast & Beast-Cross Chimeras**: Automatic `Tier 2 -> Tier 1` cascading across `Humanoid/Mer × {Khajiit, Argonian}` and `Khajiit × Argonian` lineages with 4-map `.mrst` hybrid fur/scale skins (using **Hybrid Skin Stencils `v1.1.0`** — `90` stencils covering adult & child body/head meshes), vertical-slit beast eyes, sharp teeth, beast tails, cat ears, and reptilian/draconic horns.
- **Modder API, Diagnostics & Cross-Runtime Support**: Zero-link C ABI (`MORWHA_PublicAPI.h` v1), native Papyrus & JSON bindings (`MORWHA.psc`), ESP-less runtime `MORWHA_*` heritage/lore keywords, one-command `mspawn diag` debug zip bundles, and MIT-licensed `FatelessAI/CommonLibVR` + Address Library v5 support (Skyrim SE `1.5.97`, AE `1.6.x` / `1.7.x`, and VR).

### Added
- **Async Spawn & Maturation Pipeline (Zero Spawn Freezes)**: Offloaded heavy `.tri`/`.nif`/`.dds` asset loading and facial projection warmup onto a background worker (`BackgroundPrewarmService` & `AsyncSpawnCoordinator`), making `mspawn` / `mkid` console spawns (including 6-actor race-pair batches) and all `MORWHA.psc` Papyrus spawn/grow-up functions (`SpawnTestMortal`, `SpawnRelativeMortal`, `SpawnOffspringMortal`, `SpawnMortalJson`, `GrowUpMortal`, `GrowUpMortalJson`) non-blocking so gameplay no longer hitches or freezes during runtime synthesis.
- **Background Startup Prewarm & Persistent Eye-Iris Disk Cache (`EyeIrisCache.bin`)**: Asynchronously prewarms eye-iris color samples, complexion metadata, and race morph bases after `kDataLoaded` without extending boot or save-load times, persisting content-fingerprinted iris samples to `Data/SKSE/Plugins/MORWHA/EyeIrisCache.bin` (with automatic invalidation when eye textures change).
- **Single-Stream DDS Reader**: Added streaming partial DDS mip decoding (`VfsAssetReader`) to read only the required mip slice instead of buffering entire eye/skin textures on cold scans.

### Improved
- **Dedicated TK / Simple Children & RS Children Juvenile Synthesis Pipelines**: Separated `.tri`-detected `VanillaMorphable` child rigs (Vanilla, Simple Children, TK Children) from `AdultDerived` child rigs (RS Children Overhaul) into independent synthesis paths so tuning TK / Simple Children never alters RS Children morphs. Harvests per-`(race, sex)` child-native `NAM9`/`NAMA` face anchors from installed child NPCs (`SimpleChildren.esp`, `FacegenForKids.esp`, `Skyrim.esm`, etc.) and pairs them with dedicated juvenile morph transfer, natural chin/eye-depth/brow ranges, and expanded face/eye headpart variety—significantly boosting sibling facial diversity and natural boy/girl structure on TK / Simple Children.

---

## v0.2.3-alpha

### Changed
- **SKSE Runtime & Compatibility**: Rebuilt `MORWHA.dll` against MIT-licensed `FatelessAI/CommonLibVR` with Address Library v5 support (covering Skyrim SE `1.5.97`, AE `1.6.x` / `1.7.x`, and VR).

### Fixed
- **Off-Cell 3D Sync Stability**: Deferred queued 3D hair, skin, and FaceGen shader syncs for unloaded off-cell dynamic mortals until their cell attaches and canceled pending syncs on actor unload, preventing unnecessary background sync work during save loads and cell transitions.

---

## v0.2.2-alpha

### Fixed
- **Overridden Vanilla Form Reference Serialization**: Resolved persisted `PluginFormRef` owning plugins from each static FormID's compile index (`LookupLoadedModByIndex` / `LookupLoadedLightModByIndex`, rejecting dynamic `0xFFxxxxxx` forms) instead of `TESForm::GetFile(0)`. Prevents vanilla `Skyrim.esm` placed `ACHR` references overridden by third-party ESPs (e.g. `3DNPC.esp`) from being recorded under the overriding plugin in `DynamicNPCRegistry.json` and failing `TESDataHandler::LookupForm` on reload or follow-up operations.

---

## v0.2.1-alpha

### Added
- **Player Setup & Young Children Guides**: Added `docs/PLAYER_SETUP_GUIDE.md` (plain-English setup guide for young children and beast chimeras) and `docs/YOUNG_CHILDREN_GUIDE.md` (linked from `README.md` and `docs/CHIMERA_REQUIREMENTS.md`) documenting full setup, load order, and compatibility rules for Vanilla, RS Children Overhaul, and Simple/TK Children ecosystems plus optional Mer and Beast child packs.

### Improved
- **Geometry-Aware Young Children Facial Synthesis (TK / Simple & RS Children)**: Separated soft unisex child rigs (TK / Simple Children) from full-strength adult-derived child rigs (RS Children) purely via preset/slider RMS geometry — boosting sibling individuality and boy-vs-girl structure on soft child rigs while restoring soft, childlike facial proportions on RS Children. Added sparse rest-pose preset fallback for unlocked-`MPAV` child overhauls (preventing `RSChildren.esp` rest-pose tables from locking all Nord/Imperial/Breton children onto a single eye/mouth preset), attenuated adult eye-narrowing aperture deltas on juveniles, and added non-orbital ridge outlier protection against oversized orbital `.tri` morphs (`EyesForward`).
- **Adult Female Makeup Calibration**: Softened default `Bare` / `Soft` / `Defined` / `Elder` opacity curves, added fair-skin contrast attenuation so makeup blends naturally on pale complexions, and tightened `mspawn reroll makeup` variation thresholds.
- **Child HeadPart, Hair & Outfit Compatibility**: Added geometry-verified runtime `.tri` binding (`ChildHeadPartCompatSupport`) for unpatched custom child races (e.g. *Kidmer* alongside TK/Simple/RS Children), backfilled sparse Mer child hair pools from validated Man child hair meshes, inferred unflagged child hair sex from paths/names, added legacy `NiTriShape` parsing in `FaceGeomNifParser`, added clean-vs-freckled child `kFace` variant selection, preserved mod-owned custom-race face textures (e.g. *BeastHHBB* child subraces), and expanded custom child outfit discovery to prefer hatless mod outfits with complete `_0`/`_1` weight-slider pairs.

### Fixed
- **Diffuse-Compensated Hair Tinting**: Compensated runtime `kHairTint` multipliers against dark or tinted hair diffuse textures (e.g. TK Children and modded hairs) so children and adults inherit accurate parental hair colors instead of turning muddy brown or overly dark.
- **Sculpted-Frown Child Head Neutralization**: Detected baked downward mouth-corner frowns on custom child head NIFs (e.g. *Kidmer* Dunmer), neutralized them via per-vertex `"FOD"` counter-deltas, and penalized stacked frowning `LipType` presets without restricting mouth variety on neutral-base child heads.
- **Child Hybrid Chimera Skin Base Calibration**: Calibrated overly bright or heavily peach-biased child base diffuses into Skyrim's tintable soft-light range so pale Nord, golden Altmer, dark Redguard, and ashen Dunmer child hybrid skins render faithfully.
- **Argonian Horn Close-Camera Culling**: Stopped mutating `local.scale` on skinned horn meshes (which broke `BSTriShape` translate/`modelBound` offset cancellation on `NK_HornSlider` `dragon_horns_*.nif`) and re-anchored/expanded horn culling spheres around `NPC Head [Head]` so Argonian hybrid horns stay visible at close camera range.
- **Adult Lip Elevation & Female Brow Guardrails**: Tightened adult `LipUpDown` (`[-0.45, +0.45]`) and adult female `BrowDown` (`>= -0.28`) bounds to prevent lip distortion and harsh brow scowls.
- **`GrowUpMortal` In-Place Spawn Anchor**: Fixed in-place maturation (`replaceChild = true`) of MORWHA-tracked young children to spawn the replacement adult at the caller-supplied anchor reference instead of forcing the child's coordinates, preserving the child's facing angle only when spawning at the child's own position.

---

## v0.2.0-alpha

### Added
- **Young Children (`AgeBracket::Child` & `mkid`)**: Full runtime synthesis of mortal young children across **Vanilla**, **Simple + TK Children**, and **RS Children Overhaul** (plus optional *Kidmer*, *BeastHHBB*, and *RS Elven and Beast Children* packs, including playable-child overhauls that strip `Flag::kChild`), featuring juvenile morph/stature/weight regression, skull-dome-validated child hairstyles, neck-seam-validated child outfits, `The New Gentleman` child-safety exclusions (`TNG_Ignored`/`TNG_Excluded`/`TNG_Ungentified`, zero Slot 52 addons), automatic loose-VFS `"TailBone01"`–`"TailBone05"` child skeleton splicing with zero-restart RAM `NiNode` prototype patching for Tier-2 tails, and **28 new young-child `.mrst` hybrid fur/scale stencils** (`90` total in **Hybrid Skin Stencils `v1.1.0`**).
- **Young-to-Adult Maturation (`mkid grow` / `mspawn grow`, `GrowUpMortal`, `GrowUpMortalJson`, `MORWHA_GrowUpMortal`)**: Extrapolates MORWHA-tracked young children (default `replace` in-place DPF upgrade) or external young children (Vanilla orphans, RS Children, TKAA, Fertility Mode Reloaded, Beeing Female — default `keep` side-by-side preview) plus `0`, `1`, or `2` optional adult parents into `YoungAdult`, `Mature`, `MiddleAged`, or `Elder` adults while preserving ancestry, complexion, stature, weight, skin/hair/iris coloration, chimera accessories/skins, and RPG overrides.
- **Tiered Adult Female Makeup & `[Makeup]` INI Controls**: Replaces flat random makeup swatches with a 3-tier (`Bare` / `Soft` / `Defined`, softened for `Elder`) Oklab skin/hair-harmonized makeup synthesizer calibrated to Skyrim's FaceGen shader across blush, eyeshadow, eyeliner, and lips (layered in `CheekColor -> EyeSocketUpper -> Eyeliner -> LipColor` order with automatic multi-mask selection for makeup mods), configurable via `[Makeup]` opacity scales in `MORWHA.ini` (`fFemaleMakeupIntensity`, `fLipOpacityScale`, `fEyelinerOpacityScale`, `fBlushOpacityScale`, `fEyeshadowOpacityScale` in `[0.0..2.0]`) and live console control (`mspawn set makeup <0.0..2.0|on|off|default>`).
- **Targeted Partial Reroll (`mspawn reroll <parts...>`)**: Reroll specific features in-place without regenerating the entire NPC — supporting face-shape clusters (`face`, `eyes`, `eye_shape`, `nose`, `brows`, `brow_shape`, `mouth`, `cheeks`, `jaw`, `chin`), head parts (`hair`, `eye_color`, `brow_style`, `beard`, `scars`), makeup (`makeup`, `lips`, `eyeliner`, `blush`, `eyeshadow`), colors/skin (`skin`, `hair_color`, `complexion`), mixed-heritage & chimera traits (`ears`, `pointed_ears` with independent `earMorphSeed`, `cat_ears`, `horns`, `teeth`, `tail`, `hybrid_skin`, `chimera`), `body`, and `voice` (run `mspawn reroll parts` in-game for the full list).

### Improved
- **Orbital & Oral Clearance Guardrails**: Hardened eye/mouth Z-buffer clearance sanitization across adult, juvenile, and partial face-cluster rerolls to prevent eyeball bulging or teeth clipping.

### Fixed
- **Man × Mer Pointed Ear Morphs**: Fixed chargen `.tri` quantization/feathering noise canceling cross-race pinna ear morphs on female and child heads, and fixed `Mortal3dSyncService` / `DiagnosticBundleBuilder` to patch Skyrim's `"FOD"` (`BSFaceGenBaseMorphExtraData`) with RTTI fallback so half-Mer pointed ears persist across live FaceGen animation frames on both Vanilla and High Poly Head meshes.

---

## v0.1.1-alpha

### Added
- **Diagnostic Bundle Exporter (`mspawn diag`)**: Added `mspawn diag [actorHex|player]` to package logs, `MORWHA.ini`, load order, loaded SKSE DLLs, NPC/donor records, live 3D shader/material state, VFS `.dds`/`.nif`/`.tri` headers, and `64x64` `.bmp` previews into a compact `.zip` under `Data/SKSE/Plugins/MORWHA/Diagnostics/` for modlist troubleshooting.

### Improved
- **Man x Mer Mixed-Heritage Offspring**: Stronger cross-parent facial structure, eye/eyebrow inheritance, and blended half-pointed / half-rounded Manmer ear shapes regardless of which parent's base race is selected.
- **Documentation**: Added step-by-step installation instructions for the Core framework and Hybrid Skin Stencils archives in `README.md`.

### Fixed
- **Youthful Complexions & RSV Compatibility**: Fixed `YoungAdult` spawns occasionally rolling `Age40`/`Age50` facial detail maps across vanilla and third-party skin overhauls (`BnP`, `Modpocalypse`), refined `YoungAdult` voice pools, synchronized `RSVyoung` / `RSVold` runtime keywords when **Racial Skin Variance (RSV)** is installed, and preserved SPID/external `TESNPC::skin` records across `mspawn reroll` and `UpdateMortal` (respawning cleanly when `race` or `sex` changes) to prevent head/body neck-seam mismatches.
- **Eye Pool Filtering**: Excluded unilateral blind and split-eye heterochromia `BGSHeadPart` meshes from generated eye pools.
- **Youthful Hair Pigmentation**: Prevented `YoungAdult` and `Mature` Humanoid offspring from inheriting senescent grey/silver hair from elderly donors or developing greenish hair tint casts.
- **Hybrid Chimera Skin Specular & Subsurface Seamlessness**: Added native `BC4` (`BC4U` / `ATI1` / `DX10` `BC4_UNORM`), `BC2`, and `24-bit` DDS decoding so single-channel specular maps from skin overhauls (`The New Gentleman`, `CBBE`) preserve their matte specular levels and aspect ratios instead of falling back to glossy highlights, corrected runtime `BGSTextureSet` subsurface (`kSubsurfaceTint`) and detail (`kDetailMap`) slot bindings across head/body/hand/tail hybrid textures to eliminate neck-seam lighting discontinuities, and bumped the generated skin cache format (`v4`) to automatically regenerate stale cached textures on launch.
- **Orc Chimera Mouths**: Prevented human-UV sharp-teeth swaps (`BnP RSV Teeth` / `Sharpened Teeth`) from applying onto Orc tusked mouths.

---

## v0.1.0-alpha

### Added
- Initial public alpha release of **M.O.R.W.H.A — Mortals On-Demand: Runtime World-Spawning, Heads & Appearance** (`MORWHA.dll`, `MORWHA.psc`, `MORWHA_PublicAPI.h` v1, and 2-tier Beast/Mixed-Heritage synthesis).
