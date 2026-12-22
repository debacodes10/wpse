#include <arpa/inet.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "btree.h"
#include "cache.h"
#include "network.h"
#include "pager.h"
#include "protocol.h"

#define PORT 8080
#define MAX_EVENTS 64
#define CACHE_SIZE 1024
#define DB_FILE "engine.db"
#define INPUT_BUFFER_CAP 65536U
#define OUTPUT_BUFFER_CAP 65536U
#define RESPONSE_HEADER_SIZE 5U
#define MAX_RESPONSE_SIZE (RESPONSE_HEADER_SIZE + MAX_VAL)

typedef enum {
    PARSER_HEADER,
    PARSER_PAYLOAD
} parser_state_t;

typedef enum {
    RESPONSE_OK = 0,
    RESPONSE_NOT_FOUND = 1,
    RESPONSE_ERROR = 2
} response_status_t;

typedef enum {
    PARSE_INVALID = -1,
    PARSE_NEEDS_INPUT = 0,
    PARSE_OUTPUT_BLOCKED = 1
} parse_result_t;

typedef struct client {
    int fd;
    parser_state_t parser_state;
    db_header_t request_header;
    size_t request_size;
    size_t input_used;
    size_t output_used;
    bool read_closed;
    uint8_t input[INPUT_BUFFER_CAP];
    uint8_t output[OUTPUT_BUFFER_CAP];
    struct client *next;
} client_t;

static char listener_marker;

static uint64_t hash_bytes_to_u64(const uint8_t *bytes, size_t length) {
    uint64_t hash = 14695981039346656037ULL;
    for (size_t index = 0; index < length; index++) {
        hash ^= bytes[index];
        hash *= 1099511628211ULL;
    }
    return hash;
}

static void close_checked(int fd, const char *description) {
    if (close(fd) < 0) perror(description);
}

static void close_client(int epoll_fd, client_t **clients, client_t *client) {
    if (epoll_ctl(epoll_fd, EPOLL_CTL_DEL, client->fd, NULL) < 0 && errno != ENOENT) {
        perror("Failed to remove client from epoll");
    }
    if (close(client->fd) < 0) perror("Failed to close client socket");

    client_t **link = clients;
    while (*link != NULL && *link != client) link = &(*link)->next;
    if (*link == client) *link = client->next;
    free(client);
}

static int update_client_events(int epoll_fd, client_t *client, bool add) {
    struct epoll_event event;
    event.events = EPOLLET | EPOLLRDHUP;
    event.data.ptr = client;

    if (!client->read_closed && client->input_used < INPUT_BUFFER_CAP &&
        client->output_used <= OUTPUT_BUFFER_CAP - MAX_RESPONSE_SIZE) {
        event.events |= EPOLLIN;
    }
    if (client->output_used > 0) event.events |= EPOLLOUT;

    int operation = add ? EPOLL_CTL_ADD : EPOLL_CTL_MOD;
    return epoll_ctl(epoll_fd, operation, client->fd, &event);
}

static int append_response(client_t *client, response_status_t status,
                           const uint8_t *value, uint32_t value_len) {
    if (value_len > MAX_VAL || (value_len > 0 && value == NULL) ||
        client->output_used > OUTPUT_BUFFER_CAP - RESPONSE_HEADER_SIZE - value_len) {
        return -1;
    }

    uint8_t *frame = client->output + client->output_used;
    frame[0] = (uint8_t)status;
    uint32_t network_length = htonl(value_len);
    memcpy(frame + 1, &network_length, sizeof(network_length));
    if (value_len > 0) memcpy(frame + RESPONSE_HEADER_SIZE, value, value_len);
    client->output_used += RESPONSE_HEADER_SIZE + value_len;
    return 0;
}

