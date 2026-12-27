#include "morwha/engine/HeadPartPoolIndexer.h"

#include "ChildHeadPartCompatSupport.h"
#include "morwha/core/MorwhaCore.h"
#include "morwha/engine/EngineLogging.h"
#include "morwha/engine/TesNpcHydrator.h"
#include "morwha/engine/VfsAssetReader.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace MORWHA::Engine {
    namespace {

        [[nodiscard]] constexpr char AsciiToLower(char ch) noexcept {
            return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch | 0x20) : ch;
        }

        [[nodiscard]] bool StartsWithCaseInsensitive(
            std::string_view text,
            std::string_view prefix) noexcept {
            if (text.size() < prefix.size()) {
                return false;
            }
            return HeadPartPoolIndexer::EqualsCaseInsensitive(text.substr(0, prefix.size()), prefix);
        }

        [[nodiscard]] bool ContainsCustomFrameworkMarker(
            std::string_view text,
            bool isPluginFilename) noexcept {
            if (text.empty()) {
                return false;
            }
            if (HeadPartPoolIndexer::ContainsCaseInsensitive(text, "CharmersOfTheReach") ||
                HeadPartPoolIndexer::ContainsCaseInsensitive(text, "CotR") ||
                HeadPartPoolIndexer::ContainsCaseInsensitive(text, "CITRUS")) {
                return true;
            }
            if (isPluginFilename && StartsWithCaseInsensitive(text, "UBE")) {
                return true;
            }
            return HeadPartPoolIndexer::ContainsCaseInsensitive(text, "UBE_") ||
                   HeadPartPoolIndexer::ContainsCaseInsensitive(text, "UBE ") ||
                   HeadPartPoolIndexer::ContainsCaseInsensitive(text, "UBE.") ||
                   HeadPartPoolIndexer::ContainsCaseInsensitive(text, "UBE\\") ||
                   HeadPartPoolIndexer::ContainsCaseInsensitive(text, "UBE/") ||
                   HeadPartPoolIndexer::ContainsCaseInsensitive(text, "\\UBE") ||
                   HeadPartPoolIndexer::ContainsCaseInsensitive(text, "/UBE");
        }

        [[nodiscard]] bool HasValidPlayableEyeSetup(
            const RE::BGSHeadPart* hp,
            bool requireRaceTri) noexcept {
            if (!hp || hp->type.get() != RE::BGSHeadPart::HeadPartType::kEyes) {
                return false;
            }
            const std::string_view defaultTri =
                hp->morphs[RE::BGSHeadPart::MorphIndices::kDefaultMorph].model.c_str()
                    ? hp->morphs[RE::BGSHeadPart::MorphIndices::kDefaultMorph].model.c_str()
                    : "";
            const std::string_view chargenTri =
                hp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str()
                    ? hp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str()
                    : "";
            if (defaultTri.empty() || chargenTri.empty()) {
                return false;
            }
            if (requireRaceTri) {
                const std::string_view raceTri =
                    hp->morphs[RE::BGSHeadPart::MorphIndices::kRaceMorph].model.c_str()
                        ? hp->morphs[RE::BGSHeadPart::MorphIndices::kRaceMorph].model.c_str()
                        : "";
                if (raceTri.empty()) {
                    return false;
                }
            }
            return true;
        }

        using EyeNifGeoCache = std::unordered_map<std::string, Core::EyeMeshProbe>;
        using HeadSocketCache = std::unordered_map<std::string, std::optional<Core::Float3>>;

        [[nodiscard]] std::string NormalizeAssetPath(std::string_view raw);

        [[nodiscard]] std::optional<Core::Float3> ProbeChildFaceSocketCenter(
            const RE::BGSHeadPart* refChildFace,
            HeadSocketCache& socketCache,
            std::unordered_map<std::string, std::vector<std::uint8_t>>& nifBytesCache) {
            if (!refChildFace || refChildFace->model.c_str() == nullptr ||
                refChildFace->model.c_str()[0] == '\0') {
                return std::nullopt;
            }
            const std::string normKey = NormalizeAssetPath(refChildFace->model.c_str());
            if (normKey.empty()) {
                return std::nullopt;
            }
            if (const auto it = socketCache.find(normKey); it != socketCache.end()) {
                return it->second;
            }
            auto bit = nifBytesCache.find(normKey);
            if (bit == nifBytesCache.end()) {
                std::vector<std::uint8_t> bytes;
                const std::string vfsPath = BuildMeshVfsPath(refChildFace->model.c_str());
                if (!vfsPath.empty()) {
                    (void)ReadVfsFileBytes(vfsPath, bytes);
                }
                bit = nifBytesCache.emplace(normKey, std::move(bytes)).first;
            }
            std::optional<Core::Float3> probed{};
            if (!bit->second.empty()) {
                probed = Core::ProbeHeadEyeSocketRightCenter(bit->second);
            }
            socketCache.emplace(normKey, probed);
            return probed;
        }

        [[nodiscard]] Core::EyeMeshProbe InspectEyeNifGeometryNormalized(
            const std::string& normKey,
            std::string_view rawModelPath,
            EyeNifGeoCache& cache) {
            if (normKey.empty()) {
                return {};
            }
            if (const auto it = cache.find(normKey); it != cache.end()) {
                return it->second;
            }

            Core::EyeMeshProbe info{};
            const std::string vfsPath = BuildMeshVfsPath(rawModelPath);
            std::vector<std::uint8_t> nifBytes;
            if (!vfsPath.empty() && ReadVfsFileBytes(vfsPath, nifBytes)) {
                info = Core::ProbeEyeMeshNif(nifBytes);
            }
            cache.emplace(normKey, info);
            return info;
        }

        [[nodiscard]] Core::EyeMeshProbe InspectEyeNifGeometry(
            std::string_view rawModelPath,
            EyeNifGeoCache& cache) {
            const std::string key = NormalizeAssetPath(rawModelPath);
            return InspectEyeNifGeometryNormalized(key, rawModelPath, cache);
        }

        [[nodiscard]] bool IsEyeAlignedWithOptionalSocket(
            const RE::BGSHeadPart* hp,
            const std::optional<Core::Float3>& socketCenter,
            EyeNifGeoCache& eyeGeoCache) {
            if (!socketCenter.has_value()) {
                return true;
            }
            if (!hp || hp->model.c_str() == nullptr || hp->model.c_str()[0] == '\0') {
                return false;
            }
            const auto probe = InspectEyeNifGeometry(hp->model.c_str(), eyeGeoCache);
            return Core::IsEyeMeshAlignedWithHeadSocket(probe, *socketCenter);
        }

        [[nodiscard]] bool IsEmissiveEyePart(
            const RE::BGSHeadPart* hp,
            EyeNifGeoCache& eyeGeoCache) {
            if (!hp || hp->model.c_str() == nullptr || hp->model.c_str()[0] == '\0') {
                return false;
            }
            const auto probe = InspectEyeNifGeometry(hp->model.c_str(), eyeGeoCache);
            return Core::IsEyeMeshProbeEmissive(probe);
        }

        [[nodiscard]] bool HasChargenMorphTri(const RE::BGSHeadPart* hp) noexcept {
            if (!hp) {
                return false;
            }
            const char* raw = hp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
            return raw != nullptr && raw[0] != '\0';
        }

        [[nodiscard]] bool IsHighPolyChargenTriHeader(
            std::string_view rawChargenPath,
            std::unordered_map<std::string, bool>& cache) {
            if (rawChargenPath.empty()) {
                return false;
            }
            const std::string normKey = NormalizeAssetPath(rawChargenPath);
            if (normKey.empty()) {
                return false;
            }
            if (const auto it = cache.find(normKey); it != cache.end()) {
                return it->second;
            }
            bool isHp = false;
            const std::string vfsPath = BuildMeshVfsPath(rawChargenPath);
            std::array<std::uint8_t, 64u> hdr{};
            std::size_t readBytes = 0u;
            std::size_t totalBytes = 0u;
            if (!vfsPath.empty() &&
                ReadVfsFileHeaderAndTotalSize(vfsPath, hdr, readBytes, totalBytes) &&
                readBytes >= 40u &&
                std::memcmp(hdr.data(), "FRTRI003", 8u) == 0) {
                std::uint32_t numVerts = 0u;
                std::uint32_t numDiffMorphs = 0u;
                std::memcpy(&numVerts, hdr.data() + 8u, sizeof(numVerts));
                std::memcpy(&numDiffMorphs, hdr.data() + 36u, sizeof(numDiffMorphs));
                isHp = (numVerts >= 2000u && numDiffMorphs > 0u);
            }
            cache.emplace(normKey, isHp);
            return isHp;
        }

        [[nodiscard]] bool HasOnlyBilateralEyeExtraParts(
            const RE::BGSHeadPart* hp,
            EyeNifGeoCache& cache) {
            if (!hp) {
                return false;
            }
            for (const auto* extra : hp->extraParts) {
                if (!extra || extra->model.c_str() == nullptr || extra->model.c_str()[0] == '\0') {
                    return false;
                }
                const auto info = InspectEyeNifGeometry(extra->model.c_str(), cache);
                if (!Core::IsEyeMeshProbeValidAndBilateral(info)) {
                    return false;
                }
            }
            return true;
        }

        [[nodiscard]] bool IsBilateralTwoEyedPart(
            const RE::BGSHeadPart* hp,
            EyeNifGeoCache& cache) {
            if (!hp || hp->type.get() != RE::BGSHeadPart::HeadPartType::kEyes ||
                hp->model.c_str() == nullptr || hp->model.c_str()[0] == '\0') {
                return false;
            }
            const auto mainGeo = InspectEyeNifGeometry(hp->model.c_str(), cache);
            if (!Core::IsEyeMeshProbeValidAndBilateral(mainGeo)) {
                return false;
            }
            return HasOnlyBilateralEyeExtraParts(hp, cache);
        }

        [[nodiscard]] bool AreEyeCentersCompatible(
            const Core::EyeMeshProbe& a,
            const Core::EyeMeshProbe& b) noexcept {
            return Core::AreEyeMeshProbesCompatible(a, b);
        }

        constexpr std::uint32_t kMinSharedNpcUsageCount = 3u;

        [[nodiscard]] std::string NormalizeAssetPath(std::string_view raw) {
            std::string normalized;
            normalized.reserve(raw.size());
            for (const char ch : raw) {
                const char slash = (ch == '/') ? '\\' : ch;
                normalized.push_back(AsciiToLower(slash));
            }
            while (!normalized.empty() &&
                   (normalized.front() == '\\' ||
                    std::isspace(static_cast<unsigned char>(normalized.front())) != 0)) {
                normalized.erase(normalized.begin());
            }
            while (!normalized.empty() &&
                   std::isspace(static_cast<unsigned char>(normalized.back())) != 0) {
                normalized.pop_back();
            }
            constexpr std::string_view kDataPrefix = "data\\";
            if (normalized.starts_with(kDataPrefix)) {
                normalized.erase(0, kDataPrefix.size());
                while (!normalized.empty() && normalized.front() == '\\') {
                    normalized.erase(normalized.begin());
                }
            }
            constexpr std::string_view kMeshesPrefix = "meshes\\";
            if (normalized.starts_with(kMeshesPrefix)) {
                normalized.erase(0, kMeshesPrefix.size());
                while (!normalized.empty() && normalized.front() == '\\') {
                    normalized.erase(normalized.begin());
                }
            }
            return normalized;
        }

        struct GeometrySignature {
            std::string model;
            std::string raceTri;
            std::string defaultTri;
            std::string chargenTri;

            [[nodiscard]] bool operator==(const GeometrySignature& other) const noexcept = default;
        };

        [[nodiscard]] GeometrySignature MakeGeometrySignature(const RE::BGSHeadPart* hp) {
            if (!hp) {
                return {};
            }
            return GeometrySignature{
                NormalizeAssetPath(hp->model.c_str() ? hp->model.c_str() : ""),
                NormalizeAssetPath(
                    hp->morphs[RE::BGSHeadPart::MorphIndices::kRaceMorph].model.c_str()
                        ? hp->morphs[RE::BGSHeadPart::MorphIndices::kRaceMorph].model.c_str()
                        : ""),
                NormalizeAssetPath(
                    hp->morphs[RE::BGSHeadPart::MorphIndices::kDefaultMorph].model.c_str()
                        ? hp->morphs[RE::BGSHeadPart::MorphIndices::kDefaultMorph].model.c_str()
                        : ""),
                NormalizeAssetPath(
                    hp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str()
                        ? hp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str()
                        : "")
            };
        }

        [[nodiscard]] bool MatchesAnySignature(
            const GeometrySignature& sig,
            const std::vector<GeometrySignature>& canonical) noexcept {
            for (const auto& entry : canonical) {
                if (sig == entry) {
                    return true;
                }
            }
            return false;
        }

        void AppendUniqueSignature(
            std::vector<GeometrySignature>& dest,
            GeometrySignature&& sig) {
            if (!MatchesAnySignature(sig, dest)) {
                dest.push_back(std::move(sig));
            }
        }

        [[nodiscard]] bool IsVanillaOrDlcMaster(const RE::TESFile* file) noexcept {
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

        [[nodiscard]] bool IsBaseOrHphMaster(const RE::TESFile* file) noexcept {
            if (!file) {
                return false;
            }
            if (IsVanillaOrDlcMaster(file)) {
                return true;
            }
            const std::string_view name = file->GetFilename();
            return HeadPartPoolIndexer::EqualsCaseInsensitive(name, "High Poly Head.esm") ||
                   HeadPartPoolIndexer::EqualsCaseInsensitive(name, "KLH_HighPolyHead.esp") ||
                   HeadPartPoolIndexer::EqualsCaseInsensitive(name, "High Poly Head Vampire Fix.esp");
        }

        [[nodiscard]] bool IsFileOrMasterOf(
            const RE::TESFile* candidate,
            const RE::TESFile* owner) noexcept {
            if (!candidate || !owner) {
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

        [[nodiscard]] bool IsOfficialPatchFile(const RE::TESFile* file) noexcept {
            if (!file) {
                return false;
            }
            const std::string_view name = file->GetFilename();
            return HeadPartPoolIndexer::EqualsCaseInsensitive(name, "unofficial skyrim special edition patch.esp") ||
                   HeadPartPoolIndexer::EqualsCaseInsensitive(name, "Unofficial Skyrim Modders Patch.esp");
        }

        struct CachedFileFlags {
            bool isVanillaOrDlc{ false };
            bool isBaseOrHph{ false };
            bool isOfficialPatch{ false };
            bool isDpf{ false };
        };

        struct BuildIndexCaches {
            std::unordered_map<const RE::TESFile*, CachedFileFlags> fileFlags{};
            std::unordered_map<const RE::TESRace*, bool> effectiveChildRace{};
            std::unordered_map<const RE::BGSListForm*, bool> childExclusiveValidRaces{};

            [[nodiscard]] CachedFileFlags GetFileFlags(const RE::TESFile* file) {
                if (!file) {
                    return {};
                }
                if (const auto it = fileFlags.find(file); it != fileFlags.end()) {
                    return it->second;
                }
                CachedFileFlags flags{};
                flags.isVanillaOrDlc = IsVanillaOrDlcMaster(file);
                flags.isBaseOrHph = flags.isVanillaOrDlc || IsBaseOrHphMaster(file);
                flags.isOfficialPatch = IsOfficialPatchFile(file);
                flags.isDpf = HeadPartPoolIndexer::EqualsCaseInsensitive(file->GetFilename(), "DPF.esp");
                fileFlags.emplace(file, flags);
                return flags;
            }

            [[nodiscard]] bool IsEffectiveChildRaceCached(const RE::TESRace* race) {
                if (!race) {
                    return false;
                }
                if (const auto it = effectiveChildRace.find(race); it != effectiveChildRace.end()) {
                    return it->second;
                }
                const bool res = IsEffectiveChildRace(race);
                effectiveChildRace.emplace(race, res);
                return res;
            }

            [[nodiscard]] bool IsChildExclusiveValidRacesCached(const RE::BGSListForm* validRaces) {
                if (!validRaces || validRaces->forms.empty()) {
                    return false;
                }
                if (const auto it = childExclusiveValidRaces.find(validRaces);
                    it != childExclusiveValidRaces.end()) {
                    return it->second;
                }
                bool allChild = true;
                for (const auto* form : validRaces->forms) {
                    const auto* r = form ? form->As<RE::TESRace>() : nullptr;
                    if (!r || !IsEffectiveChildRaceCached(r)) {
                        allChild = false;
                        break;
                    }
                }
                childExclusiveValidRaces.emplace(validRaces, allChild);
                return allChild;
            }

            [[nodiscard]] bool IsAuthoritativeForMorphHarvestCached(
                const RE::TESFile* file,
                const RE::TESRace* race) {
                if (!file) {
                    return false;
                }
                const auto ff = GetFileFlags(file);
                if (ff.isBaseOrHph || ff.isOfficialPatch) {
                    return true;
                }
                if (!race) {
                    return false;
                }
                if (IsFileOrMasterOf(file, race->GetFile(0)) ||
                    (race->morphRace && IsFileOrMasterOf(file, race->morphRace->GetFile(0)))) {
                    return true;
                }
                if (IsEffectiveChildRaceCached(race)) {
                    if (IsFileOrMasterOf(file, race->GetFile()) ||
                        (race->skin && IsFileOrMasterOf(file, race->skin->GetFile(0)))) {
                        return true;
                    }
                }
                return false;
            }
        };

        void CollectFileAndMasters(
            std::unordered_set<const RE::TESFile*>& dest,
            const RE::TESFile* owner) {
            if (!owner) {
                return;
            }
            dest.insert(owner);
            if (owner->masterPtrs && owner->masterCount > 0u) {
                for (std::uint32_t i = 0u; i < owner->masterCount; ++i) {
                    if (owner->masterPtrs[i]) {
                        dest.insert(owner->masterPtrs[i]);
                    }
                }
            }
        }

        struct RaceAuthContext {
            std::unordered_set<const RE::TESFile*> authoritativeFiles{};

            [[nodiscard]] bool IsAuthoritative(
                const RE::TESFile* file,
                bool isBaseOrHphOrigin) const noexcept {
                return file != nullptr && (isBaseOrHphOrigin || authoritativeFiles.contains(file));
            }

            [[nodiscard]] bool IsAuthoritative(
                const RE::TESFile* file,
                BuildIndexCaches& caches) const {
                return file != nullptr &&
                       (caches.GetFileFlags(file).isBaseOrHph || authoritativeFiles.contains(file));
            }
        };

        [[nodiscard]] RaceAuthContext BuildRaceAuthContext(
            const RE::TESRace* race,
            bool isChildRace) {
            RaceAuthContext ctx{};
            if (!race) {
                return ctx;
            }
            CollectFileAndMasters(ctx.authoritativeFiles, race->GetFile(0));
            if (race->morphRace) {
                CollectFileAndMasters(ctx.authoritativeFiles, race->morphRace->GetFile(0));
            }
            if (isChildRace) {
                CollectFileAndMasters(ctx.authoritativeFiles, race->GetFile());
                if (race->skin) {
                    CollectFileAndMasters(ctx.authoritativeFiles, race->skin->GetFile(0));
                }
            }
            return ctx;
        }

        struct PreclassifiedCandidate {
            RE::BGSHeadPart* part{ nullptr };
            const RE::TESFile* originFile{ nullptr };
            RE::BGSHeadPart::HeadPartType type{ RE::BGSHeadPart::HeadPartType::kMisc };
            Foundation::TopologyPool topologyClass{ Foundation::TopologyPool::Vanilla };
            bool isBaseOrHphOrigin{ false };
            bool isChildExclusiveValidRaces{ false };
            bool isNonPlayable{ false };
            bool isPlayableFlag{ false };
            bool matchesMale{ false };
            bool matchesFemale{ false };
            bool hasChargenTri{ false };
            bool hasValidPlayableEyeSetup{ false };
            bool hairAllowedAdultMale{ true };
            bool hairAllowedAdultFemale{ true };
            bool hairAllowedChildMale{ true };
            bool hairAllowedChildFemale{ true };
            bool compatVanillaAdult{ false };
            bool compatVanillaChild{ false };
            bool compatHphAdult{ false };
            bool compatHphChild{ false };
            // Lazily cached per-candidate normalized signature & VFS-derived flags:
            // -1 = unknown, 0 = false, 1 = true
            std::int8_t bilateralEyeState{ -1 };
            std::int8_t crownBaldHairState{ -1 };
            bool hasCachedSignature{ false };
            GeometrySignature cachedSignature{};

            [[nodiscard]] bool MatchesSex(Foundation::Sex sex) const noexcept {
                return (sex == Foundation::Sex::Female) ? matchesFemale : matchesMale;
            }

            [[nodiscard]] bool AllowsHairSex(Foundation::Sex sex, bool isChildRace) const noexcept {
                if (isChildRace) {
                    return (sex == Foundation::Sex::Female) ? hairAllowedChildFemale : hairAllowedChildMale;
                }
                return (sex == Foundation::Sex::Female) ? hairAllowedAdultFemale : hairAllowedAdultMale;
            }

            [[nodiscard]] bool IsCompatibleWith(
                Foundation::TopologyPool topology,
                bool allowStaticChildParts) const noexcept {
                if (topology == Foundation::TopologyPool::HighPolyHead) {
                    return allowStaticChildParts ? compatHphChild : compatHphAdult;
                }
                if (topology == Foundation::TopologyPool::Vanilla) {
                    return allowStaticChildParts ? compatVanillaChild : compatVanillaAdult;
                }
                return false;
            }

            [[nodiscard]] bool HasValidFaceChargenTri(bool allowStaticChildFace) const noexcept {
                return type != RE::BGSHeadPart::HeadPartType::kFace || allowStaticChildFace || hasChargenTri;
            }
        };

        [[nodiscard]] const GeometrySignature& GetCandidateSignature(PreclassifiedCandidate& cand) {
            if (!cand.hasCachedSignature) {
                cand.cachedSignature = MakeGeometrySignature(cand.part);
                cand.hasCachedSignature = true;
            }
            return cand.cachedSignature;
        }

        [[nodiscard]] bool GetCandidateBilateralEye(
            PreclassifiedCandidate& cand,
            EyeNifGeoCache& eyeGeoCache) {
            if (cand.bilateralEyeState < 0) {
                cand.bilateralEyeState = IsBilateralTwoEyedPart(cand.part, eyeGeoCache) ? 1 : 0;
            }
            return cand.bilateralEyeState == 1;
        }

        [[nodiscard]] bool IsBespokeFollowerPart(
            const RE::BGSHeadPart* hp,
            const std::unordered_set<const RE::TESFile*>& pluginsWithNonPresetNpcs,
            const std::unordered_set<const RE::TESFile*>& raceDefiningPlugins,
            const std::unordered_map<const RE::BGSHeadPart*, std::uint32_t>& npcUsageCount,
            BuildIndexCaches& caches) {
            if (!hp) {
                return false;
            }
            const auto* originFile = hp->GetFile(0);
            if (!originFile || caches.GetFileFlags(originFile).isBaseOrHph ||
                raceDefiningPlugins.contains(originFile)) {
                return false;
            }
            if (!pluginsWithNonPresetNpcs.contains(originFile)) {
                return false;
            }
            const auto it = npcUsageCount.find(hp);
            const std::uint32_t usedBy = (it != npcUsageCount.end()) ? it->second : 0u;
            return usedBy < kMinSharedNpcUsageCount;
        }

        [[nodiscard]] bool IsEligibleChildHairMesh(
            const RE::BGSHeadPart* hp,
            const RE::BGSHeadPart* refChildFace,
            std::unordered_map<std::string, bool>& cache,
            std::unordered_map<std::string, std::vector<std::uint8_t>>& nifBytesCache) {
            if (!hp || hp->type.get() != RE::BGSHeadPart::HeadPartType::kHair ||
                hp->model.c_str() == nullptr || hp->model.c_str()[0] == '\0') {
                return false;
            }
            const std::string hairNorm = NormalizeAssetPath(hp->model.c_str());
            if (hairNorm.empty()) {
                return false;
            }
            const std::string faceNorm =
                (refChildFace && refChildFace->model.c_str() != nullptr)
                    ? NormalizeAssetPath(refChildFace->model.c_str())
                    : std::string{};
            const std::string cacheKey = faceNorm.empty() ? hairNorm : (hairNorm + "|" + faceNorm);
            if (const auto it = cache.find(cacheKey); it != cache.end()) {
                return it->second;
            }
            auto getOrReadNif = [&](std::string_view rawPath,
                                    const std::string& normKey) -> const std::vector<std::uint8_t>& {
                if (const auto bit = nifBytesCache.find(normKey); bit != nifBytesCache.end()) {
                    return bit->second;
                }
                std::vector<std::uint8_t> bytes;
                const std::string vfsPath = BuildMeshVfsPath(rawPath);
                if (!vfsPath.empty()) {
                    (void)ReadVfsFileBytes(vfsPath, bytes);
                }
                return nifBytesCache.emplace(normKey, std::move(bytes)).first->second;
            };

            const auto& hairBytes = getOrReadNif(hp->model.c_str(), hairNorm);
            bool eligible = !hairBytes.empty() && Core::IsChildHairMeshEligible(hairBytes);
            if (eligible && refChildFace && !faceNorm.empty()) {
                const auto& faceBytes = getOrReadNif(refChildFace->model.c_str(), faceNorm);
                if (!faceBytes.empty()) {
                    eligible = Core::IsChildHairCompatibleWithHeadMesh(hairBytes, faceBytes);
                }
            }
            cache.emplace(cacheKey, eligible);
            return eligible;
        }

        [[nodiscard]] bool IsFromWinningNonVanillaRaceOrFacePlugin(
            const RE::BGSHeadPart* hp,
            const RE::TESRace* race,
            const RE::BGSHeadPart* refFace) noexcept {
            if (!hp) {
                return false;
            }
            const RE::TESFile* partOrigin = hp->GetFile(0);
            const RE::TESFile* partWinning = hp->GetFile();
            auto matchesNonVanillaOwner = [&](const RE::TESFile* owner) noexcept {
                if (!owner || IsVanillaOrDlcMaster(owner)) {
                    return false;
                }
                if (partWinning == owner || partOrigin == owner) {
                    return true;
                }
                return partOrigin != nullptr && !IsVanillaOrDlcMaster(partOrigin) &&
                       IsFileOrMasterOf(partOrigin, owner);
            };
            if (race && matchesNonVanillaOwner(race->GetFile())) {
                return true;
            }
            if (refFace && (matchesNonVanillaOwner(refFace->GetFile()) ||
                            matchesNonVanillaOwner(refFace->GetFile(0)))) {
                return true;
            }
            return false;
        }

        template <typename GetBilateralEyeFn, typename GetSignatureFn>
        [[nodiscard]] bool PassesCanonicalGeometryGateImpl(
            const RE::BGSHeadPart* hp,
            RE::BGSHeadPart::HeadPartType type,
            bool isChildRace,
            bool hasValidEyeSetup,
            bool isAuthoritativeForRace,
            GetBilateralEyeFn&& getBilateralEye,
            GetSignatureFn&& getSignature,
            const std::vector<GeometrySignature>& canonicalEyeSignatures,
            const std::vector<GeometrySignature>& canonicalBrowSignatures,
            EyeNifGeoCache& eyeGeoCache,
            bool allowAuthoritativeBypass) {
            if (!hp) {
                return false;
            }
            if (type == RE::BGSHeadPart::HeadPartType::kEyes) {
                if ((!isChildRace && !hasValidEyeSetup) || !getBilateralEye()) {
                    return false;
                }
                // On child races, never let vanilla Skyrim.esm authoritative bypass override the
                // winning child race's canonical eye geometry (e.g. RS Children overriding BretonRaceChild).
                if ((!isChildRace && allowAuthoritativeBypass && isAuthoritativeForRace) ||
                    canonicalEyeSignatures.empty()) {
                    return true;
                }
                const GeometrySignature& sig = getSignature();
                if (MatchesAnySignature(sig, canonicalEyeSignatures)) {
                    return true;
                }
                const auto hpGeo = InspectEyeNifGeometryNormalized(
                    sig.model,
                    hp->model.c_str() ? hp->model.c_str() : "",
                    eyeGeoCache);
                for (const auto& canon : canonicalEyeSignatures) {
                    if (sig.defaultTri != canon.defaultTri || sig.chargenTri != canon.chargenTri) {
                        continue;
                    }
                    if (!sig.raceTri.empty() && sig.raceTri != canon.raceTri) {
                        continue;
                    }
                    const auto canonGeo = InspectEyeNifGeometryNormalized(canon.model, canon.model, eyeGeoCache);
                    if (AreEyeCentersCompatible(hpGeo, canonGeo)) {
                        return true;
                    }
                }
                return false;
            }
            if (allowAuthoritativeBypass && isAuthoritativeForRace) {
                return true;
            }
            if (type == RE::BGSHeadPart::HeadPartType::kEyebrows) {
                return canonicalBrowSignatures.empty() ||
                       MatchesAnySignature(getSignature(), canonicalBrowSignatures);
            }
            return true;
        }

        [[nodiscard]] bool PassesCanonicalGeometryGateForCandidate(
            PreclassifiedCandidate& cand,
            bool isChildRace,
            const RaceAuthContext& raceAuth,
            const std::vector<GeometrySignature>& canonicalEyeSignatures,
            const std::vector<GeometrySignature>& canonicalBrowSignatures,
            EyeNifGeoCache& eyeGeoCache,
            bool allowAuthoritativeBypass) {
            return PassesCanonicalGeometryGateImpl(
                cand.part,
                cand.type,
                isChildRace,
                cand.hasValidPlayableEyeSetup,
                raceAuth.IsAuthoritative(cand.originFile, cand.isBaseOrHphOrigin),
                [&]() { return GetCandidateBilateralEye(cand, eyeGeoCache); },
                [&]() -> const GeometrySignature& { return GetCandidateSignature(cand); },
                canonicalEyeSignatures,
                canonicalBrowSignatures,
                eyeGeoCache,
                allowAuthoritativeBypass);
        }

        [[nodiscard]] bool PassesCanonicalGeometryGate(
            const RE::BGSHeadPart* hp,
            bool isChildRace,
            const RaceAuthContext& raceAuth,
            BuildIndexCaches& caches,
            const std::vector<GeometrySignature>& canonicalEyeSignatures,
            const std::vector<GeometrySignature>& canonicalBrowSignatures,
            EyeNifGeoCache& eyeGeoCache,
            bool allowAuthoritativeBypass) {
            if (!hp) {
                return false;
            }
            const auto type = hp->type.get();
            std::optional<GeometrySignature> localSig;
            return PassesCanonicalGeometryGateImpl(
                hp,
                type,
                isChildRace,
                (type == RE::BGSHeadPart::HeadPartType::kEyes) &&
                    HasValidPlayableEyeSetup(hp, /*requireRaceTri=*/false),
                raceAuth.IsAuthoritative(hp->GetFile(0), caches),
                [&]() { return IsBilateralTwoEyedPart(hp, eyeGeoCache); },
                [&]() -> const GeometrySignature& {
                    if (!localSig.has_value()) {
                        localSig = MakeGeometrySignature(hp);
                    }
                    return *localSig;
                },
                canonicalEyeSignatures,
                canonicalBrowSignatures,
                eyeGeoCache,
                allowAuthoritativeBypass);
        }

        [[nodiscard]] bool MatchesSexFlag(
            const RE::BGSHeadPart* hp,
            Foundation::Sex sex) noexcept {
            if (!hp) {
                return false;
            }
            if (hp->flags.any(RE::BGSHeadPart::Flag::kMale, RE::BGSHeadPart::Flag::kFemale)) {
                const bool wantFemale = (sex == Foundation::Sex::Female);
                if (wantFemale ? !hp->flags.all(RE::BGSHeadPart::Flag::kFemale)
                               : !hp->flags.all(RE::BGSHeadPart::Flag::kMale)) {
                    return false;
                }
            }
            return true;
        }

        [[nodiscard]] bool PassesUnflaggedHairOwnershipSexGate(
            const RE::BGSHeadPart* hp,
            Foundation::Sex sex,
            bool isChildRace,
            const std::unordered_map<const RE::BGSHeadPart*, std::array<std::uint32_t, 2>>& npcSexUsageCount) {
            if (!hp || hp->type.get() != RE::BGSHeadPart::HeadPartType::kHair ||
                hp->flags.any(RE::BGSHeadPart::Flag::kMale, RE::BGSHeadPart::Flag::kFemale)) {
                return true;
            }
            const std::string_view edid = hp->GetFormEditorID() ? hp->GetFormEditorID() : "";
            const std::string_view model = hp->model.c_str() ? hp->model.c_str() : "";
            if (const auto inferredSex = Core::InferUnflaggedHairSex(edid, model); inferredSex.has_value()) {
                return *inferredSex == sex;
            }
            const auto it = npcSexUsageCount.find(hp);
            if (it == npcSexUsageCount.end()) {
                return true;
            }
            const std::uint32_t maleUsers = it->second[0];
            const std::uint32_t femaleUsers = it->second[1];
            const std::uint32_t minExclusiveUsers = isChildRace ? 1u : 2u;
            if (sex == Foundation::Sex::Female && maleUsers >= minExclusiveUsers && femaleUsers == 0u) {
                return false;
            }
            if (sex == Foundation::Sex::Male && femaleUsers >= minExclusiveUsers && maleUsers == 0u) {
                return false;
            }
            return true;
        }

        [[nodiscard]] bool ContainsHphPathOrEdidMarker(std::string_view text, bool isEdid) noexcept {
            if (text.empty()) {
                return false;
            }
            if (isEdid) {
                return HeadPartPoolIndexer::ContainsCaseInsensitive(text, "00KLH_") ||
                       HeadPartPoolIndexer::ContainsCaseInsensitive(text, "KLH_") ||
                       HeadPartPoolIndexer::ContainsCaseInsensitive(text, "_HPH") ||
                       HeadPartPoolIndexer::ContainsCaseInsensitive(text, "HPH_");
            }
            return HeadPartPoolIndexer::ContainsCaseInsensitive(text, "High Poly Head") ||
                   HeadPartPoolIndexer::ContainsCaseInsensitive(text, "KL\\High Poly Head") ||
                   HeadPartPoolIndexer::ContainsCaseInsensitive(text, "KL/High Poly Head");
        }

        [[nodiscard]] const RE::TESRace::FaceRelatedData* ResolveRaceFaceData(
            const RE::TESRace* race,
            Foundation::Sex sex,
            bool isChildRace,
            BuildIndexCaches& caches) {
            if (!race) {
                return nullptr;
            }
            const auto idx = static_cast<std::size_t>(sex);
            if (race->faceRelatedData[idx]) {
                return race->faceRelatedData[idx];
            }
            if (race->morphRace &&
                (!isChildRace || caches.IsEffectiveChildRaceCached(race->morphRace)) &&
                race->morphRace->faceRelatedData[idx]) {
                return race->morphRace->faceRelatedData[idx];
            }
            return nullptr;
        }

        [[nodiscard]] bool HasValidFaceChargenTri(
            const RE::BGSHeadPart* hp,
            bool allowStaticChildFace = false) noexcept {
            if (!hp || hp->type.get() != RE::BGSHeadPart::HeadPartType::kFace || allowStaticChildFace) {
                return true;
            }
            const char* tri = hp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
            return tri != nullptr && tri[0] != '\0';
        }

        [[nodiscard]] bool IsUndeadRace(const RE::TESRace* race) noexcept {
            constexpr RE::FormID kActorTypeUndeadKeywordFormId = 0x013796u;
            return race != nullptr && race->HasKeywordID(kActorTypeUndeadKeywordFormId);
        }

        [[nodiscard]] std::string BuildCanonicalHphFaceEdid(
            const RE::TESRace* race,
            Foundation::Sex sex) {
            if (!race) {
                return {};
            }
            const std::string_view rawEdid = race->GetFormEditorID() ? race->GetFormEditorID() : "";
            const std::string norm = Core::NormalizeRaceKey(rawEdid);

            std::string_view token;
            if (norm == "nord") {
                token = "Nord";
            } else if (norm == "imperial") {
                token = "Imperial";
            } else if (norm == "breton") {
                token = "Breton";
            } else if (norm == "redguard") {
                token = "Redguard";
            } else if (norm == "highelf") {
                token = "HighElf";
            } else if (norm == "darkelf") {
                token = "DarkElf";
            } else if (norm == "woodelf") {
                token = "WoodElf";
            } else if (norm == "orc") {
                token = "Orc";
            } else if (norm == "argonian") {
                token = "Argonian";
            } else if (norm == "khajiit") {
                token = "Khajiit";
            } else {
                return {};
            }

            std::string edid = "00KLH_";
            edid += (sex == Foundation::Sex::Female) ? "FemaleHead" : "MaleHead";
            edid += token;
            if (IsUndeadRace(race)) {
                edid += "Vampire";
            }
            return edid;
        }

        void AppendUniquePart(std::vector<RE::BGSHeadPart*>& vec, RE::BGSHeadPart* part) {
            if (!part) {
                return;
            }
            for (const auto* existing : vec) {
                if (existing == part) {
                    return;
                }
            }
            vec.push_back(part);
        }

        void AddToPoolSlot(RaceSexHeadPartPool& pool, RE::BGSHeadPart* part) {
            switch (part->type.get()) {
            case RE::BGSHeadPart::HeadPartType::kFace:
                AppendUniquePart(pool.faces, part);
                break;
            case RE::BGSHeadPart::HeadPartType::kMisc:
                AppendUniquePart(pool.mouths, part);
                break;
            case RE::BGSHeadPart::HeadPartType::kEyes:
                AppendUniquePart(pool.eyes, part);
                break;
            case RE::BGSHeadPart::HeadPartType::kHair:
                AppendUniquePart(pool.hairs, part);
                break;
            case RE::BGSHeadPart::HeadPartType::kEyebrows:
                AppendUniquePart(pool.eyebrows, part);
                break;
            case RE::BGSHeadPart::HeadPartType::kFacialHair:
                AppendUniquePart(pool.facialHairs, part);
                break;
            case RE::BGSHeadPart::HeadPartType::kScar:
                AppendUniquePart(pool.scars, part);
                break;
            default:
                break;
            }
        }

        // O(1) slot insertion used only during the strictly-unique preclassified candidate pass on an empty pool.
        void AddToPoolSlotUnchecked(
            RaceSexHeadPartPool& pool,
            RE::BGSHeadPart* part,
            RE::BGSHeadPart::HeadPartType type) {
            switch (type) {
            case RE::BGSHeadPart::HeadPartType::kFace:
                pool.faces.push_back(part);
                break;
            case RE::BGSHeadPart::HeadPartType::kMisc:
                pool.mouths.push_back(part);
                break;
            case RE::BGSHeadPart::HeadPartType::kEyes:
                pool.eyes.push_back(part);
                break;
            case RE::BGSHeadPart::HeadPartType::kHair:
                pool.hairs.push_back(part);
                break;
            case RE::BGSHeadPart::HeadPartType::kEyebrows:
                pool.eyebrows.push_back(part);
                break;
            case RE::BGSHeadPart::HeadPartType::kFacialHair:
                pool.facialHairs.push_back(part);
                break;
            case RE::BGSHeadPart::HeadPartType::kScar:
                pool.scars.push_back(part);
                break;
            default:
                break;
            }
        }

        [[nodiscard]] bool HasDistinctCustomHeadMeshFromMorphRace(
            const RE::TESRace* race,
            Foundation::Sex sex,
            bool isChildRace,
            BuildIndexCaches& caches,
            bool& outSharesSameSexChargenTri) {
            outSharesSameSexChargenTri = false;
            if (!race || isChildRace || !race->morphRace || race->morphRace == race) {
                return false;
            }
            const RE::TESFile* raceOrigin = race->GetFile(0);
            if (!raceOrigin || caches.GetFileFlags(raceOrigin).isVanillaOrDlc) {
                return false;
            }
            const RE::SEX reSex =
                (sex == Foundation::Sex::Female) ? RE::SEX::kFemale : RE::SEX::kMale;
            const RE::BGSHeadPart* ownFace =
                const_cast<RE::TESRace*>(race)->GetHeadPartByType(
                    RE::BGSHeadPart::HeadPartType::kFace, reSex);
            const RE::BGSHeadPart* morphFace =
                const_cast<RE::TESRace*>(race->morphRace)->GetHeadPartByType(
                    RE::BGSHeadPart::HeadPartType::kFace, reSex);
            if (!ownFace || !morphFace) {
                return false;
            }
            if (caches.GetFileFlags(ownFace->GetFile(0)).isBaseOrHph) {
                return false;
            }
            const std::string ownModel =
                NormalizeAssetPath(ownFace->model.c_str() ? ownFace->model.c_str() : "");
            const std::string morphModel =
                NormalizeAssetPath(morphFace->model.c_str() ? morphFace->model.c_str() : "");
            if (ownModel.empty() || morphModel.empty() || ownModel == morphModel) {
                return false;
            }
            const std::string ownTri = NormalizeAssetPath(
                ownFace->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str()
                    ? ownFace->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str()
                    : "");
            const std::string morphTri = NormalizeAssetPath(
                morphFace->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str()
                    ? morphFace->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str()
                    : "");
            outSharesSameSexChargenTri = !ownTri.empty() && ownTri == morphTri;
            return true;
        }

        void CollectCanonicalSignatures(
            Foundation::TopologyPool topology,
            const RE::TESRace* race,
            bool isChildRace,
            bool hasDistinctCustomHeadMesh,
            const RaceAuthContext& raceAuth,
            BuildIndexCaches& caches,
            const RE::TESRace::FaceRelatedData* faceRelated,
            Foundation::Sex sex,
            bool smpLoaded,
            const RE::BGSHeadPart* refChildFace,
            const std::optional<Core::Float3>& childSocketCenter,
            std::vector<PreclassifiedCandidate>& allCandidates,
            std::span<const std::uint32_t> raceCandidateIndices,
            const std::vector<std::uint32_t>* ownRaceCandidates,
            std::vector<GeometrySignature>& outEyeSignatures,
            std::vector<GeometrySignature>& outBrowSignatures,
            bool& outChildFaceUsesUnisexEyes,
            bool& outAnchoredOwnCustomEyes,
            EyeNifGeoCache& eyeGeoCache) {
            outChildFaceUsesUnisexEyes = false;
            outAnchoredOwnCustomEyes = false;
            auto isOwnRaceCandidate = [&](std::uint32_t candIdx) noexcept {
                return ownRaceCandidates != nullptr &&
                       std::binary_search(
                           ownRaceCandidates->begin(), ownRaceCandidates->end(), candIdx);
            };
            auto recordIfAuthoritativeRaw = [&](const RE::BGSHeadPart* hp, bool allowEyes, bool allowBrows) {
                if (!hp) {
                    return;
                }
                const auto type = hp->type.get();
                if (type == RE::BGSHeadPart::HeadPartType::kEyes) {
                    if (!allowEyes) {
                        return;
                    }
                } else if (type == RE::BGSHeadPart::HeadPartType::kEyebrows) {
                    if (!allowBrows) {
                        return;
                    }
                } else {
                    return;
                }
                if (!raceAuth.IsAuthoritative(hp->GetFile(0), caches)) {
                    return;
                }
                if (!HeadPartPoolIndexer::IsPartCompatibleWithTopology(hp, topology, smpLoaded, isChildRace) ||
                    !HasValidFaceChargenTri(hp, isChildRace)) {
                    return;
                }
                auto sig = MakeGeometrySignature(hp);
                if (type == RE::BGSHeadPart::HeadPartType::kEyes) {
                    if (!IsBilateralTwoEyedPart(hp, eyeGeoCache)) {
                        return;
                    }
                    AppendUniqueSignature(outEyeSignatures, std::move(sig));
                } else {
                    AppendUniqueSignature(outBrowSignatures, std::move(sig));
                }
            };

            // For custom-mesh adult races distinct from their morphRace, anchor canonical eye
            // geometry from the race's own eye headparts FIRST so mismatched vanilla morphRace
            // eyes cannot bypass eyeball-center compatibility checks.
            if (!isChildRace && hasDistinctCustomHeadMesh) {
                if (faceRelated && faceRelated->headParts) {
                    for (const auto* hp : *faceRelated->headParts) {
                        if (!hp || hp->flags.all(RE::BGSHeadPart::Flag::kIsExtraPart) ||
                            hp->type.get() != RE::BGSHeadPart::HeadPartType::kEyes ||
                            (hp->GetFormFlags() & RE::BGSHeadPart::RecordFlags::kNonPlayable) != 0 ||
                            !MatchesSexFlag(hp, sex)) {
                            continue;
                        }
                        if (HeadPartPoolIndexer::IsPartCompatibleWithTopology(hp, topology, smpLoaded, false) &&
                            IsBilateralTwoEyedPart(hp, eyeGeoCache)) {
                            AppendUniqueSignature(outEyeSignatures, MakeGeometrySignature(hp));
                        }
                    }
                }
                for (const std::uint32_t candIdx : raceCandidateIndices) {
                    if (!isOwnRaceCandidate(candIdx)) {
                        continue;
                    }
                    auto& cand = allCandidates[candIdx];
                    if (cand.type != RE::BGSHeadPart::HeadPartType::kEyes ||
                        !cand.MatchesSex(sex) ||
                        cand.isNonPlayable ||
                        !cand.isPlayableFlag ||
                        !cand.IsCompatibleWith(topology, false) ||
                        !GetCandidateBilateralEye(cand, eyeGeoCache)) {
                        continue;
                    }
                    GeometrySignature sigCopy = GetCandidateSignature(cand);
                    AppendUniqueSignature(outEyeSignatures, std::move(sigCopy));
                }
                if (!outEyeSignatures.empty()) {
                    outAnchoredOwnCustomEyes = true;
                }
            }

            // For child HighPolyHead pools (e.g. high-poly RS Children add-ons shipping matched
            // high-poly eyes alongside a 3,832v head), anchor canonical eye geometry from the
            // high-poly child eye candidates FIRST so low-poly base-race eyes never mix in.
            if (isChildRace && topology == Foundation::TopologyPool::HighPolyHead) {
                const bool isMortalRace = !IsUndeadRace(race);
                const bool reqSock = childSocketCenter.has_value();
                auto tryRecordChildHpEyeSubset = [&](bool requireNonEmissive) {
                    if (!outEyeSignatures.empty()) {
                        return;
                    }
                    for (const std::uint32_t candIdx : raceCandidateIndices) {
                        auto& cand = allCandidates[candIdx];
                        if (cand.type != RE::BGSHeadPart::HeadPartType::kEyes ||
                            cand.topologyClass != Foundation::TopologyPool::HighPolyHead ||
                            !cand.isChildExclusiveValidRaces ||
                            !cand.MatchesSex(sex) ||
                            !cand.IsCompatibleWith(topology, true)) {
                            continue;
                        }
                        if (reqSock &&
                            !IsEyeAlignedWithOptionalSocket(cand.part, childSocketCenter, eyeGeoCache)) {
                            continue;
                        }
                        if (requireNonEmissive && isMortalRace &&
                            IsEmissiveEyePart(cand.part, eyeGeoCache)) {
                            continue;
                        }
                        if (!GetCandidateBilateralEye(cand, eyeGeoCache)) {
                            continue;
                        }
                        GeometrySignature sigCopy = GetCandidateSignature(cand);
                        AppendUniqueSignature(outEyeSignatures, std::move(sigCopy));
                    }
                };
                tryRecordChildHpEyeSubset(/*requireNonEmissive=*/true);
                tryRecordChildHpEyeSubset(/*requireNonEmissive=*/false);
            }

            // For child races, anchor canonical eye geometry from the winning race record's
            // faceRelated->headParts FIRST (supporting unisex female-derived child heads like RSC
            // where a male child race lists female-flagged eyes in its male headParts array), so
            // untouched Skyrim.esm HeadPartsChildren records never override a child overhaul.
            if (isChildRace && outEyeSignatures.empty() && faceRelated && faceRelated->headParts) {
                std::vector<const RE::BGSHeadPart*> faceRelEyes;
                for (const auto* hp : *faceRelated->headParts) {
                    if (!hp || hp->flags.all(RE::BGSHeadPart::Flag::kIsExtraPart) ||
                        hp->type.get() != RE::BGSHeadPart::HeadPartType::kEyes) {
                        continue;
                    }
                    if (!raceAuth.IsAuthoritative(hp->GetFile(0), caches) ||
                        !HeadPartPoolIndexer::IsPartCompatibleWithTopology(hp, topology, smpLoaded, true) ||
                        !IsBilateralTwoEyedPart(hp, eyeGeoCache)) {
                        continue;
                    }
                    faceRelEyes.push_back(hp);
                }
                const bool isMortalRace = !IsUndeadRace(race);
                auto tryRecordChildEyeSubset = [&](bool requireSocket,
                                                   bool requireNonEmissive,
                                                   bool requireWinningPlugin,
                                                   bool requireSex) {
                    if (!outEyeSignatures.empty()) {
                        return;
                    }
                    for (const auto* hp : faceRelEyes) {
                        if (requireSocket && !IsEyeAlignedWithOptionalSocket(hp, childSocketCenter, eyeGeoCache)) {
                            continue;
                        }
                        if (requireNonEmissive && isMortalRace && IsEmissiveEyePart(hp, eyeGeoCache)) {
                            continue;
                        }
                        if (requireWinningPlugin &&
                            !IsFromWinningNonVanillaRaceOrFacePlugin(hp, race, refChildFace)) {
                            continue;
                        }
                        if (requireSex && !MatchesSexFlag(hp, sex)) {
                            continue;
                        }
                        AppendUniqueSignature(outEyeSignatures, MakeGeometrySignature(hp));
                        if (!MatchesSexFlag(hp, sex)) {
                            outChildFaceUsesUnisexEyes = true;
                        }
                    }
                };
                const bool reqSock = childSocketCenter.has_value();
                for (const bool reqNonEmissive : { true, false }) {
                    tryRecordChildEyeSubset(reqSock, reqNonEmissive, /*requireWinningPlugin=*/true, /*requireSex=*/true);
                    tryRecordChildEyeSubset(reqSock, reqNonEmissive, /*requireWinningPlugin=*/true, /*requireSex=*/false);
                    tryRecordChildEyeSubset(reqSock, reqNonEmissive, /*requireWinningPlugin=*/false, /*requireSex=*/true);
                    tryRecordChildEyeSubset(reqSock, reqNonEmissive, /*requireWinningPlugin=*/false, /*requireSex=*/false);
                }
            }

            const bool harvestAllCandidateEyes =
                (!isChildRace && !outAnchoredOwnCustomEyes) || outEyeSignatures.empty();
            std::vector<std::uint32_t> childFallbackCandidateEyeIndices;
            for (const std::uint32_t candIdx : raceCandidateIndices) {
                auto& cand = allCandidates[candIdx];
                const auto type = cand.type;
                if (type != RE::BGSHeadPart::HeadPartType::kEyes &&
                    type != RE::BGSHeadPart::HeadPartType::kEyebrows) {
                    continue;
                }
                if (type == RE::BGSHeadPart::HeadPartType::kEyes && !harvestAllCandidateEyes) {
                    continue;
                }
                if (!cand.MatchesSex(sex)) {
                    continue;
                }
                if (cand.isNonPlayable && !(isChildRace && cand.isChildExclusiveValidRaces)) {
                    continue;
                }
                if (isChildRace && !cand.isChildExclusiveValidRaces) {
                    continue;
                }
                if (!cand.isPlayableFlag && !isChildRace) {
                    continue;
                }
                if (!raceAuth.IsAuthoritative(cand.originFile, cand.isBaseOrHphOrigin) ||
                    !cand.IsCompatibleWith(topology, isChildRace)) {
                    continue;
                }
                if (type == RE::BGSHeadPart::HeadPartType::kEyes) {
                    if (isChildRace) {
                        if (childSocketCenter.has_value() &&
                            !IsEyeAlignedWithOptionalSocket(cand.part, childSocketCenter, eyeGeoCache)) {
                            continue;
                        }
                        if (GetCandidateBilateralEye(cand, eyeGeoCache)) {
                            childFallbackCandidateEyeIndices.push_back(candIdx);
                        }
                        continue;
                    }
                    if (!GetCandidateBilateralEye(cand, eyeGeoCache)) {
                        continue;
                    }
                    GeometrySignature sigCopy = GetCandidateSignature(cand);
                    AppendUniqueSignature(outEyeSignatures, std::move(sigCopy));
                } else {
                    GeometrySignature sigCopy = GetCandidateSignature(cand);
                    AppendUniqueSignature(outBrowSignatures, std::move(sigCopy));
                }
            }

            if (isChildRace && harvestAllCandidateEyes && !childFallbackCandidateEyeIndices.empty()) {
                const bool isMortalRace = !IsUndeadRace(race);
                auto tryRecordFallbackSubset = [&](bool requireNonEmissive,
                                                   bool requireWinningPlugin,
                                                   bool requireChargen) {
                    if (!outEyeSignatures.empty()) {
                        return;
                    }
                    for (const std::uint32_t candIdx : childFallbackCandidateEyeIndices) {
                        auto& cand = allCandidates[candIdx];
                        if (requireNonEmissive && isMortalRace && IsEmissiveEyePart(cand.part, eyeGeoCache)) {
                            continue;
                        }
                        if (requireWinningPlugin &&
                            !IsFromWinningNonVanillaRaceOrFacePlugin(cand.part, race, refChildFace)) {
                            continue;
                        }
                        if (requireChargen && !cand.hasChargenTri) {
                            continue;
                        }
                        GeometrySignature sigCopy = GetCandidateSignature(cand);
                        AppendUniqueSignature(outEyeSignatures, std::move(sigCopy));
                    }
                };
                for (const bool reqNonEmissive : { true, false }) {
                    tryRecordFallbackSubset(reqNonEmissive, /*requireWinningPlugin=*/true, /*requireChargen=*/true);
                    tryRecordFallbackSubset(reqNonEmissive, /*requireWinningPlugin=*/true, /*requireChargen=*/false);
                    tryRecordFallbackSubset(reqNonEmissive, /*requireWinningPlugin=*/false, /*requireChargen=*/true);
                    tryRecordFallbackSubset(reqNonEmissive, /*requireWinningPlugin=*/false, /*requireChargen=*/false);
                }
            }

            if (faceRelated && faceRelated->headParts) {
                for (const auto* hp : *faceRelated->headParts) {
                    if (!hp || hp->flags.all(RE::BGSHeadPart::Flag::kIsExtraPart) ||
                        (!isChildRace &&
                         (hp->GetFormFlags() & RE::BGSHeadPart::RecordFlags::kNonPlayable) != 0) ||
                        !MatchesSexFlag(hp, sex)) {
                        continue;
                    }
                    recordIfAuthoritativeRaw(
                        hp, !isChildRace && !outAnchoredOwnCustomEyes, /*allowBrows=*/true);
                }
            }
        }

        [[nodiscard]] bool IsCrownBaldHairMeshFromCachedBytes(
            const RE::BGSHeadPart* hp,
            std::unordered_map<std::string, bool>& cache,
            const std::unordered_map<std::string, std::vector<std::uint8_t>>& nifBytesCache,
            std::size_t& filteredCounter) {
            if (!hp || hp->type.get() != RE::BGSHeadPart::HeadPartType::kHair ||
                hp->model.c_str() == nullptr || hp->model.c_str()[0] == '\0') {
                return false;
            }
            const std::string cacheKey = NormalizeAssetPath(hp->model.c_str());
            if (cacheKey.empty()) {
                return false;
            }
            if (const auto it = cache.find(cacheKey); it != cache.end()) {
                return it->second;
            }

            bool isBald = false;
            if (const auto bit = nifBytesCache.find(cacheKey); bit != nifBytesCache.end()) {
                if (!bit->second.empty()) {
                    isBald = Core::IsHairMeshCrownSparse(bit->second);
                }
            } else {
                const std::string vfsPath = BuildMeshVfsPath(hp->model.c_str());
                std::vector<std::uint8_t> nifBytes;
                if (!vfsPath.empty() && ReadVfsFileBytes(vfsPath, nifBytes)) {
                    isBald = Core::IsHairMeshCrownSparse(nifBytes);
                }
            }
            if (isBald) {
                ++filteredCounter;
            }
            cache.emplace(cacheKey, isBald);
            return isBald;
        }

        [[nodiscard]] bool GetCandidateCrownBaldHair(
            PreclassifiedCandidate& cand,
            std::unordered_map<std::string, bool>& crownBaldHairCache,
            const std::unordered_map<std::string, std::vector<std::uint8_t>>& nifBytesCache,
            std::size_t& crownBaldCount) {
            if (cand.crownBaldHairState < 0) {
                cand.crownBaldHairState =
                    IsCrownBaldHairMeshFromCachedBytes(
                        cand.part, crownBaldHairCache, nifBytesCache, crownBaldCount)
                        ? 1
                        : 0;
            }
            return cand.crownBaldHairState == 1;
        }

        void PopulateRaceSexPool(
            RaceSexHeadPartPool& pool,
            Foundation::TopologyPool topology,
            const RE::TESRace* race,
            bool isChildRace,
            const RaceAuthContext& raceAuth,
            BuildIndexCaches& caches,
            const RE::TESRace::FaceRelatedData* faceRelated,
            const std::unordered_set<const RE::BGSHeadPart*>& ownRaceHeadParts,
            Foundation::Sex sex,
            bool smpLoaded,
            std::vector<PreclassifiedCandidate>& allCandidates,
            std::span<const std::uint32_t> raceCandidateIndices,
            const std::vector<std::uint32_t>* ownRaceCandidates,
            const std::unordered_set<const RE::TESFile*>& pluginsWithNonPresetNpcs,
            const std::unordered_set<const RE::TESFile*>& raceDefiningPlugins,
            const std::unordered_map<const RE::BGSHeadPart*, std::uint32_t>& npcUsageCount,
            const std::unordered_map<const RE::BGSHeadPart*, std::array<std::uint32_t, 2>>& npcSexUsageCount,
            std::unordered_map<std::string, bool>& crownBaldHairCache,
            std::size_t& crownBaldCount,
            std::unordered_map<std::string, bool>& childHairEligibleCache,
            std::unordered_map<std::string, std::vector<std::uint8_t>>& childNifBytesCache,
            HeadSocketCache& childHeadSocketCache,
            EyeNifGeoCache& eyeGeoCache) {
            bool customHeadSharesMorphChargenTri = false;
            const bool hasDistinctCustomHeadMesh = HasDistinctCustomHeadMeshFromMorphRace(
                race, sex, isChildRace, caches, customHeadSharesMorphChargenTri);
            auto isOwnRaceCandidate = [&](std::uint32_t candIdx) noexcept {
                return ownRaceCandidates != nullptr &&
                       std::binary_search(
                           ownRaceCandidates->begin(), ownRaceCandidates->end(), candIdx);
            };
            const RE::SEX reSexEarly =
                (sex == Foundation::Sex::Female) ? RE::SEX::kFemale : RE::SEX::kMale;
            const RE::BGSHeadPart* refChildFace = nullptr;
            if (isChildRace && race) {
                if (topology == Foundation::TopologyPool::HighPolyHead) {
                    for (const std::uint32_t candIdx : raceCandidateIndices) {
                        const auto& cand = allCandidates[candIdx];
                        if (cand.type != RE::BGSHeadPart::HeadPartType::kFace ||
                            cand.topologyClass != Foundation::TopologyPool::HighPolyHead ||
                            !cand.isChildExclusiveValidRaces ||
                            !cand.MatchesSex(sex) ||
                            !cand.hasChargenTri) {
                            continue;
                        }
                        const bool directlyAllowsRace =
                            (cand.part->validRaces != nullptr && cand.part->validRaces->HasForm(race)) ||
                            (!ownRaceHeadParts.empty() && ownRaceHeadParts.contains(cand.part));
                        if (directlyAllowsRace) {
                            refChildFace = cand.part;
                            break;
                        }
                    }
                    if (!refChildFace) {
                        return;
                    }
                } else {
                    refChildFace = const_cast<RE::TESRace*>(race)->GetHeadPartByType(
                        RE::BGSHeadPart::HeadPartType::kFace, reSexEarly);
                    if (!refChildFace && faceRelated && faceRelated->headParts) {
                        for (const auto* entry : *faceRelated->headParts) {
                            if (entry && entry->type.get() == RE::BGSHeadPart::HeadPartType::kFace) {
                                refChildFace = entry;
                                break;
                            }
                        }
                    }
                }
            }
            const std::optional<Core::Float3> childSocketCenter =
                isChildRace
                    ? ProbeChildFaceSocketCenter(refChildFace, childHeadSocketCache, childNifBytesCache)
                    : std::nullopt;
            std::vector<GeometrySignature> canonicalEyeSignatures;
            std::vector<GeometrySignature> canonicalBrowSignatures;
            bool childFaceUsesUnisexEyes = false;
            bool anchoredOwnCustomEyes = false;
            CollectCanonicalSignatures(
                topology,
                race,
                isChildRace,
                hasDistinctCustomHeadMesh,
                raceAuth,
                caches,
                faceRelated,
                sex,
                smpLoaded,
                refChildFace,
                childSocketCenter,
                allCandidates,
                raceCandidateIndices,
                ownRaceCandidates,
                canonicalEyeSignatures,
                canonicalBrowSignatures,
                childFaceUsesUnisexEyes,
                anchoredOwnCustomEyes,
                eyeGeoCache);

            const std::string canonicalHphFaceEdid =
                (topology == Foundation::TopologyPool::HighPolyHead && !isChildRace)
                    ? BuildCanonicalHphFaceEdid(race, sex)
                    : std::string{};
            const RE::TESFile* raceOriginFile = race ? race->GetFile(0) : nullptr;
            const bool raceOriginIsVanillaOrDlc =
                (raceOriginFile == nullptr) || caches.GetFileFlags(raceOriginFile).isVanillaOrDlc;
            auto isListedInOwnRaceHeadParts = [&](const RE::BGSHeadPart* hp) noexcept {
                return hp != nullptr && !ownRaceHeadParts.empty() && ownRaceHeadParts.contains(hp);
            };
            auto passesHphFaceFilter = [&](const RE::BGSHeadPart* hp, RE::BGSHeadPart::HeadPartType type) {
                if (topology != Foundation::TopologyPool::HighPolyHead ||
                    type != RE::BGSHeadPart::HeadPartType::kFace) {
                    return true;
                }
                if (!canonicalHphFaceEdid.empty()) {
                    const std::string_view faceEdid = hp->GetFormEditorID() ? hp->GetFormEditorID() : "";
                    return HeadPartPoolIndexer::EqualsCaseInsensitive(faceEdid, canonicalHphFaceEdid);
                }
                const bool listedInOwn = isListedInOwnRaceHeadParts(hp);
                const bool directlyAllowsRace =
                    (hp->validRaces != nullptr && hp->validRaces->HasForm(race)) || listedInOwn;
                if (!directlyAllowsRace) {
                    return false;
                }
                if (isChildRace || raceOriginIsVanillaOrDlc) {
                    return true;
                }
                const bool fromCustomPlugin =
                    hp->GetFile(0) != nullptr && !caches.GetFileFlags(hp->GetFile(0)).isBaseOrHph;
                const bool hasCustomValidRacesList =
                    hp->validRaces != nullptr &&
                    hp->validRaces->GetFile(0) != nullptr &&
                    !caches.GetFileFlags(hp->validRaces->GetFile(0)).isBaseOrHph;
                const bool hasRaceOwnedTextureSet =
                    hp->textureSet != nullptr && hp->textureSet->GetFile(0) == raceOriginFile;
                return fromCustomPlugin || hasCustomValidRacesList || hasRaceOwnedTextureSet ||
                       listedInOwn;
            };

            std::vector<RE::BGSHeadPart*> baldFallbackHairs;
            std::vector<std::uint32_t> deferredMixedChildHairIndices;
            std::vector<RE::BGSHeadPart*> deferredMorphRaceHairs;
            std::vector<RE::BGSHeadPart*> deferredMorphRaceBrows;
            for (const std::uint32_t candIdx : raceCandidateIndices) {
                auto& cand = allCandidates[candIdx];
                auto* hp = cand.part;
                const auto type = cand.type;
                const bool isOwnCand = isOwnRaceCandidate(candIdx);
                if (type == RE::BGSHeadPart::HeadPartType::kMisc &&
                    !raceAuth.IsAuthoritative(cand.originFile, cand.isBaseOrHphOrigin)) {
                    continue;
                }
                if (!cand.IsCompatibleWith(topology, isChildRace)) {
                    continue;
                }
                const bool relaxUnisexChildEyeSex =
                    isChildRace && childFaceUsesUnisexEyes &&
                    type == RE::BGSHeadPart::HeadPartType::kEyes &&
                    cand.isChildExclusiveValidRaces;
                if (!(relaxUnisexChildEyeSex || cand.MatchesSex(sex)) ||
                    !cand.AllowsHairSex(sex, isChildRace)) {
                    continue;
                }
                const bool isChildDedicated =
                    !isChildRace ||
                    cand.isChildExclusiveValidRaces ||
                    isListedInOwnRaceHeadParts(hp);
                if (cand.isNonPlayable && !(isChildRace && isChildDedicated)) {
                    continue;
                }
                if (!cand.isPlayableFlag && !(isChildRace && isChildDedicated)) {
                    continue;
                }
                if (isChildRace && !isChildDedicated &&
                    (type == RE::BGSHeadPart::HeadPartType::kFace ||
                     type == RE::BGSHeadPart::HeadPartType::kFacialHair ||
                     type == RE::BGSHeadPart::HeadPartType::kScar)) {
                    continue;
                }
                // On custom adult races shipping a distinct sculpted kFace mesh from their morphRace,
                // never pull morphRace beards/scars onto the custom skull, and defer morphRace hairs
                // (and same-chargen eyebrows) as fallbacks only when the race defines none of its own.
                if (hasDistinctCustomHeadMesh && !isOwnCand && !isListedInOwnRaceHeadParts(hp)) {
                    if (type == RE::BGSHeadPart::HeadPartType::kFacialHair ||
                        type == RE::BGSHeadPart::HeadPartType::kScar) {
                        continue;
                    }
                    if (type == RE::BGSHeadPart::HeadPartType::kEyebrows && !customHeadSharesMorphChargenTri) {
                        continue;
                    }
                }
                if (!cand.HasValidFaceChargenTri(isChildRace) || !passesHphFaceFilter(hp, type)) {
                    continue;
                }
                const bool allowAuthGeoBypass =
                    isChildDedicated &&
                    !(anchoredOwnCustomEyes &&
                      type == RE::BGSHeadPart::HeadPartType::kEyes &&
                      !isOwnCand &&
                      !isListedInOwnRaceHeadParts(hp));
                if (!PassesCanonicalGeometryGateForCandidate(
                        cand,
                        isChildRace,
                        raceAuth,
                        canonicalEyeSignatures,
                        canonicalBrowSignatures,
                        eyeGeoCache,
                        allowAuthGeoBypass)) {
                    continue;
                }
                if (isChildRace && type == RE::BGSHeadPart::HeadPartType::kEyes &&
                    !IsEyeAlignedWithOptionalSocket(hp, childSocketCenter, eyeGeoCache)) {
                    continue;
                }
                if (hasDistinctCustomHeadMesh && !isOwnCand && !isListedInOwnRaceHeadParts(hp)) {
                    if (type == RE::BGSHeadPart::HeadPartType::kHair) {
                        deferredMorphRaceHairs.push_back(hp);
                        continue;
                    }
                    if (type == RE::BGSHeadPart::HeadPartType::kEyebrows) {
                        deferredMorphRaceBrows.push_back(hp);
                        continue;
                    }
                }
                if (type == RE::BGSHeadPart::HeadPartType::kHair && isChildRace) {
                    if (!isChildDedicated) {
                        deferredMixedChildHairIndices.push_back(candIdx);
                        continue;
                    }
                    if (!IsEligibleChildHairMesh(hp, refChildFace, childHairEligibleCache, childNifBytesCache)) {
                        continue;
                    }
                    if (GetCandidateCrownBaldHair(cand, crownBaldHairCache, childNifBytesCache, crownBaldCount)) {
                        baldFallbackHairs.push_back(hp);
                        continue;
                    }
                }
                AddToPoolSlotUnchecked(pool, hp, type);
            }

            if (faceRelated && faceRelated->headParts) {
                for (auto* hp : *faceRelated->headParts) {
                    if (!hp) {
                        continue;
                    }
                    const auto type = hp->type.get();
                    if (type == RE::BGSHeadPart::HeadPartType::kMisc &&
                        !raceAuth.IsAuthoritative(hp->GetFile(0), caches)) {
                        continue;
                    }
                    if (!HeadPartPoolIndexer::IsPartCompatibleWithTopology(hp, topology, smpLoaded, isChildRace)) {
                        continue;
                    }
                    if (!raceAuth.IsAuthoritative(hp->GetFile(0), caches) &&
                        IsBespokeFollowerPart(hp, pluginsWithNonPresetNpcs, raceDefiningPlugins, npcUsageCount, caches)) {
                        continue;
                    }
                    const bool allowUnisexFaceRelChildEye =
                        isChildRace && childFaceUsesUnisexEyes &&
                        type == RE::BGSHeadPart::HeadPartType::kEyes;
                    if ((!allowUnisexFaceRelChildEye && !MatchesSexFlag(hp, sex)) ||
                        !PassesUnflaggedHairOwnershipSexGate(hp, sex, isChildRace, npcSexUsageCount)) {
                        continue;
                    }
                    if (!isChildRace &&
                        (hp->GetFormFlags() & RE::BGSHeadPart::RecordFlags::kNonPlayable) != 0) {
                        continue;
                    }
                    if (!isChildRace &&
                        type != RE::BGSHeadPart::HeadPartType::kFace &&
                        type != RE::BGSHeadPart::HeadPartType::kMisc &&
                        !hp->flags.all(RE::BGSHeadPart::Flag::kPlayable)) {
                        continue;
                    }
                    if (!HasValidFaceChargenTri(hp, isChildRace) || !passesHphFaceFilter(hp, type)) {
                        continue;
                    }
                    if (!PassesCanonicalGeometryGate(
                            hp, isChildRace, raceAuth, caches, canonicalEyeSignatures, canonicalBrowSignatures, eyeGeoCache, true)) {
                        continue;
                    }
                    if (isChildRace && type == RE::BGSHeadPart::HeadPartType::kEyes &&
                        !IsEyeAlignedWithOptionalSocket(hp, childSocketCenter, eyeGeoCache)) {
                        continue;
                    }
                    if (type == RE::BGSHeadPart::HeadPartType::kHair && isChildRace) {
                        if (!IsEligibleChildHairMesh(hp, refChildFace, childHairEligibleCache, childNifBytesCache)) {
                            continue;
                        }
                        if (IsCrownBaldHairMeshFromCachedBytes(
                                hp, crownBaldHairCache, childNifBytesCache, crownBaldCount)) {
                            baldFallbackHairs.push_back(hp);
                            continue;
                        }
                    }
                    AddToPoolSlot(pool, hp);
                }
            }

            if (pool.hairs.empty() && !baldFallbackHairs.empty()) {
                for (auto* hp : baldFallbackHairs) {
                    AddToPoolSlot(pool, hp);
                }
            }
            if (pool.hairs.empty() && !deferredMorphRaceHairs.empty()) {
                for (auto* hp : deferredMorphRaceHairs) {
                    AddToPoolSlot(pool, hp);
                }
            }
            if (pool.eyebrows.empty() && !deferredMorphRaceBrows.empty()) {
                for (auto* hp : deferredMorphRaceBrows) {
                    AddToPoolSlot(pool, hp);
                }
            }
            if (isChildRace && pool.hairs.empty() && !deferredMixedChildHairIndices.empty()) {
                std::vector<RE::BGSHeadPart*> mixedListChildFallbackHairs;
                std::vector<RE::BGSHeadPart*> mixedListChildBaldFallbackHairs;
                for (const std::uint32_t candIdx : deferredMixedChildHairIndices) {
                    auto& cand = allCandidates[candIdx];
                    auto* hp = cand.part;
                    if (!IsEligibleChildHairMesh(hp, refChildFace, childHairEligibleCache, childNifBytesCache)) {
                        continue;
                    }
                    if (GetCandidateCrownBaldHair(cand, crownBaldHairCache, childNifBytesCache, crownBaldCount)) {
                        mixedListChildBaldFallbackHairs.push_back(hp);
                        continue;
                    }
                    mixedListChildFallbackHairs.push_back(hp);
                }
                const auto& childFallbackSrc = !mixedListChildFallbackHairs.empty()
                                                   ? mixedListChildFallbackHairs
                                                   : mixedListChildBaldFallbackHairs;
                for (auto* hp : childFallbackSrc) {
                    AddToPoolSlot(pool, hp);
                }
            }

            const RE::SEX reSex =
                (sex == Foundation::Sex::Female) ? RE::SEX::kFemale : RE::SEX::kMale;
            const bool canUseMorphRace =
                race->morphRace != nullptr &&
                (!isChildRace || caches.IsEffectiveChildRaceCached(race->morphRace));
            if (topology == Foundation::TopologyPool::HighPolyHead) {
                if (!canonicalHphFaceEdid.empty()) {
                    for (auto* face : pool.faces) {
                        const std::string_view faceEdid =
                            face->GetFormEditorID() ? face->GetFormEditorID() : "";
                        if (HeadPartPoolIndexer::EqualsCaseInsensitive(faceEdid, canonicalHphFaceEdid)) {
                            pool.primaryFace = face;
                            break;
                        }
                    }
                } else if (raceOriginFile != nullptr) {
                    for (auto* face : pool.faces) {
                        const bool matchesRaceAssets =
                            (face->GetFile(0) == raceOriginFile) ||
                            (face->textureSet && face->textureSet->GetFile(0) == raceOriginFile) ||
                            (face->validRaces && face->validRaces->GetFile(0) == raceOriginFile);
                        if (matchesRaceAssets) {
                            pool.primaryFace = face;
                            break;
                        }
                    }
                }
                if (!pool.primaryFace && !pool.faces.empty()) {
                    pool.primaryFace = pool.faces.front();
                }
            } else {
                auto tryRaceFace = [&](const RE::TESRace* r) -> RE::BGSHeadPart* {
                    if (!r) {
                        return nullptr;
                    }
                    auto* part = const_cast<RE::TESRace*>(r)->GetHeadPartByType(
                        RE::BGSHeadPart::HeadPartType::kFace, reSex);
                    if (part &&
                        HeadPartPoolIndexer::IsPartCompatibleWithTopology(part, topology, smpLoaded, isChildRace) &&
                        HasValidFaceChargenTri(part, isChildRace)) {
                        return part;
                    }
                    return nullptr;
                };
                pool.primaryFace = tryRaceFace(race);
                if (!pool.primaryFace && canUseMorphRace) {
                    pool.primaryFace = tryRaceFace(race->morphRace);
                }
                if (!pool.primaryFace && !pool.faces.empty()) {
                    pool.primaryFace = pool.faces.front();
                }
                if (pool.primaryFace) {
                    AppendUniquePart(pool.faces, pool.primaryFace);
                }
            }

            auto tryRaceMouth = [&](const RE::TESRace* r) -> RE::BGSHeadPart* {
                if (!r) {
                    return nullptr;
                }
                auto isEligibleMouth = [&](RE::BGSHeadPart* part) {
                    return part != nullptr &&
                           part->type.get() == RE::BGSHeadPart::HeadPartType::kMisc &&
                           !part->flags.all(RE::BGSHeadPart::Flag::kIsExtraPart) &&
                           (isChildRace ||
                            (part->GetFormFlags() & RE::BGSHeadPart::RecordFlags::kNonPlayable) == 0) &&
                           MatchesSexFlag(part, sex) &&
                           raceAuth.IsAuthoritative(part->GetFile(0), caches) &&
                           HeadPartPoolIndexer::IsPartCompatibleWithTopology(part, topology, smpLoaded, isChildRace);
                };
                auto mouthSpecificityKey = [&](const RE::BGSHeadPart* part, std::size_t orderIdx) noexcept {
                    const bool hasExtra = !part->extraParts.empty();
                    const bool fromRacePlugin =
                        (r->GetFile(0) != nullptr && part->GetFile(0) == r->GetFile(0)) ||
                        (r->GetFile() != nullptr && part->GetFile(0) == r->GetFile());
                    const std::uint32_t invValidRaces =
                        (part->validRaces != nullptr && !part->validRaces->forms.empty())
                            ? (0xFFFFFFFFu - static_cast<std::uint32_t>(part->validRaces->forms.size()))
                            : 0u;
                    const bool hasTxst = (part->textureSet != nullptr);
                    return std::tuple{ hasExtra, fromRacePlugin, invValidRaces, hasTxst, orderIdx };
                };

                RE::BGSHeadPart* best = nullptr;
                std::size_t bestOrder = 0u;
                if (const auto* fr = r->faceRelatedData[static_cast<std::size_t>(reSex)];
                    fr && fr->headParts) {
                    std::size_t idx = 0u;
                    for (auto* part : *fr->headParts) {
                        ++idx;
                        if (!isEligibleMouth(part)) {
                            continue;
                        }
                        if (!best || mouthSpecificityKey(part, idx) > mouthSpecificityKey(best, bestOrder)) {
                            best = part;
                            bestOrder = idx;
                        }
                    }
                }
                if (best) {
                    return best;
                }
                auto* part = const_cast<RE::TESRace*>(r)->GetHeadPartByType(
                    RE::BGSHeadPart::HeadPartType::kMisc, reSex);
                return isEligibleMouth(part) ? part : nullptr;
            };
            RE::BGSHeadPart* raceNativeMouth = tryRaceMouth(race);
            const bool preserveRaceNativeMouth =
                (raceNativeMouth != nullptr) &&
                (!raceNativeMouth->extraParts.empty() ||
                 (!raceOriginIsVanillaOrDlc &&
                  raceNativeMouth->GetFile(0) == raceOriginFile &&
                  (raceNativeMouth->textureSet != nullptr ||
                   (raceNativeMouth->validRaces != nullptr &&
                    !raceNativeMouth->validRaces->forms.empty() &&
                    raceNativeMouth->validRaces->forms.size() <= 2u))));
            if (preserveRaceNativeMouth) {
                pool.primaryMouth = raceNativeMouth;
            } else if (topology == Foundation::TopologyPool::HighPolyHead) {
                for (auto* mouth : pool.mouths) {
                    if (HeadPartPoolIndexer::ClassifyHeadPart(mouth) ==
                        Foundation::TopologyPool::HighPolyHead) {
                        pool.primaryMouth = mouth;
                        break;
                    }
                }
            }
            if (!pool.primaryMouth) {
                pool.primaryMouth = raceNativeMouth;
            }
            if (!pool.primaryMouth && canUseMorphRace) {
                pool.primaryMouth = tryRaceMouth(race->morphRace);
            }
            if (!pool.primaryMouth && !pool.mouths.empty()) {
                pool.primaryMouth = pool.mouths.front();
            }
            if (pool.primaryMouth) {
                AppendUniquePart(pool.mouths, pool.primaryMouth);
            }

            auto tryRaceEye = [&](const RE::TESRace* r) -> RE::BGSHeadPart* {
                if (!r) {
                    return nullptr;
                }
                auto isEligibleEye = [&](RE::BGSHeadPart* part) {
                    if (!part || part->type.get() != RE::BGSHeadPart::HeadPartType::kEyes ||
                        part->flags.all(RE::BGSHeadPart::Flag::kIsExtraPart)) {
                        return false;
                    }
                    if (!isChildRace &&
                        (part->GetFormFlags() & RE::BGSHeadPart::RecordFlags::kNonPlayable) != 0) {
                        return false;
                    }
                    if (!(isChildRace && childFaceUsesUnisexEyes) && !MatchesSexFlag(part, sex)) {
                        return false;
                    }
                    if (!HeadPartPoolIndexer::IsPartCompatibleWithTopology(part, topology, smpLoaded, isChildRace) ||
                        !PassesCanonicalGeometryGate(
                            part, isChildRace, raceAuth, caches, canonicalEyeSignatures, canonicalBrowSignatures, eyeGeoCache, true)) {
                        return false;
                    }
                    if (isChildRace && !IsEyeAlignedWithOptionalSocket(part, childSocketCenter, eyeGeoCache)) {
                        return false;
                    }
                    return true;
                };
                const bool isMortalRace = !IsUndeadRace(race);
                auto eyeSpecificityKey = [&](const RE::BGSHeadPart* part, std::size_t orderIdx) {
                    const bool nonEmissiveForMortal = !isMortalRace || !IsEmissiveEyePart(part, eyeGeoCache);
                    const bool fromWinningPlugin =
                        IsFromWinningNonVanillaRaceOrFacePlugin(part, r, pool.primaryFace ? pool.primaryFace : refChildFace);
                    const bool hasChargen = HasChargenMorphTri(part);
                    const bool matchesSex = MatchesSexFlag(part, sex);
                    const bool hasTxst = (part->textureSet != nullptr);
                    const std::size_t invOrder = (std::numeric_limits<std::size_t>::max)() - orderIdx;
                    return std::tuple{ nonEmissiveForMortal, fromWinningPlugin, hasChargen, matchesSex, hasTxst, invOrder };
                };

                RE::BGSHeadPart* best = nullptr;
                std::size_t bestOrder = 0u;
                if (const auto* fr = r->faceRelatedData[static_cast<std::size_t>(reSex)];
                    fr && fr->headParts) {
                    std::size_t idx = 0u;
                    for (auto* part : *fr->headParts) {
                        ++idx;
                        if (!isEligibleEye(part)) {
                            continue;
                        }
                        if (!best || eyeSpecificityKey(part, idx) > eyeSpecificityKey(best, bestOrder)) {
                            best = part;
                            bestOrder = idx;
                        }
                    }
                }
                if (best) {
                    return best;
                }
                auto* part = const_cast<RE::TESRace*>(r)->GetHeadPartByType(
                    RE::BGSHeadPart::HeadPartType::kEyes, reSex);
                return isEligibleEye(part) ? part : nullptr;
            };
            pool.primaryEye = tryRaceEye(race);
            if (!pool.primaryEye && canUseMorphRace) {
                pool.primaryEye = tryRaceEye(race->morphRace);
            }
            if (!pool.primaryEye && !pool.eyes.empty()) {
                const bool isMortalRace = !IsUndeadRace(race);
                RE::BGSHeadPart* bestPoolEye = pool.eyes.front();
                auto poolEyeRank = [&](const RE::BGSHeadPart* part) {
                    const bool nonEmissiveForMortal = !isMortalRace || !IsEmissiveEyePart(part, eyeGeoCache);
                    const bool fromWinningPlugin =
                        IsFromWinningNonVanillaRaceOrFacePlugin(
                            part, race, pool.primaryFace ? pool.primaryFace : refChildFace);
                    const bool hasChargen = HasChargenMorphTri(part);
                    const bool matchesSex = MatchesSexFlag(part, sex);
                    const bool hasTxst = (part->textureSet != nullptr);
                    return std::tuple{ nonEmissiveForMortal, fromWinningPlugin, hasChargen, matchesSex, hasTxst };
                };
                auto bestRank = poolEyeRank(bestPoolEye);
                for (std::size_t i = 1u; i < pool.eyes.size(); ++i) {
                    auto* cand = pool.eyes[i];
                    if (!cand) {
                        continue;
                    }
                    const auto rnk = poolEyeRank(cand);
                    if (rnk > bestRank) {
                        bestRank = rnk;
                        bestPoolEye = cand;
                    }
                }
                pool.primaryEye = bestPoolEye;
            }
            if (pool.primaryEye) {
                const auto it = std::ranges::find(pool.eyes, pool.primaryEye);
                if (it == pool.eyes.end()) {
                    pool.eyes.insert(pool.eyes.begin(), pool.primaryEye);
                } else if (it != pool.eyes.begin()) {
                    std::rotate(pool.eyes.begin(), it, it + 1);
                }
            }
        }

    }  // namespace

    HeadPartPoolIndexer& HeadPartPoolIndexer::GetSingleton() noexcept {
        static HeadPartPoolIndexer instance;
        return instance;
    }

    bool HeadPartPoolIndexer::ContainsCaseInsensitive(
        std::string_view haystack,
        std::string_view needle) noexcept {
        if (needle.empty() || haystack.size() < needle.size()) {
            return false;
        }
        const char firstNeedle = AsciiToLower(needle[0]);
        const std::size_t limit = haystack.size() - needle.size();
        for (std::size_t i = 0; i <= limit; ++i) {
            if (AsciiToLower(haystack[i]) != firstNeedle) {
                continue;
            }
            bool match = true;
            for (std::size_t j = 1; j < needle.size(); ++j) {
                if (AsciiToLower(haystack[i + j]) != AsciiToLower(needle[j])) {
                    match = false;
                    break;
                }
            }
            if (match) {
                return true;
            }
        }
        return false;
    }

    bool HeadPartPoolIndexer::EqualsCaseInsensitive(
        std::string_view a,
        std::string_view b) noexcept {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (AsciiToLower(a[i]) != AsciiToLower(b[i])) {
                return false;
            }
        }
        return true;
    }

    Foundation::TopologyPool HeadPartPoolIndexer::ClassifyHeadPart(
        const RE::BGSHeadPart* hp) noexcept {
        if (!hp) {
            return Foundation::TopologyPool::Vanilla;
        }

        const auto* file = hp->GetFile(0);
        const std::string_view filename = file ? file->GetFilename() : "";
        const std::string_view edid = hp->GetFormEditorID() ? hp->GetFormEditorID() : "";
        const std::string_view modelPath = hp->model.c_str() ? hp->model.c_str() : "";

        if (ContainsCustomFrameworkMarker(filename, true) ||
            ContainsCustomFrameworkMarker(edid, false) ||
            ContainsCustomFrameworkMarker(modelPath, false)) {
            return Foundation::TopologyPool::CustomFallback;
        }
        for (const auto& morphTri : hp->morphs) {
            const std::string_view triPath = morphTri.model.c_str() ? morphTri.model.c_str() : "";
            if (ContainsCustomFrameworkMarker(triPath, false)) {
                return Foundation::TopologyPool::CustomFallback;
            }
        }

        if (!filename.empty() &&
            (EqualsCaseInsensitive(filename, "High Poly Head.esm") ||
             EqualsCaseInsensitive(filename, "KLH_HighPolyHead.esp") ||
             EqualsCaseInsensitive(filename, "High Poly Head Vampire Fix.esp") ||
             ContainsCaseInsensitive(filename, "High Poly Head"))) {
            return Foundation::TopologyPool::HighPolyHead;
        }
        if (GetSingleton().childHighPolyParts_.contains(hp)) {
            return Foundation::TopologyPool::HighPolyHead;
        }
        if (ContainsHphPathOrEdidMarker(edid, true) ||
            ContainsHphPathOrEdidMarker(modelPath, false)) {
            return Foundation::TopologyPool::HighPolyHead;
        }
        for (const auto& morphTri : hp->morphs) {
            const std::string_view triPath = morphTri.model.c_str() ? morphTri.model.c_str() : "";
            if (ContainsHphPathOrEdidMarker(triPath, false)) {
                return Foundation::TopologyPool::HighPolyHead;
            }
        }

        return Foundation::TopologyPool::Vanilla;
    }

    bool HeadPartPoolIndexer::IsSmpHairPart(const RE::BGSHeadPart* hp) noexcept {
        if (!hp || hp->type.get() != RE::BGSHeadPart::HeadPartType::kHair) {
            return false;
        }
        const std::string_view edid = hp->GetFormEditorID() ? hp->GetFormEditorID() : "";
        const std::string_view model = hp->model.c_str() ? hp->model.c_str() : "";
        if (ContainsCaseInsensitive(edid, "SMP") || ContainsCaseInsensitive(edid, "HDT") ||
            ContainsCaseInsensitive(model, "SMP") || ContainsCaseInsensitive(model, "HDT")) {
            return true;
        }
        for (const auto* extra : hp->extraParts) {
            if (!extra) {
                continue;
            }
            const std::string_view extraEdid = extra->GetFormEditorID() ? extra->GetFormEditorID() : "";
            const std::string_view extraModel = extra->model.c_str() ? extra->model.c_str() : "";
            if (ContainsCaseInsensitive(extraEdid, "SMP") || ContainsCaseInsensitive(extraEdid, "HDT") ||
                ContainsCaseInsensitive(extraModel, "SMP") || ContainsCaseInsensitive(extraModel, "HDT")) {
                return true;
            }
        }
        return false;
    }

    bool HeadPartPoolIndexer::IsPartCompatibleWithTopology(
        const RE::BGSHeadPart* hp,
        Foundation::TopologyPool topology,
        bool smpLoaded,
        bool allowStaticChildParts) noexcept {
        if (!hp || hp->flags.all(RE::BGSHeadPart::Flag::kIsExtraPart)) {
            return false;
        }
        if (!allowStaticChildParts &&
            (hp->GetFormFlags() & RE::BGSHeadPart::RecordFlags::kNonPlayable) != 0) {
            return false;
        }
        if (!smpLoaded && IsSmpHairPart(hp)) {
            return false;
        }

        const auto cls = ClassifyHeadPart(hp);
        if (cls == Foundation::TopologyPool::CustomFallback) {
            return false;
        }

        const auto type = hp->type.get();
        if (type == RE::BGSHeadPart::HeadPartType::kEyes &&
            !allowStaticChildParts &&
            !HasValidPlayableEyeSetup(hp, /*requireRaceTri=*/false)) {
            return false;
        }
        if (type == RE::BGSHeadPart::HeadPartType::kHair ||
            type == RE::BGSHeadPart::HeadPartType::kEyes ||
            type == RE::BGSHeadPart::HeadPartType::kMisc) {
            if (topology == Foundation::TopologyPool::HighPolyHead) {
                return true;
            }
            return cls == Foundation::TopologyPool::Vanilla;
        }

        return cls == topology;
    }

    void HeadPartPoolIndexer::BuildIndex(bool smpLoaded) {
        const auto buildStart = std::chrono::steady_clock::now();
        pools_.clear();
        nativeMorphPresets_.clear();
        childNativeMorphSamples_.clear();
        childHpNativeMorphSamples_.clear();
        childHighPolyParts_.clear();
        humanoidChargenTris_.clear();
        {
            std::lock_guard lock(crownBaldHairMutex_);
            crownBaldHairCache_.clear();
        }
        highPolyHeadAvailable_ = false;
        childHighPolyHeadAvailable_ = false;
        built_ = false;

        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        if (!dataHandler) {
            MORWHA_LOG_WARN("HeadPartPoolIndexer::BuildIndex: TESDataHandler unavailable");
            return;
        }

        const auto tBindTrisStart = std::chrono::steady_clock::now();
        const std::size_t patchedChildChargenTris = BindCompatibleChildChargenMorphs(dataHandler);
        const auto bindTrisMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - tBindTrisStart).count();

        BuildIndexCaches caches{};
        const auto& allRaces = dataHandler->GetFormArray<RE::TESRace>();
        const auto& allHeadParts = dataHandler->GetFormArray<RE::BGSHeadPart>();

        // Detect add-on high-poly child headpart plugins structurally before Pass 1 so child NPC
        // NAM9 samples are partitioned cleanly into Vanilla vs HighPolyHead pools.
        {
            std::unordered_set<const RE::BGSHeadPart*> raceDefaultChildFaces;
            for (const auto* r : allRaces) {
                if (!r || !caches.IsEffectiveChildRaceCached(r)) {
                    continue;
                }
                for (const std::size_t sexIdx : { std::size_t{ 0 }, std::size_t{ 1 } }) {
                    const RE::SEX reSex = (sexIdx == 1u) ? RE::SEX::kFemale : RE::SEX::kMale;
                    if (const auto* fp = const_cast<RE::TESRace*>(r)->GetHeadPartByType(
                            RE::BGSHeadPart::HeadPartType::kFace, reSex)) {
                        raceDefaultChildFaces.insert(fp);
                    }
                    if (const auto* fr = r->faceRelatedData[sexIdx]; fr && fr->headParts) {
                        for (const auto* hp : *fr->headParts) {
                            if (hp && hp->type.get() == RE::BGSHeadPart::HeadPartType::kFace) {
                                raceDefaultChildFaces.insert(hp);
                            }
                        }
                    }
                }
            }

            std::unordered_map<std::string, bool> hpTriHeaderCache;
            std::unordered_set<const RE::TESFile*> childHighPolyPlugins;
            for (const auto* hp : allHeadParts) {
                if (!hp || hp->flags.all(RE::BGSHeadPart::Flag::kIsExtraPart) ||
                    hp->type.get() != RE::BGSHeadPart::HeadPartType::kFace ||
                    raceDefaultChildFaces.contains(hp)) {
                    continue;
                }
                const auto* originFile = hp->GetFile(0);
                if (!originFile || !caches.IsChildExclusiveValidRacesCached(hp->validRaces)) {
                    continue;
                }
                if (ClassifyHeadPart(hp) == Foundation::TopologyPool::CustomFallback) {
                    continue;
                }
                const char* rawChargen =
                    hp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
                if (rawChargen && rawChargen[0] != '\0' &&
                    IsHighPolyChargenTriHeader(rawChargen, hpTriHeaderCache)) {
                    childHighPolyPlugins.insert(originFile);
                }
            }
            if (!childHighPolyPlugins.empty()) {
                for (const auto* hp : allHeadParts) {
                    if (!hp || hp->flags.all(RE::BGSHeadPart::Flag::kIsExtraPart)) {
                        continue;
                    }
                    const auto* originFile = hp->GetFile(0);
                    if (!originFile || !childHighPolyPlugins.contains(originFile) ||
                        !caches.IsChildExclusiveValidRacesCached(hp->validRaces)) {
                        continue;
                    }
                    if (ClassifyHeadPart(hp) == Foundation::TopologyPool::CustomFallback) {
                        continue;
                    }
                    const auto type = hp->type.get();
                    if (type == RE::BGSHeadPart::HeadPartType::kFace ||
                        type == RE::BGSHeadPart::HeadPartType::kEyes ||
                        type == RE::BGSHeadPart::HeadPartType::kEyebrows ||
                        type == RE::BGSHeadPart::HeadPartType::kFacialHair ||
                        type == RE::BGSHeadPart::HeadPartType::kScar ||
                        type == RE::BGSHeadPart::HeadPartType::kMisc) {
                        childHighPolyParts_.insert(hp);
                    }
                }
            }
            childHighPolyHeadAvailable_ = !childHighPolyParts_.empty();
        }

        // Pass 1: TESNPC ownership graph scan (separates pure cosmetic packs from follower/overhaul ESPs)
        // and native racial morph preset harvesting immune to RaceMenu skee64.dll bAllowAllMorphs=1.
        const auto tPass1Start = std::chrono::steady_clock::now();
        std::unordered_set<const RE::TESFile*> pluginsWithNonPresetNpcs;
        std::unordered_map<const RE::BGSHeadPart*, std::uint32_t> npcUsageCount;
        std::unordered_map<const RE::BGSHeadPart*, std::array<std::uint32_t, 2>> npcSexUsageCount;
        for (auto* npc : dataHandler->GetFormArray<RE::TESNPC>()) {
            if (!npc) {
                continue;
            }
            const auto* defFile = npc->GetFile(0);
            if (defFile && caches.GetFileFlags(defFile).isDpf) {
                continue;
            }
            const auto* overrideFile = npc->GetFile();
            if (overrideFile && caches.GetFileFlags(overrideFile).isDpf) {
                continue;
            }

            if (!npc->IsDynamicForm() && npc->race && npc->faceData && defFile) {
                const bool npcIsChildRace = caches.IsEffectiveChildRaceCached(npc->race);
                if (caches.IsAuthoritativeForMorphHarvestCached(defFile, npc->race) &&
                    (npcIsChildRace || !overrideFile ||
                     caches.IsAuthoritativeForMorphHarvestCached(overrideFile, npc->race))) {
                    const auto npcSex =
                        (npc->GetSex() == RE::SEX::kFemale) ? Foundation::Sex::Female : Foundation::Sex::Male;
                    const std::uint64_t raceSexKey = MakeRaceSexKey(npc->race, npcSex);
                    auto& slots = nativeMorphPresets_[raceSexKey];
                    for (const std::size_t slot : { std::size_t{ 0 }, std::size_t{ 2 }, std::size_t{ 3 } }) {
                        const std::int32_t v = npc->faceData->parts[slot];
                        if (v >= 0 && v < 128) {
                            slots[slot].push_back(v);
                        }
                    }
                    if (npcIsChildRace) {
                        Foundation::FaceMorphVector sample{};
                        sample.parts[static_cast<std::size_t>(Foundation::FacePartSlot::Unknown)] =
                            Foundation::kUnusedFacePartPreset;
                        bool allFinite = true;
                        float maxAbs = 0.0f;
                        for (std::size_t m = 0u; m + 1u < Foundation::kVanillaFaceMorphCount; ++m) {
                            const float mv = npc->faceData->morphs[m];
                            if (!std::isfinite(mv)) {
                                allFinite = false;
                                break;
                            }
                            maxAbs = (std::max)(maxAbs, std::fabs(mv));
                            sample.morphs[m] = std::clamp(mv, -1.0f, 1.0f);
                        }
                        sample.morphs[Foundation::kVanillaFaceMorphCount - 1u] = 0.0f;
                        if (allFinite && maxAbs > 0.01f && maxAbs <= 1.25f) {
                            for (const std::size_t slot : { std::size_t{ 0 }, std::size_t{ 2 }, std::size_t{ 3 } }) {
                                const std::int32_t v = npc->faceData->parts[slot];
                                sample.parts[slot] =
                                    (v >= 0 && v < 128) ? v : Foundation::kUnusedFacePartPreset;
                            }
                            bool usesHpChildFace = false;
                            if (childHighPolyHeadAvailable_ && npc->headParts && npc->numHeadParts > 0) {
                                for (std::int8_t i = 0; i < npc->numHeadParts; ++i) {
                                    const auto* part = npc->headParts[i];
                                    if (part &&
                                        part->type.get() == RE::BGSHeadPart::HeadPartType::kFace &&
                                        childHighPolyParts_.contains(part)) {
                                        usesHpChildFace = true;
                                        break;
                                    }
                                }
                            }
                            auto& sampleTable =
                                usesHpChildFace ? childHpNativeMorphSamples_ : childNativeMorphSamples_;
                            sampleTable[raceSexKey].push_back(sample);
                        }
                    }
                }
            }

            if (npc->IsPreset()) {
                continue;
            }
            if (defFile) {
                pluginsWithNonPresetNpcs.insert(defFile);
            }
            if (overrideFile) {
                pluginsWithNonPresetNpcs.insert(overrideFile);
            }
            if (npc->headParts && npc->numHeadParts > 0) {
                const std::size_t uSexIdx = (npc->GetSex() == RE::SEX::kFemale) ? 1u : 0u;
                for (std::int8_t i = 0; i < npc->numHeadParts; ++i) {
                    if (const auto* part = npc->headParts[i]) {
                        ++npcUsageCount[part];
                        ++npcSexUsageCount[part][uSexIdx];
                    }
                }
            }
        }

        std::unordered_set<const RE::TESFile*> raceDefiningPlugins;
        for (const auto* r : allRaces) {
            if (r && r->GetFile(0)) {
                raceDefiningPlugins.insert(r->GetFile(0));
            }
        }

        const auto pass1Ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - tPass1Start).count();

        // Pass 2: Preclassify each BGSHeadPart once and group surviving indices by unique validRaces FormList.
        const auto tPass2Start = std::chrono::steady_clock::now();

        std::vector<PreclassifiedCandidate> candidates;
        candidates.reserve(allHeadParts.size());
        std::unordered_set<const RE::BGSHeadPart*> seenHeadParts;
        seenHeadParts.reserve(allHeadParts.size());
        std::unordered_map<const RE::BGSListForm*, std::vector<std::uint32_t>> listToCandidates;

        bool anyHphParts = false;
        std::size_t quarantinedCount = 0;
        std::size_t bespokeSkippedCount = 0;
        for (auto* hp : allHeadParts) {
            if (!hp || !seenHeadParts.insert(hp).second ||
                hp->flags.all(RE::BGSHeadPart::Flag::kIsExtraPart)) {
                continue;
            }
            const bool isChildExcl = caches.IsChildExclusiveValidRacesCached(hp->validRaces);
            const bool isNonPlayable =
                (hp->GetFormFlags() & RE::BGSHeadPart::RecordFlags::kNonPlayable) != 0;
            if (isNonPlayable && !isChildExcl) {
                continue;
            }
            if (!smpLoaded && IsSmpHairPart(hp)) {
                continue;
            }
            const auto cls = ClassifyHeadPart(hp);
            if (cls == Foundation::TopologyPool::CustomFallback) {
                ++quarantinedCount;
                continue;
            }
            if (!isChildExcl &&
                IsBespokeFollowerPart(hp, pluginsWithNonPresetNpcs, raceDefiningPlugins, npcUsageCount, caches)) {
                ++bespokeSkippedCount;
                continue;
            }
            const bool isChildHpPart = childHighPolyParts_.contains(hp);
            if (cls == Foundation::TopologyPool::HighPolyHead && !isChildHpPart) {
                anyHphParts = true;
            }
            if (!hp->validRaces) {
                continue;
            }

            PreclassifiedCandidate cand{};
            cand.part = hp;
            cand.originFile = hp->GetFile(0);
            cand.type = hp->type.get();
            cand.topologyClass = cls;
            cand.isBaseOrHphOrigin = caches.GetFileFlags(cand.originFile).isBaseOrHph || isChildHpPart;
            cand.isChildExclusiveValidRaces = isChildExcl;
            cand.isNonPlayable = isNonPlayable;
            cand.isPlayableFlag = hp->flags.all(RE::BGSHeadPart::Flag::kPlayable);

            if (hp->flags.any(RE::BGSHeadPart::Flag::kMale, RE::BGSHeadPart::Flag::kFemale)) {
                cand.matchesFemale = hp->flags.all(RE::BGSHeadPart::Flag::kFemale);
                cand.matchesMale = hp->flags.all(RE::BGSHeadPart::Flag::kMale);
            } else {
                cand.matchesFemale = true;
                cand.matchesMale = true;
            }

            cand.hasChargenTri = HasChargenMorphTri(hp);
            cand.hasValidPlayableEyeSetup =
                (cand.type == RE::BGSHeadPart::HeadPartType::kEyes) &&
                HasValidPlayableEyeSetup(hp, /*requireRaceTri=*/false);

            if (cand.type == RE::BGSHeadPart::HeadPartType::kHair &&
                !hp->flags.any(RE::BGSHeadPart::Flag::kMale, RE::BGSHeadPart::Flag::kFemale)) {
                const std::string_view edid = hp->GetFormEditorID() ? hp->GetFormEditorID() : "";
                const std::string_view model = hp->model.c_str() ? hp->model.c_str() : "";
                if (const auto inferredSex = Core::InferUnflaggedHairSex(edid, model);
                    inferredSex.has_value()) {
                    const bool allowMale = (*inferredSex == Foundation::Sex::Male);
                    const bool allowFemale = (*inferredSex == Foundation::Sex::Female);
                    cand.hairAllowedAdultMale = allowMale;
                    cand.hairAllowedAdultFemale = allowFemale;
                    cand.hairAllowedChildMale = allowMale;
                    cand.hairAllowedChildFemale = allowFemale;
                } else if (const auto uIt = npcSexUsageCount.find(hp); uIt != npcSexUsageCount.end()) {
                    const std::uint32_t maleUsers = uIt->second[0];
                    const std::uint32_t femaleUsers = uIt->second[1];
                    cand.hairAllowedAdultFemale = !(maleUsers >= 2u && femaleUsers == 0u);
                    cand.hairAllowedAdultMale = !(femaleUsers >= 2u && maleUsers == 0u);
                    cand.hairAllowedChildFemale = !(maleUsers >= 1u && femaleUsers == 0u);
                    cand.hairAllowedChildMale = !(femaleUsers >= 1u && maleUsers == 0u);
                }
            }

            const bool sharedSlot =
                (cand.type == RE::BGSHeadPart::HeadPartType::kHair ||
                 cand.type == RE::BGSHeadPart::HeadPartType::kEyes ||
                 cand.type == RE::BGSHeadPart::HeadPartType::kMisc);
            const bool adultGateOk =
                !cand.isNonPlayable &&
                (cand.type != RE::BGSHeadPart::HeadPartType::kEyes || cand.hasValidPlayableEyeSetup);
            const bool vanillaTopoOk = (cls == Foundation::TopologyPool::Vanilla);
            const bool hphTopoOk = sharedSlot || (cls == Foundation::TopologyPool::HighPolyHead);
            cand.compatVanillaChild = vanillaTopoOk;
            cand.compatHphChild = hphTopoOk;
            cand.compatVanillaAdult = adultGateOk && vanillaTopoOk;
            cand.compatHphAdult = adultGateOk && hphTopoOk;

            const auto candIdx = static_cast<std::uint32_t>(candidates.size());
            candidates.push_back(std::move(cand));
            listToCandidates[hp->validRaces].push_back(candIdx);
        }

        // Build inverted TESRace* -> sorted unique candidate indices map once from unique validRaces lists.
        std::unordered_map<const RE::TESRace*, std::vector<std::uint32_t>> raceToCandidates;
        std::unordered_set<const RE::TESRace*> uniqueListRaces;
        for (const auto& [validRacesList, candIndices] : listToCandidates) {
            uniqueListRaces.clear();
            for (const auto* form : validRacesList->forms) {
                if (const auto* r = form ? form->As<RE::TESRace>() : nullptr) {
                    uniqueListRaces.insert(r);
                }
            }
            if (validRacesList->scriptAddedTempForms) {
                for (const RE::FormID addedId : *validRacesList->scriptAddedTempForms) {
                    const auto* form = RE::TESForm::LookupByID(addedId);
                    if (const auto* r = form ? form->As<RE::TESRace>() : nullptr) {
                        uniqueListRaces.insert(r);
                    }
                }
            }
            for (const auto* r : uniqueListRaces) {
                auto& dst = raceToCandidates[r];
                dst.insert(dst.end(), candIndices.begin(), candIndices.end());
            }
        }
        for (auto& [r, indices] : raceToCandidates) {
            (void)r;
            std::sort(indices.begin(), indices.end());
            indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
        }

        const auto pass2Ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - tPass2Start).count();

        highPolyHeadAvailable_ =
            (dataHandler->LookupModByName("High Poly Head.esm") != nullptr ||
             dataHandler->LookupModByName("KLH_HighPolyHead.esp") != nullptr ||
             anyHphParts);

        const auto tPass3Start = std::chrono::steady_clock::now();

        std::size_t hphReadyEntries = 0;
        std::size_t childHphReadyEntries = 0;
        std::unordered_map<std::string, bool> crownBaldHairCache;
        std::size_t crownBaldCount = 0;
        std::unordered_map<std::string, bool> childHairEligibleCache;
        std::unordered_map<std::string, std::vector<std::uint8_t>> childNifBytesCache;
        HeadSocketCache childHeadSocketCache;
        EyeNifGeoCache eyeGeoCache;
        std::vector<std::uint32_t> mergedRaceCandidateIndices;
        std::unordered_set<const RE::BGSHeadPart*> ownRaceHeadParts;

        for (auto* race : allRaces) {
            if (!race) {
                continue;
            }
            const bool isChildRace = caches.IsEffectiveChildRaceCached(race);
            const auto* faceRelatedMale = ResolveRaceFaceData(race, Foundation::Sex::Male, isChildRace, caches);
            const auto* faceRelatedFemale = ResolveRaceFaceData(race, Foundation::Sex::Female, isChildRace, caches);
            if (!faceRelatedMale && !faceRelatedFemale) {
                continue;
            }

            const RaceAuthContext raceAuth = BuildRaceAuthContext(race, isChildRace);

            const auto ownCandIt = raceToCandidates.find(race);
            const std::vector<std::uint32_t>* ownCands =
                (ownCandIt != raceToCandidates.end()) ? &ownCandIt->second : nullptr;
            const bool canUseMorphRace =
                race->morphRace != nullptr &&
                race->morphRace != race &&
                (!isChildRace || caches.IsEffectiveChildRaceCached(race->morphRace));
            const std::vector<std::uint32_t>* morphCands = nullptr;
            if (canUseMorphRace) {
                if (const auto morphIt = raceToCandidates.find(race->morphRace);
                    morphIt != raceToCandidates.end()) {
                    morphCands = &morphIt->second;
                }
            }

            std::span<const std::uint32_t> raceCandidateIndices{};
            if (ownCands && morphCands) {
                mergedRaceCandidateIndices.clear();
                mergedRaceCandidateIndices.reserve(ownCands->size() + morphCands->size());
                std::set_union(
                    ownCands->begin(),
                    ownCands->end(),
                    morphCands->begin(),
                    morphCands->end(),
                    std::back_inserter(mergedRaceCandidateIndices));
                raceCandidateIndices = mergedRaceCandidateIndices;
            } else if (ownCands) {
                raceCandidateIndices = *ownCands;
            } else if (morphCands) {
                raceCandidateIndices = *morphCands;
            }

            for (const auto sex : { Foundation::Sex::Male, Foundation::Sex::Female }) {
                const auto* faceRelated =
                    (sex == Foundation::Sex::Male) ? faceRelatedMale : faceRelatedFemale;
                if (!faceRelated) {
                    continue;
                }

                ownRaceHeadParts.clear();
                const auto* ownFaceRelated = race->faceRelatedData[static_cast<std::size_t>(sex)];
                if (ownFaceRelated && ownFaceRelated->headParts) {
                    for (const auto* entry : *ownFaceRelated->headParts) {
                        if (entry) {
                            ownRaceHeadParts.insert(entry);
                        }
                    }
                }

                DualTopologyPools entry{};
                entry.race = race;
                PopulateRaceSexPool(
                    entry.vanilla,
                    Foundation::TopologyPool::Vanilla,
                    race,
                    isChildRace,
                    raceAuth,
                    caches,
                    faceRelated,
                    ownRaceHeadParts,
                    sex,
                    smpLoaded,
                    candidates,
                    raceCandidateIndices,
                    ownCands,
                    pluginsWithNonPresetNpcs,
                    raceDefiningPlugins,
                    npcUsageCount,
                    npcSexUsageCount,
                    crownBaldHairCache,
                    crownBaldCount,
                    childHairEligibleCache,
                    childNifBytesCache,
                    childHeadSocketCache,
                    eyeGeoCache);

                if (isChildRace ? childHighPolyHeadAvailable_ : highPolyHeadAvailable_) {
                    PopulateRaceSexPool(
                        entry.highPolyHead,
                        Foundation::TopologyPool::HighPolyHead,
                        race,
                        isChildRace,
                        raceAuth,
                        caches,
                        faceRelated,
                        ownRaceHeadParts,
                        sex,
                        smpLoaded,
                        candidates,
                        raceCandidateIndices,
                        ownCands,
                        pluginsWithNonPresetNpcs,
                        raceDefiningPlugins,
                        npcUsageCount,
                        npcSexUsageCount,
                        crownBaldHairCache,
                        crownBaldCount,
                        childHairEligibleCache,
                        childNifBytesCache,
                        childHeadSocketCache,
                        eyeGeoCache);
                    if (entry.highPolyHead.primaryFace && !entry.highPolyHead.hairs.empty() &&
                        !entry.highPolyHead.eyes.empty()) {
                        if (isChildRace) {
                            ++childHphReadyEntries;
                        } else {
                            ++hphReadyEntries;
                        }
                    }
                }

                if (faceRelated->presetNPCs) {
                    auto& slots = nativeMorphPresets_[MakeRaceSexKey(race, sex)];
                    for (const auto* preset : *faceRelated->presetNPCs) {
                        if (!preset || preset->IsDynamicForm() || !preset->faceData ||
                            !caches.IsAuthoritativeForMorphHarvestCached(preset->GetFile(0), race)) {
                            continue;
                        }
                        for (const std::size_t slot : { std::size_t{ 0 }, std::size_t{ 2 }, std::size_t{ 3 } }) {
                            const std::int32_t v = preset->faceData->parts[slot];
                            if (v >= 0 && v < 128) {
                                slots[slot].push_back(v);
                            }
                        }
                    }
                }

                pools_.emplace(MakeRaceSexKey(race, sex), std::move(entry));
            }
        }

        const auto pass3Ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - tPass3Start).count();
        const auto tPostStart = std::chrono::steady_clock::now();

        // Backfill sparse Man/Mer custom child race hair pools (e.g. unpatched Kidmer races omitted
        // from HeadPartsChildren) with dome-clearance-verified hairs from the richest Man child race.
        std::size_t backfilledChildHairPools = 0u;
        {
            std::array<const std::vector<RE::BGSHeadPart*>*, 2> donorChildHairs{ nullptr, nullptr };
            std::array<bool, 2> donorIsNord{ false, false };
            for (const auto& [key, dualPool] : pools_) {
                const RE::TESRace* r = dualPool.race;
                if (!r || !caches.IsEffectiveChildRaceCached(r) ||
                    ClassifyEffectiveChildMacroGroup(r) != Core::MortalMacroGroup::Man) {
                    continue;
                }
                const std::size_t sexIdx = static_cast<std::size_t>(key & 1ull);
                const auto& hairs = dualPool.vanilla.hairs;
                if (hairs.size() < 2u) {
                    continue;
                }
                const bool isNord =
                    r->GetFile(0) != nullptr &&
                    EqualsCaseInsensitive(r->GetFile(0)->GetFilename(), "Skyrim.esm") &&
                    r->GetLocalFormID() == 0x02C65Bu;
                if (!donorChildHairs[sexIdx] ||
                    hairs.size() > donorChildHairs[sexIdx]->size() ||
                    (hairs.size() == donorChildHairs[sexIdx]->size() && isNord && !donorIsNord[sexIdx])) {
                    donorChildHairs[sexIdx] = &hairs;
                    donorIsNord[sexIdx] = isNord;
                }
            }

            for (auto& [key, dualPool] : pools_) {
                const RE::TESRace* r = dualPool.race;
                if (!r || !caches.IsEffectiveChildRaceCached(r)) {
                    continue;
                }
                const auto grp = ClassifyEffectiveChildMacroGroup(r);
                if (grp == Core::MortalMacroGroup::Beast || grp == Core::MortalMacroGroup::Other) {
                    continue;
                }
                const std::size_t sexIdx = static_cast<std::size_t>(key & 1ull);
                const auto* srcHairs = donorChildHairs[sexIdx];
                if (!srcHairs || srcHairs->size() < 2u) {
                    continue;
                }
                auto backfillTargetPool = [&](RaceSexHeadPartPool& targetPool) {
                    if (!targetPool.primaryFace || targetPool.hairs.size() > 1u) {
                        return;
                    }
                    const std::size_t beforeCount = targetPool.hairs.size();
                    for (auto* candHair : *srcHairs) {
                        if (candHair &&
                            IsEligibleChildHairMesh(
                                candHair,
                                targetPool.primaryFace,
                                childHairEligibleCache,
                                childNifBytesCache)) {
                            AppendUniquePart(targetPool.hairs, candHair);
                        }
                    }
                    if (targetPool.hairs.size() > beforeCount) {
                        ++backfilledChildHairPools;
                        MORWHA_LOG_DEBUG(
                            "HeadPartPoolIndexer: Backfilled child race {:08X} ('{}', sex={}) hair pool {} -> {} from canonical Man child pool",
                            r->GetFormID(),
                            r->GetFormEditorID() ? r->GetFormEditorID() : "",
                            sexIdx,
                            beforeCount,
                            targetPool.hairs.size());
                    }
                };
                backfillTargetPool(dualPool.vanilla);
                backfillTargetPool(dualPool.highPolyHead);
            }
        }

        // Repair any child race/sex whose eye pool is empty or misaligned with its primaryFace
        // eye sockets (e.g. a unisex child overhaul that left vanilla/adult male eyes on a boy
        // race using a female-derived head mesh) from a sibling child pool sharing aligned sockets.
        std::size_t repairedChildEyePools = 0u;
        {
            for (auto& [key, dualPool] : pools_) {
                const RE::TESRace* r = dualPool.race;
                if (!r || !caches.IsEffectiveChildRaceCached(r) || !dualPool.vanilla.primaryFace) {
                    continue;
                }
                const auto socketCenter = ProbeChildFaceSocketCenter(
                    dualPool.vanilla.primaryFace, childHeadSocketCache, childNifBytesCache);
                if (!socketCenter.has_value()) {
                    continue;
                }
                const bool isMortalRace = !IsUndeadRace(r);
                const bool primaryOk =
                    dualPool.vanilla.primaryEye != nullptr &&
                    IsEyeAlignedWithOptionalSocket(dualPool.vanilla.primaryEye, socketCenter, eyeGeoCache) &&
                    (!isMortalRace || !IsEmissiveEyePart(dualPool.vanilla.primaryEye, eyeGeoCache));
                if (primaryOk) {
                    continue;
                }

                const std::string targetFaceModel = NormalizeAssetPath(
                    dualPool.vanilla.primaryFace->model.c_str()
                        ? dualPool.vanilla.primaryFace->model.c_str()
                        : "");
                const auto targetGrp = ClassifyEffectiveChildMacroGroup(r);
                const DualTopologyPools* bestDonor = nullptr;
                std::size_t bestDonorSex = 0u;
                std::tuple<bool, bool, bool, bool, std::size_t> bestScore{ false, false, false, false, 0u };

                for (const auto& [candKey, candPool] : pools_) {
                    if (candKey == key || !candPool.race || !caches.IsEffectiveChildRaceCached(candPool.race) ||
                        !candPool.vanilla.primaryEye || candPool.vanilla.eyes.empty()) {
                        continue;
                    }
                    if (!IsEyeAlignedWithOptionalSocket(
                            candPool.vanilla.primaryEye, socketCenter, eyeGeoCache)) {
                        continue;
                    }
                    const bool donorNonEmissive =
                        !isMortalRace || !IsEmissiveEyePart(candPool.vanilla.primaryEye, eyeGeoCache);
                    if (!donorNonEmissive) {
                        continue;
                    }
                    const std::string candFaceModel =
                        (candPool.vanilla.primaryFace && candPool.vanilla.primaryFace->model.c_str())
                            ? NormalizeAssetPath(candPool.vanilla.primaryFace->model.c_str())
                            : std::string{};
                    const bool sameRace = (candPool.race == r);
                    const bool sameFaceModel = !targetFaceModel.empty() && (candFaceModel == targetFaceModel);
                    const bool sameGroup = (ClassifyEffectiveChildMacroGroup(candPool.race) == targetGrp);
                    const std::tuple<bool, bool, bool, bool, std::size_t> score{
                        donorNonEmissive, sameRace, sameFaceModel, sameGroup, candPool.vanilla.eyes.size()
                    };
                    if (!bestDonor || score > bestScore) {
                        bestDonor = &candPool;
                        bestDonorSex = static_cast<std::size_t>(candKey & 1ull);
                        bestScore = score;
                    }
                }

                if (bestDonor && bestDonor->vanilla.primaryEye) {
                    std::vector<RE::BGSHeadPart*> repairedEyes;
                    repairedEyes.push_back(bestDonor->vanilla.primaryEye);
                    for (auto* candEye : bestDonor->vanilla.eyes) {
                        if (candEye && candEye != bestDonor->vanilla.primaryEye &&
                            IsEyeAlignedWithOptionalSocket(candEye, socketCenter, eyeGeoCache)) {
                            AppendUniquePart(repairedEyes, candEye);
                        }
                    }
                    dualPool.vanilla.primaryEye = bestDonor->vanilla.primaryEye;
                    dualPool.vanilla.eyes = std::move(repairedEyes);
                    ++repairedChildEyePools;
                    MORWHA_LOG_INFO(
                        "HeadPartPoolIndexer: Repaired child eye pool for {:08X} ('{}', sex={}) using socket-aligned sibling {:08X} ('{}', sex={}) -> primaryEye {:08X} ('{}', count={})",
                        r->GetFormID(),
                        r->GetFormEditorID() ? r->GetFormEditorID() : "",
                        static_cast<std::size_t>(key & 1ull),
                        bestDonor->race->GetFormID(),
                        bestDonor->race->GetFormEditorID() ? bestDonor->race->GetFormEditorID() : "",
                        bestDonorSex,
                        dualPool.vanilla.primaryEye->GetFormID(),
                        dualPool.vanilla.primaryEye->GetFormEditorID()
                            ? dualPool.vanilla.primaryEye->GetFormEditorID()
                            : "",
                        dualPool.vanilla.eyes.size());
                }
            }
        }

        for (auto& [key, slots] : nativeMorphPresets_) {
            (void)key;
            for (auto& vec : slots) {
                std::sort(vec.begin(), vec.end());
                vec.erase(std::unique(vec.begin(), vec.end()), vec.end());
            }
        }

        auto recordHumanoidChargenTri = [&](const RE::BGSHeadPart* facePart) {
            if (!facePart) {
                return;
            }
            const char* rawTri =
                facePart->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
            std::string normTri = NormalizeAssetPath(rawTri ? rawTri : "");
            if (!normTri.empty() &&
                std::ranges::find(humanoidChargenTris_, normTri) == humanoidChargenTris_.end()) {
                humanoidChargenTris_.push_back(std::move(normTri));
            }
        };
        for (const auto& [key, dualPool] : pools_) {
            (void)key;
            const RE::TESRace* r = dualPool.race;
            if (!r || caches.IsEffectiveChildRaceCached(r) ||
                !caches.GetFileFlags(r->GetFile(0)).isVanillaOrDlc) {
                continue;
            }
            const std::string_view rawEdid = r->GetFormEditorID() ? r->GetFormEditorID() : "";
            if (Core::ClassifyRaceKey(Core::NormalizeRaceKey(rawEdid)) !=
                Core::RaceGroup::Humanoid) {
                continue;
            }
            recordHumanoidChargenTri(dualPool.vanilla.primaryFace);
            recordHumanoidChargenTri(dualPool.highPolyHead.primaryFace);
        }

        std::size_t childNativeSampleTotal = 0u;
        for (const auto& [k, vec] : childNativeMorphSamples_) {
            (void)k;
            childNativeSampleTotal += vec.size();
        }
        for (const auto& [k, vec] : childHpNativeMorphSamples_) {
            (void)k;
            childNativeSampleTotal += vec.size();
        }

        {
            std::lock_guard lock(crownBaldHairMutex_);
            crownBaldHairCache_ = std::move(crownBaldHairCache);
        }

        const auto postMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - tPostStart).count();
        built_ = true;
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - buildStart).count();
        MORWHA_LOG_INFO(
            "HeadPartPoolIndexer: Indexed {} race/sex entries in {} ms [tris={}ms, npcs={}ms, pre={}ms, races={}ms, post={}ms] (HPH available={}, HPH ready={}, childHPH available={}, childHPH ready={}, quarantined custom={}, bespoke={}, childCrownBaldHair={}, patchedChildTris={}, backfilledChildHairPools={}, repairedChildEyePools={}, childNativeMorphs={})",
            pools_.size(),
            elapsedMs,
            bindTrisMs,
            pass1Ms,
            pass2Ms,
            pass3Ms,
            postMs,
            highPolyHeadAvailable_,
            hphReadyEntries,
            childHighPolyHeadAvailable_,
            childHphReadyEntries,
            quarantinedCount,
            bespokeSkippedCount,
            crownBaldCount,
            patchedChildChargenTris,
            backfilledChildHairPools,
            repairedChildEyePools,
            childNativeSampleTotal);
    }

    bool HeadPartPoolIndexer::IsCrownBaldHair(const RE::BGSHeadPart* hp) const {
        if (!hp || hp->type.get() != RE::BGSHeadPart::HeadPartType::kHair ||
            hp->model.c_str() == nullptr || hp->model.c_str()[0] == '\0') {
            return false;
        }
        const std::string cacheKey = NormalizeAssetPath(hp->model.c_str());
        if (cacheKey.empty()) {
            return false;
        }
        {
            std::lock_guard lock(crownBaldHairMutex_);
            if (const auto it = crownBaldHairCache_.find(cacheKey); it != crownBaldHairCache_.end()) {
                return it->second;
            }
        }
        bool isBald = false;
        const std::string vfsPath = BuildMeshVfsPath(hp->model.c_str());
        std::vector<std::uint8_t> nifBytes;
        if (!vfsPath.empty() && ReadVfsFileBytes(vfsPath, nifBytes)) {
            isBald = Core::IsHairMeshCrownSparse(nifBytes);
        }
        {
            std::lock_guard lock(crownBaldHairMutex_);
            crownBaldHairCache_.emplace(cacheKey, isBald);
        }
        return isBald;
    }

    Foundation::TopologyPool HeadPartPoolIndexer::SelectPreferredTopology(
        const RE::TESRace* race,
        Foundation::Sex sex) const noexcept {
        if (!race) {
            return Foundation::TopologyPool::Vanilla;
        }
        const bool isChild = IsEffectiveChildRace(race);
        if (isChild ? !childHighPolyHeadAvailable_ : !highPolyHeadAvailable_) {
            return Foundation::TopologyPool::Vanilla;
        }
        const auto it = pools_.find(MakeRaceSexKey(race, sex));
        if (it == pools_.end()) {
            return Foundation::TopologyPool::Vanilla;
        }
        const auto& hph = it->second.highPolyHead;
        const auto& van = it->second.vanilla;
        if (!hph.primaryFace || hph.hairs.empty() || hph.eyes.empty()) {
            return Foundation::TopologyPool::Vanilla;
        }
        if (!van.eyebrows.empty() && hph.eyebrows.empty()) {
            return Foundation::TopologyPool::Vanilla;
        }
        return Foundation::TopologyPool::HighPolyHead;
    }

    const RaceSexHeadPartPool* HeadPartPoolIndexer::GetPool(
        const RE::TESRace* race,
        Foundation::Sex sex,
        Foundation::TopologyPool topology) const noexcept {
        if (!race) {
            return nullptr;
        }
        const auto it = pools_.find(MakeRaceSexKey(race, sex));
        if (it == pools_.end()) {
            return nullptr;
        }
        if (topology == Foundation::TopologyPool::HighPolyHead) {
            return &it->second.highPolyHead;
        }
        if (topology == Foundation::TopologyPool::Vanilla) {
            return &it->second.vanilla;
        }
        return nullptr;
    }

    bool HeadPartPoolIndexer::IsPartInIndexedPool(
        const RE::BGSHeadPart* hp,
        const RE::TESRace* race,
        Foundation::Sex sex,
        Foundation::TopologyPool topology) const noexcept {
        if (!built_ || !hp || !race) {
            return false;
        }
        const auto* pool = GetPool(race, sex, topology);
        if (!pool) {
            return false;
        }
        auto containsPart = [hp](const std::vector<RE::BGSHeadPart*>& vec) noexcept {
            for (const auto* entry : vec) {
                if (entry == hp) {
                    return true;
                }
            }
            return false;
        };
        switch (hp->type.get()) {
        case RE::BGSHeadPart::HeadPartType::kFace:
            return hp == pool->primaryFace || containsPart(pool->faces);
        case RE::BGSHeadPart::HeadPartType::kMisc:
            return hp == pool->primaryMouth || containsPart(pool->mouths);
        case RE::BGSHeadPart::HeadPartType::kEyes:
            return hp == pool->primaryEye || containsPart(pool->eyes);
        case RE::BGSHeadPart::HeadPartType::kHair:
            return containsPart(pool->hairs);
        case RE::BGSHeadPart::HeadPartType::kEyebrows:
            return containsPart(pool->eyebrows);
        case RE::BGSHeadPart::HeadPartType::kFacialHair:
            return containsPart(pool->facialHairs);
        case RE::BGSHeadPart::HeadPartType::kScar:
            return containsPart(pool->scars);
        default:
            return false;
        }
    }

    bool HeadPartPoolIndexer::IsCompatibleIndexedEyeForRace(
        const RE::BGSHeadPart* eyePart,
        const RE::TESRace* targetRace,
        Foundation::Sex sex,
        Foundation::TopologyPool topology) const noexcept {
        if (!built_ || !eyePart || !targetRace ||
            eyePart->type.get() != RE::BGSHeadPart::HeadPartType::kEyes) {
            return false;
        }
        if (IsPartInIndexedPool(eyePart, targetRace, sex, topology)) {
            return true;
        }
        const auto* targetPool = GetPool(targetRace, sex, topology);
        const RE::BGSHeadPart* refEye =
            targetPool ? (targetPool->primaryEye ? targetPool->primaryEye
                                                 : (!targetPool->eyes.empty() ? targetPool->eyes.front() : nullptr))
                       : nullptr;
        if (!refEye) {
            return false;
        }
        if (!HaveCompatibleEyeGeometry(eyePart, refEye)) {
            return false;
        }
        const std::uint64_t sexBit = static_cast<std::uint64_t>(sex);
        for (const auto& [key, dualPool] : pools_) {
            if ((key & 1ull) != sexBit) {
                continue;
            }
            const auto& candEyes = (topology == Foundation::TopologyPool::HighPolyHead)
                                       ? dualPool.highPolyHead.eyes
                                       : dualPool.vanilla.eyes;
            for (const auto* entry : candEyes) {
                if (entry == eyePart) {
                    return true;
                }
            }
        }
        return false;
    }

    bool HeadPartPoolIndexer::IsIndexedEyeInAnyPool(
        const RE::BGSHeadPart* eyePart) const noexcept {
        if (!built_ || !eyePart ||
            eyePart->type.get() != RE::BGSHeadPart::HeadPartType::kEyes) {
            return false;
        }
        for (const auto& [key, dualPool] : pools_) {
            (void)key;
            for (const auto* entry : dualPool.vanilla.eyes) {
                if (entry == eyePart) {
                    return true;
                }
            }
            for (const auto* entry : dualPool.highPolyHead.eyes) {
                if (entry == eyePart) {
                    return true;
                }
            }
        }
        return false;
    }

    bool HeadPartPoolIndexer::IsCompatibleIndexedBrowForRace(
        const RE::BGSHeadPart* browPart,
        const RE::TESRace* targetRace,
        Foundation::Sex sex,
        Foundation::TopologyPool topology) const noexcept {
        if (!built_ || !browPart || !targetRace ||
            browPart->type.get() != RE::BGSHeadPart::HeadPartType::kEyebrows) {
            return false;
        }
        if (IsPartInIndexedPool(browPart, targetRace, sex, topology)) {
            return true;
        }
        const auto* targetPool = GetPool(targetRace, sex, topology);
        if (!targetPool || targetPool->eyebrows.empty()) {
            return false;
        }
        if (!HaveCompatibleBrowGeometry(browPart, targetPool->eyebrows.front())) {
            return false;
        }
        const std::uint64_t sexBit = static_cast<std::uint64_t>(sex);
        for (const auto& [key, dualPool] : pools_) {
            if ((key & 1ull) != sexBit) {
                continue;
            }
            const auto& candBrows = (topology == Foundation::TopologyPool::HighPolyHead)
                                        ? dualPool.highPolyHead.eyebrows
                                        : dualPool.vanilla.eyebrows;
            for (const auto* entry : candBrows) {
                if (entry == browPart) {
                    return true;
                }
            }
        }
        return false;
    }

    std::vector<std::int32_t> HeadPartPoolIndexer::GetNativeMorphPresets(
        const RE::TESRace* race,
        Foundation::Sex sex,
        std::size_t slot) const {
        if (!built_ || !race || slot >= 4u) {
            return {};
        }

        static const std::vector<std::int32_t> kEmptyPresets{};
        const auto ownIt = nativeMorphPresets_.find(MakeRaceSexKey(race, sex));
        const auto& ownPresets =
            (ownIt != nativeMorphPresets_.end()) ? ownIt->second[slot] : kEmptyPresets;
        if (Core::HasSufficientPresetDiversity(ownPresets.size())) {
            return ownPresets;
        }

        const bool isChildRace = IsEffectiveChildRace(race);
        const bool canUseMorphRace =
            race->morphRace != nullptr && (!isChildRace || IsEffectiveChildRace(race->morphRace));
        const auto morphIt = canUseMorphRace
                                 ? nativeMorphPresets_.find(MakeRaceSexKey(race->morphRace, sex))
                                 : nativeMorphPresets_.end();
        const auto& morphPresets =
            (morphIt != nativeMorphPresets_.end()) ? morphIt->second[slot] : kEmptyPresets;

        const auto direct = Core::ResolveNativeMorphPresetPool(ownPresets, morphPresets, {});
        if (Core::HasSufficientPresetDiversity(direct.size())) {
            return direct;
        }

        auto extractChargenTriPair = [&](const RE::TESRace* r) -> std::pair<std::string, std::string> {
            if (!r) {
                return {};
            }
            const auto it = pools_.find(MakeRaceSexKey(r, sex));
            if (it == pools_.end()) {
                return {};
            }
            auto getTri = [](const RE::BGSHeadPart* fp) -> std::string {
                if (!fp) {
                    return {};
                }
                const char* raw =
                    fp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
                return NormalizeAssetPath(raw ? raw : "");
            };
            return { getTri(it->second.vanilla.primaryFace), getTri(it->second.highPolyHead.primaryFace) };
        };

        auto [refVanTri, refHphTri] = extractChargenTriPair(race);
        if (refVanTri.empty() && refHphTri.empty() && canUseMorphRace) {
            std::tie(refVanTri, refHphTri) = extractChargenTriPair(race->morphRace);
        }
        if (refVanTri.empty() && refHphTri.empty()) {
            return direct;
        }

        const std::string_view rawEdid = race->GetFormEditorID() ? race->GetFormEditorID() : "";
        const std::string targetNormKey = Core::NormalizeRaceKey(rawEdid);
        const bool targetIsElder = EqualsCaseInsensitive(rawEdid, "ElderRace");
        const bool targetIsOrc = (targetNormKey == "orc");
        const Core::RaceGroup targetGroup = ResolveRaceGroup(race);
        const bool targetIsMer = IsMerRace(race);

        std::vector<Core::SharedTriPeerPresets> peers;
        const std::uint64_t sexBit = static_cast<std::uint64_t>(sex);
        for (const auto& [key, dualPool] : pools_) {
            if ((key & 1ull) != sexBit || !dualPool.race || dualPool.race == race) {
                continue;
            }
            const auto getTri = [](const RE::BGSHeadPart* fp) -> std::string {
                if (!fp) {
                    return {};
                }
                const char* raw =
                    fp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
                return NormalizeAssetPath(raw ? raw : "");
            };
            const std::string candVanTri = getTri(dualPool.vanilla.primaryFace);
            const std::string candHphTri = getTri(dualPool.highPolyHead.primaryFace);
            const bool sharesTri =
                (!refVanTri.empty() && candVanTri == refVanTri) ||
                (!refHphTri.empty() && candHphTri == refHphTri);
            if (!sharesTri) {
                continue;
            }
            const auto nIt = nativeMorphPresets_.find(key);
            if (nIt == nativeMorphPresets_.end() || nIt->second[slot].empty()) {
                continue;
            }
            const std::string_view candEdid =
                dualPool.race->GetFormEditorID() ? dualPool.race->GetFormEditorID() : "";
            const std::string candNormKey = Core::NormalizeRaceKey(candEdid);
            peers.push_back(Core::SharedTriPeerPresets{
                .presets = nIt->second[slot],
                .sameRaceGroup = (ResolveRaceGroup(dualPool.race) == targetGroup),
                .sameMerClass = (IsMerRace(dualPool.race) == targetIsMer),
                .isElder = EqualsCaseInsensitive(candEdid, "ElderRace"),
                .isOrc = (candNormKey == "orc")
            });
        }

        return Core::ResolveNativeMorphPresetPool(
            ownPresets, morphPresets, peers, targetIsElder, targetIsOrc);
    }

    bool HeadPartPoolIndexer::SharesHumanoidChargenTri(const RE::TESRace* race) const noexcept {
        if (!built_ || !race || IsEffectiveChildRace(race) || humanoidChargenTris_.empty()) {
            return false;
        }
        auto matchesRace = [&](const RE::TESRace* r) noexcept -> bool {
            if (!r) {
                return false;
            }
            for (const auto sex : { Foundation::Sex::Male, Foundation::Sex::Female }) {
                const auto it = pools_.find(MakeRaceSexKey(r, sex));
                if (it == pools_.end()) {
                    continue;
                }
                for (const RE::BGSHeadPart* fp :
                     { it->second.vanilla.primaryFace, it->second.highPolyHead.primaryFace }) {
                    if (!fp) {
                        continue;
                    }
                    const char* raw =
                        fp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
                    const std::string norm = NormalizeAssetPath(raw ? raw : "");
                    if (!norm.empty() &&
                        std::ranges::find(humanoidChargenTris_, norm) != humanoidChargenTris_.end()) {
                        return true;
                    }
                }
            }
            return false;
        };
        return matchesRace(race) || matchesRace(race->morphRace);
    }

    std::vector<RE::TESNPC*> HeadPartPoolIndexer::GatherCompatiblePeerPresets(
        const RE::TESRace* race,
        Foundation::Sex sex) const {
        std::vector<RE::TESNPC*> out;
        if (!built_ || !race) {
            return out;
        }

        auto getTriPair = [&](const RE::TESRace* r) -> std::pair<std::string, std::string> {
            if (!r) {
                return {};
            }
            const auto it = pools_.find(MakeRaceSexKey(r, sex));
            if (it == pools_.end()) {
                return {};
            }
            auto getTri = [](const RE::BGSHeadPart* fp) -> std::string {
                if (!fp) {
                    return {};
                }
                const char* raw =
                    fp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
                return NormalizeAssetPath(raw ? raw : "");
            };
            return { getTri(it->second.vanilla.primaryFace), getTri(it->second.highPolyHead.primaryFace) };
        };

        const bool canUseMorphRace =
            race->morphRace != nullptr &&
            (!IsEffectiveChildRace(race) || IsEffectiveChildRace(race->morphRace));
        auto [refVanTri, refHphTri] = getTriPair(race);
        if (refVanTri.empty() && refHphTri.empty() && canUseMorphRace) {
            std::tie(refVanTri, refHphTri) = getTriPair(race->morphRace);
        }
        if (refVanTri.empty() && refHphTri.empty()) {
            return out;
        }

        const std::string_view rawEdid = race->GetFormEditorID() ? race->GetFormEditorID() : "";
        const bool targetIsElder = EqualsCaseInsensitive(rawEdid, "ElderRace");
        const bool targetIsOrc = (Core::NormalizeRaceKey(rawEdid) == "orc");
        const Core::RaceGroup targetGroup = ResolveRaceGroup(race);
        const bool targetIsMer = IsMerRace(race);
        const auto sexIdx = static_cast<std::size_t>(sex);
        const std::uint64_t sexBit = static_cast<std::uint64_t>(sex);

        for (const auto& [key, dualPool] : pools_) {
            if ((key & 1ull) != sexBit || !dualPool.race || dualPool.race == race) {
                continue;
            }
            const std::string_view candEdid =
                dualPool.race->GetFormEditorID() ? dualPool.race->GetFormEditorID() : "";
            if (!targetIsElder && EqualsCaseInsensitive(candEdid, "ElderRace")) {
                continue;
            }
            if (!targetIsOrc && Core::NormalizeRaceKey(candEdid) == "orc") {
                continue;
            }
            if (ResolveRaceGroup(dualPool.race) != targetGroup ||
                IsMerRace(dualPool.race) != targetIsMer) {
                continue;
            }
            auto [candVanTri, candHphTri] = getTriPair(dualPool.race);
            const bool sharesTri =
                (!refVanTri.empty() && candVanTri == refVanTri) ||
                (!refHphTri.empty() && candHphTri == refHphTri);
            if (!sharesTri) {
                continue;
            }
            const auto* fr = dualPool.race->faceRelatedData[sexIdx];
            if (!fr || !fr->presetNPCs) {
                continue;
            }
            for (auto* preset : *fr->presetNPCs) {
                if (preset && preset->faceData &&
                    std::ranges::find(out, preset) == out.end()) {
                    out.push_back(preset);
                }
            }
        }
        return out;
    }

    std::vector<Foundation::FaceMorphVector> HeadPartPoolIndexer::GatherChildNativeMorphPool(
        const RE::TESRace* race,
        Foundation::Sex sex,
        Foundation::TopologyPool topology) const {
        std::vector<Foundation::FaceMorphVector> out;
        if (!built_ || !race || !IsEffectiveChildRace(race)) {
            return out;
        }

        const bool wantHp = (topology == Foundation::TopologyPool::HighPolyHead);
        const auto& sampleTable = wantHp ? childHpNativeMorphSamples_ : childNativeMorphSamples_;

        const std::uint64_t ownKey = MakeRaceSexKey(race, sex);
        if (const auto it = sampleTable.find(ownKey); it != sampleTable.end()) {
            out.insert(out.end(), it->second.begin(), it->second.end());
        }
        if (out.size() >= 6u) {
            return out;
        }

        auto resolveChargenTri = [&](const RE::TESRace* r) -> std::string {
            if (!r) {
                return {};
            }
            const auto it = pools_.find(MakeRaceSexKey(r, sex));
            if (it == pools_.end()) {
                return {};
            }
            const RE::BGSHeadPart* fp =
                wantHp ? it->second.highPolyHead.primaryFace : it->second.vanilla.primaryFace;
            if (!fp) {
                return {};
            }
            const char* raw =
                fp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
            return NormalizeAssetPath(raw ? raw : "");
        };

        std::string refTri = resolveChargenTri(race);
        if (refTri.empty() && race->morphRace && IsEffectiveChildRace(race->morphRace)) {
            refTri = resolveChargenTri(race->morphRace);
        }
        if (refTri.empty()) {
            return out;
        }

        const std::uint64_t sexBit = static_cast<std::uint64_t>(sex);
        const bool targetIsMer = IsMerRace(race);
        const Core::RaceGroup targetGroup = ResolveRaceGroup(race);

        auto appendSharedPeers = [&](bool requireSameMerClass) {
            for (const auto& [key, dualPool] : pools_) {
                if ((key & 1ull) != sexBit || !dualPool.race || dualPool.race == race ||
                    !IsEffectiveChildRace(dualPool.race)) {
                    continue;
                }
                if (ResolveRaceGroup(dualPool.race) != targetGroup) {
                    continue;
                }
                const bool sameMer = (IsMerRace(dualPool.race) == targetIsMer);
                if (requireSameMerClass ? !sameMer : sameMer) {
                    continue;
                }
                if (resolveChargenTri(dualPool.race) != refTri) {
                    continue;
                }
                if (const auto sIt = sampleTable.find(key); sIt != sampleTable.end()) {
                    out.insert(out.end(), sIt->second.begin(), sIt->second.end());
                }
            }
        };

        appendSharedPeers(/*requireSameMerClass=*/true);
        if (out.size() < 6u) {
            appendSharedPeers(/*requireSameMerClass=*/false);
        }
        return out;
    }

    std::vector<std::int32_t> HeadPartPoolIndexer::GetSharedTriMorphPresets(
        const RE::TESRace* race,
        Foundation::Sex sex,
        std::size_t slot) const {
        if (!built_ || !race || slot >= 4u) {
            return {};
        }
        auto resolveRefChargenTri = [&](const RE::TESRace* r) -> std::string {
            if (!r) {
                return {};
            }
            const auto it = pools_.find(MakeRaceSexKey(r, sex));
            if (it == pools_.end()) {
                return {};
            }
            const bool preferHp =
                SelectPreferredTopology(r, sex) == Foundation::TopologyPool::HighPolyHead;
            const RE::BGSHeadPart* refFace = preferHp
                ? (it->second.highPolyHead.primaryFace ? it->second.highPolyHead.primaryFace
                                                       : it->second.vanilla.primaryFace)
                : (it->second.vanilla.primaryFace ? it->second.vanilla.primaryFace
                                                  : it->second.highPolyHead.primaryFace);
            if (!refFace) {
                return {};
            }
            const char* rawTri =
                refFace->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
            return NormalizeAssetPath(rawTri ? rawTri : "");
        };

        const bool canUseMorphRace =
            race->morphRace != nullptr &&
            (!IsEffectiveChildRace(race) || IsEffectiveChildRace(race->morphRace));
        std::string refChargenTri = resolveRefChargenTri(race);
        if (refChargenTri.empty() && canUseMorphRace) {
            refChargenTri = resolveRefChargenTri(race->morphRace);
        }
        if (refChargenTri.empty()) {
            return GetNativeMorphPresets(race, sex, slot);
        }

        std::vector<std::int32_t> merged;
        const std::uint64_t sexBit = static_cast<std::uint64_t>(sex);
        for (const auto& [key, dualPool] : pools_) {
            if ((key & 1ull) != sexBit) {
                continue;
            }
            const bool candPreferHp =
                dualPool.race != nullptr &&
                SelectPreferredTopology(dualPool.race, sex) == Foundation::TopologyPool::HighPolyHead;
            const RE::BGSHeadPart* candFace = candPreferHp
                ? (dualPool.highPolyHead.primaryFace ? dualPool.highPolyHead.primaryFace
                                                     : dualPool.vanilla.primaryFace)
                : (dualPool.vanilla.primaryFace ? dualPool.vanilla.primaryFace
                                                : dualPool.highPolyHead.primaryFace);
            if (!candFace) {
                continue;
            }
            const char* candRaw =
                candFace->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
            if (NormalizeAssetPath(candRaw ? candRaw : "") != refChargenTri) {
                continue;
            }
            if (const auto nIt = nativeMorphPresets_.find(key); nIt != nativeMorphPresets_.end()) {
                const auto& vec = nIt->second[slot];
                merged.insert(merged.end(), vec.begin(), vec.end());
            }
        }
        if (merged.empty()) {
            return GetNativeMorphPresets(race, sex, slot);
        }
        std::sort(merged.begin(), merged.end());
        merged.erase(std::unique(merged.begin(), merged.end()), merged.end());
        return merged;
    }

    bool HeadPartPoolIndexer::HaveCompatibleEyeGeometry(
        const RE::BGSHeadPart* a,
        const RE::BGSHeadPart* b) noexcept {
        if (!a || !b ||
            a->type.get() != RE::BGSHeadPart::HeadPartType::kEyes ||
            b->type.get() != RE::BGSHeadPart::HeadPartType::kEyes) {
            return false;
        }
        const auto sigA = MakeGeometrySignature(a);
        const auto sigB = MakeGeometrySignature(b);
        if (sigA.defaultTri != sigB.defaultTri || sigA.chargenTri != sigB.chargenTri) {
            return false;
        }
        if (!sigA.raceTri.empty() && !sigB.raceTri.empty() && sigA.raceTri != sigB.raceTri) {
            return false;
        }
        try {
            thread_local EyeNifGeoCache s_eyeGeoCache;
            if (!IsBilateralTwoEyedPart(a, s_eyeGeoCache) ||
                !IsBilateralTwoEyedPart(b, s_eyeGeoCache)) {
                return false;
            }
            if (sigA == sigB) {
                return true;
            }
            const auto geoA = InspectEyeNifGeometry(sigA.model, s_eyeGeoCache);
            const auto geoB = InspectEyeNifGeometry(sigB.model, s_eyeGeoCache);
            return AreEyeCentersCompatible(geoA, geoB);
        } catch (...) {
            return false;
        }
    }

    bool HeadPartPoolIndexer::HaveCompatibleEyeUvLayout(
        const RE::BGSHeadPart* a,
        const RE::BGSHeadPart* b) noexcept {
        if (!a || !b ||
            a->type.get() != RE::BGSHeadPart::HeadPartType::kEyes ||
            b->type.get() != RE::BGSHeadPart::HeadPartType::kEyes) {
            return false;
        }
        const std::string modelA = NormalizeAssetPath(a->model.c_str() ? a->model.c_str() : "");
        const std::string modelB = NormalizeAssetPath(b->model.c_str() ? b->model.c_str() : "");
        if (modelA.empty() || modelB.empty()) {
            return false;
        }
        try {
            thread_local EyeNifGeoCache s_eyeGeoCache;
            if (!IsBilateralTwoEyedPart(a, s_eyeGeoCache) ||
                !IsBilateralTwoEyedPart(b, s_eyeGeoCache)) {
                return false;
            }
            if (modelA == modelB) {
                return true;
            }
            thread_local std::unordered_map<std::string, std::vector<std::uint8_t>> s_eyeBytesCache;
            thread_local std::unordered_map<std::string, bool> s_pairUvCache;
            const std::string pairKey =
                (modelA < modelB) ? (modelA + "|" + modelB) : (modelB + "|" + modelA);
            if (const auto it = s_pairUvCache.find(pairKey); it != s_pairUvCache.end()) {
                return it->second;
            }
            auto getEyeBytes = [&](const std::string& normModel, const char* rawPath)
                -> const std::vector<std::uint8_t>& {
                if (const auto it = s_eyeBytesCache.find(normModel); it != s_eyeBytesCache.end()) {
                    return it->second;
                }
                std::vector<std::uint8_t> bytes;
                const std::string vfsPath = BuildMeshVfsPath(rawPath);
                if (!vfsPath.empty()) {
                    (void)ReadVfsFileBytes(vfsPath, bytes);
                }
                return s_eyeBytesCache.emplace(normModel, std::move(bytes)).first->second;
            };
            const auto& bytesA = getEyeBytes(modelA, a->model.c_str());
            const auto& bytesB = getEyeBytes(modelB, b->model.c_str());
            const bool ok = Core::AreEyeMeshUvLayoutsCompatible(bytesA, bytesB);
            s_pairUvCache.emplace(pairKey, ok);
            return ok;
        } catch (...) {
            return false;
        }
    }

    bool HeadPartPoolIndexer::HaveCompatibleBrowGeometry(
        const RE::BGSHeadPart* a,
        const RE::BGSHeadPart* b) noexcept {
        if (!a || !b ||
            a->type.get() != RE::BGSHeadPart::HeadPartType::kEyebrows ||
            b->type.get() != RE::BGSHeadPart::HeadPartType::kEyebrows) {
            return false;
        }
        const auto sigA = MakeGeometrySignature(a);
        const auto sigB = MakeGeometrySignature(b);
        return !sigA.model.empty() && sigA == sigB;
    }

    bool HeadPartPoolIndexer::HaveIdenticalHeadPartGeometry(
        const RE::BGSHeadPart* a,
        const RE::BGSHeadPart* b) noexcept {
        if (!a || !b || a->type.get() != b->type.get()) {
            return false;
        }
        const auto sigA = MakeGeometrySignature(a);
        const auto sigB = MakeGeometrySignature(b);
        return !sigA.model.empty() && sigA == sigB;
    }

    bool HeadPartPoolIndexer::IsAuthoritativeBaseOrHphPart(
        const RE::BGSHeadPart* hp) noexcept {
        return hp != nullptr &&
               (IsBaseOrHphMaster(hp->GetFile(0)) ||
                GetSingleton().childHighPolyParts_.contains(hp));
    }

    std::uint64_t HeadPartPoolIndexer::MakeRaceSexKey(
        const RE::TESRace* race,
        Foundation::Sex sex) noexcept {
        const std::uint64_t formId = race ? static_cast<std::uint64_t>(race->GetFormID()) : 0ull;
        return (formId << 1u) | static_cast<std::uint64_t>(sex);
    }

    void HeadPartPoolIndexer::ForEachIndexedPool(
        const std::function<void(
            const RE::TESRace* race,
            Foundation::Sex sex,
            Foundation::TopologyPool topology,
            const RaceSexHeadPartPool& pool)>& visitor) const {
        if (!built_ || !visitor) {
            return;
        }
        for (const auto& [key, dual] : pools_) {
            if (!dual.race) {
                continue;
            }
            const auto sex = ((key & 1ull) == static_cast<std::uint64_t>(Foundation::Sex::Female))
                                 ? Foundation::Sex::Female
                                 : Foundation::Sex::Male;
            visitor(dual.race, sex, Foundation::TopologyPool::Vanilla, dual.vanilla);
            visitor(dual.race, sex, Foundation::TopologyPool::HighPolyHead, dual.highPolyHead);
        }
    }

}  // namespace MORWHA::Engine
