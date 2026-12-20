#include "morwha/engine/HybridChildSkinSupport.h"

#include "morwha/engine/HeadPartPoolIndexer.h"
#include "morwha/engine/TesNpcHydrator.h"
#include "morwha/engine/VfsAssetReader.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <format>
#include <fstream>
#include <thread>
#include <vector>

namespace MORWHA::Engine {

    namespace {

        constexpr std::string_view kGeneratedRelDir = "Actors\\Character\\MORWHA\\Generated\\";
        constexpr std::string_view kGeneratedDiskDir = "Data/Textures/Actors/Character/MORWHA/Generated";
        constexpr std::uint32_t kNordRaceChildFormId = 0x02C65Bu;

        [[nodiscard]] std::string ToLowerAscii(std::string_view sv) {
            std::string out;
            out.reserve(sv.size());
            for (const unsigned char ch : sv) {
                out.push_back(static_cast<char>(std::tolower(ch)));
            }
            return out;
        }

        [[nodiscard]] std::string StripTexturesPrefix(std::string_view raw) {
            while (!raw.empty() &&
                   (raw.front() == '\\' || raw.front() == '/' || raw.front() == ' ')) {
                raw.remove_prefix(1u);
            }
            std::string norm;
            norm.reserve(raw.size());
            for (const char ch : raw) {
                norm.push_back((ch == '/') ? '\\' : ch);
            }
            const std::string low = ToLowerAscii(norm);
            if (low.starts_with("data\\")) {
                norm.erase(0u, 5u);
            }
            const std::string low2 = ToLowerAscii(norm);
            if (low2.starts_with("textures\\")) {
                norm.erase(0u, 9u);
            }
            return norm;
        }

        [[nodiscard]] bool VfsTextureExists(std::string_view relTexPath) {
            if (relTexPath.empty()) {
                return false;
            }
            std::array<std::uint8_t, 16u> hdr{};
            std::size_t bytesRead = 0u, totalBytes = 0u;
            return ReadVfsFileHeaderAndTotalSize(
                       BuildTextureVfsPath(relTexPath), hdr, bytesRead, totalBytes) &&
                   totalBytes >= 128u;
        }

        void FnvMixBytes(std::uint64_t& h, const void* data, std::size_t len) noexcept {
            const auto* p = static_cast<const std::uint8_t*>(data);
            for (std::size_t i = 0u; i < len; ++i) {
                h ^= p[i];
                h *= 0x100000001B3ull;
            }
        }

        void FnvMixString(std::uint64_t& h, std::string_view s) noexcept {
            FnvMixBytes(h, s.data(), s.size());
            const std::uint8_t sep = 0xFFu;
            FnvMixBytes(h, &sep, 1u);
        }

        [[nodiscard]] std::string_view ChildSlotTag(ChildSkinSurfaceSlot slot) noexcept {
            if (slot == ChildSkinSurfaceSlot::Face) {
                return "face";
            }
            return (slot == ChildSkinSurfaceSlot::Body) ? "body" : "hands";
        }

        struct ChildTexProbe {
            bool exists{ false };
            std::uint32_t topWidth{ 0 };
            std::uint32_t topHeight{ 0 };
            std::uint64_t headerHash{ 0 };
        };

        [[nodiscard]] ChildTexProbe ProbeChildTexture(std::string_view relTexPath) {
            ChildTexProbe meta{};
            if (relTexPath.empty()) {
                return meta;
            }
            std::array<std::uint8_t, 148u> hdr{};
            std::size_t readBytes = 0u, totalBytes = 0u;
            if (ReadVfsFileHeaderAndTotalSize(
                    BuildTextureVfsPath(relTexPath), hdr, readBytes, totalBytes) &&
                readBytes >= 128u && totalBytes >= 128u) {
                std::uint64_t h = 0xCBF29CE484222325ull;
                FnvMixBytes(h, &totalBytes, sizeof(totalBytes));
                FnvMixBytes(h, hdr.data(), readBytes);
                meta.headerHash = h;

                Core::DdsSlicePlan plan{};
                if (Core::PlanDdsSlice(
                        std::span<const std::uint8_t>(hdr.data(), readBytes),
                        totalBytes,
                        plan,
                        4096u)) {
                    meta.exists = true;
                    meta.topWidth = plan.topWidth;
                    meta.topHeight = plan.topHeight;
                }
            }
            return meta;
        }

