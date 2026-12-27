#include "morwha/engine/Mortal3dSyncService.h"

#include "morwha/engine/ChildRaceCatalog.h"
#include "morwha/engine/ChimeraAccessoryCatalog.h"
#include "morwha/engine/ChimeraMeshTinter.h"
#include "morwha/engine/EngineLogging.h"
#include "morwha/engine/HybridSkinService.h"
#include "morwha/engine/SkeeOverlayClient.h"
#include "morwha/engine/TesNpcHydrator.h"

#include <RE/B/BSDynamicTriShape.h>
#include <RE/B/BSFaceGenAnimationData.h>
#include <RE/B/BSGeometry.h>
#include <RE/B/BSVisit.h>
#include <RE/N/NiAlphaProperty.h>
#include <RE/N/NiBooleanExtraData.h>
#include <RE/N/NiExtraData.h>
#include <RE/N/NiSkinData.h>
#include <RE/N/NiSkinInstance.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>

namespace MORWHA::Engine {

    namespace {
        constexpr std::uint32_t kDefaultSyncRetries = 100;
        constexpr std::int64_t kPollIntervalMs = 100;
        constexpr const char* kEarMorphMarkerKey = "MORWHA_EarMorph";

        struct FaceGenBaseMorphExtraData : RE::NiExtraData {
            RE::NiPoint3* vertexData;        // 18 - allocated using modelVertexCount, not vertexCount
            std::uint32_t modelVertexCount;  // 20
            std::uint32_t vertexCount;       // 24
        };
        static_assert(sizeof(FaceGenBaseMorphExtraData) == 0x28);

        [[nodiscard]] FaceGenBaseMorphExtraData* CastFaceGenBaseMorphData(
            RE::NiExtraData* ed) noexcept {
            if (!ed) {
                return nullptr;
            }
            for (const auto* rtti = ed->GetRTTI(); rtti != nullptr; rtti = rtti->GetBaseRTTI()) {
                if (const char* name = rtti->GetName();
                    name && std::strcmp(name, "BSFaceGenBaseMorphExtraData") == 0) {
                    return static_cast<FaceGenBaseMorphExtraData*>(ed);
                }
            }
            return nullptr;
        }

        [[nodiscard]] FaceGenBaseMorphExtraData* FindFaceGenBaseMorphData(
            const RE::NiAVObject* obj) noexcept {
            if (!obj) {
                return nullptr;
            }
            // Creation Engine stores BSFaceGenBaseMorphExtraData under key "FOD" (FaceGen Original Data).
            if (auto* byName = obj->GetExtraData("FOD")) {
                if (auto* typed = CastFaceGenBaseMorphData(byName)) {
                    return typed;
                }
            }
            const std::uint16_t count = obj->GetExtraDataSize();
            for (std::uint16_t i = 0u; i < count; ++i) {
                if (auto* ed = obj->GetExtraDataAt(i)) {
                    if (auto* typed = CastFaceGenBaseMorphData(ed)) {
                        return typed;
                    }
                }
            }
            return nullptr;
        }

        [[nodiscard]] bool IsFinitePoint(const RE::NiPoint3& p) noexcept {
            return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
        }

        [[nodiscard]] bool IsActorCellAttachedOrLoaded(const RE::Actor* actor) noexcept {
            if (!actor) {
                return false;
            }
            if (actor->Is3DLoaded()) {
                return true;
            }
            const auto* cell = actor->GetParentCell();
            return cell != nullptr && cell->IsAttached();
        }

