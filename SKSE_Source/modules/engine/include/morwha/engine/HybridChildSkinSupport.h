#pragma once

#include "morwha/core/MorwhaCore.h"
#include "morwha/foundation/DomainTypes.h"
#include "morwha/state/MorwhaIniConfig.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace RE {
    class BGSTextureSet;
}

namespace MORWHA::Engine {

    enum class ChildSkinSurfaceSlot : std::uint8_t {
        Face = 0,
        Body = 1,
        Hands = 2
    };

    struct ChildSurfaceSourcePaths {
        std::string diffuseRel{};
        std::string normalRel{};
        std::string subsurfRel{};
        std::string specRel{};
        std::string detailRel{};
    };

    struct ChildSexBasePaths {
        bool valid{ false };
        Core::ChildSkinUvFamily uvFamily{ Core::ChildSkinUvFamily::ChildVanilla };
        bool faceUsesModelSpaceNormals{ false };
        bool bodyUsesModelSpaceNormals{ false };
        bool handsUsesModelSpaceNormals{ false };
        ChildSurfaceSourcePaths face{};
        ChildSurfaceSourcePaths body{};
        ChildSurfaceSourcePaths hands{};
    };

    struct ChildGeneratedPartPaths {
        std::string diffuseRel{};
        std::string normalRel{};
        std::string subsurfRel{};
        std::string specRel{};
        std::string detailRel{};
        bool usesModelSpaceNormals{ false };
    };

    /// Discovers active child skin base maps from NordRaceChild (Vanilla/Simple/TK tangent-space
    /// vs RS Children model-space), matches child .mrst stencils, and composites cached BC1/BC7
    /// child hybrid skins without bloating HybridSkinService.
    void DiscoverChildHumanoidBaseSkinPaths(std::array<ChildSexBasePaths, 2>& outPaths);

    [[nodiscard]] std::filesystem::path FindChildHybridStencilPath(
        const std::unordered_set<std::string>& availableStencilFiles,
        Core::ChildSkinUvFamily uvFamily,
        Foundation::Sex sex,
        ChildSkinSurfaceSlot slot,
        Core::HybridStencilKind kind);

    [[nodiscard]] bool IsChildHybridCoatGroupReady(
        const std::array<ChildSexBasePaths, 2>& childBasePaths,
        const std::unordered_set<std::string>& availableStencilFiles,
        Core::HybridCoatGroup group,
        Foundation::Sex sex) noexcept;

    [[nodiscard]] std::string MakeChildCoatSlotCacheKey(
        std::string_view coatId,
        Foundation::Sex sex,
        ChildSkinSurfaceSlot slot,
        State::GeneratedSkinResolution mode);

    [[nodiscard]] std::string MakeChildArchetypeCacheKey(
        std::string_view coatId,
        Foundation::Sex sex,
        State::GeneratedSkinResolution mode);

    [[nodiscard]] bool PrewarmChildSurfaceSlotMaps(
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
        std::size_t& ioCachedFiles);

    [[nodiscard]] RE::BGSTextureSet* CreateRuntimeChildSkinTextureSet(
        std::string_view editorId,
        const ChildGeneratedPartPaths& paths);

}  // namespace MORWHA::Engine
