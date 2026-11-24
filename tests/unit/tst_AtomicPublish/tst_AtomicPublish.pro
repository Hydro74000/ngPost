# Publishing a file we wrote, replacing nothing unless asked (queue manager, lot C5.9c).
TARGET = tst_AtomicPublish
include(../queue_tests.pri)
DEFINES += NGPOST_TESTING
SOURCES += tst_AtomicPublish.cpp \
           ../../../src/utils/AtomicPublish.cpp \
           ../../../src/utils/NoReplaceRename.cpp
HEADERS += ../../../src/utils/AtomicPublish.h \
           ../../../src/utils/NoReplaceRename.h
