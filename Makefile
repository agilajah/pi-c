SRC_DIR := $(shell pwd)
FTLC := $(shell if command -v ftlc >/dev/null 2>&1; then command -v ftlc; elif [ -x "$(HOME)/.ftlc/bin/ftlc" ]; then echo "$(HOME)/.ftlc/bin/ftlc"; else echo cc; fi)
ifeq ($(origin CC),default)
CC := $(FTLC)
endif

CORE_SRCS := src/str.c src/json.c src/http.c src/settings.c src/oauth.c src/screen.c src/provider.c src/tools.c src/ext.c \
             src/session.c src/context.c src/agent.c src/rebuild.c src/tui.c src/modes.c src/main.c
TEST_SRCS := src/str.c src/json.c src/http.c src/settings.c src/oauth.c src/screen.c src/provider.c src/tools.c src/ext.c \
             src/session.c src/context.c src/agent.c src/rebuild.c tests/test_main.c
EXT_SRCS := $(wildcard ext/*.c)

CFLAGS := -Iinclude -Isrc -DPI_SRC_DIR=\"$(SRC_DIR)\"
ifneq ($(findstring ftlc,$(CC)),ftlc)
CFLAGS += -std=c11 -O2 -Wall -Wextra -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE
endif

PREFIX ?= $(HOME)/.local

.PHONY: all clean test bench check-clang sync-models install

all: pi

sync-models:
	python3 scripts/sync_models.py --output src/models_catalog.inc

src/ext_registry.inc: $(EXT_SRCS) scripts/gen_ext_registry.sh
	@chmod +x scripts/gen_ext_registry.sh
	@./scripts/gen_ext_registry.sh src/ext_registry.inc $(EXT_SRCS)

pi: src/ext_registry.inc src/models_catalog.inc $(CORE_SRCS) $(EXT_SRCS) include/pi_ext.h
	$(CC) $(CFLAGS) -o pi $(CORE_SRCS) $(EXT_SRCS)

test: pi
	$(CC) $(CFLAGS) -o tests/test_main $(TEST_SRCS) $(EXT_SRCS)
	./tests/test_main
	chmod +x tests/test_e2e.sh
	./tests/test_e2e.sh

check-clang: src/ext_registry.inc
	cc -std=c11 -O2 -Wall -Wextra -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -Iinclude -Isrc -DPI_SRC_DIR=\"$(SRC_DIR)\" -o /tmp/pi_clang_check $(CORE_SRCS) $(EXT_SRCS)
	rm -f /tmp/pi_clang_check

bench: pi
	chmod +x bench/bench.sh
	./bench/bench.sh

install: pi
	mkdir -p "$(PREFIX)/bin"
	cp pi "$(PREFIX)/bin/pi-c"
	chmod +x "$(PREFIX)/bin/pi-c"
	@echo "Installed pi-c to $(PREFIX)/bin/pi-c"

clean:
	rm -f pi pi.new tests/test_main src/ext_registry.inc
