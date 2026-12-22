CC = gcc
CFLAGS ?= -O2
STRICT_CFLAGS = -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Wpedantic -Werror
CPPFLAGS += -Isrc
SRCS = src/main.c src/network.c src/protocol.c src/cache.c src/pager.c src/btree.c src/btree_format.c
OBJS = $(SRCS:.c=.o)
TARGET = engine_server
SANITIZER_FLAGS = -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) $(STRICT_CFLAGS) $(LDFLAGS) -o $(TARGET) $(OBJS)

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -c $< -o $@

test: $(TARGET) test-format test-leaf test-splits test-overflow test-btree
	python3 -m unittest discover -s tests -v

test-format:
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) tests/test_btree_format.c src/btree_format.c -o /tmp/wpse-btree-format-test
	/tmp/wpse-btree-format-test

test-btree:
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) tests/test_btree.c src/btree.c src/pager.c src/btree_format.c -o /tmp/wpse-btree-test
	/tmp/wpse-btree-test

test-overflow:
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) tests/test_btree_overflow.c src/btree.c src/pager.c src/btree_format.c -o /tmp/wpse-btree-overflow-test
	/tmp/wpse-btree-overflow-test

test-leaf:
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) tests/test_btree_leaf.c src/btree.c src/pager.c src/btree_format.c -o /tmp/wpse-btree-leaf-test
	/tmp/wpse-btree-leaf-test

test-splits:
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) tests/test_btree_splits.c src/btree.c src/pager.c src/btree_format.c -o /tmp/wpse-btree-splits-test
	/tmp/wpse-btree-splits-test

sanitize:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(CFLAGS) $(SANITIZER_FLAGS)" LDFLAGS="$(LDFLAGS) $(SANITIZER_FLAGS)" test
	$(MAKE) clean

clean:
	rm -f src/*.o $(TARGET)

.PHONY: all clean test test-format test-btree test-leaf test-splits test-overflow sanitize
