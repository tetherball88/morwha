#include "morwha/engine/PartialRerollApplier.h"

#include "SpecAssemblyInternal.h"

#include "morwha/core/MorwhaCore.h"
#include "morwha/engine/AgeProfileResolver.h"
#include "morwha/engine/ChimeraAccessoryCatalog.h"
#include "morwha/engine/DpfClient.h"
#include "morwha/engine/EngineLogging.h"
#include "morwha/engine/FormRefResolver.h"
#include "morwha/engine/HeadPartPoolIndexer.h"
#include "morwha/engine/TesNpcHydrator.h"
#include "morwha/engine/TriProjectorCache.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <random>
#include <vector>

namespace MORWHA::Engine {

    namespace {

        enum class HeadPartBucket : std::uint8_t {
            Preserve = 0,
            EyePart,
            Hair,
            BrowPart,
            Beard,
            Scars,
            Mouth,
            CatEars,
            Horns
        };

        [[nodiscard]] std::uint64_t MixPartialSeed(
            std::uint64_t seed,
            std::uint64_t salt) noexcept {
            std::uint64_t z = seed ^ salt;
            z += 0x9E3779B97F4A7C15ull;
            z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27u)) * 0x94D049BB133111EBull;
            return z ^ (z >> 31u);
        }

        [[nodiscard]] HeadPartBucket ClassifyHeadPartRef(const State::PluginFormRef& ref) {
            const auto* hp = ResolvePluginForm<RE::BGSHeadPart>(ref);
            if (!hp) {
                return HeadPartBucket::Preserve;
            }
            const auto& catalog = ChimeraAccessoryCatalog::GetSingleton();
            if (catalog.IsCatalogedEarHeadPart(hp)) {
                return HeadPartBucket::CatEars;
            }
            if (catalog.IsCatalogedHornHeadPart(hp) || catalog.IsRuntimePromotedHornPart(hp)) {
                return HeadPartBucket::Horns;
            }
            if (catalog.IsCatalogedAccessoryMouth(hp) || catalog.IsRuntimeBeastMouthPart(hp) ||
                hp->type.get() == RE::BGSHeadPart::HeadPartType::kMisc) {
                return HeadPartBucket::Mouth;
            }
            switch (hp->type.get()) {
            case RE::BGSHeadPart::HeadPartType::kEyes:
                return HeadPartBucket::EyePart;
            case RE::BGSHeadPart::HeadPartType::kHair:
                return HeadPartBucket::Hair;
            case RE::BGSHeadPart::HeadPartType::kEyebrows:
                return HeadPartBucket::BrowPart;
            case RE::BGSHeadPart::HeadPartType::kFacialHair:
                return HeadPartBucket::Beard;
            case RE::BGSHeadPart::HeadPartType::kScar:
                return HeadPartBucket::Scars;
            default:
                return HeadPartBucket::Preserve;
            }
        }

        [[nodiscard]] std::vector<State::PluginFormRef> CollectBucketRefs(
            const std::vector<State::PluginFormRef>& headParts,
            HeadPartBucket bucket) {
            std::vector<State::PluginFormRef> out;
            for (const auto& ref : headParts) {
                if (ClassifyHeadPartRef(ref) == bucket) {
                    out.push_back(ref);
                }
            }
            return out;
        }

        void ReplaceBucketRefs(
            std::vector<State::PluginFormRef>& headParts,
            HeadPartBucket bucket,
            const std::vector<State::PluginFormRef>& replacement) {
            std::erase_if(headParts, [&](const State::PluginFormRef& ref) {
                return ClassifyHeadPartRef(ref) == bucket;
            });
            for (const auto& ref : replacement) {
                if (!ref.IsEmpty() &&
                    std::ranges::find(headParts, ref) == headParts.end()) {
                    headParts.push_back(ref);
                }
            }
        }

        [[nodiscard]] std::vector<State::PluginFormRef> CollectCompatiblePoolRefs(
            const std::vector<RE::BGSHeadPart*>& rawPool,
            Foundation::TopologyPool topology,
            bool smpLoaded,
            bool isChildSpec) {
            std::vector<State::PluginFormRef> out;
            out.reserve(rawPool.size());
            for (RE::BGSHeadPart* hp : rawPool) {
                if (!hp || !HeadPartPoolIndexer::IsPartCompatibleWithTopology(
                               hp, topology, smpLoaded, isChildSpec)) {
                    continue;
                }
                const auto ref = MakePluginFormRef(hp);
                if (!ref.IsEmpty() && std::ranges::find(out, ref) == out.end()) {
                    out.push_back(ref);
                }
            }
            return out;
        }

        [[nodiscard]] State::PluginFormRef PickDifferentFromPool(
            const std::vector<State::PluginFormRef>& candidates,
            const std::vector<State::PluginFormRef>& current,
            std::uint64_t seed) {
            if (candidates.empty()) {
                return {};
            }
            std::vector<State::PluginFormRef> diff;
            diff.reserve(candidates.size());
            for (const auto& ref : candidates) {
                if (std::ranges::find(current, ref) == current.end()) {
                    diff.push_back(ref);
                }
            }
            const auto& active = !diff.empty() ? diff : candidates;
            const std::size_t idx = static_cast<std::size_t>(seed % active.size());
            return active[idx];
        }

        [[nodiscard]] std::vector<State::TintLayerSpec> ExtractMakeupSnapshot(
            const std::vector<State::TintLayerSpec>& layers,
            State::RerollPartMask makeupMask) {
            std::vector<State::TintLayerSpec> snap;
            for (const auto& l : layers) {
                const bool match =
                    (State::HasRerollPart(makeupMask, State::RerollPartBit::Lips) &&
                     l.semanticType == State::TintSemanticType::LipColor) ||
                    (State::HasRerollPart(makeupMask, State::RerollPartBit::Eyeliner) &&
                     l.semanticType == State::TintSemanticType::Eyeliner) ||
                    (State::HasRerollPart(makeupMask, State::RerollPartBit::Blush) &&
                     l.semanticType == State::TintSemanticType::CheekColor) ||
                    (State::HasRerollPart(makeupMask, State::RerollPartBit::Eyeshadow) &&
                     l.semanticType == State::TintSemanticType::EyeSocketUpper);
                if (match) {
                    snap.push_back(l);
                }
            }
            return snap;
        }

        void ApplyMakeupPlanMasked(
            std::vector<State::TintLayerSpec>& tintLayers,
            const RE::TESRace::FaceRelatedData* faceRelated,
            const Core::FemaleMakeupPlan& plan,
            State::RerollPartMask makeupMask) {
            // Preserve existing untouched makeup layers so we can re-emit in canonical stacking order:
            // CheekColor (blush) -> EyeSocketUpper (eyeshadow) -> Eyeliner -> LipColor.
            auto takeExisting = [&](State::TintSemanticType semType) {
                std::vector<State::TintLayerSpec> kept;
                for (const auto& l : tintLayers) {
                    if (l.semanticType == semType) {
                        kept.push_back(l);
                    }
                }
                std::erase_if(tintLayers, [&](const State::TintLayerSpec& existing) {
                    return existing.semanticType == semType;
                });
                return kept;
            };

            const auto prevBlush = takeExisting(State::TintSemanticType::CheekColor);
            const auto prevShadow = takeExisting(State::TintSemanticType::EyeSocketUpper);
            const auto prevLiner = takeExisting(State::TintSemanticType::Eyeliner);
            const auto prevLip = takeExisting(State::TintSemanticType::LipColor);

            auto emitSlot = [&](State::RerollPartBit bit,
                                State::TintSemanticType semType,
                                const Core::FemaleMakeupLayerOutput& layer,
                                const std::vector<State::TintLayerSpec>& fallbackPrev) {
                if (!State::HasRerollPart(makeupMask, bit)) {
                    for (const auto& l : fallbackPrev) {
                        tintLayers.push_back(l);
                    }
                    return;
                }
                if (layer.alpha == 0u) {
                    return;
                }
                const auto* asset =
                    Detail::SelectRaceTintAssetForMakeup(faceRelated, semType, layer.styleRoll);
                if (!asset) {
                    return;
                }
                tintLayers.push_back(State::TintLayerSpec{
                    .semanticType = semType,
                    .explicitTintIndex = asset->texture.index,
                    .color = layer.color,
                    .interpolationValue = layer.alpha
                });
            };

            emitSlot(State::RerollPartBit::Blush, State::TintSemanticType::CheekColor, plan.blush, prevBlush);
            emitSlot(State::RerollPartBit::Eyeshadow, State::TintSemanticType::EyeSocketUpper, plan.eyeshadow, prevShadow);
            emitSlot(State::RerollPartBit::Eyeliner, State::TintSemanticType::Eyeliner, plan.eyeliner, prevLiner);
            emitSlot(State::RerollPartBit::Lips, State::TintSemanticType::LipColor, plan.lip, prevLip);
        }

        [[nodiscard]] const char* MakeupTierLabel(Core::FemaleMakeupTier tier) noexcept {
            switch (tier) {
            case Core::FemaleMakeupTier::Bare:
                return "Bare";
            case Core::FemaleMakeupTier::Soft:
                return "Soft";
            case Core::FemaleMakeupTier::Defined:
                return "Defined";
            case Core::FemaleMakeupTier::None:
            default:
                return "None";
            }
        }

        [[nodiscard]] Core::ChimeraLineageKind InferSpecChimeraLineage(
            const State::DynamicNpcSpec& spec,
            Core::RaceGroup primaryGroup,
            Core::RaceGroup secondaryGroup) noexcept {
            const auto fromPair = Core::ClassifyChimeraLineage(primaryGroup, secondaryGroup);
            if (fromPair != Core::ChimeraLineageKind::None) {
                return fromPair;
            }
            if (spec.beastTailKind == State::BeastTailKind::Khajiit) {
                return (primaryGroup == Core::RaceGroup::Argonian)
                           ? Core::ChimeraLineageKind::KhajiitArgonian
                           : Core::ChimeraLineageKind::HumanoidKhajiit;
            }
            if (spec.beastTailKind == State::BeastTailKind::Argonian) {
                return (primaryGroup == Core::RaceGroup::Khajiit)
                           ? Core::ChimeraLineageKind::KhajiitArgonian
                           : Core::ChimeraLineageKind::HumanoidArgonian;
            }
            return Core::ChimeraLineageKind::None;
        }

        [[nodiscard]] float ComputePeakAbsDelta(const std::vector<float>& deltas) noexcept {
            float peak = 0.0f;
            for (const float v : deltas) {
                peak = (std::max)(peak, std::fabs(v));
            }
            return peak;
        }

    }  // namespace

    PartialRerollResult ApplyPartialRerollToSpec(
        State::DynamicNpcSpec& ioSpec,
        const State::DynamicNpcSpec* optionalCandidateSpec,
        State::RerollPartMask partMask,
        RE::TESRace* targetRace,
        const SynthesisSettings& settings,
        Foundation::Seed64 seed) {
        PartialRerollResult result{};
        if (!targetRace || partMask == 0u) {
            return result;
        }
        auto* faceRelated = ResolveRaceFaceRelatedData(targetRace, ioSpec.sex);
        if (!faceRelated) {
            return result;
        }

        const State::DynamicNpcSpec originalSpec = ioSpec;
        const bool isChildSpec = IsEffectiveChildRace(targetRace);
        if (!isChildSpec && ioSpec.ageBracket == Foundation::AgeBracket::Child) {
            ioSpec.ageBracket = Foundation::AgeBracket::YoungAdult;
        }
        const Core::RaceGroup primaryGroup = ResolveRaceGroup(targetRace);
        const bool isBeastRace =
            (primaryGroup == Core::RaceGroup::Khajiit || primaryGroup == Core::RaceGroup::Argonian);
        auto* secondaryRace = ResolvePluginForm<RE::TESRace>(ioSpec.secondaryRaceRef);
        const Core::RaceGroup secondaryGroup =
            secondaryRace ? ResolveRaceGroup(secondaryRace) : Core::RaceGroup::Other;

        auto& poolIndexer = HeadPartPoolIndexer::GetSingleton();
        Foundation::TopologyPool activeTopology = ioSpec.topology;
        if (activeTopology == Foundation::TopologyPool::HighPolyHead &&
            poolIndexer.SelectPreferredTopology(targetRace, ioSpec.sex) !=
                Foundation::TopologyPool::HighPolyHead) {
            activeTopology = Foundation::TopologyPool::Vanilla;
        }
        const auto* pool = poolIndexer.GetPool(targetRace, ioSpec.sex, activeTopology);
        const bool smpLoaded = DpfClient::GetSingleton().IsSmpLoaded();
        const auto& catalog = ChimeraAccessoryCatalog::GetSingleton();

        // 1. Transplant donor-aware pure spec fields from freshly synthesized candidate (excluding
        //    makeup, earMorph, complexion, voice, and horns which get specialized handling below).
        if (optionalCandidateSpec != nullptr) {
            const State::RerollPartMask excludeFromPure =
                State::kRerollMaskMakeup |
                State::ToRerollMask(State::RerollPartBit::EarMorph) |
                State::ToRerollMask(State::RerollPartBit::Complexion) |
                State::ToRerollMask(State::RerollPartBit::Voice) |
                State::ToRerollMask(State::RerollPartBit::Horns);
            const State::RerollPartMask pureMask = partMask & ~excludeFromPure;
            if (pureMask != 0u) {
                (void)State::ApplyPureSpecPartTransplant(
                    ioSpec, *optionalCandidateSpec, pureMask, isBeastRace);
            }
        }

        // 2. HeadPart buckets (preserving unrelated headparts, cat ears, horns, and scars cleanly).
        if (State::HasRerollPart(partMask, State::RerollPartBit::EyePart)) {
            const auto currentEyes = CollectBucketRefs(ioSpec.headParts, HeadPartBucket::EyePart);
            std::vector<State::PluginFormRef> chosen;
            if (optionalCandidateSpec != nullptr) {
                const auto candEyes =
                    CollectBucketRefs(optionalCandidateSpec->headParts, HeadPartBucket::EyePart);
                if (!candEyes.empty() && candEyes != currentEyes) {
                    chosen = candEyes;
                }
            }
            if (chosen.empty() && pool && !pool->eyes.empty()) {
                bool preferSlit = false;
                if (!currentEyes.empty()) {
                    if (const auto* curHp = ResolvePluginForm<RE::BGSHeadPart>(currentEyes.front())) {
                        const auto curSample =
                            TriProjectorCache::GetSingleton().GetOrDecodeEyeHeadPartIris(curHp);
                        preferSlit = Core::HasEyeSampleAltPupil(curSample);
                    }
                }
                std::vector<State::PluginFormRef> validEyes;
                std::vector<State::PluginFormRef> slitEyes;
                for (RE::BGSHeadPart* hp : pool->eyes) {
                    if (!hp || !HeadPartPoolIndexer::IsPartCompatibleWithTopology(
                                   hp, activeTopology, smpLoaded, isChildSpec)) {
                        continue;
                    }
                    const auto sample =
                        TriProjectorCache::GetSingleton().GetOrDecodeEyeHeadPartIris(hp);
                    if (!Core::IsEyeSampleSeeingMortal(sample, settings.allowSupernaturalEyes)) {
                        continue;
                    }
                    const auto ref = MakePluginFormRef(hp);
                    if (ref.IsEmpty()) {
                        continue;
                    }
                    if (Core::HasEyeSampleAltPupil(sample)) {
                        slitEyes.push_back(ref);
                    }
                    validEyes.push_back(ref);
                }
                const auto& eyePool = (preferSlit && slitEyes.size() > 1u) ? slitEyes : validEyes;
                if (const auto pick = PickDifferentFromPool(
                        eyePool, currentEyes, MixPartialSeed(seed.raw(), 0xE7E50001ull));
                    !pick.IsEmpty()) {
                    chosen.push_back(pick);
                }
            }
            if (!chosen.empty()) {
                ReplaceBucketRefs(ioSpec.headParts, HeadPartBucket::EyePart, chosen);
            }
        }

        if (State::HasRerollPart(partMask, State::RerollPartBit::Hair)) {
            const auto currentHair = CollectBucketRefs(ioSpec.headParts, HeadPartBucket::Hair);
            std::vector<State::PluginFormRef> chosen;
            if (optionalCandidateSpec != nullptr) {
                const auto candHair =
                    CollectBucketRefs(optionalCandidateSpec->headParts, HeadPartBucket::Hair);
                if (!candHair.empty() && candHair != currentHair) {
                    chosen = candHair;
                }
            }
            if (chosen.empty() && pool && !pool->hairs.empty()) {
                std::vector<std::pair<RE::BGSHeadPart*, State::PluginFormRef>> compatHairs;
                compatHairs.reserve(pool->hairs.size());
                for (RE::BGSHeadPart* hp : pool->hairs) {
                    if (!hp || !HeadPartPoolIndexer::IsPartCompatibleWithTopology(
                                   hp, activeTopology, smpLoaded, isChildSpec)) {
                        continue;
                    }
                    auto ref = MakePluginFormRef(hp);
                    if (ref.IsEmpty()) {
                        continue;
                    }
                    const bool dup = std::ranges::any_of(
                        compatHairs, [&](const auto& entry) { return entry.second == ref; });
                    if (!dup) {
                        compatHairs.emplace_back(hp, std::move(ref));
                    }
                }
                if (!compatHairs.empty()) {
                    std::vector<std::pair<RE::BGSHeadPart*, State::PluginFormRef>> diffHairs;
                    diffHairs.reserve(compatHairs.size());
                    for (const auto& entry : compatHairs) {
                        if (std::ranges::find(currentHair, entry.second) == currentHair.end()) {
                            diffHairs.push_back(entry);
                        }
                    }
                    const auto& active = !diffHairs.empty() ? diffHairs : compatHairs;
                    const std::size_t startIdx = static_cast<std::size_t>(
                        MixPartialSeed(seed.raw(), 0x4A1B0002ull) % active.size());
                    const auto& indexer = HeadPartPoolIndexer::GetSingleton();
                    State::PluginFormRef picked = active[startIdx].second;
                    for (std::size_t step = 0u; step < active.size(); ++step) {
                        const auto& cand = active[(startIdx + step) % active.size()];
                        if (!indexer.IsCrownBaldHair(cand.first)) {
                            picked = cand.second;
                            break;
                        }
                    }
                    if (!picked.IsEmpty()) {
                        chosen.push_back(std::move(picked));
                    }
                }
            }
            if (!chosen.empty()) {
                ReplaceBucketRefs(ioSpec.headParts, HeadPartBucket::Hair, chosen);
            }
        }

        if (State::HasRerollPart(partMask, State::RerollPartBit::BrowPart)) {
            const auto currentBrow = CollectBucketRefs(ioSpec.headParts, HeadPartBucket::BrowPart);
            std::vector<State::PluginFormRef> chosen;
            if (optionalCandidateSpec != nullptr) {
                const auto candBrow =
                    CollectBucketRefs(optionalCandidateSpec->headParts, HeadPartBucket::BrowPart);
                if (!candBrow.empty() && candBrow != currentBrow) {
                    chosen = candBrow;
                }
            }
            if (chosen.empty() && pool && !pool->eyebrows.empty()) {
                const auto validBrows = CollectCompatiblePoolRefs(
                    pool->eyebrows, activeTopology, smpLoaded, isChildSpec);
                if (const auto pick = PickDifferentFromPool(
                        validBrows, currentBrow, MixPartialSeed(seed.raw(), 0xB80B0003ull));
                    !pick.IsEmpty()) {
                    chosen.push_back(pick);
                }
            }
            if (!chosen.empty()) {
                ReplaceBucketRefs(ioSpec.headParts, HeadPartBucket::BrowPart, chosen);
            }
        }

        if (State::HasRerollPart(partMask, State::RerollPartBit::Beard) &&
            !isChildSpec && ioSpec.sex == Foundation::Sex::Male && pool && !pool->facialHairs.empty()) {
            const auto currentBeard = CollectBucketRefs(ioSpec.headParts, HeadPartBucket::Beard);
            const auto validBeards =
                CollectCompatiblePoolRefs(pool->facialHairs, activeTopology, smpLoaded, false);
            if (!validBeards.empty()) {
                std::vector<State::PluginFormRef> options;
                if (!currentBeard.empty()) {
                    options.push_back(State::PluginFormRef{});  // allow cycling to clean-shaven
                }
                for (const auto& ref : validBeards) {
                    if (std::ranges::find(currentBeard, ref) == currentBeard.end()) {
                        options.push_back(ref);
                    }
                }
                if (!options.empty()) {
                    const std::size_t pickIdx = static_cast<std::size_t>(
                        MixPartialSeed(seed.raw(), 0xBEA8D004ull) % options.size());
                    std::vector<State::PluginFormRef> repl;
                    if (!options[pickIdx].IsEmpty()) {
                        repl.push_back(options[pickIdx]);
                    }
                    ReplaceBucketRefs(ioSpec.headParts, HeadPartBucket::Beard, repl);
                }
            }
        }

        if (State::HasRerollPart(partMask, State::RerollPartBit::Scars) && !isChildSpec) {
            if (!settings.allowScars) {
                ReplaceBucketRefs(ioSpec.headParts, HeadPartBucket::Scars, {});
            } else if (pool && !pool->scars.empty()) {
                const auto currentScar = CollectBucketRefs(ioSpec.headParts, HeadPartBucket::Scars);
                const auto validScars =
                    CollectCompatiblePoolRefs(pool->scars, activeTopology, smpLoaded, false);
                if (!validScars.empty()) {
                    std::vector<State::PluginFormRef> options;
                    if (!currentScar.empty()) {
                        options.push_back(State::PluginFormRef{});  // allow cycling to unscarred
                    }
                    for (const auto& ref : validScars) {
                        if (std::ranges::find(currentScar, ref) == currentScar.end()) {
                            options.push_back(ref);
                        }
                    }
                    if (!options.empty()) {
                        const std::size_t pickIdx = static_cast<std::size_t>(
                            MixPartialSeed(seed.raw(), 0x5CA80005ull) % options.size());
                        std::vector<State::PluginFormRef> repl;
                        if (!options[pickIdx].IsEmpty()) {
                            repl.push_back(options[pickIdx]);
                        }
                        ReplaceBucketRefs(ioSpec.headParts, HeadPartBucket::Scars, repl);
                    }
                }
            }
        }

        if (State::HasRerollPart(partMask, State::RerollPartBit::Teeth) &&
            optionalCandidateSpec != nullptr) {
            const auto candMouth =
                CollectBucketRefs(optionalCandidateSpec->headParts, HeadPartBucket::Mouth);
            if (!candMouth.empty()) {
                ReplaceBucketRefs(ioSpec.headParts, HeadPartBucket::Mouth, candMouth);
            }
        }

        // 3. Chimera Cat Ears & Horns (with catalog variety excluding currently equipped accessory).
        const Core::ChimeraLineageKind lineage =
            InferSpecChimeraLineage(ioSpec, primaryGroup, secondaryGroup);

        if (State::HasRerollPart(partMask, State::RerollPartBit::CatEars)) {
            const auto currentCatEars =
                CollectBucketRefs(ioSpec.headParts, HeadPartBucket::CatEars);
            const bool isKhajiitChimera =
                !currentCatEars.empty() ||
                lineage == Core::ChimeraLineageKind::HumanoidKhajiit ||
                (lineage == Core::ChimeraLineageKind::KhajiitArgonian &&
                 primaryGroup == Core::RaceGroup::Argonian);
            if (!settings.khajiitTier2.enableHeadFeature) {
                ReplaceBucketRefs(ioSpec.headParts, HeadPartBucket::CatEars, {});
            } else if (isKhajiitChimera) {
                const Core::ChimeraLineageKind earLineage =
                    (lineage != Core::ChimeraLineageKind::None)
                        ? lineage
                        : Core::ChimeraLineageKind::HumanoidKhajiit;
                State::PluginFormRef chosenRef{};
                for (std::uint64_t attempt = 0u; attempt < 16u; ++attempt) {
                    const Foundation::Seed64 trySeed{
                        MixPartialSeed(seed.raw(), 0xCA7EA800ull + attempt)
                    };
                    if (auto* earPart =
                            catalog.PickEarHeadPart(earLineage, targetRace, ioSpec.sex, trySeed)) {
                        const auto ref = MakePluginFormRef(earPart);
                        if (!ref.IsEmpty()) {
                            chosenRef = ref;
                            if (std::ranges::find(currentCatEars, ref) == currentCatEars.end()) {
                                break;
                            }
                        }
                    }
                }
                if (!chosenRef.IsEmpty()) {
                    ReplaceBucketRefs(ioSpec.headParts, HeadPartBucket::CatEars, { chosenRef });
                }
            }
        }

        if (State::HasRerollPart(partMask, State::RerollPartBit::Horns)) {
            const auto currentHorns = CollectBucketRefs(ioSpec.headParts, HeadPartBucket::Horns);
            const bool isArgonianChimera =
                !currentHorns.empty() ||
                !ioSpec.skinAddonRefs.empty() ||
                lineage == Core::ChimeraLineageKind::HumanoidArgonian ||
                (lineage == Core::ChimeraLineageKind::KhajiitArgonian &&
                 primaryGroup == Core::RaceGroup::Khajiit);
            if (!settings.argonianTier2.enableHeadFeature) {
                ReplaceBucketRefs(ioSpec.headParts, HeadPartBucket::Horns, {});
                ioSpec.skinAddonRefs.clear();
                ioSpec.hornColor.reset();
            } else if (isArgonianChimera) {
                const Core::ChimeraLineageKind hornLineage =
                    (lineage != Core::ChimeraLineageKind::None)
                        ? lineage
                        : Core::ChimeraLineageKind::HumanoidArgonian;
                struct HornChoice {
                    bool isAddon{ false };
                    State::PluginFormRef ref{};
                };
                std::vector<HornChoice> allChoices;
                for (auto* hp : catalog.GetValidHornHeadParts(hornLineage, targetRace, ioSpec.sex)) {
                    if (const auto ref = MakePluginFormRef(hp); !ref.IsEmpty()) {
                        allChoices.push_back(HornChoice{ false, ref });
                    }
                }
                for (auto* arma : catalog.GetValidSkinHornAddons(hornLineage, targetRace, ioSpec.sex)) {
                    if (const auto ref = MakePluginFormRef(arma); !ref.IsEmpty()) {
                        allChoices.push_back(HornChoice{ true, ref });
                    }
                }
                if (!allChoices.empty()) {
                    std::vector<HornChoice> diff;
                    for (const auto& c : allChoices) {
                        const bool isCurrent = c.isAddon
                            ? (std::ranges::find(ioSpec.skinAddonRefs, c.ref) != ioSpec.skinAddonRefs.end())
                            : (std::ranges::find(currentHorns, c.ref) != currentHorns.end());
                        if (!isCurrent) {
                            diff.push_back(c);
                        }
                    }
                    const auto& active = !diff.empty() ? diff : allChoices;
                    const std::size_t idx = static_cast<std::size_t>(
                        MixPartialSeed(seed.raw(), 0x40A40006ull) % active.size());
                    const auto& pick = active[idx];
                    if (pick.isAddon) {
                        ReplaceBucketRefs(ioSpec.headParts, HeadPartBucket::Horns, {});
                        ioSpec.skinAddonRefs = { pick.ref };
                    } else {
                        ioSpec.skinAddonRefs.clear();
                        ReplaceBucketRefs(ioSpec.headParts, HeadPartBucket::Horns, { pick.ref });
                    }
                    if (optionalCandidateSpec && optionalCandidateSpec->hornColor.has_value()) {
                        ioSpec.hornColor = optionalCandidateSpec->hornColor;
                    }
                }
            }
        }

        // 4. Adult humanoid female makeup re-synthesis (harmonized to ioSpec's active skin & hair).
        std::string makeupSummaryNote;
        if (State::RerollMaskHasMakeup(partMask)) {
            const State::RerollPartMask makeupMask = partMask & State::kRerollMaskMakeup;
            if (!isChildSpec && !isBeastRace && ioSpec.sex == Foundation::Sex::Female) {
                const Core::FemaleMakeupConfig makeupCfg{
                    .masterIntensity = settings.makeup.intensity,
                    .lipScale = settings.makeup.lipOpacityScale,
                    .eyelinerScale = settings.makeup.eyelinerOpacityScale,
                    .blushScale = settings.makeup.blushOpacityScale,
                    .eyeshadowScale = settings.makeup.eyeshadowOpacityScale
                };
                const auto oldSnap = ExtractMakeupSnapshot(ioSpec.tintLayers, makeupMask);
                if (makeupCfg.masterIntensity <= 1e-4f) {
                    ApplyMakeupPlanMasked(
                        ioSpec.tintLayers, faceRelated, Core::FemaleMakeupPlan{}, makeupMask);
                    makeupSummaryNote = "makeup=off";
                } else {
                    const bool wantNonZeroBlush =
                        makeupMask == State::ToRerollMask(State::RerollPartBit::Blush) &&
                        makeupCfg.blushScale > 1e-4f;
                    const bool wantNonZeroShadow =
                        makeupMask == State::ToRerollMask(State::RerollPartBit::Eyeshadow) &&
                        makeupCfg.eyeshadowScale > 1e-4f;
                    const bool prevHadShadow = std::ranges::any_of(oldSnap, [](const auto& l) {
                        return l.semanticType == State::TintSemanticType::EyeSocketUpper &&
                               l.interpolationValue > 0u;
                    });
                    const bool prevHadBlush = std::ranges::any_of(oldSnap, [](const auto& l) {
                        return l.semanticType == State::TintSemanticType::CheekColor &&
                               l.interpolationValue > 0u;
                    });
                    const auto prevLayerOf = [&](State::TintSemanticType st) -> const State::TintLayerSpec* {
                        for (const auto& l : oldSnap) {
                            if (l.semanticType == st) {
                                return &l;
                            }
                        }
                        return nullptr;
                    };
                    const auto* prevLip = prevLayerOf(State::TintSemanticType::LipColor);
                    const auto* prevShadow = prevLayerOf(State::TintSemanticType::EyeSocketUpper);

                    Core::FemaleMakeupPlan bestPlan{};
                    bool foundBest = false;
                    for (std::uint64_t attempt = 0u; attempt < 16u; ++attempt) {
                        const Foundation::Seed64 trySeed{
                            MixPartialSeed(seed.raw(), 0x4A3E0B00ull + attempt)
                        };
                        const auto plan = Core::SynthesizeFemaleMakeup(
                            ioSpec.skinColor, ioSpec.hairColor, ioSpec.ageBracket, makeupCfg, trySeed);
                        if (wantNonZeroBlush && plan.blush.alpha == 0u) {
                            continue;
                        }
                        if (wantNonZeroShadow && plan.eyeshadow.alpha == 0u) {
                            continue;
                        }
                        std::vector<State::TintLayerSpec> probe = ioSpec.tintLayers;
                        ApplyMakeupPlanMasked(probe, faceRelated, plan, makeupMask);
                        bestPlan = plan;
                        foundBest = true;
                        if (ExtractMakeupSnapshot(probe, makeupMask) == oldSnap) {
                            continue;
                        }
                        // On full makeup reroll, prefer a visibly distinct look (different shadow/blush
                        // presence or noticeable lip/shadow color or opacity shift).
                        if (makeupMask == State::kRerollMaskMakeup && attempt < 10u) {
                            const bool nowShadow = (plan.eyeshadow.alpha > 0u);
                            const bool nowBlush = (plan.blush.alpha > 0u);
                            const bool lipShifted = !prevLip ||
                                ColorDistanceSq(prevLip->color, plan.lip.color) >= 500u ||
                                std::abs(static_cast<int>(prevLip->interpolationValue) -
                                         static_cast<int>(plan.lip.alpha)) >= 8;
                            const bool shadowShifted = (nowShadow != prevHadShadow) ||
                                (nowShadow && prevShadow &&
                                 (ColorDistanceSq(prevShadow->color, plan.eyeshadow.color) >= 450u ||
                                  std::abs(static_cast<int>(prevShadow->interpolationValue) -
                                           static_cast<int>(plan.eyeshadow.alpha)) >= 8));
                            if (nowBlush == prevHadBlush && !lipShifted && !shadowShifted) {
                                continue;
                            }
                        }
                        break;
                    }
                    if (!foundBest) {
                        bestPlan = Core::SynthesizeFemaleMakeup(
                            ioSpec.skinColor, ioSpec.hairColor, ioSpec.ageBracket, makeupCfg, seed);
                    }
                    ApplyMakeupPlanMasked(ioSpec.tintLayers, faceRelated, bestPlan, makeupMask);
                    makeupSummaryNote = std::format(
                        "tier={}, lip={}, liner={}, blush={}, shadow={}",
                        MakeupTierLabel(bestPlan.tier),
                        bestPlan.lip.alpha,
                        bestPlan.eyeliner.alpha,
                        bestPlan.blush.alpha,
                        bestPlan.eyeshadow.alpha);
                    MORWHA_LOG_INFO(
                        "PartialRerollApplier: Rerolled makeup for '{}' ({})",
                        ioSpec.slotKey,
                        makeupSummaryNote);
                }
            }
        }

        // 5. Complexion & Voice (direct age-aware re-selection excluding current when possible).
        if (State::HasRerollPart(partMask, State::RerollPartBit::Complexion)) {
            for (std::uint64_t attempt = 0u; attempt < 8u; ++attempt) {
                const Foundation::Seed64 trySeed{
                    MixPartialSeed(seed.raw(), 0xC0B91E00ull + attempt)
                };
                if (auto* texSet = ResolveComplexionForAgeAndRace(
                        targetRace, faceRelated, ioSpec.sex, ioSpec.ageBracket, trySeed)) {
                    const auto ref = MakePluginFormRef(texSet);
                    if (!ref.IsEmpty()) {
                        const bool changedTex = (ref != ioSpec.faceTextureSetRef);
                        ioSpec.faceTextureSetRef = ref;
                        if (changedTex) {
                            break;
                        }
                    }
                }
            }
        }

        if (State::HasRerollPart(partMask, State::RerollPartBit::Voice)) {
            for (std::uint64_t attempt = 0u; attempt < 8u; ++attempt) {
                const Foundation::Seed64 trySeed{
                    MixPartialSeed(seed.raw(), 0x701CE000ull + attempt)
                };
                if (auto* voice = ResolveVoiceTypeForAgeAndRace(
                        targetRace, ioSpec.sex, ioSpec.ageBracket, trySeed)) {
                    const auto ref = MakePluginFormRef(voice);
                    if (!ref.IsEmpty()) {
                        const bool changedVoice = (ref != ioSpec.voiceTypeRef);
                        ioSpec.voiceTypeRef = ref;
                        if (changedVoice) {
                            break;
                        }
                    }
                }
            }
        }

        // 6. Man x Mer pointed-ear cross-race morph seed reroll (preferring noticeable length delta).
        if (State::HasRerollPart(partMask, State::RerollPartBit::EarMorph) &&
            secondaryRace != nullptr && secondaryRace != targetRace) {
            const Foundation::Seed64 oldEarSeed = ioSpec.earMorphSeed.value_or(ioSpec.seed);
            const auto oldDeltas = TriProjectorCache::GetSingleton().ComputeSpecCrossRaceEarDeltas(
                targetRace, secondaryRace, ioSpec.sex, activeTopology, oldEarSeed);
            if (!oldDeltas.empty()) {
                const float oldPeak = ComputePeakAbsDelta(oldDeltas);
                Foundation::Seed64 bestSeed = seed;
                float bestDiff = -1.0f;
                for (std::uint64_t attempt = 0u; attempt < 8u; ++attempt) {
                    const Foundation::Seed64 trySeed{
                        MixPartialSeed(seed.raw(), 0xEA840890ull + attempt)
                    };
                    const auto candDeltas =
                        TriProjectorCache::GetSingleton().ComputeSpecCrossRaceEarDeltas(
                            targetRace, secondaryRace, ioSpec.sex, activeTopology, trySeed);
                    const float diff = std::fabs(ComputePeakAbsDelta(candDeltas) - oldPeak);
                    if (diff > bestDiff) {
                        bestDiff = diff;
                        bestSeed = trySeed;
                    }
                    if (oldPeak > 1e-4f && diff >= 0.12f * oldPeak) {
                        break;
                    }
                }
                ioSpec.earMorphSeed = bestSeed;
            }
        }

        // 7. Re-sanitize discrete presets & enforce orbital/oral Z-buffer clearance whenever
        //    any facial geometry cluster was spliced onto ioSpec.
        if (State::RerollMaskHasFaceShape(partMask)) {
            const bool allowSharedTri = IsAllRaceMorphsUnlocked(faceRelated);
            SanitizeFaceMorphPartsForRace(
                ioSpec.faceMorphs,
                targetRace,
                ioSpec.sex,
                faceRelated,
                secondaryRace,
                allowSharedTri);
            const auto allowedEyes = CollectAllowedMorphPresets(
                targetRace,
                ioSpec.sex,
                faceRelated,
                static_cast<std::size_t>(Foundation::FacePartSlot::Eyes),
                secondaryRace,
                allowSharedTri);
            const auto allowedMouth = CollectAllowedMorphPresets(
                targetRace,
                ioSpec.sex,
                faceRelated,
                static_cast<std::size_t>(Foundation::FacePartSlot::Mouth),
                isChildSpec ? nullptr : secondaryRace,
                false);
            TriProjectorCache::GetSingleton().EnforceOrbitalClearanceForTarget(
                targetRace,
                ioSpec.sex,
                activeTopology,
                ioSpec.faceMorphs,
                allowedEyes,
                allowedMouth,
                isChildSpec);
        }

        result.ok = true;
        result.changed = !(ioSpec == originalSpec);
        if (!result.changed) {
            result.note = "requested part(s) not applicable or only 1 valid option available for this NPC";
        } else if (!makeupSummaryNote.empty()) {
            result.note = std::move(makeupSummaryNote);
        }
        return result;
    }

}  // namespace MORWHA::Engine
