BUILD ?= build
SRC    = $(wildcard *.c)
OBJ    = $(patsubst %.c,$(BUILD)/%.o,$(SRC))
DEP    = $(OBJ:.o=.d)
BIN    = comp

CFLAGS  += -Wall -Wextra -Wno-unused-parameter -Wno-maybe-uninitialized
CFLAGS  += -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Warray-bounds
CFLAGS	+= -O1 -g3 -ggdb -std=c99
DEPFLAGS = -MMD -MP -MF $(@:.o=.d)
LDFLAGS +=

.PHONY: all clean valgrind

all: $(BIN)

-include $(DEP)

$(BIN): $(OBJ)
	$(CC) -o $@ $(LDFLAGS) $^

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: %.c | $(BUILD)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c -o $@ $<

clean:
	rm -rf $(BIN) $(BUILD)

valgrind: $(BIN)
	valgrind --leak-check=full --track-origins=yes ./$(BIN)
