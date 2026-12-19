# Group integration: shared Qt app + Peak-Demand Response (extra feature)
#   make            bin/response_control, bin/grid_headless (+ module workers)
#   make gui        grid_app (all tabs in one window)
#   make test       group tests
#   make experiment results/peak_response.csv + .png (takes ~5 minutes)
CC      ?= gcc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=c11
ALL_CFLAGS = $(CFLAGS) -D_GNU_SOURCE -Iinclude -I../generators/include \
             -I../distribution/include -pthread
LDLIBS  ?= -pthread -lm
BIN     := bin

MODULE_SRC := ../generators/src/generators.c ../generators/src/scheduling.c \
              ../distribution/src/distribution.c ../distribution/src/dist_sched.c

all: $(BIN)/response_control $(BIN)/grid_headless $(BIN)/generator_worker $(BIN)/feeder_worker

$(BIN):
	mkdir -p $(BIN)

$(BIN)/response_control: src/response_control.c | $(BIN)
	$(CC) $(ALL_CFLAGS) $< -o $@

$(BIN)/grid_headless: src/grid_headless.c src/coordinator.c include/coordinator.h $(MODULE_SRC) | $(BIN)
	$(CC) $(ALL_CFLAGS) src/grid_headless.c src/coordinator.c $(MODULE_SRC) -o $@ $(LDLIBS)

# the modules exec their workers from the executable's own folder
$(BIN)/generator_worker: ../generators/src/generator_worker.c | $(BIN)
	$(CC) $(ALL_CFLAGS) $< -o $@
$(BIN)/feeder_worker: ../distribution/src/feeder_worker.c | $(BIN)
	$(CC) $(ALL_CFLAGS) $< -o $@ -lm

gui: all
	cd gui && (command -v qmake6 >/dev/null && qmake6 || qmake) && $(MAKE)

test: all
	bash tests/run_group_tests.sh

experiment: all
	bash tools/run_experiment.sh

clean:
	rm -rf $(BIN)
	if [ -f gui/Makefile ]; then $(MAKE) -C gui distclean; fi

.PHONY: all gui test experiment clean
