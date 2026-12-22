#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <unistd.h>
#include <errno.h>
#include "network.h"
#include "protocol.h"
#include <sys/socket.h>
#include <string.h>
#include "cache.h"
#include "pager.h"
#include "btree.h"

#define PORT 8080
#define MAX_EVENTS 64
#define CACHE_SIZE 1024
#define DB_FILE "engine.db"
#define ROOT_PAGE_ID 1

static int send_all(int fd, const void *buffer, size_t length) {
  const uint8_t *bytes = buffer;
  size_t sent = 0;
  while (sent < length) {
    ssize_t result = send(fd, bytes + sent, length - sent, MSG_NOSIGNAL);
    if (result < 0 && errno == EINTR) continue;
    if (result <= 0) return -1;
    sent += (size_t)result;
  }
  return 0;
}

static void close_checked(int fd, const char *description) {
  if (close(fd) < 0) perror(description);
}

static void close_client(int epoll_fd, int client_fd) {
  if (epoll_ctl(epoll_fd, EPOLL_CTL_DEL, client_fd, NULL) < 0 && errno != ENOENT) {
    perror("Failed to remove client from epoll");
  }
  if (close(client_fd) < 0) perror("Failed to close client socket");
}

uint64_t hash_string_to_u64(const char *str) {
    uint64_t hash = 14695981039346656037ULL; // FNV-1a 64-bit offset basis
    while (*str) {
        hash ^= (uint64_t)(unsigned char)*str++;
        hash *= 1099511628211ULL; // FNV-1a 64-bit prime
    }
    return hash;
}

