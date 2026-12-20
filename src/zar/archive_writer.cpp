// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Kevin H. Patterson

#include "zar/archive_writer.hpp"

#include "zar/crc32c.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace zar {
namespace {

constexpr std::uint64_t round_up(std::uint64_t value, std::uint64_t alignment) noexcept
{
    return (value + alignment - 1) & ~(alignment - 1);
}

constexpr std::uint64_t alignment_of(const ArchiveHeader& header) noexcept
{
    return std::uint64_t{1} << header.align_log2;
}

// Where a trailer goes when the archive so far ends at `relative`: the
// first place, aligned to min(A, 8) as §5.1 requires, that also makes the
// archive end at a multiple of `end_alignment` (at least that), so archives
// concatenated end to end stay aligned (§2.1).
constexpr std::uint64_t trailer_position(std::uint64_t relative, std::uint64_t alignment,
                                         std::uint64_t end_alignment) noexcept
{
    const auto unit = std::max(end_alignment, std::min<std::uint64_t>(alignment, 8));
    return round_up(relative + kTrailerSize, unit) - kTrailerSize;
}

// Ends an archive with a trailer (§5.1). `base` and `header` are the output
// positions of the base and of the zar header, which are a multiple of
// `alignment` apart.
void write_trailer(Output& out, std::uint64_t base, std::uint64_t header, std::int64_t root,
                   std::uint64_t alignment, std::uint64_t end_alignment)
{
    const auto relative = out.position() - base;
    const auto trailer_at = trailer_position(relative, alignment, end_alignment);
    out.write_zeros(static_cast<std::size_t>(trailer_at - relative));

    std::uint8_t payload[16];
    store_le(&payload[0], static_cast<std::uint64_t>(root));
    store_le(&payload[8], base - header + trailer_at);    // distance back to the zar header

    BlockHeader trailer;
    trailer.type = BlockType::Trailer;
    trailer.payload_size = sizeof payload;
    trailer.offset = static_cast<std::int64_t>(trailer_at);
    trailer.payload_crc = crc32c(payload);
    out.write(trailer.encode());
    out.write(payload);
}

} // namespace

void write_trailer(Output& out, std::uint64_t base, std::uint64_t header, std::int64_t root, std::uint8_t align_log2)
{
    const auto alignment = std::uint64_t{1} << align_log2;
    write_trailer(out, base, header, root, alignment, alignment);
}

void write_solid_archive(Output& out, Output& frame, std::uint32_t frame_crc, std::uint8_t end_align_log2)
{
    const auto start = out.position();
    ArchiveHeader header;
    header.index_offset = kHeaderSize;    // the block right after the header
    out.write(header.encode());

    BlockHeader block;
    block.type = BlockType::ArchiveZstd;
    block.payload_size = frame.position();
    block.offset = kHeaderSize;
    block.payload_crc = frame_crc;
    out.write(block.encode());
    frame.copy_to(out);

    write_trailer(out, start, start, header.index_offset, alignment_of(header),
                  std::uint64_t{1} << end_align_log2);
}

std::uint64_t solid_archive_size(std::uint64_t frame_size, std::uint8_t end_align_log2)
{
    // As in write_solid_archive(), whose header has the default alignment.
    return trailer_position(2 * kHeaderSize + frame_size, std::uint64_t{1} << kAlignLog2Default,
                            std::uint64_t{1} << end_align_log2) +
           kTrailerSize;
}

ArchiveWriter::ArchiveWriter(Output& out, std::uint8_t align_log2, bool head_index)
    : out_(out), start_(out.position()), origin_(out.position())
{
    header_.align_log2 = align_log2;
    if (head_index) {
        spool_.emplace(out.make_spool());
        origin_ = 0;
    } else {
        out_.write(header_.encode());
    }
}

// Writes a block into `sink` at the first suitably aligned position at or
// after the current one. `relative` is the sink's current position measured
// from a point that is aligned in the final archive; the block's offset is
// its position from that point plus `offset_shift`.
std::int64_t ArchiveWriter::place(Output& sink, std::uint64_t relative, std::int64_t offset_shift,
                                  BlockType type, ByteView payload)
{
    const auto payload_at = round_up(relative + kHeaderSize, alignment());
    const auto header_at = payload_at - kHeaderSize;
    sink.write_zeros(static_cast<std::size_t>(header_at - relative));

    BlockHeader block;
    block.type = type;
    block.payload_size = payload.size();
    block.offset = static_cast<std::int64_t>(header_at) + offset_shift;
    block.payload_crc = crc32c(payload);
    sink.write(block.encode());
    sink.write(payload);
    return block.offset;
}

