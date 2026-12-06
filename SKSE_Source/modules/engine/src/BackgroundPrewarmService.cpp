#include "morwha/engine/BackgroundPrewarmService.h"

#include "morwha/engine/AgeProfileResolver.h"
#include "morwha/engine/ChildRaceCatalog.h"
#include "morwha/engine/EngineLogging.h"
#include "morwha/engine/HeadPartPoolIndexer.h"
#include "morwha/engine/TesNpcHydrator.h"
#include "morwha/state/EyeIrisCache.h"

#include <RE/T/TESDataHandler.h>
#include <RE/T/TESRace.h>
#include <SKSE/SKSE.h>

#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <thread>
#include <unordered_set>

namespace MORWHA::Engine {

    namespace {

        void PostMainThreadTask(std::function<void()> task) {
            if (!task) {
                return;
            }
            if (const auto* tasks = SKSE::GetTaskInterface()) {
                tasks->AddTask([fn = std::move(task)]() mutable {
                    fn();
                });
            } else {
                MORWHA_LOG_ERROR("BackgroundPrewarmService: SKSE TaskInterface unavailable; cannot dispatch main-thread callback");
            }
        }

    }  // namespace

    BackgroundPrewarmService& BackgroundPrewarmService::GetSingleton() noexcept {
        // Immortal singleton so the detached background thread can never hit static-destructor teardown.
        static auto* instance = new BackgroundPrewarmService();
        return *instance;
    }

