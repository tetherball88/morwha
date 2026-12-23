#include "morwha/engine/AdultMaturationBuilder.h"

#include "SpecAssemblyInternal.h"
#include "morwha/core/MorwhaCore.h"
#include "morwha/engine/AgeProfileResolver.h"
#include "morwha/engine/BeastTintSynthesizer.h"
#include "morwha/engine/ChildRaceCatalog.h"
#include "morwha/engine/ChimeraAccessoryCatalog.h"
#include "morwha/engine/DpfClient.h"
#include "morwha/engine/EngineLogging.h"
#include "morwha/engine/FormRefResolver.h"
#include "morwha/engine/GeneticSpecBuilder.h"
#include "morwha/engine/HeadPartPoolIndexer.h"
#include "morwha/engine/HybridSkinService.h"
#include "morwha/engine/TesNpcHydrator.h"
#include "morwha/engine/TriProjectorCache.h"
#include "morwha/state/DynamicNpcRegistry.h"

#include <RE/B/BGSColorForm.h>
#include <RE/B/BGSHeadPart.h>

#include <algorithm>
#include <limits>
#include <random>
#include <utility>

namespace MORWHA::Engine {

    namespace {

        [[nodiscard]] std::uint64_t MixGrowSeed(std::uint64_t raw, std::uint64_t salt) noexcept {
            std::uint64_t x = raw ^ salt;
            x = (x ^ (x >> 30u)) * 0xBF58476D1CE4E5B9ull;
            x = (x ^ (x >> 27u)) * 0x94D049BB133111EBull;
            return x ^ (x >> 31u);
        }

        void StripAgeTintLayersLocal(std::vector<State::TintLayerSpec>& tintLayers) {
            std::erase_if(tintLayers, [](const State::TintLayerSpec& l) {
                return l.semanticType == State::TintSemanticType::LaughLines ||
                       l.semanticType == State::TintSemanticType::EyeSocketLower ||
                       l.semanticType == State::TintSemanticType::Forehead;
            });
        }

        void UpsertSkinToneTintLayer(
            std::vector<State::TintLayerSpec>& tintLayers,
            Foundation::RgbColor skinColor) {
            for (auto& layer : tintLayers) {
                if (layer.semanticType == State::TintSemanticType::SkinTone) {
                    layer.color = skinColor;
                    layer.interpolationValue = 100u;
                    return;
                }
            }
            tintLayers.insert(
                tintLayers.begin(),
                State::TintLayerSpec{
                    .semanticType = State::TintSemanticType::SkinTone,
                    .explicitTintIndex = State::kUnsetExplicitTintIndex,
                    .color = skinColor,
                    .interpolationValue = 100u
                });
        }

