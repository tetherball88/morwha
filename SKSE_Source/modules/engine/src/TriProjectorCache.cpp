#include "morwha/engine/TriProjectorCache.h"

#include "morwha/engine/ChildRaceCatalog.h"
#include "morwha/engine/EngineLogging.h"
#include "morwha/engine/FaceAnchorCatalog.h"
#include "morwha/engine/HeadPartPoolIndexer.h"
#include "morwha/engine/LiveActorMeshExtractor.h"
#include "morwha/engine/TesNpcHydrator.h"
#include "morwha/engine/VfsAssetReader.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <span>
#include <type_traits>
#include <unordered_set>
#include <vector>

namespace MORWHA::Engine {

    static_assert(
        sizeof(Core::EyeSample) == State::kEyeIrisSampleByteSize &&
            std::is_trivially_copyable_v<Core::EyeSample>,
        "Core::EyeSample must stay a 48-byte trivially-copyable POD for EyeIrisCache");

    namespace {

        [[nodiscard]] std::string ToAsciiLower(std::string_view text) {
            std::string out(text);
            for (char& ch : out) {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            return out;
        }

        [[nodiscard]] std::string MakeRaceSexCacheKey(
            std::uint32_t raceFormId,
            Foundation::Sex sex) {
            return std::format("{:08X}_{}", raceFormId, static_cast<unsigned>(sex));
        }

        [[nodiscard]] std::string MakeRaceSexTopoCacheKey(
            std::uint32_t raceFormId,
            Foundation::Sex sex,
            Foundation::TopologyPool topology) {
            return std::format(
                "{:08X}_{}_{}",
                raceFormId,
                static_cast<unsigned>(sex),
                static_cast<unsigned>(topology));
        }

        [[nodiscard]] std::string MakeDonorBaselineCacheKey(
            std::string_view targetKey,
            std::uint32_t donorRaceFormId,
            Foundation::Sex donorSex,
            Foundation::TopologyPool donorTopology) {
            return std::format(
                "{}|{:08X}_{}_{}",
                targetKey,
                donorRaceFormId,
                static_cast<unsigned>(donorSex),
                static_cast<unsigned>(donorTopology));
        }

        [[nodiscard]] bool IsDynamicDpfNpc(const RE::TESNPC* npc) noexcept {
            if (!npc) {
                return false;
            }
            const auto* defFile = npc->GetFile(0);
            return defFile &&
                   defFile->GetFilename().data() &&
                   HeadPartPoolIndexer::EqualsCaseInsensitive(defFile->GetFilename(), "DPF.esp");
        }

        [[nodiscard]] Core::ExtractedMeshBlock MakeSyntheticEyeSphereClouds(
            Core::Float3 leftCenter,
            Core::Float3 rightCenter) {
            Core::ExtractedMeshBlock eyes{};
            eyes.name = "SyntheticEyes";
            eyes.shaderType = 16u;
            const std::array<std::array<float, 3>, 8> dirs{ {
                { +1.0f, 0.0f, 0.0f }, { -1.0f, 0.0f, 0.0f },
                { 0.0f, +1.0f, 0.0f }, { 0.0f, -1.0f, 0.0f },
                { 0.0f, 0.0f, +1.0f }, { 0.0f, 0.0f, -1.0f },
                { 0.577f, 0.577f, 0.577f }, { -0.577f, 0.577f, -0.577f }
            } };
            auto appendOrb = [&](Core::Float3 c) {
                for (const auto& d : dirs) {
                    eyes.vertices.push_back(c.x + 1.0f * d[0]);
                    eyes.vertices.push_back(c.y + 1.0f * d[1]);
                    eyes.vertices.push_back(c.z + 1.0f * d[2]);
                }
            };
            appendOrb(leftCenter);
            appendOrb(rightCenter);
            eyes.vertexCount = static_cast<std::uint32_t>(eyes.vertices.size() / 3u);
            return eyes;
        }

        [[nodiscard]] std::vector<Core::MeshView> CollectEyeSurfaceViews(
            const Core::ExtractedHeadScene& scene) {
            std::vector<Core::MeshView> views;
            views.reserve(scene.eyeMeshIndices.size());
            for (const std::size_t idx : scene.eyeMeshIndices) {
                if (idx < scene.allMeshes.size()) {
                    const auto& em = scene.allMeshes[idx];
                    views.push_back(Core::MeshView{ em.vertices, em.triangles });
                }
            }
            return views;
        }

    }  // namespace

    TriProjectorCache& TriProjectorCache::GetSingleton() noexcept {
        // Immortal singleton so detached background workers can never hit static-destructor teardown races.
        static auto* instance = new TriProjectorCache();
        return *instance;
    }

    std::size_t TriProjectorCache::LoadEyeIrisDiskCache(const std::filesystem::path& filePath) {
        {
            std::lock_guard lock(mutex_);
            if (irisDiskCacheLoaded_) {
                return irisDiskCache_.size();
            }
        }

        auto loaded = State::LoadEyeIrisCacheSafe(filePath);
        if (!loaded.ok) {
            MORWHA_LOG_WARN(
                "TriProjectorCache: Ignoring corrupt/incompatible EyeIrisCache '{}' ({}); rebuilding in background",
                filePath.string(),
                loaded.error);
        }

        std::lock_guard lock(mutex_);
        if (!irisDiskCacheLoaded_) {
            irisDiskCacheLoaded_ = true;
            if (loaded.ok && !loaded.entries.empty()) {
                for (auto& [k, v] : loaded.entries) {
                    irisDiskCache_.try_emplace(std::move(k), v);
                }
            }
        }
        return irisDiskCache_.size();
    }

    bool TriProjectorCache::SaveEyeIrisDiskCacheIfDirty(const std::filesystem::path& filePath) {
        std::unordered_map<std::string, State::EyeIrisCacheEntry> snapshot;
        {
            std::lock_guard lock(mutex_);
            if (!irisDiskCacheDirty_ || irisDiskCache_.empty()) {
                return false;
            }
            snapshot = irisDiskCache_;
            irisDiskCacheDirty_ = false;
        }

        std::string err;
        if (!State::SaveEyeIrisCacheAtomic(filePath, snapshot, &err)) {
            MORWHA_LOG_WARN(
                "TriProjectorCache: Failed saving EyeIrisCache '{}' ({})",
                filePath.string(),
                err);
            std::lock_guard lock(mutex_);
            irisDiskCacheDirty_ = true;
            return false;
        }
        MORWHA_LOG_DEBUG(
            "TriProjectorCache: Saved {} eye iris entries to '{}'",
            snapshot.size(),
            filePath.string());
        return true;
    }

    EyePartWarmDesc TriProjectorCache::SnapshotEyePartWarmDesc(const RE::BGSHeadPart* eyePart) {
        EyePartWarmDesc out{};
        if (!eyePart) {
            return out;
        }
        out.partFormId = eyePart->GetFormID();
        if (eyePart->model.c_str() && eyePart->model.c_str()[0] != '\0') {
            out.modelVfsPath = BuildMeshVfsPath(eyePart->model.c_str());
        }
        if (eyePart->textureSet != nullptr) {
            const char* p =
                eyePart->textureSet->textures[RE::BSTextureSet::Texture::kDiffuse].textureName.c_str();
            if (p && p[0] != '\0') {
                out.diffuseTexPath = BuildTextureVfsPath(p);
            }
        }
        return out;
    }

