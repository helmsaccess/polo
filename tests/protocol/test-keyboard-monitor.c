/*
 * Copyright 2026 Kerem Soke
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * org.freedesktop.a11y.KeyboardMonitor on a private session bus, with
 * fake-orca.py as the screen reader (copied as "reader", or "nameless"): only
 * the owner of org.gnome.Orca.KeyboardMonitor with the screen reader turned
 * on may use it, whatever its process is called, and only while it owns that
 * name; a watching reader sees keys the window still gets; a grabbed modifier
 * takes itself and every key pressed with it, a lone press is dropped and a
 * second one passes, and a grabbed Caps Lock locks only on that second press;
 * a grabbed keystroke and a full grab keep keys from the window, and a held
 * grabbed keystroke repeats at the keyboard's delay and rate; a modifier
 * released under a full grab is let go, also when another grab takes its
 * release; and when the reader leaves or is turned off, its grabs go with it.
 * The screen-reader key (Alt+Super+S) acts before the reader and Polo's
 * grabs: it turns a hung reader (SIGSTOP) with a full grab off, and works
 * while the window switcher is open, which stays open.
 *
 * With FAKE-SHELL-UI it checks only that a reader refused because the
 * setting is off gets a message OSD, which the shell UI announces, once,
 * and that another reader refused soon after gets none.
 *
 * With MODE at-visual-at-login or at-visual-later it checks that MATE's
 * at-visual settings admit a reader only if they were on when Polo started.
 *
 *   test-keyboard-monitor POLO FAKE-ORCA [FAKE-SHELL-UI | MODE]
 */

#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "harness.h"
#include "keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"
#include "locker.h"

#define XK_a 0x61
#define XK_h 0x68
#define XK_H 0x48
#define XK_p 0x70
#define XK_q 0x71
#define XK_Insert 0xff63
#define XK_Caps_Lock 0xffe5
#define XK_F12 0xffc9
#define XK_KP_Insert 0xff9e
#define XK_KP_0 0xffb0
#define XK_Escape 0xff1b

/* XKB's Lock modifier in wl_keyboard.modifiers */
#define LOCK_MASK 0x2
#define NUM_MASK 0x10

struct reader {
	pid_t pid;
	int commands;
	char log[300];
};

static char dir[] = "/tmp/polo-keyboard-monitor-XXXXXX";
static bool dir_made;
static pid_t bus_pid;
static pid_t reader_pid;

static void
cleanup(void)
{
	char command[128];

	if (reader_pid > 0)
		kill(reader_pid, SIGKILL);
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

static struct zwp_keyboard_shortcuts_inhibit_manager_v1 *inhibit_manager;

static void
global(void *data, struct wl_registry *registry, uint32_t name,
       const char *interface, uint32_t version)
{
	if (strcmp(interface,
		   zwp_keyboard_shortcuts_inhibit_manager_v1_interface.name) ==
	    0)
		inhibit_manager = wl_registry_bind(
			registry, name,
			&zwp_keyboard_shortcuts_inhibit_manager_v1_interface,
			1);
}

static void
global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
}

static const struct wl_registry_listener registry_listener = {
	global,
	global_remove,
};

