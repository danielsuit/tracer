#include "json.h"

#include <stdlib.h>
#include <string.h>

static Json *node(Arena *a, JsonType t)
{
	Json *j = arena_alloc(a, sizeof *j);
	memset(j, 0, sizeof *j);
	j->type = t;
	return j;
}

Json *json_new_null(Arena *a) { return node(a, JS_NULL); }

Json *json_new_bool(Arena *a, int b)
{
	Json *j = node(a, JS_BOOL);
	j->u.boolean = b ? 1 : 0;
	return j;
}

Json *json_new_int(Arena *a, long long v)
{
	Json *j = node(a, JS_NUM);
	j->u.num.val = (double)v;
	char buf[32];
	int n = snprintf(buf, sizeof buf, "%lld", v);
	j->u.num.raw = arena_strndup(a, buf, (size_t)n);
	return j;
}

Json *json_new_strn(Arena *a, const char *s, size_t n)
{
	Json *j = node(a, JS_STR);
	j->u.str.ptr = arena_strndup(a, s, n);
	j->u.str.len = n;
	return j;
}

Json *json_new_str(Arena *a, const char *s)
{
	return json_new_strn(a, s, s ? strlen(s) : 0);
}

Json *json_new_str_owned(Arena *a, char *s, size_t n)
{
	Json *j = node(a, JS_STR);
	j->u.str.ptr = s;
	j->u.str.len = n;
	return j;
}

Json *json_new_arr(Arena *a) { return node(a, JS_ARR); }
Json *json_new_obj(Arena *a) { return node(a, JS_OBJ); }

void json_arr_push(Arena *a, Json *arr, Json *val)
{
	if (!arr || arr->type != JS_ARR || !val)
		return;
	if (arr->u.arr.len == arr->u.arr.cap) {
		size_t cap = arr->u.arr.cap ? arr->u.arr.cap * 2 : 8;
		Json **items = arena_alloc(a, cap * sizeof *items);
		if (arr->u.arr.len)
			memcpy(items, arr->u.arr.items, arr->u.arr.len * sizeof *items);
		arr->u.arr.items = items;
		arr->u.arr.cap = cap;
	}
	arr->u.arr.items[arr->u.arr.len++] = val;
}

void json_obj_set(Arena *a, Json *obj, const char *key, Json *val)
{
	if (!obj || obj->type != JS_OBJ || !val)
		return;
	size_t klen = strlen(key);
	for (size_t i = 0; i < obj->u.obj.len; i++) {
		if (obj->u.obj.items[i].klen == klen && memcmp(obj->u.obj.items[i].key, key, klen) == 0) {
			obj->u.obj.items[i].val = val;
			return;
		}
	}
	if (obj->u.obj.len == obj->u.obj.cap) {
		size_t cap = obj->u.obj.cap ? obj->u.obj.cap * 2 : 8;
		JsonMember *items = arena_alloc(a, cap * sizeof *items);
		if (obj->u.obj.len)
			memcpy(items, obj->u.obj.items, obj->u.obj.len * sizeof *items);
		obj->u.obj.items = items;
		obj->u.obj.cap = cap;
	}
	JsonMember *m = &obj->u.obj.items[obj->u.obj.len++];
	m->key = arena_strndup(a, key, klen);
	m->klen = klen;
	m->val = val;
}

void json_obj_remove(Json *obj, const char *key)
{
	if (!obj || obj->type != JS_OBJ)
		return;
	size_t klen = strlen(key);
	for (size_t i = 0; i < obj->u.obj.len; i++) {
		if (obj->u.obj.items[i].klen == klen && memcmp(obj->u.obj.items[i].key, key, klen) == 0) {
			memmove(&obj->u.obj.items[i], &obj->u.obj.items[i + 1],
			        (obj->u.obj.len - i - 1) * sizeof obj->u.obj.items[0]);
			obj->u.obj.len--;
			return;
		}
	}
}

Json *json_get(const Json *obj, const char *key)
{
	if (!obj || obj->type != JS_OBJ)
		return NULL;
	size_t klen = strlen(key);
	for (size_t i = 0; i < obj->u.obj.len; i++) {
		if (obj->u.obj.items[i].klen == klen && memcmp(obj->u.obj.items[i].key, key, klen) == 0)
			return obj->u.obj.items[i].val;
	}
	return NULL;
}

