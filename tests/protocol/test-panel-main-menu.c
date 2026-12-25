/*
 * Copyright 2026 Emanuel Helms
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Marco's panel-main-menu binding (Alt+F1), on a private session bus with
 * this program as mate-panel: it shows a panel and owns org.mate.Panel. The
 * binding calls org.mate.Panel.Shell.ShowMainMenu and keeps its key from
 * the window. The panel's menu is a popup with a grab that can name no
 * input event: such a grab is dismissed, except the one that follows the
 * binding, which gets the keyboard and gives it back to the window when
 * the menu closes. The exception is for one grab, for the process that was
 * asked, and lasts until shortly after its answer.
 *
 *   test-panel-main-menu POLO
 */

#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <linux/input-event-codes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "harness.h"
#include "locker.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#define LAYER_TOP 2
#define LAYER_OVERLAY 3
#define ANCHOR_TOP 1
#define ANCHOR_LEFT 4
#define KBD_EXCLUSIVE 1
#define KBD_ON_DEMAND 2

static char dir[] = "/tmp/polo-panel-main-menu-XXXXXX";
static char log_path[64];
static bool dir_made;
static pid_t bus_pid;
static pid_t panel_pid;

static void
cleanup(void)
{
	char command[128];

	if (panel_pid > 0)
		kill(panel_pid, SIGKILL);
	if (bus_pid > 0)
		kill(bus_pid, SIGTERM);
	if (dir_made) {
		snprintf(command, sizeof command, "rm -rf '%s'", dir);
		if (system(command) != 0)
			fprintf(stderr, "cannot remove %s\n", dir);
	}
}

static void
pause_ms(struct harness *h, int ms)
{
	struct timespec step = { 0, 10 * 1000000L };

	for (int i = 0; i < ms / 10; i++) {
		harness_roundtrip(h);
		nanosleep(&step, NULL);
	}
}

static void
start_bus(void)
{
	int fds[2];
	char address[512] = "", descriptor[48];
	ssize_t n = 0;

	CHECK(pipe(fds) == 0, "pipe");
	bus_pid = fork();
	if (bus_pid == 0) {
		int null = open("/dev/null", O_WRONLY);

		dup2(null, STDOUT_FILENO);
		dup2(null, STDERR_FILENO);
		close(fds[0]);
		snprintf(descriptor, sizeof descriptor, "--print-address=%d",
			 fds[1]);
		execlp("dbus-daemon", "dbus-daemon", "--session", "--nofork",
		       "--nopidfile", descriptor, (char *)NULL);
		_exit(127);
	}
	close(fds[1]);
	for (int i = 0; i < 100 && !strchr(address, '\n'); i++) {
		ssize_t got = read(fds[0], address + n, sizeof address - 1 - n);

		if (got > 0)
			n += got;
		address[n] = '\0';
	}
	close(fds[0]);
	CHECK(strchr(address, '\n'), "dbus-daemon gave no address");
	*strchr(address, '\n') = '\0';
	setenv("DBUS_SESSION_BUS_ADDRESS", address, 1);
}

static int
count_logged(const char *line)
{
	FILE *file = fopen(log_path, "r");
	char buf[64];
	int count = 0;

	while (file && fgets(buf, sizeof buf, file)) {
		buf[strcspn(buf, "\n")] = '\0';
		count += strcmp(buf, line) == 0;
	}
	if (file)
		fclose(file);
	return count;
}

static void
wait_logged(struct harness *h, const char *line, int count)
{
	for (int i = 0; i < 300 && count_logged(line) < count; i++)
		pause_ms(h, 20);
	CHECK(count_logged(line) == count, "the panel logged \"%s\" %d times",
	      line, count_logged(line));
}

/* ---- mate-panel's side of org.mate.Panel.Shell.ShowMainMenu -------------- */

/* The next call answers this much later, and with an error if fail_next. */
static int slow_ms;
static int fail_next;

static void
log_line(const char *line)
{
	FILE *file = fopen(log_path, "a");

	if (file) {
		fprintf(file, "%s\n", line);
		fclose(file);
	}
}

