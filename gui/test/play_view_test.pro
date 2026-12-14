# gui/test/play_view_test.pro -- play_view against a stand-in hull that
# serves one frame and keeps what it is sent; built by `make check-nes`,
# with HULL_BUILD as gui.pro has it.

TEMPLATE = app
TARGET = play_view_test
QT += widgets
CONFIG += c++17 console link_pkgconfig
PKGCONFIG += alsa
CONFIG -= app_bundle

isEmpty(HULL_BUILD): error("play_view_test.pro: HULL_BUILD is not set; build with `make check-nes`")
DESTDIR = $$HULL_BUILD/test/play-view-build
# The source under test compiled as gui.pro ships it, -Os and the size
# rule's sections: qmake's default -O2 would test other code.
QMAKE_CXXFLAGS_RELEASE -= -O2
QMAKE_CXXFLAGS_RELEASE += -Os
QMAKE_CXXFLAGS += -ffunction-sections -fdata-sections -Wall -Wextra
QMAKE_LFLAGS += -Wl,--gc-sections
INCLUDEPATH += $$PWD/../src

SOURCES += play_view_test.cpp ../src/play_view.cpp
HEADERS += ../src/play_view.h

CONFIG -= depend_includepath
DEPENDPATH += $$INCLUDEPATH
