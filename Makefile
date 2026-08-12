CC     = cc
CFLAGS = -std=gnu11 -Wall -Wextra -O2 -g

all: pub sub

pub: pub.c mdpacket.h
	$(CC) $(CFLAGS) -o $@ pub.c

sub: sub.c mdpacket.h
	$(CC) $(CFLAGS) -o $@ sub.c

clean:
	rm -rf pub sub *.dSYM

.PHONY: all clean
