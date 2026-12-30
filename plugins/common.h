/*
 * Copyright (C) 2026 Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Small helpers the plugins share: the time, the host's log, a wake-up pipe
 * for a stream's thread.
 */

#ifndef WKMEDIA_PLUGINS_COMMON_H
#define WKMEDIA_PLUGINS_COMMON_H

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#include <wkmedia/wkmedia-plugin.h>

static inline int64_t
wkp_monotonic_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static inline void
wkp_log(const wkmedia_host *host, int level, const char *fmt, ...)
{
	char message[512];
	va_list ap;

	if (host == NULL || host->log == NULL)
		return;
	va_start(ap, fmt);
	vsnprintf(message, sizeof(message), fmt, ap);
	va_end(ap);
	host->log(host->context, level, message);
}

/* A pipe a thread polls beside its service: writing to it wakes the thread
   to stop. */
static inline int
wkp_wake_open(int fds[2])
{
	if (pipe(fds) == -1)
		return -errno;
	(void)fcntl(fds[0], F_SETFD, FD_CLOEXEC);
	(void)fcntl(fds[1], F_SETFD, FD_CLOEXEC);
	return 0;
}

static inline void
wkp_wake_close(int fds[2])
{
	if (fds[0] != -1)
		close(fds[0]);
	if (fds[1] != -1)
		close(fds[1]);
	fds[0] = fds[1] = -1;
}

#define WKP_COUNTOF(a) (sizeof(a) / sizeof((a)[0]))

#endif