const char *json_str(const Json *v)
{
	return (v && v->type == JS_STR) ? v->u.str.ptr : NULL;
}

size_t json_strlen(const Json *v)
{
	return (v && v->type == JS_STR) ? v->u.str.len : 0;
}

const char *json_get_str(const Json *obj, const char *key)
{
	return json_str(json_get(obj, key));
}

long long json_get_int(const Json *obj, const char *key, long long dflt)
{
	Json *v = json_get(obj, key);
	if (!v)
		return dflt;
	if (v->type == JS_NUM)
		return (long long)v->u.num.val;
	if (v->type == JS_BOOL)
		return v->u.boolean;
	return dflt;
}

int json_is_str_eq(const Json *v, const char *s)
{
	const char *p = json_str(v);
	return p && strcmp(p, s) == 0;
}

int json_key_is(const Json *obj, const char *key, const char *s)
{
	return json_is_str_eq(json_get(obj, key), s);
}

size_t json_arr_len(const Json *v)
{
	return (v && v->type == JS_ARR) ? v->u.arr.len : 0;
}

Json *json_arr_at(const Json *v, size_t i)
{
	if (!v || v->type != JS_ARR || i >= v->u.arr.len)
		return NULL;
	return v->u.arr.items[i];
}

/* ---------------- Parser ---------------- */

typedef struct {
	Arena *a;
	const char *p;
	const char *end;
	const char *err;
	int depth;
} P;

#define MAX_DEPTH 200

static Json *parse_value(P *p);

static void skip_ws(P *p)
{
	while (p->p < p->end) {
		char c = *p->p;
		if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
			p->p++;
		else
			break;
	}
}

static int hex4(const char *s, unsigned *out)
{
	unsigned v = 0;
	for (int i = 0; i < 4; i++) {
		char c = s[i];
		v <<= 4;
		if (c >= '0' && c <= '9')
			v |= (unsigned)(c - '0');
		else if (c >= 'a' && c <= 'f')
			v |= (unsigned)(c - 'a' + 10);
		else if (c >= 'A' && c <= 'F')
			v |= (unsigned)(c - 'A' + 10);
		else
			return 0;
	}
	*out = v;
	return 1;
}

static void emit_utf8(Sb *sb, unsigned cp)
{
	if (cp < 0x80) {
		sb_putc(sb, (char)cp);
	} else if (cp < 0x800) {
		sb_putc(sb, (char)(0xC0 | (cp >> 6)));
		sb_putc(sb, (char)(0x80 | (cp & 0x3F)));
	} else if (cp < 0x10000) {
		sb_putc(sb, (char)(0xE0 | (cp >> 12)));
		sb_putc(sb, (char)(0x80 | ((cp >> 6) & 0x3F)));
		sb_putc(sb, (char)(0x80 | (cp & 0x3F)));
	} else {
		sb_putc(sb, (char)(0xF0 | (cp >> 18)));
		sb_putc(sb, (char)(0x80 | ((cp >> 12) & 0x3F)));
		sb_putc(sb, (char)(0x80 | ((cp >> 6) & 0x3F)));
		sb_putc(sb, (char)(0x80 | (cp & 0x3F)));
	}
}

