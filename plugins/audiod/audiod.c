/*
 * Copyright (C) 2026 Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * audiod: NextBSD's sound for WebKit, through audiod, NextBSD's sound
 * server: microphones for getUserMedia, and speakers that pages can choose
 * (setSinkId) and that WebKit plays through. Ported from
 * webkit-on-gnustep/gstreamer-plugins' audioddeviceprovider and audiodsink
 * to WebKit's media plugin interface.
 *
 * audiod plays /dev/dsp (its mixer) through the output chosen in Sound and
 * records it from the input chosen there, and says which those are in
 * /var/run/audiod.plist. So audiod's /dev/dsp comes first, as the default
 * speaker and microphone, under the name of the device it plays to or
 * records from; then every other sound device, under the name audiod and
 * Sound give it (" #2" and on when several share one, as a graphics card's
 * HDMI outputs do). A speaker and a microphone of one device share a group.
 * The list is watched (audiod's state and /dev/sndstat), so a device
 * plugged in or a change in Sound shows up.
 *
 * A microphone stream reads 10 ms blocks from the device on a thread of its
 * own. A speaker stream asks the engine for each block on its thread and
 * writes it; it keeps live sound in step with audiod's mixer as audiodsink
 * did: virtual_oss takes about three times the buffer it reports before a
 * write blocks, so before a write that would put more in the device than
 * it reported, the thread waits until the moment it fits, worked out from
 * the device's delay and rate.
 *
 * Samples are what the device takes: float if it can, else 32- or 16-bit
 * (get_audio_mode says which); rate and channels as asked if it can.
 */

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/soundcard.h>
#include <sys/stat.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../common.h"

#define AUDIOD_STATE "/var/run/audiod.plist"
#define AUDIOD_DSP "/dev/dsp"
#define SNDSTAT "/dev/sndstat"
#define MAX_DEVICES 64
#define WATCH_MS 2000

struct aud_device {
	char id[96];		/* "out:/dev/dsp", "in:/dev/dsp3" */
	char name[160];
	char group[160];
	char path[64];
};

static const wkmedia_audio_mode audio_modes[] = {
	{ WKMEDIA_SAMPLE_S32, 48000, 2 },
	{ WKMEDIA_SAMPLE_S16, 48000, 2 },
};

struct aud_plugin {
	const wkmedia_host *host;
	struct aud_device devs[MAX_DEVICES];
	wkmedia_device list[MAX_DEVICES];
	uint32_t count;

	pthread_t thread;
	int monitoring;
	int wake[2];
};

struct wkmedia_stream {
	struct aud_plugin *plugin;
	wkmedia_stream_callbacks cb;
	char path[64];
	int speaker;
	wkmedia_audio_mode want, mode;

	int fd;
	int bytes_per_frame;
	int buffer_bytes;	/* what the device said it holds */
	pthread_t thread;
	int thread_running;
	volatile int stopping;
};

/* ---- audiod's state and the device list --------------------------------- */

/* The string for key in audiod's state (an XML property list of strings, as
   audiod writes it), into out; 0 if it's there. */
static int
audiod_string(const char *state, const char *key, char *out, size_t size)
{
	static const char *escapes[][2] = {
		{ "&lt;", "<" }, { "&gt;", ">" }, { "&quot;", "\"" }, { "&apos;", "'" }, { "&amp;", "&" }
	};
	char tag[128];
	const char *p, *end;
	size_t n = 0, i;

	if (state == NULL || size == 0)
		return -1;
	snprintf(tag, sizeof(tag), "<key>%s</key>", key);
	if ((p = strstr(state, tag)) == NULL)
		return -1;
	p += strlen(tag);
	while (isspace((unsigned char)*p))
		p++;
	if (strncmp(p, "<string>", 8) != 0)
		return -1;
	p += 8;
	if ((end = strstr(p, "</string>")) == NULL || end == p)
		return -1;
	while (p < end && n + 1 < size) {
		for (i = 0; i < WKP_COUNTOF(escapes); i++) {
			size_t len = strlen(escapes[i][0]);

			if ((size_t)(end - p) >= len && strncmp(p, escapes[i][0], len) == 0) {
				out[n++] = escapes[i][1][0];
				p += len;
				break;
			}
		}
		if (i == WKP_COUNTOF(escapes))
			out[n++] = *p++;
	}
	out[n] = '\0';
	return 0;
}