        // Third-party horn NIFs (e.g. NK_HornSlider dragon_horns_*.nif) often carry large
        // non-zero BSTriShape local translations (Y = +1390 / -310) cancelled by opposite
        // modelBound centers, or tight culling spheres (r = 8..12). Never mutate local.scale
        // on skinned horn geometries (skinning ignores local.scale while worldBound breaks the
        // offset cancellation and flings the sphere hundreds of units away), and re-anchor /
        // widen per-instance modelBound around NPC Head [Head] so close cameras never cull horns.
        void SanitizeHornGeometryBounds(
            RE::NiAVObject* root3D,
            RE::NiAVObject* hornObj,
            const RE::BSFixedString& nodeName,
            RE::FormID actorFormId,
            RE::FormID baseFormId) {
            if (!root3D || !hornObj) {
                return;
            }
            const auto* headBone = root3D->GetObjectByName("NPC Head [Head]");
            if (!headBone || !IsFinitePoint(headBone->world.translate)) {
                return;
            }
            const float headScale =
                (std::isfinite(headBone->world.scale) && headBone->world.scale > 0.05f)
                    ? headBone->world.scale
                    : 1.0f;
            const RE::NiPoint3 desiredWorldCenter{
                headBone->world.translate.x,
                headBone->world.translate.y,
                headBone->world.translate.z + 8.0f * headScale
            };

            RE::NiUpdateData updateCtx{};
            hornObj->Update(updateCtx);

            std::size_t repairedCount = 0u;
            std::size_t recenteredCount = 0u;
            float maxPrevDist = 0.0f;
            RE::BSVisit::TraverseScenegraphGeometries(
                hornObj,
                [&](RE::BSGeometry* geom) -> RE::BSVisit::BSVisitControl {
                    if (!geom) {
                        return RE::BSVisit::BSVisitControl::kContinue;
                    }
                    const float geomScale = geom->world.scale;
                    if (!std::isfinite(geomScale) || geomScale <= 1.0e-3f) {
                        return RE::BSVisit::BSVisitControl::kContinue;
                    }
                    const float dist = IsFinitePoint(geom->worldBound.center)
                                           ? (geom->worldBound.center - desiredWorldCenter).Length()
                                           : std::numeric_limits<float>::infinity();
                    const float curRadius = geom->worldBound.radius;
                    const bool badCenter = !std::isfinite(dist) || dist > 10.0f * headScale;
                    const bool smallRadius =
                        !std::isfinite(curRadius) || curRadius < 24.0f * headScale;
                    if (!badCenter && !smallRadius) {
                        return RE::BSVisit::BSVisitControl::kContinue;
                    }

                    auto& mb = geom->GetModelData().modelBound;
                    if (badCenter) {
                        const RE::NiPoint3 localCenter = geom->world.Invert() * desiredWorldCenter;
                        if (IsFinitePoint(localCenter)) {
                            mb.center = localCenter;
                            ++recenteredCount;
                            if (std::isfinite(dist)) {
                                maxPrevDist = (std::max)(maxPrevDist, dist);
                            }
                        }
                    }
                    const float targetWorldRadius = std::clamp(
                        std::isfinite(curRadius) ? curRadius : 0.0f,
                        28.0f * headScale,
                        48.0f * headScale);
                    mb.radius = targetWorldRadius / geomScale;
                    ++repairedCount;
                    return RE::BSVisit::BSVisitControl::kContinue;
                });

            if (repairedCount > 0u) {
                hornObj->Update(updateCtx);
                if (recenteredCount > 0u) {
                    MORWHA_LOG_INFO(
                        "Mortal3dSyncService: Re-centered displaced horn bound '{}' on actor {:08X} (base {:08X}, geoms={}, recentered={}, prevDist={:.1f})",
                        nodeName.c_str(),
                        actorFormId,
                        baseFormId,
                        repairedCount,
                        recenteredCount,
                        maxPrevDist);
                } else {
                    MORWHA_LOG_DEBUG(
                        "Mortal3dSyncService: Expanded horn culling radius '{}' on actor {:08X} (base {:08X}, geoms={})",
                        nodeName.c_str(),
                        actorFormId,
                        baseFormId,
                        repairedCount);
                }
            }
        }

        // Eye NIFs that combine AlphaBlend + AlphaTest at threshold 0 (flags 0x12ED, thresh 0)
        // on 3D eyelash overlays write depth on alpha=1 soft fringe pixels, producing pale halos.
        // Clearing AlphaTest when threshold == 0 matches pre-baked FaceGen eye meshes (0x10ED).
        void SanitizeEyeAlphaProperties(
            RE::TESNPC* npc,
            RE::BSFaceGenNiNode* faceNode) {
            if (!npc || !faceNode || !npc->headParts || npc->numHeadParts <= 0) {
                return;
            }
            for (std::int8_t i = 0; i < npc->numHeadParts; ++i) {
                const RE::BGSHeadPart* hp = npc->headParts[i];
                if (!hp || hp->type.get() != RE::BGSHeadPart::HeadPartType::kEyes ||
                    hp->formEditorID.empty()) {
                    continue;
                }
                if (auto* eyeObj = faceNode->GetObjectByName(hp->formEditorID)) {
                    RE::BSVisit::TraverseScenegraphGeometries(
                        eyeObj,
                        [](RE::BSGeometry* geom) -> RE::BSVisit::BSVisitControl {
                            if (!geom) {
                                return RE::BSVisit::BSVisitControl::kContinue;
                            }
                            auto& geomData = geom->GetGeometryRuntimeData();
                            auto* alphaProp = geomData.alphaProperty.get();
                            if (alphaProp &&
                                alphaProp->GetAlphaBlending() &&
                                alphaProp->GetAlphaTesting() &&
                                alphaProp->alphaThreshold == 0u) {
                                if (alphaProp->GetRefCount() > 1u) {
                                    if (auto* clonedObj = alphaProp->Clone()) {
                                        auto* clonedAlpha =
                                            netimmerse_cast<RE::NiAlphaProperty*>(clonedObj);
                                        if (clonedAlpha) {
                                            clonedAlpha->SetAlphaTesting(false);
                                            geomData.alphaProperty.reset(clonedAlpha);
                                        } else if (clonedObj->GetRefCount() == 0u) {
                                            delete clonedObj;
                                        }
                                    }
                                } else {
                                    alphaProp->SetAlphaTesting(false);
                                }
                            }
                            return RE::BSVisit::BSVisitControl::kContinue;
                        });
                }
            }
        }

