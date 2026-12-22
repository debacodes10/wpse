#include "btree_format.h"

#include <string.h>

#define BTF_PAGE_MAGIC UINT32_C(0x57504745)
#define BTF_METADATA_MAGIC "WPSEBTR1"
#define BTF_METADATA_BODY_SIZE 32U
#define BTF_COMMON_CHECKSUM_OFFSET 8U
#define BTF_COMMON_LSN_OFFSET 16U
#define BTF_NODE_COUNT_OFFSET 24U
#define BTF_NODE_FREE_START_OFFSET 26U
#define BTF_NODE_FREE_END_OFFSET 28U
#define BTF_NODE_LINK_OFFSET 32U
#define BTF_NODE_SLOTS_OFFSET BTF_NODE_HEADER_SIZE
#define BTF_LEAF_HASH_OFFSET 0U
#define BTF_LEAF_KEY_LEN_OFFSET 8U
#define BTF_LEAF_VALUE_LEN_OFFSET 10U
#define BTF_LEAF_STORAGE_OFFSET 14U
#define BTF_LEAF_OVERFLOW_ID_OFFSET 15U
#define BTF_LEAF_KEY_OFFSET BTF_LEAF_CELL_HEADER_SIZE
#define BTF_INTERNAL_HASH_OFFSET 0U
#define BTF_INTERNAL_KEY_LEN_OFFSET 8U
#define BTF_INTERNAL_RIGHT_CHILD_OFFSET 10U
#define BTF_INTERNAL_KEY_OFFSET BTF_INTERNAL_CELL_HEADER_SIZE
#define BTF_OVERFLOW_NEXT_OFFSET 24U
#define BTF_OVERFLOW_LENGTH_OFFSET 32U
#define BTF_OVERFLOW_DATA_OFFSET BTF_OVERFLOW_HEADER_SIZE

static void write_u16(uint8_t *buffer, uint16_t value) {
    buffer[0] = (uint8_t)(value >> 8);
    buffer[1] = (uint8_t)value;
}

static void write_u32(uint8_t *buffer, uint32_t value) {
    buffer[0] = (uint8_t)(value >> 24);
    buffer[1] = (uint8_t)(value >> 16);
    buffer[2] = (uint8_t)(value >> 8);
    buffer[3] = (uint8_t)value;
}

static void write_u64(uint8_t *buffer, uint64_t value) {
    for (size_t index = 0; index < 8; index++) {
        buffer[index] = (uint8_t)(value >> (56U - (unsigned int)(index * 8U)));
    }
}

static uint16_t read_u16(const uint8_t *buffer) {
    return (uint16_t)(((uint16_t)buffer[0] << 8) | buffer[1]);
}

static uint32_t read_u32(const uint8_t *buffer) {
    return ((uint32_t)buffer[0] << 24) | ((uint32_t)buffer[1] << 16) |
           ((uint32_t)buffer[2] << 8) | buffer[3];
}

static uint64_t read_u64(const uint8_t *buffer) {
    uint64_t value = 0;
    for (size_t index = 0; index < 8; index++) {
        value = (value << 8) | buffer[index];
    }
    return value;
}

static void write_common_header(uint8_t page[BTF_PAGE_SIZE], btf_page_type_t type,
                                uint16_t header_size, uint64_t lsn) {
    write_u32(page, BTF_PAGE_MAGIC);
    page[4] = (uint8_t)type;
    page[5] = (uint8_t)BTF_FORMAT_VERSION;
    write_u16(page + 6, header_size);
    write_u32(page + BTF_COMMON_CHECKSUM_OFFSET, 0);
    write_u32(page + 12, 0);
    write_u64(page + BTF_COMMON_LSN_OFFSET, lsn);
}

