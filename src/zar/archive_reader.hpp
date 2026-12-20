// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Kevin H. Patterson
//
// Access to an archive on disk or in a stream. After opening, every const
// member is safe to call from several threads at once.
#pragma once

#include "zar/format.hpp"
#include "zar/index.hpp"
#include "zar/signature.hpp"
#include "zar/thin.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <utility>

struct ZSTD_DDict_s;

namespace zar {

class ArchiveReader {
public:
    // Opens an archive that starts at the beginning of `path` or, failing
    // that, one located from a trailer at its end (§5.1). Problems that can
    // be worked around, such as a damaged index copy, go to `on_warning`.
    // A solid archive (§5.5) is decompressed here; it may not expand to more
    // than `size_limit` bytes.
    static ArchiveReader open(const std::filesystem::path& path,
                              std::function<void(std::string_view)> on_warning = {},
                              std::optional<std::uint64_t> size_limit = {});

    // Opens the archive in an open file, which the caller keeps ownership of.
    static ArchiveReader open_file(int fd, std::string name, std::function<void(std::string_view)> on_warning = {});

    // Reads an archive from a stream such as a pipe, which works when its
    // index is at the head (§5.4). The header and the index are read now;
    // data blocks must then be fetched in order with next_block(). The
    // caller keeps ownership of `fd`.
    static ArchiveReader open_stream(int fd, std::string name,
                                     std::function<void(std::string_view)> on_warning = {},
                                     std::optional<std::uint64_t> size_limit = {});

    bool streaming() const noexcept;

    // Whether the archive was solid (§5.5). Everything else describes the
    // archive inside it, which open() and open_stream() decompress.
    bool solid() const noexcept { return solid_; }

    // A signed archive's SIGNATURE block (§5.6). Opening one checks that its
    // root index matches, and that every block is hashed (so the signature
    // covers everything), but not who signed it: see signed_by().
    const std::optional<SignatureBlock>& signature() const noexcept { return signature_; }

    // The first of `keys` that validly signed the archive, if any.
    std::optional<PublicKey> signed_by(std::span<const PublicKey> keys) const
    {
        return signature_ ? signature_->signed_by(keys) : std::nullopt;
    }

    // The SIGNATURE block's payload, exactly as it is.
    Bytes signature_payload() const;

    // For a thin archive (§5.7), what it leaves out. Opening one checks that
    // its signature's index allows that, and refers to nothing else that's
    // missing; whether to trust the signature is, again, up to signed_by().
    const std::optional<ThinBlock>& thin() const noexcept { return thin_; }

    // Entries a thin archive leaves out, as far as its indexes list them.
    const std::vector<Entry>& absent_entries() const noexcept { return absent_; }

    ArchiveReader(ArchiveReader&&) noexcept;
    ~ArchiveReader();

    const ArchiveHeader& header() const noexcept { return header_; }

    // Every entry, with sub-indexes (§6.6) merged in and their paths made
    // archive-relative. Where several entries share a path, the last wins.
    // A thin archive's are only those present.
    const std::vector<Entry>& entries() const noexcept { return entries_; }

    // Present entries that lost to a later one with the same path.
    const std::vector<Entry>& replaced_entries() const noexcept { return replaced_; }

    // Reads and validates the block header at `offset`, as an entry gives it.
    // In a thin archive that isn't where the block is now, which is what the
    // header's own offset says. Throws AbsentError if it was left out.
    BlockHeader block_header(std::int64_t offset) const;

    // Whether a block at `offset`, as an entry gives it, was kept.
    bool has_block(std::int64_t offset) const noexcept { return !thin_ || thin_->range_of(offset); }

    // Reads a block's payload and verifies its CRC.
    Bytes payload(const BlockHeader& block) const;

    // The expected length of each chunk of a FILE or HARDLINK entry, after
    // checking SIZE, CHUNK_SIZE, and CHUNKS against each other (§6.5).
    static std::vector<std::uint64_t> chunk_lengths(const Entry& entry);

    // Reads, verifies, and (if `decompress`) decompresses one chunk. Its hash
    // (§6.7), if the entry has hashes, is checked first. Without
    // decompression it still checks the zstd frame's declared content size,
    // and returns an empty buffer.
    Bytes chunk(const Entry& entry, std::size_t index, std::uint64_t expected_length,
                bool decompress) const;

    // The same, for a block already read (e.g. by next_block()).
    Bytes decode_chunk(const Entry& entry, std::size_t index, const BlockHeader& block, ByteView payload,
                       std::uint64_t expected_length, bool decompress) const;

    // Stream only: reads the block at `offset`, skipping anything before it.
    // Offsets must increase from call to call. Verifies the payload's CRC.
    std::pair<BlockHeader, Bytes> next_block(std::int64_t offset);

private:
    struct File;
    class Inflater;

    static ArchiveReader from_file(std::unique_ptr<File> file,
                                   std::function<void(std::string_view)> on_warning, bool allow_solid,
                                   std::optional<std::uint64_t> size_limit);
    std::unique_ptr<File> unwrap(const BlockHeader& block, std::optional<std::uint64_t> size_limit) const;

    ArchiveReader(std::unique_ptr<File> file, ArchiveHeader header, std::uint64_t base);
    void read_at(std::uint64_t position, std::span<std::uint8_t> out) const;
    Bytes index_payload(std::int64_t offset, const std::optional<Digest>& hash) const;
    BlockHeader header_at(std::int64_t physical) const;
    void check_bounds(const ThinBlock& thin) const;
    std::int64_t physical(std::int64_t offset) const;
    void load_root(std::int64_t offset);
    void check_complete(std::span<const Entry> entries) const;
    void check_thin_rules(std::span<const Entry> all) const;
    void load_index(std::int64_t offset, const Entry* parent, std::size_t depth,
                    std::set<std::int64_t>& seen, std::vector<Entry>& out,
                    const std::optional<Digest>& hash) const;
    const ZSTD_DDict_s* dictionary(std::int64_t offset, const std::optional<Digest>& hash) const;

    std::unique_ptr<File> file_;    // also holds the dictionary cache
    ArchiveHeader header_;
    std::uint64_t base_;    // file position of offset 0
    std::vector<Entry> entries_;
    bool solid_ = false;
    std::optional<SignatureBlock> signature_;
    std::int64_t signature_at_ = kNoOffset;    // physical
    std::optional<ThinBlock> thin_;
    std::vector<Entry> replaced_;
    std::vector<Entry> absent_;
};

} // namespace zar
