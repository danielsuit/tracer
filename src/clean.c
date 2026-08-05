#include "clean.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "sha256.h"

#define REDACTED "[REDACTED]"
#define REDACTED_LEN (sizeof REDACTED - 1)

static const char *const KIND_NAMES[RK_COUNT] = {
    "jwt",         "jwt_partial",   "db_url",         "anthropic_key",  "openai_key",
    "google_api_key", "groq_key",   "telegram_token", "flyio_token",    "eth_private_key",
    "hf_token",    "github_token",  "github_pat",     "pypi_token",     "npm_token",
    "aws_key",     "aws_secret",    "slack_token",    "discord_webhook", "private_key",
    "generic_secret", "bearer",     "ip_address",     "password_value", "email",
    "high_entropy", "custom_string"};

const char *redact_kind_name(RedactKind k)
{
	return (k >= 0 && k < RK_COUNT) ? KIND_NAMES[k] : "unknown";
}

/* ---------------- character classes ---------------- */

enum {
	C_DIGIT = 1u << 0,
	C_ALPHA = 1u << 1,
	C_ALNUM = 1u << 2,
	C_WORD = 1u << 3,    /* [A-Za-z0-9_] */
	C_B64URL = 1u << 4,  /* [A-Za-z0-9_-] */
	C_B64 = 1u << 5,     /* [A-Za-z0-9+/=] */
	C_HEX = 1u << 6,
	C_SECRET = 1u << 7,  /* [A-Za-z0-9_/+=.-] */
	C_LOCAL = 1u << 8,   /* [A-Za-z0-9._%+-] */
	C_DOMAIN = 1u << 9,  /* [A-Za-z0-9.-] */
	C_UPDIG = 1u << 10,  /* [0-9A-Z] */
	C_SPACE = 1u << 11,
	C_NAME = 1u << 12,   /* [A-Za-z0-9_-] secret-name chars */
	C_SLACK = 1u << 13   /* [A-Za-z0-9-] */
};

static unsigned g_cls[256];

static void cls_init(void)
{
	if (g_cls['a'])
		return;
	for (int i = 0; i < 256; i++) {
		unsigned f = 0;
		int digit = (i >= '0' && i <= '9');
		int upper = (i >= 'A' && i <= 'Z');
		int lower = (i >= 'a' && i <= 'z');
		int alpha = upper || lower;
		int alnum = alpha || digit;
		if (digit) f |= C_DIGIT;
		if (alpha) f |= C_ALPHA;
		if (alnum) f |= C_ALNUM | C_WORD | C_B64URL | C_B64 | C_SECRET | C_LOCAL | C_DOMAIN | C_NAME | C_SLACK;
		if (i == '_') f |= C_WORD | C_B64URL | C_SECRET | C_LOCAL | C_NAME;
		if (i == '-') f |= C_B64URL | C_SECRET | C_LOCAL | C_DOMAIN | C_NAME | C_SLACK;
		if (i == '+') f |= C_B64 | C_SECRET | C_LOCAL;
		if (i == '/') f |= C_B64 | C_SECRET;
		if (i == '=') f |= C_B64 | C_SECRET;
		if (i == '.') f |= C_SECRET | C_LOCAL | C_DOMAIN;
		if (i == '%') f |= C_LOCAL;
		if (digit || upper) f |= C_UPDIG;
		if (digit || (i >= 'a' && i <= 'f') || (i >= 'A' && i <= 'F')) f |= C_HEX;
		if (i == ' ' || i == '\t' || i == '\n' || i == '\r' || i == '\f' || i == '\v') f |= C_SPACE;
		g_cls[i] = f;
	}
}

static inline int is_cls(unsigned char c, unsigned mask) { return (g_cls[c] & mask) != 0; }

static size_t run_of(const char *s, size_t n, size_t i, unsigned mask)
{
	size_t k = i;
	while (k < n && is_cls((unsigned char)s[k], mask))
		k++;
	return k - i;
}

static int lit_at(const char *s, size_t n, size_t i, const char *lit)
{
	size_t l = strlen(lit);
	return n - i >= l && memcmp(s + i, lit, l) == 0;
}

static int ilit_at(const char *s, size_t n, size_t i, const char *lit)
{
	size_t l = strlen(lit);
	if (n - i < l)
		return 0;
	for (size_t k = 0; k < l; k++)
		if (ascii_lower((unsigned char)s[i + k]) != ascii_lower((unsigned char)lit[k]))
			return 0;
	return 1;
}

static long find_sub(const char *hay, size_t hlen, size_t from, const char *needle)
{
	size_t nlen = strlen(needle);
	if (nlen == 0 || hlen < nlen)
		return -1;
	for (size_t i = from; i + nlen <= hlen; i++)
		if (memcmp(hay + i, needle, nlen) == 0)
			return (long)i;
	return -1;
}

/* ---------------- large binary payload detection ---------------- */

static const char *ANSI_START = "\x1b[";

/* Length of a CSI sequence at s[i], i.e. ESC '[' [0-9;?]* [ -/]* [@-~], or 0. */
static size_t csi_seq_len(const char *s, size_t n, size_t i)
{
	if (i + 1 >= n || (unsigned char)s[i] != 0x1b || s[i + 1] != '[')
		return 0;
	size_t j = i + 2;
	while (j < n && ((s[j] >= '0' && s[j] <= '9') || s[j] == ';' || s[j] == '?'))
		j++;
	while (j < n && (unsigned char)s[j] >= ' ' && (unsigned char)s[j] <= '/')
		j++;
	if (j < n && (unsigned char)s[j] >= '@' && (unsigned char)s[j] <= '~')
		return j + 1 - i;
	return 0;
}

/* One control byte in this many sampled bytes marks a string as a binary
 * payload. The sample is at least 4096 bytes, so this needs 64+ of them. */
#define BINARY_CTRL_RATIO 64

