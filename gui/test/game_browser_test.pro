# gui/test/game_browser_test.pro -- game_info, game_browser and New made
# from a game, against the real hull's planner; built by `make check-gui`,
# with HULL_BUILD as gui.pro has it.

TEMPLATE = app
TARGET = game_browser_test
QT += widgets
CONFIG += c++17 console
CONFIG -= app_bundle

isEmpty(HULL_BUILD): error("game_browser_test.pro: HULL_BUILD is not set; build with `make check-gui`")
DESTDIR = $$HULL_BUILD/test/gui
# The sources under test compiled as gui.pro ships them, -Os and the
# size rule's sections: qmake's default -O2 would test other code.
QMAKE_CXXFLAGS_RELEASE -= -O2
QMAKE_CXXFLAGS_RELEASE += -Os
QMAKE_CXXFLAGS += -ffunction-sections -fdata-sections -Wall -Wextra
QMAKE_LFLAGS += -Wl,--gc-sections
INCLUDEPATH += $$PWD/../src $$PWD/../../spec $$PWD/../../sexpr

SOURCES += game_browser_test.cpp ../src/game_browser.cpp ../src/game_info.cpp ../src/icons.cpp \
           ../src/new_machine_dialog.cpp ../src/machine_list.cpp ../src/boards.cpp
HEADERS += ../src/game_browser.h ../src/game_info.h ../src/icons.h ../src/new_machine_dialog.h \
           ../src/machine_list.h ../src/boards.h
# qtkit, as gui.pro has it: the search keys, the tabs and the icons.
include($$PWD/../../qtkit/qtkit.pri)
# The boards are the spec's (boards.h), read from hull's own library.
LIBS += $$HULL_BUILD/libhull_client.a -lz

# The headers the compiler reads are the ones an object depends on: qmake's
# own scan looks one directory too high first, and took a sibling checkout's
# ~/src/situ for the one vendored here, whose change then rebuilt nothing.
CONFIG -= depend_includepath
DEPENDPATH += $$INCLUDEPATH
