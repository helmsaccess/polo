/*
 * Copyright 2026 Emanuel Helms
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * What libweston's clipboard keeper keeps when the program that copied
 * exits. A second client copies, answers the keeper's request for the data
 * and disconnects; the test client, which has the keyboard focus, then
 * pastes.
 *
 *   rich-first      a GTK text view offers its own format first and text
 *                   second: the text can be pasted
 *   text-first      a text entry offers text first: it can be pasted
 *   text-order      text/plain before text/plain;charset=utf-8: the
 *                   UTF-8 type is kept
 *   image           a source without a text type: its first type is kept
 *   huge            a source larger than the keeper's limit: nothing is
 *                   kept, and Polo keeps running
 *   huge-after-exit the same, but the source is withdrawn first, so that
 *                   the copy being read is already the selection
 *   huge-while-pasting the same, with a paste of the copy that does not
 *                   read: the copy is no longer offered all the same
 *   stalled-reader  a paste that does not read, then closes early: Polo
 *                   keeps answering, and survives the closed pipe
 *   stalled-source  a source that never sends its data: Polo keeps
 *                   answering
 *
 *   test-clipboard-keep POLO MODE
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "harness.h"

#define TEXT "text/plain;charset=utf-8"
#define RICH "GTK_TEXT_BUFFER_CONTENTS"
#define IMAGE "image/png"
/* Above the keeper's limit of 64 MiB. */
#define HUGE_SIZE (65u * 1024 * 1024)
/* Well above a pipe's buffer, below the keeper's limit. */
#define LARGE_SIZE (1024u * 1024)

struct copier {
	struct wl_display *display;
	struct wl_registry *registry;
	struct wl_data_device_manager *manager;
	struct wl_seat *seat;
	struct wl_data_device *device;
	struct wl_data_source *source;
	const char *mode;
	int held_fd; /* stalled-source: the request it never answers */
};

static struct wl_data_device_manager *manager;
static struct wl_data_offer *pending, *selection;
static char offered[512], selection_types[512];

static void
global(void *data, struct wl_registry *registry, uint32_t name,
       const char *interface, uint32_t version)
{
	struct copier *c = data;

	if (strcmp(interface, wl_data_device_manager_interface.name) == 0) {
		struct wl_data_device_manager *m = wl_registry_bind(
			registry, name, &wl_data_device_manager_interface, 3);
		if (c)
			c->manager = m;
		else
			manager = m;
	} else if (c && strcmp(interface, wl_seat_interface.name) == 0) {
		c->seat =
			wl_registry_bind(registry, name, &wl_seat_interface, 1);
	}
}

static void
global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
}

static const struct wl_registry_listener registry_listener = {
	global,
	global_remove,
};

static void
write_all(int fd, const char *bytes, size_t size)
{
	while (size > 0) {
		ssize_t n = write(fd, bytes, size);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return; /* the keeper stopped reading */
		bytes += n;
		size -= n;
	}
}

static void
write_repeated(int fd, size_t size)
{
	static char block[65536];

	memset(block, 'x', sizeof block);
	while (size > 0) {
		size_t chunk = size < sizeof block ? size : sizeof block;
		ssize_t n = write(fd, block, chunk);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return;
		size -= n;
	}
}

static void
source_target(void *data, struct wl_data_source *source, const char *mime)
{
}

static void
source_send(void *data, struct wl_data_source *source, const char *mime,
	    int32_t fd)
{
	struct copier *c = data;

	if (strcmp(c->mode, "stalled-source") == 0 ||
	    strcmp(c->mode, "huge-after-exit") == 0 ||
	    strcmp(c->mode, "huge-while-pasting") == 0) {
		c->held_fd = fd;
		return;
	}
	if (strcmp(c->mode, "huge") == 0)
		write_repeated(fd, HUGE_SIZE);
	else if (strcmp(c->mode, "stalled-reader") == 0)
		write_repeated(fd, LARGE_SIZE);
	else if (strcmp(mime, TEXT) == 0)
		write_all(fd, "copied text", strlen("copied text"));
	else if (strcmp(mime, RICH) == 0)
		write_all(fd, "\x01\x02rich", 6);
	else if (strcmp(mime, IMAGE) == 0)
		write_all(fd, "\x89PNG", 4);
	close(fd);
}

static void
source_cancelled(void *data, struct wl_data_source *source)
{
}

