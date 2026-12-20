/*
 * Host driver for espix's lwext4 build (patched core, MIT extents, xattr stub).
 *
 *   ext4test IMG work [CUT]   mount as espix does, run the workload, unmount;
 *                             with CUT, every write after the CUT-th is dropped
 *                             and the run ends without unmounting (a power cut)
 *   ext4test IMG mount        mount as espix does (replays the journal), unmount
 *   ext4test IMG ls DIR       count DIR's entries
 *   ext4test IMG rm PATH      remove a file
 *   ext4test IMG verify       re-read the workload's surviving files and check them
 *   ext4test IMG verify-cut K after a cut: the first K steps intact, none after K+1
 *   ext4test IMG random|rcheck ...  a seeded random workload; see random.c
 * EXT4_WB=1 holds lwext4's write-back cache for the whole mount.
 * EXT4_EIO=1 makes the cut a pull: every read and write after it fails with EIO.
 */
#include <ext4.h>
#include <ext4_blockdev.h>
#include <ext4_super.h>
#include <ext4_types.h>

#include "file_dev.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void *ext4_user_malloc(size_t n) { return malloc(n); }
void *ext4_user_calloc(size_t c, size_t n) { return calloc(c, n); }
void *ext4_user_realloc(void *p, size_t n) { return realloc(p, n); }
void ext4_user_free(void *p) { free(p); }

/* A power cut: writes after the cut-th never reach the image. */
static struct ext4_blockdev *s_inner;
static uint64_t s_writes, s_cut;
static int s_eio;
static uint8_t s_ph_bbuf[4096];

static struct ext4_blockdev_iface s_cut_if;
static struct ext4_blockdev s_cut_dev;

/* file_dev learns the image's geometry when it opens, so copy it after. */
static int cut_open(struct ext4_blockdev *b)
{
	(void)b;
	int r = s_inner->bdif->open(s_inner);
	if (r != EOK)
		return r;
	s_cut_if.ph_bsize = s_inner->bdif->ph_bsize;
	s_cut_if.ph_bcnt = s_inner->bdif->ph_bcnt;
	s_cut_dev.part_offset = s_inner->part_offset;
	s_cut_dev.part_size = s_inner->part_size;
	return EOK;
}
static int cut_close(struct ext4_blockdev *b) { (void)b; return s_inner->bdif->close(s_inner); }
static int cut_bread(struct ext4_blockdev *b, void *buf, uint64_t id, uint32_t n)
{
	(void)b;
	if (s_eio && s_cut && s_writes > s_cut)
		return EIO;
	return s_inner->bdif->bread(s_inner, buf, id, n);
}
static int cut_bwrite(struct ext4_blockdev *b, const void *buf, uint64_t id, uint32_t n)
{
	(void)b;
	if (s_cut && ++s_writes > s_cut)
		return s_eio ? EIO : EOK;
	if (!s_cut)
		s_writes++;
	return s_inner->bdif->bwrite(s_inner, buf, id, n);
}
static struct ext4_blockdev_iface s_cut_if = {
	.open = cut_open, .bread = cut_bread, .bwrite = cut_bwrite,
	.close = cut_close, .ph_bbuf = s_ph_bbuf,
};
static struct ext4_blockdev s_cut_dev = { .bdif = &s_cut_if };

#define MP "/mp/"


/* A step finished before any write was dropped must survive the cut. */
/* Printed as it lands: lwext4 can abort on a block the cut dropped. */
#define STEP(call) do { call; s_step++; \
	if (s_cut && s_writes <= s_cut) { s_durable = s_step; printf("durable %u\n", s_durable); fflush(stdout); } \
	if (getenv("EXT4_TRACE")) printf("step %u done at write %llu\n", s_step, (unsigned long long)s_writes); } while (0)

static int s_wb;
static uint32_t s_step, s_durable;

static int s_mounted;

/* As espix unmounts a volume whose device has gone: every step may fail. */
static void dead_teardown(void)
{
	if (!s_mounted)
		return;
	s_mounted = 0;
	if (s_wb)
		(void)ext4_cache_write_back(MP, false);
	(void)ext4_journal_stop(MP);
	(void)ext4_umount(MP);
	printf("torn down after the pull\n");
}

static void die(const char *what, int r)
{
	if (s_eio && s_cut && s_writes > s_cut)
		dead_teardown();
	fprintf(stderr, "ext4test: %s: %d\n", what, r);
	exit(1);
}

