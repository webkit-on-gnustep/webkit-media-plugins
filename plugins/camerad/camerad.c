/*
 * Copyright (C) 2026 Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * camerad: NextBSD's cameras for WebKit (getUserMedia), from camerad
 * (nextbsd/nextbsd#657) through libCameraClient. Ported from
 * webkit-on-gnustep/gstreamer-plugins' camerasrc and cameradeviceprovider to
 * WebKit's media plugin interface.
 *
 * Each camera camerad has is a device, listed as plugged in and out (a
 * thread of its own watches camerad, reconnecting when it comes back). Its
 * id is the USB vendor, product and serial (or, without a serial, its
 * location), so a page's choice survives replugging; camerad's own id is
 * only stable while plugged in.
 *
 * A camera runs one mode (format, size, frame interval) at a time. Its
 * modes are listed by size in the order camerad gives, of each size the
 * fastest first and raw before MJPEG at the same rate; if another program
 * runs the camera now, only that mode is listed, since it is the only one
 * that can be opened. YUYV, UYVY, NV12 and GREY frames are raw; MJPEG
 * frames are handed over as they come and the engine decodes them.
 *
 * Frames arrive in a shared buffer of a few slots per stream; each is given
 * to the engine straight from its slot (the engine copies it) and the slot
 * handed back, so camerad never runs out. They carry camerad's
 * CLOCK_MONOTONIC arrival time. camerad may ask the user first (its own
 * consent prompt): frames then come once they allow it.
 *
 * A camerad connection isn't thread safe: enumeration, the monitor and each
 * stream have connections of their own.
 */

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <CameraClient/CameraClient.h>

#include "../common.h"

#define CAMERAD_NAME "camerad"
#define RECONNECT_MS 2000

struct cam_device {
	char id[160];
	char name[128];
	wkmedia_video_mode *modes;
	uint32_t mode_count;
};

struct cam_plugin {
	const wkmedia_host *host;

	/* enumerate()'s results, valid until the next call */
	struct cam_device *devs;
	wkmedia_device *list;
	uint32_t count;

	/* the monitor */
	pthread_t thread;
	int monitoring;
	int wake[2];
};

struct wkmedia_stream {
	struct cam_plugin *plugin;
	wkmedia_stream_callbacks cb;
	char device_id[160];
	camera_mode_t want;

	camera_connection_t *conn;
	uint32_t stream;
	camera_mode_t mode;
	pthread_t thread;
	int thread_running;
	int wake[2];
	int ended;
};

/* ---- formats and modes -------------------------------------------------- */

static uint32_t
pixel_format(uint32_t fourcc)
{
	switch (fourcc) {
	case CAMERA_FORMAT_YUYV:
		return WKMEDIA_PIXEL_YUYV;
	case CAMERA_FORMAT_UYVY:
		return WKMEDIA_PIXEL_UYVY;
	case CAMERA_FORMAT_NV12:
		return WKMEDIA_PIXEL_NV12;
	case CAMERA_FORMAT_GREY:
		return WKMEDIA_PIXEL_GRAY8;
	case CAMERA_FORMAT_MJPEG:
		return WKMEDIA_PIXEL_MJPEG;
	default:
		return WKMEDIA_PIXEL_NONE;
	}
}

static uint32_t
camera_fourcc(uint32_t pixel)
{
	switch (pixel) {
	case WKMEDIA_PIXEL_YUYV:
		return CAMERA_FORMAT_YUYV;
	case WKMEDIA_PIXEL_UYVY:
		return CAMERA_FORMAT_UYVY;
	case WKMEDIA_PIXEL_NV12:
		return CAMERA_FORMAT_NV12;
	case WKMEDIA_PIXEL_GRAY8:
		return CAMERA_FORMAT_GREY;
	case WKMEDIA_PIXEL_MJPEG:
		return CAMERA_FORMAT_MJPEG;
	default:
		return 0;
	}
}

/* A frame interval in 100 ns units is exactly 10000000/interval frames a
   second. */
static wkmedia_video_mode
make_mode(const camera_format_t *f, uint32_t interval)
{
	wkmedia_video_mode m;

	m.format = pixel_format(f->format);
	m.width = f->width;
	m.height = f->height;
	m.fps_num = interval ? 10000000 : 0;
	m.fps_den = interval ? interval : 1;
	return m;
}

static uint32_t
fastest_interval(const camera_format_t *f)
{
	uint32_t best = f->default_interval, i;

	for (i = 0; i < f->interval_count && i < CAMERA_MAX_INTERVALS; i++)
		if (f->intervals[i] && (!best || f->intervals[i] < best))
			best = f->intervals[i];
	return best ? best : UINT32_MAX;
}