        // Third-party face-part NIFs (e.g. brow meshes exported from adult head height) can carry
        // an uncancelled BSDynamicTriShape local.translate (Z = +120.34) while NiSkinData::rootParentToSkin
        // is identity (0,0,0), displacing the brows ~6 feet above the actor's head and culling them.
        // Zeroing uncancelled local.translate restores exact forehead placement (matching pre-baked FaceGeom).
        void SanitizeUncancelledFacePartTransforms(
            RE::TESNPC* npc,
            RE::BSFaceGenNiNode* faceNode,
            RE::FormID actorFormId) {
            if (!npc || !faceNode || !npc->headParts || npc->numHeadParts <= 0) {
                return;
            }
            RE::NiUpdateData updateCtx{};
            for (std::int8_t i = 0; i < npc->numHeadParts; ++i) {
                const RE::BGSHeadPart* hp = npc->headParts[i];
                if (!hp || hp->formEditorID.empty()) {
                    continue;
                }
                const auto type = hp->type.get();
                if (type != RE::BGSHeadPart::HeadPartType::kEyebrows &&
                    type != RE::BGSHeadPart::HeadPartType::kEyes &&
                    type != RE::BGSHeadPart::HeadPartType::kFacialHair &&
                    type != RE::BGSHeadPart::HeadPartType::kScar) {
                    continue;
                }
                if (auto* partObj = faceNode->GetObjectByName(hp->formEditorID)) {
                    RE::BSVisit::TraverseScenegraphGeometries(
                        partObj,
                        [&](RE::BSGeometry* geom) -> RE::BSVisit::BSVisitControl {
                            if (!geom || !IsFinitePoint(geom->local.translate)) {
                                return RE::BSVisit::BSVisitControl::kContinue;
                            }
                            const float localLen = geom->local.translate.Length();
                            if (localLen <= 20.0f) {
                                return RE::BSVisit::BSVisitControl::kContinue;
                            }
                            const auto* skin = geom->GetGeometryRuntimeData().skinInstance.get();
                            if (skin && skin->skinData &&
                                skin->skinData->rootParentToSkin.translate.Length() < 1.0f) {
                                const RE::NiPoint3 prev = geom->local.translate;
                                geom->local.translate = RE::NiPoint3{ 0.0f, 0.0f, 0.0f };
                                geom->Update(updateCtx);
                                MORWHA_LOG_INFO(
                                    "Mortal3dSyncService: Zeroed uncancelled local.translate ({:.2f},{:.2f},{:.2f}) on FaceGen part '{}' for actor {:08X}",
                                    prev.x,
                                    prev.y,
                                    prev.z,
                                    hp->formEditorID.c_str(),
                                    actorFormId);
                            }
                            return RE::BSVisit::BSVisitControl::kContinue;
                        });
                }
            }
        }