int is_large_binary_string(const char *s, size_t len)
{
	cls_init();
	if (len < 4096)
		return 0;

	size_t sample = len < 8192 ? len : 8192;
	if (len >= 5 && memcmp(s, "data:", 5) == 0) {
		size_t head = len < 128 ? len : 128;
		if (find_sub(s, head, 0, "base64,") >= 0)
			return 1;
	}

	/* Colour codes are common in long terminal output and stay text. Other
	 * control bytes only mean "binary" in bulk: a build log with one stray ESC
	 * or a lone 0x01 is still text, and skipping it here would exempt it from
	 * the identity and secret passes entirely. So count them and decide on
	 * density instead of bailing on the first one. */
	size_t b64_chars = 0;
	size_t nonspace = 0;
	size_t ctrl = 0;
	for (size_t i = 0; i < sample;) {
		unsigned char c = (unsigned char)s[i];
		if (c == 0x1b) {
			size_t skip = csi_seq_len(s, sample, i);
			if (skip) {
				i += skip;
				continue;
			}
			ctrl++; /* bare ESC */
			i++;
			continue;
		}
		if (c <= 0x08 || (c >= 0x0E && c <= 0x1F)) {
			ctrl++;
			i++;
			continue;
		}
		if (!is_cls(c, C_SPACE)) {
			nonspace++;
			if (is_cls(c, C_B64) && c != '=')
				b64_chars++;
		}
		i++;
	}
	if (ctrl >= sample / BINARY_CTRL_RATIO)
		return 1;

	/* Otherwise it is a blob only if it is one unbroken base64 payload, which
	 * may end in "xx==" or "xxx="; everything else must be whole quads. */
	if (nonspace < 4096)
		return 0;
	size_t pad = 0;
	for (size_t i = sample; i-- > 0 && pad < 2;) {
		if (is_cls((unsigned char)s[i], C_SPACE))
			continue;
		if (s[i] != '=')
			break;
		pad++;
	}
	if (b64_chars != nonspace - pad)
		return 0; /* '=' somewhere other than the tail, or a non-base64 byte */
	if (pad && nonspace < 4)
		return 0;
	size_t core = pad ? nonspace - 4 : nonspace;
	return core % 4 == 0 && core / 4 >= 1024;
}

double shannon_entropy(const char *s, size_t len)
{
	if (!len)
		return 0.0;
	unsigned counts[256] = {0};
	for (size_t i = 0; i < len; i++)
		counts[(unsigned char)s[i]]++;
	double h = 0.0;
	for (int i = 0; i < 256; i++) {
		if (!counts[i])
			continue;
		double p = (double)counts[i] / (double)len;
		h -= p * log2(p);
	}
	return h;
}

static int has_mixed_char_types(const char *s, size_t len)
{
	int up = 0, low = 0, dig = 0;
	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char)s[i];
		if (c >= 'A' && c <= 'Z') up = 1;
		else if (c >= 'a' && c <= 'z') low = 1;
		else if (c >= '0' && c <= '9') dig = 1;
	}
	return up && low && dig;
}

/* ---------------- allowlist ---------------- */

/* Well-known / documentation values that are not worth redacting. Mirrors
 * DataClaw's ALLOWLIST: any hit means the whole match is dropped. */
static int allowlisted(const char *m, size_t len)
{
	/* Substring matches, so entries must not appear inside a real secret:
	 * loopback and 0.0.0.0 are excluded by m_ip's prefix checks instead, since
	 * "0.0.0.0" is a substring of routable addresses like 240.0.0.0. */
	static const char *const literals[] = {
	    "noreply@", "@example.com", "@localhost", "@anthropic.com", "@github.com",
	    "@users.noreply.github.com", "AKIA[", "sk-ant-.*", "postgres://user:pass@",
	    "postgres://username:password@", "@pytest", "@tasks.", "@mcp.", "@server.",
	    "@app.", "@router.", "192.168.", "8.8.8.8", "8.8.4.4", "1.1.1.1", NULL};
	for (int i = 0; literals[i]; i++)
		if (find_sub(m, len, 0, literals[i]) >= 0)
			return 1;

	/* 10.x.x.x */
	long p = find_sub(m, len, 0, "10.");
	while (p >= 0) {
		size_t k = (size_t)p + 3;
		int dots = 0, digits = 0, ok = 1;
		while (k < len && (is_cls((unsigned char)m[k], C_DIGIT) || m[k] == '.')) {
			if (m[k] == '.') dots++;
			else digits++;
			k++;
		}
		if (dots < 2 || digits < 3) ok = 0;
		if (ok) return 1;
		p = find_sub(m, len, (size_t)p + 1, "10.");
	}

	/* 172.16.x.x - 172.31.x.x */
	p = find_sub(m, len, 0, "172.");
	while (p >= 0) {
		size_t k = (size_t)p + 4;
		if (k + 1 < len && is_cls((unsigned char)m[k], C_DIGIT) && is_cls((unsigned char)m[k + 1], C_DIGIT)) {
			int v = (m[k] - '0') * 10 + (m[k + 1] - '0');
			if (v >= 16 && v <= 31 && k + 2 < len && m[k + 2] == '.')
				return 1;
		}
		p = find_sub(m, len, (size_t)p + 1, "172.");
	}
	return 0;
}

/* ---------------- individual matchers ----------------
 * Each returns the match length at position i, or 0 for no match. */

static size_t m_jwt(const char *s, size_t n, size_t i)
{
	if (!lit_at(s, n, i, "eyJ"))
		return 0;
	size_t a = run_of(s, n, i + 3, C_B64URL);
	if (a < 20)
		return 0;
	size_t j = i + 3 + a;
	if (j >= n || s[j] != '.')
		return 0;
	size_t b = run_of(s, n, j + 1, C_B64URL);
	if (b < 20)
		return 0;
	j = j + 1 + b;
	if (j >= n || s[j] != '.')
		return 0;
	size_t c = run_of(s, n, j + 1, C_B64URL);
	if (c < 10)
		return 0;
	return (j + 1 + c) - i;
}

static size_t m_jwt_partial(const char *s, size_t n, size_t i)
{
	if (!lit_at(s, n, i, "eyJ"))
		return 0;
	size_t a = run_of(s, n, i + 3, C_B64URL);
	return a >= 15 ? 3 + a : 0;
}

