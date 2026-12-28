CC ?= gcc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Wpedantic -Wshadow -Wconversion
LDLIBS = -lm -pthread

SRC = src/physics.c src/ingest.c src/sim.c src/swpc.c src/ui.c src/main.c
OBJ = $(SRC:.c=.o)
HDR = src/rfmon.h

.PHONY: all clean test dist sanitize

all: rfmon

rfmon: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDLIBS)

src/%.o: src/%.c $(HDR)
	$(CC) $(CFLAGS) -c -o $@ $<

test: rfmon
	./rfmon --self-test

sanitize:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(CFLAGS) -g -fsanitize=address,undefined -fno-omit-frame-pointer" rfmon
	./rfmon --self-test

dist: clean
	rm -f ../rfmon-src.tar.gz
	tar -C .. --owner=0 --group=0 -czf ../rfmon-src.tar.gz \
	    --exclude='rfmon/rfmon' --exclude='*.o' --exclude='*.tar.gz' rfmon
	@ls -l ../rfmon-src.tar.gz

clean:
	rm -f $(OBJ) rfmon
