/*
 * Copyright (C) 2026 Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * x11display: an X11 desktop's screens and windows for WebKit's screen
 * sharing (getDisplayMedia), through Xlib (and the MIT-SHM extension where
 * the server has it). For X11 desktops such as Gershwin, what wsdisplay is
 * for NextBSD's WindowServer.
 *
 * Devices: each X screen of $DISPLAY ("Entire Screen", "Screen 2"...), and
 * each top-level window shown that has a name (a window manager's frame is
 * looked through to the window it holds, as ICCCM's WM_STATE marks it). X11
 * has no consent prompt of its own; WebKit still asks for the page's
 * permission.
 *
 * Frames are copied from the server on a thread of each stream's own, at
 * the rate asked for (30 a second if none), as BGRX: the server's 24- and
 * 32-bit TrueColor visuals with red in 0xff0000, the common case.
 */

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#ifdef HAVE_XSHM
#include <sys/ipc.h>
#include <sys/shm.h>
#include <X11/extensions/XShm.h>
#endif

#include "../common.h"

#define MAX_DEVICES 256
#define DEFAULT_FPS 30

struct x11_device {
	char id[32];		/* "screen:0", "window:0x1400007" */
	char name[160];
	wkmedia_video_mode mode;
};

struct x11_plugin {
	const wkmedia_host *host;
	struct x11_device devs[MAX_DEVICES];
	wkmedia_device list[MAX_DEVICES];
	uint32_t count;
};

struct wkmedia_stream {
	struct x11_plugin *plugin;
	wkmedia_stream_callbacks cb;
	int is_window;
	int screen;
	Window window;
	uint32_t fps;

	pthread_t thread;
	int thread_running;
	volatile int stopping;
};

/* ---- the device list ---------------------------------------------------- */

static int
usable_visual(Display *dpy, int screen)
{
	Visual *v = DefaultVisual(dpy, screen);
	int depth = DefaultDepth(dpy, screen);

	return (depth == 24 || depth == 32) && v->red_mask == 0xff0000 &&
	    v->green_mask == 0x00ff00 && v->blue_mask == 0x0000ff;
}

static void
add_device(struct x11_plugin *p, int window, const char *id, const char *name,
    unsigned width, unsigned height, int is_default)
{
	struct x11_device *d;
	wkmedia_device *w;

	if (p->count >= MAX_DEVICES)
		return;
	d = &p->devs[p->count];
	w = &p->list[p->count];
	snprintf(d->id, sizeof(d->id), "%s", id);
	snprintf(d->name, sizeof(d->name), "%s", name);
	d->mode.format = WKMEDIA_PIXEL_BGRX;
	d->mode.width = width;
	d->mode.height = height;
	d->mode.fps_num = 0;
	d->mode.fps_den = 1;
	memset(w, 0, sizeof(*w));
	w->struct_size = sizeof(*w);
	w->kind = window ? WKMEDIA_KIND_WINDOW : WKMEDIA_KIND_SCREEN;
	w->flags = is_default ? WKMEDIA_DEVICE_DEFAULT : 0;
	w->id = d->id;
	w->name = d->name;
	w->video_modes = &d->mode;
	w->video_mode_count = 1;
	p->count++;
}

/* The client window in a top-level window (itself, or the child a window
   manager's frame holds: the one with WM_STATE), or None. */
static Window
client_window(Display *dpy, Window top, Atom wm_state)
{
	Atom type;
	int format;
	unsigned long n, after;
	unsigned char *data = NULL;
	Window root, parent, *children = NULL, found = None;
	unsigned int count, i;

	if (XGetWindowProperty(dpy, top, wm_state, 0, 0, False, AnyPropertyType, &type,
	    &format, &n, &after, &data) == Success && type != None) {
		if (data != NULL)
			XFree(data);
		return top;
	}
	if (data != NULL)
		XFree(data);
	if (!XQueryTree(dpy, top, &root, &parent, &children, &count))
		return None;
	for (i = 0; i < count && found == None; i++) {
		data = NULL;
		if (XGetWindowProperty(dpy, children[i], wm_state, 0, 0, False, AnyPropertyType,
		    &type, &format, &n, &after, &data) == Success && type != None)
			found = children[i];
		if (data != NULL)
			XFree(data);
	}
	if (children != NULL)
		XFree(children);
	return found;
}

static void
read_windows(struct x11_plugin *p, Display *dpy, int screen)
{
	Window root = RootWindow(dpy, screen), parent, *children = NULL;
	Atom wm_state = XInternAtom(dpy, "WM_STATE", False);
	unsigned int count, i;

	if (!XQueryTree(dpy, root, &root, &parent, &children, &count))
		return;
	/* Top to bottom: the front window first. */
	for (i = count; i-- > 0;) {
		XWindowAttributes attrs;
		Window client;
		char *name = NULL, id[32];

		if (!XGetWindowAttributes(dpy, children[i], &attrs) ||
		    attrs.map_state != IsViewable || attrs.override_redirect ||
		    attrs.width < 16 || attrs.height < 16)
			continue;
		client = client_window(dpy, children[i], wm_state);
		if (client == None || !XFetchName(dpy, client, &name) || name == NULL || !name[0]) {
			if (name != NULL)
				XFree(name);
			continue;
		}
		/* The frame: what's seen, decorations and all. */
		snprintf(id, sizeof(id), "window:0x%lx", (unsigned long)children[i]);
		add_device(p, 1, id, name, (unsigned)attrs.width, (unsigned)attrs.height, 0);
		XFree(name);
	}
	if (children != NULL)
		XFree(children);
}