        [[nodiscard]] bool DecodeVfsTexOrSolid(
            std::string_view relTexPath,
            std::uint32_t width,
            std::uint32_t height,
            std::array<std::uint8_t, 4> fallbackRgba,
            std::vector<std::uint8_t>& outRgba) {
            if (!relTexPath.empty()) {
                const std::string vfsPath = BuildTextureVfsPath(relTexPath);
                std::array<std::uint8_t, 148u> hdr{};
                std::size_t hdrRead = 0u, totalBytes = 0u;
                if (ReadVfsFileHeaderAndTotalSize(vfsPath, hdr, hdrRead, totalBytes) &&
                    hdrRead >= 128u) {
                    Core::DdsSlicePlan plan{};
                    if (Core::PlanDdsSlice(
                            std::span<const std::uint8_t>(hdr.data(), hdrRead),
                            totalBytes,
                            plan,
                            width)) {
                        std::vector<std::uint8_t> slice;
                        if (ReadVfsFileSlice(vfsPath, plan.fileByteOffset, plan.sliceByteSize, slice) &&
                            Core::DecodeDdsSliceRgba(plan, slice, width, height, outRgba)) {
                            return true;
                        }
                    }
                }
            }
            const std::size_t pxCount = static_cast<std::size_t>(width) * height;
            outRgba.resize(pxCount * 4u);
            for (std::size_t i = 0u; i < pxCount; ++i) {
                std::memcpy(outRgba.data() + i * 4u, fallbackRgba.data(), 4u);
            }
            return false;
        }

        [[nodiscard]] bool WriteAtomicDds(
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

        void ParallelSliceRunner(
            std::uint32_t totalItems,
            const std::function<void(std::uint32_t, std::uint32_t)>& body) {
            if (totalItems == 0u) {
                return;
            }
            const std::uint32_t maxWorkers =
                (std::min)(8u, (std::max)(1u, std::thread::hardware_concurrency()));
            if (maxWorkers <= 1u || totalItems < 16u) {
                body(0u, totalItems);
                return;
            }
            const std::uint32_t chunk =
                (std::max)(4u, (totalItems + maxWorkers * 2u - 1u) / (maxWorkers * 2u));
            std::atomic<std::uint32_t> next{ 0u };
            std::vector<std::jthread> workers;
            workers.reserve(maxWorkers);
            for (std::uint32_t w = 0u; w < maxWorkers; ++w) {
                workers.emplace_back([&]() {
                    while (true) {
                        const std::uint32_t b = next.fetch_add(chunk);
                        if (b >= totalItems) {
                            break;
                        }
                        body(b, (std::min)(totalItems, b + chunk));
                    }
                });
            }
        }

    }  // namespace

