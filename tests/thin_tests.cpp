// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Kevin H. Patterson
//
// Thin archives (FORMAT.md §5.7): the THIN block, what a reader accepts and
// refuses, and making, merging, and planning them.
#include "check.hpp"
#include "util.hpp"

#include "zar/archive_reader.hpp"
#include "zar/archive_writer.hpp"
#include "zar/crc32c.hpp"
#include "zar/extractor.hpp"
#include "zar/fields.hpp"
#include "zar/index.hpp"
#include "zar/posix.hpp"
#include "zar/signature.hpp"
#include "zar/thin.hpp"
#include "zar/thread_pool.hpp"

#include <algorithm>
#include <functional>
#include <limits>
#include <map>
#include <type_traits>
#include <unistd.h>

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

// ---- reading ----------------------------------------------------------------
//
// Archives made by hand, block by block, so that what the reader refuses can
// be made as easily as what it accepts.

namespace {

SecretKey test_key(std::uint8_t n)
{
    std::array<std::uint8_t, 32> seed{};
    seed.fill(n);
    return SecretKey::from_seed(seed);
}

struct Block {
    BlockType type;
    Bytes payload;
};

// The blocks of a source archive, at the logical offsets its index uses.
struct Source {
    std::map<std::int64_t, Block> blocks;
    std::int64_t next = -10'000;    // where the next goes; negative, as in a head
    std::vector<Entry> entries;

    std::int64_t add(BlockType type, Bytes payload)
    {
        const auto at = next;
        next += 32 + static_cast<std::int64_t>((payload.size() + 7) / 8 * 8);
        blocks[at] = {type, std::move(payload)};
        return at;
    }

    Entry& entry(EntryType type, std::string path)
    {
        entries.push_back({});
        entries.back().type = type;
        entries.back().path = std::move(path);
        return entries.back();
    }

    Entry& dir(std::string path, bool droppable = false)
    {
        auto& e = entry(EntryType::Dir, std::move(path));
        e.droppable = droppable;
        return e;
    }

