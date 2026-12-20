// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Kevin H. Patterson
//
// Makes thin copies of signed archives (FORMAT.md §5.7), which keep the
// signature: rezar --thin, --merge-thin, and --plan.
#pragma once

#include "zar/archive_reader.hpp"
#include "zar/output.hpp"

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace zar {

// Which of the directories that may be left out to leave out.
struct ThinChoice {
    // Lists of names, each in order of preference. Among the droppable
    // directories that share a parent, a group, each list keeps the first of
    // its names that is there; the rest are dropped. With no lists, all stay.
    std::vector<std::vector<std::string>> keep{};
    // Otherwise it's an error if no list names anything in a group.
    bool allow_empty = false;
    // Droppable directories to drop besides, by path.
    std::vector<std::string> drop{};
};

// The directories `choice` drops from `source`, sorted, besides those it
// already lacks. Throws an EditError (one problem per line) if the source
// doesn't allow it, or a group would lose everything.
std::vector<std::string> choose_dropped(const ArchiveReader& source, const ThinChoice& choice);

struct ThinStats {
    std::uint64_t blocks = 0;           // copied, indexes and dictionaries included
    std::uint64_t copied_bytes = 0;     // their payloads
    std::uint64_t archive_bytes = 0;
    std::vector<std::string> dropped;   // everything the result lacks
};

// Writes a copy of `source`, which must be signed, without `dropped` (and
// whatever it lacks already), to `out`, without committing it. Blocks are
// checked against their hashes as they are copied, never decompressed. A copy
// that would lack nothing is an ordinary signed archive.
ThinStats write_thin(Output& out, const ArchiveReader& source, std::span<const std::string> dropped);

// Combines copies of the same signed archive: the result lacks only what all
// of them do. Throws if their signatures differ.
ThinStats merge_thin(Output& out, std::span<const ArchiveReader* const> sources);

// A run of bytes in an archive's file.
struct ByteRange {
    std::uint64_t position = 0;
    std::uint64_t length = 0;

    std::uint64_t end() const noexcept { return position + length; }
    bool operator==(const ByteRange&) const = default;
};

// The parts of `source`'s file that write_thin() needs, after its head (the
// first base_offset bytes): found from the index alone, so `source` may be a
// file holding only the head, of an archive that has a head index. The index
// doesn't say how long blocks are, so a range may run a little past the last
// one in it, even past the end of the file; and a block not stored by zar might, in principle, run past its
// range. Ranges closer than `gap` bytes are joined.
std::vector<ByteRange> plan_thin(const ArchiveReader& source, std::span<const std::string> dropped,
                                 std::uint64_t gap = 4096);

// Reads the bytes at `position` of an archive that isn't at hand: from a web
// server, say. Returns how many it read: fewer than asked for only if the
// archive ends there, as a web server answers a range that runs past the end.
using ReadRange = std::function<std::size_t(std::uint64_t position, std::span<std::uint8_t> bytes)>;

// Makes a thin copy by reading only what it needs through `read`: the head,
// in two reads, then each range of plan_thin(). What's read is staged in a
// temporary file. `check` is given the archive once its index is read, to
// verify who signed it, before anything else is fetched.
ThinStats thin_from_ranges(Output& out, const ReadRange& read, const ThinChoice& choice,
                           const std::function<void(const ArchiveReader&)>& check);

} // namespace zar