    RaceBasisWarmDesc TriProjectorCache::SnapshotRaceBasisWarmDesc(
        RE::TESRace* race,
        Foundation::Sex sex,
        Foundation::TopologyPool topology,
        bool includeAnchorPool) {
        RaceBasisWarmDesc desc{};
        if (!race) {
            return desc;
        }

        const auto& poolIndexer = HeadPartPoolIndexer::GetSingleton();
        const auto* pool = poolIndexer.GetPool(race, sex, topology);
        if ((!pool || !pool->primaryFace) && topology == Foundation::TopologyPool::HighPolyHead) {
            pool = poolIndexer.GetPool(race, sex, Foundation::TopologyPool::Vanilla);
        }
        if (!pool || !pool->primaryFace) {
            return desc;
        }

        const RE::BGSHeadPart* facePart = pool->primaryFace;
        const char* rawChargen =
            facePart->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
        desc.chargenPath = BuildMeshVfsPath(rawChargen ? rawChargen : "");
        if (desc.chargenPath.empty()) {
            return {};
        }

        desc.raceFormId = race->GetFormID();
        desc.sex = sex;
        desc.topology = topology;
        desc.primaryEdid = race->GetFormEditorID() ? race->GetFormEditorID() : "";
        desc.fallbackEdid =
            (race->morphRace && race->morphRace->GetFormEditorID())
                ? race->morphRace->GetFormEditorID()
                : "";
        desc.facePartEdid = facePart->GetFormEditorID() ? facePart->GetFormEditorID() : "";
        desc.headModelPath =
            BuildMeshVfsPath(facePart->model.c_str() ? facePart->model.c_str() : "");

        const char* rawRace =
            facePart->morphs[RE::BGSHeadPart::MorphIndices::kRaceMorph].model.c_str();
        desc.racePath = BuildMeshVfsPath(rawRace ? rawRace : "");

        const char* rawDefault =
            facePart->morphs[RE::BGSHeadPart::MorphIndices::kDefaultMorph].model.c_str();
        desc.defaultPath = BuildMeshVfsPath(rawDefault ? rawDefault : "");

        // Deduplicated eye candidates (preserving Vanilla -> HighPolyHead search order, primaryEye first).
        std::unordered_set<std::string> seenEyeTuples;
        std::unordered_set<std::string> seenRestEyeModels;
        auto pushEyePart = [&](const RE::BGSHeadPart* eyeHp) {
            if (!eyeHp) {
                return;
            }
            const std::string modelPath =
                BuildMeshVfsPath(eyeHp->model.c_str() ? eyeHp->model.c_str() : "");
            if (!modelPath.empty()) {
                const std::string lowerModel = ToAsciiLower(modelPath);
                if (seenRestEyeModels.insert(lowerModel).second) {
                    desc.restEyeModelPaths.push_back(modelPath);
                }
            }
            const char* rawEyeTri =
                eyeHp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
            const std::string candChargen = BuildMeshVfsPath(rawEyeTri ? rawEyeTri : "");
            if (candChargen.empty()) {
                return;
            }
            const char* rawEyeRace =
                eyeHp->morphs[RE::BGSHeadPart::MorphIndices::kRaceMorph].model.c_str();
            const char* rawEyeDefault =
                eyeHp->morphs[RE::BGSHeadPart::MorphIndices::kDefaultMorph].model.c_str();
            const std::string candRace = BuildMeshVfsPath(rawEyeRace ? rawEyeRace : "");
            const std::string candDefault = BuildMeshVfsPath(rawEyeDefault ? rawEyeDefault : "");
            const std::string dedupKey = std::format(
                "{}|{}|{}|{}",
                ToAsciiLower(candChargen),
                ToAsciiLower(candRace),
                ToAsciiLower(candDefault),
                ToAsciiLower(modelPath));
            if (seenEyeTuples.insert(dedupKey).second) {
                desc.eyeCandidates.push_back(RaceBasisWarmDesc::EyeTriCandidate{
                    .chargenPath = candChargen,
                    .racePath = candRace,
                    .defaultPath = candDefault,
                    .modelPath = modelPath
                });
            }
        };
        const std::array<Foundation::TopologyPool, 2> eyeTopoOrder =
            (topology == Foundation::TopologyPool::HighPolyHead)
                ? std::array<Foundation::TopologyPool, 2>{
                      Foundation::TopologyPool::HighPolyHead,
                      Foundation::TopologyPool::Vanilla }
                : std::array<Foundation::TopologyPool, 2>{
                      Foundation::TopologyPool::Vanilla,
                      Foundation::TopologyPool::HighPolyHead };
        for (const auto topo : eyeTopoOrder) {
            const auto* eyePool = poolIndexer.GetPool(race, sex, topo);
            if (!eyePool) {
                continue;
            }
            pushEyePart(eyePool->primaryEye);
            for (const auto* eyeHp : eyePool->eyes) {
                pushEyePart(eyeHp);
            }
        }

        // Deduplicated mouth candidates (preserving face topology order + race kMisc fallback).
        const bool faceIsHph =
            (topology == Foundation::TopologyPool::HighPolyHead) ||
            HeadPartPoolIndexer::ContainsCaseInsensitive(desc.chargenPath, "high poly head") ||
            HeadPartPoolIndexer::ContainsCaseInsensitive(desc.chargenPath, "kl\\");
        const std::array<Foundation::TopologyPool, 2> mouthTopoOrder =
            faceIsHph
                ? std::array<Foundation::TopologyPool, 2>{
                      Foundation::TopologyPool::HighPolyHead,
                      Foundation::TopologyPool::Vanilla }
                : std::array<Foundation::TopologyPool, 2>{
                      Foundation::TopologyPool::Vanilla,
                      Foundation::TopologyPool::HighPolyHead };
        std::unordered_set<std::string> seenMouthTuples;
        auto pushMouthPart = [&](const RE::BGSHeadPart* mouthHp) {
            if (!mouthHp) {
                return;
            }
            const char* rawMouthTri =
                mouthHp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
            const std::string candChargen = BuildMeshVfsPath(rawMouthTri ? rawMouthTri : "");
            if (candChargen.empty()) {
                return;
            }
            const char* rawMouthRace =
                mouthHp->morphs[RE::BGSHeadPart::MorphIndices::kRaceMorph].model.c_str();
            const char* rawMouthDefault =
                mouthHp->morphs[RE::BGSHeadPart::MorphIndices::kDefaultMorph].model.c_str();
            const std::string candRace = BuildMeshVfsPath(rawMouthRace ? rawMouthRace : "");
            const std::string candDefault = BuildMeshVfsPath(rawMouthDefault ? rawMouthDefault : "");
            const std::string dedupKey = std::format(
                "{}|{}|{}",
                ToAsciiLower(candChargen),
                ToAsciiLower(candRace),
                ToAsciiLower(candDefault));
            if (seenMouthTuples.insert(dedupKey).second) {
                desc.mouthCandidates.push_back(RaceBasisWarmDesc::MouthTriCandidate{
                    .chargenPath = candChargen,
                    .racePath = candRace,
                    .defaultPath = candDefault
                });
            }
        };
        for (const auto topo : mouthTopoOrder) {
            const auto* mouthPool = poolIndexer.GetPool(race, sex, topo);
            if (!mouthPool) {
                continue;
            }
            pushMouthPart(mouthPool->primaryMouth);
            for (const auto* candMouth : mouthPool->mouths) {
                pushMouthPart(candMouth);
            }
        }
        {
            const RE::SEX reSex =
                (sex == Foundation::Sex::Female) ? RE::SEX::kFemale : RE::SEX::kMale;
            pushMouthPart(
                race->GetHeadPartByType(RE::BGSHeadPart::HeadPartType::kMisc, reSex));
        }

        if (includeAnchorPool) {
            desc.buildTargetContext = true;
            desc.anchorPool = FaceAnchorCatalog::GetSingleton().GatherMorphPoolForRace(race, sex);
            if (IsEffectiveChildRace(race)) {
                desc.childNativeAnchorPool =
                    HeadPartPoolIndexer::GetSingleton().GatherChildNativeMorphPool(
                        race, sex, topology);
            }
        }
        return desc;
    }

    DonorNifWarmDesc TriProjectorCache::SnapshotDonorNifWarmDesc(RE::TESNPC* rootFaceNpc) {
        DonorNifWarmDesc out{};
        if (!rootFaceNpc || IsDynamicDpfNpc(rootFaceNpc)) {
            return out;
        }
        out.rootNpcFormId = rootFaceNpc->GetFormID();
        out.faceGeomPath = BuildNpcFaceGeomVfsPath(rootFaceNpc);
        RE::BGSHeadPart* faceHp =
            rootFaceNpc->GetCurrentHeadPartByType(RE::BGSHeadPart::HeadPartType::kFace);
        if (!faceHp) {
            faceHp = rootFaceNpc->GetHeadPartByType(RE::BGSHeadPart::HeadPartType::kFace);
        }
        if (faceHp && faceHp->GetFormEditorID()) {
            out.prefFacePartEdid = faceHp->GetFormEditorID();
        }
        return out;
    }

    bool TriProjectorCache::IsEyeHeadPartCached(std::uint32_t partFormId) const {
        if (partFormId == 0u) {
            return true;
        }
        std::lock_guard lock(mutex_);
        return headPartIrisCache_.contains(partFormId);
    }

    bool TriProjectorCache::IsCanonicalTriAssetCached(
        std::uint32_t raceFormId,
        Foundation::Sex sex,
        Foundation::TopologyPool topology) const {
        if (raceFormId == 0u) {
            return true;
        }
        const std::string key = MakeRaceSexTopoCacheKey(raceFormId, sex, topology);
        std::lock_guard lock(mutex_);
        return canonicalAssetCache_.contains(key);
    }

    bool TriProjectorCache::IsTargetContextCached(
        std::uint32_t raceFormId,
        Foundation::Sex sex,
        Foundation::TopologyPool topology) const {
        if (raceFormId == 0u) {
            return true;
        }
        const std::string key = MakeRaceSexTopoCacheKey(raceFormId, sex, topology);
        std::lock_guard lock(mutex_);
        return targetContextCache_.contains(key);
    }

    bool TriProjectorCache::IsDonorBaselineCached(
        std::uint32_t targetRaceFormId,
        Foundation::Sex targetSex,
        Foundation::TopologyPool targetTopology,
        std::uint32_t donorRaceFormId,
        Foundation::Sex donorSex,
        Foundation::TopologyPool donorTopology) const {
        if (targetRaceFormId == 0u || donorRaceFormId == 0u) {
            return true;
        }
        const std::string targetKey = MakeRaceSexTopoCacheKey(targetRaceFormId, targetSex, targetTopology);
        const std::string key = MakeDonorBaselineCacheKey(targetKey, donorRaceFormId, donorSex, donorTopology);
        std::lock_guard lock(mutex_);
        return donorBaselineCache_.contains(key);
    }

    bool TriProjectorCache::IsNpcNifSceneCached(std::uint32_t rootNpcFormId) const {
        if (rootNpcFormId == 0u) {
            return true;
        }
        std::lock_guard lock(mutex_);
        return npcNifSceneCache_.contains(rootNpcFormId);
    }

    TriProjectorCache::EyeNifMetadata TriProjectorCache::GetOrParseEyeNifMetadata(
        std::string_view modelPath) {
        if (modelPath.empty()) {
            return {};
        }
        const std::string nifPath = BuildMeshVfsPath(modelPath);
        if (nifPath.empty()) {
            return {};
        }
        const std::string key = ToAsciiLower(nifPath);
        {
            std::lock_guard lock(mutex_);
            if (const auto it = eyeNifMetadataCache_.find(key); it != eyeNifMetadataCache_.end()) {
                return it->second;
            }
        }

        EyeNifMetadata meta{};
        std::vector<std::uint8_t> nifBytes;
        if (ReadVfsFileBytes(nifPath, nifBytes)) {
            Core::ExtractedHeadScene eyeScene{};
            if (Core::ParseHeadSceneNif(nifBytes, eyeScene)) {
                meta.fallbackDiffusePath = eyeScene.eyeDiffuseTexturePath;
                std::vector<Core::MeshView> fitViews;
                auto processEyeMesh = [&](const Core::ExtractedMeshBlock& em) {
                    if (em.hasActiveEmissiveGlow) {
                        meta.hasEmissive = true;
                    }
                    if (em.vertexCount >= 16u && em.vertexCount <= 4096u) {
                        fitViews.push_back(Core::MeshView{ em.vertices, em.triangles });
                    }
                    if (meta.corneaUv[0] < 0.0f && !em.vertices.empty() && !em.uvs.empty()) {
                        meta.corneaUv = Core::LocateEyeTextureCenter(
                            em.vertices, em.uvs, em.triangles);
                        if (meta.corneaUv[0] >= 0.0f && meta.vertices.empty()) {
                            meta.vertices = em.vertices;
                            meta.uvs = em.uvs;
                            meta.triangles = em.triangles;
                        }
                    }
                };
                if (!eyeScene.eyeMeshIndices.empty()) {
                    for (const std::size_t idx : eyeScene.eyeMeshIndices) {
                        if (idx < eyeScene.allMeshes.size()) {
                            processEyeMesh(eyeScene.allMeshes[idx]);
                        }
                    }
                } else {
                    for (const auto& em : eyeScene.allMeshes) {
                        processEyeMesh(em);
                    }
                }
                if (!fitViews.empty()) {
                    meta.restRightEyeCenter = Core::MeasureEyePairRestCenter(fitViews);
                }
            }
        }

        std::lock_guard lock(mutex_);
        auto [it, _] = eyeNifMetadataCache_.try_emplace(key, std::move(meta));
        return it->second;
    }

    Foundation::TopologyPool TriProjectorCache::SelectDonorTopologyForVertexCount(
        RE::TESRace* donorRace,
        Foundation::Sex donorSex,
        std::uint32_t sourceVertexCount) {
        const auto& poolIndexer = HeadPartPoolIndexer::GetSingleton();
        const auto prefTopo = poolIndexer.SelectPreferredTopology(donorRace, donorSex);
        if (donorRace && sourceVertexCount > 0u) {
            const Foundation::TopologyPool altTopo =
                (prefTopo == Foundation::TopologyPool::HighPolyHead)
                    ? Foundation::TopologyPool::Vanilla
                    : Foundation::TopologyPool::HighPolyHead;
            // Check preferred topology first and inspect only chargen .tri vertex count
            // instead of building an entire unused OpaqueRaceRig for a mismatched topology.
            for (const auto candTopo : { prefTopo, altTopo }) {
                const auto* pool = poolIndexer.GetPool(donorRace, donorSex, candTopo);
                if (!pool || !pool->primaryFace) {
                    continue;
                }
                const char* rawChargen =
                    pool->primaryFace->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
                const std::string chargenPath = BuildMeshVfsPath(rawChargen ? rawChargen : "");
                if (chargenPath.empty()) {
                    continue;
                }
                const auto* chargenTri = GetOrLoadTri(chargenPath);
                if (chargenTri && Core::GetTriAssetVertexCount(chargenTri) == sourceVertexCount) {
                    return candTopo;
                }
            }
        }
        return prefTopo;
    }

