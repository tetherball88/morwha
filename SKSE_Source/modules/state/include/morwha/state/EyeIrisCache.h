#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

namespace MORWHA::State {

    inline constexpr std::uint32_t kEyeIrisCacheFormatVersion = 1u;
    inline constexpr std::uint32_t kEyeIrisCacheAlgorithmVersion = 1u;
    inline constexpr std::size_t kEyeIrisSampleByteSize = 48u;
    inline constexpr std::size_t kMaxEyeIrisCacheEntries = 32768u;
    inline constexpr std::size_t kMaxEyeIrisCacheKeyLength = 1024u;
    inline constexpr std::string_view kDefaultEyeIrisCachePath =
        "Data/SKSE/Plugins/MORWHA/EyeIrisCache.bin";

    struct EyeIrisCacheEntry {
        std::uint64_t totalFileBytes{ 0u };
        std::uint64_t fingerprintHash64{ 0u };
        std::array<std::uint8_t, kEyeIrisSampleByteSize> sampleBytes{};

        bool operator==(const EyeIrisCacheEntry&) const noexcept = default;
    };

    struct EyeIrisCacheLoadResult {
        bool ok{ false };
        bool fileExisted{ false };
        std::unordered_map<std::string, EyeIrisCacheEntry> entries{};
        std::string error{};
    };

    /// Computes a deterministic 64-bit content fingerprint over DDS header bytes, total file size,
    /// and the 32x32 mip slice bytes so retextured eye mods automatically invalidate cached entries
    /// even when file size and DDS header dimensions/format are unchanged.
    [[nodiscard]] std::uint64_t ComputeEyeIrisFingerprint(
        std::span<const std::uint8_t> headerBytes,
        std::uint64_t totalFileBytes,
        std::span<const std::uint8_t> mip32Bytes) noexcept;

    /// Loads a binary EyeIrisCache file with full magic/version/bounds/checksum validation.
    /// A missing file returns ok=true, fileExisted=false, empty entries.
    [[nodiscard]] EyeIrisCacheLoadResult LoadEyeIrisCacheSafe(
        const std::filesystem::path& filePath);

    /// Atomically writes the cache to <filePath>.tmp and replaces <filePath>.
    [[nodiscard]] bool SaveEyeIrisCacheAtomic(
        const std::filesystem::path& filePath,
        const std::unordered_map<std::string, EyeIrisCacheEntry>& entries,
        std::string* outError = nullptr);

}  // namespace MORWHA::State
