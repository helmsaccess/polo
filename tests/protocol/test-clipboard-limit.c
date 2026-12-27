/*
 * Copyright 2026 Emanuel Helms
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * libweston's clipboard keeper does not keep a selection above its limit of
 * 64 MiB. A client copies exactly 64 MiB and destroys its source: the kept
 * copy is offered and can be pasted completely. It copies one byte more and
 * destroys its source: nothing is offered afterwards. The same when the
 * client destroys its source first and then writes, so that the copy still
 * being read is already the selection: the selection is cleared.
 *
 *   test-clipboard-limit POLO
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "harness.h"

#define TEXT "text/plain;charset=utf-8"
/* The keeper's limit. */
#define LIMIT ((size_t)64 * 1024 * 1024)

/* How much the source writes. */
static size_t copy_size;
/* Whether the source writes when asked, or keeps the pipe for later. */
static bool write_later;
static int later_fd = -1;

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

/* Writes @size bytes, or fewer when the other end is closed. */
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
		if (n == -1 && errno == EPIPE)
			return;
		CHECK(n > 0, "writing the copy: %s", strerror(errno));
		size -= n;
	}
}

static void
source_send(void *data, struct wl_data_source *source, const char *mime,
	    int32_t fd)
{
	if (write_later) {
		later_fd = fd;
		return;
	}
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

static struct wl_data_source *
copy(struct harness *h, struct wl_data_device *device, uint32_t serial)
{
	struct wl_data_source *source =
		wl_data_device_manager_create_data_source(manager);

	wl_data_source_add_listener(source, &source_listener, NULL);
	wl_data_source_offer(source, TEXT);
	wl_data_device_set_selection(device, source, serial);
	harness_roundtrip(h);
	harness_roundtrip(h);
	return source;
}

/* Pastes the selection and returns how many bytes came before the end or
 * before three seconds without data. */
static size_t
paste(struct harness *h)
{
	static char block[65536];
	struct pollfd pfd = { .events = POLLIN };
	size_t total = 0;
	int fds[2];

	CHECK(pipe2(fds, O_CLOEXEC) == 0, "pipe");
	wl_data_offer_receive(selection, TEXT, fds[1]);
	close(fds[1]);
	wl_display_flush(h->display);
	pfd.fd = fds[0];
	while (poll(&pfd, 1, 3000) == 1) {
		ssize_t n = read(fds[0], block, sizeof block);

		if (n <= 0)
			break;
		total += n;
	}
	close(fds[0]);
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

	wl_registry_add_listener(registry, &registry_listener, NULL);
	harness_roundtrip(h);
	CHECK(manager, "no wl_data_device_manager");
	w = harness_window_create(h, 200, 150, "clipboard");
	harness_wait_frame(h, w->surface);
	device = wl_data_device_manager_get_data_device(manager, h->seat);
	wl_data_device_add_listener(device, &device_listener, NULL);
	harness_roundtrip(h);
	/* The keeper closes its end when it drops a copy. Set after Polo
	 * started, which must not inherit it. */
	signal(SIGPIPE, SIG_IGN);

	/* At the limit: kept. */
	copy_size = LIMIT;
	source = copy(h, device, 100);
	wl_data_source_destroy(source);
	harness_roundtrip(h);
	harness_roundtrip(h);
	CHECK(selection, "a copy of %zu bytes was not kept", copy_size);
	n = paste(h);
	CHECK(n == copy_size, "the paste got %zu of %zu bytes", n, copy_size);

	/* One byte more: not kept. */
	copy_size = LIMIT + 1;
	source = copy(h, device, 200);
	wl_data_source_destroy(source);
	harness_roundtrip(h);
	harness_roundtrip(h);
	CHECK(!selection, "a copy of %zu bytes was kept", copy_size);

	write_later = true;
	source = copy(h, device, 300);
	CHECK(later_fd >= 0, "the keeper did not ask for a copy");
	wl_data_source_destroy(source);
	harness_roundtrip(h);
	harness_roundtrip(h);
	CHECK(selection, "the copy being read is not offered");
	write_bytes(later_fd, copy_size);
	close(later_fd);
	harness_roundtrip(h);
	harness_roundtrip(h);
	CHECK(!selection, "a copy of %zu bytes is still offered", copy_size);

	if (selection)
		wl_data_offer_destroy(selection);
	wl_data_device_release(device);
	wl_data_device_manager_destroy(manager);
	wl_registry_destroy(registry);
	harness_window_destroy(w);
	CHECK(harness_stop(h) == 0, "polo did not stop cleanly");
	return 0;
}
