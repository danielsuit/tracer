#include "sqlite.h"

#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "util.h"

/* Guards against a corrupt length field turning into an absurd allocation. */
#define SQ_MAX_PAYLOAD (256u * 1024u * 1024u)
#define SQ_MAX_DEPTH 32

/* ---------- byte access ---------- */

static uint32_t be32(const unsigned char *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

static uint32_t le32(const unsigned char *p)
{
	return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | (uint32_t)p[0];
}

static unsigned be16(const unsigned char *p)
{
	return (unsigned)p[0] << 8 | p[1];
}

/* Reads a SQLite variable-length integer: up to eight bytes carrying seven
 * bits each, with a ninth byte contributing all eight. Returns the number of
 * bytes consumed, or 0 when `avail` runs out first. */
static int get_varint(const unsigned char *p, size_t avail, uint64_t *out)
{
	uint64_t v = 0;
	for (int i = 0; i < 8; i++) {
		if ((size_t)i >= avail)
			return 0;
		v = (v << 7) | (uint64_t)(p[i] & 0x7f);
		if (!(p[i] & 0x80)) {
			*out = v;
			return i + 1;
		}
	}
	if (avail < 9)
		return 0;
	*out = (v << 8) | p[8];
	return 9;
}

/* ---------- page -> WAL frame map ---------- */

typedef struct {
	uint32_t *pgno;  /* 0 marks an empty slot */
	uint32_t *frame;
	size_t cap;      /* power of two */
	size_t used;
} WalMap;

static void walmap_init(WalMap *m, size_t hint)
{
	size_t cap = 16;
	while (cap < hint * 2)
		cap *= 2;
	m->cap = cap;
	m->used = 0;
	m->pgno = xmalloc(cap * sizeof *m->pgno);
	m->frame = xmalloc(cap * sizeof *m->frame);
	memset(m->pgno, 0, cap * sizeof *m->pgno);
}

static void walmap_free(WalMap *m)
{
	free(m->pgno);
	free(m->frame);
	m->pgno = NULL;
	m->frame = NULL;
	m->cap = m->used = 0;
}

static void walmap_put(WalMap *m, uint32_t pgno, uint32_t frame);

static void walmap_grow(WalMap *m)
{
	WalMap bigger;
	walmap_init(&bigger, m->cap);
	for (size_t i = 0; i < m->cap; i++)
		if (m->pgno[i])
			walmap_put(&bigger, m->pgno[i], m->frame[i]);
	walmap_free(m);
	*m = bigger;
}

static void walmap_put(WalMap *m, uint32_t pgno, uint32_t frame)
{
	if (!pgno)
		return;
	if ((m->used + 1) * 4 >= m->cap * 3) {
		walmap_grow(m);
	}
	size_t mask = m->cap - 1;
	size_t i = (pgno * 2654435761u) & mask;
	while (m->pgno[i]) {
		if (m->pgno[i] == pgno) { /* a later frame supersedes an earlier one */
			m->frame[i] = frame;
			return;
		}
		i = (i + 1) & mask;
	}
	m->pgno[i] = pgno;
	m->frame[i] = frame;
	m->used++;
}

/* Returns the frame holding this page, or -1. */
static long walmap_get(const WalMap *m, uint32_t pgno)
{
	if (!m->cap || !pgno)
		return -1;
	size_t mask = m->cap - 1;
	size_t i = (pgno * 2654435761u) & mask;
	while (m->pgno[i]) {
		if (m->pgno[i] == pgno)
			return (long)m->frame[i];
		i = (i + 1) & mask;
	}
	return -1;
}

/* ---------- database ---------- */

struct SqDb {
	int fd;
	int wal_fd;
	uint32_t page_size;
	uint32_t usable;     /* page size minus the per-page reserved region */
	uint32_t page_count;
	WalMap wal;
	int wal_be;          /* WAL checksums are over big-endian words */
	char *path;
};

static int read_at(int fd, void *buf, size_t n, long long off)
{
	unsigned char *p = buf;
	size_t got = 0;
	while (got < n) {
		ssize_t r = pread(fd, p + got, n - got, (off_t)(off + (long long)got));
		if (r <= 0)
			return -1;
		got += (size_t)r;
	}
	return 0;
}

static long long file_size(int fd)
{
	off_t end = lseek(fd, 0, SEEK_END);
	return end < 0 ? -1 : (long long)end;
}

static void wal_checksum(int be, const unsigned char *data, size_t len, uint32_t s[2])
{
	for (size_t i = 0; i + 8 <= len; i += 8) {
		uint32_t x0 = be ? be32(data + i) : le32(data + i);
		uint32_t x1 = be ? be32(data + i + 4) : le32(data + i + 4);
		s[0] += x0 + s[1];
		s[1] += x1 + s[0];
	}
}

/* Replays the -wal, if any: validates frames against the header salt and the
 * running checksum, then maps every page written up to the final commit frame.
 * Frames past that point were never committed and are ignored, exactly as
 * SQLite's recovery does. Returns the committed page count, or 0 when there is
 * no usable log. */
static uint32_t wal_load(SqDb *db, const char *dbpath)
{
	size_t n = strlen(dbpath);
	char *walpath = xmalloc(n + 5);
	memcpy(walpath, dbpath, n);
	memcpy(walpath + n, "-wal", 5);

	int fd = open(walpath, O_RDONLY);
	free(walpath);
	if (fd < 0)
		return 0;

	unsigned char hdr[32];
	if (read_at(fd, hdr, sizeof hdr, 0) != 0) {
		close(fd);
		return 0;
	}
	uint32_t magic = be32(hdr);
	if (magic != 0x377f0682u && magic != 0x377f0683u) {
		close(fd);
		return 0;
	}
	int be = (magic & 1) != 0;
	uint32_t page_size = be32(hdr + 8);
	if (page_size != db->page_size) {
		close(fd);
		return 0;
	}

	uint32_t s[2] = {0, 0};
	wal_checksum(be, hdr, 24, s);
	if (s[0] != be32(hdr + 24) || s[1] != be32(hdr + 28)) {
		close(fd); /* header never finished being written */
		return 0;
	}
	uint32_t salt1 = be32(hdr + 16), salt2 = be32(hdr + 20);

	long long size = file_size(fd);
	uint32_t frame_size = 24 + page_size;
	long long frames = size > 32 ? (size - 32) / frame_size : 0;

	unsigned char *frame = xmalloc(frame_size);
	long long last_commit = -1;
	uint32_t committed_pages = 0;
	uint32_t running[2] = {s[0], s[1]};

	for (long long i = 0; i < frames; i++) {
		if (read_at(fd, frame, frame_size, 32 + i * (long long)frame_size) != 0)
			break;
		if (be32(frame + 8) != salt1 || be32(frame + 12) != salt2)
			break; /* left over from a previous checkpoint cycle */
		uint32_t c[2] = {running[0], running[1]};
		wal_checksum(be, frame, 8, c);
		wal_checksum(be, frame + 24, page_size, c);
		if (c[0] != be32(frame + 16) || c[1] != be32(frame + 20))
			break; /* torn write; nothing beyond this point is trustworthy */
		running[0] = c[0];
		running[1] = c[1];
		uint32_t after = be32(frame + 4);
		if (after) {
			last_commit = i;
			committed_pages = after;
		}
	}

	if (last_commit < 0) {
		free(frame);
		close(fd);
		return 0;
	}

	/* Second pass, now that the commit boundary is known. Only the 24-byte
	 * frame headers are needed to build the map. */
	walmap_init(&db->wal, (size_t)last_commit + 1);
	for (long long i = 0; i <= last_commit; i++) {
		unsigned char fh[24];
		if (read_at(fd, fh, sizeof fh, 32 + i * (long long)frame_size) != 0)
			break;
		walmap_put(&db->wal, be32(fh), (uint32_t)i);
	}

	free(frame);
	db->wal_fd = fd;
	db->wal_be = be;
	return committed_pages;
}

SqDb *sq_open(const char *path)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return NULL;

	unsigned char hdr[100];
	if (read_at(fd, hdr, sizeof hdr, 0) != 0) {
		close(fd);
		return NULL;
	}
	if (memcmp(hdr, "SQLite format 3", 16) != 0) {
		close(fd);
		return NULL;
	}

	unsigned raw_page_size = be16(hdr + 16);
	uint32_t page_size = raw_page_size == 1 ? 65536u : raw_page_size;
	if (page_size < 512 || (page_size & (page_size - 1)) != 0) {
		close(fd);
		return NULL;
	}
	if (hdr[19] > 2) { /* read version beyond what this format understands */
		close(fd);
		return NULL;
	}
	uint32_t reserved = hdr[20];
	if (reserved >= page_size - 480) {
		close(fd);
		return NULL;
	}
	/* Strings are handed back as raw bytes, so only UTF-8 can pass through
	 * unchanged. Both agents write UTF-8; anything else would be mojibake. */
	uint32_t encoding = be32(hdr + 56);
	if (encoding != 0 && encoding != 1) {
		warn("%s: unsupported text encoding (%u), skipping", path, encoding);
		close(fd);
		return NULL;
	}

	SqDb *db = xmalloc(sizeof *db);
	memset(db, 0, sizeof *db);
	db->fd = fd;
	db->wal_fd = -1;
	db->page_size = page_size;
	db->usable = page_size - reserved;
	db->path = strdup(path);

	long long size = file_size(fd);
	uint32_t file_pages = size > 0 ? (uint32_t)(size / page_size) : 0;
	uint32_t wal_pages = wal_load(db, path);
	db->page_count = wal_pages > file_pages ? wal_pages : file_pages;
	if (db->page_count == 0) {
		sq_close(db);
		return NULL;
	}
	return db;
}

