#include "ChildHeadPartCompatSupport.h"

#include "morwha/core/MorwhaCore.h"
#include "morwha/engine/EngineLogging.h"
#include "morwha/engine/HeadPartPoolIndexer.h"
#include "morwha/engine/TesNpcHydrator.h"
#include "morwha/engine/VfsAssetReader.h"

#include <array>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace MORWHA::Engine {

    namespace {

        constexpr RE::FormID kActorTypeUndeadKeywordFormId = 0x013796u;
        constexpr RE::FormID kActorTypeGhostKeywordFormId = 0x0D205Eu;
        constexpr std::uint32_t kNordRaceChildLocalId = 0x02C65Bu;

        [[nodiscard]] std::string NormalizeLowerMeshPath(std::string_view raw) {
            std::string out = BuildMeshVfsPath(raw);
            for (char& ch : out) {
                if (ch == '/') {
                    ch = '\\';
                } else {
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                }
            }
            return out;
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

        [[nodiscard]] bool IsChildExclusiveValidRacesListCached(
            const RE::BGSListForm* validRaces,
            std::unordered_map<const RE::BGSListForm*, bool>& listCache,
            std::unordered_map<const RE::TESRace*, bool>& childRaceCache) {
            if (!validRaces || validRaces->forms.empty()) {
                return false;
            }
            if (const auto it = listCache.find(validRaces); it != listCache.end()) {
                return it->second;
            }
            bool allChild = true;
            for (const auto* form : validRaces->forms) {
                const auto* r = form ? form->As<RE::TESRace>() : nullptr;
                if (!r) {
                    allChild = false;
                    break;
                }
                auto [rIt, inserted] = childRaceCache.try_emplace(r, false);
                if (inserted) {
                    rIt->second = IsEffectiveChildRace(r);
                }
                if (!rIt->second) {
                    allChild = false;
                    break;
                }
            }
            listCache.emplace(validRaces, allChild);
            return allChild;
        }

        [[nodiscard]] bool VfsMeshHasBytes(std::string_view rawModel) {
            if (rawModel.empty()) {
                return false;
            }
            const std::string vfsPath = BuildMeshVfsPath(rawModel);
            if (vfsPath.empty()) {
                return false;
            }
            std::array<std::uint8_t, 16u> hdr{};
            std::size_t readBytes = 0u;
            std::size_t totalBytes = 0u;
            return ReadVfsFileHeaderAndTotalSize(vfsPath, hdr, readBytes, totalBytes) &&
                   totalBytes > 16u;
        }

        [[nodiscard]] int MapHeadPartTypeToSlot(RE::BGSHeadPart::HeadPartType type) noexcept {
            switch (type) {
            case RE::BGSHeadPart::HeadPartType::kFace:
                return 0;
            case RE::BGSHeadPart::HeadPartType::kEyes:
                return 1;
            case RE::BGSHeadPart::HeadPartType::kMisc:
                return 2;
            default:
                return -1;
            }
        }

        struct RefChargenTri {
            std::string rawModel{};
            std::string normVfsPath{};
            std::vector<std::uint8_t> bytes{};

            [[nodiscard]] bool IsValid() const noexcept {
                return !rawModel.empty() && !bytes.empty();
            }
        };

    }  // namespace

    Core::MortalMacroGroup ClassifyEffectiveChildMacroGroup(const RE::TESRace* race) {
        if (!race) {
            return Core::MortalMacroGroup::Other;
        }
        const std::string_view ownEdid = race->GetFormEditorID() ? race->GetFormEditorID() : "";
        const std::string_view morphEdid =
            (race->morphRace && race->morphRace->GetFormEditorID())
                ? race->morphRace->GetFormEditorID()
                : "";
        const std::string stem = Core::ClassifyChildRaceAncestryStem(
            ownEdid,
            GetSkyrimBaseLocalId(race),
            morphEdid,
            GetSkyrimBaseLocalId(race->morphRace));
        return Core::ClassifyMortalMacroGroup(stem, ownEdid);
    }

    std::size_t BindCompatibleChildChargenMorphs(RE::TESDataHandler* dataHandler) {
        if (!dataHandler) {
            return 0u;
        }

        // Collect canonical human child races (preferring NordRaceChild 0x02C65B first) to harvest
        // reference kChargenMorph .tri assets for kFace (slot 0), kEyes (slot 1), and kMisc (slot 2).
        std::vector<RE::TESRace*> manChildRaces;
        std::unordered_set<const RE::TESRace*> mortalChildRaces;
        std::unordered_map<const RE::TESRace*, bool> childRaceCache;
        for (auto* race : dataHandler->GetFormArray<RE::TESRace>()) {
            if (!race || race->IsDeleted()) {
                continue;
            }
            const bool isChild = IsEffectiveChildRace(race);
            childRaceCache.emplace(race, isChild);
            if (!isChild ||
                !race->data.flags.all(RE::RACE_DATA::Flag::kFaceGenHead) ||
                race->HasKeywordID(kActorTypeUndeadKeywordFormId) ||
                race->HasKeywordID(kActorTypeGhostKeywordFormId)) {
                continue;
            }
            mortalChildRaces.insert(race);
            if (ClassifyEffectiveChildMacroGroup(race) == Core::MortalMacroGroup::Man) {
                if (GetSkyrimBaseLocalId(race) == kNordRaceChildLocalId) {
                    manChildRaces.insert(manChildRaces.begin(), race);
                } else {
                    manChildRaces.push_back(race);
                }
            }
        }
        if (manChildRaces.empty() || mortalChildRaces.empty()) {
            return 0u;
        }

        // refs[slot 0..2][sex 0..1]
        std::array<std::array<RefChargenTri, 2>, 3> refs{};
        auto tryPopulateRef = [&](RE::BGSHeadPart* hp, std::size_t sexIdx) {
            if (!hp || hp->flags.all(RE::BGSHeadPart::Flag::kIsExtraPart)) {
                return;
            }
            const int slot = MapHeadPartTypeToSlot(hp->type.get());
            if (slot < 0 || refs[static_cast<std::size_t>(slot)][sexIdx].IsValid()) {
                return;
            }
            const char* rawTri =
                hp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
            if (!rawTri || rawTri[0] == '\0') {
                return;
            }
            const std::string vfsPath = BuildMeshVfsPath(rawTri);
            if (vfsPath.empty()) {
                return;
            }
            std::vector<std::uint8_t> triBytes;
            if (!ReadVfsFileBytes(vfsPath, triBytes) || triBytes.size() < 64u) {
                return;
            }
            auto& dst = refs[static_cast<std::size_t>(slot)][sexIdx];
            dst.rawModel = rawTri;
            dst.normVfsPath = NormalizeLowerMeshPath(rawTri);
            dst.bytes = std::move(triBytes);
        };

        for (auto* refRace : manChildRaces) {
            for (const std::size_t sexIdx : { std::size_t{ 0 }, std::size_t{ 1 } }) {
                const RE::SEX reSex = (sexIdx == 1u) ? RE::SEX::kFemale : RE::SEX::kMale;
                tryPopulateRef(refRace->GetHeadPartByType(RE::BGSHeadPart::HeadPartType::kFace, reSex), sexIdx);
                tryPopulateRef(refRace->GetHeadPartByType(RE::BGSHeadPart::HeadPartType::kEyes, reSex), sexIdx);
                tryPopulateRef(refRace->GetHeadPartByType(RE::BGSHeadPart::HeadPartType::kMisc, reSex), sexIdx);
                if (const auto* fr = refRace->faceRelatedData[sexIdx]; fr && fr->headParts) {
                    for (auto* hp : *fr->headParts) {
                        tryPopulateRef(hp, sexIdx);
                    }
                }
            }
        }

        // If no human child race ships a dynamic kFace chargen .tri (e.g. unmodded vanilla children), skip.
        if (!refs[0][0].IsValid() && !refs[0][1].IsValid()) {
            return 0u;
        }

        // Collect all unique child-race kFace / kEyes / kMisc head parts lacking a valid kChargenMorph .tri.
        std::vector<RE::BGSHeadPart*> candidates;
        std::unordered_set<const RE::BGSHeadPart*> seen;
        auto considerPart = [&](RE::BGSHeadPart* hp) {
            if (!hp || hp->flags.all(RE::BGSHeadPart::Flag::kIsExtraPart) ||
                MapHeadPartTypeToSlot(hp->type.get()) < 0 || !seen.insert(hp).second) {
                return;
            }
            const char* rawModel = hp->model.c_str();
            if (!rawModel || rawModel[0] == '\0') {
                return;
            }
            const char* existingTri =
                hp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str();
            if (existingTri && existingTri[0] != '\0' && VfsMeshHasBytes(existingTri)) {
                return;
            }
            candidates.push_back(hp);
        };

        std::unordered_map<const RE::BGSListForm*, bool> childExclusiveListCache;
        for (const auto* race : mortalChildRaces) {
            for (const std::size_t sexIdx : { std::size_t{ 0 }, std::size_t{ 1 } }) {
                if (const auto* fr = race->faceRelatedData[sexIdx]; fr && fr->headParts) {
                    for (auto* hp : *fr->headParts) {
                        if (!hp || (hp->validRaces &&
                                    !IsChildExclusiveValidRacesListCached(
                                        hp->validRaces, childExclusiveListCache, childRaceCache))) {
                            continue;
                        }
                        considerPart(hp);
                    }
                }
            }
        }
        for (auto* hp : dataHandler->GetFormArray<RE::BGSHeadPart>()) {
            if (!hp || hp->flags.all(RE::BGSHeadPart::Flag::kIsExtraPart) ||
                MapHeadPartTypeToSlot(hp->type.get()) < 0 || !hp->validRaces) {
                continue;
            }
            if (IsChildExclusiveValidRacesListCached(
                    hp->validRaces, childExclusiveListCache, childRaceCache)) {
                considerPart(hp);
            }
        }

        if (candidates.empty()) {
            return 0u;
        }

        std::unordered_map<std::string, std::vector<std::uint8_t>> nifBytesCache;
        std::unordered_map<std::string, bool> parityCache;
        std::size_t patchedCount = 0u;

        for (auto* hp : candidates) {
            const int slot = MapHeadPartTypeToSlot(hp->type.get());
            if (slot < 0) {
                continue;
            }
            const std::string normNif = NormalizeLowerMeshPath(hp->model.c_str());
            if (normNif.empty()) {
                continue;
            }
            auto nifIt = nifBytesCache.find(normNif);
            if (nifIt == nifBytesCache.end()) {
                std::vector<std::uint8_t> bytes;
                (void)ReadVfsFileBytes(normNif, bytes);
                nifIt = nifBytesCache.emplace(normNif, std::move(bytes)).first;
            }
            if (nifIt->second.size() < 64u) {
                continue;
            }

            const bool femaleOnly =
                hp->flags.all(RE::BGSHeadPart::Flag::kFemale) &&
                !hp->flags.all(RE::BGSHeadPart::Flag::kMale);
            const std::array<std::size_t, 2> sexOrder =
                femaleOnly ? std::array<std::size_t, 2>{ 1u, 0u }
                           : std::array<std::size_t, 2>{ 0u, 1u };

            for (const std::size_t sexIdx : sexOrder) {
                const auto& ref = refs[static_cast<std::size_t>(slot)][sexIdx];
                if (!ref.IsValid()) {
                    continue;
                }
                const std::string cacheKey = normNif + "|" + ref.normVfsPath;
                auto pIt = parityCache.find(cacheKey);
                if (pIt == parityCache.end()) {
                    const bool ok = Core::IsMeshCompatibleWithChargenTri(nifIt->second, ref.bytes);
                    pIt = parityCache.emplace(cacheKey, ok).first;
                }
                if (pIt->second) {
                    hp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].SetModel(
                        ref.rawModel.c_str());
                    ++patchedCount;
                    MORWHA_LOG_DEBUG(
                        "ChildHeadPartCompatSupport: Bound compatible chargen .tri '{}' onto child headPart {:08X} ('{}', type={})",
                        ref.rawModel,
                        hp->GetFormID(),
                        hp->GetFormEditorID() ? hp->GetFormEditorID() : "",
                        static_cast<unsigned>(hp->type.get()));
                    break;
                }
            }
        }

        return patchedCount;
    }

}  // namespace MORWHA::Engine
