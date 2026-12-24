/* SPDX-License-Identifier: GPL-2.0-or-later
 * Simulator only (blk.c): the program ends while the disk grows, at a chosen
 * write, and the card loses what was not flushed, as when the power fails.
 *   NX2SIM_CRASH_WRITE=<n>      before the n-th write after a segment was added
 *   NX2SIM_CRASH_GROWN=1        before the superblock gets the larger size: ext4
 *                               has it only in its journal then (grow.c)
 *   NX2SIM_CRASH_KEEP=<0..100>  so many percent of the writes since the last
 *                               flush are on the card (default: all) */
struct undo { struct undo *next; int fd; uint64_t off, len; char data[]; };
static struct undo *undo;
static long crash_write = -1, crash_keep = 100, crash_seen;

static void crash_now(void)
{
	srand((unsigned)crash_write);
	for (struct undo *u = undo; u; u = u->next)   /* the newest first */
		if (rand() % 100 >= crash_keep && pwrite(u->fd, u->data, u->len, (off_t)u->off) != (ssize_t)u->len)
			_exit(8);
	_exit(9);
}

static void crash_before(struct nx2_blk *b, int fd, uint64_t disk_off, uint64_t off, const char *data, uint64_t len)
{
	if (crash_write < 0) {
		const char *w = getenv("NX2SIM_CRASH_WRITE"), *k = getenv("NX2SIM_CRASH_KEEP");
		crash_write = w ? atol(w) : 0;
		crash_keep = k ? atol(k) : 100;
	}
	if (getenv("NX2SIM_CRASH_GROWN") && disk_off <= 1024 && disk_off + len >= 2048 &&
	    nx2_ext4_bytes((const unsigned char *)data + 1024 - disk_off) > b->fs_bytes)
		crash_now();
	if (!crash_write)
		return;
	if (b->extended && ++crash_seen == crash_write)
		crash_now();
	if (crash_keep < 100) {
		struct undo *u = malloc(sizeof(*u) + len);
		if (!u || pread(fd, u->data, len, (off_t)off) != (ssize_t)len)
			_exit(8);
		*u = (struct undo){ undo, fd, off, len };
		undo = u;
	}
}

static void crash_flushed(void)
{
	for (struct undo *next; undo; undo = next) {
		next = undo->next;
		free(undo);
	}
}
