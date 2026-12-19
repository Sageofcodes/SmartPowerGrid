# Qt project for the Meters & Billing tab (Fahad, 242836)
#   qmake6 && make     (or qmake for Qt 5.15)
QT       += widgets
CONFIG   += c++17 warn_on
TARGET    = meter_dashboard
TEMPLATE  = app
HEADERS  += meter_dashboard.h
SOURCES  += main.cpp meter_dashboard.cpp
