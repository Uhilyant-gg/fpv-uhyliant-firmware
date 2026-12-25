/*
 * «dd» of the simulated camera (tools/two_copies): /dev/mtdN and /dev/mtdblockN are ranges of one file, the chip.
 * A write goes block by block as mtdblock does it: the 64 KiB block is erased, then programmed. Both are noted in
 * $UHC_JOURNAL («E <offset>» / «P <offset> <length>» and the bytes), so a test can cut the power at any of them.
 * Everything else is handed to the busybox dd. The character device refuses writes: the tool must not use it.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BLOCK 65536

static long number(const char *text)
{
	return text ? strtol(text, NULL, 10) : 0;
}

/* N and offset of "…/dev/mtdN" (0) or "…/dev/mtdblockN" (1); -1: something else */
static int flash_name(const char *path, long *offset, long *size)
{
	const char *root = getenv("UHU_ROOT"), *name = path ? strrchr(path, '/') : NULL;
	char at[512];
	int block, n;
	FILE *f;

	if (!name || !root || strncmp(name, "/mtd", 4))
		return -1;
	name += 4;
	block = !strncmp(name, "block", 5);
	n = atoi(block ? name + 5 : name);
	snprintf(at, sizeof(at), "%s/sys/class/mtd/mtd%d/offset", root, n);
	f = fopen(at, "r");
	if (!f || fscanf(f, "%ld", offset) != 1)
		exit(1);
	fclose(f);
	snprintf(at, sizeof(at), "%s/sys/class/mtd/mtd%d/size", root, n);
	f = fopen(at, "r");
	if (!f || fscanf(f, "%ld", size) != 1)
		exit(1);
	fclose(f);
	return block;
}

int main(int argc, char **argv)
{
	const char *in = NULL, *out = NULL, *conv = "";
	long bs = 512, skip = 0, seek = 0, count = -1, off = 0, size = 0, i;
	static unsigned char buf[BLOCK], blank[BLOCK];
	int reads, writes, a;
	FILE *chip, *file, *journal;

	for (a = 1; a < argc; a++) {
		if (!strncmp(argv[a], "if=", 3)) in = argv[a] + 3;
		else if (!strncmp(argv[a], "of=", 3)) out = argv[a] + 3;
		else if (!strncmp(argv[a], "bs=", 3)) bs = number(argv[a] + 3);
		else if (!strncmp(argv[a], "skip=", 5)) skip = number(argv[a] + 5);
		else if (!strncmp(argv[a], "seek=", 5)) seek = number(argv[a] + 5);
		else if (!strncmp(argv[a], "count=", 6)) count = number(argv[a] + 6);
		else if (!strncmp(argv[a], "conv=", 5)) conv = argv[a] + 5;
	}
	reads = flash_name(in, &off, &size);
	writes = flash_name(out, &off, &size);
	if (reads < 0 && writes < 0) {
		argv[0] = "dd";
		execv(getenv("UHC_DD"), argv);
		return 127;
	}
	if (bs != BLOCK || (reads >= 0 && writes >= 0))
		return 2;
	chip = fopen(getenv("UHC_CHIP"), writes >= 0 ? "r+b" : "rb");
	if (!chip)
		return 3;
	if (reads >= 0) {
		const char *noted = getenv("UHC_READS");

		if (noted && (journal = fopen(noted, "a"))) {
			fprintf(journal, "%ld %ld\n", off + skip * BLOCK, (count < 0 ? size / BLOCK - skip : count) * BLOCK);
			fclose(journal);
		}
		for (i = 0; (count < 0 || i < count) && (skip + i + 1) * BLOCK <= size; i++) {
			fseek(chip, off + (skip + i) * BLOCK, SEEK_SET);
			if (fread(buf, 1, BLOCK, chip) != BLOCK || fwrite(buf, 1, BLOCK, stdout) != BLOCK)
				return 0; /* the reader has enough (head) */
		}
		return 0;
	}
	if (getenv("UHC_CUT")) { /* the power is gone already (file_cut.c) */
		file = fopen(getenv("UHC_CUT_COUNT"), "r");
		if (file && !fseek(file, 0, SEEK_END) && ftell(file) >= atol(getenv("UHC_CUT")))
			return 0;
	}
	if (!writes || !strstr(conv, "fsync") || !strstr(conv, "notrunc"))
		return 4;
	file = fopen(in, "rb");
	journal = fopen(getenv("UHC_JOURNAL"), "ab");
	if (!file || !journal)
		return 5;
	memset(blank, 0xff, BLOCK);
	fseek(file, skip * BLOCK, SEEK_SET);
	for (i = 0; count < 0 || i < count; i++) {
		long at = off + (seek + i) * BLOCK;

		if (fread(buf, 1, BLOCK, file) != BLOCK || (seek + i + 1) * BLOCK > size)
			return 6; /* whole blocks only, inside the partition */
		if (getenv("UHC_BROKEN") && at == number(getenv("UHC_BROKEN")))
			memset(buf, 0, BLOCK); /* a worn-out block takes nothing any more */
		fprintf(journal, "E %ld\n", at);
		fprintf(journal, "P %ld %d\n", at, BLOCK);
		fwrite(buf, 1, BLOCK, journal);
		fseek(chip, at, SEEK_SET);
		fwrite(buf, 1, BLOCK, chip);
	}
	return fclose(chip) || fclose(journal) ? 7 : 0;
}
