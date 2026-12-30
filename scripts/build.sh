#!/bin/sh
# Copyright (C) 2026 Joseph Maloney
# SPDX-License-Identifier: BSD-2-Clause
#
# build.sh <target>: cross-build (on Linux, as CI does) the plugins
# targets/<target>/plugins.list names, check them, and pack
# out/archives/webkit-media-plugins-<target>.tar.zst (the plugins, flat, as
# they go in Library/WebKit/Plugins, and PLUGINS-INFO) with its .sha256.
#
# build.sh --here <stage>: build them from source on this system with its
# own compiler (gmake build), check them the same way and put them in
# <stage> for gmake install. On a system with a target, exactly that
# target's plugins; elsewhere, whichever plugins.make finds a service for.
# BUILD_PLUGINS="a b" names others.
#
# The plugins are plain C: they need only the target's C library and
# headers (webkit-runtime's FreeBSD sysroot for the target) and, for a
# NextBSD target, WindowServer's and camerad's client libraries, taken from
# NextBSD's releases. No WebKit, GLib or GStreamer, so no RUNPATH: NextBSD
# finds its service libraries in /usr/lib and /usr/lib/system.
#
# Cross needs: clang and lld, GNU make, curl, zstd, tar, sha256sum.
# Variables: OUTROOT (default out/), RUNTIME_RELEASES, NEXTBSD_RELEASES, MAKE.

set -eu

die() { echo "build: $*" >&2; exit 1; }
say() { echo "build: $*" >&2; }

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"
make=${MAKE:-$(command -v gmake || command -v make)}
out=${OUTROOT:-$root/out}

# check <dir> <plugins> <machine>: each plugin is there, for <machine>,
# exports wkmedia_plugin_entry, has no RUNPATH, and needs only the C
# library and its own service's library.
check() {
	readelf=$(command -v llvm-readelf || command -v readelf)
	nm=$(command -v llvm-nm || command -v nm)
	failed=0
	for p in $2; do
		so=$1/$p.so
		[ -f "$so" ] || { echo "build: FAIL: $p wasn't built"; failed=1; continue; }
		"$readelf" -h "$so" | grep -qi "Machine:.*$3" || { echo "build: FAIL: $p.so isn't for $3"; failed=1; }
		"$nm" -D --defined-only "$so" | grep -q " T wkmedia_plugin_entry$" ||
			{ echo "build: FAIL: $p.so doesn't export wkmedia_plugin_entry"; failed=1; }
		! "$readelf" -d "$so" | grep -q '(RUNPATH)\|(RPATH)' || { echo "build: FAIL: $p.so has a RUNPATH"; failed=1; }
		needed=$("$readelf" -d "$so" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p')
		for n in $needed; do
			case $p:$n in
			*:libc.so.7|*:libm.so.5|*:libthr.so.3) ;;	# FreeBSD's C library
			*:libc.so.6|*:libm.so.6|*:libpthread.so.0|*:libdl.so.2) ;;	# glibc (gmake build on Linux)
			wsdisplay:libWindowServerClient.so.1) ;;
			camerad:libCameraClient.so.1) ;;
			x11display:libX11.so.6|x11display:libXext.so.6) ;;
			*) echo "build: FAIL: $p.so needs $n"; failed=1 ;;
			esac
		done
		echo "build: $p.so needs: $(echo $needed)"
	done
	[ "$failed" = 0 ] || die "checks failed"
}

# info <target> <plugins> <how>: PLUGINS-INFO, which stage.sh, install.sh and
# uninstall.sh read.
info() {
	echo "TARGET=$1"
	echo "PLUGINS=$(echo $2)"
	echo "ABI=$(sed -n 's/^#define WKMEDIA_ABI_MAJOR \([0-9]*\)$/\1/p' include/wkmedia/wkmedia-plugin.h).$(sed -n 's/^#define WKMEDIA_ABI_MINOR \([0-9]*\)$/\1/p' include/wkmedia/wkmedia-plugin.h)"
	echo "BUILT=$3"
	echo "COMMIT=$(git -c safe.directory="$root" -C "$root" rev-parse HEAD 2>/dev/null || echo "${GITHUB_SHA:-unknown}")"
}

machine_of() {
	case $1 in amd64|x86_64) echo 'x86[-_]64' ;; arm64|aarch64) echo 'aarch64' ;; *) die "unknown architecture $1" ;; esac
}

listed() { sed 's/#.*//' "targets/$1/plugins.list" | awk 'NF { print $1 }'; }

if [ "${1:-}" = --here ]; then
	stage=${2:?usage: build.sh --here <stage>}
	target=$("$root/scripts/target.sh")
	obj=$root/obj/build
	if [ -n "${BUILD_PLUGINS:-}" ]; then
		want=$BUILD_PLUGINS
	elif [ -n "$target" ]; then
		want=$(listed "$target")
	else
		want=
	fi
	if [ -n "$want" ]; then
		"$make" -f plugins.make OBJ="$obj" BUILD_PLUGINS="$(echo $want)"
	else
		"$make" -f plugins.make OBJ="$obj"
		want=$(cd "$obj" && for f in *.so; do [ -f "$f" ] && echo "${f%.so}"; done)
	fi
	[ -n "$want" ] || { say "nothing to build here (no service of a plugin)"; exit 0; }
	check "$obj" "$want" "$(machine_of "$(uname -m)")"
	[ ! -e "$stage" ] || mv "$stage" "$stage.old.$$"
	mkdir -p "$stage"
	for p in $want; do cp "$obj/$p.so" "$stage/$p.so"; done
	info "${target:-$(uname -s)-$(uname -m)}" "$want" here >"$stage/PLUGINS-INFO"
	say "staged in $stage: $(echo $want); gmake install installs them"
	exit 0
