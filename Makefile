# Distributed Compute Cluster — build for Linux and macOS.
#   make            build scheduler, worker, client and the test programs
#   make tests      only the test programs (tests/bin/)
#   make clean
#   make SAN=1      build with AddressSanitizer + UBSan (great for debugging)

CC       ?= cc
CFLAGS   ?= -std=gnu11 -Wall -Wextra -g -O0
CPPFLAGS += -Icommon
LDLIBS   += -lpthread

ifeq ($(SAN),1)
CFLAGS   += -fsanitize=address,undefined -fno-omit-frame-pointer
LDFLAGS  += -fsanitize=address,undefined
endif

BUILD := build

COMMON_SRC := $(wildcard common/*.c)
SCHED_SRC  := $(wildcard src/scheduler/*.c)
WORKER_SRC := $(wildcard src/worker/*.c)
CLIENT_SRC := $(wildcard src/client/*.c)

COMMON_OBJ := $(COMMON_SRC:%.c=$(BUILD)/%.o)
SCHED_OBJ  := $(SCHED_SRC:%.c=$(BUILD)/%.o)
WORKER_OBJ := $(WORKER_SRC:%.c=$(BUILD)/%.o)
CLIENT_OBJ := $(CLIENT_SRC:%.c=$(BUILD)/%.o)

TEST_SRC  := $(filter-out tests/programs/pad.c,$(wildcard tests/programs/*.c))
TEST_BIN  := $(TEST_SRC:tests/programs/%.c=tests/bin/%) tests/bin/pad_a tests/bin/pad_b tests/bin/pad_c

.PHONY: all tests clean

all: scheduler worker client tests

scheduler: $(COMMON_OBJ) $(SCHED_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

worker: $(COMMON_OBJ) $(WORKER_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

client: $(COMMON_OBJ) $(CLIENT_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

tests: $(TEST_BIN)

tests/bin/%: tests/programs/%.c
	@mkdir -p tests/bin
	$(CC) -std=gnu11 -O0 -o $@ $<

# Three ~0.7 MB programs with different hashes, for the cache-eviction test (Section 13).
tests/bin/pad_%: tests/programs/pad.c
	@mkdir -p tests/bin
	$(CC) -std=gnu11 -O0 -DVARIANT="'$*'" -o $@ $<

clean:
	rm -rf $(BUILD) scheduler worker client tests/bin

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