        [[nodiscard]] State::PluginFormRef MatchNearestHairColorFormLocal(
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

        void ReplaceHeadPartOfTypeLocal(
            std::vector<State::PluginFormRef>& headParts,
            RE::BGSHeadPart::HeadPartType targetType,
            const RE::BGSHeadPart* replacement) {
            if (!replacement) {
                return;
            }
            auto newRef = MakePluginFormRef(replacement);
            if (newRef.IsEmpty()) {
                return;
            }
            for (auto& existingRef : headParts) {
                if (const auto* existing = ResolvePluginForm<RE::BGSHeadPart>(existingRef);
                    existing && existing->type.get() == targetType) {
                    existingRef = std::move(newRef);
                    return;
                }
            }
            headParts.push_back(std::move(newRef));
        }

        [[nodiscard]] const RE::BGSHeadPart* FindEyeHeadPartInSpec(
            const State::DynamicNpcSpec& spec) noexcept {
            for (const auto& hpRef : spec.headParts) {
                if (const auto* hp = ResolvePluginForm<RE::BGSHeadPart>(hpRef);
                    hp && hp->type.get() == RE::BGSHeadPart::HeadPartType::kEyes) {
                    return hp;
                }
            }
            return nullptr;
        }

        [[nodiscard]] bool IsChildExclusiveEyePart(const RE::BGSHeadPart* hp) noexcept {
            if (!hp || !hp->validRaces || hp->validRaces->forms.empty()) {
                return false;
            }
            for (const auto* form : hp->validRaces->forms) {
                const auto* r = form ? form->As<RE::TESRace>() : nullptr;
                if (r && !IsEffectiveChildRace(r)) {
                    return false;
                }
            }
            return true;
        }

        [[nodiscard]] bool DoesRaceEyePoolHaveAuthoritativeDarkSclera(
            const RE::TESRace* race,
            Foundation::Sex sex,
            Foundation::TopologyPool topology,
            bool allowSupernaturalEyes) {
            const auto* pool =
                HeadPartPoolIndexer::GetSingleton().GetPool(race, sex, topology);
            if (!pool || pool->eyes.empty()) {
                return false;
            }
            auto& cache = TriProjectorCache::GetSingleton();
            for (const RE::BGSHeadPart* cand : pool->eyes) {
                if (!cand || !HeadPartPoolIndexer::IsAuthoritativeBaseOrHphPart(cand)) {
                    continue;
                }
                const auto sig = cache.GetOrDecodeEyeHeadPartIris(cand);
                if (Core::IsEyeSampleSeeingMortal(sig, allowSupernaturalEyes) &&
                    Core::HasEyeSampleDarkSclera(sig)) {
                    return true;
                }
            }
            return false;
        }

        void PinAdultEyeFromChild(
            State::DynamicNpcSpec& spec,
            const RE::BGSHeadPart* childEyePart,
            const Core::EyeSample& childEyeSample,
            RE::TESRace* adultTargetRace,
            const RE::TESRace::FaceRelatedData* faceRelated,
            const SynthesisSettings& settings,
            Foundation::Seed64 seed) {
            if (!adultTargetRace || !faceRelated) {
                return;
            }

            // Rule 1: If the child already wears an adult-compatible, geometry-compatible indexed eye
            // (including cross-race parental eyes like Orc eyes on a Nord or Human eyes on an Orc),
            // preserve that exact headpart verbatim instead of re-selecting from the primary race pool.
            const auto& indexer = HeadPartPoolIndexer::GetSingleton();
            const bool smpLoaded = DpfClient::GetSingleton().IsSmpLoaded();
            if (childEyePart &&
                childEyePart->type.get() == RE::BGSHeadPart::HeadPartType::kEyes &&
                !IsChildExclusiveEyePart(childEyePart) &&
                HeadPartPoolIndexer::IsPartCompatibleWithTopology(
                    childEyePart, spec.topology, smpLoaded, /*allowStaticChildParts=*/false) &&
                indexer.IsCompatibleIndexedEyeForRace(
                    childEyePart, adultTargetRace, spec.sex, spec.topology)) {
                if (FindEyeHeadPartInSpec(spec) != childEyePart) {
                    ReplaceHeadPartOfTypeLocal(
                        spec.headParts, RE::BGSHeadPart::HeadPartType::kEyes, childEyePart);
                }
                MORWHA_LOG_INFO(
                    "AdultMaturationBuilder: Preserved compatible child eye {:08X} ('{}') on adult '{}'",
                    childEyePart->GetFormID(),
                    childEyePart->GetFormEditorID() ? childEyePart->GetFormEditorID() : "",
                    spec.slotKey);
                return;
            }

            // Rule 2: Child had a child-only eye mesh (e.g. EyesChild / ElfChildEyes*) or an
            // adult-incompatible mesh (e.g. UV-cloned beast eye on a humanoid child). Match the
            // child's decoded iris signature onto an adult-compatible eye, honoring cross-race dark
            // sclera and slit-pupil inheritance when applicable.
            if (!Core::IsEyeSampleValid(childEyeSample)) {
                return;
            }

            std::optional<Core::EyeTarget> targetIris;
            bool inheritedDarkSclera = false;
            Core::DeriveInheritedEyeTarget(
                childEyeSample,
                nullptr,
                /*blendBothDonors=*/false,
                0.0f,
                settings.allowSupernaturalEyes,
                0.0f,
                targetIris,
                inheritedDarkSclera);
            if (!targetIris.has_value()) {
                return;
            }

            const bool preferSlitPupil =
                Core::HasEyeSampleAltPupil(childEyeSample) || (spec.chimeraTier == 2u);
            RE::TESRace* otherEyeRace = nullptr;
            if (!spec.secondaryRaceRef.IsEmpty()) {
                if (auto* secRace = ResolvePluginForm<RE::TESRace>(spec.secondaryRaceRef);
                    secRace && secRace != adultTargetRace) {
                    otherEyeRace = secRace;
                }
            }
            const bool preferOtherParentEyes =
                !preferSlitPupil &&
                otherEyeRace != nullptr &&
                inheritedDarkSclera &&
                !DoesRaceEyePoolHaveAuthoritativeDarkSclera(
                    adultTargetRace, spec.sex, spec.topology, settings.allowSupernaturalEyes) &&
                DoesRaceEyePoolHaveAuthoritativeDarkSclera(
                    otherEyeRace, spec.sex, spec.topology, settings.allowSupernaturalEyes);

            auto* templateNpc = ResolvePluginForm<RE::TESNPC>(spec.templateNpcRef);
            std::mt19937_64 eyeRng(MixGrowSeed(seed.raw(), 0x47524F5745594501ull));
            if (auto* matchedEye = Detail::SelectEyeHeadPartForRace(
                    adultTargetRace,
                    faceRelated,
                    spec.sex,
                    spec.topology,
                    templateNpc,
                    targetIris,
                    settings.allowSupernaturalEyes,
                    inheritedDarkSclera,
                    preferSlitPupil,
                    otherEyeRace,
                    eyeRng,
                    preferOtherParentEyes)) {
                ReplaceHeadPartOfTypeLocal(
                    spec.headParts, RE::BGSHeadPart::HeadPartType::kEyes, matchedEye);
            }
        }

        [[nodiscard]] bool CoatGroupMatchesAdultRaceGroup(
            Core::HybridCoatGroup coatGroup,
            Core::RaceGroup adultGroup) noexcept {
            switch (coatGroup) {
            case Core::HybridCoatGroup::HumanoidKhajiitFur:
            case Core::HybridCoatGroup::HumanoidArgonianLizard:
                return adultGroup == Core::RaceGroup::Humanoid;
            case Core::HybridCoatGroup::ArgonianKhajiitFur:
                return adultGroup == Core::RaceGroup::Argonian;
            case Core::HybridCoatGroup::KhajiitArgonianLizard:
                return adultGroup == Core::RaceGroup::Khajiit;
            }
            return false;
        }

        void UpsertAdultTintLayerLocal(
            std::vector<State::TintLayerSpec>& tintLayers,
            const RE::TESRace::FaceRelatedData* faceRelated,
            State::TintSemanticType semanticType,
            Foundation::RgbColor color,
            std::uint16_t alpha) {
            if (!faceRelated || alpha == 0u) {
                return;
            }
            const auto* asset =
                FindRaceTintAsset(faceRelated, semanticType, State::kUnsetExplicitTintIndex);
            if (!asset) {
                return;
            }
            const std::uint16_t clamped = std::min<std::uint16_t>(100u, alpha);
            for (auto& existing : tintLayers) {
                if (existing.semanticType == semanticType) {
                    existing.explicitTintIndex = asset->texture.index;
                    existing.color = color;
                    existing.interpolationValue = clamped;
                    return;
                }
            }
            if (tintLayers.size() < State::kMaxTintLayersPerNpc) {
                tintLayers.push_back(State::TintLayerSpec{
                    .semanticType = semanticType,
                    .explicitTintIndex = asset->texture.index,
                    .color = color,
                    .interpolationValue = clamped
                });
            }
        }

        /// Preserves Chimera traits and wearable accessories (cat ears, Argonian horns in headParts
        /// or skinAddonRefs, tail & tail tint, sharp teeth/catalog mouth, hybrid skin coat, horn tint,
        /// and beast-accent eyeliner/nose tints) from a MORWHA child onto its grown-up adult spec.
        /// Guarantees both exact wearable continuity when parents exist (preventing child/adult catalog
        /// pool-size drift) and full trait retention when 1 or 2 parental donors were lost.
        void PreserveChimeraTraitsFromChild(
            State::DynamicNpcSpec& spec,
            const State::DynamicNpcSpec& childSpec,
            RE::TESRace* adultTargetRace,
            const RE::TESRace::FaceRelatedData* faceRelated,
            bool missingAnyParentDonor,
            const SynthesisSettings& settings,
            Foundation::Seed64 seed) {
            if (!adultTargetRace) {
                return;
            }
            auto& catalog = ChimeraAccessoryCatalog::GetSingleton();
            const Core::RaceGroup adultGroup = ResolveRaceGroup(adultTargetRace);

            const RE::BGSHeadPart* childEarPart = nullptr;
            const RE::BGSHeadPart* childHornPart = nullptr;
            const RE::BGSHeadPart* childCatalogMouth = nullptr;
            for (const auto& hpRef : childSpec.headParts) {
                const auto* hp = ResolvePluginForm<RE::BGSHeadPart>(hpRef);
                if (!hp) {
                    continue;
                }
                if (!childEarPart && catalog.IsCatalogedEarHeadPart(hp)) {
                    childEarPart = hp;
                }
                if (!childHornPart && catalog.IsCatalogedHornHeadPart(hp)) {
                    childHornPart = hp;
                }
                if (!childCatalogMouth && catalog.IsCatalogedAccessoryMouth(hp)) {
                    childCatalogMouth = hp;
                }
            }

            const bool childHasSkinHorns = !childSpec.skinAddonRefs.empty();
            const bool childHadAnyChimeraTraits =
                (childSpec.chimeraTier > 0u) ||
                (childSpec.beastTailKind != State::BeastTailKind::None) ||
                (childSpec.beastTeethKind != State::BeastTeethKind::None) ||
                !childSpec.hybridSkinId.empty() ||
                childEarPart != nullptr ||
                childHornPart != nullptr ||
                childCatalogMouth != nullptr ||
                childHasSkinHorns;
            if (!childHadAnyChimeraTraits) {
                return;
            }

            if (spec.chimeraTier == 0u && childSpec.chimeraTier > 0u) {
                spec.chimeraTier = childSpec.chimeraTier;
            }

            // 1. Generated hybrid skin coat (child RSC -> adult CBBE/HIMBO via same coat ID).
            if (!childSpec.hybridSkinId.empty() && spec.hybridSkinId != childSpec.hybridSkinId) {
                if (const auto* coat = Core::FindHybridCoat(childSpec.hybridSkinId);
                    coat &&
                    CoatGroupMatchesAdultRaceGroup(coat->group, adultGroup) &&
                    HybridSkinService::GetSingleton().IsCoatGroupReadyForSettings(
                        coat->group, spec.sex, settings.enableGeneratedHybridSkins)) {
                    spec.hybridSkinId = childSpec.hybridSkinId;
                    spec.tailColor = childSpec.tailColor;
                }
            }

            // 2. Beast tail & tail color (Humanoid chimeras only; native beasts keep their racial tail).
            if (childSpec.beastTailKind != State::BeastTailKind::None &&
                adultGroup == Core::RaceGroup::Humanoid) {
                if (spec.beastTailKind == State::BeastTailKind::None) {
                    if (const auto* tailArma = catalog.GetClonedTailArma(childSpec.beastTailKind);
                        tailArma && IsArmaValidForRaceSafe(tailArma, adultTargetRace)) {
                        spec.beastTailKind = childSpec.beastTailKind;
                        spec.tailColor = childSpec.tailColor;
                    }
                } else if (childSpec.tailColor.has_value() && !spec.tailColor.has_value() &&
                           spec.hybridSkinId.empty()) {
                    spec.tailColor = childSpec.tailColor;
                }
            }

            // 3. Sharp teeth & cataloged beast mouth headpart.
            if (childSpec.beastTeethKind != State::BeastTeethKind::None &&
                spec.beastTeethKind == State::BeastTeethKind::None &&
                catalog.RaceUsesCanonicalHumanMouth(adultTargetRace, spec.sex)) {
                spec.beastTeethKind = childSpec.beastTeethKind;
            }
            if (childCatalogMouth &&
                catalog.IsApprovedAccessoryHeadPart(childCatalogMouth, adultTargetRace, spec.sex)) {
                ReplaceHeadPartOfTypeLocal(
                    spec.headParts, RE::BGSHeadPart::HeadPartType::kMisc, childCatalogMouth);
            }

            // 4. Wearable cat ears: pin the child's exact approved ear headpart to prevent pool drift.
            if (childEarPart) {
                if (catalog.IsApprovedAccessoryHeadPart(childEarPart, adultTargetRace, spec.sex)) {
                    std::erase_if(spec.headParts, [&](const State::PluginFormRef& ref) {
                        const auto* hp = ResolvePluginForm<RE::BGSHeadPart>(ref);
                        return hp != nullptr && catalog.IsCatalogedEarHeadPart(hp);
                    });
                    if (auto earRef = MakePluginFormRef(childEarPart); !earRef.IsEmpty()) {
                        spec.headParts.push_back(std::move(earRef));
                    }
                } else {
                    const bool adultAlreadyHasEar = std::ranges::any_of(
                        spec.headParts, [&](const State::PluginFormRef& ref) {
                            const auto* hp = ResolvePluginForm<RE::BGSHeadPart>(ref);
                            return hp != nullptr && catalog.IsCatalogedEarHeadPart(hp);
                        });
                    if (!adultAlreadyHasEar) {
                        if (auto* fallbackEar = catalog.PickEarHeadPart(
                                Core::ChimeraLineageKind::HumanoidKhajiit,
                                adultTargetRace,
                                spec.sex,
                                seed)) {
                            if (auto earRef = MakePluginFormRef(fallbackEar); !earRef.IsEmpty()) {
                                spec.headParts.push_back(std::move(earRef));
                            }
                        }
                    }
                }
            }

            // 5. Wearable Argonian horns (headParts or promoted skinAddonRefs) + horn color.
            if (childHornPart || childHasSkinHorns) {
                bool pinnedChildHorn = false;
                if (childHornPart &&
                    catalog.IsApprovedAccessoryHeadPart(childHornPart, adultTargetRace, spec.sex)) {
                    std::erase_if(spec.headParts, [&](const State::PluginFormRef& ref) {
                        const auto* hp = ResolvePluginForm<RE::BGSHeadPart>(ref);
                        return hp != nullptr && catalog.IsCatalogedHornHeadPart(hp);
                    });
                    spec.skinAddonRefs.clear();
                    if (auto hornRef = MakePluginFormRef(childHornPart); !hornRef.IsEmpty()) {
                        spec.headParts.push_back(std::move(hornRef));
                        pinnedChildHorn = true;
                    }
                } else if (childHasSkinHorns &&
                           !catalog.ResolvePromotedHornHeadParts(
                                adultTargetRace, spec.sex, childSpec.skinAddonRefs)
                                .empty()) {
                    std::erase_if(spec.headParts, [&](const State::PluginFormRef& ref) {
                        const auto* hp = ResolvePluginForm<RE::BGSHeadPart>(ref);
                        return hp != nullptr && catalog.IsCatalogedHornHeadPart(hp);
                    });
                    spec.skinAddonRefs = childSpec.skinAddonRefs;
                    pinnedChildHorn = true;
                }

                const bool adultHasHorn =
                    !spec.skinAddonRefs.empty() ||
                    std::ranges::any_of(spec.headParts, [&](const State::PluginFormRef& ref) {
                        const auto* hp = ResolvePluginForm<RE::BGSHeadPart>(ref);
                        return hp != nullptr && catalog.IsCatalogedHornHeadPart(hp);
                    });
                if (!pinnedChildHorn && !adultHasHorn) {
                    const Core::ChimeraLineageKind hornLineage =
                        (adultGroup == Core::RaceGroup::Khajiit)
                            ? Core::ChimeraLineageKind::KhajiitArgonian
                            : Core::ChimeraLineageKind::HumanoidArgonian;
                    const auto validHorns =
                        catalog.GetValidHornHeadParts(hornLineage, adultTargetRace, spec.sex);
                    const auto validAddons =
                        catalog.GetValidSkinHornAddons(hornLineage, adultTargetRace, spec.sex);
                    const std::size_t totalHorns = validHorns.size() + validAddons.size();
                    if (totalHorns > 0u) {
                        std::mt19937_64 hornRng(MixGrowSeed(seed.raw(), 0x40A4000240A40002ull));
                        std::uniform_int_distribution<std::size_t> dist(0u, totalHorns - 1u);
                        const std::size_t pick = dist(hornRng);
                        if (pick < validHorns.size()) {
                            if (auto hornRef = MakePluginFormRef(validHorns[pick]);
                                !hornRef.IsEmpty()) {
                                spec.headParts.push_back(std::move(hornRef));
                            }
                        } else if (auto armaRef =
                                       MakePluginFormRef(validAddons[pick - validHorns.size()]);
                                   !armaRef.IsEmpty()) {
                            spec.skinAddonRefs.push_back(std::move(armaRef));
                        }
                    }
                }

                const bool finalHasHorn =
                    !spec.skinAddonRefs.empty() ||
                    std::ranges::any_of(spec.headParts, [&](const State::PluginFormRef& ref) {
                        const auto* hp = ResolvePluginForm<RE::BGSHeadPart>(ref);
                        return hp != nullptr && catalog.IsCatalogedHornHeadPart(hp);
                    });
                if (finalHasHorn && childSpec.hornColor.has_value()) {
                    spec.hornColor = childSpec.hornColor;
                }
            }

            // 6. Chimera eyeliner & nose facial tints when parental donors were lost.
            if (missingAnyParentDonor && adultGroup == Core::RaceGroup::Humanoid && faceRelated) {
                for (const auto& layer : childSpec.tintLayers) {
                    if (layer.interpolationValue == 0u) {
                        continue;
                    }
                    if (layer.semanticType == State::TintSemanticType::Eyeliner ||
                        layer.semanticType == State::TintSemanticType::Nose) {
                        UpsertAdultTintLayerLocal(
                            spec.tintLayers,
                            faceRelated,
                            layer.semanticType,
                            layer.color,
                            layer.interpolationValue);
                    }
                }
            }
        }

        [[nodiscard]] std::optional<State::DynamicNpcSpec> SynthesizeBaseAdultSpec(
            std::string targetSlotKey,
            std::string displayName,
            const ExtractedEngineDonor* parentA,
            const ExtractedEngineDonor* parentB,
            RE::TESRace* adultTargetRace,
            Core::InheritedParentSlot forcedRaceParent,
            Foundation::Sex targetSex,
            Foundation::Seed64 seed,
            const SynthesisSettings& settings,
            Foundation::AgeBracket targetAdultAge) {
            if (parentA && parentB) {
                return BuildTwoDonorOffspringSpec(
                    std::move(targetSlotKey),
                    std::move(displayName),
                    *parentA,
                    *parentB,
                    adultTargetRace,
                    forcedRaceParent,
                    targetSex,
                    seed,
                    settings,
                    targetAdultAge);
            }
            if (parentA) {
                return BuildOneDonorRelativeSpec(
                    std::move(targetSlotKey),
                    std::move(displayName),
                    *parentA,
                    adultTargetRace,
                    targetSex,
                    seed,
                    settings,
                    targetAdultAge);
            }
            return BuildZeroDonorSpec(
                std::move(targetSlotKey),
                std::move(displayName),
                adultTargetRace,
                targetSex,
                seed,
                settings,
                targetAdultAge);
        }

    }  // namespace

