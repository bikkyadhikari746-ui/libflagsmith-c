CC       ?= gcc
CFLAGS   := -O2 -Wall -Wextra -Wpedantic -std=c11 -D_POSIX_C_SOURCE=200809L
LDFLAGS  := -pthread -lrt
CURL_LD  := -lcurl

PREFIX   ?= /usr/local
INCDIR   := $(PREFIX)/include
BINDIR   := $(PREFIX)/bin

TARGETS  := flagsmithd demo

.PHONY: all clean install uninstall bench

all: $(TARGETS)

flagsmithd: flagsmithd.c flagsmith.h
	$(CC) $(CFLAGS) -o $@ flagsmithd.c $(LDFLAGS) $(CURL_LD)

demo: demo.c flagsmith.h
	$(CC) $(CFLAGS) -o $@ demo.c $(LDFLAGS)

bench: demo
	./demo --bench

install: all
	install -d $(DESTDIR)$(INCDIR) $(DESTDIR)$(BINDIR)
	install -m 0644 flagsmith.h $(DESTDIR)$(INCDIR)/flagsmith.h
	install -m 0755 flagsmithd $(DESTDIR)$(BINDIR)/flagsmithd

uninstall:
	rm -f $(DESTDIR)$(INCDIR)/flagsmith.h $(DESTDIR)$(BINDIR)/flagsmithd

clean:
	rm -f $(TARGETS)