static int validate_common_header(const uint8_t page[BTF_PAGE_SIZE],
                                  btf_page_type_t expected_type,
                                  uint16_t expected_header_size,
                                  uint64_t *lsn_out) {
    if (read_u32(page) != BTF_PAGE_MAGIC || page[4] != (uint8_t)expected_type ||
        page[5] != (uint8_t)BTF_FORMAT_VERSION ||
        read_u16(page + 6) != expected_header_size ||
        read_u32(page + 12) != 0) {
        return -1;
    }
    if (lsn_out != NULL) *lsn_out = read_u64(page + BTF_COMMON_LSN_OFFSET);
    return 0;
}

bool btf_page_id_valid(uint64_t page_id, uint64_t page_count) {
    return page_id > 0 && page_id < page_count;
}

int btf_metadata_encode(uint8_t page[BTF_PAGE_SIZE], const btf_metadata_t *metadata,
                        uint64_t lsn) {
    if (page == NULL || metadata == NULL || metadata->root_page_id == 0) return -1;

    memset(page, 0, BTF_PAGE_SIZE);
    write_common_header(page, BTF_PAGE_METADATA,
                        BTF_COMMON_HEADER_SIZE + BTF_METADATA_BODY_SIZE, lsn);
    memcpy(page + BTF_COMMON_HEADER_SIZE, BTF_METADATA_MAGIC, sizeof(BTF_METADATA_MAGIC) - 1U);
    write_u32(page + 32, BTF_FORMAT_VERSION);
    write_u32(page + 36, BTF_PAGE_SIZE);
    write_u64(page + 40, metadata->root_page_id);
    write_u64(page + 48, metadata->free_list_head);
    return 0;
}

int btf_metadata_decode(const uint8_t page[BTF_PAGE_SIZE], uint64_t page_count,
                        btf_metadata_t *metadata, uint64_t *lsn_out) {
    if (page == NULL || metadata == NULL ||
        validate_common_header(page, BTF_PAGE_METADATA,
                               BTF_COMMON_HEADER_SIZE + BTF_METADATA_BODY_SIZE,
                               lsn_out) < 0 ||
        memcmp(page + BTF_COMMON_HEADER_SIZE, BTF_METADATA_MAGIC,
               sizeof(BTF_METADATA_MAGIC) - 1U) != 0 ||
        read_u32(page + 32) != BTF_FORMAT_VERSION || read_u32(page + 36) != BTF_PAGE_SIZE) {
        return -1;
    }

    uint64_t root_page_id = read_u64(page + 40);
    uint64_t free_list_head = read_u64(page + 48);
    if (!btf_page_id_valid(root_page_id, page_count) ||
        (free_list_head != 0 && !btf_page_id_valid(free_list_head, page_count))) {
        return -1;
    }

    metadata->root_page_id = root_page_id;
    metadata->free_list_head = free_list_head;
    return 0;
}

int btf_node_page_init(uint8_t page[BTF_PAGE_SIZE], btf_page_type_t type,
                       uint64_t link, uint64_t lsn) {
    if (page == NULL || (type != BTF_PAGE_LEAF && type != BTF_PAGE_INTERNAL)) return -1;
    memset(page, 0, BTF_PAGE_SIZE);
    write_common_header(page, type, BTF_NODE_HEADER_SIZE, lsn);
    write_u16(page + BTF_NODE_COUNT_OFFSET, 0);
    write_u16(page + BTF_NODE_FREE_START_OFFSET, BTF_PAGE_SIZE);
    write_u16(page + BTF_NODE_FREE_END_OFFSET, BTF_NODE_SLOTS_OFFSET);
    write_u64(page + BTF_NODE_LINK_OFFSET, link);
    return 0;
}