    void BackgroundPrewarmService::StartAtDataLoaded() {
        if (dataLoadedTriggered_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }

        const auto tSnapStart = std::chrono::steady_clock::now();
        LowPriorityPlan plan{};
        plan.active = true;

        const auto& poolIndexer = HeadPartPoolIndexer::GetSingleton();
        auto& projCache = TriProjectorCache::GetSingleton();

        // 1. Collect all unique indexed eye BGSHeadParts across all races/sexes/topologies.
        std::unordered_set<std::uint32_t> seenEyeIds;
        poolIndexer.ForEachIndexedPool(
            [&](const RE::TESRace*,
                Foundation::Sex,
                Foundation::TopologyPool,
                const RaceSexHeadPartPool& pool) {
                for (const RE::BGSHeadPart* eyeHp : pool.eyes) {
                    if (!eyeHp) {
                        continue;
                    }
                    const std::uint32_t id = eyeHp->GetFormID();
                    if (id == 0u || !seenEyeIds.insert(id).second) {
                        continue;
                    }
                    if (!projCache.IsEyeHeadPartCached(id)) {
                        plan.eyes.push_back(TriProjectorCache::SnapshotEyePartWarmDesc(eyeHp));
                    }
                }
            });

        // 2. Collect playable adult races (vanilla Skyrim.esm races first, then custom races).
        std::vector<RE::TESRace*> adultRaces;
        if (auto* dataHandler = RE::TESDataHandler::GetSingleton()) {
            for (auto* race : dataHandler->GetFormArray<RE::TESRace>()) {
                if (!race || race->IsDeleted() || !race->GetPlayable() || IsEffectiveChildRace(race)) {
                    continue;
                }
                const auto fTopo = poolIndexer.SelectPreferredTopology(race, Foundation::Sex::Female);
                const auto mTopo = poolIndexer.SelectPreferredTopology(race, Foundation::Sex::Male);
                const bool hasFacePool =
                    (poolIndexer.GetPool(race, Foundation::Sex::Female, fTopo) != nullptr &&
                     poolIndexer.GetPool(race, Foundation::Sex::Female, fTopo)->primaryFace != nullptr) ||
                    (poolIndexer.GetPool(race, Foundation::Sex::Male, mTopo) != nullptr &&
                     poolIndexer.GetPool(race, Foundation::Sex::Male, mTopo)->primaryFace != nullptr);
                if (hasFacePool) {
                    adultRaces.push_back(race);
                }
            }
        }
        std::stable_sort(adultRaces.begin(), adultRaces.end(), [](const RE::TESRace* a, const RE::TESRace* b) {
            const bool aVanilla = ((a->GetFormID() & 0xFF000000u) == 0u);
            const bool bVanilla = ((b->GetFormID() & 0xFF000000u) == 0u);
            return aVanilla && !bVanilla;
        });

        std::unordered_set<std::string> seenComplexions;
        auto pushComplexions = [&](RE::TESRace* race, Foundation::Sex sex) {
            for (auto& path : CollectColdComplexionTexturePaths(race, sex)) {
                if (seenComplexions.insert(path).second) {
                    plan.complexions.push_back(std::move(path));
                }
            }
        };

        for (RE::TESRace* race : adultRaces) {
            for (const auto sex : { Foundation::Sex::Female, Foundation::Sex::Male }) {
                const auto prefTopo = poolIndexer.SelectPreferredTopology(race, sex);
                if (!projCache.IsTargetContextCached(race->GetFormID(), sex, prefTopo)) {
                    auto desc = TriProjectorCache::SnapshotRaceBasisWarmDesc(
                        race, sex, prefTopo, /*includeAnchorPool=*/true);
                    if (desc.IsValid()) {
                        plan.targetRaces.push_back(std::move(desc));
                    }
                }
                pushComplexions(race, sex);

                // When HighPolyHead is preferred, also prewarm the Vanilla canonical donor rig
                // in the final low-priority pass so vanilla-head NPC donors (962 verts) hit warm cache.
                if (prefTopo == Foundation::TopologyPool::HighPolyHead &&
                    !projCache.IsCanonicalTriAssetCached(
                        race->GetFormID(), sex, Foundation::TopologyPool::Vanilla)) {
                    const auto* vanillaPool =
                        poolIndexer.GetPool(race, sex, Foundation::TopologyPool::Vanilla);
                    const auto* hphPool =
                        poolIndexer.GetPool(race, sex, Foundation::TopologyPool::HighPolyHead);
                    if (vanillaPool && vanillaPool->primaryFace &&
                        (!hphPool || vanillaPool->primaryFace != hphPool->primaryFace)) {
                        auto vanDesc = TriProjectorCache::SnapshotRaceBasisWarmDesc(
                            race, sex, Foundation::TopologyPool::Vanilla, /*includeAnchorPool=*/false);
                        if (vanDesc.IsValid()) {
                            plan.donorVanillaRaces.push_back(std::move(vanDesc));
                        }
                    }
                }
            }
        }

        // 3. Collect dynamic-TRI child races for background target-rig prewarm.
        const auto& childCatalog = ChildRaceCatalog::GetSingleton();
        for (RE::TESRace* childRace : childCatalog.GetAllChildRaces()) {
            if (!childRace || childRace->IsDeleted()) {
                continue;
            }
            for (const auto sex : { Foundation::Sex::Female, Foundation::Sex::Male }) {
                if (!childCatalog.HasDynamicChargenTri(childRace, sex)) {
                    continue;
                }
                const auto prefTopo = poolIndexer.SelectPreferredTopology(childRace, sex);
                if (!projCache.IsTargetContextCached(childRace->GetFormID(), sex, prefTopo)) {
                    auto desc = TriProjectorCache::SnapshotRaceBasisWarmDesc(
                        childRace, sex, prefTopo, /*includeAnchorPool=*/true);
                    if (desc.IsValid()) {
                        plan.targetRaces.push_back(std::move(desc));
                    }
                }
                pushComplexions(childRace, sex);
            }
        }

        const double snapMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tSnapStart).count();
        MORWHA_LOG_INFO(
            "BackgroundPrewarmService: Queued background warmup in {:.2f}ms (eyes={}, complexions={}, targetRaces={}, donorVanillaRaces={})",
            snapMs,
            plan.eyes.size(),
            plan.complexions.size(),
            plan.targetRaces.size(),
            plan.donorVanillaRaces.size());

