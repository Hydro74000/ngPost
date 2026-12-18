# The key a path is reserved under (queue manager, lot C5.9).
TARGET = tst_PathKey
include(../queue_tests.pri)
SOURCES += tst_PathKey.cpp \
           ../../../src/utils/NativeFileIdentity.cpp \
           ../../../src/utils/PathKey.cpp
HEADERS += ../../../src/utils/NativeFileIdentity.h \
           ../../../src/utils/PathKey.h
