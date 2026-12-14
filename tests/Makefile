CC := gcc
CFLAGS := -Wall -Wextra -Werror -O2 -pthread

all: test_functional test_stress

test_functional: test_functional.c
	$(CC) $(CFLAGS) -o $@ $<

test_stress: test_stress.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f test_functional test_stress
