#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (C) 2026 Kevin H. Patterson
#
# Runs the zar, unzar, and rezar commands themselves, to check how options
# combine.
#
#   cli_test.sh ZAR UNZAR REZAR

set -u
absolute() { case $1 in /*) echo "$1" ;; *) echo "$PWD/$1" ;; esac; }
zar=$(absolute "$1")
unzar=$(absolute "$2")
rezar=$(absolute "$3")
work=$(mktemp -d "${TMPDIR:-/tmp}/zar-cli-test.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT
failures=0

fail()
{
    echo "FAIL: $*" >&2
    failures=$((failures + 1))
}

# expect STATUS DESCRIPTION COMMAND...: runs COMMAND in a fresh empty
# directory, $work/run, with output in $work/out and $work/err.
expect()
{
    want=$1 what=$2
    shift 2
    rm -rf "$work/run" && mkdir "$work/run"
    (cd "$work/run" && "$@") >"$work/out" 2>"$work/err"
    got=$?
    [ "$got" -eq "$want" ] || fail "$what: exit $got, wanted $want: $(cat "$work/err")"
}

wrote_nothing() { [ -z "$(ls -A "$work/run")" ] || fail "$1: wrote files"; }
extracted() { [ -f "$work/run/proj/sub/b.txt" ] || fail "$1: didn't extract"; }
listed() { grep -q 'b\.txt' "$work/out" || fail "$1: didn't list"; }
not_listed() { [ ! -s "$work/out" ] || fail "$1: listed"; }
said() { grep -q -e "$2" "$work/err" || fail "$1: no '$2' in: $(cat "$work/err")"; }

mkdir -p "$work/proj/sub"
echo hello >"$work/proj/a.txt"
echo world >"$work/proj/sub/b.txt"
archive=$work/proj.zar

# zar: combined flags, and -l's level attached or separate.
expect 0 "zar -yvl19" "$zar" -yvl19 -o "$archive" "$work/proj"
said "zar -yvl19" 'b\.txt'
expect 0 "zar -myl 19 -j2" "$zar" -myl 19 -j2 -o "$archive" "$work/proj"
expect 0 "zar -mvyj2 -l3" "$zar" -mvyj2 -l3 -o "$work/two.zar" "$work/proj" "$work/proj.zar"
said "zar -mvyj2 -l3" 'proj\.zar'
expect 2 "zar without -y" "$zar" -v -o "$archive" "$work/proj"
said "zar without -y" 'exists'

# A listing on its own reads only the index: a damaged block goes unnoticed
# until --scan or -t asks for the blocks to be checked.
expect 0 "unzar -l" "$unzar" -l "$archive"
listed "unzar -l"; wrote_nothing "unzar -l"
expect 0 "unzar --list" "$unzar" --list "$archive"
listed "unzar --list"; wrote_nothing "unzar --list"
expect 0 "unzar -lv" "$unzar" -lv "$archive"
said "unzar -lv" '^listed 2 files'; wrote_nothing "unzar -lv"
mkdir "$work/big"
dd if=/dev/urandom of="$work/big/r" bs=1024 count=200 2>/dev/null
"$zar" -o "$work/damaged.zar" "$work/big" || fail "zar big"
printf XXXX | dd of="$work/damaged.zar" bs=1 seek=100000 conv=notrunc 2>/dev/null
expect 0 "unzar -l of a damaged block" "$unzar" -l "$work/damaged.zar"
expect 1 "unzar -l --scan of a damaged block" "$unzar" -l --scan "$work/damaged.zar"

# -x adds extraction to a listing, and is the default without one.
expect 0 "unzar -lx" "$unzar" -lx "$archive"
listed "unzar -lx"; extracted "unzar -lx"
expect 0 "unzar --list --extract" "$unzar" --list --extract "$archive"
listed "unzar --list --extract"; extracted "unzar --list --extract"
expect 0 "unzar -lxvh" "$unzar" -lxvh "$archive"
listed "unzar -lxvh"; extracted "unzar -lxvh"; said "unzar -lxvh" '^extracted '
expect 0 "unzar" "$unzar" "$archive"
not_listed "unzar"; extracted "unzar"
expect 0 "unzar -x" "$unzar" -x "$archive"
not_listed "unzar -x"; extracted "unzar -x"
expect 0 "unzar -xj2 -C" "$unzar" -xj2 -C out "$archive"
[ -f "$work/run/out/proj/a.txt" ] || fail "unzar -xj2 -C: didn't extract into out"

# Other modes.
expect 0 "unzar -ltv" "$unzar" -ltv "$archive"
listed "unzar -ltv"; wrote_nothing "unzar -ltv"; said "unzar -ltv" '^tested '
expect 0 "unzar -l --scan" "$unzar" -l --scan "$archive"
listed "unzar -l --scan"; wrote_nothing "unzar -l --scan"
expect 0 "unzar -t" "$unzar" -t "$archive"
not_listed "unzar -t"; wrote_nothing "unzar -t"

# Sparse modes.
for mode in keep auto never; do
    expect 0 "unzar --sparse=$mode" "$unzar" --sparse="$mode" "$archive"
    extracted "unzar --sparse=$mode"
done
expect 2 "unzar --sparse=bogus" "$unzar" --sparse=bogus "$archive"
said "unzar --sparse=bogus" 'keep, auto, or never'

# At most one mode, though repeating one is fine.
for modes in "-xt" "-x --scan" "-lt --scan" "--extract -t"; do
    # shellcheck disable=SC2086
    expect 2 "unzar $modes" "$unzar" $modes "$archive"
    said "unzar $modes" 'only one of'; wrote_nothing "unzar $modes"
done
expect 0 "unzar -xx" "$unzar" -xx "$archive"
extracted "unzar -xx"

# rezar: lists from files and standard input, and safety checks.
mkdir -p "$work/add/proj/sub"
echo new >"$work/add/proj/new.txt"
echo replaced >"$work/add/proj/sub/b.txt"
printf 'proj/new.txt\n' >"$work/add.list"
expect 0 "rezar lists" "$rezar" -C "$work/add" --add-list="$work/add.list" --replace=proj/sub/b.txt \
    -o "$work/edited.zar" "$archive"
expect 0 "unzar the edited archive" "$unzar" "$work/edited.zar"
[ "$(cat "$work/run/proj/new.txt")" = new ] && [ "$(cat "$work/run/proj/sub/b.txt")" = replaced ] &&
    [ "$(cat "$work/run/proj/a.txt")" = hello ] || fail "rezar lists: wrong contents"

expect 0 "rezar --delete-list=-" sh -c "printf 'proj/a.txt\\n' | '$rezar' -yv --delete-list=- -o '$work/deleted.zar' '$archive'"
said "rezar --delete-list=-" 'deleted 1'
expect 0 "rezar -0" sh -c "printf 'proj/sub/**\\0' | '$rezar' -y0 --delete-list=- -o '$work/deleted.zar' '$archive'"
expect 0 "unzar -l the trimmed archive" "$unzar" -l "$work/deleted.zar"
not_listed_b() { ! grep -q 'b\.txt' "$work/out" || fail "$1: still lists b.txt"; }
not_listed_b "rezar -0"

expect 0 "rezar -n" "$rezar" -n --delete=proj/a.txt "$archive"
grep -q '^- proj/a.txt' "$work/out" || fail "rezar -n: didn't show the deletion"
wrote_nothing "rezar -n"

expect 2 "rezar onto itself" "$rezar" -y --delete=proj/a.txt -o "$archive" "$archive"
said "rezar onto itself" 'archive being edited'
expect 2 "rezar without -o" "$rezar" --delete=proj/a.txt "$archive"
said "rezar without -o" '-o is needed'
expect 2 "rezar bad list" "$rezar" --delete=nope -o "$work/never.zar" "$archive"
said "rezar bad list" 'nope: not in the archive'
[ ! -e "$work/never.zar" ] || fail "rezar bad list: wrote an archive"
expect 2 "rezar two stdin lists" "$rezar" --add-list=- --delete-list=- -o "$work/never.zar" "$archive"
said "rezar two stdin lists" 'only one list'
expect 2 "rezar --dedup=bogus" "$rezar" --dedup=bogus -o "$work/never.zar" "$archive"
said "rezar --dedup=bogus" 'on, off, or deep'

# Signing: key pairs, signed archives, and verifying them.
expect 0 "zar --keygen" "$zar" --keygen="$work/k1.key"
expect 0 "zar --keygen, a second key" "$zar" --keygen="$work/k2.key"
case $(ls -l "$work/k1.key") in -rw-------*) ;; *) fail "zar --keygen: secret key isn't mode 600" ;; esac
expect 2 "zar --keygen over a key" "$zar" --keygen="$work/k1.key"
said "zar --keygen over a key" 'already exists'
expect 0 "zar --sign" "$zar" -y --sign="$work/k1.key" --sequence=3 --name=nightly -o "$work/signed.zar" "$work/proj"
expect 0 "unzar --verify" "$unzar" -t --verify="$work/k1.key.pub" "$work/signed.zar"
expect 2 "unzar --verify, wrong key" "$unzar" -t --verify="$work/k2.key.pub" "$work/signed.zar"
said "unzar --verify, wrong key" 'not signed by any key'
expect 0 "unzar --verify, either key" "$unzar" -t --verify="$work/k2.key.pub" --verify="$work/k1.key.pub" "$work/signed.zar"
expect 0 "unzar -lv --verify" "$unzar" -lv --verify="$work/k1.key.pub" "$work/signed.zar"
grep -q '^signed, sequence 3, .*, name nightly$' "$work/out" || fail "unzar -lv: no signature line"
grep -q ': verified$' "$work/out" || fail "unzar -lv: signer not shown verified"
expect 0 "unzar, signature unchecked" "$unzar" -t "$work/signed.zar"
said "unzar, signature unchecked" "signature wasn't checked"
expect 2 "unzar --verify, unsigned" "$unzar" -t --verify="$work/k1.key.pub" "$archive"
said "unzar --verify, unsigned" 'not signed'
expect 2 "zar --sequence without --sign" "$zar" --sequence=1 -o "$work/never.zar" "$work/proj"
said "zar --sequence without --sign" 'go with --sign'
expect 2 "zar --sign --solid" "$zar" --sign="$work/k1.key" --solid=1M -o "$work/never.zar" "$work/proj"
said "zar --sign --solid" 'solid'
expect 0 "rezar --verify --sign" "$rezar" --verify="$work/k1.key.pub" --sign="$work/k2.key" \
    --delete=proj/a.txt -o "$work/resigned.zar" "$work/signed.zar"
expect 0 "unzar --verify the re-signed" "$unzar" -t --verify="$work/k2.key.pub" "$work/resigned.zar"
expect 2 "unzar --verify the re-signed, old key" "$unzar" -t --verify="$work/k1.key.pub" "$work/resigned.zar"

# Thin copies of a signed archive.
for slice in arch_A arch_B lib/arch_A lib/arch_B; do
    mkdir -p "$work/app/$slice"
    echo "code for $slice" > "$work/app/$slice/code"
done
echo config > "$work/app/info.cfg"
key="$work/k1.key.pub"
expect 0 "zar --slices" "$zar" --sign="$work/k1.key" --slices='arch_*' --mtime=1700000000 -o "$work/app.zar" "$work/app"
touch "$work/app/info.cfg"
expect 0 "zar --mtime" "$zar" --sign="$work/k1.key" --slices='arch_*' --mtime=1700000000 -o "$work/app2.zar" "$work/app"
expect 2 "zar --slices with a path" "$zar" --slices=lib/arch_A -o "$work/never.zar" "$work/app"
expect 2 "zar --slices --solid" "$zar" --slices='arch_*' --solid=1M -o "$work/never.zar" "$work/app"
said "zar --slices --solid" "can't be signed"
expect 2 "zar --mtime --all-times" "$zar" --mtime=1 --all-times -o "$work/never.zar" "$work/app"
expect 0 "rezar --thin" "$rezar" --verify="$key" --thin=arch_X,arch_A -o "$work/thinA.zar" "$work/app.zar"
expect 0 "unzar a thin copy" "$unzar" --verify="$key" -x -C "$work/thinA" "$work/thinA.zar"
said "unzar a thin copy" 'thin copy, without 2 directories'
[ -e "$work/thinA/app/lib/arch_A/code" ] && [ ! -e "$work/thinA/app/arch_B" ] || fail "unzar a thin copy: wrong files"
expect 0 "unzar -lv a thin copy" "$unzar" -lv "$work/thinA.zar"
grep -q '^not in this thin copy: app/lib/arch_B/$' "$work/out" || fail "unzar -lv a thin copy: doesn't list what's missing"
expect 2 "unzar --require-full" "$unzar" --require-full -x -C "$work/refused" "$work/thinA.zar"
[ ! -e "$work/refused" ] || fail "unzar --require-full: wrote something"
expect 0 "unzar --require-full, full" "$unzar" --require-full -t "$work/app.zar"
expect 1 "unzar what's left out" "$unzar" -t "$work/thinA.zar" app/arch_B/code
said "unzar what's left out" 'not in this thin copy'
expect 2 "rezar --thin, no match" "$rezar" --thin=arch_X -o "$work/never.zar" "$work/app.zar"
said "rezar --thin, no match" 'nothing would be left'
[ ! -e "$work/never.zar" ] || fail "rezar --thin, no match: wrote an archive"
expect 2 "rezar --thin, not allowed" "$rezar" --thin=arch_A -o "$work/never.zar" "$work/signed.zar"
said "rezar --thin, not allowed" "doesn't allow"
expect 2 "rezar --thin, wrong key" "$rezar" --verify="$work/k2.key.pub" --thin=arch_A -o "$work/never.zar" "$work/app.zar"
expect 2 "rezar --thin with an edit" "$rezar" --thin=arch_A --delete=app/info.cfg -o "$work/never.zar" "$work/app.zar"
expect 0 "rezar --plan" "$rezar" --plan --thin=arch_A "$work/app.zar"
grep -Eq '^[0-9]+ [0-9]+$' "$work/out" || fail "rezar --plan: printed no ranges"
expect 0 "rezar --thin-drop" "$rezar" --thin-drop=app/arch_A -o "$work/dropA.zar" "$work/app.zar"
expect 0 "rezar --merge-thin" "$rezar" --verify="$key" --merge-thin -o "$work/merged.zar" "$work/thinA.zar" "$work/dropA.zar"
expect 0 "unzar the merged" "$unzar" --verify="$key" --require-full -t "$work/merged.zar"
expect 0 "rezar edits a thin copy" "$rezar" --delete=app/info.cfg -o "$work/edited-thin.zar" "$work/thinA.zar"
said "rezar edits a thin copy" 'is a thin copy'

if [ "$failures" -ne 0 ]; then
    echo "$failures failures" >&2
    exit 1
fi
echo "cli_test: all passed"