    const Core::OpaqueTriAsset* TriProjectorCache::GetOrLoadTri(std::string_view vfsPath) {
        if (vfsPath.empty()) {
            return nullptr;
        }
        const std::string key = ToAsciiLower(vfsPath);
        {
            std::lock_guard lock(mutex_);
            if (const auto it = triCache_.find(key); it != triCache_.end()) {
                return it->second.get();
            }
        }

        std::vector<std::uint8_t> bytes;
        Core::TriAssetPtr parsed{};
        if (ReadVfsFileBytes(vfsPath, bytes)) {
            parsed = Core::LoadTriAsset(bytes);
            if (!parsed) {
                MORWHA_LOG_WARN("TriProjectorCache: Failed to parse '{}' as FRTRI003", vfsPath);
            }
        }

        std::lock_guard lock(mutex_);
        auto [it, _] = triCache_.try_emplace(key, std::move(parsed));
        return it->second.get();
    }

    const Core::OpaqueRaceRig* TriProjectorCache::GetOrBuildBasisFromDesc(
        const RaceBasisWarmDesc& desc,
        const Core::OpaqueTriAsset*& outChargenTri,
        const Core::OpaqueTriAsset*& outEyeChargenTri) {
        outChargenTri = nullptr;
        outEyeChargenTri = nullptr;
        if (!desc.IsValid()) {
            return nullptr;
        }

        const auto tBasisStart = std::chrono::steady_clock::now();
        const auto* chargenTri = GetOrLoadTri(desc.chargenPath);
        const std::uint32_t chargenVerts = Core::GetTriAssetVertexCount(chargenTri);
        if (!chargenTri || chargenVerts == 0u) {
            return nullptr;
        }
        outChargenTri = chargenTri;

        std::string eyeChargenPath;
        std::string eyeRacePath;
        std::string eyeDefaultPath;
        std::string eyeModelPath;
        const Core::OpaqueTriAsset* eyeChargenTri = nullptr;
        for (const auto& eyeCand : desc.eyeCandidates) {
            const auto* loadedEye = GetOrLoadTri(eyeCand.chargenPath);
            if (loadedEye && Core::GetTriAssetVertexCount(loadedEye) > 0u) {
                eyeChargenPath = eyeCand.chargenPath;
                eyeRacePath = eyeCand.racePath;
                eyeDefaultPath = eyeCand.defaultPath;
                eyeModelPath = eyeCand.modelPath;
                eyeChargenTri = loadedEye;
                break;
            }
        }
        outEyeChargenTri = eyeChargenTri;

        std::string mouthChargenPath;
        std::string mouthRacePath;
        std::string mouthDefaultPath;
        const Core::OpaqueTriAsset* mouthChargenTri = nullptr;
        for (const auto& mouthCand : desc.mouthCandidates) {
            const auto* loadedMouth = GetOrLoadTri(mouthCand.chargenPath);
            if (loadedMouth &&
                Core::GetTriAssetVertexCount(loadedMouth) > 0u &&
                !Core::GetTriAssetTriangles(loadedMouth).empty()) {
                mouthChargenPath = mouthCand.chargenPath;
                mouthRacePath = mouthCand.racePath;
                mouthDefaultPath = mouthCand.defaultPath;
                mouthChargenTri = loadedMouth;
                break;
            }
        }

        const auto* raceTri = desc.racePath.empty() ? nullptr : GetOrLoadTri(desc.racePath);
        const std::string matchedRaceKey = Core::MatchTriRaceMorphName(
            raceTri, chargenVerts, desc.primaryEdid, desc.fallbackEdid);

        const std::string basisKey = std::format(
            "{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}",
            ToAsciiLower(desc.headModelPath),
            ToAsciiLower(desc.chargenPath),
            ToAsciiLower(desc.racePath),
            matchedRaceKey,
            ToAsciiLower(eyeChargenPath),
            ToAsciiLower(eyeRacePath),
            ToAsciiLower(eyeDefaultPath),
            ToAsciiLower(desc.defaultPath),
            ToAsciiLower(eyeModelPath),
            ToAsciiLower(mouthChargenPath),
            ToAsciiLower(mouthRacePath),
            ToAsciiLower(mouthDefaultPath));
        {
            std::lock_guard lock(mutex_);
            if (const auto it = basisCache_.find(basisKey); it != basisCache_.end()) {
                return it->second.get();
            }
        }

        const auto* exprTri = desc.defaultPath.empty() ? nullptr : GetOrLoadTri(desc.defaultPath);
        const auto* eyeRaceTri = eyeRacePath.empty() ? nullptr : GetOrLoadTri(eyeRacePath);
        const auto* eyeExprTri =
            (eyeChargenTri && !eyeDefaultPath.empty()) ? GetOrLoadTri(eyeDefaultPath) : nullptr;
        const auto* mouthRaceTri = mouthRacePath.empty() ? nullptr : GetOrLoadTri(mouthRacePath);
        const auto* mouthExprTri =
            (mouthChargenTri && !mouthDefaultPath.empty()) ? GetOrLoadTri(mouthDefaultPath) : nullptr;

        EyeNifMetadata eyeMeta{};
        if (!eyeModelPath.empty()) {
            eyeMeta = GetOrParseEyeNifMetadata(eyeModelPath);
        }

        std::vector<float> headNifVertices;
        if (!desc.headModelPath.empty()) {
            std::vector<std::uint8_t> headNifBytes;
            if (ReadVfsFileBytes(desc.headModelPath, headNifBytes)) {
                Core::ExtractedHeadScene headScene{};
                if (Core::ParseHeadSceneNif(headNifBytes, headScene, desc.facePartEdid, chargenVerts)) {
                    if (const auto* headMesh = headScene.HeadMesh();
                        headMesh &&
                        headMesh->vertexCount == chargenVerts &&
                        headMesh->vertices.size() == static_cast<std::size_t>(chargenVerts) * 3u) {
                        headNifVertices = headMesh->vertices;
                    }
                }
            }
        }

        const auto tBeforeCreateRig = std::chrono::steady_clock::now();
        auto builtRig = Core::CreateRaceRigFromTriAssets(
            chargenTri,
            raceTri,
            exprTri,
            eyeChargenTri,
            eyeRaceTri,
            eyeExprTri,
            eyeMeta.vertices,
            eyeMeta.uvs,
            eyeMeta.triangles,
            mouthChargenTri,
            mouthRaceTri,
            mouthExprTri,
            desc.primaryEdid,
            desc.fallbackEdid,
            headNifVertices);
        const auto tAfterCreateRig = std::chrono::steady_clock::now();
        if (!builtRig) {
            MORWHA_LOG_WARN(
                "TriProjectorCache: CreateRaceRigFromTriAssets failed for race {:08X} ('{}', sex={}, chargen='{}', verts={})",
                desc.raceFormId,
                desc.primaryEdid,
                static_cast<unsigned>(desc.sex),
                desc.chargenPath,
                chargenVerts);
        } else {
            const double vfsTriNifMs =
                std::chrono::duration<double, std::milli>(tBeforeCreateRig - tBasisStart).count();
            const double createRigMs =
                std::chrono::duration<double, std::milli>(tAfterCreateRig - tBeforeCreateRig).count();
            MORWHA_LOG_DEBUG(
                "SpawnTiming[TriBasisBuild]: race={:08X} ('{}') sex={} verts={} total={:.1f}ms (vfsTriNif={:.1f}, createRaceRig={:.1f})",
                desc.raceFormId,
                desc.primaryEdid,
                static_cast<unsigned>(desc.sex),
                chargenVerts,
                vfsTriNifMs + createRigMs,
                vfsTriNifMs,
                createRigMs);
        }

        std::lock_guard lock(mutex_);
        auto [it, _] = basisCache_.try_emplace(basisKey, std::move(builtRig));
        return it->second.get();
    }

    Core::Float3 TriProjectorCache::GetCanonicalRestEyeCenterFromPaths(
        std::uint32_t raceFormId,
        Foundation::Sex sex,
        const std::vector<std::string>& eyeModelPaths) {
        if (raceFormId == 0u) {
            return Core::Float3{ 2.42f, 7.35f, 2.76f };
        }
        const std::string key = MakeRaceSexCacheKey(raceFormId, sex);
        {
            std::lock_guard lock(mutex_);
            if (const auto it = restEyeCenterCache_.find(key); it != restEyeCenterCache_.end()) {
                return it->second;
            }
        }

        Core::Float3 resolved{ 2.42f, 7.35f, 2.76f };
        for (const auto& modelPath : eyeModelPaths) {
            if (modelPath.empty()) {
                continue;
            }
            const EyeNifMetadata meta = GetOrParseEyeNifMetadata(modelPath);
            if (meta.restRightEyeCenter.has_value()) {
                resolved = *meta.restRightEyeCenter;
                break;
            }
        }

        std::lock_guard lock(mutex_);
        auto [it, _] = restEyeCenterCache_.try_emplace(key, resolved);
        return it->second;
    }

    const TriProjectorCache::CanonicalTriAsset* TriProjectorCache::GetOrBuildCanonicalTriAssetFromDesc(
        const RaceBasisWarmDesc& desc) {
        if (!desc.IsValid()) {
            return nullptr;
        }
        const std::string key = MakeRaceSexTopoCacheKey(desc.raceFormId, desc.sex, desc.topology);
        {
            std::lock_guard lock(mutex_);
            if (const auto it = canonicalAssetCache_.find(key); it != canonicalAssetCache_.end()) {
                return it->second.get();
            }
        }

        const Core::OpaqueTriAsset* chargenTri = nullptr;
        const Core::OpaqueTriAsset* eyeChargenTri = nullptr;
        const auto* rig = GetOrBuildBasisFromDesc(desc, chargenTri, eyeChargenTri);
        if (!chargenTri || !rig || Core::GetRaceRigVertexCount(rig) == 0u) {
            std::lock_guard lock(mutex_);
            auto [it, _] = canonicalAssetCache_.try_emplace(key, nullptr);
            return it->second.get();
        }

        auto asset = std::make_unique<CanonicalTriAsset>();
        asset->chargenTri = chargenTri;
        asset->eyeChargenTri = eyeChargenTri;
        asset->rig = rig;
        asset->restRightEyeCenter =
            GetCanonicalRestEyeCenterFromPaths(desc.raceFormId, desc.sex, desc.restEyeModelPaths);

        std::lock_guard lock(mutex_);
        auto [it, _] = canonicalAssetCache_.try_emplace(key, std::move(asset));
        return it->second.get();
    }

