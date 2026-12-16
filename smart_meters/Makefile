CXX      := g++
CXXFLAGS := -std=c++17 -Wall -Wextra -Werror -pthread -Iinclude

BUILD_DIR   := build
SRC_DIR     := src
RESULTS_DIR := results

TARGETS := \
	$(BUILD_DIR)/meter_controller \
	$(BUILD_DIR)/meter_worker \
	$(BUILD_DIR)/billing_worker \
	$(BUILD_DIR)/scheduler_benchmark

.PHONY: all run schedule clean

all: $(TARGETS)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/meter_controller: $(SRC_DIR)/meter_controller.cpp include/meter_common.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -o $@ $<

$(BUILD_DIR)/meter_worker: $(SRC_DIR)/meter_worker.cpp include/meter_common.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -o $@ $<

$(BUILD_DIR)/billing_worker: $(SRC_DIR)/billing_worker.cpp include/meter_common.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -o $@ $<

$(BUILD_DIR)/scheduler_benchmark: $(SRC_DIR)/scheduler_benchmark.cpp $(SRC_DIR)/meter_scheduler.cpp include/meter_scheduler.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -o $@ $(SRC_DIR)/scheduler_benchmark.cpp $(SRC_DIR)/meter_scheduler.cpp

run: all
	./$(BUILD_DIR)/meter_controller

schedule: $(BUILD_DIR)/scheduler_benchmark
	./$(BUILD_DIR)/scheduler_benchmark
	python3 scripts/plot_scheduling.py $(RESULTS_DIR)/scheduling_comparison.csv $(RESULTS_DIR)/scheduling_comparison.png

clean:
	rm -f $(TARGETS)
	rm -f $(RESULTS_DIR)/scheduling_comparison.csv $(RESULTS_DIR)/scheduling_comparison.png