static void
panel_method_call(GDBusConnection *connection, const char *sender,
		  const char *path, const char *interface, const char *method,
		  GVariant *parameters, GDBusMethodInvocation *invocation,
		  gpointer data)
{
	int delay = g_atomic_int_and(&slow_ms, 0);

	if (delay > 0)
		g_usleep(delay * 1000);
	if (g_atomic_int_compare_and_exchange(&fail_next, 1, 0)) {
		log_line("failed");
		g_dbus_method_invocation_return_dbus_error(
			invocation, "org.mate.Panel.Error.Failed", "no menu");
		return;
	}
	log_line("menu");
	g_dbus_method_invocation_return_value(invocation, NULL);
}

static const GDBusInterfaceVTable panel_vtable = { panel_method_call };

static void
panel_bus_acquired(GDBusConnection *connection, const char *name, gpointer data)
{
	GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(
		"<node><interface name='org.mate.Panel.Shell'>"
		"<method name='ShowMainMenu'/></interface></node>",
		NULL);

	/* The bus ends before this program does. */
	g_dbus_connection_set_exit_on_close(connection, FALSE);
	g_dbus_connection_register_object(connection, "/org/mate/panel/Shell",
					  info->interfaces[0], &panel_vtable,
					  NULL, NULL, NULL);
}

static void
panel_name_acquired(GDBusConnection *connection, const char *name,
		    gpointer data)
{
	log_line("ready");
}

/* Takes org.mate.Panel, writes "ready" to the log and then "menu" or
 * "failed" for each ShowMainMenu call. */
static gpointer
serve_panel(gpointer data)
{
	GMainContext *context = g_main_context_new();

	g_main_context_push_thread_default(context);
	g_bus_own_name(G_BUS_TYPE_SESSION, "org.mate.Panel",
		       G_BUS_NAME_OWNER_FLAGS_NONE, panel_bus_acquired,
		       panel_name_acquired, NULL, NULL, NULL);
	g_main_loop_run(g_main_loop_new(context, FALSE));
	return NULL;
}

/* Another process that owns org.mate.Panel and shows no panel. */
static void
start_foreign_panel(void)
{
	close(open(log_path, O_CREAT | O_WRONLY, 0600));
	panel_pid = fork();
	if (panel_pid == 0) {
		serve_panel(NULL);
		_exit(0);
	}
}

static void
stop_foreign_panel(void)
{
	kill(panel_pid, SIGKILL);
	waitpid(panel_pid, NULL, 0);
	panel_pid = 0;
}

/* ---- The panel and its menu ---------------------------------------------- */

struct panel {
	struct wl_surface *surface;
	struct zwlr_layer_surface_v1 *layer_surface;
	struct wl_buffer *buffer;
	struct harness *h;
};

static void
panel_configure(void *data, struct zwlr_layer_surface_v1 *layer_surface,
		uint32_t serial, uint32_t width, uint32_t height)
{
	struct panel *p = data;

	zwlr_layer_surface_v1_ack_configure(layer_surface, serial);
	if (!p->buffer) {
		p->buffer = harness_buffer_create(p->h->shm, 200, 30);
		wl_surface_attach(p->surface, p->buffer, 0, 0);
		wl_surface_damage_buffer(p->surface, 0, 0, 200, 30);
	}
	wl_surface_commit(p->surface);
}

static void
panel_closed(void *data, struct zwlr_layer_surface_v1 *layer_surface)
{
}

static const struct zwlr_layer_surface_v1_listener panel_listener = {
	panel_configure,
	panel_closed,
};

static void
panel_map(struct harness *h, struct panel *p)
{
	memset(p, 0, sizeof *p);
	p->h = h;
	p->surface = wl_compositor_create_surface(h->compositor);
	p->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
		h->layer_shell, p->surface, NULL, LAYER_TOP, "panel");
	zwlr_layer_surface_v1_add_listener(p->layer_surface, &panel_listener,
					   p);
	zwlr_layer_surface_v1_set_anchor(p->layer_surface,
					 ANCHOR_TOP | ANCHOR_LEFT);
	zwlr_layer_surface_v1_set_keyboard_interactivity(p->layer_surface,
							 KBD_ON_DEMAND);
	zwlr_layer_surface_v1_set_size(p->layer_surface, 200, 30);
	wl_surface_commit(p->surface);
	for (int i = 0; i < 20 && !harness_layer_info(h, p->surface)->mapped;
	     i++)
		harness_roundtrip(h);
	CHECK(harness_layer_info(h, p->surface)->mapped,
	      "the panel did not map");
}