    const TriProjectorCache::CanonicalTriAsset* TriProjectorCache::GetOrBuildCanonicalTriAsset(
        RE::TESRace* race,
        Foundation::Sex sex,
        Foundation::TopologyPool topology) {
        if (!race) {
            return nullptr;
        }
        const std::string key = MakeRaceSexTopoCacheKey(race->GetFormID(), sex, topology);
        {
            std::lock_guard lock(mutex_);
            if (const auto it = canonicalAssetCache_.find(key); it != canonicalAssetCache_.end()) {
                return it->second.get();
            }
        }

        const auto desc = SnapshotRaceBasisWarmDesc(race, sex, topology, /*includeAnchorPool=*/false);
        if (!desc.IsValid()) {
            std::lock_guard lock(mutex_);
            auto [it, _] = canonicalAssetCache_.try_emplace(key, nullptr);
            return it->second.get();
        }
        return GetOrBuildCanonicalTriAssetFromDesc(desc);
    }

    const TriProjectorCache::TargetSynthesisContext* TriProjectorCache::GetOrBuildTargetContextFromDesc(
        const RaceBasisWarmDesc& desc) {
        if (!desc.IsValid()) {
            return nullptr;
        }
        const std::string key = MakeRaceSexTopoCacheKey(desc.raceFormId, desc.sex, desc.topology);
        {
            std::lock_guard lock(mutex_);
            if (const auto it = targetContextCache_.find(key); it != targetContextCache_.end()) {
                return it->second.get();
            }
        }

        const auto tTargetStart = std::chrono::steady_clock::now();
        const CanonicalTriAsset* canon = GetOrBuildCanonicalTriAssetFromDesc(desc);
        const auto tAfterCanon = std::chrono::steady_clock::now();
        if (!canon || !canon->rig || !canon->chargenTri) {
            MORWHA_LOG_WARN(
                "TriProjectorCache: Failed to build canonical TRI asset for target key={} ('{}')",
                key,
                desc.primaryEdid);
            std::lock_guard lock(mutex_);
            auto [it, _] = targetContextCache_.try_emplace(key, nullptr);
            return it->second.get();
        }

        const auto juvenileKind = Core::GetRaceRigJuvenileKind(canon->rig);
        const bool useChildNativePool =
            (desc.childNativeAnchorPool.size() >= 3u) &&
            ((juvenileKind == Core::JuvenileHeadRigKind::VanillaMorphable) ||
             Core::HasStrongChildNativeProportionOffset(desc.childNativeAnchorPool));
        const auto& effectiveAnchorPool =
            useChildNativePool ? desc.childNativeAnchorPool : desc.anchorPool;
        auto targetRig = Core::CreateTargetRig(
            canon->rig, canon->restRightEyeCenter, effectiveAnchorPool, useChildNativePool);
        const auto tAfterTargetRig = std::chrono::steady_clock::now();
        if (!targetRig) {
            MORWHA_LOG_WARN(
                "TriProjectorCache: CreateTargetRig failed for target key={} ('{}', verts={})",
                key,
                desc.primaryEdid,
                Core::GetRaceRigVertexCount(canon->rig));
            std::lock_guard lock(mutex_);
            auto [it, _] = targetContextCache_.try_emplace(key, nullptr);
            return it->second.get();
        }

        auto ctx = std::make_unique<TargetSynthesisContext>();
        ctx->canonical = *canon;
        ctx->targetRig = std::move(targetRig);
        ctx->valid = true;

        const double canonMs =
            std::chrono::duration<double, std::milli>(tAfterCanon - tTargetStart).count();
        const double targetRigMs =
            std::chrono::duration<double, std::milli>(tAfterTargetRig - tAfterCanon).count();
        MORWHA_LOG_DEBUG(
            "TriProjectorCache: Built TargetSynthesisContext key={} verts={} juvKind={} childNativePool={}({}) total={:.1f}ms (canonical={:.1f}, createTargetRig={:.1f})",
            key,
            Core::GetRaceRigVertexCount(canon->rig),
            static_cast<unsigned>(juvenileKind),
            useChildNativePool,
            effectiveAnchorPool.size(),
            canonMs + targetRigMs,
            canonMs,
            targetRigMs);

        std::lock_guard lock(mutex_);
        auto [it, _] = targetContextCache_.try_emplace(key, std::move(ctx));
        return it->second.get();
    }

    const TriProjectorCache::TargetSynthesisContext* TriProjectorCache::GetOrBuildTargetContext(
        RE::TESRace* targetRace,
        Foundation::Sex targetSex,
        Foundation::TopologyPool targetTopology) {
        if (!targetRace) {
            return nullptr;
        }
        const std::string key =
            MakeRaceSexTopoCacheKey(targetRace->GetFormID(), targetSex, targetTopology);
        {
            std::lock_guard lock(mutex_);
            if (const auto it = targetContextCache_.find(key); it != targetContextCache_.end()) {
                return it->second.get();
            }
        }

        const auto desc = SnapshotRaceBasisWarmDesc(
            targetRace, targetSex, targetTopology, /*includeAnchorPool=*/true);
        if (!desc.IsValid()) {
            std::lock_guard lock(mutex_);
            auto [it, _] = targetContextCache_.try_emplace(key, nullptr);
            return it->second.get();
        }
        return GetOrBuildTargetContextFromDesc(desc);
    }

    const Core::OpaqueDonorRig* TriProjectorCache::GetOrBuildDonorBaselineFromDescs(
        const TargetSynthesisContext& targetCtx,
        std::string_view targetKey,
        const RaceBasisWarmDesc& donorDesc) {
        if (!donorDesc.IsValid() || !targetCtx.targetRig) {
            return nullptr;
        }
        const std::string key = MakeDonorBaselineCacheKey(
            targetKey, donorDesc.raceFormId, donorDesc.sex, donorDesc.topology);
        {
            std::lock_guard lock(mutex_);
            if (const auto it = donorBaselineCache_.find(key); it != donorBaselineCache_.end()) {
                return it->second.get();
            }
        }

        const auto tDonorBaseStart = std::chrono::steady_clock::now();
        const CanonicalTriAsset* donorCanon = GetOrBuildCanonicalTriAssetFromDesc(donorDesc);
        const auto tAfterDonorCanon = std::chrono::steady_clock::now();
        if (!donorCanon || !donorCanon->rig || !donorCanon->chargenTri) {
            std::lock_guard lock(mutex_);
            auto [it, _] = donorBaselineCache_.try_emplace(key, nullptr);
            return it->second.get();
        }

        auto donorRig = Core::CreateDonorRig(
            targetCtx.targetRig.get(), donorCanon->rig, donorCanon->restRightEyeCenter);
        const auto tAfterDonorRig = std::chrono::steady_clock::now();
        if (!donorRig) {
            std::lock_guard lock(mutex_);
            auto [it, _] = donorBaselineCache_.try_emplace(key, nullptr);
            return it->second.get();
        }

        const double donorCanonMs =
            std::chrono::duration<double, std::milli>(tAfterDonorCanon - tDonorBaseStart).count();
        const double createDonorRigMs =
            std::chrono::duration<double, std::milli>(tAfterDonorRig - tAfterDonorCanon).count();
        MORWHA_LOG_DEBUG(
            "SpawnTiming[DonorBaselineBuild]: key='{}' total={:.1f}ms (donorCanon={:.1f}, createDonorRig={:.1f})",
            key,
            donorCanonMs + createDonorRigMs,
            donorCanonMs,
            createDonorRigMs);

        std::lock_guard lock(mutex_);
        auto [it, _] = donorBaselineCache_.try_emplace(key, std::move(donorRig));
        return it->second.get();
    }

    const Core::OpaqueDonorRig* TriProjectorCache::GetOrBuildDonorBaseline(
        const TargetSynthesisContext& targetCtx,
        std::string_view targetKey,
        RE::TESRace* donorRace,
        Foundation::Sex donorSex,
        Foundation::TopologyPool donorTopology) {
        if (!donorRace || !targetCtx.targetRig) {
            return nullptr;
        }
        const std::string key = MakeDonorBaselineCacheKey(
            targetKey, donorRace->GetFormID(), donorSex, donorTopology);
        {
            std::lock_guard lock(mutex_);
            if (const auto it = donorBaselineCache_.find(key); it != donorBaselineCache_.end()) {
                return it->second.get();
            }
        }

        const auto donorDesc = SnapshotRaceBasisWarmDesc(
            donorRace, donorSex, donorTopology, /*includeAnchorPool=*/false);
        if (!donorDesc.IsValid()) {
            std::lock_guard lock(mutex_);
            auto [it, _] = donorBaselineCache_.try_emplace(key, nullptr);
            return it->second.get();
        }
        return GetOrBuildDonorBaselineFromDescs(targetCtx, targetKey, donorDesc);
    }

