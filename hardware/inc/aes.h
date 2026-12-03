#ifndef AES_H
#define AES_H

#include "hc32_ll_efm.h"

#define RESERVED_CFG_ADDR   (EFM_END_ADDR + 1UL - 32UL)
#define AES_IV_SIZE         (16UL)

void aes_init(void);

uint8_t *get_aes_iv(void);
void set_aes_iv(uint8_t *iv);

int32_t set_aes_key(const uint8_t *key);

uint32_t aes_encrypt_decrypt(
    const uint8_t *src, 
    uint8_t *dst, 
    uint8_t dir,
    uint32_t len
);

#endif