void sq_close(SqDb *db)
{
	if (!db)
		return;
	if (db->fd >= 0)
		close(db->fd);
	if (db->wal_fd >= 0)
		close(db->wal_fd);
	walmap_free(&db->wal);
	free(db->path);
	free(db);
}

/* Fills `buf` (page_size bytes) with page `pgno`, preferring the WAL copy. */
static int load_page(SqDb *db, uint32_t pgno, unsigned char *buf)
{
	if (pgno == 0 || pgno > db->page_count)
		return -1;
	long frame = walmap_get(&db->wal, pgno);
	if (frame >= 0) {
		long long off = 32 + (long long)frame * (24 + db->page_size) + 24;
		return read_at(db->wal_fd, buf, db->page_size, off);
	}
	return read_at(db->fd, buf, db->page_size, (long long)(pgno - 1) * db->page_size);
}

/* ---------- schema ---------- */

typedef struct {
	char **names;
	char *real_affinity; /* per column: declared REAL/FLOAT/DOUBLE */
	int n;
	int rowid_alias;     /* index of an INTEGER PRIMARY KEY column, or -1 */
} ColumnSet;

static int is_ident_quote(char c)
{
	return c == '"' || c == '`' || c == '[' || c == '\'';
}

static char closing_quote(char c)
{
	return c == '[' ? ']' : c;
}

