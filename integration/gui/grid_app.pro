# Smart Power Grid Controller: shared Qt application (all modules as tabs)
#   qmake6 && make     (or qmake for Qt 5.15)
# Build the modules first:  make   (top-level Makefile does everything)
QT       += widgets
CONFIG   += c++17 warn_on
TARGET    = grid_app
TEMPLATE  = app

INCLUDEPATH += ../include ../../generators/include ../../distribution/include \
               ../../smart_meters/gui
DEFINES     += _GNU_SOURCE
QMAKE_CFLAGS += -std=gnu11 -pthread
LIBS        += -pthread -lm

HEADERS += PeakResponseTab.h ../include/coordinator.h \
           ../../generators/gui/GeneratorsTab.h ../../generators/gui/ExperimentGraph.h \
           ../../distribution/gui/DistributionTab.h ../../distribution/gui/DistExperimentGraph.h \
           ../../smart_meters/gui/meter_dashboard.h
SOURCES += main.cpp PeakResponseTab.cpp ../src/coordinator.c \
           ../../generators/src/generators.c ../../generators/src/scheduling.c \
           ../../generators/gui/GeneratorsTab.cpp ../../generators/gui/ExperimentGraph.cpp \
           ../../distribution/src/distribution.c ../../distribution/src/dist_sched.c \
           ../../distribution/gui/DistributionTab.cpp ../../distribution/gui/DistExperimentGraph.cpp \
           ../../smart_meters/gui/meter_dashboard.cpp

# workers exec'd from the application's folder
QMAKE_POST_LINK += $$QMAKE_CC -O2 -o $$OUT_PWD/generator_worker $$PWD/../../generators/src/generator_worker.c && \
                   $$QMAKE_CC -O2 -o $$OUT_PWD/feeder_worker $$PWD/../../distribution/src/feeder_worker.c -lm && \
                   $$QMAKE_CC -O2 -o $$OUT_PWD/response_control $$PWD/../src/response_control.c
