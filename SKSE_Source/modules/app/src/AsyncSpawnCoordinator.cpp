#include "morwha/app/SynthesisCoordinator.h"

#include "morwha/app/MortalOverridesApplier.h"
#include "morwha/core/MorwhaCore.h"
#include "morwha/engine/AgeProfileResolver.h"
#include "morwha/engine/BackgroundPrewarmService.h"
#include "morwha/engine/ChildRaceCatalog.h"
#include "morwha/engine/ChimeraEngineSupport.h"
#include "morwha/engine/DpfClient.h"
#include "morwha/engine/EngineLogging.h"
#include "morwha/engine/FormRefResolver.h"
#include "morwha/engine/GeneticSpecBuilder.h"
#include "morwha/engine/HeadPartPoolIndexer.h"
#include "morwha/engine/SkseSerializationCallbacks.h"
#include "morwha/engine/TesNpcHydrator.h"
#include "morwha/engine/TriProjectorCache.h"
#include "morwha/state/MortalRequestJson.h"
#include "morwha/state/SessionEpoch.h"

#include <RE/A/Actor.h>
#include <RE/B/BGSHeadPart.h>
#include <RE/B/BGSOutfit.h>
#include <RE/B/BGSPerk.h>
#include <RE/B/BGSTextureSet.h>
#include <RE/B/BGSVoiceType.h>
#include <RE/C/Console.h>
#include <RE/S/SpellItem.h>
#include <RE/T/TESClass.h>
#include <RE/T/TESCombatStyle.h>
#include <RE/T/TESDataHandler.h>
#include <RE/T/TESFaction.h>
#include <RE/T/TESForm.h>
#include <RE/T/TESNPC.h>
#include <RE/T/TESRace.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <unordered_set>
#include <utility>
#include <vector>

namespace MORWHA::App {

    namespace {

        constexpr std::uint32_t kNordRaceFormId = 0x013746u;

        struct FrozenFormRef {
            RE::FormID formId{ 0u };
            bool isActor{ false };
            RE::ActorHandle actorHandle{};

            static FrozenFormRef Capture(RE::TESForm* form) noexcept {
                FrozenFormRef out{};
                if (!form || form->IsDeleted()) {
                    return out;
                }
                out.formId = form->GetFormID();
                if (auto* actor = form->As<RE::Actor>()) {
                    out.isActor = true;
                    out.actorHandle = actor->GetHandle();
                }
                return out;
            }

            [[nodiscard]] bool IsNull() const noexcept { return formId == 0u; }

            [[nodiscard]] RE::TESForm* ResolveForm() const noexcept {
                if (formId == 0u) {
                    return nullptr;
                }
                if (isActor) {
                    if (auto refPtr = actorHandle.get(); refPtr && !refPtr->IsDeleted()) {
                        return refPtr.get();
                    }
                    if (auto* actor = RE::TESForm::LookupByID<RE::Actor>(formId);
                        actor && !actor->IsDeleted()) {
                        return actor;
                    }
                    return nullptr;
                }
                auto* form = RE::TESForm::LookupByID(formId);
                return (form && !form->IsDeleted()) ? form : nullptr;
            }

            [[nodiscard]] RE::Actor* ResolveActor() const noexcept {
                auto* form = ResolveForm();
                return form ? form->As<RE::Actor>() : nullptr;
            }
        };

        template <typename FormT>
        struct FrozenFormPatch {
            bool specified{ false };
            RE::FormID formId{ 0u };

            static FrozenFormPatch Capture(const MortalFormPatch<FormT>& patch) noexcept {
                FrozenFormPatch out{};
                out.specified = patch.specified;
                out.formId = (patch.specified && patch.form && !patch.form->IsDeleted())
                                 ? patch.form->GetFormID()
                                 : 0u;
                return out;
            }

            void Restore(MortalFormPatch<FormT>& outPatch) const noexcept {
                if (!specified) {
                    return;
                }
                if (formId == 0u) {
                    outPatch.Set(nullptr);
                    return;
                }
                if (auto* form = RE::TESForm::LookupByID<FormT>(formId);
                    form && !form->IsDeleted()) {
                    outPatch.Set(form);
                }
            }
        };

        struct FrozenArchetypeOverrides {
            FrozenFormPatch<RE::BGSVoiceType> voiceType{};
            FrozenFormPatch<RE::TESClass> npcClass{};
            FrozenFormPatch<RE::TESCombatStyle> combatStyle{};
            FrozenFormPatch<RE::BGSOutfit> defaultOutfit{};
            FrozenFormPatch<RE::BGSOutfit> sleepOutfit{};
            FrozenFormPatch<RE::TESFaction> crimeFaction{};
            FrozenFormPatch<RE::BGSTextureSet> faceTextureSet{};

            static FrozenArchetypeOverrides Capture(const MortalArchetypeOverrides& src) noexcept {
                FrozenArchetypeOverrides out{};
                out.voiceType = FrozenFormPatch<RE::BGSVoiceType>::Capture(src.voiceType);
                out.npcClass = FrozenFormPatch<RE::TESClass>::Capture(src.npcClass);
                out.combatStyle = FrozenFormPatch<RE::TESCombatStyle>::Capture(src.combatStyle);
                out.defaultOutfit = FrozenFormPatch<RE::BGSOutfit>::Capture(src.defaultOutfit);
                out.sleepOutfit = FrozenFormPatch<RE::BGSOutfit>::Capture(src.sleepOutfit);
                out.crimeFaction = FrozenFormPatch<RE::TESFaction>::Capture(src.crimeFaction);
                out.faceTextureSet = FrozenFormPatch<RE::BGSTextureSet>::Capture(src.faceTextureSet);
                return out;
            }

            [[nodiscard]] MortalArchetypeOverrides Restore() const noexcept {
                MortalArchetypeOverrides out{};
                voiceType.Restore(out.voiceType);
                npcClass.Restore(out.npcClass);
                combatStyle.Restore(out.combatStyle);
                defaultOutfit.Restore(out.defaultOutfit);
                sleepOutfit.Restore(out.sleepOutfit);
                crimeFaction.Restore(out.crimeFaction);
                faceTextureSet.Restore(out.faceTextureSet);
                return out;
            }
        };