static response_status_t execute_request(cache_t *cache, btree_t *tree,
                                         const db_header_t *header,
                                         const uint8_t *payload,
                                         uint8_t value_out[MAX_VAL],
                                         uint32_t *value_len_out) {
    char key[MAX_KEY + 1];
    memcpy(key, payload, header->key_len);
    key[header->key_len] = '\0';

    const uint8_t *key_bytes = payload;
    const uint8_t *value = payload + header->key_len;
    uint64_t btree_key = hash_bytes_to_u64(key_bytes, header->key_len);
    bool cacheable = memchr(key_bytes, '\0', header->key_len) == NULL;
    *value_len_out = 0;

    if (header->opcode == OP_SET) {
        if (btree_insert(tree, btree_key, key_bytes, header->key_len,
                         value, header->val_len) < 0) {
            return RESPONSE_ERROR;
        }
        if (cacheable && cache_set(cache, key, value, header->val_len) < 0) {
            return RESPONSE_ERROR;
        }
        return RESPONSE_OK;
    }

    if (header->opcode == OP_GET) {
        cache_node_t *node = cacheable ? cache_get(cache, key) : NULL;
        if (node != NULL) {
            *value_len_out = node->val_len;
            if (*value_len_out > 0) memcpy(value_out, node->value, *value_len_out);
            return RESPONSE_OK;
        }

        btree_result_t get_result = btree_get(tree, btree_key, key_bytes, header->key_len,
                                              value_out, value_len_out);
        if (get_result == BTREE_FOUND) {
            if (cacheable && cache_set(cache, key, value_out, *value_len_out) < 0) {
                return RESPONSE_ERROR;
            }
            return RESPONSE_OK;
        }
        return get_result == BTREE_NOT_FOUND ? RESPONSE_NOT_FOUND : RESPONSE_ERROR;
    }

    return RESPONSE_ERROR;
}

static parse_result_t process_buffered_requests(client_t *client,
                                                cache_t *cache,
                                                btree_t *tree) {
    for (;;) {
        if (client->parser_state == PARSER_HEADER) {
            if (client->input_used < sizeof(db_header_t)) return PARSE_NEEDS_INPUT;
            memcpy(&client->request_header, client->input, sizeof(db_header_t));
            if (parse_header(&client->request_header) < 0) return PARSE_INVALID;
            client->request_size = sizeof(db_header_t) + client->request_header.key_len +
                                   client->request_header.val_len;
            client->parser_state = PARSER_PAYLOAD;
        }

        if (client->input_used < client->request_size) return PARSE_NEEDS_INPUT;
        if (client->output_used > OUTPUT_BUFFER_CAP - MAX_RESPONSE_SIZE) {
            return PARSE_OUTPUT_BLOCKED;
        }

        uint8_t response_value[MAX_VAL];
        uint32_t response_value_len = 0;
        response_status_t status = execute_request(
            cache, tree, &client->request_header,
            client->input + sizeof(db_header_t), response_value, &response_value_len);
        if (append_response(client, status, response_value, response_value_len) < 0) {
            return PARSE_INVALID;
        }

        size_t remaining = client->input_used - client->request_size;
        memmove(client->input, client->input + client->request_size, remaining);
        client->input_used = remaining;
        client->request_size = 0;
        client->parser_state = PARSER_HEADER;
    }
}

static int flush_client_output(client_t *client) {
    while (client->output_used > 0) {
        ssize_t written = send(client->fd, client->output, client->output_used, MSG_NOSIGNAL);
        if (written < 0 && errno == EINTR) continue;
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 1;
        if (written <= 0) return -1;

        size_t remaining = client->output_used - (size_t)written;
        memmove(client->output, client->output + written, remaining);
        client->output_used = remaining;
    }
    return 0;
}

static bool has_incomplete_request(const client_t *client) {
    if (client->input_used == 0) return false;
    if (client->parser_state == PARSER_HEADER) {
        return client->input_used < sizeof(db_header_t);
    }
    return client->input_used < client->request_size;
}

