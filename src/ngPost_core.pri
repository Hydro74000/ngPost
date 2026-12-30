# ngPost_core.pri — shared source + settings module.
#
# Lists the C++ sources, Qt modules, defines, and platform-specific link
# requirements that make up ngPost minus its `main.cpp`. Both the app build
# (via src/ngPost.pri) and the tests under tests/ include this file so the
# same compilation flags and source set are used everywhere.
#
# Paths use $$PWD so the file can be safely included from any subdirectory
# (e.g. tests/unit/tst_VpnProfile/).

lessThan(QT_MAJOR_VERSION, 6): error("ngPost requires Qt 6 (qtkeychain-qt6). Use qmake6, not qmake/qmake-qt5.")

QT += core network sql
RESOURCES += $$PWD/utils/update/update.qrc

# Cross-platform credential store (QtKeychain) for OpenVPN auth.
# Packages: Fedora qtkeychain-qt6, Ubuntu libqt6keychain1-dev, brew qtkeychain.
# Header is <qt6keychain/keychain.h>; needs DBus on Linux.
#
# In CI we build QtKeychain from source and install it into $QT_ROOT_DIR.
# Add that to the search paths so the include / link resolves on macOS
# (qmake doesn't auto-add $QT_ROOT_DIR/include to the include path the way
# Linux distros place QtKeychain in /usr/include).
QT_KEYCHAIN_PREFIX = $$(QT_ROOT_DIR)
!isEmpty(QT_KEYCHAIN_PREFIX) {
    INCLUDEPATH += $$QT_KEYCHAIN_PREFIX/include
    LIBS        += -L$$QT_KEYCHAIN_PREFIX/lib
}
LIBS    += -lqt6keychain
# QtKeychain pulls in DBus only on Linux (KWallet/libsecret). On Windows it
# uses wincred and on macOS the Keychain API — adding QT += dbus there links
# a DLL that nothing imports, which windeployqt then skips.
linux:!android: QT += dbus

# devel carries the next minor. Unstable tags derive from it, so it must stay
# ahead of the newest stable tag: with VERSION behind, v5.5-unstable sorted
# below the released v5.5.1 and the update check offered stable to devel users
# while never offering them the build they had just published. devel-preview has
# its own number, higher when it carries a later version (docs/update-channels.md).
VERSION = 6.0
DEFINES += APP_VERSION=\\\"$$VERSION\\\"

# The exact release this binary was built as, e.g. "v5.5" or
# "v5.5-unstable.20260824.107.ac4bf63". APP_VERSION alone cannot tell the two
# apart -- both read 5.5 -- so an unstable build could never be offered the
# stable of the same number. Read from the environment at qmake time rather
# than passed on the command line: the quoting of a -D through bash, pwsh and
# nmake is three different problems. Empty for a local build, and the update
# check then behaves exactly as it did before.
NGPOST_BUILD_TAG = $$(NGPOST_BUILD_TAG)
!isEmpty(NGPOST_BUILD_TAG): DEFINES += NGPOST_BUILD_TAG=\\\"$$NGPOST_BUILD_TAG\\\"

INCLUDEPATH += $$PWD
CONFIG += c++17

macx: QMAKE_CXXFLAGS += -Wno-error=implicit-function-declaration

# A local hiding a member or an outer local compiles silently and reads the
# wrong variable. MSVC has no -Wshadow (its C4456-C4459 need /W4), so the flag
# stays on the GCC and clang toolchains.
!msvc: QMAKE_CXXFLAGS += -Wshadow

# CI builds pass CONFIG+=ngpost_werror so that any new warning fails the job.
# It stays off by default: a newer compiler at a packager's must not turn a
# fresh warning into a broken build.
#
# Only our own code is held to it. qmake hands Qt's header directories to the
# compiler with a plain -I, so a warning inside a Qt header -- GCC 16 with Qt
# 6.11 already emits -Wsfinae-incomplete from qchar.h -- would fail the build
# too. Declaring them system headers silences that: GCC and clang drop a -I
# that duplicates an -isystem (a glob, not the QT list, because modules are
# added further down this file); MSVC is told below.
ngpost_werror {
    !msvc {
        NGPOST_THIRD_PARTY_HEADERS = $$[QT_INSTALL_HEADERS] $$files($$[QT_INSTALL_HEADERS]/Qt*)
        !isEmpty(QT_KEYCHAIN_PREFIX): NGPOST_THIRD_PARTY_HEADERS += $$QT_KEYCHAIN_PREFIX/include
        QMAKE_CXXFLAGS += -Werror
        for(dir, NGPOST_THIRD_PARTY_HEADERS): QMAKE_CXXFLAGS += -isystem $$shell_quote($$dir)
        macx: QMAKE_CXXFLAGS += -iframework $$shell_quote($$[QT_INSTALL_LIBS])
    }
    # One /external:I per Qt module made the command line longer than nmake
    # accepts (U1095). Every Qt and QtKeychain header is included with angle
    # brackets and none of ours is, so /external:anglebrackets draws the same
    # line in one flag.
    msvc: QMAKE_CXXFLAGS += /WX /external:anglebrackets /external:W0
}

