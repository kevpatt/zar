// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Kevin H. Patterson
//
// rezar — add, replace, or delete paths in an archive, writing a new one.
#include "cli.hpp"
#include "create_options.hpp"
#include "progress.hpp"
#include "zar/archive_reader.hpp"
#include "zar/creator.hpp"
#include "zar/editor.hpp"
#include "zar/thinner.hpp"

#include <algorithm>
#include <fstream>
#include <getopt.h>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;

constexpr std::string_view kDescription =
    "Writes a new archive: a copy of ARCHIVE with paths added, replaced, or\n"
    "deleted. What's kept is copied as it is, never decompressed or\n"
    "recompressed, and the space of what's deleted is reclaimed.";

constexpr std::string_view kUsage = R"(usage: rezar [options] -o OUTPUT ARCHIVE
       rezar --thin=NAME[,NAME...] [--verify=PUBFILE] -o OUTPUT ARCHIVE
       rezar --merge-thin [--verify=PUBFILE] -o OUTPUT ARCHIVE...

  -o, --output=FILE      the new archive (required; never ARCHIVE itself)
  -y, --yes              overwrite OUTPUT if it exists
  -C, --directory=DIR    read the paths to add from DIR (default: the
                         current directory)
      --add-list=FILE    add the paths listed in FILE ('-' for standard
                         input), which must not be in the archive yet
      --replace-list=FILE
                         replace the paths listed; they must be there
      --add-replace-list=FILE
                         add the paths listed, or replace them if they're
                         there
      --delete-list=FILE delete the paths listed
      --add=PATH, --replace=PATH, --add-replace=PATH, --delete=PATH
                         the same for one PATH; each may be repeated
  -0, --null             lists are separated by NUL bytes, not newlines
  -n, --dry-run          show what would change, and write nothing
      --dedup=on|off|deep
                         store identical new chunks only once (on, the
                         default); deep also reuses identical blocks already
                         in the archive, decompressing those of the same
                         length to compare them
      --align[=N]        align block payloads, and the archive's end, to N
                         bytes (default: as in ARCHIVE; with no N, the CPU's
                         cache-line size)
      --head-index[=on|off]
                         also put the index at the front, so the archive
                         can be extracted from a pipe (default: as in
                         ARCHIVE; on without a value)
      --verify=PUBFILE   first check that ARCHIVE is signed by this public
                         key; may be repeated, for several. Hashes in
                         ARCHIVE are always checked as blocks are copied.
      --read-devices     store a disk device listed as a file to add or
                         replace (with -C /dev: --add=rdisk4), or a symlink
                         to one, as a file holding the disk's contents;
                         devices in directories are still skipped
  -v, --verbose          list paths as they are added, and print a summary
      --progress         show progress on the terminal: how much is done,
                         the compression ratio so far, the rate, and the
                         time left
      --help             show this help
      --version          show version information

Thin copies leave out directories that a signed archive's publisher lets them
(zar --slices), such as builds for other machines, and keep its signature:
      --thin=NAME[,NAME...]
                         of the directories that may be left out and share
                         a parent, keep the first NAME there is, and drop the
                         others. Repeat it to keep more than one.
      --thin-allow-empty let --thin drop all of them where no NAME matches,
                         which is an error otherwise
      --thin-drop=PATH   drop this directory; may be repeated
      --plan             with --thin or --thin-drop: instead of writing a
                         copy, print the parts of ARCHIVE's file it needs
                         after its head, as "POSITION LENGTH" lines. ARCHIVE
                         may be just the head (see rezar(1)).
      --merge-thin       combine thin copies of one archive: OUTPUT lacks
                         only what they all do

Hashes and signatures. The new archive keeps ARCHIVE's hashes (and hashes
what's added, too), but not its signature, since its root is new:
)";

constexpr std::string_view kUsageMiddle = R"(
For the files added, as with zar:
)";

