#!/bin/sh
# Copyright (C) 2026 Joseph Maloney
# SPDX-License-Identifier: BSD-2-Clause
#
# stage.sh (gmake): download this system's plugins from the release (or take
# PLUGINS=path.tar.zst), check them against their .sha256, and unpack them
# into STAGE. What's already staged for this system is kept (gmake install
# runs this again), and so are plugins gmake build made here; gmake clean
# starts over. Nothing for a system without plugins of its own.
#
# PLUGINS_REPO (owner/name on GitHub) is where the releases are.
set -eu
die() { echo "webkit-media-plugins: $*" >&2; exit 1; }
say() { echo "webkit-media-plugins: $*" >&2; }

root=$(cd "$(dirname "$0")/.." && pwd)
: "${STAGE:?}"
if [ -z "${PLUGINS:-}" ] && [ -z "${PLUGINS_TARGET:-}" ] && [ -f "$STAGE/PLUGINS-INFO" ] &&
    grep -qx 'BUILT=here' "$STAGE/PLUGINS-INFO"; then
	say "using the plugins built here: $(sed -n 's/^PLUGINS=//p' "$STAGE/PLUGINS-INFO")"
	exit 0
fi
target=$("$root/scripts/target.sh")
if [ -z "$target" ]; then
	say "$(uname -s) $(uname -m) has no plugins of its own; nothing to do (WebKit works without them)"
	exec mkdir -p "$STAGE"
fi
name=webkit-media-plugins-$target.tar.zst
if [ -z "${PLUGINS:-}" ] && [ -f "$STAGE/PLUGINS-INFO" ] &&
    [ "$(sed -n 's/^TARGET=//p' "$STAGE/PLUGINS-INFO")" = "$target" ]; then
	say "already staged for $target: $(sed -n 's/^PLUGINS=//p' "$STAGE/PLUGINS-INFO")"
	exit 0
fi
dl=$root/obj/downloads
mkdir -p "$dl"
if [ -n "${PLUGINS:-}" ]; then
	archive=$PLUGINS
	[ -f "$archive" ] || die "no $archive"
else
	base=https://github.com/${PLUGINS_REPO:-webkit-on-gnustep/webkit-media-plugins}/releases/download/${PLUGINS_RELEASE:-continuous}
	download() {
		if command -v fetch >/dev/null 2>&1; then fetch -q -o "$2" "$1"; else curl -fsSL -o "$2" "$1"; fi
	}
	download "$base/$name.sha256" "$dl/$name.sha256" || die "can't download $base/$name.sha256"
	download "$base/$name" "$dl/$name" || die "can't download $base/$name"
	want=$(cut -d' ' -f1 <"$dl/$name.sha256")
	have=$(sha256 -q "$dl/$name" 2>/dev/null || sha256sum "$dl/$name" | cut -d' ' -f1)
	[ "$want" = "$have" ] || die "$name doesn't match its .sha256"
	archive=$dl/$name
fi
# Unpacked beside the stage and checked there first, so a wrong archive
# leaves what was staged alone.
new=$STAGE.new.$$
mkdir -p "$new"
zstd -dc <"$archive" | tar -C "$new" -xf -
[ -f "$new/PLUGINS-INFO" ] || die "$archive has no PLUGINS-INFO: not a webkit-media-plugins build"
got=$(sed -n 's/^TARGET=//p' "$new/PLUGINS-INFO")
[ "$got" = "$target" ] || die "$archive is for $got, not $target"
for p in $(sed -n 's/^PLUGINS=//p' "$new/PLUGINS-INFO"); do
	[ -f "$new/$p.so" ] || die "$archive lacks $p.so"
done
[ ! -e "$STAGE" ] || mv "$STAGE" "$STAGE.old.$$"
mv "$new" "$STAGE"
say "staged for $target: $(sed -n 's/^PLUGINS=//p' "$STAGE/PLUGINS-INFO")"