/* Which of two of a camera's formats comes first (see the top). */
static int
format_cmp(const camera_info_t *info, size_t a, size_t b)
{
	const camera_format_t *fa = &info->formats[a], *fb = &info->formats[b];
	size_t i, ga = a, gb = b;
	uint32_t ia, ib;
	int ra, rb;

	for (i = 0; i < a; i++)
		if (info->formats[i].width == fa->width && info->formats[i].height == fa->height) {
			ga = i;
			break;
		}
	for (i = 0; i < b; i++)
		if (info->formats[i].width == fb->width && info->formats[i].height == fb->height) {
			gb = i;
			break;
		}
	if (ga != gb)
		return ga < gb ? -1 : 1;
	ia = fastest_interval(fa);
	ib = fastest_interval(fb);
	if (ia != ib)
		return ia < ib ? -1 : 1;
	ra = fa->format != CAMERA_FORMAT_MJPEG;
	rb = fb->format != CAMERA_FORMAT_MJPEG;
	if (ra != rb)
		return ra ? -1 : 1;
	return a < b ? -1 : (a > b ? 1 : 0);
}

/* A camera's modes, in order; only `only` if it runs so for someone else.
   Returns a malloc()ed array. */
static wkmedia_video_mode *
camera_modes(const camera_info_t *info, const camera_mode_t *only, uint32_t *count)
{
	size_t *order, i, j, t, n = 0, max = 0;
	wkmedia_video_mode *modes;

	*count = 0;
	for (i = 0; i < info->format_count; i++)
		max += info->formats[i].interval_count ? info->formats[i].interval_count : 1;
	modes = calloc(max ? max : 1, sizeof(*modes));
	order = calloc(info->format_count ? info->format_count : 1, sizeof(*order));
	if (modes == NULL || order == NULL) {
		free(modes);
		free(order);
		return NULL;
	}
	for (i = 0; i < info->format_count; i++) {
		order[i] = i;
		for (j = i; j > 0 && format_cmp(info, order[j - 1], order[j]) > 0; j--) {
			t = order[j];
			order[j] = order[j - 1];
			order[j - 1] = t;
		}
	}
	for (i = 0; i < info->format_count; i++) {
		const camera_format_t *f = &info->formats[order[i]];

		if (pixel_format(f->format) == WKMEDIA_PIXEL_NONE)
			continue;
		if (only != NULL && (f->format != only->format || f->width != only->width ||
		    f->height != only->height))
			continue;
		if (only != NULL && only->interval)
			modes[n++] = make_mode(f, only->interval);
		else if (f->interval_count == 0)
			modes[n++] = make_mode(f, f->default_interval);
		else
			for (j = 0; j < f->interval_count && j < CAMERA_MAX_INTERVALS; j++)
				if (f->intervals[j])
					modes[n++] = make_mode(f, f->intervals[j]);
	}
	free(order);
	*count = (uint32_t)n;
	return modes;
}

static void
camera_device_id(const camera_info_t *info, char *buf, size_t size)
{
	snprintf(buf, size, "%04x:%04x:%s", info->vendor_id, info->product_id,
	    info->serial != NULL && info->serial[0] ? info->serial :
	    (info->location != NULL ? info->location : ""));
}

static const camera_info_t *
camera_by_device_id(camera_connection_t *conn, const char *id)
{
	char buf[160];
	size_t i;

	for (i = 0; i < camera_count(conn); i++) {
		const camera_info_t *info = camera_at(conn, i);

		camera_device_id(info, buf, sizeof(buf));
		if (strcmp(buf, id) == 0)
			return info;
	}
	return NULL;
}

/* ---- the plugin --------------------------------------------------------- */

static void
free_devices(struct cam_plugin *p)
{
	uint32_t i;

	for (i = 0; i < p->count; i++)
		free(p->devs[i].modes);
	free(p->devs);
	free(p->list);
	p->devs = NULL;
	p->list = NULL;
	p->count = 0;
}

static void *
cam_create(const wkmedia_host *host)
{
	struct cam_plugin *p;

	p = calloc(1, sizeof(*p));
	if (p == NULL)
		return NULL;
	p->host = host;
	p->wake[0] = p->wake[1] = -1;
	return p;
}

static void cam_stop_monitoring(void *plugin);

static void
cam_destroy(void *plugin)
{
	struct cam_plugin *p = plugin;

	cam_stop_monitoring(p);
	free_devices(p);
	free(p);
}

