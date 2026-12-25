/*
 * Copyright 2026 Emanuel Helms
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * argv[2]: fake-shell-ui. A lock request that finds no locker, and a
 * locker that goes away, show a message OSD, which the shell UI announces
 * to the screen reader: neither is otherwise heard.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <linux/input.h>

#include "harness.h"
#include "locker.h"

static char log_path[300];

static void
pause_ms(int ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	nanosleep(&ts, NULL);
}

static int
count_logged(const char *text)
{
	FILE *log = fopen(log_path, "r");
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
wait_logged(struct harness *h, const char *text)
{
	for (int i = 0; i < 300 && count_logged(text) == 0; i++) {
		harness_roundtrip(h);
		pause_ms(10);
	}
	return count_logged(text) > 0;
}

int
main(int argc, char **argv)
{
	int fd;

	snprintf(log_path, sizeof log_path, "%s/polo-lock-feedback-XXXXXX",
		 getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
	fd = mkstemp(log_path);
	CHECK(fd >= 0, "mkstemp: %s", strerror(errno));
	close(fd);
	setenv("FAKE_SHELL_UI_LOG", log_path, 1);
	setenv("POLO_SHELL_UI", argv[2], 1);
	setenv("LANGUAGE", "C", 1);
	/* No session bus, so no mate-screensaver. */
	setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent/polo-bus",
	       1);

	struct harness *h = harness_start(argc, argv);

	for (int i = 0; i < 300 && h->shell_ui_binds == 0; i++) {
		harness_roundtrip(h);
		pause_ms(10);
	}
	CHECK(h->shell_ui_binds == 1, "fake-shell-ui did not bind");

	harness_set_setting(h, "org.mate.polo.session", "locker-command", "''");
	harness_key(h, KEY_SCREENLOCK, true);
	harness_key(h, KEY_SCREENLOCK, false);
	CHECK(wait_logged(h,
			  "show_osd 3 none dialog-warning-symbolic The "
			  "screen is not locked: no screen locker could "
			  "be started. -1"),
	      "a lock request without a locker showed no OSD");
	CHECK(strcmp(state(h), "unlocked") == 0, "locked without a locker");

	struct locker *l = locker_new(h);

	locker_lock(l);
	CHECK(wait_locked(h, l), "the session did not lock");
	locker_free(l);
	CHECK(wait_state(h, NULL, "abandoned"), "the killed locker unlocked");
	CHECK(wait_logged(h,
			  "show_osd 3 none dialog-warning-symbolic The "
			  "screen locker stopped. -1"),
	      "a locker that went away showed no OSD");

	l = locker_new(h);
	locker_lock(l);
	CHECK(wait_locked(h, l), "no locked event for cleanup");
	unlock(h, l);
	CHECK(count_logged("show_osd 3 none dialog-warning-symbolic The "
			   "screen locker stopped. -1") == 1,
	      "the OSD for the stopped locker came more than once");

	CHECK(harness_stop(h) == 0, "polo did not stop cleanly");
	unlink(log_path);
	return 0;
}