/* Copies the identifier starting at s[*i], honouring SQLite's four quoting
 * styles and their doubled-delimiter escapes. Returns a heap string. */
static char *take_ident(const char *s, size_t *i)
{
	Sb out;
	sb_init(&out);
	char q = s[*i];
	if (is_ident_quote(q)) {
		char close = closing_quote(q);
		(*i)++;
		while (s[*i]) {
			if (s[*i] == close) {
				if (s[*i + 1] == close && close != ']') {
					sb_putc(&out, close);
					*i += 2;
					continue;
				}
				(*i)++;
				break;
			}
			sb_putc(&out, s[(*i)++]);
		}
	} else {
		while (s[*i] && s[*i] != ' ' && s[*i] != '\t' && s[*i] != '\n' && s[*i] != '\r' &&
		       s[*i] != '(' && s[*i] != ',' && s[*i] != ')')
			sb_putc(&out, s[(*i)++]);
	}
	char *r = strdup(out.ptr ? out.ptr : "");
	sb_free(&out);
	return r;
}

static void skip_space(const char *s, size_t *i)
{
	while (s[*i] == ' ' || s[*i] == '\t' || s[*i] == '\n' || s[*i] == '\r')
		(*i)++;
}

/* True when the definition tail names a table constraint rather than a column. */
static int is_table_constraint(const char *word)
{
	return str_ieq(word, "constraint") || str_ieq(word, "primary") || str_ieq(word, "unique") ||
	       str_ieq(word, "check") || str_ieq(word, "foreign");
}

/* True for the keywords that end a declared type and begin a column constraint. */
static int starts_column_constraint(const char *word)
{
	return str_ieq(word, "constraint") || str_ieq(word, "primary") || str_ieq(word, "not") ||
	       str_ieq(word, "null") || str_ieq(word, "unique") || str_ieq(word, "check") ||
	       str_ieq(word, "default") || str_ieq(word, "collate") || str_ieq(word, "references") ||
	       str_ieq(word, "generated") || str_ieq(word, "as");
}

/* Case-insensitive substring search over a NUL-terminated string. */
static int contains_ci(const char *hay, const char *needle)
{
	return mem_ifind(hay, strlen(hay), needle, strlen(needle)) >= 0;
}

/* Pulls the column names out of a CREATE TABLE statement. tracer only ever
 * reads tables it knows by name, but their column order differs between
 * versions of both applications, so the names come from the schema rather than
 * being hardcoded. */
