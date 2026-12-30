# webkit-media-plugins

Media plugins a system adds for WebKit, so pages can share the screen, use
cameras and microphones, and choose speakers through that system's own
services. The [engine SDK](https://github.com/webkit-on-gnustep/webkit-engine)
stays the same everywhere; these live beside it. They replace
[gstreamer-plugins](https://github.com/webkit-on-gnustep/gstreamer-plugins)
for the engine's libav media (webkit-on-gnustep/webkit-engine#39): no
GStreamer, and no WebKit internals.

| Plugin | Service | Gives WebKit | Ships for |
|---|---|---|---|
| [`wsdisplay`](plugins/wsdisplay) | NextBSD's WindowServer (`libWindowServerClient`) | screen sharing (`getDisplayMedia`); WindowServer asks the user which screen or window | nextbsd |
| [`camerad`](plugins/camerad) | NextBSD's camerad (`libCameraClient`) | cameras (`getUserMedia`), plugged in and out while a page runs; YUYV, NV12, MJPEG... | nextbsd |
| [`audiod`](plugins/audiod) | NextBSD's audiod (OSS, `/var/run/audiod.plist`) | microphones, and speakers named as in Sound, the default first, which pages can choose and WebKit plays through | nextbsd |
| [`x11display`](plugins/x11display) | an X server (Xlib, MIT-SHM) | screen and window sharing on X11 desktops (Gershwin) | built from source only (`gmake build`) |

NextBSD doesn't get `x11display`: its screen sharing goes through
WindowServer, which asks the user. Systems without plugins of their own
(stock FreeBSD, Linux) need none for pages to work; there `gmake build`
builds `x11display` if Xlib is there.

`wsdisplay`, `camerad` and `audiod` are gstreamer-plugins' `wsdisplaysrc`,
`camerasrc` and `audiodsink` with their device providers, on the new
interface.

## Installing

Like any GNUstep package, into a domain, next to the engine SDK and
WebKit.framework:

```sh
. /System/Library/Makefiles/GNUstep.sh   # where your layout puts it
gmake                                    # downloads this system's plugins and checks them
gmake install                            # into <domain>/Library/WebKit/Plugins (LOCAL by default)
gmake check                              # loads them as WebKit does (opens no device)
```

`GNUSTEP_INSTALLATION_DOMAIN=USER` (or `NETWORK`, `SYSTEM`) picks another
domain; `gmake uninstall` takes them out again (exactly the plugins
`PLUGINS-INFO` in that folder names). On a system with no plugins of its
own, `gmake` says so and installs nothing.

`PLUGINS=file.tar.zst` installs a build you already have instead of
downloading one, `PLUGINS_RELEASE=name` downloads from another release than
`continuous`, and `PLUGINS_TARGET=nextbsd-arm64` with
`PLUGINS_ARCH_DIR=aarch64-freebsd` installs another architecture's plugins
into `Library/WebKit/Plugins/aarch64-freebsd`, for a domain shared by
computers of both kinds (NextBSD's Software.app does this for its universal
installs).

To build them from source on the system itself instead (a C compiler and
GNU make; the services' headers must be there):

```sh
gmake build                              # builds and stages them in obj/plugins
gmake install
```

`BUILD_PLUGINS="wsdisplay audiod"` builds only those. Without GNUstep,
`gmake -f plugins.make` builds them in `obj/build`.

## How WebKit finds them

The engine loads every `*.so` in the folders of `WKMEDIA_PLUGIN_PATH`
(colon-separated). WebKit.framework puts each GNUstep domain's
`Library/WebKit/Plugins` there (or its `<cpu>-<os>` folder, such as
`x86_64-freebsd`, when the domain has one), so the plugins are found in
whichever domain they are, and an SDK update never removes them.

Each plugin is a shared object built against one plain-C header,
[`wkmedia-plugin.h`](include/wkmedia/wkmedia-plugin.h), which the engine SDK
installs in `include/wpe-webkit-2.0/wkmedia` (the copy here must match it).
A plugin exports `wkmedia_plugin_entry()`, which returns a table of
functions: list devices (and say when they come and go), open one, start and
stop it. Video frames come raw or as MJPEG (the engine decodes it), audio as
PCM; a speaker's sound is pulled by the plugin from its own thread. A plugin
built for one version of the interface keeps working while its major version
is the same; the engine refuses others cleanly.

`WKMEDIA_MOCK=1` adds the engine's built-in mock camera, microphone, screen
and speaker, for testing without devices.

## Building releases

[`scripts/build.sh <target>`](scripts/build.sh) cross-builds on Linux
(clang, lld, GNU make) against
[webkit-runtime](https://github.com/webkit-on-gnustep/webkit-runtime)'s
FreeBSD sysroot for the target, with WindowServer's and camerad's client
libraries from NextBSD's releases. The plugins are plain C: they need
nothing else, and no RUNPATH.

`targets/<target>/plugins.list` is the contract: the build makes exactly
those plugins and fails if one doesn't build, isn't for the target's
architecture, doesn't export `wkmedia_plugin_entry`, or needs anything but
the C library and its own service. CI builds every target on pull requests
and publishes `webkit-media-plugins-<target>.tar.zst` (the plugins, flat,
and `PLUGINS-INFO`) with its `.sha256` to the `continuous` release from
`main`.

[`tests/wkmedia-probe`](tests/wkmedia-probe.c) loads plugins as WebKit
does: `--load-only` (what `gmake check` runs) checks each loads and speaks
this interface version; with no option it also lists their devices, and
`--capture screen 2` takes two seconds of a screen's frames. Cameras,
microphones and speakers are only ever listed, never recorded from or
played to (listing sound devices checks each can be opened; `--load-only`
doesn't list anything).
