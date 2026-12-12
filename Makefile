CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra
PREFIX  ?= /usr/local

NCURSES_CFLAGS := $(shell pkg-config --cflags ncursesw 2>/dev/null)
NCURSES_LIBS   := $(shell pkg-config --libs ncursesw 2>/dev/null || echo -lncursesw)

OBJS = main.o sheet.o formula.o xlsx.o zipxml.o ods.o

vimxel: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(NCURSES_LIBS) -lz -lm -lpthread

%.o: %.c vimxel.h zipxml.h
	$(CC) $(CFLAGS) $(NCURSES_CFLAGS) -std=c11 -c $<

install: vimxel
	install -Dm755 vimxel $(DESTDIR)$(PREFIX)/bin/vimxel

clean:
	rm -f vimxel $(OBJS)

.PHONY: install clean
