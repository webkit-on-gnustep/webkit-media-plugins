/*
 * Copyright (C) 2026 Joseph Maloney
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * wkmedia-plugin.h: the interface between WebKit's media engine and the
 * plugins that bring a system's own devices to it: cameras, microphones,
 * screens and windows to capture, and speakers to play to.
 *
 * The engine stays the same on every system; what only one system has (a
 * window server's screen capture, a camera service, a sound server) lives in
 * a plugin built against this header alone. Nothing here is WebKit's: no
 * C++, no WebKit types, no GStreamer, no libav. A plugin built for one version
 * of the engine keeps working with later ones while the major ABI version is
 * the same; an engine refuses a plugin of another major version cleanly.
 *
 * A plugin is a shared object exporting one function,
 *
 *     const wkmedia_plugin *wkmedia_plugin_entry(uint32_t host_abi_version);
 *
 * which returns its table of functions, or NULL if it can't work with that
 * engine. The engine dlopen()s every "*.so" in the folders named in the
 * environment variable WKMEDIA_PLUGIN_PATH (a colon-separated list; the first
 * plugin to offer a device id wins); WebKit.framework fills it with each
 * GNUstep domain's Library/WebKit/Plugins (or its <cpu>-<os> subfolder).
 *
 * Kinds of device and what flows:
 *   CAMERA, SCREEN, WINDOW  video frames, plugin -> engine (video_frame)
 *   MICROPHONE              PCM blocks, plugin -> engine (audio_captured)
 *   SPEAKER                 PCM blocks, engine -> plugin, pulled by the
 *                           plugin from its own thread (audio_render)
 *
 * Frames are raw pixels in one of the formats below, in memory or DMA-BUFs,
 * or MJPEG, which the engine decodes itself (with libavcodec). Audio is
 * interleaved PCM.
 *
 * Threads: the engine calls a plugin's functions from any thread, but never
 * two at once for one plugin instance, nor two at once for one stream. A
 * plugin calls the stream callbacks from threads of its own, and
 * devices_changed from any thread; after close() returns it calls none of
 * that stream's callbacks again (close() waits for a callback that is
 * running). A plugin never calls back into the engine from inside one of its
 * own functions, except a stream's state_changed from start().
 *
 * Errors: functions return 0, or a negative errno value: -EPERM the user or
 * the system refused, -EBUSY the device is in use in another way, -ENODEV it
 * is gone, -ENOENT no such device, -ENOTSUP the mode can't be had.
 *
 * Plugins are written in C (or anything with C linkage) and should export
 * nothing but wkmedia_plugin_entry.
 */

#ifndef WKMEDIA_PLUGIN_H
#define WKMEDIA_PLUGIN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- versions ------------------------------------------------------------
 * The major version changes when the interface changes incompatibly; the
 * minor version when something is added at the end of a structure (each
 * starts with struct_size, so both sides can tell what the other has). */
#define WKMEDIA_ABI_MAJOR 1
#define WKMEDIA_ABI_MINOR 0
#define WKMEDIA_ABI_VERSION ((uint32_t) ((WKMEDIA_ABI_MAJOR << 16) | WKMEDIA_ABI_MINOR))
#define WKMEDIA_ABI_MAJOR_OF(version) ((uint32_t) (version) >> 16)
#define WKMEDIA_ABI_MINOR_OF(version) ((uint32_t) (version) & 0xffff)

#define WKMEDIA_PLUGIN_ENTRY_NAME "wkmedia_plugin_entry"
#define WKMEDIA_PLUGIN_PATH_ENV "WKMEDIA_PLUGIN_PATH"

#if defined(__GNUC__) || defined(__clang__)
#define WKMEDIA_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define WKMEDIA_PLUGIN_EXPORT
#endif

/* ---- kinds of device ---------------------------------------------------- */
typedef enum {
    WKMEDIA_KIND_CAMERA = 1,
    WKMEDIA_KIND_MICROPHONE = 2,
    WKMEDIA_KIND_SCREEN = 3, /* a display, or "the screen the user picks" */
    WKMEDIA_KIND_WINDOW = 4,
    WKMEDIA_KIND_SPEAKER = 5 /* an audio output */
} wkmedia_kind;

