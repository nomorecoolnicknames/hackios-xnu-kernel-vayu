#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: vayu_respawn <procname> ...\n");
        return 2;
    }
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t sz = 0;
    if (sysctl(mib, 4, NULL, &sz, NULL, 0) != 0 || sz == 0) return 1;
    struct kinfo_proc *procs = (struct kinfo_proc *)malloc(sz + 4096);
    if (!procs) return 1;
    sz += 4096;
    if (sysctl(mib, 4, procs, &sz, NULL, 0) != 0) { free(procs); return 1; }
    int count = (int)(sz / sizeof(struct kinfo_proc));
    int killed = 0;
    for (int i = 0; i < count; i++) {
        pid_t pid = procs[i].kp_proc.p_pid;
        const char *name = procs[i].kp_proc.p_comm;
        if (pid <= 1) continue;
        for (int a = 1; a < argc; a++) {
            if (strncmp(name, argv[a], MAXCOMLEN) == 0) {
                int rc = kill(pid, SIGKILL);
                printf("vayu_respawn: kill(%d, %s) -> %d\n", (int)pid, name, rc);
                if (rc == 0) killed++;
            }
        }
    }
    free(procs);
    printf("vayu_respawn: killed %d process(es)\n", killed);
    return 0;
}
