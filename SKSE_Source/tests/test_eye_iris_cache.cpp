#include "TestHarness.h"

#include "morwha/state/EyeIrisCache.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

    using MORWHA::State::ComputeEyeIrisFingerprint;
    using MORWHA::State::EyeIrisCacheEntry;
    using MORWHA::State::LoadEyeIrisCacheSafe;
    using MORWHA::State::SaveEyeIrisCacheAtomic;

}  // namespace

MORWHA_TEST(EyeIrisCache, RoundTripFingerprintAndCorruptionGuards) {
    const std::filesystem::path tmpPath =
        std::filesystem::temp_directory_path() / "morwha_test_eye_iris_cache.bin";
    std::error_code ec;
    std::filesystem::remove(tmpPath, ec);

    // 1. Missing file loads cleanly as empty cache.
    {
        const auto missing = LoadEyeIrisCacheSafe(tmpPath);
        MORWHA_CHECK(missing.ok);
        MORWHA_CHECK(!missing.fileExisted);
        MORWHA_CHECK(missing.entries.empty());
    }

    // 2. Fingerprint reacts to header, size, and mip32 pixel changes.
    std::array<std::uint8_t, 16> hdr{ 0x44, 0x44, 0x53, 0x20, 1, 2, 3, 4 };
    std::array<std::uint8_t, 16> mipA{ 10, 20, 30, 40, 50, 60, 70, 80 };
    auto mipB = mipA;
    mipB[3] ^= 0x01u;
    const std::uint64_t fpA = ComputeEyeIrisFingerprint(hdr, 65536u, mipA);
    const std::uint64_t fpB = ComputeEyeIrisFingerprint(hdr, 65536u, mipB);
    const std::uint64_t fpSize = ComputeEyeIrisFingerprint(hdr, 65537u, mipA);
    MORWHA_CHECK(fpA != fpB);
    MORWHA_CHECK(fpA != fpSize);
    MORWHA_CHECK_EQ(fpA, ComputeEyeIrisFingerprint(hdr, 65536u, mipA));

    // 3. Atomic save & load round-trip preserves entries identically.
    std::unordered_map<std::string, EyeIrisCacheEntry> src;
    EyeIrisCacheEntry e1{ .totalFileBytes = 349680u, .fingerprintHash64 = fpA };
    for (std::size_t i = 0u; i < e1.sampleBytes.size(); ++i) {
        e1.sampleBytes[i] = static_cast<std::uint8_t>((i * 7u + 3u) & 0xFFu);
    }
    EyeIrisCacheEntry e2{ .totalFileBytes = 87520u, .fingerprintHash64 = fpB };
    e2.sampleBytes[0] = 0xAAu;
    e2.sampleBytes[47] = 0x55u;
    src.emplace("textures\\actors\\character\\eyes\\eyebrown.dds|0.50,0.50", e1);
    src.emplace("textures\\actors\\character\\eyes\\eyeblue.dds|0.48,0.51", e2);

    std::string err;
    MORWHA_REQUIRE(SaveEyeIrisCacheAtomic(tmpPath, src, &err));
    const auto loaded = LoadEyeIrisCacheSafe(tmpPath);
    MORWHA_REQUIRE(loaded.ok);
    MORWHA_CHECK(loaded.fileExisted);
    MORWHA_CHECK_EQ(loaded.entries.size(), std::size_t{ 2u });
    MORWHA_REQUIRE(loaded.entries.contains("textures\\actors\\character\\eyes\\eyebrown.dds|0.50,0.50"));
    MORWHA_CHECK(loaded.entries.at("textures\\actors\\character\\eyes\\eyebrown.dds|0.50,0.50") == e1);
    MORWHA_CHECK(loaded.entries.at("textures\\actors\\character\\eyes\\eyeblue.dds|0.48,0.51") == e2);

    // 4. Bit-flip corruption rejected by footer checksum.
    {
        std::fstream fs(tmpPath, std::ios::binary | std::ios::in | std::ios::out);
        MORWHA_REQUIRE(fs.is_open());
        fs.seekg(20, std::ios::beg);
        char ch = 0;
        fs.get(ch);
        fs.seekp(20, std::ios::beg);
        fs.put(static_cast<char>(ch ^ 0xFF));
        fs.close();

        const auto corrupt = LoadEyeIrisCacheSafe(tmpPath);
        MORWHA_CHECK(!corrupt.ok);
        MORWHA_CHECK(corrupt.fileExisted);
        MORWHA_CHECK(corrupt.entries.empty());
    }

    std::filesystem::remove(tmpPath, ec);
}
