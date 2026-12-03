#ifndef TRNG_H
#define TRNG_H
#include "hc32_ll.h"

void trng_init(void);

int32_t trng_generate(uint8_t *dst, uint32_t len);

#endif