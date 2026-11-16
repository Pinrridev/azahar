// Copyright 2023 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include <cstring>
#include "common/assert.h"
#include "video_core/rasterizer_cache/surface_params.h"
#include "video_core/rasterizer_cache/texture_codec.h"
#include "video_core/rasterizer_cache/utils.h"

namespace VideoCore {

u32 MipLevels(u32 width, u32 height, u32 max_level) {
    u32 levels = 1;
    while (width > 8 && height > 8) {
        levels++;
        width >>= 1;
        height >>= 1;
    }

    return std::min(levels, max_level + 1);
}

void EncodeTexture(const SurfaceParams& surface_info, PAddr start_addr, PAddr end_addr,
                   std::span<u8> source, std::span<u8> dest, bool convert) {
    const PixelFormat format = surface_info.pixel_format;
    const u32 func_index = static_cast<u32>(format);

    if (surface_info.is_tiled) {
        const MortonFunc SwizzleImpl =
            (convert ? SWIZZLE_TABLE_CONVERTED : SWIZZLE_TABLE)[func_index];
        if (SwizzleImpl) {
            SwizzleImpl(surface_info.width, surface_info.height, start_addr - surface_info.addr,
                        end_addr - surface_info.addr, source, dest);
            return;
        }
    } else {
        const LinearFunc LinearEncodeImpl =
            (convert ? LINEAR_ENCODE_TABLE_CONVERTED : LINEAR_ENCODE_TABLE)[func_index];
        if (LinearEncodeImpl) {
            LinearEncodeImpl(source, dest);
            return;
        }
    }

    LOG_ERROR(HW_GPU, "Unimplemented texture encode function for pixel format = {}, tiled = {}",
              func_index, surface_info.is_tiled);
    UNIMPLEMENTED();
}

namespace {

/// Reverses the 4 rows (bits) of every column (nibble) of an ETC1 pixel index plane
constexpr u32 FlipIndexPlane(u32 plane) {
    u32 out = 0;
    for (u32 x = 0; x < 4; x++) {
        const u32 n = (plane >> (4 * x)) & 0xF;
        const u32 r = ((n & 1) << 3) | ((n & 2) << 1) | ((n & 4) >> 1) | ((n & 8) >> 3);
        out |= r << (4 * x);
    }
    return out;
}

/// Flips an ETC1 block (as a 64-bit value in the standard bit order) upside down
u64 FlipETC1BlockVertically(u64 block) {
    const u32 lsb = FlipIndexPlane(static_cast<u32>(block) & 0xFFFF);
    const u32 msb = FlipIndexPlane(static_cast<u32>(block >> 16) & 0xFFFF);
    u32 hi = static_cast<u32>(block >> 32);
    if (hi & 1) {
        // Sub-blocks are the top and bottom halves: they swap places.
        const u32 table1 = (hi >> 5) & 7;
        const u32 table2 = (hi >> 2) & 7;
        hi = (hi & ~(0x3Fu << 2)) | (table2 << 5) | (table1 << 2);
        const bool differential = (hi >> 1) & 1;
        for (const u32 sh : {24u, 16u, 8u}) {
            const u32 byte = (hi >> sh) & 0xFF;
            u32 out;
            if (differential) {
                const s32 base = static_cast<s32>(byte >> 3);
                const s32 delta = static_cast<s32>(byte & 7) - ((byte & 4) ? 8 : 0);
                const s32 new_base = base + delta;
                // -delta can be +4, which does not fit: lose one 5-bit step (~3%) on that colour
                const s32 new_delta = std::clamp(-delta, -4, 3);
                out = (static_cast<u32>(new_base) << 3) | (static_cast<u32>(new_delta) & 7);
            } else {
                out = ((byte & 0xF) << 4) | (byte >> 4);
            }
            hi = (hi & ~(0xFFu << sh)) | (out << sh);
        }
    }
    return (u64{hi} << 32) | (u64{msb} << 16) | lsb;
}

} // Anonymous namespace

void TranscodeETC1(const SurfaceParams& surface_info, std::span<const u8> source,
                   std::span<u8> dest) {
    const u32 width = surface_info.width;
    const u32 height = surface_info.height;
    const u32 blocks_per_row = width / 4;
    constexpr u32 tile_size = 32; // 8x8 texels, 4 bits each = 4 ETC1 blocks of 8 bytes
    const u32 num_tiles = (width / 8) * (height / 8);
    ASSERT(source.size() >= num_tiles * tile_size && dest.size() >= width * height / 2);

    for (u32 t = 0; t < num_tiles; t++) {
        const u32 tx = (t % (width / 8)) * 8;
        const u32 ty = (t / (width / 8)) * 8;
        // Same placement as MortonCopy: the first tiles go to the top of the GL image
        const u32 gl_tile_row = height - 8 - ty;
        for (u32 i = 0; i < 4; i++) {
            const u32 bx = i & 1;
            const u32 by = i >> 1;
            u64 block;
            std::memcpy(&block, source.data() + t * tile_size + i * 8, sizeof(block));
            block = FlipETC1BlockVertically(block);
            const u32 col = tx / 4 + bx;
            const u32 row = gl_tile_row / 4 + (1 - by);
            u8* out = dest.data() + (row * blocks_per_row + col) * 8;
            for (u32 b = 0; b < 8; b++) {
                out[b] = static_cast<u8>(block >> (56 - 8 * b));
            }
        }
    }
}

void DecodeTexture(const SurfaceParams& surface_info, PAddr start_addr, PAddr end_addr,
                   std::span<u8> source, std::span<u8> dest, bool convert) {
    const PixelFormat format = surface_info.pixel_format;
    const u32 func_index = static_cast<u32>(format);

    if (surface_info.is_tiled) {
        const MortonFunc UnswizzleImpl =
            (convert ? UNSWIZZLE_TABLE_CONVERTED : UNSWIZZLE_TABLE)[func_index];
        if (UnswizzleImpl) {
            UnswizzleImpl(surface_info.width, surface_info.height, start_addr - surface_info.addr,
                          end_addr - surface_info.addr, dest, source);
            return;
        }
    } else {
        const LinearFunc LinearDecodeImpl =
            (convert ? LINEAR_DECODE_TABLE_CONVERTED : LINEAR_DECODE_TABLE)[func_index];
        if (LinearDecodeImpl) {
            LinearDecodeImpl(source, dest);
            return;
        }
    }

    LOG_ERROR(HW_GPU, "Unimplemented texture decode function for pixel format = {}, tiled = {}",
              func_index, surface_info.is_tiled);
    UNIMPLEMENTED();
}

} // namespace VideoCore
