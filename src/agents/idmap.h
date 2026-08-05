/* idmap.h - small open-addressed string -> pointer map.
 *
 * Used to pair tool calls with their results while streaming a log, where the
 * result can appear either before or after the call. Keys are borrowed, not
 * copied: they must outlive the map (they point into the session arena). */
#ifndef TRACER_AGENTS_IDMAP_H
#define TRACER_AGENTS_IDMAP_H

#include <stddef.h>

typedef struct {
	const char *key;
	void *val;
} IdSlot;

typedef struct {
	IdSlot *slots;
	size_t cap;  /* power of two */
	size_t used; /* occupied slots, including ones whose value was taken */
} IdMap;

void idmap_init(IdMap *m);
void idmap_free(IdMap *m);
void *idmap_get(IdMap *m, const char *key);
void idmap_put(IdMap *m, const char *key, void *val);
/* Returns the value and clears it, leaving the key in place. */
void *idmap_take(IdMap *m, const char *key);

#endif
