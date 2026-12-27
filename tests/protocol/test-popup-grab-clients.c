/*
 * Copyright 2026 Emanuel Helms
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * A popup grab while another client holds one. A popup without a parent, as
 * a layer surface's menu is created, is not checked against the topmost
 * popup, so its grab can come while another client's menu is open. With a
 * serial that is not the one of the seat's latest key press it is dismissed
 * and the open menu stays; with that serial the open menu closes and the new
 * one gets the keyboard. Polo keeps running either way.
 */

#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "harness.h"

struct menu {
	struct wl_surface *surface;
	struct xdg_surface *xdg_surface;
	struct xdg_popup *xdg_popup;
	struct wl_buffer *buffer;
	struct wl_shm *shm;
	bool configured;
	bool done;
};

/* The second client. */
static struct wl_display *other;
static struct wl_compositor *other_compositor;
static struct wl_shm *other_shm;
static struct xdg_wm_base *other_wm_base;
static struct wl_seat *other_seat;

static void
global(void *data, struct wl_registry *registry, uint32_t name,
       const char *interface, uint32_t version)
{
	if (strcmp(interface, wl_compositor_interface.name) == 0)
		other_compositor = wl_registry_bind(
			registry, name, &wl_compositor_interface, 4);
	else if (strcmp(interface, wl_shm_interface.name) == 0)
		other_shm =
			wl_registry_bind(registry, name, &wl_shm_interface, 1);
	else if (strcmp(interface, xdg_wm_base_interface.name) == 0)
		other_wm_base = wl_registry_bind(registry, name,
						 &xdg_wm_base_interface, 1);
	else if (strcmp(interface, wl_seat_interface.name) == 0 && !other_seat)
		other_seat =
			wl_registry_bind(registry, name, &wl_seat_interface, 1);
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
ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
	xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = { ping };

/* The second client's surface that has the keyboard. */
static struct wl_surface *other_focus;

static void
kb_keymap(void *data, struct wl_keyboard *keyboard, uint32_t format, int fd,
	  uint32_t size)
{
	close(fd);
}

static void
kb_enter(void *data, struct wl_keyboard *keyboard, uint32_t serial,
	 struct wl_surface *surface, struct wl_array *keys)
{
	other_focus = surface;
}

static void
kb_leave(void *data, struct wl_keyboard *keyboard, uint32_t serial,
	 struct wl_surface *surface)
{
	if (other_focus == surface)
		other_focus = NULL;
}

static void
kb_key(void *data, struct wl_keyboard *keyboard, uint32_t serial, uint32_t time,
       uint32_t key, uint32_t state)
{
}

static void
kb_modifiers(void *data, struct wl_keyboard *keyboard, uint32_t serial,
	     uint32_t depressed, uint32_t latched, uint32_t locked,
	     uint32_t group)
{
}

static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = kb_keymap,
	.enter = kb_enter,
	.leave = kb_leave,
	.key = kb_key,
	.modifiers = kb_modifiers,
};

static void
menu_surface_configure(void *data, struct xdg_surface *xdg_surface,
		       uint32_t serial)
{
	struct menu *m = data;

	xdg_surface_ack_configure(xdg_surface, serial);
	if (!m->buffer) {
		m->buffer = harness_buffer_create(m->shm, 100, 100);
		wl_surface_attach(m->surface, m->buffer, 0, 0);
		wl_surface_damage_buffer(m->surface, 0, 0, 100, 100);
	}
	wl_surface_commit(m->surface);
	m->configured = true;
}

static const struct xdg_surface_listener menu_surface_listener = {
	menu_surface_configure,
};

static void
menu_configure(void *data, struct xdg_popup *xdg_popup, int32_t x, int32_t y,
	       int32_t width, int32_t height)
{
}

static void
menu_done(void *data, struct xdg_popup *xdg_popup)
{
	struct menu *m = data;

	m->done = true;
}

static void
menu_repositioned(void *data, struct xdg_popup *xdg_popup, uint32_t token)
{
}

static const struct xdg_popup_listener menu_listener = {
	menu_configure,
	menu_done,
	menu_repositioned,
};

static struct menu *
menu_open(struct wl_compositor *compositor, struct wl_shm *shm,
	  struct xdg_wm_base *wm_base, struct wl_seat *seat,
	  struct xdg_surface *parent, uint32_t serial)
{
	struct menu *m = calloc(1, sizeof *m);
	struct xdg_positioner *positioner;

	m->shm = shm;
	m->surface = wl_compositor_create_surface(compositor);
	m->xdg_surface = xdg_wm_base_get_xdg_surface(wm_base, m->surface);
	positioner = xdg_wm_base_create_positioner(wm_base);
	xdg_positioner_set_size(positioner, 100, 100);
	xdg_positioner_set_anchor_rect(positioner, 10, 10, 1, 1);
	m->xdg_popup =
		xdg_surface_get_popup(m->xdg_surface, parent, positioner);
	xdg_surface_add_listener(m->xdg_surface, &menu_surface_listener, m);
	xdg_popup_add_listener(m->xdg_popup, &menu_listener, m);
	xdg_popup_grab(m->xdg_popup, seat, serial);
	wl_surface_commit(m->surface);
	xdg_positioner_destroy(positioner);
	return m;
}