static int parse_columns(const char *sql, ColumnSet *out)
{
	out->names = NULL;
	out->real_affinity = NULL;
	out->n = 0;
	out->rowid_alias = -1;
	if (!sql)
		return -1;

	/* Find the '(' that opens the column list, skipping any quoted table name. */
	size_t i = 0;
	while (sql[i] && sql[i] != '(') {
		if (is_ident_quote(sql[i])) {
			char close = closing_quote(sql[i]);
			i++;
			while (sql[i] && sql[i] != close)
				i++;
			if (sql[i])
				i++;
			continue;
		}
		i++;
	}
	if (sql[i] != '(')
		return -1;
	size_t body_start = ++i;

	/* Locate the matching ')' so "WITHOUT ROWID" can be spotted after it. */
	int depth = 1;
	size_t j = i;
	for (; sql[j]; j++) {
		if (is_ident_quote(sql[j])) {
			char close = closing_quote(sql[j]);
			j++;
			while (sql[j] && sql[j] != close)
				j++;
			if (!sql[j])
				break;
			continue;
		}
		if (sql[j] == '(')
			depth++;
		else if (sql[j] == ')' && --depth == 0)
			break;
	}
	if (sql[j] == ')' && contains_ci(sql + j, "without rowid"))
		return -1;
	size_t body_end = sql[j] == ')' ? j : strlen(sql);

	size_t cap = 8;
	out->names = xmalloc(cap * sizeof *out->names);
	out->real_affinity = xmalloc(cap);

	i = body_start;
	depth = 0;
	while (i < body_end) {
		skip_space(sql, &i);
		size_t start = i;
		/* Advance to the top-level comma that ends this definition. */
		size_t k = i;
		while (k < body_end) {
			if (is_ident_quote(sql[k])) {
				char close = closing_quote(sql[k]);
				k++;
				while (k < body_end && sql[k] != close)
					k++;
				k++;
				continue;
			}
			if (sql[k] == '(')
				depth++;
			else if (sql[k] == ')')
				depth--;
			else if (sql[k] == ',' && depth == 0)
				break;
			k++;
		}

		if (start < k) {
			size_t p = start;
			char *first = take_ident(sql, &p);
			if (*first && !is_table_constraint(first)) {
				if ((size_t)out->n == cap) {
					cap *= 2;
					out->names = xrealloc(out->names, cap * sizeof *out->names);
					out->real_affinity = xrealloc(out->real_affinity, cap);
				}
				out->names[out->n] = first;

				/* Split the rest into the declared type and the constraints
				 * that follow it, so neither is read for the other's keywords. */
				Sb type;
				sb_init(&type);
				size_t q = p;
				while (q < k) {
					skip_space(sql, &q);
					if (q >= k)
						break;
					if (sql[q] == '(') { /* a size like VARCHAR(20); no effect */
						int d = 0;
						while (q < k) {
							if (sql[q] == '(')
								d++;
							else if (sql[q] == ')' && --d == 0) {
								q++;
								break;
							}
							q++;
						}
						continue;
					}
					size_t w = q;
					char *word = take_ident(sql, &w);
					if (starts_column_constraint(word)) {
						free(word);
						break;
					}
					if (type.len)
						sb_putc(&type, ' ');
					sb_puts(&type, word);
					free(word);
					q = w;
				}
				char *constraints = xmalloc(k - q + 1);
				memcpy(constraints, sql + q, k - q);
				constraints[k - q] = '\0';

				/* SQLite converts stored integers to floats when reading a
				 * column whose declared type asks for REAL affinity. */
				const char *t = type.ptr ? type.ptr : "";
				out->real_affinity[out->n] = (char)(!contains_ci(t, "int") &&
				                                    !contains_ci(t, "char") && !contains_ci(t, "clob") &&
				                                    !contains_ci(t, "text") && !contains_ci(t, "blob") &&
				                                    (contains_ci(t, "real") || contains_ci(t, "floa") ||
				                                     contains_ci(t, "doub")));
				/* An INTEGER PRIMARY KEY column is an alias for the rowid: the
				 * record stores NULL and the key itself holds the value. */
				if (str_ieq(t, "integer") && contains_ci(constraints, "primary") &&
				    contains_ci(constraints, "key") && !contains_ci(constraints, "desc"))
					out->rowid_alias = out->n;

				free(constraints);
				sb_free(&type);
				out->n++;
			} else {
				free(first);
			}
		}
		i = k + 1;
		depth = 0;
	}
	return out->n > 0 ? 0 : -1;
}

static void columnset_free(ColumnSet *cs)
{
	for (int i = 0; i < cs->n; i++)
		free(cs->names[i]);
	free(cs->names);
	free(cs->real_affinity);
	cs->names = NULL;
	cs->real_affinity = NULL;
	cs->n = 0;
}

/* ---------- table scan ---------- */

typedef struct {
	uint32_t pgno;
	unsigned char *buf;
	unsigned ncell;
	unsigned idx;
	int leaf;
	int took_right;
} Level;

typedef struct {
	uint64_t serial;
	size_t off;      /* offset of the value inside the payload */
	size_t len;
	int decoded;
} ColSlot;

