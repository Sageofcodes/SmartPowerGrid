# Distribution Controller module (Umair Aslam, 242791) - build the C part
#   make            build libdistribution.a, feeder_worker, dist_cli, dist_experiment
#   make graph      run the experiment and draw results/rr_vs_sjf.png
#   make test       run the automated module tests (tests/run_tests.sh)
#   make gui        build the Qt tab demo (needs qmake6 or qmake)
CC      ?= gcc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=c11
ALL_CFLAGS = $(CFLAGS) -D_GNU_SOURCE -Iinclude -pthread
LDLIBS  ?= -pthread -lm

BIN     := bin
LIB     := $(BIN)/libdistribution.a
OBJS    := $(BIN)/distribution.o $(BIN)/dist_sched.o

all: $(LIB) $(BIN)/feeder_worker $(BIN)/dist_cli $(BIN)/dist_experiment

$(BIN):
	mkdir -p $(BIN)

$(BIN)/%.o: src/%.c include/distribution.h include/dist_sched.h | $(BIN)
	$(CC) $(ALL_CFLAGS) -c $< -o $@

$(LIB): $(OBJS)
	ar rcs $@ $^

$(BIN)/feeder_worker: src/feeder_worker.c | $(BIN)
	$(CC) $(ALL_CFLAGS) $< -o $@ -lm

$(BIN)/dist_cli: $(BIN)/dist_cli.o $(LIB)
	$(CC) $(ALL_CFLAGS) $^ -o $@ $(LDLIBS)

$(BIN)/dist_experiment: $(BIN)/dist_experiment.o $(BIN)/dist_sched.o
	$(CC) $(ALL_CFLAGS) $^ -o $@ $(LDLIBS)

graph: $(BIN)/dist_experiment
	mkdir -p results
	$(BIN)/dist_experiment -o results/rr_vs_sjf.csv
	python3 tools/plot_experiment.py results/rr_vs_sjf.csv results/rr_vs_sjf.png

test: all
	bash tests/run_tests.sh

gui: all
	cd gui && (command -v qmake6 >/dev/null && qmake6 || qmake) && $(MAKE)

clean:
	rm -rf $(BIN)
	if [ -f gui/Makefile ]; then $(MAKE) -C gui distclean; fi

.PHONY: all graph test gui clean
