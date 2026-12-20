// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Kevin H. Patterson

#include "zar/thinner.hpp"

#include "zar/archive_writer.hpp"
#include "zar/crc32c.hpp"
#include "zar/editor.hpp"
#include "zar/names.hpp"
#include "zar/posix.hpp"

#include <algorithm>
#include <fcntl.h>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <unistd.h>

namespace zar {
namespace {

// A block that a copy needs, by its logical offset.
struct Needed {
    const ArchiveReader* source;    // one that has it
    Digest hash;
    bool data = false;              // not an index or a dictionary
    std::uint64_t length = 0;       // data: of the chunk, uncompressed
};
using Blocks = std::map<std::int64_t, Needed>;

// The longest a chunk, and so its block, can be (as for ArchiveReader).
constexpr std::uint64_t kMaxBlock = std::uint64_t{1} << 32;

struct Placed {
    std::int64_t logical;
    std::int64_t physical;
    BlockHeader header;    // as in the source
    const Needed* needed;
};

void require_signed(const ArchiveReader& source)
{
    if (source.solid() || !source.signature())
        throw std::runtime_error("not a signed archive; use --delete to remove things from it");
}

// Adds the blocks of everything in `source` that isn't in `dropped`.
void collect(Blocks& blocks, const ArchiveReader& source, std::span<const std::string> dropped)
{
    const auto& root = source.signature()->statement;
    blocks.try_emplace(root.root, Needed{&source, root.root_hash});
    const auto add = [&](const Entry& entry) {
        if (is_at_or_below(dropped, entry.path))
            return;
        if (entry.subindex)
            blocks.try_emplace(*entry.subindex, Needed{&source, entry.subindex_hash.value()});
        if (entry.dict)
            blocks.try_emplace(*entry.dict, Needed{&source, entry.dict_hash.value()});
        if (entry.chunks.empty())
            return;
        std::vector<std::uint64_t> lengths;
        try {
            lengths = ArchiveReader::chunk_lengths(entry);
        } catch (const FormatError& e) {
            throw FormatError(entry.path + ": " + e.what());
        }
        for (std::size_t i = 0; i < entry.chunks.size(); ++i) {
            if (entry.chunks[i] == kNoOffset)
                continue;
            const auto [it, added] =
                blocks.try_emplace(entry.chunks[i], Needed{&source, entry.chunk_hashes[i], true, lengths[i]});
            it->second.length = std::max(it->second.length, lengths[i]);
        }
    };
    for (const auto& entry : source.entries())
        add(entry);
    for (const auto& entry : source.replaced_entries())    // which must be complete too
        add(entry);
}

// Directories sorted by their bytes, without any below another.
std::vector<std::string> outermost(const std::set<std::string>& directories)
{
    std::vector<std::string> out;
    for (const auto& dir : directories)    // a directory comes before what's below it
        if (!is_at_or_below(out, dir))
            out.push_back(dir);
    return out;
}

std::uint64_t round_up(std::uint64_t value, std::uint64_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

// The first position at or after `from` that is, like `logical`, so far from
// a multiple of `alignment`: what keeps a block's payload as aligned as it was.
std::uint64_t place_like(std::uint64_t from, std::int64_t logical, std::uint64_t alignment)
{
    return from + ((static_cast<std::uint64_t>(logical) - from) & (alignment - 1));
}

// Writes blocks at chosen positions of an archive, padding between them.
class Layout {
public:
    Layout(Output& out, std::uint8_t align_log2, std::uint64_t base, std::int64_t root) : out_(out), start_(out.position()), base_(base)
    {
        if (base > std::numeric_limits<std::uint32_t>::max())
            throw std::runtime_error("the index is too large to put at the head of the archive");
        header_.align_log2 = align_log2;
        header_.base_offset = static_cast<std::uint32_t>(base);
        header_.index_offset = root;
        out_.write(header_.encode());
    }

    void block(std::int64_t physical, BlockType type, ByteView payload)
    {
        const auto position = static_cast<std::uint64_t>(physical) + base_;
        pad_to(position);
        BlockHeader block;
        block.type = type;
        block.payload_size = payload.size();
        block.offset = physical;
        block.payload_crc = crc32c(payload);
        out_.write(block.encode());
        out_.write(payload);
    }

    // Copies a block, unless it isn't what was signed.
    void copy(const Placed& placed)
    {
        const auto payload = placed.needed->source->payload(placed.header);
        if (!digest_matches(placed.needed->hash, block_hash(placed.header.type, payload)))
            throw FormatError("block at offset " + std::to_string(placed.header.offset) + " fails its hash");
        block(placed.physical, placed.header.type, payload);
    }

    void finish()
    {
        if (out_.position() - start_ < base_)
            pad_to(base_);
        write_trailer(out_, start_ + base_, start_, header_.index_offset, header_.align_log2);
    }

private:
    void pad_to(std::uint64_t position)
    {
        if (position < out_.position() - start_)
            throw FormatError("the archive's blocks overlap");
        // Gaps can be large only in a full archive rebuilt from thin ones.
        for (auto left = position - (out_.position() - start_); left > 0;) {
            const auto n = std::min<std::uint64_t>(left, 1 << 20);
            out_.write_zeros(static_cast<std::size_t>(n));
            left -= n;
        }
    }

    Output& out_;
    std::uint64_t start_;
    std::uint64_t base_;
    ArchiveHeader header_;
};

std::vector<Placed> headers_of(const Blocks& blocks, bool data)
{
    std::vector<Placed> placed;
    for (const auto& [logical, needed] : blocks)
        if (needed.data == data)
            placed.push_back({logical, 0, needed.source->block_header(logical), &needed});
    return placed;
}

// Places blocks one after another from `from`, a distance from the base, and
// adds the ranges they make to `map`. Returns where they end.
std::uint64_t place(std::vector<Placed>& blocks, std::uint64_t from, std::uint64_t base, std::uint64_t alignment,
                    std::vector<ThinRange>& map)
{
    auto end = from;
    bool first = true;
    for (auto& block : blocks) {
        const auto at = place_like(end, block.logical, alignment);
        block.physical = static_cast<std::int64_t>(at - base);
        end = at + kHeaderSize + block.header.payload_size;
        const auto length = kHeaderSize + block.header.payload_size;
        if (!first && static_cast<std::uint64_t>(block.logical - map.back().logical) < map.back().length)
            throw FormatError("the archive's blocks overlap");
        // Next to the one before in the source too: the same range.
        if (!first && block.logical - map.back().logical == block.physical - map.back().physical)
            map.back().length = static_cast<std::uint64_t>(block.logical - map.back().logical) + length;
        else
            map.push_back({block.logical, block.physical, length});
        first = false;
    }
    return end;
}

ThinStats write(Output& out, const Blocks& blocks, const ArchiveReader& first, std::vector<std::string> dropped)
{
    const auto align_log2 = first.header().align_log2;
    const auto alignment = std::uint64_t{1} << align_log2;
    const auto signature = first.signature_payload();
    auto head = headers_of(blocks, false);
    auto data = headers_of(blocks, true);

    ThinStats stats;
    stats.dropped = dropped;
    for (const auto* group : {&head, &data})
        for (const auto& block : *group) {
            ++stats.blocks;
            stats.copied_bytes += block.header.payload_size;
        }
    const auto payload_after = [&](std::uint64_t end) { return round_up(end + kHeaderSize, alignment); };

    if (dropped.empty()) {
        // Nothing is missing, so this is the whole archive: every block goes
        // back where its index says, and the signature before them all.
        std::int64_t lowest = 0;
        for (auto* group : {&head, &data})
            for (auto& block : *group) {
                block.physical = block.logical;
                lowest = std::min(lowest, block.logical);
            }
        const auto signature_at = payload_after(kHeaderSize);
        const auto base = round_up(signature_at + signature.size() + static_cast<std::uint64_t>(-lowest), alignment);
        const auto root = static_cast<std::int64_t>(signature_at - kHeaderSize - base);
        std::vector<Placed> all = head;
        all.insert(all.end(), data.begin(), data.end());
        std::ranges::sort(all, {}, &Placed::physical);
        Layout layout(out, align_log2, base, root);
        layout.block(root, BlockType::Signature, signature);
        for (const auto& block : all)
            layout.copy(block);
        layout.finish();
        stats.archive_bytes = out.position();
        return stats;
    }

    // zar header | THIN | SIGNATURE | indexes and dictionaries | base: data
    //
    // How long THIN is depends on how many ranges there are, which doesn't
    // depend on where the first one starts; so lay it all out twice.
    ThinBlock thin;
    thin.dropped = std::move(dropped);
    std::uint64_t base = 0, thin_at = 0, signature_at = 0;
    Bytes thin_payload;
    for (int pass = 0; pass < 2; ++pass) {
        thin_at = payload_after(kHeaderSize);
        signature_at = payload_after(thin_at + thin_payload.size());
        const auto head_from = signature_at + signature.size();
        std::vector<ThinRange> ranges;
        base = round_up(place(head, head_from, 0, alignment, ranges), alignment);
        ranges.clear();
        place(head, head_from, base, alignment, ranges);
        std::vector<ThinRange> after;
        place(data, base, base, alignment, after);
        ranges.insert(ranges.end(), after.begin(), after.end());
        std::ranges::sort(ranges, {}, &ThinRange::logical);
        thin.map = std::move(ranges);
        thin.root = static_cast<std::int64_t>(signature_at - kHeaderSize - base);
        const auto size = thin_payload.size();
        thin_payload = encode_thin(thin);
        if (pass == 1 && thin_payload.size() != size)
            throw std::logic_error("a thin archive's layout didn't settle");
    }

    const auto root = static_cast<std::int64_t>(thin_at - kHeaderSize - base);
    Layout layout(out, align_log2, base, root);
    layout.block(root, BlockType::Thin, thin_payload);
    layout.block(thin.root, BlockType::Signature, signature);
    for (const auto* group : {&head, &data})
        for (const auto& block : *group)
            layout.copy(block);
    layout.finish();
    stats.archive_bytes = out.position();
    return stats;
}

// What `source` lacks, and what it would with `more` gone too.
std::vector<std::string> all_dropped(const ArchiveReader& source, std::span<const std::string> more)
{
    std::set<std::string> all(more.begin(), more.end());
    if (source.thin())
        all.insert(source.thin()->dropped.begin(), source.thin()->dropped.end());
    return outermost(all);
}

std::string last_component(std::string_view path)
{
    const auto slash = path.rfind('/');
    return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

} // namespace

std::vector<std::string> choose_dropped(const ArchiveReader& source, const ThinChoice& choice)
{
    require_signed(source);
    std::map<std::string, std::vector<std::string>, PathLess> groups;    // names, by parent
    std::set<std::string, std::less<>> droppable;
    for (const auto& entry : source.entries())
        if (entry.droppable) {
            groups[std::string(parent_path(entry.path))].push_back(last_component(entry.path));
            droppable.insert(entry.path);
        }
    if (droppable.empty())
        throw EditError(source.thin() ? "nothing more may be left out of this thin copy"
                                      : "its publisher doesn't allow anything to be left out of copies "
                                        "(zar --slices does)");

    std::string problems;
    const auto problem = [&](const std::string& text) { problems += (problems.empty() ? "" : "\n") + text; };
    std::set<std::string> dropped;
    for (auto path : choice.drop) {
        while (path.size() > 1 && path.back() == '/')
            path.pop_back();
        if (droppable.contains(path))
            dropped.insert(path);
        else if (source.thin() && source.thin()->drops(path))
            problem(path + ": not in this thin copy already");
        else
            problem(path + ": not a directory that copies may leave out");
    }

    // Outer groups come before those inside their members.
    if (!choice.keep.empty())
        for (const auto& [parent, names] : groups) {
            if (is_at_or_below(outermost(dropped), parent))
                continue;    // gone, with everything in it
            std::set<std::string> kept;
            for (const auto& list : choice.keep) {
                const auto it = std::ranges::find_if(list, [&](const std::string& name) {
                    return std::ranges::find(names, name) != names.end();
                });
                if (it != list.end())
                    kept.insert(*it);
            }
            if (kept.empty() && !choice.allow_empty) {
                std::string have;
                for (const auto& name : names)
                    have += (have.empty() ? "" : ", ") + name;
                problem((parent.empty() ? std::string("the top level") : parent) + ": nothing would be left of " +
                        have + " (--thin-allow-empty permits it)");
            }
            for (const auto& name : names)
                if (!kept.contains(name))
                    dropped.insert(parent.empty() ? name : parent + '/' + name);
        }
    if (!problems.empty())
        throw EditError(problems);
    return outermost(dropped);
}

ThinStats write_thin(Output& out, const ArchiveReader& source, std::span<const std::string> dropped)
{
    require_signed(source);
    auto all = all_dropped(source, dropped);
    Blocks blocks;
    collect(blocks, source, all);
    return write(out, blocks, source, std::move(all));
}

ThinStats merge_thin(Output& out, std::span<const ArchiveReader* const> sources)
{
    if (sources.empty())
        throw std::invalid_argument("merge_thin needs a source");
    for (const auto* source : sources)
        require_signed(*source);
    const auto& first = *sources.front();
    std::set<std::string> everything;    // that any of them lacks
    for (const auto* source : sources) {
        if (source->signature_payload() != first.signature_payload())
            throw std::runtime_error("these aren't copies of the same signed archive");
        if (source->header().align_log2 != first.header().align_log2)
            throw std::runtime_error("these copies have different alignments");
        if (source->thin())
            everything.insert(source->thin()->dropped.begin(), source->thin()->dropped.end());
    }
    std::erase_if(everything, [&](const std::string& path) {
        return !std::ranges::all_of(sources, [&](const auto* s) { return s->thin() && s->thin()->drops(path); });
    });

    // What isn't in the result is in no source, so each gives all it has.
    Blocks blocks;
    for (const auto* source : sources)
        collect(blocks, *source, {});
    return write(out, blocks, first, outermost(everything));
}

std::vector<ByteRange> plan_thin(const ArchiveReader& source, std::span<const std::string> dropped, std::uint64_t gap)
{
    require_signed(source);
    if (source.thin())
        throw std::runtime_error("only a full archive's downloads can be planned, not a thin copy's");
    if (source.header().index_offset >= 0)
        throw std::runtime_error("it has no index at its head to plan with (make it with zar --slices or --head-index)");
    Blocks needed, mentioned;
    collect(needed, source, dropped);
    collect(mentioned, source, {});

    // A block ends before the next one, and is never longer than its chunk.
    const auto base = std::uint64_t{source.header().base_offset};
    std::vector<ByteRange> ranges;
    for (const auto& [offset, block] : needed) {
        if (offset < 0)
            continue;    // in the head
        const auto position = base + static_cast<std::uint64_t>(offset);
        auto length = kHeaderSize + block.length;
        if (!block.data)
            throw std::runtime_error("it has an index or a dictionary that isn't at its head");
        if (const auto next = mentioned.upper_bound(offset); next != mentioned.end())
            length = std::min(length, static_cast<std::uint64_t>(next->first - offset));
        if (!ranges.empty() && position - ranges.back().position <= ranges.back().length + gap)
            ranges.back().length = std::max(ranges.back().end(), position + length) - ranges.back().position;
        else
            ranges.push_back({position, length});
    }
    return ranges;
}

ThinStats thin_from_ranges(Output& out, const ReadRange& read, const ThinChoice& choice,
                           const std::function<void(const ArchiveReader&)>& check)
{
    const auto staged = anonymous_temp_file(temp_directory(), ".zar-thin-");
    const auto read_some = [&](std::uint64_t from, std::span<std::uint8_t> bytes, bool may_end) {
        const auto n = read(from, bytes);
        if (n > bytes.size() || (n < bytes.size() && !may_end))
            throw FormatError("the archive is truncated");
        return n;
    };
    // Copies [from, to) into the staging file, a piece at a time if it's big.
    // Only a planned range may reach past the archive's end: if that cuts off
    // a block, reading the block fails.
    const auto fetch = [&](std::uint64_t from, std::uint64_t to, bool may_end = false) {
        constexpr std::uint64_t kPiece = 64 << 20;
        while (from < to) {
            Bytes bytes(static_cast<std::size_t>(std::min(kPiece, to - from)));
            const auto n = read_some(from, bytes, may_end);
            pwrite_all(staged.get(), std::span(bytes).first(n), from, "temporary file");
            if (n < bytes.size())
                return;
            from += n;
        }
    };

    HeaderBytes bytes;
    read_some(0, bytes, false);
    const auto header = ArchiveHeader::decode(bytes);
    if (header.index_offset >= 0 || header.index_offset == kNoOffset)
        throw std::runtime_error("it has no index at its head (make it with zar --slices or --head-index)");
    pwrite_all(staged.get(), bytes, 0, "temporary file");
    fetch(kHeaderSize, header.base_offset);

    std::vector<std::string> dropped;
    {
        const auto head = ArchiveReader::open_file(staged.get(), "the archive");
        if (check)
            check(head);
        dropped = choose_dropped(head, choice);
        const auto ranges = plan_thin(head, dropped);
        for (const auto& range : ranges)
            fetch(range.position, range.end(), true);

        // A block that zar didn't store may be longer than its chunk.
        Blocks needed;
        collect(needed, head, dropped);
        for (const auto& [offset, block] : needed) {
            if (!block.data)
                continue;
            const auto position = header.base_offset + static_cast<std::uint64_t>(offset);
            HeaderBytes block_bytes;
            pread_full(staged.get(), block_bytes, position, "temporary file");
            const auto size = BlockHeader::decode(block_bytes, offset).payload_size;
            if (size > kMaxBlock)
                throw FormatError("block at offset " + std::to_string(offset) + " is larger than any chunk");
            const auto end = position + kHeaderSize + size;
            auto range = std::ranges::upper_bound(ranges, position, {}, &ByteRange::position);
            --range;    // plan_thin() covered its start
            if (end > range->end())
                fetch(range->end(), end);
        }
    }
    const auto source = ArchiveReader::open_file(staged.get(), "the archive");
    return write_thin(out, source, dropped);
}

} // namespace zar
