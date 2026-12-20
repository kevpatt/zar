// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Kevin H. Patterson
//
// Lays blocks out in an archive: alignment, the zar header, the index
// copies, and the trailer.
#pragma once

#include "zar/format.hpp"
#include "zar/output.hpp"

#include <functional>
#include <map>
#include <optional>
#include <span>

namespace zar {

class ArchiveWriter {
public:
    // Normally the zar header is written immediately and blocks follow it.
    // With `head_index`, blocks are staged in a spool file instead, so that
    // finish() can put the index in front of them (§5.4).
    ArchiveWriter(Output& out, std::uint8_t align_log2, bool head_index = false);

    // Writes one block, padding first so its payload is aligned. Returns the
    // block's offset (relative to the base, §2.2).
    std::int64_t write_block(BlockType type, ByteView payload);

    // Writes a ZSTD_DICT block and returns its offset. It goes where a
    // streaming reader finds it before any data (§5.4): first, or with
    // head_index in front of the base. Call it before write_block().
    std::int64_t write_dictionary(ByteView dict);

    // Reads back the payload of a block written by write_block(), if
    // can_read_back(): with head_index always, otherwise if the output allows.
    bool can_read_back() const noexcept;
    Bytes read_payload(std::int64_t offset, std::size_t size);

    // With head_index, before finish(): puts the blocks written so far in this
    // order, leaving out any it doesn't list, and returns their new offsets.
    std::map<std::int64_t, std::int64_t> arrange(std::span<const std::int64_t> offsets);

    // Given the offset of a copy of the root index, the payload of a
    // SIGNATURE block that names it (§5.6).
    using SignRoot = std::function<Bytes(std::int64_t index_offset)>;

    // Writes the root index and the trailer. The zar header points to the
    // index too: to a copy at the front with head_index, otherwise (if the
    // output is seekable) to the same block the trailer references. With
    // `sign`, each copy of the index is followed by a SIGNATURE block naming
    // it, and the header and trailer point to those instead.
    void finish(BlockType index_type, ByteView index, const SignRoot& sign = {});

private:
    Output& sink() noexcept { return spool_ ? *spool_ : out_; }
    std::uint64_t alignment() const noexcept { return std::uint64_t{1} << header_.align_log2; }
    std::int64_t place(Output& sink, std::uint64_t relative, std::int64_t offset_shift,
                       BlockType type, ByteView payload);

    Output& out_;
    std::optional<Output> spool_;
    Bytes dictionary_;    // head_index: written in front of the base by finish()
    ArchiveHeader header_;
    std::uint64_t start_;     // position of the zar header in out_
    std::uint64_t origin_;    // position of the base in sink()
};

// Ends an archive with a trailer (§5.1) naming `root`, so that it ends at a
// multiple of its alignment. `base` and `header` are the output positions of
// the base and of the zar header.
void write_trailer(Output& out, std::uint64_t base, std::uint64_t header, std::int64_t root,
                   std::uint8_t align_log2);

// Writes a solid archive (§5.5): a zar header, one ARCHIVE_ZSTD block whose
// payload is `frame` (a compressed archive, with the given CRC), and a
// trailer. The header points at the block, so it can be read from a pipe.
// The archive ends at a multiple of 1 << end_align_log2 (and of 8), like a
// normal archive with that alignment, though its own alignment is the default.
void write_solid_archive(Output& out, Output& frame, std::uint32_t frame_crc, std::uint8_t end_align_log2);

// The size of what write_solid_archive() writes for a frame of this size.
std::uint64_t solid_archive_size(std::uint64_t frame_size, std::uint8_t end_align_log2);

} // namespace zar