int btf_node_page_decode(uint8_t page[BTF_PAGE_SIZE], uint64_t page_count,
                         btf_node_page_t *node) {
    if (page == NULL || node == NULL) return -1;
    btf_page_type_t type = (btf_page_type_t)page[4];
    if ((type != BTF_PAGE_LEAF && type != BTF_PAGE_INTERNAL) ||
        validate_common_header(page, type, BTF_NODE_HEADER_SIZE, &node->lsn) < 0) {
        return -1;
    }

    uint16_t count = read_u16(page + BTF_NODE_COUNT_OFFSET);
    uint16_t free_start = read_u16(page + BTF_NODE_FREE_START_OFFSET);
    uint16_t free_end = read_u16(page + BTF_NODE_FREE_END_OFFSET);
    uint64_t link = read_u64(page + BTF_NODE_LINK_OFFSET);
    size_t slots_end = BTF_NODE_SLOTS_OFFSET + (size_t)count * BTF_NODE_SLOT_SIZE;
    if (slots_end > BTF_PAGE_SIZE || free_end != slots_end || free_start < free_end ||
        free_start > BTF_PAGE_SIZE || read_u16(page + 30) != 0 ||
        (type == BTF_PAGE_INTERNAL && !btf_page_id_valid(link, page_count)) ||
        (type == BTF_PAGE_LEAF && link != 0 && !btf_page_id_valid(link, page_count))) {
        return -1;
    }

    for (uint16_t index = 0; index < count; index++) {
        const uint8_t *slot = page + BTF_NODE_SLOTS_OFFSET + (size_t)index * BTF_NODE_SLOT_SIZE;
        uint16_t offset = read_u16(slot);
        uint16_t length = read_u16(slot + 2);
        if (length == 0 || offset < free_start ||
            (size_t)offset + length > BTF_PAGE_SIZE) {
            return -1;
        }
        for (uint16_t prior = 0; prior < index; prior++) {
            const uint8_t *prior_slot = page + BTF_NODE_SLOTS_OFFSET +
                                        (size_t)prior * BTF_NODE_SLOT_SIZE;
            uint16_t prior_offset = read_u16(prior_slot);
            uint16_t prior_length = read_u16(prior_slot + 2);
            if ((size_t)offset < (size_t)prior_offset + prior_length &&
                (size_t)prior_offset < (size_t)offset + length) {
                return -1;
            }
        }
    }

    node->page = page;
    node->type = type;
    node->link = link;
    node->cell_count = count;
    node->free_start = free_start;
    node->free_end = free_end;
    return 0;
}

int btf_node_page_get_cell(const btf_node_page_t *node, uint16_t index,
                           const uint8_t **cell_out, uint16_t *cell_len_out) {
    if (node == NULL || node->page == NULL || cell_out == NULL || cell_len_out == NULL ||
        index >= node->cell_count) {
        return -1;
    }

    const uint8_t *slot = node->page + BTF_NODE_SLOTS_OFFSET +
                          (size_t)index * BTF_NODE_SLOT_SIZE;
    uint16_t offset = read_u16(slot);
    uint16_t cell_len = read_u16(slot + 2);
    if (cell_len == 0 || offset < node->free_start ||
        (size_t)offset + cell_len > BTF_PAGE_SIZE) {
        return -1;
    }
    *cell_len_out = cell_len;
    *cell_out = node->page + offset;
    return 0;
}

int btf_node_page_compact(btf_node_page_t *node) {
    if (node == NULL || node->page == NULL ||
        (node->type != BTF_PAGE_LEAF && node->type != BTF_PAGE_INTERNAL)) {
        return -1;
    }

    uint8_t compacted[BTF_PAGE_SIZE];
    uint16_t offsets[(BTF_PAGE_SIZE - BTF_NODE_SLOTS_OFFSET) / BTF_NODE_SLOT_SIZE];
    size_t destination = BTF_PAGE_SIZE;
    for (uint16_t index = 0; index < node->cell_count; index++) {
        const uint8_t *slot = node->page + BTF_NODE_SLOTS_OFFSET +
                              (size_t)index * BTF_NODE_SLOT_SIZE;
        uint16_t source = read_u16(slot);
        uint16_t length = read_u16(slot + 2);
        if (length == 0 || source < node->free_start ||
            (size_t)source + length > BTF_PAGE_SIZE || destination < length) {
            return -1;
        }
        destination -= length;
        offsets[index] = (uint16_t)destination;
        memcpy(compacted + destination, node->page + source, length);
    }

    size_t slot_end = BTF_NODE_SLOTS_OFFSET +
                      (size_t)node->cell_count * BTF_NODE_SLOT_SIZE;
    if (destination < slot_end) return -1;
    memcpy(node->page + destination, compacted + destination, BTF_PAGE_SIZE - destination);
    for (uint16_t index = 0; index < node->cell_count; index++) {
        uint8_t *slot = node->page + BTF_NODE_SLOTS_OFFSET +
                        (size_t)index * BTF_NODE_SLOT_SIZE;
        write_u16(slot, offsets[index]);
    }
    node->free_start = (uint16_t)destination;
    write_u16(node->page + BTF_NODE_FREE_START_OFFSET, node->free_start);
    return 0;
}