    Core::EyeSample TriProjectorCache::DecodeIrisTexture(
        std::string_view rawTexturePath,
        std::array<float, 2> uvCenter) {
        const std::string vfsPath = BuildTextureVfsPath(rawTexturePath);
        if (vfsPath.empty()) {
            return {};
        }

        const std::string cacheKey = std::format(
            "{}|{:.2f},{:.2f}", ToAsciiLower(vfsPath), uvCenter[0], uvCenter[1]);
        std::optional<State::EyeIrisCacheEntry> diskHint;
        {
            std::lock_guard lock(mutex_);
            if (const auto it = irisTextureCache_.find(cacheKey); it != irisTextureCache_.end()) {
                return it->second;
            }
            if (const auto dIt = irisDiskCache_.find(cacheKey); dIt != irisDiskCache_.end()) {
                diskHint = dIt->second;
            }
        }

        std::array<std::uint8_t, 148u> hdrBuf{};
        std::size_t hdrBytesRead = 0u;
        std::size_t totalFileBytes = 0u;
        Core::DdsSlicePlan plan32{};
        Core::DdsSlicePlan plan64{};
        bool plan32Ok = false;
        bool plan64Ok = false;
        bool requested64InSingleStream = false;
        bool diskSizeMatches = false;
        std::vector<std::vector<std::uint8_t>> slices;

        const bool opened = ReadVfsHeaderAndSlices(
            vfsPath,
            hdrBuf,
            hdrBytesRead,
            totalFileBytes,
            [&](std::span<const std::uint8_t> hdr, std::size_t totalBytes) {
                std::vector<VfsSliceRequest> reqs;
                if (!Core::PlanDdsSlice(hdr, totalBytes, plan32, 32u)) {
                    return reqs;
                }
                plan32Ok = true;
                plan64Ok = Core::PlanDdsSlice(hdr, totalBytes, plan64, 64u);
                diskSizeMatches =
                    diskHint.has_value() && diskHint->totalFileBytes == totalBytes;
                reqs.push_back(VfsSliceRequest{
                    .byteOffset = plan32.fileByteOffset,
                    .byteCount = plan32.sliceByteSize
                });
                if (!diskSizeMatches && plan64Ok) {
                    requested64InSingleStream = true;
                    reqs.push_back(VfsSliceRequest{
                        .byteOffset = plan64.fileByteOffset,
                        .byteCount = plan64.sliceByteSize
                    });
                }
                return reqs;
            },
            slices);

        if (!opened || !plan32Ok || slices.empty() || slices[0].empty()) {
            if (opened && !plan32Ok) {
                MORWHA_LOG_DEBUG("TriProjectorCache: Skip DDS '{}'", vfsPath);
            }
            std::lock_guard lock(mutex_);
            auto [it, _] = irisTextureCache_.try_emplace(cacheKey, Core::EyeSample{});
            return it->second;
        }

        const std::span<const std::uint8_t> hdrSpan(hdrBuf.data(), hdrBytesRead);
        const std::uint64_t fingerprint = State::ComputeEyeIrisFingerprint(
            hdrSpan, static_cast<std::uint64_t>(totalFileBytes), slices[0]);

        if (diskSizeMatches && diskHint->fingerprintHash64 == fingerprint) {
            Core::EyeSample restored{};
            std::memcpy(&restored, diskHint->sampleBytes.data(), sizeof(Core::EyeSample));
            std::lock_guard lock(mutex_);
            auto [it, _] = irisTextureCache_.try_emplace(cacheKey, restored);
            return it->second;
        }

        std::array<std::uint8_t, 32u * 32u * 4u> decoded32{};
        if (!Core::DecodeDdsSlice32x32(plan32, slices[0], decoded32)) {
            MORWHA_LOG_DEBUG("TriProjectorCache: DDS decode failed '{}'", vfsPath);
            std::lock_guard lock(mutex_);
            auto [it, _] = irisTextureCache_.try_emplace(cacheKey, Core::EyeSample{});
            return it->second;
        }

        std::array<std::uint8_t, 64u * 64u * 4u> decoded64{};
        bool hasDecoded64 = false;
        if (plan64Ok) {
            if (requested64InSingleStream && slices.size() >= 2u && !slices[1].empty()) {
                hasDecoded64 = Core::DecodeDdsSlice64x64(plan64, slices[1], decoded64);
            } else if (!requested64InSingleStream) {
                // Rare same-size retexture fallback: header+size matched disk cache, but mip32 hash changed.
                std::vector<std::uint8_t> mipSlice64;
                if (ReadVfsFileSlice(vfsPath, plan64.fileByteOffset, plan64.sliceByteSize, mipSlice64)) {
                    hasDecoded64 = Core::DecodeDdsSlice64x64(plan64, mipSlice64, decoded64);
                }
            }
        }

        const auto sig = Core::AnalyzeEyeMipmaps(
            decoded32, hasDecoded64 ? &decoded64 : nullptr, uvCenter);

        State::EyeIrisCacheEntry newDiskEntry{};
        newDiskEntry.totalFileBytes = static_cast<std::uint64_t>(totalFileBytes);
        newDiskEntry.fingerprintHash64 = fingerprint;
        std::memcpy(newDiskEntry.sampleBytes.data(), &sig, sizeof(Core::EyeSample));

        std::lock_guard lock(mutex_);
        auto [it, _] = irisTextureCache_.try_emplace(cacheKey, sig);
        irisDiskCache_.insert_or_assign(cacheKey, newDiskEntry);
        irisDiskCacheDirty_ = true;
        return it->second;
    }

    Core::EyeSample TriProjectorCache::WarmEyePartDesc(const EyePartWarmDesc& desc) {
        if (desc.partFormId != 0u) {
            std::lock_guard lock(mutex_);
            if (const auto it = headPartIrisCache_.find(desc.partFormId);
                it != headPartIrisCache_.end()) {
                return it->second;
            }
        }

        std::string texPath = desc.diffuseTexPath;
        const EyeNifMetadata meta = GetOrParseEyeNifMetadata(desc.modelVfsPath);
        if (texPath.empty()) {
            texPath = meta.fallbackDiffusePath;
        }

        Core::EyeSample sig{};
        if (!texPath.empty()) {
            sig = DecodeIrisTexture(texPath, meta.corneaUv);
        }
        if (meta.hasEmissive) {
            Core::SetEyeSampleEmissive(sig, true);
        }

        if (desc.partFormId != 0u) {
            std::lock_guard lock(mutex_);
            auto [it, _] = headPartIrisCache_.try_emplace(desc.partFormId, sig);
            return it->second;
        }
        return sig;
    }

    void TriProjectorCache::WarmCanonicalTriAssetDesc(const RaceBasisWarmDesc& desc) {
        if (desc.IsValid()) {
            (void)GetOrBuildCanonicalTriAssetFromDesc(desc);
        }
    }

    void TriProjectorCache::WarmTargetContextDesc(const RaceBasisWarmDesc& desc) {
        if (desc.IsValid()) {
            (void)GetOrBuildTargetContextFromDesc(desc);
        }
    }

    Core::ExtractedHeadScene TriProjectorCache::WarmDonorNifDesc(const DonorNifWarmDesc& desc) {
        if (desc.rootNpcFormId == 0u) {
            return {};
        }
        {
            std::lock_guard lock(mutex_);
            if (const auto it = npcNifSceneCache_.find(desc.rootNpcFormId);
                it != npcNifSceneCache_.end()) {
                return it->second;
            }
        }

        Core::ExtractedHeadScene parsed{};
        std::vector<std::uint8_t> nifBytes;
        if (!desc.faceGeomPath.empty() && ReadVfsFileBytes(desc.faceGeomPath, nifBytes)) {
            if (!Core::ParseHeadSceneNif(nifBytes, parsed, desc.prefFacePartEdid, 0u)) {
                MORWHA_LOG_WARN(
                    "TriProjectorCache: Failed FaceGeom parse '{}' for {:08X}",
                    desc.faceGeomPath,
                    desc.rootNpcFormId);
                parsed = {};
            }
        }

        std::lock_guard lock(mutex_);
        auto [it, _] = npcNifSceneCache_.try_emplace(desc.rootNpcFormId, std::move(parsed));
        return it->second;
    }

    void TriProjectorCache::WarmDonorWithTargetDesc(
        const DonorNifWarmDesc* optionalNifDesc,
        const EyePartWarmDesc* optionalEyePartDesc,
        const RaceBasisWarmDesc* optionalTargetDesc,
        const RaceBasisWarmDesc* optionalDonorPrefDesc,
        const RaceBasisWarmDesc* optionalDonorAltDesc,
        std::uint32_t knownHeadVertexCount) {
        std::uint32_t headVerts = knownHeadVertexCount;
        std::string sceneEyeTex;
        std::array<float, 2> uvCenter{ -1.0f, -1.0f };

        if (optionalNifDesc && optionalNifDesc->rootNpcFormId != 0u) {
            const auto scene = WarmDonorNifDesc(*optionalNifDesc);
            if (const auto* headPtr = scene.HeadMesh();
                headPtr != nullptr && headPtr->vertexCount >= 100u) {
                headVerts = headPtr->vertexCount;
            }
            sceneEyeTex = scene.eyeDiffuseTexturePath;
            for (const std::size_t idx : scene.eyeMeshIndices) {
                if (idx < scene.allMeshes.size()) {
                    const auto& em = scene.allMeshes[idx];
                    if (uvCenter[0] < 0.0f && !em.vertices.empty() && !em.uvs.empty()) {
                        uvCenter = Core::LocateEyeTextureCenter(em.vertices, em.uvs, em.triangles);
                    }
                }
            }
        }

        if (optionalEyePartDesc && optionalEyePartDesc->partFormId != 0u) {
            const auto eyeMeta = GetOrParseEyeNifMetadata(optionalEyePartDesc->modelVfsPath);
            if (uvCenter[0] < 0.0f && eyeMeta.corneaUv[0] >= 0.0f) {
                uvCenter = eyeMeta.corneaUv;
            }
            (void)WarmEyePartDesc(*optionalEyePartDesc);
        }

        if (!sceneEyeTex.empty()) {
            (void)DecodeIrisTexture(sceneEyeTex, uvCenter);
        }

        const RaceBasisWarmDesc* chosenDonorDesc = optionalDonorPrefDesc;
        if (headVerts > 0u && optionalDonorPrefDesc && optionalDonorPrefDesc->IsValid()) {
            const auto* prefTri = GetOrLoadTri(optionalDonorPrefDesc->chargenPath);
            if (!prefTri || Core::GetTriAssetVertexCount(prefTri) != headVerts) {
                if (optionalDonorAltDesc && optionalDonorAltDesc->IsValid()) {
                    const auto* altTri = GetOrLoadTri(optionalDonorAltDesc->chargenPath);
                    if (altTri && Core::GetTriAssetVertexCount(altTri) == headVerts) {
                        chosenDonorDesc = optionalDonorAltDesc;
                    }
                }
            }
        }

        if (chosenDonorDesc && chosenDonorDesc->IsValid()) {
            if (optionalTargetDesc && optionalTargetDesc->IsValid()) {
                const auto* targetCtx = GetOrBuildTargetContextFromDesc(*optionalTargetDesc);
                if (targetCtx && targetCtx->valid && targetCtx->targetRig) {
                    const std::string targetKey = MakeRaceSexTopoCacheKey(
                        optionalTargetDesc->raceFormId,
                        optionalTargetDesc->sex,
                        optionalTargetDesc->topology);
                    (void)GetOrBuildDonorBaselineFromDescs(*targetCtx, targetKey, *chosenDonorDesc);
                }
            } else {
                (void)GetOrBuildCanonicalTriAssetFromDesc(*chosenDonorDesc);
            }
        }
    }

    Core::EyeSample TriProjectorCache::GetOrDecodeIrisTexture(
        std::string_view rawTexturePath,
        std::array<float, 2> uvCenter) {
        if (rawTexturePath.empty()) {
            return {};
        }
        return DecodeIrisTexture(rawTexturePath, uvCenter);
    }

    Core::EyeSample TriProjectorCache::GetOrDecodeEyeHeadPartIris(
        const RE::BGSHeadPart* eyePart) {
        if (!eyePart) {
            return {};
        }
        const RE::FormID partId = eyePart->GetFormID();
        {
            std::lock_guard lock(mutex_);
            if (const auto it = headPartIrisCache_.find(partId); it != headPartIrisCache_.end()) {
                return it->second;
            }
        }
        return WarmEyePartDesc(SnapshotEyePartWarmDesc(eyePart));
    }

