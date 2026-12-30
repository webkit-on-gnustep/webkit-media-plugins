# webkit-media-plugins

Media plugins a system adds for WebKit, so pages can share the screen, use
cameras and microphones, and choose speakers through that system's own
services. The [engine SDK](https://github.com/webkit-on-gnustep/webkit-engine)
stays the same everywhere; these live beside it. They replace
[gstreamer-plugins](https://github.com/webkit-on-gnustep/gstreamer-plugins)
for the engine's libav media (webkit-on-gnustep/webkit-engine#39): no
GStreamer, and no WebKit internals.

Each plugin is a shared object built against one plain-C header,
[`wkmedia-plugin.h`](include/wkmedia/wkmedia-plugin.h), which the engine SDK
installs in `include/wpe-webkit-2.0/wkmedia` (the copy here must match it).
A plugin exports `wkmedia_plugin_entry()`, which returns a table of
functions: list devices (and say when they come and go), open one, start and
stop it. Video frames come raw or as MJPEG (the engine decodes it), audio as
PCM; a speaker's sound is pulled by the plugin from its own thread. A plugin
built for one version of the interface keeps working while its major version
is the same; the engine refuses others cleanly.

| Plugin | Service | Gives WebKit | Builds where |
|---|---|---|---|
| [`wsdisplay`](plugins/wsdisplay) | NextBSD's WindowServer (`libWindowServerClient`) | screen sharing (`getDisplayMedia`); WindowServer asks the user | NextBSD |
| [`camerad`](plugins/camerad) | NextBSD's camerad (`libCameraClient`) | cameras (`getUserMedia`), plugged in and out; YUYV, NV12, MJPEG... | NextBSD |
| [`audiod`](plugins/audiod) | NextBSD's audiod (OSS, `/var/run/audiod.plist`) | microphones, and speakers named as in Sound, the default first, which pages can choose and WebKit plays through | NextBSD |
| [`x11display`](plugins/x11display) | an X server (Xlib, MIT-SHM) | screen and window sharing on X11 desktops (Gershwin) | anywhere with X11 |

`wsdisplay`, `camerad` and `audiod` are gstreamer-plugins' `wsdisplaysrc`,
`camerasrc` and `audiodsink` with their device providers, on the new
interface.

## Building and installing

With GNU make and a C compiler, on the system the plugins are for:

```sh
. /System/Library/Makefiles/GNUstep.sh   # where your layout puts it
gmake                                    # builds the plugins whose services are here, in obj/
gmake check                              # lists their devices (opens nothing)
gmake install                            # into <domain>/Library/WebKit/Plugins (LOCAL by default)
```

`GNUSTEP_INSTALLATION_DOMAIN=USER` (or `NETWORK`, `SYSTEM`) picks another
domain, `PLUGINS_DIR=dir` any folder; `gmake uninstall` takes them out
again. `PLUGINS="wsdisplay audiod"` builds only those.

## How WebKit finds them

The engine loads every `*.so` in the folders of `WKMEDIA_PLUGIN_PATH`
(colon-separated). WebKit.framework puts each GNUstep domain's
`Library/WebKit/Plugins` there (or its `<cpu>-<os>` folder, for domains
holding plugins for several architectures), so the plugins are found in
whichever domain they are, and an SDK update never removes them. Until the
framework sets that variable, the engine also looks in the `Plugins` folder
beside each `Library/WebKit/GStreamer` folder the framework already passes
on.

`WKMEDIA_MOCK=1` adds the engine's built-in mock camera, microphone, screen
and speaker, for testing without devices.
