CXX ?= clang++
ifeq ($(origin CXX),default)
CXX = clang++
endif
STD = -std=gnu++23
WARN = -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter -Wno-sign-compare
OPT = -O2
INC = -I..
BUILD = build

TESTS = test_flwb test_basic test_backend test_hash test_atomic_copy test_writers test_concurrent test_churn test_multiproc

.PHONY: all test bench bench-hash clean

all: $(addprefix $(BUILD)/,$(TESTS))

$(BUILD)/%: %.cpp ../flwb.h ../flat_hash_map.h | $(BUILD)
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
	$(BUILD)/test_multiproc

bench: $(BUILD)/bench_writers
	$(BUILD)/bench_writers alloc
	$(BUILD)/bench_writers map

bench-hash: $(BUILD)/bench_hash
	$(BUILD)/bench_hash

clean:
	rm -rf $(BUILD)