        void ApplyActorEarMorphIfNeeded(
            RE::TESNPC* npc,
            RE::BSFaceGenNiNode* faceNode,
            const std::vector<float>& earDeltas) {
            if (!npc || !faceNode || earDeltas.empty() || (earDeltas.size() % 3u) != 0u) {
                return;
            }
            const auto expectedVerts = static_cast<std::uint32_t>(earDeltas.size() / 3u);
            RE::BSDynamicTriShape* headDyn = nullptr;

            if (npc->headParts && npc->numHeadParts > 0) {
                for (std::int8_t i = 0; i < npc->numHeadParts; ++i) {
                    const RE::BGSHeadPart* hp = npc->headParts[i];
                    if (!hp || hp->type.get() != RE::BGSHeadPart::HeadPartType::kFace ||
                        hp->formEditorID.empty()) {
                        continue;
                    }
                    if (auto* obj = faceNode->GetObjectByName(hp->formEditorID)) {
                        if (auto* geom = obj->AsGeometry()) {
                            if (auto* dyn = geom->AsDynamicTriShape();
                                dyn && dyn->GetTrishapeRuntimeData().vertexCount == expectedVerts) {
                                headDyn = dyn;
                                break;
                            }
                        }
                    }
                }
            }

            if (!headDyn) {
                RE::BSVisit::TraverseScenegraphGeometries(
                    faceNode,
                    [&](RE::BSGeometry* geom) -> RE::BSVisit::BSVisitControl {
                        if (auto* dyn = geom ? geom->AsDynamicTriShape() : nullptr) {
                            if (dyn->GetTrishapeRuntimeData().vertexCount == expectedVerts &&
                                FindFaceGenBaseMorphData(dyn) != nullptr) {
                                headDyn = dyn;
                                return RE::BSVisit::BSVisitControl::kStop;
                            }
                        }
                        return RE::BSVisit::BSVisitControl::kContinue;
                    });
            }

            if (!headDyn || headDyn->HasExtraData(kEarMorphMarkerKey)) {
                return;
            }

            bool appliedFgbm = false;
            bool appliedDyn = false;
            auto* fgbm = FindFaceGenBaseMorphData(headDyn);
            if (fgbm && fgbm->vertexData && fgbm->modelVertexCount >= expectedVerts &&
                (fgbm->modelVertexCount == expectedVerts || fgbm->vertexCount == expectedVerts)) {
                for (std::uint32_t v = 0u; v < expectedVerts; ++v) {
                    const float dx = earDeltas[static_cast<std::size_t>(v) * 3u + 0u];
                    const float dy = earDeltas[static_cast<std::size_t>(v) * 3u + 1u];
                    const float dz = earDeltas[static_cast<std::size_t>(v) * 3u + 2u];
                    if (dx != 0.0f || dy != 0.0f || dz != 0.0f) {
                        fgbm->vertexData[v].x += dx;
                        fgbm->vertexData[v].y += dy;
                        fgbm->vertexData[v].z += dz;
                        appliedFgbm = true;
                    }
                }
            }

            {
                auto& dynData = headDyn->GetDynamicTrishapeRuntimeData();
                RE::BSSpinLockGuard guard(dynData.lock);
                if (dynData.dynamicData != nullptr &&
                    dynData.dataSize == expectedVerts * 16u) {
                    auto* rawFloats = static_cast<float*>(dynData.dynamicData);
                    for (std::uint32_t v = 0u; v < expectedVerts; ++v) {
                        const float dx = earDeltas[static_cast<std::size_t>(v) * 3u + 0u];
                        const float dy = earDeltas[static_cast<std::size_t>(v) * 3u + 1u];
                        const float dz = earDeltas[static_cast<std::size_t>(v) * 3u + 2u];
                        if (dx != 0.0f || dy != 0.0f || dz != 0.0f) {
                            rawFloats[static_cast<std::size_t>(v) * 4u + 0u] += dx;
                            rawFloats[static_cast<std::size_t>(v) * 4u + 1u] += dy;
                            rawFloats[static_cast<std::size_t>(v) * 4u + 2u] += dz;
                            appliedDyn = true;
                        }
                    }
                    dynData.frameCount = 0u;
                }
            }

            if (appliedFgbm || appliedDyn) {
                if (appliedFgbm) {
                    if (auto& anim = faceNode->GetRuntimeData().animationData; anim) {
                        RE::BSSpinLockGuard animGuard(anim->lock);
                        anim->unk217 = true;
                    }
                }
                if (auto* marker = RE::NiBooleanExtraData::Create(kEarMorphMarkerKey, true)) {
                    (void)headDyn->AddExtraData(marker);
                }
                MORWHA_LOG_INFO(
                    "Mortal3dSyncService: Applied head morph deltas on '{}' for base {:08X} (verts={}, fod={}, dyn={}, fodCounts=({}/{}))",
                    headDyn->name.c_str() ? headDyn->name.c_str() : "",
                    npc->GetFormID(),
                    expectedVerts,
                    appliedFgbm,
                    appliedDyn,
                    fgbm ? fgbm->modelVertexCount : 0u,
                    fgbm ? fgbm->vertexCount : 0u);
            }
        }
    }  // namespace

    Mortal3dSyncService& Mortal3dSyncService::GetSingleton() noexcept {
        static Mortal3dSyncService instance;
        return instance;
    }

    void Mortal3dSyncService::RegisterEventSink() noexcept {
        {
            std::lock_guard lock(mutex_);
            if (!objectSinkRegistered_) {
                if (auto* holder = RE::ScriptEventSourceHolder::GetSingleton()) {
                    holder->AddEventSink<RE::TESObjectLoadedEvent>(this);
                    holder->AddEventSink<RE::TESEquipEvent>(this);
                    MORWHA_LOG_INFO("Mortal3dSyncService: Registered TESObjectLoadedEvent & TESEquipEvent sinks");
                } else {
                    MORWHA_LOG_ERROR("Mortal3dSyncService: ScriptEventSourceHolder unavailable");
                }

                if (auto* niSource = SKSE::GetNiNodeUpdateEventSource()) {
                    niSource->AddEventSink(this);
                    MORWHA_LOG_INFO("Mortal3dSyncService: Registered SKSE::NiNodeUpdateEvent sink");
                } else {
                    MORWHA_LOG_WARN("Mortal3dSyncService: SKSE NiNodeUpdateEventSource unavailable");
                }

                objectSinkRegistered_ = true;
            }
        }
        RegisterInputSink();
    }

