#include "morwha/engine/ChildRaceCatalog.h"

#include "morwha/engine/EngineLogging.h"
#include "morwha/engine/HeadPartPoolIndexer.h"
#include "morwha/engine/TesNpcHydrator.h"
#include "morwha/engine/VfsAssetReader.h"

#include <RE/B/BGSListForm.h>
#include <RE/B/BSModelDB.h>
#include <RE/N/NiNode.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <string_view>
#include <unordered_map>

namespace MORWHA::Engine {

    namespace {

        constexpr RE::FormID kActorTypeUndeadKeywordFormId = 0x013796u;
        constexpr RE::FormID kActorTypeGhostKeywordFormId = 0x0D205Eu;
        constexpr std::string_view kLegacyGeneratedSkelDiskDir = "Data/Meshes/Actors/Character/MORWHA";

        [[nodiscard]] std::filesystem::path ResolveLooseSkeletonOverrideDiskPath(
            std::string_view skelVfs) {
            if (skelVfs.size() < 12u ||
                skelVfs.find("..") != std::string_view::npos ||
                !HeadPartPoolIndexer::EqualsCaseInsensitive(
                    skelVfs.substr(0u, 7u), "meshes\\") ||
                !HeadPartPoolIndexer::EqualsCaseInsensitive(
                    skelVfs.substr(skelVfs.size() - 4u), ".nif")) {
                return {};
            }
            return std::filesystem::path("Data") / skelVfs;
        }

        [[nodiscard]] bool DemandEngineSkeletonTailState(
            const char* rawModelPath,
            RE::NiPointer<RE::NiNode>& outDemandedSkel,
            RE::BSResource::ErrorCode& outErr,
            bool& outModelLoaded) {
            outDemandedSkel.reset();
            outErr = RE::BSResource::ErrorCode::kInvalidPath;
            outModelLoaded = false;
            if (!rawModelPath || rawModelPath[0] == '\0') {
                return false;
            }
            RE::BSModelDB::DBTraits::ArgsType modelArgs{};
            outErr = RE::BSModelDB::Demand(rawModelPath, outDemandedSkel, modelArgs);
            if (outErr != RE::BSResource::ErrorCode::kNone || !outDemandedSkel) {
                return false;
            }
            outModelLoaded = true;
            const RE::BSFixedString tailBoneName("TailBone01");
            return outDemandedSkel->GetObjectByName(tailBoneName) != nullptr;
        }

        [[nodiscard]] bool AttachTailBoneChainInMemory(RE::NiNode* skeletonRoot) {
            if (!skeletonRoot) {
                return false;
            }
            const RE::BSFixedString kTailBone01("TailBone01");
            if (skeletonRoot->GetObjectByName(kTailBone01) != nullptr) {
                return true;
            }

            RE::NiAVObject* pelvisObj =
                skeletonRoot->GetObjectByName(RE::BSFixedString("CME Pelvis [Pelv]"));
            if (!pelvisObj) {
                pelvisObj = skeletonRoot->GetObjectByName(RE::BSFixedString("NPC Pelvis [Pelv]"));
            }
            RE::NiNode* pelvisNode = pelvisObj ? pelvisObj->AsNode() : nullptr;
            if (!pelvisNode) {
                return false;
            }

            constexpr std::array<const char*, 5> kBoneNames = {
                "TailBone01", "TailBone02", "TailBone03", "TailBone04", "TailBone05"
            };
            std::array<RE::NiPointer<RE::NiNode>, 5> segs{};
            for (std::size_t i = 0u; i < 5u; ++i) {
                segs[i].reset(RE::NiNode::Create(1));
                if (!segs[i]) {
                    return false;
                }
                segs[i]->name = kBoneNames[i];
                segs[i]->GetFlags() = pelvisNode->GetFlags();
                segs[i]->local = RE::NiTransform{};
                if (i == 0u) {
                    segs[i]->local.translate = RE::NiPoint3{ 0.0f, -8.258f, 3.280f };
                    segs[i]->local.rotate.entry[0][0] = 1.0f;
                    segs[i]->local.rotate.entry[0][1] = 0.0f;
                    segs[i]->local.rotate.entry[0][2] = 0.0f;
                    segs[i]->local.rotate.entry[1][0] = 0.0f;
                    segs[i]->local.rotate.entry[1][1] = 0.0f;
                    segs[i]->local.rotate.entry[1][2] = -1.0f;
                    segs[i]->local.rotate.entry[2][0] = 0.0f;
                    segs[i]->local.rotate.entry[2][1] = 1.0f;
                    segs[i]->local.rotate.entry[2][2] = 0.0f;
                } else {
                    segs[i]->local.translate = RE::NiPoint3{ 0.0f, 0.0f, 14.25f };
                }
                segs[i]->local.scale = 1.0f;
            }

            RE::NiNode* parentNode = pelvisNode;
            for (std::size_t i = 0u; i < 5u; ++i) {
                segs[i]->world = parentNode->world * segs[i]->local;
                segs[i]->previousWorld = segs[i]->world;
                parentNode->AttachChild(segs[i].get(), true);
                parentNode = segs[i].get();
            }

            return skeletonRoot->GetObjectByName(kTailBone01) != nullptr &&
                   skeletonRoot->GetObjectByName(RE::BSFixedString("TailBone05")) != nullptr;
        }

        void RollbackLooseSkeletonOverride(
            const std::filesystem::path& overrideDiskPath,
            bool hadPreExistingLooseFile) {
            if (overrideDiskPath.empty()) {
                return;
            }
            std::error_code ec;
            std::filesystem::path backupPath = overrideDiskPath;
            backupPath += ".morwha_orig";
            if (hadPreExistingLooseFile && std::filesystem::exists(backupPath, ec) && !ec) {
                std::filesystem::copy_file(
                    backupPath,
                    overrideDiskPath,
                    std::filesystem::copy_options::overwrite_existing,
                    ec);
            } else {
                std::filesystem::remove(overrideDiskPath, ec);
            }
        }

        [[nodiscard]] bool WriteAtomicFileBytes(
            const std::filesystem::path& dstPath,
            std::span<const std::uint8_t> bytes) {
            std::error_code ec;
            if (const auto parent = dstPath.parent_path(); !parent.empty()) {
                std::filesystem::create_directories(parent, ec);
            }
            std::filesystem::path tmpPath = dstPath;
            tmpPath += ".tmp";
            {
                std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
                if (!out.is_open()) {
                    return false;
                }
                out.write(
                    reinterpret_cast<const char*>(bytes.data()),
                    static_cast<std::streamsize>(bytes.size()));
                out.flush();
                if (!out.good()) {
                    out.close();
                    std::filesystem::remove(tmpPath, ec);
                    return false;
                }
            }
            std::filesystem::rename(tmpPath, dstPath, ec);
            if (ec) {
                std::filesystem::copy_file(
                    tmpPath, dstPath, std::filesystem::copy_options::overwrite_existing, ec);
                std::error_code rmEc;
                std::filesystem::remove(tmpPath, rmEc);
                return !ec;
            }
            return true;
        }