static int node_live_cell_bytes(const btf_node_page_t *node, size_t *bytes_out) {
    size_t bytes = 0;
    for (uint16_t index = 0; index < node->cell_count; index++) {
        const uint8_t *slot = node->page + BTF_NODE_SLOTS_OFFSET +
                              (size_t)index * BTF_NODE_SLOT_SIZE;
        uint16_t offset = read_u16(slot);
        uint16_t length = read_u16(slot + 2);
        if (length == 0 || offset < node->free_start ||
            (size_t)offset + length > BTF_PAGE_SIZE) {
            return -1;
        }
        bytes += length;
    }
    *bytes_out = bytes;
    return 0;
}

int btf_node_page_insert_at(btf_node_page_t *node, uint16_t index,
                            const uint8_t *cell, uint16_t cell_len) {
    if (node == NULL || node->page == NULL || cell == NULL || cell_len == 0 ||
        index > node->cell_count || node->cell_count == UINT16_MAX ||
        cell_len > BTF_PAGE_SIZE - BTF_NODE_HEADER_SIZE - BTF_NODE_SLOT_SIZE) {
        return -1;
    }

    size_t live_bytes = 0;
    if (node_live_cell_bytes(node, &live_bytes) < 0) return -1;
    size_t slot_end = BTF_NODE_SLOTS_OFFSET +
                      (size_t)node->cell_count * BTF_NODE_SLOT_SIZE;
    size_t required = (size_t)cell_len + BTF_NODE_SLOT_SIZE;
    if (BTF_PAGE_SIZE - slot_end - live_bytes < required) return -1;

    uint8_t cell_copy[BTF_PAGE_SIZE];
    memcpy(cell_copy, cell, cell_len);
    if ((size_t)node->free_start - node->free_end < required &&
        btf_node_page_compact(node) < 0) {
        return -1;
    }

    size_t slot_position = BTF_NODE_SLOTS_OFFSET + (size_t)index * BTF_NODE_SLOT_SIZE;
    size_t slots_to_move = (size_t)(node->cell_count - index) * BTF_NODE_SLOT_SIZE;
    memmove(node->page + slot_position + BTF_NODE_SLOT_SIZE,
            node->page + slot_position, slots_to_move);
    uint16_t new_offset = (uint16_t)(node->free_start - cell_len);
    memcpy(node->page + new_offset, cell_copy, cell_len);
    write_u16(node->page + slot_position, new_offset);
    write_u16(node->page + slot_position + 2, cell_len);
    node->cell_count++;
    node->free_start = new_offset;
    node->free_end = (uint16_t)(node->free_end + BTF_NODE_SLOT_SIZE);
    write_u16(node->page + BTF_NODE_COUNT_OFFSET, node->cell_count);
    write_u16(node->page + BTF_NODE_FREE_START_OFFSET, node->free_start);
    write_u16(node->page + BTF_NODE_FREE_END_OFFSET, node->free_end);
    return 0;
}