int main(void) {
    int server_socket = init_server_socket(PORT);
    if (server_socket < 0) {
        perror("Failed to initialize server socket");
        return EXIT_FAILURE;
    }

    int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd == -1) {
        perror("Failed to setup epoll framework");
      close_checked(server_socket, "Failed to close server socket");
        return EXIT_FAILURE;
    }
    if (add_to_epoll(epoll_fd, server_socket, EPOLLIN) == -1) {
        perror("Failed to setup epoll framework");
        close_checked(epoll_fd, "Failed to close epoll descriptor");
        close_checked(server_socket, "Failed to close server socket");
        return EXIT_FAILURE;
    }

    cache_t *engine_cache = cache_create(CACHE_SIZE);
    if (!engine_cache){
      fprintf(stderr, "Failed to allocate memory cache.\n");
      close_checked(epoll_fd, "Failed to close epoll descriptor");
      close_checked(server_socket, "Failed to close server socket");
      return EXIT_FAILURE;
    }

    pager_t *db_pager = pager_open(DB_FILE);
    if (!db_pager){
      perror("Failed to initialize persistent block storage engine.");
      cache_free(engine_cache);
      close_checked(epoll_fd, "Failed to close epoll descriptor");
      close_checked(server_socket, "Failed to close server socket");
      return EXIT_FAILURE;
    }

    btree_t *db_tree = btree_open(db_pager, ROOT_PAGE_ID);
    if (!db_tree) {
        perror("Failed to initialize dynamic B-Tree subsystem");
        cache_free(engine_cache);
        if (pager_close(db_pager) < 0) perror("Failed to close pager");
        close_checked(epoll_fd, "Failed to close epoll descriptor");
        close_checked(server_socket, "Failed to close server socket");
      return EXIT_FAILURE;
    }

    struct epoll_event events[MAX_EVENTS];
    printf("Modular storage engine with disk persistence running on port %d...\n", PORT);

    while (1) {
        int num_events = epoll_wait(epoll_fd, events, MAX_EVENTS, -1);
        if (num_events == -1) {
            if (errno == EINTR) continue;
            break;
        }

        for (int i = 0; i < num_events; i++) {
            if (events[i].data.fd == server_socket) {
                // Handle new incoming client connections
                while (1) {
                    int client_socket = accept(server_socket, NULL, NULL);
                    if (client_socket < 0) {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        perror("Accept error");
                        break;
                    }
                    
                    if (make_socket_non_blocking(client_socket) < 0 ||
                        add_to_epoll(epoll_fd, client_socket, EPOLLIN | EPOLLET) == -1) {
                        if (errno != 0) perror("Failed to configure client socket");
                        if (close(client_socket) < 0) perror("Failed to close rejected client");
                    }
                }
            } else {
                // Process data from an existing client connection
                int client_fd = events[i].data.fd;
                db_header_t header;
                
                // Read exact header dimensions
                ssize_t bytes_read = read_exact(client_fd, &header, sizeof(db_header_t));
                if (bytes_read != (ssize_t)sizeof(db_header_t)) {
                    close_client(epoll_fd, client_fd);
                    continue;
                }

                if (parse_header(&header) < 0) {
                    static const char err_msg[] = "ERR: INVALID_REQUEST\n";
                    if (send_all(client_fd, err_msg, sizeof(err_msg) - 1) < 0) {
                        perror("Failed to send invalid-request response");
                    }
                    close_client(epoll_fd, client_fd);
                    continue;
                }

                printf("Valid Command Received: Opcode=0x%x, KeyLen=%u, ValLen=%u\n",
                       header.opcode, header.key_len, header.val_len);
                
                char *key = malloc(header.key_len+1);
                uint8_t *value = malloc((size_t)header.val_len + 1);
                if (key == NULL || value == NULL) {
                    fprintf(stderr, "Failed to allocate request buffers.\n");
                    free(key);
                    free(value);
                    close_client(epoll_fd, client_fd);
                    continue;
                }

                ssize_t key_bytes = read_exact(client_fd, key, header.key_len);
                if (key_bytes != header.key_len) {
                    free(key);
                    free(value);
                    close_client(epoll_fd, client_fd);
                    continue;
                }
                key[header.key_len] = '\0';

                if (header.val_len>0){
                  ssize_t value_bytes = read_exact(client_fd, value, header.val_len);
                  if (value_bytes != header.val_len) {
                    free(key);
                    free(value);
                    close_client(epoll_fd, client_fd);
                    continue;
                  }
                  value[header.val_len] = '\0';
                }

                uint64_t btree_key = hash_string_to_u64(key);

                if (header.opcode == OP_SET) {
                  int cache_result = cache_set(engine_cache, key, value, header.val_len);
                  printf("ENGINE: SET Key=[%s] (Hash=0x%lx) ValLen=%u\n", key, btree_key, header.val_len);
                  
                  if (cache_result >= 0 && btree_insert(db_tree, btree_key, value, header.val_len) == 0) {
                      printf("B-TREE: Successfully structured and flushed data down to disk blocks.\n");
                  } else {
                      printf("B-TREE ERROR: Failed disk synchronization routine.\n");
                      static const char error[] = "ERR: INTERNAL\n";
                      if (send_all(client_fd, error, sizeof(error) - 1) < 0) perror("Failed to send error response");
                      free(key);
                      free(value);
                      close_client(epoll_fd, client_fd);
                      continue;
                  }

                  static const char ack[] = "STORED\n";
                  if (send_all(client_fd, ack, sizeof(ack) - 1) < 0) {
                    perror("Failed to send SET response");
                    free(key);
                    free(value);
                    close_client(epoll_fd, client_fd);
                    continue;
                  }

                } else if (header.opcode == OP_GET) {
                  cache_node_t *node = cache_get(engine_cache, key);
                  if (node) {
                      printf("ENGINE: HIT Key=[%s]\n", key);
                      if (send_all(client_fd, node->value, node->val_len) < 0 ||
                          send_all(client_fd, "\n", 1) < 0) {
                          perror("Failed to send cache value");
                          free(key);
                          free(value);
                          close_client(epoll_fd, client_fd);
                          continue;
                        }
                  } else {
                      printf("ENGINE: MEMORY CACHE MISS -> Searching B-Tree indices for Hash=0x%lx...\n", btree_key);
                      uint8_t disk_val_buffer[MAX_VAL];
                      uint32_t disk_val_len = 0;

                      if (btree_get(db_tree, btree_key, disk_val_buffer, &disk_val_len)) {
                          printf("B-TREE HIT: Recovered data from physical sector files. Warming cache...\n");
                          
                          if (cache_set(engine_cache, key, disk_val_buffer, disk_val_len) < 0) {
                              static const char error[] = "ERR: INTERNAL\n";
                              if (send_all(client_fd, error, sizeof(error) - 1) < 0) perror("Failed to send error response");
                              free(key);
                              free(value);
                              close_client(epoll_fd, client_fd);
                              continue;
                            }
                          
                          if (send_all(client_fd, disk_val_buffer, disk_val_len) < 0 ||
                              send_all(client_fd, "\n", 1) < 0) {
                              perror("Failed to send disk value");
                              free(key);
                              free(value);
                              close_client(epoll_fd, client_fd);
                              continue;
                            }
                      } else {
                          printf("B-TREE MISS: Key coordinate does not exist.\n");
                          char not_found[] = "ERR: NOT_FOUND\n";
                          if (send_all(client_fd, not_found, sizeof(not_found) - 1) < 0) {
                              perror("Failed to send not-found response");
                              free(key);
                              free(value);
                              close_client(epoll_fd, client_fd);
                              continue;
                            }
                        } 
                  }
                  } else {
                    char unknown[] = "ERR: UNKNOWN_OPCODE\n";
                    if (send_all(client_fd, unknown, sizeof(unknown) - 1) < 0) {
                      perror("Failed to send unknown-opcode response");
                      free(key);
                      free(value);
                      close_client(epoll_fd, client_fd);
                      continue;
                    }
                }

                printf("Successfully parsed payload -> Key: [%s] | ValLen: %u\n", key, header.val_len);
                
                free(key);
                free(value);
            }
        }
    }

    cache_free(engine_cache);
    free(db_tree);
    if (pager_close(db_pager) < 0) perror("Failed to close pager cleanly");
    close_checked(server_socket, "Failed to close server socket");
    close_checked(epoll_fd, "Failed to close epoll descriptor");
    return 0;
}