fi

target=${1:?usage: build.sh <target> | --here <stage>}
tdir=$root/targets/$target
[ -f "$tdir/target.env" ] || die "no target $target (see targets/)"
# shellcheck disable=SC1091
. "$tdir/target.env"
: "${ARCH:?} ${TRIPLE:?} ${SYSROOT_NAME:?}"
for t in clang ld.lld "$make" curl zstd tar sha256sum; do
	command -v "$t" >/dev/null 2>&1 || die "needs $t"
done

dl=$out/downloads
mkdir -p "$dl"
rbase=${RUNTIME_RELEASES:-https://github.com/webkit-on-gnustep/webkit-runtime/releases/download}
nbase=${NEXTBSD_RELEASES:-https://github.com/nextbsd}

# fetch <url-dir> <file>: download <file> and its .sha256 and check them;
# prints the checksum.
fetch() {
	curl -fsSL -o "$dl/$2.sha256.new" "$1/$2.sha256" || die "download failed: $1/$2.sha256"
	want=$(cut -d' ' -f1 <"$dl/$2.sha256.new")
	if [ ! -f "$dl/$2" ] || [ "$(sha256sum "$dl/$2" | cut -d' ' -f1)" != "$want" ]; then
		say "downloading $2"
		curl -fsSL -o "$dl/$2.part" "$1/$2" || die "download failed: $1/$2"
		[ "$(sha256sum "$dl/$2.part" | cut -d' ' -f1)" = "$want" ] || die "$2 doesn't match its .sha256"
		mv "$dl/$2.part" "$dl/$2"
	fi
	mv "$dl/$2.sha256.new" "$dl/$2.sha256"
	echo "$want"
}

# The sysroot: the same FreeBSD one the engine and gstreamer-plugins build
# against.
ssum=$(fetch "$rbase/sysroots" "sysroot-$SYSROOT_NAME.tar.zst")
sysroot=$out/roots/$target-$(echo "$ssum" | cut -c1-12)
if [ ! -d "$sysroot/usr/include" ]; then
	say "unpacking the sysroot"
	tmp=$out/roots/.unpack-$$
	mkdir -p "$tmp"
	zstd -dc <"$dl/sysroot-$SYSROOT_NAME.tar.zst" | tar -C "$tmp" -xf -
	[ -f "$tmp/usr/include/stdio.h" ] || die "sysroot-$SYSROOT_NAME.tar.zst has no usr/include/stdio.h"
	mv "$tmp" "$sysroot"
fi

# NextBSD's client libraries, only their headers and libraries (no .pc
# files, which name NextBSD's own folders).
if [ "${OS:-}" = nextbsd ]; then
	for spec in nextbsd-desktop:./usr/include/WindowServer:./usr/lib/libWindowServerClient.so:./usr/lib/libWindowServerClient.so.1 \
	    nextbsd-userland:./usr/include/CameraClient:./usr/lib/system/libCameraClient.so:./usr/lib/system/libCameraClient.so.1; do
		repo=${spec%%:*} members=$(echo "${spec#*:}" | tr ':' ' ')
		f=$repo-$NEXTBSD_ARCH.tar.gz
		if [ ! -f "$dl/$f" ]; then
			say "downloading $f"
			curl -fsSL -o "$dl/$f.part" "$nbase/$repo/releases/download/continuous/$f" || die "download failed: $f"
			mv "$dl/$f.part" "$dl/$f"
		fi
		# shellcheck disable=SC2086
		tar -C "$sysroot" -xzf "$dl/$f" $members || die "$f lacks $members"
		say "staged from $repo: $members"
	done
fi

# Exactly the listed plugins, with the target's compiler and the sysroot.
want=$(listed "$target")
obj=$out/build/$target
[ ! -e "$obj" ] || mv "$obj" "$out/build/.old-$target-$$"
"$make" -f plugins.make OBJ="$obj" BUILD_PLUGINS="$(echo $want)" SYSROOT="$sysroot" PKG_CONFIG=false \
	CC="clang --target=$TRIPLE --sysroot=$sysroot" \
	LDFLAGS="-fuse-ld=lld -Wl,--allow-shlib-undefined"
check "$obj" "$want" "$(machine_of "$ARCH")"

# The archive: the plugins, flat, and what they were built from.
stage=$obj/stage
mkdir -p "$stage" "$out/archives"
for p in $want; do cp "$obj/$p.so" "$stage/$p.so"; done
{
	info "$target" "$want" ci
	echo "SYSROOT=sysroot-$SYSROOT_NAME $ssum"
} >"$stage/PLUGINS-INFO"
name=webkit-media-plugins-$target.tar.zst
tar -C "$stage" -cf - . | zstd -q -19 >"$out/archives/$name"
(cd "$out/archives" && sha256sum "$name" >"$name.sha256")
say "packed $out/archives/$name: $(echo $want)"