        struct FrozenStatsOverrides {
            std::optional<std::uint16_t> level{};
            std::optional<std::uint16_t> calcLevelMin{};
            std::optional<std::uint16_t> calcLevelMax{};
            std::optional<bool> autoCalcStats{};
            std::optional<bool> pcLevelMult{};
            std::optional<std::uint16_t> health{};
            std::optional<std::uint16_t> magicka{};
            std::optional<std::uint16_t> stamina{};
            std::array<std::optional<std::uint8_t>, State::kNpcSkillCount> skills{};
            bool replacePerks{ false };
            std::vector<RE::FormID> perkIds{};
            bool replaceSpells{ false };
            std::vector<RE::FormID> spellIds{};
            bool replaceFactions{ false };
            std::vector<std::pair<RE::FormID, std::int8_t>> factions{};

            static FrozenStatsOverrides Capture(const MortalStatsOverrides& src) {
                FrozenStatsOverrides out{};
                out.level = src.level;
                out.calcLevelMin = src.calcLevelMin;
                out.calcLevelMax = src.calcLevelMax;
                out.autoCalcStats = src.autoCalcStats;
                out.pcLevelMult = src.pcLevelMult;
                out.health = src.health;
                out.magicka = src.magicka;
                out.stamina = src.stamina;
                out.skills = src.skills;
                out.replacePerks = src.replacePerks;
                for (auto* pk : src.perks) {
                    if (pk && !pk->IsDeleted()) {
                        out.perkIds.push_back(pk->GetFormID());
                    }
                }
                out.replaceSpells = src.replaceSpells;
                for (auto* sp : src.spells) {
                    if (sp && !sp->IsDeleted()) {
                        out.spellIds.push_back(sp->GetFormID());
                    }
                }
                out.replaceFactions = src.replaceFactions;
                for (const auto& f : src.factions) {
                    if (f.faction && !f.faction->IsDeleted()) {
                        out.factions.emplace_back(f.faction->GetFormID(), f.rank);
                    }
                }
                return out;
            }

            [[nodiscard]] MortalStatsOverrides Restore() const {
                MortalStatsOverrides out{};
                out.level = level;
                out.calcLevelMin = calcLevelMin;
                out.calcLevelMax = calcLevelMax;
                out.autoCalcStats = autoCalcStats;
                out.pcLevelMult = pcLevelMult;
                out.health = health;
                out.magicka = magicka;
                out.stamina = stamina;
                out.skills = skills;
                out.replacePerks = replacePerks;
                for (const RE::FormID id : perkIds) {
                    if (auto* pk = RE::TESForm::LookupByID<RE::BGSPerk>(id); pk && !pk->IsDeleted()) {
                        out.perks.push_back(pk);
                    }
                }
                out.replaceSpells = replaceSpells;
                for (const RE::FormID id : spellIds) {
                    if (auto* sp = RE::TESForm::LookupByID<RE::SpellItem>(id); sp && !sp->IsDeleted()) {
                        out.spells.push_back(sp);
                    }
                }
                out.replaceFactions = replaceFactions;
                for (const auto& [id, rank] : factions) {
                    if (auto* fac = RE::TESForm::LookupByID<RE::TESFaction>(id); fac && !fac->IsDeleted()) {
                        out.factions.push_back(MortalFactionRankInput{ .faction = fac, .rank = rank });
                    }
                }
                return out;
            }
        };

        struct LightDonorInfo {
            RE::Actor* optionalActor{ nullptr };
            RE::TESNPC* baseNpc{ nullptr };
            RE::TESNPC* rootFaceNpc{ nullptr };
            RE::TESRace* race{ nullptr };
            RE::TESRace* unwrappedRace{ nullptr };
            RE::BGSHeadPart* eyePart{ nullptr };
            Foundation::Sex sex{ Foundation::Sex::Female };
            Core::RaceGroup raceGroup{ Core::RaceGroup::Humanoid };
            Foundation::FormRawId raceId{};
            bool isPlayer{ false };
            bool valid{ false };
        };

        [[nodiscard]] LightDonorInfo InspectDonorLightweight(RE::TESForm* donorForm) noexcept {
            LightDonorInfo out{};
            if (!donorForm || donorForm->IsDeleted()) {
                return out;
            }
            out.optionalActor = donorForm->As<RE::Actor>();
            out.baseNpc = out.optionalActor ? out.optionalActor->GetActorBase() : donorForm->As<RE::TESNPC>();
            if (!out.baseNpc) {
                return out;
            }
            out.race = out.optionalActor ? out.optionalActor->GetRace() : out.baseNpc->GetRace();
            if (!out.race) {
                out.race = out.baseNpc->GetRace();
            }
            if (!out.race || Engine::IsEffectiveChildRace(out.race)) {
                return out;
            }
            out.rootFaceNpc = Engine::ResolveRootFaceNpcSafe(out.baseNpc);
            if (!out.rootFaceNpc) {
                out.rootFaceNpc = out.baseNpc;
            }
            out.isPlayer = (out.optionalActor != nullptr) && out.optionalActor->IsPlayerRef();
            const RE::SEX reSex = out.isPlayer ? out.baseNpc->GetSex() : out.rootFaceNpc->GetSex();
            out.sex = (reSex == RE::SEX::kFemale) ? Foundation::Sex::Female : Foundation::Sex::Male;

            out.unwrappedRace = Engine::UnwrapToPlayableSynthesisRace(out.race, out.sex);
            if (!out.unwrappedRace) {
                out.unwrappedRace = Engine::UnwrapToPlayableSynthesisRace(out.rootFaceNpc->GetRace(), out.sex);
            }
            out.raceGroup = Engine::ResolveRaceGroup(out.race);
            if (out.raceGroup == Core::RaceGroup::Other && out.unwrappedRace != nullptr) {
                out.raceGroup = Engine::ResolveRaceGroup(out.unwrappedRace);
            }
            const RE::TESRace* bioRace = out.unwrappedRace ? out.unwrappedRace : out.race;
            if (bioRace) {
                out.raceId = Foundation::FormRawId{ bioRace->GetFormID() };
            }
            out.eyePart = out.rootFaceNpc->GetCurrentHeadPartByType(RE::BGSHeadPart::HeadPartType::kEyes);
            if (!out.eyePart) {
                out.eyePart = out.rootFaceNpc->GetHeadPartByType(RE::BGSHeadPart::HeadPartType::kEyes);
            }
            if (!out.eyePart && out.baseNpc != out.rootFaceNpc) {
                out.eyePart = out.baseNpc->GetCurrentHeadPartByType(RE::BGSHeadPart::HeadPartType::kEyes);
            }
            out.valid = true;
            return out;
        }

