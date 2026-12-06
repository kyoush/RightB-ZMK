# Host tests of the logic in src/ptag_core.c (needs only gcc and make).
CC ?= gcc
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined

test_ptag_core: test_ptag_core.c ../src/ptag_core.c ../include/ptag_core.h ../include/ptag.h
	$(CC) $(CFLAGS) -I../include -o $@ test_ptag_core.c ../src/ptag_core.c

.PHONY: test clean
test: test_ptag_core
	./test_ptag_core

clean:
	rm -f test_ptag_core