static int
cam_enumerate(void *plugin, uint32_t kinds, const wkmedia_device **devices,
    uint32_t *count)
{
	struct cam_plugin *p = plugin;
	camera_connection_t *conn;
	size_t i, n;

	free_devices(p);
	*devices = NULL;
	*count = 0;
	if (!(kinds & WKMEDIA_KIND_BIT(WKMEDIA_KIND_CAMERA)))
		return 0;
	conn = camera_connect(CAMERAD_NAME, 0);
	if (conn == NULL) {
		wkp_log(p->host, WKMEDIA_LOG_DEBUG, "camerad: %s", strerror(errno));
		return 0;
	}
	n = camera_count(conn);
	p->devs = calloc(n ? n : 1, sizeof(*p->devs));
	p->list = calloc(n ? n : 1, sizeof(*p->list));
	if (p->devs == NULL || p->list == NULL) {
		free_devices(p);
		camera_disconnect(conn);
		return -ENOMEM;
	}
	for (i = 0; i < n; i++) {
		const camera_info_t *info = camera_at(conn, i);
		struct cam_device *d = &p->devs[p->count];
		wkmedia_device *w = &p->list[p->count];
		camera_mode_t run;
		int running = camera_running_mode(conn, info->id, &run) == 1;

		camera_device_id(info, d->id, sizeof(d->id));
		snprintf(d->name, sizeof(d->name), "%s", info->name ? info->name : d->id);
		d->modes = camera_modes(info, running ? &run : NULL, &d->mode_count);
		if (d->modes == NULL || d->mode_count == 0) {
			free(d->modes);
			continue;
		}
		w->struct_size = sizeof(*w);
		w->kind = WKMEDIA_KIND_CAMERA;
		/* camerad asks the user itself; the first camera is the default. */
		w->flags = WKMEDIA_DEVICE_SYSTEM_CONSENT | (p->count == 0 ? WKMEDIA_DEVICE_DEFAULT : 0);
		w->id = d->id;
		w->name = d->name;
		w->video_modes = d->modes;
		w->video_mode_count = d->mode_count;
		p->count++;
	}
	camera_disconnect(conn);
	*devices = p->list;
	*count = p->count;
	return 0;
}

/* The monitor: a thread on a connection of its own, saying when cameras
   come and go, or all of them when camerad goes away or comes back. */
static void
monitor_event(camera_connection_t *conn, const camera_event_t *ev, void *ctx)
{
	struct cam_plugin *p = ctx;

	switch (ev->type) {
	case CAMERA_EVENT_ADDED:
	case CAMERA_EVENT_REMOVED:
		p->host->devices_changed(p->host->context);
		break;
	case CAMERA_EVENT_FRAME:
		camera_frame_release(conn, &ev->frame);
		break;
	default:
		break;
	}
}

static void *
monitor_thread(void *arg)
{
	struct cam_plugin *p = arg;
	camera_connection_t *conn = camera_connect(CAMERAD_NAME, 0);
	struct pollfd pfd[2];
	char c;

	for (;;) {
		int n = 1, timeout = -1;

		pfd[0].fd = p->wake[0];
		pfd[0].events = POLLIN;
		pfd[0].revents = 0;
		if (conn != NULL) {
			pfd[1].fd = camera_connection_fd(conn);
			pfd[1].events = POLLIN;
			pfd[1].revents = 0;
			n = 2;
		} else
			timeout = RECONNECT_MS;
		if (poll(pfd, n, timeout) == -1 && errno != EINTR)
			break;
		if (pfd[0].revents) {
			(void)read(p->wake[0], &c, 1);
			break;
		}
		if (conn == NULL) {
			if ((conn = camera_connect(CAMERAD_NAME, 0)) != NULL)
				p->host->devices_changed(p->host->context);
			continue;
		}
		if (n == 2 && pfd[1].revents && camera_dispatch(conn, monitor_event, p) < 0) {
			camera_disconnect(conn);
			conn = NULL;
			p->host->devices_changed(p->host->context);
		}
	}
	if (conn != NULL)
		camera_disconnect(conn);
	return NULL;
}

static int
cam_start_monitoring(void *plugin)
{
	struct cam_plugin *p = plugin;
	int error;

	if (p->monitoring)
		return 0;
	if ((error = wkp_wake_open(p->wake)) != 0)
		return error;
	if (pthread_create(&p->thread, NULL, monitor_thread, p) != 0) {
		wkp_wake_close(p->wake);
		return -EAGAIN;
	}
	p->monitoring = 1;
	return 0;
}

static void
cam_stop_monitoring(void *plugin)
{
	struct cam_plugin *p = plugin;

	if (!p->monitoring)
		return;
	(void)write(p->wake[1], "x", 1);
	pthread_join(p->thread, NULL);
	wkp_wake_close(p->wake);
	p->monitoring = 0;
}

