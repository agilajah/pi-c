SRC_DIR := $(shell pwd)
FTLC := $(shell if command -v ftlc >/dev/null 2>&1; then command -v ftlc; elif [ -x "$(HOME)/.ftlc/bin/ftlc" ]; then echo "$(HOME)/.ftlc/bin/ftlc"; else echo cc; fi)
ifeq ($(origin CC),default)
CC := $(FTLC)
endif

CORE_SRCS := src/str.c src/json.c src/http.c src/settings.c src/sigv4.c src/acp.c src/oauth.c src/screen.c src/theme.c src/keybindings.c src/templates.c src/packages.c src/provider.c src/tools.c src/ext.c \
             src/session.c src/context.c src/codemode.c src/mcp.c src/goal.c src/subagent.c src/agent.c src/rebuild.c src/tui.c src/modes.c src/main.c
TEST_SRCS := src/str.c src/json.c src/http.c src/settings.c src/sigv4.c src/acp.c src/oauth.c src/screen.c src/theme.c src/keybindings.c src/templates.c src/packages.c src/provider.c src/tools.c src/ext.c \
             src/session.c src/context.c src/codemode.c src/mcp.c src/goal.c src/subagent.c src/agent.c src/rebuild.c tests/test_main.c
EXT_SRCS := $(wildcard ext/*.c)
QJS_SRC := vendor/quickjs/quickjs-amalgam.c
QJS_OBJ := vendor/quickjs/quickjs-amalgam.o

USE_LIBCURL ?= 0

CFLAGS := -Iinclude -Isrc -Ivendor/quickjs -DPI_SRC_DIR=\"$(SRC_DIR)\"
LDFLAGS :=
ifneq ($(findstring ftlc,$(CC)),ftlc)
CFLAGS += -std=c11 -O2 -Wall -Wextra -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE
LDFLAGS += -lm -lpthread
ifeq ($(USE_LIBCURL),1)
CFLAGS += -DPI_USE_LIBCURL $(shell curl-config --cflags)
LDFLAGS += $(shell curl-config --libs)
endif
endif

PREFIX ?= $(HOME)/.local

.PHONY: all clean test test-san bench check-clang sync-models sync-upstream parity install http-pool

all: pi

sync-models:
	python3 scripts/sync_models.py --output src/models_catalog.inc

sync-upstream:
	python3 scripts/sync_upstream.py

parity:
	python3 scripts/check_parity.py

src/ext_registry.inc: $(EXT_SRCS) scripts/gen_ext_registry.sh
	@chmod +x scripts/gen_ext_registry.sh
	@./scripts/gen_ext_registry.sh src/ext_registry.inc $(EXT_SRCS)

$(QJS_OBJ): $(QJS_SRC) vendor/quickjs/quickjs.h
ifneq ($(findstring ftlc,$(CC)),ftlc)
	$(CC) -std=c11 -O2 -w -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -Ivendor/quickjs -c -o $(QJS_OBJ) $(QJS_SRC)
else
	$(CC) -Ivendor/quickjs -c -o $(QJS_OBJ) $(QJS_SRC)
endif

pi: src/ext_registry.inc src/models_catalog.inc src/upstream_catalog.inc $(CORE_SRCS) $(EXT_SRCS) $(QJS_OBJ) include/pi_ext.h include/pi_version.h
	$(CC) $(CFLAGS) -o pi $(CORE_SRCS) $(EXT_SRCS) $(QJS_OBJ) $(LDFLAGS)

test: pi
	$(CC) $(CFLAGS) -o tests/test_main $(TEST_SRCS) $(EXT_SRCS) $(QJS_OBJ) $(LDFLAGS)
	./tests/test_main
	chmod +x tests/test_e2e.sh
	./tests/test_e2e.sh

check-clang: src/ext_registry.inc
	cc -std=c11 -O2 -w -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -Ivendor/quickjs -c -o /tmp/pi_qjs_check.o $(QJS_SRC)
	cc -std=c11 -O2 -Wall -Wextra -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -Iinclude -Isrc -isystem vendor/quickjs -DPI_SRC_DIR=\"$(SRC_DIR)\" -o /tmp/pi_clang_check $(CORE_SRCS) $(EXT_SRCS) /tmp/pi_qjs_check.o -lm -lpthread
	rm -f /tmp/pi_clang_check /tmp/pi_qjs_check.o

test-san: src/ext_registry.inc src/models_catalog.inc src/upstream_catalog.inc
	cc -std=c11 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -w -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -Ivendor/quickjs -c -o /tmp/pi_qjs_san.o $(QJS_SRC)
	cc -std=c11 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -Wall -Wextra -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -Iinclude -Isrc -isystem vendor/quickjs -DPI_SRC_DIR=\"$(SRC_DIR)\" -o pi-san $(CORE_SRCS) $(EXT_SRCS) /tmp/pi_qjs_san.o -lm -lpthread
	cc -std=c11 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -Wall -Wextra -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -Iinclude -Isrc -isystem vendor/quickjs -DPI_SRC_DIR=\"$(SRC_DIR)\" -o tests/test_main_san $(TEST_SRCS) $(EXT_SRCS) /tmp/pi_qjs_san.o -lm -lpthread
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ./tests/test_main_san
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1:abort_on_error=1:quarantine_size_mb=8 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 python3 tests/test_rpc_soak.py ./pi-san 300
	rm -f /tmp/pi_qjs_san.o pi-san tests/test_main_san

bench: pi
	chmod +x bench/bench.sh
	./bench/bench.sh

http-pool:
	@if command -v curl-config >/dev/null 2>&1; then \
		cc -std=c11 -O2 -Wall -Wextra -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE \
			-Iinclude -Isrc $$(curl-config --cflags) \
			-o pi-http-pool src/http_pool.c src/str.c src/json.c $$(curl-config --libs) && \
		echo "Built pi-http-pool"; \
	else \
		echo "curl-config not found: skipping pi-http-pool (install libcurl development files to build it)"; \
		exit 0; \
	fi

install: pi
	mkdir -p "$(PREFIX)/bin"
	rm -f "$(PREFIX)/bin/pi-c"
	cp pi "$(PREFIX)/bin/pi-c"
	chmod +x "$(PREFIX)/bin/pi-c"
	@echo "Installed pi-c to $(PREFIX)/bin/pi-c"
	@if command -v curl-config >/dev/null 2>&1; then \
		cc -std=c11 -O2 -Wall -Wextra -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE \
			-Iinclude -Isrc $$(curl-config --cflags) \
			-o pi-http-pool src/http_pool.c src/str.c src/json.c $$(curl-config --libs) && \
		cp pi-http-pool "$(PREFIX)/bin/pi-http-pool" && \
		chmod +x "$(PREFIX)/bin/pi-http-pool" && \
		echo "Installed pi-http-pool to $(PREFIX)/bin/pi-http-pool"; \
	else \
		echo "curl-config not found: skipping pi-http-pool install"; \
	fi

clean:
	rm -f pi pi.new pi-http-pool tests/test_main src/ext_registry.inc $(QJS_OBJ)
