# Portable fallback build for environments without CMake.
# CMakeLists.txt is the primary build definition; this Makefile drives the
# same source files with clang++/g++ directly.

CXX ?= c++
BASE_CXXFLAGS := -std=c++20 -Wall -Wextra -Wpedantic -Iinclude
CXXFLAGS ?= -O2 -g
DEPFLAGS := -MMD -MP
LDFLAGS ?=
LDLIBS ?= -pthread

BUILD_DIR ?= build/make
# Default under build/make so `make clean` cannot remove a CMake build in build/.
OBJ_DIR := $(BUILD_DIR)/obj
LIB_SOURCES := $(wildcard src/*.cpp)
TEST_SOURCES := $(wildcard tests/*.cpp)
BASIC_EXAMPLE_SOURCES := examples/basic.cpp
INPUT_EXAMPLE_SOURCES := examples/per_run_inputs.cpp
FANOUT_EXAMPLE_SOURCES := examples/fan_out.cpp
FAILURE_EXAMPLE_SOURCES := examples/failure_handling.cpp
EXAMPLE_SOURCES := $(BASIC_EXAMPLE_SOURCES) $(INPUT_EXAMPLE_SOURCES) \
	$(FANOUT_EXAMPLE_SOURCES) $(FAILURE_EXAMPLE_SOURCES)
BENCH_SOURCES := bench/bench.cpp
EXAMPLE_BIN := $(BUILD_DIR)/graph_example
BENCH_BIN := $(BUILD_DIR)/graph_bench

LIB_OBJECTS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(LIB_SOURCES))
TEST_OBJECTS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(TEST_SOURCES))
EXAMPLE_OBJECTS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(EXAMPLE_SOURCES))
BENCH_OBJECTS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(BENCH_SOURCES))
DEPS := $(LIB_OBJECTS:.o=.d) $(TEST_OBJECTS:.o=.d) $(EXAMPLE_OBJECTS:.o=.d) \
	$(BENCH_OBJECTS:.o=.d)

EXAMPLE_BINS := $(EXAMPLE_BIN) \
	$(BUILD_DIR)/graph_example_inputs \
	$(BUILD_DIR)/graph_example_fanout \
	$(BUILD_DIR)/graph_example_failures

.PHONY: all test bench example examples example-inputs example-fanout \
	example-failures asan tsan clean

all: $(BUILD_DIR)/graph_tests $(EXAMPLE_BINS)

$(OBJ_DIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(BASE_CXXFLAGS) $(CXXFLAGS) $(DEPFLAGS) -c $< -o $@

$(BUILD_DIR)/graph_tests: $(TEST_OBJECTS) $(LIB_OBJECTS) | $(BUILD_DIR)
	$(CXX) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(EXAMPLE_BIN): $(OBJ_DIR)/examples/basic.o $(LIB_OBJECTS) | $(BUILD_DIR)
	$(CXX) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD_DIR)/graph_example_inputs: $(OBJ_DIR)/examples/per_run_inputs.o $(LIB_OBJECTS) | $(BUILD_DIR)
	$(CXX) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD_DIR)/graph_example_fanout: $(OBJ_DIR)/examples/fan_out.o $(LIB_OBJECTS) | $(BUILD_DIR)
	$(CXX) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD_DIR)/graph_example_failures: $(OBJ_DIR)/examples/failure_handling.o $(LIB_OBJECTS) | $(BUILD_DIR)
	$(CXX) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BENCH_BIN): $(BENCH_OBJECTS) $(LIB_OBJECTS) | $(BUILD_DIR)
	$(CXX) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

test: $(BUILD_DIR)/graph_tests
	./$(BUILD_DIR)/graph_tests

bench: $(BENCH_BIN)
	./$(BENCH_BIN)

example: $(EXAMPLE_BIN)
	./$(EXAMPLE_BIN)

examples: $(EXAMPLE_BINS)
	./$(EXAMPLE_BIN)
	./$(BUILD_DIR)/graph_example_inputs
	./$(BUILD_DIR)/graph_example_fanout
	./$(BUILD_DIR)/graph_example_failures

example-inputs: $(BUILD_DIR)/graph_example_inputs
	./$(BUILD_DIR)/graph_example_inputs

example-fanout: $(BUILD_DIR)/graph_example_fanout
	./$(BUILD_DIR)/graph_example_fanout

example-failures: $(BUILD_DIR)/graph_example_failures
	./$(BUILD_DIR)/graph_example_failures

asan:
	$(MAKE) test BUILD_DIR=build/asan \
		CXXFLAGS="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" \
		LDFLAGS="-fsanitize=address,undefined"

tsan:
	$(MAKE) test BUILD_DIR=build/tsan \
		CXXFLAGS="-O1 -g -fsanitize=thread -fno-omit-frame-pointer" \
		LDFLAGS="-fsanitize=thread"

clean:
	@if [ -z "$(BUILD_DIR)" ] || [ "$(BUILD_DIR)" = "/" ] || \
	    [ "$(BUILD_DIR)" = "." ] || [ "$(BUILD_DIR)" = ".." ]; then \
	    echo "refusing to clean BUILD_DIR=$(BUILD_DIR)" >&2; exit 1; \
	fi
	rm -rf "$(BUILD_DIR)"

-include $(DEPS)
