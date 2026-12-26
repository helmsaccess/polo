/*
 * Copyright 2026 Emanuel Helms
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * x-embed LOG: an embedder takes a window whose resize request is still on its
 * way to the window manager, as a GtkSocket takes a GtkPlug that was shown
 * before it was embedded. The window is created on the root window, asks for
 * 300x200 and is reparented into the embedder's window in the same batch of
 * requests, so the window manager answers the resize request after the
 * reparenting. The embedder redirects the requests on its children and leaves
 * the window at 1x1.
 *
 * LOG gets "request" when the window manager's ConfigureWindow reaches the
 * embedder, "synthetic WxH" for every synthetic ConfigureNotify sent to the
 * window, and at the end "size WxH" with the size the X server has.
 */

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <xcb/xcb.h>

static int
now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

int
main(int argc, char **argv)
{
	xcb_connection_t *conn = xcb_connect(NULL, NULL);
	xcb_generic_event_t *event;
	xcb_get_geometry_reply_t *geometry;
	uint32_t redirect[] = { XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT };
	uint32_t notify[] = { XCB_EVENT_MASK_STRUCTURE_NOTIFY };
	uint32_t size[] = { 300, 200 };
	int deadline, after_request = 0;
	FILE *log;

	if (argc < 2 || xcb_connection_has_error(conn))
		return 2;
	log = fopen(argv[1], "w");
	if (!log)
		return 2;
	xcb_screen_t *screen =
		xcb_setup_roots_iterator(xcb_get_setup(conn)).data;
	xcb_window_t embedder = xcb_generate_id(conn);
	xcb_window_t window = xcb_generate_id(conn);

	xcb_create_window(conn, XCB_COPY_FROM_PARENT, embedder, screen->root, 0,
			  0, 400, 300, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
			  screen->root_visual, XCB_CW_EVENT_MASK, redirect);
	xcb_create_window(conn, XCB_COPY_FROM_PARENT, window, screen->root, 0,
			  0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
			  screen->root_visual, XCB_CW_EVENT_MASK, notify);
	/* A round trip, so that the window manager knows both windows. */
	free(xcb_get_input_focus_reply(conn, xcb_get_input_focus(conn), NULL));

	xcb_configure_window(conn, window,
			     XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
			     size);
	xcb_reparent_window(conn, window, embedder, 0, 0);
	xcb_flush(conn);

	/* Up to 5 s for the window manager's answer, then half a second for
	 * what it sends after it. */
	deadline = now_ms() + 5000;
	while (now_ms() < deadline) {
		struct pollfd fd = { xcb_get_file_descriptor(conn), POLLIN, 0 };

		while ((event = xcb_poll_for_event(conn))) {
			uint8_t type = event->response_type & 0x7f;

			if (type == XCB_CONFIGURE_REQUEST && !after_request) {
				after_request = 1;
				deadline = now_ms() + 500;
				fprintf(log, "request\n");
			} else if (type == XCB_CONFIGURE_NOTIFY &&
				   (event->response_type & 0x80)) {
				xcb_configure_notify_event_t *configure =
					(xcb_configure_notify_event_t *)event;

				if (configure->window == window)
					fprintf(log, "synthetic %dx%d\n",
						configure->width,
						configure->height);
			}
			fflush(log);
			free(event);
		}
		if (xcb_connection_has_error(conn))
			return 2;
		poll(&fd, 1, 20);
	}
	geometry = xcb_get_geometry_reply(conn, xcb_get_geometry(conn, window),
					  NULL);
	if (geometry)
		fprintf(log, "size %dx%d\n", geometry->width, geometry->height);
	free(geometry);
	fclose(log);
	xcb_disconnect(conn);
	return 0;
}
