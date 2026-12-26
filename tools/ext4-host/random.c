/*
 * A seeded random workload for ext4test, included by it: files written in random
 * pieces, appended, truncated, renamed, given a second name and removed by either
 * across eight directories, so blocks are freed and reused while the journal holds older copies of them.
 *
 *   ext4test IMG random SEED OPS [CUT]   run OPS operations (or until the cut)
 *   ext4test IMG rcheck SEED LAST        the disk must be the state after some op
 *                                        >= LAST, the next one maybe in part
 *
 * Content is a function of (file, offset), so a block that holds anything else
 * -- a stale journal copy, another file's data -- shows.
 */

#define R_NDIR		8
#define R_MAXF		8192
#define R_MAXLIVE	160
#define R_WINDOW	400
#define R_MAXSZ		(512u * 1024u)
#define R_ROOT		MP "r"

enum { R_MKDIR, R_WRITE, R_APPEND, R_TRUNC, R_RENAME, R_UNLINK, R_LINK };
static const char *r_opname[] = { "mkdir", "write", "append", "trunc", "rename", "unlink", "link" };

/* A first letter for each of a file's names: rename() goes between the first two, or the last two. */
static const char r_alt[] = "fghk";

typedef struct { uint32_t idx, size; uint8_t dir, alt, live, two, dir2, alt2; } r_file_t;
typedef struct { r_file_t f[R_MAXF]; uint32_t nf, live, rng, ndirs; } r_model_t;
typedef struct { int kind; uint32_t slot, old_size, new_size, seed; uint8_t old_dir, old_alt, new_dir, new_alt, second; } r_op_t;

static r_model_t r_m, r_at_last;
static uint8_t r_buf[32768];

static uint32_t r_xs(uint32_t *s) { uint32_t x = *s; x ^= x << 13; x ^= x >> 17; x ^= x << 5; return *s = x; }
static uint32_t r_mix(uint32_t a, uint32_t b)
{
	uint32_t h = a * 0x9e3779b1u ^ (b + 0x7f4a7c15u) * 0x85ebca6bu;
	h ^= h >> 16; h *= 0xc2b2ae35u; h ^= h >> 13; h *= 0x27d4eb2fu; h ^= h >> 16;
	return h;
}
static uint8_t r_pat(uint32_t idx, uint32_t off) { return (uint8_t)(r_mix(idx, off >> 2) >> ((off & 3) * 8)); }

static void r_path(char *p, size_t n, uint8_t dir, uint8_t alt, uint32_t idx)
{
	snprintf(p, n, R_ROOT "/d%u/%c%u", dir, r_alt[alt], idx);
}

static int r_pick(r_model_t *m, uint32_t r)
{
	uint32_t k = r % m->live;
	for (uint32_t i = 0; i < m->nf; i++)
		if (m->f[i].live && k-- == 0)
			return (int)i;
	return -1;
}

/* The next op from the model alone, so run and check draw the same sequence. */
static r_op_t r_next(r_model_t *m, uint32_t n)
{
	r_op_t o = { .seed = r_mix(n, 0x5eed) };
	uint32_t r = r_xs(&m->rng) % 100, a = r_xs(&m->rng), b = r_xs(&m->rng), c = r_xs(&m->rng);

	if (m->ndirs < R_NDIR) {
		o.kind = R_MKDIR;
		o.slot = m->ndirs;
		return o;
	}
	if (m->live >= R_MAXLIVE && r < 65)
		r = 65 + r % 15;
	if ((m->live < 8 || r < 50) && m->nf < R_MAXF) {
		uint32_t s = b % 10;
		o.kind = R_WRITE;
		o.slot = m->nf;
		o.new_dir = a % R_NDIR;
		o.new_size = s < 3 ? 1 + c % 4096 : s < 8 ? 1 + c % 65536 : 1 + c % 262144;
		return o;
	}
	if (r < 50)
		r = 70;
	int i = r_pick(m, a);
	r_file_t *f = &m->f[i];
	o.slot = (uint32_t)i;
	o.old_dir = o.new_dir = f->dir;
	o.old_alt = o.new_alt = f->alt;
	o.old_size = o.new_size = f->size;
	if (r < 58 && !f->two) {
		o.kind = R_LINK;
		o.new_alt = f->alt ^ 2;
		o.new_dir = b % R_NDIR;
	} else if (r < 65) {
		o.kind = R_RENAME;
		o.new_alt = f->alt ^ 1;
		o.new_dir = (f->dir + 1 + b % (R_NDIR - 1)) % R_NDIR;
	} else if (r < 80) {
		o.kind = R_UNLINK;
		o.second = f->two && (b & 1);
	} else if (r < 93) {
		o.kind = R_APPEND;
		o.new_size = f->size + 1 + b % 40000;
		if (o.new_size > R_MAXSZ)
			o.new_size = R_MAXSZ;
	} else {
		o.kind = R_TRUNC;
		o.new_size = b % (f->size + 1);
	}
	return o;
}

