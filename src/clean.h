/* clean.h - the data cleaning pass.
 *
 * Three things happen here, in this order, to every free-text string in an
 * exported session:
 *
 *   1. Identity anonymization - the OS username (and any extra handles you
 *      configure) is replaced by a stable salt-free hash, "user_<8 hex>", so
 *      the same person maps to the same token across every export.
 *   2. Secret and PII redaction - literal scanners for ~26 credential and PII
 *      shapes plus a Shannon-entropy check on long quoted strings. Matches are
 *      replaced with [REDACTED].
 *   3. Structural cleanup - ANSI escape stripping, trailing-whitespace trim,
 *      and (at strict level) large-blob summarizing and oversized-string
 *      truncation.
 *
 * A scan-only mode collects the same findings without rewriting anything, which
 * is what `tracer scan` reports.
 */
#ifndef TRACER_CLEAN_H
#define TRACER_CLEAN_H

#include "fsutil.h"
#include "json.h"
#include "util.h"

typedef enum {
	RK_JWT,
	RK_JWT_PARTIAL,
	RK_DB_URL,
	RK_ANTHROPIC_KEY,
	RK_OPENAI_KEY,
	RK_GOOGLE_API_KEY,
	RK_GROQ_KEY,
	RK_TELEGRAM_TOKEN,
	RK_FLYIO_TOKEN,
	RK_ETH_PRIVATE_KEY,
	RK_HF_TOKEN,
	RK_GITHUB_TOKEN,
	RK_GITHUB_PAT,
	RK_PYPI_TOKEN,
	RK_NPM_TOKEN,
	RK_AWS_KEY,
	RK_AWS_SECRET,
	RK_SLACK_TOKEN,
	RK_DISCORD_WEBHOOK,
	RK_PRIVATE_KEY,
	RK_GENERIC_SECRET,
	RK_BEARER,
	RK_IP_ADDRESS,
	RK_PASSWORD_VALUE,
	RK_EMAIL,
	RK_HIGH_ENTROPY,
	RK_CUSTOM_STRING,
	RK_COUNT
} RedactKind;

const char *redact_kind_name(RedactKind k);

typedef enum {
	CLEAN_OFF = 0,     /* normalize only, never rewrite content */
	CLEAN_STANDARD,    /* anonymize + redact + ANSI strip + whitespace trim */
	CLEAN_STRICT       /* + summarize large blobs + truncate huge strings */
} CleanLevel;

typedef struct {
	CleanLevel level;
	int scan_only;             /* count findings, leave strings untouched */
	size_t max_string_bytes;   /* 0 = no truncation */

	/* identity */
	char *username;
	char *username_hash;
	char *home;
	StrList extra_names;       /* extra usernames/handles */
	StrList extra_hashes;      /* parallel to extra_names */
	StrList custom_strings;    /* always-redact literals */

	/* counters */
	long long counts[RK_COUNT];
	long long anonymizations;
	long long ansi_stripped;
	long long blobs_summarized;
	long long strings_truncated;
	long long strings_scanned;
	long long bytes_scanned;
} Cleaner;

void cleaner_init(Cleaner *c, CleanLevel level);
void cleaner_add_username(Cleaner *c, const char *name);
void cleaner_add_custom_string(Cleaner *c, const char *s);
void cleaner_free(Cleaner *c);
long long cleaner_total_redactions(const Cleaner *c);

/* Cleans one normalized session record in place. Extra keys whose string values
 * must not be anonymized (agent-specific identifiers) may be passed as a
 * NULL-terminated array. */
void clean_session(Cleaner *c, Arena *a, Json *session, const char *const *extra_non_anon_keys);

/* Applies the identity and secret/PII passes to one string, but not the
 * structural cleanup (no ANSI stripping, blob summarizing, or truncation).
 * Returns an arena-allocated result; used by `tracer redact` to make the
 * content rewrites directly inspectable and testable. */
const char *clean_redact_only(Cleaner *c, Arena *a, const char *s, size_t len, size_t *out_len);

/* Returns 1 when a string looks like a large base64/binary payload that should
 * be left alone by the text scanners. */
int is_large_binary_string(const char *s, size_t len);

double shannon_entropy(const char *s, size_t len);

#endif
