#!/bin/sh
# Copyright (C) 2026 Joseph Maloney
# SPDX-License-Identifier: BSD-2-Clause
#
# install.sh <folder> (gmake install): copy the staged plugins into the
# domain's Library/WebKit/Plugins (or its <cpu>-<os> folder), with their
# PLUGINS-INFO, which uninstall.sh reads.
set -eu
: "${STAGE:?}"
dest=${1:?usage: install.sh <folder>}
[ -f "$STAGE/PLUGINS-INFO" ] || { echo "webkit-media-plugins: nothing to install for this system" >&2; exit 0; }
plugins=$(sed -n 's/^PLUGINS=//p' "$STAGE/PLUGINS-INFO")
[ -n "$plugins" ] || { echo "webkit-media-plugins: nothing to install for this system" >&2; exit 0; }
mkdir -p "$dest"
for p in $plugins; do
	# A new file beside the old, then renamed over it: a web process that
	# has the old one loaded keeps it.
	install -m 0755 "$STAGE/$p.so" "$dest/.$p.so.new"
	mv -f "$dest/.$p.so.new" "$dest/$p.so"
	echo "webkit-media-plugins: installed $dest/$p.so" >&2
done
install -m 0644 "$STAGE/PLUGINS-INFO" "$dest/PLUGINS-INFO"