DEFINES += __USE_CONNECTION_TIMEOUT__
DEFINES += __COMPUTE_IMMEDIATE_SPEED__

DEFINES += __USE_TMP_RAM__

# macro for debuging posting on multiple provides (no need anymore)
#DEFINES -= __DISP_ARTICLE_SERVER__

TRANSLATIONS = $$PWD/lang/ngPost_en.ts $$PWD/lang/ngPost_fr.ts $$PWD/lang/ngPost_es.ts $$PWD/lang/ngPost_de.ts\
               $$PWD/lang/ngPost_nl.ts $$PWD/lang/ngPost_pt.ts $$PWD/lang/ngPost_zh.ts

win32: {
    # ws2_32 is needed by the Windows VPN bind helper.
    LIBS += -luser32 -ladvapi32 -lws2_32 -lshell32
}

CONFIG(debug, debug|release) :{
    DEFINES += __DEBUG__

    DEFINES += LOG_CONNECTION_STEPS
    DEFINES -= LOG_CONNECTION_ERRORS_BEFORE_EMIT_SIGNALS
    DEFINES += LOG_NEWS_AUTH
    DEFINES -= LOG_NEWS_DATA
    DEFINES += LOG_CONSTRUCTORS

    DEFINES -= __SAVE_ARTICLES__
}
else {
    # In release mode, remove all qDebugs !
    DEFINES += QT_NO_DEBUG_OUTPUT
}

# The following define makes your compiler emit warnings if you use
# any Qt feature that has been marked deprecated (the exact warnings
# depend on your compiler). Please consult the documentation of the
# deprecated API in order to know how to port your code away from it.
DEFINES += QT_DEPRECATED_WARNINGS

# Core sources (no main.cpp — that lives in the app .pro).
SOURCES += \
        $$PWD/ArticleBuilder.cpp \
        $$PWD/FileUploader.cpp \
        $$PWD/FoldersMonitorForNewFiles.cpp \
        $$PWD/history/NzbHistoryRegenerator.cpp \
        $$PWD/history/PostHistoryService.cpp \
        $$PWD/history/NzbSecret.cpp \
        $$PWD/history/OrphanClaims.cpp \
        $$PWD/history/QueueReconstruction.cpp \
        $$PWD/history/HistoryQueueStore.cpp \
        $$PWD/history/PostHistoryStore.cpp \
        $$PWD/history/PostHistoryStoreQueue.cpp \
        $$PWD/history/PostHistoryStoreQueueEdits.cpp \
        $$PWD/history/PostHistoryStorePreparation.cpp \
        $$PWD/history/PostHistoryStorePaths.cpp \
        $$PWD/history/PostHistoryStoreCompat.cpp \
        $$PWD/history/PostHistoryStoreUpgrade.cpp \
        $$PWD/tools/PreparationWorkspace.cpp \
        $$PWD/tools/ExternalToolProcess.cpp \
        $$PWD/tools/ToolSupervisor.cpp \
        $$PWD/tools/SourceMoves.cpp \
        $$PWD/tools/ToolProofs.cpp \
        $$PWD/tools/PreparationRecovery.cpp \
        $$PWD/tools/PreparedSet.cpp \
        $$PWD/utils/NativeFileIdentity.cpp \
        $$PWD/utils/NoReplaceRename.cpp \
        $$PWD/utils/AtomicPublish.cpp \
        $$PWD/utils/PathKey.cpp \
        $$PWD/history/ServiceQueueStore.cpp \
        $$PWD/history/ResumePlanner.cpp \
        $$PWD/NgPost.cpp \
        $$PWD/NgPostQueue.cpp \
        $$PWD/NgPostQueueCli.cpp \
        $$PWD/NgPostHistoryUpgrade.cpp \
        $$PWD/NntpCheckCon.cpp \
        $$PWD/NntpConnection.cpp \
        $$PWD/NzbCheck.cpp \
        $$PWD/FirstConfig.cpp \
        $$PWD/PostCmdRunner.cpp \
        $$PWD/Poster.cpp \
        $$PWD/PostingJob.cpp \
        $$PWD/PostingJobExecutor.cpp \
        $$PWD/par2/Par2Settings.cpp \
        $$PWD/tools/ExternalToolResolver.cpp \
        $$PWD/nntp/Nntp.cpp \
        $$PWD/nntp/NntpArticle.cpp \
        $$PWD/nntp/NntpFile.cpp \
        $$PWD/postinfo/PostInfoTemplate.cpp \
        $$PWD/utils/CmdOrGuiApp.cpp \
        $$PWD/utils/PathHelper.cpp \
        $$PWD/utils/SecretMasker.cpp \
        $$PWD/utils/UpdateChecker.cpp \
        $$PWD/utils/Yenc.cpp \
        $$PWD/vpn/VpnDnsResolver.cpp \
        $$PWD/vpn/OpenVpnBackend.cpp \
        $$PWD/vpn/OpenVpnConfigPolicy.cpp \
        $$PWD/vpn/VpnManager.cpp \
        $$PWD/vpn/VpnProfile.cpp \
        $$PWD/vpn/VpnProtocol.cpp \
        $$PWD/vpn/VpnSocketBinder.cpp \
        $$PWD/vpn/WindowsSecurity.cpp \
        $$PWD/vpn/WindowsServiceControl.cpp \
        $$PWD/vpn/WindowsBindHelper.cpp \
        $$PWD/vpn/WireGuardConfigPolicy.cpp \
        $$PWD/vpn/WireGuardBackend.cpp