#define CHECK(call) do { int _r = (call); if (_r != EOK) die(#call, _r); } while (0)

static uint32_t now(void)
{
	return (uint32_t)time(NULL);
}

/* As components/espix_fs/ext.c mounts: a clock, journal present, replay, then start. */
static void mount_rw(const char *img)
{
	struct ext4_sblock *sb;

	ext4_time_source_set(now);

	file_dev_name_set(img);
	s_inner = file_dev_get();
	s_cut_if.ph_bsize = s_inner->bdif->ph_bsize;
	s_cut_if.ph_bcnt = s_inner->bdif->ph_bcnt;
	s_cut_dev.part_offset = s_inner->part_offset;
	s_cut_dev.part_size = s_inner->part_size;
	CHECK(ext4_device_register(&s_cut_dev, "dev"));
	CHECK(ext4_mount("dev", MP, false));
	CHECK(ext4_get_sblock(MP, &sb));
	if (!(sb->features_compatible & EXT4_FCOM_HAS_JOURNAL))
		die("no journal", -1);
	CHECK(ext4_recover(MP));
	CHECK(ext4_journal_start(MP));
	if (s_wb)
		CHECK(ext4_cache_write_back(MP, true));
	s_mounted = 1;
}

static void umount_rw(void)
{
	if (s_wb)
		CHECK(ext4_cache_write_back(MP, false));
	CHECK(ext4_journal_stop(MP));
	CHECK(ext4_umount(MP));
}

/* Content is a function of the path and the offset, so a re-read can check it. */
static uint8_t byte_at(const char *path, uint64_t off)
{
	uint32_t h = 2166136261u;
	for (const char *p = path; *p; p++)
		h = (h ^ (uint8_t)*p) * 16777619u;
	return (uint8_t)(h + off * 31 + (off >> 9));
}

static void put(const char *path, uint64_t size)
{
	ext4_file f;
	uint8_t buf[4096];
	uint64_t off = 0;

	CHECK(ext4_fopen(&f, path, "wb"));
	while (off < size) {
		size_t n = (size - off) < sizeof(buf) ? (size_t)(size - off) : sizeof(buf);
		size_t w;
		for (size_t i = 0; i < n; i++)
			buf[i] = byte_at(path, off + i);
		CHECK(ext4_fwrite(&f, buf, n, &w));
		off += w;
	}
	CHECK(ext4_fclose(&f));
}

/* Two files grown in turns, so each is many extents: external leaves and more. */
static void fragmented(const char *a, const char *b, uint64_t size)
{
	ext4_file fa, fb;
	uint8_t buf[4096];

	CHECK(ext4_fopen(&fa, a, "wb"));
	CHECK(ext4_fopen(&fb, b, "wb"));
	for (uint64_t off = 0; off < size; off += sizeof(buf)) {
		size_t w;
		for (size_t i = 0; i < sizeof(buf); i++)
			buf[i] = byte_at(a, off + i);
		CHECK(ext4_fwrite(&fa, buf, sizeof(buf), &w));
		for (size_t i = 0; i < sizeof(buf); i++)
			buf[i] = byte_at(b, off + i);
		CHECK(ext4_fwrite(&fb, buf, sizeof(buf), &w));
	}
	CHECK(ext4_fclose(&fa));
	CHECK(ext4_fclose(&fb));
}

static uint64_t size_of(int d, int i)
{
	return (uint64_t)((d * 40 + i) * 7919 % 200000);
}

static void workload(void)
{
	char p[96], q[96];

	for (int d = 0; d < 5; d++) {
		snprintf(p, sizeof(p), MP "d%d", d);
		STEP(CHECK(ext4_dir_mk(p)));
		for (int i = 0; i < 40; i++) {
			snprintf(p, sizeof(p), MP "d%d/f%03d", d, i);
			STEP(put(p, size_of(d, i)));
		}
	}
	STEP(fragmented(MP "frag-a", MP "frag-b", 2u << 20));
	STEP(CHECK(ext4_dir_mk(MP "big")));
	for (int i = 0; i < 300; i++) {
		snprintf(p, sizeof(p), MP "big/entry-with-a-longer-name-%04d", i);
		STEP(put(p, 0));
	}
	STEP(CHECK(ext4_frename(MP "d1/f005", MP "d2/g005")));
	for (int i = 10; i < 20; i++) {
		snprintf(p, sizeof(p), MP "d3/f%03d", i);
		STEP(CHECK(ext4_fremove(p)));
	}
	snprintf(p, sizeof(p), MP "d4/f020");
	ext4_file f;
	STEP(CHECK(ext4_fopen(&f, p, "r+b")); CHECK(ext4_ftruncate(&f, 1000)); CHECK(ext4_fclose(&f)));
	STEP(CHECK(ext4_fsymlink("d0/f001", MP "link")));
	snprintf(p, sizeof(p), MP "d0/f002");
	snprintf(q, sizeof(q), MP "d0/h002");
	STEP(CHECK(ext4_flink(p, q)));
}