    DonorGeometryBundle TriProjectorCache::ExtractDonorGeometryAndIris(
        RE::Actor* optionalActor,
        RE::TESNPC* rootFaceNpc,
        RE::TESRace* originalRace,
        Foundation::Sex sex,
        bool isPlayer,
        const Foundation::FaceMorphVector& tier1Morphs,
        bool tier1HasNonZero,
        RE::BGSHeadPart* eyePart) {
        DonorGeometryBundle out{};
        out.donorSex = sex;
        const auto tExtractStart = std::chrono::steady_clock::now();

        RE::TESRace* unwrappedRace = UnwrapToPlayableSynthesisRace(originalRace, sex);
        if (!unwrappedRace && rootFaceNpc) {
            unwrappedRace = UnwrapToPlayableSynthesisRace(rootFaceNpc->GetRace(), sex);
        }
        out.unwrappedDonorRace = unwrappedRace;

        const RE::FormID rootFormId = rootFaceNpc ? rootFaceNpc->GetFormID() : 0u;
        const std::string_view npcName =
            (rootFaceNpc && rootFaceNpc->GetName()) ? rootFaceNpc->GetName() : "";

        // Priority 1 (Player, or non-VFS loaded fallback): Live RaceMenu/UBE/COtR FaceGen SceneGraph.
        bool extractedFromLiveScene = false;
        if (isPlayer && optionalActor && optionalActor->Is3DLoaded()) {
            auto live = ExtractLiveActorFaceScene(optionalActor);
            if (live.valid && live.scene.HeadMesh() != nullptr) {
                out.has3dGeometry = true;
                out.sourceTier = DonorExtractionTier::Tier2NifProjected;
                out.sourceVertexCount = live.scene.HeadMesh()->vertexCount;
                out.nifHairShaderColor = live.scene.hairShaderColor;
                out.faceScene = std::move(live.scene);
                extractedFromLiveScene = true;
            }
        }

        // Priority 2 (Static / Overhaul NPCs): VFS FaceGeom .nif (immune to idle blinks & dialogue smiles).
        if (!out.has3dGeometry && !isPlayer && rootFaceNpc && !IsDynamicDpfNpc(rootFaceNpc)) {
            out.faceScene = WarmDonorNifDesc(SnapshotDonorNifWarmDesc(rootFaceNpc));
            if (const auto* headPtr = out.faceScene.HeadMesh();
                headPtr != nullptr && headPtr->vertexCount >= 100u) {
                out.has3dGeometry = true;
                out.sourceTier = DonorExtractionTier::Tier2NifProjected;
                out.sourceVertexCount = headPtr->vertexCount;
                out.nifHairShaderColor = out.faceScene.hairShaderColor;
            }
        }

        // Priority 3: Loaded non-player actor lacking a VFS FaceGeom .nif (e.g. DPF spawn or live mod NPC).
        if (!out.has3dGeometry && !isPlayer && optionalActor && optionalActor->Is3DLoaded()) {
            auto live = ExtractLiveActorFaceScene(optionalActor);
            if (live.valid && live.scene.HeadMesh() != nullptr) {
                out.has3dGeometry = true;
                out.sourceTier = DonorExtractionTier::Tier2NifProjected;
                out.sourceVertexCount = live.scene.HeadMesh()->vertexCount;
                out.nifHairShaderColor = live.scene.hairShaderColor;
                out.faceScene = std::move(live.scene);
                extractedFromLiveScene = true;
            }
        }

        // Priority 4 (Unloaded Tier-1 FaceData synthesis -> 3D vertices + shifted eyeballs).
        if (!out.has3dGeometry && unwrappedRace != nullptr && (tier1HasNonZero || !isPlayer)) {
            const auto prefTopo =
                HeadPartPoolIndexer::GetSingleton().SelectPreferredTopology(unwrappedRace, sex);
            const auto* canon = GetOrBuildCanonicalTriAsset(unwrappedRace, sex, prefTopo);
            if (canon && canon->chargenTri && canon->rig) {
                auto verts = Core::BuildMorphedVerticesFromTri(canon->rig, canon->chargenTri, tier1Morphs);
                if (!verts.empty()) {
                    const std::uint32_t vertCount = Core::GetRaceRigVertexCount(canon->rig);
                    const auto triSpan = Core::GetTriAssetTriangles(canon->chargenTri);
                    Core::ExtractedMeshBlock synthHead{};
                    synthHead.name = "Tier1SynthesizedHead";
                    synthHead.blockType = "BSDynamicTriShape";
                    synthHead.vertexCount = vertCount;
                    synthHead.vertices = std::move(verts);
                    synthHead.triangles.assign(triSpan.begin(), triSpan.end());

                    const auto shift = Core::EvaluateEyeTriMorphShift(canon->eyeChargenTri, tier1Morphs);
                    const Core::Float3 rightC{
                        canon->restRightEyeCenter.x + shift.x,
                        canon->restRightEyeCenter.y + shift.y,
                        canon->restRightEyeCenter.z + shift.z
                    };
                    const Core::Float3 leftC{ -rightC.x, rightC.y, rightC.z };
                    auto synthEyes = MakeSyntheticEyeSphereClouds(leftC, rightC);

                    out.faceScene.allMeshes.clear();
                    out.faceScene.allMeshes.push_back(std::move(synthHead));
                    out.faceScene.headMeshIndex = 0u;
                    out.faceScene.allMeshes.push_back(std::move(synthEyes));
                    out.faceScene.eyeMeshIndices = { 1u };
                    out.has3dGeometry = true;
                    out.sourceTier = DonorExtractionTier::Tier1LiveFaceData;
                    out.sourceVertexCount = vertCount;
                }
            }
        }

        bool hasEmissive = false;
        EyeNifMetadata eyeMeta{};
        if (eyePart && eyePart->model.c_str() != nullptr) {
            eyeMeta = GetOrParseEyeNifMetadata(eyePart->model.c_str());
            if (eyeMeta.hasEmissive) {
                hasEmissive = true;
            }
        }

        std::array<float, 2> uvCenter{ -1.0f, -1.0f };
        std::size_t firstLiveEyeVertCount = 0u;
        for (const std::size_t idx : out.faceScene.eyeMeshIndices) {
            if (idx < out.faceScene.allMeshes.size()) {
                const auto& em = out.faceScene.allMeshes[idx];
                if (em.hasActiveEmissiveGlow) {
                    hasEmissive = true;
                }
                if (firstLiveEyeVertCount == 0u && !em.vertices.empty()) {
                    firstLiveEyeVertCount = em.vertices.size() / 3u;
                }
            }
        }

        // For live-extracted 3D eyes (e.g. Player), gaze/blink morphs rotate live eye vertices and
        // jitter the cornea apex UV between captures. Prefer the static eye NIF's rest corneaUv
        // whenever its vertex count matches the live eye mesh (or no live eye mesh was present).
        const std::size_t staticEyeVertCount = eyeMeta.vertices.size() / 3u;
        if (extractedFromLiveScene && eyeMeta.corneaUv[0] >= 0.0f &&
            (firstLiveEyeVertCount == 0u ||
             (staticEyeVertCount > 0u && firstLiveEyeVertCount == staticEyeVertCount))) {
            uvCenter = eyeMeta.corneaUv;
        }

        if (uvCenter[0] < 0.0f) {
            for (const std::size_t idx : out.faceScene.eyeMeshIndices) {
                if (idx < out.faceScene.allMeshes.size()) {
                    const auto& em = out.faceScene.allMeshes[idx];
                    if (uvCenter[0] < 0.0f && !em.vertices.empty() && !em.uvs.empty()) {
                        uvCenter = Core::LocateEyeTextureCenter(
                            em.vertices, em.uvs, em.triangles);
                    }
                }
            }
        }
        if (uvCenter[0] < 0.0f && eyeMeta.corneaUv[0] >= 0.0f) {
            uvCenter = eyeMeta.corneaUv;
        }

        std::string texToDecode = out.faceScene.eyeDiffuseTexturePath;
        if (isPlayer && eyePart && eyePart->textureSet != nullptr) {
            const char* hpTex =
                eyePart->textureSet->textures[RE::BSTextureSet::Texture::kDiffuse].textureName.c_str();
            if (hpTex && hpTex[0] != '\0') {
                const std::string normScene = ToAsciiLower(BuildTextureVfsPath(texToDecode));
                const std::string normFallback =
                    ToAsciiLower(BuildTextureVfsPath(eyeMeta.fallbackDiffusePath));
                if (normScene.empty() || (!normFallback.empty() && normScene == normFallback)) {
                    texToDecode = hpTex;
                }
            }
        }

        if (!texToDecode.empty()) {
            out.irisSignature = GetOrDecodeIrisTexture(texToDecode, uvCenter);
        }
        if (!Core::IsEyeSampleValid(out.irisSignature) && eyePart != nullptr) {
            out.irisSignature = GetOrDecodeEyeHeadPartIris(eyePart);
        }
        if (hasEmissive) {
            Core::SetEyeSampleEmissive(out.irisSignature, true);
        }

        const double extractMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tExtractStart).count();
        const auto previewRgb = Core::GetEyeSamplePreviewRgb(out.irisSignature);
        MORWHA_LOG_INFO(
            "TriProjectorCache: donor={:08X} ('{}') tier={} verts={} eyeOk={} eyeRgb=({},{},{}) eyeTex='{}' mortalEye={} emissive={} elapsed={:.1f}ms",
            rootFormId,
            npcName,
            static_cast<unsigned>(out.sourceTier),
            out.sourceVertexCount,
            Core::IsEyeSampleValid(out.irisSignature),
            previewRgb.r,
            previewRgb.g,
            previewRgb.b,
            texToDecode,
            Core::IsEyeSampleNormalMortal(out.irisSignature),
            Core::HasEyeSampleEmissive(out.irisSignature),
            extractMs);

        return out;
    }