        [[nodiscard]] std::uint32_t GetSkyrimBaseLocalId(const RE::TESRace* race) noexcept {
            if (!race) {
                return 0u;
            }
            const auto* file = race->GetFile(0);
            if (!file || !HeadPartPoolIndexer::EqualsCaseInsensitive(file->GetFilename(), "Skyrim.esm")) {
                return 0u;
            }
            return race->GetLocalFormID();
        }

        [[nodiscard]] bool IsExcludedNonMortalChildEdid(std::string_view edid) noexcept {
            if (edid.empty()) {
                return false;
            }
            return HeadPartPoolIndexer::ContainsCaseInsensitive(edid, "Vampire") ||
                   HeadPartPoolIndexer::ContainsCaseInsensitive(edid, "Ghost") ||
                   HeadPartPoolIndexer::ContainsCaseInsensitive(edid, "Skeleton") ||
                   HeadPartPoolIndexer::ContainsCaseInsensitive(edid, "Draugr") ||
                   HeadPartPoolIndexer::ContainsCaseInsensitive(edid, "Manakin") ||
                   HeadPartPoolIndexer::ContainsCaseInsensitive(edid, "Mannequin") ||
                   HeadPartPoolIndexer::ContainsCaseInsensitive(edid, "DUPLICATE") ||
                   HeadPartPoolIndexer::ContainsCaseInsensitive(edid, "Test");
        }

        [[nodiscard]] bool VfsMeshFileExists(std::string_view rawMeshPath) {
            if (rawMeshPath.empty()) {
                return false;
            }
            const std::string vfsPath = BuildMeshVfsPath(rawMeshPath);
            if (vfsPath.empty()) {
                return false;
            }
            std::array<std::uint8_t, 16u> hdr{};
            std::size_t readBytes = 0u;
            std::size_t totalBytes = 0u;
            return ReadVfsFileHeaderAndTotalSize(vfsPath, hdr, readBytes, totalBytes) &&
                   totalBytes > 16u;
        }

        [[nodiscard]] bool IsCanonicalSkyrimChildRace(const RE::TESRace* race) noexcept {
            switch (GetSkyrimBaseLocalId(race)) {
            case 0x02C659u:  // ImperialRaceChild
            case 0x02C65Au:  // RedguardRaceChild
            case 0x02C65Bu:  // NordRaceChild
            case 0x02C65Cu:  // BretonRaceChild
                return true;
            default:
                return false;
            }
        }

        [[nodiscard]] bool IsVanillaOrDlcMasterFile(const RE::TESFile* file) noexcept {
            if (!file) {
                return false;
            }
            const std::string_view name = file->GetFilename();
            return HeadPartPoolIndexer::EqualsCaseInsensitive(name, "Skyrim.esm") ||
                   HeadPartPoolIndexer::EqualsCaseInsensitive(name, "Update.esm") ||
                   HeadPartPoolIndexer::EqualsCaseInsensitive(name, "Dawnguard.esm") ||
                   HeadPartPoolIndexer::EqualsCaseInsensitive(name, "HearthFires.esm") ||
                   HeadPartPoolIndexer::EqualsCaseInsensitive(name, "Dragonborn.esm");
        }

        [[nodiscard]] bool IsFileOrNonVanillaMasterOf(
            const RE::TESFile* candidate,
            const RE::TESFile* owner) noexcept {
            if (!candidate || !owner || IsVanillaOrDlcMasterFile(candidate) ||
                IsVanillaOrDlcMasterFile(owner)) {
                return false;
            }
            if (candidate == owner) {
                return true;
            }
            if (owner->masterPtrs && owner->masterCount > 0u) {
                for (std::uint32_t i = 0u; i < owner->masterCount; ++i) {
                    if (owner->masterPtrs[i] == candidate) {
                        return true;
                    }
                }
            }
            return false;
        }

        [[nodiscard]] std::uint32_t ComputeRaceLoadOrderRank(
            const RE::TESRace* race,
            const RE::TESFile* canonicalOverhaulFile = nullptr) noexcept {
            if (!race) {
                return 0u;
            }
            const auto* winFile = race->GetFile();
            if (!winFile) {
                winFile = race->GetFile(0);
            }
            if (!winFile) {
                return 0u;
            }
            const auto ci = winFile->GetCompileIndex();
            const std::uint32_t rawRank =
                (ci == 0xFEu)
                    ? ((0xFEu << 16u) | static_cast<std::uint32_t>(winFile->GetSmallFileCompileIndex()))
                    : (static_cast<std::uint32_t>(ci) << 16u);
            // Tier 3: Canonical Skyrim.esm Man child races (0002C659..0002C65C) always outrank
            // third-party duplicate Man child races (including late-loading ESL follower/quest mods).
            if (IsCanonicalSkyrimChildRace(race)) {
                return 0x40000000u | rawRank;
            }
            // Tier 2: Races belonging to the active canonical child overhaul plugin family (e.g.
            // RSChildren.esp / RSkyrimChildren.esm) outrank unrelated quest/follower child races.
            if (canonicalOverhaulFile != nullptr &&
                (IsFileOrNonVanillaMasterOf(winFile, canonicalOverhaulFile) ||
                 IsFileOrNonVanillaMasterOf(race->GetFile(0), canonicalOverhaulFile))) {
                return 0x20000000u | rawRank;
            }
            return rawRank;
        }

        [[nodiscard]] std::string ClassifyAnyRaceStem(const RE::TESRace* race) {
            if (!race) {
                return {};
            }
            const std::string_view ownEdid = race->GetFormEditorID() ? race->GetFormEditorID() : "";
            const std::uint32_t ownSkyrimId = GetSkyrimBaseLocalId(race);
            const std::string_view morphEdid =
                (race->morphRace && race->morphRace->GetFormEditorID())
                    ? race->morphRace->GetFormEditorID()
                    : "";
            const std::uint32_t morphSkyrimId = GetSkyrimBaseLocalId(race->morphRace);

            if (IsEffectiveChildRace(race)) {
                return Core::ClassifyChildRaceAncestryStem(
                    ownEdid, ownSkyrimId, morphEdid, morphSkyrimId);
            }
            std::string stem = Core::CanonicalHeritageRaceStem(ownEdid, ownSkyrimId);
            if (stem.empty() && race->morphRace) {
                stem = Core::CanonicalHeritageRaceStem(morphEdid, morphSkyrimId);
            }
            return stem;
        }

