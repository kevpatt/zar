// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Kevin H. Patterson

#include "zar/thin.hpp"

#include "zar/fields.hpp"
#include "zar/names.hpp"

#include <algorithm>
#include <limits>
#include <set>

namespace zar {
namespace {

constexpr std::uint8_t kVersion = 1;
constexpr std::size_t kRangeSize = 24;

enum class ThinTag : std::uint64_t {
    Root = 0x01,
    Map = 0x02,
    Dropped = 0x03,
};

// `start + length`, which must not overflow.
std::int64_t end_of(std::int64_t start, std::uint64_t length)
{
    constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
    // The room above `start`, as unsigned arithmetic: it may exceed kMax.
    const auto room = static_cast<std::uint64_t>(kMax) - static_cast<std::uint64_t>(start);
    if (length > room)
        throw FormatError("thin archive's map has a range that is too long");
    return static_cast<std::int64_t>(static_cast<std::uint64_t>(start) + length);
}

std::vector<ThinRange> decode_map(ByteView value)
{
    if (value.size() % kRangeSize != 0)
        throw FormatError("thin archive's map is not a whole number of ranges");
    std::vector<ThinRange> map;
    map.reserve(value.size() / kRangeSize);
    for (std::size_t i = 0; i < value.size(); i += kRangeSize)
        map.push_back({static_cast<std::int64_t>(load_le<std::uint64_t>(&value[i])),
                       static_cast<std::int64_t>(load_le<std::uint64_t>(&value[i + 8])),
                       load_le<std::uint64_t>(&value[i + 16])});

    for (std::size_t i = 0; i < map.size(); ++i) {
        if (map[i].length == 0)
            throw FormatError("thin archive's map has an empty range");
        (void)end_of(map[i].logical, map[i].length);
        (void)end_of(map[i].physical, map[i].length);
        if (i > 0 && map[i].logical < end_of(map[i - 1].logical, map[i - 1].length))
            throw FormatError("thin archive's map is out of order or overlaps");
    }
    auto physical = map;
    std::ranges::sort(physical, {}, &ThinRange::physical);
    for (std::size_t i = 1; i < physical.size(); ++i)
        if (physical[i].physical < end_of(physical[i - 1].physical, physical[i - 1].length))
            throw FormatError("thin archive's map overlaps itself");
    return map;
}

std::vector<std::string> decode_dropped(ByteView value)
{
    std::vector<std::string> dropped;
    while (!value.empty()) {
        const auto length = read_varint(value);
        if (length > value.size())
            throw FormatError("thin archive's list of dropped directories overruns its end");
        auto path = as_string(value.first(static_cast<std::size_t>(length)));
        value = value.subspan(static_cast<std::size_t>(length));
        if (!is_valid_archive_path(path))
            throw FormatError("thin archive drops an invalid path");
        if (!dropped.empty() && path <= dropped.back())
            throw FormatError("thin archive's dropped directories are out of order");
        if (is_at_or_below(dropped, path))
            throw FormatError("thin archive drops a directory twice");
        dropped.push_back(std::move(path));
    }
    if (dropped.empty())
        throw FormatError("thin archive doesn't drop anything");
    return dropped;
}

} // namespace

const ThinRange* ThinBlock::range_of(std::int64_t offset) const noexcept
{
    // The last range that starts at or before it.
    auto it = std::ranges::upper_bound(map, offset, {}, &ThinRange::logical);
    if (it == map.begin())
        return nullptr;
    --it;
    const auto into = static_cast<std::uint64_t>(offset) - static_cast<std::uint64_t>(it->logical);
    return into < it->length ? &*it : nullptr;
}

bool ThinBlock::drops(std::string_view path) const
{
    return is_at_or_below(dropped, path);
}

bool is_at_or_below(std::span<const std::string> directories, std::string_view path)
{
    for (auto dir = path; !dir.empty(); dir = parent_path(dir))
        if (std::ranges::binary_search(directories, dir, {}, [](const auto& s) { return std::string_view(s); }))
            return true;
    return false;
}

Bytes encode_thin(const ThinBlock& thin)
{
    Bytes payload{kVersion};
    FieldWriter field(payload);
    field.fixed(ThinTag::Root, static_cast<std::uint64_t>(thin.root));

    Bytes map;
    map.reserve(thin.map.size() * kRangeSize);
    for (const auto& range : thin.map) {
        append_le(map, static_cast<std::uint64_t>(range.logical));
        append_le(map, static_cast<std::uint64_t>(range.physical));
        append_le(map, range.length);
    }
    field.bytes(ThinTag::Map, ByteView(map));

    Bytes dropped;
    for (const auto& path : thin.dropped) {
        append_varint(dropped, path.size());
        dropped.insert(dropped.end(), path.begin(), path.end());
    }
    field.bytes(ThinTag::Dropped, ByteView(dropped));
    return payload;
}

ThinBlock decode_thin(ByteView payload)
{
    if (payload.empty() || payload[0] != kVersion)
        throw FormatError("unsupported thin archive version");
    payload = payload.subspan(1);

    ThinBlock thin;
    std::set<std::uint64_t> seen;
    while (!payload.empty()) {
        const auto [tag, value] = read_field(payload, "thin block");
        if (!seen.insert(tag).second)
            throw FormatError("thin block repeats a field");
        switch (static_cast<ThinTag>(tag)) {
        case ThinTag::Root: thin.root = as_offset(value); break;
        case ThinTag::Map: thin.map = decode_map(value); break;
        case ThinTag::Dropped: thin.dropped = decode_dropped(value); break;
        default: break;    // unknown: skipped
        }
    }
    for (const auto tag : {ThinTag::Root, ThinTag::Map, ThinTag::Dropped})
        if (!seen.contains(static_cast<std::uint64_t>(tag)))
            throw FormatError("thin block lacks a required field");
    return thin;
}

} // namespace zar
