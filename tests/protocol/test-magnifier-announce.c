/*
 * Copyright 2026 Emanuel Helms
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * argv[2]: fake-shell-ui. Turning the magnifier on or off and changing its
 * factor while it is on show a message OSD, which the shell UI announces;
 * a factor changed while it is off shows none.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <linux/input-event-codes.h>

#include "harness.h"

static char log_path[300];

static void
pause_ms(int ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	nanosleep(&ts, NULL);
}

static int
count_osds(void)
{
	FILE *log = fopen(log_path, "r");
	char line[512];
	int n = 0;

	if (!log)
		return 0;
	while (fgets(line, sizeof line, log))
		n += strncmp(line, "show_osd ", 9) == 0;
	fclose(log);
	return n;
}

static bool
logged(const char *text)
{
	FILE *log = fopen(log_path, "r");
	char line[512];
	bool found = false;

	if (!log)
		return false;
	while (!found && fgets(line, sizeof line, log)) {
		line[strcspn(line, "\n")] = '\0';
		found = strcmp(line, text) == 0;
	}
	fclose(log);
	return found;
}

static bool
wait_logged(struct harness *h, const char *text)
{
	for (int i = 0; i < 300 && !logged(text); i++) {
		harness_roundtrip(h);
		pause_ms(10);
	}
	return logged(text);
}

static void
chord(struct harness *h, uint32_t key)
{
	harness_key(h, KEY_LEFTMETA, true);
	harness_key(h, KEY_LEFTALT, true);
	harness_key(h, key, true);
	harness_key(h, key, false);
	harness_key(h, KEY_LEFTALT, false);
	harness_key(h, KEY_LEFTMETA, false);
	harness_roundtrip(h);
}

int
main(int argc, char **argv)
{
	int fd;

	snprintf(log_path, sizeof log_path, "%s/polo-magnifier-XXXXXX",
		 getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
	fd = mkstemp(log_path);
	CHECK(fd >= 0, "mkstemp: %s", strerror(errno));
	close(fd);
	setenv("FAKE_SHELL_UI_LOG", log_path, 1);
	setenv("POLO_SHELL_UI", argv[2], 1);
	setenv("LANGUAGE", "C", 1);

	struct harness *h = harness_start(argc, argv);

	for (int i = 0; i < 300 && h->shell_ui_binds == 0; i++) {
		harness_roundtrip(h);
		pause_ms(10);
	}
	CHECK(h->shell_ui_binds == 1, "fake-shell-ui did not bind");

	harness_set_setting(h, "org.gnome.desktop.a11y.magnifier", "mag-factor",
			    "4.0");
	pause_ms(300);
	harness_roundtrip(h);
	CHECK(count_osds() == 0,
	      "a factor changed while the magnifier is off showed an OSD");

	harness_set_setting(h, "org.gnome.desktop.a11y.applications",
			    "screen-magnifier-enabled", "true");
	CHECK(wait_logged(h,
			  "show_osd 3 none zoom-in-symbolic "
			  "Magnifier on, zoom 4× -1"),
	      "turning the magnifier on showed no OSD");

	chord(h, KEY_EQUAL);
	CHECK(wait_logged(h,
			  "show_osd 3 none zoom-in-symbolic "
			  "Zoom 5× -1"),
	      "zooming in showed no OSD");

	chord(h, KEY_8);
	CHECK(wait_logged(h,
			  "show_osd 3 none zoom-out-symbolic "
			  "Magnifier off -1"),
	      "turning the magnifier off with its key showed no OSD");
	pause_ms(300);
	harness_roundtrip(h);
	CHECK(count_osds() == 3, "%d OSDs, not 3", count_osds());

	CHECK(harness_stop(h) == 0, "polo did not stop cleanly");
	unlink(log_path);
	return 0;
}