std::int64_t ArchiveWriter::write_block(BlockType type, ByteView payload)
{
    // The base is aligned, so positions measured from it can be aligned directly.
    return place(sink(), sink().position() - origin_, 0, type, payload);
}

std::int64_t ArchiveWriter::write_dictionary(ByteView dict)
{
    if (!spool_)
        return write_block(BlockType::ZstdDict, dict);

    // It will end at the base, after padding that aligns its payload.
    dictionary_.assign(dict.begin(), dict.end());
    return -static_cast<std::int64_t>(round_up(dict.size(), alignment()) + kHeaderSize);
}

bool ArchiveWriter::can_read_back() const noexcept
{
    return spool_ ? spool_->readable() : out_.readable();
}

Bytes ArchiveWriter::read_payload(std::int64_t offset, std::size_t size)
{
    Bytes payload(size);
    const auto position = static_cast<std::int64_t>(origin_) + offset + static_cast<std::int64_t>(kHeaderSize);
    sink().read_at(static_cast<std::uint64_t>(position), payload);
    return payload;
}

std::map<std::int64_t, std::int64_t> ArchiveWriter::arrange(std::span<const std::int64_t> offsets)
{
    if (!spool_)
        throw std::logic_error("arrange() needs a head index");
    auto from = std::move(*spool_);
    spool_.reset();
    spool_.emplace(out_.make_spool());
    std::map<std::int64_t, std::int64_t> moved;
    for (const auto offset : offsets) {
        HeaderBytes bytes;
        from.read_at(static_cast<std::uint64_t>(offset), bytes);
        const auto block = BlockHeader::decode(bytes, offset);
        Bytes payload(static_cast<std::size_t>(block.payload_size));
        from.read_at(static_cast<std::uint64_t>(offset) + kHeaderSize, payload);
        if (!crc_matches(block.payload_crc, crc32c(payload)))
            throw std::runtime_error("a temporary file was damaged while the archive was being made");
        moved.emplace(offset, write_block(block.type, payload));
    }
    return moved;
}

void ArchiveWriter::finish(BlockType index_type, ByteView index, const SignRoot& sign)
{
    // The index, and its signature if any: the root.
    const auto write_root = [&] {
        const auto at = write_block(index_type, index);
        return sign ? write_block(BlockType::Signature, sign(at)) : at;
    };

    if (!spool_) {
        const auto root = write_root();
        write_trailer(out_, origin_, start_, root, alignment(), alignment());
        if (out_.seekable()) {
            header_.index_offset = root;
            out_.write_at(start_, header_.encode());
        }
        return;
    }

    // zar header | head index | [signature] | padding | [dictionary] |
    // base: spooled blocks | tail index | [signature] | trailer
    //
    // Everything before the base is known up front, so this works on a pipe.
    // A signature's size doesn't depend on the offset it names.
    const auto head_payload_at = round_up(2 * kHeaderSize, alignment());
    const auto head_end = head_payload_at + index.size();
    const auto signature_size = sign ? sign(0).size() : 0;
    const auto signature_at = round_up(head_end + kHeaderSize, alignment()) - kHeaderSize;
    const auto used = sign ? signature_at + kHeaderSize + signature_size : head_end;
    const auto dict_span = dictionary_.empty() ? 0 : kHeaderSize + round_up(dictionary_.size(), alignment());
    const auto base = round_up(used + dict_span, alignment());
    if (base > std::numeric_limits<std::uint32_t>::max())
        throw std::runtime_error("the index is too large to put at the head of the archive");

    // The head index lies before the base, so its offset is negative.
    const auto shift = -static_cast<std::int64_t>(base);
    const auto index_offset = static_cast<std::int64_t>(head_payload_at - kHeaderSize) + shift;
    header_.base_offset = static_cast<std::uint32_t>(base);
    header_.index_offset = sign ? static_cast<std::int64_t>(signature_at) + shift : index_offset;
    out_.write(header_.encode());
    place(out_, kHeaderSize, shift, index_type, index);
    if (sign)
        place(out_, head_end, shift, BlockType::Signature, sign(index_offset));
    if (!dictionary_.empty()) {
        const auto dict_at = base - dict_span;
        out_.write_zeros(static_cast<std::size_t>(dict_at - used));
        place(out_, dict_at, -static_cast<std::int64_t>(base), BlockType::ZstdDict, dictionary_);
        out_.write_zeros(static_cast<std::size_t>(base - (dict_at + kHeaderSize + dictionary_.size())));
    } else {
        out_.write_zeros(static_cast<std::size_t>(base - used));
    }

    spool_->copy_to(out_);
    spool_.reset();
    origin_ = start_ + base;

    const auto tail = write_root();    // the second copy (§5.2)
    write_trailer(out_, origin_, start_, tail, alignment(), alignment());
}

} // namespace zar