static size_t m_db_url(const char *s, size_t n, size_t i, size_t *keep)
{
	size_t j;
	if (lit_at(s, n, i, "postgresql://"))
		j = i + 13;
	else if (lit_at(s, n, i, "postgres://"))
		j = i + 11;
	else
		return 0;
	/* Keep the scheme; the user, password and host are all sensitive. */
	*keep = j - i;
	/* user part: up to ':' */
	size_t u = j;
	while (u < n && s[u] != ':' && !is_cls((unsigned char)s[u], C_SPACE) && s[u] != '"' && s[u] != '\'' &&
	       s[u] != '`')
		u++;
	if (u == j || u >= n || s[u] != ':')
		return 0;
	/* password part: up to '@' */
	size_t p = u + 1;
	while (p < n && s[p] != '@' && !is_cls((unsigned char)s[p], C_SPACE))
		p++;
	if (p == u + 1 || p >= n || s[p] != '@')
		return 0;
	/* host part */
	size_t h = p + 1;
	while (h < n && !is_cls((unsigned char)s[h], C_SPACE) && s[h] != '"' && s[h] != '\'' && s[h] != '`')
		h++;
	if (h == p + 1)
		return 0;
	return h - i;
}

static size_t m_prefix_run(const char *s, size_t n, size_t i, const char *prefix, unsigned mask, size_t min)
{
	if (!lit_at(s, n, i, prefix))
		return 0;
	size_t pl = strlen(prefix);
	size_t r = run_of(s, n, i + pl, mask);
	return r >= min ? pl + r : 0;
}

static size_t m_google_api_key(const char *s, size_t n, size_t i)
{
	if (!lit_at(s, n, i, "AIzaSy"))
		return 0;
	size_t r = run_of(s, n, i + 6, C_B64URL);
	return r >= 33 ? 6 + 33 : 0;
}

static size_t m_telegram(const char *s, size_t n, size_t i, int at_boundary)
{
	if (!at_boundary)
		return 0;
	size_t d = run_of(s, n, i, C_DIGIT);
	if (d < 8 || d > 10)
		return 0;
	size_t j = i + d;
	if (j >= n || s[j] != ':')
		return 0;
	size_t r = run_of(s, n, j + 1, C_B64URL);
	if (r < 35)
		return 0;
	size_t end = j + 1 + 35;
	if (end < n && is_cls((unsigned char)s[end], C_WORD))
		return 0;
	return end - i;
}

static size_t m_flyio(const char *s, size_t n, size_t i)
{
	if (!lit_at(s, n, i, "fm1_") && !lit_at(s, n, i, "fm2_"))
		return 0;
	size_t r = run_of(s, n, i + 4, C_B64);
	return r >= 20 ? 4 + r : 0;
}

static size_t m_eth_key(const char *s, size_t n, size_t i)
{
	if (!lit_at(s, n, i, "0x"))
		return 0;
	size_t r = run_of(s, n, i + 2, C_HEX);
	if (r < 56 || r > 64)
		return 0;
	size_t end = i + 2 + r;
	if (end < n && is_cls((unsigned char)s[end], C_WORD))
		return 0;
	return end - i;
}

static size_t m_github_token(const char *s, size_t n, size_t i)
{
	if (!lit_at(s, n, i, "ghp_") && !lit_at(s, n, i, "gho_") && !lit_at(s, n, i, "ghs_") &&
	    !lit_at(s, n, i, "ghr_"))
		return 0;
	size_t r = run_of(s, n, i + 4, C_ALNUM);
	return r >= 30 ? 4 + r : 0;
}

static size_t m_github_pat(const char *s, size_t n, size_t i)
{
	if (!lit_at(s, n, i, "github_pat_"))
		return 0;
	size_t a = run_of(s, n, i + 11, C_ALNUM);
	if (a < 22)
		return 0;
	size_t j = i + 11 + a;
	if (j >= n || s[j] != '_')
		return 0;
	size_t b = run_of(s, n, j + 1, C_ALNUM);
	return b >= 59 ? (j + 1 + b) - i : 0;
}

static size_t m_aws_key(const char *s, size_t n, size_t i, size_t prev_ok)
{
	if (!prev_ok || !lit_at(s, n, i, "AKIA"))
		return 0;
	size_t r = run_of(s, n, i + 4, C_UPDIG);
	if (r < 16)
		return 0;
	size_t end = i + 4 + 16;
	if (end < n) {
		char c = s[end];
		if (is_cls((unsigned char)c, C_UPDIG) || c == ']' || c == '{' || c == '}')
			return 0;
	}
	return end - i;
}

/* (aws_secret_access_key\w*|secret_key)\s*[=:]\s*['"]?([A-Za-z0-9/+=]{40})['"]? */
static size_t m_aws_secret(const char *s, size_t n, size_t i, size_t *keep)
{
	size_t j;
	if (ilit_at(s, n, i, "aws_secret_access_key")) {
		j = i + 21;
		j += run_of(s, n, j, C_WORD);
	} else if (ilit_at(s, n, i, "secret_key")) {
		j = i + 10;
	} else {
		return 0;
	}
	j += run_of(s, n, j, C_SPACE);
	if (j >= n || (s[j] != '=' && s[j] != ':'))
		return 0;
	j++;
	j += run_of(s, n, j, C_SPACE);
	if (j < n && (s[j] == '"' || s[j] == '\''))
		j++;
	if (run_of(s, n, j, C_B64) < 40)
		return 0;
	/* Keep the variable name and any opening quote: only the value is secret. */
	*keep = j - i;
	return (j + 40) - i;
}

static size_t m_slack(const char *s, size_t n, size_t i)
{
	if (!lit_at(s, n, i, "xox"))
		return 0;
	if (i + 4 >= n)
		return 0;
	char t = s[i + 3];
	if (t != 'b' && t != 'p' && t != 's' && t != 'a')
		return 0;
	if (s[i + 4] != '-')
		return 0;
	size_t r = run_of(s, n, i + 5, C_SLACK);
	return r >= 20 ? 5 + r : 0;
}

