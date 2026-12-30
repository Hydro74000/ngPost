# Queue manager drawer, on the in-memory store and the fake executor. Builds
# only the queue model and its widgets (QtWidgets), not the whole core.
TARGET = tst_QueuePanel
include(../../unit/queue_tests.pri)
QT += widgets
# The translations the language test loads (src/resources/lang).
DEFINES += NGPOST_SOURCE_ROOT=\\\"$$absolute_path($$PWD/../../..)\\\"
SOURCES += tst_QueuePanel.cpp \
           ../../../src/hmi/ForeignQueuesView.cpp \
           ../../../src/hmi/QueueIcons.cpp \
           ../../../src/hmi/QueueItemDelegate.cpp \
           ../../../src/hmi/QueuePanel.cpp \
           ../../../src/hmi/QueueTableModel.cpp \
           ../../../src/hmi/UiTheme.cpp
HEADERS += ../../../src/hmi/ForeignQueuesView.h \
           ../../../src/hmi/QueueIcons.h \
           ../../../src/hmi/QueueItemDelegate.h \
           ../../../src/hmi/QueuePanel.h \
           ../../../src/hmi/QueueTableModel.h \
           ../../../src/hmi/UiTheme.h
