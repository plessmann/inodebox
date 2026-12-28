CC        ?= cc
MSGFMT    ?= msgfmt
CFLAGS    ?= -O2 -g -fstack-protector-strong -D_FORTIFY_SOURCE=2
CFLAGS    += -std=gnu17 -Wall -Wextra -Wshadow
PREFIX    ?= /usr/local
LOCALEDIR ?= $(PREFIX)/share/locale
MANDIR    ?= $(PREFIX)/share/man
DESTDIR   ?=

LANGUAGES    := $(patsubst po/%.po,%,$(wildcard po/*.po))
TRANSLATIONS := $(LANGUAGES:%=po/%.mo)

all: inodebox $(TRANSLATIONS)

inodebox: inodebox.c
	$(CC) $(CPPFLAGS) -DLOCALEDIR='"$(LOCALEDIR)"' $(CFLAGS) $(LDFLAGS) -o $@ $<

po/%.mo: po/%.po
	$(MSGFMT) --check-format -o $@ $<

install: all
	install -D -m 755 inodebox $(DESTDIR)$(PREFIX)/sbin/inodebox
	install -D -m 644 man/inodebox.8 $(DESTDIR)$(MANDIR)/man8/inodebox.8
	install -D -m 644 man/inodebox.de.8 $(DESTDIR)$(MANDIR)/de/man8/inodebox.8
	for lang in $(LANGUAGES); do \
		install -D -m 644 po/$$lang.mo $(DESTDIR)$(LOCALEDIR)/$$lang/LC_MESSAGES/inodebox.mo || exit 1; \
	done

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/sbin/inodebox
	rm -f $(DESTDIR)$(MANDIR)/man8/inodebox.8 $(DESTDIR)$(MANDIR)/de/man8/inodebox.8
	rm -f $(LANGUAGES:%=$(DESTDIR)$(LOCALEDIR)/%/LC_MESSAGES/inodebox.mo)

# Needs root and loop devices. Temporarily changes /etc/fstab, so run it in a VM or CI only.
check: inodebox
	bash tests/run.sh ./inodebox

# Update the translations after changing messages in inodebox.c
update-po:
	xgettext --from-code=UTF-8 --keyword=_ --keyword=N_ --add-comments=no -o po/inodebox.pot inodebox.c
	for lang in $(LANGUAGES); do msgmerge --update --backup=none po/$$lang.po po/inodebox.pot; done
	rm -f po/inodebox.pot

clean:
	rm -f inodebox $(TRANSLATIONS)

.PHONY: all install uninstall check update-po clean
