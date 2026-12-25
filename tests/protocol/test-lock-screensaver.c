/*
 * Copyright 2026 Emanuel Helms
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * argv[2]: fake-shell-ui. On a private session bus, this program is
 * mate-screensaver: like it, it never replies to Lock and locks, or
 * refuses to, while it handles the call. A lock request that the screen
 * saver carried out shows no OSD; one it refused shows that the screen is
 * not locked.
 */
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <linux/input.h>

#include "harness.h"

#define NOT_ANSWERED                                                           \
	"show_osd 3 none dialog-warning-symbolic The screen may not be "       \
	"locked: the screen saver did not answer. -1"
#define REFUSED                                                                \
	"show_osd 3 none dialog-warning-symbolic The screen is not locked: "   \
	"the screen saver did not lock it. -1"

static char log_path[300];
static char saver_log[310];
static pid_t bus_pid;
static pid_t saver_pid;

static void
cleanup(void)
{
	if (saver_pid > 0)
		kill(saver_pid, SIGKILL);
	if (bus_pid > 0)
		kill(bus_pid, SIGTERM);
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

static int
count_lines(const char *path, const char *text)
{
	FILE *log = fopen(path, "r");
	char line[512];
	int n = 0;

	if (!log)
		return 0;
	while (fgets(line, sizeof line, log)) {
		line[strcspn(line, "\n")] = '\0';
		n += strcmp(line, text) == 0;
	}
	fclose(log);
	return n;
}

static bool
wait_lines(struct harness *h, const char *path, const char *text, int count)
{
	for (int i = 0; i < 300 && count_lines(path, text) < count; i++)
		pause_ms(h, 20);
	return count_lines(path, text) >= count;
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
	if (n == 0) {
		int status;

		if (waitpid(bus_pid, &status, 0) == bus_pid &&
		    WIFEXITED(status) && WEXITSTATUS(status) == 127) {
			bus_pid = 0;
			printf("no dbus-daemon, skipping\n");
			exit(77);
		}
	}
	CHECK(strchr(address, '\n'), "dbus-daemon gave no address");
	*strchr(address, '\n') = '\0';
	setenv("DBUS_SESSION_BUS_ADDRESS", address, 1);
}

/* ---- mate-screensaver's side of org.mate.ScreenSaver --------------------- */

static bool active;
static int locks;

static void
saver_line(const char *line)
{
	FILE *file = fopen(saver_log, "a");

	if (file) {
		fprintf(file, "%s\n", line);
		fclose(file);
	}
}

static void
saver_method_call(GDBusConnection *connection, const char *sender,
		  const char *path, const char *interface, const char *method,
		  GVariant *parameters, GDBusMethodInvocation *invocation,
		  gpointer data)
{
	if (strcmp(method, "Lock") == 0) {
		/* The first Lock locks. The second one, after the test's
		 * user has unlocked, is refused, as with locking disabled by
		 * the administrator. No reply either way. */
		active = ++locks == 1;
		saver_line(active ? "locked" : "refused");
		g_object_unref(invocation);
		return;
	}
	g_dbus_method_invocation_return_value(invocation,
					      g_variant_new("(b)", active));
}

static const GDBusInterfaceVTable saver_vtable = { saver_method_call };

static void
saver_bus_acquired(GDBusConnection *connection, const char *name, gpointer data)
{
	GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(
		"<node><interface name='org.mate.ScreenSaver'>"
		"<method name='Lock'/>"
		"<method name='GetActive'><arg type='b' direction='out'/>"
		"</method></interface></node>",
		NULL);

	g_dbus_connection_set_exit_on_close(connection, FALSE);
	g_dbus_connection_register_object(connection, "/org/mate/ScreenSaver",
					  info->interfaces[0], &saver_vtable,
					  NULL, NULL, NULL);
}

static void
saver_name_acquired(GDBusConnection *connection, const char *name,
		    gpointer data)
{
	saver_line("ready");
}

static void
start_saver(void)
{
	saver_pid = fork();
	if (saver_pid == 0) {
		g_bus_own_name(G_BUS_TYPE_SESSION, "org.mate.ScreenSaver",
			       G_BUS_NAME_OWNER_FLAGS_NONE, saver_bus_acquired,
			       saver_name_acquired, NULL, NULL, NULL);
		g_main_loop_run(g_main_loop_new(NULL, FALSE));
		_exit(0);
	}
}

static void
lock_key(struct harness *h)
{
	harness_key(h, KEY_SCREENLOCK, true);
	harness_key(h, KEY_SCREENLOCK, false);
}

int
main(int argc, char **argv)
{
	const char *tmp = getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp";
	int fd;

	snprintf(log_path, sizeof log_path, "%s/polo-lock-saver-XXXXXX", tmp);
	fd = mkstemp(log_path);
	CHECK(fd >= 0, "mkstemp: %s", strerror(errno));
	close(fd);
	snprintf(saver_log, sizeof saver_log, "%s.saver", log_path);
	close(open(saver_log, O_CREAT | O_WRONLY | O_TRUNC, 0600));
	setenv("FAKE_SHELL_UI_LOG", log_path, 1);
	setenv("POLO_SHELL_UI", argv[2], 1);
	setenv("LANGUAGE", "C", 1);
	atexit(cleanup);
	start_bus();
	start_saver();

	struct harness *h = harness_start(argc, argv);

	for (int i = 0; i < 300 && h->shell_ui_binds == 0; i++)
		pause_ms(h, 10);
	CHECK(h->shell_ui_binds == 1, "fake-shell-ui did not bind");
	CHECK(wait_lines(h, saver_log, "ready", 1),
	      "the screen saver did not take its name");

	/* Locked: no OSD, also after the 5 s a reply to Lock was awaited. */
	lock_key(h);
	CHECK(wait_lines(h, saver_log, "locked", 1), "no Lock call");
	pause_ms(h, 6000);
	CHECK(count_lines(log_path, NOT_ANSWERED) == 0,
	      "a lock the screen saver carried out was announced as "
	      "possibly not locked");
	CHECK(count_lines(log_path, REFUSED) == 0,
	      "a lock the screen saver carried out was announced as refused");

	/* Refused: the screen is not locked, and Polo says so at once. */
	lock_key(h);
	CHECK(wait_lines(h, saver_log, "refused", 1), "no second Lock call");
	CHECK(wait_lines(h, log_path, REFUSED, 1),
	      "a refused lock showed no OSD");
	CHECK(count_lines(log_path, NOT_ANSWERED) == 0,
	      "a refused lock was taken for no answer");

	CHECK(harness_stop(h) == 0, "polo did not stop cleanly");
	unlink(log_path);
	unlink(saver_log);
	return 0;
}