    std::optional<State::DynamicNpcSpec> BuildGrownUpAdultSpecFromMorwhaChild(
        std::string targetSlotKey,
        std::string displayName,
        const State::DynamicNpcSpec& existingChildSpec,
        const ExtractedEngineDonor* resolvedDonorA,
        const ExtractedEngineDonor* resolvedDonorB,
        RE::TESRace* adultTargetRace,
        Core::InheritedParentSlot forcedRaceParent,
        Foundation::Seed64 seed,
        const SynthesisSettings& settings,
        Foundation::AgeBracket targetAdultAge) {
        if (targetSlotKey.empty() || !adultTargetRace ||
            targetAdultAge == Foundation::AgeBracket::Child) {
            MORWHA_LOG_ERROR(
                "BuildGrownUpAdultSpecFromMorwhaChild: Invalid slotKey, null race, or Child target age");
            return std::nullopt;
        }

        const Foundation::AgeBracket effectiveAdultAge =
            (targetAdultAge == Foundation::AgeBracket::Auto)
                ? Foundation::AgeBracket::YoungAdult
                : targetAdultAge;

        auto specOpt = SynthesizeBaseAdultSpec(
            std::move(targetSlotKey),
            std::move(displayName),
            resolvedDonorA,
            resolvedDonorB,
            adultTargetRace,
            forcedRaceParent,
            existingChildSpec.sex,
            seed,
            settings,
            effectiveAdultAge);
        if (!specOpt) {
            return std::nullopt;
        }

        auto& spec = *specOpt;
        const auto* faceRelated = ResolveRaceFaceRelatedData(adultTargetRace, spec.sex);
        if (!faceRelated) {
            return std::nullopt;
        }

        // Preserve secondary adult ancestry if child carried mixed heritage (e.g. even if 1/2 donors were lost).
        if (spec.secondaryRaceRef.IsEmpty() && !existingChildSpec.secondaryRaceRef.IsEmpty()) {
            if (auto* prevSec = ResolvePluginForm<RE::TESRace>(existingChildSpec.secondaryRaceRef)) {
                RE::TESRace* adultSec = IsEffectiveChildRace(prevSec)
                    ? ChildRaceCatalog::GetSingleton().ResolveAdultRaceForChildRace(
                          prevSec, spec.sex, nullptr, nullptr, seed)
                    : UnwrapToPlayableSynthesisRace(prevSec, spec.sex, /*allowChildRace=*/false);
                if (adultSec && adultSec != adultTargetRace) {
                    spec.secondaryRaceRef = MakePluginFormRef(adultSec);
                }
            }
        }

        // Preserve Chimera traits & wearable accessories (ears, horns, tail, teeth, hybrid skin)
        // both when parents are present (preventing child/adult catalog drift) and on 0/1-donor fallback.
        const bool missingAnyParentDonor = (!resolvedDonorA || !resolvedDonorB);
        PreserveChimeraTraitsFromChild(
            spec,
            existingChildSpec,
            adultTargetRace,
            faceRelated,
            missingAnyParentDonor,
            settings,
            seed);

        // Anchor continuity onto the child's established complexion and youthful hair color
        // (then re-run ApplyAgeProfileToSpec so Mature/MiddleAged/Elder wrinkles & silvering apply cleanly).
        // Transfer humanoid skin tints across child -> adult head diffuse brightness differences
        // (e.g. bright RS Children head.dds -> darker adult MaleHead.dds).
        // When a snouted beast child matures into a humanoid-head custom beast race (e.g. KZ)
        // with live parental donors available, keep the freshly synthesized parental skin/hair.
        const Core::RaceGroup adultGroup = ResolveRaceGroup(adultTargetRace);
        auto* childRaceForContinuity = ResolvePluginForm<RE::TESRace>(existingChildSpec.raceRef);
        const bool sameRaceGroupAsChild =
            !childRaceForContinuity || (ResolveRaceGroup(childRaceForContinuity) == adultGroup);
        if (sameRaceGroupAsChild || (!resolvedDonorA && !resolvedDonorB)) {
            Foundation::RgbColor maturedSkin = existingChildSpec.skinColor;
            if (adultGroup == Core::RaceGroup::Humanoid && childRaceForContinuity) {
                const float childHeadLuma = ResolveHumanoidHeadDiffuseLuma(childRaceForContinuity, spec.sex);
                const float adultHeadLuma = ResolveHumanoidHeadDiffuseLuma(adultTargetRace, spec.sex);
                maturedSkin = Core::NormalizeSkinTintForDiffuseLuma(
                    maturedSkin, childHeadLuma, adultHeadLuma);
            }
            spec.skinColor = maturedSkin;
            UpsertSkinToneTintLayer(spec.tintLayers, spec.skinColor);

            if (spec.hybridSkinId.empty() || spec.hybridSkinId == existingChildSpec.hybridSkinId) {
                spec.hairColor = existingChildSpec.hairColor;
                spec.hairColorFormRef = MatchNearestHairColorFormLocal(faceRelated, spec.hairColor);
            }
        }

        // Pin Khajiit/Argonian child beast markings (especially 0-donor / cross-race index remapping)
        // onto the adult race's TintAsset table while preserving adult markings if child race lacked masks.
        if (adultGroup == Core::RaceGroup::Khajiit || adultGroup == Core::RaceGroup::Argonian) {
            auto* childRace = ResolvePluginForm<RE::TESRace>(existingChildSpec.raceRef);
            (void)TryPinBeastRacialMarkingsFromSpec(
                spec.tintLayers, existingChildSpec.tintLayers, childRace, adultTargetRace, spec.sex);
        }

        // When donors are unavailable (0-donor MORWHA child), extrapolate adult stature/weight from child spec.
        if (!resolvedDonorA && !resolvedDonorB) {
            spec.height = Core::ExtrapolateAdultHeightFromJuvenile(
                existingChildSpec.height, std::nullopt, seed);
            spec.weight = Core::ExtrapolateAdultWeightFromJuvenile(
                existingChildSpec.weight, std::nullopt, seed);
        }

        // Pin adult eye selection to the child's actual eye / iris signature so eye color and
        // cross-race parental sclera never drift.
        const RE::BGSHeadPart* childEyePart = FindEyeHeadPartInSpec(existingChildSpec);
        const Core::EyeSample childEyeSample = childEyePart
            ? TriProjectorCache::GetSingleton().GetOrDecodeEyeHeadPartIris(childEyePart)
            : Core::EyeSample{};
        PinAdultEyeFromChild(
            spec, childEyePart, childEyeSample, adultTargetRace, faceRelated, settings, seed);

        // Age tint slots (LaughLines / EyeSocketLower / Forehead) are humanoid wrinkles only;
        // on Khajiit/Argonian those semantic slots carry racial markings and must not be stripped.
        if (adultGroup == Core::RaceGroup::Humanoid) {
            StripAgeTintLayersLocal(spec.tintLayers);
        }
        ApplyAgeProfileToSpec(spec, adultTargetRace, faceRelated, effectiveAdultAge);

        std::string err;
        if (!State::ValidateDynamicNpcSpec(spec, &err)) {
            MORWHA_LOG_ERROR(
                "BuildGrownUpAdultSpecFromMorwhaChild: Spec validation failed for '{}': {}",
                spec.slotKey,
                err);
            return std::nullopt;
        }
        return spec;
    }