    void Mortal3dSyncService::RegisterInputSink() noexcept {
        std::lock_guard lock(mutex_);
        if (inputSinkRegistered_) {
            return;
        }
        if (auto* dm = RE::BSInputDeviceManager::GetSingleton()) {
            dm->AddEventSink(this);
            inputSinkRegistered_ = true;
            MORWHA_LOG_INFO("Mortal3dSyncService: Registered BSInputDeviceManager frame-sync sink");
        }
    }

    void Mortal3dSyncService::ClearPendingOnRevert() noexcept {
        std::lock_guard lock(mutex_);
        pendingActors_.clear();
        hasPending_.store(false, std::memory_order_release);
    }

    void Mortal3dSyncService::RegisterHydratedNpc(
        RE::FormID baseNpcFormId,
        std::string slotKey,
        Foundation::RgbColor hairColor,
        Foundation::RgbColor skinColor,
        std::optional<Foundation::RgbColor> tailColor,
        std::optional<Foundation::RgbColor> hornColor,
        std::optional<Foundation::RgbColor> earColor,
        std::shared_ptr<const std::vector<float>> earMorphDeltas) {
        if (baseNpcFormId == 0) {
            return;
        }
        std::lock_guard lock(mutex_);
        hydratedByBaseId_.insert_or_assign(
            baseNpcFormId,
            HydratedVisualEntry{
                .slotKey = std::move(slotKey),
                .hairColor = hairColor,
                .skinColor = skinColor,
                .tailColor = tailColor,
                .hornColor = hornColor,
                .earColor = earColor,
                .earMorphDeltas = std::move(earMorphDeltas)
            });
    }

    void Mortal3dSyncService::UnregisterHydratedNpcsBySlotKeys(
        const std::unordered_set<std::string>& slotKeys) {
        if (slotKeys.empty()) {
            return;
        }
        std::lock_guard lock(mutex_);
        std::erase_if(hydratedByBaseId_, [&](const auto& kv) {
            return slotKeys.contains(kv.second.slotKey);
        });
    }

    std::optional<HydratedVisualEntry> Mortal3dSyncService::LookupEntry(RE::FormID baseNpcFormId) const {
        if (baseNpcFormId == 0u) {
            return std::nullopt;
        }
        std::lock_guard lock(mutex_);
        const auto it = hydratedByBaseId_.find(baseNpcFormId);
        if (it == hydratedByBaseId_.end()) {
            return std::nullopt;
        }
        return it->second;
    }

    bool Mortal3dSyncService::HasPendingActorSync(RE::FormID actorFormId) const noexcept {
        if (actorFormId == 0u || !hasPending_.load(std::memory_order_acquire)) {
            return false;
        }
        std::lock_guard lock(mutex_);
        return std::ranges::any_of(pendingActors_, [&](const PendingActorSync& item) {
            return item.actorFormId == actorFormId;
        });
    }

    bool Mortal3dSyncService::QueueActor3dSync(
        RE::Actor* actor,
        bool followupArmorPasses,
        bool reset3dOnFirstLoad,
        const void* staleRoot3D) {
        if (!actor || actor->IsDeleted() || actor->IsDisabled()) {
            return false;
        }
        const auto* base = actor->GetActorBase();
        if (!base || !LookupEntry(base->GetFormID()).has_value()) {
            return false;
        }
        if (!IsActorCellAttachedOrLoaded(actor)) {
            MORWHA_LOG_DEBUG(
                "Mortal3dSyncService: Deferring 3D sync for off-cell actor {:08X} until cell loads",
                actor->GetFormID());
            return false;
        }

        const RE::FormID actorFormId = actor->GetFormID();
        const RE::ActorHandle handle = actor->GetHandle();
        const State::SessionEpoch epoch = State::GetSessionEpoch();
        const std::uint8_t followupCount = followupArmorPasses ? 4u : 0u;

        {
            std::lock_guard lock(mutex_);
            const auto it = std::ranges::find_if(pendingActors_, [&](const PendingActorSync& entry) {
                return entry.actorFormId == actorFormId;
            });
            if (it != pendingActors_.end()) {
                it->handle = handle;
                it->epoch = epoch;
                it->retriesRemaining = kDefaultSyncRetries;
                it->followupPassesRemaining =
                    (std::max)(it->followupPassesRemaining, followupCount);
                it->quietFollowupPass = false;
                it->reset3dOnFirstLoad = it->reset3dOnFirstLoad || reset3dOnFirstLoad;
                if (staleRoot3D != nullptr) {
                    it->staleRoot3D = staleRoot3D;
                }
            } else {
                pendingActors_.push_back(PendingActorSync{
                    .handle = handle,
                    .actorFormId = actorFormId,
                    .epoch = epoch,
                    .retriesRemaining = kDefaultSyncRetries,
                    .followupPassesRemaining = followupCount,
                    .quietFollowupPass = false,
                    .reset3dOnFirstLoad = reset3dOnFirstLoad,
                    .staleRoot3D = staleRoot3D
                });
            }
            hasPending_.store(true, std::memory_order_release);
        }

        ScheduleMainThreadDrain();
        return true;
    }

