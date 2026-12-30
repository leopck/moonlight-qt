TEMPLATE = app
TARGET = bulkconnection_test
DESTDIR = .

QT = core network
CONFIG += console c++17
CONFIG -= app_bundle debug

INCLUDEPATH += \
    $$PWD/../app \
    $$PWD/../moonlight-common-c/moonlight-common-c/src \
    $$PWD/../libs/windows/include/x64 \
    $$PWD/../libs/windows/include/x64/SDL2

SOURCES += \
    $$PWD/bulkconnection_test.cpp \
    $$PWD/../app/streaming/bulkconnection.cpp \
    $$PWD/../app/productivity/bulk_link.cpp \
    $$PWD/../app/productivity/mux.cpp

DEFINES += SDL_MAIN_HANDLED
QMAKE_CXXFLAGS += /W4 /WX
QMAKE_LIBDIR += $$PWD/../libs/windows/lib/x64
LIBS += -llibssl -llibcrypto -lSDL2 -lws2_32