/* Parses a string body after the opening quote. Returns arena buffer + length. */
static int parse_string_raw(P *p, char **out, size_t *outlen)
{
	const char *start = p->p;
	/* Fast path: no escapes, copy in one go. */
	const char *q = start;
	while (q < p->end && *q != '"' && *q != '\\')
		q++;
	if (q < p->end && *q == '"') {
		size_t n = (size_t)(q - start);
		*out = arena_strndup(p->a, start, n);
		*outlen = n;
		p->p = q + 1;
		return 1;
	}

	Sb sb;
	sb_init(&sb);
	const char *s = start;
	while (s < p->end) {
		unsigned char c = (unsigned char)*s;
		if (c == '"') {
			p->p = s + 1;
			char *buf = arena_strndup(p->a, sb.ptr, sb.len);
			*out = buf;
			*outlen = sb.len;
			sb_free(&sb);
			return 1;
		}
		if (c == '\\') {
			s++;
			if (s >= p->end)
				break;
			switch (*s) {
			case '"': sb_putc(&sb, '"'); s++; break;
			case '\\': sb_putc(&sb, '\\'); s++; break;
			case '/': sb_putc(&sb, '/'); s++; break;
			case 'b': sb_putc(&sb, '\b'); s++; break;
			case 'f': sb_putc(&sb, '\f'); s++; break;
			case 'n': sb_putc(&sb, '\n'); s++; break;
			case 'r': sb_putc(&sb, '\r'); s++; break;
			case 't': sb_putc(&sb, '\t'); s++; break;
			case 'u': {
				unsigned cp;
				if (s + 5 > p->end || !hex4(s + 1, &cp)) {
					sb_free(&sb);
					p->err = "bad \\u escape";
					return 0;
				}
				s += 5;
				if (cp >= 0xD800 && cp <= 0xDBFF) {
					unsigned lo;
					if (s + 6 <= p->end && s[0] == '\\' && s[1] == 'u' && hex4(s + 2, &lo) &&
					    lo >= 0xDC00 && lo <= 0xDFFF) {
						cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
						s += 6;
					} else {
						cp = 0xFFFD; /* lone high surrogate */
					}
				} else if (cp >= 0xDC00 && cp <= 0xDFFF) {
					cp = 0xFFFD; /* lone low surrogate */
				}
				emit_utf8(&sb, cp);
				break;
			}
			default:
				sb_free(&sb);
				p->err = "bad escape";
				return 0;
			}
			continue;
		}
		sb_putc(&sb, (char)c);
		s++;
	}
	sb_free(&sb);
	p->err = "unterminated string";
	return 0;
}

static Json *parse_number(P *p)
{
	const char *start = p->p;
	if (p->p < p->end && (*p->p == '-' || *p->p == '+'))
		p->p++;
	while (p->p < p->end && ((*p->p >= '0' && *p->p <= '9') || *p->p == '.' || *p->p == 'e' ||
	                         *p->p == 'E' || *p->p == '+' || *p->p == '-'))
		p->p++;
	size_t n = (size_t)(p->p - start);
	if (n == 0) {
		p->err = "bad number";
		return NULL;
	}
	Json *j = node(p->a, JS_NUM);
	j->u.num.raw = arena_strndup(p->a, start, n);
	j->u.num.val = strtod(j->u.num.raw, NULL);
	return j;
}