int btf_node_page_replace(btf_node_page_t *node, uint16_t index,
                          const uint8_t *cell, uint16_t cell_len) {
    if (node == NULL || node->page == NULL || cell == NULL || cell_len == 0 ||
        index >= node->cell_count || cell_len > BTF_PAGE_SIZE - BTF_NODE_HEADER_SIZE) {
        return -1;
    }

    size_t live_bytes = 0;
    if (node_live_cell_bytes(node, &live_bytes) < 0) return -1;
    const uint8_t *old_slot = node->page + BTF_NODE_SLOTS_OFFSET +
                              (size_t)index * BTF_NODE_SLOT_SIZE;
    uint16_t old_length = read_u16(old_slot + 2);
    size_t slot_end = BTF_NODE_SLOTS_OFFSET +
                      (size_t)node->cell_count * BTF_NODE_SLOT_SIZE;
    size_t free_after_compaction = BTF_PAGE_SIZE - slot_end - live_bytes + old_length;
    if (free_after_compaction < cell_len) return -1;

    uint8_t cell_copy[BTF_PAGE_SIZE];
    memcpy(cell_copy, cell, cell_len);
    if ((size_t)node->free_start - node->free_end < cell_len) {
        uint8_t rebuilt_page[BTF_PAGE_SIZE];
        btf_node_page_t rebuilt_node;
        if (btf_node_page_init(rebuilt_page, node->type, node->link, node->lsn) < 0 ||
            btf_node_page_decode(rebuilt_page, UINT64_MAX, &rebuilt_node) < 0) {
            return -1;
        }
        for (uint16_t cell_index = 0; cell_index < node->cell_count; cell_index++) {
            const uint8_t *source_cell = NULL;
            uint16_t source_len = 0;
            if (cell_index == index) {
                source_cell = cell_copy;
                source_len = cell_len;
            } else if (btf_node_page_get_cell(node, cell_index,
                                              &source_cell, &source_len) < 0) {
                return -1;
            }
            if (btf_node_page_insert_at(&rebuilt_node, rebuilt_node.cell_count,
                                        source_cell, source_len) < 0) {
                return -1;
            }
        }
        memcpy(node->page, rebuilt_page, BTF_PAGE_SIZE);
        rebuilt_node.page = node->page;
        *node = rebuilt_node;
        return 0;
    }

    uint16_t new_offset = (uint16_t)(node->free_start - cell_len);
    memcpy(node->page + new_offset, cell_copy, cell_len);
    uint8_t *slot = node->page + BTF_NODE_SLOTS_OFFSET +
                    (size_t)index * BTF_NODE_SLOT_SIZE;
    write_u16(slot, new_offset);
    write_u16(slot + 2, cell_len);
    node->free_start = new_offset;
    write_u16(node->page + BTF_NODE_FREE_START_OFFSET, node->free_start);
    return 0;
}

int btf_leaf_cell_encode(uint8_t *buffer, size_t capacity,
                         const btf_leaf_cell_t *cell, size_t *encoded_len_out) {
    if (buffer == NULL || cell == NULL || encoded_len_out == NULL || cell->key == NULL ||
        cell->key_len == 0 || cell->key_len > BTF_MAX_KEY || cell->value_len > BTF_MAX_VALUE) {
        return -1;
    }

    size_t extra_value_size = 0;
    if (cell->value_storage == BTF_VALUE_INLINE) {
        if (cell->value_len > BTF_INLINE_VALUE_MAX || cell->overflow_page_id != 0 ||
            (cell->value_len > 0 && cell->inline_value == NULL)) {
            return -1;
        }
        extra_value_size = cell->value_len;
    } else if (cell->value_storage == BTF_VALUE_OVERFLOW) {
        if (cell->value_len <= BTF_INLINE_VALUE_MAX || cell->overflow_page_id == 0 ||
            cell->inline_value != NULL) {
            return -1;
        }
    } else {
        return -1;
    }

    size_t encoded_size = BTF_LEAF_CELL_HEADER_SIZE + cell->key_len + extra_value_size;
    if (encoded_size > capacity || encoded_size > UINT16_MAX) return -1;

    write_u64(buffer + BTF_LEAF_HASH_OFFSET, cell->hash);
    write_u16(buffer + BTF_LEAF_KEY_LEN_OFFSET, cell->key_len);
    write_u32(buffer + BTF_LEAF_VALUE_LEN_OFFSET, cell->value_len);
    buffer[BTF_LEAF_STORAGE_OFFSET] = (uint8_t)cell->value_storage;
    write_u64(buffer + BTF_LEAF_OVERFLOW_ID_OFFSET, cell->overflow_page_id);
    memcpy(buffer + BTF_LEAF_KEY_OFFSET, cell->key, cell->key_len);
    if (extra_value_size > 0) {
        memcpy(buffer + BTF_LEAF_KEY_OFFSET + cell->key_len, cell->inline_value, extra_value_size);
    }
    *encoded_len_out = encoded_size;
    return 0;
}