#define WKMEDIA_KIND_BIT(kind) (1u << (unsigned) (kind))
#define WKMEDIA_KINDS_VIDEO (WKMEDIA_KIND_BIT(WKMEDIA_KIND_CAMERA) | WKMEDIA_KIND_BIT(WKMEDIA_KIND_SCREEN) | WKMEDIA_KIND_BIT(WKMEDIA_KIND_WINDOW))
#define WKMEDIA_KINDS_AUDIO (WKMEDIA_KIND_BIT(WKMEDIA_KIND_MICROPHONE) | WKMEDIA_KIND_BIT(WKMEDIA_KIND_SPEAKER))
#define WKMEDIA_KINDS_ALL (WKMEDIA_KINDS_VIDEO | WKMEDIA_KINDS_AUDIO)

/* ---- formats ------------------------------------------------------------ */

/* Pixel formats, named by their bytes in memory. */
typedef enum {
    WKMEDIA_PIXEL_NONE = 0,
    WKMEDIA_PIXEL_BGRX = 1,  /* B G R x: DRM's XRGB8888, a little-endian 0xxxRRGGBB */
    WKMEDIA_PIXEL_BGRA = 2,  /* B G R A: DRM's ARGB8888 */
    WKMEDIA_PIXEL_RGBX = 3,  /* R G B x: DRM's XBGR8888 */
    WKMEDIA_PIXEL_RGBA = 4,  /* R G B A: DRM's ABGR8888 */
    WKMEDIA_PIXEL_I420 = 5,  /* Y, then U, then V planes, 4:2:0 */
    WKMEDIA_PIXEL_NV12 = 6,  /* Y plane, then interleaved UV, 4:2:0 */
    WKMEDIA_PIXEL_YUYV = 7,  /* Y0 U Y1 V, 4:2:2 (V4L2's YUYV, GStreamer's YUY2) */
    WKMEDIA_PIXEL_UYVY = 8,  /* U Y0 V Y1, 4:2:2 */
    WKMEDIA_PIXEL_GRAY8 = 9, /* Y only */
    WKMEDIA_PIXEL_MJPEG = 10 /* one JPEG image a frame; data[0] and size only */
} wkmedia_pixel_format;

/* PCM sample formats: native byte order, channels interleaved. */
typedef enum {
    WKMEDIA_SAMPLE_NONE = 0,
    WKMEDIA_SAMPLE_S16 = 1,
    WKMEDIA_SAMPLE_S32 = 2,
    WKMEDIA_SAMPLE_F32 = 3
} wkmedia_sample_format;

/* A way a video device can run. A frame rate of 0/x means "as fast as it
 * changes" (a screen) or "any up to the device's"; width and height 0 (only in
 * open parameters) mean "the device's own size". */
typedef struct {
    uint32_t format; /* wkmedia_pixel_format */
    uint32_t width;
    uint32_t height;
    uint32_t fps_num;
    uint32_t fps_den;
} wkmedia_video_mode;

/* A way an audio device can run. rate or channels 0 (only in open
 * parameters) mean "the device's own". */
typedef struct {
    uint32_t format; /* wkmedia_sample_format */
    uint32_t rate;
    uint32_t channels;
} wkmedia_audio_mode;

/* ---- devices ------------------------------------------------------------ */

/* The system's default device of its kind; the engine lists it first. */
#define WKMEDIA_DEVICE_DEFAULT (1u << 0)
/* The system asks the user itself when a stream starts (a window server's
 * screen-sharing prompt): the engine still asks for the page's permission as
 * usual, and the system's refusal arrives as WKMEDIA_STREAM_DENIED (or
 * open()/start() returning -EPERM). */
#define WKMEDIA_DEVICE_SYSTEM_CONSENT (1u << 1)
/* The device stands for "the screen or window the user picks in the system's
 * own picker": the engine calls pick() for it, and opens what that returns. */
#define WKMEDIA_DEVICE_SYSTEM_PICKER (1u << 2)
/* Cameras: which way it faces, if known. */
#define WKMEDIA_DEVICE_FACING_USER (1u << 3)
#define WKMEDIA_DEVICE_FACING_ENVIRONMENT (1u << 4)

