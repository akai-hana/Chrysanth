CC ?= cc
CFLAGS ?= -O3 -flto -Wall -Wextra -std=c11
SAN_FLAGS ?= -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -Wall -Wextra -std=c11
LDLIBS = -lX11 -lXrandr -lXext -lXfixes -lXss -lGL -lm

PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
DATADIR ?= $(PREFIX)/share/chrysanth
CONFIG_DIR ?= $(or $(XDG_CONFIG_HOME),$(HOME)/.config)/chrysanth

.PHONY: all clean install install-config uninstall test test-sanitize

all: chrysanth

chrysanth: chrysanth.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

tests/unit: tests/unit.c chrysanth.c
	$(CC) $(CFLAGS) -o $@ tests/unit.c $(LDLIBS)

tests/x11-helper: tests/x11-helper.c
	$(CC) $(CFLAGS) -o $@ $< -lX11

clean:
	rm -f chrysanth chrysanth-sanitize tests/unit tests/unit-sanitize tests/x11-helper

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

test: chrysanth tests/unit tests/x11-helper
	./tests/unit
	sh tests/smoke.sh

chrysanth-sanitize: chrysanth.c
	$(CC) $(SAN_FLAGS) -o $@ $< $(LDLIBS)

tests/unit-sanitize: tests/unit.c chrysanth.c
	$(CC) $(SAN_FLAGS) -o $@ tests/unit.c $(LDLIBS)

test-sanitize: chrysanth-sanitize tests/unit-sanitize tests/x11-helper
	ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 ./tests/unit-sanitize
	ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 CHRYSANTH_BIN="$(CURDIR)/chrysanth-sanitize" sh tests/smoke.sh
