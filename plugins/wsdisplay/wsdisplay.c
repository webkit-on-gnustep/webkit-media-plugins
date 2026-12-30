/*
 * Copyright (C) 2026 Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * wsdisplay: the NextBSD screen for WebKit's screen sharing
 * (getDisplayMedia), from WindowServer's capture streams (ws_capture_start).
 * Ported from webkit-on-gnustep/gstreamer-plugins' wsdisplaysrc and
 * wsdisplaydeviceprovider to WebKit's media plugin interface.
 *
 * One device, "Entire Screen", at the screen's size in pixels (points times
 * scale). WindowServer asks the user itself (its consent agent) when the
 * stream starts, so the device says WKMEDIA_DEVICE_SYSTEM_CONSENT: frames
 * come only once they allow it, and a refusal comes as DENIED. Windows
 * aren't listed: only WindowServer's Dock and control connections may list
 * them.
 *
 * Frames are XRGB8888, WebKit's BGRX; each is handed to the engine straight
 * from WindowServer's capture buffer (the engine copies it) and the buffer
 * given back at once, so WindowServer can fill it again.
 */

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include <WindowServer/WSClient.h>

#include "../common.h"

struct wsd_plugin {
	const wkmedia_host *host;
	wkmedia_video_mode mode;
	wkmedia_device device;
};

struct wkmedia_stream {
	struct wsd_plugin *plugin;
	wkmedia_stream_callbacks cb;
	uint32_t width, height, max_fps, flags;

	ws_connection_t *conn;
	uint32_t stream;
	pthread_t thread;
	int thread_running;
	int wake[2];
	int ended;		/* the server ended the stream */
	struct {
		uint32_t width, height;
	} buffers[WS_CAPTURE_BUFFERS];
};

static void *
wsd_create(const wkmedia_host *host)
{
	struct wsd_plugin *p;

	p = calloc(1, sizeof(*p));
	if (p == NULL)
		return NULL;
	p->host = host;
	return p;
}

static void
wsd_destroy(void *plugin)
{
	free(plugin);
}

static int
wsd_enumerate(void *plugin, uint32_t kinds, const wkmedia_device **devices,
    uint32_t *count)
{
	struct wsd_plugin *p = plugin;
	ws_connection_t *conn;
	const ws_screen_info_t *screen;
	uint32_t scale;

	*devices = NULL;
	*count = 0;
	if (!(kinds & WKMEDIA_KIND_BIT(WKMEDIA_KIND_SCREEN)))
		return 0;
	conn = ws_connect("wsdisplay", 0);
	if (conn == NULL) {
		/* No window server here: no screen to share. */
		return 0;
	}
	if (!(ws_server_flags(conn) & WS_SERVER_CAPTURE)) {
		ws_disconnect(conn);
		return 0;
	}
	screen = ws_main_screen(conn);
	memset(&p->mode, 0, sizeof(p->mode));
	p->mode.format = WKMEDIA_PIXEL_BGRX;
	if (screen != NULL && screen->width && screen->height) {
		scale = screen->scale ? screen->scale : 1;
		p->mode.width = screen->width * scale;
		p->mode.height = screen->height * scale;
		p->mode.fps_num = screen->refresh_mhz ? (screen->refresh_mhz + 500) / 1000 : 0;
	}
	p->mode.fps_den = 1;
	ws_disconnect(conn);

	memset(&p->device, 0, sizeof(p->device));
	p->device.struct_size = sizeof(p->device);
	p->device.kind = WKMEDIA_KIND_SCREEN;
	p->device.flags = WKMEDIA_DEVICE_DEFAULT | WKMEDIA_DEVICE_SYSTEM_CONSENT;
	p->device.id = "screen";
	p->device.name = "Entire Screen";
	p->device.video_modes = p->mode.width ? &p->mode : NULL;
	p->device.video_mode_count = p->mode.width ? 1 : 0;
	*devices = &p->device;
	*count = 1;
	return 0;
}

