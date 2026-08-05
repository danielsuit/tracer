/* json.h - arena-backed JSON DOM: parse, query, mutate, serialize.
 *
 * Every node and every string lives in the caller's Arena, so a whole document
 * is released with one arena_free(). Strings are stored decoded (UTF-8 bytes),
 * which is what the redaction pass needs to operate on. */
#ifndef TRACER_JSON_H
#define TRACER_JSON_H

#include <stddef.h>

#include "util.h"

typedef enum {
	JS_NULL,
	JS_BOOL,
	JS_NUM,
	JS_STR,
	JS_ARR,
	JS_OBJ
} JsonType;

typedef struct Json Json;

typedef struct {
	char *key;
	size_t klen;
	Json *val;
} JsonMember;

struct Json {
	JsonType type;
	union {
		int boolean;
		struct {
			double val;
			char *raw; /* original text, for exact round-trip */
		} num;
		struct {
			char *ptr;
			size_t len;
		} str;
		struct {
			Json **items;
			size_t len, cap;
		} arr;
		struct {
			JsonMember *items;
			size_t len, cap;
		} obj;
	} u;
};

/* --- Construction --- */
Json *json_new_null(Arena *a);
Json *json_new_bool(Arena *a, int b);
Json *json_new_int(Arena *a, long long v);
Json *json_new_str(Arena *a, const char *s);
Json *json_new_strn(Arena *a, const char *s, size_t n);
/* Takes ownership of an arena-allocated buffer; no copy. */
Json *json_new_str_owned(Arena *a, char *s, size_t n);
Json *json_new_arr(Arena *a);
Json *json_new_obj(Arena *a);

void json_arr_push(Arena *a, Json *arr, Json *val);
/* Sets (replacing an existing key) on an object. */
void json_obj_set(Arena *a, Json *obj, const char *key, Json *val);
void json_obj_remove(Json *obj, const char *key);

/* --- Query. All tolerate NULL / wrong type and return NULL/default. --- */
Json *json_get(const Json *obj, const char *key);
const char *json_get_str(const Json *obj, const char *key);
const char *json_str(const Json *v);          /* NULL unless JS_STR */
size_t json_strlen(const Json *v);
long long json_get_int(const Json *obj, const char *key, long long dflt);
int json_is_str_eq(const Json *v, const char *s);
/* Convenience: obj[key] is the string s (case-sensitive). */
int json_key_is(const Json *obj, const char *key, const char *s);
size_t json_arr_len(const Json *v);
Json *json_arr_at(const Json *v, size_t i);

/* --- Parse --- */
/* Parses one JSON value from text[0..len). Returns NULL on malformed input and,
 * if err is non-NULL, points it at a static reason string. Trailing whitespace
 * is allowed; trailing non-whitespace is an error. */
Json *json_parse(Arena *a, const char *text, size_t len, const char **err);

/* --- Serialize --- */
void json_dump(const Json *v, Sb *out);        /* compact */
void json_dump_pretty(const Json *v, Sb *out, int indent);
/* Escapes a raw string as a JSON string literal (with surrounding quotes). */
void json_escape(const char *s, size_t len, Sb *out);

#endif