static size_t m_discord_webhook(const char *s, size_t n, size_t i)
{
	size_t j;
	if (lit_at(s, n, i, "https://"))
		j = i + 8;
	else if (lit_at(s, n, i, "http://"))
		j = i + 7;
	else
		return 0;
	if (lit_at(s, n, j, "discord.com/api/webhooks/"))
		j += 25;
	else if (lit_at(s, n, j, "discordapp.com/api/webhooks/"))
		j += 28;
	else
		return 0;
	size_t d = run_of(s, n, j, C_DIGIT);
	if (d == 0)
		return 0;
	j += d;
	if (j >= n || s[j] != '/')
		return 0;
	size_t r = run_of(s, n, j + 1, C_B64URL);
	return r >= 20 ? (j + 1 + r) - i : 0;
}

static size_t m_private_key(const char *s, size_t n, size_t i)
{
	static const char *const kinds[] = {"RSA ", "EC ", "DSA ", "OPENSSH ", "", NULL};
	if (!lit_at(s, n, i, "-----BEGIN "))
		return 0;
	size_t j = i + 11;
	size_t body = 0;
	for (int k = 0; kinds[k]; k++) {
		size_t kl = strlen(kinds[k]);
		if (lit_at(s, n, j, kinds[k]) && lit_at(s, n, j + kl, "PRIVATE KEY-----")) {
			body = j + kl + 16;
			break;
		}
	}
	if (!body)
		return 0;
	long e = find_sub(s, n, body, "-----END ");
	if (e < 0)
		return 0;
	size_t p = (size_t)e + 9;
	for (int k = 0; kinds[k]; k++) {
		size_t kl = strlen(kinds[k]);
		if (lit_at(s, n, p, kinds[k]) && lit_at(s, n, p + kl, "PRIVATE KEY-----"))
			return (p + kl + 16) - i;
	}
	return 0;
}

/* [A-Za-z0-9_-]*?(auth|key|secret|token|password)['"]?(\s*[=:]\s*|\s+)['"]?[A-Za-z0-9_/+=.-]{16,}['"]? */
static size_t m_generic_secret(const char *s, size_t n, size_t i, int at_boundary, size_t *keep)
{
	static const char *const suffixes[] = {"auth", "key", "secret", "token", "password", NULL};
	if (!at_boundary)
		return 0;
	size_t namelen = run_of(s, n, i, C_NAME);
	if (namelen < 3)
		return 0;

	/* Non-greedy prefix: try the shortest name ending in a secret-ish word. */
	for (size_t k = 3; k <= namelen; k++) {
		int matched = 0;
		for (int t = 0; suffixes[t]; t++) {
			size_t sl = strlen(suffixes[t]);
			if (k >= sl && ilit_at(s, n, i + k - sl, suffixes[t])) {
				matched = 1;
				break;
			}
		}
		if (!matched)
			continue;

		/* The keyword must be followed directly by an assignment-ish delimiter.
		 * Without this, "counter_key\n<path>" would swallow the following path,
		 * because the value pattern also accepts whitespace as the separator. */
		size_t j = i + k;
		if (j >= n)
			return 0;
		if (s[j] != '=' && s[j] != ':' && s[j] != '"' && s[j] != '\'' && s[j] != ' ')
			continue;

		if (s[j] == '"' || s[j] == '\'')
			j++;
		size_t sp = run_of(s, n, j, C_SPACE);
		size_t after;
		if (j + sp < n && (s[j + sp] == '=' || s[j + sp] == ':')) {
			after = j + sp + 1;
			after += run_of(s, n, after, C_SPACE);
		} else if (sp > 0) {
			after = j + sp;
		} else {
			continue;
		}
		if (after < n && (s[after] == '"' || s[after] == '\''))
			after++;
		size_t r = run_of(s, n, after, C_SECRET);
		if (r < 16)
			continue;
		/* Keep the name and delimiter; a closing quote is left in place too so
		 * the surrounding structure still reads correctly. */
		*keep = after - i;
		return (after + r) - i;
	}
	return 0;
}

static size_t m_bearer(const char *s, size_t n, size_t i, size_t *keep)
{
	if (!lit_at(s, n, i, "Bearer"))
		return 0;
	size_t j = i + 6;
	size_t sp = run_of(s, n, j, C_SPACE);
	if (sp == 0)
		return 0;
	j += sp;
	size_t r = run_of(s, n, j, C_SECRET);
	if (r < 20)
		return 0;
	*keep = j - i; /* keep the "Bearer " scheme */
	return (j + r) - i;
}

static int octet_at(const char *s, size_t n, size_t i, size_t *len)
{
	size_t d = run_of(s, n, i, C_DIGIT);
	if (d == 0)
		return 0;
	if (d > 3)
		d = 3;
	/* Longest-first, like the regex alternation. */
	for (size_t take = d; take >= 1; take--) {
		if (take > 1 && s[i] == '0')
			continue; /* [1-9]?\d has no leading zero for 2-3 digits */
		int v = 0;
		for (size_t k = 0; k < take; k++)
			v = v * 10 + (s[i + k] - '0');
		if (v <= 255) {
			*len = take;
			return 1;
		}
	}
	return 0;
}

static size_t m_ip(const char *s, size_t n, size_t i, int at_word_boundary)
{
	if (!at_word_boundary)
		return 0;
	if (!is_cls((unsigned char)s[i], C_DIGIT))
		return 0;
	if (lit_at(s, n, i, "127.0.0.") || lit_at(s, n, i, "0.0.0.0") || lit_at(s, n, i, "255.255."))
		return 0;
	size_t j = i;
	for (int o = 0; o < 4; o++) {
		size_t l;
		if (!octet_at(s, n, j, &l))
			return 0;
		j += l;
		if (o < 3) {
			if (j >= n || s[j] != '.')
				return 0;
			j++;
		}
	}
	if (j < n && is_cls((unsigned char)s[j], C_WORD))
		return 0;
	return j - i;
}

/* (password|passwd|密码)\s*[=:]?\s*\n?\s*([A-Za-z0-9_/+=.-]{8,})\b
 * Deliberately has no word-boundary requirement, so it also fires inside an
 * identifier such as "IdentityPasswordResetToken". */