    // A file whose chunks are these; equal ones share a block.
    Entry& file(std::string path, const std::vector<std::string>& chunks)
    {
        auto& e = entry(EntryType::File, std::move(path));
        std::uint64_t size = 0;
        for (const auto& chunk : chunks) {
            size += chunk.size();
            auto it = std::ranges::find_if(blocks, [&](const auto& b) {
                return b.second.type == BlockType::DataRaw && b.second.payload == text(chunk);
            });
            e.chunks.push_back(it != blocks.end() ? it->first : add(BlockType::DataRaw, text(chunk)));
            e.chunk_hashes.push_back(block_hash(BlockType::DataRaw, text(chunk)));
        }
        if (size)
            e.size = size;
        if (chunks.size() > 1)
            e.chunk_size = chunks.front().size();
        return e;
    }
};

Bytes index_of(const std::vector<Entry>& entries)
{
    Bytes index;
    for (const auto& e : entries)
        encode_entry(index, e);
    return index;
}

// What to do differently from a good thin copy.
struct Wrong {
    std::set<std::int64_t> lacking{};                          // blocks to leave out
    std::function<void(ThinBlock&)> thin{};                    // change the THIN block
    std::function<void(std::int64_t, Block&)> block{};         // change blocks
    std::function<void(Bytes&)> index{};                       // change the index after signing
    std::uint8_t key = 1;
};

// Writes a thin archive of `source` without `dropped`, with every block
// nothing else needs left out. Each block is a range of its own.
fs::path write_thin(const fs::path& path, Source source, std::vector<std::string> dropped, const Wrong& wrong = {})
{
    std::ranges::sort(dropped);
    auto index = index_of(source.entries);
    const auto index_at = source.add(BlockType::IndexRaw, index);
    SignedRoot statement;
    statement.root = index_at;
    statement.root_hash = block_hash(BlockType::IndexRaw, index);
    if (wrong.index) {
        wrong.index(index);
        source.blocks[index_at].payload = index;
    }

    std::set<std::int64_t> needed{index_at};
    for (const auto& e : source.entries) {
        if (is_at_or_below(dropped, e.path))
            continue;
        needed.insert(e.chunks.begin(), e.chunks.end());
        if (e.dict)
            needed.insert(*e.dict);
        if (e.subindex)
            needed.insert(*e.subindex);
    }

    auto out = Output::create_file(path, true);
    ArchiveWriter writer(out, kAlignLog2Default);
    ThinBlock thin;
    thin.dropped = std::move(dropped);
    for (auto& [at, block] : source.blocks) {
        if (!needed.contains(at) || wrong.lacking.contains(at))
            continue;
        if (wrong.block)
            wrong.block(at, block);
        thin.map.push_back({at, writer.write_block(block.type, block.payload), 32 + block.payload.size()});
    }
    const SecretKey keys[] = {test_key(wrong.key)};
    thin.root = writer.write_block(BlockType::Signature, encode_signature(statement, keys));
    if (wrong.thin)
        wrong.thin(thin);
    writer.finish(BlockType::Thin, encode_thin(thin));
    out.commit();
    return path;
}

std::vector<std::string> paths(const std::vector<Entry>& entries)
{
    std::vector<std::string> out;
    for (const auto& e : entries)
        out.push_back(e.path);
    return out;
}

// Decompresses and checks everything present; returns what went wrong.
std::vector<std::string> test_all(ArchiveReader& reader)
{
    std::vector<std::string> warnings;
    ExtractOptions options;
    options.mode = ExtractMode::Test;
    options.on_warning = [&](std::string_view m) { warnings.emplace_back(m); };
    const auto groups = group_by_directory(reader.entries());
    Extractor extractor(reader, options);
    extractor.prepare(groups);
    for (const auto& group : groups) {
        extractor.enter(group);
        for (const auto* member : group.members)
            extractor.extract(*member);
    }
    extractor.finish();
    return warnings;
}

std::vector<std::string> test_all(const fs::path& path)
{
    auto reader = ArchiveReader::open(path);
    return test_all(reader);
}

bool mentions(const std::vector<std::string>& warnings, std::string_view what)
{
    return std::ranges::any_of(warnings, [&](const std::string& w) { return w.find(what) != std::string::npos; });
}

// A bundle with two slices that share a whole file and part of another, and
// hold everything that has no blocks.
Source bundle()
{
    Source s;
    s.dir("b");
    s.dir("b/arch_A", true);
    s.file("b/arch_A/code", {"code for A"});
    s.file("b/arch_A/empty", {});
    s.dir("b/arch_A/empty-dir");
    s.entry(EntryType::Symlink, "b/arch_A/link").link_target = "code";
    s.file("b/arch_A/part", {"shared!!", "only A"});
    s.file("b/arch_A/same", {"the same in both"});
    s.dir("b/arch_B", true);
    s.file("b/arch_B/code", {"code for B"});
    s.file("b/arch_B/part", {"shared!!", "only B"});
    s.file("b/arch_B/same", {"the same in both"});
    auto& holes = s.file("b/arch_B/holes", {});
    holes.size = 100;
    holes.chunks = {kNoOffset};
    holes.chunk_hashes = {kHoleDigest};
    s.dir("b/empty-dir");
    s.file("b/info", {"common.txt"});
    return s;
}

// Every chunk of `path` in `source`.
std::vector<std::int64_t> chunks_of(const Source& source, std::string_view path)
{
    for (const auto& e : source.entries)
        if (e.path == path)
            return e.chunks;
    throw std::runtime_error("no such entry");
}

} // namespace