struct SqScan {
	SqDb *db;
	uint32_t root;
	Level stack[SQ_MAX_DEPTH];
	int depth;
	long long budget; /* page visits left, so a corrupt cycle cannot hang */

	ColumnSet cols;

	/* current row */
	long long rowid;
	unsigned char *payload;
	size_t payload_cap;
	size_t total;    /* full payload size */
	size_t have;     /* bytes materialized so far */
	uint32_t next_overflow;
	ColSlot *slots;
	int nslots;
	SqValue *vals;
};

static const SqValue SQ_NULL_VALUE = {SQ_NULL, 0, 0, NULL, 0};

static SqScan *scan_new(SqDb *db, uint32_t root, ColumnSet cols)
{
	SqScan *sc = xmalloc(sizeof *sc);
	memset(sc, 0, sizeof *sc);
	sc->db = db;
	sc->cols = cols;
	/* A cycle in a corrupt B-tree would otherwise spin forever. Every page in
	 * the file may legitimately be visited once; four times that is slack. */
	sc->budget = (long long)db->page_count * 4 + 1024;
	sc->root = root;
	sc->depth = 1;
	sc->stack[0].pgno = root;
	sc->stack[0].buf = xmalloc(db->page_size);
	sc->stack[0].leaf = -1; /* header not read yet */
	sc->slots = xmalloc((size_t)cols.n * sizeof *sc->slots);
	sc->vals = xmalloc((size_t)cols.n * sizeof *sc->vals);
	return sc;
}

/* Walks sqlite_master looking for `table`, returning its root page and, when
 * `sql_out` is given, a copy of its CREATE statement. */
static uint32_t find_table(SqDb *db, const char *table, char **sql_out)
{
	if (sql_out)
		*sql_out = NULL;

	/* sqlite_master is itself a table B-tree, always rooted at page 1, with a
	 * column order fixed by the format. Naming those columns here is what
	 * bootstraps every other lookup. */
	static const char *const MASTER_COLS[] = {"type", "name", "tbl_name", "rootpage", "sql"};
	ColumnSet cols;
	cols.n = 5;
	cols.rowid_alias = -1;
	cols.names = xmalloc(5 * sizeof *cols.names);
	cols.real_affinity = xmalloc(5);
	for (int i = 0; i < 5; i++) {
		cols.names[i] = strdup(MASTER_COLS[i]);
		cols.real_affinity[i] = 0;
	}

	SqScan *boot = scan_new(db, 1, cols);
	uint32_t root = 0;
	size_t want = strlen(table);
	while (sq_next(boot)) {
		size_t tlen = 0, nlen = 0;
		const char *type = sq_text(boot, 0, &tlen);
		if (!type || tlen != 5 || memcmp(type, "table", 5) != 0)
			continue;
		const char *name = sq_text(boot, 1, &nlen);
		if (!name || nlen != want || memcmp(name, table, want) != 0)
			continue;
		root = (uint32_t)sq_int(boot, 3, 0);
		if (sql_out) {
			size_t slen = 0;
			const char *sql = sq_text(boot, 4, &slen);
			if (sql) {
				*sql_out = xmalloc(slen + 1);
				memcpy(*sql_out, sql, slen);
				(*sql_out)[slen] = '\0';
			}
		}
		break;
	}
	sq_scan_free(boot);
	return root;
}

int sq_table_exists(SqDb *db, const char *table)
{
	return db && find_table(db, table, NULL) != 0;
}

SqScan *sq_scan(SqDb *db, const char *table)
{
	if (!db)
		return NULL;
	char *sql = NULL;
	uint32_t root = find_table(db, table, &sql);
	if (!root) {
		free(sql);
		return NULL;
	}

	ColumnSet cols;
	if (parse_columns(sql, &cols) != 0) {
		/* Either the schema could not be read or the table is WITHOUT ROWID,
		 * which keeps its rows in an index B-tree this reader does not walk. */
		warn("%s: cannot read table %s", db->path, table);
		free(sql);
		columnset_free(&cols);
		return NULL;
	}
	free(sql);
	return scan_new(db, root, cols);
}

void sq_scan_free(SqScan *sc)
{
	if (!sc)
		return;
	for (int i = 0; i < sc->depth; i++)
		free(sc->stack[i].buf);
	columnset_free(&sc->cols);
	free(sc->payload);
	free(sc->slots);
	free(sc->vals);
	free(sc);
}

int sq_col(const SqScan *sc, const char *name)
{
	if (!sc)
		return -1;
	for (int i = 0; i < sc->cols.n; i++)
		if (str_ieq(sc->cols.names[i], name))
			return i;
	return -1;
}

