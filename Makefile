CC = gcc
CFLAGS ?= -O2
STRICT_CFLAGS = -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Wpedantic -Werror
CPPFLAGS += -Isrc
SRCS = src/main.c src/network.c src/protocol.c src/cache.c src/pager.c src/btree.c
OBJS = $(SRCS:.c=.o)
TARGET = engine_server
SANITIZER_FLAGS = -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) $(STRICT_CFLAGS) $(LDFLAGS) -o $(TARGET) $(OBJS)

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -c $< -o $@

test: $(TARGET)
	python3 -m unittest discover -s tests -v

sanitize:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(CFLAGS) $(SANITIZER_FLAGS)" LDFLAGS="$(LDFLAGS) $(SANITIZER_FLAGS)" test
	$(MAKE) clean

clean:
	rm -f src/*.o $(TARGET)

.PHONY: all clean test sanitize
