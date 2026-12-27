#include "morwha/engine/ChimeraAccessoryCatalog.h"

#include "morwha/engine/ChildRaceCatalog.h"
#include "morwha/engine/EngineLogging.h"
#include "morwha/engine/FormRefResolver.h"
#include "morwha/engine/HeadPartPoolIndexer.h"
#include "morwha/engine/HybridSkinService.h"
#include "morwha/engine/TesNpcHydrator.h"
#include "morwha/engine/VfsAssetReader.h"
#include "morwha/state/ChimeraAccessoryManifest.h"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <memory>
#include <random>
#include <string_view>

namespace MORWHA::Engine {

    namespace {

        constexpr std::uint32_t kNakedTailKhajiitFormId = 0x0B79B9u;
        constexpr std::uint32_t kNakedTailArgonianFormId = 0x069CE2u;
        constexpr std::uint32_t kHeadPartsAllRacesMinusBeastFormId = 0x0A803Fu;
        constexpr std::uint32_t kNordRaceFormId = 0x013746u;
        constexpr std::uint32_t kNordRaceChildFormId = 0x02C65Bu;
        constexpr std::uint32_t kRaceMenuHornHeadPartType = 32u;

        [[nodiscard]] std::string NormalizeLowerVfsMeshKey(const char* rawPath) {
            if (!rawPath || rawPath[0] == '\0') {
                return {};
            }
            std::string vfs = BuildMeshVfsPath(rawPath);
            for (char& ch : vfs) {
                if (ch == '/') {
                    ch = '\\';
                } else {
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                }
            }
            return vfs;
        }

        [[nodiscard]] std::uint8_t LineageToBitMask(State::ChimeraManifestLineage lineage) noexcept {
            switch (lineage) {
            case State::ChimeraManifestLineage::HumanoidKhajiit:
                return 0x1u;
            case State::ChimeraManifestLineage::HumanoidArgonian:
                return 0x2u;
            case State::ChimeraManifestLineage::AnyChimera:
                return 0x3u;
            }
            return 0u;
        }

        [[nodiscard]] std::uint8_t DomainLineageBit(Core::ChimeraLineageKind kind) noexcept {
            switch (kind) {
            case Core::ChimeraLineageKind::HumanoidKhajiit:
                return 0x1u;
            case Core::ChimeraLineageKind::HumanoidArgonian:
                return 0x2u;
            default:
                return 0u;
            }
        }

        [[nodiscard]] std::uint8_t SexFilterToMask(State::ChimeraAccessorySexFilter sex) noexcept {
            switch (sex) {
            case State::ChimeraAccessorySexFilter::Male:
                return 0x1u;
            case State::ChimeraAccessorySexFilter::Female:
                return 0x2u;
            case State::ChimeraAccessorySexFilter::Any:
                return 0x3u;
            }
            return 0x3u;
        }

        [[nodiscard]] std::uint8_t DomainSexBit(Foundation::Sex sex) noexcept {
            return (sex == Foundation::Sex::Male) ? 0x1u : 0x2u;
        }

        [[nodiscard]] bool VfsAssetExists(std::string_view vfsPath) {
            if (vfsPath.empty()) {
                return false;
            }
            std::array<std::uint8_t, 16u> hdr{};
            std::size_t bytesRead = 0u;
            std::size_t totalBytes = 0u;
            return ReadVfsFileHeaderAndTotalSize(vfsPath, hdr, bytesRead, totalBytes) &&
                   totalBytes > 0u;
        }