    void DiscoverChildHumanoidBaseSkinPaths(std::array<ChildSexBasePaths, 2>& outPaths) {
        outPaths[0] = ChildSexBasePaths{};
        outPaths[1] = ChildSexBasePaths{};

        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        if (!dataHandler) {
            return;
        }
        auto* childRace = dataHandler->LookupForm<RE::TESRace>(kNordRaceChildFormId, "Skyrim.esm");

        auto extractFromTxst = [](RE::BGSTextureSet* txst,
                                  ChildSurfaceSourcePaths& out,
                                  bool& outUsesMsn,
                                  bool& outSawTxst) {
            if (!txst) {
                return;
            }
            outSawTxst = true;
            outUsesMsn = txst->flags.all(RE::BGSTextureSet::Flag::kHasModelSpaceNormalMap);
            auto pull = [&](RE::BSTextureSet::Texture slot, std::string& dst) {
                if (const char* p = txst->GetTexturePath(slot); p && p[0] != '\0') {
                    std::string clean = StripTexturesPrefix(p);
                    if (VfsTextureExists(clean)) {
                        dst = std::move(clean);
                    }
                }
            };
            pull(RE::BSTextureSet::Texture::kDiffuse, out.diffuseRel);
            pull(RE::BSTextureSet::Texture::kNormal, out.normalRel);
            pull(RE::BSTextureSet::Texture::kSubsurfaceTint, out.subsurfRel);
            pull(RE::BSTextureSet::Texture::kSpecular, out.specRel);
            pull(RE::BSTextureSet::Texture::kDetailMap, out.detailRel);
        };

        const auto& poolIndexer = HeadPartPoolIndexer::GetSingleton();
        for (const auto sex : { Foundation::Sex::Male, Foundation::Sex::Female }) {
            const auto sexIdx = static_cast<std::size_t>(sex);
            const auto reSex = (sex == Foundation::Sex::Female) ? RE::SEXES::kFemale : RE::SEXES::kMale;
            const bool fem = (sex == Foundation::Sex::Female);
            auto& dst = outPaths[sexIdx];

            std::string headModelRel = "Actors\\Character\\Character Assets\\ChildHead.nif";
            std::string bodyModelRel = "Actors\\Character\\Character Assets\\ChildBody.nif";
            bool sawFaceTxst = false, sawBodyTxst = false, sawHandsTxst = false;

            if (childRace) {
                if (poolIndexer.IsBuilt()) {
                    const auto prefTopo = poolIndexer.SelectPreferredTopology(childRace, sex);
                    if (const auto* pool = poolIndexer.GetPool(childRace, sex, prefTopo);
                        pool && pool->primaryFace && pool->primaryFace->model.c_str() &&
                        pool->primaryFace->model.c_str()[0] != '\0') {
                        headModelRel = pool->primaryFace->model.c_str();
                    }
                }
                if (const auto* fr = ResolveRaceFaceRelatedData(childRace, sex)) {
                    extractFromTxst(
                        fr->defaultFaceDetailsTextureSet,
                        dst.face,
                        dst.faceUsesModelSpaceNormals,
                        sawFaceTxst);
                }
                if (childRace->skin) {
                    for (auto* arma : childRace->skin->armorAddons) {
                        if (!arma || !IsArmaValidForRaceSafe(arma, childRace)) {
                            continue;
                        }
                        if (arma->HasPartOf(RE::BGSBipedObjectForm::BipedObjectSlot::kBody)) {
                            if (const char* m = arma->bipedModels[reSex].GetModel(); m && m[0] != '\0') {
                                bodyModelRel = m;
                            }
                            if (dst.body.diffuseRel.empty()) {
                                extractFromTxst(
                                    arma->skinTextures[reSex],
                                    dst.body,
                                    dst.bodyUsesModelSpaceNormals,
                                    sawBodyTxst);
                            }
                        }
                        if (arma->HasPartOf(RE::BGSBipedObjectForm::BipedObjectSlot::kHands) &&
                            dst.hands.diffuseRel.empty()) {
                            extractFromTxst(
                                arma->skinTextures[reSex],
                                dst.hands,
                                dst.handsUsesModelSpaceNormals,
                                sawHandsTxst);
                        }
                    }
                }
            }

            std::vector<std::uint8_t> headNifBytes, bodyNifBytes;
            (void)ReadVfsFileBytes(BuildMeshVfsPath(headModelRel), headNifBytes);
            (void)ReadVfsFileBytes(BuildMeshVfsPath(bodyModelRel), bodyNifBytes);
            dst.uvFamily = Core::ClassifyChildSkinUvFamily(headNifBytes, bodyNifBytes);

            const bool defaultMsn = (dst.uvFamily == Core::ChildSkinUvFamily::ChildRsc);
            if (!sawFaceTxst) dst.faceUsesModelSpaceNormals = defaultMsn;
            if (!sawBodyTxst) dst.bodyUsesModelSpaceNormals = defaultMsn;
            if (!sawHandsTxst) dst.handsUsesModelSpaceNormals = defaultMsn;

            // Vanilla / Simple / TK Children fallbacks (shared MaleChild tangent-space normals + FemaleChild diffuse).
            auto tryFillTex = [](std::string& slotPath, std::string_view cand) {
                if (slotPath.empty() && VfsTextureExists(cand)) {
                    slotPath = std::string(cand);
                }
            };
            if (dst.uvFamily == Core::ChildSkinUvFamily::ChildVanilla) {
                tryFillTex(dst.face.diffuseRel, "Actors\\Character\\MaleChild\\HeadHuman.dds");
                tryFillTex(dst.face.normalRel, "Actors\\Character\\MaleChild\\HeadHuman_n.dds");
                tryFillTex(dst.face.subsurfRel, "Actors\\Character\\MaleChild\\HeadHuman_sk.dds");

                tryFillTex(
                    dst.body.diffuseRel,
                    fem ? "Actors\\Character\\FemaleChild\\UpperBodyFemale.dds"
                        : "Actors\\Character\\MaleChild\\UpperBodyMale.dds");
                tryFillTex(dst.body.normalRel, "Actors\\Character\\MaleChild\\UpperBodyMale_n.dds");
                tryFillTex(dst.body.subsurfRel, "Actors\\Character\\MaleChild\\UpperBodyMale_sk.dds");

                tryFillTex(dst.hands.diffuseRel, "Actors\\Character\\MaleChild\\HandMale.dds");
                tryFillTex(dst.hands.normalRel, "Actors\\Character\\MaleChild\\HandMale_n.dds");
                tryFillTex(dst.hands.subsurfRel, "Actors\\Character\\MaleChild\\HandMale_sk.dds");
            } else {
                // RS Children fallbacks if an addon omitted a secondary map on a custom TXST.
                tryFillTex(dst.face.diffuseRel, "Actors\\Character\\Ranaline\\Children\\Female\\HeadHuman.dds");
                tryFillTex(dst.face.normalRel, "Actors\\Character\\Ranaline\\Children\\Female\\HeadHuman_msn.dds");
                tryFillTex(dst.face.subsurfRel, "Actors\\Character\\Ranaline\\Children\\Female\\HeadHuman_sk.dds");
                tryFillTex(dst.face.specRel, "Actors\\Character\\Ranaline\\Children\\Female\\HeadHuman_s.dds");
            }
            tryFillTex(dst.face.detailRel, "Actors\\Character\\Male\\BlankDetailmap.dds");

            // Infer normal-map space from actual resolved normal filename suffix if TXST flags were ambiguous.
            auto syncMsnFlagWithNormalPath = [](const std::string& normRel, bool& ioMsn) {
                if (!normRel.empty()) {
                    const std::string low = ToLowerAscii(normRel);
                    if (low.ends_with("_msn.dds")) ioMsn = true;
                    else if (low.ends_with("_n.dds")) ioMsn = false;
                }
            };
            syncMsnFlagWithNormalPath(dst.face.normalRel, dst.faceUsesModelSpaceNormals);
            syncMsnFlagWithNormalPath(dst.body.normalRel, dst.bodyUsesModelSpaceNormals);
            syncMsnFlagWithNormalPath(dst.hands.normalRel, dst.handsUsesModelSpaceNormals);

            dst.valid = !dst.face.diffuseRel.empty() &&
                        !dst.body.diffuseRel.empty() &&
                        !dst.hands.diffuseRel.empty();
        }
    }

