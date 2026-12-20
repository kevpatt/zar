// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Kevin H. Patterson
//
// unzar — extract, test, scan, or list an archive.
#include "cli.hpp"
#include "progress.hpp"
#include "zar/extractor.hpp"
#include "zar/format.hpp"
#include "zar/names.hpp"

#include <algorithm>
#include <ctime>
#include <functional>
#include <getopt.h>
#include <iostream>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <zstd.h>

namespace {

constexpr std::string_view kDescription =
    "Extracts a zar archive, or lists, tests, or scans it, from a file or a\n"
    "pipe. Data is verified as it's extracted, and nothing is ever written\n"
    "outside the destination directory.";

constexpr std::string_view kUsage = R"(usage: unzar [options] ARCHIVE [PATH...]

ARCHIVE may be '-' for standard input. Reading from a pipe works for
archives created with zar --head-index.

  -C, --directory=DIR    extract into DIR (default: current directory)
  -l, --list             print a listing: each directory on its own line,
                         followed by its files with their size and mtime.
                         On its own this reads only the index, so it's
                         quick; add --scan, -t, or -x to check, test, or
                         extract as well.
  -x, --extract          extract (the default, without --list)
      --scan             check everything except decompression: block and
                         index checksums, sizes, and paths; write nothing
  -t, --test             like --scan, but also decompress and verify data
  -y, --yes              overwrite files and directories that already exist
      --dirs=MODE        existing directories: merge (default) extracts into
                         them; replace first deletes each one that is
                         extracted whole. Either needs -y.
      --hard-links       recreate hard links as links, where their targets
                         are extracted too (default: independent copies)
      --sparse=MODE      sparse files: keep (default) leaves holes where the
                         archive has them; auto also wherever a whole chunk
                         is zeros; never writes every byte
  -j, --threads[=N]      worker threads (default: one per CPU core)
      --max-size=SIZE    refuse to decompress more than SIZE bytes in all
                         (e.g. 10G): the selected files' total is checked
                         before anything is written, and a solid archive
                         stops decompressing once it passes SIZE. Without
                         it, the limit is the free space where the data
                         would go. Holes left as holes don't count.
      --verify=PUBFILE   require a valid signature by this public key (from
                         zar --keygen); may be repeated, for several. Block
                         hashes are checked whenever an archive has them.
      --require-full     refuse a thin archive: a copy without directories
                         that its publisher lets copies leave out. Without
                         this, unzar notes it and reads what's there, even
                         with --verify.
  -h, --human-readable   show sizes as 512, 1.0K, 31.4M, 2.0G, ...
  -v, --verbose          with --list, also show permissions and owner, and
                         the signature; print a summary at the end
      --progress         show progress on the terminal: how much is done,
                         the rate, and the time left
      --help             show this help
      --version          show version information

-x, -t, and --scan choose the mode; give at most one. Without any, unzar
extracts, or with --list, only lists. So `unzar -l` lists an archive from
its index, `unzar -l --scan` lists it while checking it, and `unzar -lx`
lists it while extracting.

Short options can be combined, as in -lxv; -j's count must be attached, as
in -j4. If PATHs are given, only those entries (and directories' contents)
are processed. Nothing is extracted if any target already exists, unless -y
is given.
)";

using zar::cli::printable;
using zar::cli::UsageError;

struct Command {
    zar::ExtractOptions options;
    std::string archive;
    std::vector<std::string> selections;
    bool list = false;
    bool index_only = false;    // -l alone: list from the index, read no blocks
    bool verbose = false;
    bool progress = false;
    bool human = false;
    std::vector<zar::PublicKey> verify;    // --verify: accepted signers
    bool require_full = false;             // --require-full: refuse thin archives
};

enum LongOnly { kScan = 256, kDirs, kMaxSize, kHardLinks, kSparse, kVerify, kRequireFull, kProgress, kHelp, kVersion };

void print_help()
{
    zar::cli::print_banner(std::cout, "unzar", kDescription);
    std::cout << kUsage;
}

std::optional<Command> parse(int argc, char** argv)
{

    static const option kOptions[] = {
        {"directory", required_argument, nullptr, 'C'},
        {"list", no_argument, nullptr, 'l'},
        {"extract", no_argument, nullptr, 'x'},
        {"scan", no_argument, nullptr, kScan},
        {"test", no_argument, nullptr, 't'},
        {"yes", no_argument, nullptr, 'y'},
        {"dirs", required_argument, nullptr, kDirs},
        {"threads", optional_argument, nullptr, 'j'},
        {"max-size", required_argument, nullptr, kMaxSize},
        {"hard-links", no_argument, nullptr, kHardLinks},
        {"sparse", required_argument, nullptr, kSparse},
        {"verify", required_argument, nullptr, kVerify},
        {"require-full", no_argument, nullptr, kRequireFull},
        {"progress", no_argument, nullptr, kProgress},
        {"verbose", no_argument, nullptr, 'v'},
        {"human-readable", no_argument, nullptr, 'h'},
        {"help", no_argument, nullptr, kHelp},
        {"version", no_argument, nullptr, kVersion},
        {nullptr, 0, nullptr, 0},
    };

    Command cmd;
    std::optional<zar::ExtractMode> mode;
    const auto set_mode = [&](zar::ExtractMode m) {
        if (mode && *mode != m)
            throw UsageError("give only one of -x, -t, and --scan");
        mode = m;
    };
    int c;
    while ((c = ::getopt_long(argc, argv, "C:lxtyj::vh", kOptions, nullptr)) != -1) {
        switch (c) {
        case 'C': cmd.options.directory = optarg; break;
        case 'l': cmd.list = true; break;
        case 'x': set_mode(zar::ExtractMode::Extract); break;
        case kScan: set_mode(zar::ExtractMode::Scan); break;
        case 't': set_mode(zar::ExtractMode::Test); break;
        case 'y': cmd.options.overwrite = true; break;
        case 'j': cmd.options.threads = zar::cli::parse_threads(optarg); break;
        case kMaxSize: cmd.options.size_limit = zar::cli::parse_size(optarg, "size limit"); break;
        case kDirs:
            if (std::string_view(optarg) == "merge")
                cmd.options.dirs = zar::DirMode::Merge;
            else if (std::string_view(optarg) == "replace")
                cmd.options.dirs = zar::DirMode::Replace;
            else
                throw UsageError("--dirs must be merge or replace");
            break;
        case kHardLinks: cmd.options.hard_links = true; break;
        case kSparse:
            if (std::string_view(optarg) == "keep")
                cmd.options.sparse = zar::SparseMode::Keep;
            else if (std::string_view(optarg) == "auto")
                cmd.options.sparse = zar::SparseMode::Auto;
            else if (std::string_view(optarg) == "never")
                cmd.options.sparse = zar::SparseMode::Never;
            else
                throw UsageError("--sparse must be keep, auto, or never");
            break;
        case kVerify: cmd.verify.push_back(zar::read_public_key(optarg)); break;
        case kRequireFull: cmd.require_full = true; break;
        case 'v': cmd.verbose = true; break;
        case kProgress: cmd.progress = true; break;
        case 'h': cmd.human = true; break;
        case kHelp:
            print_help();
            return std::nullopt;
        case kVersion:
            zar::cli::print_version(std::cout, "unzar");
            return std::nullopt;
        default:
            throw UsageError("");
        }
    }
    // A listing on its own reads only the index: add --scan or -t to check
    // the blocks too.
    cmd.index_only = cmd.list && !mode;
    cmd.options.mode = mode.value_or(cmd.list ? zar::ExtractMode::Scan : zar::ExtractMode::Extract);
    if (optind >= argc)
        throw UsageError("no archive given");
    cmd.archive = argv[optind++];
    for (int i = optind; i < argc; ++i) {
        std::string selection = argv[i];
        while (selection.size() > 1 && selection.back() == '/')
            selection.pop_back();
        cmd.selections.push_back(std::move(selection));
    }
    return cmd;
}

std::string format_time(const std::optional<zar::Timestamp>& t)
{
    if (!t)
        return "-";
    const auto seconds = static_cast<std::time_t>(t->seconds);
    std::tm local{};
    char text[32];
    if (!::localtime_r(&seconds, &local) ||
        !std::strftime(text, sizeof text, "%Y-%m-%d %H:%M:%S", &local))
        return std::to_string(t->seconds);
    return text;
}

std::string format_mode(const zar::Entry& e)
{
    std::string out = e.type == zar::EntryType::Dir       ? "d"
                      : e.type == zar::EntryType::Symlink ? "l"
                                                          : "-";
    if (!e.mode)
        return out + "?????????";
    constexpr const char* kBits = "rwxrwxrwx";
    for (int i = 0; i < 9; ++i)
        out += (*e.mode >> (8 - i)) & 1 ? kBits[i] : '-';
    return out;
}

std::string format_owner(const zar::Entry& e)
{
    const auto user = e.uname ? *e.uname : e.uid ? std::to_string(*e.uid) : "-";
    const auto group = e.gname ? *e.gname : e.gid ? std::to_string(*e.gid) : "-";
    return user + ':' + group;
}

class Listing {
public:
    Listing(bool verbose, bool human) : verbose_(verbose), human_(human) {}