int sq_ncols(const SqScan *sc)
{
	return sc ? sc->cols.n : 0;
}

/* Reads the header of the page a level points at. Returns 0 on success. */
static int level_load(SqScan *sc, Level *lv)
{
	if (load_page(sc->db, lv->pgno, lv->buf) != 0)
		return -1;
	/* Page 1 carries the 100-byte file header ahead of its page header. */
	unsigned base = lv->pgno == 1 ? 100 : 0;
	unsigned char type = lv->buf[base];
	if (type == 0x0d)
		lv->leaf = 1;
	else if (type == 0x05)
		lv->leaf = 0;
	else
		return -1; /* index page: not part of a table B-tree */
	lv->ncell = be16(lv->buf + base + 3);
	lv->idx = 0;
	lv->took_right = 0;
	unsigned hdr_len = lv->leaf ? 8u : 12u;
	if (base + hdr_len + lv->ncell * 2u > sc->db->usable)
		return -1;
	return 0;
}

static unsigned cell_offset(const SqScan *sc, const Level *lv, unsigned i)
{
	unsigned base = lv->pgno == 1 ? 100 : 0;
	unsigned hdr_len = lv->leaf ? 8u : 12u;
	unsigned off = be16(lv->buf + base + hdr_len + i * 2u);
	return off < sc->db->usable ? off : 0;
}

static void payload_reserve(SqScan *sc, size_t n)
{
	if (n <= sc->payload_cap)
		return;
	size_t cap = sc->payload_cap ? sc->payload_cap : 512;
	while (cap < n)
		cap *= 2;
	sc->payload = xrealloc(sc->payload, cap);
	sc->payload_cap = cap;
}

/* Pulls further overflow pages in until at least `n` bytes are available. The
 * buffer is sized for the whole payload up front, so materializing more never
 * moves it and pointers already handed out stay valid. */
static void payload_ensure(SqScan *sc, size_t n)
{
	if (n > sc->total)
		n = sc->total;
	unsigned per_page = sc->db->usable - 4;
	while (sc->have < n && sc->next_overflow) {
		unsigned char *page = xmalloc(sc->db->page_size);
		if (load_page(sc->db, sc->next_overflow, page) != 0) {
			free(page);
			sc->next_overflow = 0;
			break;
		}
		uint32_t next = be32(page);
		size_t want = sc->total - sc->have;
		if (want > per_page)
			want = per_page;
		memcpy(sc->payload + sc->have, page + 4, want);
		sc->have += want;
		sc->next_overflow = next;
		free(page);
	}
	if (sc->have < n) {
		/* Truncated chain: pad rather than expose uninitialized memory. */
		memset(sc->payload + sc->have, 0, n - sc->have);
		sc->have = n;
	}
}

/* Decodes the record header, recording where each column's bytes will land.
 * Values themselves are left for sq_get(). */
static int decode_header(SqScan *sc)
{
	for (int i = 0; i < sc->cols.n; i++) {
		sc->slots[i].decoded = 0;
		sc->slots[i].serial = 0;
		sc->slots[i].off = 0;
		sc->slots[i].len = 0;
		sc->vals[i] = SQ_NULL_VALUE;
	}
	sc->nslots = 0;

	payload_ensure(sc, 9 < sc->total ? 9 : sc->total);
	uint64_t hdr_size = 0;
	int n = get_varint(sc->payload, sc->have, &hdr_size);
	if (n == 0 || hdr_size > sc->total)
		return -1;
	payload_ensure(sc, (size_t)hdr_size);

	size_t p = (size_t)n;
	size_t body = (size_t)hdr_size;
	int col = 0;
	while (p < hdr_size && col < sc->cols.n) {
		uint64_t serial = 0;
		int k = get_varint(sc->payload + p, (size_t)hdr_size - p, &serial);
		if (k == 0)
			break;
		p += (size_t)k;

		size_t len;
		switch (serial) {
		case 0: case 8: case 9: case 10: case 11: len = 0; break;
		case 1: len = 1; break;
		case 2: len = 2; break;
		case 3: len = 3; break;
		case 4: len = 4; break;
		case 5: len = 6; break;
		case 6: case 7: len = 8; break;
		default: len = (size_t)((serial - 12) / 2); break;
		}
		if (body + len > sc->total)
			return -1;
		sc->slots[col].serial = serial;
		sc->slots[col].off = body;
		sc->slots[col].len = len;
		body += len;
		col++;
	}
	sc->nslots = col;
	return 0;
}

