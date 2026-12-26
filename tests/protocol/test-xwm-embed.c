/*
 * Copyright 2026 Emanuel Helms
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * A window that is reparented into an embedder's window while its resize
 * request is on its way to the window manager: the window manager must not
 * tell it a size it does not have. An embedder that believes the synthetic
 * event does not resize the window any more, and the embedded window stays
 * at its first size.
 *
 * argv[2]: x-embed
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "harness.h"

static char log_path[64];

static void
pause_ms(struct harness *h, int msec)
{
	struct timespec tick = { 0, 10 * 1000000L };

	for (int i = 0; i < msec / 10; i++) {
		harness_roundtrip(h);
		nanosleep(&tick, NULL);
	}
}

static bool
log_has(const char *line)
{
	char text[4096];
	FILE *file = fopen(log_path, "r");
	size_t n;

	if (!file)
		return false;
	n = fread(text, 1, sizeof text - 1, file);
	fclose(file);
	text[n] = '\0';
	return strstr(text, line) != NULL;
}

static int
x_display(struct harness *h)
{
	for (int display = 0; display < 64; display++) {
		char path[64];
		int pid = 0;
		FILE *file;

		snprintf(path, sizeof path, "/tmp/.X%d-lock", display);
		file = fopen(path, "r");
		if (!file)
			continue;
		if (fscanf(file, "%d", &pid) != 1)
			pid = 0;
		fclose(file);
		if (pid == h->pid)
			return display;
	}
	return -1;
}

static void
find_xauth(struct harness *h, char *path, size_t size)
{
	char command[512];
	FILE *pipe;

	snprintf(command, sizeof command, "ls %s/xauth_polo-* 2>/dev/null",
		 h->runtime_dir);
	pipe = popen(command, "r");
	CHECK(pipe && fgets(path, size, pipe), "no xauth_polo file in %s",
	      h->runtime_dir);
	pclose(pipe);
	path[strcspn(path, "\n")] = '\0';
}

int
main(int argc, char **argv)
{
	char xauth[512];
	struct harness *h;
	pid_t client;
	int display, status = -1;

	CHECK(argc >= 3, "usage: %s POLO X-EMBED", argv[0]);
	if (system("command -v Xwayland >/dev/null") != 0)
		return 77;
	setenv("POLO_XWAYLAND", "lazy", 1);
	h = harness_start(argc, argv);
	/* Time for Polo to take its X display. */
	pause_ms(h, 200);
	display = x_display(h);
	CHECK(display >= 0, "Polo did not take an X display");
	find_xauth(h, xauth, sizeof xauth);
	snprintf(log_path, sizeof log_path, "/tmp/polo-xwm-embed-XXXXXX");
	close(mkstemp(log_path));

	client = fork();
	if (client == 0) {
		char name[16];

		snprintf(name, sizeof name, ":%d", display);
		setenv("DISPLAY", name, 1);
		setenv("XAUTHORITY", xauth, 1);
		execl(argv[2], argv[2], log_path, NULL);
		_exit(127);
	}
	for (int i = 0; i < 1000 && waitpid(client, &status, WNOHANG) == 0; i++)
		pause_ms(h, 10);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
	      "x-embed did not finish (status 0x%x)", status);

	CHECK(log_has("request\n"),
	      "the window manager did not answer the resize request");
	CHECK(log_has("size 1x1\n"),
	      "the embedder did not keep the window at 1x1");
	CHECK(!log_has("synthetic"),
	      "the window manager told the 1x1 window another size");

	unlink(log_path);
	CHECK(harness_stop(h) == 0, "polo did not stop cleanly");
	return 0;
}
