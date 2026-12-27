#pragma once

#include "morwha/core/MorwhaCore.h"
#include "morwha/foundation/DomainTypes.h"
#include "morwha/foundation/StrongIds.h"
#include "morwha/state/EyeIrisCache.h"

#include <RE/T/TESRace.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace RE {
    class Actor;
    class BGSHeadPart;
    class TESNPC;
    class TESRace;
}

namespace MORWHA::Engine {

    enum class DonorExtractionTier : std::uint8_t {
        Tier1LiveFaceData = 1,
        Tier2NifProjected = 2,
        Tier3SeededAnchor = 3
    };

    struct DonorGeometryBundle {
        bool has3dGeometry{ false };
        DonorExtractionTier sourceTier{ DonorExtractionTier::Tier3SeededAnchor };
        std::uint32_t sourceVertexCount{ 0 };
        RE::TESRace* unwrappedDonorRace{ nullptr };
        Foundation::Sex donorSex{ Foundation::Sex::Female };
        Core::ExtractedHeadScene faceScene{};
        Core::EyeSample irisSignature{};
        std::optional<Foundation::RgbColor> nifHairShaderColor{};
    };

    struct Target3dMorphSynthesisResult {
        bool succeeded{ false };
        DonorExtractionTier effectiveTier{ DonorExtractionTier::Tier3SeededAnchor };
        Foundation::FaceMorphVector faceMorphs{};
        std::array<float, 4> lipSculptResidual{};
        float projectedRmse{ 0.0f };
        float rSquared{ 0.0f };
        float skullResidualA{ 0.0f };
        float skullResidualB{ 0.0f };
    };

    struct CanonicalRaceGeometry {
        const Core::OpaqueTriAsset* chargenTri{ nullptr };
        const Core::OpaqueRaceRig* rig{ nullptr };
        Core::Float3 restRightEyeCenter{ 2.42f, 7.35f, 2.76f };
    };

    /// Pure-C++ snapshot of an eye BGSHeadPart for background worker warmup (zero RE::TES* pointers).
    struct EyePartWarmDesc {
        std::uint32_t partFormId{ 0u };
        std::string modelVfsPath{};
        std::string diffuseTexPath{};
    };

    /// Pure-C++ snapshot of a (race, sex, topology) TRI/NIF bundle for background worker warmup.
    struct RaceBasisWarmDesc {
        struct EyeTriCandidate {
            std::string chargenPath{};
            std::string racePath{};
            std::string defaultPath{};
            std::string modelPath{};
        };
        struct MouthTriCandidate {
            std::string chargenPath{};
            std::string racePath{};
            std::string defaultPath{};
        };

        std::uint32_t raceFormId{ 0u };
        Foundation::Sex sex{ Foundation::Sex::Female };
        Foundation::TopologyPool topology{ Foundation::TopologyPool::Vanilla };
        std::string primaryEdid{};
        std::string fallbackEdid{};
        std::string facePartEdid{};
        std::string headModelPath{};
        std::string chargenPath{};
        std::string racePath{};
        std::string defaultPath{};
        std::vector<EyeTriCandidate> eyeCandidates{};
        std::vector<MouthTriCandidate> mouthCandidates{};
        std::vector<std::string> restEyeModelPaths{};
        bool buildTargetContext{ false };
        std::vector<Foundation::FaceMorphVector> anchorPool{};
        std::vector<Foundation::FaceMorphVector> childNativeAnchorPool{};

        [[nodiscard]] bool IsValid() const noexcept {
            return raceFormId != 0u && !chargenPath.empty();
        }
    };

    /// Pure-C++ snapshot of a static donor's FaceGeom .nif for background worker warmup.
    struct DonorNifWarmDesc {
        std::uint32_t rootNpcFormId{ 0u };
        std::string faceGeomPath{};
        std::string prefFacePartEdid{};
    };

    class TriProjectorCache {
    public:
        static TriProjectorCache& GetSingleton() noexcept;