static const struct wl_data_source_listener source_listener = {
	.target = source_target,
	.send = source_send,
	.cancelled = source_cancelled,
};

static void
offer_offer(void *data, struct wl_data_offer *offer, const char *mime)
{
	size_t used = strlen(offered);

	snprintf(offered + used, sizeof offered - used, "%s ", mime);
}

static const struct wl_data_offer_listener offer_listener = {
	.offer = offer_offer,
};

static void
device_data_offer(void *data, struct wl_data_device *device,
		  struct wl_data_offer *offer)
{
	if (pending)
		wl_data_offer_destroy(pending);
	pending = offer;
	offered[0] = '\0';
	wl_data_offer_add_listener(offer, &offer_listener, NULL);
}

static void
device_enter(void *data, struct wl_data_device *device, uint32_t serial,
	     struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y,
	     struct wl_data_offer *offer)
{
}

static void
device_leave(void *data, struct wl_data_device *device)
{
}

static void
device_motion(void *data, struct wl_data_device *device, uint32_t time,
	      wl_fixed_t x, wl_fixed_t y)
{
}

static void
device_drop(void *data, struct wl_data_device *device)
{
}

static void
device_selection(void *data, struct wl_data_device *device,
		 struct wl_data_offer *offer)
{
	if (selection && selection != offer)
		wl_data_offer_destroy(selection);
	selection = offer;
	selection_types[0] = '\0';
	if (offer && offer == pending) {
		snprintf(selection_types, sizeof selection_types, "%s",
			 offered);
		pending = NULL;
	}
}

static const struct wl_data_device_listener device_listener = {
	device_data_offer, device_enter, device_leave,
	device_motion,     device_drop,  device_selection,
};

/* Another program copies with @types (space-separated) and answers the
 * keeper's request; the connection stays open until copier_exit(). */
static void
copier_copy(struct harness *h, struct copier *c, const char *mode,
	    const char *const *types, uint32_t serial)
{
	memset(c, 0, sizeof *c);
	c->mode = mode;
	c->held_fd = -1;
	c->display = wl_display_connect(h->socket);
	CHECK(c->display, "the copying program cannot connect");
	c->registry = wl_display_get_registry(c->display);
	wl_registry_add_listener(c->registry, &registry_listener, c);
	wl_display_roundtrip(c->display);
	CHECK(c->manager && c->seat, "no data device manager or seat");
	c->device = wl_data_device_manager_get_data_device(c->manager, c->seat);
	c->source = wl_data_device_manager_create_data_source(c->manager);
	wl_data_source_add_listener(c->source, &source_listener, c);
	for (; *types; types++)
		wl_data_source_offer(c->source, *types);
	wl_data_device_set_selection(c->device, c->source, serial);
	/* The keeper asks for its copy as the selection is set. */
	wl_display_roundtrip(c->display);
	wl_display_roundtrip(c->display);
	harness_roundtrip(h);
}

/* The copying program exits, as a closed editor does. */
static void
copier_exit(struct harness *h, struct copier *c)
{
	wl_display_disconnect(c->display);
	if (c->held_fd >= 0)
		close(c->held_fd);
	for (int i = 0; i < 4; i++)
		harness_roundtrip(h);
}

/* Whether Polo answers a new client within three seconds. */
static bool
answers(struct harness *h)
{
	struct wl_display *display = wl_display_connect(h->socket);
	struct wl_callback *callback;
	struct pollfd pfd;
	bool answered = false;

	if (!display)
		return false;
	callback = wl_display_sync(display);
	wl_display_flush(display);
	pfd.fd = wl_display_get_fd(display);
	pfd.events = POLLIN;
	if (poll(&pfd, 1, 3000) == 1)
		answered = wl_display_dispatch(display) >= 0;
	wl_callback_destroy(callback);
	wl_display_disconnect(display);
	return answered;
}

/* Pastes @mime from the selection; returns the number of bytes, and up to
 * @size - 1 of them in @buffer. */
