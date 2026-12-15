CXX      ?= g++
AR       ?= ar
CXXFLAGS ?= -std=c++20 -O3 -Wall -Wextra -Wpedantic -pthread
INCLUDES := -Iinclude -Isrc
BUILD    := build

ifeq ($(OS),Windows_NT)
  EXE := .exe
  CLI_LDFLAGS := -municode
else
  EXE :=
endif

LIB_SRCS := \
  src/util/arena.cc \
  src/util/bloom.cc \
  src/util/coding.cc \
  src/util/compression.cc \
  src/util/crc32c.cc \
  src/util/lru_cache.cc \
  src/table/block.cc \
  src/table/block_builder.cc \
  src/table/format.cc \
  src/table/merger.cc \
  src/table/table.cc \
  src/table/table_builder.cc \
  src/db/compaction.cc \
  src/db/db_impl.cc \
  src/db/memtable.cc \
  src/db/version_set.cc \
  src/db/wal.cc

LIB_OBJS := $(patsubst %.cc,$(BUILD)/%.o,$(LIB_SRCS))
LIB_A    := $(BUILD)/libkestreldb.a

CLI_BIN   := $(BUILD)/kestreldb-cli$(EXE)
BENCH_BIN := $(BUILD)/kestreldb-bench$(EXE)
TEST_BINS := \
  $(BUILD)/test_util$(EXE) \
  $(BUILD)/test_table$(EXE) \
  $(BUILD)/test_wal_memtable$(EXE) \
  $(BUILD)/test_db$(EXE) \
  $(BUILD)/test_recovery$(EXE)

.PHONY: all test bench clean

all: $(LIB_A) $(CLI_BIN) $(BENCH_BIN) $(TEST_BINS)

$(BUILD)/%.o: %.cc
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

$(LIB_A): $(LIB_OBJS)
	$(AR) rcs $@ $^

$(CLI_BIN): cli/main.cc $(LIB_A)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $(CLI_LDFLAGS) cli/main.cc $(LIB_A) -o $@

$(BENCH_BIN): benchmarks/bench_main.cc $(LIB_A)
	$(CXX) $(CXXFLAGS) $(INCLUDES) benchmarks/bench_main.cc $(LIB_A) -o $@

$(BUILD)/test_%$(EXE): tests/test_%.cc $(LIB_A)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< $(LIB_A) -o $@

test: $(TEST_BINS)
	$(BUILD)/test_util$(EXE)
	$(BUILD)/test_table$(EXE)
	$(BUILD)/test_wal_memtable$(EXE)
	$(BUILD)/test_db$(EXE)
	$(BUILD)/test_recovery$(EXE)
	$(BUILD)/test_recovery$(EXE) --write-and-exit
	$(BUILD)/test_recovery$(EXE) --check-after-exit

bench: $(BENCH_BIN)
	$(BENCH_BIN) 100000

clean:
	rm -rf $(BUILD)