    std::filesystem::path FindChildHybridStencilPath(
        const std::unordered_set<std::string>& availableStencilFiles,
        Core::ChildSkinUvFamily uvFamily,
        Foundation::Sex sex,
        ChildSkinSurfaceSlot slot,
        Core::HybridStencilKind kind) {
        const std::string_view kindStem = Core::HybridStencilKindStem(kind);
        const std::string_view slotTag = ChildSlotTag(slot);
        std::string filename;
        if (uvFamily == Core::ChildSkinUvFamily::ChildRsc) {
            if (slot == ChildSkinSurfaceSlot::Body) {
                const char sexCh = (sex == Foundation::Sex::Female) ? 'f' : 'm';
                filename = std::format("hum_child_rsc_{}_body_{}.mrst", sexCh, kindStem);
            } else {
                filename = std::format("hum_child_rsc_{}_{}.mrst", slotTag, kindStem);
            }
        } else {
            filename = std::format("hum_child_van_{}_{}.mrst", slotTag, kindStem);
        }
        if (!availableStencilFiles.contains(ToLowerAscii(filename))) {
            return {};
        }
        return std::filesystem::path(Core::kDefaultHybridStencilsDir) / filename;
    }

    bool IsChildHybridCoatGroupReady(
        const std::array<ChildSexBasePaths, 2>& childBasePaths,
        const std::unordered_set<std::string>& availableStencilFiles,
        Core::HybridCoatGroup group,
        Foundation::Sex sex) noexcept {
        if (group != Core::HybridCoatGroup::HumanoidKhajiitFur &&
            group != Core::HybridCoatGroup::HumanoidArgonianLizard) {
            return false;
        }
        const auto sexIdx = static_cast<std::size_t>(sex);
        if (sexIdx >= 2u || !childBasePaths[sexIdx].valid) {
            return false;
        }
        const auto sampleKind = (group == Core::HybridCoatGroup::HumanoidKhajiitFur)
            ? Core::HybridStencilKind::FurTabby
            : Core::HybridStencilKind::LizardPebble;
        const auto uvFam = childBasePaths[sexIdx].uvFamily;
        return !FindChildHybridStencilPath(availableStencilFiles, uvFam, sex, ChildSkinSurfaceSlot::Face, sampleKind).empty() &&
               !FindChildHybridStencilPath(availableStencilFiles, uvFam, sex, ChildSkinSurfaceSlot::Body, sampleKind).empty() &&
               !FindChildHybridStencilPath(availableStencilFiles, uvFam, sex, ChildSkinSurfaceSlot::Hands, sampleKind).empty();
    }

    std::string MakeChildCoatSlotCacheKey(
        std::string_view coatId,
        Foundation::Sex sex,
        ChildSkinSurfaceSlot slot,
        State::GeneratedSkinResolution mode) {
        return std::format(
            "child_{}_{}_{}_{}",
            coatId,
            (sex == Foundation::Sex::Female) ? 'f' : 'm',
            ChildSlotTag(slot),
            State::GeneratedSkinResolutionToString(mode));
    }

    std::string MakeChildArchetypeCacheKey(
        std::string_view coatId,
        Foundation::Sex sex,
        State::GeneratedSkinResolution mode) {
        return std::format(
            "Child_{}_{}_{}",
            coatId,
            (sex == Foundation::Sex::Female) ? 'F' : 'M',
            State::GeneratedSkinResolutionToString(mode));
    }