static void
menu_free(struct menu *m)
{
	xdg_popup_destroy(m->xdg_popup);
	xdg_surface_destroy(m->xdg_surface);
	wl_surface_destroy(m->surface);
	if (m->buffer)
		wl_buffer_destroy(m->buffer);
	free(m);
}

/* Both clients read what Polo has sent them up to now. */
static void
sync_clients(struct harness *h)
{
	CHECK(wl_display_roundtrip(other) >= 0, "the second client lost Polo");
	harness_roundtrip(h);
}

/* One step of a wait for events: 300 of them take three seconds. */
static void
wait_step(struct harness *h)
{
	struct timespec step = { 0, 10 * 1000000L };

	nanosleep(&step, NULL);
	sync_clients(h);
}

/* The serial of a key press that is still the seat's latest. */
static uint32_t
press(struct harness *h, uint32_t key)
{
	harness_key(h, key, true);
	harness_roundtrip(h);
	return h->last_keyboard_serial;
}

int
main(int argc, char **argv)
{
	struct harness *h = harness_start(argc, argv);
	struct harness_window *w;
	struct menu *first, *late;
	struct wl_registry *registry;
	struct wl_keyboard *other_keyboard;
	uint32_t serial;

	w = harness_window_create(h, 300, 200, "menus");
	harness_wait_frame(h, w->surface);
	CHECK(h->keyboard_focus == w->surface, "the window has no keyboard");

	other = wl_display_connect(h->socket);
	CHECK(other, "the second client cannot connect");
	registry = wl_display_get_registry(other);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(other);
	CHECK(other_compositor && other_shm && other_wm_base && other_seat,
	      "the second client lacks globals");
	xdg_wm_base_add_listener(other_wm_base, &wm_base_listener, NULL);
	other_keyboard = wl_seat_get_keyboard(other_seat);
	wl_keyboard_add_listener(other_keyboard, &keyboard_listener, NULL);
	wl_display_roundtrip(other);

	/* The window's menu, opened by a key press. */
	serial = press(h, KEY_M);
	first = menu_open(h->compositor, h->shm, h->wm_base, h->seat,
			  w->xdg_surface, serial);
	harness_roundtrip(h);
	harness_key(h, KEY_M, false);
	for (int i = 0; i < 300 &&
	     !(first->configured && h->keyboard_focus == first->surface);
	     i++)
		wait_step(h);
	CHECK(first->configured && !first->done,
	      "the window's menu was dismissed");
	CHECK(h->keyboard_focus == first->surface,
	      "the window's menu did not get the keyboard");

	/* A popup without a parent and a serial from long ago. */
	late = menu_open(other_compositor, other_shm, other_wm_base, other_seat,
			 NULL, 1);
	for (int i = 0; i < 300 && !late->done; i++)
		wait_step(h);
	CHECK(late->done, "a grab with an old serial was not dismissed");
	/* What the grab made Polo send, it sent before that dismissal. */
	sync_clients(h);
	CHECK(!first->done, "a grab with an old serial closed the open menu");
	CHECK(h->keyboard_focus == first->surface,
	      "the open menu lost the keyboard");
	CHECK(other_focus == NULL,
	      "a grab with an old serial got the keyboard");
	menu_free(late);
	sync_clients(h);

	/* The same with the serial of the latest key press. */
	serial = press(h, KEY_DOWN);
	late = menu_open(other_compositor, other_shm, other_wm_base, other_seat,
			 NULL, serial);
	/* The release is an input event too: the grab comes before it. */
	CHECK(wl_display_roundtrip(other) >= 0, "the second client lost Polo");
	harness_key(h, KEY_DOWN, false);
	for (int i = 0; i < 300 &&
	     !(first->done && late->configured && other_focus == late->surface);
	     i++)
		wait_step(h);
	CHECK(first->done, "the open menu stayed under another client's grab");
	CHECK(late->configured, "the second client's menu was not configured");
	CHECK(other_focus == late->surface && h->keyboard_focus == NULL,
	      "the second client's menu did not get the keyboard");
	/* A later key press leaves it open. */
	harness_key(h, KEY_DOWN, true);
	harness_key(h, KEY_DOWN, false);
	sync_clients(h);
	CHECK(!late->done, "a grab with the latest serial was dismissed");
	CHECK(other_focus == late->surface,
	      "the second client's menu lost the keyboard");
	menu_free(late);
	menu_free(first);
	for (int i = 0; i < 300 && !(h->keyboard_focus == w->surface); i++)
		wait_step(h);
	CHECK(h->keyboard_focus == w->surface,
	      "the window did not get the keyboard back");

	wl_keyboard_destroy(other_keyboard);
	wl_seat_destroy(other_seat);
	xdg_wm_base_destroy(other_wm_base);
	wl_shm_destroy(other_shm);
	wl_compositor_destroy(other_compositor);
	wl_registry_destroy(registry);
	wl_display_disconnect(other);
	harness_window_destroy(w);
	CHECK(harness_stop(h) == 0, "polo did not stop cleanly");
	return 0;
}