        [[nodiscard]] RE::TESRace* ResolveAdultTargetRaceLight(
            RE::TESRace* requested,
            Foundation::Sex sex) noexcept {
            if (auto* unwrapped = Engine::UnwrapToPlayableSynthesisRace(requested, sex)) {
                return unwrapped;
            }
            if (auto* dataHandler = RE::TESDataHandler::GetSingleton()) {
                if (auto* nord = dataHandler->LookupForm<RE::TESRace>(kNordRaceFormId, "Skyrim.esm")) {
                    return Engine::UnwrapToPlayableSynthesisRace(nord, sex);
                }
            }
            return nullptr;
        }

        [[nodiscard]] RE::TESRace* PredictTwoDonorAdultRaceLight(
            RE::TESRace* requestedRace,
            const LightDonorInfo& donorA,
            const LightDonorInfo& donorB,
            Foundation::Sex targetSex,
            Foundation::Seed64 seed,
            const Engine::SynthesisSettings& settings) noexcept {
            if (requestedRace) {
                if (auto* unwrapped = Engine::UnwrapToPlayableSynthesisRace(requestedRace, targetSex)) {
                    return unwrapped;
                }
            }
            Core::InheritedParentSlot chosenSlot = Core::ChooseOffspringRaceParent(seed);
            const auto chimeraPlan = Core::ResolveChimeraPlan(
                donorA.raceGroup,
                donorB.raceGroup,
                settings.beastChimeraTier,
                Engine::QueryActiveChimeraTierAvailability(settings, targetSex),
                seed);
            if (chimeraPlan.lineage != Core::ChimeraLineageKind::None) {
                chosenSlot = chimeraPlan.chosenRaceParent;
            }
            RE::TESRace* chosenRaw =
                (chosenSlot == Core::InheritedParentSlot::ParentA) ? donorA.race : donorB.race;
            RE::TESRace* outRace = Engine::UnwrapToPlayableSynthesisRace(chosenRaw, targetSex);
            if (!outRace) {
                RE::TESRace* altRaw =
                    (chosenSlot == Core::InheritedParentSlot::ParentA) ? donorB.race : donorA.race;
                outRace = Engine::UnwrapToPlayableSynthesisRace(altRaw, targetSex);
            }
            if (!outRace) {
                outRace = ResolveAdultTargetRaceLight(nullptr, targetSex);
            }
            return outRace;
        }

        void AppendColdEyePool(
            Engine::SpawnWarmupManifest& manifest,
            std::unordered_set<std::uint32_t>& seenEyeIds,
            RE::TESRace* race,
            Foundation::Sex sex,
            Foundation::TopologyPool topo) {
            if (!race) {
                return;
            }
            const auto* pool = Engine::HeadPartPoolIndexer::GetSingleton().GetPool(race, sex, topo);
            if (!pool) {
                return;
            }
            auto& projCache = Engine::TriProjectorCache::GetSingleton();
            for (const RE::BGSHeadPart* eyeHp : pool->eyes) {
                if (!eyeHp) {
                    continue;
                }
                const std::uint32_t id = eyeHp->GetFormID();
                if (id == 0u || !seenEyeIds.insert(id).second) {
                    continue;
                }
                if (!projCache.IsEyeHeadPartCached(id)) {
                    manifest.eyeParts.push_back(Engine::TriProjectorCache::SnapshotEyePartWarmDesc(eyeHp));
                }
            }
        }

        void AppendColdComplexions(
            Engine::SpawnWarmupManifest& manifest,
            std::unordered_set<std::string>& seenPaths,
            RE::TESRace* targetRace,
            Foundation::Sex targetSex) {
            for (auto& path : Engine::CollectColdComplexionTexturePaths(targetRace, targetSex)) {
                if (seenPaths.insert(path).second) {
                    manifest.complexionTexPaths.push_back(std::move(path));
                }
            }
        }