constexpr std::string_view kUsageTail = R"(
PATH is a path in the archive, and what's added there is read from DIR/PATH:
  a/b       the file or symlink a/b (not followed)
  a/d/      the directory a/d alone; deleted only if it's empty
  a/d/**    the directory a/d and everything below it
Deletions come first, then additions, so the order of lines doesn't matter,
but a path may be listed only once. Missing parent directories are added
too. A hard link to a file that's deleted or replaced keeps the old content.
On the command line, quote 'a/d/**', or the shell may expand it. Solid
archives can't be edited: everything in them would be recompressed.

Short options can be combined, as in -yv0; -j's count must be attached (-j4).
)";

using zar::cli::printable;
using zar::cli::UsageError;

enum LongOnly {
    kAddList = 256,    // past every short option
    kProgress,
    kReadDevices,
    kReplaceList,
    kAddReplaceList,
    kDeleteList,
    kAdd,
    kReplace,
    kAddReplace,
    kDelete,
    kDedup,
    kHeadIndex,
    kVerify,
    kThin,
    kThinAllowEmpty,
    kThinDrop,
    kPlan,
    kMergeThin,
    kHelp,
    kVersion,
};

struct Command {
    zar::CreateOptions options;
    std::string archive;
    std::vector<std::string> more_archives;    // --merge-thin
    zar::ThinChoice thin;
    bool plan = false;
    bool merge_thin = false;
    std::string output;
    fs::path directory = ".";
    bool overwrite = false;
    bool null_separated = false;
    bool dry_run = false;
    bool verbose = false;
    bool progress = false;
    std::optional<std::uint8_t> align_log2;    // unset: as in the archive
    std::optional<bool> head_index;            // unset: as in the archive
    std::vector<zar::PublicKey> verify;        // --verify: accepted signers of ARCHIVE
    zar::EditLists lists;
    // (which list, file), read once the options are all known
    std::vector<std::pair<std::vector<std::string> zar::EditLists::*, std::string>> list_files;

    bool thinning() const { return !thin.keep.empty() || !thin.drop.empty(); }
};

// --thin's comma-separated names.
std::vector<std::string> parse_names_list(std::string_view text)
{
    std::vector<std::string> names;
    for (;;) {
        const auto comma = text.find(',');
        const auto name = text.substr(0, comma);
        if (name.empty() || name.find('/') != std::string_view::npos)
            throw UsageError("--thin takes directories' names, separated by commas, not paths");
        names.emplace_back(name);
        if (comma == std::string_view::npos)
            return names;
        text.remove_prefix(comma + 1);
    }
}

void print_help()
{
    zar::cli::print_banner(std::cout, "rezar", kDescription);
    std::cout << kUsage << zar::cli::kSigningOptionsHelp << kUsageMiddle << zar::cli::kCreateOptionsHelp
              << kUsageTail;
}

// Returns nullopt when the command was fully handled (--help, --version).
std::optional<Command> parse(int argc, char** argv)
{
    static const auto kOptions = zar::cli::option_table({
        {"output", required_argument, nullptr, 'o'},
        {"yes", no_argument, nullptr, 'y'},
        {"directory", required_argument, nullptr, 'C'},
        {"add-list", required_argument, nullptr, kAddList},
        {"replace-list", required_argument, nullptr, kReplaceList},
        {"add-replace-list", required_argument, nullptr, kAddReplaceList},
        {"delete-list", required_argument, nullptr, kDeleteList},
        {"add", required_argument, nullptr, kAdd},
        {"replace", required_argument, nullptr, kReplace},
        {"add-replace", required_argument, nullptr, kAddReplace},
        {"delete", required_argument, nullptr, kDelete},
        {"null", no_argument, nullptr, '0'},
        {"dry-run", no_argument, nullptr, 'n'},
        {"dedup", required_argument, nullptr, kDedup},
        {"head-index", optional_argument, nullptr, kHeadIndex},
        {"verify", required_argument, nullptr, kVerify},
        {"thin", required_argument, nullptr, kThin},
        {"thin-allow-empty", no_argument, nullptr, kThinAllowEmpty},
        {"thin-drop", required_argument, nullptr, kThinDrop},
        {"plan", no_argument, nullptr, kPlan},
        {"merge-thin", no_argument, nullptr, kMergeThin},
        {"verbose", no_argument, nullptr, 'v'},
        {"progress", no_argument, nullptr, kProgress},
        {"read-devices", no_argument, nullptr, kReadDevices},
        {"help", no_argument, nullptr, kHelp},
        {"version", no_argument, nullptr, kVersion},
    });

    Command cmd;
    auto& lists = cmd.lists;
    int c;
    bool editing = false;    // given an option that only makes sense for an edit
    while ((c = ::getopt_long(argc, argv, "o:yC:0nvl:j::", kOptions.data(), nullptr)) != -1) {
        if (zar::cli::parse_create_option(c, optarg, cmd.options)) {
            editing = true;
            continue;
        }
        constexpr int kForThinToo[] = {'o', 'y', 'v', kVerify, kThin, kThinAllowEmpty, kThinDrop, kPlan, kMergeThin};
        editing = editing || std::ranges::find(kForThinToo, c) == std::end(kForThinToo);
        const std::string_view arg = optarg ? optarg : "";
        switch (c) {
        case 'o': cmd.output = arg; break;
        case 'y': cmd.overwrite = true; break;
        case 'C': cmd.directory = std::string(arg); break;
        case kAddList: cmd.list_files.emplace_back(&zar::EditLists::add, arg); break;
        case kReplaceList: cmd.list_files.emplace_back(&zar::EditLists::replace, arg); break;
        case kAddReplaceList: cmd.list_files.emplace_back(&zar::EditLists::add_replace, arg); break;
        case kDeleteList: cmd.list_files.emplace_back(&zar::EditLists::remove, arg); break;
        case kAdd: lists.add.emplace_back(arg); break;
        case kReplace: lists.replace.emplace_back(arg); break;
        case kAddReplace: lists.add_replace.emplace_back(arg); break;
        case kDelete: lists.remove.emplace_back(arg); break;
        case '0': cmd.null_separated = true; break;
        case 'n': cmd.dry_run = true; break;
        case kDedup:
            if (arg == "on" || arg == "deep")
                cmd.options.dedup = true;
            else if (arg == "off")
                cmd.options.dedup = false;
            else
                throw UsageError("--dedup must be on, off, or deep");
            cmd.options.dedup_copied = arg == "deep";
            break;
        case zar::cli::kAlign: cmd.align_log2 = zar::cli::parse_alignment(optarg); break;
        case kVerify: cmd.verify.push_back(zar::read_public_key(arg)); break;
        case kHeadIndex:
            if (!optarg || arg == "on")
                cmd.head_index = true;
            else if (arg == "off")
                cmd.head_index = false;
            else
                throw UsageError("--head-index must be on or off");
            break;
        case kThin: cmd.thin.keep.push_back(parse_names_list(arg)); break;
        case kThinAllowEmpty: cmd.thin.allow_empty = true; break;
        case kThinDrop: cmd.thin.drop.emplace_back(arg); break;
        case kPlan: cmd.plan = true; break;
        case kMergeThin: cmd.merge_thin = true; break;
        case 'v': cmd.verbose = true; break;
        case kProgress: cmd.progress = true; break;
        case kReadDevices: cmd.options.read_devices = true; break;
        case kHelp:
            print_help();
            return std::nullopt;
        case kVersion:
            zar::cli::print_version(std::cout, "rezar");
            return std::nullopt;
        default:
            throw UsageError("");    // getopt has already described the problem
        }
    }

    zar::cli::finish_signing_options(cmd.options);
    if (optind >= argc)
        throw UsageError("no archive given");
    cmd.archive = argv[optind++];
    if (cmd.thinning() && cmd.merge_thin)
        throw UsageError("make a thin copy or merge some, one at a time");
    if ((cmd.thinning() || cmd.merge_thin) && editing)
        throw UsageError("a thin copy is what was signed, without what may be left out; nothing else in it can "
                         "change, so other options don't go with --thin, --thin-drop, or --merge-thin");
    if (cmd.plan && !cmd.thinning())
        throw UsageError("--plan goes with --thin or --thin-drop");
    if (cmd.thin.allow_empty && cmd.thin.keep.empty())
        throw UsageError("--thin-allow-empty goes with --thin");
    if (cmd.plan && !cmd.output.empty())
        throw UsageError("--plan writes nothing, so it takes no -o");
    if (cmd.merge_thin)
        cmd.more_archives.assign(argv + optind, argv + argc);
    else if (optind < argc)
        throw UsageError("one ARCHIVE at a time; paths go in lists, or after --add and the like");
    if (cmd.archive == "-")
        throw UsageError("the archive must be a file; rezar reads it at random");
    if (cmd.output.empty() && !cmd.dry_run && !cmd.plan)
        throw UsageError("-o is needed, to name the new archive");
    if (cmd.output == "-")
        throw UsageError("the new archive must be a file");
    std::size_t from_stdin = 0;
    for (const auto& [list, file] : cmd.list_files)
        from_stdin += file == "-";
    if (from_stdin > 1)
        throw UsageError("only one list can come from standard input");
    return cmd;
}

std::vector<std::string> read_list(const std::string& file, bool null_separated)
{
    std::string text;
    if (file == "-") {
        text.assign(std::istreambuf_iterator<char>(std::cin), {});
    } else {
        std::ifstream in(file, std::ios::binary);
        if (!in)
            throw std::runtime_error(file + ": can't read this list");
        text.assign(std::istreambuf_iterator<char>(in), {});
    }
    return zar::split_list(text, null_separated);
}

void print_warning(std::string_view message)
{
    zar::cli::Progress::around([&] { std::cerr << "rezar: " << printable(message) << '\n'; });
}

// Whether `a` and `b` name the same existing file.
bool same_file(const std::string& a, const std::string& b)
{
    struct stat sa {}, sb {};
    return ::stat(a.c_str(), &sa) == 0 && ::stat(b.c_str(), &sb) == 0 && sa.st_dev == sb.st_dev &&
           sa.st_ino == sb.st_ino;
}

void print_plan(const zar::EditPlan& plan)
{
    for (const auto& path : plan.removed)
        std::cout << "- " << printable(path) << '\n';
    for (const auto& a : plan.additions)
        std::cout << "+ " << printable(a.path)
                  << (a.kind == zar::Addition::Kind::Tree        ? "/**"
                      : a.kind == zar::Addition::Kind::Directory ? "/"
                                                                 : "")
                  << '\n';
    std::cout << plan.keep.size() << " entries kept, " << plan.deleted << " deleted, "
              << plan.removed.size() - plan.deleted << " replaced, " << plan.additions.size()
              << " paths to add\n";
}

void check_signer(const zar::ArchiveReader& source, const std::string& name, const Command& cmd)
{
    if (cmd.verify.empty())
        return;
    if (!source.signature())
        throw std::runtime_error(name + ": not signed, so it can't be verified");
    if (!source.signed_by(cmd.verify))
        throw std::runtime_error(name + ": not signed by any key given to --verify");
}

// --thin, --thin-drop, and --merge-thin.
int run_thin(const Command& cmd)
{
    std::vector<std::string> names{cmd.archive};
    names.insert(names.end(), cmd.more_archives.begin(), cmd.more_archives.end());
    std::vector<zar::ArchiveReader> sources;
    for (const auto& name : names) {
        sources.push_back(zar::ArchiveReader::open(name, print_warning));
        check_signer(sources.back(), name, cmd);
        if (!cmd.output.empty() && same_file(name, cmd.output))
            throw std::runtime_error(cmd.output + ": that's an archive being read; write the new one elsewhere");
    }

    std::vector<std::string> dropped;
    if (!cmd.merge_thin) {
        dropped = zar::choose_dropped(sources.front(), cmd.thin);
        if (cmd.plan) {
            for (const auto& range : zar::plan_thin(sources.front(), dropped))
                std::cout << range.position << ' ' << range.length << '\n';
            return 0;
        }
    }

    auto out = zar::Output::create_file(cmd.output, cmd.overwrite);
    zar::ThinStats stats;
    if (cmd.merge_thin) {
        std::vector<const zar::ArchiveReader*> all;
        for (const auto& source : sources)
            all.push_back(&source);
        stats = zar::merge_thin(out, all);
    } else {
        stats = zar::write_thin(out, sources.front(), dropped);
    }
    out.commit();
    if (stats.dropped.empty())
        std::cerr << "rezar: note: nothing is left out, so this is a full archive\n";
    if (cmd.verbose) {
        for (const auto& path : stats.dropped)
            std::cerr << "left out " << printable(path) << "/\n";
        std::cerr << "copied " << stats.blocks << " blocks (" << zar::cli::human_size(stats.copied_bytes)
                  << ") as they were, signature kept: " << zar::cli::human_size(stats.archive_bytes) << '\n';
    }
    return 0;
}

int run(Command& cmd)
{
    if (cmd.thinning() || cmd.merge_thin)
        return run_thin(cmd);

    for (const auto& [list, file] : cmd.list_files) {
        auto items = read_list(file, cmd.null_separated);
        (cmd.lists.*list).insert((cmd.lists.*list).end(), items.begin(), items.end());
    }

    auto source = zar::ArchiveReader::open(cmd.archive, print_warning);
    check_signer(source, cmd.archive, cmd);
    if (source.thin())
        std::cerr << "rezar: note: " << printable(cmd.archive)
                  << " is a thin copy; the new archive won't have what it lacks either\n";
    const auto plan = zar::plan_edit(source.entries(), cmd.lists);
    if (cmd.dry_run) {
        print_plan(plan);
        return 0;
    }
    if (same_file(cmd.archive, cmd.output))
        throw std::runtime_error(cmd.output + ": that's the archive being edited; write the new one elsewhere");

    // Like the archive, unless asked otherwise.
    const auto& header = source.header();
    auto& options = cmd.options;
    options.align_log2 = cmd.align_log2.value_or(header.align_log2);
    options.head_index = cmd.head_index.value_or(header.index_offset < 0);
    options.on_warning = print_warning;
    using zar::cli::Progress;
    if (cmd.verbose)
        options.on_entry = [](std::string_view path) {
            Progress::around([&] { std::cerr << printable(path) << '\n'; });
        };

    auto out = zar::Output::create_file(cmd.output, cmd.overwrite);
    // The files kept, which are copied, and those added, which are read.
    std::optional<Progress> progress;
    if (cmd.progress && Progress::available()) {
        progress.emplace();
        progress->stage("measuring", 0);
        std::uint64_t total = 0;
        for (const auto& entry : plan.keep)
            if (entry.type == zar::EntryType::File)
                total += entry.size.value_or(0);
        // Only files listed on their own may be devices to read, as for zar.
        std::vector<fs::path> files, trees;
        for (const auto& addition : plan.additions)
            if (addition.kind == zar::Addition::Kind::File)
                files.push_back(cmd.directory / addition.path);
            else if (addition.kind == zar::Addition::Kind::Tree)
                trees.push_back(cmd.directory / addition.path);
        total += zar::measure_inputs(files, cmd.options.read_devices) + zar::measure_inputs(trees, false);
        options.on_stage = [&progress, total](std::string_view stage) { progress->stage(stage, total); };
        options.on_progress = [&progress](std::uint64_t bytes) { progress->add(bytes); };
        options.on_written = [&progress](std::uint64_t data, std::uint64_t stored) {
            progress->written(data, stored);
        };
    }
    const auto stats = zar::rebuild_archive(out, source, plan.keep, plan.additions, cmd.directory, options);
    out.commit();
    if (progress)
        progress->finish();
    progress.reset();

    if (cmd.verbose) {
        std::cerr << "kept " << stats.copied_entries << " entries ("
                  << zar::cli::human_size(stats.copied_bytes) << " copied as is), deleted " << plan.deleted
                  << ", replaced " << plan.removed.size() - plan.deleted << "; added " << stats.files
                  << " files, " << stats.directories << " directories, " << stats.symlinks
                  << " symlinks, " << stats.hardlinks << " hard links ("
                  << zar::cli::human_size(stats.input_bytes) << ")";
        if (stats.deduplicated_bytes)
            std::cerr << ", " << zar::cli::human_size(stats.deduplicated_bytes) << " deduplicated";
        if (stats.hole_bytes)
            std::cerr << ", " << zar::cli::human_size(stats.hole_bytes) << " in holes";
        if (stats.signed_by)
            std::cerr << ", signed";
        std::cerr << ": " << zar::cli::human_size(stats.archive_bytes) << '\n';
    }
    return stats.warnings ? 1 : 0;
}

} // namespace

int main(int argc, char** argv)
{
    try {
        auto cmd = parse(argc, argv);
        return cmd ? run(*cmd) : 0;
    } catch (const UsageError& e) {
        if (*e.what())
            std::cerr << "rezar: " << e.what() << '\n';
        std::cerr << "Try 'rezar --help' for more information.\n";
        return 2;
    } catch (const zar::EditError& e) {
        // One problem per line, each naming a listed path.
        std::string_view problems = e.what();
        while (!problems.empty()) {
            const auto end = problems.find('\n');
            print_warning(problems.substr(0, end));
            problems = end == std::string_view::npos ? std::string_view{} : problems.substr(end + 1);
        }
        std::cerr << "rezar: nothing was written\n";
        return 2;
    } catch (const std::exception& e) {
        print_warning(e.what());
        return 2;
    }
}
