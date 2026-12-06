#include "morwha/state/EyeIrisCache.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

namespace MORWHA::State {

    namespace {

        constexpr std::array<std::uint8_t, 4u> kMagic = { 'M', 'E', 'I', 'C' };
        constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ull;
        constexpr std::uint64_t kFnvPrime = 1099511628211ull;

        void MixBytesFnv1a(std::uint64_t& h, std::span<const std::uint8_t> bytes) noexcept {
            for (const std::uint8_t b : bytes) {
                h ^= static_cast<std::uint64_t>(b);
                h *= kFnvPrime;
            }
        }

        void MixU64Fnv1a(std::uint64_t& h, std::uint64_t v) noexcept {
            std::array<std::uint8_t, 8u> le{};
            for (std::size_t i = 0u; i < 8u; ++i) {
                le[i] = static_cast<std::uint8_t>((v >> (i * 8u)) & 0xFFu);
            }
            MixBytesFnv1a(h, le);
        }

        void AppendU16Le(std::vector<std::uint8_t>& dst, std::uint16_t v) {
            dst.push_back(static_cast<std::uint8_t>(v & 0xFFu));
            dst.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
        }

        void AppendU32Le(std::vector<std::uint8_t>& dst, std::uint32_t v) {
            for (std::size_t i = 0u; i < 4u; ++i) {
                dst.push_back(static_cast<std::uint8_t>((v >> (i * 8u)) & 0xFFu));
            }
        }

        void AppendU64Le(std::vector<std::uint8_t>& dst, std::uint64_t v) {
            for (std::size_t i = 0u; i < 8u; ++i) {
                dst.push_back(static_cast<std::uint8_t>((v >> (i * 8u)) & 0xFFu));
            }
        }

        [[nodiscard]] bool ReadU16Le(
            std::span<const std::uint8_t> buf,
            std::size_t& cursor,
            std::uint16_t& out) noexcept {
            if (cursor + 2u > buf.size()) {
                return false;
            }
            out = static_cast<std::uint16_t>(
                static_cast<std::uint16_t>(buf[cursor]) |
                (static_cast<std::uint16_t>(buf[cursor + 1u]) << 8u));
            cursor += 2u;
            return true;
        }

        [[nodiscard]] bool ReadU32Le(
            std::span<const std::uint8_t> buf,
            std::size_t& cursor,
            std::uint32_t& out) noexcept {
            if (cursor + 4u > buf.size()) {
                return false;
            }
            out = static_cast<std::uint32_t>(buf[cursor]) |
                  (static_cast<std::uint32_t>(buf[cursor + 1u]) << 8u) |
                  (static_cast<std::uint32_t>(buf[cursor + 2u]) << 16u) |
                  (static_cast<std::uint32_t>(buf[cursor + 3u]) << 24u);
            cursor += 4u;
            return true;
        }

        [[nodiscard]] bool ReadU64Le(
            std::span<const std::uint8_t> buf,
            std::size_t& cursor,
            std::uint64_t& out) noexcept {
            if (cursor + 8u > buf.size()) {
                return false;
            }
            std::uint64_t v = 0u;
            for (std::size_t i = 0u; i < 8u; ++i) {
                v |= (static_cast<std::uint64_t>(buf[cursor + i]) << (i * 8u));
            }
            out = v;
            cursor += 8u;
            return true;
        }

        [[nodiscard]] std::uint64_t ComputePayloadChecksum(std::span<const std::uint8_t> payload) noexcept {
            std::uint64_t h = kFnvOffsetBasis;
            MixBytesFnv1a(h, payload);
            return h;
        }

    }  // namespace

    std::uint64_t ComputeEyeIrisFingerprint(
        std::span<const std::uint8_t> headerBytes,
        std::uint64_t totalFileBytes,
        std::span<const std::uint8_t> mip32Bytes) noexcept {
        std::uint64_t h = kFnvOffsetBasis;
        MixU64Fnv1a(h, kEyeIrisCacheAlgorithmVersion);
        MixU64Fnv1a(h, totalFileBytes);
        MixU64Fnv1a(h, static_cast<std::uint64_t>(headerBytes.size()));
        MixBytesFnv1a(h, headerBytes);
        MixU64Fnv1a(h, static_cast<std::uint64_t>(mip32Bytes.size()));
        MixBytesFnv1a(h, mip32Bytes);
        return h;
    }

