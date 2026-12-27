#include "morwha/engine/TesNpcHydrator.h"

#include "morwha/engine/AgeProfileResolver.h"
#include "morwha/engine/ChildRaceCatalog.h"
#include "morwha/engine/ChimeraAccessoryCatalog.h"
#include "morwha/engine/DpfClient.h"
#include "morwha/engine/EngineLogging.h"
#include "morwha/engine/FormRefResolver.h"
#include "morwha/engine/GeneticSpecBuilder.h"
#include "morwha/engine/HeadPartPoolIndexer.h"
#include "morwha/engine/HybridSkinService.h"
#include "morwha/engine/MortalHeritageKeywordService.h"
#include "morwha/engine/TriProjectorCache.h"
#include "morwha/engine/VfsAssetReader.h"

#include <RE/A/ActorEquipManager.h>
#include <RE/B/BGSOutfit.h>
#include <RE/B/BGSPerk.h>
#include <RE/E/ExtraCombatStyle.h>
#include <RE/S/SpellItem.h>
#include <RE/T/TESFaction.h>
#include <RE/T/TESObjectARMA.h>
#include <RE/T/TESObjectARMO.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace MORWHA::Engine {

    namespace {

        constexpr std::uint32_t kDefaultRaceFormId = 0x000019u;
        constexpr std::uint32_t kCitizenClassFormId = 0x01326Bu;
        constexpr std::uint32_t kChildClassFormId = 0x013279u;
        constexpr std::uint32_t kDefaultCombatStyleFormId = 0x00003Du;
        constexpr std::uint32_t kFarmClothesOutfitFormId = 0x01DC10u;
        constexpr std::uint32_t kChildOutfit01FormId = 0x06D92Eu;
        constexpr std::uint32_t kChildOutfit02FormId = 0x0958ACu;
        constexpr std::uint32_t kChildOutfit03FormId = 0x0958C1u;
        constexpr std::uint32_t kChildOutfit04HfFormId = 0x000C4Cu;
        constexpr std::uint32_t kChildOutfit05HfFormId = 0x000C4Du;
        constexpr std::uint32_t kActorTypeNpcKeywordFormId = 0x013794u;
        constexpr std::uint32_t kActorTypeCreatureKeywordFormId = 0x013795u;
        constexpr std::uint32_t kActorTypeUndeadKeywordFormId = 0x013796u;
        constexpr std::uint32_t kActorTypeDaedraKeywordFormId = 0x013797u;
        constexpr std::uint32_t kActorTypeAnimalKeywordFormId = 0x013798u;
        constexpr std::uint32_t kActorTypeDwarvenKeywordFormId = 0x01397Au;
        constexpr std::uint32_t kActorTypeDragonKeywordFormId = 0x035D59u;
        constexpr std::uint32_t kVampireKeywordFormId = 0x0A82BBu;
        constexpr std::uint32_t kActorTypeGhostKeywordFormId = 0x0D205Eu;
        constexpr std::uint32_t kMaleChildVoiceFormId = 0x013AE8u;
        constexpr std::uint32_t kFemaleChildVoiceFormId = 0x013AE9u;
        constexpr std::uint32_t kTngIgnoredKeywordLocalId = 0x000FF3u;
        constexpr std::uint32_t kTngExcludedKeywordLocalId = 0x000FF4u;

        [[nodiscard]] bool HasHumanoidRigOrNpcKeyword(const RE::TESRace* race) noexcept {
            if (!race) {
                return false;
            }
            if (race->HasKeywordID(kActorTypeNpcKeywordFormId)) {
                return true;
            }
            auto isCharacterAssetPath = [](const char* raw) noexcept {
                if (!raw || raw[0] == '\0') {
                    return false;
                }
                const std::string_view sv(raw);
                return HeadPartPoolIndexer::ContainsCaseInsensitive(sv, "actors\\character\\") ||
                       HeadPartPoolIndexer::ContainsCaseInsensitive(sv, "actors/character/");
            };
            for (std::size_t s = 0u; s < RE::SEXES::kTotal; ++s) {
                if (isCharacterAssetPath(race->skeletonModels[s].GetModel()) ||
                    isCharacterAssetPath(race->behaviorGraphs[s].GetModel())) {
                    return true;
                }
            }
            return false;
        }

        // Guards against DPF / engine template shallow-copying heap sub-structs (especially
        // TESNPC::faceData) across dynamic NPCs. Only pointers allocated by MORWHA for a given
        // FormID are reused or freed in-place; unowned pointers are detached without freeing.
        struct OwnedNpcSuballocations {
            RE::TESNPC::FaceData* faceData{ nullptr };
            RE::TESNPC::HeadRelatedData* headRelatedData{ nullptr };
            RE::BSTArray<RE::TESNPC::Layer*>* tintLayers{ nullptr };
        };

        std::mutex g_ownedNpcSuballocMutex;
        std::unordered_map<RE::FormID, OwnedNpcSuballocations> g_ownedNpcSuballocs;

        std::mutex g_runtimeTailFixSkinMutex;
        std::unordered_map<std::uint64_t, RE::FormID> g_runtimeTailFixSkinCache;
        std::unordered_map<const void*, RE::FormID> g_runtimeTailFixSkinSet;

        std::mutex g_runtimeChildSafeSkinMutex;
        std::unordered_map<std::uint64_t, RE::FormID> g_runtimeChildSafeSkinCache;
        std::unordered_map<const void*, RE::FormID> g_runtimeChildSafeSkinSet;

        [[nodiscard]] RE::TESFaction* LookupSosExcludeFaction(
            RE::TESDataHandler* dataHandler) noexcept {
            RE::TESFaction* fac = dataHandler
                ? dataHandler->LookupForm<RE::TESFaction>(0x00AFF8u, "Schlongs of Skyrim - Core.esm")
                : nullptr;
            if (!fac) {
                fac = RE::TESForm::LookupByEditorID<RE::TESFaction>("SOS_ExcludeFaction");
            }
            return (fac && !fac->IsDeleted()) ? fac : nullptr;
        }

        [[nodiscard]] bool StartsWithCaseInsensitive(
            std::string_view text,
            std::string_view prefix) noexcept {
            return text.size() >= prefix.size() &&
                   HeadPartPoolIndexer::EqualsCaseInsensitive(text.substr(0u, prefix.size()), prefix);
        }

        [[nodiscard]] bool IsRuntimeTailFixSkin(const RE::TESObjectARMO* skin) noexcept {
            if (!skin) {
                return false;
            }
            std::lock_guard lock(g_runtimeTailFixSkinMutex);
            const auto it = g_runtimeTailFixSkinSet.find(static_cast<const void*>(skin));
            if (it == g_runtimeTailFixSkinSet.end()) {
                return false;
            }
            return LookupLiveDynamicForm<RE::TESObjectARMO>(it->second) == skin;
        }

        [[nodiscard]] bool ArmaDirectlyListsRace(
            const RE::TESObjectARMA* arma,
            const RE::TESRace* race) noexcept {
            if (!arma || arma->IsDeleted() || !race) {
                return false;
            }
            if (arma->race == race) {
                return true;
            }
            for (const auto* additional : arma->additionalRaces) {
                if (additional == race) {
                    return true;
                }
            }
            return false;
        }

        // Some custom race plugins duplicate vanilla SkinNaked/SkinNakedBeast and leave an
        // indirect DefaultRace kTail ARMA (e.g. NakedTailArgonian) ahead of the race's own
        // direct-matching kTail ARMA. Without mutating third-party records, clone a cached
        // private skin for MORWHA NPCs with shadowed indirect kTail ARMAs stripped so the
        // race's explicit tail ARMA wins cleanly.
        [[nodiscard]] RE::TESObjectARMO* GetOrCreateRaceSkinWithPreferredDirectTail(
            RE::TESObjectARMO* baseSkin,
            RE::TESRace* resolvedRace) {
            if (!baseSkin || !resolvedRace || baseSkin->armorAddons.empty()) {
                return nullptr;
            }
            using Slot = RE::BGSBipedObjectForm::BipedObjectSlot;
            constexpr std::uint32_t kNpos = static_cast<std::uint32_t>(-1);
            std::uint32_t firstIndirectTailIdx = kNpos;
            std::uint32_t firstDirectTailIdx = kNpos;
            for (std::uint32_t i = 0u; i < baseSkin->armorAddons.size(); ++i) {
                const auto* a = baseSkin->armorAddons[i];
                if (!a || a->IsDeleted() || !a->HasPartOf(Slot::kTail)) {
                    continue;
                }
                if (ArmaDirectlyListsRace(a, resolvedRace)) {
                    if (firstDirectTailIdx == kNpos) {
                        firstDirectTailIdx = i;
                    }
                } else if (IsArmaValidForRaceSafe(a, resolvedRace)) {
                    if (firstIndirectTailIdx == kNpos) {
                        firstIndirectTailIdx = i;
                    }
                }
            }
            if (firstDirectTailIdx == kNpos ||
                firstIndirectTailIdx == kNpos ||
                firstDirectTailIdx < firstIndirectTailIdx) {
                return nullptr;
            }

            const std::uint64_t cacheKey =
                (static_cast<std::uint64_t>(baseSkin->GetFormID()) << 32u) |
                static_cast<std::uint64_t>(resolvedRace->GetFormID());
            {
                std::lock_guard lock(g_runtimeTailFixSkinMutex);
                if (const auto it = g_runtimeTailFixSkinCache.find(cacheKey);
                    it != g_runtimeTailFixSkinCache.end()) {
                    if (auto* live = LookupLiveDynamicForm<RE::TESObjectARMO>(it->second)) {
                        return live;
                    }
                    g_runtimeTailFixSkinCache.erase(it);
                }
            }

            auto* fixedSkin = RE::IFormFactory::Create<RE::TESObjectARMO>();
            if (!fixedSkin) {
                return nullptr;
            }

            const bool isChildSkin = IsEffectiveChildRace(resolvedRace);
            fixedSkin->formFlags =
                baseSkin->formFlags | RE::TESObjectARMO::RecordFlags::kNonPlayable;
            fixedSkin->race = baseSkin->race ? baseSkin->race : resolvedRace;
            fixedSkin->armorRating = baseSkin->armorRating;
            fixedSkin->bipedModelData = baseSkin->bipedModelData;
            fixedSkin->bipedModelData.armorType = RE::BIPED_MODEL::ArmorType::kClothing;
            if (isChildSkin) {
                fixedSkin->RemoveSlotFromMask(Slot::kModPelvisSecondary);
            }
            if (const auto baseKws = baseSkin->GetKeywords(); !baseKws.empty()) {
                std::vector<RE::BGSKeyword*> copiedKws;
                copiedKws.reserve(baseKws.size());
                for (auto* kw : baseKws) {
                    if (!kw) {
                        continue;
                    }
                    const char* kwEdid = kw->GetFormEditorID();
                    const std::string_view kwSv = kwEdid ? std::string_view(kwEdid) : std::string_view{};
                    if (kwSv == "TNG_CustomSkin" || kwSv == "TNG_PreSkin") {
                        continue;
                    }
                    if (isChildSkin &&
                        ((StartsWithCaseInsensitive(kwSv, "TNG_") &&
                          !HeadPartPoolIndexer::EqualsCaseInsensitive(kwSv, "TNG_Ignored") &&
                          !HeadPartPoolIndexer::EqualsCaseInsensitive(kwSv, "TNG_Excluded")) ||
                         StartsWithCaseInsensitive(kwSv, "SOS_"))) {
                        continue;
                    }
                    copiedKws.push_back(kw);
                }
                if (!copiedKws.empty()) {
                    (void)fixedSkin->AddKeywords(copiedKws);
                }
            }
            for (auto* a : baseSkin->armorAddons) {
                if (!a) {
                    continue;
                }
                if (a->HasPartOf(Slot::kTail) && !ArmaDirectlyListsRace(a, resolvedRace)) {
                    continue;
                }
                if (isChildSkin && a->HasPartOf(Slot::kModPelvisSecondary)) {
                    continue;
                }
                fixedSkin->armorAddons.push_back(a);
            }
            if (isChildSkin) {
                if (auto* tngIgnoredKw = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("TNG_Ignored");
                    tngIgnoredKw && !fixedSkin->HasKeyword(tngIgnoredKw)) {
                    fixedSkin->AddKeyword(tngIgnoredKw);
                }
                if (auto* tngExcludedKw = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("TNG_Excluded");
                    tngExcludedKw && !fixedSkin->HasKeyword(tngExcludedKw)) {
                    fixedSkin->AddKeyword(tngExcludedKw);
                }
            }

            const std::string edid = std::format(
                "MORWHA_SkinTailFix_{:08X}_{:08X}",
                baseSkin->GetFormID(),
                resolvedRace->GetFormID());
            fixedSkin->SetFormEditorID(edid.c_str());
            fixedSkin->InitItem();

            MORWHA_LOG_INFO(
                "HydrateTesNpc: Cloned runtime skin '{}' ({:08X}) from {:08X} for race {:08X} to prioritize direct kTail ARMA over shadowed armorParentRace kTail",
                edid,
                fixedSkin->GetFormID(),
                baseSkin->GetFormID(),
                resolvedRace->GetFormID());

            std::lock_guard lock(g_runtimeTailFixSkinMutex);
            g_runtimeTailFixSkinCache[cacheKey] = fixedSkin->GetFormID();
            g_runtimeTailFixSkinSet[static_cast<const void*>(fixedSkin)] = fixedSkin->GetFormID();
            return fixedSkin;
        }

        void SyncNpcChildSafetyGuards(
            RE::TESNPC* targetNpc,
            bool isChildNpc,
            RE::TESDataHandler* dataHandler) {
            if (!targetNpc) {
                return;
            }
            RE::BGSKeyword* tngIgnoredKw = dataHandler
                ? dataHandler->LookupForm<RE::BGSKeyword>(kTngIgnoredKeywordLocalId, "TheNewGentleman.esp")
                : nullptr;
            if (!tngIgnoredKw) {
                tngIgnoredKw = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("TNG_Ignored");
            }
            RE::BGSKeyword* tngExcludedKw = dataHandler
                ? dataHandler->LookupForm<RE::BGSKeyword>(kTngExcludedKeywordLocalId, "TheNewGentleman.esp")
                : nullptr;
            if (!tngExcludedKw) {
                tngExcludedKw = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("TNG_Excluded");
            }

            if (isChildNpc) {
                if (tngIgnoredKw && !targetNpc->HasKeyword(tngIgnoredKw)) {
                    targetNpc->AddKeyword(tngIgnoredKw);
                }
                if (tngExcludedKw && !targetNpc->HasKeyword(tngExcludedKw)) {
                    targetNpc->AddKeyword(tngExcludedKw);
                }
                for (const char* adultTngEdid : {
                         "TNG_Gentlewoman",
                         "TNG_SkinWithPenis",
                         "TNG_Processed",
                         "TNG_PreProcessed",
                         "TNG_Ready" }) {
                    if (auto* kw = RE::TESForm::LookupByEditorID<RE::BGSKeyword>(adultTngEdid);
                        kw && targetNpc->HasKeyword(kw)) {
                        targetNpc->RemoveKeyword(kw);
                    }
                }
            } else {
                if (tngIgnoredKw && targetNpc->HasKeyword(tngIgnoredKw)) {
                    targetNpc->RemoveKeyword(tngIgnoredKw);
                }
                if (tngExcludedKw && targetNpc->HasKeyword(tngExcludedKw)) {
                    targetNpc->RemoveKeyword(tngExcludedKw);
                }
            }
        }

        [[nodiscard]] std::string ClassifyChildRaceStemForHydrator(const RE::TESRace* race) {
            if (!race || !IsEffectiveChildRace(race)) {
                return {};
            }
            const std::string_view ownEdid = race->GetFormEditorID() ? race->GetFormEditorID() : "";
            const std::uint32_t ownSkyrimId =
                (race->GetFile(0) &&
                 HeadPartPoolIndexer::EqualsCaseInsensitive(race->GetFile(0)->GetFilename(), "Skyrim.esm"))
                    ? race->GetLocalFormID()
                    : 0u;
            const std::string_view morphEdid =
                (race->morphRace && race->morphRace->GetFormEditorID())
                    ? race->morphRace->GetFormEditorID()
                    : "";
            const std::uint32_t morphSkyrimId =
                (race->morphRace && race->morphRace->GetFile(0) &&
                 HeadPartPoolIndexer::EqualsCaseInsensitive(
                     race->morphRace->GetFile(0)->GetFilename(), "Skyrim.esm"))
                    ? race->morphRace->GetLocalFormID()
                    : 0u;
            return Core::ClassifyChildRaceAncestryStem(
                ownEdid, ownSkyrimId, morphEdid, morphSkyrimId);
        }

        [[nodiscard]] bool IsHeadPartAllowedForHydration(
            const RE::BGSHeadPart* part,
            const RE::TESRace* race,
            Foundation::Sex sex,
            Foundation::TopologyPool topology,
            bool smpLoaded,
            bool allowCrossRaceCompatibleEye = false) noexcept {
            if (!part) {
                return false;
            }
            const auto& catalog = ChimeraAccessoryCatalog::GetSingleton();
            if (catalog.IsApprovedAccessoryHeadPart(part, race, sex) ||
                catalog.IsRuntimeBeastMouthPart(part) ||
                catalog.IsRuntimeChildEyePart(part) ||
                catalog.IsRuntimePromotedHornPart(part) ||
                catalog.IsRuntimeAccessoryHeadPartClone(part) ||
                HybridSkinService::GetSingleton().IsRuntimeHybridFacePart(part)) {
                return true;
            }
            const auto& indexer = HeadPartPoolIndexer::GetSingleton();
            if (indexer.IsBuilt()) {
                if (indexer.IsPartInIndexedPool(part, race, sex, topology)) {
                    return true;
                }
                if (race && IsEffectiveChildRace(race) &&
                    part->type.get() == RE::BGSHeadPart::HeadPartType::kEyes &&
                    indexer.IsIndexedEyeInAnyPool(part)) {
                    const auto* targetPool = indexer.GetPool(race, sex, topology);
                    const RE::BGSHeadPart* refEye =
                        targetPool
                            ? (targetPool->primaryEye
                                   ? targetPool->primaryEye
                                   : (!targetPool->eyes.empty() ? targetPool->eyes.front() : nullptr))
                            : nullptr;
                    return refEye == nullptr ||
                           HeadPartPoolIndexer::HaveCompatibleEyeUvLayout(part, refEye);
                }
                if (allowCrossRaceCompatibleEye) {
                    if (part->type.get() == RE::BGSHeadPart::HeadPartType::kEyes) {
                        return indexer.IsCompatibleIndexedEyeForRace(part, race, sex, topology);
                    }
                    if (part->type.get() == RE::BGSHeadPart::HeadPartType::kEyebrows) {
                        return indexer.IsCompatibleIndexedBrowForRace(part, race, sex, topology);
                    }
                }
                return false;
            }
            return HeadPartPoolIndexer::IsPartCompatibleWithTopology(
                part, topology, smpLoaded, race && IsEffectiveChildRace(race));
        }

    }  // namespace

    RE::TESNPC* ResolveRootFaceNpcSafe(RE::TESNPC* npc) noexcept {
        if (!npc) {
            return nullptr;
        }
        constexpr std::size_t kMaxTemplateDepth = 32u;
        std::array<const RE::TESNPC*, kMaxTemplateDepth> visited{};
        std::size_t count = 0u;
        RE::TESNPC* cur = npc;
        while (cur->faceNPC != nullptr && count < visited.size()) {
            visited[count++] = cur;
            RE::TESNPC* next = cur->faceNPC;
            bool cycle = false;
            for (std::size_t i = 0u; i < count; ++i) {
                if (visited[i] == next) {
                    cycle = true;
                    break;
                }
            }
            if (cycle) {
                break;
            }
            cur = next;
        }
        return cur;
    }

    const RE::TESNPC* ResolveRootFaceNpcSafe(const RE::TESNPC* npc) noexcept {
        return ResolveRootFaceNpcSafe(const_cast<RE::TESNPC*>(npc));
    }

    void ClearHydratorRuntimeCachesOnRevert() noexcept {
        {
            std::lock_guard lock(g_runtimeTailFixSkinMutex);
            g_runtimeTailFixSkinCache.clear();
            g_runtimeTailFixSkinSet.clear();
        }
        {
            std::lock_guard lock(g_runtimeChildSafeSkinMutex);
            g_runtimeChildSafeSkinCache.clear();
            g_runtimeChildSafeSkinSet.clear();
        }
    }

    void ScrubDynamicPointersFromHydratedNpc(RE::TESNPC* targetNpc) noexcept {
        if (!targetNpc) {
            return;
        }
        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        auto isLiveStaticArmor = [&](const RE::TESObjectARMO* cand) noexcept {
            if (!cand || !dataHandler) {
                return false;
            }
            const auto& armors = dataHandler->GetFormArray<RE::TESObjectARMO>();
            return std::ranges::find(armors, cand) != armors.end() && !cand->IsDynamicForm();
        };
        auto isLiveStaticTxst = [&](const RE::BGSTextureSet* cand) noexcept {
            if (!cand || !dataHandler) {
                return false;
            }
            const auto& txsts = dataHandler->GetFormArray<RE::BGSTextureSet>();
            return std::ranges::find(txsts, cand) != txsts.end() && !cand->IsDynamicForm();
        };

        // Scrub any transient 0xFFxxxxxx pointers without dereferencing them while preserving
        // static 0x00..0xFE SPID / RSV / SkyPatcher body skins across mid-session save reloads.
        if (targetNpc->skin != nullptr && !isLiveStaticArmor(targetNpc->skin)) {
            targetNpc->skin = nullptr;
        }
        targetNpc->farSkin = nullptr;
        targetNpc->faceNPC = nullptr;
        if (targetNpc->headRelatedData != nullptr &&
            targetNpc->headRelatedData->faceDetails != nullptr &&
            !isLiveStaticTxst(targetNpc->headRelatedData->faceDetails)) {
            targetNpc->headRelatedData->faceDetails = nullptr;
        }
        if (targetNpc->headParts != nullptr) {
            RE::free(targetNpc->headParts);
            targetNpc->headParts = nullptr;
            targetNpc->numHeadParts = 0;
        }
        if (RE::TESRace* race = targetNpc->race) {
            const RE::SEX reSex =
                targetNpc->IsFemale() ? RE::SEXES::kFemale : RE::SEXES::kMale;
            for (const auto reqType : {
                     RE::BGSHeadPart::HeadPartType::kFace,
                     RE::BGSHeadPart::HeadPartType::kMisc,
                     RE::BGSHeadPart::HeadPartType::kEyes,
                     RE::BGSHeadPart::HeadPartType::kHair,
                     RE::BGSHeadPart::HeadPartType::kEyebrows }) {
                if (auto* staticHp = race->GetHeadPartByType(reqType, reSex);
                    staticHp != nullptr && !staticHp->IsDynamicForm()) {
                    targetNpc->ChangeHeadPart(staticHp);
                }
            }
        }
    }

    bool IsArmaValidForRaceSafe(
        const RE::TESObjectARMA* arma,
        const RE::TESRace* race) noexcept {
        if (!arma || arma->IsDeleted() || !race) {
            return false;
        }
        constexpr std::size_t kMaxArmorParentDepth = 32u;
        std::array<const RE::TESRace*, kMaxArmorParentDepth> chain{};
        std::size_t count = 0u;
        const RE::TESRace* cur = race;
        while (cur && count < chain.size()) {
            bool seen = false;
            for (std::size_t i = 0u; i < count; ++i) {
                if (chain[i] == cur) {
                    seen = true;
                    break;
                }
            }
            if (seen) {
                break;
            }
            chain[count++] = cur;
            cur = cur->armorParentRace;
        }
        auto inChain = [&](const RE::TESRace* target) noexcept {
            if (!target) {
                return false;
            }
            for (std::size_t i = 0u; i < count; ++i) {
                if (chain[i] == target) {
                    return true;
                }
            }
            return false;
        };
        if (inChain(arma->race)) {
            return true;
        }
        for (const auto* additional : arma->additionalRaces) {
            if (inChain(additional)) {
                return true;
            }
        }
        return false;
    }

    bool HasPelvisSlotOrTngKeyword(const RE::TESObjectARMO* skin) noexcept {
        if (!skin) {
            return false;
        }
        using Slot = RE::BGSBipedObjectForm::BipedObjectSlot;
        if (skin->HasPartOf(Slot::kModPelvisSecondary)) {
            return true;
        }
        for (const auto* arma : skin->armorAddons) {
            if (arma && arma->HasPartOf(Slot::kModPelvisSecondary)) {
                return true;
            }
        }
        for (const auto* kw : skin->GetKeywords()) {
            if (!kw) {
                continue;
            }
            const char* edid = kw->GetFormEditorID();
            const std::string_view sv = edid ? std::string_view(edid) : std::string_view{};
            if ((StartsWithCaseInsensitive(sv, "TNG_") &&
                 !HeadPartPoolIndexer::EqualsCaseInsensitive(sv, "TNG_Ignored") &&
                 !HeadPartPoolIndexer::EqualsCaseInsensitive(sv, "TNG_Excluded")) ||
                StartsWithCaseInsensitive(sv, "SOS_")) {
                return true;
            }
        }
        return false;
    }

    bool HasUnwantedHumanoidTailAddon(
        const RE::TESObjectARMO* skin,
        const RE::TESRace* resolvedRace) noexcept {
        if (!skin || !resolvedRace || ResolveRaceGroup(resolvedRace) != Core::RaceGroup::Humanoid) {
            return false;
        }
        if (ChimeraAccessoryCatalog::GetSingleton().IsRuntimeChimeraSkin(skin) ||
            HybridSkinService::GetSingleton().IsRuntimeHybridSkinArmor(skin)) {
            return false;
        }
        using Slot = RE::BGSBipedObjectForm::BipedObjectSlot;
        if (skin->HasPartOf(Slot::kTail)) {
            return true;
        }
        for (const auto* arma : skin->armorAddons) {
            if (arma && !arma->IsDeleted() && arma->HasPartOf(Slot::kTail) &&
                IsArmaValidForRaceSafe(arma, resolvedRace)) {
                return true;
            }
        }
        return false;
    }

    bool IsRuntimeSanitizedMortalSkin(const RE::TESObjectARMO* skin) noexcept {
        if (!skin) {
            return false;
        }
        std::lock_guard lock(g_runtimeChildSafeSkinMutex);
        const auto it = g_runtimeChildSafeSkinSet.find(static_cast<const void*>(skin));
        if (it == g_runtimeChildSafeSkinSet.end()) {
            return false;
        }
        return LookupLiveDynamicForm<RE::TESObjectARMO>(it->second) == skin;
    }

    RE::TESObjectARMO* GetOrCreateSanitizedMortalSkin(
        RE::TESObjectARMO* baseSkin,
        RE::TESRace* resolvedRace) {
        if (!baseSkin || baseSkin->IsDeleted() || !resolvedRace) {
            return nullptr;
        }
        const bool isChildSkin = IsEffectiveChildRace(resolvedRace);
        const bool stripTailSlot = (ResolveRaceGroup(resolvedRace) == Core::RaceGroup::Humanoid);
        if (!isChildSkin && !stripTailSlot) {
            return nullptr;
        }
        if (IsRuntimeSanitizedMortalSkin(baseSkin) &&
            (!isChildSkin || !HasPelvisSlotOrTngKeyword(baseSkin)) &&
            (!stripTailSlot || !HasUnwantedHumanoidTailAddon(baseSkin, resolvedRace))) {
            return baseSkin;
        }

        const std::uint64_t cacheKey =
            (static_cast<std::uint64_t>(baseSkin->GetFormID()) << 32u) |
            static_cast<std::uint64_t>(resolvedRace->GetFormID());
        {
            std::lock_guard lock(g_runtimeChildSafeSkinMutex);
            if (const auto it = g_runtimeChildSafeSkinCache.find(cacheKey);
                it != g_runtimeChildSafeSkinCache.end()) {
                if (auto* live = LookupLiveDynamicForm<RE::TESObjectARMO>(it->second)) {
                    return live;
                }
                g_runtimeChildSafeSkinCache.erase(it);
            }
        }

        auto* safeSkin = RE::IFormFactory::Create<RE::TESObjectARMO>();
        if (!safeSkin) {
            return nullptr;
        }

        using Slot = RE::BGSBipedObjectForm::BipedObjectSlot;
        safeSkin->formFlags =
            baseSkin->formFlags | RE::TESObjectARMO::RecordFlags::kNonPlayable;
        safeSkin->race = baseSkin->race ? baseSkin->race : resolvedRace;
        safeSkin->armorRating = baseSkin->armorRating;
        safeSkin->bipedModelData = baseSkin->bipedModelData;
        safeSkin->bipedModelData.armorType = RE::BIPED_MODEL::ArmorType::kClothing;
        if (isChildSkin) {
            safeSkin->RemoveSlotFromMask(Slot::kModPelvisSecondary);
        }
        if (stripTailSlot) {
            safeSkin->RemoveSlotFromMask(Slot::kTail);
        }

        if (const auto baseKws = baseSkin->GetKeywords(); !baseKws.empty()) {
            std::vector<RE::BGSKeyword*> copiedKws;
            copiedKws.reserve(baseKws.size());
            for (auto* kw : baseKws) {
                if (!kw) {
                    continue;
                }
                const char* kwEdid = kw->GetFormEditorID();
                const std::string_view kwSv = kwEdid ? std::string_view(kwEdid) : std::string_view{};
                if (HeadPartPoolIndexer::EqualsCaseInsensitive(kwSv, "TNG_CustomSkin") ||
                    HeadPartPoolIndexer::EqualsCaseInsensitive(kwSv, "TNG_PreSkin")) {
                    continue;
                }
                if (isChildSkin &&
                    ((StartsWithCaseInsensitive(kwSv, "TNG_") &&
                      !HeadPartPoolIndexer::EqualsCaseInsensitive(kwSv, "TNG_Ignored") &&
                      !HeadPartPoolIndexer::EqualsCaseInsensitive(kwSv, "TNG_Excluded")) ||
                     StartsWithCaseInsensitive(kwSv, "SOS_"))) {
                    continue;
                }
                copiedKws.push_back(kw);
            }
            if (!copiedKws.empty()) {
                (void)safeSkin->AddKeywords(copiedKws);
            }
        }

        for (auto* a : baseSkin->armorAddons) {
            if (!a || a->IsDeleted()) {
                continue;
            }
            if (isChildSkin && a->HasPartOf(Slot::kModPelvisSecondary)) {
                continue;
            }
            if (stripTailSlot && a->HasPartOf(Slot::kTail)) {
                continue;
            }
            safeSkin->armorAddons.push_back(a);
            if (IsArmaValidForRaceSafe(a, resolvedRace)) {
                for (const auto reqSlot : {
                         Slot::kBody,
                         Slot::kHands,
                         Slot::kFeet,
                         Slot::kTail,
                         Slot::kModPelvisSecondary }) {
                    if (isChildSkin && reqSlot == Slot::kModPelvisSecondary) {
                        continue;
                    }
                    if (stripTailSlot && reqSlot == Slot::kTail) {
                        continue;
                    }
                    if (a->HasPartOf(reqSlot)) {
                        safeSkin->AddSlotToMask(reqSlot);
                    }
                }
            }
        }

        if (isChildSkin) {
            auto* dh = RE::TESDataHandler::GetSingleton();
            RE::BGSKeyword* tngIgnoredKw = dh
                ? dh->LookupForm<RE::BGSKeyword>(kTngIgnoredKeywordLocalId, "TheNewGentleman.esp")
                : nullptr;
            if (!tngIgnoredKw) {
                tngIgnoredKw = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("TNG_Ignored");
            }
            if (tngIgnoredKw && !safeSkin->HasKeyword(tngIgnoredKw)) {
                safeSkin->AddKeyword(tngIgnoredKw);
            }
            RE::BGSKeyword* tngExcludedKw = dh
                ? dh->LookupForm<RE::BGSKeyword>(kTngExcludedKeywordLocalId, "TheNewGentleman.esp")
                : nullptr;
            if (!tngExcludedKw) {
                tngExcludedKw = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("TNG_Excluded");
            }
            if (tngExcludedKw && !safeSkin->HasKeyword(tngExcludedKw)) {
                safeSkin->AddKeyword(tngExcludedKw);
            }
        }

        const std::string edid = isChildSkin
            ? std::format(
                  "MORWHA_ChildSkin_{:08X}_{:08X}",
                  baseSkin->GetFormID(),
                  resolvedRace->GetFormID())
            : std::format(
                  "MORWHA_TailFreeSkin_{:08X}_{:08X}",
                  baseSkin->GetFormID(),
                  resolvedRace->GetFormID());
        safeSkin->SetFormEditorID(edid.c_str());
        safeSkin->InitItem();

        MORWHA_LOG_INFO(
            "HydrateTesNpc: Cloned sanitized runtime skin '{}' ({:08X}) from {:08X} for race {:08X} (child={}, stripTail={}, addons={})",
            edid,
            safeSkin->GetFormID(),
            baseSkin->GetFormID(),
            resolvedRace->GetFormID(),
            isChildSkin,
            stripTailSlot,
            safeSkin->armorAddons.size());

        std::lock_guard lock(g_runtimeChildSafeSkinMutex);
        g_runtimeChildSafeSkinCache[cacheKey] = safeSkin->GetFormID();
        g_runtimeChildSafeSkinSet[static_cast<const void*>(safeSkin)] = safeSkin->GetFormID();
        return safeSkin;
    }

    bool EnforceLiveChildPelvisSafety(RE::Actor* actor) {
        if (!actor || actor->IsDeleted()) {
            return false;
        }
        RE::TESNPC* npc = actor->GetActorBase();
        RE::TESRace* race = npc ? npc->race : nullptr;
        if (!npc || !race || !IsEffectiveChildRace(race)) {
            return false;
        }

        bool skinChanged = false;
        RE::TESObjectARMO* effSkin = npc->skin ? npc->skin : race->skin;
        if (effSkin &&
            (HasPelvisSlotOrTngKeyword(effSkin) || HasUnwantedHumanoidTailAddon(effSkin, race))) {
            if (auto* safeSkin = GetOrCreateSanitizedMortalSkin(effSkin, race);
                safeSkin && npc->skin != safeSkin) {
                npc->skin = safeSkin;
                npc->farSkin = nullptr;
                skinChanged = true;
            }
        }

        using Slot = RE::BGSBipedObjectForm::BipedObjectSlot;
        if (auto* wornSlot52 = actor->GetWornArmor(Slot::kModPelvisSecondary);
            wornSlot52 && !wornSlot52->HasPartOf(Slot::kBody)) {
            if (auto* equipMgr = RE::ActorEquipManager::GetSingleton()) {
                equipMgr->UnequipObject(
                    actor, wornSlot52, nullptr, 1u, nullptr, false, true, false, true);
            }
            actor->RemoveItem(
                wornSlot52, 1, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
            MORWHA_LOG_INFO(
                "EnforceLiveChildPelvisSafety: Stripped pelvis-only Slot 52 item {:08X} ('{}') from child actor {:08X} (base {:08X})",
                wornSlot52->GetFormID(),
                wornSlot52->GetFormEditorID() ? wornSlot52->GetFormEditorID() : "",
                actor->GetFormID(),
                npc->GetFormID());
        }

        if (auto* sosExcludeFac = LookupSosExcludeFaction(RE::TESDataHandler::GetSingleton());
            sosExcludeFac && !actor->IsInFaction(sosExcludeFac)) {
            actor->AddToFaction(sosExcludeFac, 0);
        }
        return skinChanged;
    }

    bool IsEffectiveChildRace(const RE::TESRace* race) noexcept {
        if (!race || race->IsDeleted()) {
            return false;
        }
        const bool hasFaceGenHead = race->data.flags.all(RE::RACE_DATA::Flag::kFaceGenHead);
        const bool hasFaceRelatedData =
            (race->faceRelatedData[0] != nullptr || race->faceRelatedData[1] != nullptr) ||
            (race->morphRace != nullptr && !race->morphRace->IsDeleted() &&
             (race->morphRace->faceRelatedData[0] != nullptr ||
              race->morphRace->faceRelatedData[1] != nullptr));
        const bool isNonMortalCreatureOrGhost =
            race->HasKeywordID(kActorTypeCreatureKeywordFormId) ||
            race->HasKeywordID(kActorTypeAnimalKeywordFormId) ||
            race->HasKeywordID(kActorTypeDwarvenKeywordFormId) ||
            race->HasKeywordID(kActorTypeGhostKeywordFormId) ||
            race->HasKeywordID(kActorTypeDaedraKeywordFormId) ||
            race->HasKeywordID(kActorTypeDragonKeywordFormId);
        const bool isUndead = race->HasKeywordID(kActorTypeUndeadKeywordFormId);
        const bool isVampire = race->HasKeywordID(kVampireKeywordFormId);
        const bool hasHumanoidRigOrNpc = HasHumanoidRigOrNpcKeyword(race);

        if (!hasFaceGenHead ||
            !hasFaceRelatedData ||
            !hasHumanoidRigOrNpc ||
            isNonMortalCreatureOrGhost ||
            (isUndead && !isVampire)) {
            return false;
        }
        if (race->IsChildRace()) {
            return true;
        }

        const auto* ownFile = race->GetFile(0);
        const std::uint32_t ownSkyrimId =
            (ownFile && HeadPartPoolIndexer::EqualsCaseInsensitive(ownFile->GetFilename(), "Skyrim.esm"))
                ? race->GetLocalFormID()
                : 0u;

        auto isChildVoice = [](const RE::BGSVoiceType* vt) noexcept -> bool {
            if (!vt) {
                return false;
            }
            const auto* vtFile = vt->GetFile(0);
            if (!vtFile ||
                !HeadPartPoolIndexer::EqualsCaseInsensitive(vtFile->GetFilename(), "Skyrim.esm")) {
                return false;
            }
            const std::uint32_t vid = vt->GetLocalFormID();
            return vid == kMaleChildVoiceFormId || vid == kFemaleChildVoiceFormId;
        };

        bool hasChildVoice = false;
        for (const auto* vt : race->defaultVoiceTypes) {
            if (isChildVoice(vt)) {
                hasChildVoice = true;
                break;
            }
        }

        bool hasChargenPresetChildVoice = false;
        if (!hasChildVoice) {
            for (std::size_t idx = 0u; idx < RE::SEXES::kTotal && !hasChargenPresetChildVoice; ++idx) {
                const auto* fr = race->faceRelatedData[idx];
                if (!fr || !fr->presetNPCs) {
                    continue;
                }
                for (const auto* preset : *fr->presetNPCs) {
                    if (preset && !preset->IsDeleted() && isChildVoice(preset->voiceType)) {
                        hasChargenPresetChildVoice = true;
                        break;
                    }
                }
            }
        }

        return Core::IsEffectiveChildRaceRecord(Core::ChildRaceIdentityProbe{
            .hasChildFlag = false,
            .hasFaceGenHead = hasFaceGenHead,
            .hasFaceRelatedData = hasFaceRelatedData,
            .hasHumanoidRigOrNpcKeyword = hasHumanoidRigOrNpc,
            .isNonMortalCreatureOrGhost = isNonMortalCreatureOrGhost,
            .isUndead = isUndead,
            .isVampire = isVampire,
            .ownSkyrimLocalId = ownSkyrimId,
            .maleHeight = race->data.height[RE::SEXES::kMale],
            .femaleHeight = race->data.height[RE::SEXES::kFemale],
            .hasDefaultChildVoice = hasChildVoice,
            .hasChargenPresetChildVoice = hasChargenPresetChildVoice
        });
    }

    Foundation::RgbColor CompositeTintOverMidGrey(RE::Color c, float alpha) noexcept {
        return Core::CompositeSkinTintOverMidGrey(
            Foundation::RgbColor{ c.red, c.green, c.blue }, alpha);
    }

    Core::RaceGroup ResolveRaceGroup(const RE::TESRace* race) {
        if (!race) {
            return Core::RaceGroup::Other;
        }
        if (IsEffectiveChildRace(race)) {
            const std::string stem = ClassifyChildRaceStemForHydrator(race);
            if (stem == "Khajiit") {
                return Core::RaceGroup::Khajiit;
            }
            if (stem == "Argonian") {
                return Core::RaceGroup::Argonian;
            }
            return stem.empty() ? Core::RaceGroup::Other : Core::RaceGroup::Humanoid;
        }
        const std::string_view rawEdid = race->GetFormEditorID() ? race->GetFormEditorID() : "";
        auto group = Core::ClassifyRaceKey(Core::NormalizeRaceKey(rawEdid));
        if (group == Core::RaceGroup::Other && race->morphRace) {
            const std::string_view morphEdid =
                race->morphRace->GetFormEditorID() ? race->morphRace->GetFormEditorID() : "";
            group = Core::ClassifyRaceKey(Core::NormalizeRaceKey(morphEdid));
        }
        if (group == Core::RaceGroup::Other &&
            !IsEffectiveChildRace(race) &&
            HeadPartPoolIndexer::GetSingleton().SharesHumanoidChargenTri(race)) {
            return Core::RaceGroup::Humanoid;
        }
        return group;
    }

    bool IsMerRace(const RE::TESRace* race) {
        if (!race) {
            return false;
        }
        if (IsEffectiveChildRace(race)) {
            const std::string stem = ClassifyChildRaceStemForHydrator(race);
            return stem == "Altmer" || stem == "Dunmer" || stem == "Bosmer" || stem == "Orsimer";
        }
        const std::string_view rawEdid = race->GetFormEditorID() ? race->GetFormEditorID() : "";
        if (Core::IsMerRaceKey(Core::NormalizeRaceKey(rawEdid))) {
            return true;
        }
        if (race->morphRace) {
            const std::string_view morphEdid =
                race->morphRace->GetFormEditorID() ? race->morphRace->GetFormEditorID() : "";
            return Core::IsMerRaceKey(Core::NormalizeRaceKey(morphEdid));
        }
        return false;
    }

    RE::TESRace::FaceRelatedData* ResolveRaceFaceRelatedData(
        RE::TESRace* race,
        Foundation::Sex sex) noexcept {
        if (!race) {
            return nullptr;
        }
        const auto idx = static_cast<std::size_t>(sex);
        if (race->faceRelatedData[idx]) {
            return race->faceRelatedData[idx];
        }
        if (race->morphRace &&
            (!IsEffectiveChildRace(race) || IsEffectiveChildRace(race->morphRace)) &&
            race->morphRace->faceRelatedData[idx]) {
            return race->morphRace->faceRelatedData[idx];
        }
        return nullptr;
    }

    RE::TESRace* UnwrapToPlayableSynthesisRace(
        RE::TESRace* candidate,
        Foundation::Sex sex,
        bool allowChildRace) noexcept {
        if (!candidate) {
            return nullptr;
        }
        if (IsEffectiveChildRace(candidate)) {
            if (!allowChildRace) {
                return nullptr;
            }
            const std::string_view childEdid =
                candidate->GetFormEditorID() ? candidate->GetFormEditorID() : "";
            if (HeadPartPoolIndexer::ContainsCaseInsensitive(childEdid, "Vampire") &&
                candidate->morphRace &&
                IsEffectiveChildRace(candidate->morphRace)) {
                candidate = candidate->morphRace;
            }
            if (!candidate->data.flags.all(RE::RACE_DATA::Flag::kFaceGenHead) ||
                ResolveRaceFaceRelatedData(candidate, sex) == nullptr) {
                return nullptr;
            }
            const auto& indexer = HeadPartPoolIndexer::GetSingleton();
            if (indexer.IsBuilt()) {
                const auto prefTopo = indexer.SelectPreferredTopology(candidate, sex);
                const auto* pool = indexer.GetPool(candidate, sex, prefTopo);
                return (pool && pool->primaryFace != nullptr) ? candidate : nullptr;
            }
            return candidate;
        }

        const std::string_view rawEdid =
            candidate->GetFormEditorID() ? candidate->GetFormEditorID() : "";
        const bool isVampireRace =
            candidate->HasKeywordID(kVampireKeywordFormId) ||
            HeadPartPoolIndexer::ContainsCaseInsensitive(rawEdid, "Vampire");
        if (isVampireRace) {
            RE::TESRace* samePluginMortalTwin = nullptr;
            if (const auto* originFile = candidate->GetFile(0)) {
                const std::string_view fn = originFile->GetFilename();
                const bool isVanillaPlugin =
                    fn.empty() ||
                    HeadPartPoolIndexer::EqualsCaseInsensitive(fn, "Skyrim.esm") ||
                    HeadPartPoolIndexer::EqualsCaseInsensitive(fn, "Update.esm") ||
                    HeadPartPoolIndexer::EqualsCaseInsensitive(fn, "Dawnguard.esm") ||
                    HeadPartPoolIndexer::EqualsCaseInsensitive(fn, "HearthFires.esm") ||
                    HeadPartPoolIndexer::EqualsCaseInsensitive(fn, "Dragonborn.esm");
                if (!isVanillaPlugin) {
                    if (auto* dh = RE::TESDataHandler::GetSingleton()) {
                        const RE::SEX reSex =
                            (sex == Foundation::Sex::Female) ? RE::SEX::kFemale : RE::SEX::kMale;
                        const RE::SEX altSex =
                            (sex == Foundation::Sex::Female) ? RE::SEX::kMale : RE::SEX::kFemale;
                        auto getRaceFace = [&](RE::TESRace* r) noexcept -> RE::BGSHeadPart* {
                            if (!r) {
                                return nullptr;
                            }
                            if (auto* fp = r->GetHeadPartByType(RE::BGSHeadPart::HeadPartType::kFace, reSex)) {
                                return fp;
                            }
                            return r->GetHeadPartByType(RE::BGSHeadPart::HeadPartType::kFace, altSex);
                        };
                        auto normModel = [](const RE::BGSHeadPart* fp) -> std::string {
                            if (!fp || !fp->model.c_str() || fp->model.c_str()[0] == '\0') {
                                return {};
                            }
                            std::string out;
                            for (const unsigned char ch : std::string_view(fp->model.c_str())) {
                                out.push_back((ch == '/') ? '\\' : static_cast<char>(std::tolower(ch)));
                            }
                            return out;
                        };
                        const RE::BGSHeadPart* vampFace = getRaceFace(candidate);
                        const std::string vampFaceModel = normModel(vampFace);
                        RE::TESRace* exactFaceTwin = nullptr;
                        RE::TESRace* modelFaceTwin = nullptr;
                        RE::TESRace* uniqueMorphTwin = nullptr;
                        std::size_t morphTwinCount = 0u;
                        for (auto* cand : dh->GetFormArray<RE::TESRace>()) {
                            if (!cand || cand == candidate || cand->IsDeleted() ||
                                cand->GetFile(0) != originFile ||
                                IsEffectiveChildRace(cand) ||
                                !cand->data.flags.all(RE::RACE_DATA::Flag::kPlayable) ||
                                !cand->data.flags.all(RE::RACE_DATA::Flag::kFaceGenHead)) {
                                continue;
                            }
                            const std::string_view candEdid =
                                cand->GetFormEditorID() ? cand->GetFormEditorID() : "";
                            if (cand->HasKeywordID(kVampireKeywordFormId) ||
                                HeadPartPoolIndexer::ContainsCaseInsensitive(candEdid, "Vampire")) {
                                continue;
                            }
                            const RE::BGSHeadPart* candFace = getRaceFace(cand);
                            if (vampFace != nullptr && candFace == vampFace) {
                                exactFaceTwin = cand;
                                break;
                            }
                            if (!modelFaceTwin && !vampFaceModel.empty() &&
                                normModel(candFace) == vampFaceModel) {
                                modelFaceTwin = cand;
                            }
                            if (candidate->morphRace != nullptr &&
                                cand->morphRace == candidate->morphRace) {
                                uniqueMorphTwin = cand;
                                ++morphTwinCount;
                            }
                        }
                        if (exactFaceTwin) {
                            samePluginMortalTwin = exactFaceTwin;
                        } else if (modelFaceTwin) {
                            samePluginMortalTwin = modelFaceTwin;
                        } else if (morphTwinCount == 1u) {
                            samePluginMortalTwin = uniqueMorphTwin;
                        }
                    }
                }
            }
            if (samePluginMortalTwin) {
                candidate = samePluginMortalTwin;
            } else if (candidate->morphRace && !IsEffectiveChildRace(candidate->morphRace)) {
                candidate = candidate->morphRace;
            }
        }

        const std::string_view unwrappedEdid =
            candidate->GetFormEditorID() ? candidate->GetFormEditorID() : "";
        const bool isCustomHeadRace =
            HeadPartPoolIndexer::EqualsCaseInsensitive(unwrappedEdid, "ElderRace") ||
            HeadPartPoolIndexer::ContainsCaseInsensitive(unwrappedEdid, "UBE") ||
            HeadPartPoolIndexer::ContainsCaseInsensitive(unwrappedEdid, "CotR") ||
            HeadPartPoolIndexer::ContainsCaseInsensitive(unwrappedEdid, "CharmersOfTheReach") ||
            HeadPartPoolIndexer::ContainsCaseInsensitive(unwrappedEdid, "CITRUS");

        auto hasIndexedPrimaryFace = [&](RE::TESRace* r) noexcept -> bool {
            if (!r) {
                return false;
            }
            const auto& indexer = HeadPartPoolIndexer::GetSingleton();
            if (!indexer.IsBuilt()) {
                return ResolveRaceFaceRelatedData(r, sex) != nullptr;
            }
            const auto topo = indexer.SelectPreferredTopology(r, sex);
            const auto* pool = indexer.GetPool(r, sex, topo);
            return pool && pool->primaryFace != nullptr;
        };

        if (!isCustomHeadRace &&
            candidate->data.flags.all(RE::RACE_DATA::Flag::kFaceGenHead) &&
            ResolveRaceFaceRelatedData(candidate, sex) != nullptr &&
            hasIndexedPrimaryFace(candidate)) {
            return candidate;
        }

        std::string norm = Core::NormalizeRaceKey(
            HeadPartPoolIndexer::EqualsCaseInsensitive(unwrappedEdid, "ElderRace") ? "Imperial" : unwrappedEdid);
        if ((norm.empty() || norm == "humanoid") && candidate->morphRace && candidate->morphRace->GetFormEditorID()) {
            norm = Core::NormalizeRaceKey(candidate->morphRace->GetFormEditorID());
        }

        std::uint32_t targetBaseFormId = 0x013746u;  // NordRace default
        if (norm == "argonian") {
            targetBaseFormId = 0x013740u;
        } else if (norm == "breton") {
            targetBaseFormId = 0x013741u;
        } else if (norm == "darkelf") {
            targetBaseFormId = 0x013742u;
        } else if (norm == "highelf") {
            targetBaseFormId = 0x013743u;
        } else if (norm == "imperial") {
            targetBaseFormId = 0x013744u;
        } else if (norm == "khajiit") {
            targetBaseFormId = 0x013745u;
        } else if (norm == "nord") {
            targetBaseFormId = 0x013746u;
        } else if (norm == "orc") {
            targetBaseFormId = 0x013747u;
        } else if (norm == "redguard") {
            targetBaseFormId = 0x013748u;
        } else if (norm == "woodelf") {
            targetBaseFormId = 0x013749u;
        }

        if (auto* dataHandler = RE::TESDataHandler::GetSingleton()) {
            if (auto* baseRace = dataHandler->LookupForm<RE::TESRace>(targetBaseFormId, "Skyrim.esm")) {
                if (ResolveRaceFaceRelatedData(baseRace, sex) != nullptr) {
                    return baseRace;
                }
            }
        }
        return (ResolveRaceFaceRelatedData(candidate, sex) != nullptr) ? candidate : nullptr;
    }

    const RE::TESRace::FaceRelatedData::TintAsset* FindRaceTintAsset(
        const RE::TESRace::FaceRelatedData* faceRelated,
        State::TintSemanticType semanticType,
        std::uint16_t explicitIndex) noexcept {
        if (!faceRelated || !faceRelated->tintMasks) {
            return nullptr;
        }
        if (explicitIndex != State::kUnsetExplicitTintIndex) {
            for (const auto* asset : *faceRelated->tintMasks) {
                if (asset && asset->texture.index == explicitIndex) {
                    return asset;
                }
            }
        }
        const auto targetType = static_cast<std::uint8_t>(semanticType);
        for (const auto* asset : *faceRelated->tintMasks) {
            if (asset && asset->texture.skinTone.underlying() == targetType) {
                return asset;
            }
        }
        return nullptr;
    }

    std::vector<std::int32_t> ExtractAllowedMorphPresetIndices(
        const RE::TESRace* race,
        Foundation::Sex sex,
        const RE::TESRace::FaceRelatedData* faceRelated,
        std::size_t slot) {
        auto nativePresets =
            HeadPartPoolIndexer::GetSingleton().GetNativeMorphPresets(race, sex, slot);
        if (!faceRelated || slot >= 4u) {
            return nativePresets;
        }
        const auto& morphMask = faceRelated->availableMorphs[slot];
        return Core::DecodeMpavMorphPresetMask(
            morphMask.morphFlags, morphMask.unk04, nativePresets);
    }

    bool IsAllRaceMorphsUnlocked(
        const RE::TESRace::FaceRelatedData* faceRelated) noexcept {
        return faceRelated != nullptr &&
               Core::IsMpavAllMorphsUnlocked(
                   faceRelated->availableMorphs[0].morphFlags,
                   faceRelated->availableMorphs[2].morphFlags);
    }

    std::vector<std::int32_t> CollectAllowedMorphPresets(
        const RE::TESRace* race,
        Foundation::Sex sex,
        const RE::TESRace::FaceRelatedData* faceRelated,
        std::size_t slot,
        const RE::TESRace* optionalSecondRace,
        bool allowSharedTri) {
        auto validBits = ExtractAllowedMorphPresetIndices(race, sex, faceRelated, slot);
        if (slot == 0u || slot == 2u) {
            if (optionalSecondRace != nullptr && optionalSecondRace != race) {
                const auto& indexer = HeadPartPoolIndexer::GetSingleton();
                if (IsAllRaceMorphsUnlocked(faceRelated) ||
                    (indexer.SharesHumanoidChargenTri(race) &&
                     indexer.SharesHumanoidChargenTri(optionalSecondRace))) {
                    const auto* secondFr = ResolveRaceFaceRelatedData(
                        const_cast<RE::TESRace*>(optionalSecondRace), sex);
                    const auto extra = ExtractAllowedMorphPresetIndices(
                        optionalSecondRace, sex, secondFr, slot);
                    validBits.insert(validBits.end(), extra.begin(), extra.end());
                }
            } else if (allowSharedTri) {
                const auto extra =
                    HeadPartPoolIndexer::GetSingleton().GetSharedTriMorphPresets(race, sex, slot);
                validBits.insert(validBits.end(), extra.begin(), extra.end());
            }
            std::sort(validBits.begin(), validBits.end());
            validBits.erase(std::unique(validBits.begin(), validBits.end()), validBits.end());
        } else if (slot == 3u && optionalSecondRace != nullptr && optionalSecondRace != race) {
            const auto& indexer = HeadPartPoolIndexer::GetSingleton();
            const bool sharedChargen =
                IsAllRaceMorphsUnlocked(faceRelated) ||
                (indexer.SharesHumanoidChargenTri(race) &&
                 indexer.SharesHumanoidChargenTri(optionalSecondRace));
            if (sharedChargen) {
                const auto topoA = indexer.SelectPreferredTopology(race, sex);
                const auto topoB = indexer.SelectPreferredTopology(optionalSecondRace, sex);
                const auto* poolA = indexer.GetPool(race, sex, topoA);
                const auto* poolB = indexer.GetPool(optionalSecondRace, sex, topoB);
                const bool samePrimaryMouth =
                    poolA && poolB && poolA->primaryMouth && poolB->primaryMouth &&
                    poolA->primaryMouth == poolB->primaryMouth;
                if (samePrimaryMouth) {
                    const auto* secondFr = ResolveRaceFaceRelatedData(
                        const_cast<RE::TESRace*>(optionalSecondRace), sex);
                    const auto extra = ExtractAllowedMorphPresetIndices(
                        optionalSecondRace, sex, secondFr, slot);
                    validBits.insert(validBits.end(), extra.begin(), extra.end());
                    std::sort(validBits.begin(), validBits.end());
                    validBits.erase(std::unique(validBits.begin(), validBits.end()), validBits.end());
                }
            }
        }
        return validBits;
    }

    void SanitizeFaceMorphPartsForRace(
        Foundation::FaceMorphVector& faceMorphs,
        const RE::TESRace* race,
        Foundation::Sex sex,
        const RE::TESRace::FaceRelatedData* faceRelated,
        const RE::TESRace* optionalSecondRaceForNoseEyes,
        bool allowSharedTriNoseEyes) noexcept {
        faceMorphs.parts[static_cast<std::size_t>(Foundation::FacePartSlot::Unknown)] =
            Foundation::kUnusedFacePartPreset;
        if (!faceRelated && !race) {
            return;
        }

        for (const std::size_t slot : { std::size_t{ 0 }, std::size_t{ 2 }, std::size_t{ 3 } }) {
            const std::int32_t val = faceMorphs.parts[slot];
            if (val == Foundation::kUnusedFacePartPreset || val < 0) {
                continue;
            }

            const std::vector<std::int32_t> validBits = CollectAllowedMorphPresets(
                race, sex, faceRelated, slot, optionalSecondRaceForNoseEyes, allowSharedTriNoseEyes);
            if (validBits.empty()) {
                continue;
            }
            if (!std::binary_search(validBits.begin(), validBits.end(), val)) {
                faceMorphs.parts[slot] =
                    validBits[static_cast<std::size_t>(val) % validBits.size()];
            }
        }
    }

    RE::BGSHeadPart* FindFallbackHeadPart(
        RE::BGSHeadPart::HeadPartType type,
        Foundation::TopologyPool topology,
        RE::TESNPC* baselineNpc,
        RE::TESRace* race,
        const RE::TESRace::FaceRelatedData* faceRelated,
        Foundation::Sex sex,
        bool smpLoaded) {
        if (const auto* pool = HeadPartPoolIndexer::GetSingleton().GetPool(race, sex, topology)) {
            switch (type) {
            case RE::BGSHeadPart::HeadPartType::kFace:
                if (pool->primaryFace) {
                    return pool->primaryFace;
                }
                break;
            case RE::BGSHeadPart::HeadPartType::kMisc:
                if (pool->primaryMouth) {
                    return pool->primaryMouth;
                }
                if (!pool->mouths.empty()) {
                    return pool->mouths.front();
                }
                break;
            case RE::BGSHeadPart::HeadPartType::kEyes:
                if (pool->primaryEye) {
                    return pool->primaryEye;
                }
                if (!pool->eyes.empty()) {
                    return pool->eyes.front();
                }
                break;
            case RE::BGSHeadPart::HeadPartType::kHair:
                if (!pool->hairs.empty()) {
                    const auto& indexer = HeadPartPoolIndexer::GetSingleton();
                    for (auto* hp : pool->hairs) {
                        if (hp && !indexer.IsCrownBaldHair(hp)) {
                            return hp;
                        }
                    }
                    return pool->hairs.front();
                }
                break;
            case RE::BGSHeadPart::HeadPartType::kEyebrows:
                if (!pool->eyebrows.empty()) {
                    return pool->eyebrows.front();
                }
                break;
            case RE::BGSHeadPart::HeadPartType::kFacialHair:
                if (!pool->facialHairs.empty()) {
                    return pool->facialHairs.front();
                }
                break;
            case RE::BGSHeadPart::HeadPartType::kScar:
                if (!pool->scars.empty()) {
                    return pool->scars.front();
                }
                break;
            default:
                break;
            }
        }
        if (baselineNpc) {
            if (auto* part = baselineNpc->GetHeadPartByType(type);
                IsHeadPartAllowedForHydration(part, race, sex, topology, smpLoaded)) {
                return part;
            }
        }
        if (faceRelated && faceRelated->headParts) {
            for (auto* part : *faceRelated->headParts) {
                if (part && part->type.get() == type &&
                    IsHeadPartAllowedForHydration(part, race, sex, topology, smpLoaded)) {
                    return part;
                }
            }
        }
        const RE::SEX reSex = (sex == Foundation::Sex::Female) ? RE::SEX::kFemale : RE::SEX::kMale;
        if (race) {
            if (auto* part = race->GetHeadPartByType(type, reSex);
                IsHeadPartAllowedForHydration(part, race, sex, topology, smpLoaded)) {
                return part;
            }
        }
        if (auto* dataHandler = RE::TESDataHandler::GetSingleton()) {
            for (auto* part : dataHandler->GetFormArray<RE::BGSHeadPart>()) {
                if (!part || part->type.get() != type) {
                    continue;
                }
                if (!IsHeadPartAllowedForHydration(part, race, sex, topology, smpLoaded)) {
                    continue;
                }
                const bool isChildFallback = (race != nullptr) && IsEffectiveChildRace(race);
                if (!isChildFallback &&
                    (!part->flags.all(RE::BGSHeadPart::Flag::kPlayable) ||
                     (part->GetFormFlags() & RE::BGSHeadPart::RecordFlags::kNonPlayable) != 0)) {
                    continue;
                }
                if (part->flags.any(RE::BGSHeadPart::Flag::kMale, RE::BGSHeadPart::Flag::kFemale)) {
                    const bool wantFemale = (sex == Foundation::Sex::Female);
                    if (wantFemale ? !part->flags.all(RE::BGSHeadPart::Flag::kFemale)
                                   : !part->flags.all(RE::BGSHeadPart::Flag::kMale)) {
                        continue;
                    }
                }
                if (race && part->validRaces &&
                    (part->validRaces->HasForm(race) ||
                     (race->morphRace &&
                      (!IsEffectiveChildRace(race) || IsEffectiveChildRace(race->morphRace)) &&
                      part->validRaces->HasForm(race->morphRace)))) {
                    return part;
                }
            }
        }
        return nullptr;
    }

    void ApplyVanillaChildDefaultsToSpec(State::DynamicNpcSpec& spec) {
        spec.npcClassRef = State::PluginFormRef{ "Skyrim.esm", kChildClassFormId };

        std::vector<State::PluginFormRef> candidates = {
            { "Skyrim.esm", kChildOutfit01FormId },
            { "Skyrim.esm", kChildOutfit02FormId },
            { "Skyrim.esm", kChildOutfit03FormId }
        };
        auto* dh = RE::TESDataHandler::GetSingleton();
        if (dh && dh->LookupLoadedModByName("HearthFires.esm") != nullptr) {
            candidates.push_back({ "HearthFires.esm", kChildOutfit04HfFormId });
            candidates.push_back({ "HearthFires.esm", kChildOutfit05HfFormId });
        }

        std::vector<State::PluginFormRef> childOutfits;
        if (auto* targetRace = ResolvePluginForm<RE::TESRace>(spec.raceRef); targetRace != nullptr) {
            using Slot = RE::BGSBipedObjectForm::BipedObjectSlot;
            const auto sexIdx = static_cast<std::size_t>(spec.sex);
            const RE::SEX reSex =
                (spec.sex == Foundation::Sex::Female) ? RE::SEX::kFemale : RE::SEX::kMale;

            auto findMatchingBodyArmaForOutfit =
                [&](const RE::BGSOutfit* outfit, bool allowChildArmorParent) -> RE::TESObjectARMA* {
                if (!outfit || outfit->IsDeleted()) {
                    return nullptr;
                }
                for (auto* item : outfit->outfitItems) {
                    auto* armo = item ? item->As<RE::TESObjectARMO>() : nullptr;
                    if (!armo || !armo->HasPartOf(Slot::kBody)) {
                        continue;
                    }
                    auto matchesRace = [](RE::TESObjectARMA* arma, const RE::TESRace* r) noexcept {
                        if (!arma || !r) {
                            return false;
                        }
                        if (arma->race == r) {
                            return true;
                        }
                        for (const auto* addR : arma->additionalRaces) {
                            if (addR == r) {
                                return true;
                            }
                        }
                        return false;
                    };
                    for (auto* arma : armo->armorAddons) {
                        if (matchesRace(arma, targetRace)) {
                            return arma;
                        }
                    }
                    if (allowChildArmorParent &&
                        targetRace->armorParentRace &&
                        IsEffectiveChildRace(targetRace->armorParentRace)) {
                        for (auto* arma : armo->armorAddons) {
                            if (matchesRace(arma, targetRace->armorParentRace)) {
                                return arma;
                            }
                        }
                    }
                }
                return nullptr;
            };
            auto findMatchingBodyArma = [&](const State::PluginFormRef& outfitRef) -> RE::TESObjectARMA* {
                return findMatchingBodyArmaForOutfit(
                    ResolvePluginForm<RE::BGSOutfit>(outfitRef), /*allowChildArmorParent=*/true);
            };

            std::vector<std::uint8_t> headNifBytes;
            if (auto* facePart = targetRace->GetHeadPartByType(RE::BGSHeadPart::HeadPartType::kFace, reSex);
                facePart && facePart->model.c_str() != nullptr && facePart->model.c_str()[0] != '\0') {
                (void)ReadVfsFileBytes(BuildMeshVfsPath(facePart->model.c_str()), headNifBytes);
            }
            std::vector<std::uint8_t> bodyNifBytes;
            if (targetRace->skin) {
                for (auto* arma : targetRace->skin->armorAddons) {
                    if (arma && arma->HasPartOf(Slot::kBody) &&
                        arma->bipedModels[sexIdx].model.c_str() != nullptr &&
                        arma->bipedModels[sexIdx].model.c_str()[0] != '\0') {
                        if (ReadVfsFileBytes(
                                BuildMeshVfsPath(arma->bipedModels[sexIdx].model.c_str()), bodyNifBytes)) {
                            break;
                        }
                    }
                }
            }

            RE::TESObjectARMA* refArma = findMatchingBodyArma(candidates.front());
            const bool refCoversLimbs =
                refArma && refArma->HasPartOf(Slot::kForearms) && refArma->HasPartOf(Slot::kCalves);

            for (const auto& candRef : candidates) {
                RE::TESObjectARMA* arma = findMatchingBodyArma(candRef);
                if (!arma) {
                    continue;
                }
                if (refCoversLimbs &&
                    (!arma->HasPartOf(Slot::kForearms) || !arma->HasPartOf(Slot::kCalves))) {
                    continue;
                }
                const char* rawModel = arma->bipedModels[sexIdx].model.c_str();
                if (rawModel != nullptr && rawModel[0] != '\0' &&
                    (!headNifBytes.empty() || !bodyNifBytes.empty())) {
                    std::vector<std::uint8_t> outfitNifBytes;
                    if (ReadVfsFileBytes(BuildMeshVfsPath(rawModel), outfitNifBytes) &&
                        !Core::IsChildOutfitMeshCompatible(outfitNifBytes, headNifBytes, bodyNifBytes)) {
                        continue;
                    }
                }
                childOutfits.push_back(candRef);
            }

            // Modded child races (e.g. BeastHHBB, Fertility Mode Mer/Beast child races) often ship
            // their own body meshes and race-specific day outfits rather than patching vanilla
            // ClothesChild01..05 ARMAs. Discover race-native day outfits worn by non-dynamic NPCs
            // of the same race / plugin+macroGroup so they neither spawn naked nor fall back to
            // mismatched human child torsos with neck gaps.
            if (childOutfits.empty() && dh != nullptr) {
                auto vfsMeshExists = [](std::string_view rawModel) {
                    if (rawModel.empty()) {
                        return false;
                    }
                    const std::string vfsPath = BuildMeshVfsPath(rawModel);
                    if (vfsPath.empty()) {
                        return false;
                    }
                    std::array<std::uint8_t, 16u> hdr{};
                    std::size_t readBytes = 0u;
                    std::size_t totalBytes = 0u;
                    return ReadVfsFileHeaderAndTotalSize(vfsPath, hdr, readBytes, totalBytes) &&
                           totalBytes > 16u;
                };
                auto hasCompleteWeightSliderPair = [&](const RE::TESObjectARMA* arma) {
                    if (!arma) {
                        return false;
                    }
                    const char* rawModel = arma->bipedModels[sexIdx].model.c_str();
                    if (!rawModel || rawModel[0] == '\0' || !vfsMeshExists(rawModel)) {
                        return false;
                    }
                    if (arma->data.modelRange[sexIdx] == 0) {
                        return true;
                    }
                    const std::string_view sv(rawModel);
                    if (sv.size() >= 6u &&
                        (HeadPartPoolIndexer::EqualsCaseInsensitive(sv.substr(sv.size() - 6u), "_0.nif") ||
                         HeadPartPoolIndexer::EqualsCaseInsensitive(sv.substr(sv.size() - 6u), "_1.nif"))) {
                        std::string paired(sv);
                        paired[paired.size() - 5u] = (paired[paired.size() - 5u] == '0') ? '1' : '0';
                        return vfsMeshExists(paired);
                    }
                    return true;
                };
                auto outfitHasHeadwear = [](const RE::BGSOutfit* outfit) noexcept {
                    if (!outfit) {
                        return false;
                    }
                    for (const auto* item : outfit->outfitItems) {
                        const auto* armo = item ? item->As<RE::TESObjectARMO>() : nullptr;
                        if (armo &&
                            (armo->HasPartOf(Slot::kHead) ||
                             armo->HasPartOf(Slot::kHair) ||
                             armo->HasPartOf(Slot::kLongHair) ||
                             armo->HasPartOf(Slot::kCirclet))) {
                            return true;
                        }
                    }
                    return false;
                };

                std::unordered_set<const RE::BGSOutfit*> observedSleepOutfits;
                for (const auto* npc : dh->GetFormArray<RE::TESNPC>()) {
                    if (npc && !npc->IsDeleted() && !npc->IsDynamicForm() && npc->sleepOutfit) {
                        observedSleepOutfits.insert(npc->sleepOutfit);
                    }
                }
                auto isSleepOutfit = [&](const RE::BGSOutfit* outfit) noexcept {
                    if (!outfit) {
                        return true;
                    }
                    if (observedSleepOutfits.contains(outfit)) {
                        return true;
                    }
                    const char* edid = outfit->GetFormEditorID();
                    return edid != nullptr &&
                           HeadPartPoolIndexer::ContainsCaseInsensitive(edid, "sleep");
                };

                struct ModOutfitCandidate {
                    State::PluginFormRef ref{};
                    bool hasHeadwear{ false };
                    bool completeWeightPair{ true };
                };
                std::vector<ModOutfitCandidate> modCandidates;
                auto considerModOutfit = [&](RE::BGSOutfit* outfit, bool allowChildArmorParent) {
                    if (!outfit || outfit->IsDeleted() || isSleepOutfit(outfit)) {
                        return;
                    }
                    auto* arma = findMatchingBodyArmaForOutfit(outfit, allowChildArmorParent);
                    if (!arma) {
                        return;
                    }
                    const char* rawModel = arma->bipedModels[sexIdx].model.c_str();
                    if (!rawModel || rawModel[0] == '\0' || !vfsMeshExists(rawModel)) {
                        return;
                    }
                    auto ref = MakePluginFormRef(outfit);
                    if (ref.IsEmpty()) {
                        return;
                    }
                    const bool exists = std::ranges::any_of(modCandidates, [&](const auto& c) {
                        return c.ref == ref;
                    });
                    if (!exists) {
                        modCandidates.push_back(ModOutfitCandidate{
                            .ref = std::move(ref),
                            .hasHeadwear = outfitHasHeadwear(outfit),
                            .completeWeightPair = hasCompleteWeightSliderPair(arma)
                        });
                    }
                };

                const RE::TESFile* targetOriginFile = targetRace->GetFile(0);
                const std::string targetStem = ClassifyChildRaceStemForHydrator(targetRace);
                const Core::MortalMacroGroup targetGroup = Core::ClassifyMortalMacroGroup(
                    targetStem, targetRace->GetFormEditorID() ? targetRace->GetFormEditorID() : "");

                for (const auto* npc : dh->GetFormArray<RE::TESNPC>()) {
                    if (!npc || npc->IsDeleted() || npc->IsDynamicForm() || !npc->race ||
                        !npc->defaultOutfit) {
                        continue;
                    }
                    if (const auto* defFile = npc->GetFile(0);
                        defFile && HeadPartPoolIndexer::EqualsCaseInsensitive(defFile->GetFilename(), "DPF.esp")) {
                        continue;
                    }
                    if (npc->race == targetRace) {
                        considerModOutfit(npc->defaultOutfit, /*allowChildArmorParent=*/true);
                    } else if (targetOriginFile != nullptr &&
                               npc->race->GetFile(0) == targetOriginFile &&
                               IsEffectiveChildRace(npc->race)) {
                        const std::string npcStem = ClassifyChildRaceStemForHydrator(npc->race);
                        const Core::MortalMacroGroup npcGroup = Core::ClassifyMortalMacroGroup(
                            npcStem, npc->race->GetFormEditorID() ? npc->race->GetFormEditorID() : "");
                        if (npcGroup == targetGroup) {
                            considerModOutfit(npc->defaultOutfit, /*allowChildArmorParent=*/false);
                        }
                    }
                }

                if (modCandidates.empty() && targetOriginFile != nullptr) {
                    const RE::TESFile* targetWinFile = targetRace->GetFile();
                    for (auto* outfit : dh->GetFormArray<RE::BGSOutfit>()) {
                        if (!outfit || outfit->IsDeleted()) {
                            continue;
                        }
                        if (outfit->GetFile(0) == targetOriginFile ||
                            (targetWinFile != nullptr && outfit->GetFile() == targetWinFile)) {
                            considerModOutfit(outfit, /*allowChildArmorParent=*/false);
                        }
                    }
                }

                if (!modCandidates.empty()) {
                    const bool anyHatless = std::ranges::any_of(modCandidates, [](const auto& c) {
                        return !c.hasHeadwear;
                    });
                    if (anyHatless) {
                        std::erase_if(modCandidates, [](const auto& c) { return c.hasHeadwear; });
                    }
                    const bool anyCompleteWeight = std::ranges::any_of(modCandidates, [](const auto& c) {
                        return c.completeWeightPair;
                    });
                    if (anyCompleteWeight) {
                        std::erase_if(modCandidates, [](const auto& c) { return !c.completeWeightPair; });
                    }
                    for (auto& c : modCandidates) {
                        childOutfits.push_back(std::move(c.ref));
                    }
                }
            }
        }
        if (childOutfits.empty()) {
            childOutfits.push_back({ "Skyrim.esm", kChildOutfit01FormId });
            childOutfits.push_back({ "Skyrim.esm", kChildOutfit02FormId });
            childOutfits.push_back({ "Skyrim.esm", kChildOutfit03FormId });
        }

        std::uint64_t h = spec.seed.raw() ^ 0xC411D007F175EED1ull;
        h = (h ^ (h >> 30)) * 0xBF58476D1CE4E5B9ull;
        h = (h ^ (h >> 27)) * 0x94D049BB133111EBull;
        h ^= (h >> 31);
        spec.defaultOutfitRef = childOutfits[static_cast<std::size_t>(h % childOutfits.size())];

        spec.ai.aggression = 0u;
        spec.ai.confidence = 0u;
        spec.ai.assistance = 0u;
        spec.ai.morality = 3u;
        spec.ai.isProtected = false;
        spec.ai.isEssential = true;

        spec.stats.level = 4u;
        spec.stats.calcLevelMin = 1u;
        spec.stats.calcLevelMax = 4u;
        spec.stats.autoCalcStats = true;
        spec.stats.pcLevelMult = false;
    }

    bool HydrateTesNpc(
        RE::TESNPC* targetNpc,
        const State::DynamicNpcSpec& spec,
        bool isMidSession) {
        if (!targetNpc) {
            MORWHA_LOG_ERROR("HydrateTesNpc: targetNpc is null for slotKey '{}'", spec.slotKey);
            return false;
        }

        auto* resolvedRace = ResolvePluginForm<RE::TESRace>(spec.raceRef);
        if (!resolvedRace) {
            MORWHA_LOG_ERROR(
                "HydrateTesNpc: Failed to resolve race '{}:{:06X}' for slotKey '{}'",
                spec.raceRef.plugin,
                spec.raceRef.localId,
                spec.slotKey);
            return false;
        }

        const auto* faceRelated = ResolveRaceFaceRelatedData(resolvedRace, spec.sex);
        const auto sexIdx = static_cast<std::size_t>(spec.sex);
        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        const bool smpLoaded = DpfClient::GetSingleton().IsSmpLoaded();

        Foundation::TopologyPool activeTopology =
            (spec.topology == Foundation::TopologyPool::HighPolyHead)
                ? Foundation::TopologyPool::HighPolyHead
                : Foundation::TopologyPool::Vanilla;
        if (activeTopology == Foundation::TopologyPool::HighPolyHead &&
            HeadPartPoolIndexer::GetSingleton().SelectPreferredTopology(resolvedRace, spec.sex) !=
                Foundation::TopologyPool::HighPolyHead) {
            MORWHA_LOG_WARN(
                "HydrateTesNpc: High Poly Head requested for {:08X} ('{}') but HPH pool unavailable; downgrading to Vanilla topology",
                targetNpc->GetFormID(),
                spec.slotKey);
            activeTopology = Foundation::TopologyPool::Vanilla;
        }

        // Resolve optional baseline adult preset without touching factions/packages/templates.
        RE::TESNPC* baselineNpc = ResolvePluginForm<RE::TESNPC>(spec.templateNpcRef);
        if (!baselineNpc && faceRelated && faceRelated->presetNPCs) {
            for (auto* cand : *faceRelated->presetNPCs) {
                if (cand) {
                    baselineNpc = cand;
                    break;
                }
            }
        }

        if (baselineNpc &&
            (baselineNpc->boundData.boundMin.x != 0 || baselineNpc->boundData.boundMax.z != 0)) {
            targetNpc->boundData = baselineNpc->boundData;
        } else {
            targetNpc->boundData.boundMin = RE::NiNPShortPoint3{ -22, -14, 0 };
            targetNpc->boundData.boundMax = RE::NiNPShortPoint3{ 22, 14, 128 };
        }

        // Snapshot any externally distributed (e.g. SPID / RSV / SkyPatcher / OBody) WNAM skin on
        // same-race & same-sex re-hydration BEFORE mutating actorBaseFlags and race so RerollMortal
        // and UpdateMortal do not wipe body skins back to race default while NiOverride head spells remain.
        auto& accessoryCatalog = ChimeraAccessoryCatalog::GetSingleton();
        auto& hybridSkinService = HybridSkinService::GetSingleton();
        const RE::TESRace* const prevRace = targetNpc->race;
        const bool prevIsFemale = targetNpc->IsFemale();
        const bool wantFemale = (spec.sex == Foundation::Sex::Female);
        const bool resolvedRaceIsChild = IsEffectiveChildRace(resolvedRace);
        if (spec.ageBracket == Foundation::AgeBracket::Child && !resolvedRaceIsChild) {
            MORWHA_LOG_WARN(
                "HydrateTesNpc: Ignoring mismatched AgeBracket::Child on non-child race {:08X} ('{}') for {:08X} ('{}')",
                resolvedRace->GetFormID(),
                resolvedRace->GetFormEditorID() ? resolvedRace->GetFormEditorID() : "",
                targetNpc->GetFormID(),
                spec.slotKey);
        }
        const bool isChildNpc = resolvedRaceIsChild;
        const Foundation::AgeBracket effectiveAgeBracket =
            (!isChildNpc && spec.ageBracket == Foundation::AgeBracket::Child)
                ? Foundation::AgeBracket::YoungAdult
                : spec.ageBracket;
        RE::TESObjectARMO* preservedExternalSkin = nullptr;
        if (prevRace == resolvedRace && prevIsFemale == wantFemale && targetNpc->skin != nullptr &&
            !accessoryCatalog.IsRuntimeChimeraSkin(targetNpc->skin) &&
            !hybridSkinService.IsRuntimeHybridSkinArmor(targetNpc->skin) &&
            !IsRuntimeTailFixSkin(targetNpc->skin) &&
            !IsRuntimeSanitizedMortalSkin(targetNpc->skin) &&
            !(isChildNpc && HasPelvisSlotOrTngKeyword(targetNpc->skin)) &&
            !(spec.beastTailKind == State::BeastTailKind::None &&
              HasUnwantedHumanoidTailAddon(targetNpc->skin, resolvedRace))) {
            preservedExternalSkin = targetNpc->skin;
        }

        // Core TESActorBaseData: explicitly clear kRespawn and template flags.
        targetNpc->actorData.actorBaseFlags = RE::ACTOR_BASE_DATA::Flag::kUnique;
        if (spec.stats.autoCalcStats) {
            targetNpc->actorData.actorBaseFlags.set(RE::ACTOR_BASE_DATA::Flag::kAutoCalcStats);
        }
        if (spec.stats.pcLevelMult) {
            targetNpc->actorData.actorBaseFlags.set(RE::ACTOR_BASE_DATA::Flag::kPCLevelMult);
        }
        if (spec.ai.isProtected) {
            targetNpc->actorData.actorBaseFlags.set(RE::ACTOR_BASE_DATA::Flag::kProtected);
        }
        if (spec.ai.isEssential) {
            targetNpc->actorData.actorBaseFlags.set(RE::ACTOR_BASE_DATA::Flag::kEssential);
        }
        if (spec.sex == Foundation::Sex::Female) {
            targetNpc->actorData.actorBaseFlags.set(RE::ACTOR_BASE_DATA::Flag::kFemale);
        }
        targetNpc->actorData.actorBaseFlags.reset(
            RE::ACTOR_BASE_DATA::Flag::kRespawn,
            RE::ACTOR_BASE_DATA::Flag::kIsChargenFacePreset,
            RE::ACTOR_BASE_DATA::Flag::kUsesTemplate,
            RE::ACTOR_BASE_DATA::Flag::kCalcForAllTemplates,
            RE::ACTOR_BASE_DATA::Flag::kSimpleActor);
        targetNpc->actorData.magickaOffset = 0;
        targetNpc->actorData.staminaOffset = 0;
        targetNpc->actorData.level = spec.stats.level;
        targetNpc->actorData.calcLevelMin = spec.stats.calcLevelMin;
        targetNpc->actorData.calcLevelMax = spec.stats.calcLevelMax;
        targetNpc->actorData.speedMult = 100;
        targetNpc->actorData.baseDisposition = 35;
        targetNpc->actorData.templateUseFlags = RE::ACTOR_BASE_DATA::TEMPLATE_USE_FLAG::kNone;
        targetNpc->actorData.healthOffset = 0;
        targetNpc->actorData.bleedoutOverride = 0;
        targetNpc->baseTemplateForm = nullptr;

        // Race, voice, class, combat style, outfit, skin, keywords.
        targetNpc->race = resolvedRace;
        targetNpc->originalRace = resolvedRace;
        targetNpc->faceNPC = nullptr;

        RE::NiPointer<RE::BGSAttackDataMap> attackMap = resolvedRace->attackDataMap;
        if (!attackMap && resolvedRace->morphRace) {
            attackMap = resolvedRace->morphRace->attackDataMap;
        }
        if (!attackMap && resolvedRace->armorParentRace) {
            attackMap = resolvedRace->armorParentRace->attackDataMap;
        }
        if (!attackMap && baselineNpc) {
            attackMap = baselineNpc->attackDataMap;
        }
        if (!attackMap && dataHandler) {
            if (auto* defaultRace = dataHandler->LookupForm<RE::TESRace>(kDefaultRaceFormId, "Skyrim.esm")) {
                attackMap = defaultRace->attackDataMap;
            }
        }
        if (!attackMap) {
            MORWHA_LOG_ERROR(
                "HydrateTesNpc: Failed to resolve BGSAttackDataMap for {:08X} ('{}', race={:08X})",
                targetNpc->GetFormID(),
                spec.slotKey,
                resolvedRace->GetFormID());
            return false;
        }
        targetNpc->attackDataMap = attackMap;

        RE::BGSVoiceType* voice = ResolvePluginForm<RE::BGSVoiceType>(spec.voiceTypeRef);
        if (!isChildNpc && voice != nullptr) {
            if (const auto* vtFile = voice->GetFile(0);
                vtFile &&
                HeadPartPoolIndexer::EqualsCaseInsensitive(vtFile->GetFilename(), "Skyrim.esm")) {
                const std::uint32_t vtLocal = voice->GetLocalFormID();
                if (vtLocal == kMaleChildVoiceFormId || vtLocal == kFemaleChildVoiceFormId) {
                    voice = nullptr;
                } else if (vtLocal == 0x013AD2u || vtLocal == 0x013AD3u ||
                           vtLocal == 0x013ADCu || vtLocal == 0x013ADDu) {
                    const auto raceGroup = ResolveRaceGroup(resolvedRace);
                    bool usesRacialBeastVoice =
                        (raceGroup == Core::RaceGroup::Khajiit ||
                         raceGroup == Core::RaceGroup::Argonian);
                    if (!usesRacialBeastVoice && sexIdx < RE::SEXES::kTotal) {
                        if (const auto* defVt = resolvedRace->defaultVoiceTypes[sexIdx];
                            defVt && defVt->GetFile(0) &&
                            HeadPartPoolIndexer::EqualsCaseInsensitive(
                                defVt->GetFile(0)->GetFilename(), "Skyrim.esm")) {
                            const std::uint32_t defLocal = defVt->GetLocalFormID();
                            usesRacialBeastVoice = (defLocal >= 0x013AECu && defLocal <= 0x013AEFu);
                        }
                    }
                    if (usesRacialBeastVoice) {
                        voice = nullptr;
                    }
                }
            }
        }
        if (!voice) {
            voice = ResolveVoiceTypeForAgeAndRace(
                resolvedRace, spec.sex, effectiveAgeBracket, spec.seed);
        }
        if (!voice && IsVoiceTypeSexCompatible(resolvedRace->defaultVoiceTypes[sexIdx], spec.sex)) {
            voice = resolvedRace->defaultVoiceTypes[sexIdx];
        }
        if (!voice && baselineNpc && IsVoiceTypeSexCompatible(baselineNpc->voiceType, spec.sex)) {
            voice = baselineNpc->voiceType;
        }
        targetNpc->voiceType = voice;

        RE::TESClass* npcClass = ResolvePluginForm<RE::TESClass>(spec.npcClassRef);
        if (!isChildNpc && npcClass != nullptr) {
            if (const auto* clFile = npcClass->GetFile(0);
                clFile &&
                HeadPartPoolIndexer::EqualsCaseInsensitive(clFile->GetFilename(), "Skyrim.esm") &&
                npcClass->GetLocalFormID() == kChildClassFormId) {
                npcClass = nullptr;
            }
        }
        if (!npcClass && dataHandler) {
            npcClass = dataHandler->LookupForm<RE::TESClass>(
                isChildNpc ? kChildClassFormId : kCitizenClassFormId, "Skyrim.esm");
        }
        if (!npcClass && baselineNpc) {
            npcClass = baselineNpc->npcClass;
        }
        targetNpc->npcClass = npcClass;

        RE::TESCombatStyle* combatStyle = ResolvePluginForm<RE::TESCombatStyle>(spec.combatStyleRef);
        if (!combatStyle && dataHandler) {
            combatStyle = dataHandler->LookupForm<RE::TESCombatStyle>(kDefaultCombatStyleFormId, "Skyrim.esm");
        }
        if (!combatStyle && baselineNpc) {
            combatStyle = baselineNpc->combatStyle;
        }
        targetNpc->combatStyle = combatStyle;

        RE::BGSOutfit* outfit = ResolvePluginForm<RE::BGSOutfit>(spec.defaultOutfitRef);
        if (!outfit && dataHandler) {
            outfit = dataHandler->LookupForm<RE::BGSOutfit>(
                isChildNpc ? kChildOutfit01FormId : kFarmClothesOutfitFormId, "Skyrim.esm");
        }
        if (!outfit && baselineNpc) {
            outfit = baselineNpc->defaultOutfit;
        }
        targetNpc->defaultOutfit = outfit;
        targetNpc->sleepOutfit = ResolvePluginForm<RE::BGSOutfit>(spec.sleepOutfitRef);
        targetNpc->crimeFaction = ResolvePluginForm<RE::TESFaction>(spec.crimeFactionRef);
        accessoryCatalog.RecordNpcChimeraState(
            targetNpc->GetFormID(), resolvedRace, spec.sex, spec.beastTailKind, spec.hybridSkinId);

        RE::TESObjectARMO* const effectiveBaseSkin =
            preservedExternalSkin ? preservedExternalSkin : resolvedRace->skin;
        if (spec.hybridSkinId.empty()) {
            if (auto* customSkin = accessoryCatalog.GetOrCreateChimeraSkinArmor(
                    effectiveBaseSkin, resolvedRace, spec.beastTailKind)) {
                targetNpc->skin = customSkin;
                targetNpc->farSkin = nullptr;
            } else if (auto* tailFixedSkin = GetOrCreateRaceSkinWithPreferredDirectTail(
                           effectiveBaseSkin, resolvedRace)) {
                targetNpc->skin = tailFixedSkin;
                targetNpc->farSkin = nullptr;
            } else if (effectiveBaseSkin != nullptr &&
                       ((isChildNpc && HasPelvisSlotOrTngKeyword(effectiveBaseSkin)) ||
                        (spec.beastTailKind == State::BeastTailKind::None &&
                         HasUnwantedHumanoidTailAddon(effectiveBaseSkin, resolvedRace)))) {
                targetNpc->skin = GetOrCreateSanitizedMortalSkin(effectiveBaseSkin, resolvedRace);
                targetNpc->farSkin = nullptr;
            } else if (preservedExternalSkin != nullptr) {
                targetNpc->skin = preservedExternalSkin;
                targetNpc->farSkin = nullptr;
            } else if (resolvedRace->skin != nullptr) {
                targetNpc->skin = nullptr;
                targetNpc->farSkin = nullptr;
            } else if (baselineNpc) {
                targetNpc->skin = baselineNpc->skin;
                targetNpc->farSkin = baselineNpc->farSkin;
            } else {
                targetNpc->skin = nullptr;
                targetNpc->farSkin = nullptr;
            }
        } else {
            targetNpc->skin = nullptr;
            targetNpc->farSkin = nullptr;
        }

        if (dataHandler) {
            if (auto* actorTypeKw = dataHandler->LookupForm<RE::BGSKeyword>(
                    kActorTypeNpcKeywordFormId, "Skyrim.esm")) {
                if (!targetNpc->HasKeyword(actorTypeKw)) {
                    targetNpc->AddKeyword(actorTypeKw);
                }
            }
        }
        // Opt custom hybrid-skinned / beast-toothed chimeras out of Racial Skin Variance's SPID
        // head-texture & teeth override spells (-RSVignore) so RSV does not replace MORWHA_HybFace_*
        // or sharp beast mouth textures via NiOverride 0.1-1.0s after spawn.
        if (auto* rsvIgnoreKw = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("RSVignore")) {
            const bool wantRsvIgnore =
                !spec.hybridSkinId.empty() || spec.beastTeethKind != State::BeastTeethKind::None;
            if (wantRsvIgnore) {
                if (!targetNpc->HasKeyword(rsvIgnoreKw)) {
                    targetNpc->AddKeyword(rsvIgnoreKw);
                }
            } else if (targetNpc->HasKeyword(rsvIgnoreKw)) {
                targetNpc->RemoveKeyword(rsvIgnoreKw);
            }
        }
        SyncNpcChildSafetyGuards(targetNpc, isChildNpc, dataHandler);
        SyncNpcAgeCompatibilityKeywords(targetNpc, spec);
        MortalHeritageKeywordService::GetSingleton().SyncNpcHeritageKeywords(
            targetNpc, spec, resolvedRace);

        // AI disposition and skill/attribute values.
        std::memset(&targetNpc->aiData, 0, sizeof(targetNpc->aiData));
        targetNpc->SetAggressionLevel(
            static_cast<RE::ACTOR_AGGRESSION>(std::min<std::uint8_t>(3u, spec.ai.aggression)));
        targetNpc->SetConfidenceLevel(
            static_cast<RE::ACTOR_CONFIDENCE>(std::min<std::uint8_t>(4u, spec.ai.confidence)));
        targetNpc->SetAssistanceLevel(
            static_cast<RE::ACTOR_ASSISTANCE>(std::min<std::uint8_t>(2u, spec.ai.assistance)));
        const std::uint8_t moral = std::min<std::uint8_t>(3u, spec.ai.morality);
        targetNpc->aiData.morality1 = (moral & 1u) != 0u;
        targetNpc->aiData.morality2 = (moral & 2u) != 0u;
        targetNpc->aiData.energyLevel2 = true;
        targetNpc->aiData.energyLevel5 = true;
        targetNpc->aiData.energyLevel6 = true;

        for (std::size_t sIdx = 0; sIdx < State::kNpcSkillCount; ++sIdx) {
            targetNpc->playerSkills.values[sIdx] = spec.stats.skills[sIdx];
            targetNpc->playerSkills.offsets[sIdx] = 0;
        }
        targetNpc->playerSkills.health = spec.stats.health;
        targetNpc->playerSkills.magicka = spec.stats.magicka;
        targetNpc->playerSkills.stamina = spec.stats.stamina;
        targetNpc->playerSkills.farawayModelDistance =
            baselineNpc ? baselineNpc->playerSkills.farawayModelDistance : 0.0f;

        // Perks, base spells, and factions.
        if (targetNpc->perks) {
            RE::free(targetNpc->perks);
            targetNpc->perks = nullptr;
            targetNpc->perkCount = 0;
        }
        if (!spec.perkRefs.empty()) {
            std::vector<RE::BGSPerk*> resolvedPerks;
            resolvedPerks.reserve(spec.perkRefs.size());
            for (const auto& pkRef : spec.perkRefs) {
                if (auto* pk = ResolvePluginForm<RE::BGSPerk>(pkRef);
                    pk && !pk->IsDeleted() &&
                    std::ranges::find(resolvedPerks, pk) == resolvedPerks.end()) {
                    resolvedPerks.push_back(pk);
                }
            }
            if (!resolvedPerks.empty()) {
                auto* perkArr = RE::calloc<RE::PerkRankData>(resolvedPerks.size());
                if (perkArr) {
                    for (std::size_t i = 0; i < resolvedPerks.size(); ++i) {
                        perkArr[i].perk = resolvedPerks[i];
                        perkArr[i].currentRank = 1;
                    }
                    targetNpc->perks = perkArr;
                    targetNpc->perkCount = static_cast<std::uint32_t>(resolvedPerks.size());
                }
            }
        }

        if (targetNpc->actorEffects && targetNpc->actorEffects->spells) {
            RE::free(targetNpc->actorEffects->spells);
            targetNpc->actorEffects->spells = nullptr;
            targetNpc->actorEffects->numSpells = 0;
        }
        if (!spec.spellRefs.empty()) {
            std::vector<RE::SpellItem*> resolvedSpells;
            resolvedSpells.reserve(spec.spellRefs.size());
            for (const auto& spRef : spec.spellRefs) {
                if (auto* sp = ResolvePluginForm<RE::SpellItem>(spRef);
                    sp && !sp->IsDeleted() &&
                    std::ranges::find(resolvedSpells, sp) == resolvedSpells.end()) {
                    resolvedSpells.push_back(sp);
                }
            }
            if (!resolvedSpells.empty()) {
                if (!targetNpc->actorEffects) {
                    targetNpc->actorEffects = new RE::TESSpellList::SpellData();
                }
                if (targetNpc->actorEffects) {
                    (void)targetNpc->actorEffects->AddSpells(resolvedSpells);
                }
            }
        }

        targetNpc->factions.clear();
        for (const auto& facSpec : spec.factions) {
            if (auto* fac = ResolvePluginForm<RE::TESFaction>(facSpec.factionRef);
                fac && !fac->IsDeleted()) {
                targetNpc->factions.push_back(RE::FACTION_RANK{ fac, facSpec.rank });
            }
        }
        if (isChildNpc) {
            if (auto* sosExcludeFac = LookupSosExcludeFaction(dataHandler)) {
                const bool alreadyPresent = std::ranges::any_of(
                    targetNpc->factions,
                    [&](const RE::FACTION_RANK& fr) { return fr.faction == sosExcludeFac; });
                if (!alreadyPresent) {
                    targetNpc->factions.push_back(RE::FACTION_RANK{ sosExcludeFac, 0 });
                }
            }
        }

        targetNpc->SetFullName(spec.displayName.empty() ? "Mortal" : spec.displayName.c_str());
        targetNpc->shortName = "";
        targetNpc->height = spec.height;
        targetNpc->weight = spec.weight;
        targetNpc->soundLevel = RE::SOUND_LEVEL::kNormal;

        // Allocate an exclusively owned FaceData on Skyrim's heap (no TES_HEAP_REDEFINE_NEW on FaceData).
        // Detach any pre-existing unowned pointer without freeing it in case DPF shallow-copied a shared
        // template FaceData* across multiple dynamic TESNPCs.
        {
            std::lock_guard lock(g_ownedNpcSuballocMutex);
            auto& owned = g_ownedNpcSuballocs[targetNpc->GetFormID()];
            if (!targetNpc->faceData || owned.faceData != targetNpc->faceData) {
                if (targetNpc->faceData != nullptr) {
                    if (owned.faceData != nullptr) {
                        MORWHA_LOG_WARN(
                            "HydrateTesNpc: Detached externally overwritten FaceData {:p} on {:08X} ('{}'); allocating dedicated buffer",
                            static_cast<const void*>(targetNpc->faceData),
                            targetNpc->GetFormID(),
                            spec.slotKey);
                    } else {
                        MORWHA_LOG_DEBUG(
                            "HydrateTesNpc: Detached initial default FaceData {:p} on {:08X} ('{}'); allocating dedicated buffer",
                            static_cast<const void*>(targetNpc->faceData),
                            targetNpc->GetFormID(),
                            spec.slotKey);
                    }
                }
                targetNpc->faceData = RE::calloc<RE::TESNPC::FaceData>(1);
                owned.faceData = targetNpc->faceData;
            }
        }
        if (!targetNpc->faceData) {
            MORWHA_LOG_ERROR("HydrateTesNpc: Failed to allocate FaceData for {:08X}", targetNpc->GetFormID());
            return false;
        }
        Foundation::FaceMorphVector sanitizedMorphs = spec.faceMorphs;
        const bool staticChildHead =
            IsEffectiveChildRace(resolvedRace) &&
            !ChildRaceCatalog::GetSingleton().HasDynamicChargenTri(resolvedRace, spec.sex);
        if (staticChildHead) {
            sanitizedMorphs = Foundation::FaceMorphVector{};
            for (auto& p : sanitizedMorphs.parts) {
                p = Foundation::kUnusedFacePartPreset;
            }
        } else {
            RE::TESRace* secondaryRace = nullptr;
            if (!isChildNpc && !spec.secondaryRaceRef.IsEmpty()) {
                if (auto* rawSec = ResolvePluginForm<RE::TESRace>(spec.secondaryRaceRef)) {
                    secondaryRace = UnwrapToPlayableSynthesisRace(rawSec, spec.sex, /*allowChildRace=*/false);
                    if (!secondaryRace && !IsEffectiveChildRace(rawSec)) {
                        secondaryRace = rawSec;
                    }
                    if (secondaryRace == resolvedRace) {
                        secondaryRace = nullptr;
                    }
                }
            }
            if (isChildNpc &&
                spec.topology == Foundation::TopologyPool::HighPolyHead &&
                activeTopology == Foundation::TopologyPool::Vanilla &&
                TriProjectorCache::GetSingleton().GetJuvenileHeadRigKind(
                    resolvedRace, spec.sex, activeTopology) == Core::JuvenileHeadRigKind::AdultDerived) {
                sanitizedMorphs.morphs[7] = std::clamp(sanitizedMorphs.morphs[7], -0.06f, 0.06f);
                sanitizedMorphs.morphs[8] = std::clamp(sanitizedMorphs.morphs[8], -0.06f, 0.08f);
                sanitizedMorphs.morphs[17] = std::clamp(sanitizedMorphs.morphs[17], -0.03f, 0.02f);
            }
            const bool allowSharedTri =
                isChildNpc || (spec.donorMode == Foundation::DonorMode::TwoDonorOffspring);
            SanitizeFaceMorphPartsForRace(
                sanitizedMorphs,
                resolvedRace,
                spec.sex,
                faceRelated,
                secondaryRace,
                allowSharedTri);
            const auto allowedEyes = CollectAllowedMorphPresets(
                resolvedRace,
                spec.sex,
                faceRelated,
                2u,
                secondaryRace,
                allowSharedTri);
            const auto allowedMouth = CollectAllowedMorphPresets(
                resolvedRace, spec.sex, faceRelated, 3u, secondaryRace, false);
            TriProjectorCache::GetSingleton().EnforceOrbitalClearanceForTarget(
                resolvedRace,
                spec.sex,
                activeTopology,
                sanitizedMorphs,
                allowedEyes,
                allowedMouth,
                isChildNpc);
        }
        for (std::size_t i = 0; i < Foundation::kVanillaFaceMorphCount; ++i) {
            targetNpc->faceData->morphs[i] = sanitizedMorphs.morphs[i];
        }
        for (std::size_t slot = 0; slot < RE::TESNPC::FaceData::Parts::kTotal; ++slot) {
            const std::int32_t presetVal = sanitizedMorphs.parts[slot];
            if (slot == RE::TESNPC::FaceData::Parts::kUnknown ||
                presetVal == Foundation::kUnusedFacePartPreset || presetVal < 0) {
                targetNpc->faceData->parts[slot] = RE::TESNPC::FaceData::kDefault;
            } else {
                targetNpc->faceData->parts[slot] = presetVal;
            }
        }

        // Rebuild headParts cleanly with one part per HeadPartType + topology-matched fallbacks.
        if (targetNpc->headParts) {
            RE::free(targetNpc->headParts);
            targetNpc->headParts = nullptr;
            targetNpc->numHeadParts = 0;
        }
        std::array<RE::BGSHeadPart*, static_cast<std::size_t>(RE::BGSHeadPart::HeadPartType::kTotal)> selectedParts{};
        std::vector<RE::BGSHeadPart*> extendedParts;
        const bool allowCrossRaceCompatibleParts =
            (spec.donorMode == Foundation::DonorMode::TwoDonorOffspring) ||
            !spec.secondaryRaceRef.IsEmpty() ||
            (spec.chimeraTier > 0u);
        for (const auto& hpRef : spec.headParts) {
            auto* part = ResolvePluginForm<RE::BGSHeadPart>(hpRef);
            if (!part) {
                continue;
            }
            if (!IsHeadPartAllowedForHydration(
                    part,
                    resolvedRace,
                    spec.sex,
                    activeTopology,
                    smpLoaded,
                    allowCrossRaceCompatibleParts)) {
                MORWHA_LOG_DEBUG(
                    "HydrateTesNpc: Dropped out-of-pool persisted headPart {:08X} ('{}') on {:08X}",
                    part->GetFormID(),
                    part->GetFormEditorID() ? part->GetFormEditorID() : "",
                    targetNpc->GetFormID());
                continue;
            }
            const auto typeIdx = static_cast<std::size_t>(part->type.get());
            if (typeIdx < selectedParts.size()) {
                if (selectedParts[typeIdx] == nullptr) {
                    selectedParts[typeIdx] = part;
                }
            } else if (std::ranges::find(extendedParts, part) == extendedParts.end()) {
                extendedParts.push_back(part);
            }
        }
        const std::array<RE::BGSHeadPart::HeadPartType, 5> requiredTypes = {
            RE::BGSHeadPart::HeadPartType::kFace,
            RE::BGSHeadPart::HeadPartType::kMisc,
            RE::BGSHeadPart::HeadPartType::kEyes,
            RE::BGSHeadPart::HeadPartType::kHair,
            RE::BGSHeadPart::HeadPartType::kEyebrows
        };
        for (const auto reqType : requiredTypes) {
            const auto idx = static_cast<std::size_t>(reqType);
            if (!selectedParts[idx]) {
                selectedParts[idx] = FindFallbackHeadPart(
                    reqType, activeTopology, baselineNpc, resolvedRace, faceRelated, spec.sex, smpLoaded);
            }
        }
        const auto eyesIdx = static_cast<std::size_t>(RE::BGSHeadPart::HeadPartType::kEyes);
        if (IsEffectiveChildRace(resolvedRace) && selectedParts[eyesIdx] != nullptr) {
            RE::BGSHeadPart* canonChildEye = FindFallbackHeadPart(
                RE::BGSHeadPart::HeadPartType::kEyes,
                activeTopology,
                baselineNpc,
                resolvedRace,
                faceRelated,
                spec.sex,
                smpLoaded);
            if (canonChildEye != nullptr &&
                selectedParts[eyesIdx] != canonChildEye &&
                !HeadPartPoolIndexer::HaveCompatibleEyeGeometry(selectedParts[eyesIdx], canonChildEye)) {
                if (auto* childEyeClone = accessoryCatalog.GetOrCreateChildEyeClone(
                        canonChildEye, selectedParts[eyesIdx])) {
                    selectedParts[eyesIdx] = childEyeClone;
                } else {
                    selectedParts[eyesIdx] = canonChildEye;
                }
            } else {
                selectedParts[eyesIdx] =
                    accessoryCatalog.ResolveSanitizedChildEyePart(selectedParts[eyesIdx]);
            }
        }
        const auto miscIdx = static_cast<std::size_t>(RE::BGSHeadPart::HeadPartType::kMisc);
        if (selectedParts[miscIdx]) {
            if (accessoryCatalog.IsCatalogedAccessoryMouth(selectedParts[miscIdx])) {
                if (auto* resolvedMouth = accessoryCatalog.ResolveHydratedCatalogMouthPart(selectedParts[miscIdx])) {
                    selectedParts[miscIdx] = resolvedMouth;
                }
            } else if (spec.beastTeethKind != State::BeastTeethKind::None) {
                if (auto* beastMouth = accessoryCatalog.ResolveRuntimeBeastMouthPart(
                        selectedParts[miscIdx], spec.beastTeethKind)) {
                    selectedParts[miscIdx] = beastMouth;
                }
            }
            selectedParts[miscIdx] =
                accessoryCatalog.ResolveRaceCompatibleAccessoryHeadPart(selectedParts[miscIdx], resolvedRace);
        }
        for (auto*& extPart : extendedParts) {
            extPart = accessoryCatalog.ResolveRaceCompatibleAccessoryHeadPart(extPart, resolvedRace);
        }
        if (!spec.skinAddonRefs.empty()) {
            const auto promotedHorns = accessoryCatalog.ResolvePromotedHornHeadParts(
                resolvedRace, spec.sex, spec.skinAddonRefs);
            for (auto* hornPart : promotedHorns) {
                if (!hornPart) {
                    continue;
                }
                const auto existingIt = std::ranges::find_if(
                    extendedParts, [&](const RE::BGSHeadPart* existing) {
                        return existing && existing->type == hornPart->type;
                    });
                if (existingIt == extendedParts.end()) {
                    extendedParts.push_back(hornPart);
                }
            }
        }
        const auto faceIdx = static_cast<std::size_t>(RE::BGSHeadPart::HeadPartType::kFace);

        HybridSkinService::ResolvedHybridForms resolvedHybridForms{};
        if (!spec.hybridSkinId.empty()) {
            resolvedHybridForms = hybridSkinService.ResolveHybridNpcForms(
                spec.hybridSkinId,
                effectiveBaseSkin,
                resolvedRace,
                spec.sex,
                spec.beastTailKind,
                selectedParts[faceIdx]);
            if (resolvedHybridForms.skinArmor) {
                targetNpc->skin = resolvedHybridForms.skinArmor;
                targetNpc->farSkin = nullptr;
            } else if (auto* fallbackTailSkin = accessoryCatalog.GetOrCreateChimeraSkinArmor(
                           effectiveBaseSkin, resolvedRace, spec.beastTailKind)) {
                targetNpc->skin = fallbackTailSkin;
                targetNpc->farSkin = nullptr;
            } else if (effectiveBaseSkin != nullptr &&
                       ((isChildNpc && HasPelvisSlotOrTngKeyword(effectiveBaseSkin)) ||
                        (spec.beastTailKind == State::BeastTailKind::None &&
                         HasUnwantedHumanoidTailAddon(effectiveBaseSkin, resolvedRace)))) {
                targetNpc->skin = GetOrCreateSanitizedMortalSkin(effectiveBaseSkin, resolvedRace);
                targetNpc->farSkin = nullptr;
            } else if (preservedExternalSkin != nullptr) {
                targetNpc->skin = preservedExternalSkin;
                targetNpc->farSkin = nullptr;
            }
            if (resolvedHybridForms.faceHeadPartClone) {
                selectedParts[faceIdx] = resolvedHybridForms.faceHeadPartClone;
            }
        }

        for (auto* part : selectedParts) {
            if (part) {
                targetNpc->ChangeHeadPart(part);
            }
        }
        for (auto* extPart : extendedParts) {
            if (extPart) {
                targetNpc->ChangeHeadPart(extPart);
            }
        }

        // HeadRelatedData: complexion texture set + BGSColorForm hair color.
        {
            std::lock_guard lock(g_ownedNpcSuballocMutex);
            auto& owned = g_ownedNpcSuballocs[targetNpc->GetFormID()];
            if (!targetNpc->headRelatedData || owned.headRelatedData != targetNpc->headRelatedData) {
                if (targetNpc->headRelatedData != nullptr) {
                    if (owned.headRelatedData != nullptr) {
                        MORWHA_LOG_WARN(
                            "HydrateTesNpc: Detached externally overwritten HeadRelatedData {:p} on {:08X} ('{}'); allocating dedicated buffer",
                            static_cast<const void*>(targetNpc->headRelatedData),
                            targetNpc->GetFormID(),
                            spec.slotKey);
                    } else {
                        MORWHA_LOG_DEBUG(
                            "HydrateTesNpc: Detached initial default HeadRelatedData {:p} on {:08X} ('{}'); allocating dedicated buffer",
                            static_cast<const void*>(targetNpc->headRelatedData),
                            targetNpc->GetFormID(),
                            spec.slotKey);
                    }
                }
                targetNpc->headRelatedData = new RE::TESNPC::HeadRelatedData();
                owned.headRelatedData = targetNpc->headRelatedData;
            }
        }
        RE::BGSTextureSet* faceTex = resolvedHybridForms.faceTextureSet
            ? resolvedHybridForms.faceTextureSet
            : ResolvePluginForm<RE::BGSTextureSet>(spec.faceTextureSetRef);
        if (!faceTex && faceRelated) {
            faceTex = faceRelated->defaultFaceDetailsTextureSet;
        }
        if (!faceTex && baselineNpc && baselineNpc->headRelatedData) {
            faceTex = baselineNpc->headRelatedData->faceDetails;
        }
        targetNpc->SetFaceTexture(faceTex);

        RE::BGSColorForm* hairColorForm = ResolvePluginForm<RE::BGSColorForm>(spec.hairColorFormRef);
        if (!hairColorForm && faceRelated && faceRelated->availableHairColors && !faceRelated->availableHairColors->empty()) {
            std::uint32_t bestDist = (std::numeric_limits<std::uint32_t>::max)();
            for (auto* cand : *faceRelated->availableHairColors) {
                if (!cand) {
                    continue;
                }
                const auto dist = ColorDistanceSq(spec.hairColor, ToRgbColor(cand->color));
                if (dist < bestDist) {
                    bestDist = dist;
                    hairColorForm = cand;
                }
            }
        }
        if (!hairColorForm && faceRelated) {
            hairColorForm = faceRelated->defaultHairColor;
        }
        if (!hairColorForm && baselineNpc && baselineNpc->headRelatedData) {
            hairColorForm = baselineNpc->headRelatedData->hairColor;
        }
        targetNpc->SetHairColor(hairColorForm);

        // Rebuild tintLayers on Skyrim's heap using race-resolved tintIndex and 0..100 interpolationValue.
        {
            std::lock_guard lock(g_ownedNpcSuballocMutex);
            auto& owned = g_ownedNpcSuballocs[targetNpc->GetFormID()];
            if (!targetNpc->tintLayers || owned.tintLayers != targetNpc->tintLayers) {
                if (targetNpc->tintLayers != nullptr) {
                    if (owned.tintLayers != nullptr) {
                        MORWHA_LOG_WARN(
                            "HydrateTesNpc: Detached externally overwritten tintLayers {:p} on {:08X} ('{}'); allocating dedicated array",
                            static_cast<const void*>(targetNpc->tintLayers),
                            targetNpc->GetFormID(),
                            spec.slotKey);
                    } else {
                        MORWHA_LOG_DEBUG(
                            "HydrateTesNpc: Detached initial default tintLayers {:p} on {:08X} ('{}'); allocating dedicated array",
                            static_cast<const void*>(targetNpc->tintLayers),
                            targetNpc->GetFormID(),
                            spec.slotKey);
                    }
                }
                targetNpc->tintLayers = new RE::BSTArray<RE::TESNPC::Layer*>();
                owned.tintLayers = targetNpc->tintLayers;
            } else {
                for (auto* oldLayer : *targetNpc->tintLayers) {
                    if (oldLayer) {
                        RE::free(oldLayer);
                    }
                }
                targetNpc->tintLayers->clear();
            }
        }

        bool emittedSkinTone = false;
        auto pushTintLayer = [&](std::uint16_t tintIndex, Foundation::RgbColor col, std::uint16_t interpVal) {
            auto* layer = RE::calloc<RE::TESNPC::Layer>(1);
            if (!layer) {
                return;
            }
            layer->tintColor = RE::Color(col.r, col.g, col.b, 255);
            layer->tintIndex = tintIndex;
            layer->preset = 0xFFFFu;
            layer->interpolationValue = std::min<std::uint16_t>(100u, interpVal);
            targetNpc->tintLayers->push_back(layer);
        };

        Foundation::RgbColor appliedSkinColor = spec.skinColor;
        std::uint16_t appliedSkinInterp = 100;
        const RE::TESRace::FaceRelatedData::TintAsset* appliedSkinAsset = nullptr;

        for (const auto& layerSpec : spec.tintLayers) {
            const auto* asset =
                FindRaceTintAsset(faceRelated, layerSpec.semanticType, layerSpec.explicitTintIndex);
            if (!asset) {
                continue;
            }
            if (layerSpec.semanticType == State::TintSemanticType::SkinTone) {
                appliedSkinColor = layerSpec.color;
                appliedSkinInterp = std::min<std::uint16_t>(100u, layerSpec.interpolationValue);
                appliedSkinAsset = asset;
                pushTintLayer(asset->texture.index, appliedSkinColor, appliedSkinInterp);
                emittedSkinTone = true;
            } else {
                pushTintLayer(asset->texture.index, layerSpec.color, layerSpec.interpolationValue);
            }
        }
        if (!emittedSkinTone) {
            if (const auto* skinAsset = FindRaceTintAsset(
                    faceRelated, State::TintSemanticType::SkinTone, State::kUnsetExplicitTintIndex)) {
                appliedSkinAsset = skinAsset;
                appliedSkinColor = spec.skinColor;
                appliedSkinInterp = 100;
                pushTintLayer(skinAsset->texture.index, appliedSkinColor, appliedSkinInterp);
            }
        }

        RE::TintMask skinTintMask{};
        skinTintMask.texture = appliedSkinAsset ? const_cast<RE::TESTexture*>(&appliedSkinAsset->texture.file) : nullptr;
        skinTintMask.color = RE::Color(appliedSkinColor.r, appliedSkinColor.g, appliedSkinColor.b, 0);
        skinTintMask.alpha = static_cast<float>(appliedSkinInterp) / 100.0f;
        skinTintMask.type = RE::TintMask::Type::kSkinTone;

        RE::NiColorA computedSkin{ -1.0f, -1.0f, -1.0f, 1.0f };
        targetNpc->bodyTintColor = RE::Color(0, 0, 0, 0);
        targetNpc->SetSkinFromTint(&computedSkin, &skinTintMask, true);

        if (targetNpc->bodyTintColor.red == 0 &&
            targetNpc->bodyTintColor.green == 0 &&
            targetNpc->bodyTintColor.blue == 0) {
            if (std::isfinite(computedSkin.red) &&
                std::isfinite(computedSkin.green) &&
                std::isfinite(computedSkin.blue) &&
                computedSkin.red >= 0.0f &&
                (computedSkin.red > 0.001f || computedSkin.green > 0.001f || computedSkin.blue > 0.001f)) {
                auto toByte = [](float c) noexcept -> std::uint8_t {
                    return static_cast<std::uint8_t>(std::clamp<long>(std::lround(c * 255.0f), 0l, 255l));
                };
                targetNpc->bodyTintColor = RE::Color(
                    toByte(computedSkin.red),
                    toByte(computedSkin.green),
                    toByte(computedSkin.blue),
                    255);
            } else {
                auto fallbackChan = [&](std::uint8_t c) noexcept -> std::uint8_t {
                    const float blended =
                        128.0f * (1.0f - skinTintMask.alpha) + static_cast<float>(c) * skinTintMask.alpha;
                    return static_cast<std::uint8_t>(std::clamp<long>(std::lround(blended), 0l, 255l));
                };
                targetNpc->bodyTintColor = RE::Color(
                    fallbackChan(appliedSkinColor.r),
                    fallbackChan(appliedSkinColor.g),
                    fallbackChan(appliedSkinColor.b),
                    255);
            }
        }
        targetNpc->bodyTintColor.alpha = 255;

        if (!targetNpc->IsInitialized()) {
            targetNpc->InitItem();
        }

        // Enforce critical post-InitItem invariants.
        targetNpc->faceNPC = nullptr;
        if (!targetNpc->attackDataMap) {
            targetNpc->attackDataMap = attackMap;
        }
        targetNpc->actorData.actorBaseFlags.reset(RE::ACTOR_BASE_DATA::Flag::kRespawn);

        MORWHA_LOG_INFO(
            "HydrateTesNpc: Hydrated {:08X} ('{}', key='{}', race={:08X}, sex={}, topology={}, headParts={}, tints={}, bodyTint=({},{},{}), midSession={})",
            targetNpc->GetFormID(),
            spec.displayName,
            spec.slotKey,
            resolvedRace->GetFormID(),
            static_cast<unsigned>(spec.sex),
            static_cast<unsigned>(activeTopology),
            static_cast<int>(targetNpc->numHeadParts),
            targetNpc->tintLayers ? targetNpc->tintLayers->size() : 0u,
            targetNpc->bodyTintColor.red,
            targetNpc->bodyTintColor.green,
            targetNpc->bodyTintColor.blue,
            isMidSession);

        return true;
    }

    void SyncLiveActorFromSpec(
        RE::Actor* actor,
        RE::TESNPC* baseNpc,
        const State::DynamicNpcSpec& spec,
        bool refreshOutfit) {
        if (!actor || !baseNpc) {
            return;
        }

        if (auto* cs = baseNpc->combatStyle) {
            auto* xCs = actor->extraList.GetByType<RE::ExtraCombatStyle>();
            if (!xCs && !spec.combatStyleRef.IsEmpty()) {
                xCs = RE::BSExtraData::Create<RE::ExtraCombatStyle>();
                if (xCs) {
                    xCs->combatStyle = cs;
                    actor->extraList.Add(xCs);
                }
            } else if (xCs) {
                xCs->combatStyle = cs;
            }
        }

        if (auto* avOwner = actor->AsActorValueOwner()) {
            if (!spec.stats.autoCalcStats) {
                avOwner->SetBaseActorValue(
                    RE::ActorValue::kHealth, static_cast<float>(baseNpc->playerSkills.health));
                avOwner->SetBaseActorValue(
                    RE::ActorValue::kMagicka, static_cast<float>(baseNpc->playerSkills.magicka));
                avOwner->SetBaseActorValue(
                    RE::ActorValue::kStamina, static_cast<float>(baseNpc->playerSkills.stamina));
                for (std::size_t sIdx = 0; sIdx < State::kNpcSkillCount; ++sIdx) {
                    const auto av = static_cast<RE::ActorValue>(
                        static_cast<int>(RE::ActorValue::kOneHanded) + static_cast<int>(sIdx));
                    avOwner->SetBaseActorValue(
                        av, static_cast<float>(baseNpc->playerSkills.values[sIdx]));
                }
            }
            avOwner->SetBaseActorValue(
                RE::ActorValue::kAggression, static_cast<float>(spec.ai.aggression));
            avOwner->SetBaseActorValue(
                RE::ActorValue::kConfidence, static_cast<float>(spec.ai.confidence));
            avOwner->SetBaseActorValue(
                RE::ActorValue::kAssistance, static_cast<float>(spec.ai.assistance));
            avOwner->SetBaseActorValue(
                RE::ActorValue::kMorality, static_cast<float>(spec.ai.morality));
        }

        if (!spec.perkRefs.empty()) {
            actor->ApplyPerksFromBase();
        }

        for (const auto& spRef : spec.spellRefs) {
            if (auto* sp = ResolvePluginForm<RE::SpellItem>(spRef);
                sp && !sp->IsDeleted() && !actor->HasSpell(sp)) {
                actor->AddSpell(sp);
            }
        }

        for (const auto& facSpec : spec.factions) {
            if (auto* fac = ResolvePluginForm<RE::TESFaction>(facSpec.factionRef);
                fac && !fac->IsDeleted() && facSpec.rank >= 0 && !actor->IsInFaction(fac)) {
                actor->AddToFaction(fac, facSpec.rank);
            }
        }

        if (refreshOutfit && baseNpc->defaultOutfit && !actor->IsDisabled()) {
            actor->InitInventoryIfRequired();
            actor->AddWornOutfit(baseNpc->defaultOutfit, true);
        }

        if (baseNpc->race && IsEffectiveChildRace(baseNpc->race)) {
            (void)EnforceLiveChildPelvisSafety(actor);
        } else if (auto* sosExcludeFac = LookupSosExcludeFaction(RE::TESDataHandler::GetSingleton());
                   sosExcludeFac && actor->IsInFaction(sosExcludeFac)) {
            const bool requestedInSpec = std::ranges::any_of(
                spec.factions,
                [&](const auto& f) {
                    return ResolvePluginForm<RE::TESFaction>(f.factionRef) == sosExcludeFac &&
                           f.rank >= 0;
                });
            if (!requestedInSpec) {
                actor->AddToFaction(sosExcludeFac, -1);
            }
        }
    }

}  // namespace MORWHA::Engine
