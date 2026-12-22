#ifndef BTREE_H
#define BTREE_H

#include <stdint.h>
#include "pager.h"
#include <stdbool.h>

typedef struct {
  pager_t *pager;
  uint64_t root_page_id;
} btree_t;

btree_t *btree_open(pager_t *pager);
int btree_insert(btree_t *tree, uint64_t hash, const uint8_t *key,
                 uint16_t key_len, const uint8_t *value, uint32_t val_len);
bool btree_get(btree_t *tree, uint64_t hash, const uint8_t *key,
               uint16_t key_len, uint8_t *val_out, uint32_t *len_out);
bool btree_check(btree_t *tree);

#endif
