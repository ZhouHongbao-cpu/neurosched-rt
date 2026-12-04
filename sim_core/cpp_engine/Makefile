CXX      := g++
CXXFLAGS := -O3 -std=c++20 -Wall -Wextra -Werror -pthread -Iinclude -I../../kernel_scx/include

BUILD_DIR := build
TARGET    := $(BUILD_DIR)/neurosched_sim.exe
TEST_BIN  := $(BUILD_DIR)/test_sim_core.exe

CORE_SRCS := src/workloads.cpp src/scheduler_engine.cpp
MAIN_SRC  := src/main.cpp
TEST_SRC  := tests/test_sim_core.cpp

.PHONY: all test clean

all: $(TARGET)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(TARGET): $(CORE_SRCS) $(MAIN_SRC) include/sim_types.hpp include/workloads.hpp include/scheduler_engine.hpp ../../kernel_scx/include/neuro_abi.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(CORE_SRCS) $(MAIN_SRC) -o $(TARGET)

$(TEST_BIN): $(CORE_SRCS) $(TEST_SRC) include/sim_types.hpp include/workloads.hpp include/scheduler_engine.hpp ../../kernel_scx/include/neuro_abi.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(CORE_SRCS) $(TEST_SRC) -o $(TEST_BIN)

test: $(TEST_BIN)
	./$(TEST_BIN)

clean:
	rm -rf $(BUILD_DIR)
