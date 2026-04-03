CC = gcc
CFLAGS ?= -O2
LDFLAGS ?=

PREFIX ?= /usr/local
DESTDIR ?=

EXTRA = -Wall
CFLAGS += $(EXTRA)
LDFLAGS += $(EXTRA)
LDLIBS = -lxxhash

OBJS = dedupe.o


all: dedupe

install: all
	install -D -m755 dedupe $(DESTDIR)$(PREFIX)/sbin/dedupe

clean:
	rm -f dedupe *.o


dedupe: $(OBJS)

*.o: Makefile
