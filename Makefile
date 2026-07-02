CC ?= cc
PKG_CONFIG ?= pkg-config

CFLAGS ?= -O2
CFLAGS += -std=c11 -Wall -Wextra -Wpedantic

PKGS := x11 xrandr xrender xfixes cairo pangocairo
LIBS := $(shell $(PKG_CONFIG) --libs $(PKGS))
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags $(PKGS))

BINDIR ?= $(HOME)/.local/bin
SYSTEMD_USER_DIR ?= $(HOME)/.config/systemd/user

.PHONY: all clean install install-user-service uninstall

all: build/please-activate-linux build/please-activate-linuxd build/acl

build/please-activate-linux: src/please-activate-linux.c
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $< $(LIBS)

build/please-activate-linuxd: build/please-activate-linux
	ln -sf please-activate-linux build/please-activate-linuxd

build/acl: build/please-activate-linux
	ln -sf please-activate-linux build/acl

clean:
	rm -rf build

install: all
	install -Dm755 build/please-activate-linux "$(BINDIR)/please-activate-linuxd"
	ln -sf please-activate-linuxd "$(BINDIR)/acl"

install-user-service: install
	install -Dm644 packaging/please-activate-linux.service "$(SYSTEMD_USER_DIR)/please-activate-linux.service"
	systemctl --user daemon-reload
	systemctl --user enable --now please-activate-linux.service

uninstall:
	systemctl --user disable --now please-activate-linux.service || true
	rm -f "$(SYSTEMD_USER_DIR)/please-activate-linux.service"
	rm -f "$(BINDIR)/please-activate-linuxd" "$(BINDIR)/acl"
	systemctl --user daemon-reload || true