static int service_client(int epoll_fd, client_t *client,
                          cache_t *cache, btree_t *tree) {
    for (;;) {
        parse_result_t parse_result = process_buffered_requests(client, cache, tree);
        if (parse_result == PARSE_INVALID) return -1;

        if (client->read_closed && has_incomplete_request(client)) {
            client->input_used = 0;
            client->request_size = 0;
            client->parser_state = PARSER_HEADER;
        }

        if (client->output_used > 0) {
            int write_result = flush_client_output(client);
            if (write_result < 0) return -1;
            if (write_result > 0) {
                if (client->output_used > OUTPUT_BUFFER_CAP - MAX_RESPONSE_SIZE ||
                    client->input_used == INPUT_BUFFER_CAP) {
                    break;
                }

                ssize_t received = read(client->fd, client->input + client->input_used,
                                        INPUT_BUFFER_CAP - client->input_used);
                if (received > 0) {
                    client->input_used += (size_t)received;
                    continue;
                }
                if (received == 0) {
                    client->read_closed = true;
                    continue;
                }
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                return -1;
            }
            continue;
        }

        if (client->read_closed) return 1;
        if (parse_result == PARSE_OUTPUT_BLOCKED) return -1;
        if (client->input_used == INPUT_BUFFER_CAP) return -1;

        ssize_t received = read(client->fd, client->input + client->input_used,
                                INPUT_BUFFER_CAP - client->input_used);
        if (received > 0) {
            client->input_used += (size_t)received;
            continue;
        }
        if (received == 0) {
            client->read_closed = true;
            continue;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        return -1;
    }

    return update_client_events(epoll_fd, client, false) < 0 ? -1 : 0;
}

static void accept_clients(int epoll_fd, int server_socket, client_t **clients) {
    for (;;) {
        int client_fd = accept(server_socket, NULL, NULL);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            perror("Accept error");
            return;
        }

        if (make_socket_non_blocking(client_fd) < 0) {
            perror("Failed to make client socket nonblocking");
            close_checked(client_fd, "Failed to close rejected client");
            continue;
        }

        client_t *client = calloc(1, sizeof(*client));
        if (client == NULL) {
            perror("Failed to allocate client buffers");
            close_checked(client_fd, "Failed to close rejected client");
            continue;
        }
        client->fd = client_fd;
        client->parser_state = PARSER_HEADER;

        if (update_client_events(epoll_fd, client, true) < 0) {
            perror("Failed to register client with epoll");
            close_checked(client_fd, "Failed to close rejected client");
            free(client);
            continue;
        }

        client->next = *clients;
        *clients = client;
    }
}

int main(void) {
    int server_socket = init_server_socket(PORT);
    if (server_socket < 0) {
        perror("Failed to initialize server socket");
        return EXIT_FAILURE;
    }

    int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd < 0) {
        perror("Failed to create epoll instance");
        close_checked(server_socket, "Failed to close server socket");
        return EXIT_FAILURE;
    }

    struct epoll_event listener_event = {
        .events = EPOLLIN | EPOLLET,
        .data.ptr = &listener_marker
    };
    if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, server_socket, &listener_event) < 0) {
        perror("Failed to register server socket");
        close_checked(epoll_fd, "Failed to close epoll descriptor");
        close_checked(server_socket, "Failed to close server socket");
        return EXIT_FAILURE;
    }

    cache_t *cache = cache_create(CACHE_SIZE);
    if (cache == NULL) {
        fprintf(stderr, "Failed to allocate memory cache.\n");
        close_checked(epoll_fd, "Failed to close epoll descriptor");
        close_checked(server_socket, "Failed to close server socket");
        return EXIT_FAILURE;
    }

    pager_t *pager = pager_open(DB_FILE);
    if (pager == NULL) {
        perror("Failed to initialize persistent block storage engine");
        cache_free(cache);
        close_checked(epoll_fd, "Failed to close epoll descriptor");
        close_checked(server_socket, "Failed to close server socket");
        return EXIT_FAILURE;
    }

    btree_t *tree = btree_open(pager);
    if (tree == NULL) {
        perror("Failed to initialize B-tree");
        cache_free(cache);
        if (pager_close(pager) < 0) perror("Failed to close pager");
        close_checked(epoll_fd, "Failed to close epoll descriptor");
        close_checked(server_socket, "Failed to close server socket");
        return EXIT_FAILURE;
    }

    client_t *clients = NULL;
    struct epoll_event events[MAX_EVENTS];
    printf("Modular storage engine with disk persistence running on port %d...\n", PORT);

    for (;;) {
        int event_count = epoll_wait(epoll_fd, events, MAX_EVENTS, -1);
        if (event_count < 0) {
            if (errno == EINTR) continue;
            perror("epoll_wait failed");
            break;
        }

        for (int i = 0; i < event_count; i++) {
            if (events[i].data.ptr == &listener_marker) {
                accept_clients(epoll_fd, server_socket, &clients);
                continue;
            }

            client_t *client = events[i].data.ptr;
            if ((events[i].events & EPOLLERR) != 0 ||
                service_client(epoll_fd, client, cache, tree) != 0) {
                close_client(epoll_fd, &clients, client);
            }
        }
    }

    while (clients != NULL) close_client(epoll_fd, &clients, clients);
    cache_free(cache);
    free(tree);
    if (pager_close(pager) < 0) perror("Failed to close pager cleanly");
    close_checked(server_socket, "Failed to close server socket");
    close_checked(epoll_fd, "Failed to close epoll descriptor");
    return EXIT_FAILURE;
}