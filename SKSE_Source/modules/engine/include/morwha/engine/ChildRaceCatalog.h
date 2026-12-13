#pragma once

#include "morwha/core/MorwhaCore.h"
#include "morwha/foundation/DomainTypes.h"
#include "morwha/foundation/StrongIds.h"

#include <array>
#include <cstddef>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace RE {
    class BGSHeadPart;
    class NiNode;
    class TESObjectARMO;
    class TESRace;
}

namespace MORWHA::Engine {

    struct IndexedChildRaceInfo {
        RE::TESRace* race{ nullptr };
        std::string editorId{};
        std::string sourcePlugin{};
        std::string canonicalStem{};
        Core::MortalMacroGroup macroGroup{ Core::MortalMacroGroup::Man };
        std::uint32_t loadOrderRank{ 0u };
        std::array<bool, 2> validForSex{ false, false };
        std::array<bool, 2> hasDynamicChargenTri{ false, false };
        std::array<bool, 2> hasTailBone01{ false, false };
    };

    /// Discovers mortal kChild races across Vanilla, Simple/TK Children, RS Children, Kidmer,
    /// RS Elven and Beast Children, and BeastHHBB at kDataLoaded without per-mod hardcoding,
    /// probing VFS FaceGen .tri regimes and skeleton TailBone01 support per (race, sex).
    class ChildRaceCatalog {
    public:
        static ChildRaceCatalog& GetSingleton() noexcept;

        void InitializeSafetySetsAtDataLoaded();
        void InitializeAtDataLoaded();

        [[nodiscard]] bool IsInitialized() const noexcept { return initialized_; }
        [[nodiscard]] std::size_t GetInstalledChildRaceCount() const noexcept;

        [[nodiscard]] std::vector<RE::TESRace*> GetAllChildRaces() const;
        [[nodiscard]] std::vector<RE::TESRace*> GetTailCapableChildRaces() const;

        [[nodiscard]] bool IsIndexedMortalChildRace(
            const RE::TESRace* race,
            Foundation::Sex sex) const noexcept;

        [[nodiscard]] bool IsSharedNonChildSkin(const RE::TESObjectARMO* skin) const noexcept;
        [[nodiscard]] bool IsHostileNonPlayableRace(const RE::TESRace* race) const noexcept;
        [[nodiscard]] bool IsKnownAdultFaceHeadPart(const RE::BGSHeadPart* facePart) const noexcept;

        [[nodiscard]] bool HasDynamicChargenTri(
            const RE::TESRace* race,
            Foundation::Sex sex) const noexcept;

        [[nodiscard]] bool HasTailBone01(
            const RE::TESRace* race,
            Foundation::Sex sex) const noexcept;

        void NoteLiveTailBoneObserved(
            const RE::TESRace* race,
            Foundation::Sex sex) noexcept;

        [[nodiscard]] RE::TESRace* FindChildRaceForAdultAncestry(
            const RE::TESRace* adultRace,
            Foundation::Sex sex,
            Foundation::Seed64 seed = Foundation::Seed64{ 1ull }) const;

        [[nodiscard]] RE::TESRace* ResolveSingleChildRace(
            const RE::TESRace* adultOrChildRace,
            Foundation::Sex sex,
            Foundation::Seed64 seed,
            Core::MissingChildRaceReason* outMissingReason = nullptr) const;

        [[nodiscard]] RE::TESRace* ResolveTwoDonorChildRace(
            const RE::TESRace* raceA,
            const RE::TESRace* raceB,
            RE::TESRace* explicitRaceOverride,
            Core::BeastChimeraTier effectiveChimeraTier,
            Foundation::Sex sex,
            Foundation::Seed64 seed,
            Core::InheritedParentSlot& outChosenParent,
            Core::MissingChildRaceReason* outMissingReason = nullptr) const;

        /// Classifies any adult or child TESRace into its canonical Tamrielic ancestry stem
        /// ("Nord", "Altmer", "Orsimer", "Khajiit", "Argonian", ...).
        [[nodiscard]] std::string ClassifyRaceAncestryStem(const RE::TESRace* race) const;

        /// Reverse-maps an installed child TESRace back to a playable adult FaceGen TESRace
        /// matching its canonical stem (preferring an explicit parent adult race on stem match,
        /// then canonical Skyrim.esm adult races, then loaded custom playable adult races).
        [[nodiscard]] RE::TESRace* ResolveAdultRaceForChildRace(
            const RE::TESRace* childRace,
            Foundation::Sex sex,
            const RE::TESRace* optionalParentARace = nullptr,
            const RE::TESRace* optionalParentBRace = nullptr,
            Foundation::Seed64 seed = Foundation::Seed64{ 1ull }) const;

        [[nodiscard]] static std::string FormatMissingChildPackMessage(
            Core::MissingChildRaceReason reason);

        [[nodiscard]] std::string FormatStatusSummary() const;
        [[nodiscard]] std::string DumpDiagnosticSummaryJson() const;

    private:
        ChildRaceCatalog() = default;

        mutable std::mutex mutex_{};
        mutable std::mutex safetySetsMutex_{};
        bool safetySetsInitialized_{ false };
        bool initialized_{ false };
        std::vector<IndexedChildRaceInfo> entries_{};
        std::vector<RE::NiNode*> pinnedSkeletonPrototypes_{};
        std::unordered_set<const RE::TESObjectARMO*> sharedNonChildSkins_{};
        std::unordered_set<const RE::TESRace*> hostileNonPlayableRaces_{};
        std::unordered_set<const RE::BGSHeadPart*> adultFaceParts_{};
        std::unordered_set<std::string> adultFaceModels_{};
        std::unordered_set<std::string> adultFaceTris_{};
    };

}  // namespace MORWHA::Engine
