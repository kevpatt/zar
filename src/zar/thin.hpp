// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Kevin H. Patterson
//
// THIN blocks (FORMAT.md §5.7): where a thin archive keeps the blocks its
// source's signed index refers to, and which directories it leaves out.
#pragma once

#include "zar/bytes.hpp"
#include "zar/format.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace zar {

// A run of the source's bytes that the thin archive keeps.
struct ThinRange {
    std::int64_t logical = 0;     // where the signed structures say it is
    std::int64_t physical = 0;    // where it is now
    std::uint64_t length = 0;

    bool operator==(const ThinRange&) const = default;
};

struct ThinBlock {
    std::int64_t root = kNoOffset;       // the SIGNATURE block: physical
    std::vector<ThinRange> map;          // by logical offset
    std::vector<std::string> dropped;    // directories, sorted by their bytes

    // The range holding the logical `offset`, or nullptr if it isn't mapped.
    const ThinRange* range_of(std::int64_t offset) const noexcept;

    // Whether `path` was dropped, or is below a directory that was.
    bool drops(std::string_view path) const;

    bool operator==(const ThinBlock&) const = default;
};

// Whether `path` is one of `directories`, sorted by their bytes, or below one.
bool is_at_or_below(std::span<const std::string> directories, std::string_view path);

// A THIN block's payload.
Bytes encode_thin(const ThinBlock& thin);

// Throws FormatError if the payload breaks any of §5.7's rules that can be
// checked without the rest of the archive.
ThinBlock decode_thin(ByteView payload);

} // namespace zar