        void AppendColdDonorWarmJob(
            Engine::SpawnWarmupManifest& manifest,
            const LightDonorInfo& donor,
            RE::TESRace* unwrappedTarget,
            Foundation::Sex targetSex,
            Foundation::TopologyPool targetTopo,
            bool targetNeeds3d) {
            if (!donor.valid) {
                return;
            }
            auto& projCache = Engine::TriProjectorCache::GetSingleton();
            const auto& poolIndexer = Engine::HeadPartPoolIndexer::GetSingleton();

            Engine::DonorWarmJob job{};
            bool hasColdWork = false;

            if (!donor.isPlayer && donor.rootFaceNpc) {
                auto nifDesc = Engine::TriProjectorCache::SnapshotDonorNifWarmDesc(donor.rootFaceNpc);
                if (!nifDesc.faceGeomPath.empty()) {
                    const bool nifCached = projCache.IsNpcNifSceneCached(nifDesc.rootNpcFormId);
                    if (!nifCached) {
                        hasColdWork = true;
                    }
                    job.nifDesc = std::move(nifDesc);
                }
            }

            if (donor.eyePart) {
                const std::uint32_t eyeId = donor.eyePart->GetFormID();
                if (!projCache.IsEyeHeadPartCached(eyeId)) {
                    hasColdWork = true;
                }
                job.eyePartDesc = Engine::TriProjectorCache::SnapshotEyePartWarmDesc(donor.eyePart);
            }

            if (targetNeeds3d && donor.unwrappedRace && unwrappedTarget) {
                const auto prefTopo = poolIndexer.SelectPreferredTopology(donor.unwrappedRace, donor.sex);
                const auto altTopo =
                    (prefTopo == Foundation::TopologyPool::HighPolyHead)
                        ? Foundation::TopologyPool::Vanilla
                        : Foundation::TopologyPool::HighPolyHead;

                const bool prefBaselineCached = projCache.IsDonorBaselineCached(
                    unwrappedTarget->GetFormID(),
                    targetSex,
                    targetTopo,
                    donor.unwrappedRace->GetFormID(),
                    donor.sex,
                    prefTopo);
                if (!prefBaselineCached) {
                    hasColdWork = true;
                }
                auto prefDesc = Engine::TriProjectorCache::SnapshotRaceBasisWarmDesc(
                    donor.unwrappedRace, donor.sex, prefTopo, /*includeAnchorPool=*/false);
                if (prefDesc.IsValid()) {
                    job.donorPrefDesc = std::move(prefDesc);
                }

                const auto* altPool = poolIndexer.GetPool(donor.unwrappedRace, donor.sex, altTopo);
                const auto* prefPool = poolIndexer.GetPool(donor.unwrappedRace, donor.sex, prefTopo);
                if (altPool && altPool->primaryFace &&
                    (!prefPool || altPool->primaryFace != prefPool->primaryFace)) {
                    const bool altBaselineCached = projCache.IsDonorBaselineCached(
                        unwrappedTarget->GetFormID(),
                        targetSex,
                        targetTopo,
                        donor.unwrappedRace->GetFormID(),
                        donor.sex,
                        altTopo);
                    if (!altBaselineCached &&
                        (!job.nifDesc.has_value() || !projCache.IsNpcNifSceneCached(job.nifDesc->rootNpcFormId))) {
                        hasColdWork = true;
                    }
                    auto altDesc = Engine::TriProjectorCache::SnapshotRaceBasisWarmDesc(
                        donor.unwrappedRace, donor.sex, altTopo, /*includeAnchorPool=*/false);
                    if (altDesc.IsValid()) {
                        job.donorAltDesc = std::move(altDesc);
                    }
                }
            }

            if (hasColdWork) {
                manifest.donorJobs.push_back(std::move(job));
            }
        }

        void PopulateTargetAndDonorManifest(
            Engine::SpawnWarmupManifest& manifest,
            RE::TESRace* targetRace,
            Foundation::Sex targetSex,
            bool wantChild,
            const LightDonorInfo* donorA,
            const LightDonorInfo* donorB) {
            if (!targetRace) {
                return;
            }
            const auto& poolIndexer = Engine::HeadPartPoolIndexer::GetSingleton();
            auto& projCache = Engine::TriProjectorCache::GetSingleton();
            const bool effectiveJuvenile = wantChild || Engine::IsEffectiveChildRace(targetRace);
            RE::TESRace* unwrappedTarget =
                Engine::UnwrapToPlayableSynthesisRace(targetRace, targetSex, effectiveJuvenile);
            if (!unwrappedTarget) {
                unwrappedTarget = targetRace;
            }
            const auto targetTopo = poolIndexer.SelectPreferredTopology(unwrappedTarget, targetSex);
            const bool canRun3d =
                !Engine::IsEffectiveChildRace(unwrappedTarget) ||
                Engine::ChildRaceCatalog::GetSingleton().HasDynamicChargenTri(unwrappedTarget, targetSex);

            std::unordered_set<std::uint32_t> seenEyeIds;
            std::unordered_set<std::string> seenComplexions;
            AppendColdEyePool(manifest, seenEyeIds, targetRace, targetSex, targetTopo);
            AppendColdComplexions(manifest, seenComplexions, targetRace, targetSex);

            if (effectiveJuvenile && targetRace->morphRace &&
                !Engine::IsEffectiveChildRace(targetRace->morphRace)) {
                AppendColdEyePool(manifest, seenEyeIds, targetRace->morphRace, targetSex, targetTopo);
            }

            auto considerOtherParentRace = [&](const LightDonorInfo* donor) {
                if (!donor || !donor->valid || !donor->unwrappedRace) {
                    return;
                }
                if (donor->unwrappedRace != targetRace) {
                    AppendColdEyePool(manifest, seenEyeIds, donor->unwrappedRace, targetSex, targetTopo);
                }
                if (canRun3d && donor->unwrappedRace != unwrappedTarget) {
                    if (!projCache.IsCanonicalTriAssetCached(
                            donor->unwrappedRace->GetFormID(), targetSex, targetTopo)) {
                        auto canonDesc = Engine::TriProjectorCache::SnapshotRaceBasisWarmDesc(
                            donor->unwrappedRace, targetSex, targetTopo, /*includeAnchorPool=*/false);
                        if (canonDesc.IsValid()) {
                            manifest.canonicalRaceDescs.push_back(std::move(canonDesc));
                        }
                    }
                }
            };
            considerOtherParentRace(donorA);
            considerOtherParentRace(donorB);

            if (donorA) {
                AppendColdDonorWarmJob(
                    manifest, *donorA, unwrappedTarget, targetSex, targetTopo, canRun3d);
            }
            if (donorB) {
                AppendColdDonorWarmJob(
                    manifest, *donorB, unwrappedTarget, targetSex, targetTopo, canRun3d);
            }

            const bool targetContextCold =
                canRun3d &&
                !projCache.IsTargetContextCached(unwrappedTarget->GetFormID(), targetSex, targetTopo);
            if (targetContextCold || (canRun3d && !manifest.donorJobs.empty())) {
                auto targetDesc = Engine::TriProjectorCache::SnapshotRaceBasisWarmDesc(
                    unwrappedTarget, targetSex, targetTopo, /*includeAnchorPool=*/true);
                if (targetDesc.IsValid()) {
                    manifest.targetRaceDesc = std::move(targetDesc);
                }
            }
        }