/* ---- the plugin --------------------------------------------------------- */

static void *
x11_create(const wkmedia_host *host)
{
	struct x11_plugin *p;
	const char *display = getenv("DISPLAY");

	/* No X server to share: nothing to offer. */
	if (display == NULL || !display[0])
		return NULL;
	p = calloc(1, sizeof(*p));
	if (p == NULL)
		return NULL;
	p->host = host;
	return p;
}

static void
x11_destroy(void *plugin)
{
	free(plugin);
}

static int
x11_enumerate(void *plugin, uint32_t kinds, const wkmedia_device **devices,
    uint32_t *count)
{
	struct x11_plugin *p = plugin;
	Display *dpy;
	int s, n;

	p->count = 0;
	*devices = p->list;
	*count = 0;
	if ((dpy = XOpenDisplay(NULL)) == NULL)
		return 0;
	n = ScreenCount(dpy);
	if (kinds & WKMEDIA_KIND_BIT(WKMEDIA_KIND_SCREEN)) {
		for (s = 0; s < n; s++) {
			char id[32], name[64];

			if (!usable_visual(dpy, s))
				continue;
			snprintf(id, sizeof(id), "screen:%d", s);
			if (n == 1)
				snprintf(name, sizeof(name), "Entire Screen");
			else
				snprintf(name, sizeof(name), "Screen %d", s + 1);
			add_device(p, 0, id, name, (unsigned)DisplayWidth(dpy, s),
			    (unsigned)DisplayHeight(dpy, s), s == DefaultScreen(dpy));
		}
	}
	if ((kinds & WKMEDIA_KIND_BIT(WKMEDIA_KIND_WINDOW)) && usable_visual(dpy, DefaultScreen(dpy)))
		read_windows(p, dpy, DefaultScreen(dpy));
	XCloseDisplay(dpy);
	*count = p->count;
	return 0;
}

static int
x11_open(void *plugin, const wkmedia_open_params *params,
    const wkmedia_stream_callbacks *cb, wkmedia_stream **out)
{
	struct wkmedia_stream *s;
	const char *id = params->device_id;
	unsigned long window;
	int screen;

	if (id == NULL || cb->video_frame == NULL)
		return -EINVAL;
	s = calloc(1, sizeof(*s));
	if (s == NULL)
		return -ENOMEM;
	if (sscanf(id, "screen:%d", &screen) == 1)
		s->screen = screen;
	else if (sscanf(id, "window:%lx", &window) == 1) {
		s->is_window = 1;
		s->window = (Window)window;
	} else {
		free(s);
		return -ENOENT;
	}
	s->plugin = plugin;
	s->cb = *cb;
	s->fps = params->video.fps_num && params->video.fps_den ?
	    params->video.fps_num / params->video.fps_den : DEFAULT_FPS;
	if (s->fps == 0 || s->fps > 60)
		s->fps = DEFAULT_FPS;
	*out = s;
	return 0;
}

static void
x11_state(struct wkmedia_stream *s, uint32_t state, int error)
{
	if (s->cb.state_changed != NULL)
		s->cb.state_changed(s->cb.context, state, error);
}

static int ignore_errors(Display *dpy, XErrorEvent *ev)
{
	(void)dpy;
	(void)ev;
	return 0;
}

static void
send_image(struct wkmedia_stream *s, XImage *image)
{
	wkmedia_video_frame frame;
	int i;

	memset(&frame, 0, sizeof(frame));
	frame.struct_size = sizeof(frame);
	frame.format = WKMEDIA_PIXEL_BGRX;
	frame.width = (uint32_t)image->width;
	frame.height = (uint32_t)image->height;
	frame.plane_count = 1;
	frame.data[0] = (const uint8_t *)image->data;
	frame.stride[0] = (uint32_t)image->bytes_per_line;
	for (i = 0; i < 4; i++)
		frame.dmabuf_fd[i] = -1;
	frame.timestamp_ns = wkp_monotonic_ns();
	s->cb.video_frame(s->cb.context, &frame);
}

