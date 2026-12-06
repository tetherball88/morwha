#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace RE {
    class TESNPC;
}

namespace MORWHA::Engine {

    /// Normalizes a BGSHeadPart / TESModelTri path into a Skyrim Data-relative VFS path
    /// ("meshes\\...") suitable for RE::BSResourceNiBinaryStream.
    [[nodiscard]] std::string BuildMeshVfsPath(std::string_view rawModelPath);

    /// Normalizes a BSShaderTextureSet diffuse path into a Skyrim Data-relative VFS path
    /// ("textures\\...") suitable for RE::BSResourceNiBinaryStream.
    [[nodiscard]] std::string BuildTextureVfsPath(std::string_view rawTexturePath);

    /// Builds the expected FaceGeom .nif VFS path for rootFaceNpc
    /// ("meshes\\actors\\character\\facegendata\\facegeom\\<DefiningPlugin>\\<00XXXXXX>.nif").
    [[nodiscard]] std::string BuildNpcFaceGeomVfsPath(const RE::TESNPC* rootFaceNpc);

    /// Reads an asset from Skyrim's VFS (BSA archives or loose Data/MO2 overrides) via
    /// RE::BSResourceNiBinaryStream with bounded maximum size.
    [[nodiscard]] bool ReadVfsFileBytes(
        std::string_view vfsPath,
        std::vector<std::uint8_t>& outBytes,
        std::size_t maxBytes = 32ull * 1024ull * 1024ull);

    /// Reads up to outHeaderBuf.size() leading bytes of a VFS asset along with its total file size.
    [[nodiscard]] bool ReadVfsFileHeaderAndTotalSize(
        std::string_view vfsPath,
        std::span<std::uint8_t> outHeaderBuf,
        std::size_t& outBytesRead,
        std::size_t& outTotalFileBytes);

    /// Reads an exact byte slice [byteOffset, byteOffset + byteCount) from a VFS asset
    /// using stream seek with sequential drain fallback on compressed BSA streams.
    [[nodiscard]] bool ReadVfsFileSlice(
        std::string_view vfsPath,
        std::size_t byteOffset,
        std::size_t byteCount,
        std::vector<std::uint8_t>& outSlice);

    struct VfsSliceRequest {
        std::size_t byteOffset{ 0 };
        std::size_t byteCount{ 0 };
    };

    /// Opens vfsPath ONCE, reads up to outHeaderBuf.size() leading bytes, invokes planSlices
    /// with (headerSpan, totalFileBytes) to obtain 0..N requested slices, and reads every valid
    /// requested slice from the same open stream (sorted by offset to minimize seeks, copying
    /// any prefix already buffered in outHeaderBuf, and falling back cleanly if seek fails).
    /// Returns true iff the stream opened and the header was read cleanly.
    [[nodiscard]] bool ReadVfsHeaderAndSlices(
        std::string_view vfsPath,
        std::span<std::uint8_t> outHeaderBuf,
        std::size_t& outHeaderBytesRead,
        std::size_t& outTotalFileBytes,
        const std::function<std::vector<VfsSliceRequest>(
            std::span<const std::uint8_t> header,
            std::size_t totalFileBytes)>& planSlices,
        std::vector<std::vector<std::uint8_t>>& outSlices);

    struct VfsReadCounters {
        std::uint64_t fullReads{ 0 };
        std::uint64_t headerReads{ 0 };
        std::uint64_t sliceReads{ 0 };
        std::uint64_t sliceSeekFallbacks{ 0 };
        std::uint64_t sliceDrainedBytes{ 0 };
    };

    /// Returns cumulative thread-safe VFS read counters for spawn timing diagnostics.
    [[nodiscard]] VfsReadCounters SnapshotVfsReadCounters() noexcept;

}  // namespace MORWHA::Engine
