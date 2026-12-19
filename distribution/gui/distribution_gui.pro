# Qt project for the Distribution tab (Umair Aslam, 242791)
#   qmake6 && make     (or qmake for Qt 5)
QT       += widgets
CONFIG   += c++17
TARGET    = distribution_gui
TEMPLATE  = app

INCLUDEPATH += ../include
DEFINES     += _GNU_SOURCE
QMAKE_CFLAGS += -std=gnu11 -pthread
LIBS        += -pthread -lm

HEADERS += DistributionTab.h DistExperimentGraph.h \
           ../include/distribution.h ../include/dist_sched.h
SOURCES += main.cpp DistributionTab.cpp DistExperimentGraph.cpp \
           ../src/distribution.c ../src/dist_sched.c

# one feeder_worker per feeder is exec'd from the GUI binary's folder
QMAKE_POST_LINK += $$QMAKE_CC -O2 -Wall -o $$OUT_PWD/feeder_worker \
                   $$PWD/../src/feeder_worker.c -lm
