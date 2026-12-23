#pragma once

#include "morwha/core/MorwhaCore.h"
#include "morwha/foundation/DomainTypes.h"
#include "morwha/foundation/StrongIds.h"
#include "morwha/state/ChimeraAccessoryManifest.h"
#include "morwha/state/MorwhaIniConfig.h"
#include "morwha/state/RegistryTypes.h"

#include <cstddef>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace RE {
    class Actor;
    class BGSHeadPart;
    class BGSListForm;
    class BGSTextureSet;
    class TESObjectARMA;
    class TESObjectARMO;
    class TESRace;
}

namespace MORWHA::Engine {

    /// Loads declarative Data/SKSE/Plugins/MORWHA/ChimeraAccessories/*.json catalogs at kDataLoaded,
    /// validates VFS mesh/texture existence and skee64.dll requirements, clones private runtime tail
    /// ARMAs without mutating vanilla/mod records, caches per-chimera WNAM skin ARMOs, promotes
    /// curated SkinArmorAddon horns into private runtime PNAM = 32 BGSHeadParts, and builds sharp
    /// beast mouth BGSHeadParts.
    class ChimeraAccessoryCatalog {
    public:
        static ChimeraAccessoryCatalog& GetSingleton() noexcept;

        void InitializeAtDataLoaded();
        void ClearRuntimeFormsOnRevert() noexcept;

        [[nodiscard]] Core::TierAvailability GetTierAvailability() const noexcept;
        [[nodiscard]] Core::TierAvailability GetTierAvailability(
            const State::ChimeraLineageFeatureConfig& khajiitCfg,
            const State::ChimeraLineageFeatureConfig& argonianCfg) const noexcept;
        [[nodiscard]] bool IsSkee64Loaded() const noexcept { return skee64Loaded_; }
        [[nodiscard]] bool HasBeastMouthTextureSet(State::BeastTeethKind teethKind) const noexcept;
        [[nodiscard]] bool IsHumanMouthPartCompatible(const RE::BGSHeadPart* mouthPart) const;
        [[nodiscard]] bool RaceUsesCanonicalHumanMouth(
            const RE::TESRace* race,
            Foundation::Sex sex) const;

        [[nodiscard]] RE::BGSHeadPart* PickEarHeadPart(
            Core::ChimeraLineageKind lineage,
            const RE::TESRace* race,
            Foundation::Sex sex,
            Foundation::Seed64 seed) const;

        [[nodiscard]] std::vector<RE::BGSHeadPart*> GetValidHornHeadParts(
            Core::ChimeraLineageKind lineage,
            const RE::TESRace* race,
            Foundation::Sex sex) const;

        [[nodiscard]] std::vector<RE::TESObjectARMA*> GetValidSkinHornAddons(
            Core::ChimeraLineageKind lineage,
            const RE::TESRace* race,
            Foundation::Sex sex) const;

        [[nodiscard]] RE::BGSHeadPart* PickCatalogedMouthHeadPart(
            Core::ChimeraLineageKind lineage,
            const RE::TESRace* race,
            Foundation::Sex sex,
            Foundation::Seed64 seed) const;

        [[nodiscard]] bool IsApprovedAccessoryHeadPart(
            const RE::BGSHeadPart* part,
            const RE::TESRace* race,
            Foundation::Sex sex) const noexcept;

        [[nodiscard]] bool IsCatalogedAccessoryMouth(
            const RE::BGSHeadPart* part) const noexcept;

        [[nodiscard]] bool IsRuntimeBeastMouthPart(
            const RE::BGSHeadPart* part) const noexcept;

        [[nodiscard]] bool IsRuntimePromotedHornPart(
            const RE::BGSHeadPart* part) const noexcept;

        [[nodiscard]] bool IsCatalogedHornHeadPart(
            const RE::BGSHeadPart* part) const noexcept;

        [[nodiscard]] bool IsCatalogedEarHeadPart(
            const RE::BGSHeadPart* part) const noexcept;