static void r_apply(r_model_t *m, const r_op_t *o, uint32_t n)
{
	r_file_t *f = &m->f[o->slot];
	switch (o->kind) {
	case R_MKDIR: m->ndirs++; break;
	case R_WRITE: *f = (r_file_t){ .idx = n, .size = o->new_size, .dir = o->new_dir, .live = 1 }; m->nf++; m->live++; break;
	case R_UNLINK:
		if (!f->two)
			f->live = 0, m->live--;
		else if (!o->second)
			f->dir = f->dir2, f->alt = f->alt2;
		f->two = 0;
		break;
	case R_LINK: f->two = 1; f->dir2 = o->new_dir; f->alt2 = o->new_alt; break;
	default: f->dir = o->new_dir; f->alt = o->new_alt; f->size = o->new_size; break;
	}
}

static int r_write(ext4_file *fp, uint32_t idx, uint32_t from, uint32_t to, uint32_t seed)
{
	uint32_t s = seed | 1;
	while (from < to) {
		uint32_t want = 1 + r_xs(&s) % sizeof(r_buf);
		size_t w;
		if (want > to - from)
			want = to - from;
		for (uint32_t i = 0; i < want; i++)
			r_buf[i] = r_pat(idx, from + i);
		int r = ext4_fwrite(fp, r_buf, want, &w);
		if (r != EOK)
			return r;
		if (w != want)
			return EIO;
		from += want;
	}
	return EOK;
}

static int r_do(const r_op_t *o, uint32_t n)
{
	char p[96], q[96];
	r_file_t *f = &r_m.f[o->slot];
	ext4_file fp;
	int r;

	switch (o->kind) {
	case R_MKDIR:
		if (o->slot == 0 && (r = ext4_dir_mk(R_ROOT)) != EOK)
			return r;
		snprintf(p, sizeof(p), R_ROOT "/d%u", o->slot);
		return ext4_dir_mk(p);
	case R_WRITE:
		r_path(p, sizeof(p), o->new_dir, 0, n);
		if ((r = ext4_fopen(&fp, p, "wb")) != EOK)
			return r;
		r = r_write(&fp, n, 0, o->new_size, o->seed);
		ext4_fclose(&fp);
		return r;
	case R_APPEND:
		r_path(p, sizeof(p), f->dir, f->alt, f->idx);
		if ((r = ext4_fopen(&fp, p, "ab")) != EOK)
			return r;
		r = r_write(&fp, f->idx, o->old_size, o->new_size, o->seed);
		ext4_fclose(&fp);
		return r;
	case R_TRUNC:
		r_path(p, sizeof(p), f->dir, f->alt, f->idx);
		if ((r = ext4_fopen(&fp, p, "r+b")) != EOK)
			return r;
		r = ext4_ftruncate(&fp, o->new_size);
		ext4_fclose(&fp);
		return r;
	case R_RENAME:
		r_path(p, sizeof(p), o->old_dir, o->old_alt, f->idx);
		r_path(q, sizeof(q), o->new_dir, o->new_alt, f->idx);
		return ext4_frename(p, q);
	case R_LINK:
		r_path(p, sizeof(p), f->dir, f->alt, f->idx);
		r_path(q, sizeof(q), o->new_dir, o->new_alt, f->idx);
		return ext4_flink(p, q);
	case R_UNLINK:
		r_path(p, sizeof(p), o->second ? f->dir2 : f->dir, o->second ? f->alt2 : f->alt, f->idx);
		return ext4_fremove(p);
	}
	return EINVAL;
}

