# gui/test/screen_window_test.pro -- screen_window against a running vm's
# D-Bus display, which test/screen_test.sh starts; built by `make
# check-screen`, with HULL_BUILD as gui.pro has it.

TEMPLATE = app
TARGET = screen_window_test
QT += widgets openglwidgets
CONFIG += c++17 console link_pkgconfig
CONFIG -= app_bundle
PKGCONFIG += gio-unix-2.0 egl

isEmpty(HULL_BUILD): error("screen_window_test.pro: HULL_BUILD is not set; build with `make check-screen`")
DESTDIR = $$HULL_BUILD/test/screen-build
# The sources under test compiled as gui.pro ships them, -Os and the
# size rule's sections: qmake's default -O2 would test other code.
QMAKE_CXXFLAGS_RELEASE -= -O2
QMAKE_CXXFLAGS_RELEASE += -Os
QMAKE_CXXFLAGS += -ffunction-sections -fdata-sections -Wall -Wextra
QMAKE_LFLAGS += -Wl,--gc-sections
INCLUDEPATH += $$PWD/../src

SOURCES += screen_window_test.cpp ../src/screen_window.cpp ../src/dmabuf_view.cpp
HEADERS += ../src/screen_window.h ../src/dmabuf_view.h

# The headers the compiler reads are the ones an object depends on: qmake's
# own scan looks one directory too high first, and took a sibling checkout's
# ~/src/situ for the one vendored here, whose change then rebuilt nothing.
CONFIG -= depend_includepath
DEPENDPATH += $$INCLUDEPATH
