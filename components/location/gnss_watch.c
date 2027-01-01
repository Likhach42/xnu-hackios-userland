#include "mini.h"

static char line[1024];
static char tail[8192];

static void
dump_tail(const char *path, size_t cap)
{
	int fd = open(path, O_RDONLY, 0);
	ssize_t n;
	off_t sz;

	if (fd < 0) {
		printf("gnss_watch: %s: not readable (errno %d)\n", path, errno);
		return;
	}
	sz = lseek(fd, 0, SEEK_END);
	(void)lseek(fd, sz > (off_t)cap ? sz - (off_t)cap : 0, SEEK_SET);
	n = read(fd, tail, cap);
	close(fd);
	if (n < 0) n = 0;
	printf("gnss_watch: --- %s (last %d bytes) ---\n", path, (int)n);
	if (n > 0) write(1, tail, (size_t)n);
	printf("\ngnss_watch: --- end %s ---\n", path);
}

static void
run_bbcap(void)
{
	pid_t pid = fork();
	if (pid == 0) {
		char *a[] = { (char *)"/darwin/bin/bbcap", NULL };
		char *e[] = { (char *)"PATH=/usr/bin:/bin:/usr/sbin:/sbin", NULL };
		execve(a[0], a, e);
		printf("gnss_watch: execve bbcap failed errno=%d\n", errno);
		_exit(1);
	}
	if (pid > 0) {
		int st = 0;
		pid_t r = wait4(pid, &st, 0, NULL);
		printf("gnss_watch: bbcap pid %d finished r=%d status %#x\n", (int)pid, (int)r, st);
	}
}

int
main(int argc, char **argv, char **envp)
{
	(void)argc;
	(void)argv;
	(void)envp;

	for (int i = 0; i < 36; i++) {
		size_t n = sizeof(line) - 1;
		int rc;

		if (i == 2 || i == 16) run_bbcap();

		memset(line, 0, sizeof(line));
		rc = sysctlbyname("kern.darwin.gnss_state", line, &n, NULL, 0);
		if (rc == 0) {
			size_t len = n < sizeof(line) - 1 ? n : sizeof(line) - 1;
			line[len] = 0;
			printf("gnss_state[%d]: %s\n", i, line);
		} else {
			printf("gnss_state[%d]: read failed errno=%d\n", i, errno);
		}
		if (i == 8 || i == 20) {
			dump_tail("/private/var/root/darwin_locationd.log", 4096);
			dump_tail("/var/tmp/gnss_feed.log", 2048);
		}
		usleep(5000000);
	}
	return 0;
}