/* Runs until OPS or the first error; the last op that finished before any write was dropped is durable. */
static int r_run(uint32_t seed, uint32_t ops)
{
	long durable = -1;

	r_m.rng = r_mix(seed, 1) | 1;
	for (uint32_t n = 0; n < ops; n++) {
		r_op_t o = r_next(&r_m, n);
		int r = r_do(&o, n);
		if (r != EOK) {
			printf("op %u %s: %d\n", n, r_opname[o.kind], r);
			break;
		}
		r_apply(&r_m, &o, n);
		if (!s_cut || s_writes <= s_cut) {
			durable = n;
			printf("durable %ld\n", durable);
		}
	}
	fflush(stdout);
	return 0;
}

typedef struct { uint32_t idx, size, bad_at; uint8_t dir, alt, bad, seen; } r_disk_t;
static r_disk_t r_disk[R_MAXF];
static uint32_t r_nd;
static uint8_t r_hasdir[R_NDIR];

static void r_scan(void)
{
	char p[96], fp[160];

	for (int d = 0; d < R_NDIR; d++) {
		ext4_dir dir;
		const ext4_direntry *e;
		snprintf(p, sizeof(p), R_ROOT "/d%d", d);
		if (ext4_dir_open(&dir, p) != EOK)
			continue;
		r_hasdir[d] = 1;
		while ((e = ext4_dir_entry_next(&dir)) != NULL && r_nd < R_MAXF) {
			char name[256];
			memcpy(name, e->name, e->name_length);
			name[e->name_length] = 0;
			if (name[0] == '.')
				continue;
			r_disk_t *x = &r_disk[r_nd++];
			x->idx = strtoul(name + 1, NULL, 10);
			x->dir = d;
			x->alt = (uint8_t)(strchr(r_alt, name[0]) - r_alt);
			snprintf(fp, sizeof(fp), "%s/%s", p, name);
			ext4_file f;
			if (ext4_fopen(&f, fp, "rb") != EOK) {
				x->bad = 1;
				continue;
			}
			x->size = (uint32_t)ext4_fsize(&f);
			uint32_t off = 0;
			size_t got;
			while (off < x->size && ext4_fread(&f, r_buf, sizeof(r_buf), &got) == EOK && got) {
				for (size_t i = 0; i < got && !x->bad; i++)
					if (r_buf[i] != r_pat(x->idx, off + i)) {
						x->bad = 1;
						x->bad_at = off + (uint32_t)i;
					}
				off += (uint32_t)got;
			}
			if (off != x->size && !x->bad) {
				x->bad = 1;
				x->bad_at = off;
			}
			ext4_fclose(&f);
		}
		ext4_dir_close(&dir);
	}
}

static r_disk_t *r_find(uint8_t dir, uint8_t alt, uint32_t idx)
{
	for (uint32_t i = 0; i < r_nd; i++)
		if (r_disk[i].idx == idx && r_disk[i].dir == dir && r_disk[i].alt == alt)
			return &r_disk[i];
	return NULL;
}

