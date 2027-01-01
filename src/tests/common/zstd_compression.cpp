// Copyright 2026-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/zstd_compression.h"

TEST_CASE("ZSTD decompression enforces output limit", "[common]") {
    const std::vector<u8> source(1024, 0xA5);
    const auto compressed = Common::Compression::CompressDataZSTD(source, 1);

    REQUIRE_FALSE(compressed.empty());
    REQUIRE(Common::Compression::DecompressDataZSTD(compressed, source.size()) == source);
    REQUIRE(Common::Compression::DecompressDataZSTD(compressed, source.size() - 1).empty());
}

TEST_CASE("ZSTD decompression rejects truncated frame", "[common]") {
    const std::vector<u8> source(1024, 0x5A);
    auto compressed = Common::Compression::CompressDataZSTD(source, 1);

    REQUIRE_FALSE(compressed.empty());
    compressed.pop_back();
    REQUIRE(Common::Compression::DecompressDataZSTD(compressed, source.size()).empty());
}
