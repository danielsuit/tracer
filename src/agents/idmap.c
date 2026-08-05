#include "idmap.h"

#include <stdlib.h>
#include <string.h>

#include "../util.h"

static size_t hash_str(const char *s)
{
	size_t h = 1469598103934665603u; /* FNV-1a 64 */
	while (*s) {
		h ^= (unsigned char)*s++;
		h *= 1099511628211u;
	}
	return h;
}

void idmap_init(IdMap *m)
{
	m->cap = 64;
	m->slots = xmalloc(m->cap * sizeof *m->slots);
	memset(m->slots, 0, m->cap * sizeof *m->slots);
	m->used = 0;
}

void idmap_free(IdMap *m)
{
	free(m->slots);
	m->slots = NULL;
	m->cap = m->used = 0;
}

static IdSlot *find_slot(IdMap *m, const char *key)
{
	size_t mask = m->cap - 1;
	size_t i = hash_str(key) & mask;
	for (;;) {
		IdSlot *s = &m->slots[i];
		if (!s->key || strcmp(s->key, key) == 0)
			return s;
		i = (i + 1) & mask;
	}
}

static void grow(IdMap *m)
{
	size_t old_cap = m->cap;
	IdSlot *old = m->slots;
	m->cap = old_cap * 2;
	m->slots = xmalloc(m->cap * sizeof *m->slots);
	memset(m->slots, 0, m->cap * sizeof *m->slots);
	m->used = 0;
	for (size_t i = 0; i < old_cap; i++) {
		if (!old[i].key)
			continue;
		IdSlot *s = find_slot(m, old[i].key);
		*s = old[i];
		m->used++;
	}
	free(old);
}

void *idmap_get(IdMap *m, const char *key)
{
	if (!key)
		return NULL;
	IdSlot *s = find_slot(m, key);
	return s->key ? s->val : NULL;
}

void idmap_put(IdMap *m, const char *key, void *val)
{
	if (!key)
		return;
	if ((m->used + 1) * 4 >= m->cap * 3)
		grow(m);
	IdSlot *s = find_slot(m, key);
	if (!s->key) {
		s->key = key;
		m->used++;
	}
	s->val = val;
}

void *idmap_take(IdMap *m, const char *key)
{
	if (!key)
		return NULL;
	IdSlot *s = find_slot(m, key);
	if (!s->key)
		return NULL;
	void *v = s->val;
	s->val = NULL;
	return v;
}
