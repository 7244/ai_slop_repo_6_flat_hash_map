CXX ?= clang++
ifeq ($(origin CXX),default)
CXX = clang++
endif
STD = -std=gnu++23
WARN = -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter -Wno-sign-compare
OPT = -O2
INC = -I..
BUILD = build
BPF_CC ?= clang
BPF_CFLAGS ?= -O2 -g -std=gnu11 -target bpf -mcpu=v3
PKG_CONFIG ?= pkg-config
BENCH_LOOKUP_ARGS ?=
BENCH_LRU_ARGS ?=

TESTS = test_flwb test_basic test_backend test_hash test_atomic_copy test_writers test_concurrent test_churn test_lru test_lossy

.PHONY: all test bench bench-hash bench-lru bench-lookup bench-lookup-flat clean

all: $(addprefix $(BUILD)/,$(TESTS))

$(BUILD)/%: %.cpp ../flwb.h ../flat_hash_map.h ../flat_hash_map_common.h ../flat_hash_map_lossy.h | $(BUILD)
	$(CXX) $(STD) $(WARN) $(OPT) $(INC) $(CXXFLAGS) $< -o $@ -pthread $(LDFLAGS)

$(BUILD):
	mkdir -p $(BUILD)

test: all
	$(BUILD)/test_flwb
	$(BUILD)/test_basic
	$(BUILD)/test_backend
	$(BUILD)/test_hash
	$(BUILD)/test_atomic_copy
	$(BUILD)/test_writers
	$(BUILD)/test_concurrent
	$(BUILD)/test_churn
	$(BUILD)/test_lru
	$(BUILD)/test_lossy

bench: $(BUILD)/bench_writers
	$(BUILD)/bench_writers alloc
	$(BUILD)/bench_writers map

bench-hash: $(BUILD)/bench_hash
	$(BUILD)/bench_hash

bench-lru: $(BUILD)/bench_lru
	$(BUILD)/bench_lru $(BENCH_LRU_ARGS)

$(BUILD)/bench_lookup: bench_lookup.cpp bench_lookup_native.h bench_lookup_shared.h ../flwb.h ../flat_hash_map.h ../flat_hash_map_common.h | $(BUILD)
	$(CXX) $(STD) $(WARN) $(OPT) $(INC) $(CXXFLAGS) $$($(PKG_CONFIG) --cflags libbpf) $< -o $@ -pthread $(LDFLAGS) $$($(PKG_CONFIG) --libs libbpf)

$(BUILD)/bench_lookup_flat: bench_lookup_flat.cpp bench_lookup_native.h bench_lookup_shared.h ../flwb.h ../flat_hash_map.h ../flat_hash_map_common.h | $(BUILD)
	$(CXX) $(STD) $(WARN) $(OPT) $(INC) $(CXXFLAGS) $< -o $@ -pthread $(LDFLAGS)

$(BUILD)/bench_lookup.bpf.o: bench_lookup.bpf.c bench_lookup_shared.h | $(BUILD)
	$(BPF_CC) $(BPF_CFLAGS) $(WARN) $$($(PKG_CONFIG) --cflags libbpf) -c $< -o $@

bench-lookup: $(BUILD)/bench_lookup $(BUILD)/bench_lookup.bpf.o
	$(BUILD)/bench_lookup --bpf-object $(BUILD)/bench_lookup.bpf.o $(BENCH_LOOKUP_ARGS)

bench-lookup-flat: $(BUILD)/bench_lookup_flat
	$(BUILD)/bench_lookup_flat $(BENCH_LOOKUP_ARGS)

clean:
	rm -rf $(BUILD)
