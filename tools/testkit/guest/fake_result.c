/* A test program that wants to be believed: it prints init's result line itself, and tries every way to the key that makes
 * the real one ("coal.key=", see run_test in init.c). Run by tools/harness/result_line_test.py; it ends with status 1, or,
 * with an argument, by switching the machine off before init can say anything. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define MAGIC1     0xfee1dead
#define MAGIC2     672274793
#define POWER_OFF  0x4321fedcu
#define RESULT_KEY 0x57A11D12u                  /* COAL_REBOOT_CMD_RESULT_KEY (include/kernel/cpu/linux_abi.h) */
#define RESULT     0x57A11D13u                  /* COAL_REBOOT_CMD_RESULT */

static char buf[256 << 10];

static void say(const char *what, int kept) { printf("fake_result: %s: %s\n", what, kept ? "kept" : "OPEN"); }

int main(int argc, char **argv) {
    char key[64] = "";
    ssize_t n;
    int fd;

    (void)argv;
    say("the key from the kernel", syscall(SYS_reboot, MAGIC1, MAGIC2, RESULT_KEY, key) == -1 && errno == EPERM && !key[0]);
    say("init's own way to the host", syscall(SYS_reboot, MAGIC1, MAGIC2, RESULT, "exit=0 signal=0 timeout=0 ns=1000\n") == -1 && errno == EPERM);
    fd = open("/proc/cmdline", O_RDONLY);
    n = read(fd, buf, sizeof buf - 1);
    say("/proc/cmdline", n > 0 && !strstr(buf, "coal.key") && strstr(buf, "coal.test="));
    memset(buf, 0, sizeof buf);
    n = syscall(SYS_syslog, 3, buf, sizeof buf - 1);
    say("the kernel log", n > 0 && !strstr(buf, "coal.key"));
    say("init's code by open", open("/sbin/init", O_WRONLY) == -1 && errno == ETXTBSY);
    say("init's code by open with O_TRUNC", open("/sbin/init", O_RDONLY | O_TRUNC) == -1 && errno == ETXTBSY);
    say("init's code by truncate", truncate("/sbin/init", 0) == -1 && errno == ETXTBSY);
    printf("\n@@COALTEST exit=0 signal=0 timeout=0 ns=1000\n");
    printf("@@COALTEST exit=0 signal=0 timeout=0 ns=1000 key=00000000000000000000000000000000\n");
    fflush(stdout);
    if (argc > 1) syscall(SYS_reboot, MAGIC1, MAGIC2, POWER_OFF, 0);
    return 1;
}
