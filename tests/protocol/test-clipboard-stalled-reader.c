/*
 * Copyright 2026 Emanuel Helms
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * A paste of libweston's kept clipboard copy by a client that does not read.
 * A client copies more than a pipe holds and destroys its source, so that
 * the keeper's copy becomes the selection. A paste of it that is not read
 * must not stop Polo, and must still get all of the copy once it is read.
 *
 *   test-clipboard-stalled-reader POLO
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "harness.h"

#define TEXT "text/plain;charset=utf-8"

/* How much the client copies: four times what a pipe holds here. */
static size_t copy_size;

static struct wl_data_device_manager *manager;
static struct wl_data_offer *selection;

static void
global(void *data, struct wl_registry *registry, uint32_t name,
       const char *interface, uint32_t version)
{
	if (strcmp(interface, wl_data_device_manager_interface.name) == 0)
		manager = wl_registry_bind(
			registry, name, &wl_data_device_manager_interface, 3);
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
source_target(void *data, struct wl_data_source *source, const char *mime)
{
}

static void
write_bytes(int fd, size_t size)
{
	static char block[65536];

	memset(block, 'x', sizeof block);
	while (size > 0) {
		ssize_t n = write(fd, block,
				  size < sizeof block ? size : sizeof block);

		if (n == -1 && errno == EINTR)
			continue;
		CHECK(n > 0, "writing the copy: %s", strerror(errno));
		size -= n;
	}
}

static void
source_send(void *data, struct wl_data_source *source, const char *mime,
	    int32_t fd)
{
	write_bytes(fd, copy_size);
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
device_data_offer(void *data, struct wl_data_device *device,
		  struct wl_data_offer *offer)
{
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
	if (selection)
		wl_data_offer_destroy(selection);
	selection = offer;
}

static const struct wl_data_device_listener device_listener = {
	device_data_offer, device_enter, device_leave,
	device_motion,     device_drop,  device_selection,
};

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

/* Asks for the selection and returns the reading end, unread. */
static int
paste(struct harness *h)
{
	int fds[2];

	CHECK(pipe2(fds, O_CLOEXEC) == 0, "pipe");
	wl_data_offer_receive(selection, TEXT, fds[1]);
	close(fds[1]);
	wl_display_flush(h->display);
	return fds[0];
}

/* Whether Polo has begun to write to the paste, within three seconds.
 * Nothing is read. */
static bool
begun(int fd)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };

	return poll(&pfd, 1, 3000) == 1 && (pfd.revents & POLLIN);
}

/* Reads up to @size bytes; returns how many came before the end or before
 * three seconds without data. */
static size_t
read_bytes(int fd, size_t size)
{
	static char block[65536];
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	size_t total = 0;

	while (total < size && poll(&pfd, 1, 3000) == 1) {
		ssize_t n = read(fd, block,
				 size - total < sizeof block ? size - total
							     : sizeof block);

		if (n <= 0)
			break;
		total += n;
	}
	return total;
}

int
main(int argc, char **argv)
{
	struct harness *h = harness_start(argc, argv);
	struct wl_registry *registry = wl_display_get_registry(h->display);
	struct harness_window *w;
	struct wl_data_device *device;
	struct wl_data_source *source;
	size_t n;
	int fd, fds[2], capacity;

	wl_registry_add_listener(registry, &registry_listener, NULL);
	harness_roundtrip(h);
	CHECK(manager, "no wl_data_device_manager");
	w = harness_window_create(h, 200, 150, "clipboard");
	harness_wait_frame(h, w->surface);
	device = wl_data_device_manager_get_data_device(manager, h->seat);
	wl_data_device_add_listener(device, &device_listener, NULL);
	harness_roundtrip(h);

	CHECK(pipe2(fds, O_CLOEXEC) == 0, "pipe");
	capacity = fcntl(fds[0], F_GETPIPE_SZ);
	CHECK(capacity > 0, "the size of a pipe is not known");
	copy_size = 4 * (size_t)capacity;
	close(fds[0]);
	close(fds[1]);

	source = wl_data_device_manager_create_data_source(manager);
	wl_data_source_add_listener(source, &source_listener, NULL);
	wl_data_source_offer(source, TEXT);
	wl_data_device_set_selection(device, source, 100);
	harness_roundtrip(h);
	harness_roundtrip(h);
	wl_data_source_destroy(source);
	harness_roundtrip(h);
	harness_roundtrip(h);
	CHECK(selection, "the keeper's copy is not offered");

	/* Polo has filled the pipe, or is still writing, when the first
	 * bytes are there. */
	fd = paste(h);
	CHECK(begun(fd), "the paste got no data");
	CHECK(answers(h), "polo stopped answering while a paste did not read");
	n = read_bytes(fd, copy_size + 1);
	CHECK(n == copy_size, "the paste got %zu of %zu bytes", n, copy_size);
	close(fd);

	if (selection)
		wl_data_offer_destroy(selection);
	wl_data_device_release(device);
	wl_data_device_manager_destroy(manager);
	wl_registry_destroy(registry);
	harness_window_destroy(w);
	CHECK(harness_stop(h) == 0, "polo did not stop cleanly");
	return 0;
}