        [[nodiscard]] RE::TESForm* ResolveStoredDonorFormLight(
            Foundation::FormRawId linkDonorId,
            const State::PluginFormRef& jsonDonorRef,
            std::string_view jsonSlotKey) noexcept {
            if (!linkDonorId.IsNull()) {
                if (auto* form = RE::TESForm::LookupByID(linkDonorId.raw());
                    form && !form->IsDeleted() && (form->As<RE::Actor>() || form->As<RE::TESNPC>())) {
                    return form;
                }
            }
            if (!jsonDonorRef.IsEmpty()) {
                if (auto* form = Engine::ResolvePluginForm(jsonDonorRef);
                    form && !form->IsDeleted() && (form->As<RE::Actor>() || form->As<RE::TESNPC>())) {
                    return form;
                }
            }
            if (!jsonSlotKey.empty()) {
                if (const auto donorLink = Serialization::FindActiveLinkBySlotKey(jsonSlotKey);
                    donorLink && !donorLink->actorRefId.IsNull()) {
                    if (auto* actor = RE::TESForm::LookupByID<RE::Actor>(donorLink->actorRefId.raw());
                        actor && !actor->IsDeleted()) {
                        return actor;
                    }
                }
            }
            return nullptr;
        }

    }  // namespace

    bool SynthesisCoordinator::SpawnMortalAsync(
        const MortalSpawnRequest& request,
        std::function<void(MortalSpawnOutcome)> onComplete) {
        if (!IsReady() ||
            !Engine::DpfClient::GetSingleton().IsDpfAvailable() ||
            registryCorrupt_.load(std::memory_order_acquire) ||
            !request.anchor ||
            request.anchor->IsDeleted()) {
            MORWHA_LOG_ERROR("SpawnMortalAsync: Preconditions failed (ready={}, dpf={}, anchor={})",
                             IsReady(),
                             Engine::DpfClient::GetSingleton().IsDpfAvailable(),
                             request.anchor != nullptr);
            return false;
        }
        if (request.donorMode == Foundation::DonorMode::OneDonorRelative) {
            if (!request.donorA || request.donorA->IsDeleted()) {
                MORWHA_LOG_ERROR("SpawnMortalAsync(OneDonor): donorA is null or deleted");
                return false;
            }
        } else if (request.donorMode == Foundation::DonorMode::TwoDonorOffspring) {
            if (!request.donorA || !request.donorB || request.donorA == request.donorB ||
                request.donorA->IsDeleted() || request.donorB->IsDeleted()) {
                MORWHA_LOG_ERROR("SpawnMortalAsync(TwoDonor): Requires two distinct valid parent forms");
                return false;
            }
        }

        const State::SessionEpoch epoch = State::GetSessionEpoch();
        const Foundation::Seed64 effectiveSeed = request.seed.IsNull() ? NextSeed() : request.seed;
        const auto settings = GetSettings();
        const bool wantChild = (request.ageBracket == Foundation::AgeBracket::Child);
        const Foundation::Sex targetSex = (request.sexInt < 0)
                                              ? Core::ChooseRandomSex(effectiveSeed)
                                              : ((request.sexInt == 0) ? Foundation::Sex::Male
                                                                       : Foundation::Sex::Female);

        // Build minimal cold warmup manifest on the main thread (< 0.3 ms, zero VFS I/O).
        Engine::SpawnWarmupManifest manifest{};
        LightDonorInfo donorAInfo{};
        LightDonorInfo donorBInfo{};
        RE::TESRace* predictedTargetRace = nullptr;

        if (request.donorMode == Foundation::DonorMode::ZeroDonorProcedural) {
            RE::TESRace* reqRace = request.raceOverride ? request.raceOverride : request.anchor->GetRace();
            if (wantChild) {
                predictedTargetRace = Engine::ChildRaceCatalog::GetSingleton().ResolveSingleChildRace(
                    reqRace, targetSex, effectiveSeed, nullptr);
                PopulateTargetAndDonorManifest(manifest, predictedTargetRace, targetSex, wantChild, nullptr, nullptr);
            } else {
                predictedTargetRace = ResolveAdultTargetRaceLight(reqRace, targetSex);
                const auto procPair = Engine::SelectProceduralDonorPairForRace(
                    predictedTargetRace, targetSex, effectiveSeed, nullptr);
                donorAInfo = InspectDonorLightweight(procPair.donorA);
                donorBInfo = InspectDonorLightweight(procPair.donorB);
                PopulateTargetAndDonorManifest(
                    manifest,
                    predictedTargetRace,
                    targetSex,
                    wantChild,
                    donorAInfo.valid ? &donorAInfo : nullptr,
                    donorBInfo.valid ? &donorBInfo : nullptr);
            }
        } else if (request.donorMode == Foundation::DonorMode::OneDonorRelative) {
            donorAInfo = InspectDonorLightweight(request.donorA);
            if (donorAInfo.valid) {
                RE::TESRace* reqRace = request.raceOverride ? request.raceOverride : donorAInfo.race;
                if (wantChild) {
                    predictedTargetRace = Engine::ChildRaceCatalog::GetSingleton().ResolveSingleChildRace(
                        reqRace, targetSex, effectiveSeed, nullptr);
                } else {
                    predictedTargetRace = request.raceOverride
                                              ? Engine::UnwrapToPlayableSynthesisRace(request.raceOverride, targetSex)
                                              : nullptr;
                    if (!predictedTargetRace) {
                        predictedTargetRace = Engine::UnwrapToPlayableSynthesisRace(donorAInfo.race, targetSex);
                    }
                    if (!predictedTargetRace) {
                        predictedTargetRace = ResolveAdultTargetRaceLight(nullptr, targetSex);
                    }
                }
                PopulateTargetAndDonorManifest(
                    manifest, predictedTargetRace, targetSex, wantChild, &donorAInfo, nullptr);
            }
        } else {
            donorAInfo = InspectDonorLightweight(request.donorA);
            donorBInfo = InspectDonorLightweight(request.donorB);
            if (donorAInfo.valid && donorBInfo.valid) {
                if (wantChild) {
                    const auto chimeraPlan = Core::ResolveChimeraPlan(
                        donorAInfo.raceGroup,
                        donorBInfo.raceGroup,
                        settings.beastChimeraTier,
                        Engine::QueryActiveChimeraTierAvailability(settings, targetSex, /*isJuvenileTarget=*/true),
                        effectiveSeed);
                    Core::InheritedParentSlot ignoredSlot{};
                    predictedTargetRace = Engine::ChildRaceCatalog::GetSingleton().ResolveTwoDonorChildRace(
                        donorAInfo.race,
                        donorBInfo.race,
                        request.raceOverride,
                        chimeraPlan.effectiveTier,
                        targetSex,
                        effectiveSeed,
                        ignoredSlot,
                        nullptr);
                } else {
                    predictedTargetRace = PredictTwoDonorAdultRaceLight(
                        request.raceOverride, donorAInfo, donorBInfo, targetSex, effectiveSeed, settings);
                }
                PopulateTargetAndDonorManifest(
                    manifest, predictedTargetRace, targetSex, wantChild, &donorAInfo, &donorBInfo);
            }
        }

        // Freeze all engine pointers into safe handles/FormIDs before crossing thread/frame boundary.
        struct FrozenSpawnState {
            State::SessionEpoch epoch{ 0u };
            FrozenFormRef anchor{};
            Foundation::DonorMode donorMode{ Foundation::DonorMode::ZeroDonorProcedural };
            FrozenFormRef donorA{};
            FrozenFormRef donorB{};
            RE::FormID raceOverrideId{ 0u };
            std::int32_t sexInt{ -1 };
            Foundation::AgeBracket ageBracket{ Foundation::AgeBracket::Auto };
            bool forcePersist{ true };
            Foundation::Seed64 seed{};
            std::string displayName{};
            std::string slotKeyPrefix{};
            FrozenArchetypeOverrides archetype{};
            MortalAiOverrides ai{};
            FrozenStatsOverrides stats{};
            bool hadColdWarmup{ false };
            std::chrono::steady_clock::time_point dispatchTime{};
            std::function<void(MortalSpawnOutcome)> onComplete{};
        };

        auto frozen = std::make_shared<FrozenSpawnState>();
        frozen->epoch = epoch;
        frozen->anchor = FrozenFormRef::Capture(request.anchor);
        frozen->donorMode = request.donorMode;
        frozen->donorA = FrozenFormRef::Capture(request.donorA);
        frozen->donorB = FrozenFormRef::Capture(request.donorB);
        frozen->raceOverrideId =
            (request.raceOverride && !request.raceOverride->IsDeleted())
                ? request.raceOverride->GetFormID()
                : 0u;
        frozen->sexInt = request.sexInt;
        frozen->ageBracket = request.ageBracket;
        frozen->forcePersist = request.forcePersist;
        frozen->seed = effectiveSeed;
        frozen->displayName = request.displayName;
        frozen->slotKeyPrefix = request.slotKeyPrefix;
        frozen->archetype = FrozenArchetypeOverrides::Capture(request.archetype);
        frozen->ai = request.ai;
        frozen->stats = FrozenStatsOverrides::Capture(request.stats);
        frozen->hadColdWarmup = !manifest.IsEmpty();
        frozen->dispatchTime = std::chrono::steady_clock::now();
        frozen->onComplete = std::move(onComplete);

        Engine::BackgroundPrewarmService::GetSingleton().EnqueueHighPriorityWarmup(
            std::move(manifest),
            [this, frozen = std::move(frozen)]() {
                if (!State::IsSessionEpochCurrent(frozen->epoch)) {
                    MORWHA_LOG_INFO("SpawnMortalAsync: Cancelled stale async spawn after session revert");
                    if (frozen->onComplete) {
                        frozen->onComplete(MortalSpawnOutcome{});
                    }
                    return;
                }

                MortalSpawnRequest rebuilt{};
                rebuilt.anchor = frozen->anchor.ResolveActor();
                rebuilt.donorMode = frozen->donorMode;
                rebuilt.donorA = frozen->donorA.ResolveForm();
                rebuilt.donorB = frozen->donorB.ResolveForm();
                rebuilt.raceOverride =
                    (frozen->raceOverrideId != 0u)
                        ? RE::TESForm::LookupByID<RE::TESRace>(frozen->raceOverrideId)
                        : nullptr;
                rebuilt.sexInt = frozen->sexInt;
                rebuilt.ageBracket = frozen->ageBracket;
                rebuilt.forcePersist = frozen->forcePersist;
                rebuilt.seed = frozen->seed;
                rebuilt.displayName = frozen->displayName;
                rebuilt.slotKeyPrefix = frozen->slotKeyPrefix;
                rebuilt.archetype = frozen->archetype.Restore();
                rebuilt.ai = frozen->ai;
                rebuilt.stats = frozen->stats.Restore();

                if (!rebuilt.anchor ||
                    (rebuilt.donorMode == Foundation::DonorMode::OneDonorRelative && !rebuilt.donorA) ||
                    (rebuilt.donorMode == Foundation::DonorMode::TwoDonorOffspring &&
                     (!rebuilt.donorA || !rebuilt.donorB || rebuilt.donorA == rebuilt.donorB))) {
                    MORWHA_LOG_WARN("SpawnMortalAsync: Anchor or donor vanished before Phase 3 spawn");
                    if (frozen->onComplete) {
                        frozen->onComplete(MortalSpawnOutcome{});
                    }
                    return;
                }

                auto outcome = SpawnMortal(rebuilt);
                if (frozen->hadColdWarmup && outcome.actor) {
                    const double wallMs = std::chrono::duration<double, std::milli>(
                                              std::chrono::steady_clock::now() - frozen->dispatchTime)
                                              .count();
                    MORWHA_LOG_INFO(
                        "SpawnMortalAsync: Finalized '{}' after off-thread warmup (wallTotal={:.1f}ms)",
                        outcome.slotKey,
                        wallMs);
                }
                if (frozen->onComplete) {
                    frozen->onComplete(std::move(outcome));
                }
            });
        return true;
    }

