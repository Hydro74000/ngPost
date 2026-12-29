# The SQL side of the queue manager (schema v6) on a temporary database,
# without the history worker nor the rest of the core.
TARGET = tst_QueueStoreSqlite
include(../queue_tests.pri)
QT += sql
DEFINES += APP_VERSION=\\\"queue-test\\\"
# The store's test hooks (busy timeout, injected contention).
DEFINES += NGPOST_TESTING
SOURCES += tst_QueueStoreSqlite.cpp \
           ../../../src/history/PostHistoryStore.cpp \
           ../../../src/history/PostHistoryStoreQueue.cpp \
           ../../../src/history/PostHistoryStoreQueueEdits.cpp \
           ../../../src/history/PostHistoryStorePreparation.cpp \
           ../../../src/history/PostHistoryStorePaths.cpp \
           ../../../src/history/PostHistoryStoreCompat.cpp \
           ../../../src/utils/NativeFileIdentity.cpp \
           ../../../src/utils/PathKey.cpp \
           ../../../src/history/HistoryQueueStore.cpp \
           ../../../src/history/OrphanClaims.cpp
HEADERS += ../../../src/history/PostHistoryStore.h \
           ../../../src/history/HistoryQueueStore.h
