# Makefile for qr
# See LICENSE file for copyright and license details.

include config.mk

$(PROG): $(PROG).c config.mk
	$(CC) $(CPPFLAGS) $(QR_CFLAGS) $(CFLAGS) -DVERSION="\"$(VERSION)\"" $(PROG).c $(LDFLAGS) $(LIBS) -o $(PROG)

all: $(PROG)
.PHONY: all

clean:
	@rm -f $(PROG) $(PROG).exe
	@rm -rf tests.tmp
.PHONY: clean

install: all
	@echo installing executable file to $(DESTDIR)$(PREFIX)/bin
	@install -d $(DESTDIR)$(PREFIX)/bin
	@install -m 755 $(PROG) $(DESTDIR)$(PREFIX)/bin/$(PROG)
	@echo installing manual page to $(DESTDIR)$(MANDIR)/man1
	@install -d $(DESTDIR)$(MANDIR)/man1
	@install -m 644 $(PROG).1 $(DESTDIR)$(MANDIR)/man1/$(PROG).1
.PHONY: install

uninstall:
	@echo removing executable file from $(DESTDIR)$(PREFIX)/bin
	@rm -f $(DESTDIR)$(PREFIX)/bin/$(PROG)
	@echo removing manual page from $(DESTDIR)$(MANDIR)/man1
	@rm -f $(DESTDIR)$(MANDIR)/man1/$(PROG).1
.PHONY: uninstall

# Font and ImageMagick command used by tests (FONT may be a name or a file path)
FONT ?= FreeMono
CONVERT ?= $$(command -v magick || echo convert)

test: $(PROG)
	@QR=./$(PROG) FONT='$(FONT)' CONVERT="$(CONVERT)" VERSION='$(VERSION)' sh tests.sh
.PHONY: test
