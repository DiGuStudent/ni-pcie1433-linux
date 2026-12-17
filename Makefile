CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -std=gnu11
LDFLAGS ?=
PREFIX ?= /usr/local

all: pcie1433_cli libpcie1433.so

pcie1433_cli: pcie1433.c pcie1433_cli.c pcie1433.h
	$(CC) $(CFLAGS) -o $@ pcie1433.c pcie1433_cli.c $(LDFLAGS)

libpcie1433.so: pcie1433.c pcie1433.h
	$(CC) $(CFLAGS) -fPIC -shared -o $@ pcie1433.c $(LDFLAGS)

install: all
	install -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/lib $(DESTDIR)$(PREFIX)/include $(DESTDIR)$(PREFIX)/share/pcie1433
	install -m 755 pcie1433_cli $(DESTDIR)$(PREFIX)/bin/
	install -m 755 libpcie1433.so $(DESTDIR)$(PREFIX)/lib/
	install -m 644 pcie1433.h $(DESTDIR)$(PREFIX)/include/

clean:
	rm -f pcie1433_cli libpcie1433.so *.o

.PHONY: all install clean
