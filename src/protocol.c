#include "protocol.h"
#include <netinet/in.h>
#include <string.h>

int parse_header(db_header_t *header) {

    if (header == NULL) {
        return -1;
    }

    if (header->magic != MAGIC_BYTE) {
        return -1; // Invalid packet protocol identification
    }

    // Convert network byte order to host byte order
    header->key_len = ntohs(header->key_len);
    header->val_len = ntohl(header->val_len);

    if (header->key_len == 0 || header->key_len > MAX_KEY || header->val_len > MAX_VAL) {
        return -1;
    }

    if ((header->opcode == OP_GET || header->opcode == OP_DEL) && header->val_len != 0) {
        return -1;
    }

    if (header->opcode != OP_GET && header->opcode != OP_SET && header->opcode != OP_DEL) {
        return -1;
    }

    return 0;
}