/* ---- streams ------------------------------------------------------------ */

static int
cam_open(void *plugin, const wkmedia_open_params *params,
    const wkmedia_stream_callbacks *cb, wkmedia_stream **out)
{
	struct wkmedia_stream *s;

	if (params->device_id == NULL)
		return -ENOENT;
	if (cb->video_frame == NULL)
		return -EINVAL;
	s = calloc(1, sizeof(*s));
	if (s == NULL)
		return -ENOMEM;
	s->plugin = plugin;
	s->cb = *cb;
	snprintf(s->device_id, sizeof(s->device_id), "%s", params->device_id);
	s->want.format = camera_fourcc(params->video.format);
	s->want.width = params->video.width;
	s->want.height = params->video.height;
	/* fps_num/fps_den frames a second is an interval of
	   10000000 * fps_den / fps_num. */
	s->want.interval = params->video.fps_num ?
	    (uint32_t)(((uint64_t)10000000 * params->video.fps_den + params->video.fps_num / 2) / params->video.fps_num) : 0;
	s->wake[0] = s->wake[1] = -1;
	*out = s;
	return 0;
}

static void
cam_state(struct wkmedia_stream *s, uint32_t state, int error)
{
	if (s->cb.state_changed != NULL)
		s->cb.state_changed(s->cb.context, state, error);
}

static void
stream_event(camera_connection_t *conn, const camera_event_t *ev, void *ctx)
{
	struct wkmedia_stream *s = ctx;

	switch (ev->type) {
	case CAMERA_EVENT_STREAM:
		if (ev->stream.stream != s->stream || !s->stream)
			break;
		switch (ev->stream.state) {
		case CAMERA_STREAM_RUNNING:
			if (ev->stream.mode.format)
				s->mode = ev->stream.mode;
			cam_state(s, WKMEDIA_STREAM_RUNNING, 0);
			break;
		case CAMERA_STREAM_STOPPED:
			s->ended = 1;
			if (ev->stream.error == 0)
				cam_state(s, WKMEDIA_STREAM_STOPPED, 0);
			else
				cam_state(s, WKMEDIA_STREAM_FAILED, -ev->stream.error);
			break;
		case CAMERA_STREAM_DENIED:
			s->ended = 1;
			cam_state(s, WKMEDIA_STREAM_DENIED, -EPERM);
			break;
		default:
			break;
		}
		break;
	case CAMERA_EVENT_FRAME: {
		const camera_frame_t *f = &ev->frame;
		wkmedia_video_frame frame;
		const uint8_t *data;
		int i;

		if (f->stream != s->stream || !s->stream) {
			camera_frame_release(conn, f);
			break;
		}
		data = camera_frame_data(conn, f);
		memset(&frame, 0, sizeof(frame));
		frame.struct_size = sizeof(frame);
		frame.format = pixel_format(f->format);
		frame.width = f->width;
		frame.height = f->height;
		frame.size = f->size;
		frame.timestamp_ns = (int64_t)f->timestamp_ns;
		for (i = 0; i < 4; i++)
			frame.dmabuf_fd[i] = -1;
		frame.data[0] = data;
		switch (frame.format) {
		case WKMEDIA_PIXEL_YUYV:
		case WKMEDIA_PIXEL_UYVY:
			frame.plane_count = 1;
			frame.stride[0] = f->width * 2;
			break;
		case WKMEDIA_PIXEL_GRAY8:
			frame.plane_count = 1;
			frame.stride[0] = f->width;
			break;
		case WKMEDIA_PIXEL_NV12:
			frame.plane_count = 2;
			frame.stride[0] = frame.stride[1] = f->width;
			frame.data[1] = data != NULL ? data + (size_t)f->width * f->height : NULL;
			break;
		case WKMEDIA_PIXEL_MJPEG:
			frame.plane_count = 1;
			break;
		default:
			data = NULL;
			break;
		}
		if (data != NULL && f->size)
			s->cb.video_frame(s->cb.context, &frame);
		camera_frame_release(conn, f);
		break;
	}
	default:
		break;
	}
}

static void *
stream_thread(void *arg)
{
	struct wkmedia_stream *s = arg;
	struct pollfd pfd[2];

	while (!s->ended) {
		pfd[0].fd = s->wake[0];
		pfd[0].events = POLLIN;
		pfd[0].revents = 0;
		pfd[1].fd = camera_connection_fd(s->conn);
		pfd[1].events = POLLIN;
		pfd[1].revents = 0;
		if (poll(pfd, 2, -1) == -1) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pfd[0].revents)
			break;
		if (pfd[1].revents && camera_dispatch(s->conn, stream_event, s) < 0) {
			s->ended = 1;
			cam_state(s, WKMEDIA_STREAM_FAILED, -EPIPE);
		}
	}
	return NULL;
}