static size_t
paste(struct harness *h, const char *mime, char *buffer, size_t size)
{
	static char scratch[65536];
	size_t total = 0;
	int fds[2];

	buffer[0] = '\0';
	if (!selection || pipe2(fds, O_CLOEXEC) < 0)
		return 0;
	wl_data_offer_receive(selection, mime, fds[1]);
	close(fds[1]);
	harness_roundtrip(h);
	fcntl(fds[0], F_SETFL, O_NONBLOCK);
	for (int idle = 0; idle < 50;) {
		ssize_t n = read(fds[0], scratch, sizeof scratch);

		if (n == 0)
			break;
		if (n < 0) {
			struct pollfd pfd = { .fd = fds[0], .events = POLLIN };

			harness_roundtrip(h);
			if (poll(&pfd, 1, 100) == 0)
				idle++;
			continue;
		}
		if (total < size - 1) {
			size_t keep = (size_t)n < size - 1 - total
				? (size_t)n
				: size - 1 - total;

			memcpy(buffer + total, scratch, keep);
			buffer[total + keep] = '\0';
		}
		total += n;
	}
	close(fds[0]);
	return total;
}

int
main(int argc, char **argv)
{
	static const char *const rich_first[] = { RICH, TEXT, NULL };
	static const char *const text_first[] = { TEXT, RICH, NULL };
	static const char *const image[] = { IMAGE, NULL };
	static const char *const text[] = { TEXT, NULL };
	static const char *const text_order[] = { RICH, "text/plain", TEXT,
						  NULL };
	struct harness *h;
	struct wl_registry *registry;
	struct harness_window *w;
	struct wl_data_device *device;
	struct copier c;
	const char *mode;
	char got[64];
	size_t n;

	CHECK(argc >= 3, "usage: %s POLO MODE", argv[0]);
	mode = argv[2];
	h = harness_start(argc, argv);
	/* The keeper closes its end when it drops a copy. Set after Polo
	 * started, which must not inherit it. */
	signal(SIGPIPE, SIG_IGN);
	registry = wl_display_get_registry(h->display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	harness_roundtrip(h);
	CHECK(manager, "no wl_data_device_manager");
	w = harness_window_create(h, 200, 150, "paste here");
	harness_wait_frame(h, w->surface);
	device = wl_data_device_manager_get_data_device(manager, h->seat);
	wl_data_device_add_listener(device, &device_listener, NULL);
	harness_roundtrip(h);

	if (strcmp(mode, "rich-first") == 0 ||
	    strcmp(mode, "text-first") == 0) {
		copier_copy(h, &c, mode,
			    strcmp(mode, "rich-first") == 0 ? rich_first
							    : text_first,
			    100);
		copier_exit(h, &c);
		CHECK(selection, "nothing is offered after the copier exited");
		CHECK(strstr(selection_types, TEXT),
		      "the kept copy offers \"%s\", no text", selection_types);
		n = paste(h, TEXT, got, sizeof got);
		CHECK(n == strlen("copied text") &&
			      strcmp(got, "copied text") == 0,
		      "pasting text gave %zu bytes \"%s\"", n, got);
	} else if (strcmp(mode, "text-order") == 0) {
		copier_copy(h, &c, mode, text_order, 100);
		copier_exit(h, &c);
		CHECK(selection && strcmp(selection_types, TEXT " ") == 0,
		      "the kept copy offers \"%s\", not only " TEXT,
		      selection_types);
		n = paste(h, TEXT, got, sizeof got);
		CHECK(strcmp(got, "copied text") == 0,
		      "pasting text gave %zu bytes \"%s\"", n, got);
	} else if (strcmp(mode, "image") == 0) {
		copier_copy(h, &c, mode, image, 100);
		copier_exit(h, &c);
		CHECK(selection && strstr(selection_types, IMAGE),
		      "the kept copy offers \"%s\", not the image",
		      selection_types);
		n = paste(h, IMAGE, got, sizeof got);
		CHECK(n == 4 && memcmp(got, "\x89PNG", 4) == 0,
		      "pasting the image gave %zu bytes", n);
	} else if (strcmp(mode, "huge") == 0) {
		copier_copy(h, &c, mode, text, 100);
		copier_exit(h, &c);
		CHECK(answers(h), "polo stopped answering after a huge copy");
		n = paste(h, TEXT, got, sizeof got);
		CHECK(n == 0, "the keeper kept %zu bytes of a %u-byte copy", n,
		      HUGE_SIZE);
	} else if (strcmp(mode, "huge-after-exit") == 0) {
		copier_copy(h, &c, mode, text, 100);
		CHECK(c.held_fd >= 0, "the keeper did not ask for a copy");
		/* The program withdraws its source and goes on writing, as
		 * one that handed the pipe to another process would. */
		wl_data_source_destroy(c.source);
		wl_display_roundtrip(c.display);
		harness_roundtrip(h);
		harness_roundtrip(h);
		CHECK(selection && strstr(selection_types, TEXT),
		      "the copy being read is not offered: \"%s\"",
		      selection_types);
		write_repeated(c.held_fd, HUGE_SIZE);
		close(c.held_fd);
		c.held_fd = -1;
		for (int i = 0; i < 4; i++)
			harness_roundtrip(h);
		CHECK(answers(h), "polo stopped answering after a huge copy");
		CHECK(!selection, "a dropped copy is still offered");
		copier_exit(h, &c);
	} else if (strcmp(mode, "huge-while-pasting") == 0) {
		static char drain[65536];
		struct pollfd pfd;
		size_t total;
		int fds[2];

		/* Serial 100 is ahead of Polo's own at this point, as a
		 * program's unchecked serial may be. */
		copier_copy(h, &c, mode, text, 100);
		CHECK(c.held_fd >= 0, "the keeper did not ask for a copy");
		wl_data_source_destroy(c.source);
		wl_display_roundtrip(c.display);
		harness_roundtrip(h);
		harness_roundtrip(h);
		CHECK(selection, "the copy being read is not offered");
		/* More than a pipe holds, so that the paste below stays open
		 * while it does not read. */
		write_repeated(c.held_fd, LARGE_SIZE);
		CHECK(pipe2(fds, O_CLOEXEC) == 0, "pipe");
		wl_data_offer_receive(selection, TEXT, fds[1]);
		close(fds[1]);
		harness_roundtrip(h);
		write_repeated(c.held_fd, HUGE_SIZE - LARGE_SIZE);
		close(c.held_fd);
		c.held_fd = -1;
		for (int i = 0; i < 4; i++)
			harness_roundtrip(h);
		CHECK(answers(h), "polo stopped answering after a huge copy");
		CHECK(!selection,
		      "a dropped copy is still offered while it is pasted");
		/* The paste ends with what was read: the copy is dropped
		 * when it is full, so all of the limit. */
		pfd.fd = fds[0];
		pfd.events = POLLIN;
		total = 0;
		for (;;) {
			ssize_t r;

			if (poll(&pfd, 1, 3000) != 1)
				break;
			r = read(fds[0], drain, sizeof drain);
			if (r <= 0)
				break;
			total += r;
		}
		CHECK(total == 64u * 1024 * 1024,
		      "the paste in flight got %zu bytes", total);
		close(fds[0]);
		harness_roundtrip(h);
		CHECK(answers(h), "polo stopped answering after the paste");
		copier_exit(h, &c);
	} else if (strcmp(mode, "stalled-reader") == 0) {
		struct pollfd pfd;
		int fds[2];

		copier_copy(h, &c, mode, text, 100);
		copier_exit(h, &c);
		CHECK(selection, "nothing is offered after the copier exited");
		CHECK(pipe2(fds, O_CLOEXEC) == 0, "pipe");
		wl_data_offer_receive(selection, TEXT, fds[1]);
		close(fds[1]);
		harness_roundtrip(h);
		CHECK(answers(h),
		      "polo stopped answering while a paste did not read");
		/* The reader gives up after the first bytes. */
		pfd.fd = fds[0];
		pfd.events = POLLIN;
		CHECK(poll(&pfd, 1, 3000) == 1 &&
			      read(fds[0], got, sizeof got) > 0,
		      "the stalled paste got no data");
		close(fds[0]);
		harness_roundtrip(h);
		CHECK(answers(h), "polo did not survive a paste closed early");
	} else if (strcmp(mode, "stalled-source") == 0) {
		copier_copy(h, &c, mode, text, 100);
		CHECK(c.held_fd >= 0, "the keeper did not ask for a copy");
		CHECK(answers(h),
		      "polo stopped answering while a source sent nothing");
		copier_exit(h, &c);
		CHECK(answers(h),
		      "polo stopped answering after the copier "
		      "exited without sending");
	} else {
		CHECK(false, "unknown mode %s", mode);
	}

	if (selection)
		wl_data_offer_destroy(selection);
	wl_data_device_release(device);
	wl_data_device_manager_destroy(manager);
	wl_registry_destroy(registry);
	harness_window_destroy(w);
	CHECK(harness_stop(h) == 0, "polo did not stop cleanly");
	return 0;
}