    void directory(const zar::DirectoryGroup& group)
    {
        if (group.path.empty())
            return;    // the root has no heading
        if (!group.entry && group.members.empty())
            return;    // only an ancestor of what was selected
        if (printed_)
            std::cout << '\n';
        std::cout << printable(group.path) << "/\n";
        printed_ = true;
    }

    void member(const zar::Entry& e)
    {
        std::string name = printable(zar::base_name(e.path));
        if (e.type == zar::EntryType::Symlink && e.link_target)
            name += " -> " + printable(*e.link_target);
        const auto size = e.type == zar::EntryType::Symlink ? "-" : format_size(e.size.value_or(0));

        std::cout << "  " << name << '\t' << size << '\t' << format_time(e.mtime);
        if (verbose_)
            std::cout << '\t' << format_mode(e) << '\t' << format_owner(e);
        std::cout << '\n';
        printed_ = true;
    }

private:
    std::string format_size(std::uint64_t bytes) const
    {
        return human_ ? zar::cli::human_size(bytes) : std::to_string(bytes);
    }

    bool verbose_;
    bool human_;
    bool printed_ = false;
};

bool selected(std::string_view path, const std::vector<std::string>& selections,
              std::set<std::string_view>& matched)
{
    if (selections.empty())
        return true;
    for (const auto& s : selections) {
        if (path == s || (path.starts_with(s) && path[s.size()] == '/')) {
            matched.insert(s);
            return true;
        }
    }
    return false;
}

// "-" reads stdin: at random if it's a file, otherwise as a stream.
zar::ArchiveReader open_archive(const std::string& archive,
                                const std::function<void(std::string_view)>& warn,
                                std::optional<std::uint64_t> size_limit)
{
    if (archive != "-")
        return zar::ArchiveReader::open(archive, warn, size_limit);

    struct stat st {};
    if (::fstat(STDIN_FILENO, &st) == 0 && S_ISREG(st.st_mode))
        return zar::ArchiveReader::open("/dev/fd/0", warn, size_limit);
    if (::isatty(STDIN_FILENO))
        throw std::runtime_error("refusing to read an archive from a terminal");
    return zar::ArchiveReader::open_stream(STDIN_FILENO, "standard input", warn, size_limit);
}

// Archive paths are untrusted: escaped, they can't send terminal controls.
void print_warning(std::string_view message)
{
    zar::cli::Progress::around([&] { std::cerr << "unzar: " << printable(message) << '\n'; });
}

// --verify: the archive must be signed by one of the keys given. Without it,
// a signed archive's hashes are still checked, but not who signed it.
void check_signer(const zar::ArchiveReader& reader, const Command& cmd)
{
    const bool is_signed = reader.signature().has_value();
    if (cmd.verify.empty()) {
        if (is_signed)
            std::cerr << "unzar: note: the archive is signed, but its signature wasn't checked "
                         "(use --verify=KEYFILE.pub)\n";
        return;
    }
    if (!is_signed)
        throw std::runtime_error(cmd.archive + ": not signed, so it can't be verified");
    if (!reader.signed_by(cmd.verify))
        throw std::runtime_error(cmd.archive + ": not signed by any key given to --verify");
}

// -lv: what the signature says, and whose it is.
void print_signature(const zar::SignatureBlock& signature, const Command& cmd)
{
    const auto& s = signature.statement;
    std::cout << "signed";
    if (s.sequence)
        std::cout << ", sequence " << *s.sequence;
    if (s.time)
        std::cout << ", " << format_time(zar::Timestamp{*s.time, {}});
    if (s.name)
        std::cout << ", name " << printable(*s.name);
    std::cout << '\n';
    for (const auto& signer : signature.signers) {
        const bool asked = std::ranges::find(cmd.verify, signer.key) != cmd.verify.end();
        const bool valid = asked && zar::check_signature(signer.key, signer.signature, signature.message);
        std::cout << "  key " << zar::fingerprint(signer.key) << ": "
                  << (!asked ? "not checked" : valid ? "verified" : "INVALID") << '\n';
    }
    if (signature.other_signers)
        std::cout << "  and " << signature.other_signers << " in algorithms this unzar doesn't know\n";
    std::cout << '\n';
}

// -v's summary, in one piece, after the listing, so it doesn't land in the
// middle of it when stdout and stderr share a terminal. A listing from the
// index alone checked nothing, so it doesn't claim to have found no problems.
void print_summary(std::string_view verb, const zar::ExtractStats& stats, std::uint64_t warnings,
                   const Command& cmd)
{
    const auto bytes = cmd.human ? zar::cli::human_size(stats.bytes) : std::to_string(stats.bytes) + " bytes";
    std::ostringstream summary;
    summary << verb << ' ' << stats.files << " files, " << stats.directories << " directories, "
            << stats.symlinks << " symlinks, " << stats.hardlinks << " hard links (" << bytes << ")"
            << (warnings || cmd.index_only ? "" : "; no problems found") << '\n';
    std::cout.flush();
    std::cerr << summary.str();
}

// A thin archive verifies, but doesn't have everything that was signed.
void check_thin(const zar::ArchiveReader& reader, const Command& cmd)
{
    if (!reader.thin())
        return;
    if (cmd.require_full)
        throw std::runtime_error(cmd.archive + ": a thin copy, which --require-full refuses");
    const auto n = reader.thin()->dropped.size();
    std::cerr << "unzar: note: this is a thin copy, without " << n << (n == 1 ? " directory" : " directories")
              << " of the original" << (cmd.list && cmd.verbose ? "" : " (-lv lists what's missing)") << '\n';
}

int run(Command& cmd)
{
    std::uint64_t warnings = 0;    // besides the extractor's, which it counts
    const auto warn = [&](std::string_view message) {
        ++warnings;
        print_warning(message);
    };
    cmd.options.on_warning = print_warning;

    auto reader = open_archive(cmd.archive, warn, cmd.options.size_limit);
    check_signer(reader, cmd);
    check_thin(reader, cmd);
    if (cmd.list && cmd.verbose && reader.signature())
        print_signature(*reader.signature(), cmd);
    if (cmd.list && cmd.verbose && reader.thin()) {
        for (const auto& path : reader.thin()->dropped)
            std::cout << "not in this thin copy: " << printable(path) << "/\n";
        std::cout << '\n';
    }

    std::vector<zar::Entry> chosen;
    std::set<std::string_view> matched;
    for (const auto& entry : reader.entries())
        if (selected(entry.path, cmd.selections, matched))
            chosen.push_back(entry);
    for (const auto& s : cmd.selections)
        if (!matched.contains(s))
            warn(s + (reader.thin() && reader.thin()->drops(s) ? ": not in this thin copy" : ": not found in archive"));

    const auto groups = zar::group_by_directory(chosen);
    Listing listing(cmd.verbose, cmd.human);
    if (cmd.index_only) {
        zar::ExtractStats stats;
        for (const auto& group : groups) {
            listing.directory(group);
            if (group.entry)
                ++stats.directories;
            for (const auto* entry : group.members) {
                listing.member(*entry);
                switch (entry->type) {
                case zar::EntryType::File:
                    ++stats.files;
                    stats.bytes += entry->size.value_or(0);
                    break;
                case zar::EntryType::Symlink: ++stats.symlinks; break;
                case zar::EntryType::Hardlink: ++stats.hardlinks; break;
                default: break;
                }
            }
        }
        if (cmd.verbose)
            print_summary("listed", stats, warnings, cmd);
        return warnings ? 1 : 0;
    }

    // File data to get through: hard links are copies unless made as links.
    using zar::cli::Progress;
    std::optional<Progress> progress;
    if (cmd.progress && Progress::available()) {
        std::uint64_t total = 0;
        for (const auto& entry : chosen)
            if (entry.type == zar::EntryType::File ||
                (entry.type == zar::EntryType::Hardlink && !cmd.options.hard_links))
                total += entry.size.value_or(0);
        progress.emplace();
        progress->stage("", total);
        cmd.options.on_progress = [&progress](std::uint64_t bytes) { progress->add(bytes); };
    }

    zar::Extractor extractor(reader, cmd.options);
    extractor.prepare(groups);
    for (const auto& group : groups) {
        if (cmd.list)
            Progress::around([&] { listing.directory(group); });
        extractor.enter(group);
        for (const auto* entry : group.members) {
            if (cmd.list)
                Progress::around([&] { listing.member(*entry); });
            extractor.extract(*entry);
        }
    }
    const auto stats = extractor.finish();
    if (progress)
        progress->finish();
    progress.reset();
    warnings += stats.warnings;

    if (cmd.verbose)
        print_summary(cmd.options.mode == zar::ExtractMode::Extract ? "extracted"
                      : cmd.options.mode == zar::ExtractMode::Test  ? "tested"
                                                                    : "scanned",
                      stats, warnings, cmd);
    return warnings ? 1 : 0;
}

} // namespace

int main(int argc, char** argv)
{
    try {
        auto cmd = parse(argc, argv);
        return cmd ? run(*cmd) : 0;
    } catch (const UsageError& e) {
        if (*e.what())
            std::cerr << "unzar: " << e.what() << '\n';
        std::cerr << "Try 'unzar --help' for more information.\n";
        return 2;
    } catch (const std::exception& e) {
        print_warning(e.what());
        return 2;
    }
}