static size_t m_password_value(const char *s, size_t n, size_t i, size_t *keep)
{
	size_t j;
	if (ilit_at(s, n, i, "password"))
		j = i + 8;
	else if (ilit_at(s, n, i, "passwd"))
		j = i + 6;
	else if (lit_at(s, n, i, "\xe5\xaf\x86\xe7\xa0\x81")) /* 密码 */
		j = i + 6;
	else
		return 0;
	j += run_of(s, n, j, C_SPACE);

	/* The separator is optional, so try both readings: "PASSWORD=gateway" only
	 * reaches the 8-character minimum if '=' stays part of the value. */
	for (int consume_delim = 1; consume_delim >= 0; consume_delim--) {
		size_t k = j;
		if (consume_delim) {
			if (k >= n || (s[k] != '=' && s[k] != ':'))
				continue;
			k++;
		}
		k += run_of(s, n, k, C_SPACE);
		size_t end = k + run_of(s, n, k, C_SECRET);
		/* \b: the value must end on a word character. */
		while (end > k && !is_cls((unsigned char)s[end - 1], C_WORD))
			end--;
		if (end - k >= 8) {
			*keep = k - i; /* keep the "password=" lead-in */
			return end - i;
		}
	}
	return 0;
}

/* \b[A-Za-z0-9._%+-]{2,}@[A-Za-z0-9.-]+\.[A-Za-z]{2,}\b */
static size_t m_email(const char *s, size_t n, size_t i, int at_boundary)
{
	if (!at_boundary)
		return 0;
	size_t local = run_of(s, n, i, C_LOCAL);
	if (local < 2)
		return 0;
	size_t at = i + local;
	if (at >= n || s[at] != '@')
		return 0;
	size_t dom = run_of(s, n, at + 1, C_DOMAIN);
	if (dom < 4) /* need at least "a.bc" */
		return 0;
	/* Backtrack for `\.[A-Za-z]{2,}\b` at the end. */
	for (size_t end = at + 1 + dom; end > at + 1; end--) {
		if (end < n && is_cls((unsigned char)s[end], C_WORD))
			continue;
		size_t tld = 0;
		while (tld < end - (at + 1) && is_cls((unsigned char)s[end - 1 - tld], C_ALPHA))
			tld++;
		if (tld < 2)
			continue;
		size_t dot = end - tld - 1;
		if (dot <= at + 1 || s[dot] != '.')
			continue;
		return end - i;
	}
	return 0;
}

/* ['"][A-Za-z0-9_/+=.-]{40,}['"] with entropy + character-mix confirmation */
static size_t m_high_entropy(const char *s, size_t n, size_t i)
{
	if (s[i] != '"' && s[i] != '\'')
		return 0;
	size_t r = run_of(s, n, i + 1, C_SECRET);
	if (r < 40)
		return 0;
	size_t close = i + 1 + r;
	if (close >= n || (s[close] != '"' && s[close] != '\''))
		return 0;
	const char *inner = s + i + 1;
	if (!has_mixed_char_types(inner, r))
		return 0;
	if (shannon_entropy(inner, r) < 3.5)
		return 0;
	size_t dots = 0;
	for (size_t k = 0; k < r; k++)
		if (inner[k] == '.')
			dots++;
	if (dots > 2)
		return 0;
	return close + 1 - i;
}

/* ---------------- dispatch ---------------- */

static size_t match_custom(const Cleaner *c, const char *s, size_t n, size_t i, int at_boundary)
{
	for (size_t k = 0; k < c->custom_strings.len; k++) {
		const char *t = c->custom_strings.items[k];
		size_t tl = strlen(t);
		if (tl < 3 || n - i < tl)
			continue;
		if (mem_ifind(s + i, tl, t, tl) != 0)
			continue;
		if (tl >= 4) {
			/* \bTARGET\b */
			if (!at_boundary)
				continue;
			if (i + tl < n && is_cls((unsigned char)s[i + tl], C_WORD))
				continue;
		}
		return tl;
	}
	return 0;
}

/* Returns match length at i and sets *kind, or 0. Patterns are tried
 * most-specific first, so the narrowest credential shape wins at a position.
 *
 * On overlap the earliest start wins (see redact_into), which always covers the
 * whole secret. For name=value shapes *keep gives the number of leading bytes to
 * preserve, so "API_KEY=<secret>" keeps the name and redacts only the value. */