        // ---------------------------------------------------------------------
        // Disk cache lifecycle (thread-safe; designed for background worker)
        // ---------------------------------------------------------------------
        std::size_t LoadEyeIrisDiskCache(
            const std::filesystem::path& filePath = std::filesystem::path(State::kDefaultEyeIrisCachePath));

        bool SaveEyeIrisDiskCacheIfDirty(
            const std::filesystem::path& filePath = std::filesystem::path(State::kDefaultEyeIrisCachePath));

        // ---------------------------------------------------------------------
        // Main-thread descriptor snapshots (zero VFS I/O, zero Core compute)
        // ---------------------------------------------------------------------
        [[nodiscard]] static EyePartWarmDesc SnapshotEyePartWarmDesc(
            const RE::BGSHeadPart* eyePart);

        [[nodiscard]] static RaceBasisWarmDesc SnapshotRaceBasisWarmDesc(
            RE::TESRace* race,
            Foundation::Sex sex,
            Foundation::TopologyPool topology,
            bool includeAnchorPool);

        [[nodiscard]] static DonorNifWarmDesc SnapshotDonorNifWarmDesc(
            RE::TESNPC* rootFaceNpc);

        // ---------------------------------------------------------------------
        // Read-only cache probes (microsecond lock, zero VFS/Core work)
        // ---------------------------------------------------------------------
        [[nodiscard]] bool IsEyeHeadPartCached(std::uint32_t partFormId) const;
        [[nodiscard]] bool IsCanonicalTriAssetCached(
            std::uint32_t raceFormId,
            Foundation::Sex sex,
            Foundation::TopologyPool topology) const;
        [[nodiscard]] bool IsTargetContextCached(
            std::uint32_t raceFormId,
            Foundation::Sex sex,
            Foundation::TopologyPool topology) const;
        [[nodiscard]] bool IsDonorBaselineCached(
            std::uint32_t targetRaceFormId,
            Foundation::Sex targetSex,
            Foundation::TopologyPool targetTopology,
            std::uint32_t donorRaceFormId,
            Foundation::Sex donorSex,
            Foundation::TopologyPool donorTopology) const;
        [[nodiscard]] bool IsNpcNifSceneCached(std::uint32_t rootNpcFormId) const;

        // ---------------------------------------------------------------------
        // Pure-descriptor background warmup API (zero RE::TES* access)
        // ---------------------------------------------------------------------
        [[nodiscard]] Core::EyeSample WarmEyePartDesc(const EyePartWarmDesc& desc);
        void WarmCanonicalTriAssetDesc(const RaceBasisWarmDesc& desc);
        void WarmTargetContextDesc(const RaceBasisWarmDesc& desc);
        [[nodiscard]] Core::ExtractedHeadScene WarmDonorNifDesc(const DonorNifWarmDesc& desc);
        void WarmDonorWithTargetDesc(
            const DonorNifWarmDesc* optionalNifDesc,
            const EyePartWarmDesc* optionalEyePartDesc,
            const RaceBasisWarmDesc* optionalTargetDesc,
            const RaceBasisWarmDesc* optionalDonorPrefDesc,
            const RaceBasisWarmDesc* optionalDonorAltDesc,
            std::uint32_t knownHeadVertexCount = 0u);

        // ---------------------------------------------------------------------
        // Main synthesis API (thread-safe; never holds mutex across I/O/compute)
        // ---------------------------------------------------------------------
        [[nodiscard]] DonorGeometryBundle ExtractDonorGeometryAndIris(
            RE::Actor* optionalActor,
            RE::TESNPC* rootFaceNpc,
            RE::TESRace* originalRace,
            Foundation::Sex sex,
            bool isPlayer,
            const Foundation::FaceMorphVector& tier1Morphs,
            bool tier1HasNonZero,
            RE::BGSHeadPart* eyePart);

