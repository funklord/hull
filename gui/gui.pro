# gui/gui.pro -- qmake project for hull-gui, hull's machine manager, the
# Qt Widgets frontend of project.md section 2.
#
# Built by the root Makefile's `make gui`, which builds what this links
# first and hands qmake two paths: HULL_BUILD, the build directory of the
# C (libhull_client.a and the generated headers), and, where qtty/
# is checked out, QTTY_LIB_DIR, where libqtty.a was built. Not by a bare
# `make`, which builds hull and its agent and nothing around them.
#
# No QtQuick and no QML: hull's GUI is Qt Widgets, and qtty draws the same
# widgets on a terminal, which a scene graph would not survive.

TEMPLATE = app
TARGET = hull-gui
QT += widgets
# QLocalServer, for a secret's passphrase asked in the window (askpass.cpp).
QT += network
CONFIG += c++17
CONFIG -= app_bundle

isEmpty(SITU_RUNTIME): SITU_RUNTIME = /usr/share/situc/runtime/c
isEmpty(HULL_BUILD): error("gui.pro: HULL_BUILD is not set; build with `make gui` from the root")
DESTDIR = $$HULL_BUILD

# -Os, said, or qmake's -O2 stays; and the size rule's unreachable sections
# dropped at link.
QMAKE_CXXFLAGS_RELEASE -= -O2
QMAKE_CXXFLAGS_RELEASE += -Os
QMAKE_CXXFLAGS += -ffunction-sections -fdata-sections -Wall -Wextra
QMAKE_LFLAGS += -Wl,--gc-sections

# GIO, for a machine's screen by qemu's D-Bus display (screen_window.cpp):
# no bus, a peer connection over a socket pair, which QtDBus cannot make.
# EGL and Qt's GL widget for a 3D machine's frames, qemu's dmabufs
# imported where they are (dmabuf_view.cpp).
CONFIG += link_pkgconfig
PKGCONFIG += gio-unix-2.0 egl
# A played machine's sound in its view, by ALSA's default device (play_view.cpp):
# Qt Multimedia speaks only to PulseAudio, and a desktop with no sound
# server would hear nothing.
PKGCONFIG += alsa
QT += openglwidgets

ROOT = $$PWD/..
INCLUDEPATH += $$ROOT/core $$ROOT/agent $$ROOT/sexpr $$ROOT/spec $$ROOT/cli $$HULL_BUILD/gen $$SITU_RUNTIME
LIBS += $$HULL_BUILD/libhull_client.a
# zlib: a zipped game read and unzipped (src/game_info.cpp).
LIBS += -lz
PRE_TARGETDEPS += $$HULL_BUILD/libhull_client.a
# The version as a header qmake writes, which main.cpp includes, so that a
# new VERSION rebuilds it: on the command line, as DEFINES, the object kept
# the old number (makefile-hazards, *A version qmake was given*). VERSION
# reruns qmake from its own Makefile, and the root Makefile names it too.
INCLUDEPATH += $$OUT_PWD
HULL_V = $$cat($$ROOT/VERSION, singleline)
HULL_V_LINE = "$${LITERAL_HASH}define HULL_VERSION \"$$HULL_V\""
HULL_V_OLD = $$cat($$OUT_PWD/version_stamp.h, lines)
!equals(HULL_V_OLD, $$HULL_V_LINE): write_file($$OUT_PWD/version_stamp.h, HULL_V_LINE)
QMAKE_INTERNAL_INCLUDED_FILES += $$ROOT/VERSION

# qtty: the same window on a terminal. Optional, as the Makefile decides:
# without it, hull-gui is the window alone and says so when asked for --tui.
!isEmpty(QTTY_LIB_DIR):exists($$QTTY_LIB_DIR/libqtty.a) {
	include($$ROOT/qtty/qtty.pri)
	DEFINES += HULL_QTTY
	LIBS += -L$$QTTY_LIB_DIR -lqtty
	PRE_TARGETDEPS += $$QTTY_LIB_DIR/libqtty.a
	QT += dbus
}

# qtkit, vendored at the root: the desktop's dark or light palette
# followed, as every GUI here does (harmonization.md). QtDBus is said
# before the include, so qtkit asks the portal as well as the files.
QT += dbus
include($$ROOT/qtkit/qtkit.pri)

# The window's icon, compiled in from the one the desktop entry names.
RESOURCES += hull-gui.qrc

SOURCES += \
	src/askpass.cpp \
	src/core_link.cpp \
	src/images_dialog.cpp \
	src/game_browser.cpp \
	src/game_info.cpp \
	src/snapshots_dialog.cpp \
	src/machine_list.cpp \
	src/main.cpp \
	src/main_window.cpp \
	src/new_machine_dialog.cpp \
	src/parts_dialog.cpp \
	src/pools_dialog.cpp \
	src/runs_dialog.cpp \
	src/settings_dialog.cpp \
	src/screen_window.cpp \
	src/dmabuf_view.cpp \
	src/icons.cpp \
	src/boards.cpp \
	src/power_dialog.cpp \
	src/phone_view.cpp \
	src/play_view.cpp \
	src/vnc_view.cpp

HEADERS += \
	src/askpass.h \
	src/core_link.h \
	src/images_dialog.h \
	src/game_browser.h \
	src/game_info.h \
	src/snapshots_dialog.h \
	src/machine_list.h \
	src/main_window.h \
	src/new_machine_dialog.h \
	src/parts_dialog.h \
	src/pools_dialog.h \
	src/runs_dialog.h \
	src/settings_dialog.h \
	src/screen_window.h \
	src/dmabuf_view.h \
	src/icons.h \
	src/boards.h \
	src/power_dialog.h \
	src/phone_view.h \
	src/play_view.h \
	src/raster_base.h \
	src/vnc_view.h

# The headers the compiler reads are the ones an object depends on: qmake's
# own scan looks one directory too high first, and took a sibling checkout's
# ~/src/situ for the one vendored here, whose change then rebuilt nothing.
CONFIG -= depend_includepath
DEPENDPATH += $$INCLUDEPATH
