// SPDX-License-Identifier: BSD-2-Clause
#include "qsee_supplicant.h"
#include "notify.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static volatile sig_atomic_t stopping;
static void stop_handler(int signal_number) { (void)signal_number; stopping = 1; }
static void ready_handler(void *data)
{
	unsigned int *delay = data;

	*delay = 1;
	if (qs_notify("READY=1\nSTATUS=Listener services registered") < 0)
		fprintf(stderr, "event=notify_error errno=%d message=\"%s\"\n",
			errno, strerror(errno));
}

/* mkdir -p for a path made of "/"-separated parts, mode 0700. */
static int mkdirs(char *path)
{
	for (char *p = path + 1; *p; p++) {
		if (*p != '/') continue;
		*p = 0;
		if (mkdir(path, 0700) && errno != EEXIST) { *p = '/'; return -1; }
		*p = '/';
	}
	return mkdir(path, 0700) && errno != EEXIST ? -1 : 0;
}

/*
 * --seed SRC REL: copy each regular file of directory SRC to STATE/REL unless
 * it is there already. This gives the TA its own copy of read-only data (the
 * factory calibration) that it may later rewrite, without touching SRC.
 */
static void seed(const char *state, const char *src, const char *rel)
{
	char dst[PATH_MAX], from[PATH_MAX], to[PATH_MAX], buf[65536];
	struct dirent *de;
	DIR *dir = opendir(src);

	if (!dir) {
		fprintf(stderr, "event=seed_error src=%s errno=%d\n", src, errno);
		return;
	}
	snprintf(dst, sizeof(dst), "%s/%s", state, rel);
	if (mkdirs(dst)) fprintf(stderr, "event=seed_error dst=%s errno=%d\n", dst, errno);
	while ((de = readdir(dir))) {
		struct stat st;
		int in, out;
		ssize_t n;

		snprintf(from, sizeof(from), "%s/%s", src, de->d_name);
		if (stat(from, &st) || !S_ISREG(st.st_mode)) continue;
		snprintf(to, sizeof(to), "%s/%s", dst, de->d_name);
		out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		if (out < 0) continue; /* there already: the TA's copy wins */
		in = open(from, O_RDONLY | O_CLOEXEC);
		while (in >= 0 && (n = read(in, buf, sizeof(buf))) > 0)
			if (write(out, buf, n) != n) { n = -1; break; }
		if (in < 0 || n < 0 || fsync(out)) {
			fprintf(stderr, "event=seed_error file=%s errno=%d\n", to, errno);
			unlink(to);
		} else {
			fprintf(stderr, "event=seeded file=%s/%s\n", rel, de->d_name);
		}
		if (in >= 0) close(in);
		close(out);
	}
	closedir(dir);
}

int main(int argc, char **argv)
{
	const char *state = "/var/lib/qsee-supplicant"; struct qs_store store = { .root_fd = -1 };
	unsigned int delay = 1;
	int i;

	for (i = 1; i < argc; i++)
		if (i + 1 < argc && !strcmp(argv[i], "--state-dir")) state = argv[++i];
		else if (i + 2 < argc && !strcmp(argv[i], "--seed")) i += 2;
		else { fprintf(stderr, "usage: %s [--state-dir PATH] [--seed SRC REL]...\n", argv[0]); return 2; }
	umask(0077);
	for (i = 1; i < argc; i++)
		if (!strcmp(argv[i], "--seed")) { seed(state, argv[i + 1], argv[i + 2]); i += 2; }
		else if (!strcmp(argv[i], "--state-dir")) i++;
	if (qs_store_open(&store, state, 0600, 0700)) { perror("state directory"); return 1; }
	{
		struct sigaction action = { .sa_handler = stop_handler };
		sigemptyset(&action.sa_mask);
		/* No SA_RESTART: a signal must interrupt the blocking receive ioctl. */
		sigaction(SIGINT, &action, NULL);
		sigaction(SIGTERM, &action, NULL);
	}
	while (!stopping) {
		fprintf(stderr, "event=transport_start transport=%s state=%s\n", qs_qseecom_transport.name, state);
		if (!qs_qseecom_transport.serve(&store, qs_builtin_services,
					 qs_builtin_service_count, &stopping,
					 ready_handler, &delay)) break;
		fprintf(stderr, "event=transport_error transport=%s errno=%d message=\"%s\" retry=%u\n",
			qs_qseecom_transport.name, errno, strerror(errno), delay);
		for (unsigned int i = 0; i < delay && !stopping; i++) sleep(1);
		if (delay < 30) delay *= 2;
	}
	qs_store_close(&store);
	fprintf(stderr, "event=shutdown\n"); return 0;
}
