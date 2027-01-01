/*
 * nfc_test.c -- a small test of /dev/darwin-nfc (sys/board/nfc.h): INFO, WAIT for a card, print its identity, RELEASE.
 * Usage: nfc_test [SECONDS]   (default 20)
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "../../../bsd/sys/board/nfc.h"

int
main(int argc, char **argv)
{
	struct darwin_nfc_info info;
	struct darwin_nfc_wait wait;
	int fd, seconds = argc > 1 ? atoi(argv[1]) : 20;

	fd = open("/dev/darwin-nfc", O_RDWR);
	if (fd < 0) {
		printf("nfc_test: open /dev/darwin-nfc: %s\n", strerror(errno));
		return 1;
	}
	memset(&info, 0, sizeof(info));
	if (ioctl(fd, DARWIN_NFC_INFO, &info) == 0) {
		printf("nfc_test: chip type %#x, ROM %#x, firmware %02x.%02x, NCI %#x, manufacturer %#x, ready %u, cards %u\n",
		    info.chip_type, info.rom_version, info.firmware_major, info.firmware_minor, info.nci_version,
		    info.manufacturer, info.ready, info.cards_activated);
	} else {
		printf("nfc_test: INFO: %s\n", strerror(errno));
	}
	memset(&wait, 0, sizeof(wait));
	wait.timeout_ms = (uint32_t)seconds * 1000;
	wait.techs = 0;
	printf("nfc_test: waiting up to %d s for a card...\n", seconds);
	fflush(stdout);
	if (ioctl(fd, DARWIN_NFC_WAIT, &wait) == 0) {
		printf("nfc_test: CARD tech %#x protocol %#x interface %#x bit_rate %u id %u bytes:",
		    wait.card.tech, wait.card.protocol, wait.card.interface, wait.card.bit_rate, wait.card.id_length);
		for (unsigned i = 0; i < wait.card.id_length && i < sizeof(wait.card.id); i++) {
			printf(" %02x", wait.card.id[i]);
		}
		printf("; sens_res %04x sel_res %02x params %u bytes\n", wait.card.sens_res, wait.card.sel_res,
		    wait.card.params_length);
	} else {
		printf("nfc_test: WAIT: %s\n", strerror(errno));
	}
	(void)ioctl(fd, DARWIN_NFC_RELEASE, 0);
	close(fd);
	return 0;
}