/* Step numbers, in workload() order. */
#define ST_PUT(d, i)	((d) * 41 + 1 + (i))
#define ST_FRAG		205
#define ST_BIG(i)	(207 + (i))
#define ST_RENAME	507
#define ST_RM(i)	(508 + (i) - 10)
#define ST_TRUNC	518
#define ST_LINK		520
#define ST_ALL		521

static int check_file(const char *path, const char *origin, uint64_t size)
{
	ext4_file f;
	uint8_t buf[4096];
	uint64_t off = 0;

	if (ext4_fopen(&f, path, "rb") != EOK)
		return -1;
	if (ext4_fsize(&f) != size) {
		ext4_fclose(&f);
		return -2;
	}
	while (off < size) {
		size_t r;
		if (ext4_fread(&f, buf, sizeof(buf), &r) != EOK || r == 0)
			break;
		for (size_t i = 0; i < r; i++)
			if (buf[i] != byte_at(origin, off + i)) {
				ext4_fclose(&f);
				return -3;
			}
		off += r;
	}
	ext4_fclose(&f);
	return off == size ? 0 : -4;
}

static int verify(void)
{
	char p[96];
	int bad = 0;

	for (int d = 0; d < 5; d++)
		for (int i = 0; i < 40; i++) {
			uint64_t want = size_of(d, i);
			if (d == 1 && i == 5)
				continue;
			if (d == 3 && i >= 10 && i < 20)
				continue;
			if (d == 4 && i == 20)
				want = 1000;
			snprintf(p, sizeof(p), MP "d%d/f%03d", d, i);
			int r = check_file(p, p, want);
			if (r) {
				printf("bad %s: %d\n", p, r);
				bad++;
			}
		}
	if (check_file(MP "d2/g005", MP "d1/f005", size_of(1, 5)))
		printf("bad d2/g005\n"), bad++;
	if (check_file(MP "d0/h002", MP "d0/f002", size_of(0, 2)))
		printf("bad d0/h002\n"), bad++;
	if (check_file(MP "frag-a", MP "frag-a", 2u << 20))
		printf("bad frag-a\n"), bad++;
	if (check_file(MP "frag-b", MP "frag-b", 2u << 20))
		printf("bad frag-b\n"), bad++;
	return bad;
}

static int exists(const char *path)
{
	ext4_file f;

	if (ext4_fopen(&f, path, "rb") != EOK)
		return 0;
	ext4_fclose(&f);
	return 1;
}