        [[nodiscard]] bool IsRuntimeAccessoryHeadPartClone(
            const RE::BGSHeadPart* part) const noexcept;

        [[nodiscard]] bool IsRuntimeChildEyePart(
            const RE::BGSHeadPart* part) const noexcept;

        [[nodiscard]] RE::BGSHeadPart* GetOrCreateChildEyeClone(
            RE::BGSHeadPart* canonicalChildEye,
            const RE::BGSHeadPart* donorEyeSource);

        /// When a child eye headpart uses a 3D eyelash/AO overlay shell (`V < 0.5`) whose NIF
        /// embeds a dark-lash environment mask, while its assigned `BGSTextureSet` points to a
        /// bright top-half mask (e.g. from a third-party eye replacer), returns a cached runtime
        /// clone binding the NIF's dark-lash mask without mutating any third-party form.
        [[nodiscard]] RE::BGSHeadPart* ResolveSanitizedChildEyePart(
            RE::BGSHeadPart* childEyePart);

        [[nodiscard]] RE::BGSHeadPart* ResolveRaceCompatibleAccessoryHeadPart(
            RE::BGSHeadPart* part,
            const RE::TESRace* resolvedRace);

        [[nodiscard]] RE::TESObjectARMA* GetClonedTailArma(
            State::BeastTailKind tailKind) const noexcept;

        [[nodiscard]] std::vector<RE::BGSHeadPart*> ResolvePromotedHornHeadParts(
            RE::TESRace* resolvedRace,
            Foundation::Sex sex,
            std::span<const State::PluginFormRef> addonRefs);

        [[nodiscard]] RE::BGSHeadPart* ResolveHydratedCatalogMouthPart(
            RE::BGSHeadPart* catalogMouth);

        [[nodiscard]] RE::BGSHeadPart* ResolveRuntimeBeastMouthPart(
            RE::BGSHeadPart* baseMouth,
            State::BeastTeethKind teethKind);

        [[nodiscard]] RE::TESObjectARMO* GetOrCreateChimeraSkinArmor(
            RE::TESObjectARMO* baseSkin,
            RE::TESRace* resolvedRace,
            State::BeastTailKind tailKind);

        void RecordNpcChimeraState(
            RE::FormID baseNpcFormId,
            RE::TESRace* resolvedRace,
            Foundation::Sex sex,
            State::BeastTailKind tailKind,
            std::string_view hybridSkinId = {});

        bool SyncActorChimeraSkin(RE::Actor* actor);

        [[nodiscard]] bool IsRuntimeChimeraSkin(const RE::TESObjectARMO* skin) const noexcept;

    private:
        struct HeadPartEntry {
            RE::BGSHeadPart* part{ nullptr };
            std::uint8_t lineageMask{ 0 };
            std::uint8_t sexMask{ 0 };
            bool isMouth{ false };
            std::string resolvedModelRelPath{};
            bool needsModelOverride{ false };
        };

        struct SkinAddonEntry {
            RE::TESObjectARMA* arma{ nullptr };
            std::uint8_t lineageMask{ 0 };
            std::uint8_t sexMask{ 0 };
        };

        struct NpcChimeraState {
            RE::TESRace* resolvedRace{ nullptr };
            Foundation::Sex sex{ Foundation::Sex::Female };
            State::BeastTailKind tailKind{ State::BeastTailKind::None };
            std::string hybridSkinId{};
        };

        ChimeraAccessoryCatalog() = default;

        static void AppendUniqueRaces(
            RE::TESObjectARMA* arma,
            const std::vector<RE::TESRace*>& humanoidRaces);

        [[nodiscard]] RE::BGSListForm* EnsureHumanoidValidRacesListLocked() const;

        [[nodiscard]] RE::TESObjectARMA* EnsureClonedTailArmaLocked(
            State::BeastTailKind tailKind) const;

        [[nodiscard]] RE::BGSTextureSet* EnsureSharpMouthTxstLocked() const;

        [[nodiscard]] bool IsCatalogedEarHeadPartLocked(
            const RE::BGSHeadPart* part) const noexcept;

