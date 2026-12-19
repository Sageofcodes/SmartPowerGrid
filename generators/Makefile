# Generators module (Hamza, 242812) - build the C part
#   make            build libgenerators.a, generator_worker, gen_cli, gen_experiment
#   make graph      run the experiment and draw results/fcfs_vs_priority.png
#   make test       run the automated module tests (tests/run_tests.sh)
#   make gui        build the Qt tab demo (needs qmake6 or qmake)
CC      ?= gcc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=c11
ALL_CFLAGS = $(CFLAGS) -D_GNU_SOURCE -Iinclude -pthread
LDLIBS  ?= -pthread -lm

BIN     := bin
LIB     := $(BIN)/libgenerators.a
OBJS    := $(BIN)/generators.o $(BIN)/scheduling.o

all: $(LIB) $(BIN)/generator_worker $(BIN)/gen_cli $(BIN)/gen_experiment

$(BIN):
	mkdir -p $(BIN)

$(BIN)/%.o: src/%.c include/generators.h include/scheduling.h | $(BIN)
	$(CC) $(ALL_CFLAGS) -c $< -o $@

$(LIB): $(OBJS)
	ar rcs $@ $^

$(BIN)/generator_worker: src/generator_worker.c | $(BIN)
	$(CC) $(ALL_CFLAGS) $< -o $@

$(BIN)/gen_cli: $(BIN)/gen_cli.o $(LIB)
	$(CC) $(ALL_CFLAGS) $^ -o $@ $(LDLIBS)

$(BIN)/gen_experiment: $(BIN)/gen_experiment.o $(BIN)/scheduling.o
	$(CC) $(ALL_CFLAGS) $^ -o $@ $(LDLIBS)

graph: $(BIN)/gen_experiment
	mkdir -p results
	$(BIN)/gen_experiment -o results/fcfs_vs_priority.csv
	python3 tools/plot_experiment.py results/fcfs_vs_priority.csv results/fcfs_vs_priority.png

test: all
	bash tests/run_tests.sh

gui: all
	cd gui && (command -v qmake6 >/dev/null && qmake6 || qmake) && $(MAKE)

clean:
	rm -rf $(BIN)
	if [ -f gui/Makefile ]; then $(MAKE) -C gui distclean; fi

.PHONY: all graph test gui clean
