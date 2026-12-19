# Qt project for the Generators tab (Hamza, 242812)
#   qmake6 && make     (or qmake for Qt 5)
QT       += widgets
CONFIG   += c++17
TARGET    = generators_gui
TEMPLATE  = app

INCLUDEPATH += ../include
DEFINES     += _GNU_SOURCE
QMAKE_CFLAGS += -std=gnu11 -pthread
LIBS        += -pthread -lm

HEADERS += GeneratorsTab.h ExperimentGraph.h \
           ../include/generators.h ../include/scheduling.h
SOURCES += main.cpp GeneratorsTab.cpp ExperimentGraph.cpp \
           ../src/generators.c ../src/scheduling.c

# the worker is exec'd from the same folder as the GUI binary
QMAKE_POST_LINK += $$QMAKE_CC -O2 -Wall -o $$OUT_PWD/generator_worker \
                   $$PWD/../src/generator_worker.c