include($$PWD/queue/queue.pri)

HEADERS += \
    $$PWD/ArticleBuilder.h \
    $$PWD/FileUploader.h \
    $$PWD/FoldersMonitorForNewFiles.h \
    $$PWD/history/NzbHistoryRegenerator.h \
    $$PWD/history/PostHistoryService.h \
    $$PWD/history/NzbSecret.h \
    $$PWD/history/OrphanClaims.h \
    $$PWD/queue/QueueEdits.h \
    $$PWD/history/QueueReconstruction.h \
    $$PWD/history/HistoryQueueStore.h \
    $$PWD/history/PostHistoryStore.h \
    $$PWD/history/HistoryUpgrade.h \
    $$PWD/history/PostHistorySql.h \
    $$PWD/tools/PreparationWorkspace.h \
    $$PWD/tools/ExternalToolProcess.h \
    $$PWD/tools/ToolSupervisor.h \
    $$PWD/tools/SourceMoves.h \
    $$PWD/tools/ToolProofs.h \
    $$PWD/tools/PreparationRecovery.h \
    $$PWD/tools/PreparedSet.h \
    $$PWD/utils/NativeFileIdentity.h \
    $$PWD/utils/NoReplaceRename.h \
    $$PWD/utils/AtomicPublish.h \
    $$PWD/utils/PathKey.h \
    $$PWD/history/ResumePlanner.h \
    $$PWD/NgPost.h \
    $$PWD/tools/ExternalToolResolver.h \
    $$PWD/NntpCheckCon.h \
    $$PWD/NntpConnection.h \
    $$PWD/NzbCheck.h \
    $$PWD/FirstConfig.h \
    $$PWD/PostCmdRunner.h \
    $$PWD/Poster.h \
    $$PWD/PostingJob.h \
    $$PWD/PostingJobExecution.h \
    $$PWD/PostingJobExecutor.h \
    $$PWD/nntp/Nntp.h \
    $$PWD/nntp/NntpArticle.h \
    $$PWD/nntp/NntpFile.h \
    $$PWD/nntp/NntpServerParams.h \
    $$PWD/postinfo/PostInfoData.h \
    $$PWD/postinfo/PostInfoTemplate.h \
    $$PWD/utils/CmdOrGuiApp.h \
    $$PWD/utils/Macros.h \
    $$PWD/utils/LogTimestamp.h \
    $$PWD/utils/PathHelper.h \
    $$PWD/utils/RandomToken.h \
    $$PWD/utils/PureStaticClass.h \
    $$PWD/utils/SecretMasker.h \
    $$PWD/utils/UpdateChecker.h \
    $$PWD/utils/WindowsCommandLine.h \
    $$PWD/utils/Yenc.h \
    $$PWD/vpn/VpnDnsResolver.h \
    $$PWD/vpn/OpenVpnBackend.h \
    $$PWD/vpn/OpenVpnConfigPolicy.h \
    $$PWD/vpn/VpnBackend.h \
    $$PWD/vpn/VpnManager.h \
    $$PWD/vpn/VpnPlatform.h \
    $$PWD/vpn/VpnProfile.h \
    $$PWD/vpn/VpnProtocol.h \
    $$PWD/vpn/VpnSocketBinder.h \
    $$PWD/vpn/WindowsSecurity.h \
    $$PWD/vpn/WindowsServiceControl.h \
    $$PWD/vpn/WindowsBindHelper.h \
    $$PWD/vpn/WireGuardConfigPolicy.h \
    $$PWD/vpn/WireGuardBackend.h