static void
panel_unmap(struct panel *p)
{
	zwlr_layer_surface_v1_destroy(p->layer_surface);
	wl_surface_destroy(p->surface);
	if (p->buffer)
		wl_buffer_destroy(p->buffer);
	harness_roundtrip(p->h);
	memset(p, 0, sizeof *p);
}

struct menu {
	struct harness *h;
	struct wl_shm *shm; /* NULL: the harness's */
	struct wl_surface *surface;
	struct xdg_surface *xdg_surface;
	struct xdg_popup *xdg_popup;
	struct wl_buffer *buffer;
	bool configured;
	bool done;
};

static void
menu_surface_configure(void *data, struct xdg_surface *xdg_surface,
		       uint32_t serial)
{
	struct menu *m = data;

	xdg_surface_ack_configure(xdg_surface, serial);
	if (!m->buffer) {
		m->buffer = harness_buffer_create(m->shm ? m->shm : m->h->shm,
						  100, 100);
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

/* A menu as GTK opens it: a grab with the serial of the last input event
 * the client saw, however old. */
static struct menu *
menu_open(struct harness *h, struct panel *panel, uint32_t serial)
{
	struct menu *m = calloc(1, sizeof *m);
	struct xdg_positioner *positioner;

	m->h = h;
	m->surface = wl_compositor_create_surface(h->compositor);
	m->xdg_surface = xdg_wm_base_get_xdg_surface(h->wm_base, m->surface);
	positioner = xdg_wm_base_create_positioner(h->wm_base);
	xdg_positioner_set_size(positioner, 100, 100);
	xdg_positioner_set_anchor_rect(positioner, 0, 0, 1, 30);
	xdg_positioner_set_anchor(positioner,
				  XDG_POSITIONER_ANCHOR_BOTTOM_LEFT);
	xdg_positioner_set_gravity(positioner,
				   XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
	m->xdg_popup = xdg_surface_get_popup(m->xdg_surface, NULL, positioner);
	xdg_surface_add_listener(m->xdg_surface, &menu_surface_listener, m);
	xdg_popup_add_listener(m->xdg_popup, &menu_listener, m);
	zwlr_layer_surface_v1_get_popup(panel->layer_surface, m->xdg_popup);
	xdg_popup_grab(m->xdg_popup, h->seat, serial);
	wl_surface_commit(m->surface);
	xdg_positioner_destroy(positioner);
	for (int i = 0; i < 20 && !m->configured && !m->done; i++)
		harness_roundtrip(h);
	pause_ms(h, 100);
	return m;
}

static void
menu_close(struct menu *m)
{
	xdg_popup_destroy(m->xdg_popup);
	xdg_surface_destroy(m->xdg_surface);
	wl_surface_destroy(m->surface);
	if (m->buffer)
		wl_buffer_destroy(m->buffer);
	harness_roundtrip(m->h);
	free(m);
}

/* ---- Another client with a menu of its own ------------------------------ */

static struct wl_display *other;
static struct wl_compositor *other_compositor;
static struct wl_shm *other_shm;
static struct xdg_wm_base *other_wm_base;
static struct wl_seat *other_seat;

static void
other_global(void *data, struct wl_registry *registry, uint32_t name,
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
other_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
}

static const struct wl_registry_listener other_registry_listener = {
	other_global,
	other_global_remove,
};

static void
other_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
	xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener other_wm_base_listener = {
	other_ping,
};

static void
other_connect(struct harness *h)
{
	other = wl_display_connect(h->socket);
	CHECK(other, "the other client cannot connect");
	wl_registry_add_listener(wl_display_get_registry(other),
				 &other_registry_listener, NULL);
	wl_display_roundtrip(other);
	CHECK(other_compositor && other_shm && other_wm_base && other_seat,
	      "the other client lacks globals");
	xdg_wm_base_add_listener(other_wm_base, &other_wm_base_listener, NULL);
}

/* A menu without a parent, which is not checked against the topmost popup,
 * with a grab named by the seat's latest key press. */
static struct menu *
other_menu_open(struct harness *h, uint32_t serial)
{
	struct menu *m = calloc(1, sizeof *m);
	struct xdg_positioner *positioner =
		xdg_wm_base_create_positioner(other_wm_base);

	m->h = h;
	m->shm = other_shm;
	m->surface = wl_compositor_create_surface(other_compositor);
	m->xdg_surface = xdg_wm_base_get_xdg_surface(other_wm_base, m->surface);
	xdg_positioner_set_size(positioner, 100, 100);
	xdg_positioner_set_anchor_rect(positioner, 400, 400, 1, 1);
	m->xdg_popup = xdg_surface_get_popup(m->xdg_surface, NULL, positioner);
	xdg_surface_add_listener(m->xdg_surface, &menu_surface_listener, m);
	xdg_popup_add_listener(m->xdg_popup, &menu_listener, m);
	xdg_popup_grab(m->xdg_popup, other_seat, serial);
	wl_surface_commit(m->surface);
	xdg_positioner_destroy(positioner);
	for (int i = 0; i < 20 && !m->configured && !m->done; i++)
		CHECK(wl_display_roundtrip(other) >= 0,
		      "the other client lost Polo");
	return m;
}

static void
tap(struct harness *h, uint32_t key)
{
	harness_key(h, key, true);
	harness_key(h, key, false);
	harness_roundtrip(h);
}

static void
alt_f1(struct harness *h)
{
	harness_key(h, KEY_LEFTALT, true);
	h->last_key = 0;
	tap(h, KEY_F1);
	CHECK(h->last_key != KEY_F1, "Alt+F1 reached the window");
	harness_key(h, KEY_LEFTALT, false);
	harness_roundtrip(h);
}

int
main(int argc, char **argv)
{
	struct harness *h;
	struct harness_window *w;
	struct panel panel = { 0 }, exclusive = { 0 };
	struct locker *locker;
	struct menu *m, *om;
	uint32_t old;

	CHECK(argc >= 2, "usage: %s POLO", argv[0]);
	CHECK(mkdtemp(dir), "mkdtemp: %s", strerror(errno));
	dir_made = true;
	atexit(cleanup);
	snprintf(log_path, sizeof log_path, "%s/panel.log", dir);
	start_bus();
	h = harness_start(argc, argv);
	start_foreign_panel();
	wait_logged(h, "ready", 1);

	w = harness_window_create(h, 300, 200, "typing");
	harness_wait_frame(h, w->surface);
	panel_map(h, &panel);
	CHECK(h->keyboard_focus == w->surface, "the window lost the keyboard");

	/* The last input event the panel's client saw, long overtaken. */
	tap(h, KEY_A);
	old = h->last_keyboard_serial;
	tap(h, KEY_B);

	m = menu_open(h, &panel, old);
	CHECK(m->done, "a menu out of nowhere was not dismissed");
	menu_close(m);

	/* The process that owns org.mate.Panel shows no panel: nobody is
	 * asked, and the client with the panel gets no menu through. */
	alt_f1(h);
	pause_ms(h, 500);
	CHECK(count_logged("menu") == 0,
	      "a process without a panel was asked for the menu");
	m = menu_open(h, &panel, old);
	CHECK(m->done,
	      "Alt+F1 let a menu through for a client that was not asked");
	menu_close(m);

	stop_foreign_panel();
	g_thread_new("panel", serve_panel, NULL);
	wait_logged(h, "ready", 2);

	alt_f1(h);
	wait_logged(h, "menu", 1);
	m = menu_open(h, &panel, old);
	CHECK(!m->done, "the menu Alt+F1 asked for was dismissed");
	CHECK(h->keyboard_focus == m->surface,
	      "the menu did not get the keyboard");
	tap(h, KEY_DOWN);
	CHECK(h->last_key_surface == m->surface,
	      "a key did not reach the menu");
	menu_close(m);
	pause_ms(h, 100);
	CHECK(h->keyboard_focus == w->surface,
	      "the window did not get the keyboard back from the menu");

	m = menu_open(h, &panel, old);
	CHECK(m->done, "Alt+F1 let a second menu through");
	menu_close(m);

	alt_f1(h);
	wait_logged(h, "menu", 2);
	pause_ms(h, 1500);
	m = menu_open(h, &panel, old);
	CHECK(m->done, "a menu long after Alt+F1 was not dismissed");
	menu_close(m);

	/* A panel that takes its time still gets its menu. */
	g_atomic_int_set(&slow_ms, 1300);
	alt_f1(h);
	wait_logged(h, "menu", 3);
	m = menu_open(h, &panel, old);
	CHECK(!m->done, "the menu of a panel that answered late was dismissed");
	menu_close(m);

	/* A request that fails does not take away what a later one got. */
	g_atomic_int_set(&slow_ms, 800);
	g_atomic_int_set(&fail_next, 1);
	alt_f1(h);
	pause_ms(h, 100);
	alt_f1(h);
	wait_logged(h, "failed", 1);
	wait_logged(h, "menu", 4);
	m = menu_open(h, &panel, old);
	CHECK(!m->done,
	      "an earlier request that failed had the later menu dismissed");
	menu_close(m);
	pause_ms(h, 100);
	CHECK(h->keyboard_focus == w->surface,
	      "the window did not get the keyboard back");

	/* A later request ends what an earlier one got, even one that asks
	 * nobody: here the panel is gone when Alt+F1 is pressed again. */
	g_atomic_int_set(&slow_ms, 800);
	alt_f1(h);
	pause_ms(h, 100);
	panel_unmap(&panel);
	alt_f1(h);
	/* Time for the later request to find no panel, not for the answer. */
	pause_ms(h, 150);
	panel_map(h, &panel);
	m = menu_open(h, &panel, old);
	CHECK(m->done,
	      "an earlier request's menu got through after a later "
	      "request, before its answer");
	menu_close(m);
	wait_logged(h, "menu", 5);
	m = menu_open(h, &panel, old);
	CHECK(m->done,
	      "an earlier request's menu got through after a later "
	      "request, after its answer");
	menu_close(m);

	/* An exclusive surface that takes the keyboard while the panel is
	 * being asked keeps it from the menu; and while it holds the keyboard
	 * the panel is not asked, as Ctrl+Alt+Tab does not leave such a
	 * surface either. */
	g_atomic_int_set(&slow_ms, 800);
	alt_f1(h);
	pause_ms(h, 100);
	exclusive.h = h;
	exclusive.surface = wl_compositor_create_surface(h->compositor);
	exclusive.layer_surface = zwlr_layer_shell_v1_get_layer_surface(
		h->layer_shell, exclusive.surface, NULL, LAYER_OVERLAY,
		"exclusive");
	zwlr_layer_surface_v1_add_listener(exclusive.layer_surface,
					   &panel_listener, &exclusive);
	zwlr_layer_surface_v1_set_keyboard_interactivity(
		exclusive.layer_surface, KBD_EXCLUSIVE);
	zwlr_layer_surface_v1_set_size(exclusive.layer_surface, 200, 30);
	wl_surface_commit(exclusive.surface);
	for (int i = 0; i < 20 && h->keyboard_focus != exclusive.surface; i++)
		harness_roundtrip(h);
	CHECK(h->keyboard_focus == exclusive.surface,
	      "the exclusive surface did not get the keyboard");
	wait_logged(h, "menu", 6);
	m = menu_open(h, &panel, old);
	CHECK(m->done,
	      "a menu asked for before an exclusive surface mapped got "
	      "through");
	CHECK(h->keyboard_focus == exclusive.surface,
	      "the exclusive surface lost the keyboard");
	menu_close(m);
	alt_f1(h);
	pause_ms(h, 500);
	CHECK(count_logged("menu") == 6,
	      "Alt+F1 asked for the menu past an exclusive surface");
	zwlr_layer_surface_v1_destroy(exclusive.layer_surface);
	wl_surface_destroy(exclusive.surface);
	if (exclusive.buffer)
		wl_buffer_destroy(exclusive.buffer);
	memset(&exclusive, 0, sizeof exclusive);
	harness_roundtrip(h);
	pause_ms(h, 100);
	CHECK(h->keyboard_focus == w->surface,
	      "the window did not get the keyboard back");

	/* So does an on-demand surface holding the keyboard that turns
	 * exclusive while the panel is being asked. */
	exclusive.h = h;
	exclusive.surface = wl_compositor_create_surface(h->compositor);
	exclusive.layer_surface = zwlr_layer_shell_v1_get_layer_surface(
		h->layer_shell, exclusive.surface, NULL, LAYER_OVERLAY,
		"switching");
	zwlr_layer_surface_v1_add_listener(exclusive.layer_surface,
					   &panel_listener, &exclusive);
	zwlr_layer_surface_v1_set_keyboard_interactivity(
		exclusive.layer_surface, KBD_ON_DEMAND);
	zwlr_layer_surface_v1_set_size(exclusive.layer_surface, 200, 30);
	wl_surface_commit(exclusive.surface);
	for (int i = 0; i < 20 && h->keyboard_focus != exclusive.surface; i++)
		harness_roundtrip(h);
	CHECK(h->keyboard_focus == exclusive.surface,
	      "the on-demand surface did not get the keyboard");
	g_atomic_int_set(&slow_ms, 800);
	alt_f1(h);
	pause_ms(h, 100);
	zwlr_layer_surface_v1_set_keyboard_interactivity(
		exclusive.layer_surface, KBD_EXCLUSIVE);
	wl_surface_commit(exclusive.surface);
	harness_roundtrip(h);
	wait_logged(h, "menu", 7);
	m = menu_open(h, &panel, old);
	CHECK(m->done,
	      "a menu asked for before a surface turned exclusive "
	      "got through");
	CHECK(h->keyboard_focus == exclusive.surface,
	      "the surface that turned exclusive lost the keyboard");
	menu_close(m);
	zwlr_layer_surface_v1_destroy(exclusive.layer_surface);
	wl_surface_destroy(exclusive.surface);
	if (exclusive.buffer)
		wl_buffer_destroy(exclusive.buffer);
	memset(&exclusive, 0, sizeof exclusive);
	harness_roundtrip(h);
	pause_ms(h, 100);
	CHECK(h->keyboard_focus == w->surface,
	      "the window did not get the keyboard back");

	/* Another client's menu that opens while the panel is being asked
	 * ends the permission: the later input wins, and the panel's menu
	 * is dismissed as any menu without its own input event. */
	other_connect(h);
	g_atomic_int_set(&slow_ms, 800);
	alt_f1(h);
	pause_ms(h, 100);
	harness_key(h, KEY_M, true);
	harness_roundtrip(h);
	om = other_menu_open(h, h->last_keyboard_serial);
	harness_key(h, KEY_M, false);
	harness_roundtrip(h);
	CHECK(om->configured && !om->done,
	      "the other client's menu was dismissed");
	wait_logged(h, "menu", 8);
	m = menu_open(h, &panel, old);
	CHECK(wl_display_roundtrip(other) >= 0, "the other client lost Polo");
	CHECK(m->done, "the panel's menu got through after another client's");
	CHECK(!om->done, "the other client's menu was closed");
	menu_close(m);
	menu_close(om);
	wl_display_roundtrip(other);
	pause_ms(h, 100);
	CHECK(h->keyboard_focus == w->surface,
	      "the window did not get the keyboard back");

	/* The lock screen that comes while the panel is being asked keeps
	 * the keyboard from the menu; while locked the panel is not asked. */
	g_atomic_int_set(&slow_ms, 1500);
	alt_f1(h);
	pause_ms(h, 100);
	locker = locker_new(h);
	locker_lock(locker);
	CHECK(wait_locked(h, locker), "the session did not lock");
	wait_logged(h, "menu", 9);
	m = menu_open(h, &panel, old);
	CHECK(m->done, "a menu asked for before the lock got through");
	CHECK(h->keyboard_focus != m->surface,
	      "the menu got the keyboard on the lock screen");
	menu_close(m);
	alt_f1(h);
	pause_ms(h, 500);
	CHECK(count_logged("menu") == 9,
	      "Alt+F1 asked for the menu while the session was locked");
	locker_free(locker);

	wl_display_disconnect(other);
	panel_unmap(&panel);
	harness_window_destroy(w);
	CHECK(harness_stop(h) == 0, "polo did not stop cleanly");
	return 0;
}