    bool PrewarmChildSurfaceSlotMaps(
        const std::array<ChildSexBasePaths, 2>& childBasePaths,
        const std::unordered_set<std::string>& availableStencilFiles,
        Foundation::Sex sex,
        ChildSkinSurfaceSlot slot,
        std::span<const Core::HybridCoatDescriptor* const> coats,
        State::GeneratedSkinResolution resolutionMode,
        std::uint32_t cacheFormatVersion,
        std::unordered_map<std::string, std::string>& ioCacheFingerprints,
        bool& ioCacheDirty,
        std::unordered_map<std::string, ChildGeneratedPartPaths>& ioGeneratedChildSlotPaths,
        std::size_t& ioGeneratedFiles,
        std::size_t& ioCachedFiles) {
        const auto sexIdx = static_cast<std::size_t>(sex);
        if (coats.empty() || sexIdx >= 2u || !childBasePaths[sexIdx].valid) {
            return false;
        }
        const auto& base = childBasePaths[sexIdx];
        const ChildSurfaceSourcePaths& srcPaths =
            (slot == ChildSkinSurfaceSlot::Face)
                ? base.face
                : ((slot == ChildSkinSurfaceSlot::Body) ? base.body : base.hands);
        const bool usesMsn =
            (slot == ChildSkinSurfaceSlot::Face)
                ? base.faceUsesModelSpaceNormals
                : ((slot == ChildSkinSurfaceSlot::Body)
                       ? base.bodyUsesModelSpaceNormals
                       : base.handsUsesModelSpaceNormals);

        const ChildTexProbe diffMeta = ProbeChildTexture(srcPaths.diffuseRel);
        if (!diffMeta.exists) {
            return false;
        }
        const ChildTexProbe normMeta = ProbeChildTexture(srcPaths.normalRel);
        const ChildTexProbe specMeta = usesMsn ? ProbeChildTexture(srcPaths.specRel) : ChildTexProbe{};
        const ChildTexProbe skMeta = ProbeChildTexture(srcPaths.subsurfRel);

        const std::uint32_t maxCap = State::MaxDimensionForSkinResolution(resolutionMode);
        const std::uint32_t defaultStencilDim = (slot == ChildSkinSurfaceSlot::Body) ? 2048u : 1024u;
        const auto diffDims = Core::ResolveHybridSkinDimensions(
            diffMeta.topWidth, diffMeta.topHeight, defaultStencilDim, maxCap);
        const std::uint32_t reliefFallbackDim = (std::min)(diffDims.width, defaultStencilDim);
        const auto normDims = Core::ResolveHybridSkinDimensions(
            normMeta.topWidth, normMeta.topHeight, reliefFallbackDim, maxCap);
        const auto specDims = Core::ResolveHybridSkinDimensions(
            specMeta.topWidth, specMeta.topHeight, reliefFallbackDim, maxCap);
        const auto skDims = Core::ResolveHybridSkinDimensions(
            skMeta.topWidth, skMeta.topHeight, reliefFallbackDim, maxCap);

        const std::string_view sexStr = (sex == Foundation::Sex::Female) ? "f" : "m";
        const std::string_view uvStem = Core::ChildSkinUvFamilyStem(base.uvFamily);
        const std::string slotUvStr = std::format("child_{}_{}", uvStem, ChildSlotTag(slot));
        const std::string_view normSuffix = usesMsn ? "msn" : "n";

        auto isFileCached = [&](const std::string& stem,
                                const std::string& fpHex,
                                const std::filesystem::path& diskPath) noexcept {
            const auto it = ioCacheFingerprints.find(stem);
            if (it == ioCacheFingerprints.end() || it->second != fpHex) {
                return false;
            }
            std::error_code ec;
            return std::filesystem::is_regular_file(diskPath, ec) &&
                   std::filesystem::file_size(diskPath, ec) > 148u;
        };

        auto makeMapFp = [&](const Core::SkinMapDimensions& dims,
                             std::uintmax_t stBytes,
                             std::string_view srcRel,
                             const ChildTexProbe& meta,
                             const float* extraFloat) {
            std::uint64_t fp = 0xCBF29CE484222325ull;
            FnvMixBytes(fp, &cacheFormatVersion, sizeof(cacheFormatVersion));
            const std::uint8_t msnByte = usesMsn ? 1u : 0u;
            FnvMixBytes(fp, &msnByte, 1u);
            FnvMixBytes(fp, &dims.width, sizeof(dims.width));
            FnvMixBytes(fp, &dims.height, sizeof(dims.height));
            FnvMixBytes(fp, &stBytes, sizeof(stBytes));
            if (extraFloat) {
                FnvMixBytes(fp, extraFloat, sizeof(*extraFloat));
            }
            FnvMixString(fp, ToLowerAscii(srcRel));
            FnvMixBytes(fp, &meta.headerHash, sizeof(meta.headerHash));
            return std::format("{:016X}", fp);
        };

        struct CoatTask {
            const Core::HybridCoatDescriptor* coat{ nullptr };
            std::string stem{}, relPath{}, fpHex{};
            std::filesystem::path diskPath{};
            bool cached{ false };
        };
        struct Batch {
            Core::HybridStencilKind kind{};
            std::filesystem::path stencilFile{};
            std::string normStem{}, normRel{}, normFp{};
            std::filesystem::path normDisk{};
            bool normCached{ false };

            std::string specStem{}, specRel{}, specFp{};
            std::filesystem::path specDisk{};
            bool specCached{ true };

            std::string skStem{}, skRel{}, skFp{};
            std::filesystem::path skDisk{};
            float skKeep{ 0.10f };
            bool skCached{ false };

            std::vector<CoatTask> coatTasks{};
        };

        std::vector<Batch> batches;
        bool needBaseDiff = false, needBaseNorm = false, needBaseSpec = false, needBaseSk = false;

        for (const auto kind : {
                 Core::HybridStencilKind::FurTabby,
                 Core::HybridStencilKind::FurSpotted,
                 Core::HybridStencilKind::LizardPebble,
                 Core::HybridStencilKind::LizardKeeled }) {
            std::vector<const Core::HybridCoatDescriptor*> matchingCoats;
            for (const auto* c : coats) {
                if (c && c->stencilKind == kind) {
                    matchingCoats.push_back(c);
                }
            }
            if (matchingCoats.empty()) {
                continue;
            }
            const auto stFile =
                FindChildHybridStencilPath(availableStencilFiles, base.uvFamily, sex, slot, kind);
            std::error_code ec;
            const auto stSize = stFile.empty() ? 0u : std::filesystem::file_size(stFile, ec);
            if (stFile.empty() || ec || stSize < 40u) {
                continue;
            }

            Batch b{};
            b.kind = kind;
            b.stencilFile = stFile;
            const std::string_view kindStem = Core::HybridStencilKindStem(kind);

            b.normStem = std::format(
                "relief_hum_{}_{}_{}_{}_{}", sexStr, slotUvStr, kindStem, normDims.width, normSuffix);
            b.normRel = std::string(kGeneratedRelDir) + b.normStem + ".dds";
            b.normDisk = std::filesystem::path(kGeneratedDiskDir) / (b.normStem + ".dds");
            b.normFp = makeMapFp(normDims, stSize, srcPaths.normalRel, normMeta, nullptr);
            b.normCached = isFileCached(b.normStem, b.normFp, b.normDisk);
            if (!b.normCached) needBaseNorm = true; else ++ioCachedFiles;

            if (usesMsn) {
                b.specStem = std::format(
                    "relief_hum_{}_{}_{}_{}_s", sexStr, slotUvStr, kindStem, specDims.width);
                b.specRel = std::string(kGeneratedRelDir) + b.specStem + ".dds";
                b.specDisk = std::filesystem::path(kGeneratedDiskDir) / (b.specStem + ".dds");
                b.specFp = makeMapFp(specDims, stSize, srcPaths.specRel, specMeta, nullptr);
                b.specCached = isFileCached(b.specStem, b.specFp, b.specDisk);
                if (!b.specCached) needBaseSpec = true; else ++ioCachedFiles;
            }

            b.skKeep = Core::DefaultSubsurfaceKeepForStencil(kind);
            b.skStem = std::format(
                "relief_hum_{}_{}_{}_{}_sk", sexStr, slotUvStr, kindStem, skDims.width);
            b.skRel = std::string(kGeneratedRelDir) + b.skStem + ".dds";
            b.skDisk = std::filesystem::path(kGeneratedDiskDir) / (b.skStem + ".dds");
            b.skFp = makeMapFp(skDims, stSize, srcPaths.subsurfRel, skMeta, &b.skKeep);
            b.skCached = isFileCached(b.skStem, b.skFp, b.skDisk);
            if (!b.skCached) needBaseSk = true; else ++ioCachedFiles;

            for (const auto* c : matchingCoats) {
                CoatTask ct{};
                ct.coat = c;
                ct.stem = std::format("{}_{}_{}_{}", c->id, sexStr, slotUvStr, diffDims.width);
                ct.relPath = std::string(kGeneratedRelDir) + ct.stem + ".dds";
                ct.diskPath = std::filesystem::path(kGeneratedDiskDir) / (ct.stem + ".dds");

                std::uint64_t fp = 0xCBF29CE484222325ull;
                constexpr std::uint32_t kChildDiffuseCalibrationVersion = 1u;
                FnvMixBytes(fp, &cacheFormatVersion, sizeof(cacheFormatVersion));
                FnvMixBytes(fp, &kChildDiffuseCalibrationVersion, sizeof(kChildDiffuseCalibrationVersion));
                FnvMixBytes(fp, &diffDims.width, sizeof(diffDims.width));
                FnvMixBytes(fp, &diffDims.height, sizeof(diffDims.height));
                FnvMixBytes(fp, &c->primaryRgb, sizeof(c->primaryRgb));
                FnvMixBytes(fp, &c->secondaryRgb, sizeof(c->secondaryRgb));
                FnvMixBytes(fp, &c->patternStrength, sizeof(c->patternStrength));
                FnvMixBytes(fp, &c->skinHarmony, sizeof(c->skinHarmony));
                FnvMixBytes(fp, &stSize, sizeof(stSize));
                FnvMixString(fp, ToLowerAscii(srcPaths.diffuseRel));
                FnvMixBytes(fp, &diffMeta.headerHash, sizeof(diffMeta.headerHash));
                ct.fpHex = std::format("{:016X}", fp);
                ct.cached = isFileCached(ct.stem, ct.fpHex, ct.diskPath);
                if (!ct.cached) needBaseDiff = true; else ++ioCachedFiles;
                b.coatTasks.push_back(std::move(ct));
            }
            batches.push_back(std::move(b));
        }

        if (batches.empty()) {
            return false;
        }

        std::vector<std::uint8_t> baseDiff, baseNorm, baseSpec, baseSk;
        if (needBaseDiff) {
            if (!DecodeVfsTexOrSolid(
                    srcPaths.diffuseRel, diffDims.width, diffDims.height, { 184u, 154u, 138u, 255u }, baseDiff)) {
                return false;
            }
            Core::CalibrateChildHybridBaseDiffuse(
                baseDiff, diffDims.width, diffDims.height, ParallelSliceRunner);
        }
        if (needBaseNorm) {
            const std::array<std::uint8_t, 4> normFallback = usesMsn
                ? std::array<std::uint8_t, 4>{ 128u, 128u, 255u, 255u }
                : std::array<std::uint8_t, 4>{ 128u, 128u, 255u, 18u };
            (void)DecodeVfsTexOrSolid(
                srcPaths.normalRel, normDims.width, normDims.height, normFallback, baseNorm);
        }
        if (usesMsn && needBaseSpec) {
            (void)DecodeVfsTexOrSolid(
                srcPaths.specRel, specDims.width, specDims.height, { 5u, 5u, 5u, 255u }, baseSpec);
        }
        if (needBaseSk) {
            (void)DecodeVfsTexOrSolid(
                srcPaths.subsurfRel, skDims.width, skDims.height, { 64u, 32u, 28u, 255u }, baseSk);
        }

        bool allSucceeded = true;
        std::vector<std::uint8_t> workDds;

        for (auto& batch : batches) {
            const bool anyCoatUncached = std::ranges::any_of(
                batch.coatTasks, [](const CoatTask& t) { return !t.cached; });
            if (!batch.normCached || !batch.specCached || !batch.skCached || anyCoatUncached) {
                auto fullStencil = Core::LoadSkinStencilFile(batch.stencilFile);
                if (!fullStencil) {
                    allSucceeded = false;
                    continue;
                }
                const auto fullDims = Core::GetSkinStencilDimensions(fullStencil.get());
                Core::SkinStencilPtr halfStencil{};
                bool halfAttempted = false;
                auto pickStencilFor = [&](const Core::SkinMapDimensions& dims) -> const Core::OpaqueSkinStencil* {
                    if (fullDims.width == dims.width * 2u && fullDims.height == dims.height * 2u) {
                        if (!halfAttempted) {
                            halfAttempted = true;
                            halfStencil = Core::DownsampleSkinStencil2x2(fullStencil.get());
                        }
                        if (halfStencil) {
                            return halfStencil.get();
                        }
                    }
                    return fullStencil.get();
                };

                if (!batch.normCached) {
                    const auto* st = pickStencilFor(normDims);
                    const bool builtOk = usesMsn
                        ? Core::BuildHybridNormalDds(
                              baseNorm, normDims.width, normDims.height, st, workDds, ParallelSliceRunner)
                        : Core::BuildHybridTangentNormalSpecDds(
                              baseNorm, normDims.width, normDims.height, st, workDds, ParallelSliceRunner);
                    if (builtOk && WriteAtomicDds(batch.normDisk, workDds)) {
                        ioCacheFingerprints[batch.normStem] = batch.normFp;
                        ioCacheDirty = true;
                        batch.normCached = true;
                        ++ioGeneratedFiles;
                    } else {
                        allSucceeded = false;
                    }
                }
                if (usesMsn && !batch.specCached) {
                    const auto* st = pickStencilFor(specDims);
                    if (Core::BuildHybridSpecularDds(
                            baseSpec, specDims.width, specDims.height, st, workDds, ParallelSliceRunner) &&
                        WriteAtomicDds(batch.specDisk, workDds)) {
                        ioCacheFingerprints[batch.specStem] = batch.specFp;
                        ioCacheDirty = true;
                        batch.specCached = true;
                        ++ioGeneratedFiles;
                    } else {
                        allSucceeded = false;
                    }
                }
                if (!batch.skCached) {
                    const auto* st = pickStencilFor(skDims);
                    if (Core::BuildHybridSubsurfaceDds(
                            baseSk, skDims.width, skDims.height, st, batch.skKeep, workDds, ParallelSliceRunner) &&
                        WriteAtomicDds(batch.skDisk, workDds)) {
                        ioCacheFingerprints[batch.skStem] = batch.skFp;
                        ioCacheDirty = true;
                        batch.skCached = true;
                        ++ioGeneratedFiles;
                    } else {
                        allSucceeded = false;
                    }
                }
                for (auto& ct : batch.coatTasks) {
                    if (ct.cached) {
                        continue;
                    }
                    const auto* st = pickStencilFor(diffDims);
                    if (Core::BuildHybridDiffuseDds(
                            baseDiff, diffDims.width, diffDims.height, st, ct.coat->id, workDds, ParallelSliceRunner) &&
                        WriteAtomicDds(ct.diskPath, workDds)) {
                        ioCacheFingerprints[ct.stem] = ct.fpHex;
                        ioCacheDirty = true;
                        ct.cached = true;
                        ++ioGeneratedFiles;
                    } else {
                        allSucceeded = false;
                    }
                }
            }

            if (batch.normCached && batch.specCached && batch.skCached) {
                for (const auto& ct : batch.coatTasks) {
                    if (!ct.cached) {
                        continue;
                    }
                    ChildGeneratedPartPaths gp{};
                    gp.diffuseRel = ct.relPath;
                    gp.normalRel = batch.normRel;
                    gp.subsurfRel = batch.skRel;
                    if (usesMsn) {
                        gp.specRel = batch.specRel;
                    }
                    if (slot == ChildSkinSurfaceSlot::Face) {
                        gp.detailRel = base.face.detailRel;
                    }
                    gp.usesModelSpaceNormals = usesMsn;
                    ioGeneratedChildSlotPaths[MakeChildCoatSlotCacheKey(
                        ct.coat->id, sex, slot, resolutionMode)] = std::move(gp);
                }
            }
        }

        return allSucceeded;
    }