        [[nodiscard]] std::string_view MacroGroupLabel(Core::MortalMacroGroup grp) noexcept {
            switch (grp) {
            case Core::MortalMacroGroup::Man:
                return "Man";
            case Core::MortalMacroGroup::Mer:
                return "Mer";
            case Core::MortalMacroGroup::Beast:
                return "Beast";
            case Core::MortalMacroGroup::Other:
                break;
            }
            return "Other";
        }

    }  // namespace

    ChildRaceCatalog& ChildRaceCatalog::GetSingleton() noexcept {
        static ChildRaceCatalog instance;
        return instance;
    }

    void ChildRaceCatalog::InitializeAtDataLoaded() {
        std::lock_guard lock(mutex_);
        for (auto* proto : pinnedSkeletonPrototypes_) {
            if (proto) {
                proto->DecRefCount();
            }
        }
        pinnedSkeletonPrototypes_.clear();
        entries_.clear();
        initialized_ = false;

        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        if (!dataHandler) {
            initialized_ = true;
            return;
        }

        {
            std::error_code cleanupEc;
            if (std::filesystem::exists(kLegacyGeneratedSkelDiskDir, cleanupEc)) {
                std::filesystem::remove_all(kLegacyGeneratedSkelDiskDir, cleanupEc);
            }
        }

        const auto& poolIndexer = HeadPartPoolIndexer::GetSingleton();
        std::unordered_map<std::string, bool> skelTailCache;
        std::array<std::vector<std::uint8_t>, 2> donorBeastSkelBytes{};
        std::array<bool, 2> loadedDonorBeastSkel{ false, false };
        std::size_t generatedTailSkelFiles = 0u;
        std::size_t cachedTailSkelFiles = 0u;

        const RE::TESFile* canonicalOverhaulFile = nullptr;
        if (const auto* nordChild = dataHandler->LookupForm<RE::TESRace>(0x02C65Bu, "Skyrim.esm")) {
            if (const auto* win = nordChild->GetFile(); win && !IsVanillaOrDlcMasterFile(win)) {
                canonicalOverhaulFile = win;
            }
        }

        for (auto* race : dataHandler->GetFormArray<RE::TESRace>()) {
            if (!race || race->IsDeleted() || !IsEffectiveChildRace(race) ||
                !race->data.flags.all(RE::RACE_DATA::Flag::kFaceGenHead)) {
                continue;
            }
            // Spawnable mortal child race catalog entries must be explicit kChild races,
            // canonical Skyrim.esm child races, or playable-child overhaul races (kPlayable=1);
            // never index or skeleton-splice non-playable kChild=0 quest races.
            if (!race->IsChildRace() &&
                !race->GetPlayable() &&
                !IsCanonicalSkyrimChildRace(race)) {
                continue;
            }
            // Reject adult-stature kChild=1 flashback/quest races (e.g. SU04KhajiitRace_Sachil_Child
            // at height 1.00/0.90) from entering the spawnable child catalog while keeping them
            // classified as child races for adult-pool exclusion.
            if (!IsCanonicalSkyrimChildRace(race)) {
                const float maleH = race->data.height[RE::SEXES::kMale];
                const float femaleH = race->data.height[RE::SEXES::kFemale];
                if (!std::isfinite(maleH) || !std::isfinite(femaleH) ||
                    maleH <= 0.40f || maleH > 0.86f ||
                    femaleH <= 0.40f || femaleH > 0.86f) {
                    continue;
                }
            }
            if (race->HasKeywordID(kActorTypeUndeadKeywordFormId) ||
                race->HasKeywordID(kActorTypeGhostKeywordFormId)) {
                continue;
            }
            const std::string_view ownEdid = race->GetFormEditorID() ? race->GetFormEditorID() : "";
            if (IsExcludedNonMortalChildEdid(ownEdid)) {
                continue;
            }

            IndexedChildRaceInfo info{};
            info.race = race;
            info.editorId = std::string(ownEdid);
            info.loadOrderRank = ComputeRaceLoadOrderRank(race, canonicalOverhaulFile);
            if (const auto* srcFile = race->GetFile(); srcFile && srcFile->GetFilename().data()) {
                info.sourcePlugin = srcFile->GetFilename();
            } else if (const auto* defFile = race->GetFile(0); defFile && defFile->GetFilename().data()) {
                info.sourcePlugin = defFile->GetFilename();
            }

            const std::string_view morphEdid =
                (race->morphRace && race->morphRace->GetFormEditorID())
                    ? race->morphRace->GetFormEditorID()
                    : "";
            info.canonicalStem = Core::ClassifyChildRaceAncestryStem(
                ownEdid,
                GetSkyrimBaseLocalId(race),
                morphEdid,
                GetSkyrimBaseLocalId(race->morphRace));
            info.macroGroup = Core::ClassifyMortalMacroGroup(info.canonicalStem, ownEdid);
            if (info.canonicalStem.empty() || info.macroGroup == Core::MortalMacroGroup::Other) {
                continue;
            }

            for (const auto sex : { Foundation::Sex::Male, Foundation::Sex::Female }) {
                const auto sexIdx = static_cast<std::size_t>(sex);
                const auto reSex =
                    (sex == Foundation::Sex::Female) ? RE::SEXES::kFemale : RE::SEXES::kMale;
                if (ResolveRaceFaceRelatedData(race, sex) == nullptr) {
                    continue;
                }
                const auto prefTopo = poolIndexer.IsBuilt()
                    ? poolIndexer.SelectPreferredTopology(race, sex)
                    : Foundation::TopologyPool::Vanilla;
                const auto* pool = poolIndexer.IsBuilt()
                    ? poolIndexer.GetPool(race, sex, prefTopo)
                    : nullptr;
                const RE::BGSHeadPart* primaryFace = pool
                    ? pool->primaryFace
                    : race->GetHeadPartByType(RE::BGSHeadPart::HeadPartType::kFace, reSex);
                if (!primaryFace) {
                    continue;
                }
                info.validForSex[sexIdx] = true;

                const char* rawChargen =
                    primaryFace->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
                if (rawChargen && rawChargen[0] != '\0' && VfsMeshFileExists(rawChargen)) {
                    info.hasDynamicChargenTri[sexIdx] = true;
                }

                const char* rawSkel = race->skeletonModels[reSex].GetModel();
                const std::string skelVfs = BuildMeshVfsPath(rawSkel ? rawSkel : "");
                if (!skelVfs.empty()) {
                    std::string skelKey = skelVfs;
                    for (char& ch : skelKey) {
                        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                    }
                    if (const auto it = skelTailCache.find(skelKey); it != skelTailCache.end()) {
                        info.hasTailBone01[sexIdx] = it->second;
                    } else {
                        const std::filesystem::path overrideDiskPath =
                            ResolveLooseSkeletonOverrideDiskPath(skelVfs);
                        std::error_code fsEc;
                        const bool hadLooseBefore =
                            !overrideDiskPath.empty() &&
                            std::filesystem::exists(overrideDiskPath, fsEc) &&
                            !fsEc;

                        std::vector<std::uint8_t> skelBytes;
                        const bool readOk = ReadVfsFileBytes(skelVfs, skelBytes);
                        bool tailReady = false;

                        if (readOk && Core::HasNifBoneNode(skelBytes, "TailBone01")) {
                            RE::NiPointer<RE::NiNode> demandedSkel;
                            RE::BSResource::ErrorCode demandErr{};
                            bool modelLoaded = false;
                            tailReady = DemandEngineSkeletonTailState(
                                rawSkel, demandedSkel, demandErr, modelLoaded);
                            if (!modelLoaded && hadLooseBefore) {
                                std::filesystem::path backupPath = overrideDiskPath;
                                backupPath += ".morwha_orig";
                                RollbackLooseSkeletonOverride(
                                    overrideDiskPath,
                                    std::filesystem::exists(backupPath, fsEc) && !fsEc);
                                MORWHA_LOG_ERROR(
                                    "ChildRaceCatalog: BSModelDB::Demand failed (err={}) on existing loose child skeleton '{}'; rolled back override",
                                    static_cast<std::uint32_t>(demandErr),
                                    skelVfs);
                                tailReady = false;
                            } else if (modelLoaded && !tailReady && demandedSkel &&
                                       AttachTailBoneChainInMemory(demandedSkel.get())) {
                                if (std::ranges::find(pinnedSkeletonPrototypes_, demandedSkel.get()) ==
                                    pinnedSkeletonPrototypes_.end()) {
                                    demandedSkel->IncRefCount();
                                    pinnedSkeletonPrototypes_.push_back(demandedSkel.get());
                                }
                                tailReady = true;
                                if (hadLooseBefore) {
                                    ++cachedTailSkelFiles;
                                }
                                MORWHA_LOG_INFO(
                                    "ChildRaceCatalog: Patched pre-cached BSModelDB child skeleton '{}' with TailBone01..05 in RAM",
                                    skelVfs);
                            } else if (tailReady && hadLooseBefore) {
                                ++cachedTailSkelFiles;
                            }
                        } else if (readOk && !overrideDiskPath.empty()) {
                            if (!loadedDonorBeastSkel[sexIdx]) {
                                loadedDonorBeastSkel[sexIdx] = true;
                                const std::string_view beastVfs =
                                    (sex == Foundation::Sex::Female)
                                        ? "meshes\\actors\\character\\character assets female\\skeletonbeast_female.nif"
                                        : "meshes\\actors\\character\\character assets\\skeletonbeast.nif";
                                (void)ReadVfsFileBytes(std::string(beastVfs), donorBeastSkelBytes[sexIdx]);
                            }

                            std::vector<std::uint8_t> splicedBytes;
                            const bool spliceOk =
                                Core::SpliceTailBonesIntoSkeletonNif(
                                    skelBytes, donorBeastSkelBytes[sexIdx], splicedBytes) &&
                                Core::HasNifBoneNode(splicedBytes, "TailBone01");

                            if (spliceOk) {
                                if (hadLooseBefore) {
                                    std::filesystem::path backupPath = overrideDiskPath;
                                    backupPath += ".morwha_orig";
                                    if (!std::filesystem::exists(backupPath, fsEc)) {
                                        std::filesystem::copy_file(
                                            overrideDiskPath,
                                            backupPath,
                                            std::filesystem::copy_options::skip_existing,
                                            fsEc);
                                    }
                                }

                                if (WriteAtomicFileBytes(overrideDiskPath, splicedBytes)) {
                                    RE::NiPointer<RE::NiNode> demandedSkel;
                                    RE::BSResource::ErrorCode demandErr{};
                                    bool modelLoaded = false;
                                    const bool engineHasTail = DemandEngineSkeletonTailState(
                                        rawSkel, demandedSkel, demandErr, modelLoaded);
                                    if (!modelLoaded) {
                                        RollbackLooseSkeletonOverride(overrideDiskPath, hadLooseBefore);
                                        MORWHA_LOG_ERROR(
                                            "ChildRaceCatalog: BSModelDB::Demand rejected spliced child skeleton '{}' (err={}) for {:08X} ('{}'); rolled back loose override",
                                            skelVfs,
                                            static_cast<std::uint32_t>(demandErr),
                                            race->GetFormID(),
                                            ownEdid);
                                    } else if (engineHasTail) {
                                        ++generatedTailSkelFiles;
                                        tailReady = true;
                                        MORWHA_LOG_INFO(
                                            "ChildRaceCatalog: Spliced TailBone01..05 into loose skeleton override '{}' (verified resident in BSModelDB)",
                                            skelVfs);
                                    } else if (demandedSkel && AttachTailBoneChainInMemory(demandedSkel.get())) {
                                        if (std::ranges::find(pinnedSkeletonPrototypes_, demandedSkel.get()) ==
                                            pinnedSkeletonPrototypes_.end()) {
                                            demandedSkel->IncRefCount();
                                            pinnedSkeletonPrototypes_.push_back(demandedSkel.get());
                                        }
                                        ++generatedTailSkelFiles;
                                        tailReady = true;
                                        MORWHA_LOG_INFO(
                                            "ChildRaceCatalog: Spliced TailBone01..05 into loose skeleton override '{}' and patched pre-cached BSModelDB prototype in RAM (zero-restart active)",
                                            skelVfs);
                                    } else {
                                        ++generatedTailSkelFiles;
                                        MORWHA_LOG_WARN(
                                            "ChildRaceCatalog: Wrote spliced child skeleton override '{}', but could not attach TailBone01..05 onto pre-cached BSModelDB prototype; animated child tails will activate on next game launch",
                                            skelVfs);
                                    }
                                } else {
                                    MORWHA_LOG_WARN(
                                        "ChildRaceCatalog: Failed writing loose child skeleton override '{}' for {:08X} ('{}'); keeping tail disabled",
                                        skelVfs,
                                        race->GetFormID(),
                                        ownEdid);
                                }
                            } else {
                                MORWHA_LOG_WARN(
                                    "ChildRaceCatalog: Failed splicing TailBone01..05 into child skeleton '{}' for {:08X} ('{}'); keeping tail disabled",
                                    skelVfs,
                                    race->GetFormID(),
                                    ownEdid);
                            }
                        }

                        skelTailCache.emplace(std::move(skelKey), tailReady);
                        info.hasTailBone01[sexIdx] = tailReady;
                    }
                }
            }

            if (!info.validForSex[0] && !info.validForSex[1]) {
                continue;
            }
            entries_.push_back(std::move(info));
        }

        std::ranges::sort(entries_, [](const IndexedChildRaceInfo& a, const IndexedChildRaceInfo& b) {
            return a.race->GetFormID() < b.race->GetFormID();
        });

        std::size_t manCount = 0u;
        std::size_t merCount = 0u;
        std::size_t beastCount = 0u;
        std::size_t dynTriCount = 0u;
        std::size_t tailRigCount = 0u;
        for (const auto& e : entries_) {
            if (e.macroGroup == Core::MortalMacroGroup::Man) ++manCount;
            else if (e.macroGroup == Core::MortalMacroGroup::Mer) ++merCount;
            else if (e.macroGroup == Core::MortalMacroGroup::Beast) ++beastCount;
            if (e.hasDynamicChargenTri[0] || e.hasDynamicChargenTri[1]) ++dynTriCount;
            if (e.hasTailBone01[0] || e.hasTailBone01[1]) ++tailRigCount;
        }

        initialized_ = true;
        MORWHA_LOG_INFO(
            "ChildRaceCatalog: Indexed {} mortal child race(s) (Man={}, Mer={}, Beast={}, dynamicChargenTri={}, tailBone01={}, tailSkelGen={}, tailSkelCached={})",
            entries_.size(),
            manCount,
            merCount,
            beastCount,
            dynTriCount,
            tailRigCount,
            generatedTailSkelFiles,
            cachedTailSkelFiles);
    }

