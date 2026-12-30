# tests/unit/unit.pro — SUBDIRS of QTest binaries (one tst_* per subdirectory).

TEMPLATE = subdirs

SUBDIRS = \
    tst_Par2Settings \
    tst_WindowsServiceControl \
    tst_WindowsCommandLine \
    tst_RandomToken \
    tst_Yenc \
    tst_SecretMasker \
    tst_NntpFile \
    tst_VpnSocketBinder \
    tst_FirstConfig \
    tst_PathHelper \
    tst_PostHistory \
    tst_PostInfoTemplate \
    tst_VpnProfile \
    tst_OpenVpnConfigPolicy \
    tst_WireGuardConfigPolicy \
    tst_CliParser \
    tst_FoldersMonitor \
    tst_UpdateChecker \
    tst_WireGuardBackend \
    tst_WindowsBindHelper \
    tst_WindowsSecurity \
    tst_PostingJobOptionsCodec \
    tst_PostQueue \
    tst_QueueEta \
    tst_QueueScheduler \
    tst_QueueStoreSqlite \
    tst_HistoryUpgrade \
    tst_PostingJobExecutor \
    tst_PreparationWorkspace \
    tst_SourceMoves \
    tst_PathKey \
    tst_AtomicPublish \
    tst_ExternalToolProcess \
    tst_NgPostQueue