static size_t match_at(const Cleaner *c, const char *s, size_t n, size_t i, int *kind, size_t *keep)
{
	size_t len;
	int at_boundary = (i == 0) || !is_cls((unsigned char)s[i - 1], C_ALNUM);
	int aws_prev_ok = (i == 0) || (!is_cls((unsigned char)s[i - 1], C_ALNUM) && s[i - 1] != '[');
	unsigned char c0 = (unsigned char)s[i];

	*keep = 0;
#define TRY(k, expr)                       \
	do {                                   \
		*keep = 0;                         \
		if ((len = (expr)) != 0) {         \
			*kind = (k);                   \
			return len;                    \
		}                                  \
	} while (0)

	/* User-supplied literals take priority over everything else. */
	if (c->custom_strings.len)
		TRY(RK_CUSTOM_STRING, match_custom(c, s, n, i, at_boundary));

	switch (c0) {
	case 'e':
		TRY(RK_JWT, m_jwt(s, n, i));
		TRY(RK_JWT_PARTIAL, m_jwt_partial(s, n, i));
		break;
	case 'p':
	case 'P':
		TRY(RK_DB_URL, m_db_url(s, n, i, keep));
		TRY(RK_PYPI_TOKEN, m_prefix_run(s, n, i, "pypi-", C_B64URL, 50));
		break;
	case 's':
		TRY(RK_ANTHROPIC_KEY, m_prefix_run(s, n, i, "sk-ant-", C_B64URL, 20));
		TRY(RK_OPENAI_KEY, m_prefix_run(s, n, i, "sk-", C_ALNUM, 40));
		break;
	case 'A':
		TRY(RK_GOOGLE_API_KEY, m_google_api_key(s, n, i));
		TRY(RK_AWS_KEY, m_aws_key(s, n, i, aws_prev_ok));
		break;
	case 'g':
		TRY(RK_GROQ_KEY, m_prefix_run(s, n, i, "gsk_", C_ALNUM, 20));
		TRY(RK_GITHUB_TOKEN, m_github_token(s, n, i));
		TRY(RK_GITHUB_PAT, m_github_pat(s, n, i));
		break;
	case 'f':
		TRY(RK_FLYIO_TOKEN, m_flyio(s, n, i));
		break;
	case '0':
		TRY(RK_ETH_PRIVATE_KEY, m_eth_key(s, n, i));
		break;
	case 'h':
		TRY(RK_HF_TOKEN, m_prefix_run(s, n, i, "hf_", C_ALNUM, 20));
		TRY(RK_DISCORD_WEBHOOK, m_discord_webhook(s, n, i));
		break;
	case 'n':
		TRY(RK_NPM_TOKEN, m_prefix_run(s, n, i, "npm_", C_ALNUM, 30));
		break;
	case 'x':
		TRY(RK_SLACK_TOKEN, m_slack(s, n, i));
		break;
	case 'B':
		TRY(RK_BEARER, m_bearer(s, n, i, keep));
		break;
	case '-':
		TRY(RK_PRIVATE_KEY, m_private_key(s, n, i));
		break;
	case '"':
	case '\'':
		TRY(RK_HIGH_ENTROPY, m_high_entropy(s, n, i));
		break;
	default:
		break;
	}

	/* Named-secret shapes, still in specificity order. aws_secret and
	 * password_value have no lookbehind in the reference, so they also match
	 * inside a larger identifier; the rest are anchored to a token start. */
	if (c0 == 'a' || c0 == 'A' || c0 == 's' || c0 == 'S')
		TRY(RK_AWS_SECRET, m_aws_secret(s, n, i, keep));
	if (at_boundary && is_cls(c0, C_NAME))
		TRY(RK_GENERIC_SECRET, m_generic_secret(s, n, i, at_boundary, keep));
	if (c0 == 'p' || c0 == 'P' || c0 == 0xe5)
		TRY(RK_PASSWORD_VALUE, m_password_value(s, n, i, keep));
	if (at_boundary) {
		if (is_cls(c0, C_DIGIT)) {
			TRY(RK_TELEGRAM_TOKEN, m_telegram(s, n, i, at_boundary));
			TRY(RK_IP_ADDRESS, m_ip(s, n, i, at_boundary));
		}
		if (is_cls(c0, C_LOCAL))
			TRY(RK_EMAIL, m_email(s, n, i, at_boundary));
	}
#undef TRY
	return 0;
}

/* ---------------- string passes ---------------- */

/* Scans s and, unless scan_only, writes the redacted form into out.
 * Returns the number of redactions. */
static long long redact_into(Cleaner *c, const char *s, size_t n, Sb *out)
{
	cls_init();
	long long hits = 0;
	size_t i = 0;
	size_t copied = 0;

	while (i < n) {
		int kind = -1;
		size_t keep = 0;
		size_t len = match_at(c, s, n, i, &kind, &keep);
		if (len == 0) {
			i++;
			continue;
		}
		if (allowlisted(s + i, len)) {
			i += len;
			continue;
		}
		if (keep >= len)
			keep = 0; /* never let the prefix swallow the whole match */
		hits++;
		c->counts[kind]++;
		if (out) {
			sb_write(out, s + copied, (i + keep) - copied);
			sb_write(out, REDACTED, REDACTED_LEN);
			copied = i + len;
		}
		i += len;
	}
	if (out && hits)
		sb_write(out, s + copied, n - copied);
	return hits;
}

/* Replaces the username (and extra handles) with stable hashes. */
static long long anonymize_into(Cleaner *c, const char *s, size_t n, Sb *out)
{
	cls_init();
	long long hits = 0;
	size_t copied = 0;

	for (size_t i = 0; i < n;) {
		const char *repl = NULL;
		size_t mlen = 0;

		int at_boundary = (i == 0) || !is_cls((unsigned char)s[i - 1], C_ALNUM);
		if (at_boundary) {
			/* Longest match first: extras are stored longest-first. */
			for (size_t k = 0; k < c->extra_names.len; k++) {
				size_t tl = strlen(c->extra_names.items[k]);
				if (n - i < tl)
					continue;
				if (mem_ifind(s + i, tl, c->extra_names.items[k], tl) != 0)
					continue;
				if (i + tl < n && is_cls((unsigned char)s[i + tl], C_ALNUM))
					continue;
				repl = c->extra_hashes.items[k];
				mlen = tl;
				break;
			}
			if (!repl && c->username) {
				size_t tl = strlen(c->username);
				if (tl >= 4 && n - i >= tl && mem_ifind(s + i, tl, c->username, tl) == 0 &&
				    !(i + tl < n && is_cls((unsigned char)s[i + tl], C_ALNUM))) {
					repl = c->username_hash;
					mlen = tl;
				}
			}
		}
		/* Short usernames are only replaced inside a home-directory path, where
		 * a two- or three-letter match is unambiguous. */
		if (!repl && c->username && strlen(c->username) < 4 &&
		    (s[i] == '/' || s[i] == '\\' || s[i] == '-')) {
			size_t j = i;
			while (j < n && (s[j] == '/' || s[j] == '\\' || s[j] == '-'))
				j++;
			size_t seg = 0;
			if (ilit_at(s, n, j, "Users"))
				seg = 5;
			else if (ilit_at(s, n, j, "home"))
				seg = 4;
			if (seg) {
				size_t k = j + seg;
				size_t k2 = k;
				while (k2 < n && (s[k2] == '/' || s[k2] == '\\' || s[k2] == '-'))
					k2++;
				size_t tl = strlen(c->username);
				if (k2 > k && n - k2 >= tl && mem_ifind(s + k2, tl, c->username, tl) == 0 &&
				    !(k2 + tl < n && is_cls((unsigned char)s[k2 + tl], C_ALNUM))) {
					if (out) {
						sb_write(out, s + copied, k2 - copied);
						sb_puts(out, c->username_hash);
						copied = k2 + tl;
					}
					hits++;
					i = k2 + tl;
					continue;
				}
			}
		}

		if (repl) {
			hits++;
			if (out) {
				sb_write(out, s + copied, i - copied);
				sb_puts(out, repl);
				copied = i + mlen;
			}
			i += mlen;
		} else {
			i++;
		}
	}
	if (out && hits)
		sb_write(out, s + copied, n - copied);
	return hits;
}

