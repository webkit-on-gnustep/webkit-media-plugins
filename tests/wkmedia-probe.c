/*
 * Copyright (C) 2026 Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * wkmedia-probe: load media plugins as WebKit does and list their devices;
 * optionally take a few seconds of frames from a screen or window and say
 * how many came, of what size (nothing is saved or shown).
 *
 *   wkmedia-probe obj/wsdisplay.so [...]
 *   wkmedia-probe --capture screen 2 obj/wsdisplay.so
 *   wkmedia-probe --load-only obj/plugins/wsdisplay.so [...]
 *
 * Only screens and windows can be captured here: cameras, microphones and
 * speakers are listed, never opened. --load-only stops after loading each
 * plugin and checking its interface version, as WebKit does, without
 * starting it: nothing talks to a service or a device (gmake check).
 * It exits 1 if a plugin can't be loaded or is for another major version.
 */

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <wkmedia/wkmedia-plugin.h>

static const char *kind_names[] = { "?", "camera", "microphone", "screen", "window", "speaker" };

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned frames, last_w, last_h, last_format;
static int final_state;

static void
log_message(void *ctx, int level, const char *message)
{
	(void)ctx;
	fprintf(stderr, "  [log %d] %s\n", level, message);
}

static void
devices_changed(void *ctx)
{
	(void)ctx;
	printf("  (devices changed)\n");
}

static void
on_frame(void *ctx, const wkmedia_video_frame *f)
{
	(void)ctx;
	pthread_mutex_lock(&lock);
	frames++;
	last_w = f->width;
	last_h = f->height;
	last_format = f->format;
	pthread_mutex_unlock(&lock);
}

static void
on_state(void *ctx, uint32_t state, int error)
{
	(void)ctx;
	printf("  state %u (error %d)\n", state, error);
	if (state != WKMEDIA_STREAM_RUNNING)
		final_state = (int)state;
}

static void
capture(const wkmedia_plugin *table, void *instance, const wkmedia_device *d, int seconds)
{
	wkmedia_open_params params;
	wkmedia_stream_callbacks cb;
	wkmedia_stream *stream = NULL;
	int r;

	memset(&params, 0, sizeof(params));
	params.struct_size = sizeof(params);
	params.device_id = d->id;
	params.video.fps_num = 10;
	params.video.fps_den = 1;
	memset(&cb, 0, sizeof(cb));
	cb.struct_size = sizeof(cb);
	cb.video_frame = on_frame;
	cb.state_changed = on_state;
	if ((r = table->open(instance, &params, &cb, &stream)) != 0) {
		printf("  open: %s\n", strerror(-r));
		return;
	}
	if ((r = table->start(stream)) != 0)
		printf("  start: %s\n", strerror(-r));
	else
		sleep((unsigned)seconds);
	table->close(stream);
	printf("  %u frames in %d s, last %ux%u format %u\n", frames, seconds, last_w, last_h, last_format);
}

int
main(int argc, char **argv)
{
	const char *capture_kind = NULL;
	int capture_seconds = 0, load_only = 0, status = 0, i;

	if (argc > 1 && strcmp(argv[1], "--load-only") == 0) {
		load_only = 1;
		argv++;
		argc--;
	} else if (argc > 3 && strcmp(argv[1], "--capture") == 0) {
		capture_kind = argv[2];
		capture_seconds = atoi(argv[3]);
		argv += 3;
		argc -= 3;
	}
	if (argc < 2) {
		fprintf(stderr, "usage: wkmedia-probe [--load-only | --capture screen|window seconds] plugin.so...\n");
		return 2;
	}
	for (i = 1; i < argc; i++) {
		void *handle = dlopen(argv[i], RTLD_NOW | RTLD_LOCAL);
		wkmedia_plugin_entry_func entry;
		const wkmedia_plugin *table;
		wkmedia_host host;
		const wkmedia_device *devices = NULL;
		uint32_t count = 0, j, k;
		void *instance;

		printf("%s\n", argv[i]);
		if (handle == NULL) {
			printf("  can't load: %s\n", dlerror());
			status = 1;
			continue;
		}
		entry = (wkmedia_plugin_entry_func)dlsym(handle, WKMEDIA_PLUGIN_ENTRY_NAME);
		table = entry ? entry(WKMEDIA_ABI_VERSION) : NULL;
		if (table == NULL) {
			printf("  no usable %s\n", WKMEDIA_PLUGIN_ENTRY_NAME);
			status = 1;
			continue;
		}
		printf("  plugin %s (ABI %u.%u): %s\n", table->name, WKMEDIA_ABI_MAJOR_OF(table->abi_version),
		    WKMEDIA_ABI_MINOR_OF(table->abi_version), table->description);
		if (WKMEDIA_ABI_MAJOR_OF(table->abi_version) != WKMEDIA_ABI_MAJOR) {
			printf("  for another major version of the interface (this probe has %u.%u)\n",
			    WKMEDIA_ABI_MAJOR, WKMEDIA_ABI_MINOR);
			status = 1;
			continue;
		}
		if (load_only)
			continue;
		memset(&host, 0, sizeof(host));
		host.struct_size = sizeof(host);
		host.abi_version = WKMEDIA_ABI_VERSION;
		host.app_name = "wkmedia-probe";
		host.devices_changed = devices_changed;
		host.log = log_message;
		if ((instance = table->create(&host)) == NULL) {
			printf("  not available here\n");
			continue;
		}
		if (table->enumerate(instance, WKMEDIA_KINDS_ALL, &devices, &count) != 0)
			count = 0;
		for (j = 0; j < count; j++) {
			const wkmedia_device *d = &devices[j];

			printf("  %-10s %-28s \"%s\"%s%s\n", d->kind < 6 ? kind_names[d->kind] : "?", d->id,
			    d->name ? d->name : "", (d->flags & WKMEDIA_DEVICE_DEFAULT) ? " default" : "",
			    (d->flags & WKMEDIA_DEVICE_SYSTEM_CONSENT) ? " system-consent" : "");
			for (k = 0; k < d->video_mode_count; k++)
				printf("             video %u %ux%u %u/%u fps\n", d->video_modes[k].format,
				    d->video_modes[k].width, d->video_modes[k].height,
				    d->video_modes[k].fps_num, d->video_modes[k].fps_den);
			for (k = 0; k < d->audio_mode_count; k++)
				printf("             audio %u %u Hz %u ch\n", d->audio_modes[k].format,
				    d->audio_modes[k].rate, d->audio_modes[k].channels);
		}
		if (capture_kind != NULL) {
			for (j = 0; j < count; j++) {
				const wkmedia_device *d = &devices[j];

				if ((d->kind == WKMEDIA_KIND_SCREEN && strcmp(capture_kind, "screen") == 0) ||
				    (d->kind == WKMEDIA_KIND_WINDOW && strcmp(capture_kind, "window") == 0)) {
					capture(table, instance, d, capture_seconds);
					break;
				}
			}
		}
		table->destroy(instance);
	}
	return status;
}