    bool SynthesisCoordinator::SpawnMortalJsonAsync(
        RE::Actor* anchor,
        std::string_view optionsJson,
        std::function<void(MortalSpawnOutcome)> onComplete) {
        State::JsonSpawnRequest parsed{};
        std::string err;
        if (!State::ParseJsonSpawnRequest(optionsJson, parsed, &err)) {
            MORWHA_LOG_ERROR("SpawnMortalJsonAsync: Invalid JSON options: {}", err);
            return false;
        }
        MortalSpawnRequest req{};
        if (!BuildMortalSpawnRequestFromJson(anchor, parsed, req, &err)) {
            MORWHA_LOG_ERROR("SpawnMortalJsonAsync: Failed resolving forms: {}", err);
            return false;
        }
        return SpawnMortalAsync(req, std::move(onComplete));
    }

    bool SynthesisCoordinator::GrowUpMortalAsync(
        const MortalGrowUpRequest& request,
        std::function<void(MortalSpawnOutcome)> onComplete) {
        if (!request.childForm || request.childForm->IsDeleted()) {
            MORWHA_LOG_ERROR("GrowUpMortalAsync: childForm is null or deleted");
            return false;
        }
        RE::Actor* childActor = request.childForm->As<RE::Actor>();
        RE::TESNPC* childBaseNpc =
            childActor ? childActor->GetActorBase() : request.childForm->As<RE::TESNPC>();
        if (!childBaseNpc) {
            MORWHA_LOG_ERROR(
                "GrowUpMortalAsync: childForm {:08X} must be an Actor or base TESNPC",
                request.childForm->GetFormID());
            return false;
        }
        RE::Actor* anchor = request.anchor
                                ? request.anchor
                                : (childActor ? childActor : RE::PlayerCharacter::GetSingleton());
        if (!IsReady() ||
            !Engine::DpfClient::GetSingleton().IsDpfAvailable() ||
            registryCorrupt_.load(std::memory_order_acquire) ||
            !anchor ||
            anchor->IsDeleted()) {
            MORWHA_LOG_ERROR("GrowUpMortalAsync: Preconditions failed");
            return false;
        }
        if (request.ageBracket == Foundation::AgeBracket::Child) {
            MORWHA_LOG_ERROR("GrowUpMortalAsync: Target ageBracket cannot be Child");
            if (auto* console = RE::ConsoleLog::GetSingleton()) {
                console->Print("MORWHA: GrowUp target age must be adult (young, mature, middle, or elder).");
            }
            return false;
        }
        if (request.parentA && request.parentB && request.parentA == request.parentB) {
            MORWHA_LOG_ERROR("GrowUpMortalAsync: parentA and parentB cannot be the same form");
            return false;
        }

        const State::SessionEpoch epoch = State::GetSessionEpoch();

        // Lightweight Phase 1 inspection to collect cold adult-target + parent assets.
        Engine::SpawnWarmupManifest manifest{};
        {
            std::optional<State::SpawnedMortalLink> linkOpt;
            std::string trackedSlotKey;
            if (childActor) {
                linkOpt = Serialization::FindActiveLinkByActor(
                    Foundation::FormRawId{ childActor->GetFormID() });
                if (linkOpt && !linkOpt->slotKey.empty()) {
                    trackedSlotKey = linkOpt->slotKey;
                }
            }
            std::optional<State::DynamicNpcSpec> existingSpecOpt;
            {
                std::lock_guard lock(registryMutex_);
                if (trackedSlotKey.empty()) {
                    if (const auto mapIt = hydratedNpcToSlotKey_.find(childBaseNpc->GetFormID());
                        mapIt != hydratedNpcToSlotKey_.end()) {
                        trackedSlotKey = mapIt->second;
                    }
                }
                if (!trackedSlotKey.empty()) {
                    const auto it = std::ranges::find_if(specs_, [&](const auto& existing) {
                        return existing.slotKey == trackedSlotKey;
                    });
                    if (it != specs_.end()) {
                        existingSpecOpt = *it;
                    }
                }
            }

            RE::TESNPC* rootChildNpc = Engine::ResolveRootFaceNpcSafe(childBaseNpc);
            if (!rootChildNpc) {
                rootChildNpc = childBaseNpc;
            }
            RE::TESRace* childRace = childActor ? childActor->GetRace() : childBaseNpc->GetRace();
            Foundation::Sex targetSex = (rootChildNpc->GetSex() == RE::SEX::kFemale)
                                            ? Foundation::Sex::Female
                                            : Foundation::Sex::Male;
            Foundation::Seed64 seedHint = !request.seed.IsNull() ? request.seed : Foundation::Seed64{ 1ull };
            RE::TESForm* pAForm = request.parentA;
            RE::TESForm* pBForm = request.parentB;
            if (!pAForm && pBForm) {
                std::swap(pAForm, pBForm);
            }

            if (existingSpecOpt.has_value()) {
                targetSex = existingSpecOpt->sex;
                if (request.seed.IsNull() && !existingSpecOpt->seed.IsNull()) {
                    seedHint = existingSpecOpt->seed;
                }
                if (auto* specRace = Engine::ResolvePluginForm<RE::TESRace>(existingSpecOpt->raceRef)) {
                    childRace = specRace;
                }
                if (!pAForm &&
                    (existingSpecOpt->donorMode == Foundation::DonorMode::OneDonorRelative ||
                     existingSpecOpt->donorMode == Foundation::DonorMode::TwoDonorOffspring)) {
                    pAForm = ResolveStoredDonorFormLight(
                        linkOpt ? linkOpt->donorARefId : Foundation::FormRawId{},
                        existingSpecOpt->donorARef,
                        existingSpecOpt->donorASlotKey);
                }
                if (!pBForm &&
                    existingSpecOpt->donorMode == Foundation::DonorMode::TwoDonorOffspring) {
                    pBForm = ResolveStoredDonorFormLight(
                        linkOpt ? linkOpt->donorBRefId : Foundation::FormRawId{},
                        existingSpecOpt->donorBRef,
                        existingSpecOpt->donorBSlotKey);
                }
            } else {
                // External child: warm child's eye part if uncached.
                auto* childEye = rootChildNpc->GetCurrentHeadPartByType(RE::BGSHeadPart::HeadPartType::kEyes);
                if (!childEye) {
                    childEye = rootChildNpc->GetHeadPartByType(RE::BGSHeadPart::HeadPartType::kEyes);
                }
                if (childEye && !Engine::TriProjectorCache::GetSingleton().IsEyeHeadPartCached(childEye->GetFormID())) {
                    manifest.eyeParts.push_back(Engine::TriProjectorCache::SnapshotEyePartWarmDesc(childEye));
                }
            }

            const LightDonorInfo donorAInfo = InspectDonorLightweight(pAForm);
            const LightDonorInfo donorBInfo = InspectDonorLightweight(pBForm);
            RE::TESRace* adultTargetRace = nullptr;
            if (request.raceOverride) {
                adultTargetRace = Engine::UnwrapToPlayableSynthesisRace(request.raceOverride, targetSex);
            }
            if (!adultTargetRace && childRace) {
                adultTargetRace = Engine::ChildRaceCatalog::GetSingleton().ResolveAdultRaceForChildRace(
                    childRace,
                    targetSex,
                    donorAInfo.valid ? donorAInfo.race : nullptr,
                    donorBInfo.valid ? donorBInfo.race : nullptr,
                    seedHint);
            }

            PopulateTargetAndDonorManifest(
                manifest,
                adultTargetRace,
                targetSex,
                /*wantChild=*/false,
                donorAInfo.valid ? &donorAInfo : nullptr,
                donorBInfo.valid ? &donorBInfo : nullptr);
        }

        struct FrozenGrowState {
            State::SessionEpoch epoch{ 0u };
            FrozenFormRef childForm{};
            FrozenFormRef anchor{};
            FrozenFormRef parentA{};
            FrozenFormRef parentB{};
            RE::FormID raceOverrideId{ 0u };
            Foundation::AgeBracket ageBracket{ Foundation::AgeBracket::YoungAdult };
            bool replaceChild{ false };
            bool forcePersist{ true };
            Foundation::Seed64 seed{};
            std::string displayName{};
            std::string slotKeyPrefix{};
            FrozenArchetypeOverrides archetype{};
            MortalAiOverrides ai{};
            FrozenStatsOverrides stats{};
            bool hadColdWarmup{ false };
            std::chrono::steady_clock::time_point dispatchTime{};
            std::function<void(MortalSpawnOutcome)> onComplete{};
        };

        auto frozen = std::make_shared<FrozenGrowState>();
        frozen->epoch = epoch;
        frozen->childForm = FrozenFormRef::Capture(request.childForm);
        frozen->anchor = FrozenFormRef::Capture(anchor);
        frozen->parentA = FrozenFormRef::Capture(request.parentA);
        frozen->parentB = FrozenFormRef::Capture(request.parentB);
        frozen->raceOverrideId =
            (request.raceOverride && !request.raceOverride->IsDeleted())
                ? request.raceOverride->GetFormID()
                : 0u;
        frozen->ageBracket = request.ageBracket;
        frozen->replaceChild = request.replaceChild;
        frozen->forcePersist = request.forcePersist;
        frozen->seed = request.seed;
        frozen->displayName = request.displayName;
        frozen->slotKeyPrefix = request.slotKeyPrefix;
        frozen->archetype = FrozenArchetypeOverrides::Capture(request.archetype);
        frozen->ai = request.ai;
        frozen->stats = FrozenStatsOverrides::Capture(request.stats);
        frozen->hadColdWarmup = !manifest.IsEmpty();
        frozen->dispatchTime = std::chrono::steady_clock::now();
        frozen->onComplete = std::move(onComplete);

        Engine::BackgroundPrewarmService::GetSingleton().EnqueueHighPriorityWarmup(
            std::move(manifest),
            [this, frozen = std::move(frozen)]() {
                if (!State::IsSessionEpochCurrent(frozen->epoch)) {
                    MORWHA_LOG_INFO("GrowUpMortalAsync: Cancelled stale async grow-up after session revert");
                    if (frozen->onComplete) {
                        frozen->onComplete(MortalSpawnOutcome{});
                    }
                    return;
                }

                MortalGrowUpRequest rebuilt{};
                rebuilt.childForm = frozen->childForm.ResolveForm();
                rebuilt.anchor = frozen->anchor.ResolveActor();
                rebuilt.parentA = frozen->parentA.ResolveForm();
                rebuilt.parentB = frozen->parentB.ResolveForm();
                rebuilt.raceOverride =
                    (frozen->raceOverrideId != 0u)
                        ? RE::TESForm::LookupByID<RE::TESRace>(frozen->raceOverrideId)
                        : nullptr;
                rebuilt.ageBracket = frozen->ageBracket;
                rebuilt.replaceChild = frozen->replaceChild;
                rebuilt.forcePersist = frozen->forcePersist;
                rebuilt.seed = frozen->seed;
                rebuilt.displayName = frozen->displayName;
                rebuilt.slotKeyPrefix = frozen->slotKeyPrefix;
                rebuilt.archetype = frozen->archetype.Restore();
                rebuilt.ai = frozen->ai;
                rebuilt.stats = frozen->stats.Restore();

                if (!rebuilt.childForm) {
                    MORWHA_LOG_WARN("GrowUpMortalAsync: childForm vanished before Phase 3 finalization");
                    if (frozen->onComplete) {
                        frozen->onComplete(MortalSpawnOutcome{});
                    }
                    return;
                }

                auto outcome = GrowUpMortal(rebuilt);
                if (frozen->hadColdWarmup && outcome.actor) {
                    const double wallMs = std::chrono::duration<double, std::milli>(
                                              std::chrono::steady_clock::now() - frozen->dispatchTime)
                                              .count();
                    MORWHA_LOG_INFO(
                        "GrowUpMortalAsync: Finalized '{}' after off-thread warmup (wallTotal={:.1f}ms)",
                        outcome.slotKey,
                        wallMs);
                }
                if (frozen->onComplete) {
                    frozen->onComplete(std::move(outcome));
                }
            });
        return true;
    }

    bool SynthesisCoordinator::GrowUpMortalJsonAsync(
        RE::Actor* childActor,
        RE::Actor* anchor,
        std::string_view optionsJson,
        std::function<void(MortalSpawnOutcome)> onComplete) {
        State::JsonGrowUpRequest parsed{};
        std::string err;
        if (!State::ParseJsonGrowUpRequest(optionsJson, parsed, &err)) {
            MORWHA_LOG_ERROR("GrowUpMortalJsonAsync: Invalid JSON options: {}", err);
            return false;
        }
        MortalGrowUpRequest req{};
        if (!BuildMortalGrowUpRequestFromJson(childActor, anchor, parsed, req, &err)) {
            MORWHA_LOG_ERROR("GrowUpMortalJsonAsync: Failed resolving forms: {}", err);
            return false;
        }
        return GrowUpMortalAsync(req, std::move(onComplete));
    }

}  // namespace MORWHA::App