static char *
read_file(const char *path)
{
	char *buf = NULL;
	size_t len = 0, cap = 0;
	ssize_t r;
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd == -1)
		return NULL;
	for (;;) {
		if (len + 4096 + 1 > cap) {
			char *more = realloc(buf, cap = len + 4096 + 1);

			if (more == NULL) {
				free(buf);
				close(fd);
				return NULL;
			}
			buf = more;
		}
		r = read(fd, buf + len, 4096);
		if (r <= 0)
			break;
		len += (size_t)r;
	}
	close(fd);
	if (buf != NULL)
		buf[len] = '\0';
	return buf;
}

static int
can_open(const char *path, int speaker)
{
	int fd = open(path, (speaker ? O_WRONLY : O_RDONLY) | O_NONBLOCK | O_CLOEXEC);

	if (fd == -1)
		return 0;
	close(fd);
	return 1;
}

static void
add_device(struct aud_plugin *p, int speaker, const char *path, const char *name,
    const char *group, int is_default)
{
	struct aud_device *d;
	wkmedia_device *w;

	if (p->count >= MAX_DEVICES)
		return;
	d = &p->devs[p->count];
	w = &p->list[p->count];
	snprintf(d->id, sizeof(d->id), "%s:%s", speaker ? "out" : "in", path);
	snprintf(d->name, sizeof(d->name), "%s", name);
	snprintf(d->group, sizeof(d->group), "%s", group);
	snprintf(d->path, sizeof(d->path), "%s", path);
	memset(w, 0, sizeof(*w));
	w->struct_size = sizeof(*w);
	w->kind = speaker ? WKMEDIA_KIND_SPEAKER : WKMEDIA_KIND_MICROPHONE;
	w->flags = is_default ? WKMEDIA_DEVICE_DEFAULT : 0;
	w->id = d->id;
	w->name = d->name;
	w->group_id = d->group;
	w->audio_modes = audio_modes;
	w->audio_mode_count = WKP_COUNTOF(audio_modes);
	p->count++;
}

static void
read_devices(struct aud_plugin *p, uint32_t kinds)
{
	char out_name[160] = "", out_path[64] = "", in_name[160] = "", in_path[64] = "";
	int want_out = (kinds & WKMEDIA_KIND_BIT(WKMEDIA_KIND_SPEAKER)) != 0;
	int want_in = (kinds & WKMEDIA_KIND_BIT(WKMEDIA_KIND_MICROPHONE)) != 0;
	char *state, *sndstat, *line, *next;
	struct {
		char name[160];
		unsigned n;
	} seen[MAX_DEVICES];
	unsigned nseen = 0, i;

	p->count = 0;
	state = read_file(AUDIOD_STATE);
	audiod_string(state, "Output", out_name, sizeof(out_name));
	audiod_string(state, "OutputDevice", out_path, sizeof(out_path));
	audiod_string(state, "Input", in_name, sizeof(in_name));
	audiod_string(state, "InputDevice", in_path, sizeof(in_path));
	free(state);

	/* audiod's /dev/dsp, first and the default, named after the device it
	   is on. */
	if (want_out && out_name[0] && out_path[0] && strcmp(out_path, "/dev/null") != 0 &&
	    can_open(AUDIOD_DSP, 1))
		add_device(p, 1, AUDIOD_DSP, out_name, out_name, 1);
	if (want_in && in_name[0] && in_path[0] && strcmp(in_path, "/dev/null") != 0 &&
	    can_open(AUDIOD_DSP, 0))
		add_device(p, 0, AUDIOD_DSP, in_name, in_name, 1);

	/* The others, from the sound system's list:
	   "pcm0: <Description> (play/rec) default". */
	if ((sndstat = read_file(SNDSTAT)) == NULL)
		return;
	for (line = sndstat; line != NULL && *line; line = next) {
		char path[64], name[160];
		const char *desc, *desc_end;
		unsigned unit;
		int play, rec;

		next = strchr(line, '\n');
		if (next != NULL)
			*next++ = '\0';
		if (sscanf(line, "pcm%u:", &unit) != 1)
			continue;
		play = strstr(line, "play") != NULL;
		rec = strstr(line, "rec") != NULL;
		if (!play && !rec)
			play = rec = 1;
		snprintf(path, sizeof(path), "/dev/dsp%u", unit);
		desc = strchr(line, '<');
		desc_end = strrchr(line, '>');
		if (desc != NULL && desc_end != NULL && desc_end > desc + 1)
			snprintf(name, sizeof(name), "%.*s", (int)(desc_end - desc - 1), desc + 1);
		else
			snprintf(name, sizeof(name), "%s", path);
		/* Several can share a name: told apart as audiod does. */
		for (i = 0; i < nseen; i++)
			if (strcmp(seen[i].name, name) == 0)
				break;
		if (i == nseen && nseen < MAX_DEVICES) {
			snprintf(seen[nseen].name, sizeof(seen[nseen].name), "%s", name);
			seen[nseen++].n = 0;
		}
		if (i < nseen && ++seen[i].n > 1) {
			char numbered[160];

			snprintf(numbered, sizeof(numbered), "%.150s #%u", name, seen[i].n);
			snprintf(name, sizeof(name), "%s", numbered);
		}
		/* The one audiod is on is already there, as /dev/dsp. */
		if (want_out && play && strcmp(out_path, path) != 0 && can_open(path, 1))
			add_device(p, 1, path, name, name, 0);
		if (want_in && rec && strcmp(in_path, path) != 0 && can_open(path, 0))
			add_device(p, 0, path, name, name, 0);
	}
	free(sndstat);
}

