BUILD   ?= build
CC		?=
SAN_CC	?= clang

OBJ_DIR  = $(BUILD)/obj
SAN_DIR  = $(BUILD)/san
SRC      = $(wildcard *.c)
OBJ      = $(patsubst %.c,$(OBJ_DIR)/%.o,$(SRC))
SAN_OBJ  = $(patsubst %.c,$(SAN_DIR)/%.o,$(SRC))
DEP      = $(OBJ:.o=.d) $(SAN_OBJ:.o=.d)
BIN      = comp
SAN_BIN  = comp-san

CFLAGS  += -Wall -Wextra -Wno-unused-parameter -Wno-maybe-uninitialized -Wno-unknown-warning-option
CFLAGS  += -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Warray-bounds
CFLAGS  += -O1 -g3 -ggdb -std=c99
DEPFLAGS = -MMD -MP -MF $(@:.o=.d)
SANFLAGS = -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all
LDFLAGS +=

.PHONY: all clean valgrind

all: $(BIN) $(SAN_BIN)

-include $(DEP)

$(BIN): $(OBJ)
	$(CC) -o $@ $(LDFLAGS) $^

$(SAN_BIN): $(SAN_OBJ)
	$(SAN_CC) -o $@ $(LDFLAGS) $(SANFLAGS) $^

$(OBJ_DIR) $(SAN_DIR):
	mkdir -p $@

$(OBJ_DIR)/%.o: %.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c -o $@ $<

$(SAN_DIR)/%.o: %.c | $(SAN_DIR)
	$(SAN_CC) $(CFLAGS) $(SANFLAGS) $(DEPFLAGS) -c -o $@ $<

clean:
	rm -rf $(BIN) $(SAN_BIN) $(BUILD)

valgrind: $(BIN)
	valgrind --leak-check=full --track-origins=yes ./$(BIN)