static Json *parse_value(P *p)
{
	if (++p->depth > MAX_DEPTH) {
		p->err = "nesting too deep";
		return NULL;
	}
	skip_ws(p);
	if (p->p >= p->end) {
		p->err = "unexpected end of input";
		p->depth--;
		return NULL;
	}

	Json *result = NULL;
	char c = *p->p;

	if (c == '"') {
		p->p++;
		char *s;
		size_t n;
		if (parse_string_raw(p, &s, &n))
			result = json_new_str_owned(p->a, s, n);
	} else if (c == '{') {
		p->p++;
		Json *obj = json_new_obj(p->a);
		skip_ws(p);
		if (p->p < p->end && *p->p == '}') {
			p->p++;
			result = obj;
		} else {
			for (;;) {
				skip_ws(p);
				if (p->p >= p->end || *p->p != '"') {
					p->err = "expected object key";
					break;
				}
				p->p++;
				char *key;
				size_t klen;
				if (!parse_string_raw(p, &key, &klen))
					break;
				skip_ws(p);
				if (p->p >= p->end || *p->p != ':') {
					p->err = "expected ':'";
					break;
				}
				p->p++;
				Json *val = parse_value(p);
				if (!val)
					break;
				/* Append without a dup-key scan: source logs are machine-written,
				 * and json_obj_set's linear probe would make large objects O(n^2). */
				if (obj->u.obj.len == obj->u.obj.cap) {
					size_t cap = obj->u.obj.cap ? obj->u.obj.cap * 2 : 8;
					JsonMember *items = arena_alloc(p->a, cap * sizeof *items);
					if (obj->u.obj.len)
						memcpy(items, obj->u.obj.items, obj->u.obj.len * sizeof *items);
					obj->u.obj.items = items;
					obj->u.obj.cap = cap;
				}
				JsonMember *m = &obj->u.obj.items[obj->u.obj.len++];
				m->key = key;
				m->klen = klen;
				m->val = val;

				skip_ws(p);
				if (p->p < p->end && *p->p == ',') {
					p->p++;
					continue;
				}
				if (p->p < p->end && *p->p == '}') {
					p->p++;
					result = obj;
				} else {
					p->err = "expected ',' or '}'";
				}
				break;
			}
		}
	} else if (c == '[') {
		p->p++;
		Json *arr = json_new_arr(p->a);
		skip_ws(p);
		if (p->p < p->end && *p->p == ']') {
			p->p++;
			result = arr;
		} else {
			for (;;) {
				Json *val = parse_value(p);
				if (!val)
					break;
				json_arr_push(p->a, arr, val);
				skip_ws(p);
				if (p->p < p->end && *p->p == ',') {
					p->p++;
					continue;
				}
				if (p->p < p->end && *p->p == ']') {
					p->p++;
					result = arr;
				} else {
					p->err = "expected ',' or ']'";
				}
				break;
			}
		}
	} else if (c == 't') {
		if ((size_t)(p->end - p->p) >= 4 && memcmp(p->p, "true", 4) == 0) {
			p->p += 4;
			result = json_new_bool(p->a, 1);
		} else {
			p->err = "bad literal";
		}
	} else if (c == 'f') {
		if ((size_t)(p->end - p->p) >= 5 && memcmp(p->p, "false", 5) == 0) {
			p->p += 5;
			result = json_new_bool(p->a, 0);
		} else {
			p->err = "bad literal";
		}
	} else if (c == 'n') {
		if ((size_t)(p->end - p->p) >= 4 && memcmp(p->p, "null", 4) == 0) {
			p->p += 4;
			result = json_new_null(p->a);
		} else {
			p->err = "bad literal";
		}
	} else if (c == 'N') { /* Python-style NaN sometimes leaks into logs */
		if ((size_t)(p->end - p->p) >= 3 && memcmp(p->p, "NaN", 3) == 0) {
			p->p += 3;
			result = json_new_null(p->a);
		} else {
			p->err = "bad literal";
		}
	} else {
		result = parse_number(p);
	}

	p->depth--;
	return result;
}

Json *json_parse(Arena *a, const char *text, size_t len, const char **err)
{
	P p = {.a = a, .p = text, .end = text + len, .err = NULL, .depth = 0};
	Json *v = parse_value(&p);
	if (v) {
		skip_ws(&p);
		if (p.p != p.end) {
			p.err = "trailing content";
			v = NULL;
		}
	}
	if (!v && err)
		*err = p.err ? p.err : "parse error";
	return v;
}

/* ---------------- Serializer ---------------- */

static const char hexdig[] = "0123456789abcdef";

/* Length of a valid UTF-8 sequence starting at s, or 0 if invalid. */
static size_t utf8_seq_len(const unsigned char *s, size_t avail)
{
	unsigned char c = s[0];
	if (c < 0x80)
		return 1;
	size_t need;
	unsigned cp;
	if ((c & 0xE0) == 0xC0) {
		need = 2;
		cp = c & 0x1Fu;
	} else if ((c & 0xF0) == 0xE0) {
		need = 3;
		cp = c & 0x0Fu;
	} else if ((c & 0xF8) == 0xF0) {
		need = 4;
		cp = c & 0x07u;
	} else {
		return 0;
	}
	if (avail < need)
		return 0;
	for (size_t i = 1; i < need; i++) {
		if ((s[i] & 0xC0) != 0x80)
			return 0;
		cp = (cp << 6) | (unsigned)(s[i] & 0x3F);
	}
	/* Reject overlong encodings, surrogates, and out-of-range code points. */
	if (need == 2 && cp < 0x80)
		return 0;
	if (need == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)))
		return 0;
	if (need == 4 && (cp < 0x10000 || cp > 0x10FFFF))
		return 0;
	return need;
}

