// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Kevin H. Patterson
//
// Bundles with slices, as zar --slices writes them, and thin copies of them:
// made, made again, merged, and fetched in pieces.
#include "check.hpp"
#include "util.hpp"

#include "zar/archive_reader.hpp"
#include "zar/archive_writer.hpp"
#include "zar/crc32c.hpp"
#include "zar/creator.hpp"
#include "zar/editor.hpp"
#include "zar/extractor.hpp"
#include "zar/posix.hpp"
#include "zar/thinner.hpp"
#include "zar/thread_pool.hpp"

#include <algorithm>
#include <fcntl.h>
#include <map>
#include <set>
#include <unistd.h>
#include <zstd.h>

using namespace zar;
using namespace zar::test;

namespace {

SecretKey test_key(std::uint8_t n)
{
    std::array<std::uint8_t, 32> seed{};
    seed.fill(n);
    return SecretKey::from_seed(seed);
}

const std::vector<PublicKey>& publisher()
{
    static const std::vector<PublicKey> keys{test_key(1).public_key()};
    return keys;
}

// A bundle for three machines, with a library that has builds for two. The
// builds share a file, and part of another, and have everything that has no
// blocks; text to train a dictionary on is spread over it all.
fs::path make_bundle(const fs::path& dir)
{
    const auto b = dir / "b";
    write_file(b / "info.cfg", text("name = bundle"));
    write_file(b / "zz-last", random_bytes(30'000, 9));
    fs::create_directories(b / "empty");
    const auto common_part = random_bytes(16'384, 50);
    unsigned seed = 1;
    for (const auto* slice : {"arch_A", "arch_B", "arch_C", "lib/x.lib/arch_A", "lib/x.lib/arch_C"}) {
        const auto at = b / slice;
        write_file(at / "code", random_bytes(40'000 + seed * 1000, seed));
        auto part = common_part;
        const auto own = random_bytes(5'000, 100 + seed);
        part.insert(part.end(), own.begin(), own.end());
        write_file(at / "part", part);
        write_file(at / "same", random_bytes(9'000, 60));
        write_file(at / "none", {});
        fs::create_directories(at / "arch_inner/deep");
        fs::create_symlink("code", at / "link");
        for (int i = 0; i < 12; ++i)
            write_file(at / ("text" + std::to_string(i)),
                       text("struct record_" + std::to_string(seed * 100 + static_cast<unsigned>(i)) +
                            " { int id; char name[32]; double value; };\n"));
        // Last, and much smaller compressed: its end can't be told from its size.
        Bytes words;
        while (words.size() < 12'000) {
            const auto line = text("some words for number " + std::to_string(seed) + ", repeated\n");
            words.insert(words.end(), line.begin(), line.end());
        }
        write_file(at / "words", words);
        ++seed;
    }
    return b;
}

const std::vector<std::string> kSlices{"b/arch_A", "b/arch_B", "b/arch_C", "b/lib/x.lib/arch_A", "b/lib/x.lib/arch_C"};

CreateOptions bundle_options()
{
    CreateOptions options;
    options.slices = {"arch_*"};
    options.sign.push_back(test_key(1));
    options.sequence = 7;
    options.sign_time = 1'800'000'000;
    options.chunk_size = 16'384;
    options.mtime = 1'700'000'000;
    return options;
}

fs::path archive(const fs::path& path, const fs::path& input, const CreateOptions& options)
{
    auto out = Output::create_file(path, true);
    create_archive(out, std::vector{input}, options);
    out.commit();
    return path;
}

fs::path thin(const fs::path& path, const fs::path& source, const std::vector<std::string>& dropped)
{
    const auto reader = ArchiveReader::open(source);
    auto out = Output::create_file(path, true);
    write_thin(out, reader, dropped);
    out.commit();
    return path;
}

// Extracts everything into memory, through the reader that's being tested:
// path -> contents, with what isn't a file described.
std::map<std::string, Bytes> contents(const ArchiveReader& reader)
{
    std::map<std::string, Bytes> all;
    for (const auto& e : reader.entries()) {
        auto& content = all[e.path];
        if (e.type == EntryType::Dir)
            content = text("<dir>");
        if (e.type == EntryType::Symlink)
            content = text("-> " + *e.link_target);
        const auto lengths = ArchiveReader::chunk_lengths(e);
        for (std::size_t i = 0; i < lengths.size(); ++i) {
            const auto chunk = reader.chunk(e, i, lengths[i], true);
            content.insert(content.end(), chunk.begin(), chunk.end());
        }
    }
    return all;
}

// `full`, without what is at or below `dropped`.
std::map<std::string, Bytes> without(std::map<std::string, Bytes> full, const std::vector<std::string>& dropped)
{
    std::erase_if(full, [&](const auto& item) {
        return std::ranges::any_of(dropped, [&](const std::string& d) {
            return item.first == d || item.first.starts_with(d + '/');
        });
    });
    return full;
}

std::string slice_of(const std::string& path)
{
    for (const auto& s : kSlices)
        if (path == s || path.starts_with(s + '/'))
            return s;
    return "";
}

// Checks that the archive has the slices' marks and layout.
void check_layout(const fs::path& path)
{
    const auto reader = ArchiveReader::open(path);
    std::vector<std::string> marked;
    std::map<std::int64_t, std::set<std::string>> users;
    for (const auto& e : reader.entries()) {
        if (e.droppable)
            marked.push_back(e.path);
        for (const auto chunk : e.chunks)
            users[chunk].insert(slice_of(e.path));
    }
    CHECK(marked == kSlices);

    // In order of offset: common, shared, then each slice in turn.
    std::vector<std::string> regions;
    for (const auto& [offset, who] : users) {
        const auto region = who.contains("") ? std::string("common") : who.size() > 1 ? "shared" : *who.begin();
        if (regions.empty() || regions.back() != region)
            regions.push_back(region);
    }
    std::vector<std::string> expected{"common", "shared"};
    expected.insert(expected.end(), kSlices.begin(), kSlices.end());
    CHECK(regions == expected);
    CHECK(reader.header().index_offset < 0);
}

void check_reads_from_a_pipe(const fs::path& path)
{
    const auto bytes = read_file(path);
    int fds[2];
    CHECK(::pipe(fds) == 0);
    JoiningThread feeder([&, fd = fds[1]] {
        try {
            write_all(fd, bytes, "pipe");
        } catch (const std::exception&) {
        }
        ::close(fd);
    });
    {
        auto reader = ArchiveReader::open_stream(fds[0], "pipe");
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
        CHECK(extractor.finish().files > 0);
        CHECK(warnings.empty());
        CHECK(reader.signed_by(publisher()).has_value());
    }
    Bytes rest(65536);
    while (::read(fds[0], rest.data(), rest.size()) > 0) {
    }
    feeder.join();
    ::close(fds[0]);
}

// Options that change what a bundle is made of.
std::vector<CreateOptions> variants()
{
    std::vector<CreateOptions> all(5, bundle_options());
    all[1].align_log2 = 12;
    all[2].align_log2 = 0;
    all[2].dict_size = 4096;
    all[3].contiguous_limit = 1 << 20;
    all[3].align_log2 = 5;
    all[4].dict_size = 8192;
    all[4].align_log2 = 12;
    return all;
}

// Answers as a web server would: with less, past the end.
std::size_t read_at(std::span<const std::uint8_t> bytes, std::uint64_t position, std::span<std::uint8_t> into)
{
    CHECK(position < bytes.size());
    const auto n = std::min<std::size_t>(into.size(), bytes.size() - position);
    std::copy_n(bytes.begin() + static_cast<std::ptrdiff_t>(position), n, into.begin());
    return n;
}

std::string error_of(const std::function<void()>& f)
{
    try {
        f();
    } catch (const std::exception& e) {
        return e.what();
    }
    return {};
}

} // namespace

TEST(slices_are_marked_and_each_in_one_piece)
{
    TempDir tmp;
    const auto input = make_bundle(tmp.path());
    for (const auto& options : variants()) {
        const auto path = archive(tmp.path() / "b.zar", input, options);
        check_layout(path);
        check_reads_from_a_pipe(path);

        auto plain = options;    // the same contents as without slices
        plain.slices.clear();
        const auto other = archive(tmp.path() / "plain.zar", input, plain);
        CHECK(contents(ArchiveReader::open(path)) == contents(ArchiveReader::open(other)));
        const auto unmarked = ArchiveReader::open(other);
        for (const auto& e : unmarked.entries())
            CHECK(!e.droppable);
    }

    // Nothing matches: worth a warning, since nothing can then be left out.
    auto options = bundle_options();
    options.slices = {"build_*"};
    std::vector<std::string> warnings;
    options.on_warning = [&](std::string_view m) { warnings.emplace_back(m); };
    archive(tmp.path() / "n.zar", input, options);
    CHECK(warnings.size() == 1 && warnings[0].find("--slices") != std::string::npos);
    options.sign.clear();
    options.solid_limit = 1 << 30;
    CHECK_THROWS_WITH(archive(tmp.path() / "s.zar", input, options), "solid");
}

TEST(rezar_keeps_and_makes_slices)
{
    TempDir tmp;
    const auto input = make_bundle(tmp.path());
    const auto rebuild = [&](const fs::path& from, CreateOptions options) {
        const auto source = ArchiveReader::open(from);
        options.head_index = true;
        options.sign.push_back(test_key(1));
        const auto plan = plan_edit(source.entries(), {.add = {"b/new"}});
        auto out = Output::create_file(tmp.path() / "r.zar", true);
        rebuild_archive(out, source, plan.keep, plan.additions, tmp.path(), options);
        out.commit();
        return tmp.path() / "r.zar";
    };
    write_file(input / "new", random_bytes(100, 3));
    auto options = bundle_options();
    const auto bundle = tmp.path() / "b.zar";
    fs::rename(input / "new", tmp.path() / "new");
    archive(bundle, input, options);
    options.slices.clear();
    const auto plain = archive(tmp.path() / "plain.zar", input, options);
    fs::rename(tmp.path() / "new", input / "new");

    check_layout(rebuild(bundle, {}));        // marked already
    CreateOptions slicing;
    slicing.slices = {"arch_*"};
    check_layout(rebuild(plain, slicing));    // marked now
    const auto unmarked = ArchiveReader::open(rebuild(plain, {}));
    CHECK(std::ranges::none_of(unmarked.entries(), &Entry::droppable));
}

TEST(bundles_are_reproducible)
{
    TempDir tmp;
    const auto input = make_bundle(tmp.path());
    for (auto options : variants()) {
        options.threads = 1;
        const auto once = read_file(archive(tmp.path() / "1.zar", input, options));
        // Again, with other threads and times, and from another place.
        fs::last_write_time(input / "info.cfg", fs::file_time_type::clock::now() + std::chrono::hours(3));
        options.threads = 7;
        CHECK(read_file(archive(tmp.path() / "2.zar", input, options)) == once);
    }
}

TEST(thin_copies_have_the_rest_and_the_signature)
{
    TempDir tmp;
    const auto input = make_bundle(tmp.path());
    const std::vector<std::vector<std::string>> drops{
        {"b/arch_A"}, {"b/arch_B", "b/arch_C"}, {"b/arch_A", "b/arch_C", "b/lib/x.lib/arch_C"}, kSlices};
    for (const auto& options : variants()) {
        const auto path = archive(tmp.path() / "b.zar", input, options);
        const auto full = contents(ArchiveReader::open(path));
        const auto alignment = std::uint64_t{1} << options.align_log2;
        for (const auto& dropped : drops) {
            const auto copy = thin(tmp.path() / "t.zar", path, dropped);
            const auto reader = ArchiveReader::open(copy);
            CHECK(reader.thin() && reader.thin()->dropped == dropped);
            CHECK(reader.signed_by(publisher()).has_value());
            CHECK(reader.signature()->statement.sequence == 7);
            CHECK(contents(reader) == without(full, dropped));
            CHECK(fs::file_size(copy) < fs::file_size(path));
            CHECK(fs::file_size(copy) % alignment == 0);

            // Every payload is as aligned as it was.
            CHECK(reader.header().align_log2 == options.align_log2);
            for (const auto& e : reader.entries())
                for (const auto chunk : e.chunks)
                    CHECK((reader.header().base_offset + static_cast<std::uint64_t>(reader.block_header(chunk).offset) +
                           kHeaderSize) % alignment == 0);
            for (const auto& range : reader.thin()->map)
                CHECK(static_cast<std::uint64_t>(range.physical - range.logical) % alignment == 0);
            check_reads_from_a_pipe(copy);

            // The same again makes the same bytes.
            CHECK(read_file(thin(tmp.path() / "t2.zar", path, dropped)) == read_file(copy));
        }
    }

    // Any signed archive with marks will do, however it's laid out.
    auto options = bundle_options();
    options.slices.clear();
    options.head_index = false;
    const auto plain = archive(tmp.path() / "plain.zar", input, options);
    CHECK_THROWS_WITH((void)choose_dropped(ArchiveReader::open(plain), {.drop = {"b/arch_A"}}), "doesn't allow");
    {
        const auto bundle = archive(tmp.path() / "b.zar", input, bundle_options());
        const auto source = ArchiveReader::open(bundle);
        auto out = Output::create_file(tmp.path() / "tail.zar", true);
        CreateOptions tail;
        tail.sign.push_back(test_key(1));
        rebuild_archive(out, source, source.entries(), {}, tmp.path(), tail);
        out.commit();
        CHECK(ArchiveReader::open(tmp.path() / "tail.zar").header().index_offset > 0);
        const auto copy = thin(tmp.path() / "t.zar", tmp.path() / "tail.zar", {"b/arch_B"});
        CHECK(contents(ArchiveReader::open(copy)) == without(contents(source), {"b/arch_B"}));
        check_reads_from_a_pipe(copy);
    }
}

TEST(thin_copies_can_be_thinned_and_merged)
{
    TempDir tmp;
    const auto input = make_bundle(tmp.path());
    for (const auto& options : variants()) {
        const auto path = archive(tmp.path() / "b.zar", input, options);
        const auto full = contents(ArchiveReader::open(path));
        const std::vector<std::string> both{"b/arch_A", "b/arch_B"};
        const auto direct = read_file(thin(tmp.path() / "ab.zar", path, both));

        // In two steps, or at once.
        thin(tmp.path() / "a.zar", path, {"b/arch_A"});
        CHECK(read_file(thin(tmp.path() / "a-b.zar", tmp.path() / "a.zar", {"b/arch_B"})) == direct);

        const auto merge = [&](const std::vector<fs::path>& paths) {
            std::vector<ArchiveReader> readers;
            std::vector<const ArchiveReader*> pointers;
            for (const auto& p : paths)
                readers.push_back(ArchiveReader::open(p));
            for (const auto& r : readers)
                pointers.push_back(&r);
            auto out = Output::create_file(tmp.path() / "m.zar", true);
            merge_thin(out, pointers);
            out.commit();
            return tmp.path() / "m.zar";
        };
        // Without A, B, and one library, with one without A, B, and C: A and B
        // are in neither.
        const auto no_abc = thin(tmp.path() / "1.zar", path, {"b/arch_A", "b/arch_B", "b/arch_C"});
        const auto no_abl = thin(tmp.path() / "2.zar", path, {"b/arch_A", "b/arch_B", "b/lib/x.lib/arch_A"});
        CHECK(read_file(merge({no_abc, no_abl})) == direct);
        CHECK(read_file(merge({no_abl, no_abc})) == direct);

        // Nothing is missing from both, so it's whole again, and as good as new.
        const auto no_a = thin(tmp.path() / "3.zar", path, {"b/arch_A"});
        const auto no_b = thin(tmp.path() / "4.zar", path, {"b/arch_B"});
        const auto whole = merge({no_a, no_b});
        {
            const auto reader = ArchiveReader::open(whole);
            CHECK(!reader.thin() && reader.signed_by(publisher()).has_value());
            CHECK(contents(reader) == full);
            CHECK(fs::file_size(whole) % (std::uint64_t{1} << options.align_log2) == 0);
        }
        check_reads_from_a_pipe(whole);
        fs::rename(whole, tmp.path() / "whole.zar");
        CHECK(read_file(thin(tmp.path() / "again.zar", tmp.path() / "whole.zar", both)) == direct);
        CHECK(!ArchiveReader::open(merge({path, no_a})).thin());

        // Another release isn't the same archive, whatever they share.
        auto newer = options;
        newer.sequence = 8;
        const auto next = archive(tmp.path() / "next.zar", input, newer);
        CHECK_THROWS_WITH(merge({no_a, next}), "same signed archive");
    }
}

TEST(copying_a_damaged_block_fails)
{
    TempDir tmp;
    const auto path = archive(tmp.path() / "b.zar", make_bundle(tmp.path()), bundle_options());
    const auto reader = ArchiveReader::open(path);
    const auto entry = *std::ranges::find(reader.entries(), "b/arch_B/code", &Entry::path);
    const auto block = reader.block_header(entry.chunks[0]);
    auto payload = reader.payload(block);
    payload[5] ^= 1;
    auto changed = block;
    changed.payload_crc = crc32c(payload);    // only the hash can tell
    const UniqueFd fd(::open(path.c_str(), O_RDWR));
    const auto at = reader.header().base_offset + static_cast<std::uint64_t>(block.offset);
    pwrite_all(fd.get(), changed.encode(), at, "archive");
    pwrite_all(fd.get(), payload, at + kHeaderSize, "archive");
    CHECK_THROWS_WITH(thin(tmp.path() / "t.zar", path, {"b/arch_A"}), "fails its hash");
    thin(tmp.path() / "t.zar", path, {"b/arch_B"});    // which doesn't need it
}

TEST(choosing_what_to_drop)
{
    TempDir tmp;
    const auto input = make_bundle(tmp.path());
    const auto path = archive(tmp.path() / "b.zar", input, bundle_options());
    const auto reader = ArchiveReader::open(path);
    using Paths = std::vector<std::string>;
    const auto keeping = [&](std::vector<Paths> lists, bool allow_empty = false) {
        return choose_dropped(reader, {.keep = std::move(lists), .allow_empty = allow_empty});
    };

    CHECK(keeping({{"arch_A"}}) == (Paths{"b/arch_B", "b/arch_C", "b/lib/x.lib/arch_C"}));
    // The first there is, group by group: the library has no B.
    CHECK(keeping({{"arch_B", "arch_C"}}) == (Paths{"b/arch_A", "b/arch_C", "b/lib/x.lib/arch_A"}));
    CHECK(keeping({{"arch_X", "arch_C", "arch_A"}}) == (Paths{"b/arch_A", "b/arch_B", "b/lib/x.lib/arch_A"}));
    CHECK(keeping({{"arch_A"}, {"arch_B", "arch_C"}}) == Paths{"b/arch_C"});
    CHECK(keeping({{"arch_A"}, {"arch_B"}, {"arch_C"}}).empty());

    const auto emptied = error_of([&] { (void)keeping({{"arch_B"}}); });
    CHECK(emptied.starts_with("b/lib/x.lib: nothing would be left of arch_A, arch_C"));
    CHECK(keeping({{"arch_B"}}, true) == (Paths{"b/arch_A", "b/arch_C", "b/lib/x.lib/arch_A", "b/lib/x.lib/arch_C"}));
    CHECK(error_of([&] { (void)keeping({{"arch_X"}}); }).find('\n') != std::string::npos);    // both groups

    CHECK(choose_dropped(reader, {.drop = {"b/arch_C/"}}) == Paths{"b/arch_C"});
    CHECK_THROWS_WITH((void)choose_dropped(reader, {.drop = {"b/lib"}}), "b/lib: not a directory that copies may leave out");
    CHECK_THROWS_WITH((void)choose_dropped(reader, {.drop = {"b/arch_A/code"}}), "may leave out");
    CHECK_THROWS_WITH((void)choose_dropped(reader, {.drop = {"b/arch_A/arch_inner"}}), "may leave out");

    const auto copy = ArchiveReader::open(thin(tmp.path() / "t.zar", path, {"b/arch_A"}));
    CHECK_THROWS_WITH((void)choose_dropped(copy, {.drop = {"b/arch_A"}}), "not in this thin copy already");
    CHECK(choose_dropped(copy, {.keep = {{"arch_A", "arch_C"}}}) == (Paths{"b/arch_B", "b/lib/x.lib/arch_C"}));

    auto unsigned_options = bundle_options();
    unsigned_options.sign.clear();
    const auto unsigned_one = ArchiveReader::open(archive(tmp.path() / "u.zar", input, unsigned_options));
    CHECK_THROWS_WITH((void)choose_dropped(unsigned_one, {.drop = {"b/arch_A"}}), "not a signed archive");
}

TEST(thin_copies_are_fetched_in_few_pieces)
{
    TempDir tmp;
    const auto input = make_bundle(tmp.path());
    for (const auto& options : variants()) {
        const auto path = archive(tmp.path() / "b.zar", input, options);
        const auto bytes = read_file(path);
        const auto source = ArchiveReader::open(path);
        const auto base = std::uint64_t{source.header().base_offset};
        const ThinChoice choice{.keep = {{"arch_B", "arch_C"}}};
        const auto dropped = choose_dropped(source, choice);

        // Planned from the head alone, as from all of it.
        write_file(tmp.path() / "head", Bytes(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(base)));
        const auto ranges = plan_thin(source, dropped);
        CHECK(plan_thin(ArchiveReader::open(tmp.path() / "head"), dropped) == ranges);

        // No range reaches into a block that isn't needed.
        std::set<std::uint64_t> unneeded;
        for (const auto& e : source.entries())
            for (const auto chunk : e.chunks)
                unneeded.insert(base + static_cast<std::uint64_t>(chunk));
        for (const auto& e : source.entries())
            if (!is_at_or_below(dropped, e.path))
                for (const auto chunk : e.chunks)
                    unneeded.erase(base + static_cast<std::uint64_t>(chunk));
        CHECK(!unneeded.empty());
        for (const auto& r : plan_thin(source, dropped, 0)) {
            const auto next = unneeded.lower_bound(r.position);
            CHECK(next == unneeded.end() || *next >= r.end());
        }

        std::vector<ByteRange> reads;
        bool checked = false;
        auto out = Output::create_file(tmp.path() / "t.zar", true);
        thin_from_ranges(
            out,
            [&](std::uint64_t position, std::span<std::uint8_t> into) {
                CHECK(checked == (position >= base));    // nothing but the head before it's verified
                reads.push_back({position, into.size()});
                return read_at(bytes, position, into);
            },
            choice,
            [&](const ArchiveReader& head) { checked = head.signed_by(publisher()).has_value(); });
        out.commit();
        CHECK(read_file(tmp.path() / "t.zar") == read_file(thin(tmp.path() / "local.zar", path, dropped)));

        std::vector<ByteRange> expected{{0, kHeaderSize}, {kHeaderSize, base - kHeaderSize}};
        expected.insert(expected.end(), ranges.begin(), ranges.end());
        CHECK(reads == expected);

        // The ranges read little that isn't needed...
        std::uint64_t planned = 0;
        for (const auto& r : ranges)
            planned += r.length;
        CHECK(planned < bytes.size() - base - 80'000);
        // ...and what only one slice uses is one range more than none of them.
        auto others = kSlices;
        std::erase(others, "b/arch_B");
        const auto one = plan_thin(source, others, 4096);
        const auto joined = plan_thin(source, kSlices, 4096);
        CHECK(one.size() <= joined.size() + 2);    // its own, and what it shares

        // As an application would: the head and the ranges, at their places
        // in a file that is otherwise a hole.
        {
            const UniqueFd fd(::open((tmp.path() / "pieces").c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
            for (const auto& r : expected) {
                const auto length = std::min<std::uint64_t>(r.length, bytes.size() - r.position);
                pwrite_all(fd.get(), std::span(bytes).subspan(r.position, length), r.position, "pieces");
            }
        }
        CHECK(read_file(thin(tmp.path() / "p.zar", tmp.path() / "pieces", dropped)) == read_file(tmp.path() / "t.zar"));
        fs::remove(tmp.path() / "pieces");
    }

    // Cut short anywhere, it fails rather than make a bad copy.
    {
        const auto path = archive(tmp.path() / "b.zar", input, bundle_options());
        const auto bytes = read_file(path);
        const auto source = ArchiveReader::open(path);
        const ThinChoice choice{.drop = {"b/arch_A"}};
        const auto last = plan_thin(source, choose_dropped(source, choice)).back();
        for (const auto size : {std::uint64_t{10}, std::uint64_t{source.header().base_offset} - 1, last.position + 40}) {
            auto out = Output::create_file(tmp.path() / "cut.zar", true);
            const auto error = error_of([&] {
                thin_from_ranges(
                    out,
                    [&](std::uint64_t position, std::span<std::uint8_t> into) {
                        return position < size ? read_at(std::span(bytes).first(size), position, into) : 0;
                    },
                    choice, {});
            });
            CHECK(!error.empty());
            CHECK(size >= source.header().base_offset || error == "the archive is truncated");
        }
    }

    // With no index at its head, there's nothing to plan with.
    CreateOptions tail;
    tail.sign.push_back(test_key(1));
    CHECK_THROWS_WITH(plan_thin(ArchiveReader::open(archive(tmp.path() / "tail.zar", input, tail)), {}), "no index at its head");
}

// zar stores a chunk raw rather than let it grow, so plans assume it; another
// writer might not.
TEST(blocks_longer_than_their_chunks_are_fetched_whole)
{
    TempDir tmp;
    const auto path = tmp.path() / "b.zar";
    const auto data = random_bytes(5'000, 4);
    Bytes frame(ZSTD_compressBound(data.size()));
    frame.resize(ZSTD_compress(frame.data(), frame.size(), data.data(), data.size(), 1));
    CHECK(frame.size() > data.size());
    {
        auto out = Output::create_file(path, true);
        ArchiveWriter writer(out, kAlignLog2Default, true);
        Entry slice, file;
        slice.type = EntryType::Dir;
        slice.path = "s";
        slice.droppable = true;
        file.path = "f";
        file.size = data.size();
        file.chunks = {writer.write_block(BlockType::DataZstd, frame)};
        file.chunk_hashes = {block_hash(BlockType::DataZstd, frame)};
        Bytes index;
        encode_entry(index, slice);
        encode_entry(index, file);
        const SecretKey keys[] = {test_key(1)};
        writer.finish(BlockType::IndexRaw, index, [&](std::int64_t at) {
            SignedRoot statement;
            statement.root = at;
            statement.root_hash = block_hash(BlockType::IndexRaw, index);
            return encode_signature(statement, keys);
        });
        out.commit();
    }
    const auto bytes = read_file(path);
    auto out = Output::create_file(tmp.path() / "t.zar", true);
    std::size_t reads = 0;
    thin_from_ranges(
        out,
        [&](std::uint64_t position, std::span<std::uint8_t> into) {
            ++reads;
            return read_at(bytes, position, into);
        },
        {.drop = {"s"}}, {});
    out.commit();
    CHECK(reads == 4);    // the header, the head, the block, and the rest of it
    CHECK(contents(ArchiveReader::open(tmp.path() / "t.zar")).at("f") == data);
}

// zar never marks a directory inside a marked one, but the format allows it.
TEST(dropping_a_directory_and_one_inside_it)
{
    TempDir tmp;
    const auto path = tmp.path() / "b.zar";
    {
        auto out = Output::create_file(path, true);
        ArchiveWriter writer(out, kAlignLog2Default, true);
        Bytes index;
        for (const auto* name : {"s", "s/inner"}) {
            Entry dir;
            dir.type = EntryType::Dir;
            dir.path = name;
            dir.droppable = true;
            encode_entry(index, dir);
            Entry file;
            file.path = std::string(name) + "/f";
            const auto data = text(file.path);
            file.size = data.size();
            file.chunks = {writer.write_block(BlockType::DataRaw, data)};
            file.chunk_hashes = {block_hash(BlockType::DataRaw, data)};
            encode_entry(index, file);
        }
        const SecretKey keys[] = {test_key(1)};
        writer.finish(BlockType::IndexRaw, index, [&](std::int64_t at) {
            SignedRoot statement;
            statement.root = at;
            statement.root_hash = block_hash(BlockType::IndexRaw, index);
            return encode_signature(statement, keys);
        });
        out.commit();
    }
    using Paths = std::vector<std::string>;
    const auto source = ArchiveReader::open(path);
    CHECK(choose_dropped(source, {.drop = {"s/inner", "s"}}) == Paths{"s"});
    CHECK(choose_dropped(source, {.keep = {{"none"}}, .allow_empty = true}) == Paths{"s"});
    CHECK(choose_dropped(source, {.keep = {{"s"}, {"inner"}}}).empty());

    const auto inner = thin(tmp.path() / "1.zar", path, {"s/inner"});
    CHECK(contents(ArchiveReader::open(inner)).contains("s/f"));
    const auto both = thin(tmp.path() / "2.zar", inner, {"s"});
    const auto reader = ArchiveReader::open(both);
    CHECK(reader.thin() && reader.thin()->dropped == Paths{"s"});
    CHECK(reader.entries().empty());
}