    std::size_t ChildRaceCatalog::GetInstalledChildRaceCount() const noexcept {
        std::lock_guard lock(mutex_);
        return entries_.size();
    }

    std::vector<RE::TESRace*> ChildRaceCatalog::GetAllChildRaces() const {
        std::lock_guard lock(mutex_);
        std::vector<RE::TESRace*> out;
        out.reserve(entries_.size());
        for (const auto& e : entries_) {
            if (e.race) {
                out.push_back(e.race);
            }
        }
        return out;
    }

    std::vector<RE::TESRace*> ChildRaceCatalog::GetTailCapableChildRaces() const {
        std::lock_guard lock(mutex_);
        std::vector<RE::TESRace*> out;
        for (const auto& e : entries_) {
            if (e.race && (e.hasTailBone01[0] || e.hasTailBone01[1])) {
                out.push_back(e.race);
            }
        }
        return out;
    }

    bool ChildRaceCatalog::IsIndexedMortalChildRace(
        const RE::TESRace* race,
        Foundation::Sex sex) const noexcept {
        if (!race) {
            return false;
        }
        const auto sexIdx = static_cast<std::size_t>(sex);
        if (sexIdx >= 2u) {
            return false;
        }
        std::lock_guard lock(mutex_);
        for (const auto& e : entries_) {
            if (e.race == race) {
                return e.validForSex[sexIdx];
            }
        }
        return false;
    }