/* Removes ANSI CSI/OSC escape sequences. Returns 1 if anything was removed. */
static int strip_ansi_into(const char *s, size_t n, Sb *out)
{
	if (find_sub(s, n, 0, ANSI_START) < 0 && find_sub(s, n, 0, "\x1b]") < 0)
		return 0;
	size_t i = 0;
	while (i < n) {
		if ((unsigned char)s[i] == 0x1b && i + 1 < n) {
			if (s[i + 1] == '[') {
				size_t j = i + 2;
				while (j < n && !((unsigned char)s[j] >= '@' && (unsigned char)s[j] <= '~'))
					j++;
				i = (j < n) ? j + 1 : n;
				continue;
			}
			if (s[i + 1] == ']') { /* OSC ... BEL or ST */
				size_t j = i + 2;
				while (j < n && s[j] != '\a' && !(s[j] == 0x1b && j + 1 < n && s[j + 1] == '\\'))
					j++;
				if (j < n && s[j] == '\a')
					i = j + 1;
				else if (j < n)
					i = j + 2;
				else
					i = n;
				continue;
			}
		}
		sb_putc(out, s[i]);
		i++;
	}
	return 1;
}

/* Backs up to a UTF-8 boundary at or before `at`. */
static size_t utf8_back(const char *s, size_t at)
{
	while (at > 0 && ((unsigned char)s[at] & 0xC0) == 0x80)
		at--;
	return at;
}

/* Runs the full string pipeline. Returns an arena copy when the text changed,
 * or NULL when it did not. */
static const char *clean_text(Cleaner *c, Arena *a, const char *s, size_t n, size_t *out_len, int allow_anon)
{
	c->strings_scanned++;
	c->bytes_scanned += (long long)n;

	if (is_large_binary_string(s, n))
		return NULL; /* handled by the blob pass, never rewritten as text */

	Sb cur, next;
	sb_init(&cur);
	int have = 0; /* cur holds the working copy */

	const char *src = s;
	size_t srclen = n;

	if (allow_anon && (c->username || c->extra_names.len)) {
		sb_init(&next);
		long long hits = anonymize_into(c, src, srclen, c->scan_only ? NULL : &next);
		c->anonymizations += hits;
		if (hits && !c->scan_only) {
			sb_free(&cur);
			cur = next;
			have = 1;
			src = cur.ptr;
			srclen = cur.len;
		} else {
			sb_free(&next);
		}
	}

	if (!c->scan_only) {
		sb_init(&next);
		if (strip_ansi_into(src, srclen, &next)) {
			c->ansi_stripped++;
			if (have)
				sb_free(&cur);
			cur = next;
			have = 1;
			src = cur.ptr;
			srclen = cur.len;
		} else {
			sb_free(&next);
		}
	}

	{
		sb_init(&next);
		long long hits = redact_into(c, src, srclen, c->scan_only ? NULL : &next);
		if (hits && !c->scan_only) {
			if (have)
				sb_free(&cur);
			cur = next;
			have = 1;
			src = cur.ptr;
			srclen = cur.len;
		} else {
			sb_free(&next);
		}
	}

	if (!c->scan_only && c->max_string_bytes && srclen > c->max_string_bytes) {
		size_t cut = utf8_back(src, c->max_string_bytes);
		Sb t;
		sb_init(&t);
		sb_write(&t, src, cut);
		sb_printf(&t, "\n[TRUNCATED %zu bytes]", srclen - cut);
		if (have)
			sb_free(&cur);
		cur = t;
		have = 1;
		src = cur.ptr;
		srclen = cur.len;
		c->strings_truncated++;
	}

	if (!have) {
		sb_free(&cur);
		return NULL;
	}
	const char *result = arena_strndup(a, cur.ptr, cur.len);
	*out_len = cur.len;
	sb_free(&cur);
	return result;
}

const char *clean_redact_only(Cleaner *c, Arena *a, const char *s, size_t len, size_t *out_len)
{
	if (is_large_binary_string(s, len)) {
		*out_len = len;
		return arena_strndup(a, s, len);
	}

	const char *src = s;
	size_t srclen = len;

	Sb anon;
	sb_init(&anon);
	if (c->username || c->extra_names.len) {
		long long hits = anonymize_into(c, src, srclen, &anon);
		c->anonymizations += hits;
		if (hits) {
			src = anon.ptr;
			srclen = anon.len;
		}
	}

	Sb out;
	sb_init(&out);
	long long hits = redact_into(c, src, srclen, &out);
	const char *result;
	if (hits) {
		result = arena_strndup(a, out.ptr, out.len);
		*out_len = out.len;
	} else {
		result = arena_strndup(a, src, srclen);
		*out_len = srclen;
	}
	sb_free(&out);
	sb_free(&anon); /* result is an arena copy by now, so src may go away */
	return result;
}

/* ---------------- recursive walk ---------------- */

/* String values under these keys are stable identifiers: redact them, but never
 * rewrite them for identity, or cross-session joins break. */
static const char *const NON_ANON_KEYS[] = {
    "session_id", "model", "git_branch", "start_time", "end_time", "role",   "timestamp",
    "tool",       "status", "type",      "media_type", "source",   "project", "agent_version",
    NULL};

static int key_in(const char *key, const char *const *list)
{
	if (!key || !list)
		return 0;
	for (int i = 0; list[i]; i++)
		if (strcmp(key, list[i]) == 0)
			return 1;
	return 0;
}

typedef struct {
	Cleaner *c;
	Arena *a;
	const char *const *extra_non_anon;
} Walk;

static void walk_value(Walk *w, Json *v, const char *key, const Json *parent);

static void walk_children(Walk *w, Json *v)
{
	if (v->type == JS_ARR) {
		for (size_t i = 0; i < v->u.arr.len; i++)
			walk_value(w, v->u.arr.items[i], NULL, v);
	} else if (v->type == JS_OBJ) {
		for (size_t i = 0; i < v->u.obj.len; i++)
			walk_value(w, v->u.obj.items[i].val, v->u.obj.items[i].key, v);
	}
}