        [[nodiscard]] Core::EyeSample GetOrDecodeIrisTexture(
            std::string_view rawTexturePath,
            std::array<float, 2> uvCenter = { -1.0f, -1.0f });

        [[nodiscard]] Core::EyeSample GetOrDecodeEyeHeadPartIris(
            const RE::BGSHeadPart* eyePart);

        [[nodiscard]] Target3dMorphSynthesisResult SynthesizeTargetMorphsFromDonors3d(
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
            bool allowCrossRaceMorphs = false,
            bool isJuvenileTarget = false);

        [[nodiscard]] static std::vector<float> SynthesizeSanitizedAnchorVertices(
            const CanonicalRaceGeometry& geom,
            const RE::TESRace* morphAllowRace,
            Foundation::Sex targetSex,
            const RE::TESRace::FaceRelatedData* faceRelated,
            const RE::TESRace* secondRaceForNoseEyes,
            const std::vector<std::int32_t>& allowedNose,
            const std::vector<std::int32_t>& allowedEyes,
            const Foundation::FaceMorphVector& individualAnchor,
            bool isJuvenileTarget = false);

        void EnforceOrbitalClearanceForTarget(
            RE::TESRace* targetRace,
            Foundation::Sex targetSex,
            Foundation::TopologyPool targetTopology,
            Foundation::FaceMorphVector& faceMorphs,
            std::span<const std::int32_t> allowedEyesPresets = {},
            std::span<const std::int32_t> allowedMouthPresets = {},
            bool isJuvenileTarget = false);

        void SampleProceduralDiscretePresetsForTarget(
            RE::TESRace* targetRace,
            Foundation::Sex targetSex,
            Foundation::TopologyPool targetTopology,
            Foundation::FaceMorphVector& faceMorphs,
            std::span<const std::int32_t> allowedNosePresets,
            std::span<const std::int32_t> allowedEyesPresets,
            std::span<const std::int32_t> allowedMouthPresets,
            bool isJuvenileTarget,
            Foundation::Seed64 seed);

        [[nodiscard]] std::vector<float> ComputeSpecCrossRaceEarDeltas(
            RE::TESRace* targetRace,
            RE::TESRace* secondaryRace,
            Foundation::Sex sex,
            Foundation::TopologyPool topology,
            Foundation::Seed64 seed);

        [[nodiscard]] Core::JuvenileHeadRigKind GetJuvenileHeadRigKind(
            RE::TESRace* race,
            Foundation::Sex sex,
            Foundation::TopologyPool topology);

        [[nodiscard]] std::vector<float> ComputeSpecJuvenileMouthNeutralizationDeltas(
            RE::TESRace* targetRace,
            Foundation::Sex sex,
            Foundation::TopologyPool topology);

        [[nodiscard]] std::vector<float> ComputeSpecAdultFemaleContourDeltas(
            RE::TESRace* targetRace,
            Foundation::Sex sex,
            Foundation::TopologyPool topology,
            Foundation::Seed64 seed,
            float donorModeScale = 1.0f);

        [[nodiscard]] std::vector<float> ComputeSpecInheritedLipSculptDeltas(
            RE::TESRace* targetRace,
            Foundation::Sex sex,
            Foundation::TopologyPool topology,
            const std::array<float, 4>& lipSculptResidual);

    private:
        struct CanonicalTriAsset {
            const Core::OpaqueTriAsset* chargenTri{ nullptr };
            const Core::OpaqueTriAsset* eyeChargenTri{ nullptr };
            const Core::OpaqueRaceRig* rig{ nullptr };
            Core::Float3 restRightEyeCenter{ 2.42f, 7.35f, 2.76f };
        };

        struct TargetSynthesisContext {
            CanonicalTriAsset canonical{};
            Core::TargetRigPtr targetRig{};
            bool valid{ false };
        };