static void *
capture_thread(void *arg)
{
	struct wkmedia_stream *s = arg;
	Display *dpy = XOpenDisplay(NULL);
	Window target;
	int64_t interval, next;
#ifdef HAVE_XSHM
	XShmSegmentInfo shm;
	XImage *shm_image = NULL;
	int shm_w = 0, shm_h = 0;
	int use_shm;
#endif

	if (dpy == NULL) {
		x11_state(s, WKMEDIA_STREAM_FAILED, -ECONNREFUSED);
		return NULL;
	}
	/* A window that went away is an end, not a crash. */
	XSetErrorHandler(ignore_errors);
	target = s->is_window ? s->window : RootWindow(dpy, s->screen < ScreenCount(dpy) ? s->screen : 0);
#ifdef HAVE_XSHM
	use_shm = XShmQueryExtension(dpy);
	memset(&shm, 0, sizeof(shm));
	shm.shmid = -1;
#endif
	x11_state(s, WKMEDIA_STREAM_RUNNING, 0);
	interval = 1000000000 / s->fps;
	next = wkp_monotonic_ns();
	while (!s->stopping) {
		XWindowAttributes attrs;
		struct timespec ts;
		int64_t wait;

		if (!XGetWindowAttributes(dpy, target, &attrs) ||
		    (s->is_window && attrs.map_state != IsViewable)) {
			/* The window closed (or was hidden): sharing it is over. */
			x11_state(s, WKMEDIA_STREAM_STOPPED, 0);
			break;
		}
#ifdef HAVE_XSHM
		if (use_shm && (shm_image == NULL || shm_w != attrs.width || shm_h != attrs.height)) {
			if (shm_image != NULL) {
				XShmDetach(dpy, &shm);
				XDestroyImage(shm_image);
				shmdt(shm.shmaddr);
				shm_image = NULL;
			}
			shm_image = XShmCreateImage(dpy, attrs.visual, (unsigned)attrs.depth, ZPixmap,
			    NULL, &shm, (unsigned)attrs.width, (unsigned)attrs.height);
			if (shm_image != NULL) {
				shm.shmid = shmget(IPC_PRIVATE, (size_t)shm_image->bytes_per_line * shm_image->height,
				    IPC_CREAT | 0600);
				shm.shmaddr = shm_image->data = shm.shmid != -1 ? shmat(shm.shmid, NULL, 0) : (char *)-1;
				shm.readOnly = False;
				if (shm.shmid == -1 || shm.shmaddr == (char *)-1 || !XShmAttach(dpy, &shm)) {
					if (shm.shmaddr != (char *)-1 && shm.shmaddr != NULL)
						shmdt(shm.shmaddr);
					shm_image->data = NULL;
					XDestroyImage(shm_image);
					shm_image = NULL;
					use_shm = 0;
				}
				XSync(dpy, False);
				/* Marked for removal now: it goes when both sides detach. */
				if (shm.shmid != -1)
					shmctl(shm.shmid, IPC_RMID, NULL);
				shm_w = attrs.width;
				shm_h = attrs.height;
			} else
				use_shm = 0;
		}
		if (use_shm && shm_image != NULL) {
			if (XShmGetImage(dpy, target, shm_image, 0, 0, AllPlanes))
				send_image(s, shm_image);
		} else
#endif
		{
			XImage *image = XGetImage(dpy, target, 0, 0, (unsigned)attrs.width,
			    (unsigned)attrs.height, AllPlanes, ZPixmap);

			if (image != NULL) {
				if (image->bits_per_pixel == 32)
					send_image(s, image);
				XDestroyImage(image);
			}
		}
		next += interval;
		wait = next - wkp_monotonic_ns();
		if (wait < 0) {
			/* Behind: carry on from now. */
			next = wkp_monotonic_ns();
			continue;
		}
		ts.tv_sec = (time_t)(wait / 1000000000);
		ts.tv_nsec = (long)(wait % 1000000000);
		nanosleep(&ts, NULL);
	}
#ifdef HAVE_XSHM
	if (shm_image != NULL) {
		XShmDetach(dpy, &shm);
		XDestroyImage(shm_image);
		shmdt(shm.shmaddr);
	}
#endif
	XCloseDisplay(dpy);
	return NULL;
}

static int
x11_start(wkmedia_stream *s)
{
	if (s->thread_running)
		return 0;
	s->stopping = 0;
	if (pthread_create(&s->thread, NULL, capture_thread, s) != 0)
		return -EAGAIN;
	s->thread_running = 1;
	return 0;
}

static int
x11_stop(wkmedia_stream *s)
{
	if (!s->thread_running)
		return 0;
	s->stopping = 1;
	pthread_join(s->thread, NULL);
	s->thread_running = 0;
	return 0;
}

static void
x11_close(wkmedia_stream *s)
{
	x11_stop(s);
	free(s);
}

static const wkmedia_plugin x11display_plugin = {
	.struct_size = sizeof(wkmedia_plugin),
	.abi_version = WKMEDIA_ABI_VERSION,
	.name = "x11display",
	.description = "An X11 desktop's screens and windows",
	.kinds = WKMEDIA_KIND_BIT(WKMEDIA_KIND_SCREEN) | WKMEDIA_KIND_BIT(WKMEDIA_KIND_WINDOW),
	.create = x11_create,
	.destroy = x11_destroy,
	.enumerate = x11_enumerate,
	.open = x11_open,
	.start = x11_start,
	.stop = x11_stop,
	.close = x11_close,
};

WKMEDIA_PLUGIN_EXPORT const wkmedia_plugin *
wkmedia_plugin_entry(uint32_t host_abi_version)
{
	if (WKMEDIA_ABI_MAJOR_OF(host_abi_version) != WKMEDIA_ABI_MAJOR)
		return NULL;
	return &x11display_plugin;
}