/* ---- the plugin --------------------------------------------------------- */

static void *
aud_create(const wkmedia_host *host)
{
	struct aud_plugin *p;

	/* Not NextBSD's sound server: nothing to offer. */
	if (access(AUDIOD_STATE, R_OK) != 0)
		return NULL;
	p = calloc(1, sizeof(*p));
	if (p == NULL)
		return NULL;
	p->host = host;
	p->wake[0] = p->wake[1] = -1;
	return p;
}

static void aud_stop_monitoring(void *plugin);

static void
aud_destroy(void *plugin)
{
	aud_stop_monitoring(plugin);
	free(plugin);
}

static int
aud_enumerate(void *plugin, uint32_t kinds, const wkmedia_device **devices,
    uint32_t *count)
{
	struct aud_plugin *p = plugin;

	read_devices(p, kinds);
	*devices = p->list;
	*count = p->count;
	return 0;
}

/* What the list depends on, to notice a change. */
static uint64_t
devices_signature(void)
{
	uint64_t h = 1469598103934665603ULL;
	struct stat st;
	char *s;
	const char *c;

	if (stat(AUDIOD_STATE, &st) == 0)
		h = (h ^ (uint64_t)st.st_mtime) * 1099511628211ULL;
	if ((s = read_file(SNDSTAT)) != NULL) {
		for (c = s; *c; c++)
			h = (h ^ (unsigned char)*c) * 1099511628211ULL;
		free(s);
	}
	return h;
}

static void *
monitor_thread(void *arg)
{
	struct aud_plugin *p = arg;
	uint64_t last = devices_signature(), now;
	struct pollfd pfd;
	char c;

	for (;;) {
		pfd.fd = p->wake[0];
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, WATCH_MS) == -1 && errno != EINTR)
			break;
		if (pfd.revents) {
			(void)read(p->wake[0], &c, 1);
			break;
		}
		if ((now = devices_signature()) != last) {
			last = now;
			p->host->devices_changed(p->host->context);
		}
	}
	return NULL;
}

