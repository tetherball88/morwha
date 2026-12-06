#include "morwha/engine/VfsAssetReader.h"

#include "morwha/engine/FormRefResolver.h"
#include "morwha/engine/HeadPartPoolIndexer.h"

#include "RE/B/BSResourceNiBinaryStream.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstring>
#include <format>
#include <limits>
#include <numeric>

namespace MORWHA::Engine {

    namespace {

        std::atomic<std::uint64_t> g_vfsFullReads{ 0 };
        std::atomic<std::uint64_t> g_vfsHeaderReads{ 0 };
        std::atomic<std::uint64_t> g_vfsSliceReads{ 0 };
        std::atomic<std::uint64_t> g_vfsSliceSeekFallbacks{ 0 };
        std::atomic<std::uint64_t> g_vfsSliceDrainedBytes{ 0 };

        [[nodiscard]] std::string NormalizeDataRelativeVfsPath(
            std::string_view rawPath,
            std::string_view requiredPrefix) {
            while (!rawPath.empty() &&
                   (rawPath.front() == '\\' ||
                    rawPath.front() == '/' ||
                    std::isspace(static_cast<unsigned char>(rawPath.front())) != 0)) {
                rawPath.remove_prefix(1u);
            }
            while (!rawPath.empty() &&
                   std::isspace(static_cast<unsigned char>(rawPath.back())) != 0) {
                rawPath.remove_suffix(1u);
            }
            if (rawPath.empty()) {
                return {};
            }

            std::string normalized;
            normalized.reserve(rawPath.size() + requiredPrefix.size() + 2u);
            for (const char ch : rawPath) {
                normalized.push_back((ch == '/') ? '\\' : ch);
            }

            constexpr std::string_view kDataPrefix = "data\\";
            if (normalized.size() >= kDataPrefix.size() &&
                HeadPartPoolIndexer::EqualsCaseInsensitive(
                    std::string_view(normalized).substr(0u, kDataPrefix.size()),
                    kDataPrefix)) {
                normalized.erase(0u, kDataPrefix.size());
                while (!normalized.empty() && normalized.front() == '\\') {
                    normalized.erase(normalized.begin());
                }
            }

            if (normalized.empty()) {
                return {};
            }

            if (normalized.size() < requiredPrefix.size() ||
                !HeadPartPoolIndexer::EqualsCaseInsensitive(
                    std::string_view(normalized).substr(0u, requiredPrefix.size()),
                    requiredPrefix)) {
                normalized.insert(0u, requiredPrefix);
            }
            return normalized;
        }

        [[nodiscard]] bool DrainStreamBytes(
            RE::BSResourceNiBinaryStream& stream,
            std::size_t bytesToSkip) {
            std::array<std::uint8_t, 4096u> scratch{};
            std::size_t rem = bytesToSkip;
            while (rem > 0u) {
                const auto chunk = static_cast<std::uint32_t>((std::min)(rem, scratch.size()));
                if (!stream.read(scratch.data(), chunk)) {
                    return false;
                }
                rem -= chunk;
            }
            return true;
        }

    }  // namespace

    std::string BuildMeshVfsPath(std::string_view rawModelPath) {
        return NormalizeDataRelativeVfsPath(rawModelPath, "meshes\\");
    }

    std::string BuildTextureVfsPath(std::string_view rawTexturePath) {
        return NormalizeDataRelativeVfsPath(rawTexturePath, "textures\\");
    }

    std::string BuildNpcFaceGeomVfsPath(const RE::TESNPC* rootFaceNpc) {
        const auto ref = MakePluginFormRef(rootFaceNpc);
        if (ref.IsEmpty() || ref.plugin.empty() || ref.localId == 0u) {
            return {};
        }
        return std::format(
            "meshes\\actors\\character\\facegendata\\facegeom\\{}\\{:08X}.nif",
            ref.plugin,
            ref.localId);
    }

    bool ReadVfsFileBytes(
        std::string_view vfsPath,
        std::vector<std::uint8_t>& outBytes,
        std::size_t maxBytes) {
        outBytes.clear();
        if (vfsPath.empty() || maxBytes == 0u) {
            return false;
        }

        g_vfsFullReads.fetch_add(1u, std::memory_order_relaxed);
        RE::BSResourceNiBinaryStream stream{ std::string(vfsPath) };
        if (!stream.good() || !stream.stream) {
            return false;
        }

        const std::uint32_t totalSize = stream.stream->totalSize;
        if (totalSize == 0u || static_cast<std::size_t>(totalSize) > maxBytes) {
            return false;
        }

        outBytes.resize(totalSize);
        if (!stream.read(outBytes.data(), totalSize)) {
            outBytes.clear();
            return false;
        }
        return true;
    }

