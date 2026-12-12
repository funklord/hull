# gui/test/core_link_test.pro -- core_link against a real core, which
# test/gui_test.sh starts; built by `make check-gui`, with HULL_BUILD as
# gui.pro has it.

TEMPLATE = app
TARGET = core_link_test
QT -= gui
QT += core
CONFIG += c++17 console
CONFIG -= app_bundle

isEmpty(SITU_RUNTIME): SITU_RUNTIME = /usr/share/situc/runtime/c
isEmpty(HULL_BUILD): error("core_link_test.pro: HULL_BUILD is not set; build with `make check-gui`")
DESTDIR = $$HULL_BUILD/test/gui
# The sources under test compiled as gui.pro ships them, -Os and the
# size rule's sections: qmake's default -O2 would test other code.
QMAKE_CXXFLAGS_RELEASE -= -O2
QMAKE_CXXFLAGS_RELEASE += -Os
QMAKE_CXXFLAGS += -ffunction-sections -fdata-sections -Wall -Wextra
QMAKE_LFLAGS += -Wl,--gc-sections

ROOT = $$PWD/../..
INCLUDEPATH += $$PWD/../src $$ROOT/core $$ROOT/agent $$ROOT/sexpr $$ROOT/cli $$HULL_BUILD/gen \
	$$SITU_RUNTIME
LIBS += $$HULL_BUILD/libhull_client.a
PRE_TARGETDEPS += $$HULL_BUILD/libhull_client.a

SOURCES += core_link_test.cpp ../src/core_link.cpp
HEADERS += ../src/core_link.h

# The headers the compiler reads are the ones an object depends on: qmake's
# own scan looks one directory too high first, and took a sibling checkout's
# ~/src/situ for the one vendored here, whose change then rebuilt nothing.
CONFIG -= depend_includepath
DEPENDPATH += $$INCLUDEPATH
