CC      = gcc
CFLAGS  = -std=gnu11 -Wall -Wextra -O2 -pthread

all: bin/scraper bin/monitor

bin/%: src/%.c src/common.h
	mkdir -p bin
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -rf bin

.PHONY: all clean
