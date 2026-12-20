// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Kevin H. Patterson
//
// Thin archives (FORMAT.md §5.7): the THIN block, what a reader accepts and
// refuses, and making, merging, and planning them.
#include "check.hpp"
#include "util.hpp"

#include "zar/fields.hpp"
#include "zar/index.hpp"
#include "zar/thin.hpp"

#include <functional>
#include <limits>

using namespace zar;
using namespace zar::test;

namespace {

constexpr auto kMaxOffset = std::numeric_limits<std::int64_t>::max();
constexpr auto kMinOffset = std::numeric_limits<std::int64_t>::min();

ThinBlock sample_thin()
{
    return {-96, {{-512, -300, 100}, {0, 0, 64}, {1024, 64, 4096}}, {"b/arch_A", "b/arch_B", "caf\xe9"}};
}

// decode_thin() of the sample, changed.
ThinBlock decoded(const std::function<void(ThinBlock&)>& change)
{
    auto thin = sample_thin();
    change(thin);
    return decode_thin(encode_thin(thin));
}

} // namespace

TEST(thin_block_round_trip)
{
    CHECK(decode_thin(encode_thin(sample_thin())) == sample_thin());

    // Unknown fields are skipped.
    auto payload = encode_thin(sample_thin());
    FieldWriter(payload).bytes(0x55, std::string_view("later"));
    CHECK(decode_thin(payload) == sample_thin());
}

TEST(thin_block_maps_offsets)
{
    const auto thin = sample_thin();
    CHECK(thin.range_of(-512) == &thin.map[0]);
    CHECK(thin.range_of(-413) == &thin.map[0]);
    CHECK(!thin.range_of(-412));
    CHECK(!thin.range_of(-513));
    CHECK(thin.range_of(0) == &thin.map[1]);
    CHECK(!thin.range_of(64));
    CHECK(thin.range_of(5119) == &thin.map[2]);
    CHECK(!thin.range_of(5120));
    CHECK(!thin.range_of(kMaxOffset) && !thin.range_of(kMinOffset));

    CHECK(thin.drops("b/arch_A") && thin.drops("b/arch_A/lib/x") && thin.drops("caf\xe9/x"));
    CHECK(!thin.drops("b") && !thin.drops("b/arch_AB") && !thin.drops("arch_A") && !thin.drops("b/arch"));
}

TEST(thin_block_rejects_malformed)
{
    CHECK(decoded([](ThinBlock&) {}) == sample_thin());
    const auto with_map = [](std::vector<ThinRange> map) { return decoded([&](ThinBlock& t) { t.map = map; }); };
    const auto dropping = [](std::vector<std::string> d) { return decoded([&](ThinBlock& t) { t.dropped = d; }); };

    CHECK_THROWS_WITH(with_map({{0, 0, 0}}), "empty range");
    CHECK_THROWS_WITH(with_map({{64, 0, 32}, {0, 64, 32}}), "out of order");
    CHECK_THROWS_WITH(with_map({{0, 0, 65}, {64, 128, 32}}), "overlaps");
    CHECK_THROWS_WITH(with_map({{0, 100, 64}, {64, 50, 51}}), "overlaps itself");
    CHECK_THROWS_WITH(with_map({{kMaxOffset - 10, 0, 11 + 1}}), "too long");
    CHECK_THROWS_WITH(with_map({{0, kMaxOffset - 10, 12}}), "too long");
    CHECK_THROWS_WITH(with_map({{-64, -64, std::numeric_limits<std::uint64_t>::max()}}), "too long");
    // As far as it goes: from one end of the offsets to the other.
    CHECK(with_map({{kMinOffset, kMinOffset, std::numeric_limits<std::uint64_t>::max()}}).map.size() == 1);
    // Physical order may differ from logical.
    CHECK(with_map({{0, 64, 64}, {64, 0, 64}}).map.size() == 2);

    CHECK_THROWS_WITH(dropping({}), "doesn't drop anything");
    CHECK_THROWS_WITH(dropping({"/abs"}), "invalid path");
    CHECK_THROWS_WITH(dropping({"a/../b"}), "invalid path");
    CHECK_THROWS_WITH(dropping({"b", "a"}), "out of order");
    CHECK_THROWS_WITH(dropping({"a", "a"}), "out of order");
    CHECK_THROWS_WITH(dropping({"a", "a-b", "a/b"}), "twice");

    // Fields: version, missing, repeated, and of the wrong size.
    CHECK_THROWS_WITH(decode_thin({}), "version");
    auto payload = encode_thin(sample_thin());
    payload[0] = 2;
    CHECK_THROWS_WITH(decode_thin(payload), "version");
    const auto whole = encode_thin(sample_thin());
    CHECK_THROWS_WITH(decode_thin(ByteView(whole).first(1)), "lacks a required field");
    CHECK_THROWS_WITH(decode_thin(ByteView(whole).first(11)), "lacks a required field");
    CHECK_THROWS(decode_thin(ByteView(whole).first(whole.size() - 1)));
    auto repeated = whole;
    FieldWriter(repeated).fixed(0x01, std::uint64_t{0});
    CHECK_THROWS_WITH(decode_thin(repeated), "repeats a field");
    Bytes uneven{1};
    FieldWriter(uneven).bytes(0x02, std::string_view("not 24 bytes"));
    CHECK_THROWS_WITH(decode_thin(uneven), "whole number of ranges");
    Bytes overrun{1};
    FieldWriter(overrun).bytes(0x03, std::string_view("\x09" "a"));
    CHECK_THROWS_WITH(decode_thin(overrun), "overruns");
}

TEST(only_directories_marked_exactly_are_droppable)
{
    const auto marked = [](EntryType type, Bytes value) {
        Bytes body;
        FieldWriter field(body);
        field.bytes(Tag::Path, std::string_view("a"));
        field.bytes(Tag::Droppable, ByteView(value));
        Bytes index{static_cast<std::uint8_t>(type), 0};
        append_varint(index, body.size());
        index.insert(index.end(), body.begin(), body.end());
        return decode_index(index).at(0).droppable;
    };
    CHECK(marked(EntryType::Dir, {1}));
    CHECK(!marked(EntryType::Dir, {0}));
    CHECK(!marked(EntryType::Dir, {3}));
    CHECK(!marked(EntryType::Dir, {1, 0}));
    CHECK(!marked(EntryType::Dir, {}));
    CHECK(!marked(EntryType::File, {1}));
    CHECK(!marked(EntryType::Symlink, {1}));

    Entry dir;
    dir.type = EntryType::Dir;
    dir.path = "a";
    dir.droppable = true;
    Bytes index;
    encode_entry(index, dir);
    CHECK(decode_index(index).at(0) == dir);
}