    void Mortal3dSyncService::CancelActor3dSync(RE::FormID actorFormId) noexcept {
        if (actorFormId == 0 || !hasPending_.load(std::memory_order_acquire)) {
            return;
        }
        std::lock_guard lock(mutex_);
        const auto erased = std::erase_if(pendingActors_, [&](const PendingActorSync& entry) {
            return entry.actorFormId == actorFormId;
        });
        if (erased > 0) {
            hasPending_.store(!pendingActors_.empty(), std::memory_order_release);
        }
    }

    void Mortal3dSyncService::ScheduleMainThreadDrain() noexcept {
        if (drainTaskQueued_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        const auto* tasks = SKSE::GetTaskInterface();
        if (!tasks) {
            drainTaskQueued_.store(false, std::memory_order_release);
            return;
        }

        tasks->AddTask([this]() {
            drainTaskQueued_.store(false, std::memory_order_release);

            std::vector<PendingActorSync> due;
            {
                std::lock_guard lock(mutex_);
                due.swap(pendingActors_);
                hasPending_.store(false, std::memory_order_release);
            }

            if (due.empty()) {
                return;
            }

            auto* ui = RE::UI::GetSingleton();
            const bool gamePaused = (ui != nullptr) && ui->GameIsPaused();

            std::vector<PendingActorSync> requeue;
            requeue.reserve(due.size());

            for (auto& item : due) {
                if (!State::IsSessionEpochCurrent(item.epoch)) {
                    continue;
                }
                const auto actorPtr = item.handle.get();
                if (!actorPtr || actorPtr->IsDeleted() || actorPtr->IsDisabled()) {
                    continue;
                }
                if (!IsActorCellAttachedOrLoaded(actorPtr.get())) {
                    MORWHA_LOG_DEBUG(
                        "Mortal3dSyncService: Dropped pending 3D sync for detached/unloaded actor {:08X} (will re-sync on load)",
                        item.actorFormId);
                    continue;
                }

                RE::TESNPC* npc = actorPtr->GetActorBase();
                auto entryOpt = npc ? LookupEntry(npc->GetFormID()) : std::nullopt;
                if (!npc || !entryOpt) {
                    continue;
                }

                RE::NiAVObject* root3D = actorPtr->Is3DLoaded() ? actorPtr->Get3D(false) : nullptr;
                if (item.staleRoot3D != nullptr) {
                    if (root3D == item.staleRoot3D) {
                        if (!gamePaused && item.retriesRemaining > 0) {
                            --item.retriesRemaining;
                        }
                        if (item.retriesRemaining > 0) {
                            requeue.push_back(item);
                        }
                        continue;
                    }
                    item.staleRoot3D = nullptr;
                }
                if (root3D != nullptr && item.reset3dOnFirstLoad && !actorPtr->IsOnMount()) {
                    item.reset3dOnFirstLoad = false;
                    item.staleRoot3D = root3D;
                    item.retriesRemaining = kDefaultSyncRetries;
                    actorPtr->DoReset3D(true);
                    requeue.push_back(item);
                    continue;
                }
                RE::BSFaceGenNiNode* faceNode =
                    (root3D != nullptr) ? actorPtr->GetFaceNodeSkinned() : nullptr;

                if (root3D != nullptr && faceNode != nullptr && !actorPtr->IsOnMount()) {
                    const auto tSyncStart = std::chrono::steady_clock::now();
                    applyingSync_.store(true, std::memory_order_release);
                    if (npc->race && IsEffectiveChildRace(npc->race)) {
                        if (npc->skin && HasPelvisSlotOrTngKeyword(npc->skin)) {
                            npc->skin = nullptr;
                            item.staleRoot3D = root3D;
                            item.retriesRemaining = kDefaultSyncRetries;
                            actorPtr->DoReset3D(true);
                            applyingSync_.store(false, std::memory_order_release);
                            requeue.push_back(item);
                            continue;
                        }
                        if (root3D->GetObjectByName("TailBone01") != nullptr) {
                            const auto liveSex = npc->IsFemale()
                                                     ? Foundation::Sex::Female
                                                     : Foundation::Sex::Male;
                            ChildRaceCatalog::GetSingleton().NoteLiveTailBoneObserved(
                                npc->race, liveSex);
                        }
                    }
                    if (ChimeraAccessoryCatalog::GetSingleton().SyncActorChimeraSkin(
                            actorPtr.get())) {
                        item.staleRoot3D = root3D;
                        item.retriesRemaining = kDefaultSyncRetries;
                        actorPtr->DoReset3D(true);
                        applyingSync_.store(false, std::memory_order_release);
                        requeue.push_back(item);
                        continue;
                    }
                    const RE::NiColor hairColor{
                        static_cast<float>(entryOpt->hairColor.r) / 128.0f,
                        static_cast<float>(entryOpt->hairColor.g) / 128.0f,
                        static_cast<float>(entryOpt->hairColor.b) / 128.0f
                    };
                    // Run base hair/skin updates before custom part tinting so UpdateBodyTint never
                    // clobbers horn or ear tints.
                    root3D->UpdateHairColor(hairColor);
                    ApplyCompensatedActorHairTint(npc, faceNode, entryOpt->hairColor);
                    actorPtr->UpdateSkinColor();
                    ApplyActorChimeraPartTints(
                        actorPtr.get(),
                        root3D,
                        faceNode,
                        entryOpt->tailColor,
                        entryOpt->hornColor,
                        entryOpt->earColor);
                    if (entryOpt->earMorphDeltas && !entryOpt->earMorphDeltas->empty()) {
                        ApplyActorEarMorphIfNeeded(npc, faceNode, *entryOpt->earMorphDeltas);
                    }
                    SanitizeEyeAlphaProperties(npc, faceNode);
                    SanitizeUncancelledFacePartTransforms(npc, faceNode, actorPtr->GetFormID());
                    applyingSync_.store(false, std::memory_order_release);

                    const auto& accessoryCatalog = ChimeraAccessoryCatalog::GetSingleton();
                    const auto& hybridSkinSvc = HybridSkinService::GetSingleton();
                    if (npc->headParts && npc->numHeadParts > 0) {
                        for (std::int8_t i = 0; i < npc->numHeadParts; ++i) {
                            const RE::BGSHeadPart* hp = npc->headParts[i];
                            if (!hp) {
                                continue;
                            }
                            if (!hp->formEditorID.empty() &&
                                (hybridSkinSvc.IsRuntimeHybridFacePart(hp) ||
                                 accessoryCatalog.IsRuntimeBeastMouthPart(hp) ||
                                 accessoryCatalog.IsCatalogedAccessoryMouth(hp))) {
                                SkeeOverlayClient::GetSingleton().ClearHeadNodeTextureOverrides(
                                    actorPtr.get(), hp->formEditorID.c_str());
                            }
                            const bool isPromotedHorn = accessoryCatalog.IsRuntimePromotedHornPart(hp);
                            const bool isAnyHorn =
                                isPromotedHorn || accessoryCatalog.IsCatalogedHornHeadPart(hp);
                            if (isAnyHorn) {
                                auto sanitizeHornNode = [&](const RE::BSFixedString& nodeName) {
                                    if (nodeName.empty()) {
                                        return;
                                    }
                                    if (auto* hornObj = faceNode->GetObjectByName(nodeName)) {
                                        SanitizeHornGeometryBounds(
                                            root3D,
                                            hornObj,
                                            nodeName,
                                            actorPtr->GetFormID(),
                                            npc->GetFormID());
                                    }
                                };
                                sanitizeHornNode(hp->formEditorID);
                                for (const auto* extra : hp->extraParts) {
                                    if (extra) {
                                        sanitizeHornNode(extra->formEditorID);
                                    }
                                }
                            }
                            if (!isPromotedHorn) {
                                continue;
                            }
                            const bool attached = !hp->formEditorID.empty() &&
                                                  (faceNode->GetObjectByName(hp->formEditorID) != nullptr);
                            if (attached) {
                                MORWHA_LOG_INFO(
                                    "Mortal3dSyncService: Verified promoted horn headPart '{}' ({:08X}) in FaceGen 3D for actor {:08X} (base {:08X})",
                                    hp->formEditorID.c_str(),
                                    hp->GetFormID(),
                                    actorPtr->GetFormID(),
                                    npc->GetFormID());
                            } else {
                                MORWHA_LOG_WARN(
                                    "Mortal3dSyncService: Promoted horn headPart '{}' ({:08X}) not found under FaceGen node for actor {:08X} (base {:08X})",
                                    hp->formEditorID.c_str(),
                                    hp->GetFormID(),
                                    actorPtr->GetFormID(),
                                    npc->GetFormID());
                            }
                        }
                    }

                    if (!item.quietFollowupPass) {
                        const double syncMs =
                            std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - tSyncStart)
                                .count();
                        MORWHA_LOG_INFO(
                            "Mortal3dSyncService: Synced 3D hair & skin shaders for actor {:08X} (base {:08X}, key '{}', elapsed={:.1f}ms)",
                            actorPtr->GetFormID(),
                            npc->GetFormID(),
                            entryOpt->slotKey,
                            syncMs);
                    }
                    // When armor/clothing is equipped or unequipped, BipedAnim finishes attaching
                    // the newly exposed naked body/hand/foot geometries asynchronously across the
                    // next few unpaused frames. Do not consume follow-up passes while paused (e.g.
                    // when `unequipall` is typed in the open console before BipedAnim ticks).
                    if (item.followupPassesRemaining > 0u) {
                        if (!gamePaused) {
                            --item.followupPassesRemaining;
                        }
                        item.quietFollowupPass = true;
                        requeue.push_back(item);
                    }
                } else {
                    if (!gamePaused) {
                        if (item.retriesRemaining > 0) {
                            --item.retriesRemaining;
                        }
                        if (item.retriesRemaining == 0) {
                            MORWHA_LOG_WARN(
                                "Mortal3dSyncService: Timed out waiting for 3D FaceGen on actor {:08X}",
                                item.actorFormId);
                            continue;
                        }
                    }
                    requeue.push_back(item);
                }
            }

            if (!requeue.empty()) {
                std::lock_guard lock(mutex_);
                for (const auto& item : requeue) {
                    if (!State::IsSessionEpochCurrent(item.epoch)) {
                        continue;
                    }
                    const bool alreadyQueued = std::ranges::any_of(pendingActors_, [&](const PendingActorSync& cur) {
                        return cur.actorFormId == item.actorFormId;
                    });
                    if (!alreadyQueued) {
                        pendingActors_.push_back(item);
                    }
                }
                hasPending_.store(!pendingActors_.empty(), std::memory_order_release);
            }
        });
    }

