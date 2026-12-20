#include <stdio.h>
#include <stdlib.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int
run_fetch(void)
{
	pid_t p = fork();
	int st = 0;
	if (p < 0) return -1;
	if (p == 0) {
		execl("/redwood/bin/xtra_fetch", "xtra_fetch", (char *)NULL);
		execl("/hakios/bin/xtra_fetch", "xtra_fetch", (char *)NULL);
		_exit(127);
	}
	if (waitpid(p, &st, 0) != p) return -1;
	return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

int
main(void)
{
	int v = 0;
	size_t n = sizeof(v);
	int delay = 5, attempts = 6;
	if (sysctlbyname("kern.hakios.gnss_xtra", &v, &n, NULL, 0) != 0 || v != 1) return 0;
	const char *ds = getenv("XTRA_RETRY_DELAY");
	const char *as = getenv("XTRA_MAX_ATTEMPTS");
	if (ds) delay = atoi(ds);
	if (as) attempts = atoi(as);
	if (delay <= 0 || delay > 60) delay = 5;
	if (attempts <= 0 || attempts > 30) attempts = 6;
	for (int i = 0; i < attempts; i++) {
		if (run_fetch() == 0) return 0;
		if (i + 1 < attempts) sleep((unsigned)delay);
	}
	return 0;
}