/* Steps before k done, step k maybe in part, steps after k never reached the disk. */
static int verify_cut(uint32_t k)
{
	char p[96];
	int bad = 0;
#define WANT(cond, ...) do { if (!(cond)) { printf(__VA_ARGS__); printf("\n"); bad++; } } while (0)
#define STATE(st, done, absent) do { if ((st) < k) { done; } else if ((st) > k) { absent; } } while (0)

	for (int d = 0; d < 5; d++)
		for (int i = 0; i < 40; i++) {
			uint32_t st = ST_PUT(d, i), want = size_of(d, i), mod = 0;
			char kind = 0;
			snprintf(p, sizeof(p), MP "d%d/f%03d", d, i);
			if (d == 1 && i == 5) mod = ST_RENAME, kind = 'm';
			if (d == 3 && i >= 10 && i < 20) mod = ST_RM(i), kind = 'r';
			if (d == 4 && i == 20) mod = ST_TRUNC, kind = 't';
			if (st > k) { WANT(!exists(p), "%s exists, step %u after the cut", p, st); continue; }
			if (st == k || (mod && mod == k)) continue;
			if (mod && mod < k) {
				if (kind == 'r') { WANT(!exists(p), "%s not removed", p); continue; }
				if (kind == 'm') { WANT(!exists(p), "%s not renamed away", p); WANT(!check_file(MP "d2/g005", p, want), "d2/g005 bad"); continue; }
				want = 1000;
			}
			int r = check_file(p, p, want);
			WANT(r == 0, "%s: %d (step %u, cut in step %u)", p, r, st, k);
		}
	STATE(ST_FRAG,
	      WANT(!check_file(MP "frag-a", MP "frag-a", 2u << 20) && !check_file(MP "frag-b", MP "frag-b", 2u << 20), "frag bad"),
	      WANT(!exists(MP "frag-a"), "frag-a exists"));
	for (int i = 0; i < 300; i++) {
		snprintf(p, sizeof(p), MP "big/entry-with-a-longer-name-%04d", i);
		STATE(ST_BIG(i), WANT(exists(p), "%s missing", p), WANT(!exists(p), "%s exists", p));
	}
	STATE(ST_LINK, WANT(!check_file(MP "d0/h002", MP "d0/f002", size_of(0, 2)), "d0/h002 bad"),
	      WANT(!exists(MP "d0/h002"), "d0/h002 exists"));
	return bad;
}

static int count_entries(const char *dir)
{
	ext4_dir d;
	const ext4_direntry *e;
	int n = 0, r;

	CHECK(ext4_dir_open(&d, dir));
	while ((r = ext4_dir_entry_get(&d, &e)) == EOK && e != NULL)
		n++;
	ext4_dir_close(&d);
	if (r != EOK)
		printf("listing failed after %d entries: %d\n", n, r);
	return n;
}

#include "random.c"

int main(int argc, char **argv)
{
	if (argc < 3)
		return 2;
	const char *img = argv[1], *cmd = argv[2];

	s_wb = getenv("EXT4_WB") != NULL;
	s_eio = getenv("EXT4_EIO") != NULL;

	if (strcmp(cmd, "work") == 0) {
		s_cut = (argc > 3) ? strtoull(argv[3], NULL, 10) : 0;
		mount_rw(img);
		workload();
		if (s_step != ST_ALL)
			die("step count", (int)s_step);
		if (s_cut) {
			if (s_eio)
				dead_teardown();
			printf("cut after %llu of %llu writes, %u of %u steps durable\n",
			       (unsigned long long)s_cut, (unsigned long long)s_writes,
			       s_durable, s_step);
			return 0;
		}
		umount_rw();
		printf("writes %llu\n", (unsigned long long)s_writes);
		return 0;
	}
	if (strcmp(cmd, "mount") == 0) {
		mount_rw(img);
		umount_rw();
		return 0;
	}
	if (strcmp(cmd, "verify") == 0) {
		mount_rw(img);
		int bad = verify();
		umount_rw();
		printf("verify: %d bad\n", bad);
		return bad != 0;
	}
	if (strcmp(cmd, "random") == 0 && argc > 4) {
		s_cut = (argc > 5) ? strtoull(argv[5], NULL, 10) : 0;
		mount_rw(img);
		r_run((uint32_t)strtoul(argv[3], NULL, 10), (uint32_t)strtoul(argv[4], NULL, 10));
		if (s_cut) {
			if (s_eio)
				dead_teardown();
			return 0;
		}
		umount_rw();
		printf("writes %llu\n", (unsigned long long)s_writes);
		return 0;
	}
	if (strcmp(cmd, "rcheck") == 0 && argc > 4) {
		mount_rw(img);
		int bad = r_check((uint32_t)strtoul(argv[3], NULL, 10), strtol(argv[4], NULL, 10));
		umount_rw();
		return bad;
	}
	if (strcmp(cmd, "verify-cut") == 0 && argc > 3) {
		mount_rw(img);
		int bad = verify_cut((uint32_t)strtoul(argv[3], NULL, 10));
		umount_rw();
		printf("verify-cut: %d bad\n", bad);
		return bad != 0;
	}
	if (strcmp(cmd, "ls") == 0 && argc > 3) {
		mount_rw(img);
		printf("%d\n", count_entries(argv[3]));
		umount_rw();
		return 0;
	}
	if (strcmp(cmd, "rm") == 0 && argc > 3) {
		mount_rw(img);
		CHECK(ext4_fremove(argv[3]));
		umount_rw();
		return 0;
	}
	return 2;
}