    RE::BGSTextureSet* CreateRuntimeChildSkinTextureSet(
        std::string_view editorId,
        const ChildGeneratedPartPaths& paths) {
        auto* txst = RE::IFormFactory::Create<RE::BGSTextureSet>();
        if (!txst) {
            return nullptr;
        }
        txst->flags.reset();
        if (paths.usesModelSpaceNormals) {
            txst->flags.set(
                RE::BGSTextureSet::Flag::kFacegenTextures,
                RE::BGSTextureSet::Flag::kHasModelSpaceNormalMap);
        } else {
            // Vanilla / Simple / TK child NIFs have vertex tangents + tangent-space *_n.dds (spec in alpha);
            // setting kHasModelSpaceNormalMap on tangent-space maps breaks normal shading completely!
            txst->flags.set(RE::BGSTextureSet::Flag::kFacegenTextures);
        }
        txst->textures[RE::BSTextureSet::Texture::kDiffuse].textureName = paths.diffuseRel.c_str();
        txst->textures[RE::BSTextureSet::Texture::kNormal].textureName = paths.normalRel.c_str();
        txst->textures[RE::BSTextureSet::Texture::kSubsurfaceTint].textureName = paths.subsurfRel.c_str();
        if (!paths.detailRel.empty()) {
            txst->textures[RE::BSTextureSet::Texture::kDetailMap].textureName = paths.detailRel.c_str();
        }
        if (paths.usesModelSpaceNormals && !paths.specRel.empty()) {
            txst->textures[RE::BSTextureSet::Texture::kSpecular].textureName = paths.specRel.c_str();
        }

        const std::string edidOwned(editorId);
        txst->SetFormEditorID(edidOwned.c_str());
        txst->InitItem();
        return txst;
    }

}  // namespace MORWHA::Engine
