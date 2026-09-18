CXX ?= clang++
ifeq ($(origin CXX),default)
CXX = clang++
endif
STD = -std=gnu++23
WARN = -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter -Wno-sign-compare
OPT = -O2
INC = -I..
BUILD = build

TESTS = test_flwb test_basic test_backend test_concurrent test_churn test_multiproc

.PHONY: all test clean

all: $(addprefix $(BUILD)/,$(TESTS))

$(BUILD)/%: %.cpp ../flwb.h ../flat_hash_map.h | $(BUILD)
	$(CXX) $(STD) $(WARN) $(OPT) $(INC) $(CXXFLAGS) $< -o $@ -pthread $(LDFLAGS)

$(BUILD):
	mkdir -p $(BUILD)

test: all
	$(BUILD)/test_flwb
	$(BUILD)/test_basic
	$(BUILD)/test_backend
	$(BUILD)/test_concurrent
	$(BUILD)/test_churn
	$(BUILD)/test_multiproc

clean:
	rm -rf $(BUILD)
