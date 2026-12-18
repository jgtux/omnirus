# omnirus — PC-98/Motif live desktop charts for dwm
CC ?= cc
CFLAGS ?= -O2 -std=c11 -Wall -Wextra
XFLAGS := $(shell pkg-config --cflags x11 xft xrender)
XLIBS  := $(shell pkg-config --libs x11 xft xrender)
PREFIX ?= $(HOME)/.local
BIN    := omnirus

all: $(BIN)

$(BIN): src/omnirus.c
	$(CC) $(CFLAGS) $(XFLAGS) -o $@ $< $(XLIBS)

install: $(BIN)
	install -Dm755 $(BIN) $(PREFIX)/bin/$(BIN)

clean:
	rm -f $(BIN)

.PHONY: all install clean