    RE::BSEventNotifyControl Mortal3dSyncService::ProcessEvent(
        const RE::TESObjectLoadedEvent* event,
        RE::BSTEventSource<RE::TESObjectLoadedEvent>*) {
        if (!event) {
            return RE::BSEventNotifyControl::kContinue;
        }
        if (!event->loaded) {
            CancelActor3dSync(event->formID);
            return RE::BSEventNotifyControl::kContinue;
        }
        auto* refr = RE::TESForm::LookupByID<RE::TESObjectREFR>(event->formID);
        auto* actor = refr ? refr->As<RE::Actor>() : nullptr;
        if (actor) {
            (void)QueueActor3dSync(actor);
        }
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl Mortal3dSyncService::ProcessEvent(
        const RE::TESEquipEvent* event,
        RE::BSTEventSource<RE::TESEquipEvent>*) {
        if (applyingSync_.load(std::memory_order_acquire) || !event || !event->actor) {
            return RE::BSEventNotifyControl::kContinue;
        }
        if (auto* actor = event->actor->As<RE::Actor>()) {
            QueueActor3dSync(actor, /*followupArmorPasses=*/true);
        }
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl Mortal3dSyncService::ProcessEvent(
        const SKSE::NiNodeUpdateEvent* event,
        RE::BSTEventSource<SKSE::NiNodeUpdateEvent>*) {
        if (applyingSync_.load(std::memory_order_acquire) || !event || !event->reference) {
            return RE::BSEventNotifyControl::kContinue;
        }
        if (auto* actor = event->reference->As<RE::Actor>()) {
            QueueActor3dSync(actor);
        }
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl Mortal3dSyncService::ProcessEvent(
        RE::InputEvent* const*,
        RE::BSTEventSource<RE::InputEvent*>*) {
        if (!hasPending_.load(std::memory_order_acquire)) {
            return RE::BSEventNotifyControl::kContinue;
        }
        const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
        const auto prevMs = lastPollMs_.load(std::memory_order_relaxed);
        if ((nowMs - prevMs) >= kPollIntervalMs) {
            lastPollMs_.store(nowMs, std::memory_order_relaxed);
            ScheduleMainThreadDrain();
        }
        return RE::BSEventNotifyControl::kContinue;
    }

}  // namespace MORWHA::Engine