static int
wsd_open(void *plugin, const wkmedia_open_params *params,
    const wkmedia_stream_callbacks *cb, wkmedia_stream **out)
{
	struct wkmedia_stream *s;

	if (params->device_id == NULL || strcmp(params->device_id, "screen") != 0)
		return -ENOENT;
	if (cb->video_frame == NULL)
		return -EINVAL;
	s = calloc(1, sizeof(*s));
	if (s == NULL)
		return -ENOMEM;
	s->plugin = plugin;
	s->cb = *cb;
	s->width = params->video.width;
	s->height = params->video.height;
	s->max_fps = params->video.fps_num && params->video.fps_den ?
	    params->video.fps_num / params->video.fps_den : 0;
	s->flags = (params->flags & WKMEDIA_OPEN_SHOW_CURSOR) ? WS_CAPTURE_CURSOR : 0;
	s->wake[0] = s->wake[1] = -1;
	*out = s;
	return 0;
}

static void
wsd_state(struct wkmedia_stream *s, uint32_t state, int error)
{
	if (s->cb.state_changed != NULL)
		s->cb.state_changed(s->cb.context, state, error);
}

static void
wsd_event(ws_connection_t *conn, const ws_event_t *ev, void *ctx)
{
	struct wkmedia_stream *s = ctx;

	switch (ev->hdr.type) {
	case WS_EVENT_CAPTURE_STATE: {
		const ws_event_capture_state_t *st = &ev->u.capture_state;

		if (st->stream != s->stream)
			break;
		if (st->state == WS_CAPTURE_RUNNING)
			wsd_state(s, WKMEDIA_STREAM_RUNNING, 0);
		else if (st->state == WS_CAPTURE_DENIED) {
			s->ended = 1;
			wsd_state(s, WKMEDIA_STREAM_DENIED, -EPERM);
		} else if (st->state == WS_CAPTURE_STOPPED) {
			s->ended = 1;
			/* ECANCELED: the user stopped sharing in WindowServer's UI. */
			if (st->error == 0 || st->error == ECANCELED)
				wsd_state(s, WKMEDIA_STREAM_STOPPED, 0);
			else
				wsd_state(s, WKMEDIA_STREAM_FAILED, -st->error);
		}
		break;
	}
	case WS_EVENT_CAPTURE_BUFFER: {
		const ws_event_capture_buffer_t *b = &ev->u.capture_buffer;

		if (b->stream == s->stream && b->index < WKP_COUNTOF(s->buffers)) {
			s->buffers[b->index].width = b->width;
			s->buffers[b->index].height = b->height;
		}
		break;
	}
	case WS_EVENT_CAPTURE_FRAME: {
		const ws_event_capture_frame_t *f = &ev->u.capture_frame;
		wkmedia_video_frame frame;
		const void *data;
		uint32_t stride = 0;
		int i;

		if (f->stream != s->stream)
			break;
		data = ws_capture_frame_data(conn, f, &stride);
		memset(&frame, 0, sizeof(frame));
		frame.struct_size = sizeof(frame);
		frame.format = WKMEDIA_PIXEL_BGRX;
		if (f->index < WKP_COUNTOF(s->buffers)) {
			frame.width = s->buffers[f->index].width;
			frame.height = s->buffers[f->index].height;
		}
		frame.plane_count = 1;
		frame.data[0] = data;
		frame.stride[0] = stride;
		for (i = 0; i < 4; i++)
			frame.dmabuf_fd[i] = -1;
		frame.timestamp_ns = wkp_monotonic_ns();
		if (data != NULL && frame.width && frame.height && stride)
			s->cb.video_frame(s->cb.context, &frame);
		ws_capture_release(conn, f);
		break;
	}
	default:
		break;
	}
}

