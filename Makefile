# Smart Power Grid Controller (B19) - top-level build
#   Hamza 242812 (generators/), Umair 242791 (distribution/),
#   Fahad 242836 (smart_meters/), group (integration/), xv6/ patches
#
#   make            build every module + the integration programs
#   make gui        build the shared Qt application integration/gui/grid_app
#   make test       run every module's tests and the group tests
#   make graphs     regenerate the three M6 graphs
#   make experiment run the extra-feature experiment (~6 minutes)
#   make clean
MODULES := generators distribution smart_meters

all:
	$(MAKE) -C generators
	$(MAKE) -C distribution
	$(MAKE) -C smart_meters
	$(MAKE) -C integration

gui: all
	$(MAKE) -C integration gui
	@echo "run: ./integration/gui/grid_app"

test: all
	bash generators/tests/run_tests.sh
	bash distribution/tests/run_tests.sh
	bash smart_meters/tests/run_tests.sh
	bash integration/tests/run_group_tests.sh

graphs: all
	$(MAKE) -C generators graph
	$(MAKE) -C distribution graph
	$(MAKE) -C smart_meters schedule

experiment: all
	$(MAKE) -C integration experiment

clean:
	$(MAKE) -C generators clean
	$(MAKE) -C distribution clean
	$(MAKE) -C integration clean
	rm -rf smart_meters/build     # keeps smart_meters/results (committed graph)
	if [ -f smart_meters/gui/Makefile ]; then $(MAKE) -C smart_meters/gui distclean; fi

.PHONY: all gui test graphs experiment clean
