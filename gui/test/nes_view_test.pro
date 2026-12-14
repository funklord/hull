# gui/test/nes_view_test.pro -- nes_view against a stand-in hull that
# serves one frame and keeps what it is sent; built by `make check-nes`,
# with HULL_BUILD as gui.pro has it.

TEMPLATE = app
TARGET = nes_view_test
QT += widgets
CONFIG += c++17 console link_pkgconfig
PKGCONFIG += alsa
CONFIG -= app_bundle

isEmpty(HULL_BUILD): error("nes_view_test.pro: HULL_BUILD is not set; build with `make check-nes`")
DESTDIR = $$HULL_BUILD/test/nes-view-build
# The source under test compiled as gui.pro ships it, -Os and the size
# rule's sections: qmake's default -O2 would test other code.
QMAKE_CXXFLAGS_RELEASE -= -O2
QMAKE_CXXFLAGS_RELEASE += -Os
QMAKE_CXXFLAGS += -ffunction-sections -fdata-sections -Wall -Wextra
QMAKE_LFLAGS += -Wl,--gc-sections
INCLUDEPATH += $$PWD/../src

SOURCES += nes_view_test.cpp ../src/nes_view.cpp
HEADERS += ../src/nes_view.h

CONFIG -= depend_includepath
DEPENDPATH += $$INCLUDEPATH
