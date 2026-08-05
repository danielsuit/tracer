CC      ?= cc
CPPFLAGS ?= -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE
CFLAGS  ?= -std=c11 -O2 -Wall -Wextra -Wno-unused-parameter
LDFLAGS ?=
LDLIBS  ?= -lm

SRC := $(wildcard src/*.c) $(wildcard src/agents/*.c)
OBJ := $(SRC:.c=.o)
DEP := $(OBJ:.o=.d)
BIN := tracer

.PHONY: all clean test run

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

-include $(DEP)

test: $(BIN)
	./tests/run_tests.sh

run: $(BIN)
	./$(BIN)

clean:
	rm -f $(OBJ) $(DEP) $(BIN)
