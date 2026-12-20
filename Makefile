BUILD   ?= build
CC		?=
SAN_CC	?= clang
COV_CC	?= gcc

OBJ_DIR  = $(BUILD)/obj
SAN_DIR  = $(BUILD)/san
COV_DIR  = $(BUILD)/cov
SRC      = $(wildcard *.c)
OBJ      = $(patsubst %.c,$(OBJ_DIR)/%.o,$(SRC))
SAN_OBJ  = $(patsubst %.c,$(SAN_DIR)/%.o,$(SRC))
COV_OBJ  = $(patsubst %.c,$(COV_DIR)/%.o,$(SRC))
DEP      = $(OBJ:.o=.d) $(SAN_OBJ:.o=.d) $(COV_OBJ:.o=.d)
BIN      = comp
SAN_BIN  = comp-san
COV_BIN  = comp-cov

CFLAGS  += -Wall -Wextra -Wno-unused-parameter -Wno-maybe-uninitialized -Wno-unknown-warning-option
CFLAGS  += -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Warray-bounds
CFLAGS  += -O1 -g3 -ggdb -std=c99
DEPFLAGS = -MMD -MP -MF $(@:.o=.d)
SANFLAGS = -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all
COVFLAGS = --coverage -O0
LDFLAGS +=

.PHONY: all clean valgrind

all: $(BIN) $(SAN_BIN) $(COV_BIN)

-include $(DEP)

$(BIN): $(OBJ)
	$(CC) -o $@ $(LDFLAGS) $^

$(SAN_BIN): $(SAN_OBJ)
	$(SAN_CC) -o $@ $(LDFLAGS) $(SANFLAGS) $^

$(COV_BIN): $(COV_OBJ)
	$(COV_CC) -o $@ $(LDFLAGS) $(COVFLAGS) $^

$(OBJ_DIR) $(SAN_DIR) $(COV_DIR):
	mkdir -p $@

$(OBJ_DIR)/%.o: %.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c -o $@ $<

$(SAN_DIR)/%.o: %.c | $(SAN_DIR)
	$(SAN_CC) $(CFLAGS) $(SANFLAGS) $(DEPFLAGS) -c -o $@ $<

$(COV_DIR)/%.o: %.c | $(COV_DIR)
	$(COV_CC) $(CFLAGS) $(COVFLAGS) $(DEPFLAGS) -c -o $@ $<

clean:
	rm -rf $(BIN) $(SAN_BIN) $(COV_BIN) $(BUILD)

valgrind: $(BIN)
	valgrind --leak-check=full --track-origins=yes ./$(BIN)
