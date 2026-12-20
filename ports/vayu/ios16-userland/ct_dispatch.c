#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static int
want_ctshim(void)
{
	char buf[4096] = "";
	size_t sz = sizeof(buf) - 1;
	if (sysctlbyname("kern.bootargs", buf, &sz, NULL, 0) != 0) return 0;
	buf[sz < sizeof(buf) ? sz : sizeof(buf) - 1] = 0;
	const char *p = strstr(buf, "vayu_ctshim=");
	return p != NULL && (p == buf || p[-1] == ' ') && p[12] >= '1' && p[12] <= '9';
}

int
main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	if (want_ctshim()) {
		char *const args[] = { "/redwood/bin/ctshimd", NULL };
		fprintf(stderr, "ct_dispatch: vayu_ctshim=1 -> exec /redwood/bin/ctshimd (uid=%u)\n", (unsigned)getuid());
		execv(args[0], args);
		perror("ct_dispatch: exec ctshimd");
		return 1;
	}
	/* Default 0: preserve exact stock CommCenter behavior under _wireless (uid/gid 25). */
	(void)setgid(25);
	(void)setuid(25);
	char *const args[] = { "/System/Library/Frameworks/CoreTelephony.framework/Support/CommCenter", NULL };
	execv(args[0], args);
	perror("ct_dispatch: exec CommCenter");
	return 1;
}