    bool ChildRaceCatalog::HasDynamicChargenTri(
        const RE::TESRace* race,
        Foundation::Sex sex) const noexcept {
        if (!race) {
            return false;
        }
        const auto sexIdx = static_cast<std::size_t>(sex);
        if (sexIdx >= 2u) {
            return false;
        }
        std::lock_guard lock(mutex_);
        for (const auto& e : entries_) {
            if (e.race == race) {
                return e.hasDynamicChargenTri[sexIdx];
            }
        }
        return false;
    }

    bool ChildRaceCatalog::HasTailBone01(
        const RE::TESRace* race,
        Foundation::Sex sex) const noexcept {
        if (!race) {
            return false;
        }
        const auto sexIdx = static_cast<std::size_t>(sex);
        if (sexIdx >= 2u) {
            return false;
        }
        std::lock_guard lock(mutex_);
        for (const auto& e : entries_) {
            if (e.race == race) {
                return e.hasTailBone01[sexIdx];
            }
        }
        return false;
    }

    void ChildRaceCatalog::NoteLiveTailBoneObserved(
        const RE::TESRace* race,
        Foundation::Sex sex) noexcept {
        if (!race) {
            return;
        }
        const auto sexIdx = static_cast<std::size_t>(sex);
        if (sexIdx >= 2u) {
            return;
        }
        std::lock_guard lock(mutex_);
        for (auto& e : entries_) {
            if (e.race == race) {
                e.hasTailBone01[sexIdx] = true;
                break;
            }
        }
    }

    RE::TESRace* ChildRaceCatalog::FindChildRaceForAdultAncestry(
        const RE::TESRace* adultRace,
        Foundation::Sex sex,
        Foundation::Seed64 seed) const {
        if (!adultRace) {
            return nullptr;
        }
        const auto sexIdx = static_cast<std::size_t>(sex);
        if (sexIdx >= 2u) {
            return nullptr;
        }

        const std::string ownStem = ClassifyAnyRaceStem(adultRace);
        std::string morphStem;
        if (!IsEffectiveChildRace(adultRace) && adultRace->morphRace) {
            morphStem = ClassifyAnyRaceStem(adultRace->morphRace);
        }

        std::lock_guard lock(mutex_);
        auto pickExactStem = [&](std::string_view stem) -> RE::TESRace* {
            if (stem.empty()) {
                return nullptr;
            }
            std::uint32_t maxRank = 0u;
            for (const auto& e : entries_) {
                if (e.validForSex[sexIdx] && e.canonicalStem == stem) {
                    maxRank = (std::max)(maxRank, e.loadOrderRank);
                }
            }
            std::vector<RE::TESRace*> exactMatches;
            for (const auto& e : entries_) {
                if (e.validForSex[sexIdx] && e.canonicalStem == stem && e.loadOrderRank == maxRank) {
                    exactMatches.push_back(e.race);
                }
            }
            if (exactMatches.empty()) {
                return nullptr;
            }
            const std::size_t pickIdx =
                static_cast<std::size_t>((seed.raw() ^ 0xC411D51B1146ull) % exactMatches.size());
            return exactMatches[pickIdx];
        };

        if (auto* direct = pickExactStem(ownStem)) {
            return direct;
        }
        if (!morphStem.empty() && morphStem != ownStem) {
            if (auto* viaMorph = pickExactStem(morphStem)) {
                return viaMorph;
            }
        }
        return nullptr;
    }