# HMI sources are pulled in only when the consumer set `CONFIG += use_hmi`
# before including this file (see src/ngPost.pri). The CLI-only build and
# headless test binaries leave use_hmi off and skip the QtWidgets dep.
#
# The Qt module list + __USE_HMI__ flag live here too so that GUI test
# .pro files only have to do `CONFIG += use_hmi ; include(common.pri)` and
# everything resolves consistently.
use_hmi {
QT += gui charts concurrent
greaterThan(QT_MAJOR_VERSION, 4): QT += widgets
DEFINES += __USE_HMI__

SOURCES += \
    $$PWD/hmi/AutoPostWidget.cpp \
    $$PWD/hmi/CheckBoxCenterWidget.cpp \
    $$PWD/hmi/PackingSettings.cpp \
    $$PWD/hmi/AfterPostingSettings.cpp \
    $$PWD/hmi/QueueSettings.cpp \
    $$PWD/hmi/SettingsPageFields.cpp \
    $$PWD/hmi/ExternalToolPathWidget.cpp \
    $$PWD/hmi/Par2SettingsDialog.cpp \
    $$PWD/hmi/PostInfoDialog.cpp \
    $$PWD/hmi/PostingWidget.cpp \
    $$PWD/hmi/PostingWidgetRecipe.cpp \
    $$PWD/hmi/AutoPostWidgetRules.cpp \
    $$PWD/hmi/ProtectionPicker.cpp \
    $$PWD/hmi/SignedListWidget.cpp \
    $$PWD/hmi/StartupTabBar.cpp \
    $$PWD/hmi/UiTheme.cpp \
    $$PWD/hmi/MainWindow.cpp \
    $$PWD/hmi/ForeignQueuesView.cpp \
    $$PWD/hmi/MainWindowSettings.cpp \
    $$PWD/hmi/MainWindowHistory.cpp \
    $$PWD/hmi/MainWindowShell.cpp \
    $$PWD/hmi/NavRail.cpp \
    $$PWD/hmi/MainWindowUpdate.cpp \
    $$PWD/hmi/ServerSettings.cpp \
    $$PWD/hmi/SettingsForm.cpp \
    $$PWD/hmi/SettingsPage.cpp \
    $$PWD/hmi/HistoryUpgradeDialog.cpp \
    $$PWD/hmi/WelcomeDialog.cpp \
    $$PWD/hmi/MainWindowQueue.cpp \
    $$PWD/hmi/QueueIcons.cpp \
    $$PWD/hmi/QueueItemDelegate.cpp \
    $$PWD/hmi/QueuePanel.cpp \
    $$PWD/hmi/QueueTableModel.cpp \
    $$PWD/hmi/VpnProfileEditDialog.cpp \
    $$PWD/hmi/VpnSettingsDialog.cpp

HEADERS += \
    $$PWD/hmi/AutoPostWidget.h \
    $$PWD/hmi/CheckBoxCenterWidget.h \
    $$PWD/hmi/NavRail.h \
    $$PWD/hmi/PackingSettings.h \
    $$PWD/hmi/AfterPostingSettings.h \
    $$PWD/hmi/QueueSettings.h \
    $$PWD/hmi/ExternalToolPathWidget.h \
    $$PWD/hmi/Par2SettingsDialog.h \
    $$PWD/hmi/DependentControl.h \
    $$PWD/hmi/PostInfoDialog.h \
    $$PWD/hmi/FoldingArea.h \
    $$PWD/hmi/ElidedLabel.h \
    $$PWD/hmi/FlowLayout.h \
    $$PWD/hmi/PostingWidget.h \
    $$PWD/hmi/ProtectionPicker.h \
    $$PWD/hmi/RateSpinBox.h \
    $$PWD/hmi/SignedListWidget.h \
    $$PWD/hmi/StartupTabBar.h \
    $$PWD/hmi/UiTheme.h \
    $$PWD/hmi/ForeignQueuesView.h \
    $$PWD/hmi/HistoryUpgradeDialog.h \
    $$PWD/hmi/WelcomeDialog.h \
    $$PWD/hmi/MainWindow.h \
    $$PWD/hmi/QueueIcons.h \
    $$PWD/hmi/ServerSettings.h \
    $$PWD/hmi/SettingsForm.h \
    $$PWD/hmi/SettingsPage.h \
    $$PWD/hmi/QueueItemDelegate.h \
    $$PWD/hmi/QueuePanel.h \
    $$PWD/hmi/QueueTableModel.h \
    $$PWD/hmi/VpnProfileEditDialog.h \
    $$PWD/hmi/VpnSettingsDialog.h \
    $$PWD/hmi/WrappedLabels.h

FORMS += \
    $$PWD/hmi/AutoPostWidget.ui \
    $$PWD/hmi/MainWindow.ui \
    $$PWD/hmi/PostingWidget.ui \
    $$PWD/hmi/VpnProfileEditDialog.ui \
    $$PWD/hmi/VpnSettingsDialog.ui
}