/* The camera's mode for what was asked: the same format and size at the
   nearest interval; or, if it runs now for someone else in that format and
   size, exactly its interval. */
static int
choose_mode(camera_connection_t *conn, const camera_info_t *info,
    const camera_mode_t *want, camera_mode_t *mode)
{
	uint32_t best = 0, diff, best_diff = UINT32_MAX;
	camera_mode_t run;
	size_t i, j;

	for (i = 0; i < info->format_count; i++) {
		const camera_format_t *f = &info->formats[i];

		if (f->format != want->format || f->width != want->width || f->height != want->height)
			continue;
		mode->format = f->format;
		mode->width = f->width;
		mode->height = f->height;
		if (want->interval == 0 || f->interval_count == 0)
			best = f->default_interval;
		for (j = 0; want->interval && j < f->interval_count && j < CAMERA_MAX_INTERVALS; j++) {
			diff = f->intervals[j] > want->interval ? f->intervals[j] - want->interval :
			    want->interval - f->intervals[j];
			if (diff < best_diff) {
				best_diff = diff;
				best = f->intervals[j];
			}
		}
		mode->interval = best;
		if (camera_running_mode(conn, info->id, &run) == 1 && run.format == mode->format &&
		    run.width == mode->width && run.height == mode->height)
			mode->interval = run.interval;
		return 0;
	}
	return -ENOTSUP;
}

static int cam_stop(wkmedia_stream *s);

static int
cam_start(wkmedia_stream *s)
{
	const camera_info_t *info;
	const char *name;
	int error;

	if (s->conn != NULL)
		return 0;
	name = s->plugin->host->app_name ? s->plugin->host->app_name : "WebKit";
	s->conn = camera_connect(name, 0);
	if (s->conn == NULL)
		return -(errno ? errno : ECONNREFUSED);
	info = camera_by_device_id(s->conn, s->device_id);
	if (info == NULL) {
		cam_stop(s);
		return -ENODEV;
	}
	memset(&s->mode, 0, sizeof(s->mode));
	if ((error = choose_mode(s->conn, info, &s->want, &s->mode)) != 0) {
		cam_stop(s);
		return error;
	}
	s->stream = camera_open(s->conn, info->id, &s->mode);
	if (s->stream == 0) {
		error = errno ? errno : EIO;
		cam_stop(s);
		return -error;
	}
	s->ended = 0;
	if ((error = wkp_wake_open(s->wake)) != 0) {
		cam_stop(s);
		return error;
	}
	if (pthread_create(&s->thread, NULL, stream_thread, s) != 0) {
		cam_stop(s);
		return -EAGAIN;
	}
	s->thread_running = 1;
	return 0;
}

static int
cam_stop(wkmedia_stream *s)
{
	if (s->thread_running) {
		(void)write(s->wake[1], "x", 1);
		pthread_join(s->thread, NULL);
		s->thread_running = 0;
	}
	wkp_wake_close(s->wake);
	if (s->conn != NULL) {
		/* camerad turns the camera off when no stream needs it. */
		if (s->stream && !s->ended)
			camera_close(s->conn, s->stream);
		camera_disconnect(s->conn);
		s->conn = NULL;
	}
	s->stream = 0;
	return 0;
}

static void
cam_close(wkmedia_stream *s)
{
	cam_stop(s);
	free(s);
}

static const wkmedia_plugin camerad_plugin = {
	.struct_size = sizeof(wkmedia_plugin),
	.abi_version = WKMEDIA_ABI_VERSION,
	.name = "camerad",
	.description = "NextBSD's cameras, from camerad",
	.kinds = WKMEDIA_KIND_BIT(WKMEDIA_KIND_CAMERA),
	.create = cam_create,
	.destroy = cam_destroy,
	.enumerate = cam_enumerate,
	.start_monitoring = cam_start_monitoring,
	.stop_monitoring = cam_stop_monitoring,
	.open = cam_open,
	.start = cam_start,
	.stop = cam_stop,
	.close = cam_close,
};

WKMEDIA_PLUGIN_EXPORT const wkmedia_plugin *
wkmedia_plugin_entry(uint32_t host_abi_version)
{
	if (WKMEDIA_ABI_MAJOR_OF(host_abi_version) != WKMEDIA_ABI_MAJOR)
		return NULL;
	return &camerad_plugin;
}
