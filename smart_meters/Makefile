CXX      := g++
CXXFLAGS := -std=c++17 -Wall -Wextra -Werror -pthread -Iinclude

BUILD_DIR := build
SRC_DIR   := src

TARGETS := \
	$(BUILD_DIR)/meter_controller \
	$(BUILD_DIR)/meter_worker \
	$(BUILD_DIR)/billing_worker

.PHONY: all run clean

all: $(TARGETS)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/meter_controller: $(SRC_DIR)/meter_controller.cpp include/meter_common.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -o $@ $<

$(BUILD_DIR)/meter_worker: $(SRC_DIR)/meter_worker.cpp include/meter_common.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -o $@ $<

$(BUILD_DIR)/billing_worker: $(SRC_DIR)/billing_worker.cpp include/meter_common.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -o $@ $<

run: all
	./$(BUILD_DIR)/meter_controller

clean:
	rm -f $(TARGETS)