static int
aud_start_monitoring(void *plugin)
{
	struct aud_plugin *p = plugin;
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
aud_stop_monitoring(void *plugin)
{
	struct aud_plugin *p = plugin;

	if (!p->monitoring)
		return;
	(void)write(p->wake[1], "x", 1);
	pthread_join(p->thread, NULL);
	wkp_wake_close(p->wake);
	p->monitoring = 0;
}

/* ---- streams ------------------------------------------------------------ */

static int
oss_format(uint32_t sample)
{
	switch (sample) {
	case WKMEDIA_SAMPLE_S16:
		return AFMT_S16_NE;
	case WKMEDIA_SAMPLE_S32:
		return AFMT_S32_NE;
#ifdef AFMT_F32_NE
	case WKMEDIA_SAMPLE_F32:
		return AFMT_F32_NE;
#endif
	default:
		return 0;
	}
}

static int
sample_bytes(uint32_t sample)
{
	return sample == WKMEDIA_SAMPLE_S16 ? 2 : 4;
}

static int
aud_open(void *plugin, const wkmedia_open_params *params,
    const wkmedia_stream_callbacks *cb, wkmedia_stream **out)
{
	struct wkmedia_stream *s;
	const char *id = params->device_id;
	int speaker;

	if (id == NULL)
		return -ENOENT;
	if (strncmp(id, "out:", 4) == 0)
		speaker = 1;
	else if (strncmp(id, "in:", 3) == 0)
		speaker = 0;
	else
		return -ENOENT;
	if ((speaker && cb->audio_render == NULL) || (!speaker && cb->audio_captured == NULL))
		return -EINVAL;
	s = calloc(1, sizeof(*s));
	if (s == NULL)
		return -ENOMEM;
	s->plugin = plugin;
	s->cb = *cb;
	s->speaker = speaker;
	snprintf(s->path, sizeof(s->path), "%s", id + (speaker ? 4 : 3));
	s->want = params->audio;
	if (!s->want.rate)
		s->want.rate = 48000;
	if (!s->want.channels)
		s->want.channels = speaker ? 2 : 1;
	s->fd = -1;

	/* Open it now, to know the mode it gives. */
	{
		static const uint32_t order[] = { WKMEDIA_SAMPLE_F32, WKMEDIA_SAMPLE_S32, WKMEDIA_SAMPLE_S16 };
		int fd, value, ok = 0;
		size_t i;

		fd = open(s->path, (speaker ? O_WRONLY : O_RDONLY) | O_CLOEXEC);
		if (fd == -1) {
			int error = errno;

			free(s);
			return -error;
		}
		/* The format asked for first, then the others, best first. */
		for (i = 0; i <= WKP_COUNTOF(order) && !ok; i++) {
			uint32_t sample = i == 0 ? s->want.format : order[i - 1];

			value = oss_format(sample);
			if (value && ioctl(fd, SNDCTL_DSP_SETFMT, &value) != -1 && value == oss_format(sample)) {
				s->mode.format = sample;
				ok = 1;
			}
		}
		value = (int)s->want.channels;
		if (ok && ioctl(fd, SNDCTL_DSP_CHANNELS, &value) != -1 && value > 0)
			s->mode.channels = (uint32_t)value;
		else
			ok = 0;
		value = (int)s->want.rate;
		if (ok && ioctl(fd, SNDCTL_DSP_SPEED, &value) != -1 && value > 0)
			s->mode.rate = (uint32_t)value;
		else
			ok = 0;
		if (!ok) {
			close(fd);
			free(s);
			return -ENOTSUP;
		}
		s->fd = fd;
		s->bytes_per_frame = sample_bytes(s->mode.format) * (int)s->mode.channels;
	}
	*out = s;
	return 0;
}

static void
aud_state(struct wkmedia_stream *s, uint32_t state, int error)
{
	if (s->cb.state_changed != NULL)
		s->cb.state_changed(s->cb.context, state, error);
}

static void *
capture_thread(void *arg)
{
	struct wkmedia_stream *s = arg;
	uint32_t frames = s->mode.rate / 100;
	size_t bytes = (size_t)frames * (size_t)s->bytes_per_frame;
	uint8_t *buf = malloc(bytes);
	size_t got = 0;
	ssize_t r;

	if (buf == NULL) {
		aud_state(s, WKMEDIA_STREAM_FAILED, -ENOMEM);
		return NULL;
	}
	aud_state(s, WKMEDIA_STREAM_RUNNING, 0);
	while (!s->stopping) {
		struct pollfd pfd = { s->fd, POLLIN, 0 };

		/* Wake now and then to notice stop(). */
		if (poll(&pfd, 1, 100) <= 0)
			continue;
		r = read(s->fd, buf + got, bytes - got);
		if (r < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			aud_state(s, WKMEDIA_STREAM_FAILED, -errno);
			break;
		}
		if (r == 0)
			continue;
		got += (size_t)r;
		if (got == bytes) {
			wkmedia_audio_buffer block;

			memset(&block, 0, sizeof(block));
			block.struct_size = sizeof(block);
			block.format = s->mode.format;
			block.rate = s->mode.rate;
			block.channels = s->mode.channels;
			block.frames = frames;
			block.data = buf;
			/* Its first sample came in a block's time ago. */
			block.timestamp_ns = wkp_monotonic_ns() - 10000000;
			s->cb.audio_captured(s->cb.context, &block);
			got = 0;
		}
	}
	free(buf);
	return NULL;
}

/* The device's delay in bytes, or -1. */
static int
delay_bytes(int fd)
{
	int delay;

	if (ioctl(fd, SNDCTL_DSP_GETODELAY, &delay) == -1)
		return -1;
	return delay;
}

static void *
play_thread(void *arg)
{
	struct wkmedia_stream *s = arg;
	uint32_t frames = s->mode.rate / 100;
	size_t bytes = (size_t)frames * (size_t)s->bytes_per_frame;
	int bytes_per_second = (int)s->mode.rate * s->bytes_per_frame;
	uint8_t *buf = malloc(bytes);
	uint32_t got;
	int delay, excess;

	if (buf == NULL) {
		aud_state(s, WKMEDIA_STREAM_FAILED, -ENOMEM);
		return NULL;
	}
	aud_state(s, WKMEDIA_STREAM_RUNNING, 0);
	while (!s->stopping) {
		got = s->cb.audio_render(s->cb.context, buf, frames);
		if (got < frames)
			memset(buf + (size_t)got * s->bytes_per_frame, 0, (size_t)(frames - got) * s->bytes_per_frame);
		/* Keep the device holding no more than it said it would. */
		if (s->buffer_bytes > (int)bytes && (delay = delay_bytes(s->fd)) >= 0 &&
		    (excess = delay + (int)bytes - s->buffer_bytes) > 0 && bytes_per_second > 0) {
			int64_t ns = (int64_t)excess * 1000000000 / bytes_per_second;
			struct timespec ts;

			if (ns > 1000000000)
				ns = 1000000000;
			ts.tv_sec = (time_t)(ns / 1000000000);
			ts.tv_nsec = (long)(ns % 1000000000);
			while (!s->stopping && nanosleep(&ts, &ts) == -1 && errno == EINTR)
				;
		}
		if (s->stopping)
			break;
		if (write(s->fd, buf, bytes) < 0 && errno != EINTR) {
			aud_state(s, WKMEDIA_STREAM_FAILED, -errno);
			break;
		}
	}
	free(buf);
	return NULL;
}

static int
aud_start(wkmedia_stream *s)
{
	if (s->thread_running)
		return 0;
	if (s->speaker) {
		audio_buf_info info;

		/* Fragments of 10 ms (a power of two at or under), as many as it
		   likes. */
		int bytes = (int)(s->mode.rate / 100) * s->bytes_per_frame, log2 = 4, fragment;

		while ((1 << (log2 + 1)) <= bytes && log2 < 16)
			log2++;
		fragment = (0x7fff << 16) | log2;
		(void)ioctl(s->fd, SNDCTL_DSP_SETFRAGMENT, &fragment);
		if (ioctl(s->fd, SNDCTL_DSP_GETOSPACE, &info) != -1)
			s->buffer_bytes = info.fragsize * info.fragstotal;
	}
	s->stopping = 0;
	if (pthread_create(&s->thread, NULL, s->speaker ? play_thread : capture_thread, s) != 0)
		return -EAGAIN;
	s->thread_running = 1;
	return 0;
}

static int
aud_stop(wkmedia_stream *s)
{
	if (!s->thread_running)
		return 0;
	s->stopping = 1;
	pthread_join(s->thread, NULL);
	s->thread_running = 0;
	if (s->speaker)
		(void)ioctl(s->fd, SNDCTL_DSP_HALT_OUTPUT, NULL);
	return 0;
}

static void
aud_close(wkmedia_stream *s)
{
	aud_stop(s);
	if (s->fd != -1)
		close(s->fd);
	free(s);
}

static int
aud_get_audio_mode(wkmedia_stream *s, wkmedia_audio_mode *mode)
{
	*mode = s->mode;
	return 0;
}

static int
aud_get_latency(wkmedia_stream *s, int64_t *latency_ns)
{
	int delay;

	if (!s->speaker || s->fd == -1 || (delay = delay_bytes(s->fd)) < 0 || !s->bytes_per_frame)
		return -ENOTSUP;
	*latency_ns = (int64_t)(delay / s->bytes_per_frame) * 1000000000 / s->mode.rate;
	return 0;
}

static const wkmedia_plugin audiod_plugin = {
	.struct_size = sizeof(wkmedia_plugin),
	.abi_version = WKMEDIA_ABI_VERSION,
	.name = "audiod",
	.description = "NextBSD's sound devices, through audiod",
	.kinds = WKMEDIA_KIND_BIT(WKMEDIA_KIND_MICROPHONE) | WKMEDIA_KIND_BIT(WKMEDIA_KIND_SPEAKER),
	.create = aud_create,
	.destroy = aud_destroy,
	.enumerate = aud_enumerate,
	.start_monitoring = aud_start_monitoring,
	.stop_monitoring = aud_stop_monitoring,
	.open = aud_open,
	.start = aud_start,
	.stop = aud_stop,
	.close = aud_close,
	.get_audio_mode = aud_get_audio_mode,
	.get_latency = aud_get_latency,
};

WKMEDIA_PLUGIN_EXPORT const wkmedia_plugin *
wkmedia_plugin_entry(uint32_t host_abi_version)
{
	if (WKMEDIA_ABI_MAJOR_OF(host_abi_version) != WKMEDIA_ABI_MAJOR)
		return NULL;
	return &audiod_plugin;
}