int btf_leaf_cell_decode(const uint8_t *buffer, size_t length, uint64_t page_count,
                         btf_leaf_cell_t *cell) {
    if (buffer == NULL || cell == NULL || length < BTF_LEAF_CELL_HEADER_SIZE) return -1;
    uint16_t key_len = read_u16(buffer + BTF_LEAF_KEY_LEN_OFFSET);
    uint32_t value_len = read_u32(buffer + BTF_LEAF_VALUE_LEN_OFFSET);
    uint8_t storage = buffer[BTF_LEAF_STORAGE_OFFSET];
    uint64_t overflow_page_id = read_u64(buffer + BTF_LEAF_OVERFLOW_ID_OFFSET);
    if (key_len == 0 || key_len > BTF_MAX_KEY || value_len > BTF_MAX_VALUE ||
        key_len > length - BTF_LEAF_CELL_HEADER_SIZE) {
        return -1;
    }

    size_t inline_len = 0;
    if (storage == BTF_VALUE_INLINE) {
        if (value_len > BTF_INLINE_VALUE_MAX || overflow_page_id != 0 ||
            value_len > length - BTF_LEAF_CELL_HEADER_SIZE - key_len) {
            return -1;
        }
        inline_len = value_len;
    } else if (storage == BTF_VALUE_OVERFLOW) {
        if (value_len <= BTF_INLINE_VALUE_MAX ||
            !btf_page_id_valid(overflow_page_id, page_count) ||
            length != BTF_LEAF_CELL_HEADER_SIZE + key_len) {
            return -1;
        }
    } else {
        return -1;
    }
    if (length != BTF_LEAF_CELL_HEADER_SIZE + key_len + inline_len) return -1;

    cell->hash = read_u64(buffer + BTF_LEAF_HASH_OFFSET);
    cell->key_len = key_len;
    cell->key = buffer + BTF_LEAF_KEY_OFFSET;
    cell->value_len = value_len;
    cell->value_storage = (btf_value_storage_t)storage;
    cell->overflow_page_id = overflow_page_id;
    cell->inline_value = storage == BTF_VALUE_INLINE ? cell->key + key_len : NULL;
    return 0;
}

int btf_internal_cell_encode(uint8_t *buffer, size_t capacity,
                             const btf_internal_cell_t *cell, size_t *encoded_len_out) {
    if (buffer == NULL || cell == NULL || encoded_len_out == NULL || cell->key == NULL ||
        cell->key_len == 0 || cell->key_len > BTF_MAX_KEY || cell->right_child_page_id == 0) {
        return -1;
    }
    size_t encoded_size = BTF_INTERNAL_CELL_HEADER_SIZE + cell->key_len;
    if (encoded_size > capacity || encoded_size > UINT16_MAX) return -1;

    write_u64(buffer + BTF_INTERNAL_HASH_OFFSET, cell->hash);
    write_u16(buffer + BTF_INTERNAL_KEY_LEN_OFFSET, cell->key_len);
    write_u64(buffer + BTF_INTERNAL_RIGHT_CHILD_OFFSET, cell->right_child_page_id);
    memcpy(buffer + BTF_INTERNAL_KEY_OFFSET, cell->key, cell->key_len);
    *encoded_len_out = encoded_size;
    return 0;
}

