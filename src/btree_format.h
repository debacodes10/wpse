#ifndef BTREE_FORMAT_H
#define BTREE_FORMAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BTF_PAGE_SIZE 4096U
#define BTF_FORMAT_VERSION 1U
#define BTF_MAX_KEY 1024U
#define BTF_MAX_VALUE 4096U
#define BTF_INLINE_VALUE_MAX 256U
#define BTF_COMMON_HEADER_SIZE 24U
#define BTF_NODE_HEADER_SIZE 40U
#define BTF_NODE_SLOT_SIZE 4U
#define BTF_OVERFLOW_HEADER_SIZE 40U
#define BTF_OVERFLOW_PAYLOAD_MAX (BTF_PAGE_SIZE - BTF_OVERFLOW_HEADER_SIZE)
#define BTF_LEAF_CELL_HEADER_SIZE 23U
#define BTF_INTERNAL_CELL_HEADER_SIZE 18U

typedef enum {
    BTF_PAGE_METADATA = 1,
    BTF_PAGE_LEAF = 2,
    BTF_PAGE_INTERNAL = 3,
    BTF_PAGE_OVERFLOW = 4,
    BTF_PAGE_FREE = 5
} btf_page_type_t;

typedef struct {
    uint64_t root_page_id;
    uint64_t free_list_head;
} btf_metadata_t;

typedef struct {
    uint8_t *page;
    btf_page_type_t type;
    uint64_t lsn;
    uint64_t link;
    uint16_t cell_count;
    uint16_t free_start;
    uint16_t free_end;
} btf_node_page_t;

typedef enum {
    BTF_VALUE_INLINE = 0,
    BTF_VALUE_OVERFLOW = 1
} btf_value_storage_t;

typedef struct {
    uint64_t hash;
    uint16_t key_len;
    const uint8_t *key;
    uint32_t value_len;
    btf_value_storage_t value_storage;
    uint64_t overflow_page_id;
    const uint8_t *inline_value;
} btf_leaf_cell_t;

typedef struct {
    uint64_t hash;
    uint16_t key_len;
    const uint8_t *key;
    uint64_t right_child_page_id;
} btf_internal_cell_t;

typedef struct {
    uint64_t next_page_id;
    uint16_t payload_len;
    const uint8_t *payload;
} btf_overflow_page_t;

int btf_metadata_encode(uint8_t page[BTF_PAGE_SIZE], const btf_metadata_t *metadata,
                       uint64_t lsn);
int btf_metadata_decode(const uint8_t page[BTF_PAGE_SIZE], uint64_t page_count,
                        btf_metadata_t *metadata, uint64_t *lsn_out);

int btf_node_page_init(uint8_t page[BTF_PAGE_SIZE], btf_page_type_t type,
                       uint64_t link, uint64_t lsn);
int btf_node_page_decode(uint8_t page[BTF_PAGE_SIZE], uint64_t page_count,
                         btf_node_page_t *node);
int btf_node_page_insert_at(btf_node_page_t *node, uint16_t index,
                            const uint8_t *cell, uint16_t cell_len);
int btf_node_page_replace(btf_node_page_t *node, uint16_t index,
                          const uint8_t *cell, uint16_t cell_len);
int btf_node_page_compact(btf_node_page_t *node);
int btf_node_page_get_cell(const btf_node_page_t *node, uint16_t index,
                           const uint8_t **cell_out, uint16_t *cell_len_out);

int btf_leaf_cell_encode(uint8_t *buffer, size_t capacity,
                         const btf_leaf_cell_t *cell, size_t *encoded_len_out);
int btf_leaf_cell_decode(const uint8_t *buffer, size_t length, uint64_t page_count,
                         btf_leaf_cell_t *cell);
int btf_internal_cell_encode(uint8_t *buffer, size_t capacity,
                             const btf_internal_cell_t *cell, size_t *encoded_len_out);
int btf_internal_cell_decode(const uint8_t *buffer, size_t length,
                             uint64_t page_count,
                             btf_internal_cell_t *cell);

int btf_overflow_page_encode(uint8_t page[BTF_PAGE_SIZE], uint64_t next_page_id,
                             const uint8_t *payload, uint16_t payload_len,
                             uint64_t lsn);
int btf_overflow_page_decode(const uint8_t page[BTF_PAGE_SIZE], uint64_t page_count,
                             btf_overflow_page_t *overflow, uint64_t *lsn_out);

int btf_compare_keys(uint64_t left_hash, const uint8_t *left_key, uint16_t left_len,
                     uint64_t right_hash, const uint8_t *right_key, uint16_t right_len);
bool btf_separator_goes_right(uint64_t key_hash, const uint8_t *key,
                               uint16_t key_len, uint64_t separator_hash,
                               const uint8_t *separator, uint16_t separator_len);
bool btf_page_id_valid(uint64_t page_id, uint64_t page_count);

#endif