TEST(thin_archives_hold_what_was_not_dropped)
{
    TempDir tmp;
    const PublicKey key[] = {test_key(1).public_key()};
    const std::vector<std::string> common{"b", "b/empty-dir", "b/info"};
    const std::vector<std::string> a{"b/arch_A", "b/arch_A/code", "b/arch_A/empty", "b/arch_A/empty-dir",
                                     "b/arch_A/link", "b/arch_A/part", "b/arch_A/same"};
    const std::vector<std::string> b{"b/arch_B", "b/arch_B/code", "b/arch_B/part", "b/arch_B/same", "b/arch_B/holes"};

    for (const auto& [drop, kept, gone] : {std::tuple{"b/arch_A", b, a}, std::tuple{"b/arch_B", a, b}}) {
        const auto path = write_thin(tmp.path() / "t.zar", bundle(), {drop});
        auto reader = ArchiveReader::open(path);
        CHECK(reader.signed_by(key).has_value());
        CHECK(reader.thin() && reader.thin()->dropped == std::vector<std::string>{drop});
        auto expected = common;
        expected.insert(expected.end(), kept.begin(), kept.end());
        auto present = paths(reader.entries());
        std::ranges::sort(expected);
        std::ranges::sort(present);
        CHECK(present == expected);
        CHECK(paths(reader.absent_entries()) == gone);
        CHECK(test_all(reader).empty());

        // Asked for anyway: a block that's gone, and one the other slice shares.
        for (const auto& e : reader.absent_entries()) {
            if (e.path.ends_with("/code"))
                CHECK_THROWS_WITH(reader.chunk(e, 0, 10, true), "isn't in this thin copy");
            if (e.path.ends_with("/same"))
                CHECK(reader.chunk(e, 0, 16, true) == text("the same in both"));
        }
    }

    const auto neither = write_thin(tmp.path() / "n.zar", bundle(), {"b/arch_A", "b/arch_B"});
    CHECK(paths(ArchiveReader::open(neither).entries()) == common);
    CHECK(test_all(neither).empty());

    // A full archive is as before, whatever its marks.
    auto out = Output::create_file(tmp.path() / "full.zar", true);
    ArchiveWriter writer(out, kAlignLog2Default);
    writer.finish(BlockType::IndexRaw, index_of({bundle().entries[0], bundle().entries[1]}));
    out.commit();
    const auto full = ArchiveReader::open(tmp.path() / "full.zar");
    CHECK(!full.thin() && full.entries().size() == 2 && full.entries()[1].droppable && full.absent_entries().empty());
}

TEST(thin_archives_may_lack_only_what_is_allowed)
{
    TempDir tmp;
    const auto path = tmp.path() / "t.zar";
    const auto open = [&] { return ArchiveReader::open(path); };
    const auto refused = [&](const Source& source, const std::vector<std::string>& dropped, const Wrong& wrong = {}) {
        write_thin(path, source, dropped, wrong);
        try {
            (void)open();
        } catch (const ThinRuleError&) {
            return true;
        }
        return false;
    };
    const auto source = bundle();

    // Not taken for damage, which would send the reader to the trailer's root.
    CHECK(!(std::is_base_of_v<FormatError, ThinRuleError>));
    CHECK(!refused(source, {"b/arch_A"}));
    CHECK(refused(source, {"b/empty-dir"}));                    // not marked
    CHECK(refused(source, {"b/info"}));                         // a file
    CHECK(refused(source, {"b"}));                              // above the marks
    CHECK(refused(source, {"b/arch_A/code"}));                  // part of a slice
    CHECK(refused(source, {"b/arch_A/empty-dir"}));
    CHECK(refused(source, {"b/arch_C"}));                       // not there at all
    CHECK(refused(source, {"b/arch_A", "b/info"}));             // one allowed, one not

    // As anything signed before this existed.
    auto unmarked = source;
    for (auto& e : unmarked.entries)
        e.droppable = false;
    CHECK(refused(unmarked, {"b/arch_A"}));

    // A mark on a file allows nothing, even as bytes in the index.
    Source marked_file;
    marked_file.file("f", {"data"}).droppable = true;
    marked_file.file("g", {"more"});
    CHECK(refused(marked_file, {"f"}));

    // Blocks missing from what's said to be there.
    for (const auto* file : {"b/arch_B/code", "b/arch_B/same", "b/info"})
        CHECK(refused(source, {"b/arch_A"}, {.lacking = {chunks_of(source, file)[0]}}));
    CHECK(refused(source, {"b/arch_A"}, {.lacking = {chunks_of(source, "b/arch_B/part")[1]}}));
}