static void walk_value(Walk *w, Json *v, const char *key, const Json *parent)
{
	if (!v)
		return;
	if (v->type != JS_STR) {
		walk_children(w, v);
		return;
	}

	/* Schema-marked binary payloads: never treated as text. */
	if (key && strcmp(key, "data") == 0 && parent && json_key_is(parent, "type", "base64"))
		return;
	if (key && strcmp(key, "url") == 0 && v->u.str.len >= 5 && memcmp(v->u.str.ptr, "data:", 5) == 0)
		return;

	Cleaner *c = w->c;
	if (c->level >= CLEAN_STRICT && !c->scan_only && is_large_binary_string(v->u.str.ptr, v->u.str.len)) {
		size_t blob_len = v->u.str.len;
		v->type = JS_OBJ;
		v->u.obj.items = NULL;
		v->u.obj.len = v->u.obj.cap = 0;
		json_obj_set(w->a, v, "type", json_new_str(w->a, "large_blob"));
		json_obj_set(w->a, v, "length", json_new_int(w->a, (long long)blob_len));
		c->blobs_summarized++;
		return;
	}

	int allow_anon = !(key_in(key, NON_ANON_KEYS) || key_in(key, w->extra_non_anon));
	size_t out_len = 0;
	const char *cleaned = clean_text(c, w->a, v->u.str.ptr, v->u.str.len, &out_len, allow_anon);
	if (cleaned) {
		v->u.str.ptr = (char *)cleaned;
		v->u.str.len = out_len;
	}
}

void clean_session(Cleaner *c, Arena *a, Json *session, const char *const *extra_non_anon_keys)
{
	if (!session || c->level == CLEAN_OFF)
		return;

	Walk w = {.c = c, .a = a, .extra_non_anon = extra_non_anon_keys};

	/* The project label is a stable identifier but is built from a path that can
	 * embed the username, so it gets the identity pass only. */
	Json *project = json_get(session, "project");
	if (project && project->type == JS_STR) {
		Sb sb;
		sb_init(&sb);
		long long hits = anonymize_into(c, project->u.str.ptr, project->u.str.len, c->scan_only ? NULL : &sb);
		if (hits && !c->scan_only) {
			project->u.str.ptr = arena_strndup(a, sb.ptr, sb.len);
			project->u.str.len = sb.len;
			c->anonymizations += hits;
		}
		sb_free(&sb);
	}

	Json *messages = json_get(session, "messages");
	for (size_t i = 0; i < json_arr_len(messages); i++) {
		Json *msg = json_arr_at(messages, i);
		if (!msg || msg->type != JS_OBJ)
			continue;
		static const char *const text_fields[] = {"content", "thinking", "content_parts", NULL};
		for (int f = 0; text_fields[f]; f++) {
			Json *v = json_get(msg, text_fields[f]);
			if (v)
				walk_value(&w, v, text_fields[f], msg);
		}
		Json *tool_uses = json_get(msg, "tool_uses");
		for (size_t t = 0; t < json_arr_len(tool_uses); t++) {
			Json *tu = json_arr_at(tool_uses, t);
			if (!tu || tu->type != JS_OBJ)
				continue;
			static const char *const tu_fields[] = {"input", "output", NULL};
			for (int f = 0; tu_fields[f]; f++) {
				Json *v = json_get(tu, tu_fields[f]);
				if (v)
					walk_value(&w, v, tu_fields[f], tu);
			}
		}
	}
}

/* ---------------- lifecycle ---------------- */

static char *hash_name(const char *name)
{
	char hex[65];
	sha256_hex(name, strlen(name), hex);
	char *out = xmalloc(6 + 8 + 1);
	memcpy(out, "user_", 5);
	memcpy(out + 5, hex, 8);
	out[13] = '\0';
	return out;
}

void cleaner_init(Cleaner *c, CleanLevel level)
{
	cls_init();
	memset(c, 0, sizeof *c);
	c->level = level;
	sl_init(&c->extra_names);
	sl_init(&c->extra_hashes);
	sl_init(&c->custom_strings);

	const char *home = home_dir();
	c->home = strdup(home);
	const char *base = strrchr(home, '/');
	base = base ? base + 1 : home;
	if (*base) {
		c->username = strdup(base);
		c->username_hash = hash_name(base);
	}
	if (level >= CLEAN_STRICT)
		c->max_string_bytes = 262144;
}

void cleaner_add_username(Cleaner *c, const char *name)
{
	if (!name || strlen(name) < 4)
		return;
	if (c->username && str_ieq(name, c->username))
		return;
	if (sl_contains(&c->extra_names, name))
		return;
	sl_push(&c->extra_names, name);
	sl_push_owned(&c->extra_hashes, hash_name(name));

	/* Keep longest-first so a longer handle wins over a prefix of it. */
	for (size_t i = c->extra_names.len; i > 1; i--) {
		if (strlen(c->extra_names.items[i - 1]) <= strlen(c->extra_names.items[i - 2]))
			break;
		char *tn = c->extra_names.items[i - 1];
		c->extra_names.items[i - 1] = c->extra_names.items[i - 2];
		c->extra_names.items[i - 2] = tn;
		char *th = c->extra_hashes.items[i - 1];
		c->extra_hashes.items[i - 1] = c->extra_hashes.items[i - 2];
		c->extra_hashes.items[i - 2] = th;
	}
}

void cleaner_add_custom_string(Cleaner *c, const char *s)
{
	if (!s || strlen(s) < 3 || sl_contains(&c->custom_strings, s))
		return;
	sl_push(&c->custom_strings, s);
}

void cleaner_free(Cleaner *c)
{
	free(c->username);
	free(c->username_hash);
	free(c->home);
	sl_free(&c->extra_names);
	sl_free(&c->extra_hashes);
	sl_free(&c->custom_strings);
}

long long cleaner_total_redactions(const Cleaner *c)
{
	long long total = 0;
	for (int i = 0; i < RK_COUNT; i++)
		total += c->counts[i];
	return total;
}