    RE::TESRace* ChildRaceCatalog::ResolveSingleChildRace(
        const RE::TESRace* adultOrChildRace,
        Foundation::Sex sex,
        Foundation::Seed64 seed,
        Core::MissingChildRaceReason* outMissingReason) const {
        if (outMissingReason) {
            *outMissingReason = Core::MissingChildRaceReason::None;
        }
        const auto sexIdx = static_cast<std::size_t>(sex);
        if (sexIdx >= 2u) {
            if (outMissingReason) {
                *outMissingReason = Core::MissingChildRaceReason::MissingHumanChildRace;
            }
            return nullptr;
        }

        std::lock_guard lock(mutex_);
        if (adultOrChildRace && IsEffectiveChildRace(adultOrChildRace)) {
            for (const auto& e : entries_) {
                if (e.race == adultOrChildRace && e.validForSex[sexIdx]) {
                    return e.race;
                }
            }
        }

        auto hasSexValidStem = [&](std::string_view candStem) noexcept {
            if (candStem.empty()) {
                return false;
            }
            for (const auto& e : entries_) {
                if (e.validForSex[sexIdx] && e.canonicalStem == candStem) {
                    return true;
                }
            }
            return false;
        };

        std::string stem = ClassifyAnyRaceStem(adultOrChildRace);
        const std::string_view rawEdid =
            (adultOrChildRace && adultOrChildRace->GetFormEditorID())
                ? adultOrChildRace->GetFormEditorID()
                : "";
        auto macroGroup = Core::ClassifyMortalMacroGroup(stem, rawEdid);

        // If an adult custom race has no dedicated child race for its own stem, resolve via its
        // morphRace stem (preserving exact beast family Khajiit vs Argonian and Mer/Man kin).
        if (adultOrChildRace && !IsEffectiveChildRace(adultOrChildRace) && !hasSexValidStem(stem)) {
            if (adultOrChildRace->morphRace) {
                const std::string morphStem = ClassifyAnyRaceStem(adultOrChildRace->morphRace);
                const std::string_view morphEdid =
                    adultOrChildRace->morphRace->GetFormEditorID()
                        ? adultOrChildRace->morphRace->GetFormEditorID()
                        : "";
                const auto morphGroup = Core::ClassifyMortalMacroGroup(morphStem, morphEdid);
                if (!morphStem.empty() &&
                    (hasSexValidStem(morphStem) || morphGroup == Core::MortalMacroGroup::Beast)) {
                    stem = morphStem;
                    macroGroup = morphGroup;
                }
            }
            if (macroGroup == Core::MortalMacroGroup::Other ||
                (macroGroup == Core::MortalMacroGroup::Beast && stem != "Khajiit" && stem != "Argonian")) {
                const auto rg = ResolveRaceGroup(adultOrChildRace);
                if (rg == Core::RaceGroup::Khajiit) {
                    stem = "Khajiit";
                    macroGroup = Core::MortalMacroGroup::Beast;
                } else if (rg == Core::RaceGroup::Argonian) {
                    stem = "Argonian";
                    macroGroup = Core::MortalMacroGroup::Beast;
                }
            }
        }
        if (stem.empty()) {
            stem = "Nord";
        }
        if (macroGroup == Core::MortalMacroGroup::Other) {
            macroGroup = Core::MortalMacroGroup::Man;
        }

        std::vector<const IndexedChildRaceInfo*> sexValid;
        std::vector<Core::ChildRaceCandidateView> views;
        sexValid.reserve(entries_.size());
        views.reserve(entries_.size());
        for (const auto& e : entries_) {
            if (!e.validForSex[sexIdx]) {
                continue;
            }
            sexValid.push_back(&e);
            views.push_back(Core::ChildRaceCandidateView{
                .canonicalStem = e.canonicalStem,
                .macroGroup = e.macroGroup,
                .loadOrderRank = e.loadOrderRank
            });
        }

        const auto res = Core::ResolveSingleJuvenileTargetRace(views, stem, macroGroup, seed);
        if (!res.ok || res.selectedCandidateIndex >= sexValid.size()) {
            if (outMissingReason) {
                *outMissingReason = res.missingReason;
            }
            return nullptr;
        }
        return sexValid[res.selectedCandidateIndex]->race;
    }