        /// Resolves a HeadPart model path in VFS, falling back to stripping accidental
        /// mod-author "<mod>\Meshes\" prefixes (e.g. "Sharpened Teeth\Meshes\MouthHumanF.NIF" -> "MouthHumanF.NIF").
        [[nodiscard]] std::string ResolveHeadPartModelRelPath(
            std::string_view rawModel,
            bool& outOverridden) {
            outOverridden = false;
            if (rawModel.empty()) {
                return {};
            }
            if (VfsAssetExists(BuildMeshVfsPath(rawModel))) {
                return std::string(rawModel);
            }

            std::string normalized;
            normalized.reserve(rawModel.size());
            std::string lowerNorm;
            lowerNorm.reserve(rawModel.size());
            for (const char ch : rawModel) {
                const char slash = (ch == '/') ? '\\' : ch;
                normalized.push_back(slash);
                lowerNorm.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(slash))));
            }
            constexpr std::string_view kMeshesNeedle = "\\meshes\\";
            const std::size_t pos = lowerNorm.find(kMeshesNeedle);
            if (pos != std::string::npos) {
                std::string stripped = normalized.substr(pos + kMeshesNeedle.size());
                if (!stripped.empty() && VfsAssetExists(BuildMeshVfsPath(stripped))) {
                    outOverridden = true;
                    return stripped;
                }
            }
            return {};
        }

        [[nodiscard]] bool VerifyAndResolveHeadPartMeshes(
            const RE::BGSHeadPart* hp,
            std::string& outResolvedModelRelPath,
            bool& outNeedsOverride) {
            outResolvedModelRelPath.clear();
            outNeedsOverride = false;
            if (!hp || hp->model.c_str() == nullptr || hp->model.c_str()[0] == '\0') {
                return false;
            }
            outResolvedModelRelPath = ResolveHeadPartModelRelPath(hp->model.c_str(), outNeedsOverride);
            if (outResolvedModelRelPath.empty()) {
                return false;
            }
            for (const auto* extra : hp->extraParts) {
                if (!extra || extra->model.c_str() == nullptr || extra->model.c_str()[0] == '\0') {
                    return false;
                }
                bool dummyOverride = false;
                if (ResolveHeadPartModelRelPath(extra->model.c_str(), dummyOverride).empty()) {
                    return false;
                }
            }
            return true;
        }

        [[nodiscard]] bool VerifyArmaMeshesExist(
            const RE::TESObjectARMA* arma,
            State::ChimeraAccessorySexFilter sexFilter) {
            if (!arma) {
                return false;
            }
            const auto hasModel = [&](RE::SEX sexIdx) {
                const char* model = arma->bipedModels[sexIdx].model.c_str();
                return (model != nullptr) && (model[0] != '\0') &&
                       VfsAssetExists(BuildMeshVfsPath(model));
            };
            switch (sexFilter) {
            case State::ChimeraAccessorySexFilter::Male:
                return hasModel(RE::SEXES::kMale);
            case State::ChimeraAccessorySexFilter::Female:
                return hasModel(RE::SEXES::kFemale);
            case State::ChimeraAccessorySexFilter::Any:
                return hasModel(RE::SEXES::kMale) && hasModel(RE::SEXES::kFemale);
            }
            return false;
        }

        /// Deep-copies TESModelTextureSwap explicitly because TESModelTextureSwap::CopyComponent
        /// is a stripped editor-only no-op in SkyrimSE.exe runtime builds.
        void CopyModelTextureSwap(
            RE::TESModelTextureSwap& dst,
            const RE::TESModelTextureSwap& src) {
            const char* modelPath = src.GetModel();
            dst.SetModel((modelPath && modelPath[0] != '\0') ? modelPath : "");
            if (src.alternateTextures && src.numAlternateTextures > 0u) {
                auto* arr =
                    RE::calloc<RE::TESModelTextureSwap::AlternateTexture>(src.numAlternateTextures);
                if (arr) {
                    for (std::uint32_t i = 0; i < src.numAlternateTextures; ++i) {
                        std::construct_at(&arr[i]);
                        arr[i].textureSet = src.alternateTextures[i].textureSet;
                        arr[i].index3D = src.alternateTextures[i].index3D;
                        arr[i].unk0C = src.alternateTextures[i].unk0C;
                        arr[i].name3D = src.alternateTextures[i].name3D;
                    }
                    dst.alternateTextures = arr;
                    dst.numAlternateTextures = src.numAlternateTextures;
                }
            }
        }

        template <typename T>
        [[nodiscard]] T* DeterministicPick(
            const std::vector<T*>& candidates,
            Foundation::Seed64 seed,
            std::uint64_t salt) {
            if (candidates.empty()) {
                return nullptr;
            }
            std::mt19937_64 rng(seed.raw() ^ salt);
            std::uniform_int_distribution<std::size_t> dist(0u, candidates.size() - 1u);
            return candidates[dist(rng)];
        }

        template <typename FormT>
        [[nodiscard]] bool IsRuntimeMemberLocked(
            const std::unordered_map<const void*, std::uint32_t>& set,
            const FormT* ptr) noexcept {
            if (!ptr || set.empty()) {
                return false;
            }
            const auto it = set.find(static_cast<const void*>(ptr));
            return it != set.end() &&
                   LookupLiveDynamicForm<FormT>(it->second) == ptr;
        }

    }  // namespace

    ChimeraAccessoryCatalog& ChimeraAccessoryCatalog::GetSingleton() noexcept {
        static ChimeraAccessoryCatalog instance;
        return instance;
    }

    void ChimeraAccessoryCatalog::AppendUniqueRaces(
        RE::TESObjectARMA* arma,
        const std::vector<RE::TESRace*>& humanoidRaces) {
        if (!arma) {
            return;
        }
        for (auto* r : humanoidRaces) {
            if (!r || arma->race == r) {
                continue;
            }
            const bool alreadyPresent = std::ranges::any_of(arma->additionalRaces, [r](const RE::TESRace* existing) {
                return existing == r;
            });
            if (!alreadyPresent) {
                arma->additionalRaces.push_back(r);
            }
        }
    }

    RE::TESObjectARMA* ChimeraAccessoryCatalog::CloneRuntimeArmaForHumanoids(
        RE::TESObjectARMA* srcArma,
        std::string_view editorId) const {
        if (!srcArma) {
            return nullptr;
        }
        auto* clone = RE::IFormFactory::Create<RE::TESObjectARMA>();
        if (!clone) {
            return nullptr;
        }

        clone->race = srcArma->race;
        clone->bipedModelData = srcArma->bipedModelData;
        clone->data = srcArma->data;
        for (const auto idx : { RE::SEXES::kMale, RE::SEXES::kFemale }) {
            CopyModelTextureSwap(clone->bipedModels[idx], srcArma->bipedModels[idx]);
            CopyModelTextureSwap(clone->bipedModel1stPersons[idx], srcArma->bipedModel1stPersons[idx]);
            clone->skinTextures[idx] = srcArma->skinTextures[idx];
            clone->skinTextureSwapLists[idx] = srcArma->skinTextureSwapLists[idx];
        }
        clone->footstepSet = srcArma->footstepSet;
        clone->artObject = srcArma->artObject;
        for (auto* r : srcArma->additionalRaces) {
            if (r) {
                clone->additionalRaces.push_back(r);
            }
        }
        AppendUniqueRaces(clone, humanoidRaces_);
        AppendUniqueRaces(clone, ChildRaceCatalog::GetSingleton().GetAllChildRaces());

        const std::string edidOwned(editorId);
        clone->SetFormEditorID(edidOwned.c_str());
        clone->InitItem();
        return clone;
    }

    RE::BGSListForm* ChimeraAccessoryCatalog::EnsureHumanoidValidRacesListLocked() const {
        if (auto* live = LookupLiveDynamicForm<RE::BGSListForm>(humanoidValidRacesListId_)) {
            return live;
        }
        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        if (!dataHandler) {
            return nullptr;
        }
        auto* validList = RE::IFormFactory::Create<RE::BGSListForm>();
        if (!validList) {
            return nullptr;
        }
        if (auto* baseList = dataHandler->LookupForm<RE::BGSListForm>(
                kHeadPartsAllRacesMinusBeastFormId, "Skyrim.esm")) {
            for (auto* form : baseList->forms) {
                if (form) {
                    validList->forms.push_back(form);
                }
            }
        }
        auto appendRaces = [&](const std::vector<RE::TESRace*>& races) {
            for (auto* race : races) {
                if (!race) {
                    continue;
                }
                const bool present = std::ranges::any_of(
                    validList->forms, [race](const RE::TESForm* existing) {
                        return existing == race;
                    });
                if (!present) {
                    validList->forms.push_back(race);
                }
            }
        };
        appendRaces(humanoidRaces_);
        appendRaces(beastPlayableRaces_);
        appendRaces(ChildRaceCatalog::GetSingleton().GetAllChildRaces());
        validList->SetFormEditorID("MORWHA_ValidRaces_Humanoid");
        validList->InitItem();
        humanoidValidRacesListId_ = validList->GetFormID();
        return validList;
    }

    RE::TESObjectARMA* ChimeraAccessoryCatalog::EnsureClonedTailArmaLocked(
        State::BeastTailKind tailKind) const {
        std::uint32_t* slotId = nullptr;
        bool sourceReady = false;
        std::uint32_t vanillaLocalId = 0u;
        std::string_view edid;
        if (tailKind == State::BeastTailKind::Khajiit) {
            slotId = &clonedTailKhajiitId_;
            sourceReady = tailKhajiitSourceReady_;
            vanillaLocalId = kNakedTailKhajiitFormId;
            edid = "MORWHA_ARMA_TailKhajiit";
        } else if (tailKind == State::BeastTailKind::Argonian) {
            slotId = &clonedTailArgonianId_;
            sourceReady = tailArgonianSourceReady_;
            vanillaLocalId = kNakedTailArgonianFormId;
            edid = "MORWHA_ARMA_TailArgonian";
        } else {
            return nullptr;
        }
        if (!sourceReady) {
            return nullptr;
        }
        if (auto* live = LookupLiveDynamicForm<RE::TESObjectARMA>(*slotId)) {
            return live;
        }
        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        if (!dataHandler) {
            return nullptr;
        }
        auto* vanillaTail =
            dataHandler->LookupForm<RE::TESObjectARMA>(vanillaLocalId, "Skyrim.esm");
        auto* cloned = CloneRuntimeArmaForHumanoids(vanillaTail, edid);
        *slotId = cloned ? cloned->GetFormID() : 0u;
        return cloned;
    }

    RE::BGSTextureSet* ChimeraAccessoryCatalog::EnsureSharpMouthTxstLocked() const {
        if (!sharpMouthAssetsReady_) {
            return nullptr;
        }
        if (auto* live = LookupLiveDynamicForm<RE::BGSTextureSet>(sharpMouthTxstId_)) {
            return live;
        }
        auto* txst = BuildMouthTextureSetIfPresent("Sharp", "MORWHA_Txst_MouthSharp");
        sharpMouthTxstId_ = txst ? txst->GetFormID() : 0u;
        return txst;
    }

    void ChimeraAccessoryCatalog::ClearRuntimeFormsOnRevert() noexcept {
        std::unique_lock lock(runtimeCacheMutex_);
        humanoidValidRacesListId_ = 0u;
        clonedTailKhajiitId_ = 0u;
        clonedTailArgonianId_ = 0u;
        sharpMouthTxstId_ = 0u;
        runtimeMouthCache_.clear();
        runtimeCatalogMouthCache_.clear();
        runtimeMouthSet_.clear();
        runtimePromotedHornCache_.clear();
        runtimePromotedHornSet_.clear();
        runtimeClonedEarSet_.clear();
        runtimeRaceCompatHeadPartCache_.clear();
        runtimeAccessoryHeadPartCloneSet_.clear();
        runtimeChildEyeCache_.clear();
        runtimeChildEyeSet_.clear();
        runtimeSkinCache_.clear();
        runtimeChimeraSkinSet_.clear();
    }

    bool ChimeraAccessoryCatalog::MatchesEntryFilter(
        const RE::BGSHeadPart* part,
        std::uint8_t sexMask,
        const RE::TESRace* race,
        Foundation::Sex sex) noexcept {
        if (!part || !race) {
            return false;
        }
        if ((sexMask & DomainSexBit(sex)) == 0u) {
            return false;
        }
        if (part->flags.any(RE::BGSHeadPart::Flag::kMale, RE::BGSHeadPart::Flag::kFemale)) {
            const bool wantFemale = (sex == Foundation::Sex::Female);
            if (wantFemale ? !part->flags.all(RE::BGSHeadPart::Flag::kFemale)
                           : !part->flags.all(RE::BGSHeadPart::Flag::kMale)) {
                return false;
            }
        }
        if (part->validRaces) {
            if (!part->validRaces->HasForm(race) &&
                !(race->morphRace && part->validRaces->HasForm(race->morphRace))) {
                const auto grp = ResolveRaceGroup(race);
                const bool canCloneOntoTarget =
                    (grp == Core::RaceGroup::Khajiit && part->validRaces->forms.size() >= 4u) ||
                    (IsEffectiveChildRace(race) &&
                     (grp == Core::RaceGroup::Humanoid || grp == Core::RaceGroup::Khajiit) &&
                     !part->validRaces->forms.empty());
                if (!canCloneOntoTarget) {
                    return false;
                }
            }
        }
        return true;
    }

    RE::BGSTextureSet* ChimeraAccessoryCatalog::BuildMouthTextureSetIfPresent(
        std::string_view folderName,
        std::string_view editorId) {
        const std::string relDir = std::format("Actors\\Character\\Mouth\\{}\\", folderName);
        const std::string diffuseRel = relDir + "mouthhuman.dds";
        if (!VfsAssetExists(BuildTextureVfsPath(diffuseRel))) {
            return nullptr;
        }

        auto* txst = RE::IFormFactory::Create<RE::BGSTextureSet>();
        if (!txst) {
            return nullptr;
        }

        txst->flags = RE::BGSTextureSet::Flag::kNone;
        txst->textures[RE::BSTextureSet::Texture::kDiffuse].textureName = diffuseRel.c_str();

        const std::string normRel = relDir + "mouthhuman_n.dds";
        if (VfsAssetExists(BuildTextureVfsPath(normRel))) {
            txst->textures[RE::BSTextureSet::Texture::kNormal].textureName = normRel.c_str();
        }
        const std::string skRel = relDir + "mouthhuman_sk.dds";
        if (VfsAssetExists(BuildTextureVfsPath(skRel))) {
            txst->textures[RE::BSTextureSet::Texture::kSubsurfaceTint].textureName = skRel.c_str();
        }
        const std::string specRel = relDir + "mouthhuman_s.dds";
        if (VfsAssetExists(BuildTextureVfsPath(specRel))) {
            txst->textures[RE::BSTextureSet::Texture::kSpecular].textureName = specRel.c_str();
        }

        const std::string edidOwned(editorId);
        txst->SetFormEditorID(edidOwned.c_str());
        txst->InitItem();
        return txst;
    }

    void ChimeraAccessoryCatalog::InitializeAtDataLoaded() {
        humanoidRaces_.clear();
        beastPlayableRaces_.clear();
        canonicalHumanMouthSignatures_.clear();
        canonicalChildMouthModels_.clear();
        tailKhajiitSourceReady_ = false;
        tailArgonianSourceReady_ = false;
        sharpMouthAssetsReady_ = false;

        khajiitEarParts_.clear();
        argonianHornParts_.clear();
        chimeraMouthParts_.clear();
        argonianSkinHornAddons_.clear();
        approvedHeadParts_.clear();
        approvedSkinAddons_.clear();
        {
            std::unique_lock cacheLock(runtimeCacheMutex_);
            humanoidValidRacesListId_ = 0u;
            clonedTailKhajiitId_ = 0u;
            clonedTailArgonianId_ = 0u;
            sharpMouthTxstId_ = 0u;
            runtimeSkinSerial_ = 0u;
            runtimeMouthCache_.clear();
            runtimeCatalogMouthCache_.clear();
            runtimeMouthSet_.clear();
            runtimePromotedHornCache_.clear();
            runtimePromotedHornSet_.clear();
            runtimeClonedEarSet_.clear();
            runtimeRaceCompatHeadPartCache_.clear();
            runtimeAccessoryHeadPartCloneSet_.clear();
            runtimeChildEyeCache_.clear();
            runtimeChildEyeSet_.clear();
            runtimeSkinCache_.clear();
            runtimeChimeraSkinSet_.clear();
        }
        {
            std::lock_guard lock(accessorySyncMutex_);
            npcChimeraStates_.clear();
        }

        skee64Loaded_ = (::GetModuleHandleW(L"skee64.dll") != nullptr);

        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        if (!dataHandler) {
            initialized_ = true;
            return;
        }

        for (auto* race : dataHandler->GetFormArray<RE::TESRace>()) {
            if (!race || IsEffectiveChildRace(race)) {
                continue;
            }
            const auto grp = ResolveRaceGroup(race);
            if (grp == Core::RaceGroup::Humanoid) {
                humanoidRaces_.push_back(race);
            } else if (grp == Core::RaceGroup::Khajiit || grp == Core::RaceGroup::Argonian) {
                beastPlayableRaces_.push_back(race);
            }
        }

        tailKhajiitSourceReady_ =
            (dataHandler->LookupForm<RE::TESObjectARMA>(kNakedTailKhajiitFormId, "Skyrim.esm") !=
             nullptr);
        tailArgonianSourceReady_ =
            (dataHandler->LookupForm<RE::TESObjectARMA>(kNakedTailArgonianFormId, "Skyrim.esm") !=
             nullptr);
        sharpMouthAssetsReady_ =
            VfsAssetExists(BuildTextureVfsPath("Actors\\Character\\Mouth\\Sharp\\mouthhuman.dds"));

        bool clonedKhajiitOk = false;
        bool clonedArgonianOk = false;
        bool sharpMouthOk = false;
        {
            std::unique_lock cacheLock(runtimeCacheMutex_);
            (void)EnsureHumanoidValidRacesListLocked();
            clonedKhajiitOk = (EnsureClonedTailArmaLocked(State::BeastTailKind::Khajiit) != nullptr);
            clonedArgonianOk = (EnsureClonedTailArmaLocked(State::BeastTailKind::Argonian) != nullptr);
            sharpMouthOk = (EnsureSharpMouthTxstLocked() != nullptr);
        }

        if (auto* nordChildRace =
                dataHandler->LookupForm<RE::TESRace>(kNordRaceChildFormId, "Skyrim.esm")) {
            auto recordChildMouthModel = [&](const RE::BGSHeadPart* hp) {
                if (!hp || hp->type.get() != RE::BGSHeadPart::HeadPartType::kMisc ||
                    !hp->extraParts.empty()) {
                    return;
                }
                std::string modelKey = NormalizeLowerVfsMeshKey(hp->model.c_str());
                if (!modelKey.empty() &&
                    std::ranges::find(canonicalChildMouthModels_, modelKey) ==
                        canonicalChildMouthModels_.end()) {
                    canonicalChildMouthModels_.push_back(std::move(modelKey));
                }
            };
            const auto& indexer = HeadPartPoolIndexer::GetSingleton();
            for (const auto sex : { Foundation::Sex::Male, Foundation::Sex::Female }) {
                const auto reSex =
                    (sex == Foundation::Sex::Female) ? RE::SEXES::kFemale : RE::SEXES::kMale;
                recordChildMouthModel(
                    nordChildRace->GetHeadPartByType(RE::BGSHeadPart::HeadPartType::kMisc, reSex));
                if (indexer.IsBuilt()) {
                    if (const auto* vPool = indexer.GetPool(
                            nordChildRace, sex, Foundation::TopologyPool::Vanilla)) {
                        recordChildMouthModel(vPool->primaryMouth);
                    }
                    if (const auto* hPool = indexer.GetPool(
                            nordChildRace, sex, Foundation::TopologyPool::HighPolyHead)) {
                        recordChildMouthModel(hPool->primaryMouth);
                    }
                }
            }
        }

        if (auto* nordRace = dataHandler->LookupForm<RE::TESRace>(kNordRaceFormId, "Skyrim.esm")) {
            auto recordMouthSig = [&](const RE::BGSHeadPart* hp) {
                if (!hp || hp->type.get() != RE::BGSHeadPart::HeadPartType::kMisc ||
                    !hp->extraParts.empty()) {
                    return;
                }
                CanonicalMouthSignature sig{
                    .modelVfs = NormalizeLowerVfsMeshKey(hp->model.c_str()),
                    .chargenTriVfs = NormalizeLowerVfsMeshKey(
                        hp->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str())
                };
                if (!sig.modelVfs.empty() && !sig.chargenTriVfs.empty() &&
                    std::ranges::find(canonicalHumanMouthSignatures_, sig) ==
                        canonicalHumanMouthSignatures_.end()) {
                    canonicalHumanMouthSignatures_.push_back(std::move(sig));
                }
            };
            const auto& indexer = HeadPartPoolIndexer::GetSingleton();
            for (const auto sex : { Foundation::Sex::Male, Foundation::Sex::Female }) {
                const auto reSex =
                    (sex == Foundation::Sex::Female) ? RE::SEXES::kFemale : RE::SEXES::kMale;
                recordMouthSig(
                    nordRace->GetHeadPartByType(RE::BGSHeadPart::HeadPartType::kMisc, reSex));
                if (indexer.IsBuilt()) {
                    if (const auto* vPool = indexer.GetPool(
                            nordRace, sex, Foundation::TopologyPool::Vanilla)) {
                        recordMouthSig(vPool->primaryMouth);
                    }
                    if (const auto* hPool = indexer.GetPool(
                            nordRace, sex, Foundation::TopologyPool::HighPolyHead)) {
                        recordMouthSig(hPool->primaryMouth);
                    }
                }
            }
        }

        std::size_t filesScanned = 0u;
        std::size_t filesFailed = 0u;
        const auto manifests = State::LoadChimeraAccessoryManifestsFromDirectory(
            State::kDefaultChimeraAccessoriesDir, &filesScanned, &filesFailed);

        std::size_t skippedMissingPlugin = 0u;
        std::size_t skippedNoSkee = 0u;
        std::size_t skippedMissingMesh = 0u;

        for (const auto& manifest : manifests) {
            if (!dataHandler->LookupLoadedModByName(manifest.plugin) &&
                !dataHandler->LookupLoadedLightModByName(manifest.plugin)) {
                ++skippedMissingPlugin;
                continue;
            }
            if (manifest.requiresSkee64 && !skee64Loaded_) {
                ++skippedNoSkee;
                continue;
            }

            for (const auto& entry : manifest.entries) {
                const State::PluginFormRef ref{ manifest.plugin, entry.localId };
                auto* form = ResolvePluginForm(ref);
                if (!form) {
                    continue;
                }
                const std::uint8_t lMask = LineageToBitMask(entry.lineage);
                const std::uint8_t sMask = SexFilterToMask(entry.sex);

                if (entry.slotKind == State::ChimeraAccessorySlotKind::HeadPart) {
                    auto* hp = form->As<RE::BGSHeadPart>();
                    if (!hp || hp->IsExtraPart() ||
                        (hp->GetFormFlags() & RE::BGSHeadPart::RecordFlags::kNonPlayable) != 0) {
                        continue;
                    }
                    std::string resolvedModelRelPath;
                    bool needsModelOverride = false;
                    if (!VerifyAndResolveHeadPartMeshes(hp, resolvedModelRelPath, needsModelOverride)) {
                        ++skippedMissingMesh;
                        continue;
                    }
                    const bool isMouth =
                        (hp->type.get() == RE::BGSHeadPart::HeadPartType::kMisc);
                    approvedHeadParts_[hp] = HeadPartEntry{
                        .part = hp,
                        .lineageMask = lMask,
                        .sexMask = sMask,
                        .isMouth = isMouth,
                        .resolvedModelRelPath = std::move(resolvedModelRelPath),
                        .needsModelOverride = needsModelOverride
                    };
                    if (isMouth) {
                        chimeraMouthParts_.push_back(hp);
                    } else {
                        if ((lMask & 0x1u) != 0u) {
                            khajiitEarParts_.push_back(hp);
                        }
                        if ((lMask & 0x2u) != 0u) {
                            argonianHornParts_.push_back(hp);
                        }
                    }
                } else if (entry.slotKind == State::ChimeraAccessorySlotKind::SkinArmorAddon) {
                    auto* arma = form->As<RE::TESObjectARMA>();
                    if (!arma || !VerifyArmaMeshesExist(arma, entry.sex)) {
                        ++skippedMissingMesh;
                        continue;
                    }
                    approvedSkinAddons_[arma] = SkinAddonEntry{
                        .arma = arma,
                        .lineageMask = lMask,
                        .sexMask = sMask
                    };
                    if ((lMask & 0x2u) != 0u) {
                        argonianSkinHornAddons_.push_back(arma);
                    }
                }
            }
        }

        initialized_ = true;
        MORWHA_LOG_INFO(
            "ChimeraAccessoryCatalog: Initialized (skee64={}, clonedTails=({}/{}), bnpSharp={}, manifests={}, failed={}, skippedPlugin={}, skippedNoSkee={}, skippedMesh={}, catEars={}, hornHeadParts={}, skinHorns={}, mouths={})",
            skee64Loaded_,
            clonedKhajiitOk,
            clonedArgonianOk,
            sharpMouthOk,
            manifests.size(),
            filesFailed,
            skippedMissingPlugin,
            skippedNoSkee,
            skippedMissingMesh,
            khajiitEarParts_.size(),
            argonianHornParts_.size(),
            argonianSkinHornAddons_.size(),
            chimeraMouthParts_.size());
    }

    Core::TierAvailability ChimeraAccessoryCatalog::GetTierAvailability() const noexcept {
        return GetTierAvailability(
            State::MakeDefaultKhajiitTier2Config(),
            State::MakeDefaultArgonianTier2Config());
    }

    Core::TierAvailability ChimeraAccessoryCatalog::GetTierAvailability(
        const State::ChimeraLineageFeatureConfig& khajiitCfg,
        const State::ChimeraLineageFeatureConfig& argonianCfg) const noexcept {
        Core::TierAvailability avail{};
        const bool khajiitAnyUsableFeature =
            khajiitCfg.enableEyes ||
            (khajiitCfg.enableHeadFeature && !khajiitEarParts_.empty()) ||
            khajiitCfg.enableTeeth ||
            (khajiitCfg.enableTails && tailKhajiitSourceReady_);
        const bool argonianAnyUsableFeature =
            argonianCfg.enableEyes ||
            (argonianCfg.enableHeadFeature && (!argonianHornParts_.empty() || !argonianSkinHornAddons_.empty())) ||
            argonianCfg.enableTeeth ||
            (argonianCfg.enableTails && tailArgonianSourceReady_);

        avail.tier2KhajiitAccessoriesReady =
            khajiitCfg.HasAnyEnabledFeature() &&
            khajiitAnyUsableFeature &&
            (!khajiitCfg.enableTails || tailKhajiitSourceReady_) &&
            (!khajiitCfg.enableHeadFeature || !khajiitEarParts_.empty());
        avail.tier2ArgonianAccessoriesReady =
            argonianCfg.HasAnyEnabledFeature() &&
            argonianAnyUsableFeature &&
            (!argonianCfg.enableTails || tailArgonianSourceReady_) &&
            (!argonianCfg.enableHeadFeature ||
             (!argonianHornParts_.empty() || !argonianSkinHornAddons_.empty()));
        avail.tier2HumanoidAccessoriesReady =
            avail.tier2KhajiitAccessoriesReady && avail.tier2ArgonianAccessoriesReady;
        return avail;
    }

    bool ChimeraAccessoryCatalog::HasBeastMouthTextureSet(
        State::BeastTeethKind teethKind) const noexcept {
        if (teethKind == State::BeastTeethKind::Sharp ||
            teethKind == State::BeastTeethKind::Fangs) {
            return sharpMouthAssetsReady_;
        }
        return false;
    }

    bool ChimeraAccessoryCatalog::IsHumanMouthPartCompatible(
        const RE::BGSHeadPart* mouthPart) const {
        if (!mouthPart ||
            mouthPart->type.get() != RE::BGSHeadPart::HeadPartType::kMisc ||
            !mouthPart->extraParts.empty()) {
            return false;
        }
        const CanonicalMouthSignature sig{
            .modelVfs = NormalizeLowerVfsMeshKey(mouthPart->model.c_str()),
            .chargenTriVfs = NormalizeLowerVfsMeshKey(
                mouthPart->morphs[RE::BGSHeadPart::MorphIndices::kChargenMorph].model.c_str())
        };
        if (sig.modelVfs.empty()) {
            return false;
        }
        if (!sig.chargenTriVfs.empty() &&
            std::ranges::find(canonicalHumanMouthSignatures_, sig) !=
                canonicalHumanMouthSignatures_.end()) {
            return true;
        }
        return std::ranges::find(canonicalChildMouthModels_, sig.modelVfs) !=
               canonicalChildMouthModels_.end();
    }

    bool ChimeraAccessoryCatalog::RaceUsesCanonicalHumanMouth(
        const RE::TESRace* race,
        Foundation::Sex sex) const {
        if (!race ||
            (canonicalHumanMouthSignatures_.empty() && canonicalChildMouthModels_.empty())) {
            return false;
        }
        const auto& indexer = HeadPartPoolIndexer::GetSingleton();
        if (indexer.IsBuilt()) {
            const auto topo = indexer.SelectPreferredTopology(race, sex);
            if (const auto* pool = indexer.GetPool(race, sex, topo);
                pool && pool->primaryMouth) {
                return IsHumanMouthPartCompatible(pool->primaryMouth);
            }
        }
        const auto reSex =
            (sex == Foundation::Sex::Female) ? RE::SEXES::kFemale : RE::SEXES::kMale;
        if (const auto* nativeMouth = const_cast<RE::TESRace*>(race)->GetHeadPartByType(
                RE::BGSHeadPart::HeadPartType::kMisc, reSex)) {
            return IsHumanMouthPartCompatible(nativeMouth);
        }
        if (race->morphRace) {
            if (const auto* morphMouth = race->morphRace->GetHeadPartByType(
                    RE::BGSHeadPart::HeadPartType::kMisc, reSex)) {
                return IsHumanMouthPartCompatible(morphMouth);
            }
        }
        return false;
    }

    RE::BGSHeadPart* ChimeraAccessoryCatalog::PickEarHeadPart(
        Core::ChimeraLineageKind lineage,
        const RE::TESRace* race,
        Foundation::Sex sex,
        Foundation::Seed64 seed) const {
        if (lineage != Core::ChimeraLineageKind::HumanoidKhajiit || !race) {
            return nullptr;
        }
        std::vector<RE::BGSHeadPart*> filtered;
        filtered.reserve(khajiitEarParts_.size());
        for (auto* hp : khajiitEarParts_) {
            const auto it = approvedHeadParts_.find(hp);
            if (it != approvedHeadParts_.end() &&
                MatchesEntryFilter(hp, it->second.sexMask, race, sex)) {
                filtered.push_back(hp);
            }
        }
        return DeterministicPick(filtered, seed, 0xEA750001EA750001ull);
    }

    std::vector<RE::BGSHeadPart*> ChimeraAccessoryCatalog::GetValidHornHeadParts(
        Core::ChimeraLineageKind lineage,
        const RE::TESRace* race,
        Foundation::Sex sex) const {
        std::vector<RE::BGSHeadPart*> filtered;
        if ((lineage != Core::ChimeraLineageKind::HumanoidArgonian &&
             lineage != Core::ChimeraLineageKind::KhajiitArgonian) ||
            !race) {
            return filtered;
        }
        filtered.reserve(argonianHornParts_.size());
        for (auto* hp : argonianHornParts_) {
            const auto it = approvedHeadParts_.find(hp);
            if (it != approvedHeadParts_.end() &&
                MatchesEntryFilter(hp, it->second.sexMask, race, sex)) {
                filtered.push_back(hp);
            }
        }
        return filtered;
    }

    std::vector<RE::TESObjectARMA*> ChimeraAccessoryCatalog::GetValidSkinHornAddons(
        Core::ChimeraLineageKind lineage,
        const RE::TESRace* race,
        Foundation::Sex sex) const {
        std::vector<RE::TESObjectARMA*> filtered;
        const auto raceGrp = race ? ResolveRaceGroup(race) : Core::RaceGroup::Other;
        if ((lineage != Core::ChimeraLineageKind::HumanoidArgonian &&
             lineage != Core::ChimeraLineageKind::KhajiitArgonian) ||
            !race ||
            (raceGrp != Core::RaceGroup::Humanoid && raceGrp != Core::RaceGroup::Khajiit)) {
            return filtered;
        }
        const std::uint8_t sBit = DomainSexBit(sex);
        filtered.reserve(argonianSkinHornAddons_.size());
        for (auto* arma : argonianSkinHornAddons_) {
            const auto it = approvedSkinAddons_.find(arma);
            if (it != approvedSkinAddons_.end() && (it->second.sexMask & sBit) != 0u) {
                filtered.push_back(arma);
            }
        }
        return filtered;
    }

    RE::BGSHeadPart* ChimeraAccessoryCatalog::PickCatalogedMouthHeadPart(
        Core::ChimeraLineageKind lineage,
        const RE::TESRace* race,
        Foundation::Sex sex,
        Foundation::Seed64 seed) const {
        const std::uint8_t lBit = DomainLineageBit(lineage);
        if (lBit == 0u || !race || IsEffectiveChildRace(race) || !RaceUsesCanonicalHumanMouth(race, sex)) {
            return nullptr;
        }
        std::vector<RE::BGSHeadPart*> filtered;
        filtered.reserve(chimeraMouthParts_.size());
        for (auto* hp : chimeraMouthParts_) {
            const auto it = approvedHeadParts_.find(hp);
            if (it != approvedHeadParts_.end() &&
                (it->second.lineageMask & lBit) != 0u &&
                MatchesEntryFilter(hp, it->second.sexMask, race, sex)) {
                filtered.push_back(hp);
            }
        }
        return DeterministicPick(filtered, seed, 0x7EE740017EE74001ull);
    }

    bool ChimeraAccessoryCatalog::IsApprovedAccessoryHeadPart(
        const RE::BGSHeadPart* part,
        const RE::TESRace* race,
        Foundation::Sex sex) const noexcept {
        if (!part || !race) {
            return false;
        }
        const auto it = approvedHeadParts_.find(part);
        if (it == approvedHeadParts_.end()) {
            return false;
        }
        if (it->second.isMouth && !RaceUsesCanonicalHumanMouth(race, sex)) {
            return false;
        }
        return MatchesEntryFilter(part, it->second.sexMask, race, sex);
    }

    bool ChimeraAccessoryCatalog::IsCatalogedAccessoryMouth(
        const RE::BGSHeadPart* part) const noexcept {
        if (!part) {
            return false;
        }
        const auto it = approvedHeadParts_.find(part);
        return (it != approvedHeadParts_.end()) && it->second.isMouth;
    }

    bool ChimeraAccessoryCatalog::IsRuntimeBeastMouthPart(
        const RE::BGSHeadPart* part) const noexcept {
        if (!part) {
            return false;
        }
        std::shared_lock lock(runtimeCacheMutex_);
        return IsRuntimeMemberLocked(runtimeMouthSet_, part);
    }

    bool ChimeraAccessoryCatalog::IsRuntimePromotedHornPart(
        const RE::BGSHeadPart* part) const noexcept {
        if (!part) {
            return false;
        }
        std::shared_lock lock(runtimeCacheMutex_);
        return IsRuntimeMemberLocked(runtimePromotedHornSet_, part);
    }

    bool ChimeraAccessoryCatalog::IsCatalogedHornHeadPart(
        const RE::BGSHeadPart* part) const noexcept {
        if (!part || argonianHornParts_.empty()) {
            return false;
        }
        return std::ranges::find(argonianHornParts_, part) != argonianHornParts_.end();
    }

    bool ChimeraAccessoryCatalog::IsCatalogedEarHeadPartLocked(
        const RE::BGSHeadPart* part) const noexcept {
        if (!part) {
            return false;
        }
        return std::ranges::find(khajiitEarParts_, part) != khajiitEarParts_.end() ||
               IsRuntimeMemberLocked(runtimeClonedEarSet_, part);
    }

    bool ChimeraAccessoryCatalog::IsCatalogedEarHeadPart(
        const RE::BGSHeadPart* part) const noexcept {
        if (!part) {
            return false;
        }
        if (std::ranges::find(khajiitEarParts_, part) != khajiitEarParts_.end()) {
            return true;
        }
        std::shared_lock lock(runtimeCacheMutex_);
        return IsRuntimeMemberLocked(runtimeClonedEarSet_, part);
    }

    bool ChimeraAccessoryCatalog::IsRuntimeAccessoryHeadPartClone(
        const RE::BGSHeadPart* part) const noexcept {
        if (!part) {
            return false;
        }
        std::shared_lock lock(runtimeCacheMutex_);
        return IsRuntimeMemberLocked(runtimeAccessoryHeadPartCloneSet_, part);
    }

    bool ChimeraAccessoryCatalog::IsRuntimeChildEyePart(
        const RE::BGSHeadPart* part) const noexcept {
        if (!part) {
            return false;
        }
        std::shared_lock lock(runtimeCacheMutex_);
        return IsRuntimeMemberLocked(runtimeChildEyeSet_, part);
    }

    namespace {

        [[nodiscard]] std::string NormalizeRelativeTexturePath(std::string_view raw) {
            std::string clean(raw);
            for (char& ch : clean) {
                if (ch == '/') {
                    ch = '\\';
                }
            }
            while (!clean.empty() && (clean.front() == '\\' || clean.front() == ' ')) {
                clean.erase(0u, 1u);
            }
            std::string low = clean;
            for (char& ch : low) {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            if (low.starts_with("data\\")) {
                clean.erase(0u, 5u);
                low.erase(0u, 5u);
            }
            if (low.starts_with("textures\\")) {
                clean.erase(0u, 9u);
            }
            return clean;
        }

        [[nodiscard]] bool ResolveDarkLashReplacementMask(
            const RE::BGSHeadPart* eyePart,
            const RE::BGSTextureSet* activeTxst,
            std::string& outDarkEnvMaskRel) {
            outDarkEnvMaskRel.clear();
            if (!eyePart || !activeTxst || !eyePart->model.c_str() || eyePart->model.c_str()[0] == '\0') {
                return false;
            }
            const char* txstMaskRaw =
                const_cast<RE::BGSTextureSet*>(activeTxst)
                    ->GetTexturePath(RE::BSTextureSet::Texture::kEnvironmentMask);
            if (!txstMaskRaw || txstMaskRaw[0] == '\0') {
                return false;
            }
            std::vector<std::uint8_t> nifBytes;
            if (!ReadVfsFileBytes(BuildMeshVfsPath(eyePart->model.c_str()), nifBytes)) {
                return false;
            }
            bool hasLashOverlay = false;
            const std::string nifMaskRaw =
                Core::ExtractEyeNifLashEnvMaskPath(nifBytes, hasLashOverlay);
            if (!hasLashOverlay || nifMaskRaw.empty()) {
                return false;
            }
            const std::string nifMaskRel = NormalizeRelativeTexturePath(nifMaskRaw);
            const std::string txstMaskRel = NormalizeRelativeTexturePath(txstMaskRaw);
            if (nifMaskRel.empty() ||
                HeadPartPoolIndexer::EqualsCaseInsensitive(nifMaskRel, txstMaskRel)) {
                return false;
            }
            std::vector<std::uint8_t> txstMaskBytes;
            if (!ReadVfsFileBytes(BuildTextureVfsPath(txstMaskRel), txstMaskBytes) ||
                !Core::IsEyeEnvMaskTopHalfBright(txstMaskBytes)) {
                return false;
            }
            std::vector<std::uint8_t> nifMaskBytes;
            if (!ReadVfsFileBytes(BuildTextureVfsPath(nifMaskRel), nifMaskBytes) ||
                Core::IsEyeEnvMaskTopHalfBright(nifMaskBytes)) {
                return false;
            }
            outDarkEnvMaskRel = nifMaskRel;
            return true;
        }

        [[nodiscard]] RE::BGSTextureSet* CloneTextureSetWithEnvMask(
            const RE::BGSTextureSet* srcTxst,
            std::string_view darkEnvMaskRel,
            std::string_view editorId) {
            if (!srcTxst || darkEnvMaskRel.empty()) {
                return nullptr;
            }
            auto* dst = RE::IFormFactory::Create<RE::BGSTextureSet>();
            if (!dst) {
                return nullptr;
            }
            dst->flags = srcTxst->flags;
            for (std::uint32_t s = 0u; s < RE::BSTextureSet::Textures::kTotal; ++s) {
                const auto slot = static_cast<RE::BSTextureSet::Texture>(s);
                if (const char* p = const_cast<RE::BGSTextureSet*>(srcTxst)->GetTexturePath(slot);
                    p && p[0] != '\0') {
                    dst->textures[slot].textureName = p;
                }
            }
            const std::string maskOwned(darkEnvMaskRel);
            dst->textures[RE::BSTextureSet::Texture::kEnvironmentMask].textureName = maskOwned.c_str();
            const std::string edidOwned(editorId);
            dst->SetFormEditorID(edidOwned.c_str());
            dst->InitItem();
            return dst;
        }

    }  // namespace

    RE::BGSHeadPart* ChimeraAccessoryCatalog::ResolveSanitizedChildEyePartLocked(
        RE::BGSHeadPart* childEyePart) {
        if (!childEyePart || !childEyePart->textureSet) {
            return childEyePart;
        }
        const std::uint64_t cacheKey =
            (static_cast<std::uint64_t>(childEyePart->GetFormID()) << 32u) |
            static_cast<std::uint64_t>(childEyePart->GetFormID());
        if (const auto it = runtimeChildEyeCache_.find(cacheKey);
            it != runtimeChildEyeCache_.end()) {
            if (auto* live = LookupLiveDynamicForm<RE::BGSHeadPart>(it->second)) {
                return live;
            }
            runtimeChildEyeCache_.erase(it);
        }
        std::string darkMaskRel;
        if (!ResolveDarkLashReplacementMask(childEyePart, childEyePart->textureSet, darkMaskRel)) {
            runtimeChildEyeCache_.insert_or_assign(cacheKey, childEyePart->GetFormID());
            return childEyePart;
        }
        const std::string txEdid =
            std::format("MORWHA_TxChildEyeSafe_{:08X}", childEyePart->GetFormID());
        auto* cleanTxst = CloneTextureSetWithEnvMask(childEyePart->textureSet, darkMaskRel, txEdid);
        if (!cleanTxst) {
            return childEyePart;
        }
        auto* clone = RE::IFormFactory::Create<RE::BGSHeadPart>();
        if (!clone) {
            return childEyePart;
        }
        auto* validList = EnsureHumanoidValidRacesListLocked();
        clone->formFlags = childEyePart->formFlags & ~RE::BGSHeadPart::RecordFlags::kNonPlayable;
        clone->SetFullName(childEyePart->GetFullName());
        CopyModelTextureSwap(*clone, *childEyePart);
        clone->flags = childEyePart->flags |
                       RE::BGSHeadPart::Flag::kMale |
                       RE::BGSHeadPart::Flag::kFemale;
        clone->type = childEyePart->type;
        clone->textureSet = cleanTxst;
        clone->color = childEyePart->color;
        clone->validRaces = validList ? validList : childEyePart->validRaces;
        for (std::size_t i = 0u; i < RE::BGSHeadPart::MorphIndices::kTotal; ++i) {
            clone->morphs[i] = childEyePart->morphs[i];
        }
        for (auto* extra : childEyePart->extraParts) {
            if (extra) {
                clone->extraParts.push_back(extra);
            }
        }
        const std::string edid =
            std::format("MORWHA_ChildEyeSafe_{:08X}", childEyePart->GetFormID());
        clone->SetFormEditorID(edid.c_str());
        clone->InitItem();

        MORWHA_LOG_INFO(
            "ChimeraAccessoryCatalog: Sanitized bright-lash eye envMask on child eye {:08X} ('{}') -> '{}'",
            childEyePart->GetFormID(),
            childEyePart->GetFormEditorID() ? childEyePart->GetFormEditorID() : "",
            darkMaskRel);

        runtimeChildEyeCache_.insert_or_assign(cacheKey, clone->GetFormID());
        runtimeChildEyeSet_[static_cast<const void*>(clone)] = clone->GetFormID();
        return clone;
    }

    RE::BGSHeadPart* ChimeraAccessoryCatalog::ResolveSanitizedChildEyePart(
        RE::BGSHeadPart* childEyePart) {
        if (!childEyePart || !childEyePart->textureSet) {
            return childEyePart;
        }
        std::unique_lock lock(runtimeCacheMutex_);
        return ResolveSanitizedChildEyePartLocked(childEyePart);
    }

    RE::BGSHeadPart* ChimeraAccessoryCatalog::GetOrCreateChildEyeClone(
        RE::BGSHeadPart* canonicalChildEye,
        const RE::BGSHeadPart* donorEyeSource) {
        if (!canonicalChildEye || !donorEyeSource || canonicalChildEye == donorEyeSource) {
            return ResolveSanitizedChildEyePart(canonicalChildEye);
        }
        if (!HeadPartPoolIndexer::HaveCompatibleEyeUvLayout(canonicalChildEye, donorEyeSource)) {
            return ResolveSanitizedChildEyePart(canonicalChildEye);
        }

        std::unique_lock lock(runtimeCacheMutex_);
        const std::uint64_t cacheKey =
            (static_cast<std::uint64_t>(canonicalChildEye->GetFormID()) << 32u) |
            static_cast<std::uint64_t>(donorEyeSource->GetFormID());
        if (const auto it = runtimeChildEyeCache_.find(cacheKey);
            it != runtimeChildEyeCache_.end()) {
            if (auto* live = LookupLiveDynamicForm<RE::BGSHeadPart>(it->second)) {
                return live;
            }
            runtimeChildEyeCache_.erase(it);
        }

        RE::BGSTextureSet* eyeTxst = donorEyeSource->textureSet;
        if (!eyeTxst) {
            std::string diffuseRel;
            if (donorEyeSource->model.c_str() && donorEyeSource->model.c_str()[0] != '\0') {
                std::vector<std::uint8_t> nifBytes;
                if (ReadVfsFileBytes(BuildMeshVfsPath(donorEyeSource->model.c_str()), nifBytes)) {
                    Core::ExtractedHeadScene eyeScene{};
                    if (Core::ParseHeadSceneNif(nifBytes, eyeScene) &&
                        !eyeScene.eyeDiffuseTexturePath.empty()) {
                        diffuseRel = eyeScene.eyeDiffuseTexturePath;
                    }
                }
            }
            if (diffuseRel.empty()) {
                return ResolveSanitizedChildEyePartLocked(canonicalChildEye);
            }
            eyeTxst = RE::IFormFactory::Create<RE::BGSTextureSet>();
            if (!eyeTxst) {
                return ResolveSanitizedChildEyePartLocked(canonicalChildEye);
            }
            eyeTxst->flags = RE::BGSTextureSet::Flag::kNone;
            if (canonicalChildEye->textureSet) {
                for (std::uint32_t s = 0u; s < RE::BSTextureSet::Textures::kTotal; ++s) {
                    const auto slot = static_cast<RE::BSTextureSet::Texture>(s);
                    if (const char* p = canonicalChildEye->textureSet->GetTexturePath(slot);
                        p && p[0] != '\0') {
                        eyeTxst->textures[slot].textureName = p;
                    }
                }
            }
            const std::string cleanDiff = NormalizeRelativeTexturePath(diffuseRel);
            eyeTxst->textures[RE::BSTextureSet::Texture::kDiffuse].textureName = cleanDiff.c_str();
            const std::string txEdid =
                std::format("MORWHA_TxChildEye_{:08X}", donorEyeSource->GetFormID());
            eyeTxst->SetFormEditorID(txEdid.c_str());
            eyeTxst->InitItem();
        }

        if (std::string darkMaskRel;
            ResolveDarkLashReplacementMask(canonicalChildEye, eyeTxst, darkMaskRel)) {
            const std::string txEdid = std::format(
                "MORWHA_TxChildEyeSafe_{:08X}_{:08X}",
                canonicalChildEye->GetFormID(),
                donorEyeSource->GetFormID());
            if (auto* cleanTxst = CloneTextureSetWithEnvMask(eyeTxst, darkMaskRel, txEdid)) {
                eyeTxst = cleanTxst;
            }
        }

        auto* clone = RE::IFormFactory::Create<RE::BGSHeadPart>();
        if (!clone) {
            return canonicalChildEye;
        }
        auto* validList = EnsureHumanoidValidRacesListLocked();
        clone->formFlags = canonicalChildEye->formFlags & ~RE::BGSHeadPart::RecordFlags::kNonPlayable;
        clone->SetFullName(donorEyeSource->GetFullName());
        CopyModelTextureSwap(*clone, *canonicalChildEye);
        clone->flags = canonicalChildEye->flags |
                       RE::BGSHeadPart::Flag::kMale |
                       RE::BGSHeadPart::Flag::kFemale;
        clone->type = canonicalChildEye->type;
        clone->textureSet = eyeTxst;
        clone->color = canonicalChildEye->color;
        clone->validRaces = validList ? validList : canonicalChildEye->validRaces;
        for (std::size_t i = 0u; i < RE::BGSHeadPart::MorphIndices::kTotal; ++i) {
            clone->morphs[i] = canonicalChildEye->morphs[i];
        }
        for (auto* extra : canonicalChildEye->extraParts) {
            if (extra) {
                clone->extraParts.push_back(extra);
            }
        }

        const std::string edid = std::format(
            "MORWHA_ChildEye_{:08X}_{:08X}",
            canonicalChildEye->GetFormID(),
            donorEyeSource->GetFormID());
        clone->SetFormEditorID(edid.c_str());
        clone->InitItem();

        runtimeChildEyeCache_.insert_or_assign(cacheKey, clone->GetFormID());
        runtimeChildEyeSet_[static_cast<const void*>(clone)] = clone->GetFormID();
        return clone;
    }

    RE::BGSHeadPart* ChimeraAccessoryCatalog::ResolveRaceCompatibleAccessoryHeadPart(
        RE::BGSHeadPart* part,
        const RE::TESRace* resolvedRace) {
        if (!part || !resolvedRace) {
            return part;
        }

        const bool isChild = IsEffectiveChildRace(resolvedRace);
        const auto partType = part->type.get();
        const bool isEarOrHornAccessory =
            partType != RE::BGSHeadPart::HeadPartType::kFace &&
            partType != RE::BGSHeadPart::HeadPartType::kEyes &&
            partType != RE::BGSHeadPart::HeadPartType::kMisc;
        bool hasAnyTriMorphs = false;
        if (isChild && isEarOrHornAccessory) {
            for (const auto& m : part->morphs) {
                if (m.model.c_str() && m.model.c_str()[0] != '\0') {
                    hasAnyTriMorphs = true;
                    break;
                }
            }
        }

        const bool alreadyValidForRace =
            (part->validRaces == nullptr) || part->validRaces->HasForm(resolvedRace);
        if (alreadyValidForRace && !hasAnyTriMorphs) {
            return part;
        }

        std::unique_lock lock(runtimeCacheMutex_);
        auto* validList = EnsureHumanoidValidRacesListLocked();
        if (!validList) {
            return part;
        }

        const RE::FormID srcId = part->GetFormID();
        const std::uint64_t cacheKey =
            (static_cast<std::uint64_t>(srcId) << 1u) | (isChild ? 1ull : 0ull);
        if (const auto it = runtimeRaceCompatHeadPartCache_.find(cacheKey);
            it != runtimeRaceCompatHeadPartCache_.end()) {
            if (auto* live = LookupLiveDynamicForm<RE::BGSHeadPart>(it->second)) {
                return live;
            }
            runtimeRaceCompatHeadPartCache_.erase(it);
        }

        auto* clone = RE::IFormFactory::Create<RE::BGSHeadPart>();
        if (!clone) {
            return part;
        }

        clone->formFlags = part->formFlags & ~RE::BGSHeadPart::RecordFlags::kNonPlayable;
        clone->SetFullName(part->GetFullName());
        CopyModelTextureSwap(*clone, *part);
        clone->flags = part->flags;
        clone->type = part->type;
        clone->textureSet = part->textureSet;
        clone->color = part->color;
        clone->validRaces = validList;
        if (!isChild || !isEarOrHornAccessory) {
            for (std::size_t i = 0; i < RE::BGSHeadPart::MorphIndices::kTotal; ++i) {
                clone->morphs[i] = part->morphs[i];
            }
        }
        for (auto* extra : part->extraParts) {
            if (extra) {
                clone->extraParts.push_back(extra);
            }
        }

        const std::string edid = isChild
            ? std::format("MORWHA_AccChild_{:08X}", srcId)
            : std::format("MORWHA_AccCompat_{:08X}", srcId);
        clone->SetFormEditorID(edid.c_str());
        clone->InitItem();

        if (IsCatalogedHornHeadPart(part)) {
            runtimePromotedHornSet_[static_cast<const void*>(clone)] = clone->GetFormID();
        }
        if (IsCatalogedEarHeadPartLocked(part)) {
            runtimeClonedEarSet_[static_cast<const void*>(clone)] = clone->GetFormID();
        }
        runtimeRaceCompatHeadPartCache_.insert_or_assign(cacheKey, clone->GetFormID());
        runtimeAccessoryHeadPartCloneSet_[static_cast<const void*>(clone)] = clone->GetFormID();
        return clone;
    }

    RE::TESObjectARMA* ChimeraAccessoryCatalog::GetClonedTailArma(
        State::BeastTailKind tailKind) const noexcept {
        if (tailKind != State::BeastTailKind::Khajiit &&
            tailKind != State::BeastTailKind::Argonian) {
            return nullptr;
        }
        {
            std::shared_lock rlock(runtimeCacheMutex_);
            const std::uint32_t cachedId =
                (tailKind == State::BeastTailKind::Khajiit)
                    ? clonedTailKhajiitId_
                    : clonedTailArgonianId_;
            if (auto* live = LookupLiveDynamicForm<RE::TESObjectARMA>(cachedId)) {
                return live;
            }
        }
        std::unique_lock wlock(runtimeCacheMutex_);
        return EnsureClonedTailArmaLocked(tailKind);
    }

    RE::BGSHeadPart* ChimeraAccessoryCatalog::GetOrCreatePromotedHornHeadPartLocked(
        RE::TESObjectARMA* srcArma,
        Foundation::Sex sex) {
        if (!skee64Loaded_ || !srcArma || !approvedSkinAddons_.contains(srcArma)) {
            return nullptr;
        }
        const auto sexIdx = (sex == Foundation::Sex::Female) ? RE::SEXES::kFemale : RE::SEXES::kMale;
        const char* rawModel = srcArma->bipedModels[sexIdx].GetModel();
        if (!rawModel || rawModel[0] == '\0') {
            return nullptr;
        }

        const RE::FormID srcId = srcArma->GetFormID();
        const std::uint64_t cacheKey =
            (static_cast<std::uint64_t>(srcId) << 1u) | static_cast<std::uint64_t>(sexIdx);
        if (const auto it = runtimePromotedHornCache_.find(cacheKey);
            it != runtimePromotedHornCache_.end()) {
            if (auto* live = LookupLiveDynamicForm<RE::BGSHeadPart>(it->second)) {
                return live;
            }
            runtimePromotedHornCache_.erase(it);
        }

        auto* hp = RE::IFormFactory::Create<RE::BGSHeadPart>();
        if (!hp) {
            return nullptr;
        }

        hp->formFlags = 0;
        hp->SetFullName("Horns");
        CopyModelTextureSwap(*hp, srcArma->bipedModels[sexIdx]);
        hp->flags.reset();
        hp->flags.set(
            RE::BGSHeadPart::Flag::kPlayable,
            RE::BGSHeadPart::Flag::kMale,
            RE::BGSHeadPart::Flag::kFemale);
        hp->type = static_cast<RE::BGSHeadPart::HeadPartType>(kRaceMenuHornHeadPartType);
        hp->textureSet = srcArma->skinTextures[sexIdx];
        hp->color = nullptr;
        hp->validRaces = EnsureHumanoidValidRacesListLocked();

        const std::string edid = std::format(
            "MORWHA_HornHP_{:08X}_{}",
            srcId,
            (sexIdx == RE::SEXES::kFemale) ? 'F' : 'M');
        hp->SetFormEditorID(edid.c_str());
        hp->InitItem();

        MORWHA_LOG_INFO(
            "ChimeraAccessoryCatalog: Built promoted horn headPart '{}' id={:08X} arma={:08X} model='{}'",
            edid,
            hp->GetFormID(),
            srcId,
            hp->GetModel() ? hp->GetModel() : "");

        runtimePromotedHornCache_.insert_or_assign(cacheKey, hp->GetFormID());
        runtimePromotedHornSet_[static_cast<const void*>(hp)] = hp->GetFormID();
        return hp;
    }

    std::vector<RE::BGSHeadPart*> ChimeraAccessoryCatalog::ResolvePromotedHornHeadParts(
        RE::TESRace* resolvedRace,
        Foundation::Sex sex,
        std::span<const State::PluginFormRef> addonRefs) {
        std::vector<RE::BGSHeadPart*> out;
        const auto raceGrp = resolvedRace ? ResolveRaceGroup(resolvedRace) : Core::RaceGroup::Other;
        if (!skee64Loaded_ || !resolvedRace || addonRefs.empty() ||
            (raceGrp != Core::RaceGroup::Humanoid && raceGrp != Core::RaceGroup::Khajiit)) {
            return out;
        }

        const std::uint8_t sBit = DomainSexBit(sex);
        std::vector<RE::TESObjectARMA*> validArmas;
        validArmas.reserve(addonRefs.size());
        for (const auto& ref : addonRefs) {
            auto* srcArma = ResolvePluginForm<RE::TESObjectARMA>(ref);
            const auto addonIt =
                srcArma ? approvedSkinAddons_.find(srcArma) : approvedSkinAddons_.end();
            if (addonIt == approvedSkinAddons_.end() ||
                (addonIt->second.sexMask & sBit) == 0u) {
                continue;
            }
            validArmas.push_back(srcArma);
        }
        if (validArmas.empty()) {
            return out;
        }

        std::unique_lock lock(runtimeCacheMutex_);
        out.reserve(validArmas.size());
        for (auto* srcArma : validArmas) {
            if (auto* hp = GetOrCreatePromotedHornHeadPartLocked(srcArma, sex)) {
                if (std::ranges::find(out, hp) == out.end()) {
                    out.push_back(hp);
                }
            }
        }
        return out;
    }

    RE::BGSHeadPart* ChimeraAccessoryCatalog::ResolveHydratedCatalogMouthPart(
        RE::BGSHeadPart* catalogMouth) {
        if (!catalogMouth) {
            return nullptr;
        }
        const auto entryIt = approvedHeadParts_.find(catalogMouth);
        if (entryIt == approvedHeadParts_.end() || !entryIt->second.needsModelOverride) {
            return catalogMouth;
        }

        std::unique_lock lock(runtimeCacheMutex_);
        const RE::FormID srcId = catalogMouth->GetFormID();
        if (const auto cacheIt = runtimeCatalogMouthCache_.find(srcId);
            cacheIt != runtimeCatalogMouthCache_.end()) {
            if (auto* live = LookupLiveDynamicForm<RE::BGSHeadPart>(cacheIt->second)) {
                return live;
            }
            runtimeCatalogMouthCache_.erase(cacheIt);
        }

        auto* clone = RE::IFormFactory::Create<RE::BGSHeadPart>();
        if (!clone) {
            return catalogMouth;
        }

        clone->formFlags = catalogMouth->formFlags & ~RE::BGSHeadPart::RecordFlags::kNonPlayable;
        clone->model = entryIt->second.resolvedModelRelPath.c_str();
        clone->flags = catalogMouth->flags;
        clone->type = catalogMouth->type;
        clone->textureSet = catalogMouth->textureSet;
        clone->color = catalogMouth->color;
        clone->validRaces = catalogMouth->validRaces;
        for (std::size_t i = 0; i < RE::BGSHeadPart::MorphIndices::kTotal; ++i) {
            clone->morphs[i] = catalogMouth->morphs[i];
        }
        for (auto* extra : catalogMouth->extraParts) {
            if (extra) {
                clone->extraParts.push_back(extra);
            }
        }

        const std::string edid = std::format("MORWHA_MouthCat_{:08X}", srcId);
        clone->SetFormEditorID(edid.c_str());
        clone->InitItem();

        runtimeCatalogMouthCache_.insert_or_assign(srcId, clone->GetFormID());
        runtimeMouthSet_[static_cast<const void*>(clone)] = clone->GetFormID();
        return clone;
    }

    RE::BGSHeadPart* ChimeraAccessoryCatalog::ResolveRuntimeBeastMouthPart(
        RE::BGSHeadPart* baseMouth,
        State::BeastTeethKind teethKind) {
        if (!baseMouth || !IsHumanMouthPartCompatible(baseMouth)) {
            return nullptr;
        }
        if (teethKind != State::BeastTeethKind::Sharp &&
            teethKind != State::BeastTeethKind::Fangs) {
            return nullptr;
        }

        std::unique_lock lock(runtimeCacheMutex_);
        RE::BGSTextureSet* txst = EnsureSharpMouthTxstLocked();
        if (!txst) {
            return nullptr;
        }
        constexpr std::string_view tag = "Sharp";

        const std::string key = std::format("{}_{:08X}", tag, baseMouth->GetFormID());
        if (const auto it = runtimeMouthCache_.find(key); it != runtimeMouthCache_.end()) {
            if (auto* live = LookupLiveDynamicForm<RE::BGSHeadPart>(it->second)) {
                return live;
            }
            runtimeMouthCache_.erase(it);
        }

        auto* clone = RE::IFormFactory::Create<RE::BGSHeadPart>();
        if (!clone) {
            return nullptr;
        }

        clone->formFlags = baseMouth->formFlags & ~RE::BGSHeadPart::RecordFlags::kNonPlayable;
        clone->model = baseMouth->model;
        clone->flags = baseMouth->flags;
        clone->type = baseMouth->type;
        clone->textureSet = txst;
        clone->color = baseMouth->color;
        clone->validRaces = baseMouth->validRaces
            ? baseMouth->validRaces
            : EnsureHumanoidValidRacesListLocked();
        for (std::size_t i = 0; i < RE::BGSHeadPart::MorphIndices::kTotal; ++i) {
            clone->morphs[i] = baseMouth->morphs[i];
        }
        for (auto* extra : baseMouth->extraParts) {
            if (extra) {
                clone->extraParts.push_back(extra);
            }
        }

        const std::string edid = std::format("MORWHA_Mouth_{}_{:08X}", tag, baseMouth->GetFormID());
        clone->SetFormEditorID(edid.c_str());
        clone->InitItem();

        runtimeMouthCache_.insert_or_assign(key, clone->GetFormID());
        runtimeMouthSet_[static_cast<const void*>(clone)] = clone->GetFormID();
        return clone;
    }

    RE::TESObjectARMO* ChimeraAccessoryCatalog::GetOrCreateChimeraSkinArmor(
        RE::TESObjectARMO* baseSkin,
        RE::TESRace* resolvedRace,
        State::BeastTailKind tailKind) {
        RE::TESObjectARMO* effectiveBaseSkin =
            baseSkin ? baseSkin : (resolvedRace ? resolvedRace->skin : nullptr);
        if (!resolvedRace || !effectiveBaseSkin || tailKind == State::BeastTailKind::None) {
            return nullptr;
        }

        std::unique_lock lock(runtimeCacheMutex_);
        RE::TESObjectARMA* tailArma = EnsureClonedTailArmaLocked(tailKind);
        if (!tailArma || !IsArmaValidForRaceSafe(tailArma, resolvedRace)) {
            return nullptr;
        }

        const std::string cacheKey =
            std::format("{:08X}+{:08X}", effectiveBaseSkin->GetFormID(), tailArma->GetFormID());
        if (const auto it = runtimeSkinCache_.find(cacheKey); it != runtimeSkinCache_.end()) {
            if (auto* live = LookupLiveDynamicForm<RE::TESObjectARMO>(it->second)) {
                return live;
            }
            runtimeSkinCache_.erase(it);
        }

        auto* customSkin = RE::IFormFactory::Create<RE::TESObjectARMO>();
        if (!customSkin) {
            return nullptr;
        }

        const bool isChildSkin = IsEffectiveChildRace(resolvedRace);
        customSkin->formFlags =
            effectiveBaseSkin->formFlags | RE::TESObjectARMO::RecordFlags::kNonPlayable;
        customSkin->race = effectiveBaseSkin->race ? effectiveBaseSkin->race : resolvedRace;
        customSkin->armorRating = effectiveBaseSkin->armorRating;
        customSkin->bipedModelData = effectiveBaseSkin->bipedModelData;
        customSkin->bipedModelData.armorType = RE::BIPED_MODEL::ArmorType::kClothing;
        if (isChildSkin) {
            customSkin->RemoveSlotFromMask(RE::BGSBipedObjectForm::BipedObjectSlot::kModPelvisSecondary);
        }
        for (auto* a : effectiveBaseSkin->armorAddons) {
            // Strip dormant kTail addons inherited from vanilla SkinNaked / RSV skins
            // so only the chimera's intended cloned tail ARMA owns Slot 40, and never
            // copy Slot 52 genital addons onto child skins.
            if (a && !a->HasPartOf(RE::BGSBipedObjectForm::BipedObjectSlot::kTail) &&
                !(isChildSkin && a->HasPartOf(RE::BGSBipedObjectForm::BipedObjectSlot::kModPelvisSecondary))) {
                customSkin->armorAddons.push_back(a);
                if (IsArmaValidForRaceSafe(a, resolvedRace)) {
                    using Slot = RE::BGSBipedObjectForm::BipedObjectSlot;
                    for (const auto reqSlot : {
                             Slot::kBody,
                             Slot::kHands,
                             Slot::kFeet,
                             Slot::kModPelvisSecondary }) {
                        if (isChildSkin && reqSlot == Slot::kModPelvisSecondary) {
                            continue;
                        }
                        if (a->HasPartOf(reqSlot)) {
                            customSkin->AddSlotToMask(reqSlot);
                        }
                    }
                }
            }
        }
        if (isChildSkin) {
            if (auto* tngIgnoredKw = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("TNG_Ignored");
                tngIgnoredKw && !customSkin->HasKeyword(tngIgnoredKw)) {
                customSkin->AddKeyword(tngIgnoredKw);
            }
            if (auto* tngExcludedKw = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("TNG_Excluded");
                tngExcludedKw && !customSkin->HasKeyword(tngExcludedKw)) {
                customSkin->AddKeyword(tngExcludedKw);
            }
        }
        customSkin->armorAddons.push_back(tailArma);
        customSkin->AddSlotToMask(tailArma->GetSlotMask().get());

        const std::string edid = std::format("MORWHA_Skin_{}", ++runtimeSkinSerial_);
        customSkin->SetFormEditorID(edid.c_str());
        customSkin->InitItem();

        const char* tailModel = tailArma->bipedModels[RE::SEXES::kMale].GetModel();
        MORWHA_LOG_INFO(
            "ChimeraAccessoryCatalog: Built runtime skin '{}' id={:08X} base={:08X} tailArma={:08X} ('{}')",
            edid,
            customSkin->GetFormID(),
            effectiveBaseSkin->GetFormID(),
            tailArma->GetFormID(),
            tailModel ? tailModel : "");

        runtimeSkinCache_.insert_or_assign(cacheKey, customSkin->GetFormID());
        runtimeChimeraSkinSet_[static_cast<const void*>(customSkin)] = customSkin->GetFormID();
        return customSkin;
    }

    void ChimeraAccessoryCatalog::RecordNpcChimeraState(
        RE::FormID baseNpcFormId,
        RE::TESRace* resolvedRace,
        Foundation::Sex sex,
        State::BeastTailKind tailKind,
        std::string_view hybridSkinId) {
        if (baseNpcFormId == 0u) {
            return;
        }
        std::lock_guard lock(accessorySyncMutex_);
        if ((tailKind == State::BeastTailKind::None && hybridSkinId.empty()) || !resolvedRace) {
            npcChimeraStates_.erase(baseNpcFormId);
        } else {
            npcChimeraStates_.insert_or_assign(
                baseNpcFormId,
                NpcChimeraState{
                    .resolvedRace = resolvedRace,
                    .sex = sex,
                    .tailKind = tailKind,
                    .hybridSkinId = std::string(hybridSkinId)
                });
        }
    }

    bool ChimeraAccessoryCatalog::SyncActorChimeraSkin(RE::Actor* actor) {
        if (!actor) {
            return false;
        }
        RE::TESNPC* baseNpc = actor->GetActorBase();
        if (!baseNpc) {
            return false;
        }

        NpcChimeraState state{};
        {
            std::lock_guard lock(accessorySyncMutex_);
            const auto it = npcChimeraStates_.find(baseNpc->GetFormID());
            if (it == npcChimeraStates_.end()) {
                return false;
            }
            state = it->second;
        }

        if (state.resolvedRace == nullptr ||
            (state.tailKind == State::BeastTailKind::None && state.hybridSkinId.empty())) {
            return false;
        }

        if (!state.hybridSkinId.empty()) {
            auto& hybSvc = HybridSkinService::GetSingleton();
            const bool skinOk = hybSvc.EnsureSkinArmorMatchesHybridState(
                baseNpc->skin, state.resolvedRace, state.sex, state.hybridSkinId, state.tailKind);
            const RE::BGSTextureSet* curFaceTx =
                baseNpc->headRelatedData ? baseNpc->headRelatedData->faceDetails : nullptr;
            const bool faceOk = hybSvc.IsRuntimeHybridFaceTextureSet(curFaceTx);
            if (skinOk && faceOk) {
                return false;
            }

            RE::TESObjectARMO* srcSkin =
                baseNpc->skin ? baseNpc->skin : state.resolvedRace->skin;
            RE::BGSHeadPart* curFaceHp =
                baseNpc->GetHeadPartByType(RE::BGSHeadPart::HeadPartType::kFace);
            const auto forms = hybSvc.ResolveHybridNpcForms(
                state.hybridSkinId, srcSkin, state.resolvedRace, state.sex, state.tailKind, curFaceHp);
            bool changed = false;
            if (!skinOk && forms.skinArmor && baseNpc->skin != forms.skinArmor) {
                baseNpc->skin = forms.skinArmor;
                changed = true;
            }
            if (!faceOk && forms.faceTextureSet && curFaceTx != forms.faceTextureSet) {
                baseNpc->SetFaceTexture(forms.faceTextureSet);
                changed = true;
            }
            if (!faceOk && forms.faceHeadPartClone && curFaceHp != forms.faceHeadPartClone) {
                baseNpc->ChangeHeadPart(forms.faceHeadPartClone);
                changed = true;
            }
            if (changed) {
                MORWHA_LOG_INFO(
                    "ChimeraAccessoryCatalog: Re-applied hybrid skin '{}' (skin={:08X}, faceTx={:08X}) on actor {:08X} (base {:08X})",
                    state.hybridSkinId,
                    baseNpc->skin ? baseNpc->skin->GetFormID() : 0u,
                    forms.faceTextureSet ? forms.faceTextureSet->GetFormID() : 0u,
                    actor->GetFormID(),
                    baseNpc->GetFormID());
            }
            return changed;
        }

        RE::TESObjectARMO* curSkin = baseNpc->skin;
        if (IsRuntimeChimeraSkin(curSkin)) {
            return false;
        }

        RE::TESObjectARMO* srcSkin = curSkin ? curSkin : state.resolvedRace->skin;
        auto* wrapped = GetOrCreateChimeraSkinArmor(srcSkin, state.resolvedRace, state.tailKind);
        if (!wrapped || wrapped == curSkin) {
            return false;
        }

        baseNpc->skin = wrapped;
        MORWHA_LOG_INFO(
            "ChimeraAccessoryCatalog: Wrapped external skin {:08X} -> {:08X} for actor {:08X} (base {:08X})",
            curSkin ? curSkin->GetFormID() : 0u,
            wrapped->GetFormID(),
            actor->GetFormID(),
            baseNpc->GetFormID());
        return true;
    }

    bool ChimeraAccessoryCatalog::IsRuntimeChimeraSkin(
        const RE::TESObjectARMO* skin) const noexcept {
        if (!skin) {
            return false;
        }
        std::shared_lock lock(runtimeCacheMutex_);
        return IsRuntimeMemberLocked(runtimeChimeraSkinSet_, skin);
    }

}  // namespace MORWHA::Engine