/* Reads the cell the top level points at into the payload buffer. */
static int read_leaf_cell(SqScan *sc, Level *lv)
{
	unsigned off = cell_offset(sc, lv, lv->idx);
	if (off == 0)
		return -1;
	const unsigned char *cell = lv->buf + off;
	size_t avail = sc->db->usable - off;

	uint64_t payload_size = 0, rowid = 0;
	int n = get_varint(cell, avail, &payload_size);
	if (n == 0)
		return -1;
	size_t p = (size_t)n;
	n = get_varint(cell + p, avail - p, &rowid);
	if (n == 0)
		return -1;
	p += (size_t)n;

	if (payload_size > SQ_MAX_PAYLOAD)
		return -1;

	/* How much of the payload lives on this page; the rest spills to an
	 * overflow chain. These are the sizes SQLite's own btree layer computes. */
	uint32_t U = sc->db->usable;
	uint32_t X = U - 35;
	size_t local;
	if (payload_size <= X) {
		local = (size_t)payload_size;
	} else {
		uint32_t M = ((U - 12) * 32 / 255) - 23;
		uint64_t K = M + ((payload_size - M) % (U - 4));
		local = K <= X ? (size_t)K : M;
	}
	if (p + local > avail)
		return -1;

	sc->rowid = (long long)rowid;
	sc->total = (size_t)payload_size;
	payload_reserve(sc, sc->total ? sc->total : 1);
	memcpy(sc->payload, cell + p, local);
	sc->have = local;
	sc->next_overflow = 0;
	if (local < sc->total) {
		if (p + local + 4 > avail)
			return -1;
		sc->next_overflow = be32(cell + p + local);
	}
	return decode_header(sc);
}

int sq_next(SqScan *sc)
{
	if (!sc)
		return 0;
	while (sc->depth > 0) {
		Level *lv = &sc->stack[sc->depth - 1];

		if (lv->leaf < 0) { /* freshly pushed, header not read yet */
			if (sc->budget-- <= 0)
				return 0;
			if (level_load(sc, lv) != 0) {
				free(lv->buf);
				sc->depth--;
				continue;
			}
		}

		if (lv->leaf) {
			while (lv->idx < lv->ncell) {
				int ok = read_leaf_cell(sc, lv) == 0;
				lv->idx++;
				if (ok)
					return 1;
			}
			free(lv->buf);
			sc->depth--;
			continue;
		}

		/* Interior page: descend through each child, then the rightmost. */
		uint32_t child = 0;
		unsigned base = lv->pgno == 1 ? 100 : 0;
		if (lv->idx < lv->ncell) {
			unsigned off = cell_offset(sc, lv, lv->idx);
			lv->idx++;
			if (off == 0 || off + 4 > sc->db->usable)
				continue;
			child = be32(lv->buf + off);
		} else if (!lv->took_right) {
			lv->took_right = 1;
			child = be32(lv->buf + base + 8);
		} else {
			free(lv->buf);
			sc->depth--;
			continue;
		}

		if (child == 0 || sc->depth >= SQ_MAX_DEPTH)
			continue;
		Level *next = &sc->stack[sc->depth++];
		next->pgno = child;
		next->buf = xmalloc(sc->db->page_size);
		next->leaf = -1;
	}
	return 0;
}

long long sq_rowid(const SqScan *sc)
{
	return sc ? sc->rowid : 0;
}

/* Interior table cells are (left child, key), ordered, where the key is the
 * largest rowid anywhere under that child. Descending is a matter of taking the
 * first child whose key is not below the target, or the rightmost pointer. */
int sq_seek(SqScan *sc, long long rowid)
{
	if (!sc)
		return 0;
	/* Restart from the root; a scan that ran to the end has already popped and
	 * freed every level. */
	while (sc->depth > 0)
		free(sc->stack[--sc->depth].buf);
	sc->depth = 1;
	sc->stack[0].pgno = sc->root;
	sc->stack[0].buf = xmalloc(sc->db->page_size);
	sc->stack[0].leaf = -1;

	for (int guard = 0; guard < SQ_MAX_DEPTH; guard++) {
		Level *lv = &sc->stack[sc->depth - 1];
		if (lv->leaf < 0 && level_load(sc, lv) != 0)
			return 0;
		unsigned base = lv->pgno == 1 ? 100 : 0;

		if (lv->leaf) {
			for (unsigned i = 0; i < lv->ncell; i++) {
				unsigned off = cell_offset(sc, lv, i);
				if (off == 0)
					continue;
				uint64_t payload = 0, key = 0;
				size_t avail = sc->db->usable - off;
				int n = get_varint(lv->buf + off, avail, &payload);
				if (n == 0 || get_varint(lv->buf + off + n, avail - (size_t)n, &key) == 0)
					continue;
				if ((long long)key != rowid)
					continue;
				lv->idx = i;
				int ok = read_leaf_cell(sc, lv) == 0;
				lv->idx = i + 1; /* leave the cursor just past this row */
				return ok;
			}
			return 0;
		}

		uint32_t child = 0;
		for (unsigned i = 0; i < lv->ncell && !child; i++) {
			unsigned off = cell_offset(sc, lv, i);
			if (off == 0 || off + 4 > sc->db->usable)
				continue;
			uint64_t key = 0;
			if (get_varint(lv->buf + off + 4, sc->db->usable - off - 4, &key) == 0)
				continue;
			if ((long long)key >= rowid) {
				child = be32(lv->buf + off);
				lv->idx = i + 1;
			}
		}
		if (!child) {
			child = be32(lv->buf + base + 8);
			lv->idx = lv->ncell;
			lv->took_right = 1;
		}
		if (!child || sc->depth >= SQ_MAX_DEPTH)
			return 0;
		Level *next = &sc->stack[sc->depth++];
		next->pgno = child;
		next->buf = xmalloc(sc->db->page_size);
		next->leaf = -1;
	}
	return 0;
}

