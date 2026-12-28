#!/bin/sh
# Puts the SQL engine in vendor/bsqlite: Blood's own bsqlite with bsqlite.patch, which adds a time
# limit for statements. Run it once before the first build, and again when the patch changes.
set -eu
tag=v0.0.25
commit=427981f4d5a53da52eaa1f70b75170bd23c2de46

cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
git -c advice.detachedHead=false clone -q --depth 1 --branch "$tag" --filter=blob:none --sparse https://github.com/anomalyco/blood.git "$tmp/blood"
git -C "$tmp/blood" sparse-checkout set pkg/bsqlite
got=$(git -C "$tmp/blood" rev-parse HEAD)
if [ "$got" != "$commit" ]; then
    echo "$tag is $got, not $commit" >&2
    exit 1
fi
src=$tmp/blood/pkg/bsqlite
# Its tests and tools need other packages.
find "$src" -name '*tests*' -prune -exec rm -rf {} +
rm -rf "$src/oracle" "$src/cabi" "$src/compat"
patch -s -p1 -d "$src" < bsqlite.patch
cp "$tmp/blood/LICENSE" "$src/"
rm -rf bsqlite
mv "$src" bsqlite