void json_escape(const char *s, size_t len, Sb *out)
{
	sb_reserve(out, len + 2);
	sb_putc(out, '"');
	const unsigned char *p = (const unsigned char *)s;
	size_t i = 0;
	while (i < len) {
		unsigned char c = p[i];
		if (c == '"') {
			sb_write(out, "\\\"", 2);
			i++;
		} else if (c == '\\') {
			sb_write(out, "\\\\", 2);
			i++;
		} else if (c == '\n') {
			sb_write(out, "\\n", 2);
			i++;
		} else if (c == '\r') {
			sb_write(out, "\\r", 2);
			i++;
		} else if (c == '\t') {
			sb_write(out, "\\t", 2);
			i++;
		} else if (c == '\b') {
			sb_write(out, "\\b", 2);
			i++;
		} else if (c == '\f') {
			sb_write(out, "\\f", 2);
			i++;
		} else if (c < 0x20 || c == 0x7F) {
			char buf[6] = {'\\', 'u', '0', '0', hexdig[(c >> 4) & 0xF], hexdig[c & 0xF]};
			sb_write(out, buf, 6);
			i++;
		} else if (c < 0x80) {
			sb_putc(out, (char)c);
			i++;
		} else {
			size_t n = utf8_seq_len(p + i, len - i);
			if (n == 0) {
				/* Invalid byte: emit U+FFFD so the output stays valid JSON. */
				sb_write(out, "\xEF\xBF\xBD", 3);
				i++;
			} else {
				sb_write(out, (const char *)(p + i), n);
				i += n;
			}
		}
	}
	sb_putc(out, '"');
}

static void dump(const Json *v, Sb *out, int pretty, int level)
{
	if (!v) {
		sb_write(out, "null", 4);
		return;
	}
	switch (v->type) {
	case JS_NULL:
		sb_write(out, "null", 4);
		break;
	case JS_BOOL:
		if (v->u.boolean)
			sb_write(out, "true", 4);
		else
			sb_write(out, "false", 5);
		break;
	case JS_NUM:
		sb_puts(out, v->u.num.raw ? v->u.num.raw : "0");
		break;
	case JS_STR:
		json_escape(v->u.str.ptr, v->u.str.len, out);
		break;
	case JS_ARR:
		if (v->u.arr.len == 0) {
			sb_write(out, "[]", 2);
			break;
		}
		sb_putc(out, '[');
		for (size_t i = 0; i < v->u.arr.len; i++) {
			if (i)
				sb_putc(out, ',');
			if (pretty) {
				sb_putc(out, '\n');
				for (int k = 0; k <= level; k++)
					sb_write(out, "  ", 2);
			}
			dump(v->u.arr.items[i], out, pretty, level + 1);
		}
		if (pretty) {
			sb_putc(out, '\n');
			for (int k = 0; k < level; k++)
				sb_write(out, "  ", 2);
		}
		sb_putc(out, ']');
		break;
	case JS_OBJ:
		if (v->u.obj.len == 0) {
			sb_write(out, "{}", 2);
			break;
		}
		sb_putc(out, '{');
		for (size_t i = 0; i < v->u.obj.len; i++) {
			if (i)
				sb_putc(out, ',');
			if (pretty) {
				sb_putc(out, '\n');
				for (int k = 0; k <= level; k++)
					sb_write(out, "  ", 2);
			}
			json_escape(v->u.obj.items[i].key, v->u.obj.items[i].klen, out);
			sb_putc(out, ':');
			if (pretty)
				sb_putc(out, ' ');
			dump(v->u.obj.items[i].val, out, pretty, level + 1);
		}
		if (pretty) {
			sb_putc(out, '\n');
			for (int k = 0; k < level; k++)
				sb_write(out, "  ", 2);
		}
		sb_putc(out, '}');
		break;
	}
}

void json_dump(const Json *v, Sb *out)
{
	dump(v, out, 0, 0);
}

void json_dump_pretty(const Json *v, Sb *out, int indent)
{
	dump(v, out, 1, indent);
}