    Target3dMorphSynthesisResult TriProjectorCache::SynthesizeTargetMorphsFromDonors3d(
        RE::TESRace* targetRace,
        Foundation::Sex targetSex,
        Foundation::TopologyPool targetTopology,
        const DonorGeometryBundle* donorA,
        const DonorGeometryBundle* donorB,
        const std::array<float, static_cast<std::size_t>(Foundation::FaceCluster::kCount)>& dominanceA,
        const Foundation::FaceMorphVector& individualAnchor,
        const std::array<float, 18>& morphNoise,
        Foundation::Seed64 seed,
        bool isOneDonorRelative,
        bool allowCrossRaceMorphs,
        bool isJuvenileTarget) {
        Target3dMorphSynthesisResult out{};
        if (!targetRace) {
            return out;
        }

        const bool effectiveJuvenile = isJuvenileTarget || IsEffectiveChildRace(targetRace);
        RE::TESRace* unwrappedTarget =
            UnwrapToPlayableSynthesisRace(targetRace, targetSex, effectiveJuvenile);
        if (!unwrappedTarget) {
            unwrappedTarget = targetRace;
        }

        const auto tProjStart = std::chrono::steady_clock::now();
        const std::string targetKey =
            MakeRaceSexTopoCacheKey(unwrappedTarget->GetFormID(), targetSex, targetTopology);

        const TargetSynthesisContext* ctx =
            GetOrBuildTargetContext(unwrappedTarget, targetSex, targetTopology);
        const auto tAfterTargetCtx = std::chrono::steady_clock::now();
        if (!ctx || !ctx->valid || !ctx->targetRig || !ctx->canonical.rig) {
            return out;
        }

        struct PreparedDonorBuffers {
            std::vector<Core::MeshView> eyeViews{};
            Core::DonorMeshInput input{};
        };

        auto prepareDonor = [&](const DonorGeometryBundle* donor, PreparedDonorBuffers& buf) {
            if (!donor || !donor->has3dGeometry || !donor->unwrappedDonorRace) {
                return;
            }
            const auto* headMesh = donor->faceScene.HeadMesh();
            if (!headMesh || headMesh->vertexCount < 12u) {
                return;
            }
            const auto donorTopo = SelectDonorTopologyForVertexCount(
                donor->unwrappedDonorRace, donor->donorSex, donor->sourceVertexCount);
            const CanonicalTriAsset* donorCanon =
                GetOrBuildCanonicalTriAsset(donor->unwrappedDonorRace, donor->donorSex, donorTopo);
            if (!donorCanon || !donorCanon->rig || !donorCanon->chargenTri) {
                return;
            }
            const Core::OpaqueDonorRig* baseline = GetOrBuildDonorBaseline(
                *ctx, targetKey, donor->unwrappedDonorRace, donor->donorSex, donorTopo);
            if (!baseline) {
                return;
            }
            buf.eyeViews = CollectEyeSurfaceViews(donor->faceScene);
            const auto* mouthPtr = donor->faceScene.MouthMesh();
            buf.input.valid = true;
            buf.input.donorSex = donor->donorSex;
            buf.input.donorCanonicalRig = donorCanon->rig;
            buf.input.donorBaselineRig = baseline;
            if (!isOneDonorRelative && donor->unwrappedDonorRace != unwrappedTarget) {
                RE::TESRace* targetSpaceDonorRace = donor->unwrappedDonorRace;
                if (IsEffectiveChildRace(unwrappedTarget) && !IsEffectiveChildRace(targetSpaceDonorRace)) {
                    if (auto* childSibling =
                            ChildRaceCatalog::GetSingleton().FindChildRaceForAdultAncestry(
                                targetSpaceDonorRace, targetSex, seed)) {
                        targetSpaceDonorRace = childSibling;
                    }
                }
                const CanonicalTriAsset* donorTargetSpace = GetOrBuildCanonicalTriAsset(
                    targetSpaceDonorRace, targetSex, targetTopology);
                if (donorTargetSpace &&
                    donorTargetSpace->chargenTri == ctx->canonical.chargenTri &&
                    donorTargetSpace->rig) {
                    buf.input.optionalTargetSpaceDonorRaceRig = donorTargetSpace->rig;
                }
            }
            buf.input.headMesh = Core::MeshView{ headMesh->vertices, headMesh->triangles };
            buf.input.eyeMeshes = buf.eyeViews;
            buf.input.mouthVertices =
                mouthPtr ? std::span<const float>(mouthPtr->vertices) : std::span<const float>{};
        };

        PreparedDonorBuffers bufA{};
        PreparedDonorBuffers bufB{};
        prepareDonor(donorA, bufA);
        if (!isOneDonorRelative) {
            prepareDonor(donorB, bufB);
        }
        const auto tAfterPrepDonors = std::chrono::steady_clock::now();
        if (!bufA.input.valid && !bufB.input.valid) {
            return out;
        }

        const RE::TESRace* morphAllowRace = targetRace;
        const auto* faceRelated = ResolveRaceFaceRelatedData(targetRace, targetSex);
        if (!faceRelated) {
            faceRelated = ResolveRaceFaceRelatedData(unwrappedTarget, targetSex);
            morphAllowRace = unwrappedTarget;
        }
        std::vector<std::int32_t> allowedNose = effectiveJuvenile
            ? CollectAllowedMorphPresets(morphAllowRace, targetSex, faceRelated, 0u, nullptr, true)
            : ExtractAllowedMorphPresetIndices(morphAllowRace, targetSex, faceRelated, 0u);
        std::vector<std::int32_t> allowedEyes = effectiveJuvenile
            ? CollectAllowedMorphPresets(morphAllowRace, targetSex, faceRelated, 2u, nullptr, true)
            : ExtractAllowedMorphPresetIndices(morphAllowRace, targetSex, faceRelated, 2u);
        std::vector<std::int32_t> allowedMouth =
            ExtractAllowedMorphPresetIndices(morphAllowRace, targetSex, faceRelated, 3u);

        const RE::TESRace* secondRaceForNoseEyes = nullptr;
        if (!effectiveJuvenile && allowCrossRaceMorphs && !isOneDonorRelative && donorA && donorB &&
            donorA->unwrappedDonorRace && donorB->unwrappedDonorRace &&
            donorA->unwrappedDonorRace != donorB->unwrappedDonorRace) {
            const auto* canonA = GetOrBuildCanonicalTriAsset(
                donorA->unwrappedDonorRace, targetSex, targetTopology);
            const auto* canonB = GetOrBuildCanonicalTriAsset(
                donorB->unwrappedDonorRace, targetSex, targetTopology);
            if (canonA && canonA->chargenTri == ctx->canonical.chargenTri &&
                canonB && canonB->chargenTri == ctx->canonical.chargenTri) {
                secondRaceForNoseEyes = (donorA->unwrappedDonorRace != morphAllowRace)
                                            ? donorA->unwrappedDonorRace
                                            : donorB->unwrappedDonorRace;

                const auto* frA = ResolveRaceFaceRelatedData(donorA->unwrappedDonorRace, targetSex);
                auto unionNose = CollectAllowedMorphPresets(
                    donorA->unwrappedDonorRace, targetSex, frA, 0u, donorB->unwrappedDonorRace, false);
                auto unionEyes = CollectAllowedMorphPresets(
                    donorA->unwrappedDonorRace, targetSex, frA, 2u, donorB->unwrappedDonorRace, false);
                auto unionMouth = CollectAllowedMorphPresets(
                    donorA->unwrappedDonorRace, targetSex, frA, 3u, donorB->unwrappedDonorRace, false);
                if (!unionNose.empty()) {
                    allowedNose = std::move(unionNose);
                }
                if (!unionEyes.empty()) {
                    allowedEyes = std::move(unionEyes);
                }
                if (!unionMouth.empty()) {
                    allowedMouth = std::move(unionMouth);
                }
            }
        }

        const CanonicalRaceGeometry targetGeom{
            .chargenTri = ctx->canonical.chargenTri,
            .rig = ctx->canonical.rig,
            .restRightEyeCenter = ctx->canonical.restRightEyeCenter
        };
        const std::vector<float> anchorVerts = SynthesizeSanitizedAnchorVertices(
            targetGeom, morphAllowRace, targetSex, faceRelated, secondRaceForNoseEyes,
            allowedNose, allowedEyes, individualAnchor, effectiveJuvenile);
        const auto tAfterAnchor = std::chrono::steady_clock::now();

        Core::MeshProjectionRequest projReq{};
        projReq.targetRig = ctx->targetRig.get();
        projReq.targetSex = targetSex;
        projReq.isOneDonorRelative = isOneDonorRelative;
        projReq.isJuvenileTarget = effectiveJuvenile;
        projReq.donorA = bufA.input.valid ? &bufA.input : nullptr;
        projReq.donorB = (!isOneDonorRelative && bufB.input.valid) ? &bufB.input : nullptr;
        projReq.clusterDominanceA = dominanceA;
        projReq.sanitizedAnchorVertices = anchorVerts;
        projReq.morphNoise = morphNoise;
        projReq.allowedNosePresets = allowedNose;
        projReq.allowedEyesPresets = allowedEyes;
        projReq.allowedMouthPresets = allowedMouth;
        projReq.seed = seed;

        const auto proj = Core::ProjectDonorMeshesToTargetMorphs(projReq);
        const auto tAfterSolve = std::chrono::steady_clock::now();
        {
            const double targetCtxMs =
                std::chrono::duration<double, std::milli>(tAfterTargetCtx - tProjStart).count();
            const double prepDonorsMs =
                std::chrono::duration<double, std::milli>(tAfterPrepDonors - tAfterTargetCtx).count();
            const double anchorMs =
                std::chrono::duration<double, std::milli>(tAfterAnchor - tAfterPrepDonors).count();
            const double solveMs =
                std::chrono::duration<double, std::milli>(tAfterSolve - tAfterAnchor).count();
            MORWHA_LOG_DEBUG(
                "SpawnTiming[Project3d]: target={:08X} sex={} topo={} total={:.1f}ms (targetCtx={:.1f}, prepDonors={:.1f}, anchor={:.1f}, solve={:.1f})",
                unwrappedTarget->GetFormID(),
                static_cast<unsigned>(targetSex),
                static_cast<unsigned>(targetTopology),
                targetCtxMs + prepDonorsMs + anchorMs + solveMs,
                targetCtxMs,
                prepDonorsMs,
                anchorMs,
                solveMs);
        }
        out.skullResidualA = proj.donorAResidual;
        out.skullResidualB = proj.donorBResidual;
        out.projectedRmse = proj.fitError;
        out.rSquared = proj.fitScore;

        if (proj.succeeded) {
            out.succeeded = true;
            out.effectiveTier = DonorExtractionTier::Tier2NifProjected;
            out.faceMorphs = proj.faceMorphs;
            out.lipSculptResidual = proj.lipSculptResidual;

            MORWHA_LOG_INFO(
                "TriProjectorCache: Synthesized 3D->{} target ({:08X}, sex={}) donorOk=({}/{}) res=({:.3f}/{:.3f}) fitErr={:.3f} fitScore={:.3f} parts=({},{},{}) lipRes=({:.2f},{:.2f},{:.2f},{:.2f})",
                static_cast<unsigned>(targetTopology),
                unwrappedTarget->GetFormID(),
                static_cast<unsigned>(targetSex),
                bufA.input.valid,
                bufB.input.valid,
                out.skullResidualA,
                out.skullResidualB,
                out.projectedRmse,
                out.rSquared,
                proj.faceMorphs.parts[0],
                proj.faceMorphs.parts[2],
                proj.faceMorphs.parts[3],
                proj.lipSculptResidual[0],
                proj.lipSculptResidual[1],
                proj.lipSculptResidual[2],
                proj.lipSculptResidual[3]);
        } else {
            MORWHA_LOG_WARN(
                "TriProjectorCache: 3D->target projection fell back (fitErr={:.3f}, donorOk=({}/{}))",
                proj.fitError,
                bufA.input.valid,
                bufB.input.valid);
        }
        return out;
    }