    bool ReadVfsFileHeaderAndTotalSize(
        std::string_view vfsPath,
        std::span<std::uint8_t> outHeaderBuf,
        std::size_t& outBytesRead,
        std::size_t& outTotalFileBytes) {
        outBytesRead = 0u;
        outTotalFileBytes = 0u;
        if (vfsPath.empty() || outHeaderBuf.empty()) {
            return false;
        }

        g_vfsHeaderReads.fetch_add(1u, std::memory_order_relaxed);
        RE::BSResourceNiBinaryStream stream{ std::string(vfsPath) };
        if (!stream.good() || !stream.stream) {
            return false;
        }

        const std::uint32_t totalSize = stream.stream->totalSize;
        if (totalSize == 0u) {
            return false;
        }

        const std::size_t toRead = (std::min)(static_cast<std::size_t>(totalSize), outHeaderBuf.size());
        if (!stream.read(outHeaderBuf.data(), static_cast<std::uint32_t>(toRead))) {
            return false;
        }
        outBytesRead = toRead;
        outTotalFileBytes = totalSize;
        return true;
    }

    bool ReadVfsFileSlice(
        std::string_view vfsPath,
        std::size_t byteOffset,
        std::size_t byteCount,
        std::vector<std::uint8_t>& outSlice) {
        outSlice.clear();
        if (vfsPath.empty() || byteCount == 0u || byteCount > 16ull * 1024ull * 1024ull) {
            return false;
        }

        g_vfsSliceReads.fetch_add(1u, std::memory_order_relaxed);
        RE::BSResourceNiBinaryStream stream{ std::string(vfsPath) };
        if (!stream.good() || !stream.stream) {
            return false;
        }

        const std::size_t totalSize = stream.stream->totalSize;
        if (byteOffset >= totalSize || byteCount > totalSize - byteOffset) {
            return false;
        }

        outSlice.resize(byteCount);
        if (byteOffset == 0u) {
            if (!stream.read(outSlice.data(), static_cast<std::uint32_t>(byteCount))) {
                outSlice.clear();
                return false;
            }
            return true;
        }

        if (byteOffset <= static_cast<std::size_t>((std::numeric_limits<std::int32_t>::max)())) {
            stream.seek(static_cast<std::int32_t>(byteOffset));
            if (stream.tell() == static_cast<std::uint32_t>(byteOffset) &&
                stream.read(outSlice.data(), static_cast<std::uint32_t>(byteCount))) {
                return true;
            }
        }

        // Sequential fallback if a compressed BSA stream rejects random seek().
        g_vfsSliceSeekFallbacks.fetch_add(1u, std::memory_order_relaxed);
        g_vfsSliceDrainedBytes.fetch_add(byteOffset, std::memory_order_relaxed);
        RE::BSResourceNiBinaryStream seqStream{ std::string(vfsPath) };
        if (!seqStream.good() || !DrainStreamBytes(seqStream, byteOffset) ||
            !seqStream.read(outSlice.data(), static_cast<std::uint32_t>(byteCount))) {
            outSlice.clear();
            return false;
        }
        return true;
    }

