/* gnss_kick: hands the bundled fresh XTRA file to kern.darwin.gnss_xtra and starts a GNSS session
 * through kern.darwin.gnss_run, retrying until the modem's location service is there. */
#include "mini.h"

static unsigned char xtra[256 * 1024];

int
main(int argc, char **argv, char **envp)
{
	int fd, one = 1;
	ssize_t got;
	size_t total = 0;
	int rc = -1;

	(void)argc;
	(void)argv;
	(void)envp;
	fd = open("/darwin/etc/xtra3.bin", O_RDONLY, 0);
	if (fd >= 0) {
		for (;;) {
			got = read(fd, xtra + total, sizeof(xtra) - total);
			if (got <= 0) break;
			total += (size_t)got;
		}
		close(fd);
	}
	printf("gnss_kick: bundled XTRA file read: %d bytes (fd ok=%d)\n", (int)total, fd >= 0);

	for (int i = 0; i < 120; i++) {
		rc = sysctlbyname("kern.darwin.gnss_run", NULL, NULL, &one, sizeof(one));
		if (rc == 0) {
			printf("gnss_kick: kern.darwin.gnss_run set to 1\n");
			break;
		}
		usleep(1000000);
	}
	if (rc != 0) {
		printf("gnss_kick: gnss_run write failed errno=%d\n", errno);
	}
	if (total > 0) {
		for (int i = 0; i < 120; i++) {
			rc = sysctlbyname("kern.darwin.gnss_xtra", NULL, NULL, xtra, total);
			if (rc == 0) {
				printf("gnss_kick: XTRA file of %d bytes accepted by kernel\n", (int)total);
				return 0;
			}
			if (i < 3 || i % 15 == 0) {
				printf("gnss_kick: gnss_xtra write try %d: errno=%d (retrying)\n", i, errno);
			}
			usleep(1000000);
		}
		printf("gnss_kick: gnss_xtra never took the file, last errno=%d\n", errno);
		return 1;
	}
	return 0;
}
