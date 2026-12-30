# The upgrade of a history an older ngPost wrote: asked, backed up, converted.
TARGET = tst_HistoryUpgrade
include(../queue_tests.pri)
QT += sql
DEFINES += APP_VERSION=\\\"queue-test\\\"
# The room a volume is said to have.
DEFINES += NGPOST_TESTING
SOURCES += tst_HistoryUpgrade.cpp \
           ../../../src/history/PostHistoryStore.cpp \
           ../../../src/history/PostHistoryStoreQueue.cpp \
           ../../../src/history/PostHistoryStoreQueueEdits.cpp \
           ../../../src/history/PostHistoryStorePreparation.cpp \
           ../../../src/history/PostHistoryStorePaths.cpp \
           ../../../src/history/PostHistoryStoreCompat.cpp \
           ../../../src/history/PostHistoryStoreUpgrade.cpp \
           ../../../src/utils/AtomicPublish.cpp \
           ../../../src/utils/NativeFileIdentity.cpp \
           ../../../src/utils/NoReplaceRename.cpp \
           ../../../src/utils/PathKey.cpp
HEADERS += ../../../src/history/PostHistoryStore.h \
           ../../../src/history/HistoryUpgrade.h \
           ../../common/OldHistory.h
win32: LIBS += -ladvapi32
