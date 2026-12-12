CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra
LDLIBS  := -pthread -lresolv

SRC := \
	src/main.c \
	src/domains.c \
	src/util.c \
	src/state.c \
	src/dns.c \
	src/hosts.c \
	src/http.c \
	src/proxy.c \
	src/control.c \
	src/display.c

BIN := steam_ipv6_cdn

all: $(BIN)

$(BIN): $(SRC) $(wildcard src/*.h)
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDFLAGS) $(LDLIBS)

clean:
	rm -f $(BIN)

.PHONY: all clean