TEST(thin_archives_need_their_dictionaries_and_sub_indexes)
{
    TempDir tmp;
    const auto path = tmp.path() / "t.zar";

    Source source;
    const auto dict = text("not really a dictionary");
    const auto dict_at = source.add(BlockType::ZstdDict, dict);
    auto& with_dict = source.file("f", {"data"});
    with_dict.dict = dict_at;
    with_dict.dict_hash = block_hash(BlockType::ZstdDict, dict);
    // d/ has its own index, which has a slice with one of its own too.
    const auto sub = [&](const std::string& name, const std::vector<Entry>& entries) {
        const auto index = index_of(entries);
        auto& dir = source.dir(name, name == "arch_A");
        dir.subindex = source.add(BlockType::IndexRaw, index);
        dir.subindex_hash = block_hash(BlockType::IndexRaw, index);
        return dir;
    };
    source.file("x", {"in the slice"});
    auto x = source.entries.back();
    source.entries.pop_back();
    auto slice = sub("arch_A", {x});
    source.entries.pop_back();
    source.file("y", {"beside it"});
    auto y = source.entries.back();
    source.entries.pop_back();
    const auto d = sub("d", {slice, y});

    // write_thin() sees only the root's entries, so it's told of the rest.
    const std::set<std::int64_t> slice_only{*slice.subindex, x.chunks[0]};
    const auto write = [&](std::set<std::int64_t> lacking, std::vector<std::string> dropped) {
        auto all = source;
        auto& root = all.file("keep", {});
        for (const auto& [at, block] : all.blocks)
            if (block.type == BlockType::DataRaw || at == *slice.subindex) {
                root.chunks.push_back(at);
                root.chunk_hashes.push_back(block_hash(block.type, block.payload));
            }
        if (!lacking.empty())    // then those can't be wanted by "keep"
            std::erase_if(root.chunks, [&](std::int64_t at) { return lacking.contains(at); });
        root.chunk_hashes.resize(root.chunks.size());
        write_thin(path, all, std::move(dropped), {.lacking = std::move(lacking)});
    };

    write(slice_only, {"d/arch_A"});
    {
        const auto reader = ArchiveReader::open(path);
        CHECK(paths(reader.entries()) == (std::vector<std::string>{"f", "d", "d/y", "keep"}));
        CHECK(paths(reader.absent_entries()) == std::vector<std::string>{"d/arch_A"});    // the rest went with its index
    }
    const auto check_refused = [&](std::set<std::int64_t> lacking) {
        lacking.insert(slice_only.begin(), slice_only.end());
        write(lacking, {"d/arch_A"});
        bool refused = false;
        try {
            (void)ArchiveReader::open(path);
        } catch (const ThinRuleError&) {
            refused = true;
        }
        CHECK(refused);
    };
    check_refused({dict_at});
    check_refused({*d.subindex});
    check_refused({y.chunks[0]});
}

// Dropping a directory can't bring back what its index had replaced, and the
// last entry for a directory is the one whose mark counts.
TEST(thin_archives_go_by_the_last_entry)
{
    TempDir tmp;
    const auto path = tmp.path() / "t.zar";
    Source source;
    source.file("s/old", {"stale"});
    source.dir("s", true);
    source.file("keep", {"kept"});
    write_thin(path, source, {"s"});
    CHECK(paths(ArchiveReader::open(path).entries()) == std::vector<std::string>{"keep"});

    source.dir("s", false);    // and now it may not be dropped
    write_thin(path, source, {"s"});
    CHECK_THROWS_WITH(ArchiveReader::open(path), "doesn't allow");

    // A replaced entry has to be complete too.
    Source twice;
    twice.dir("s", true);
    const auto first = twice.file("f", {"first"}).chunks[0];
    twice.file("f", {"second"});
    write_thin(path, twice, {"s"});
    const auto reader = ArchiveReader::open(path);
    CHECK(reader.entries().size() == 1 && reader.replaced_entries().size() == 1);
    write_thin(path, twice, {"s"}, {.lacking = {first}});
    CHECK_THROWS_WITH(ArchiveReader::open(path), "f is incomplete");
}