typedef struct {
    uint32_t struct_size; /* sizeof(wkmedia_device) */
    uint32_t kind; /* wkmedia_kind */
    uint32_t flags; /* WKMEDIA_DEVICE_* */
    /* Unique among the plugin's devices, and the same from run to run where
     * the system allows (a page remembers its choice by it). */
    const char *id;
    /* What the user sees: "FaceTime HD Camera", "Built-in Microphone". */
    const char *name;
    /* Devices that are one piece of hardware (a headset's microphone and
     * speaker) share a group id; NULL if none. */
    const char *group_id;
    /* Video devices: the modes it can run, the preferred first. A screen
     * lists its size (one mode, rate 0/1 or its refresh rate). */
    const wkmedia_video_mode *video_modes;
    uint32_t video_mode_count;
    /* Audio devices: the formats it takes or gives, the preferred first. */
    const wkmedia_audio_mode *audio_modes;
    uint32_t audio_mode_count;
} wkmedia_device;

/* ---- frames and blocks -------------------------------------------------- */

/* Frame flags. */
#define WKMEDIA_FRAME_MIRRORED (1u << 0) /* show it mirrored (a front camera) */

/* A video frame. Valid only during the video_frame call: the engine copies
 * what it needs (or dup()s the DMA-BUF descriptors). */
typedef struct {
    uint32_t struct_size; /* sizeof(wkmedia_video_frame) */
    uint32_t format; /* wkmedia_pixel_format */
    uint32_t width;
    uint32_t height;
    uint32_t plane_count;
    /* The planes in memory, or NULL where the frame is only a DMA-BUF. */
    const uint8_t *data[4];
    uint32_t stride[4];
    /* Bytes in data[0] for MJPEG; for raw formats, may be 0. */
    uint32_t size;
    /* DMA-BUF planes: descriptors, or -1 when the frame is in memory. */
    int dmabuf_fd[4];
    uint32_t dmabuf_offset[4];
    uint64_t dmabuf_modifier;
    /* When it was captured, CLOCK_MONOTONIC nanoseconds; 0 if unknown (the
     * engine then uses the moment it arrived). */
    int64_t timestamp_ns;
    /* Clockwise degrees to turn it by to show it upright: 0, 90, 180, 270. */
    uint32_t rotation;
    uint32_t flags; /* WKMEDIA_FRAME_* */
} wkmedia_video_frame;

/* A block of captured audio. Valid only during the audio_captured call. */
typedef struct {
    uint32_t struct_size; /* sizeof(wkmedia_audio_buffer) */
    uint32_t format; /* wkmedia_sample_format */
    uint32_t rate;
    uint32_t channels;
    uint32_t frames; /* samples per channel */
    const void *data; /* interleaved */
    /* When its first sample was captured, CLOCK_MONOTONIC nanoseconds; 0 if
     * unknown. */
    int64_t timestamp_ns;
} wkmedia_audio_buffer;

/* ---- streams ------------------------------------------------------------ */

typedef struct wkmedia_stream wkmedia_stream; /* the plugin's own */

typedef enum {
    WKMEDIA_STREAM_RUNNING = 1, /* frames or blocks flow (after any consent) */
    WKMEDIA_STREAM_STOPPED = 2, /* ended without error (the user stopped sharing) */
    WKMEDIA_STREAM_DENIED = 3,  /* the user or the system refused */
    WKMEDIA_STREAM_FAILED = 4   /* error says why (negative errno; -ENODEV: unplugged) */
} wkmedia_stream_state;

/* How a stream reaches the engine. Only the callbacks for the stream's kind
 * are used; the others may be NULL. */
typedef struct {
    uint32_t struct_size; /* sizeof(wkmedia_stream_callbacks) */
    void *context; /* passed back as is */
    /* CAMERA, SCREEN, WINDOW */
    void (*video_frame)(void *context, const wkmedia_video_frame *frame);
    /* MICROPHONE */
    void (*audio_captured)(void *context, const wkmedia_audio_buffer *buffer);
    /* SPEAKER: the plugin pulls what to play, from its own thread, in the
     * stream's mode (see open()). Fills data with up to frames frames and
     * returns how many it wrote; the plugin plays silence for the rest. Called
     * on a real-time path: the engine doesn't block in it. */
    uint32_t (*audio_render)(void *context, void *data, uint32_t frames);
    void (*state_changed)(void *context, uint32_t state /* wkmedia_stream_state */, int error);
} wkmedia_stream_callbacks;

/* Open flags. */
#define WKMEDIA_OPEN_SHOW_CURSOR (1u << 0) /* screens and windows: draw the pointer */