static long
now_ms(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec * 1000L + now.tv_nsec / 1000000L;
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

static bool
logged(struct reader *r, const char *line)
{
	FILE *file = fopen(r->log, "r");
	char buf[256];
	bool found = false;

	while (file && !found && fgets(buf, sizeof buf, file)) {
		buf[strcspn(buf, "\n")] = '\0';
		found = strcmp(buf, line) == 0;
	}
	if (file)
		fclose(file);
	return found;
}

static int
count_logged(struct reader *r, const char *line)
{
	FILE *file = fopen(r->log, "r");
	char buf[256];
	int n = 0;

	while (file && fgets(buf, sizeof buf, file)) {
		buf[strcspn(buf, "\n")] = '\0';
		n += strcmp(buf, line) == 0;
	}
	if (file)
		fclose(file);
	return n;
}

/* KeyEvents the reader logged. */
static int
count_keys(struct reader *r)
{
	FILE *file = fopen(r->log, "r");
	char buf[256];
	int n = 0;

	while (file && fgets(buf, sizeof buf, file))
		n += strncmp(buf, "key ", 4) == 0;
	if (file)
		fclose(file);
	return n;
}

static void
wait_count(struct harness *h, struct reader *r, const char *line, int n)
{
	for (int i = 0; i < 300 && count_logged(r, line) < n; i++)
		pause_ms(h, 20);
	CHECK(count_logged(r, line) >= n,
	      "the reader logged \"%s\" %d times, not %d", line,
	      count_logged(r, line), n);
}

static void
wait_logged(struct harness *h, struct reader *r, const char *line)
{
	for (int i = 0; i < 300 && !logged(r, line); i++)
		pause_ms(h, 20);
	CHECK(logged(r, line), "%s never logged \"%s\"", r->log, line);
}

static void
copy_as(const char *from, const char *name, char *path, size_t size)
{
	char command[1024];

	snprintf(path, size, "%s/%s", dir, name);
	snprintf(command, sizeof command, "cp '%s' '%s'", from, path);
	CHECK(system(command) == 0, "cannot copy %s", from);
}

static struct reader
start_reader(const char *script, const char *name)
{
	struct reader r;
	char path[300];
	int fds[2];

	copy_as(script, name, path, sizeof path);
	snprintf(r.log, sizeof r.log, "%s/%s.log", dir, name);
	unlink(r.log);
	close(open(r.log, O_CREAT | O_WRONLY, 0600));
	CHECK(pipe(fds) == 0, "pipe");
	r.pid = fork();
	if (r.pid == 0) {
		int log = open(r.log, O_WRONLY | O_APPEND);

		dup2(log, STDOUT_FILENO);
		dup2(log, STDERR_FILENO);
		dup2(fds[0], STDIN_FILENO);
		close(fds[0]);
		close(fds[1]);
		execlp("python3", "python3", path, r.log, (char *)NULL);
		_exit(127);
	}
	close(fds[0]);
	r.commands = fds[1];
	reader_pid = r.pid;
	return r;
}

static void
tell(struct reader *r, const char *command)
{
	CHECK(write(r->commands, command, strlen(command)) ==
		      (ssize_t)strlen(command),
	      "cannot tell the reader %s", command);
}

static void
stop_reader(struct reader *r)
{
	tell(r, "quit\n");
	close(r->commands);
	waitpid(r->pid, NULL, 0);
	reader_pid = 0;
}

static void
tap(struct harness *h, uint32_t key)
{
	harness_key(h, key, true);
	harness_key(h, key, false);
	pause_ms(h, 30);
}

static void
reader_key(struct harness *h)
{
	harness_key(h, KEY_LEFTMETA, true);
	harness_key(h, KEY_LEFTALT, true);
	tap(h, KEY_S);
	harness_key(h, KEY_LEFTALT, false);
	harness_key(h, KEY_LEFTMETA, false);
	pause_ms(h, 30);
}

static bool
reader_on(struct harness *h)
{
	return strcmp(harness_get_setting(h,
					  "org.gnome.desktop.a11y.applications",
					  "screen-reader-enabled"),
		      "true") == 0;
}

static bool
window_got(struct harness *h, uint32_t key)
{
	bool got = h->last_key == key;

	h->last_key = 0;
	return got;
}

/* Holds F12 until the reader has had a few repeats of @line. */
static void
hold_repeating(struct harness *h, struct reader *r, const char *line)
{
	int before = count_logged(r, line);

	harness_key(h, KEY_F12, true);
	pause_ms(h, 700);
	CHECK(count_logged(r, line) >= before + 3,
	      "a held keystroke did not repeat (%d)",
	      count_logged(r, line) - before);
}

/* A menu: an xdg_popup on @w with a keyboard grab, opened on a click. */
struct menu {
	struct harness *h;
	struct wl_surface *surface;
	struct xdg_surface *xdg_surface;
	struct xdg_popup *xdg_popup;
	struct wl_buffer *buffer;
};

static void
menu_configure(void *data, struct xdg_surface *xdg_surface, uint32_t serial)
{
	struct menu *m = data;

	xdg_surface_ack_configure(xdg_surface, serial);
	if (!m->buffer) {
		m->buffer = harness_buffer_create(m->h->shm, 100, 50);
		wl_surface_attach(m->surface, m->buffer, 0, 0);
		wl_surface_damage_buffer(m->surface, 0, 0, 100, 50);
	}
	wl_surface_commit(m->surface);
}

static const struct xdg_surface_listener menu_surface_listener = {
	menu_configure,
};

static void
menu_popup_configure(void *data, struct xdg_popup *popup, int32_t x, int32_t y,
		     int32_t width, int32_t height)
{
}

static void
menu_popup_done(void *data, struct xdg_popup *popup)
{
}

static void
menu_popup_repositioned(void *data, struct xdg_popup *popup, uint32_t token)
{
}

static const struct xdg_popup_listener menu_popup_listener = {
	menu_popup_configure,
	menu_popup_done,
	menu_popup_repositioned,
};

static void
menu_open(struct harness *h, struct harness_window *w, struct menu *m)
{
	const struct harness_window_info *info = harness_window_info(w);
	struct xdg_positioner *positioner;

	harness_move_pointer(h, info->x + 20, info->y + 20);
	harness_roundtrip(h);
	harness_button(h, BTN_LEFT, true);
	m->h = h;
	m->buffer = NULL;
	m->surface = wl_compositor_create_surface(h->compositor);
	m->xdg_surface = xdg_wm_base_get_xdg_surface(h->wm_base, m->surface);
	xdg_surface_add_listener(m->xdg_surface, &menu_surface_listener, m);
	positioner = xdg_wm_base_create_positioner(h->wm_base);
	xdg_positioner_set_size(positioner, 100, 50);
	xdg_positioner_set_anchor_rect(positioner, 10, 10, 10, 10);
	m->xdg_popup = xdg_surface_get_popup(m->xdg_surface, w->xdg_surface,
					     positioner);
	xdg_popup_add_listener(m->xdg_popup, &menu_popup_listener, m);
	xdg_popup_grab(m->xdg_popup, h->seat, h->last_button_serial);
	xdg_positioner_destroy(positioner);
	wl_surface_commit(m->surface);
	harness_button(h, BTN_LEFT, false);
	for (int i = 0; i < 50 && h->keyboard_focus != m->surface; i++)
		harness_roundtrip(h);
	CHECK(h->keyboard_focus == m->surface, "the menu has no keyboard");
}

static void
menu_close(struct harness *h, struct menu *m)
{
	xdg_popup_destroy(m->xdg_popup);
	xdg_surface_destroy(m->xdg_surface);
	wl_surface_destroy(m->surface);
	if (m->buffer)
		wl_buffer_destroy(m->buffer);
	harness_roundtrip(h);
}

/* After @what, the held key gives the reader no more presses. */
static void
check_repeat_ended(struct harness *h, struct reader *r, const char *line,
		   const char *what)
{
	int presses;

	pause_ms(h, 100);
	presses = count_logged(r, line);
	pause_ms(h, 300);
	CHECK(count_logged(r, line) == presses, "the repeat went on after %s",
	      what);
}

/* The refused reader's user hears why its keys do nothing. */
static int
count_in_file(const char *path, const char *line)
{
	FILE *file = fopen(path, "r");
	char buf[512];
	int count = 0;

	while (file && fgets(buf, sizeof buf, file)) {
		buf[strcspn(buf, "\n")] = '\0';
		count += strcmp(buf, line) == 0;
	}
	if (file)
		fclose(file);
	return count;
}

static int
refused_reader_osd(int argc, char **argv)
{
	static const char osd[] =
		"show_osd 3 none preferences-desktop-accessibility The screen "
		"reader setting is off, so the screen reader gets no keys. "
		"Turn the setting on, then start the screen reader again. -1";
	struct harness *h;
	struct reader r;
	char osd_log[300];

	snprintf(osd_log, sizeof osd_log, "%s/shell-ui.log", dir);
	setenv("FAKE_SHELL_UI_LOG", osd_log, 1);
	setenv("POLO_SHELL_UI", argv[3], 1);
	setenv("LANGUAGE", "C", 1);
	h = harness_start(argc, argv);
	for (int i = 0; i < 300 && h->shell_ui_binds == 0; i++)
		pause_ms(h, 10);
	CHECK(h->shell_ui_binds == 1, "fake-shell-ui did not bind");

	r = start_reader(argv[2], "reader");
	wait_logged(h, &r, "watch denied");
	/* The OSD waits three seconds. */
	for (int i = 0; i < 600 && count_in_file(osd_log, osd) == 0; i++)
		pause_ms(h, 10);
	CHECK(count_in_file(osd_log, osd) == 1,
	      "the refused reader got no OSD");
	/* Refused again, the same reader gets no second one. */
	tell(&r, "watch\n");
	wait_count(h, &r, "watch denied", 2);
	pause_ms(h, 5000);
	CHECK(count_in_file(osd_log, osd) == 1,
	      "the reader refused twice got %d OSDs, not one",
	      count_in_file(osd_log, osd));
	stop_reader(&r);
	/* Nor does another one soon after. */
	r = start_reader(argv[2], "reader");
	wait_logged(h, &r, "watch denied");
	pause_ms(h, 5000);
	CHECK(count_in_file(osd_log, osd) == 1,
	      "a second refused reader got an OSD within minutes");
	stop_reader(&r);
	CHECK(harness_stop(h) == 0, "polo did not stop cleanly");
	return 0;
}

/*
 * MATE's at-visual settings start Orca only at login: they admit a reader
 * only if they were on when Polo started. @on_at_start: whether they were.
 */
static int
at_visual(int argc, char **argv, bool on_at_start)
{
	static const char *schema = "org.mate.applications-at-visual";
	struct harness *h;
	struct reader r;

	setenv("POLO_TEST_SETTINGS",
	       on_at_start ? "org.mate.applications-at-visual/startup=true"
			   : "org.mate.applications-at-visual/startup=false",
	       1);
	h = harness_start(argc, argv);
	CHECK(strcmp(harness_get_setting(h, schema, "startup"),
		     on_at_start ? "true" : "false") == 0,
	      "the at-visual setting was not set at start");

	if (on_at_start) {
		struct harness_window *w;
		char line[128];

		w = harness_window_create(h, 300, 200, "typing");
		harness_wait_frame(h, w->surface);
		r = start_reader(argv[2], "reader");
		wait_logged(h, &r, "watch ok");
		tell(&r, "grab\n");
		wait_logged(h, &r, "grab ok");
		/* Turned off, it takes the keyboard from the reader at once. */
		harness_set_setting(h, schema, "startup", "false");
		window_got(h, 0);
		tap(h, KEY_A);
		CHECK(window_got(h, KEY_A),
		      "a reader turned off through at-visual kept its grab");
		pause_ms(h, 100);
		snprintf(line, sizeof line, "key 0 0 %d %d %d", XK_a, 'a',
			 KEY_A + 8);
		CHECK(!logged(&r, line),
		      "a reader turned off through at-visual still heard keys");
		stop_reader(&r);
		r = start_reader(argv[2], "reader");
		wait_logged(h, &r, "watch denied");
		stop_reader(&r);
		/* Turned on again in the session, it still counts. */
		harness_set_setting(h, schema, "startup", "true");
		r = start_reader(argv[2], "reader");
		wait_logged(h, &r, "watch ok");
		stop_reader(&r);
		/* The sessions start <exec>.desktop: with any other value than
		 * orca they start no Orca, and the setting admits no one. */
		harness_set_setting(h, schema, "exec", "'orca -x'");
		r = start_reader(argv[2], "reader");
		wait_logged(h, &r, "watch denied");
		stop_reader(&r);
		harness_window_destroy(w);
	} else {
		/* Turned on in the session, it starts nothing at this login and
		 * admits no one. */
		harness_set_setting(h, schema, "startup", "true");
		r = start_reader(argv[2], "reader");
		wait_logged(h, &r, "watch denied");
		stop_reader(&r);
	}
	CHECK(harness_stop(h) == 0, "polo did not stop cleanly");
	return 0;
}

int
main(int argc, char **argv)
{
	struct harness *h;
	struct harness_window *w;
	struct reader r;
	char line[128], keygrabs[128], q_line[128];
	char grabs[8192];
	int n;
	int presses, releases, before;
	long held_ms;
	struct locker *l;
	struct harness_window *other;
	bool was_on;
	struct wl_registry *registry;
	struct zwp_keyboard_shortcuts_inhibitor_v1 *inhibitor;
	struct menu menu;

	CHECK(argc >= 3,
	      "usage: %s POLO FAKE-ORCA "
	      "[FAKE-SHELL-UI | at-visual-at-login | at-visual-later]",
	      argv[0]);
	CHECK(mkdtemp(dir), "mkdtemp: %s", strerror(errno));
	dir_made = true;
	atexit(cleanup);
	start_bus();
	setenv("POLO_TEST_A11Y", "1", 1);
	if (argc > 3 && strcmp(argv[3], "at-visual-at-login") == 0)
		return at_visual(argc, argv, true);
	if (argc > 3 && strcmp(argv[3], "at-visual-later") == 0)
		return at_visual(argc, argv, false);
	if (argc > 3)
		return refused_reader_osd(argc, argv);
	h = harness_start(argc, argv);
	w = harness_window_create(h, 300, 200, "typing");
	harness_wait_frame(h, w->surface);

	r = start_reader(argv[2], "reader");
	wait_logged(h, &r, "watch denied");
	CHECK(logged(&r,
		     "error GDBus.Error:"
		     "org.freedesktop.DBus.Error.AccessDenied: the "
		     "screen reader is turned off "
		     "(org.gnome.desktop.a11y.applications "
		     "screen-reader-enabled)"),
	      "the refusal did not name the setting");
	stop_reader(&r);

	/* Turned on only to be admitted and off again, a caller loses the
	 * keyboard at once, its full grab included. */
	harness_set_setting(h, "org.gnome.desktop.a11y.applications",
			    "screen-reader-enabled", "true");
	r = start_reader(argv[2], "reader");
	wait_logged(h, &r, "watch ok");
	tell(&r, "grab\n");
	wait_logged(h, &r, "grab ok");
	harness_set_setting(h, "org.gnome.desktop.a11y.applications",
			    "screen-reader-enabled", "false");
	window_got(h, 0);
	tap(h, KEY_A);
	CHECK(window_got(h, KEY_A),
	      "a reader turned off kept its grab of the keyboard");
	pause_ms(h, 100);
	snprintf(line, sizeof line, "key 0 0 %d %d %d", XK_a, 'a', KEY_A + 8);
	CHECK(!logged(&r, line), "a reader turned off still heard keys");
	stop_reader(&r);

	harness_set_setting(h, "org.gnome.desktop.a11y.applications",
			    "screen-reader-enabled", "true");
	r = start_reader(argv[2], "nameless");
	wait_logged(h, &r, "watch denied");
	stop_reader(&r);

	r = start_reader(argv[2], "reader");
	wait_logged(h, &r, "watch ok");
	tap(h, KEY_A);
	snprintf(line, sizeof line, "key 0 0 %d %d %d", XK_a, 'a', KEY_A + 8);
	wait_logged(h, &r, line);
	tell(&r, "release\n");
	wait_logged(h, &r, "release ok");
	pause_ms(h, 200);
	tap(h, KEY_A);
	pause_ms(h, 200);
	CHECK(count_logged(&r, line) == 1,
	      "a reader that gave up the name still got keys");
	stop_reader(&r);

	r = start_reader(argv[2], "reader");
	wait_logged(h, &r, "watch ok");

	window_got(h, 0);
	tap(h, KEY_A);
	snprintf(line, sizeof line, "key 0 0 %d %d %d", XK_a, 'a', KEY_A + 8);
	wait_logged(h, &r, line);
	snprintf(line, sizeof line, "key 1 0 %d %d %d", XK_a, 'a', KEY_A + 8);
	wait_logged(h, &r, line);
	CHECK(window_got(h, KEY_A), "watching took the key from the window");

	/* More keystrokes than Orca sends; F12 is the last. */
	n = snprintf(grabs, sizeof grabs, "keygrabs %d,%d ", XK_Insert,
		     XK_Caps_Lock);
	for (int i = 0; i < 600; i++)
		n += snprintf(grabs + n, sizeof grabs - n, "%d:0,",
			      0x1000100 + i);
	snprintf(grabs + n, sizeof grabs - n, "%d:0\n", XK_F12);
	tell(&r, grabs);
	wait_logged(h, &r, "keygrabs ok");

	harness_key(h, KEY_INSERT, true);
	window_got(h, 0);
	tap(h, KEY_H);
	CHECK(!window_got(h, KEY_H),
	      "a key pressed with the reader's "
	      "modifier reached the window");
	harness_key(h, KEY_INSERT, false);
	pause_ms(h, 50);
	snprintf(line, sizeof line, "key 0 0 %d %d %d", XK_h, 'h', KEY_H + 8);
	wait_logged(h, &r, line);

	/* New grabs that keep the held modifier keep it held. */
	harness_key(h, KEY_INSERT, true);
	before = count_logged(&r, "keygrabs ok");
	snprintf(line, sizeof line, "keygrabs %d,%d %d:0\n", XK_Insert,
		 XK_Caps_Lock, XK_F12);
	tell(&r, line);
	wait_count(h, &r, "keygrabs ok", before + 1);
	window_got(h, 0);
	tap(h, KEY_H);
	CHECK(!window_got(h, KEY_H),
	      "a key pressed with the reader's modifier reached the window "
	      "after new grabs");
	harness_key(h, KEY_INSERT, false);
	pause_ms(h, 50);

	pause_ms(h, 600);
	tap(h, KEY_INSERT);
	CHECK(!window_got(h, KEY_INSERT),
	      "a lone press of the reader's modifier reached the window");
	tap(h, KEY_INSERT);
	CHECK(window_got(h, KEY_INSERT),
	      "a second press of the reader's modifier did not pass");

	pause_ms(h, 600);
	tap(h, KEY_CAPSLOCK);
	CHECK(!window_got(h, KEY_CAPSLOCK) && !(h->mods_locked & LOCK_MASK),
	      "a lone press of the reader's Caps Lock locked (0x%x)",
	      h->mods_locked);
	pause_ms(h, 600);
	harness_key(h, KEY_CAPSLOCK, true);
	tap(h, KEY_H);
	harness_key(h, KEY_CAPSLOCK, false);
	pause_ms(h, 50);
	CHECK(!window_got(h, KEY_H) && !(h->mods_locked & LOCK_MASK),
	      "the reader's Caps Lock locked as a modifier (0x%x)",
	      h->mods_locked);
	pause_ms(h, 600);
	tap(h, KEY_CAPSLOCK);
	tap(h, KEY_CAPSLOCK);
	CHECK(h->mods_locked & LOCK_MASK,
	      "a second press of the reader's Caps Lock did not lock");
	pause_ms(h, 600);
	tap(h, KEY_CAPSLOCK);
	tap(h, KEY_CAPSLOCK);
	CHECK(!(h->mods_locked & LOCK_MASK),
	      "a second press of the reader's Caps Lock did not unlock");

	/* While locked a lone press of the reader's modifier reaches neither
	 * the lock surface nor the reader, and Caps Lock does not lock; a
	 * second press passes, other keys reach the lock surface. */
	pause_ms(h, 600);
	l = locker_new(h);
	locker_lock(l);
	CHECK(wait_locked(h, l), "the session did not lock");
	locker_keyboard(l);
	pump(h, l);
	before = count_keys(&r);
	l->last_key = 0;
	tap(h, KEY_CAPSLOCK);
	pump(h, l);
	CHECK(l->last_key != KEY_CAPSLOCK && !(l->mods_locked & LOCK_MASK),
	      "a lone press of the reader's Caps Lock reached the lock "
	      "surface (key %u, locked 0x%x)",
	      l->last_key, l->mods_locked);
	tap(h, KEY_CAPSLOCK);
	pump(h, l);
	CHECK(l->last_key == KEY_CAPSLOCK && (l->mods_locked & LOCK_MASK),
	      "a second press of Caps Lock did not lock at the lock screen");
	pause_ms(h, 600);
	tap(h, KEY_CAPSLOCK);
	tap(h, KEY_CAPSLOCK);
	pump(h, l);
	CHECK(!(l->mods_locked & LOCK_MASK),
	      "a second press of Caps Lock did not unlock at the lock screen");
	pause_ms(h, 600);
	l->last_key = 0;
	tap(h, KEY_INSERT);
	pump(h, l);
	CHECK(l->last_key != KEY_INSERT,
	      "a lone press of the reader's Insert reached the lock surface");
	tap(h, KEY_A);
	pump(h, l);
	CHECK(l->last_key == KEY_A, "a letter did not reach the lock surface");
	pause_ms(h, 100);
	CHECK(count_keys(&r) == before, "the reader heard %d keys while locked",
	      count_keys(&r) - before);

	/* The release of a lone Caps Lock pressed while locked is kept back
	 * also when it comes after the unlock. */
	pause_ms(h, 600);
	harness_key(h, KEY_CAPSLOCK, true);
	pump(h, l);
	unlock(h, l);
	pause_ms(h, 100);
	h->last_key = 0;
	harness_key(h, KEY_CAPSLOCK, false);
	pause_ms(h, 100);
	CHECK(!window_got(h, KEY_CAPSLOCK) && count_keys(&r) == before,
	      "the release of Caps Lock pressed while locked reached the "
	      "window or the reader (%d keys)",
	      count_keys(&r) - before);
	CHECK(!(h->mods_locked & LOCK_MASK),
	      "Caps Lock pressed while locked locked after the unlock");

	pause_ms(h, 600);
	tap(h, KEY_F12);
	CHECK(!window_got(h, KEY_F12),
	      "a grabbed keystroke reached the window");
	snprintf(line, sizeof line, "key 0 0 %d 0 %d", XK_F12, KEY_F12 + 8);
	wait_logged(h, &r, line);
	CHECK(count_logged(&r, line) == 1, "a tapped keystroke repeated");

	/* 30 a second after 500 ms, which the window gets too. */
	harness_set_setting(h, "org.mate.peripherals-keyboard", "rate", "30");
	harness_set_setting(h, "org.mate.peripherals-keyboard", "delay", "500");
	harness_roundtrip(h);
	CHECK(h->repeat_rate == 30 && h->repeat_delay == 500,
	      "unexpected repeat_info %d/%d", h->repeat_rate, h->repeat_delay);
	held_ms = now_ms();
	harness_key(h, KEY_F12, true);
	pause_ms(h, 300);
	presses = count_logged(&r, line) - 1;
	/* Only meaningful if the pause ended well before the delay. */
	if (now_ms() - held_ms < 450)
		CHECK(presses == 1,
		      "a held keystroke repeated before the delay (%d)",
		      presses);
	pause_ms(h, 700);
	harness_key(h, KEY_F12, false);
	held_ms = now_ms() - held_ms;
	/* The release is the reader's last line from this press. */
	snprintf(line, sizeof line, "key 1 0 %d 0 %d", XK_F12, KEY_F12 + 8);
	wait_count(h, &r, line, 2);
	snprintf(line, sizeof line, "key 0 0 %d 0 %d", XK_F12, KEY_F12 + 8);
	presses = count_logged(&r, line) - 1;
	/* The seat repeats every 1000 / 30 ms, rounded down, after the
	 * delay. */
	CHECK(presses >= 1 + 5 && presses <= 2 + (held_ms - 500) / (1000 / 30),
	      "a keystroke held %ld ms gave %d presses", held_ms, presses);
	CHECK(!window_got(h, KEY_F12),
	      "a held grabbed keystroke reached the window");
	pause_ms(h, 300);
	CHECK(count_logged(&r, line) - 1 == presses,
	      "a released keystroke went on repeating");

	/* As for a client, a press of another key that repeats ends it, and
	 * so does a new keyboard focus. */
	hold_repeating(h, &r, line);
	tap(h, KEY_A);
	check_repeat_ended(h, &r, line, "another key was pressed");
	harness_key(h, KEY_F12, false);

	hold_repeating(h, &r, line);
	other = harness_window_create(h, 200, 100, "other");
	harness_wait_frame(h, other->surface);
	CHECK(h->keyboard_focus == other->surface,
	      "the new window has no focus");
	check_repeat_ended(h, &r, line, "the keyboard focus changed");
	harness_key(h, KEY_F12, false);
	harness_window_destroy(other);
	pause_ms(h, 100);
	CHECK(h->keyboard_focus == w->surface,
	      "the window did not get focus back");

	/* Keys the monitor does not get while held do not repeat either. */
	hold_repeating(h, &r, line);
	l = locker_new(h);
	locker_lock(l);
	CHECK(wait_locked(h, l), "the session did not lock");
	check_repeat_ended(h, &r, line, "the session locked");
	harness_key(h, KEY_F12, false);
	unlock(h, l);
	pause_ms(h, 100);
	CHECK(h->keyboard_focus == w->surface,
	      "the window did not get focus back");

	registry = wl_display_get_registry(h->display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	harness_roundtrip(h);
	CHECK(inhibit_manager, "no shortcuts inhibit manager");
	wl_registry_destroy(registry);
	hold_repeating(h, &r, line);
	inhibitor = zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(
		inhibit_manager, w->surface, h->seat);
	harness_roundtrip(h);
	check_repeat_ended(h, &r, line, "a shortcut inhibitor took the keys");
	harness_key(h, KEY_F12, false);
	zwp_keyboard_shortcuts_inhibitor_v1_destroy(inhibitor);
	pause_ms(h, 50);

	/* And so does the reader giving up its name. */
	hold_repeating(h, &r, line);
	tell(&r, "release\n");
	wait_logged(h, &r, "release ok");
	/* Take the name and the grab again: no repeat of the held key may
	 * come back. */
	pause_ms(h, 100);
	tell(&r, "request\n");
	wait_logged(h, &r, "request ok");
	{
		int oks = count_logged(&r, "watch ok");

		tell(&r, "watch\n");
		wait_count(h, &r, "watch ok", oks + 1);
		oks = count_logged(&r, "keygrabs ok");
		snprintf(keygrabs, sizeof keygrabs, "keygrabs %d,%d %d:0\n",
			 XK_Insert, XK_Caps_Lock, XK_F12);
		tell(&r, keygrabs);
		wait_count(h, &r, "keygrabs ok", oks + 1);
	}
	check_repeat_ended(h, &r, line, "the reader gave up its name");
	harness_key(h, KEY_F12, false);
	stop_reader(&r);
	r = start_reader(argv[2], "reader");
	wait_logged(h, &r, "watch ok");
	snprintf(line, sizeof line, "keygrabs %d,%d %d:0\n", XK_Insert,
		 XK_Caps_Lock, XK_F12);
	tell(&r, line);
	wait_logged(h, &r, "keygrabs ok");
	snprintf(line, sizeof line, "key 0 0 %d 0 %d", XK_F12, KEY_F12 + 8);

	tell(&r, "grab\n");
	wait_logged(h, &r, "grab ok");
	tap(h, KEY_B);
	CHECK(!window_got(h, KEY_B), "a full grab let a key reach the window");
	tell(&r, "ungrab\n");
	wait_logged(h, &r, "ungrab ok");
	tap(h, KEY_C);
	CHECK(window_got(h, KEY_C), "after ungrab the window got no key");

	/* Learn mode: Orca grabs the keyboard on Insert+H, and the user lets
	 * go of Insert while the grab is on. */
	harness_key(h, KEY_INSERT, true);
	tap(h, KEY_H);
	tell(&r, "grab\n");
	wait_count(h, &r, "grab ok", 2);
	harness_key(h, KEY_INSERT, false);
	tap(h, KEY_ESC);
	CHECK(!window_got(h, KEY_ESC),
	      "a full grab let Escape reach the window");
	snprintf(line, sizeof line, "key 0 0 %d 27 %d", XK_Escape, KEY_ESC + 8);
	wait_logged(h, &r, line);
	tell(&r, "ungrab\n");
	wait_count(h, &r, "ungrab ok", 2);
	window_got(h, 0);
	harness_key(h, KEY_D, true);
	CHECK(h->last_key == KEY_D && h->last_key_pressed,
	      "after learn mode the window got no key until a lone Insert");
	harness_key(h, KEY_D, false);

	/* A lone Insert under a full grab is not the first half of a double
	 * press after it. */
	pause_ms(h, 600);
	tell(&r, "grab\n");
	wait_count(h, &r, "grab ok", 3);
	tap(h, KEY_INSERT);
	tell(&r, "ungrab\n");
	wait_count(h, &r, "ungrab ok", 3);
	harness_key(h, KEY_INSERT, true);
	window_got(h, 0);
	tap(h, KEY_H);
	CHECK(!window_got(h, KEY_H),
	      "an Insert after a full grab counted as a double press");
	harness_key(h, KEY_INSERT, false);
	pause_ms(h, 50);

	/* Num Lock turns a held KP_Insert into KP_0 before its release; the
	 * reader still hears KP_Insert released, as libatspi needs to end
	 * its modifier state. */
	if (h->mods_locked & NUM_MASK)
		tap(h, KEY_NUMLOCK);
	before = count_logged(&r, "keygrabs ok");
	snprintf(line, sizeof line, "keygrabs %d,%d,%d %d:0\n", XK_Insert,
		 XK_Caps_Lock, XK_KP_Insert, XK_F12);
	tell(&r, line);
	wait_count(h, &r, "keygrabs ok", before + 1);
	harness_key(h, KEY_KP0, true);
	snprintf(line, sizeof line, "key 0 0 %d 0 %d", XK_KP_Insert,
		 KEY_KP0 + 8);
	wait_logged(h, &r, line);
	tap(h, KEY_NUMLOCK);
	harness_key(h, KEY_KP0, false);
	snprintf(line, sizeof line, "key 1 %d %d 0 %d", NUM_MASK, XK_KP_Insert,
		 KEY_KP0 + 8);
	wait_logged(h, &r, line);
	snprintf(line, sizeof line, "key 1 %d %d %d %d", NUM_MASK, XK_KP_0, '0',
		 KEY_KP0 + 8);
	CHECK(!logged(&r, line), "the reader heard KP_0 released");
	tap(h, KEY_NUMLOCK);
	window_got(h, 0);
	harness_key(h, KEY_D, true);
	CHECK(h->last_key == KEY_D && h->last_key_pressed,
	      "after a keypad modifier changed its keysym the window got no "
	      "key");
	harness_key(h, KEY_D, false);
	snprintf(line, sizeof line, "keygrabs %d,%d %d:0\n", XK_Insert,
		 XK_Caps_Lock, XK_F12);
	tell(&r, line);
	wait_count(h, &r, "keygrabs ok", before + 2);

	/* A taken modifier whose release goes to a menu, the lock or a
	 * shortcut inhibitor is let go too, and the reader hears the
	 * release. */
	snprintf(line, sizeof line, "key 1 0 %d 0 %d", XK_Insert,
		 KEY_INSERT + 8);
	before = count_logged(&r, line);
	harness_key(h, KEY_INSERT, true);
	menu_open(h, w, &menu);
	harness_key(h, KEY_INSERT, false);
	menu_close(h, &menu);
	CHECK(h->keyboard_focus == w->surface,
	      "the window did not get focus back from the menu");
	wait_count(h, &r, line, before + 1);
	pause_ms(h, 600);
	tap(h, KEY_H);
	CHECK(window_got(h, KEY_H), "Insert released in a menu stayed held");

	harness_key(h, KEY_INSERT, true);
	l = locker_new(h);
	locker_lock(l);
	CHECK(wait_locked(h, l), "the session did not lock");
	harness_key(h, KEY_INSERT, false);
	unlock(h, l);
	pause_ms(h, 100);
	CHECK(h->keyboard_focus == w->surface,
	      "the window did not get focus back from the lock");
	wait_count(h, &r, line, before + 2);
	pause_ms(h, 600);
	tap(h, KEY_H);
	CHECK(window_got(h, KEY_H), "Insert released while locked stayed held");

	harness_key(h, KEY_INSERT, true);
	inhibitor = zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(
		inhibit_manager, w->surface, h->seat);
	harness_roundtrip(h);
	harness_key(h, KEY_INSERT, false);
	zwp_keyboard_shortcuts_inhibitor_v1_destroy(inhibitor);
	harness_roundtrip(h);
	wait_count(h, &r, line, before + 3);
	pause_ms(h, 600);
	tap(h, KEY_H);
	CHECK(window_got(h, KEY_H),
	      "Insert released under a shortcut inhibitor stayed held");

	/* In a menu, whose popup grab takes the keys past the default grab,
	 * the reader still hears them and takes its commands, also a letter it
	 * registered as a modifier. */
	before = count_logged(&r, "keygrabs ok");
	snprintf(keygrabs, sizeof keygrabs, "keygrabs %d,%d,%d %d:0\n",
		 XK_Insert, XK_Caps_Lock, XK_p, XK_F12);
	tell(&r, keygrabs);
	wait_count(h, &r, "keygrabs ok", before + 1);
	pause_ms(h, 600);
	menu_open(h, w, &menu);
	snprintf(line, sizeof line, "key 0 0 %d %d %d", XK_a, 'a', KEY_A + 8);
	before = count_logged(&r, line);
	snprintf(line, sizeof line, "key 1 0 %d %d %d", XK_a, 'a', KEY_A + 8);
	releases = count_logged(&r, line);
	snprintf(line, sizeof line, "key 0 0 %d %d %d", XK_a, 'a', KEY_A + 8);
	window_got(h, 0);
	tap(h, KEY_A);
	wait_count(h, &r, line, before + 1);
	CHECK(window_got(h, KEY_A), "watching took the key from the menu");
	snprintf(line, sizeof line, "key 1 0 %d %d %d", XK_a, 'a', KEY_A + 8);
	wait_count(h, &r, line, releases + 1);
	pause_ms(h, 100);
	CHECK(count_logged(&r, line) == releases + 1,
	      "the reader heard the release of A in a menu twice");
	pause_ms(h, 500);
	snprintf(line, sizeof line, "key 0 0 %d %d %d", XK_p, 'p', KEY_P + 8);
	before = count_logged(&r, line);
	window_got(h, 0);
	tap(h, KEY_P);
	CHECK(!window_got(h, KEY_P),
	      "a letter the reader registered reached the menu");
	wait_count(h, &r, line, before + 1);
	pause_ms(h, 600);
	/* A modifier pressed with the reader's modifier is taken, and still
	 * counts for the next key. */
	snprintf(line, sizeof line, "key 0 1 %d %d %d", XK_H, 'H', KEY_H + 8);
	before = count_logged(&r, line);
	harness_key(h, KEY_INSERT, true);
	harness_key(h, KEY_LEFTSHIFT, true);
	window_got(h, 0);
	tap(h, KEY_H);
	CHECK(!window_got(h, KEY_H), "Insert+Shift+H reached the menu");
	harness_key(h, KEY_LEFTSHIFT, false);
	harness_key(h, KEY_INSERT, false);
	wait_count(h, &r, line, before + 1);
	pause_ms(h, 600);
	snprintf(line, sizeof line, "key 0 0 %d %d %d", XK_h, 'h', KEY_H + 8);
	before = count_logged(&r, line);
	harness_key(h, KEY_INSERT, true);
	window_got(h, 0);
	tap(h, KEY_H);
	CHECK(!window_got(h, KEY_H),
	      "a key pressed with the reader's modifier reached the menu");
	harness_key(h, KEY_INSERT, false);
	pause_ms(h, 50);
	wait_count(h, &r, line, before + 1);
	CHECK(!window_got(h, KEY_INSERT),
	      "the release of the reader's modifier reached the menu");
	pause_ms(h, 600);
	tap(h, KEY_CAPSLOCK);
	CHECK(!window_got(h, KEY_CAPSLOCK) && !(h->mods_locked & LOCK_MASK),
	      "a lone press of the reader's Caps Lock locked in a menu (0x%x)",
	      h->mods_locked);
	pause_ms(h, 600);
	tap(h, KEY_CAPSLOCK);
	tap(h, KEY_CAPSLOCK);
	CHECK(h->mods_locked & LOCK_MASK,
	      "a second press of the reader's Caps Lock did not lock in a "
	      "menu");
	pause_ms(h, 600);
	tap(h, KEY_CAPSLOCK);
	tap(h, KEY_CAPSLOCK);
	CHECK(!(h->mods_locked & LOCK_MASK),
	      "Caps Lock did not unlock in a menu");
	/* A shortcut inhibitor on the menu keeps the keys for the menu. */
	inhibitor = zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(
		inhibit_manager, menu.surface, h->seat);
	harness_roundtrip(h);
	snprintf(line, sizeof line, "key 0 0 %d %d %d", XK_Insert, 0,
		 KEY_INSERT + 8);
	before = count_logged(&r, line);
	window_got(h, 0);
	tap(h, KEY_INSERT);
	CHECK(window_got(h, KEY_INSERT),
	      "Insert under the menu's shortcut inhibitor did not reach it");
	pause_ms(h, 100);
	CHECK(count_logged(&r, line) == before,
	      "the reader heard a key under the menu's shortcut inhibitor");
	zwp_keyboard_shortcuts_inhibitor_v1_destroy(inhibitor);
	harness_roundtrip(h);
	pause_ms(h, 600);
	/* A key taken in the menu and released after it closed is let go,
	 * reported once and kept from the window. */
	snprintf(line, sizeof line, "key 1 0 %d %d %d", XK_Insert, 0,
		 KEY_INSERT + 8);
	releases = count_logged(&r, line);
	harness_key(h, KEY_INSERT, true);
	menu_close(h, &menu);
	CHECK(h->keyboard_focus == w->surface,
	      "the window did not get focus back from the menu");
	window_got(h, 0);
	harness_key(h, KEY_INSERT, false);
	pause_ms(h, 100);
	CHECK(!window_got(h, KEY_INSERT),
	      "the release of a key taken in a menu reached the window");
	CHECK(count_logged(&r, line) == releases + 1,
	      "the reader heard the release of Insert %d times, not once",
	      count_logged(&r, line) - releases);
	pause_ms(h, 500);
	window_got(h, 0);
	tap(h, KEY_H);
	CHECK(window_got(h, KEY_H), "a key taken in a menu stayed held");

	before = count_logged(&r, "keygrabs ok");
	snprintf(keygrabs, sizeof keygrabs, "keygrabs %d,%d %d:0\n", XK_Insert,
		 XK_Caps_Lock, XK_F12);
	tell(&r, keygrabs);
	wait_count(h, &r, "keygrabs ok", before + 1);

	/* While locked the reader neither hears what is typed nor takes it,
	 * a letter it registered as a modifier included. */
	before = count_logged(&r, "keygrabs ok");
	snprintf(keygrabs, sizeof keygrabs, "keygrabs %d,%d,%d %d:0\n",
		 XK_Insert, XK_Caps_Lock, XK_p, XK_F12);
	tell(&r, keygrabs);
	wait_count(h, &r, "keygrabs ok", before + 1);
	pause_ms(h, 600);
	l = locker_new(h);
	locker_lock(l);
	CHECK(wait_locked(h, l), "the session did not lock");
	snprintf(line, sizeof line, "key 0 0 %d %d %d", XK_p, 'p', KEY_P + 8);
	before = count_logged(&r, line);
	snprintf(q_line, sizeof q_line, "key 0 0 %d %d %d", XK_q, 'q',
		 KEY_Q + 8);
	presses = count_logged(&r, q_line);
	tap(h, KEY_P);
	tap(h, KEY_Q);
	pause_ms(h, 300);
	CHECK(count_logged(&r, line) == before &&
		      count_logged(&r, q_line) == presses,
	      "the reader heard keys typed while locked");
	unlock(h, l);
	pause_ms(h, 100);
	before = count_logged(&r, "keygrabs ok");
	snprintf(keygrabs, sizeof keygrabs, "keygrabs %d,%d %d:0\n", XK_Insert,
		 XK_Caps_Lock, XK_F12);
	tell(&r, keygrabs);
	wait_count(h, &r, "keygrabs ok", before + 1);

	stop_reader(&r);
	pause_ms(h, 300);
	harness_key(h, KEY_INSERT, true);
	window_got(h, 0);
	tap(h, KEY_H);
	CHECK(window_got(h, KEY_H), "the reader's grabs outlived it");
	harness_key(h, KEY_INSERT, false);
	pause_ms(h, 50);
	tap(h, KEY_F12);
	CHECK(window_got(h, KEY_F12),
	      "the reader's keystroke grab outlived it");

	r = start_reader(argv[2], "reader");
	wait_logged(h, &r, "watch ok");
	tell(&r, "grab\n");
	wait_logged(h, &r, "grab ok");
	kill(r.pid, SIGSTOP);
	tap(h, KEY_B);
	CHECK(!window_got(h, KEY_B), "a full grab let a key reach the window");
	reader_key(h);
	CHECK(!reader_on(h),
	      "the screen-reader key did not turn off a hung reader");
	tap(h, KEY_C);
	CHECK(window_got(h, KEY_C),
	      "a hung reader kept its full grab after it was turned off");
	kill(r.pid, SIGKILL);
	waitpid(r.pid, NULL, 0);
	close(r.commands);
	reader_pid = 0;

	other = harness_window_create(h, 300, 200, "other");
	harness_wait_frame(h, other->surface);
	CHECK(h->keyboard_focus == other->surface,
	      "the new window is not focused");
	was_on = reader_on(h);
	harness_key(h, KEY_LEFTALT, true);
	tap(h, KEY_TAB);
	CHECK(h->keyboard_focus == other->surface,
	      "Alt+Tab switched before Alt was released");
	harness_key(h, KEY_LEFTMETA, true);
	tap(h, KEY_S);
	harness_key(h, KEY_LEFTMETA, false);
	CHECK(h->keyboard_focus == other->surface,
	      "the switcher ended on the screen-reader key");
	CHECK(reader_on(h) != was_on,
	      "the screen-reader key did not act in the window switcher");
	harness_key(h, KEY_LEFTALT, false);
	pause_ms(h, 100);
	CHECK(h->keyboard_focus == w->surface,
	      "the window switcher did not stay open through the key");

	harness_window_destroy(other);
	zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(inhibit_manager);
	harness_window_destroy(w);
	CHECK(harness_stop(h) == 0, "polo did not stop cleanly");
	kill(bus_pid, SIGTERM);
	waitpid(bus_pid, NULL, 0);
	bus_pid = 0;
	return 0;
}