    bool ReadVfsHeaderAndSlices(
        std::string_view vfsPath,
        std::span<std::uint8_t> outHeaderBuf,
        std::size_t& outHeaderBytesRead,
        std::size_t& outTotalFileBytes,
        const std::function<std::vector<VfsSliceRequest>(
            std::span<const std::uint8_t> header,
            std::size_t totalFileBytes)>& planSlices,
        std::vector<std::vector<std::uint8_t>>& outSlices) {
        outHeaderBytesRead = 0u;
        outTotalFileBytes = 0u;
        outSlices.clear();
        if (vfsPath.empty() || outHeaderBuf.empty()) {
            return false;
        }

        g_vfsHeaderReads.fetch_add(1u, std::memory_order_relaxed);
        RE::BSResourceNiBinaryStream stream{ std::string(vfsPath) };
        if (!stream.good() || !stream.stream) {
            return false;
        }

        const std::size_t totalSize = stream.stream->totalSize;
        if (totalSize == 0u) {
            return false;
        }

        const std::size_t headerToRead = (std::min)(totalSize, outHeaderBuf.size());
        if (!stream.read(outHeaderBuf.data(), static_cast<std::uint32_t>(headerToRead))) {
            return false;
        }
        outHeaderBytesRead = headerToRead;
        outTotalFileBytes = totalSize;

        if (!planSlices) {
            return true;
        }

        const auto requests = planSlices(
            std::span<const std::uint8_t>(outHeaderBuf.data(), headerToRead),
            totalSize);
        if (requests.empty()) {
            return true;
        }

        outSlices.resize(requests.size());
        std::vector<std::size_t> order(requests.size());
        std::iota(order.begin(), order.end(), std::size_t{ 0u });
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            if (requests[a].byteOffset != requests[b].byteOffset) {
                return requests[a].byteOffset < requests[b].byteOffset;
            }
            return requests[a].byteCount < requests[b].byteCount;
        });

        constexpr std::size_t kMaxSliceBytes = 16ull * 1024ull * 1024ull;
        constexpr std::int64_t kMaxSeekDelta =
            static_cast<std::int64_t>((std::numeric_limits<std::int32_t>::max)());
        constexpr std::int64_t kMinSeekDelta =
            static_cast<std::int64_t>((std::numeric_limits<std::int32_t>::min)());

        std::size_t currentPos = stream.tell();
        for (std::size_t oi = 0u; oi < order.size(); ++oi) {
            const std::size_t idx = order[oi];
            const VfsSliceRequest req = requests[idx];
            if (req.byteCount == 0u ||
                req.byteCount > kMaxSliceBytes ||
                req.byteOffset >= totalSize ||
                req.byteCount > totalSize - req.byteOffset) {
                continue;
            }

            // Reuse identical already-read slice (e.g., tiny DDS where 32x32 and 64x64 share mip 0).
            bool reusedDuplicate = false;
            for (std::size_t prevOi = 0u; prevOi < oi; ++prevOi) {
                const std::size_t prevIdx = order[prevOi];
                if (requests[prevIdx].byteOffset == req.byteOffset &&
                    requests[prevIdx].byteCount == req.byteCount &&
                    outSlices[prevIdx].size() == req.byteCount) {
                    outSlices[idx] = outSlices[prevIdx];
                    reusedDuplicate = true;
                    break;
                }
            }
            if (reusedDuplicate) {
                continue;
            }

            g_vfsSliceReads.fetch_add(1u, std::memory_order_relaxed);
            std::vector<std::uint8_t> slice(req.byteCount);
            std::size_t dstOffset = 0u;
            std::size_t needOffset = req.byteOffset;
            std::size_t needCount = req.byteCount;

            // If this slice starts within the header bytes already buffered in outHeaderBuf
            // (e.g. non-DX10 mip 0 at offset 128 when headerToRead == 148), copy the prefix directly.
            if (needOffset < headerToRead) {
                const std::size_t prefixCopy = (std::min)(needCount, headerToRead - needOffset);
                std::memcpy(slice.data(), outHeaderBuf.data() + needOffset, prefixCopy);
                dstOffset += prefixCopy;
                needOffset += prefixCopy;
                needCount -= prefixCopy;
            }

            if (needCount == 0u) {
                outSlices[idx] = std::move(slice);
                continue;
            }

            bool readOk = false;
            if (needOffset == currentPos) {
                readOk = stream.read(
                    slice.data() + dstOffset, static_cast<std::uint32_t>(needCount));
                currentPos = stream.tell();
            } else {
                const std::int64_t delta =
                    static_cast<std::int64_t>(needOffset) - static_cast<std::int64_t>(currentPos);
                if (delta >= kMinSeekDelta && delta <= kMaxSeekDelta) {
                    stream.seek(static_cast<std::int32_t>(delta));
                    currentPos = stream.tell();
                    if (currentPos == needOffset) {
                        readOk = stream.read(
                            slice.data() + dstOffset, static_cast<std::uint32_t>(needCount));
                        currentPos = stream.tell();
                    }
                }
                if (!readOk && needOffset > currentPos) {
                    const std::size_t skipBytes = needOffset - currentPos;
                    g_vfsSliceSeekFallbacks.fetch_add(1u, std::memory_order_relaxed);
                    g_vfsSliceDrainedBytes.fetch_add(skipBytes, std::memory_order_relaxed);
                    if (DrainStreamBytes(stream, skipBytes)) {
                        currentPos = stream.tell();
                        if (currentPos == needOffset) {
                            readOk = stream.read(
                                slice.data() + dstOffset, static_cast<std::uint32_t>(needCount));
                            currentPos = stream.tell();
                        }
                    }
                }
            }

            if (readOk) {
                outSlices[idx] = std::move(slice);
            } else {
                // Safe per-slice fallback if stream state could not seek backward/recover.
                std::vector<std::uint8_t> fallbackSlice;
                if (ReadVfsFileSlice(vfsPath, req.byteOffset, req.byteCount, fallbackSlice)) {
                    outSlices[idx] = std::move(fallbackSlice);
                }
            }
        }
        return true;
    }

    VfsReadCounters SnapshotVfsReadCounters() noexcept {
        return VfsReadCounters{
            .fullReads = g_vfsFullReads.load(std::memory_order_relaxed),
            .headerReads = g_vfsHeaderReads.load(std::memory_order_relaxed),
            .sliceReads = g_vfsSliceReads.load(std::memory_order_relaxed),
            .sliceSeekFallbacks = g_vfsSliceSeekFallbacks.load(std::memory_order_relaxed),
            .sliceDrainedBytes = g_vfsSliceDrainedBytes.load(std::memory_order_relaxed)
        };
    }

}  // namespace MORWHA::Engine
