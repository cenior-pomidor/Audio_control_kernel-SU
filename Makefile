CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -Werror -std=c11

SRCS := src/main.c src/config.c src/gesture.c
TEST_SRCS := tests/test_gesture.c src/config.c src/gesture.c

.PHONY: all test clean

all: build/volmedia_daemon

build/volmedia_daemon: $(SRCS) src/config.h src/gesture.h
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(SRCS)

build/test_gesture: $(TEST_SRCS) src/config.h src/gesture.h
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(TEST_SRCS)

test: build/test_gesture
	./build/test_gesture

clean:
	rm -rf build dist