        {
            std::lock_guard lock(queueMutex_);
            lowPriority_ = std::move(plan);
            EnsureWorkerStartedLocked();
        }
        cv_.notify_one();
    }

    void BackgroundPrewarmService::EnqueueHighPriorityWarmup(
        SpawnWarmupManifest manifest,
        std::function<void()> onWarmCompleteOnMainThread) {
        if (manifest.IsEmpty()) {
            // Always deliver asynchronously on next main-thread tick (Latent Papyrus safety).
            PostMainThreadTask(std::move(onWarmCompleteOnMainThread));
            return;
        }

        {
            std::lock_guard lock(queueMutex_);
            highPriorityQueue_.push_back(HighPriorityJob{
                .manifest = std::move(manifest),
                .onCompleteMainThread = std::move(onWarmCompleteOnMainThread)
            });
            EnsureWorkerStartedLocked();
        }
        cv_.notify_one();
    }

    void BackgroundPrewarmService::EnsureWorkerStartedLocked() {
        if (workerStarted_) {
            return;
        }
        workerStarted_ = true;
        std::thread([this]() {
            WorkerLoop();
        }).detach();
    }

    void BackgroundPrewarmService::ExecuteHighPriorityJob(HighPriorityJob& job) {
        const auto tStart = std::chrono::steady_clock::now();
        auto& projCache = TriProjectorCache::GetSingleton();
        (void)projCache.LoadEyeIrisDiskCache();

        for (const auto& eyeDesc : job.manifest.eyeParts) {
            (void)projCache.WarmEyePartDesc(eyeDesc);
        }
        for (const auto& texPath : job.manifest.complexionTexPaths) {
            WarmComplexionTexture(texPath);
        }
        if (job.manifest.targetRaceDesc.has_value() && job.manifest.targetRaceDesc->IsValid()) {
            projCache.WarmTargetContextDesc(*job.manifest.targetRaceDesc);
        }
        for (const auto& canonDesc : job.manifest.canonicalRaceDescs) {
            projCache.WarmCanonicalTriAssetDesc(canonDesc);
        }
        const RaceBasisWarmDesc* targetDescPtr =
            (job.manifest.targetRaceDesc.has_value() && job.manifest.targetRaceDesc->IsValid())
                ? &(*job.manifest.targetRaceDesc)
                : nullptr;
        for (const auto& donorJob : job.manifest.donorJobs) {
            projCache.WarmDonorWithTargetDesc(
                donorJob.nifDesc ? &(*donorJob.nifDesc) : nullptr,
                donorJob.eyePartDesc ? &(*donorJob.eyePartDesc) : nullptr,
                targetDescPtr,
                donorJob.donorPrefDesc ? &(*donorJob.donorPrefDesc) : nullptr,
                donorJob.donorAltDesc ? &(*donorJob.donorAltDesc) : nullptr,
                donorJob.knownHeadVertexCount);
        }

        (void)projCache.SaveEyeIrisDiskCacheIfDirty();

        const double warmMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tStart).count();
        MORWHA_LOG_DEBUG(
            "BackgroundPrewarmService: High-priority spawn warmup finished in {:.1f}ms (eyes={}, complexions={}, hasTarget={}, extraCanon={}, donors={})",
            warmMs,
            job.manifest.eyeParts.size(),
            job.manifest.complexionTexPaths.size(),
            targetDescPtr != nullptr,
            job.manifest.canonicalRaceDescs.size(),
            job.manifest.donorJobs.size());

        PostMainThreadTask(std::move(job.onCompleteMainThread));
    }

    void BackgroundPrewarmService::WorkerLoop() {
        auto& projCache = TriProjectorCache::GetSingleton();
        std::chrono::steady_clock::time_point lowStart{};
        bool lowTimerStarted = false;
        int currentPriority = THREAD_PRIORITY_NORMAL;

        auto setPriorityIfChanged = [&](int desired) {
            if (currentPriority != desired) {
                ::SetThreadPriority(::GetCurrentThread(), desired);
                currentPriority = desired;
            }
        };

        for (;;) {
            // 1. Always prioritize active async spawn warmup jobs first.
            std::optional<HighPriorityJob> hiJob;
            {
                std::unique_lock lock(queueMutex_);
                cv_.wait(lock, [&]() {
                    return !highPriorityQueue_.empty() || lowPriority_.active;
                });
                if (!highPriorityQueue_.empty()) {
                    hiJob = std::move(highPriorityQueue_.front());
                    highPriorityQueue_.pop_front();
                }
            }

            if (hiJob.has_value()) {
                setPriorityIfChanged(THREAD_PRIORITY_NORMAL);
                try {
                    ExecuteHighPriorityJob(*hiJob);
                } catch (...) {
                    MORWHA_LOG_ERROR("BackgroundPrewarmService: Unhandled exception in high-priority warmup job");
                    PostMainThreadTask(std::move(hiJob->onCompleteMainThread));
                }
                continue;
            }

            // 2. Run one small slice of low-priority startup prewarm so high-priority jobs
            //    can preempt immediately between slices.
            setPriorityIfChanged(THREAD_PRIORITY_BELOW_NORMAL);

            if (!lowTimerStarted) {
                lowStart = std::chrono::steady_clock::now();
                lowTimerStarted = true;
            }

            try {
                if (!lowPriority_.diskCacheStepDone) {
                    lowPriority_.diskEntriesLoaded = projCache.LoadEyeIrisDiskCache();
                    lowPriority_.diskCacheStepDone = true;
                    continue;
                }

                if (lowPriority_.eyeCursor < lowPriority_.eyes.size()) {
                    constexpr std::size_t kEyeBatch = 8u;
                    const std::size_t end =
                        (std::min)(lowPriority_.eyeCursor + kEyeBatch, lowPriority_.eyes.size());
                    for (std::size_t i = lowPriority_.eyeCursor; i < end; ++i) {
                        (void)projCache.WarmEyePartDesc(lowPriority_.eyes[i]);
                    }
                    lowPriority_.eyeCursor = end;
                    continue;
                }

                if (!lowPriority_.eyeSaveStepDone) {
                    (void)projCache.SaveEyeIrisDiskCacheIfDirty();
                    lowPriority_.eyeSaveStepDone = true;
                    continue;
                }

                if (lowPriority_.complexionCursor < lowPriority_.complexions.size()) {
                    constexpr std::size_t kComplexionBatch = 4u;
                    const std::size_t end =
                        (std::min)(lowPriority_.complexionCursor + kComplexionBatch,
                                   lowPriority_.complexions.size());
                    for (std::size_t i = lowPriority_.complexionCursor; i < end; ++i) {
                        WarmComplexionTexture(lowPriority_.complexions[i]);
                    }
                    lowPriority_.complexionCursor = end;
                    continue;
                }

                if (lowPriority_.targetRaceCursor < lowPriority_.targetRaces.size()) {
                    projCache.WarmTargetContextDesc(
                        lowPriority_.targetRaces[lowPriority_.targetRaceCursor++]);
                    continue;
                }

                if (lowPriority_.donorVanillaCursor < lowPriority_.donorVanillaRaces.size()) {
                    projCache.WarmCanonicalTriAssetDesc(
                        lowPriority_.donorVanillaRaces[lowPriority_.donorVanillaCursor++]);
                    continue;
                }

                const double totalMs =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - lowStart).count();
                MORWHA_LOG_INFO(
                    "BackgroundPrewarmService: Completed background warmup in {:.1f}ms (diskCacheLoaded={}, eyes={}, complexions={}, targetRaces={}, donorVanillaRaces={})",
                    totalMs,
                    lowPriority_.diskEntriesLoaded,
                    lowPriority_.eyes.size(),
                    lowPriority_.complexions.size(),
                    lowPriority_.targetRaces.size(),
                    lowPriority_.donorVanillaRaces.size());

                // Free temporary startup descriptor buffers once complete.
                {
                    std::lock_guard lock(queueMutex_);
                    lowPriority_.active = false;
                    lowPriority_.eyes.clear();
                    lowPriority_.eyes.shrink_to_fit();
                    lowPriority_.complexions.clear();
                    lowPriority_.complexions.shrink_to_fit();
                    lowPriority_.targetRaces.clear();
                    lowPriority_.targetRaces.shrink_to_fit();
                    lowPriority_.donorVanillaRaces.clear();
                    lowPriority_.donorVanillaRaces.shrink_to_fit();
                }
                startupCompleted_.store(true, std::memory_order_release);
            } catch (...) {
                MORWHA_LOG_ERROR("BackgroundPrewarmService: Unhandled exception during low-priority warmup; halting startup prewarm");
                std::lock_guard lock(queueMutex_);
                lowPriority_.active = false;
            }
        }
    }

}  // namespace MORWHA::Engine
