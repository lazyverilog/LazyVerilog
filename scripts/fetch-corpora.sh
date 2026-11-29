#!/usr/bin/env bash
# Fetch the RTL corpora pinned in tests/rtl/corpora.lock, one shallow commit each.
# They used to be git submodules; plugin managers that clone submodules
# recursively (Neovim's vim.pack) then downloaded them for every user (#217).
#
#   scripts/fetch-corpora.sh              # all
#   scripts/fetch-corpora.sh cva6 ibex    # by name (last path component)
set -euo pipefail
cd "$(dirname "$0")/.."
lock=tests/rtl/corpora.lock

for name in "$@"; do
    grep -q "^[^#]*/$name " "$lock" || { echo "error: no corpus '$name' in $lock" >&2; exit 2; }
done

while read -r path url sha; do
    case $path in ''|'#'*) continue ;; esac
    sha=${sha%$'\r'}
    if [ $# -gt 0 ] && [[ " $* " != *" ${path##*/} "* ]]; then continue; fi
    if [ -e "$path/.git" ] && [ "$(git -C "$path" rev-parse HEAD 2>/dev/null)" = "$sha" ]; then
        echo "skip   $path (at ${sha:0:12})"
        continue
    fi
    echo "fetch  $path @ ${sha:0:12} from $url"
    mkdir -p "$path"
    [ -e "$path/.git" ] || git -C "$path" init -q
    git -C "$path" fetch -q --depth 1 "$url" "$sha" &&
        git -C "$path" -c advice.detachedHead=false checkout -q FETCH_HEAD ||
        { echo "error: fetching $path failed" >&2; exit 1; }
done < "$lock"