TEST(thin_archives_cannot_pass_off_other_content)
{
    TempDir tmp;
    const auto path = tmp.path() / "t.zar";
    const PublicKey key[] = {test_key(1).public_key()};
    const auto source = bundle();
    const auto info = chunks_of(source, "b/info")[0];
    const auto code = chunks_of(source, "b/arch_B/code")[0];

    // A changed block, or one from elsewhere, with every CRC right.
    write_thin(path, source, {"b/arch_A"}, {.block = [&](std::int64_t at, Block& block) {
                   if (at == info)
                       block.payload = text("hacked");
               }});
    CHECK(ArchiveReader::open(path).signed_by(key).has_value());
    CHECK(mentions(test_all(path), "b/info") && mentions(test_all(path), "fails its hash"));

    // Two blocks' places exchanged in the map.
    write_thin(path, source, {"b/arch_A"}, {.thin = [&](ThinBlock& thin) {
                   const auto range = [&](std::int64_t at) { return std::ranges::find(thin.map, at, &ThinRange::logical); };
                   std::swap(range(info)->physical, range(code)->physical);
               }});
    CHECK(mentions(test_all(path), "b/info") && mentions(test_all(path), "fails its hash"));

    // A mark added to the index after it was signed.
    auto marked = source;
    marked.entries.back().type = EntryType::Dir;
    write_thin(path, source, {"b/arch_A"}, {.index = [&](Bytes& index) { index = index_of(marked.entries); }});
    CHECK_THROWS_WITH(ArchiveReader::open(path), "fails its hash");

    // Someone else's signature.
    write_thin(path, source, {"b/arch_A"}, {.key = 2});
    CHECK(!ArchiveReader::open(path).signed_by(key));
}

TEST(thin_archives_must_be_well_formed)
{
    TempDir tmp;
    const auto path = tmp.path() / "t.zar";
    const auto source = bundle();
    const auto info = chunks_of(source, "b/info")[0];
    const auto with = [&](const std::function<void(ThinBlock&)>& change) {
        write_thin(path, source, {"b/arch_A"}, {.thin = change});
        return ArchiveReader::open(path);
    };
    const auto last = [](ThinBlock& thin) -> ThinRange& { return thin.map.back(); };    // the root index

    CHECK(with([](ThinBlock&) {}).thin().has_value());
    // The root must be a signature, wherever it's said to be.
    CHECK_THROWS_WITH(with([&](ThinBlock& t) { t.root = last(t).physical; }), "doesn't name a signature");
    CHECK_THROWS(with([&](ThinBlock& t) { t.root += 8; }));
    CHECK_THROWS_WITH(with([&](ThinBlock& t) { t.map.pop_back(); }), "lacks its root index");
    // Ranges within the archive, past its header.
    CHECK_THROWS_WITH(with([&](ThinBlock& t) { last(t).length = 1 << 20; }), "leads outside");
    CHECK_THROWS_WITH(with([&](ThinBlock& t) { t.map.front() = {t.map.front().logical, 0, 8}; }), "leads outside");
    CHECK_THROWS(with([&](ThinBlock& t) { t.map.front().physical = -4096; }));
    // A block cut short is damage, found when it's read.
    for (const std::uint64_t length : {33u, 31u, 1u}) {
        with([&](ThinBlock& t) { std::ranges::find(t.map, info, &ThinRange::logical)->length = length; });
        CHECK(mentions(test_all(path), "runs past the end of what this thin copy kept"));
    }
}
