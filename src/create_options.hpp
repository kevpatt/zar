// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Kevin H. Patterson
//
// The options that say how new files are stored, shared by zar and rezar:
// their getopt table, parsing, and help.
#pragma once

#include "cli.hpp"
#include "zar/creator.hpp"

#include <bit>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <getopt.h>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>
#include <zstd.h>

#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

namespace zar::cli {

inline std::uint64_t cache_line_size()
{
#ifdef __APPLE__
    std::int64_t size = 0;
    std::size_t length = sizeof size;
    if (::sysctlbyname("hw.cachelinesize", &size, &length, nullptr, 0) == 0 && size > 0)
        return static_cast<std::uint64_t>(size);
#elif defined(_SC_LEVEL1_DCACHE_LINESIZE)
    if (const long size = ::sysconf(_SC_LEVEL1_DCACHE_LINESIZE); size > 0)
        return static_cast<std::uint64_t>(size);
#endif
    return 64;
}

// --align[=N]: the cache-line size without N.
inline std::uint8_t parse_alignment(const char* arg)
{
    const auto bytes = arg ? parse_size(arg, "alignment") : cache_line_size();
    if (!std::has_single_bit(bytes) || bytes > (std::uint64_t{1} << kAlignLog2Max))
        throw UsageError("alignment must be a power of two up to 1M");
    return static_cast<std::uint8_t>(std::countr_zero(bytes));
}

inline int parse_level(std::string_view text)
{
    const bool negative = text.starts_with('-');
    const auto magnitude = parse_number(negative ? text.substr(1) : text, "level");
    const auto level = negative ? -static_cast<long long>(magnitude) : static_cast<long long>(magnitude);
    if (level < ZSTD_minCLevel() || level > ZSTD_maxCLevel())
        throw UsageError("level must be between " + std::to_string(ZSTD_minCLevel()) + " and " +
                         std::to_string(ZSTD_maxCLevel()));
    return static_cast<int>(level);
}

inline std::uint64_t parse_chunk_size(std::string_view text)
{
    const auto size = parse_size(text, "chunk size");
    if (!std::has_single_bit(size) || size < (1 << 12) || size > (1 << 30))
        throw UsageError("chunk size must be a power of two from 4K to 1G");
    return size;
}

// --owner[=WHICH]: both without WHICH.
inline OwnerMode parse_owner(const char* arg)
{
    const std::string_view text = arg ? arg : "both";
    if (text == "both")
        return OwnerMode::Both;
    if (text == "ids")
        return OwnerMode::Ids;
    if (text == "names")
        return OwnerMode::Names;
    throw UsageError("--owner must be ids, names, or both");
}

inline NameMode parse_names(std::string_view text)
{
    if (text == "raw")
        return NameMode::Raw;
    if (text == "skip")
        return NameMode::Skip;
    if (text == "latin1")
        return NameMode::Latin1;
    throw UsageError("--names must be raw, skip, or latin1");
}

// unzar reads blocks of up to 4G.
inline constexpr std::uint64_t kMaxContiguous = std::uint64_t{1} << 32;

// --contiguous[=SIZE]: files up to 4G without SIZE.
inline std::uint64_t parse_contiguous(const char* arg)
{
    const auto limit = arg ? parse_size(arg, "contiguous size") : kMaxContiguous;
    if (limit > kMaxContiguous)
        throw UsageError("--contiguous size can be at most 4G");
    return limit;
}

// Long-only options, numbered past every short option and past each tool's own.
enum CreateOption {
    kChunkSize = 512,
    kAlign,
    kOwner,
    kNsec,
    kAllTimes,
    kNames,
    kCompressAll,
    kContiguous,
    kHash,
    kSign,
    kSequence,
    kSignName,
    kSlices,
    kMtime,
};

// The tool's own options, then these: a getopt_long table. Short options:
// "l:j::".
inline std::vector<option> option_table(std::initializer_list<option> own)
{
    std::vector<option> table(own);
    table.insert(table.end(), {
        {"level", required_argument, nullptr, 'l'},
        {"threads", optional_argument, nullptr, 'j'},
        {"chunk-size", required_argument, nullptr, kChunkSize},
        {"align", optional_argument, nullptr, kAlign},
        {"owner", optional_argument, nullptr, kOwner},
        {"nsec", no_argument, nullptr, kNsec},
        {"all-times", no_argument, nullptr, kAllTimes},
        {"names", required_argument, nullptr, kNames},
        {"compress-all", no_argument, nullptr, kCompressAll},
        {"contiguous", optional_argument, nullptr, kContiguous},
        {"hash", no_argument, nullptr, kHash},
        {"sign", required_argument, nullptr, kSign},
        {"sequence", required_argument, nullptr, kSequence},
        {"name", required_argument, nullptr, kSignName},
        {"slices", required_argument, nullptr, kSlices},
        {"mtime", required_argument, nullptr, kMtime},
        {nullptr, 0, nullptr, 0},
    });
    return table;
}

// Applies option `code` to `options`, if it's one of these; --align is left
// to the tool, whose default differs.
inline bool parse_create_option(int code, const char* arg, CreateOptions& options)
{
    const std::string_view text = arg ? arg : "";
    switch (code) {
    case 'l': options.level = parse_level(text); return true;
    case 'j': options.threads = parse_threads(arg); return true;
    case kChunkSize: options.chunk_size = parse_chunk_size(text); return true;
    case kOwner: options.owner = parse_owner(arg); return true;
    case kNsec: options.nanoseconds = true; return true;
    case kAllTimes: options.all_times = true; return true;
    case kNames: options.names = parse_names(text); return true;
    case kCompressAll: options.compress_all = true; return true;
    case kContiguous: options.contiguous_limit = parse_contiguous(arg); return true;
    case kHash: options.hash = true; return true;
    case kSlices:
        if (text.empty() || text.find('/') != std::string_view::npos)
            throw UsageError("--slices takes a pattern for a directory's name, such as 'arch_*', not a path");
        options.slices.emplace_back(text);
        return true;
    case kMtime: {
        const auto seconds = parse_number(text, "time");
        if (seconds > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
            throw UsageError("--mtime is out of range");
        options.mtime = static_cast<std::int64_t>(seconds);
        return true;
    }
    case kSign: options.sign.push_back(read_secret_key(text)); return true;
    case kSequence: options.sequence = parse_number(text, "sequence number"); return true;
    case kSignName:
        if (!is_valid_utf8(text))
            throw UsageError("--name must be UTF-8");
        options.sign_name = std::string(text);
        return true;
    default: return false;
    }
}

// Once the options are all parsed: checks the signing options, and sets the
// time to sign, which is now unless SOURCE_DATE_EPOCH says otherwise.
inline void finish_signing_options(CreateOptions& options)
{
    if (options.mtime && options.all_times)
        throw UsageError("--mtime fixes the time to store, and --all-times stores the others, which it can't");
    if (options.sign.empty()) {
        if (options.sequence || options.sign_name)
            throw UsageError("--sequence and --name go with --sign");
        return;
    }
    if (const char* epoch = std::getenv("SOURCE_DATE_EPOCH"); epoch && *epoch)
        options.sign_time = static_cast<std::int64_t>(parse_number(epoch, "SOURCE_DATE_EPOCH"));
    else
        options.sign_time = static_cast<std::int64_t>(std::time(nullptr));
}

// Their --help lines.
inline constexpr std::string_view kCreateOptionsHelp =
    R"(  -l, --level=N          zstd compression level (default 3)
  -j, --threads[=N]      worker threads (default: one per CPU core)
      --chunk-size=SIZE  split files into independently compressed chunks
                         of SIZE bytes: a power of two from 4K to 1G, with
                         an optional K, M, or G suffix (default 1M). Holes
                         in sparse files are kept a chunk at a time.
      --owner[=WHICH]    store file ownership: ids, names, or both (default)
      --nsec             store timestamps to the nanosecond
      --all-times        store access, change, and birth times too
      --mtime=SECONDS    store this modification time (seconds since 1970)
                         for everything, so that the same files always make
                         the same archive
      --names=MODE       non-UTF-8 file names: raw (default), skip, latin1
      --compress-all     compress even files that are usually precompressed
      --contiguous[=SIZE]
                         store each file of at most SIZE bytes as one block
                         instead of in chunks (with no SIZE, files up to 4G)
)";

// --help lines for the options that hash and sign the archive.
inline constexpr std::string_view kSigningOptionsHelp =
    R"(      --hash             store each block's BLAKE3 hash, so readers can
                         verify every block (and so it can be signed later)
      --sign=KEYFILE     sign the archive with a secret key from zar
                         --keygen; may be repeated. Implies --hash.
      --slices=GLOB      let thin copies leave out each directory whose name
                         matches GLOB (quote it: 'arch_*'), and still carry
                         this archive's signature; see rezar --thin. Without
                         it they can't leave out anything. May be repeated.
                         Implies --head-index.
      --sequence=N       with --sign: a release number to sign, so a reader
                         can refuse an archive older than one it has seen
      --name=TEXT        with --sign: what the archive is, such as a channel
)";

} // namespace zar::cli