    RE::TESRace* ChildRaceCatalog::ResolveTwoDonorChildRace(
        const RE::TESRace* raceA,
        const RE::TESRace* raceB,
        RE::TESRace* explicitRaceOverride,
        Core::BeastChimeraTier effectiveChimeraTier,
        Foundation::Sex sex,
        Foundation::Seed64 seed,
        Core::InheritedParentSlot& outChosenParent,
        Core::MissingChildRaceReason* outMissingReason) const {
        if (outMissingReason) {
            *outMissingReason = Core::MissingChildRaceReason::None;
        }
        outChosenParent = Core::ChooseOffspringRaceParent(seed);

        if (explicitRaceOverride) {
            RE::TESRace* explicitChild =
                ResolveSingleChildRace(explicitRaceOverride, sex, seed, outMissingReason);
            if (!explicitChild) {
                return nullptr;
            }
            const std::string overStem = ClassifyAnyRaceStem(explicitChild);
            auto parentMatchesStem = [&](const RE::TESRace* parent) {
                if (!parent || overStem.empty()) {
                    return false;
                }
                if (ClassifyAnyRaceStem(parent) == overStem) {
                    return true;
                }
                if (!IsEffectiveChildRace(parent) && parent->morphRace &&
                    ClassifyAnyRaceStem(parent->morphRace) == overStem) {
                    return true;
                }
                return false;
            };
            const bool matchA = parentMatchesStem(raceA);
            const bool matchB = parentMatchesStem(raceB);
            if (matchA && !matchB) {
                outChosenParent = Core::InheritedParentSlot::ParentA;
            } else if (matchB && !matchA) {
                outChosenParent = Core::InheritedParentSlot::ParentB;
            }
            return explicitChild;
        }

        const auto sexIdx = static_cast<std::size_t>(sex);
        if (sexIdx >= 2u) {
            if (outMissingReason) {
                *outMissingReason = Core::MissingChildRaceReason::MissingHumanChildRace;
            }
            return nullptr;
        }

        std::lock_guard lock(mutex_);
        auto hasSexValidStem = [&](std::string_view candStem) noexcept {
            if (candStem.empty()) {
                return false;
            }
            for (const auto& e : entries_) {
                if (e.validForSex[sexIdx] && e.canonicalStem == candStem) {
                    return true;
                }
            }
            return false;
        };
        auto resolveParentStemAndGroup = [&](const RE::TESRace* parentRace,
                                             std::string& outStem,
                                             Core::MortalMacroGroup& outGroup) {
            outStem = ClassifyAnyRaceStem(parentRace);
            const std::string_view rawEdid =
                (parentRace && parentRace->GetFormEditorID()) ? parentRace->GetFormEditorID() : "";
            outGroup = Core::ClassifyMortalMacroGroup(outStem, rawEdid);
            if (parentRace && !IsEffectiveChildRace(parentRace) && !hasSexValidStem(outStem)) {
                if (parentRace->morphRace) {
                    const std::string morphStem = ClassifyAnyRaceStem(parentRace->morphRace);
                    const std::string_view morphEdid =
                        parentRace->morphRace->GetFormEditorID()
                            ? parentRace->morphRace->GetFormEditorID()
                            : "";
                    const auto morphGroup = Core::ClassifyMortalMacroGroup(morphStem, morphEdid);
                    if (!morphStem.empty() &&
                        (hasSexValidStem(morphStem) || morphGroup == Core::MortalMacroGroup::Beast)) {
                        outStem = morphStem;
                        outGroup = morphGroup;
                    }
                }
                if (outGroup == Core::MortalMacroGroup::Other ||
                    (outGroup == Core::MortalMacroGroup::Beast &&
                     outStem != "Khajiit" && outStem != "Argonian")) {
                    const auto rg = ResolveRaceGroup(parentRace);
                    if (rg == Core::RaceGroup::Khajiit) {
                        outStem = "Khajiit";
                        outGroup = Core::MortalMacroGroup::Beast;
                    } else if (rg == Core::RaceGroup::Argonian) {
                        outStem = "Argonian";
                        outGroup = Core::MortalMacroGroup::Beast;
                    }
                }
            }
            if (outStem.empty()) {
                outStem = "Nord";
            }
            if (outGroup == Core::MortalMacroGroup::Other) {
                outGroup = Core::MortalMacroGroup::Man;
            }
        };

        std::string stemA;
        std::string stemB;
        Core::MortalMacroGroup groupA = Core::MortalMacroGroup::Man;
        Core::MortalMacroGroup groupB = Core::MortalMacroGroup::Man;
        resolveParentStemAndGroup(raceA, stemA, groupA);
        resolveParentStemAndGroup(raceB, stemB, groupB);
        std::vector<const IndexedChildRaceInfo*> sexValid;
        std::vector<Core::ChildRaceCandidateView> views;
        sexValid.reserve(entries_.size());
        views.reserve(entries_.size());
        for (const auto& e : entries_) {
            if (!e.validForSex[sexIdx]) {
                continue;
            }
            sexValid.push_back(&e);
            views.push_back(Core::ChildRaceCandidateView{
                .canonicalStem = e.canonicalStem,
                .macroGroup = e.macroGroup,
                .loadOrderRank = e.loadOrderRank
            });
        }

        const auto res = Core::ResolveTwoDonorJuvenileTargetRace(
            views, stemA, groupA, stemB, groupB, effectiveChimeraTier, std::nullopt, seed);
        if (!res.ok || res.selectedCandidateIndex >= sexValid.size()) {
            if (outMissingReason) {
                *outMissingReason = res.missingReason;
            }
            return nullptr;
        }
        outChosenParent = res.chosenParentSlot;
        return sexValid[res.selectedCandidateIndex]->race;
    }

    std::string ChildRaceCatalog::ClassifyRaceAncestryStem(const RE::TESRace* race) const {
        if (!race) {
            return {};
        }
        {
            std::lock_guard lock(mutex_);
            for (const auto& e : entries_) {
                if (e.race == race && !e.canonicalStem.empty()) {
                    return e.canonicalStem;
                }
            }
        }
        return ClassifyAnyRaceStem(race);
    }