int btf_internal_cell_decode(const uint8_t *buffer, size_t length, uint64_t page_count,
                             btf_internal_cell_t *cell) {
    if (buffer == NULL || cell == NULL || length < BTF_INTERNAL_CELL_HEADER_SIZE) return -1;
    uint16_t key_len = read_u16(buffer + BTF_INTERNAL_KEY_LEN_OFFSET);
    uint64_t right_child_page_id = read_u64(buffer + BTF_INTERNAL_RIGHT_CHILD_OFFSET);
    if (key_len == 0 || key_len > BTF_MAX_KEY ||
        !btf_page_id_valid(right_child_page_id, page_count) ||
        length != BTF_INTERNAL_CELL_HEADER_SIZE + key_len) {
        return -1;
    }

    cell->hash = read_u64(buffer + BTF_INTERNAL_HASH_OFFSET);
    cell->key_len = key_len;
    cell->right_child_page_id = right_child_page_id;
    cell->key = buffer + BTF_INTERNAL_KEY_OFFSET;
    return 0;
}

int btf_overflow_page_encode(uint8_t page[BTF_PAGE_SIZE], uint64_t next_page_id,
                             const uint8_t *payload, uint16_t payload_len,
                             uint64_t lsn) {
    if (page == NULL || payload_len > BTF_OVERFLOW_PAYLOAD_MAX ||
        (payload_len > 0 && payload == NULL)) {
        return -1;
    }
    memset(page, 0, BTF_PAGE_SIZE);
    write_common_header(page, BTF_PAGE_OVERFLOW, BTF_OVERFLOW_HEADER_SIZE, lsn);
    write_u64(page + BTF_OVERFLOW_NEXT_OFFSET, next_page_id);
    write_u16(page + BTF_OVERFLOW_LENGTH_OFFSET, payload_len);
    if (payload_len > 0) memcpy(page + BTF_OVERFLOW_DATA_OFFSET, payload, payload_len);
    return 0;
}

int btf_overflow_page_decode(const uint8_t page[BTF_PAGE_SIZE], uint64_t page_count,
                             btf_overflow_page_t *overflow, uint64_t *lsn_out) {
    if (page == NULL || overflow == NULL ||
        validate_common_header(page, BTF_PAGE_OVERFLOW, BTF_OVERFLOW_HEADER_SIZE,
                               lsn_out) < 0) {
        return -1;
    }

    uint64_t next_page_id = read_u64(page + BTF_OVERFLOW_NEXT_OFFSET);
    uint16_t payload_len = read_u16(page + BTF_OVERFLOW_LENGTH_OFFSET);
    if (payload_len > BTF_OVERFLOW_PAYLOAD_MAX ||
        read_u32(page + 34) != 0 || read_u16(page + 38) != 0 ||
        (next_page_id != 0 && !btf_page_id_valid(next_page_id, page_count))) {
        return -1;
    }
    overflow->next_page_id = next_page_id;
    overflow->payload_len = payload_len;
    overflow->payload = page + BTF_OVERFLOW_DATA_OFFSET;
    return 0;
}

int btf_compare_keys(uint64_t left_hash, const uint8_t *left_key, uint16_t left_len,
                     uint64_t right_hash, const uint8_t *right_key, uint16_t right_len) {
    if (left_hash < right_hash) return -1;
    if (left_hash > right_hash) return 1;
    uint16_t shared_len = left_len < right_len ? left_len : right_len;
    int comparison = memcmp(left_key, right_key, shared_len);
    if (comparison < 0) return -1;
    if (comparison > 0) return 1;
    if (left_len < right_len) return -1;
    if (left_len > right_len) return 1;
    return 0;
}

bool btf_separator_goes_right(uint64_t key_hash, const uint8_t *key,
                               uint16_t key_len, uint64_t separator_hash,
                               const uint8_t *separator, uint16_t separator_len) {
    return btf_compare_keys(key_hash, key, key_len,
                            separator_hash, separator, separator_len) >= 0;
}