    std::optional<State::DynamicNpcSpec> BuildGrownUpAdultSpecFromExternalChild(
        std::string targetSlotKey,
        std::string displayName,
        const ExtractedJuvenileProfile& childProfile,
        const ExtractedEngineDonor* parentA,
        const ExtractedEngineDonor* parentB,
        RE::TESRace* adultTargetRace,
        Core::InheritedParentSlot forcedRaceParent,
        Foundation::Seed64 seed,
        const SynthesisSettings& settings,
        Foundation::AgeBracket targetAdultAge) {
        if (targetSlotKey.empty() || !adultTargetRace ||
            targetAdultAge == Foundation::AgeBracket::Child) {
            MORWHA_LOG_ERROR(
                "BuildGrownUpAdultSpecFromExternalChild: Invalid slotKey, null race, or Child target age");
            return std::nullopt;
        }

        const Foundation::AgeBracket effectiveAdultAge =
            (targetAdultAge == Foundation::AgeBracket::Auto)
                ? Foundation::AgeBracket::YoungAdult
                : targetAdultAge;

        auto specOpt = SynthesizeBaseAdultSpec(
            std::move(targetSlotKey),
            std::move(displayName),
            parentA,
            parentB,
            adultTargetRace,
            forcedRaceParent,
            childProfile.sex,
            seed,
            settings,
            effectiveAdultAge);
        if (!specOpt) {
            return std::nullopt;
        }

        auto& spec = *specOpt;
        const auto* faceRelated = ResolveRaceFaceRelatedData(adultTargetRace, spec.sex);
        if (!faceRelated) {
            return std::nullopt;
        }

        const bool hasParents = (parentA != nullptr);
        const Foundation::RgbColor racialFallbackSkin = spec.skinColor;
        const std::optional<Foundation::RgbColor> parentSkinOpt =
            hasParents ? std::optional<Foundation::RgbColor>(spec.skinColor) : std::nullopt;
        const std::optional<Foundation::RgbColor> parentHairOpt =
            hasParents ? std::optional<Foundation::RgbColor>(spec.hairColor) : std::nullopt;
        const std::optional<float> parentHeightOpt =
            hasParents ? std::optional<float>(spec.height) : std::nullopt;
        const std::optional<float> parentWeightOpt =
            hasParents ? std::optional<float>(spec.weight) : std::nullopt;

        // Pin/harmonize observable child skin, hair, height, weight, and eye color onto the adult spec.
        const Core::RaceGroup adultGroup = ResolveRaceGroup(adultTargetRace);
        const bool sameRaceGroupAsChild =
            (childProfile.childRace == nullptr) ||
            (ResolveRaceGroup(childProfile.childRace) == adultGroup);
        if (sameRaceGroupAsChild || !hasParents) {
            Foundation::RgbColor calibratedChildSkin = childProfile.skinColor;
            if (adultGroup == Core::RaceGroup::Humanoid && childProfile.childRace != nullptr) {
                const float childHeadLuma = ResolveHumanoidHeadDiffuseLuma(
                    childProfile.childRace, spec.sex, childProfile.rootFaceNpc);
                const float adultHeadLuma = ResolveHumanoidHeadDiffuseLuma(adultTargetRace, spec.sex);
                calibratedChildSkin = Core::NormalizeSkinTintForDiffuseLuma(
                    calibratedChildSkin, childHeadLuma, adultHeadLuma);
            }
            spec.skinColor = Core::ResolveMaturedSkinColor(
                calibratedChildSkin,
                childProfile.skinColorReliable,
                parentSkinOpt,
                racialFallbackSkin,
                seed);
            UpsertSkinToneTintLayer(spec.tintLayers, spec.skinColor);

            if (spec.hybridSkinId.empty()) {
                spec.hairColor = Core::ResolveMaturedHairColor(
                    childProfile.hairColor,
                    childProfile.hairColorReliable,
                    parentHairOpt,
                    effectiveAdultAge,
                    seed);
                if (adultGroup == Core::RaceGroup::Humanoid) {
                    spec.hairColor = Core::SanitizeYouthfulHumanHairTint(
                        spec.hairColor, Foundation::AgeBracket::YoungAdult, seed);
                }
                spec.hairColorFormRef = MatchNearestHairColorFormLocal(faceRelated, spec.hairColor);
            }
        }

        spec.height = Core::ExtrapolateAdultHeightFromJuvenile(
            childProfile.relativeHeight, parentHeightOpt, seed);
        spec.weight = Core::ExtrapolateAdultWeightFromJuvenile(
            childProfile.weight, parentWeightOpt, seed);

        if (adultGroup == Core::RaceGroup::Khajiit || adultGroup == Core::RaceGroup::Argonian) {
            (void)TryPinBeastRacialMarkingsFromNpc(
                spec.tintLayers,
                childProfile.rootFaceNpc,
                childProfile.childRace,
                adultTargetRace,
                spec.sex);
        }

        PinAdultEyeFromChild(
            spec,
            childProfile.eyePart,
            childProfile.irisSignature,
            adultTargetRace,
            faceRelated,
            settings,
            seed);

        if (adultGroup == Core::RaceGroup::Humanoid) {
            StripAgeTintLayersLocal(spec.tintLayers);
        }
        ApplyAgeProfileToSpec(spec, adultTargetRace, faceRelated, effectiveAdultAge);

        std::string err;
        if (!State::ValidateDynamicNpcSpec(spec, &err)) {
            MORWHA_LOG_ERROR(
                "BuildGrownUpAdultSpecFromExternalChild: Spec validation failed for '{}': {}",
                spec.slotKey,
                err);
            return std::nullopt;
        }
        return spec;
    }

}  // namespace MORWHA::Engine
