/* host CLI around adhoc_sign.c: sign PATH IDENT [ENTS] or ents PATH */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "adhoc_sign.h"

static char *
read_file(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	char *b;
	long n;

	if (!f) return NULL;
	fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
	b = malloc((size_t)n + 1);
	if (!b) { fclose(f); return NULL; }
	*len = fread(b, 1, (size_t)n, f);
	fclose(f);
	return b;
}

int main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "ents") == 0) {
		size_t len = 0;
		char *e = adhoc_entitlements(argv[2], &len);
		if (!e) return 1;
		fwrite(e, 1, len, stdout);
		free(e);
		return 0;
	}
	if ((argc == 4 || argc == 5) && strcmp(argv[1], "sign") == 0) {
		char err[256] = "";
		char *ents = NULL;
		size_t len = 0;
		if (argc == 5) {
			ents = read_file(argv[4], &len);
			if (!ents) { perror(argv[4]); return 1; }
		}
		if (adhoc_sign(argv[2], argv[3], ents, len, err, sizeof(err)) != 0) {
			fprintf(stderr, "adhoc_cli: %s: %s\n", argv[2], err);
			free(ents);
			return 1;
		}
		free(ents);
		return 0;
	}
	fprintf(stderr, "usage: adhoc_cli sign PATH IDENT [ENTITLEMENTS_XML] | adhoc_cli ents PATH\n");
	return 2;
}
