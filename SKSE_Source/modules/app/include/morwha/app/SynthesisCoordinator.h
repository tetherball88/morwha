#pragma once

#include "morwha/app/MortalSpawnTypes.h"
#include "morwha/engine/DiagnosticBundleBuilder.h"
#include "morwha/engine/MortalHeritageKeywordService.h"
#include "morwha/engine/SynthesisSettings.h"
#include "morwha/state/RegistryTypes.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace RE {
    class Actor;
    class TESForm;
    class TESRace;
}

namespace MORWHA::App {

    struct GarbageCollectionReport {
        bool ok{ false };
        bool saveScanPerformed{ false };
        std::size_t scannedCoSaveCount{ 0 };
        std::size_t skippedOrphanCoSaveCount{ 0 };
        std::size_t matchedMorwhaSaveCount{ 0 };
        std::size_t prunedUncommittedCount{ 0 };
        std::size_t prunedCommittedCount{ 0 };
        std::size_t releasedDpfSlotCount{ 0 };
        std::size_t remainingSpecCount{ 0 };
        std::string error{};
    };

    /// Coordinates startup slot hydration, save lifecycle epochs, and runtime synthesis readiness.
    class SynthesisCoordinator {
    public:
        static SynthesisCoordinator& GetSingleton() noexcept;

        void OnDataLoaded() noexcept;
        void OnSessionRevert() noexcept;
        void OnNewGame() noexcept;
        void OnPostLoadGame() noexcept;
        void OnGameSaved(std::span<const State::SpawnedMortalLink> savedLinks) noexcept;

        [[nodiscard]] bool IsReady() const noexcept;
        [[nodiscard]] std::string GetVersion() const;
        [[nodiscard]] std::size_t GetRegisteredSpecCount() const;
        [[nodiscard]] std::size_t GetUncommittedSpecCount() const;
        [[nodiscard]] std::vector<State::DynamicNpcSpec> GetRegisteredSpecsSnapshot() const;
        [[nodiscard]] Engine::SynthesisSettings GetSettings() const;
        void SetSettings(const Engine::SynthesisSettings& settings);
        bool ReloadSettingsFromIni();
        std::size_t PurgeUncommittedSpecs() noexcept;
        std::size_t PurgePrefixedSpecs(std::string_view slotKeyPrefix, bool includeCrossSaveScan = true);
        GarbageCollectionReport RunGarbageCollection(bool includeCrossSaveScan = true);

        [[nodiscard]] MortalSpawnOutcome SpawnMortal(const MortalSpawnRequest& request);

        [[nodiscard]] bool SpawnMortalAsync(
            const MortalSpawnRequest& request,
            std::function<void(MortalSpawnOutcome)> onComplete);

        [[nodiscard]] bool UpdateMortal(
            RE::Actor* targetActor,
            const MortalUpdateRequest& request);

        [[nodiscard]] RE::Actor* SpawnMortalJson(
            RE::Actor* anchor,
            std::string_view optionsJson);

        [[nodiscard]] bool SpawnMortalJsonAsync(
            RE::Actor* anchor,
            std::string_view optionsJson,
            std::function<void(MortalSpawnOutcome)> onComplete);

        [[nodiscard]] bool UpdateMortalJson(
            RE::Actor* targetActor,
            std::string_view patchJson);

        [[nodiscard]] bool RerollMortal(
            RE::Actor* targetActor,
            const MortalRerollRequest& request);

        [[nodiscard]] MortalSpawnOutcome GrowUpMortal(const MortalGrowUpRequest& request);

        [[nodiscard]] bool GrowUpMortalAsync(
            const MortalGrowUpRequest& request,
            std::function<void(MortalSpawnOutcome)> onComplete);

        [[nodiscard]] RE::Actor* GrowUpMortalJson(
            RE::Actor* childActor,
            RE::Actor* anchor,
            std::string_view optionsJson);

        [[nodiscard]] bool GrowUpMortalJsonAsync(
            RE::Actor* childActor,
            RE::Actor* anchor,
            std::string_view optionsJson,
            std::function<void(MortalSpawnOutcome)> onComplete);

        [[nodiscard]] std::optional<Engine::ResolvedEngineHeritage> QueryMortalHeritage(
            RE::TESForm* targetActorOrBaseNpc) const;

        [[nodiscard]] std::string QueryMortalHeritageJson(
            RE::TESForm* targetActorOrBaseNpc) const;

        [[nodiscard]] Engine::DiagnosticBundleResult ExportDiagnosticBundle(
            RE::Actor* targetActor,
            std::string_view targetResolutionSource) const;

    private:
        SynthesisCoordinator() = default;

        std::size_t HydrateAndRegisterPersistedSpecs(
            std::span<const State::DynamicNpcSpec> specsToHydrate,
            std::string_view contextLabel) noexcept;

        void RehydratePersistedSpecsAfterRevert() noexcept;

        [[nodiscard]] Foundation::Seed64 NextSeed() noexcept;

        [[nodiscard]] bool ReserveSlotKeyAndSeed(
            std::string_view keyPrefix,
            Foundation::Seed64 explicitSeed,
            std::string& outSlotKey,
            Foundation::Seed64& outSeed);

        [[nodiscard]] MortalSpawnOutcome PersistHydrateAndSpawn(
            const State::DynamicNpcSpec& spec,
            RE::TESRace* resolvedRace,
            RE::Actor* anchor,
            Foundation::FormRawId donorARefId = {},
            Foundation::FormRawId donorBRefId = {});

        std::atomic<bool> ready_{ false };
        std::atomic<bool> registryCorrupt_{ false };
        std::atomic<bool> needsPostRevertRehydration_{ false };
        mutable std::mutex registryMutex_{};
        mutable std::mutex settingsMutex_{};
        Engine::SynthesisSettings settings_{};
        std::vector<State::DynamicNpcSpec> specs_{};
        std::unordered_map<std::uint32_t, std::string> hydratedNpcToSlotKey_{};
        std::uint64_t seedCounter_{ 0 };
        std::uint32_t nextSlotIndex_{ 1 };
    };

}  // namespace MORWHA::App
