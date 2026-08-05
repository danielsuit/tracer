#ifndef TRACER_SHA256_H
#define TRACER_SHA256_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
	uint32_t state[8];
	uint64_t bitlen;
	uint8_t buf[64];
	size_t buflen;
} Sha256;

void sha256_init(Sha256 *c);
void sha256_update(Sha256 *c, const void *data, size_t len);
void sha256_final(Sha256 *c, uint8_t out[32]);
/* Writes 64 lowercase hex chars + NUL into out (needs 65 bytes). */
void sha256_hex(const void *data, size_t len, char out[65]);

#endif