    RE::TESRace* ChildRaceCatalog::ResolveAdultRaceForChildRace(
        const RE::TESRace* childRace,
        Foundation::Sex sex,
        const RE::TESRace* optionalParentARace,
        const RE::TESRace* optionalParentBRace,
        Foundation::Seed64 seed) const {
        const std::string childStem = ClassifyRaceAncestryStem(childRace);
        const std::string stemA = ClassifyRaceAncestryStem(optionalParentARace);
        const std::string stemB = ClassifyRaceAncestryStem(optionalParentBRace);
        const std::string resolvedStem =
            Core::ResolveAdultAncestryStem(childStem, stemA, stemB, seed);

        auto tryMatchEmbeddedStandardStem = [](std::string_view rawEdid) -> std::string_view {
            if (rawEdid.empty()) {
                return {};
            }
            std::string low;
            low.reserve(rawEdid.size());
            for (const unsigned char ch : rawEdid) {
                if (std::isalnum(ch)) {
                    low.push_back(static_cast<char>(std::tolower(ch)));
                }
            }
            if (low.find("khajiit") != std::string::npos) return "Khajiit";
            if (low.find("argonian") != std::string::npos || low.find("saxhleel") != std::string::npos) return "Argonian";
            if (low.find("highelf") != std::string::npos || low.find("altmer") != std::string::npos) return "Altmer";
            if (low.find("darkelf") != std::string::npos || low.find("dunmer") != std::string::npos) return "Dunmer";
            if (low.find("woodelf") != std::string::npos || low.find("bosmer") != std::string::npos) return "Bosmer";
            if (low.find("orsimer") != std::string::npos || low.find("orc") != std::string::npos) return "Orsimer";
            if (low.find("redguard") != std::string::npos) return "Redguard";
            if (low.find("breton") != std::string::npos) return "Breton";
            if (low.find("imperial") != std::string::npos) return "Imperial";
            if (low.find("nord") != std::string::npos) return "Nord";
            return {};
        };

        auto tryMatchParentRace = [&](const RE::TESRace* parentRace) -> RE::TESRace* {
            if (!parentRace) {
                return nullptr;
            }
            RE::TESRace* unwrapped = UnwrapToPlayableSynthesisRace(
                const_cast<RE::TESRace*>(parentRace), sex, /*allowChildRace=*/false);
            if (!unwrapped) {
                return nullptr;
            }
            if (ClassifyAnyRaceStem(unwrapped) == resolvedStem) {
                return unwrapped;
            }
            // Custom playable subraces (which had no dedicated custom child race and grew through
            // their morphRace's or embedded ancestry's standard child race) match via morphRace
            // stem, embedded EditorID ancestry stem, or beast RaceGroup.
            if (unwrapped->morphRace && ClassifyAnyRaceStem(unwrapped->morphRace) == resolvedStem) {
                return unwrapped;
            }
            if (const char* edid = unwrapped->GetFormEditorID();
                edid && tryMatchEmbeddedStandardStem(edid) == resolvedStem) {
                return unwrapped;
            }
            if (resolvedStem == "Khajiit" && ResolveRaceGroup(unwrapped) == Core::RaceGroup::Khajiit) {
                return unwrapped;
            }
            if (resolvedStem == "Argonian" && ResolveRaceGroup(unwrapped) == Core::RaceGroup::Argonian) {
                return unwrapped;
            }
            return nullptr;
        };

        // Prefer matching parent adult race (preserves custom playable adult races of the same stem).
        const bool checkAFirst =
            (Core::ChooseOffspringRaceParent(seed) == Core::InheritedParentSlot::ParentA);
        if (auto* firstHit = tryMatchParentRace(checkAFirst ? optionalParentARace : optionalParentBRace)) {
            return firstHit;
        }
        if (auto* secondHit = tryMatchParentRace(checkAFirst ? optionalParentBRace : optionalParentARace)) {
            return secondHit;
        }

        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        if (dataHandler) {
            if (const std::uint32_t skyrimAdultId =
                    Core::CanonicalAdultSkyrimRaceLocalId(resolvedStem);
                skyrimAdultId != 0u) {
                if (auto* vanillaAdult =
                        dataHandler->LookupForm<RE::TESRace>(skyrimAdultId, "Skyrim.esm")) {
                    if (auto* unwrapped = UnwrapToPlayableSynthesisRace(
                            vanillaAdult, sex, /*allowChildRace=*/false)) {
                        return unwrapped;
                    }
                }
            }

            // Custom/modded stem: search loaded playable non-child FaceGen races matching the stem.
            RE::TESRace* bestCustom = nullptr;
            std::uint32_t bestRank = 0u;
            for (auto* cand : dataHandler->GetFormArray<RE::TESRace>()) {
                if (!cand || cand->IsDeleted() || IsEffectiveChildRace(cand)) {
                    continue;
                }
                if (!cand->data.flags.all(RE::RACE_DATA::Flag::kPlayable) ||
                    !cand->data.flags.all(RE::RACE_DATA::Flag::kFaceGenHead)) {
                    continue;
                }
                const std::string_view candEdid = cand->GetFormEditorID() ? cand->GetFormEditorID() : "";
                if (IsExcludedNonMortalChildEdid(candEdid)) {
                    continue;
                }
                if (ClassifyAnyRaceStem(cand) != resolvedStem) {
                    continue;
                }
                auto* unwrapped = UnwrapToPlayableSynthesisRace(cand, sex, /*allowChildRace=*/false);
                if (!unwrapped) {
                    continue;
                }
                const std::uint32_t rank = ComputeRaceLoadOrderRank(unwrapped);
                if (!bestCustom || rank >= bestRank) {
                    bestCustom = unwrapped;
                    bestRank = rank;
                }
            }
            if (bestCustom) {
                return bestCustom;
            }

            if (auto* nord = dataHandler->LookupForm<RE::TESRace>(0x013746u, "Skyrim.esm")) {
                return UnwrapToPlayableSynthesisRace(nord, sex, /*allowChildRace=*/false);
            }
        }
        return nullptr;
    }

    std::string ChildRaceCatalog::FormatMissingChildPackMessage(
        Core::MissingChildRaceReason reason) {
        switch (reason) {
        case Core::MissingChildRaceReason::MissingMerChildPack:
            return "MORWHA Kid: No Elven/Orc child race pack installed. Install 'Kidmer - Adoptable Elf Children' (Vanilla/TK) or 'RS Elven and Beast Children' (RS Children) to spawn pure Mer/Orc young children.";
        case Core::MissingChildRaceReason::MissingBeastChildPack:
            return "MORWHA Kid: No Khajiit/Argonian child race pack installed. Install 'BeastHHBB - Adoptable Beast Children' (Vanilla/TK) or 'RS Elven and Beast Children' (RS Children) to spawn Beast young children.";
        case Core::MissingChildRaceReason::MissingHumanChildRace:
            return "MORWHA Kid: No playable mortal child races with valid FaceGen headparts were found in the active load order.";
        case Core::MissingChildRaceReason::None:
            break;
        }
        return {};
    }

    std::string ChildRaceCatalog::FormatStatusSummary() const {
        std::lock_guard lock(mutex_);
        std::size_t manCount = 0u, merCount = 0u, beastCount = 0u, dynTri = 0u, tailRig = 0u;
        for (const auto& e : entries_) {
            if (e.macroGroup == Core::MortalMacroGroup::Man) ++manCount;
            else if (e.macroGroup == Core::MortalMacroGroup::Mer) ++merCount;
            else if (e.macroGroup == Core::MortalMacroGroup::Beast) ++beastCount;
            if (e.hasDynamicChargenTri[0] || e.hasDynamicChargenTri[1]) ++dynTri;
            if (e.hasTailBone01[0] || e.hasTailBone01[1]) ++tailRig;
        }
        return std::format(
            "childRaces={} (Man={}, Mer={}, Beast={}, dynamicTri={}, tailBone01={})",
            entries_.size(),
            manCount,
            merCount,
            beastCount,
            dynTri,
            tailRig);
    }

    std::string ChildRaceCatalog::DumpDiagnosticSummaryJson() const {
        std::lock_guard lock(mutex_);
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& e : entries_) {
            arr.push_back(nlohmann::json{
                { "formId", e.race ? std::format("{:08X}", e.race->GetFormID()) : "" },
                { "editorId", e.editorId },
                { "sourcePlugin", e.sourcePlugin },
                { "canonicalStem", e.canonicalStem },
                { "macroGroup", MacroGroupLabel(e.macroGroup) },
                { "validMale", e.validForSex[0] },
                { "validFemale", e.validForSex[1] },
                { "dynamicChargenTriMale", e.hasDynamicChargenTri[0] },
                { "dynamicChargenTriFemale", e.hasDynamicChargenTri[1] },
                { "tailBone01Male", e.hasTailBone01[0] },
                { "tailBone01Female", e.hasTailBone01[1] }
            });
        }
        nlohmann::json root{
            { "initialized", initialized_ },
            { "installedChildRaceCount", entries_.size() },
            { "entries", std::move(arr) }
        };
        return root.dump(2);
    }

}  // namespace MORWHA::Engine
