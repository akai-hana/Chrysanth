CC ?= cc
CFLAGS ?= -O3 -flto -Wall -Wextra -std=c11
LDLIBS = -lX11 -lXrandr -lXext -lXfixes -lXss -lGL -lm

PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
DATADIR ?= $(PREFIX)/share/chrysanth
CONFIG_DIR ?= $(or $(XDG_CONFIG_HOME),$(HOME)/.config)/chrysanth

.PHONY: all clean install install-config uninstall test

all: chrysanth

chrysanth: chrysanth.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f chrysanth

install: chrysanth
	install -Dm755 chrysanth "$(DESTDIR)$(BINDIR)/chrysanth"
	install -Dm644 chrysanth.conf "$(DESTDIR)$(DATADIR)/chrysanth.conf"
	cp -R shaders "$(DESTDIR)$(DATADIR)/" # the example config's shader path is relative to the config file

install-config:
	@if [ -e "$(CONFIG_DIR)/chrysanth.conf" ] && [ "$(FORCE)" != "1" ]; then \
		echo "install-config: keeping existing $(CONFIG_DIR)/chrysanth.conf (use FORCE=1 to replace)"; \
	else \
		install -Dm644 chrysanth.conf "$(CONFIG_DIR)/chrysanth.conf"; \
	fi
	@if [ -e "$(CONFIG_DIR)/shaders" ] && [ "$(FORCE)" != "1" ]; then \
		echo "install-config: keeping existing $(CONFIG_DIR)/shaders (use FORCE=1 to replace)"; \
	else \
		cp -R shaders "$(CONFIG_DIR)/"; \
	fi

uninstall:
	rm -f "$(DESTDIR)$(BINDIR)/chrysanth" "$(DESTDIR)$(DATADIR)/chrysanth.conf"
	rm -rf "$(DESTDIR)$(DATADIR)/shaders"

test: chrysanth
	sh tests/smoke.sh