    std::vector<float> TriProjectorCache::SynthesizeSanitizedAnchorVertices(
        const CanonicalRaceGeometry& geom,
        const RE::TESRace* morphAllowRace,
        Foundation::Sex targetSex,
        const RE::TESRace::FaceRelatedData* faceRelated,
        const RE::TESRace* secondRaceForNoseEyes,
        const std::vector<std::int32_t>& allowedNose,
        const std::vector<std::int32_t>& allowedEyes,
        const Foundation::FaceMorphVector& individualAnchor,
        bool isJuvenileTarget) {
        if (!geom.chargenTri || !geom.rig) {
            return {};
        }
        Foundation::FaceMorphVector sanitizedAnchor = individualAnchor;
        SanitizeFaceMorphPartsForRace(
            sanitizedAnchor, morphAllowRace, targetSex, faceRelated, secondRaceForNoseEyes);
        auto clampSlotToAllowed = [](std::int32_t& partVal,
                                     const std::vector<std::int32_t>& allowed) noexcept {
            if (partVal == Foundation::kUnusedFacePartPreset || partVal < 0 || allowed.empty()) {
                return;
            }
            if (!std::binary_search(allowed.begin(), allowed.end(), partVal)) {
                partVal = allowed[static_cast<std::size_t>(partVal) % allowed.size()];
            }
        };
        const auto allowedMouth = CollectAllowedMorphPresets(
            morphAllowRace, targetSex, faceRelated, 3u, nullptr, false);
        clampSlotToAllowed(sanitizedAnchor.parts[0], allowedNose);
        clampSlotToAllowed(sanitizedAnchor.parts[2], allowedEyes);
        clampSlotToAllowed(sanitizedAnchor.parts[3], allowedMouth);
        Core::SanitizeHeadMorphClearance(
            geom.rig, sanitizedAnchor, allowedEyes, allowedMouth, isJuvenileTarget, targetSex);
        return Core::BuildMorphedVerticesFromTri(geom.rig, geom.chargenTri, sanitizedAnchor);
    }

    void TriProjectorCache::EnforceOrbitalClearanceForTarget(
        RE::TESRace* targetRace,
        Foundation::Sex targetSex,
        Foundation::TopologyPool targetTopology,
        Foundation::FaceMorphVector& faceMorphs,
        std::span<const std::int32_t> allowedEyesPresets,
        std::span<const std::int32_t> allowedMouthPresets,
        bool isJuvenileTarget) {
        if (!targetRace) {
            return;
        }
        const bool effectiveJuvenile = isJuvenileTarget || IsEffectiveChildRace(targetRace);
        RE::TESRace* unwrapped =
            UnwrapToPlayableSynthesisRace(targetRace, targetSex, effectiveJuvenile);
        if (!unwrapped) {
            unwrapped = targetRace;
        }
        const CanonicalTriAsset* canon =
            GetOrBuildCanonicalTriAsset(unwrapped, targetSex, targetTopology);
        if (!canon || !canon->rig) {
            return;
        }
        Core::SanitizeHeadMorphClearance(
            canon->rig, faceMorphs, allowedEyesPresets, allowedMouthPresets, effectiveJuvenile, targetSex);
    }

    void TriProjectorCache::SampleProceduralDiscretePresetsForTarget(
        RE::TESRace* targetRace,
        Foundation::Sex targetSex,
        Foundation::TopologyPool targetTopology,
        Foundation::FaceMorphVector& faceMorphs,
        std::span<const std::int32_t> allowedNosePresets,
        std::span<const std::int32_t> allowedEyesPresets,
        std::span<const std::int32_t> allowedMouthPresets,
        bool isJuvenileTarget,
        Foundation::Seed64 seed) {
        if (!targetRace) {
            return;
        }
        const bool effectiveJuvenile = isJuvenileTarget || IsEffectiveChildRace(targetRace);
        RE::TESRace* unwrapped =
            UnwrapToPlayableSynthesisRace(targetRace, targetSex, effectiveJuvenile);
        if (!unwrapped) {
            unwrapped = targetRace;
        }
        const CanonicalTriAsset* canon =
            GetOrBuildCanonicalTriAsset(unwrapped, targetSex, targetTopology);
        if (!canon || !canon->rig) {
            return;
        }
        Core::SampleProceduralDiscretePresets(
            canon->rig,
            faceMorphs,
            allowedNosePresets,
            allowedEyesPresets,
            allowedMouthPresets,
            targetSex,
            effectiveJuvenile,
            seed);
    }

    std::vector<float> TriProjectorCache::ComputeSpecCrossRaceEarDeltas(
        RE::TESRace* targetRace,
        RE::TESRace* secondaryRace,
        Foundation::Sex sex,
        Foundation::TopologyPool topology,
        Foundation::Seed64 seed) {
        if (!targetRace || !secondaryRace || targetRace == secondaryRace) {
            return {};
        }
        RE::TESRace* unwrappedTarget =
            UnwrapToPlayableSynthesisRace(targetRace, sex, IsEffectiveChildRace(targetRace));
        if (!unwrappedTarget) {
            unwrappedTarget = targetRace;
        }
        RE::TESRace* unwrappedSecondary =
            UnwrapToPlayableSynthesisRace(secondaryRace, sex, IsEffectiveChildRace(secondaryRace));
        if (!unwrappedSecondary) {
            unwrappedSecondary = secondaryRace;
        }
        if (IsEffectiveChildRace(unwrappedTarget) && !IsEffectiveChildRace(unwrappedSecondary)) {
            if (auto* childSec = ChildRaceCatalog::GetSingleton().FindChildRaceForAdultAncestry(
                    unwrappedSecondary, sex, seed)) {
                unwrappedSecondary = childSec;
            }
        }
        if (unwrappedTarget == unwrappedSecondary) {
            return {};
        }

        const CanonicalTriAsset* canonTarget =
            GetOrBuildCanonicalTriAsset(unwrappedTarget, sex, topology);
        const CanonicalTriAsset* canonSecondary =
            GetOrBuildCanonicalTriAsset(unwrappedSecondary, sex, topology);
        if (!canonTarget || !canonSecondary ||
            !canonTarget->chargenTri || !canonTarget->rig || !canonSecondary->rig ||
            canonTarget->chargenTri != canonSecondary->chargenTri) {
            return {};
        }
        return Core::BuildCrossRaceEarMorphDeltas(canonTarget->rig, canonSecondary->rig, seed);
    }

    Core::JuvenileHeadRigKind TriProjectorCache::GetJuvenileHeadRigKind(
        RE::TESRace* race,
        Foundation::Sex sex,
        Foundation::TopologyPool topology) {
        if (!race || !IsEffectiveChildRace(race)) {
            return Core::JuvenileHeadRigKind::AdultDerived;
        }
        RE::TESRace* unwrapped = UnwrapToPlayableSynthesisRace(race, sex, /*allowChildRace=*/true);
        if (!unwrapped) {
            unwrapped = race;
        }
        const CanonicalTriAsset* canon = GetOrBuildCanonicalTriAsset(unwrapped, sex, topology);
        if (!canon || !canon->rig) {
            return Core::JuvenileHeadRigKind::AdultDerived;
        }
        return Core::GetRaceRigJuvenileKind(canon->rig);
    }

    std::vector<float> TriProjectorCache::ComputeSpecJuvenileMouthNeutralizationDeltas(
        RE::TESRace* targetRace,
        Foundation::Sex sex,
        Foundation::TopologyPool topology) {
        if (!targetRace || !IsEffectiveChildRace(targetRace)) {
            return {};
        }
        RE::TESRace* unwrappedTarget =
            UnwrapToPlayableSynthesisRace(targetRace, sex, /*allowChildRace=*/true);
        if (!unwrappedTarget) {
            unwrappedTarget = targetRace;
        }
        const CanonicalTriAsset* canonTarget =
            GetOrBuildCanonicalTriAsset(unwrappedTarget, sex, topology);
        if (!canonTarget || !canonTarget->rig) {
            return {};
        }
        return Core::BuildJuvenileMouthNeutralizationDeltas(canonTarget->rig);
    }

    std::vector<float> TriProjectorCache::ComputeSpecAdultFemaleContourDeltas(
        RE::TESRace* targetRace,
        Foundation::Sex sex,
        Foundation::TopologyPool topology,
        Foundation::Seed64 seed,
        float donorModeScale) {
        if (!targetRace || sex != Foundation::Sex::Female ||
            IsEffectiveChildRace(targetRace) || donorModeScale <= 1.0e-4f) {
            return {};
        }
        RE::TESRace* unwrappedTarget =
            UnwrapToPlayableSynthesisRace(targetRace, sex, /*allowChildRace=*/false);
        if (!unwrappedTarget) {
            unwrappedTarget = targetRace;
        }
        if (IsEffectiveChildRace(unwrappedTarget) ||
            ResolveRaceGroup(unwrappedTarget) != Core::RaceGroup::Humanoid) {
            return {};
        }

        const std::string normKey = Core::NormalizeRaceKey(
            unwrappedTarget->GetFormEditorID() ? unwrappedTarget->GetFormEditorID() : "");
        const bool isOrcAncestry =
            (normKey == "orc" || normKey == "orsimer" ||
             ChildRaceCatalog::GetSingleton().ClassifyRaceAncestryStem(unwrappedTarget) == "Orsimer");
        const float raceScale = isOrcAncestry ? 0.45f : 1.0f;
        const float effectiveScale = donorModeScale * raceScale;
        if (effectiveScale <= 1.0e-4f) {
            return {};
        }

        const CanonicalTriAsset* canonTarget =
            GetOrBuildCanonicalTriAsset(unwrappedTarget, sex, topology);
        if (!canonTarget || !canonTarget->chargenTri) {
            return {};
        }
        return Core::BuildAdultFemaleMandibleContourDeltas(
            canonTarget->chargenTri, seed, effectiveScale);
    }

    std::vector<float> TriProjectorCache::ComputeSpecInheritedLipSculptDeltas(
        RE::TESRace* targetRace,
        Foundation::Sex sex,
        Foundation::TopologyPool topology,
        const std::array<float, 4>& lipSculptResidual) {
        if (!targetRace || IsEffectiveChildRace(targetRace)) {
            return {};
        }
        const bool anyActive =
            std::fabs(lipSculptResidual[0]) > 1.0e-4f ||
            std::fabs(lipSculptResidual[1]) > 1.0e-4f ||
            std::fabs(lipSculptResidual[2]) > 1.0e-4f ||
            std::fabs(lipSculptResidual[3]) > 1.0e-4f;
        if (!anyActive) {
            return {};
        }
        RE::TESRace* unwrappedTarget =
            UnwrapToPlayableSynthesisRace(targetRace, sex, /*allowChildRace=*/false);
        if (!unwrappedTarget) {
            unwrappedTarget = targetRace;
        }
        if (IsEffectiveChildRace(unwrappedTarget) ||
            ResolveRaceGroup(unwrappedTarget) != Core::RaceGroup::Humanoid) {
            return {};
        }
        const CanonicalTriAsset* canonTarget =
            GetOrBuildCanonicalTriAsset(unwrappedTarget, sex, topology);
        if (!canonTarget || !canonTarget->rig) {
            return {};
        }
        return Core::BuildInheritedLipSculptDeltas(canonTarget->rig, lipSculptResidual);
    }

}  // namespace MORWHA::Engine
