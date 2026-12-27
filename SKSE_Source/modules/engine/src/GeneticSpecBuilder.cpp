#include "morwha/engine/GeneticSpecBuilder.h"

#include "SpecAssemblyInternal.h"

#include "morwha/core/MorwhaCore.h"
#include "morwha/engine/AgeProfileResolver.h"
#include "morwha/engine/BeastTintSynthesizer.h"
#include "morwha/engine/ChildRaceCatalog.h"
#include "morwha/engine/ChimeraSpecBuilder.h"
#include "morwha/engine/DpfClient.h"
#include "morwha/engine/EngineLogging.h"
#include "morwha/engine/FaceAnchorCatalog.h"
#include "morwha/engine/FormRefResolver.h"
#include "morwha/engine/HeadPartPoolIndexer.h"
#include "morwha/engine/TesNpcHydrator.h"
#include "morwha/engine/TriProjectorCache.h"
#include "morwha/engine/VfsAssetReader.h"
#include "morwha/state/DynamicNpcRegistry.h"
#include "morwha/state/FaceAnchorPreset.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <limits>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <RE/B/BGSVoiceType.h>
#include <RE/T/TESDataHandler.h>

namespace MORWHA::Engine {

    namespace {

        constexpr std::uint32_t kCitizenClassFormId = 0x01326Bu;
        constexpr std::uint32_t kFarmClothesOutfitFormId = 0x01DC10u;

        [[nodiscard]] State::PluginFormRef MatchNearestHairColorForm(
            const RE::TESRace::FaceRelatedData* faceRelated,
            Foundation::RgbColor targetHairColor) {
            if (faceRelated && faceRelated->availableHairColors &&
                !faceRelated->availableHairColors->empty()) {
                RE::BGSColorForm* bestForm = nullptr;
                std::uint32_t bestDist = (std::numeric_limits<std::uint32_t>::max)();
                for (auto* cand : *faceRelated->availableHairColors) {
                    if (!cand) {
                        continue;
                    }
                    const auto dist = ColorDistanceSq(targetHairColor, ToRgbColor(cand->color));
                    if (dist < bestDist) {
                        bestDist = dist;
                        bestForm = cand;
                    }
                }
                if (bestForm) {
                    return MakePluginFormRef(bestForm);
                }
            }
            if (faceRelated && faceRelated->defaultHairColor) {
                return MakePluginFormRef(faceRelated->defaultHairColor);
            }
            return {};
        }

        [[nodiscard]] Core::ChildFaceVariantKind ClassifyChildFaceHeadPart(
            const RE::BGSHeadPart* hp) noexcept {
            if (!hp) {
                return Core::ChildFaceVariantKind::Excluded;
            }
            const char* hpEdid = hp->GetFormEditorID();
            const char* texEdid = hp->textureSet ? hp->textureSet->GetFormEditorID() : nullptr;
            const char* diffPath =
                hp->textureSet
                    ? hp->textureSet->textures[RE::BSTextureSet::Textures::kDiffuse].textureName.c_str()
                    : nullptr;
            const char* detPath =
                hp->textureSet
                    ? hp->textureSet->textures[RE::BSTextureSet::Textures::kDetailMap].textureName.c_str()
                    : nullptr;
            return Core::ClassifyChildFaceHeadPartVariant(
                hpEdid ? hpEdid : "",
                texEdid ? texEdid : "",
                diffPath ? diffPath : "",
                detPath ? detPath : "");
        }

        [[nodiscard]] RE::BGSHeadPart* SelectChildFaceHeadPartVariant(
            const RaceSexHeadPartPool* pool,
            const RE::TESRace::FaceRelatedData* faceRelated,
            Foundation::Seed64 seed) {
            if (!pool || !pool->primaryFace) {
                return nullptr;
            }
            // Only vary kFace complexion variants when the race does not provide its own
            // faceDetailsTextureSets (which AgeProfileResolver overrides on top of kFace).
            const bool hasRaceFaceDetails =
                faceRelated &&
                (faceRelated->defaultFaceDetailsTextureSet != nullptr ||
                 (faceRelated->faceDetailsTextureSets && !faceRelated->faceDetailsTextureSets->empty()));
            if (hasRaceFaceDetails || pool->faces.size() <= 1u) {
                return pool->primaryFace;
            }

            std::vector<RE::BGSHeadPart*> variants;
            std::vector<Core::ChildFaceVariantKind> kinds;
            variants.reserve(pool->faces.size());
            kinds.reserve(pool->faces.size());

            auto primaryKind = ClassifyChildFaceHeadPart(pool->primaryFace);
            if (primaryKind == Core::ChildFaceVariantKind::Excluded) {
                primaryKind = Core::ChildFaceVariantKind::Clean;
            }
            variants.push_back(pool->primaryFace);
            kinds.push_back(primaryKind);

            for (RE::BGSHeadPart* cand : pool->faces) {
                if (!cand || cand == pool->primaryFace || !cand->textureSet ||
                    cand->extraParts.size() != pool->primaryFace->extraParts.size() ||
                    !HeadPartPoolIndexer::HaveIdenticalHeadPartGeometry(cand, pool->primaryFace)) {
                    continue;
                }
                const auto kind = ClassifyChildFaceHeadPart(cand);
                if (kind == Core::ChildFaceVariantKind::Excluded) {
                    continue;
                }
                const bool dupTexture = std::ranges::any_of(variants, [&](const RE::BGSHeadPart* existing) {
                    return existing->textureSet == cand->textureSet;
                });
                if (!dupTexture) {
                    variants.push_back(cand);
                    kinds.push_back(kind);
                }
            }
            if (variants.size() <= 1u) {
                return pool->primaryFace;
            }

            const std::size_t chosenIdx =
                Core::SelectChildFaceHeadPartVariantIndex(kinds, 0u, seed);
            return variants[(std::min)(chosenIdx, variants.size() - 1u)];
        }