const SqValue *sq_get(SqScan *sc, int col)
{
	if (!sc || col < 0 || col >= sc->cols.n)
		return &SQ_NULL_VALUE;
	if (col >= sc->nslots) {
		/* A column added by ALTER TABLE after this row was written. */
		return &SQ_NULL_VALUE;
	}
	ColSlot *s = &sc->slots[col];
	if (s->decoded)
		return &sc->vals[col];

	payload_ensure(sc, s->off + s->len);
	const unsigned char *p = sc->payload + s->off;
	SqValue v = SQ_NULL_VALUE;

	/* Serial types 1-6 are big-endian two's-complement integers of 1, 2, 3, 4,
	 * 6 and 8 bytes. All but the widest are sign-extended by subtraction, which
	 * stays inside the signed range and so avoids conversion that C leaves
	 * implementation-defined. */
	switch (s->serial) {
	case 0:
		break;
	case 1:
	case 2:
	case 3:
	case 4:
	case 5: {
		static const int WIDTH[] = {0, 1, 2, 3, 4, 6};
		int w = WIDTH[s->serial];
		long long u = 0;
		for (int i = 0; i < w; i++)
			u = (u << 8) | p[i];
		long long sign = 1LL << (w * 8 - 1);
		if (u & sign)
			u -= sign << 1;
		v.type = SQ_INT;
		v.i = u;
		break;
	}
	case 6: {
		uint64_t u = 0;
		for (int i = 0; i < 8; i++)
			u = (u << 8) | p[i];
		int64_t signed_val;
		memcpy(&signed_val, &u, sizeof signed_val);
		v.type = SQ_INT;
		v.i = signed_val;
		break;
	}
	case 7: {
		uint64_t u = 0;
		for (int i = 0; i < 8; i++)
			u = (u << 8) | p[i];
		double d;
		memcpy(&d, &u, sizeof d);
		v.type = SQ_REAL;
		v.r = d;
		break;
	}
	case 8:
		v.type = SQ_INT;
		v.i = 0;
		break;
	case 9:
		v.type = SQ_INT;
		v.i = 1;
		break;
	case 10:
	case 11:
		break; /* reserved by the format; read as NULL */
	default:
		v.type = (s->serial & 1) ? SQ_TEXT : SQ_BLOB;
		v.ptr = (const char *)p;
		v.len = s->len;
		break;
	}

	if (v.type == SQ_NULL && col == sc->cols.rowid_alias) {
		v.type = SQ_INT;
		v.i = sc->rowid;
	}
	/* REAL affinity: an exact integer is stored as one and widened on read. */
	if (v.type == SQ_INT && sc->cols.real_affinity[col]) {
		v.type = SQ_REAL;
		v.r = (double)v.i;
	}

	sc->vals[col] = v;
	s->decoded = 1;
	return &sc->vals[col];
}

const char *sq_text(SqScan *sc, int col, size_t *len)
{
	const SqValue *v = sq_get(sc, col);
	if (v->type != SQ_TEXT && v->type != SQ_BLOB) {
		if (len)
			*len = 0;
		return NULL;
	}
	if (len)
		*len = v->len;
	return v->ptr;
}

size_t sq_size(const SqScan *sc, int col)
{
	if (!sc || col < 0 || col >= sc->nslots)
		return 0;
	return sc->slots[col].serial >= 12 ? sc->slots[col].len : 0;
}

long long sq_int(SqScan *sc, int col, long long dflt)
{
	const SqValue *v = sq_get(sc, col);
	if (v->type == SQ_INT)
		return v->i;
	if (v->type == SQ_REAL)
		return (long long)v->r;
	return dflt;
}