typedef struct {
    uint32_t struct_size; /* sizeof(wkmedia_open_params) */
    const char *device_id; /* from enumerate(), or what pick() chose */
    /* Video: one of the device's modes, or for a screen or window the size
     * wanted (0x0: its own) and the most frames a second (0: no limit). */
    wkmedia_video_mode video;
    /* Audio: the format, rate and channels wanted. A plugin may give others
     * if the device can't; it says so in the stream's actual mode, which
     * get_audio_mode() returns. */
    wkmedia_audio_mode audio;
    uint32_t flags; /* WKMEDIA_OPEN_* */
} wkmedia_open_params;

/* ---- the engine, as plugins see it -------------------------------------- */

typedef enum {
    WKMEDIA_LOG_ERROR = 0,
    WKMEDIA_LOG_WARNING = 1,
    WKMEDIA_LOG_INFO = 2,
    WKMEDIA_LOG_DEBUG = 3
} wkmedia_log_level;

typedef struct {
    uint32_t struct_size; /* sizeof(wkmedia_host) */
    uint32_t abi_version; /* WKMEDIA_ABI_VERSION the engine was built with */
    void *context; /* passed back as is */
    /* The program's name, for a system prompt ("Browser"); may be NULL. */
    const char *app_name;
    /* Devices came or went: the engine calls enumerate() again soon. Any
     * thread; only while monitoring. */
    void (*devices_changed)(void *context);
    /* Messages for the engine's log. Any thread. */
    void (*log)(void *context, int level /* wkmedia_log_level */, const char *message);
} wkmedia_host;

/* ---- a plugin ----------------------------------------------------------- */

typedef struct wkmedia_plugin {
    uint32_t struct_size; /* sizeof(wkmedia_plugin) */
    uint32_t abi_version; /* WKMEDIA_ABI_VERSION the plugin was built with */
    const char *name; /* short and unique: "camerad", "wsdisplay" */
    const char *description;
    uint32_t kinds; /* WKMEDIA_KIND_BIT()s of the kinds it may offer */

    /* Make an instance. host stays valid until destroy(). NULL if the plugin
     * can't work here (its service isn't installed): the engine skips it. */
    void *(*create)(const wkmedia_host *host);
    void (*destroy)(void *plugin);

    /* The plugin's devices of the kinds asked for (WKMEDIA_KIND_BIT()s). The
     * array and its strings belong to the plugin and stay valid until the
     * next enumerate() or destroy(). 0 devices is not an error. */
    int (*enumerate)(void *plugin, uint32_t kinds, const wkmedia_device **devices, uint32_t *count);

    /* Optional (NULL): watch for devices coming and going, and call
     * host->devices_changed when they do. */
    int (*start_monitoring)(void *plugin);
    void (*stop_monitoring)(void *plugin);

    /* Optional (NULL): for a WKMEDIA_DEVICE_SYSTEM_PICKER device, show the
     * system's picker and write the id of the screen or window chosen into
     * chosen (a string of at most chosen_size bytes, with its NUL). It may
     * block until the user answers. -EPERM if they cancel. */
    int (*pick)(void *plugin, const char *device_id, char *chosen, size_t chosen_size);

    /* Open a stream on a device; nothing flows until start(). */
    int (*open)(void *plugin, const wkmedia_open_params *params, const wkmedia_stream_callbacks *callbacks, wkmedia_stream **stream);
    /* Start or stop the flow. start() may return before a system's consent:
     * state_changed then says RUNNING or DENIED. */
    int (*start)(wkmedia_stream *stream);
    int (*stop)(wkmedia_stream *stream);
    /* Stop if need be, and free the stream. No callbacks after it returns. */
    void (*close)(wkmedia_stream *stream);

    /* Optional (NULL): audio streams' actual mode, after open(). */
    int (*get_audio_mode)(wkmedia_stream *stream, wkmedia_audio_mode *mode);
    /* Optional (NULL): SPEAKER streams: how long until what audio_render
     * gives now is heard, in nanoseconds (for keeping sound and pictures in
     * step). */
    int (*get_latency)(wkmedia_stream *stream, int64_t *latency_ns);
} wkmedia_plugin;

/* The entry point's type, for dlsym(). */
typedef const wkmedia_plugin *(*wkmedia_plugin_entry_func)(uint32_t host_abi_version);

/* A plugin defines this. */
WKMEDIA_PLUGIN_EXPORT const wkmedia_plugin *wkmedia_plugin_entry(uint32_t host_abi_version);

#ifdef __cplusplus
}
#endif

#endif /* WKMEDIA_PLUGIN_H */
