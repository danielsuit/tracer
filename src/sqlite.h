/* sqlite.h - a read-only reader for SQLite database files.
 *
 * OpenCode and Cursor keep their history in SQLite rather than JSONL, so
 * tracer needs to read the format directly to stay dependency-free. This is
 * deliberately not a SQL engine: it opens a file, finds a table in the schema,
 * and walks that table's B-tree handing back one row at a time. That is the
 * whole of what the two agent parsers need.
 *
 * Both applications are usually running while tracer reads their files, so the
 * write-ahead log is not optional: pages committed to the -wal but not yet
 * checkpointed into the main file would otherwise be missed, silently
 * returning stale rows. sq_open() replays the log the same way SQLite's own
 * recovery does - salt and checksum validated, everything after the last
 * commit frame discarded - and serves those pages in preference to the
 * main file. Nothing is ever written, and no lock is taken.
 *
 * Row payloads are materialized lazily. A scan decodes only the record header
 * up front, so filtering a large table on its first column (Cursor's
 * cursorDiskKV has ~380k blob values) never pays for the overflow chains of
 * the rows it rejects.
 */
#ifndef TRACER_SQLITE_H
#define TRACER_SQLITE_H

#include <stddef.h>

typedef struct SqDb SqDb;
typedef struct SqScan SqScan;

typedef enum {
	SQ_NULL,
	SQ_INT,
	SQ_REAL,
	SQ_TEXT,
	SQ_BLOB
} SqType;

typedef struct {
	SqType type;
	long long i;   /* SQ_INT */
	double r;      /* SQ_REAL */
	const char *ptr; /* SQ_TEXT / SQ_BLOB; not NUL-terminated */
	size_t len;
} SqValue;

/* Opens the database (and its -wal, when present) for reading. Returns NULL if
 * the file is missing, is not a SQLite database, or uses a text encoding other
 * than UTF-8. */
SqDb *sq_open(const char *path);
void sq_close(SqDb *db);

int sq_table_exists(SqDb *db, const char *table);

/* Starts a full scan of `table` in rowid order. Returns NULL when the table is
 * absent or is WITHOUT ROWID (which stores rows in an index B-tree instead). */
SqScan *sq_scan(SqDb *db, const char *table);
void sq_scan_free(SqScan *sc);

/* Index of a column by name, or -1. Comparison is case-insensitive, matching
 * SQLite's own identifier rules for ASCII. */
int sq_col(const SqScan *sc, const char *name);
int sq_ncols(const SqScan *sc);

/* Advances to the next row. Returns 1 when one is available, 0 at the end. */
int sq_next(SqScan *sc);
long long sq_rowid(const SqScan *sc);

/* Jumps straight to one row by descending the B-tree on its key, so a caller
 * that already knows which rows it wants does not have to scan past the ones it
 * does not. Returns 1 when the row exists, and leaves it current: sq_get() reads
 * it, and the next sq_next() moves past it. */
int sq_seek(SqScan *sc, long long rowid);

/* Returns the column's value, never NULL: an out-of-range or absent column
 * reads as SQ_NULL. Pointers into text/blob values stay valid until the next
 * sq_next() on the same scan. */
const SqValue *sq_get(SqScan *sc, int col);
/* Text or blob bytes, or NULL when the column is NULL or numeric. */
const char *sq_text(SqScan *sc, int col, size_t *len);
long long sq_int(SqScan *sc, int col, long long dflt);
/* Byte length of a text or blob column, read from the record header without
 * materializing the value. Lets a scan total up sizes without paying for the
 * overflow chains behind them. */
size_t sq_size(const SqScan *sc, int col);

#endif