    EyeIrisCacheLoadResult LoadEyeIrisCacheSafe(const std::filesystem::path& filePath) {
        EyeIrisCacheLoadResult result{};
        std::error_code ec;
        if (!std::filesystem::exists(filePath, ec) || ec) {
            result.ok = true;
            result.fileExisted = false;
            return result;
        }
        result.fileExisted = true;

        const auto rawSize = std::filesystem::file_size(filePath, ec);
        constexpr std::uintmax_t kMinCacheBytes = 16u + 8u;
        constexpr std::uintmax_t kMaxCacheBytes = 32ull * 1024ull * 1024ull;
        if (ec || rawSize < kMinCacheBytes || rawSize > kMaxCacheBytes) {
            result.error = "Invalid EyeIrisCache file size";
            return result;
        }

        std::ifstream in(filePath, std::ios::binary);
        if (!in.is_open()) {
            result.error = "Failed to open EyeIrisCache file";
            return result;
        }

        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(rawSize));
        in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!in || static_cast<std::size_t>(in.gcount()) != bytes.size()) {
            result.error = "Failed to read EyeIrisCache bytes";
            return result;
        }

        const std::size_t payloadLen = bytes.size() - 8u;
        std::size_t footerCursor = payloadLen;
        std::uint64_t storedChecksum = 0u;
        if (!ReadU64Le(bytes, footerCursor, storedChecksum)) {
            result.error = "Missing EyeIrisCache checksum";
            return result;
        }
        const std::uint64_t expectedChecksum =
            ComputePayloadChecksum(std::span<const std::uint8_t>(bytes.data(), payloadLen));
        if (storedChecksum != expectedChecksum) {
            result.error = "EyeIrisCache checksum mismatch";
            return result;
        }

        const std::span<const std::uint8_t> payload(bytes.data(), payloadLen);
        if (payload.size() < 16u ||
            std::memcmp(payload.data(), kMagic.data(), kMagic.size()) != 0) {
            result.error = "Invalid EyeIrisCache magic";
            return result;
        }

        std::size_t cursor = 4u;
        std::uint32_t formatVersion = 0u;
        std::uint32_t algoVersion = 0u;
        std::uint32_t entryCount = 0u;
        if (!ReadU32Le(payload, cursor, formatVersion) ||
            !ReadU32Le(payload, cursor, algoVersion) ||
            !ReadU32Le(payload, cursor, entryCount)) {
            result.error = "Truncated EyeIrisCache header";
            return result;
        }
        if (formatVersion != kEyeIrisCacheFormatVersion ||
            algoVersion != kEyeIrisCacheAlgorithmVersion) {
            result.error = "Incompatible EyeIrisCache version";
            return result;
        }
        if (entryCount > kMaxEyeIrisCacheEntries) {
            result.error = "EyeIrisCache entry count exceeds safety cap";
            return result;
        }

        std::unordered_map<std::string, EyeIrisCacheEntry> parsed;
        parsed.reserve(entryCount);
        for (std::uint32_t i = 0u; i < entryCount; ++i) {
            std::uint16_t keyLen = 0u;
            if (!ReadU16Le(payload, cursor, keyLen) ||
                keyLen == 0u ||
                keyLen > kMaxEyeIrisCacheKeyLength ||
                cursor + keyLen + 16u + kEyeIrisSampleByteSize > payload.size()) {
                result.error = "Corrupt EyeIrisCache entry";
                return result;
            }

            std::string key(reinterpret_cast<const char*>(payload.data() + cursor), keyLen);
            cursor += keyLen;

            EyeIrisCacheEntry entry{};
            if (!ReadU64Le(payload, cursor, entry.totalFileBytes) ||
                !ReadU64Le(payload, cursor, entry.fingerprintHash64)) {
                result.error = "Corrupt EyeIrisCache entry metadata";
                return result;
            }
            std::memcpy(entry.sampleBytes.data(), payload.data() + cursor, kEyeIrisSampleByteSize);
            cursor += kEyeIrisSampleByteSize;

            parsed.insert_or_assign(std::move(key), entry);
        }

        if (cursor != payload.size()) {
            result.error = "Trailing bytes in EyeIrisCache payload";
            return result;
        }

        result.ok = true;
        result.entries = std::move(parsed);
        return result;
    }

    bool SaveEyeIrisCacheAtomic(
        const std::filesystem::path& filePath,
        const std::unordered_map<std::string, EyeIrisCacheEntry>& entries,
        std::string* outError) {
        if (filePath.empty()) {
            if (outError) {
                *outError = "Empty EyeIrisCache target path";
            }
            return false;
        }

        std::vector<std::pair<std::string_view, const EyeIrisCacheEntry*>> sorted;
        sorted.reserve(entries.size());
        for (const auto& [k, v] : entries) {
            if (k.empty() || k.size() > kMaxEyeIrisCacheKeyLength) {
                continue;
            }
            sorted.emplace_back(k, &v);
            if (sorted.size() >= kMaxEyeIrisCacheEntries) {
                break;
            }
        }
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
            return a.first < b.first;
        });

        std::vector<std::uint8_t> out;
        out.reserve(16u + 8u + sorted.size() * 128u);
        out.insert(out.end(), kMagic.begin(), kMagic.end());
        AppendU32Le(out, kEyeIrisCacheFormatVersion);
        AppendU32Le(out, kEyeIrisCacheAlgorithmVersion);
        AppendU32Le(out, static_cast<std::uint32_t>(sorted.size()));

        for (const auto& [key, entryPtr] : sorted) {
            AppendU16Le(out, static_cast<std::uint16_t>(key.size()));
            out.insert(
                out.end(),
                reinterpret_cast<const std::uint8_t*>(key.data()),
                reinterpret_cast<const std::uint8_t*>(key.data() + key.size()));
            AppendU64Le(out, entryPtr->totalFileBytes);
            AppendU64Le(out, entryPtr->fingerprintHash64);
            out.insert(
                out.end(),
                entryPtr->sampleBytes.begin(),
                entryPtr->sampleBytes.end());
        }

        const std::uint64_t checksum = ComputePayloadChecksum(out);
        AppendU64Le(out, checksum);

        std::error_code ec;
        if (filePath.has_parent_path()) {
            std::filesystem::create_directories(filePath.parent_path(), ec);
            if (ec) {
                if (outError) {
                    *outError = "Failed creating EyeIrisCache directory: " + ec.message();
                }
                return false;
            }
        }

        const std::filesystem::path tmpPath = filePath.string() + ".tmp";
        {
            std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
            if (!ofs.is_open()) {
                if (outError) {
                    *outError = "Failed opening EyeIrisCache temp file for write";
                }
                return false;
            }
            ofs.write(
                reinterpret_cast<const char*>(out.data()),
                static_cast<std::streamsize>(out.size()));
            ofs.flush();
            if (!ofs.good()) {
                if (outError) {
                    *outError = "Failed writing EyeIrisCache temp file";
                }
                ofs.close();
                std::filesystem::remove(tmpPath, ec);
                return false;
            }
        }

        std::filesystem::rename(tmpPath, filePath, ec);
        if (ec) {
            // Windows rename may fail if target exists; replace via remove + rename.
            std::error_code rmEc;
            std::filesystem::remove(filePath, rmEc);
            ec.clear();
            std::filesystem::rename(tmpPath, filePath, ec);
            if (ec) {
                if (outError) {
                    *outError = "Failed replacing EyeIrisCache file: " + ec.message();
                }
                std::error_code cleanEc;
                std::filesystem::remove(tmpPath, cleanEc);
                return false;
            }
        }
        return true;
    }

}  // namespace MORWHA::State
