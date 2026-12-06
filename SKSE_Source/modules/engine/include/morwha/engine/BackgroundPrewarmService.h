#pragma once

#include "morwha/engine/TriProjectorCache.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace MORWHA::Engine {

    /// Pure-C++ donor warmup descriptor executed off the main thread before Phase 3 spawn.
    struct DonorWarmJob {
        std::optional<DonorNifWarmDesc> nifDesc{};
        std::optional<EyePartWarmDesc> eyePartDesc{};
        std::optional<RaceBasisWarmDesc> donorPrefDesc{};
        std::optional<RaceBasisWarmDesc> donorAltDesc{};
        std::uint32_t knownHeadVertexCount{ 0u };
    };

    /// Pure-C++ manifest of cold assets needed by a specific async spawn / grow-up call.
    /// Contains zero RE::TES* pointers so it can be executed safely on the background worker.
    struct SpawnWarmupManifest {
        std::vector<EyePartWarmDesc> eyeParts{};
        std::vector<std::string> complexionTexPaths{};
        std::optional<RaceBasisWarmDesc> targetRaceDesc{};
        std::vector<RaceBasisWarmDesc> canonicalRaceDescs{};
        std::vector<DonorWarmJob> donorJobs{};

        [[nodiscard]] bool IsEmpty() const noexcept {
            return eyeParts.empty() &&
                   complexionTexPaths.empty() &&
                   !targetRaceDesc.has_value() &&
                   canonicalRaceDescs.empty() &&
                   donorJobs.empty();
        }
    };

    /// Owns a single detached background worker thread with dual-priority scheduling:
    ///   - High priority: on-demand SpawnMortalAsync / GrowUpMortalAsync warmup manifests
    ///     (preempts startup prewarm between individual items and posts completion back onto
    ///     Skyrim's main thread via SKSE::GetTaskInterface()->AddTask).
    ///   - Low priority: automatic post-kDataLoaded warmup of EyeIrisCache.bin, indexed eye pools,
    ///     complexion maps, and playable adult / dynamic-TRI child race TRI rigs (0 ms added to
    ///     game boot or save load time).
    class BackgroundPrewarmService {
    public:
        static BackgroundPrewarmService& GetSingleton() noexcept;

        /// Snapshots pure-C++ warmup descriptors on the main thread (< 0.5 ms, zero VFS I/O)
        /// and launches the detached background worker thread. Idempotent.
        void StartAtDataLoaded();

        /// Warms all cold assets in manifest on the high-priority worker queue, then invokes
        /// onWarmCompleteOnMainThread asynchronously on Skyrim's main thread via SKSE AddTask.
        /// Even when manifest is empty, completion is always delivered asynchronously via AddTask
        /// (required for Papyrus NativeLatentFunction safety).
        void EnqueueHighPriorityWarmup(
            SpawnWarmupManifest manifest,
            std::function<void()> onWarmCompleteOnMainThread);

        [[nodiscard]] bool IsStartupPrewarmCompleted() const noexcept {
            return startupCompleted_.load(std::memory_order_acquire);
        }

    private:
        struct HighPriorityJob {
            SpawnWarmupManifest manifest{};
            std::function<void()> onCompleteMainThread{};
        };

        struct LowPriorityPlan {
            bool active{ false };
            bool diskCacheStepDone{ false };
            bool eyeSaveStepDone{ false };
            std::size_t diskEntriesLoaded{ 0u };
            std::size_t eyeCursor{ 0u };
            std::size_t complexionCursor{ 0u };
            std::size_t targetRaceCursor{ 0u };
            std::size_t donorVanillaCursor{ 0u };
            std::vector<EyePartWarmDesc> eyes{};
            std::vector<std::string> complexions{};
            std::vector<RaceBasisWarmDesc> targetRaces{};
            std::vector<RaceBasisWarmDesc> donorVanillaRaces{};
        };

        BackgroundPrewarmService() = default;

        void EnsureWorkerStartedLocked();
        void WorkerLoop();
        void ExecuteHighPriorityJob(HighPriorityJob& job);

        std::mutex queueMutex_{};
        std::condition_variable cv_{};
        std::deque<HighPriorityJob> highPriorityQueue_{};
        LowPriorityPlan lowPriority_{};
        bool workerStarted_{ false };
        std::atomic<bool> dataLoadedTriggered_{ false };
        std::atomic<bool> startupCompleted_{ false };
    };

}  // namespace MORWHA::Engine