        [[nodiscard]] RE::BGSHeadPart* SelectInheritedOrPooledEye(
            const std::vector<RE::BGSHeadPart*>& pooledEyes,
            std::size_t nativePoolCount,
            const std::optional<Core::EyeTarget>& targetIris,
            bool allowSupernaturalEyes,
            bool allowDarkScleraEyes,
            bool preferSlitPupil,
            Foundation::TopologyPool topology,
            RE::TESNPC* presetNpc,
            RE::TESRace* targetRace,
            const RE::TESRace::FaceRelatedData* faceRelated,
            Foundation::Sex targetSex,
            bool smpLoaded,
            std::mt19937_64& rng) {
            if (!pooledEyes.empty()) {
                const auto tEyeStart = std::chrono::steady_clock::now();
                const VfsReadCounters vfsBefore = SnapshotVfsReadCounters();
                auto& cache = TriProjectorCache::GetSingleton();
                std::vector<Core::EyeSample> poolSigs;
                poolSigs.reserve(pooledEyes.size());
                for (const auto* cand : pooledEyes) {
                    poolSigs.push_back(cache.GetOrDecodeEyeHeadPartIris(cand));
                }
                const double eyeDecodeMs =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tEyeStart).count();
                const VfsReadCounters vfsAfter = SnapshotVfsReadCounters();
                MORWHA_LOG_DEBUG(
                    "SpawnTiming[EyePool]: race={:08X} sex={} topo={} pool={} decode={:.1f}ms (full={}, hdr={}, slice={}, bsaDrains={}, drainedKB={:.1f})",
                    targetRace ? targetRace->GetFormID() : 0u,
                    static_cast<unsigned>(targetSex),
                    static_cast<unsigned>(topology),
                    pooledEyes.size(),
                    eyeDecodeMs,
                    vfsAfter.fullReads - vfsBefore.fullReads,
                    vfsAfter.headerReads - vfsBefore.headerReads,
                    vfsAfter.sliceReads - vfsBefore.sliceReads,
                    vfsAfter.sliceSeekFallbacks - vfsBefore.sliceSeekFallbacks,
                    static_cast<double>(vfsAfter.sliceDrainedBytes - vfsBefore.sliceDrainedBytes) / 1024.0);

                const std::uint64_t choiceRoll = rng();
                if (const auto chosenIdx = Core::SelectEyePoolIndex(
                        poolSigs,
                        targetIris,
                        allowSupernaturalEyes,
                        allowDarkScleraEyes,
                        preferSlitPupil,
                        choiceRoll,
                        nativePoolCount);
                    chosenIdx.has_value() && *chosenIdx < pooledEyes.size()) {
                    RE::BGSHeadPart* chosen = pooledEyes[*chosenIdx];
                    const auto& sig = poolSigs[*chosenIdx];
                    const auto previewRgb = Core::GetEyeSamplePreviewRgb(sig);
                    MORWHA_LOG_INFO(
                        "GeneticSpecBuilder: Selected pooled eye {:08X} ('{}') (altPupil={}, previewRgb=({},{},{}))",
                        chosen->GetFormID(),
                        chosen->GetFormEditorID() ? chosen->GetFormEditorID() : "",
                        Core::HasEyeSampleAltPupil(sig),
                        previewRgb.r,
                        previewRgb.g,
                        previewRgb.b);
                    return chosen;
                }

                std::uniform_int_distribution<std::size_t> dist(0, pooledEyes.size() - 1);
                return pooledEyes[dist(rng)];
            }
            return FindFallbackHeadPart(
                RE::BGSHeadPart::HeadPartType::kEyes,
                topology,
                presetNpc,
                targetRace,
                faceRelated,
                targetSex,
                smpLoaded);
        }

    }  // namespace

    namespace Detail {

        const RE::TESRace::FaceRelatedData::TintAsset* SelectRaceTintAssetForMakeup(
            const RE::TESRace::FaceRelatedData* faceRelated,
            State::TintSemanticType semanticType,
            std::uint32_t styleRoll) {
            if (!faceRelated || !faceRelated->tintMasks) {
                return nullptr;
            }
            const auto targetType = static_cast<std::uint8_t>(semanticType);
            std::vector<const RE::TESRace::FaceRelatedData::TintAsset*> textured;
            std::vector<const RE::TESRace::FaceRelatedData::TintAsset*> fallback;
            for (const auto* asset : *faceRelated->tintMasks) {
                if (!asset || asset->texture.skinTone.underlying() != targetType) {
                    continue;
                }
                const char* texPath = asset->texture.file.textureName.c_str();
                if (texPath && texPath[0] != '\0') {
                    textured.push_back(asset);
                } else {
                    fallback.push_back(asset);
                }
            }
            const auto& pool = !textured.empty() ? textured : fallback;
            if (pool.empty()) {
                return nullptr;
            }
            return pool[static_cast<std::size_t>(styleRoll) % pool.size()];
        }

        float ResolveRaceSexHeight(const RE::TESRace* race, Foundation::Sex sex) noexcept {
            if (!race) {
                return 1.0f;
            }
            const auto idx = static_cast<std::size_t>(sex);
            const float h = (idx < RE::SEXES::kTotal) ? race->data.height[idx] : 1.0f;
            return (std::isfinite(h) && h > 0.2f) ? std::clamp(h, 0.75f, 1.35f) : 1.0f;
        }

        RacialAnchorContext BuildTargetAnchorContext(
            RE::TESRace* race,
            const RE::TESRace::FaceRelatedData* faceRelated,
            Foundation::Sex sex,
            std::uint64_t rngSeed,
            std::mt19937_64& rng,
            Core::JuvenileHeadRigKind juvenileRigKind) {
            RacialAnchorContext ctx{};
            std::vector<RE::TESNPC*> validPresets;
            if (faceRelated && faceRelated->presetNPCs && !faceRelated->presetNPCs->empty()) {
                validPresets.reserve(faceRelated->presetNPCs->size());
                for (auto* candidate : *faceRelated->presetNPCs) {
                    if (candidate && candidate->faceData) {
                        validPresets.push_back(candidate);
                    }
                }
                if (!validPresets.empty()) {
                    std::uniform_int_distribution<std::size_t> dist(0, validPresets.size() - 1);
                    ctx.presetNpc = validPresets[dist(rng)];
                }
            }

            if (IsEffectiveChildRace(race)) {
                const auto childNativePool =
                    HeadPartPoolIndexer::GetSingleton().GatherChildNativeMorphPool(race, sex);
                const bool useNativeChildAnchors =
                    (childNativePool.size() >= 3u) &&
                    ((juvenileRigKind == Core::JuvenileHeadRigKind::VanillaMorphable) ||
                     Core::HasStrongChildNativeProportionOffset(childNativePool));
                if (useNativeChildAnchors) {
                    ctx.anchorMorphs = Core::SampleAnchorFromPool(
                        childNativePool,
                        Foundation::Seed64{ rngSeed ^ 0xA4C0FFEE12345678ull },
                        0.85f,
                        0.40f);
                    ctx.usedCatalogAnchors = true;
                    return ctx;
                }
            }

            const auto anchorPool = FaceAnchorCatalog::GetSingleton().GatherMorphPoolForRace(race, sex);
            if (!anchorPool.empty()) {
                ctx.anchorMorphs = Core::SampleAnchorFromPool(
                    anchorPool,
                    Foundation::Seed64{ rngSeed ^ 0xA4C0FFEE12345678ull });
                ctx.usedCatalogAnchors = true;
            } else {
                std::vector<RE::TESNPC*> morphSamplePresets = validPresets;
                if (!Core::HasSufficientPresetDiversity(morphSamplePresets.size())) {
                    const auto peerPresets =
                        HeadPartPoolIndexer::GetSingleton().GatherCompatiblePeerPresets(race, sex);
                    for (auto* peer : peerPresets) {
                        if (peer && std::ranges::find(morphSamplePresets, peer) == morphSamplePresets.end()) {
                            morphSamplePresets.push_back(peer);
                        }
                    }
                }
                RE::TESNPC* morphAnchorNpc = ctx.presetNpc;
                if (!morphSamplePresets.empty()) {
                    std::uniform_int_distribution<std::size_t> mDist(0, morphSamplePresets.size() - 1);
                    morphAnchorNpc = morphSamplePresets[mDist(rng)];
                }
                if (morphAnchorNpc && morphAnchorNpc->faceData) {
                    for (std::size_t i = 0; i < Foundation::kVanillaFaceMorphCount; ++i) {
                        const float rawMorph = morphAnchorNpc->faceData->morphs[i];
                        ctx.anchorMorphs.morphs[i] = std::isfinite(rawMorph) ? rawMorph : 0.0f;
                    }
                    ctx.anchorMorphs.parts[0] = morphAnchorNpc->faceData->parts[0];
                    ctx.anchorMorphs.parts[1] = Foundation::kUnusedFacePartPreset;
                    ctx.anchorMorphs.parts[2] = morphAnchorNpc->faceData->parts[2];
                    ctx.anchorMorphs.parts[3] = morphAnchorNpc->faceData->parts[3];
                }
            }
            return ctx;
        }

        Foundation::RgbColor SampleRacialSkinColor(
            const RE::TESRace::FaceRelatedData* faceRelated,
            std::mt19937_64& rng) {
            if (const auto* skinAsset = FindRaceTintAsset(
                    faceRelated, State::TintSemanticType::SkinTone, State::kUnsetExplicitTintIndex)) {
                std::vector<Foundation::RgbColor> skinSwatches;
                skinSwatches.reserve(skinAsset->presets.colors.size());
                for (std::uint32_t i = 0; i < skinAsset->presets.colors.size(); ++i) {
                    const auto* col = skinAsset->presets.colors[i];
                    if (!col) {
                        continue;
                    }
                    const float rawAlpha =
                        (i < skinAsset->presets.defaultValues.size() &&
                         std::isfinite(skinAsset->presets.defaultValues[i]))
                            ? skinAsset->presets.defaultValues[i]
                            : 1.0f;
                    skinSwatches.push_back(CompositeTintOverMidGrey(col->color, rawAlpha));
                }
                if (!skinSwatches.empty()) {
                    std::uniform_int_distribution<std::size_t> idxDist(0, skinSwatches.size() - 1);
                    std::uniform_real_distribution<float> blendDist(0.25f, 0.75f);
                    const auto c1 = skinSwatches[idxDist(rng)];
                    const auto c2 = skinSwatches[idxDist(rng)];
                    return Core::MixColors(c1, c2, blendDist(rng));
                }
            }
            return Foundation::RgbColor{ 128, 128, 128 };
        }

        Foundation::RgbColor SampleRacialHairColor(
            const RE::TESRace::FaceRelatedData* faceRelated,
            std::mt19937_64& rng) {
            if (faceRelated && faceRelated->availableHairColors &&
                !faceRelated->availableHairColors->empty()) {
                std::vector<RE::BGSColorForm*> naturalSwatches;
                std::vector<RE::BGSColorForm*> allSwatches;
                for (auto* col : *faceRelated->availableHairColors) {
                    if (!col) {
                        continue;
                    }
                    allSwatches.push_back(col);
                    if (Core::IsNaturalProceduralHairSwatch(ToRgbColor(col->color))) {
                        naturalSwatches.push_back(col);
                    }
                }
                const auto& pool = !naturalSwatches.empty() ? naturalSwatches : allSwatches;
                if (!pool.empty()) {
                    std::uniform_int_distribution<std::size_t> idxDist(0, pool.size() - 1);
                    std::uniform_real_distribution<float> blendDist(0.15f, 0.85f);
                    auto* h1 = pool[idxDist(rng)];
                    auto* h2 = pool[idxDist(rng)];
                    return Core::MixColors(
                        ToRgbColor(h1->color), ToRgbColor(h2->color), blendDist(rng));
                }
            }
            if (faceRelated && faceRelated->defaultHairColor) {
                return ToRgbColor(faceRelated->defaultHairColor->color);
            }
            return Foundation::RgbColor{ 64, 44, 32 };
        }

        std::array<float, 18> SampleContinuousMorphNoise(std::mt19937_64& rng) {
            std::array<float, 18> out{};
            std::normal_distribution<float> dist(0.0f, 0.08f);
            for (float& v : out) {
                v = std::clamp(dist(rng), -0.20f, 0.20f);
            }
            return out;
        }

        std::optional<State::DynamicNpcSpec> AssembleDynamicNpcSpec(
            std::string slotKey,
            std::string displayName,
            Foundation::DonorMode donorMode,
            RE::TESRace* targetRace,
            Foundation::Sex targetSex,
            Foundation::Seed64 seed,
            Foundation::FaceMorphVector faceMorphs,
            Foundation::RgbColor skinColor,
            Foundation::RgbColor hairColor,
            float weight,
            float height,
            const std::optional<Core::EyeTarget>& targetIris,
            const SynthesisSettings& settings,
            RE::TESNPC* presetNpc,
            const RE::TESRace::FaceRelatedData* faceRelated,
            Foundation::TopologyPool chosenTopology,
            std::mt19937_64& rng,
            const RE::TESRace* optionalSecondRaceForNoseEyes,
            const RE::TESRace* optionalOtherParentRaceForEyes,
            bool inheritedDarkSclera,
            const ExtractedEngineDonor* optionalPrimaryDonor,
            const ExtractedEngineDonor* optionalSecondaryDonor,
            Foundation::AgeBracket requestedAgeBracket,
            bool preferOtherParentEyes,
            bool preferOtherParentBrows,
            bool preserveSolvedDiscreteParts,
            const std::array<float, 4>& lipSculptResidual) {
            const auto tAssembleStart = std::chrono::steady_clock::now();
            double orbitalMs = 0.0;
            double childDefaultsMs = 0.0;
            double eyeSelectMs = 0.0;
            double ageProfileMs = 0.0;

            const bool smpLoaded = DpfClient::GetSingleton().IsSmpLoaded();

            const auto effectiveAge =
                Core::ResolveAgeBracket(requestedAgeBracket, donorMode, seed);
            const bool isChildSpec =
                (effectiveAge == Foundation::AgeBracket::Child) || IsEffectiveChildRace(targetRace);
            const bool staticChildHead =
                IsEffectiveChildRace(targetRace) &&
                !ChildRaceCatalog::GetSingleton().HasDynamicChargenTri(targetRace, targetSex);

            State::DynamicNpcSpec spec{};
            spec.slotKey = std::move(slotKey);
            spec.displayName = std::move(displayName);
            spec.donorMode = donorMode;
            spec.topology = chosenTopology;
            spec.seed = seed;
            spec.raceRef = MakePluginFormRef(targetRace);
            spec.sex = targetSex;
            spec.templateNpcRef = MakePluginFormRef(presetNpc);
            if (staticChildHead) {
                spec.faceMorphs = Foundation::FaceMorphVector{};
                for (auto& p : spec.faceMorphs.parts) {
                    p = Foundation::kUnusedFacePartPreset;
                }
            } else {
                spec.faceMorphs = faceMorphs;
                spec.lipSculptResidual = isChildSpec ? std::array<float, 4>{} : lipSculptResidual;
                if (presetNpc && presetNpc->faceData) {
                    for (const std::size_t slot : { std::size_t{ 0 }, std::size_t{ 2 }, std::size_t{ 3 } }) {
                        if (spec.faceMorphs.parts[slot] == Foundation::kUnusedFacePartPreset &&
                            presetNpc->faceData->parts[slot] >= 0) {
                            spec.faceMorphs.parts[slot] = presetNpc->faceData->parts[slot];
                        }
                    }
                }
                const RE::TESRace* effectiveSecondRace = isChildSpec ? nullptr : optionalSecondRaceForNoseEyes;
                const bool allowSharedTriForSanitize = isChildSpec;
                SanitizeFaceMorphPartsForRace(
                    spec.faceMorphs,
                    targetRace,
                    targetSex,
                    faceRelated,
                    effectiveSecondRace,
                    allowSharedTriForSanitize);
                {
                    const auto allowedNoseForTarget = CollectAllowedMorphPresets(
                        targetRace, targetSex, faceRelated, 0u, effectiveSecondRace, allowSharedTriForSanitize);
                    const auto allowedEyesForTarget = CollectAllowedMorphPresets(
                        targetRace, targetSex, faceRelated, 2u, effectiveSecondRace, allowSharedTriForSanitize);
                    const auto allowedMouthForTarget = CollectAllowedMorphPresets(
                        targetRace, targetSex, faceRelated, 3u, effectiveSecondRace, false);
                    const auto tOrbStart = std::chrono::steady_clock::now();
                    if (!preserveSolvedDiscreteParts &&
                        (donorMode == Foundation::DonorMode::ZeroDonorProcedural ||
                         optionalPrimaryDonor == nullptr)) {
                        TriProjectorCache::GetSingleton().SampleProceduralDiscretePresetsForTarget(
                            targetRace,
                            targetSex,
                            chosenTopology,
                            spec.faceMorphs,
                            allowedNoseForTarget,
                            allowedEyesForTarget,
                            allowedMouthForTarget,
                            isChildSpec,
                            seed);
                    }
                    TriProjectorCache::GetSingleton().EnforceOrbitalClearanceForTarget(
                        targetRace,
                        targetSex,
                        chosenTopology,
                        spec.faceMorphs,
                        allowedEyesForTarget,
                        allowedMouthForTarget,
                        isChildSpec);
                    orbitalMs =
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tOrbStart).count();
                }
            }

            const auto sexIdx = static_cast<std::size_t>(targetSex);
            if (targetRace->defaultVoiceTypes[sexIdx]) {
                spec.voiceTypeRef = MakePluginFormRef(targetRace->defaultVoiceTypes[sexIdx]);
            }
            if (isChildSpec) {
                const auto tChildStart = std::chrono::steady_clock::now();
                ApplyVanillaChildDefaultsToSpec(spec);
                childDefaultsMs =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tChildStart).count();
            } else {
                spec.npcClassRef = State::PluginFormRef{ "Skyrim.esm", kCitizenClassFormId };
                spec.defaultOutfitRef = State::PluginFormRef{ "Skyrim.esm", kFarmClothesOutfitFormId };
            }

            if (faceRelated->defaultFaceDetailsTextureSet) {
                spec.faceTextureSetRef = MakePluginFormRef(faceRelated->defaultFaceDetailsTextureSet);
            } else if (presetNpc && presetNpc->headRelatedData && presetNpc->headRelatedData->faceDetails) {
                spec.faceTextureSetRef = MakePluginFormRef(presetNpc->headRelatedData->faceDetails);
            } else if (faceRelated->faceDetailsTextureSets && !faceRelated->faceDetailsTextureSets->empty()) {
                for (auto* tex : *faceRelated->faceDetailsTextureSets) {
                    if (tex) {
                        spec.faceTextureSetRef = MakePluginFormRef(tex);
                        break;
                    }
                }
            }

            const auto* pool =
                HeadPartPoolIndexer::GetSingleton().GetPool(targetRace, targetSex, chosenTopology);
            auto appendChosenPart = [&](RE::BGSHeadPart* part) {
                if (!part) {
                    return;
                }
                auto ref = MakePluginFormRef(part);
                if (!ref.IsEmpty()) {
                    spec.headParts.push_back(std::move(ref));
                }
            };
            auto pickFromVec = [&](const std::vector<RE::BGSHeadPart*>& vec,
                                   RE::BGSHeadPart::HeadPartType type,
                                   bool allowFallback) -> RE::BGSHeadPart* {
                if (!vec.empty()) {
                    std::uniform_int_distribution<std::size_t> dist(0, vec.size() - 1);
                    return vec[dist(rng)];
                }
                if (allowFallback) {
                    return FindFallbackHeadPart(
                        type, chosenTopology, presetNpc, targetRace, faceRelated, targetSex, smpLoaded);
                }
                return nullptr;
            };

            RE::BGSHeadPart* facePart = (pool && pool->primaryFace)
                                            ? (isChildSpec
                                                   ? SelectChildFaceHeadPartVariant(pool, faceRelated, seed)
                                                   : pool->primaryFace)
                                            : FindFallbackHeadPart(
                                                  RE::BGSHeadPart::HeadPartType::kFace,
                                                  chosenTopology,
                                                  presetNpc,
                                                  targetRace,
                                                  faceRelated,
                                                  targetSex,
                                                  smpLoaded);
            appendChosenPart(facePart);

            RE::BGSHeadPart* mouthPart = (pool && pool->primaryMouth)
                                             ? pool->primaryMouth
                                             : FindFallbackHeadPart(
                                                   RE::BGSHeadPart::HeadPartType::kMisc,
                                                   chosenTopology,
                                                   presetNpc,
                                                   targetRace,
                                                   faceRelated,
                                                   targetSex,
                                                   smpLoaded);
            appendChosenPart(mouthPart);

            static const std::vector<RE::BGSHeadPart*> kEmptyPartPool{};
            {
                const auto tEyeSelStart = std::chrono::steady_clock::now();
                appendChosenPart(Detail::SelectEyeHeadPartForRace(
                    targetRace,
                    faceRelated,
                    targetSex,
                    chosenTopology,
                    presetNpc,
                    targetIris,
                    settings.allowSupernaturalEyes,
                    inheritedDarkSclera,
                    /*preferSlitPupil=*/false,
                    optionalOtherParentRaceForEyes,
                    rng,
                    preferOtherParentEyes));
                eyeSelectMs =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tEyeSelStart).count();
            }
            auto pickNonBaldHair = [&]() -> RE::BGSHeadPart* {
                if (!pool || pool->hairs.empty()) {
                    return FindFallbackHeadPart(
                        RE::BGSHeadPart::HeadPartType::kHair,
                        chosenTopology,
                        presetNpc,
                        targetRace,
                        faceRelated,
                        targetSex,
                        smpLoaded);
                }
                const auto& hairs = pool->hairs;
                const auto& indexer = HeadPartPoolIndexer::GetSingleton();
                std::uniform_int_distribution<std::size_t> dist(0, hairs.size() - 1);
                const std::size_t firstIdx = dist(rng);
                RE::BGSHeadPart* firstPick = hairs[firstIdx];
                if (!indexer.IsCrownBaldHair(firstPick)) {
                    return firstPick;
                }
                constexpr std::size_t kRandomRetries = 8u;
                for (std::size_t attempt = 0u; attempt < kRandomRetries; ++attempt) {
                    RE::BGSHeadPart* cand = hairs[dist(rng)];
                    if (cand && !indexer.IsCrownBaldHair(cand)) {
                        return cand;
                    }
                }
                for (std::size_t step = 1u; step < hairs.size(); ++step) {
                    RE::BGSHeadPart* cand = hairs[(firstIdx + step) % hairs.size()];
                    if (cand && !indexer.IsCrownBaldHair(cand)) {
                        return cand;
                    }
                }
                return firstPick;
            };
            appendChosenPart(pickNonBaldHair());
            {
                std::vector<RE::BGSHeadPart*> otherCompatBrows;
                const std::vector<RE::BGSHeadPart*>* browPoolPtr =
                    pool ? &pool->eyebrows : &kEmptyPartPool;
                if (preferOtherParentBrows && pool && !pool->eyebrows.empty() &&
                    optionalOtherParentRaceForEyes != nullptr &&
                    optionalOtherParentRaceForEyes != targetRace) {
                    const auto* otherPool = HeadPartPoolIndexer::GetSingleton().GetPool(
                        optionalOtherParentRaceForEyes, targetSex, chosenTopology);
                    if (otherPool && !otherPool->eyebrows.empty()) {
                        const RE::BGSHeadPart* refBrow = pool->eyebrows.front();
                        for (RE::BGSHeadPart* cand : otherPool->eyebrows) {
                            if (cand && HeadPartPoolIndexer::HaveCompatibleBrowGeometry(cand, refBrow)) {
                                otherCompatBrows.push_back(cand);
                            }
                        }
                        if (!otherCompatBrows.empty()) {
                            browPoolPtr = &otherCompatBrows;
                        }
                    }
                }
                appendChosenPart(pickFromVec(
                    *browPoolPtr,
                    RE::BGSHeadPart::HeadPartType::kEyebrows,
                    true));
            }

            if (!isChildSpec &&
                targetSex == Foundation::Sex::Male &&
                std::bernoulli_distribution(0.50)(rng)) {
                RE::BGSHeadPart* beard = pickFromVec(
                    pool ? pool->facialHairs : kEmptyPartPool,
                    RE::BGSHeadPart::HeadPartType::kFacialHair,
                    false);
                if (!beard && presetNpc) {
                    if (auto* presetBeard =
                            presetNpc->GetHeadPartByType(RE::BGSHeadPart::HeadPartType::kFacialHair);
                        presetBeard && HeadPartPoolIndexer::IsPartCompatibleWithTopology(
                                           presetBeard, chosenTopology, smpLoaded)) {
                        beard = presetBeard;
                    }
                }
                appendChosenPart(beard);
            }

            float scarProb = (donorMode == Foundation::DonorMode::TwoDonorOffspring)
                                 ? std::clamp(settings.offspringScarChance, 0.0f, 1.0f)
                                 : std::clamp(settings.defaultScarChance, 0.0f, 1.0f);
            if (donorMode == Foundation::DonorMode::ZeroDonorProcedural &&
                targetSex == Foundation::Sex::Female) {
                scarProb *= 0.25f;
            }
            if (!isChildSpec && settings.allowScars && scarProb > 0.0f &&
                std::bernoulli_distribution(static_cast<double>(scarProb))(rng) &&
                pool && !pool->scars.empty()) {
                appendChosenPart(pickFromVec(pool->scars, RE::BGSHeadPart::HeadPartType::kScar, false));
            }

            spec.skinColor = skinColor;
            if (ResolveRaceGroup(targetRace) == Core::RaceGroup::Humanoid) {
                hairColor = Core::SanitizeYouthfulHumanHairTint(hairColor, effectiveAge, seed);
            }
            spec.hairColor = hairColor;
            spec.hairColorFormRef = MatchNearestHairColorForm(faceRelated, spec.hairColor);

            spec.tintLayers.push_back(State::TintLayerSpec{
                .semanticType = State::TintSemanticType::SkinTone,
                .explicitTintIndex = State::kUnsetExplicitTintIndex,
                .color = spec.skinColor,
                .interpolationValue = 100
            });
            if (!TryAppendBeastRacialMarkings(
                    spec.tintLayers,
                    targetRace,
                    faceRelated,
                    optionalPrimaryDonor,
                    optionalSecondaryDonor,
                    seed)) {
                if (!isChildSpec && targetSex == Foundation::Sex::Female) {
                    const Core::FemaleMakeupConfig makeupCfg{
                        .masterIntensity = settings.makeup.intensity,
                        .lipScale = settings.makeup.lipOpacityScale,
                        .eyelinerScale = settings.makeup.eyelinerOpacityScale,
                        .blushScale = settings.makeup.blushOpacityScale,
                        .eyeshadowScale = settings.makeup.eyeshadowOpacityScale
                    };
                    const auto plan = Core::SynthesizeFemaleMakeup(
                        spec.skinColor,
                        spec.hairColor,
                        effectiveAge,
                        makeupCfg,
                        seed);
                    auto appendMakeupLayer = [&](State::TintSemanticType semType,
                                                 const Core::FemaleMakeupLayerOutput& layer) {
                        if (layer.alpha == 0u) {
                            return;
                        }
                        const auto* asset = SelectRaceTintAssetForMakeup(
                            faceRelated, semType, layer.styleRoll);
                        if (!asset) {
                            return;
                        }
                        spec.tintLayers.push_back(State::TintLayerSpec{
                            .semanticType = semType,
                            .explicitTintIndex = asset->texture.index,
                            .color = layer.color,
                            .interpolationValue = layer.alpha
                        });
                    };
                    // Layer order: blush -> eyeshadow -> eyeliner (on top of shadow) -> lips.
                    appendMakeupLayer(State::TintSemanticType::CheekColor, plan.blush);
                    appendMakeupLayer(State::TintSemanticType::EyeSocketUpper, plan.eyeshadow);
                    appendMakeupLayer(State::TintSemanticType::Eyeliner, plan.eyeliner);
                    appendMakeupLayer(State::TintSemanticType::LipColor, plan.lip);
                    MORWHA_LOG_DEBUG(
                        "GeneticSpecBuilder: Female makeup for '{}' tier={} lip={} eyeliner={} blush={} eyeshadow={}",
                        spec.slotKey,
                        static_cast<unsigned>(plan.tier),
                        plan.lip.alpha,
                        plan.eyeliner.alpha,
                        plan.blush.alpha,
                        plan.eyeshadow.alpha);
                }
            }

            spec.weight = std::clamp(weight, 0.0f, 100.0f);
            spec.height = std::clamp(height, 0.25f, 2.5f);

            {
                const auto tAgeStart = std::chrono::steady_clock::now();
                ApplyAgeProfileToSpec(spec, targetRace, faceRelated, requestedAgeBracket);
                ageProfileMs =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tAgeStart).count();
            }

            const double assembleTotalMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tAssembleStart).count();
            MORWHA_LOG_DEBUG(
                "SpawnTiming[AssembleSpec]: key='{}' race={:08X} sex={} topo={} total={:.1f}ms (orbital={:.1f}, childDefaults={:.1f}, eyeSelect={:.1f}, ageProfile={:.1f})",
                spec.slotKey,
                targetRace ? targetRace->GetFormID() : 0u,
                static_cast<unsigned>(targetSex),
                static_cast<unsigned>(chosenTopology),
                assembleTotalMs,
                orbitalMs,
                childDefaultsMs,
                eyeSelectMs,
                ageProfileMs);

            std::string err;
            if (!State::ValidateDynamicNpcSpec(spec, &err)) {
                MORWHA_LOG_ERROR("GeneticSpecBuilder: Spec validation failed for '{}': {}", spec.slotKey, err);
                return std::nullopt;
            }
            return spec;
        }

        RE::BGSHeadPart* SelectEyeHeadPartForRace(
            RE::TESRace* targetRace,
            const RE::TESRace::FaceRelatedData* faceRelated,
            Foundation::Sex targetSex,
            Foundation::TopologyPool chosenTopology,
            RE::TESNPC* presetNpc,
            const std::optional<Core::EyeTarget>& targetIris,
            bool allowSupernaturalEyes,
            bool allowDarkScleraEyes,
            bool preferSlitPupil,
            const RE::TESRace* optionalOtherParentRaceForEyes,
            std::mt19937_64& rng,
            bool preferOtherParentEyes) {
            static const std::vector<RE::BGSHeadPart*> kEmptyPartPool{};
            const auto* pool =
                HeadPartPoolIndexer::GetSingleton().GetPool(targetRace, targetSex, chosenTopology);
            std::size_t activeNativePoolCount = pool ? pool->eyes.size() : 0u;
            bool effectiveAllowDarkSclera = allowDarkScleraEyes;

            std::vector<RE::BGSHeadPart*> selectedEyePool;
            const std::vector<RE::BGSHeadPart*>* eyePoolPtr = pool ? &pool->eyes : &kEmptyPartPool;
            if (pool && !pool->eyes.empty()) {
                const RE::BGSHeadPart* refEye = pool->primaryEye ? pool->primaryEye : pool->eyes.front();
                const bool isChildTarget = targetRace && IsEffectiveChildRace(targetRace);
                auto isCompatibleCrossPoolEye = [&](const RE::BGSHeadPart* cand) noexcept {
                    if (!cand) {
                        return false;
                    }
                    return isChildTarget
                               ? HeadPartPoolIndexer::HaveCompatibleEyeUvLayout(cand, refEye)
                               : HeadPartPoolIndexer::HaveCompatibleEyeGeometry(cand, refEye);
                };
                const auto* otherPool = [&]() -> const RaceSexHeadPartPool* {
                    if (optionalOtherParentRaceForEyes == nullptr ||
                        optionalOtherParentRaceForEyes == targetRace) {
                        return nullptr;
                    }
                    const auto& indexer = HeadPartPoolIndexer::GetSingleton();
                    const auto otherTopo =
                        indexer.SelectPreferredTopology(optionalOtherParentRaceForEyes, targetSex);
                    return indexer.GetPool(optionalOtherParentRaceForEyes, targetSex, otherTopo);
                }();

                if (preferOtherParentEyes && otherPool && !otherPool->eyes.empty()) {
                    auto& cache = TriProjectorCache::GetSingleton();
                    bool otherRaceHasAuthoritativeDarkEyes = false;
                    for (RE::BGSHeadPart* cand : otherPool->eyes) {
                        if (!isCompatibleCrossPoolEye(cand)) {
                            continue;
                        }
                        selectedEyePool.push_back(cand);
                        if (HeadPartPoolIndexer::IsAuthoritativeBaseOrHphPart(cand)) {
                            const auto sig = cache.GetOrDecodeEyeHeadPartIris(cand);
                            if (Core::IsEyeSampleSeeingMortal(sig, allowSupernaturalEyes) &&
                                Core::HasEyeSampleDarkSclera(sig)) {
                                otherRaceHasAuthoritativeDarkEyes = true;
                            }
                        }
                    }
                    if (!selectedEyePool.empty()) {
                        eyePoolPtr = &selectedEyePool;
                        activeNativePoolCount = selectedEyePool.size();
                        effectiveAllowDarkSclera =
                            allowDarkScleraEyes || otherRaceHasAuthoritativeDarkEyes;
                    }
                } else if (preferSlitPupil) {
                    selectedEyePool = pool->eyes;
                    if (otherPool) {
                        for (RE::BGSHeadPart* cand : otherPool->eyes) {
                            if (!isCompatibleCrossPoolEye(cand) ||
                                std::find(selectedEyePool.begin(), selectedEyePool.end(), cand) !=
                                    selectedEyePool.end()) {
                                continue;
                            }
                            selectedEyePool.push_back(cand);
                        }
                    }
                    if (isChildTarget && targetRace->morphRace &&
                        !IsEffectiveChildRace(targetRace->morphRace) &&
                        targetRace->morphRace != optionalOtherParentRaceForEyes) {
                        const auto& indexer = HeadPartPoolIndexer::GetSingleton();
                        const auto adultTopo =
                            indexer.SelectPreferredTopology(targetRace->morphRace, targetSex);
                        if (const auto* adultBasePool = indexer.GetPool(
                                targetRace->morphRace, targetSex, adultTopo)) {
                            auto& cache = TriProjectorCache::GetSingleton();
                            for (RE::BGSHeadPart* cand : adultBasePool->eyes) {
                                if (!isCompatibleCrossPoolEye(cand) ||
                                    std::find(selectedEyePool.begin(), selectedEyePool.end(), cand) !=
                                        selectedEyePool.end()) {
                                    continue;
                                }
                                const auto sig = cache.GetOrDecodeEyeHeadPartIris(cand);
                                if (Core::HasEyeSampleAltPupil(sig)) {
                                    selectedEyePool.push_back(cand);
                                }
                            }
                        }
                    }
                    eyePoolPtr = &selectedEyePool;
                }
            }
            const bool smpLoaded = DpfClient::GetSingleton().IsSmpLoaded();
            return SelectInheritedOrPooledEye(
                *eyePoolPtr,
                activeNativePoolCount,
                targetIris,
                allowSupernaturalEyes,
                effectiveAllowDarkSclera,
                preferSlitPupil,
                chosenTopology,
                presetNpc,
                targetRace,
                faceRelated,
                targetSex,
                smpLoaded,
                rng);
        }

    }  // namespace Detail

    namespace {

        constexpr std::uint32_t kPlayerBaseNpcFormId = 0x00000007u;
        constexpr std::uint32_t kActorTypeUndeadKeywordFormId = 0x00013796u;
        constexpr std::uint32_t kActorTypeGhostKeywordFormId = 0x000D205Eu;
        constexpr std::uint32_t kMaleOldGrumpyVoiceFormId = 0x00013ADAu;
        constexpr std::uint32_t kMaleOldKindlyVoiceFormId = 0x00013ADBu;
        constexpr std::uint32_t kFemaleOldGrumpyVoiceFormId = 0x00013AE1u;
        constexpr std::uint32_t kFemaleOldKindlyVoiceFormId = 0x00013AE2u;

        [[nodiscard]] bool EqualsAsciiIgnoreCase(std::string_view a, std::string_view b) noexcept {
            if (a.size() != b.size()) {
                return false;
            }
            for (std::size_t i = 0u; i < a.size(); ++i) {
                const auto ca = static_cast<unsigned char>(a[i]);
                const auto cb = static_cast<unsigned char>(b[i]);
                if (std::tolower(ca) != std::tolower(cb)) {
                    return false;
                }
            }
            return true;
        }

        [[nodiscard]] bool ContainsAsciiIgnoreCase(
            std::string_view haystack,
            std::string_view needle) noexcept {
            if (needle.empty() || haystack.size() < needle.size()) {
                return false;
            }
            for (std::size_t i = 0u; i + needle.size() <= haystack.size(); ++i) {
                if (EqualsAsciiIgnoreCase(haystack.substr(i, needle.size()), needle)) {
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]] bool HasExcludedProceduralDonorEdid(std::string_view edid) noexcept {
            if (edid.empty()) {
                return false;
            }
            return ContainsAsciiIgnoreCase(edid, "Test") ||
                   ContainsAsciiIgnoreCase(edid, "Corpse") ||
                   ContainsAsciiIgnoreCase(edid, "Dead") ||
                   ContainsAsciiIgnoreCase(edid, "Dummy") ||
                   ContainsAsciiIgnoreCase(edid, "Preset") ||
                   ContainsAsciiIgnoreCase(edid, "Chargen") ||
                   ContainsAsciiIgnoreCase(edid, "MQ101");
        }

        [[nodiscard]] bool UsesVanillaOldVoiceType(const RE::TESNPC* npc) noexcept {
            if (!npc || !npc->voiceType) {
                return false;
            }
            const std::uint32_t vid = npc->voiceType->GetFormID();
            return vid == kMaleOldGrumpyVoiceFormId ||
                   vid == kMaleOldKindlyVoiceFormId ||
                   vid == kFemaleOldGrumpyVoiceFormId ||
                   vid == kFemaleOldKindlyVoiceFormId;
        }

        [[nodiscard]] std::uint64_t SplitMix64Step(std::uint64_t& state) noexcept {
            state += 0x9E3779B97F4A7C15ull;
            std::uint64_t z = state;
            z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27u)) * 0x94D049BB133111EBull;
            return z ^ (z >> 31u);
        }

        [[nodiscard]] std::vector<RE::TESNPC*> BuildCachedProceduralDonorPool(
            const RE::TESRace* targetRace,
            Foundation::Sex wantSex) {
            std::vector<RE::TESNPC*> preferredPool;
            std::vector<RE::TESNPC*> adultStrictPool;
            std::vector<RE::TESNPC*> strictPool;
            std::vector<RE::TESNPC*> relaxedPool;
            if (!targetRace || IsEffectiveChildRace(targetRace)) {
                return strictPool;
            }
            auto* dataHandler = RE::TESDataHandler::GetSingleton();
            if (!dataHandler) {
                return strictPool;
            }

            const bool wantFemale = (wantSex == Foundation::Sex::Female);
            for (auto* npc : dataHandler->GetFormArray<RE::TESNPC>()) {
                if (!npc || npc->IsDeleted() ||
                    npc->GetFormID() == kPlayerBaseNpcFormId ||
                    (npc->GetFormID() >> 24u) == 0xFFu ||
                    npc->race != targetRace) {
                    continue;
                }
                const auto* originFile = npc->GetFile(0);
                if (!originFile || EqualsAsciiIgnoreCase(originFile->GetFilename(), "DPF.esp")) {
                    continue;
                }
                const bool isFemale = (npc->GetSex() == RE::SEX::kFemale);
                if (isFemale != wantFemale) {
                    continue;
                }
                if (npc->HasKeywordID(kActorTypeUndeadKeywordFormId) ||
                    npc->HasKeywordID(kActorTypeGhostKeywordFormId)) {
                    continue;
                }
                if (npc->actorData.actorBaseFlags.any(
                        RE::ACTOR_BASE_DATA::Flag::kUsesTemplate,
                        RE::ACTOR_BASE_DATA::Flag::kSimpleActor,
                        RE::ACTOR_BASE_DATA::Flag::kIsGhost) ||
                    npc->baseTemplateForm != nullptr ||
                    npc->faceNPC != nullptr) {
                    continue;
                }
                if (npc->faceData == nullptr && npc->numHeadParts <= 0) {
                    continue;
                }

                relaxedPool.push_back(npc);

                if (!npc->IsUnique() || npc->IsPreset()) {
                    continue;
                }
                const char* fullName = npc->GetFullName();
                if (!fullName || fullName[0] == '\0') {
                    continue;
                }
                const std::string_view edid =
                    npc->GetFormEditorID() ? npc->GetFormEditorID() : "";
                if (HasExcludedProceduralDonorEdid(edid)) {
                    continue;
                }

                strictPool.push_back(npc);
                if (UsesVanillaOldVoiceType(npc)) {
                    continue;
                }
                adultStrictPool.push_back(npc);

                if (wantFemale && npc->faceData != nullptr) {
                    // Exclude extreme wide-mandible / lantern-chin vanilla FaceData outliers from the
                    // primary female donor pool when cleaner same-race female donors exist.
                    if (npc->faceData->morphs[3] >= 0.35f ||
                        npc->faceData->morphs[14] >= 0.40f ||
                        npc->faceData->morphs[15] >= 0.35f) {
                        continue;
                    }
                }
                preferredPool.push_back(npc);
            }

            if (preferredPool.size() >= 4u) {
                return preferredPool;
            }
            if (adultStrictPool.size() >= 3u) {
                return adultStrictPool;
            }
            if (strictPool.size() >= 2u) {
                return strictPool;
            }
            return relaxedPool;
        }

        [[nodiscard]] const std::vector<RE::TESNPC*>& GetCachedProceduralDonorPool(
            const RE::TESRace* race,
            Foundation::Sex sex) {
            static std::mutex s_poolMutex;
            static std::unordered_map<std::uint64_t, std::vector<RE::TESNPC*>> s_pools;

            const std::uint64_t key =
                (static_cast<std::uint64_t>(race ? race->GetFormID() : 0u) << 8u) |
                static_cast<std::uint64_t>(sex);
            std::lock_guard lock(s_poolMutex);
            if (const auto it = s_pools.find(key); it != s_pools.end()) {
                return it->second;
            }
            auto built = BuildCachedProceduralDonorPool(race, sex);
            auto [insIt, _] = s_pools.emplace(key, std::move(built));
            return insIt->second;
        }

    }  // namespace

    ProceduralDonorPair SelectProceduralDonorPairForRace(
        const RE::TESRace* race,
        Foundation::Sex sex,
        Foundation::Seed64 seed,
        const RE::TESNPC* excludeBaseNpc) {
        ProceduralDonorPair out{};
        if (!race || IsEffectiveChildRace(race)) {
            return out;
        }
        const auto& pool = GetCachedProceduralDonorPool(race, sex);
        if (pool.size() < 2u) {
            return out;
        }

        const RE::TESNPC* excludeRoot = ResolveRootFaceNpcSafe(excludeBaseNpc);
        auto isAllowedCandidate = [&](const RE::TESNPC* cand) noexcept {
            return cand != nullptr && !cand->IsDeleted() &&
                   cand != excludeBaseNpc && cand != excludeRoot;
        };

        std::size_t eligibleCount = 0u;
        for (const RE::TESNPC* cand : pool) {
            if (isAllowedCandidate(cand)) {
                ++eligibleCount;
            }
        }
        if (eligibleCount < 2u) {
            return out;
        }

        std::uint64_t mixState =
            ((seed.raw() != 0ull) ? seed.raw() : 0x9E3779B97F4A7C15ull) ^ 0x50524F43444F4E52ull;
        const std::size_t n = pool.size();

        for (int attempt = 0; attempt < 16; ++attempt) {
            RE::TESNPC* cand = pool[static_cast<std::size_t>(SplitMix64Step(mixState) % n)];
            if (isAllowedCandidate(cand)) {
                out.donorA = cand;
                break;
            }
        }
        if (!out.donorA) {
            for (RE::TESNPC* cand : pool) {
                if (isAllowedCandidate(cand)) {
                    out.donorA = cand;
                    break;
                }
            }
        }
        if (!out.donorA) {
            return {};
        }

        for (int attempt = 0; attempt < 16; ++attempt) {
            RE::TESNPC* cand = pool[static_cast<std::size_t>(SplitMix64Step(mixState) % n)];
            if (cand != out.donorA && isAllowedCandidate(cand)) {
                out.donorB = cand;
                break;
            }
        }
        if (!out.donorB) {
            for (RE::TESNPC* cand : pool) {
                if (cand != out.donorA && isAllowedCandidate(cand)) {
                    out.donorB = cand;
                    break;
                }
            }
        }
        if (!out.donorB) {
            return {};
        }
        return out;
    }

    std::optional<State::DynamicNpcSpec> BuildZeroDonorSpec(
        std::string slotKey,
        std::string displayName,
        RE::TESRace* race,
        Foundation::Sex sex,
        Foundation::Seed64 seed,
        const SynthesisSettings& settings,
        Foundation::AgeBracket requestedAgeBracket,
        const RE::TESNPC* excludeBaseNpc) {
        if (slotKey.empty() || !race) {
            MORWHA_LOG_ERROR("BuildZeroDonorSpec: Invalid empty slotKey or null race");
            return std::nullopt;
        }
        auto* faceRelated = ResolveRaceFaceRelatedData(race, sex);
        if (!faceRelated) {
            MORWHA_LOG_ERROR(
                "BuildZeroDonorSpec: Race {:08X} ({}) has no FaceRelatedData for sex={}",
                race->GetFormID(),
                race->GetFormEditorID() ? race->GetFormEditorID() : "",
                static_cast<unsigned>(sex));
            return std::nullopt;
        }

        const std::uint64_t rngSeed = (seed.raw() != 0ull) ? seed.raw() : 0x9E3779B97F4A7C15ull;
        std::mt19937_64 rng(rngSeed);
        const auto chosenTopology =
            HeadPartPoolIndexer::GetSingleton().SelectPreferredTopology(race, sex);
        const bool isJuvenile =
            (Core::ResolveAgeBracket(
                 requestedAgeBracket, Foundation::DonorMode::ZeroDonorProcedural, seed) ==
             Foundation::AgeBracket::Child) ||
            IsEffectiveChildRace(race);
        const bool hasDynamicChildTri =
            !IsEffectiveChildRace(race) ||
            ChildRaceCatalog::GetSingleton().HasDynamicChargenTri(race, sex);
        const auto juvenileRigKind = (isJuvenile && hasDynamicChildTri)
            ? TriProjectorCache::GetSingleton().GetJuvenileHeadRigKind(race, sex, chosenTopology)
            : Core::JuvenileHeadRigKind::AdultDerived;
        const auto anchorCtx = Detail::BuildTargetAnchorContext(
            race, faceRelated, sex, rngSeed, rng, juvenileRigKind);

        std::array<float, Foundation::kVanillaFaceMorphCount> zeroNoise{};
        const float noiseStddev = anchorCtx.usedCatalogAnchors ? 0.16f : 0.20f;
        const float noiseLimit = anchorCtx.usedCatalogAnchors ? 0.35f : 0.45f;
        std::normal_distribution<float> morphNoiseDist(0.0f, noiseStddev);
        for (std::size_t i = 0; i + 1 < Foundation::kVanillaFaceMorphCount; ++i) {
            zeroNoise[i] = std::clamp(morphNoiseDist(rng), -noiseLimit, noiseLimit);
        }
        zeroNoise[18] = 0.0f;

        auto synthesizedMorphs = Core::SynthesizeZeroDonorMorphs(
            sex, anchorCtx.anchorMorphs, zeroNoise, isJuvenile, juvenileRigKind);
        std::array<float, 4> lipSculptResidual{};
        bool solved3dProceduralDonors = false;
        if (!isJuvenile && hasDynamicChildTri) {
            const auto donorPair = SelectProceduralDonorPairForRace(race, sex, seed, excludeBaseNpc);
            if (donorPair.donorA && donorPair.donorB) {
                const auto extA = ExtractDonorPhenotypeFromBase(donorPair.donorA);
                const auto extB = ExtractDonorPhenotypeFromBase(donorPair.donorB);
                const auto* geomA =
                    (extA && extA->geometryBundle.has3dGeometry) ? &extA->geometryBundle : nullptr;
                const auto* geomB =
                    (extB && extB->geometryBundle.has3dGeometry) ? &extB->geometryBundle : nullptr;
                if (geomA || geomB) {
                    std::mt19937_64 proj3dRng(rngSeed ^ 0x33445A45524F444Eull);
                    std::array<float, static_cast<std::size_t>(Foundation::FaceCluster::kCount)> domA{};
                    constexpr std::array<float, 3> kDominanceChoices{ 0.20f, 0.50f, 0.80f };
                    std::uniform_int_distribution<std::size_t> domDist(0u, kDominanceChoices.size() - 1u);
                    for (float& w : domA) {
                        w = kDominanceChoices[domDist(proj3dRng)];
                    }
                    const auto morphNoise3d = Detail::SampleContinuousMorphNoise(proj3dRng);
                    const auto synth3d =
                        TriProjectorCache::GetSingleton().SynthesizeTargetMorphsFromDonors3d(
                            race,
                            sex,
                            chosenTopology,
                            geomA,
                            geomB,
                            domA,
                            anchorCtx.anchorMorphs,
                            morphNoise3d,
                            seed,
                            /*isOneDonorRelative=*/false,
                            /*allowCrossRaceMorphs=*/false,
                            /*isJuvenileTarget=*/false);
                    if (synth3d.succeeded) {
                        synthesizedMorphs = synth3d.faceMorphs;
                        lipSculptResidual = synth3d.lipSculptResidual;
                        Core::ApplyProceduralAdultMorphGuardrails(synthesizedMorphs, sex);
                        solved3dProceduralDonors = true;
                        MORWHA_LOG_INFO(
                            "BuildZeroDonorSpec: Recombined 3D procedural donors {:08X} ('{}') x {:08X} ('{}') for '{}' (parts={},{},{})",
                            donorPair.donorA->GetFormID(),
                            donorPair.donorA->GetFullName() ? donorPair.donorA->GetFullName() : "",
                            donorPair.donorB->GetFormID(),
                            donorPair.donorB->GetFullName() ? donorPair.donorB->GetFullName() : "",
                            displayName,
                            synthesizedMorphs.parts[0],
                            synthesizedMorphs.parts[2],
                            synthesizedMorphs.parts[3]);
                    }
                }
            }
        }
        const auto skinColor = Detail::SampleRacialSkinColor(faceRelated, rng);
        const auto hairColor = Detail::SampleRacialHairColor(faceRelated, rng);

        std::uniform_real_distribution<float> weightDist(25.0f, isJuvenile ? 65.0f : 75.0f);
        std::uniform_real_distribution<float> heightDist(0.98f, 1.02f);
        const float weight = std::round(weightDist(rng));
        const float height = std::round(heightDist(rng) * 1000.0f) / 1000.0f;

        return Detail::AssembleDynamicNpcSpec(
            std::move(slotKey),
            std::move(displayName),
            Foundation::DonorMode::ZeroDonorProcedural,
            race,
            sex,
            seed,
            synthesizedMorphs,
            skinColor,
            hairColor,
            weight,
            height,
            std::nullopt,
            settings,
            anchorCtx.presetNpc,
            faceRelated,
            chosenTopology,
            rng,
            nullptr,
            nullptr,
            false,
            nullptr,
            nullptr,
            requestedAgeBracket,
            /*preferOtherParentEyes=*/false,
            /*preferOtherParentBrows=*/false,
            /*preserveSolvedDiscreteParts=*/solved3dProceduralDonors,
            lipSculptResidual);
    }

    std::optional<State::DynamicNpcSpec> BuildOneDonorRelativeSpec(
        std::string slotKey,
        std::string displayName,
        const ExtractedEngineDonor& donorA,
        RE::TESRace* targetRace,
        Foundation::Sex targetSex,
        Foundation::Seed64 seed,
        const SynthesisSettings& settings,
        Foundation::AgeBracket requestedAgeBracket) {
        if (slotKey.empty() || !targetRace) {
            MORWHA_LOG_ERROR("BuildOneDonorRelativeSpec: Invalid empty slotKey or null targetRace");
            return std::nullopt;
        }
        auto* faceRelated = ResolveRaceFaceRelatedData(targetRace, targetSex);
        if (!faceRelated) {
            MORWHA_LOG_ERROR(
                "BuildOneDonorRelativeSpec: Race {:08X} ({}) has no FaceRelatedData for sex={}",
                targetRace->GetFormID(),
                targetRace->GetFormEditorID() ? targetRace->GetFormEditorID() : "",
                static_cast<unsigned>(targetSex));
            return std::nullopt;
        }

        const std::uint64_t rngSeed =
            (seed.raw() != 0ull) ? seed.raw() : (0x9E3779B97F4A7C15ull ^ 0x1111ull);
        std::mt19937_64 rng(rngSeed);
        const auto chosenTopology =
            HeadPartPoolIndexer::GetSingleton().SelectPreferredTopology(targetRace, targetSex);
        const bool isJuvenile =
            (Core::ResolveAgeBracket(
                 requestedAgeBracket, Foundation::DonorMode::OneDonorRelative, seed) ==
             Foundation::AgeBracket::Child) ||
            IsEffectiveChildRace(targetRace);
        const bool canRun3dProjector =
            !IsEffectiveChildRace(targetRace) ||
            ChildRaceCatalog::GetSingleton().HasDynamicChargenTri(targetRace, targetSex);
        const auto juvenileRigKind = (isJuvenile && canRun3dProjector)
            ? TriProjectorCache::GetSingleton().GetJuvenileHeadRigKind(
                  targetRace, targetSex, chosenTopology)
            : Core::JuvenileHeadRigKind::AdultDerived;
        const auto anchorCtx = Detail::BuildTargetAnchorContext(
            targetRace, faceRelated, targetSex, rngSeed, rng, juvenileRigKind);

        const auto fallbackSkin = Detail::SampleRacialSkinColor(faceRelated, rng);
        const auto fallbackHair = Detail::SampleRacialHairColor(faceRelated, rng);
        const auto targetGroup = ResolveRaceGroup(targetRace);

        Core::DonorPhenotype normalizedDonorA = donorA.phenotype;
        if (targetGroup == Core::RaceGroup::Humanoid &&
            donorA.phenotype.raceGroup == Core::RaceGroup::Humanoid) {
            const float targetHeadLuma = ResolveHumanoidHeadDiffuseLuma(targetRace, targetSex);
            const float donorAHeadLuma = ResolveHumanoidHeadDiffuseLuma(
                donorA.race, donorA.phenotype.sex, donorA.rootFaceNpc);
            normalizedDonorA.skinColor = Core::NormalizeSkinTintForDiffuseLuma(
                normalizedDonorA.skinColor, donorAHeadLuma, targetHeadLuma);
        }

        auto recombined = Core::RecombineOneDonor(
            normalizedDonorA,
            targetSex,
            targetGroup,
            anchorCtx.anchorMorphs,
            fallbackSkin,
            fallbackHair,
            seed,
            Detail::ResolveRaceSexHeight(targetRace, targetSex),
            isJuvenile,
            juvenileRigKind);

        std::optional<Core::EyeTarget> targetIris;
        bool inheritedDarkSclera = false;
        std::array<float, 4> lipSculptResidual{};
        if (recombined.crossCompatibleDonors && donorA.geometryBundle.has3dGeometry &&
            canRun3dProjector) {
            const auto morphNoise = Detail::SampleContinuousMorphNoise(rng);
            const auto synth3d = TriProjectorCache::GetSingleton().SynthesizeTargetMorphsFromDonors3d(
                targetRace,
                targetSex,
                chosenTopology,
                &donorA.geometryBundle,
                nullptr,
                recombined.clusterDominanceA,
                anchorCtx.anchorMorphs,
                morphNoise,
                seed,
                /*isOneDonorRelative=*/true,
                /*allowCrossRaceMorphs=*/false,
                isJuvenile);
            if (synth3d.succeeded) {
                recombined.faceMorphs = synth3d.faceMorphs;
                lipSculptResidual = synth3d.lipSculptResidual;
            }
        }
        if (recombined.crossCompatibleDonors) {
            const float variationRoll = std::uniform_real_distribution<float>(-0.02f, 0.02f)(rng);
            Core::DeriveInheritedEyeTarget(
                donorA.geometryBundle.irisSignature,
                nullptr,
                /*blendBothDonors=*/false,
                0.0f,
                settings.allowSupernaturalEyes,
                variationRoll,
                targetIris,
                inheritedDarkSclera);
        }

        return Detail::AssembleDynamicNpcSpec(
            std::move(slotKey),
            std::move(displayName),
            Foundation::DonorMode::OneDonorRelative,
            targetRace,
            targetSex,
            seed,
            recombined.faceMorphs,
            recombined.skinColor,
            recombined.hairColor,
            recombined.weight,
            recombined.height,
            targetIris,
            settings,
            anchorCtx.presetNpc,
            faceRelated,
            chosenTopology,
            rng,
            nullptr,
            nullptr,
            inheritedDarkSclera,
            &donorA,
            nullptr,
            requestedAgeBracket,
            /*preferOtherParentEyes=*/false,
            /*preferOtherParentBrows=*/false,
            /*preserveSolvedDiscreteParts=*/false,
            lipSculptResidual);
    }

    std::optional<State::DynamicNpcSpec> BuildTwoDonorOffspringSpec(
        std::string slotKey,
        std::string displayName,
        const ExtractedEngineDonor& donorA,
        const ExtractedEngineDonor& donorB,
        RE::TESRace* targetRace,
        Core::InheritedParentSlot forcedRaceParent,
        Foundation::Sex targetSex,
        Foundation::Seed64 seed,
        const SynthesisSettings& settings,
        Foundation::AgeBracket requestedAgeBracket) {
        if (slotKey.empty() || !targetRace) {
            MORWHA_LOG_ERROR("BuildTwoDonorOffspringSpec: Invalid empty slotKey or null targetRace");
            return std::nullopt;
        }
        auto* faceRelated = ResolveRaceFaceRelatedData(targetRace, targetSex);
        if (!faceRelated) {
            MORWHA_LOG_ERROR(
                "BuildTwoDonorOffspringSpec: Race {:08X} ({}) has no FaceRelatedData for sex={}",
                targetRace->GetFormID(),
                targetRace->GetFormEditorID() ? targetRace->GetFormEditorID() : "",
                static_cast<unsigned>(targetSex));
            return std::nullopt;
        }

        if (auto chimeraSpec = TryBuildChimeraOffspringSpec(
                slotKey, displayName, donorA, donorB, targetRace,
                forcedRaceParent, targetSex, seed, settings, requestedAgeBracket)) {
            return chimeraSpec;
        }

        const std::uint64_t rngSeed =
            (seed.raw() != 0ull) ? seed.raw() : (0x9E3779B97F4A7C15ull ^ 0x2222ull);
        std::mt19937_64 rng(rngSeed);
        const auto chosenTopology =
            HeadPartPoolIndexer::GetSingleton().SelectPreferredTopology(targetRace, targetSex);
        const bool isJuvenile =
            (Core::ResolveAgeBracket(
                 requestedAgeBracket, Foundation::DonorMode::TwoDonorOffspring, seed) ==
             Foundation::AgeBracket::Child) ||
            IsEffectiveChildRace(targetRace);
        const bool canRun3dProjector =
            !IsEffectiveChildRace(targetRace) ||
            ChildRaceCatalog::GetSingleton().HasDynamicChargenTri(targetRace, targetSex);
        const auto juvenileRigKind = (isJuvenile && canRun3dProjector)
            ? TriProjectorCache::GetSingleton().GetJuvenileHeadRigKind(
                  targetRace, targetSex, chosenTopology)
            : Core::JuvenileHeadRigKind::AdultDerived;
        const auto anchorCtx = Detail::BuildTargetAnchorContext(
            targetRace, faceRelated, targetSex, rngSeed, rng, juvenileRigKind);

        const auto targetGroup = ResolveRaceGroup(targetRace);
        const auto& activeDonor =
            (forcedRaceParent == Core::InheritedParentSlot::ParentA) ? donorA : donorB;

        const auto& otherCheckDonor =
            (forcedRaceParent == Core::InheritedParentSlot::ParentA) ? donorB : donorA;
        RE::TESRace* otherCheckBio = otherCheckDonor.geometryBundle.unwrappedDonorRace
                                         ? otherCheckDonor.geometryBundle.unwrappedDonorRace
                                         : UnwrapToPlayableSynthesisRace(otherCheckDonor.race, targetSex);
        const auto& poolIndexer = HeadPartPoolIndexer::GetSingleton();
        const bool sharedHumanoidChargen =
            otherCheckBio != nullptr &&
            otherCheckBio != targetRace &&
            poolIndexer.SharesHumanoidChargenTri(targetRace) &&
            poolIndexer.SharesHumanoidChargenTri(otherCheckBio);

        Core::RecombinedPhenotype recombined{};
        std::array<float, 4> lipSculptResidual{};
        std::optional<Core::EyeTarget> targetIris;
        bool inheritedDarkSclera = false;
        bool preferOtherParentEyes = false;
        bool preferOtherParentBrows = false;
        const bool allowCrossRaceMorphs = sharedHumanoidChargen || IsAllRaceMorphsUnlocked(faceRelated);
        const RE::TESRace* secondRaceForNoseEyes = nullptr;
        const RE::TESRace* otherParentRaceForEyes = nullptr;

        if (!Core::CanBlendDonorGroups(activeDonor.phenotype.raceGroup, targetGroup)) {
            const auto fallbackSkin = Detail::SampleRacialSkinColor(faceRelated, rng);
            const auto fallbackHair = Detail::SampleRacialHairColor(faceRelated, rng);
            recombined = Core::RecombineOneDonor(
                activeDonor.phenotype,
                targetSex,
                targetGroup,
                anchorCtx.anchorMorphs,
                fallbackSkin,
                fallbackHair,
                seed,
                Detail::ResolveRaceSexHeight(targetRace, targetSex),
                isJuvenile,
                juvenileRigKind);
            recombined.chosenRaceParent = forcedRaceParent;
            recombined.crossCompatibleDonors = false;
        } else {
            Core::DonorPhenotype normalizedDonorA = donorA.phenotype;
            Core::DonorPhenotype normalizedDonorB = donorB.phenotype;
            if (targetGroup == Core::RaceGroup::Humanoid) {
                const float targetHeadLuma = ResolveHumanoidHeadDiffuseLuma(targetRace, targetSex);
                if (targetHeadLuma > 0.0f) {
                    if (donorA.phenotype.raceGroup == Core::RaceGroup::Humanoid) {
                        const float donorALuma = ResolveHumanoidHeadDiffuseLuma(
                            donorA.race, donorA.phenotype.sex, donorA.rootFaceNpc);
                        normalizedDonorA.skinColor = Core::NormalizeSkinTintForDiffuseLuma(
                            normalizedDonorA.skinColor, donorALuma, targetHeadLuma);
                    }
                    if (donorB.phenotype.raceGroup == Core::RaceGroup::Humanoid) {
                        const float donorBLuma = ResolveHumanoidHeadDiffuseLuma(
                            donorB.race, donorB.phenotype.sex, donorB.rootFaceNpc);
                        normalizedDonorB.skinColor = Core::NormalizeSkinTintForDiffuseLuma(
                            normalizedDonorB.skinColor, donorBLuma, targetHeadLuma);
                    }
                }
            }

            recombined = Core::RecombineTwoDonors(
                normalizedDonorA,
                normalizedDonorB,
                targetSex,
                forcedRaceParent,
                anchorCtx.anchorMorphs,
                seed,
                Detail::ResolveRaceSexHeight(targetRace, targetSex),
                allowCrossRaceMorphs,
                isJuvenile,
                juvenileRigKind);

            const bool blendBothDonors =
                recombined.crossCompatibleDonors &&
                Core::CanBlendDonorGroups(
                    donorA.phenotype.raceGroup, donorB.phenotype.raceGroup);
            if (blendBothDonors) {
                const auto& otherDonor =
                    (recombined.chosenRaceParent == Core::InheritedParentSlot::ParentA)
                        ? donorB
                        : donorA;
                RE::TESRace* activeBio = activeDonor.geometryBundle.unwrappedDonorRace
                                             ? activeDonor.geometryBundle.unwrappedDonorRace
                                             : UnwrapToPlayableSynthesisRace(activeDonor.race, targetSex);
                RE::TESRace* otherBio = otherDonor.geometryBundle.unwrappedDonorRace
                                            ? otherDonor.geometryBundle.unwrappedDonorRace
                                            : UnwrapToPlayableSynthesisRace(otherDonor.race, targetSex);
                if (otherBio != nullptr && otherBio != targetRace &&
                    (!isJuvenile || otherBio != activeBio)) {
                    otherParentRaceForEyes = otherBio;
                    preferOtherParentEyes =
                        (recombined.eyeDonorPreference != recombined.chosenRaceParent);
                    const float browDomA =
                        recombined.clusterDominanceA[static_cast<std::size_t>(Foundation::FaceCluster::Brows)];
                    preferOtherParentBrows =
                        !isJuvenile &&
                        ((recombined.chosenRaceParent == Core::InheritedParentSlot::ParentA)
                             ? (browDomA < 0.45f)
                             : (browDomA > 0.55f));
                    if (allowCrossRaceMorphs && !isJuvenile) {
                        secondRaceForNoseEyes = otherBio;
                    }
                }
            }

            const auto morphNoise = Detail::SampleContinuousMorphNoise(rng);
            if (canRun3dProjector && blendBothDonors &&
                (donorA.geometryBundle.has3dGeometry || donorB.geometryBundle.has3dGeometry)) {
                const auto synth3d = TriProjectorCache::GetSingleton().SynthesizeTargetMorphsFromDonors3d(
                    targetRace,
                    targetSex,
                    chosenTopology,
                    &donorA.geometryBundle,
                    &donorB.geometryBundle,
                    recombined.clusterDominanceA,
                    anchorCtx.anchorMorphs,
                    morphNoise,
                    seed,
                    /*isOneDonorRelative=*/false,
                    allowCrossRaceMorphs,
                    isJuvenile);
                if (synth3d.succeeded) {
                    recombined.faceMorphs = synth3d.faceMorphs;
                    lipSculptResidual = synth3d.lipSculptResidual;
                }
            } else if (canRun3dProjector && activeDonor.geometryBundle.has3dGeometry) {
                const auto synth3d = TriProjectorCache::GetSingleton().SynthesizeTargetMorphsFromDonors3d(
                    targetRace,
                    targetSex,
                    chosenTopology,
                    &activeDonor.geometryBundle,
                    nullptr,
                    recombined.clusterDominanceA,
                    anchorCtx.anchorMorphs,
                    morphNoise,
                    seed,
                    /*isOneDonorRelative=*/true,
                    /*allowCrossRaceMorphs=*/false,
                    isJuvenile);
                if (synth3d.succeeded) {
                    recombined.faceMorphs = synth3d.faceMorphs;
                    lipSculptResidual = synth3d.lipSculptResidual;
                }
            }

            if (blendBothDonors) {
                const float variationRoll = std::uniform_real_distribution<float>(-0.02f, 0.02f)(rng);
                const float eyeDomA =
                    recombined.clusterDominanceA[static_cast<std::size_t>(Foundation::FaceCluster::Eyes)];
                Core::DeriveInheritedEyeTarget(
                    donorA.geometryBundle.irisSignature,
                    &donorB.geometryBundle.irisSignature,
                    /*blendBothDonors=*/true,
                    eyeDomA,
                    settings.allowSupernaturalEyes,
                    variationRoll,
                    targetIris,
                    inheritedDarkSclera);
            } else {
                Core::DeriveInheritedEyeTarget(
                    activeDonor.geometryBundle.irisSignature,
                    nullptr,
                    /*blendBothDonors=*/false,
                    0.0f,
                    settings.allowSupernaturalEyes,
                    0.0f,
                    targetIris,
                    inheritedDarkSclera);
            }
        }

        const auto& chosenPrimaryDonor =
            (recombined.chosenRaceParent == Core::InheritedParentSlot::ParentA)
                ? donorA
                : donorB;
        const auto& otherParentDonor =
            (recombined.chosenRaceParent == Core::InheritedParentSlot::ParentA)
                ? donorB
                : donorA;
        const ExtractedEngineDonor* secondaryBeastDonor =
            (recombined.crossCompatibleDonors &&
             Core::CanBlendDonorGroups(
                 chosenPrimaryDonor.phenotype.raceGroup, otherParentDonor.phenotype.raceGroup))
                ? &otherParentDonor
                : nullptr;

        auto builtSpec = Detail::AssembleDynamicNpcSpec(
            std::move(slotKey),
            std::move(displayName),
            Foundation::DonorMode::TwoDonorOffspring,
            targetRace,
            targetSex,
            seed,
            recombined.faceMorphs,
            recombined.skinColor,
            recombined.hairColor,
            recombined.weight,
            recombined.height,
            targetIris,
            settings,
            anchorCtx.presetNpc,
            faceRelated,
            chosenTopology,
            rng,
            secondRaceForNoseEyes,
            otherParentRaceForEyes,
            inheritedDarkSclera,
            &chosenPrimaryDonor,
            secondaryBeastDonor,
            requestedAgeBracket,
            preferOtherParentEyes,
            preferOtherParentBrows,
            /*preserveSolvedDiscreteParts=*/false,
            lipSculptResidual);
        if (builtSpec) {
            RE::TESRace* bioA = donorA.geometryBundle.unwrappedDonorRace
                                    ? donorA.geometryBundle.unwrappedDonorRace
                                    : UnwrapToPlayableSynthesisRace(donorA.race, targetSex);
            RE::TESRace* bioB = donorB.geometryBundle.unwrappedDonorRace
                                    ? donorB.geometryBundle.unwrappedDonorRace
                                    : UnwrapToPlayableSynthesisRace(donorB.race, targetSex);
            RE::TESRace* secBio = nullptr;
            if (bioA != nullptr && bioB != nullptr && bioA != bioB) {
                secBio = (bioA == targetRace) ? bioB : ((bioB == targetRace) ? bioA : nullptr);
            }
            if (!secBio && bioA != bioB && otherParentDonor.race) {
                RE::TESRace* altBio = otherParentDonor.geometryBundle.unwrappedDonorRace
                                          ? otherParentDonor.geometryBundle.unwrappedDonorRace
                                          : UnwrapToPlayableSynthesisRace(otherParentDonor.race, targetSex);
                if (altBio && altBio != targetRace) {
                    secBio = altBio;
                }
            }
            if (secBio && secBio != targetRace) {
                builtSpec->secondaryRaceRef = MakePluginFormRef(secBio);
            }
        }
        return builtSpec;
    }

}  // namespace MORWHA::Engine