/* Mismatches between the disk and model m, with op o (next) allowed half done. */
static int r_compare(const r_model_t *m, const r_op_t *o, uint32_t n, int verbose)
{
	int bad = 0;

	for (uint32_t i = 0; i < r_nd; i++)
		r_disk[i].seen = 0;
	for (uint32_t i = 0; i < r_nd; i++)
		if (r_disk[i].bad) {
			bad++;
			if (verbose)
				printf("content of d%u/%c%u wrong at %u\n", r_disk[i].dir, r_alt[r_disk[i].alt], r_disk[i].idx, r_disk[i].bad_at);
		}
	for (uint32_t i = 0; i < m->nf; i++) {
		const r_file_t *f = &m->f[i];
		int touched = o && o->kind != R_MKDIR && o->kind != R_WRITE && o->slot == i;
		if (!f->live)
			continue;
		r_disk_t *x = r_find(f->dir, f->alt, f->idx);
		int links = touched && o->kind == R_LINK;
		if (f->two || links) {
			r_disk_t *z = links ? r_find(o->new_dir, o->new_alt, f->idx) : r_find(f->dir2, f->alt2, f->idx);
			if (z)
				z->seen = 1;
			if ((!z && !links && !(touched && o->second)) || (z && z->size != (touched && x ? x->size : z->size)) ||
			    (z && !touched && z->size != f->size)) {
				bad++;
				if (verbose) printf("second name of %u: %s\n", f->idx, z ? "another size" : "missing");
			}
		}
		if (touched) {
			r_disk_t *y = o->kind == R_RENAME ? r_find(o->new_dir, o->new_alt, f->idx) : NULL;
			if (x) x->seen = 1;
			if (y) y->seen = 1;
			if (o->kind == R_UNLINK && !o->second && !x)
				continue;
			if (o->kind == R_RENAME) {
				if ((!x) == (!y)) {
					bad++;
					if (verbose) printf("rename of %u: %s\n", f->idx, x ? "both names" : "neither name");
					continue;
				}
				x = x ? x : y;
			}
			if (!x) {
				bad++;
				if (verbose) printf("missing %u (in op %s)\n", f->idx, r_opname[o->kind]);
				continue;
			}
			uint32_t lo = o->old_size < o->new_size ? o->old_size : o->new_size;
			uint32_t hi = o->old_size ^ o->new_size ^ lo;
			if (x->size < lo || x->size > hi) {
				bad++;
				if (verbose) printf("size of %u is %u, want %u..%u\n", f->idx, x->size, lo, hi);
			}
			continue;
		}
		if (!x) {
			bad++;
			if (verbose) printf("missing d%u/%c%u size %u\n", f->dir, r_alt[f->alt], f->idx, f->size);
			continue;
		}
		x->seen = 1;
		if (x->size != f->size) {
			bad++;
			if (verbose) printf("size of d%u/%c%u is %u, want %u\n", f->dir, r_alt[f->alt], f->idx, x->size, f->size);
		}
	}
	if (o && o->kind == R_WRITE) {
		r_disk_t *x = r_find(o->new_dir, 0, n);
		if (x) {
			x->seen = 1;
			if (x->size > o->new_size) {
				bad++;
				if (verbose) printf("new file %u is %u, more than %u\n", n, x->size, o->new_size);
			}
		}
	}
	for (uint32_t i = 0; i < r_nd; i++)
		if (!r_disk[i].seen) {
			bad++;
			if (verbose) printf("extra d%u/%c%u size %u\n", r_disk[i].dir, r_alt[r_disk[i].alt], r_disk[i].idx, r_disk[i].size);
		}
	for (uint32_t d = 0; d < R_NDIR; d++)
		if (d < m->ndirs && !r_hasdir[d] && !(o && o->kind == R_MKDIR && o->slot == d)) {
			bad++;
			if (verbose) printf("missing dir d%u\n", d);
		}
	return bad;
}

static int r_check(uint32_t seed, long last)
{
	uint32_t n = 0;

	r_m.rng = r_mix(seed, 1) | 1;
	r_scan();
	for (; (long)n <= last; n++) {
		r_op_t o = r_next(&r_m, n);
		r_apply(&r_m, &o, n);
	}
	r_at_last = r_m;
	for (uint32_t k = 0; k <= R_WINDOW; k++, n++) {
		r_op_t o = r_next(&r_m, n);	/* only advances r_m.rng */
		if (!r_compare(&r_m, &o, n, 0)) {
			printf("rcheck: PASS at op %ld (+%u)\n", (long)n - 1, k);
			return 0;
		}
		r_apply(&r_m, &o, n);
	}
	printf("rcheck: FAIL against op %ld:\n", last);
	r_op_t o = r_next(&r_at_last, (uint32_t)(last + 1));
	r_compare(&r_at_last, &o, (uint32_t)(last + 1), 1);
	return 1;
}
