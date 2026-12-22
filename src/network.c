#include "network.h"
#include <stdio.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <sys/epoll.h>
#include <netinet/in.h>
#include <unistd.h>
#include <errno.h>

int make_socket_non_blocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags == -1) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

int init_server_socket(int port) {
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) return -1;

    int opt = 1;
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        int saved_errno = errno;
        if (close(server_fd) < 0) perror("Failed to close server socket");
        errno = saved_errno;
        return -1;
    }

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = INADDR_ANY
    };

    if (bind(server_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 ||
        make_socket_non_blocking(server_fd) < 0 || listen(server_fd, SOMAXCONN) < 0) {
        int saved_errno = errno;
        if (close(server_fd) < 0) perror("Failed to close server socket");
        errno = saved_errno;
        return -1;
    }

    return server_fd;
}