        struct EyeNifMetadata {
            std::array<float, 2> corneaUv{ -1.0f, -1.0f };
            std::string fallbackDiffusePath{};
            bool hasEmissive{ false };
            std::optional<Core::Float3> restRightEyeCenter{};
            std::vector<float> vertices{};
            std::vector<float> uvs{};
            std::vector<std::uint32_t> triangles{};
        };

        TriProjectorCache() = default;

        [[nodiscard]] const Core::OpaqueTriAsset* GetOrLoadTri(std::string_view vfsPath);

        [[nodiscard]] EyeNifMetadata GetOrParseEyeNifMetadata(std::string_view modelPath);

        [[nodiscard]] Foundation::TopologyPool SelectDonorTopologyForVertexCount(
            RE::TESRace* donorRace,
            Foundation::Sex donorSex,
            std::uint32_t sourceVertexCount);

        [[nodiscard]] const Core::OpaqueRaceRig* GetOrBuildBasisFromDesc(
            const RaceBasisWarmDesc& desc,
            const Core::OpaqueTriAsset*& outChargenTri,
            const Core::OpaqueTriAsset*& outEyeChargenTri);

        [[nodiscard]] Core::Float3 GetCanonicalRestEyeCenterFromPaths(
            std::uint32_t raceFormId,
            Foundation::Sex sex,
            const std::vector<std::string>& eyeModelPaths);

        [[nodiscard]] const CanonicalTriAsset* GetOrBuildCanonicalTriAssetFromDesc(
            const RaceBasisWarmDesc& desc);

        [[nodiscard]] const CanonicalTriAsset* GetOrBuildCanonicalTriAsset(
            RE::TESRace* race,
            Foundation::Sex sex,
            Foundation::TopologyPool topology);

        [[nodiscard]] const TargetSynthesisContext* GetOrBuildTargetContextFromDesc(
            const RaceBasisWarmDesc& desc);

        [[nodiscard]] const TargetSynthesisContext* GetOrBuildTargetContext(
            RE::TESRace* targetRace,
            Foundation::Sex targetSex,
            Foundation::TopologyPool targetTopology);

        [[nodiscard]] const Core::OpaqueDonorRig* GetOrBuildDonorBaselineFromDescs(
            const TargetSynthesisContext& targetCtx,
            std::string_view targetKey,
            const RaceBasisWarmDesc& donorDesc);

        [[nodiscard]] const Core::OpaqueDonorRig* GetOrBuildDonorBaseline(
            const TargetSynthesisContext& targetCtx,
            std::string_view targetKey,
            RE::TESRace* donorRace,
            Foundation::Sex donorSex,
            Foundation::TopologyPool donorTopology);

        [[nodiscard]] Core::EyeSample DecodeIrisTexture(
            std::string_view rawTexturePath,
            std::array<float, 2> uvCenter);

        mutable std::mutex mutex_{};
        std::unordered_map<std::string, Core::TriAssetPtr> triCache_{};
        std::unordered_map<std::string, EyeNifMetadata> eyeNifMetadataCache_{};
        std::unordered_map<std::string, Core::RaceRigPtr> basisCache_{};
        std::unordered_map<std::string, Core::Float3> restEyeCenterCache_{};
        std::unordered_map<std::string, std::unique_ptr<CanonicalTriAsset>> canonicalAssetCache_{};
        std::unordered_map<std::string, std::unique_ptr<TargetSynthesisContext>> targetContextCache_{};
        std::unordered_map<std::string, Core::DonorRigPtr> donorBaselineCache_{};
        std::unordered_map<std::uint32_t, Core::ExtractedHeadScene> npcNifSceneCache_{};
        std::unordered_map<std::string, Core::EyeSample> irisTextureCache_{};
        std::unordered_map<std::uint32_t, Core::EyeSample> headPartIrisCache_{};
        std::unordered_map<std::string, State::EyeIrisCacheEntry> irisDiskCache_{};
        bool irisDiskCacheLoaded_{ false };
        bool irisDiskCacheDirty_{ false };
    };

}  // namespace MORWHA::Engine