        [[nodiscard]] RE::BGSHeadPart* ResolveSanitizedChildEyePartLocked(
            RE::BGSHeadPart* childEyePart);

        [[nodiscard]] RE::BGSHeadPart* GetOrCreatePromotedHornHeadPartLocked(
            RE::TESObjectARMA* srcArma,
            Foundation::Sex sex);

        [[nodiscard]] RE::TESObjectARMA* CloneRuntimeArmaForHumanoids(
            RE::TESObjectARMA* srcArma,
            std::string_view editorId) const;

        [[nodiscard]] static bool MatchesEntryFilter(
            const RE::BGSHeadPart* part,
            std::uint8_t sexMask,
            const RE::TESRace* race,
            Foundation::Sex sex) noexcept;

        [[nodiscard]] static RE::BGSTextureSet* BuildMouthTextureSetIfPresent(
            std::string_view folderName,
            std::string_view editorId);

        struct CanonicalMouthSignature {
            std::string modelVfs{};
            std::string chargenTriVfs{};

            bool operator==(const CanonicalMouthSignature&) const noexcept = default;
        };

        bool initialized_{ false };
        bool skee64Loaded_{ false };
        bool tailKhajiitSourceReady_{ false };
        bool tailArgonianSourceReady_{ false };
        bool sharpMouthAssetsReady_{ false };

        std::vector<RE::TESRace*> humanoidRaces_{};
        std::vector<RE::TESRace*> beastPlayableRaces_{};
        std::vector<CanonicalMouthSignature> canonicalHumanMouthSignatures_{};
        std::vector<std::string> canonicalChildMouthModels_{};

        std::vector<RE::BGSHeadPart*> khajiitEarParts_{};
        std::vector<RE::BGSHeadPart*> argonianHornParts_{};
        std::vector<RE::BGSHeadPart*> chimeraMouthParts_{};
        std::vector<RE::TESObjectARMA*> argonianSkinHornAddons_{};

        std::unordered_map<const RE::BGSHeadPart*, HeadPartEntry> approvedHeadParts_{};
        std::unordered_map<const RE::TESObjectARMA*, SkinAddonEntry> approvedSkinAddons_{};

        mutable std::shared_mutex runtimeCacheMutex_{};
        mutable std::uint32_t humanoidValidRacesListId_{ 0u };
        mutable std::uint32_t clonedTailKhajiitId_{ 0u };
        mutable std::uint32_t clonedTailArgonianId_{ 0u };
        mutable std::uint32_t sharpMouthTxstId_{ 0u };
        std::size_t runtimeSkinSerial_{ 0u };

        std::unordered_map<std::string, std::uint32_t> runtimeMouthCache_{};
        std::unordered_map<std::uint32_t, std::uint32_t> runtimeCatalogMouthCache_{};
        std::unordered_map<const void*, std::uint32_t> runtimeMouthSet_{};
        std::unordered_map<std::uint64_t, std::uint32_t> runtimePromotedHornCache_{};
        std::unordered_map<const void*, std::uint32_t> runtimePromotedHornSet_{};
        std::unordered_map<const void*, std::uint32_t> runtimeClonedEarSet_{};
        std::unordered_map<std::uint64_t, std::uint32_t> runtimeRaceCompatHeadPartCache_{};
        std::unordered_map<const void*, std::uint32_t> runtimeAccessoryHeadPartCloneSet_{};
        std::unordered_map<std::uint64_t, std::uint32_t> runtimeChildEyeCache_{};
        std::unordered_map<const void*, std::uint32_t> runtimeChildEyeSet_{};
        std::unordered_map<std::string, std::uint32_t> runtimeSkinCache_{};
        std::unordered_map<const void*, std::uint32_t> runtimeChimeraSkinSet_{};

        mutable std::mutex accessorySyncMutex_{};
        std::unordered_map<RE::FormID, NpcChimeraState> npcChimeraStates_{};
    };

}  // namespace MORWHA::Engine