static void *
wsd_thread(void *arg)
{
	struct wkmedia_stream *s = arg;
	struct pollfd pfd[2];

	/* ws_capture_start may have queued events already. */
	if (ws_dispatch(s->conn, wsd_event, s) < 0) {
		wsd_state(s, WKMEDIA_STREAM_FAILED, -EPIPE);
		return NULL;
	}
	while (!s->ended) {
		pfd[0].fd = s->wake[0];
		pfd[0].events = POLLIN;
		pfd[0].revents = 0;
		pfd[1].fd = ws_connection_fd(s->conn);
		pfd[1].events = POLLIN;
		pfd[1].revents = 0;
		if (poll(pfd, 2, -1) == -1) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pfd[0].revents)
			break;
		if (pfd[1].revents && ws_dispatch(s->conn, wsd_event, s) < 0) {
			/* Lost the window server. */
			s->ended = 1;
			wsd_state(s, WKMEDIA_STREAM_FAILED, -EPIPE);
		}
	}
	return NULL;
}

static int wsd_stop(wkmedia_stream *s);

static int
wsd_start(wkmedia_stream *s)
{
	const char *name;
	uint32_t reply = 0;
	int error;

	if (s->conn != NULL)
		return 0;
	name = s->plugin->host->app_name ? s->plugin->host->app_name : "WebKit";
	s->conn = ws_connect(name, 0);
	if (s->conn == NULL)
		return -(errno ? errno : ECONNREFUSED);
	/* FIXME: in a WebKit web process WindowServer's prompt names the
	   process. Naming the app (Browser) takes ws_capture_start_for, which
	   only a connection that joined the app's (WS_CONNECT_JOIN, with its
	   token) may use. */
	s->stream = ws_capture_start(s->conn, 0, s->flags, s->width, s->height,
	    s->max_fps, &reply);
	if (s->stream == 0) {
		error = errno ? errno : EIO;
		ws_disconnect(s->conn);
		s->conn = NULL;
		return -error;
	}
	wkp_log(s->plugin->host, WKMEDIA_LOG_INFO, "stream %u (reply flags 0x%x)",
	    s->stream, reply);
	s->ended = 0;
	memset(s->buffers, 0, sizeof(s->buffers));
	if ((error = wkp_wake_open(s->wake)) != 0) {
		wsd_stop(s);
		return error;
	}
	if (pthread_create(&s->thread, NULL, wsd_thread, s) != 0) {
		wsd_stop(s);
		return -EAGAIN;
	}
	s->thread_running = 1;
	return 0;
}

static int
wsd_stop(wkmedia_stream *s)
{
	if (s->thread_running) {
		(void)write(s->wake[1], "x", 1);
		pthread_join(s->thread, NULL);
		s->thread_running = 0;
	}
	wkp_wake_close(s->wake);
	if (s->conn != NULL) {
		if (s->stream && !s->ended)
			ws_capture_stop(s->conn, s->stream);
		ws_disconnect(s->conn);
		s->conn = NULL;
	}
	s->stream = 0;
	return 0;
}

static void
wsd_close(wkmedia_stream *s)
{
	wsd_stop(s);
	free(s);
}

static const wkmedia_plugin wsdisplay_plugin = {
	.struct_size = sizeof(wkmedia_plugin),
	.abi_version = WKMEDIA_ABI_VERSION,
	.name = "wsdisplay",
	.description = "NextBSD's screen, from WindowServer's capture streams",
	.kinds = WKMEDIA_KIND_BIT(WKMEDIA_KIND_SCREEN),
	.create = wsd_create,
	.destroy = wsd_destroy,
	.enumerate = wsd_enumerate,
	.open = wsd_open,
	.start = wsd_start,
	.stop = wsd_stop,
	.close = wsd_close,
};

WKMEDIA_PLUGIN_EXPORT const wkmedia_plugin *
wkmedia_plugin_entry(uint32_t host_abi_version)
{
	if (WKMEDIA_ABI_MAJOR_OF(host_abi_version) != WKMEDIA_ABI_MAJOR)
		return NULL;
	return &wsdisplay_plugin;
}
