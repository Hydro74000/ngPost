// Copyright (C) 2024-2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// tst_MainWindow.cpp — offscreen GUI tests for the MainWindow's server
// table, focused on the dynamic server-row widgets that Phase 1d
// retrofitted with objectName()s.
//
// These tests do NOT call MainWindow::init(NgPost*) — that would require
// a real NgPost, which pulls in network/config/VPN state. Instead they
// exercise the parts of the window that are usable without a backend:
// the "Add server" button, the per-row widget creation in _addServer(),
// the per-row "Use VPN" checkbox signal, and the delete button.
//
// Run headless:  QT_QPA_PLATFORM=offscreen ./tst_MainWindow
//
//========================================================================

#include <QtTest>
#include <algorithm>
#include <csignal>
#include <cmath>
#include <memory>
#include <QDialog>
#include <QTextBlock>
#include <QTextBrowser>
#include <QTextList>
#include <QAccessible>
#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QClipboard>
#include <QCheckBox>
#include <QDeadlineTimer>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QMimeData>
#include <QToolButton>
#include <QSplitter>
#include <QStyle>
#include <QStyleFactory>
#include <QStatusBar>
#include <QDesktopServices>

#include "OldHistory.h"
#include "history/HistoryUpgrade.h"
#include "hmi/HistoryUpgradeDialog.h"
#include "hmi/CheckBoxCenterWidget.h"
#include "hmi/PostInfoDialog.h"
#include "tools/ToolSupervisor.h"
#ifdef Q_OS_MACOS
#include <execinfo.h>
#endif
#ifndef Q_OS_WIN
#include <unistd.h>
#endif

#include <cstring>

#include <QComboBox>
#include <QFile>
#include <QFileDialog>
#include <QFontInfo>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkRequest>
#include <QPushButton>
#include <QPlainTextEdit>
#include <QAction>
#include <QHeaderView>
#include <QMenu>
#include <QSettings>
#include <QSignalSpy>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QTabWidget>
#include <QTabBar>
#include <QDateTime>
#include <QTranslator>
#include <QScreen>
#include <QScrollArea>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>
#include <QScrollBar>
#include <QDirIterator>
#include <QRadioButton>
#include <QRegularExpression>
#include <QTableWidget>
#include <QTextStream>

#include "hmi/MainWindow.h"
#include "utils/UpdateChecker.h"
#include "hmi/PostingWidget.h"
#include "nntp/NntpArticle.h"
#include "nntp/NntpFile.h"
#include "hmi/ServerSettings.h"
#include "hmi/PackingSettings.h"
#include "hmi/SettingsPage.h"
#include "hmi/WelcomeDialog.h"
#include "hmi/UiTheme.h"
#include "hmi/StartupTabBar.h"
#include "hmi/AutoPostWidget.h"
#include "hmi/CheckBoxCenterWidget.h"
#include "hmi/ExternalToolPathWidget.h"
#include "hmi/Par2SettingsDialog.h"
#include "hmi/QueuePanel.h"
#include "hmi/QueueIcons.h"
#include "hmi/QueueTableModel.h"
#include "MockNntpServer.h"
#include <QDoubleSpinBox>
#include <QDialogButtonBox>
#include <QTemporaryDir>
#include <QScopeGuard>
#include <QMessageBox>
#include <QPointer>
#include "utils/PathHelper.h"
#include "NgPost.h"
#include "queue/OwnerLock.h"
#include "queue/PostQueue.h"
#include "PostingJob.h"
#include "tools/ExternalToolProcess.h"
#include "PostingJobExecution.h"
#include "PostingJobExecutor.h"
#include "PostingJobOptions.h"
#include "history/HistoryQueueStore.h"
#include "history/PostHistoryService.h"
#include "vpn/VpnManager.h"
#include "QueueTestHelpers.h"
#include "TestEnv.h"

#include <QBoxLayout>
#include <QTreeWidget>
#include <QValidator>

using ngpost::tests::HomeSandbox;

class UpdateLinkReceiver : public QObject
{
    Q_OBJECT
public:
    QUrl url;
public slots:
    void open(const QUrl &value) { url = value; }
};

namespace
{
//! The configuration file as ngPost last wrote it.
QString savedConfiguration()
{
    QFile file(PathHelper::configFilePath());
    return file.open(QIODevice::ReadOnly | QIODevice::Text) ? QString::fromUtf8(file.readAll())
                                                            : QString();
}
} // namespace

//! GitHub's API as the update check asks for it, without the network: each
//! address answers its canned text, any other one a 404.
class CannedGitHub : public QNetworkAccessManager
{
public:
    QHash<QString, QByteArray> answers;
    static QString api(const QString &path)
    {
        return QStringLiteral("https://api.github.com/repos/Hydro74000/ngPost/") + path;
    }
    void publish(const QStringList &tags)
    {
        QStringList refs;
        for (const QString &tag : tags) {
            refs << QStringLiteral("{\"ref\": \"refs/tags/%1\"}").arg(tag);
            answers[api("releases/tags/" + tag)] =
                QStringLiteral("{\"tag_name\": \"%1\", \"body\": \"notes\"}").arg(tag).toUtf8();
        }
        answers[api("git/matching-refs/tags/v")] = '[' + refs.join(',').toUtf8() + ']';
    }

protected:
    QNetworkReply *createRequest(Operation op, const QNetworkRequest &req, QIODevice *data) override
    {
        const QString asked = req.url().toString();
        const QUrl url = answers.contains(asked)
            ? QUrl("data:application/json;base64," + QString(answers.value(asked).toBase64()))
            : QUrl("file:///nowhere/ngPost");
        return QNetworkAccessManager::createRequest(op, QNetworkRequest(url), data);
    }
};

class TestMainWindow : public QObject
{
    Q_OBJECT

private slots:
    void manual_update_popup_opens_the_release_page_data();
    void manual_update_popup_opens_the_release_page();
    void legacy_bundle_paths_become_automatic();
    void tool_paths_keep_custom_choices_and_report_missing_tools();
    //! A PAR2_PATH or RAR_PATH written before *_SOURCE existed, and gone since,
    //! used to abort every post: it falls back to automatic discovery, loudly.
    void legacy_missing_tool_paths_fall_back_with_a_warning_data();
    void legacy_missing_tool_paths_fall_back_with_a_warning();
    void explicit_missing_parity_engine_is_reported();

    //! An engine that is not installed must not stop every post that needs par2:
    //! ngPost runs the one that is, without rewriting the configured choice.
    void parity_engine_falls_back_to_an_installed_one();

    //! Issue #15: a PAR2_ARGS_CUSTOM line is the user's, and neither a save nor
    //! the settings dialog may replace it. Commented out, it does not apply.
    void custom_parity_arguments_are_never_rewritten();

    //! A save writes what ngPost holds in memory: an edit made in the file
    //! meanwhile must be kept aside instead of vanishing.
    void an_external_edit_is_merged_into_the_next_save();
    //! The install popup carries the whole release notes, readable and
    //! scrolling, or at least the link to the release page.
    void update_popup_shows_the_whole_release_notes();
    void update_popup_without_notes_links_the_release();
    //! LAST_UPDATE_CHECK paced the retired daily check: the next save drops it.
    void a_retired_update_timestamp_is_dropped_on_save();
    void the_update_channel_chosen_is_saved_and_its_version_offered();
    void an_update_popup_never_installs_another_version();
    void a_channel_with_nothing_to_offer_says_why_data();
    void a_channel_with_nothing_to_offer_says_why();
    void a_channel_chosen_in_the_window_beats_a_line_just_added();
    void the_update_channel_follows_the_configuration_file();
    void an_external_edit_ngPost_cannot_take_now_stays_in_the_file();
    //! The parser reads a setting wherever it stands, below the [server] blocks
    //! included -- where appending a line puts it. The merge must read it there too.
    void a_setting_appended_below_the_servers_is_merged();
    //! Both lengths are defaults of the Compression settings, which no tab
    //! writes: an edit of either is taken, and neither may be reverted.
    void lengths_edited_in_the_file_are_not_reverted_by_the_tabs();
    //! A redundancy or arguments taken from the file show in the posting tabs,
    //! as they do when the PAR2 Settings window changes them.
    void parity_settings_taken_from_the_file_reach_the_posting_tabs();
    //! Saving the PAR2 Settings window while this run falls back to another
    //! engine must neither empty the path nor keep a fallback the user replaced.
    void saving_the_parity_dialog_keeps_the_engine_fallback_right();

    //! Servers and VPN profiles are never merged: those edited by hand stay in
    //! the file for a restart, unless ngPost's changed too: then it asks.
    void a_hand_edited_server_block_is_reported();
    void servers_changed_on_both_sides_are_asked_about();
    void blocks_kept_from_the_file_are_whole();
    void a_deleted_vpn_profile_does_not_come_back_data();
    void a_deleted_vpn_profile_does_not_come_back();
    void the_password_shown_by_auto_posting_is_the_one_used();
    void a_value_nobody_touched_is_kept();
    void a_half_typed_setting_is_not_saved();
    void what_is_added_to_an_empty_file_is_kept();

    //! A conflict names the line it drops, and the log panel ends up in bug
    //! reports: the value of a credential must never be one of those names.
    void a_conflict_on_a_password_does_not_print_it();
    //! RAR_EXTRA carries -hp<password> as easily as -m0: its conflicts are
    //! named, never printed, like the archiver command line SecretMasker hides.
    void a_conflict_on_archiver_switches_does_not_print_them();

    //! A commented example is meant to be uncommented as it is. One ending in
    //! "(for parpar)" hands that note to the tool, which fails on it.
    void commented_examples_survive_being_uncommented();

    //! Switches of one parity engine are refused by another: say it while the
    //! configuration is read, not hours later at the par2 step.
    void custom_parity_arguments_for_another_tool_are_reported();
    void automatic_archiver_ignores_the_legacy_path();
    void failed_compressor_reports_unrestored_sources();
    //! Without PAR2_ARGS, the engine an old PAR2_PATH names -- vanished, or next
    //! to ngPost in a bundle that no longer ships it -- is only adopted when it is
    //! installed: auto detection builds arguments for whichever engine it finds.
    void legacy_parity_path_adopts_its_engine_only_when_usable_data();
    void legacy_parity_path_adopts_its_engine_only_when_usable();
    //! "Show path" disappears with the detected tool; the path it showed must too.
    void tool_path_details_hide_with_an_unavailable_tool();
    //! A path next to *_SOURCE = auto, and RAR_TOOL = rar next to a 7-Zip
    //! executable, cannot do what the file says: reported, and the engine follows
    //! the executable.
    void explicit_tool_lines_that_cannot_apply_are_reported();
    //! RAR_TOOL is read whatever its case, a tool line that means nothing
    //! (*_TOOL, *_SOURCE) is reported without refusing the configuration, and
    //! a missing executable is only reported when the configuration uses it.
    void tool_lines_are_lenient_and_missing_tools_reported_only_when_used();
    //! Typing in a custom path keeps the cursor and the undo history, and a
    //! 7-Zip executable selects the 7-Zip engine without losing the path.
    void custom_archiver_path_keeps_the_cursor_and_selects_the_engine();
    void log_timestamps_cover_debug_errors_and_fragments();
    void log_file_keeps_timestamped_debug_fragments();
    void post_all_tabs_submits_only_prepared_posts();
    void global_cancel_preserves_history_and_resume_data();
    void global_cancel_preserves_history_and_resume();
    //! Stopped tabs can be posted again from scratch with Post all tabs,
    //! without an overwrite question for their own NZB, and replace the
    //! stopped posts in the history.
    void stop_then_post_all_restarts_stopped_tabs_data();
    void stop_then_post_all_restarts_stopped_tabs();
    //! Queue engine (lot C5.8): a tab posting its files with PAR2 alone records
    //! them in its manifest, though the tab keeps no list of its sources.
    void queue_engine_posts_a_par2_only_tab();
    //! A new NZB destination path, confirmed by Enter or a save, offers once
    //! to move the prepared tabs' nzb files there; No leaves them alone.
    void nzb_path_change_offers_to_move_prepared_tabs_data();
    void nzb_path_change_offers_to_move_prepared_tabs();
    //! Stop only while a post is in progress; otherwise a confirmed cross
    //! closes every Quick Post tab and empties #1.
    void close_all_tabs_resets_to_quick_post_one();
    void global_post_controls_translations();
    void global_cancel_during_confirmation();
    //! Restoring the sources of a stopped post refreshes every tab: the
    //! stopped one must not read as queued again.
    void stopped_post_tab_icon_data();
    void stopped_post_tab_icon();
    void global_pause_holds_pending_and_new_posts_data();
    void global_pause_holds_pending_and_new_posts();
    //! A queue restarting without a pre-packed post (resume, VPN connected)
    //! packs the next post during the upload, never beside the active packing.
    void resumed_queue_packs_one_post_at_a_time_data();
    void resumed_queue_packs_one_post_at_a_time();
    void quick_post_numbers_icons_and_palette();
    void quick_post_numbering_lifecycle_and_reset();
    void quick_post_numbering_with_backend_queue_data();
    void quick_post_numbering_with_backend_queue();
    void quick_post_numbering_from_new_and_auto_tabs();
    void auto_posts_can_retry_preparation_failures_data();
    void auto_posts_can_retry_preparation_failures();
    void preparation_retry_restores_sources_after_packing();
    void posting_controls_do_not_overlap_tab_scrollers();
    //! The "+" stands with the posting controls, out of the tab bar: however
    //! far a full bar is scrolled, it stays in view. It and Ctrl+T add a tab
    //! and select it, which scrolls the bar to it.
    void new_quick_tab_button_stays_visible_and_answers_ctrl_t();
    //! A full bar shrinks the quick post tabs before it scrolls, down to
    //! "…#N" and no further; History and Auto keep their whole title.
    void full_tab_bar_shrinks_quick_posts_but_keeps_their_number();
    //! The "+", Pause and Stop icons are coloured discs drawn in a lighter
    //! shade on a dark palette, and redrawn when the palette changes.
    void posting_control_icons_follow_the_palette();
    //! Their colours keep the WCAG contrasts, glyph on disc and disc (or rim)
    //! on light and dark buttons, and stay green, yellow and red.
    //! A Ctrl+click on one of the scroll arrows runs the bar to that end.
    void tab_scroll_arrows_ctrl_click_run_to_either_end();
    //! A double click on the empty part of the tab strip opens a quick post
    //! tab and selects it, like "+"; one on a tab or on the pane does not.
    void double_click_on_the_empty_tab_strip_opens_a_tab();
    //! Inside the bar, only a double click where no tab stands counts.
    void startup_tab_bar_reports_double_clicks_off_its_tabs();
    void tabs_match_posting_controls_height();
    void progress_label_tracks_the_running_post_data();
    void progress_label_tracks_the_running_post();
    void global_cancel_external_tool_data();
    void global_cancel_external_tool();
    void canceled_job_never_starts();
    //! A monitored file whose post fails before any transfer (no compressor)
    //! closes its line in the Auto Posting tab, in both posting engines.
    void auto_post_failing_before_transfer_closes_its_line();
    void global_post_controls_pause_resume_and_cancel_data();
    void global_post_controls_pause_resume_and_cancel();
    //! Queue engine: closing keeps the queue; the window goes only once it is kept.
    void closing_keeps_the_queue_before_the_window_goes();
    void closing_follows_queue_keep_on_close_data();
    void the_stop_button_says_what_stops_data();
    void the_stop_button_says_what_stops();
    void the_stop_dialogs_act_on_what_they_showed_data();
    void the_stop_dialogs_act_on_what_they_showed();
    void post_now_asks_again_when_the_post_sent_changed();
    void closing_follows_queue_keep_on_close();
    void the_queue_drawer_shows_the_queue_that_posts();
    void the_time_left_goes_with_the_transfer_it_is_about();
    void a_queued_post_leaves_its_tab_and_opens_again();
    void a_waiting_queued_post_is_edited_from_its_tab();
    void a_queued_post_edit_keeps_to_what_it_holds();
    void a_tab_closed_while_its_post_info_is_open_is_left_alone();
    void saving_the_config_keeps_the_nfo_default_of_a_queued_post();
    void servers_replaced_while_posting_stay_until_nothing_posts();
    void files_dropped_on_the_queue_become_posts();
    void files_dropped_on_the_window_are_copied_never_moved();
    void post_all_with_a_restored_paused_queue_asks_once_data();
    void post_all_with_a_restored_paused_queue_asks_once();
    void posts_not_restored_come_back_as_a_lot();
    void an_abandoned_lot_keeps_what_a_resume_needs();
    void resume_actions_act_on_the_posts_asked_about();
    void regenerating_an_nzb_keeps_the_post_asked_about();
    void other_instances_queues_are_shown_read_only();
    void a_blocked_post_says_why_and_is_tried_again();
    void a_restored_queue_asks_in_the_drawer_data();
    void a_restored_queue_asks_in_the_drawer();
    void a_restored_queue_comes_before_the_pinned_tab_data();
    void a_restored_queue_comes_before_the_pinned_tab();
    //! A stop signal or the end of the session: Qt then closes the windows,
    //! which must not ask whether to quit while a post is being sent.
    void stop_request_closes_a_posting_window_without_asking();
    void shutdown_waits_for_every_post_data();
    void shutdown_waits_for_every_post();
    void shutdown_requires_new_completed_post_data();
    void shutdown_requires_new_completed_post();
    void shutdown_waits_during_vpn_confirmation_data();
    void shutdown_waits_during_vpn_confirmation();
    void shutdown_waits_for_posts_added_after_completion();
    void shutdown_requires_an_actual_transfer();
    void shutdown_waits_during_input_dialogs_data();
    void shutdown_waits_during_input_dialogs();
    void shutdown_test_command_must_match();
    void shutdown_ignores_requested_cancellation_data();
    void shutdown_ignores_requested_cancellation();
    void shutdown_handles_terminal_connection_loss_data();
    void shutdown_handles_terminal_connection_loss();
    void shutdown_ignores_completion_queued_before_arming_data();
    void shutdown_ignores_completion_queued_before_arming();
    //! Post All sets no flag of its own: a post that finishes while its
    //! overwrite question is open still finds that tab submittable.
    void shutdown_waits_during_post_all_overwrite_data();
    void shutdown_waits_during_post_all_overwrite();
    //! UI changes re-evaluate only an armed shutdown, once per burst.
    void shutdown_rechecks_are_coalesced_and_only_when_armed();
    void par2_dialog_defaults_overrides_and_cancel();
    void par2_dialog_preserves_exact_volume_bytes();
    void par2_dialog_detects_real_gpu();
    void par2_dialog_refuses_gpu_without_opencl();
    void par2_dialog_checks_opencl_data();
    void par2_dialog_checks_opencl();
    void par2_dialog_rechecks_changed_opencl_tool();
    //! Every prefix of a path being typed may be another executable: none is
    //! run until the edit is finished.
    void par2_dialog_runs_a_typed_path_only_once_typing_ends();
    void par2_dialog_multipar_clears_inexact_check_hint();
    void sizing_dialogs_translations_fit_data();
    void sizing_dialogs_translations_fit();
    void rar_limit_value_persists_and_zero_is_rejected();
    void queued_post_keeps_rar_and_par2_settings();
    void queued_post_keeps_rar_and_par2_settings_data();
    void post_all_continues_after_overwrite_declined_and_auto_close();
    //! The log pane must not grow for the life of the process. It is fed from
    //! the posting threads, several lines per article at debug 2, and nothing
    //! used to drop a line ever -- 120 000 of them cost 877 MB.
    void log_pane_stays_within_its_budget();

    //! Trimming happens a slice at a time, not a line at a time, so the pane
    //! is allowed to run over the cap before it is cut back. What must never
    //! happen is that the newest line is the one thrown away.
    void log_pane_keeps_the_newest_lines();

    //! Compression progress in the normal GUI mode is written as repeated
    //! "*" fragments with newline=false. Split it before QTextDocument ever
    //! has to lay out one pathological block.
    void log_pane_bounds_fragments_without_newlines();

    //! readAllStandardOutput() can return a large accumulated chunk at once;
    //! that input must be split before insertion too, not repaired afterwards.
    void log_pane_bounds_one_large_fragment_without_newline();

    //! Splitting must preserve natural line separators and never bisect one
    //! non-BMP character's UTF-16 surrogate pair.
    void log_pane_fragment_splitting_preserves_text_boundaries();

    //! append() takes its whole argument as one block however long it is, so
    //! the newline-terminated path and logError() used to bypass the per-block
    //! cap entirely -- the single very long line the cap exists to split.
    void log_pane_bounds_whole_lines_and_errors();

    //! The pane inserts text, it never renders markup, so a log message
    //! carrying an HTML fragment reaches the user as literal tags -- and the
    //! same string is written verbatim into the log file.
    void log_pane_shows_markup_as_plain_text();

    //! ...so no log call may pass one. Guards the whole family at the source,
    //! which is where "<h3>Start Post #1: ...</h3>" escaped review.
    void no_log_call_passes_html_markup();

    //! Every VPN affordance in the main window must agree with
    //! VpnManager::vpnPlatformSupported(). On a platform with no VPN
    //! integration the user must see nothing about it at all -- not a settings
    //! button offering to install a helper that cannot exist, not a state
    //! label stuck on "disabled", not a per-server column they cannot act on.
    void vpn_affordances_follow_platform_support();
    void a_server_is_added_edited_and_removed_from_the_settings();

    //! Long history details should scroll inside the history panel instead of
    //! changing the top-level window dimensions.
    void history_detail_text_does_not_resize_window();

    //! Save Config must persist the active GUI tab's RAR_MAX checkbox and
    //! PAR2_PCT spinbox, even when PAR2_ARGS is present.
    void save_config_persists_rar_max_and_par2_pct();

    //! Upgrading: a configuration written by an older ngPost must survive a
    //! GUI save, which rewrites the whole file. Losing a user setting on the
    //! first save after an update would be the worst kind of regression.
    void save_config_preserves_an_older_configuration();

    //! `obfuscate` names what to obfuscate, and it is a list. File name
    //! obfuscation was reachable only from the GUI checkbox and saved nowhere,
    //! so it was lost on every restart; the config has to carry it like the
    //! rest. A bare `obfuscate = article`, the only spelling older ngPost
    //! understood, must keep meaning exactly what it used to.
    void obfuscate_config_key_carries_both_kinds();
    void obfuscate_config_key_survives_a_save();

    //! Every new post info / post command key survives a full round trip:
    //! written in a conf, parsed, saved back by saveConfig, parsed again.
    void save_config_round_trips_post_info_keys();

    //! If the atomic replacement cannot be staged, Save Config must leave the
    //! existing file intact instead of truncating it in place.
    void save_config_preserves_existing_file_when_atomic_open_fails();

    //! LOG_IN_FILE wrote to $HOME/ngPost.log -- /ngPost.log with HOME unset --
    //! and, on Windows, to whatever the working directory was.
    void log_in_file_is_written_in_the_config_folder();

    //! A posting tab carries one discreet checkbox; the button that opens the
    //! editor follows it.
    void post_info_row_exposes_a_checkbox_and_its_button();

    //! Picking a model offers exactly the fields it asks for, and what is
    //! typed comes back with its scope.
    void post_info_stays_on_across_tabs_and_posts();
    void post_info_dialog_offers_the_fields_of_the_model();
    //! JSON/XML models use raw lines rather than `label = expression`; their
    //! metadata fields must still be discovered from the complete model.
    void post_info_dialog_offers_the_fields_of_a_json_model();

    //! The model from the configuration is the default: it is marked as such,
    //! selected, and selecting it is not an override.
    //! The preview column is the sheet: known values, blanks for what only
    //! exists after the post, and free text mixed with variables.
    //! The sheet can go somewhere else than the configuration says, per post.
    void post_info_dialog_offers_a_destination();

    void post_info_dialog_previews_every_line();

    //! Lines and fields can be added and removed to compose a model.
    void post_info_dialog_edits_and_saves_a_model();
    void post_info_dialog_preview_follows_the_declared_format();

    void post_info_dialog_marks_the_configured_model_as_default();

    //! A model opened during the session is offered again to the next posts,
    //! and the small cross drops it from the list.
    void post_info_dialog_keeps_the_models_opened_this_session();

    //! Auto posting carries the same choice, once, for its whole run.
    void auto_post_tab_carries_one_post_info_choice();

    //! Regression test for the reported bug: filling in a newly-added
    //! server row and leaving the fields (editingFinished) must persist to
    //! ngPost.conf on its own — the user should never have to find and
    //! click the separate "Save" button just to keep a server they added.
    void settings_are_saved_by_themselves_once_valid();
    void settings_opened_and_closed_change_nothing_even_while_posting();
    void settings_say_when_they_could_not_be_saved();
    void attempts_change_once_the_transfer_is_over();
    void the_poster_comes_from_where_it_is_chosen();
    void the_nfo_choice_of_a_post_stays_its_own();
    void the_settings_take_the_place_of_the_posts();
    //! Drawn dark once for all, they could not be seen after a switch to dark.
    void the_icons_take_the_ink_of_the_theme();
    //! Opening the settings, or posting, is no reason to lose an edit of the file.
    void what_was_not_touched_is_never_written_over();

    //! A posting tab reads top to bottom: what the post produces, the files,
    //! then how they are packed. Each switch sits on the line above the
    //! settings it commands, which is what makes a greyed one legible.
    void posting_tab_lines_are_in_the_new_order();

    //! The Auto Posting tab reads like a posting tab down to its packing line,
    //! then splits by mode: what only Scan uses and what only Monitor uses each
    //! sit in their own box, next to the button they serve.
    void auto_tab_groups_its_controls_by_mode();

    //! While a folder is monitored the Scan box is greyed as a whole, so the
    //! mode that is off reads as off instead of as four broken controls.
    void auto_tab_monitoring_leaves_nothing_to_post_by_hand();

    //! The compression paths, the volume size and the default password are
    //! configuration, not per post choices: they live in one dialog and no
    //! longer in every tab, where each copy overwrote the others.
    void compression_settings_dialog_owns_the_configuration_widgets();

    //! Validating that dialog writes ngPost.conf straight away: a setting typed
    //! in a dialog must not also require finding the Save button.
    void compression_settings_dialog_persists_on_validation();

    //! Reported bug: "Limit RAR Number" and "Keep Archives" could not be
    //! modified any more. They are greyed on purpose — without compression or
    //! PAR2 ngPost builds nothing to limit or to keep — but a greyed control
    //! with no explanation reads as a broken one, so each says what it waits
    //! for. PAR2 itself never waits for the compression.
    void greyed_controls_say_what_they_need();

    //! The archive password greys with the compression but stays ticked. A post
    //! that builds no archive must not announce one in its nzb all the same.
    void uncompressed_post_announces_no_password();

    //! retranslateUi() resets tooltips to the plain .ui text. The requirement
    //! must come back with the new language instead of being silently lost.
    void state_tooltips_survive_a_language_change();

    //! The same setting must not follow two different rules depending on the
    //! tab it is shown in.
    void auto_post_tab_greys_the_same_controls_as_a_posting_tab();

    //! The default password moved out of the head into the dialog; it must
    //! still reach the posting tabs, which is the whole point of it.
    void default_archive_password_still_reaches_the_posting_tabs();

    //! Emptied by auto close after its post, the default Quick Post tab gets the
    //! configured packing back, default password included, not the last post's.
    void default_quick_post_reset_restores_the_configured_packing_data();
    void default_quick_post_reset_restores_the_configured_packing();

    //! Auto Posting chooses its archive password: none, a random one or the
    //! default one, which no longer overrides the other two (AUTO_PASS).
    void auto_posting_chooses_the_archive_password_data();
    void auto_posting_chooses_the_archive_password();
    void auto_posting_password_choice_is_read_from_the_configuration_data();
    void auto_posting_password_choice_is_read_from_the_configuration();
    void auto_posting_password_choice_is_saved_from_any_tab();
    void generated_auto_posts_all_keep_the_password_length();

    //! "Keep the archives" is a default held by the dialog: a new tab starts
    //! with it, and the choice a single post makes must not rewrite it.
    void keep_archives_default_is_owned_by_the_dialog();
    //! Same for the password length: the save the dialog triggers used to read
    //! the tab in front back into ngPost and write its length instead.
    void password_length_default_is_owned_by_the_dialog();

    //! The Auto Posting tab has its own settings: whatever it does, a new or
    //! emptied Quick Post still starts with the configured defaults, and
    //! saving with it in front no longer rewrites PACK.
    void auto_posting_tab_never_changes_new_quick_posts();
    //! Nor does the post in front: a choice made for one post stays with it.
    void quick_post_choices_never_rewrite_the_defaults();
    //! The Auto Posting settings are saved whichever tab is in front and read
    //! back at the next start; a configuration without them starts from PACK.
    void auto_posting_settings_survive_a_restart();
    void auto_pack_is_checked_when_read_data();
    void auto_pack_is_checked_when_read();
    //! A monitored file is packed by the Auto Posting settings alone.
    void monitored_posts_use_the_auto_posting_settings();
    //! The Compression settings choose what a new Quick Post starts with, and
    //! saving them leaves the post in front alone when that did not change.
    void compression_settings_choose_what_new_posts_start_with();

    //! The history columns belong to the user: every one of them answers to the
    //! mouse -- the name column was a Stretch section the header sized itself,
    //! which is why it could not be narrowed -- and a width set by hand is not
    //! undone by the next refresh.
    void history_columns_can_be_resized_by_hand();

    //! A width set by hand is kept for the next run, and the header's "Reset
    //! column widths" gives the columns back to ngPost -- in the settings too,
    //! or the old widths would come back at the next start.
    void history_column_widths_survive_a_restart();

    //! Nothing pinned: ngPost opens on the quick post tab, no title is bold,
    //! and the tab context menu offers the option unticked -- on the three
    //! fixed tabs only. Picking it pins the tab and writes the setting at
    //! once; picking it again on the same tab takes the setting away.
    void startup_tab_is_the_quick_post_until_one_is_pinned();

    //! What was pinned is what opens on the next start, bold and ticked. A
    //! value that no longer points at a fixed tab is ignored rather than
    //! opening on nothing.
    void pinned_startup_tab_opens_on_the_next_start();
    void posting_widget_copies_the_name_and_the_password();
    void pending_clock_icon_adapts_to_dark_mode();
    void copy_feedback_recovers_after_repeated_clicks();
    void auto_post_pending_rows_follow_palette_changes();
    void canceled_job_ignores_queued_file_notifications();
    void post_splitter_log_toggle_button_collapses_and_restores();
    void log_box_auto_opens_on_error_and_persists_state();
    void posting_panes_remain_resizable();
    void log_box_restores_width_after_restart();
    void ui_zoom_control_adjusts_font_and_persists_setting();
    void ui_zoom_is_saved_without_a_log_line();
    //! An icon before the zoom goes through the display modes, light, dark and
    //! the system's, each applied at once, fields too, and kept in the configuration.
    void display_mode_button_sits_before_the_zoom_and_keeps_its_choice();
    //! UI_THEME is read at start, any case; a value that names no mode is
    //! said, and the system's mode stays.
    void display_mode_is_read_from_the_configuration();
    void posting_widget_and_auto_post_auto_scroll_to_active_files();
    void quick_post_list_follows_the_file_in_progress();
    void quick_post_list_scrolls_only_on_the_shown_tab();
    void quick_post_files_are_locked_until_the_post_is_stopped();
    void quick_post_files_stay_locked_once_posted();
    void auto_post_list_follows_the_started_job();

    //! The proxy used to be saved without its key: the next start posted
    //! without it. A file saved that way gets it back.
    void the_protection_level_stands_for_the_options_below_it();
    void a_level_whose_tool_is_missing_says_so();
    void the_colours_of_both_themes_can_be_read();
    void a_post_takes_a_level_and_its_own_obfuscation();
    void the_auto_page_keeps_its_own_level();
    void files_copied_elsewhere_are_pasted_in_a_post();
    void a_post_without_a_name_takes_its_first_files();
    void a_monitored_post_has_the_sheet_the_auto_page_shows();
    void a_setting_is_found_by_its_words_or_its_key();
    void what_is_typed_in_the_settings_outlives_another_change();
    void the_queue_settings_change_only_what_was_changed();
    void a_choice_wins_over_the_file_for_a_key_it_did_not_have();
    void the_history_is_filtered_and_counts_its_successes();
    void a_change_of_theme_comes_to_an_end();
    void the_settings_take_the_theme_and_the_zoom();
    void what_a_lost_connection_does_is_a_setting();
    void what_only_the_file_said_is_in_the_settings();
    void a_field_that_is_not_valid_says_why_and_changes_nothing();
    void the_csv_list_is_never_the_database();
    void the_window_and_its_first_page_are_settings();
    void the_settings_fit_in_the_window_when_zoomed();
    void every_command_edited_in_the_file_counts();
    void a_saved_proxy_is_still_there_at_the_next_start_data();
    void a_saved_proxy_is_still_there_at_the_next_start();
    //! Ticking "delete files once posted" is for the files the Auto Posting tab
    //! posts next, never for the post another tab has under way.
    void deleting_posted_files_spares_the_posts_under_way();
    void a_server_port_stays_a_valid_one();
    //! The extensions and folders let through are those the tab shows.
    void a_new_file_meets_the_filters_the_tab_shows();
    void only_tabs_that_close_have_a_close_button();
    void an_older_history_is_upgraded_only_when_agreed_data();
    void an_older_history_is_upgraded_only_when_agreed();
    void without_room_the_history_upgrade_offers_to_go_on_without_a_backup();
    void the_first_start_asks_for_a_server_and_the_protection();
    void the_welcome_put_off_keeps_what_was_prepared();
    void a_computer_that_has_ngpost_is_not_welcomed();
    void both_themes_can_be_read();
    void whatever_takes_the_keyboard_has_a_name();
    void every_page_fits_a_small_window_in_every_language();

    //! Phase 4 follow-up: a click-driven "delete row" test belongs here but
    //! requires the row's QPushButton to receive a real mouse event;
    //! offscreen QPA + nested-cell widgets do not deliver those reliably.
    //! Refactoring `MainWindow::onDelServer` to take the button as a
    //! parameter (rather than reading `sender()`) would let a test drive
    //! the deletion path in-process. Tracked separately so this binary
    //! stays useful in CI.
};

namespace
{
//! The queue engine adds its "Queue" tab, first in the bar (lot C7a.6, design 154).
int queueTabs()
{
    return qEnvironmentVariable("NGPOST_QUEUE_ENGINE") != QLatin1String("0") ? 1 : 0;
}

//! Where the fixed tabs are: after the queue tab, first in the bar with the
//! queue engine (design 154).
int historyAt()
{
    return queueTabs();
}
int autoAt()
{
    return 1 + queueTabs();
}
int quickAt()
{
    return 2 + queueTabs();
}

//! The queue engine: a queued post's tab back in the bar, as "Open" does.
//! True when there is nothing to open (the historical engine keeps it there).
bool openQueuedTab(MainWindow *window, PostingWidget *post)
{
    QueuePanel *panel = window->queuePanel();
    if (!panel || !post || !post->queuedPostId())
        return true;
    // The table follows the queue a moment later.
    const QList<qint64> wanted{ post->queuedPostId() };
    QDeadlineTimer deadline(5000);
    do {
        panel->selectPosts(wanted);
        if (panel->selectedPostIds() == wanted)
            break;
        QTest::qWait(20);
    } while (!deadline.hasExpired());
    panel->trigger(QueuePanel::Command::Edit);
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    return tabs->indexOf(post) >= 0;
}

//! Opens the dialog of the server at @p row of the settings, or of a new one
//! (-1), and saves it once @p fill typed in it. False when no dialog came, or
//! when it does not let itself be saved.
bool fillServer(MainWindow *window, int row, const std::function<void(ServerEditDialog *)> &fill)
{
    bool saved = false;
    QTimer::singleShot(0, window, [&saved, &fill] {
        auto *dialog = qobject_cast<ServerEditDialog *>(QApplication::activeModalWidget());
        if (!dialog)
            return;
        fill(dialog);
        auto *save = dialog->findChild<QPushButton *>("serverSaveButton");
        saved = save->isEnabled();
        saved ? save->click() : dialog->reject();
    });
    const QString button = row < 0 ? QString("addServerButton")
                                   : QString("serverEditButton_%1").arg(row);
    window->settingsPage()->findChild<QPushButton *>(button)->click();
    return saved;
}

bool addServer(MainWindow *window, const QString &host)
{
    return fillServer(window, -1, [&host](ServerEditDialog *dialog) {
        dialog->findChild<QLineEdit *>("serverHostEdit")->setText(host);
    });
}

bool renameServer(MainWindow *window, const QString &host)
{
    return fillServer(window, 0, [&host](ServerEditDialog *dialog) {
        dialog->findChild<QLineEdit *>("serverHostEdit")->setText(host);
    });
}

//! Removes the server at @p row, the question answered with @p yes.
void removeServer(MainWindow *window, int row, bool yes = true)
{
    QTimer::singleShot(0, window, [yes] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            box->button(yes ? QMessageBox::Yes : QMessageBox::No)->click();
    });
    window->settingsPage()
        ->findChild<QPushButton *>(QString("serverDelButton_%1").arg(row))
        ->click();
}
} // namespace

void TestMainWindow::save_config_preserves_an_older_configuration()
{
    HomeSandbox sandbox;
    const QString confPath = PathHelper::configFilePath();
    const QString root = sandbox.rootPath();
    QVERIFY(QDir().mkpath(root + QStringLiteral("/nzb")));
    {
        QFile conf(confPath);
        QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
        QTextStream s(&conf);
        // A plausible ngPost 5.4.2 configuration, written before this feature
        // existed: none of these keys may be dropped by a save.
        s << "nzbPath = " << root << "/nzb\n"
          << "POST_HISTORY = " << root << "/history.csv\n"
          << "FIELD_SEPARATOR = |\n"
          << "GROUPS = alt.binaries.test,alt.binaries.other\n"
          << "FROM = old@user.local\n"
          << "GROUP_POLICY = EACH_FILE\n"
          << "article_size = 512000\n"
          << "retry = 7\n"
          << "NZB_RM_ACCENTS = true\n"
          << "PREPARE_PACKING = true\n"
          << "TMP_DIR = " << root << "\n"
          << "RAR_PATH = /bin/true\n"
          << "RAR_SIZE = 42\n"
          << "RAR_MAX = 99\n"
          << "PAR2_PCT = 8\n"
          << "LENGTH_NAME = 22\n"
          << "LENGTH_PASS = 15\n"
          << "KEEP_NFO_EXTENSION = true\n"
          << "NZB_POST_CMD = /bin/echo first \"__nzbPath__\"\n"
          << "NZB_POST_CMD = /bin/echo second %1\n"
          << "[server]\n"
          << "host = news.example.invalid\n"
          << "port = 563\n"
          << "ssl = true\n"
          << "user = someone\n"
          << "pass = secret\n"
          << "connection = 8\n"
          << "enabled = true\n";
    }

    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    {
        NgPost ngPost(argc, argv);
        const QString parseErr = ngPost.parseDefaultConfig();
        QVERIFY2(parseErr.isEmpty(), qPrintable(parseErr));
        MainWindow *window = ngPost.mainWindowForTest();
        QVERIFY(window);
        window->init(&ngPost);
        ngPost.saveConfig(); // what the GUI does on "Save"
    }

    QFile saved(confPath);
    QVERIFY(saved.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString content = QString::fromUtf8(saved.readAll());

    // every setting must still be there, with its value
    const QVector<QPair<QString, QString>> expected = {
        { QStringLiteral("FIELD_SEPARATOR"), QStringLiteral("|") },
        { QStringLiteral("GROUP_POLICY"),
          QStringLiteral("EACH_FILE") }, // saved upper case, parsed case insensitively
        { QStringLiteral("article_size"), QStringLiteral("512000") },
        { QStringLiteral("retry"), QStringLiteral("7") },
        { QStringLiteral("RAR_SIZE"), QStringLiteral("42") },
        { QStringLiteral("RAR_MAX"), QStringLiteral("99") },
        { QStringLiteral("PAR2_PCT"), QStringLiteral("8") },
        { QStringLiteral("LENGTH_NAME"), QStringLiteral("22") },
        { QStringLiteral("LENGTH_PASS"), QStringLiteral("15") },
        { QStringLiteral("host"), QStringLiteral("news.example.invalid") },
        { QStringLiteral("connection"), QStringLiteral("8") },
    };
    for (const auto &kv : expected) {
        const QRegularExpression re(QStringLiteral("^\\s*%1\\s*=\\s*%2\\s*$")
                                        .arg(QRegularExpression::escape(kv.first),
                                             QRegularExpression::escape(kv.second)),
                                    QRegularExpression::MultilineOption);
        QVERIFY2(re.match(content).hasMatch(),
                 qPrintable(QStringLiteral("lost after save: %1 = %2").arg(kv.first, kv.second)));
    }

    // the booleans that were on
    QVERIFY2(content.contains(QRegularExpression(QStringLiteral("^NZB_RM_ACCENTS\\s*=\\s*true"),
                                                 QRegularExpression::MultilineOption)),
             "NZB_RM_ACCENTS lost");
    QVERIFY2(content.contains(QRegularExpression(QStringLiteral("^PREPARE_PACKING\\s*=\\s*true"),
                                                 QRegularExpression::MultilineOption)),
             "PREPARE_PACKING lost");
    QVERIFY2(content.contains(QRegularExpression(QStringLiteral("^KEEP_NFO_EXTENSION\\s*=\\s*true"),
                                                 QRegularExpression::MultilineOption)),
             "KEEP_NFO_EXTENSION lost");

    // both post commands, verbatim, %1 included
    QVERIFY2(content.contains(QStringLiteral("NZB_POST_CMD = /bin/echo first \"__nzbPath__\"")),
             qPrintable(QStringLiteral("first NZB_POST_CMD lost:\n%1").arg(content)));
    QVERIFY2(content.contains(QStringLiteral("NZB_POST_CMD = /bin/echo second %1")),
             "second NZB_POST_CMD lost");

    // the history path, and the groups
    QVERIFY2(content.contains(root + QStringLiteral("/history.csv")), "POST_HISTORY lost");
    QVERIFY2(content.contains(QStringLiteral("alt.binaries.other")), "GROUPS lost");
    QVERIFY2(content.contains(QStringLiteral("old@user.local")), "FROM lost");

    // and it must parse back without error
    {
        NgPost reloaded(argc, argv);
        QVERIFY2(reloaded.parseDefaultConfig().isEmpty(), "the saved config does not parse back");
    }
}

void TestMainWindow::save_config_round_trips_post_info_keys()
{
    HomeSandbox sandbox;
    const QString confPath = PathHelper::configFilePath();
    const QString tmplPath = sandbox.rootPath() + QStringLiteral("/sheet.tpl");
    const QString outPattern = QStringLiteral("/data/sheets/__nzbName__.txt");
    {
        QFile conf(confPath);
        QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
        QTextStream s(&conf);
        s << "GROUPS = alt.binaries.test\n"
          << "POST_INFO_TEMPLATE = " << tmplPath << "\n"
          << "POST_INFO_OUTPUT = " << outPattern << "\n"
          << "POST_INFO_ONLY_ON_SUCCESS = false\n"
          << "POST_CMD_TIMEOUT = 120\n"
          << "POST_CMD_FAIL_IS_ERROR = true\n"
          << "POST_CMD_EXPOSE_PASSWORD = true\n"
          << "NZB_UPLOAD_TIMEOUT = 45\n"
          << "PAR2_BLOCK_SIZE = 5242880\n";
    }

    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };

    // 1st pass: parse, then let saveConfig rewrite the whole file
    {
        NgPost ngPost(argc, argv);
        QVERIFY2(ngPost.parseDefaultConfig().isEmpty(), "first parse failed");
        MainWindow *window = ngPost.mainWindowForTest();
        QVERIFY(window);
        window->init(&ngPost);
        ngPost.saveConfig();
    }

    // 2nd pass: what was written must parse back to the same values
    {
        NgPost ngPost(argc, argv);
        QVERIFY2(ngPost.parseDefaultConfig().isEmpty(), "reparse of the saved config failed");
        QCOMPARE(ngPost.postInfoTemplatePath(), QDir::cleanPath(tmplPath));
        QCOMPARE(ngPost.postInfoOutputForTest(), outPattern);
        QCOMPARE(ngPost.postInfoOnlyOnSuccessForTest(), false);
        QCOMPARE(ngPost.postCmdTimeoutSecForTest(), 120);
        QCOMPARE(ngPost.postCmdFailIsErrorForTest(), true);
        QCOMPARE(ngPost.postCmdExposePasswordForTest(), true);
        QCOMPARE(ngPost.nzbUploadTimeoutSecForTest(), 45);
        // Read but never written back, this one used to vanish on the first
        // save, and --check then quietly went back to inferring a slice size.
        QCOMPARE(ngPost.par2BlockSizeForTest(), Q_INT64_C(5242880));
    }
}

void TestMainWindow::log_in_file_is_written_in_the_config_folder()
{
    HomeSandbox sandbox;
    {
        QFile conf(PathHelper::configFilePath());
        QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
        QTextStream(&conf) << "LOG_IN_FILE = true\n"
                           << "[server]\n"
                           << "host = news.example.invalid\n"
                           << "port = 563\n"
                           << "ssl = true\n"
                           << "connection = 1\n"
                           << "enabled = true\n";
    }
    const QString logPath = PathHelper::configDir() + QStringLiteral("/ngPost.log");
    const QString homeLog = QDir(sandbox.rootPath()).filePath(QStringLiteral("ngPost.log"));

    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    {
        NgPost ngPost(argc, argv);
        const QString parseErr = ngPost.parseDefaultConfig();
        QVERIFY2(QFile::exists(logPath),
                 qPrintable(
                     QStringLiteral("no log at %1 (config errors: %2)").arg(logPath, parseErr)));
    }
    QVERIFY2(!QFile::exists(homeLog), qPrintable(homeLog));
    // closed and flushed with ngPost: the start line must have reached the file
    QVERIFY(QFileInfo(logPath).size() > 0);
}

void TestMainWindow::save_config_preserves_existing_file_when_atomic_open_fails()
{
#ifndef Q_OS_UNIX
    QSKIP("This test relies on Unix directory write permissions");
#else
    HomeSandbox sandbox;
    const QString confPath = PathHelper::configFilePath();
    const QByteArray original("GROUPS = alt.binaries.test\n# must survive a failed save\n");
    {
        QFile conf(confPath);
        QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
        QCOMPARE(conf.write(original), qint64(original.size()));
    }

    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QVERIFY2(ngPost.parseDefaultConfig().isEmpty(), "test configuration did not parse");

    const QString configDir = QFileInfo(confPath).absolutePath();
    const QFile::Permissions originalDirPermissions = QFile::permissions(configDir);
    const QFile::Permissions readOnlyDirPermissions = QFileDevice::ReadOwner | QFileDevice::ExeOwner
        | QFileDevice::ReadGroup | QFileDevice::ExeGroup | QFileDevice::ReadOther
        | QFileDevice::ExeOther;
    if (!QFile::setPermissions(configDir, readOnlyDirPermissions))
        QSKIP("Could not make the test configuration directory read-only");

    QFile permissionProbe(configDir + QStringLiteral("/write-probe"));
    if (permissionProbe.open(QIODevice::WriteOnly)) {
        permissionProbe.close();
        permissionProbe.remove();
        QFile::setPermissions(configDir, originalDirPermissions);
        QSKIP("The test process can bypass directory permissions");
    }

    // QSaveFile must create a sibling temporary file before publishing it.
    // QFile opened the writable target directly here and truncated it even
    // though its parent directory was read-only.
    ngPost.saveConfig();
    const bool restored = QFile::setPermissions(configDir, originalDirPermissions);

    QFile saved(confPath);
    const bool opened = saved.open(QIODevice::ReadOnly);
    const QByteArray content = opened ? saved.readAll() : QByteArray();
    QVERIFY2(restored, "Could not restore test directory permissions");
    QVERIFY2(opened, qPrintable(saved.errorString()));
    QCOMPARE(content, original);
#endif
}

void TestMainWindow::post_info_row_exposes_a_checkbox_and_its_button()
{
    HomeSandbox sandbox;
    QVERIFY(QDir().mkpath(sandbox.rootPath() + QStringLiteral("/nzb")));
    const QString tmplPath = sandbox.rootPath() + QStringLiteral("/sheet.tpl");
    {
        QFile tmpl(tmplPath);
        QVERIFY(tmpl.open(QIODevice::WriteOnly));
        tmpl.write("titre =__meta:titre__\ncat =__meta:categorie__\n");
    }
    {
        QFile conf(PathHelper::configFilePath());
        QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
        QTextStream s(&conf);
        s << "GROUPS = alt.binaries.test\n"
          << "nzbPath = " << sandbox.rootPath() << "/nzb\n"
          << "POST_INFO_TEMPLATE = " << tmplPath << "\n";
    }

    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QVERIFY(ngPost.parseDefaultConfig().isEmpty());

    MainWindow *window = ngPost.mainWindowForTest();
    QVERIFY(window);
    window->init(&ngPost);

    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    QVERIFY(tabs);
    QWidget *quickTab = tabs->widget(quickAt());
    QVERIFY(quickTab);

    // One discreet checkbox on the tab, everything else behind a button
    auto *cb = quickTab->findChild<QCheckBox *>(QStringLiteral("postInfoCB"));
    auto *btn = quickTab->findChild<QPushButton *>(QStringLiteral("postInfoButton"));
    QVERIFY2(cb, "the post info checkbox is not on the posting tab");
    QVERIFY(btn);

    // a model is configured, so the box starts ticked and the button is usable
    QVERIFY(cb->isChecked());
    QVERIFY(btn->isEnabled());

    cb->setChecked(false);
    QVERIFY2(!btn->isEnabled(), "the button must follow the checkbox");
    cb->setChecked(true);
    QVERIFY(btn->isEnabled());
}

void TestMainWindow::post_info_stays_on_across_tabs_and_posts()
{
    // The daily case: POST_INFO_TEMPLATE is set once in the configuration, and
    // no box should ever have to be ticked again.
    HomeSandbox sandbox;
    QVERIFY(QDir().mkpath(sandbox.rootPath() + QStringLiteral("/nzb")));
    const QString tmplPath = sandbox.rootPath() + QStringLiteral("/sheet.tpl");
    {
        QFile tmpl(tmplPath);
        QVERIFY(tmpl.open(QIODevice::WriteOnly));
        tmpl.write("titre =__meta:titre__\n");
    }
    {
        QFile conf(PathHelper::configFilePath());
        QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
        QTextStream s(&conf);
        s << "GROUPS = alt.binaries.test\n"
          << "nzbPath = " << sandbox.rootPath() << "/nzb\n"
          << "POST_INFO_TEMPLATE = " << tmplPath << "\n";
    }

    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QVERIFY(ngPost.parseDefaultConfig().isEmpty());

    MainWindow *window = ngPost.mainWindowForTest();
    QVERIFY(window);
    window->init(&ngPost);

    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    QVERIFY(tabs);

    auto boxOf = [](QWidget *tab) {
        return tab ? tab->findChild<QCheckBox *>(QStringLiteral("postInfoCB")) : nullptr;
    };

    // the first tab
    auto *first = boxOf(tabs->widget(quickAt()));
    QVERIFY(first);
    QVERIFY2(first->isChecked(), "a configured model should tick the box on its own");

    // a tab opened later, as one does between two posts
    PostingWidget *second = window->addNewQuickTab();
    QVERIFY(second);
    QVERIFY2(boxOf(second) && boxOf(second)->isChecked(),
             "a tab opened later must start ticked too");

    // Auto Post carries the same default for its whole run
    auto *autoBox = window->findChild<QCheckBox *>(QStringLiteral("autoPostInfoCB"));
    QVERIFY(autoBox);
    QVERIFY(autoBox->isChecked());

    // Emptying a tab to queue the next post clears what described the previous
    // one, but must NOT turn the feature off.
    QVERIFY(QMetaObject::invokeMethod(second, "onClearFilesClicked", Qt::DirectConnection));
    QVERIFY2(boxOf(second)->isChecked(), "clearing the files must not untick the post info box");
}

void TestMainWindow::post_info_dialog_offers_the_fields_of_the_model()
{
    HomeSandbox sandbox;
    const QString tmplPath = sandbox.rootPath() + QStringLiteral("/sheet.tpl");
    {
        QFile tmpl(tmplPath);
        QVERIFY(tmpl.open(QIODevice::WriteOnly));
        tmpl.write("# une note\n"
                   "titre =__meta:titre__\n"
                   "cat =__meta:categorie__\n"
                   "taille =__postSize__\n");
    }

    PostInfoData preview;
    preview.rarName = QStringLiteral("my-archive");
    PostInfoDialog dlg(tmplPath, QString(), QMap<QString, MetaValue>(), QStringList(), preview);

    // The model table is the file: every line of it, comment included, in order.
    auto *model = dlg.findChild<QTableWidget *>(QStringLiteral("postInfoModelTable"));
    QVERIFY(model);
    QCOMPARE(model->rowCount(), 5); // four lines plus the final empty one
    auto *comment = dlg.findChild<QLineEdit *>(QStringLiteral("postInfoModelRaw_0"));
    QVERIFY(comment);
    QCOMPARE(comment->text(), QStringLiteral("# une note"));
    auto *label = dlg.findChild<QLineEdit *>(QStringLiteral("postInfoModelLabel_1"));
    QVERIFY(label);
    QCOMPARE(label->text(), QStringLiteral("titre"));
    auto *expr = dlg.findChild<QLineEdit *>(QStringLiteral("postInfoModelExpr_1"));
    QVERIFY(expr);
    QCOMPARE(expr->text(), QStringLiteral("__meta:titre__"));

    // The values table holds only what the user has to answer: the two metas,
    // never the comment nor the size ngPost works out by itself.
    auto *table = dlg.findChild<QTableWidget *>(QStringLiteral("postInfoFieldsTable"));
    QVERIFY(table);
    QCOMPARE(table->rowCount(), 2);

    auto *firstName = dlg.findChild<QLineEdit *>(QStringLiteral("postInfoFieldName_0"));
    QVERIFY(firstName);
    QCOMPARE(firstName->text(), QStringLiteral("titre"));

    // private by default: publishing in the nzb stays an explicit choice
    auto *firstNzb = dlg.findChild<CheckBoxCenterWidget *>(QStringLiteral("postInfoFieldNzb_0"));
    QVERIFY(firstNzb);
    QVERIFY(!firstNzb->isChecked());

    // and what the user types comes back out, with its scope
    auto *firstValue = dlg.findChild<QLineEdit *>(QStringLiteral("postInfoFieldValue_0"));
    QVERIFY(firstValue);
    firstValue->setText(QStringLiteral("Mercantour"));
    firstNzb->setChecked(true);

    QString duplicate;
    const QMap<QString, MetaValue> meta = dlg.meta(&duplicate);
    QVERIFY(duplicate.isEmpty());
    QCOMPARE(meta.value(QStringLiteral("titre")).value, QStringLiteral("Mercantour"));
    QCOMPARE(meta.value(QStringLiteral("titre")).scope, MetaScope::Nzb);
    QCOMPARE(meta.value(QStringLiteral("categorie")).scope, MetaScope::Local);
}

void TestMainWindow::post_info_dialog_offers_the_fields_of_a_json_model()
{
    HomeSandbox sandbox;
    const QString tmplPath = sandbox.rootPath() + QStringLiteral("/sheet.json");
    {
        QFile tmpl(tmplPath);
        QVERIFY(tmpl.open(QIODevice::WriteOnly));
        tmpl.write("#!json\n"
                   "{\n"
                   "  \"title\": \"__meta:title__\",\n"
                   "  \"details\": {\"genre\": \"__meta:genre__\"}\n"
                   "}\n");
    }

    PostInfoDialog dlg(tmplPath, QString(), QMap<QString, MetaValue>());
    auto *fields = dlg.findChild<QTableWidget *>(QStringLiteral("postInfoFieldsTable"));
    QVERIFY(fields);
    QCOMPARE(fields->rowCount(), 2);

    auto *title = dlg.findChild<QLineEdit *>(QStringLiteral("postInfoFieldName_0"));
    auto *genre = dlg.findChild<QLineEdit *>(QStringLiteral("postInfoFieldName_1"));
    QVERIFY(title);
    QVERIFY(genre);
    QCOMPARE(title->text(), QStringLiteral("title"));
    QCOMPARE(genre->text(), QStringLiteral("genre"));
}

void TestMainWindow::post_info_dialog_offers_a_destination()
{
    HomeSandbox sandbox;
    const QString tmplPath = sandbox.rootPath() + QStringLiteral("/sheet.tpl");
    {
        QFile tmpl(tmplPath);
        QVERIFY(tmpl.open(QIODevice::WriteOnly));
        tmpl.write("titre =__meta:titre__\n");
    }

    PostInfoData preview;
    preview.nzbDir = sandbox.rootPath() + QStringLiteral("/nzb");
    preview.nzbName = QStringLiteral("mon-post");

    const QString configured = QStringLiteral("__nzbDir__/__nzbName__.info.txt");
    PostInfoDialog dlg(tmplPath,
                       QString(),
                       QMap<QString, MetaValue>(),
                       QStringList(),
                       preview,
                       configured);

    auto *out = dlg.findChild<QLineEdit *>(QStringLiteral("postInfoOutput"));
    auto *hint = dlg.findChild<QLabel *>(QStringLiteral("postInfoOutputHint"));
    QVERIFY(out);
    QVERIFY(hint);

    // Empty by default: the post follows the configuration, and the field
    // shows that rather than pretending the post chose it.
    QVERIFY(out->text().isEmpty());
    QCOMPARE(out->placeholderText(), configured);
    QVERIFY(dlg.outputOverride().isEmpty());

    // ...and the hint resolves the configured pattern, so the user sees the
    // actual path instead of the variables.
    QVERIFY2(hint->text().contains(QStringLiteral("mon-post.info.txt")), qPrintable(hint->text()));

    // Typing a destination makes it this post's own.
    const QString mine = sandbox.rootPath() + QStringLiteral("/ailleurs/__nzbName__.json");
    out->setText(mine);
    emit out->textEdited(mine);
    QCOMPARE(dlg.outputOverride(), mine);
    QVERIFY2(hint->text().contains(QStringLiteral("ailleurs")), qPrintable(hint->text()));
    QVERIFY2(hint->text().contains(QStringLiteral("mon-post.json")), qPrintable(hint->text()));

    // Typing back exactly what the configuration says is not an override: the
    // post keeps following it.
    out->setText(configured);
    emit out->textEdited(configured);
    QVERIFY(dlg.outputOverride().isEmpty());

    // A variable ngPost does not know is reported rather than written to.
    out->setText(QStringLiteral("/tmp/__nawak__.txt"));
    emit out->textEdited(QStringLiteral("/tmp/__nawak__.txt"));
    QVERIFY2(hint->text().contains(QStringLiteral("__nawak__")), qPrintable(hint->text()));
}

void TestMainWindow::post_info_dialog_previews_every_line()
{
    HomeSandbox sandbox;
    const QString tmplPath = sandbox.rootPath() + QStringLiteral("/sheet.tpl");
    {
        QFile tmpl(tmplPath);
        QVERIFY(tmpl.open(QIODevice::WriteOnly));
        // a mixed line: free text and a variable on the same line
        tmpl.write("# ignoree\n"
                   "nom =__rarName__\n"
                   "pass =__rarPass__\n"
                   "statut =__status__\n"
                   "commentaire =moi __originalName__ et la suite\n"
                   "titre =__meta:titre__\n");
    }

    PostInfoData preview;
    preview.rarName = QStringLiteral("my-archive");
    preview.rarPass = QStringLiteral("qwerty42");
    preview.originalName = QStringLiteral("rando.mkv");

    PostInfoDialog dlg(tmplPath, QString(), QMap<QString, MetaValue>(), QStringList(), preview);

    // a comment produces nothing
    auto *p0 = dlg.findChild<QLineEdit *>(QStringLiteral("postInfoModelPreview_0"));
    QVERIFY(p0);
    QVERIFY(p0->text().isEmpty());

    // a date is knowable while preparing the post: it previews as today, so
    // the chosen format can be checked before posting
    {
        HomeSandbox dateBox;
        const QString datePath = dateBox.rootPath() + QStringLiteral("/date.tpl");
        QFile dateTmpl(datePath);
        QVERIFY(dateTmpl.open(QIODevice::WriteOnly));
        dateTmpl.write("date =__date:dd/MM/yyyy__\n");
        dateTmpl.close();

        PostInfoDialog dateDlg(datePath, QString(), QMap<QString, MetaValue>());
        auto *dp = dateDlg.findChild<QLineEdit *>(QStringLiteral("postInfoModelPreview_0"));
        QVERIFY(dp);
        QCOMPARE(dp->text(), QDateTime::currentDateTime().toString(QStringLiteral("dd/MM/yyyy")));
    }

    // a value already known while preparing the post is shown as it will be
    auto *p1 = dlg.findChild<QLineEdit *>(QStringLiteral("postInfoModelPreview_1"));
    QVERIFY(p1);
    QCOMPARE(p1->text(), QStringLiteral("my-archive"));

    // the password is rendered like everything else: this column is the sheet,
    // and the sheet will hold it
    auto *p2 = dlg.findChild<QLineEdit *>(QStringLiteral("postInfoModelPreview_2"));
    QVERIFY(p2);
    QCOMPARE(p2->text(), QStringLiteral("qwerty42"));

    // a value that only exists after the post stays blank, and says so
    auto *p3 = dlg.findChild<QLineEdit *>(QStringLiteral("postInfoModelPreview_3"));
    QVERIFY(p3);
    QVERIFY(p3->text().isEmpty());
    QVERIFY(!p3->placeholderText().isEmpty());

    // text and variables mix freely on one line
    auto *p4 = dlg.findChild<QLineEdit *>(QStringLiteral("postInfoModelPreview_4"));
    QVERIFY(p4);
    QCOMPARE(p4->text(), QStringLiteral("moi rando.mkv et la suite"));

    // and typing a value updates the preview of the line that uses it
    auto *value = dlg.findChild<QLineEdit *>(QStringLiteral("postInfoFieldValue_0"));
    QVERIFY(value);
    value->setText(QStringLiteral("Mercantour"));
    emit value->textEdited(QStringLiteral("Mercantour"));
    auto *p5 = dlg.findChild<QLineEdit *>(QStringLiteral("postInfoModelPreview_5"));
    QVERIFY(p5);
    QCOMPARE(p5->text(), QStringLiteral("Mercantour"));
}

void TestMainWindow::post_info_dialog_preview_follows_the_declared_format()
{
    HomeSandbox sandbox;
    const QString tmplPath = sandbox.rootPath() + QStringLiteral("/sheet.tpl");
    {
        QFile tmpl(tmplPath);
        QVERIFY(tmpl.open(QIODevice::WriteOnly));
        tmpl.write("titre =__meta:titre__\n");
    }

    QMap<QString, MetaValue> meta;
    meta.insert(QStringLiteral("titre"), MetaValue(QStringLiteral("un \"titre\" & co")));

    PostInfoDialog dlg(tmplPath, QString(), meta);
    auto *preview = dlg.findChild<QLineEdit *>(QStringLiteral("postInfoModelPreview_0"));
    QVERIFY(preview);
    // plain text: nothing is escaped
    QCOMPARE(preview->text(), QStringLiteral("un \"titre\" & co"));

    // Declaring the format inside the editor must change the preview at once:
    // the column claims to show what the file will hold.
    auto *raw = dlg.findChild<QLineEdit *>(QStringLiteral("postInfoModelRaw_1"));
    QVERIFY2(raw, "the trailing empty line of the model should be editable");
    raw->setText(QStringLiteral("#!xml"));
    emit raw->textEdited(QStringLiteral("#!xml"));

    QCOMPARE(preview->text(), QStringLiteral("un &quot;titre&quot; &amp; co"));
}

void TestMainWindow::post_info_dialog_edits_and_saves_a_model()
{
    HomeSandbox sandbox;
    const QString tmplPath = sandbox.rootPath() + QStringLiteral("/sheet.tpl");
    {
        QFile tmpl(tmplPath);
        QVERIFY(tmpl.open(QIODevice::WriteOnly));
        tmpl.write("# entete\ndate        =__date:yyyy__\ntitre =__meta:titre__\n");
    }

    PostInfoDialog dlg(tmplPath, QString(), QMap<QString, MetaValue>());
    auto *model = dlg.findChild<QTableWidget *>(QStringLiteral("postInfoModelTable"));
    QVERIFY(model);
    QCOMPARE(model->rowCount(), 4); // three lines plus the final empty one

    // adding a field adds both the value row and the line that writes it
    auto *fields = dlg.findChild<QTableWidget *>(QStringLiteral("postInfoFieldsTable"));
    QVERIFY(fields);
    const int fieldsBefore = fields->rowCount();
    auto *addField = dlg.findChild<QPushButton *>(QStringLiteral("postInfoAddFieldButton"));
    QVERIFY(addField);
    addField->click();
    QCOMPARE(fields->rowCount(), fieldsBefore + 1);
    QCOMPARE(model->rowCount(), 5);

    // a line can be dropped from the model
    auto *del = dlg.findChild<QPushButton *>(QStringLiteral("postInfoModelDel_0"));
    QVERIFY(del);
    del->click();
    QCOMPARE(model->rowCount(), 4);
}

void TestMainWindow::post_info_dialog_marks_the_configured_model_as_default()
{
    HomeSandbox sandbox;
    const QString configured = sandbox.rootPath() + QStringLiteral("/default.tpl");
    {
        QFile tmpl(configured);
        QVERIFY(tmpl.open(QIODevice::WriteOnly));
        tmpl.write("titre =__meta:titre__\n");
    }

    PostInfoDialog dlg(configured, QString(), QMap<QString, MetaValue>());
    auto *list = dlg.findChild<QComboBox *>(QStringLiteral("postInfoTemplateList"));
    QVERIFY(list);

    // the configured one comes first, says it is the default, and is selected
    QCOMPARE(list->currentIndex(), 0);
    QVERIFY2(list->itemText(0).contains(QStringLiteral("default")), qPrintable(list->itemText(0)));
    QCOMPARE(list->itemData(0).toString(), configured);

    // and keeping it is NOT an override: the post follows the configuration
    QVERIFY(dlg.templateOverride().isEmpty());
    QVERIFY(!dlg.setAsDefault()); // nothing asked for

    // its fields were offered without having to press anything
    auto *table = dlg.findChild<QTableWidget *>(QStringLiteral("postInfoFieldsTable"));
    QVERIFY(table);
    QCOMPARE(table->rowCount(), 1);

    // ticking the box asks for the selection to become the configured model
    auto *asDefault = dlg.findChild<QCheckBox *>(QStringLiteral("postInfoSetAsDefault"));
    QVERIFY(asDefault);
    asDefault->setChecked(true);
    QVERIFY(dlg.setAsDefault());
}

void TestMainWindow::post_info_dialog_keeps_the_models_opened_this_session()
{
    HomeSandbox sandbox;
    const QString configured = sandbox.rootPath() + QStringLiteral("/default.tpl");
    const QString other = sandbox.rootPath() + QStringLiteral("/baselien.tpl");
    for (const QString &path : { configured, other }) {
        QFile tmpl(path);
        QVERIFY(tmpl.open(QIODevice::WriteOnly));
        tmpl.write("titre =__meta:titre__\n");
    }

    // a model opened during an earlier post is offered again, without browsing
    PostInfoDialog dlg(configured, QString(), QMap<QString, MetaValue>(), QStringList{ other });
    auto *list = dlg.findChild<QComboBox *>(QStringLiteral("postInfoTemplateList"));
    QVERIFY(list);
    QCOMPARE(list->count(), 3); // default, the session one, "Choose a file..."
    QCOMPARE(list->itemData(1).toString(), other);
    QCOMPARE(list->currentIndex(), 0); // the default stays selected

    auto *forget = dlg.findChild<QPushButton *>(QStringLiteral("postInfoForgetButton"));
    QVERIFY(forget);
    QVERIFY(!forget->isEnabled()); // the configured model is not ours to drop

    // selecting it enables the cross, and does not reopen anything
    list->setCurrentIndex(1);
    QCOMPARE(dlg.templateOverride(), other);
    QVERIFY(forget->isEnabled());

    // the cross removes it from the list and falls back on the default
    forget->click();
    QCOMPARE(list->count(), 2);
    QVERIFY(dlg.sessionTemplates().isEmpty());
    QVERIFY(dlg.templateOverride().isEmpty());
    QVERIFY(!forget->isEnabled());
}

void TestMainWindow::auto_post_tab_carries_one_post_info_choice()
{
    HomeSandbox sandbox;
    QVERIFY(QDir().mkpath(sandbox.rootPath() + QStringLiteral("/nzb")));
    const QString tmplPath = sandbox.rootPath() + QStringLiteral("/sheet.tpl");
    {
        QFile tmpl(tmplPath);
        QVERIFY(tmpl.open(QIODevice::WriteOnly));
        tmpl.write("titre =__meta:titre__\n");
    }
    {
        QFile conf(PathHelper::configFilePath());
        QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
        QTextStream s(&conf);
        s << "GROUPS = alt.binaries.test\n"
          << "nzbPath = " << sandbox.rootPath() << "/nzb\n"
          << "POST_INFO_TEMPLATE = " << tmplPath << "\n";
    }

    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QVERIFY(ngPost.parseDefaultConfig().isEmpty());
    MainWindow *window = ngPost.mainWindowForTest();
    QVERIFY(window);
    window->init(&ngPost);

    // the auto posting tab has its own pair, and says the choice is global
    auto *cb = window->findChild<QCheckBox *>(QStringLiteral("autoPostInfoCB"));
    auto *btn = window->findChild<QPushButton *>(QStringLiteral("autoPostInfoButton"));
    QVERIFY2(cb, "the auto post tab has no post info checkbox");
    QVERIFY(btn);
    QVERIFY2(cb->toolTip().contains(QStringLiteral("every post")), qPrintable(cb->toolTip()));

    QVERIFY(cb->isChecked()); // a model is configured
    QVERIFY(!btn->isHidden());
    cb->setChecked(false);
    QVERIFY(btn->isHidden());
}

void TestMainWindow::history_detail_text_does_not_resize_window()
{
    MainWindow window;
    auto *tabs = window.findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    QVERIFY2(tabs, "postTabWidget not found in MainWindow");

    QWidget *historyTab = window.buildHistoryTabForTest();
    tabs->addTab(historyTab, QStringLiteral("History"));
    tabs->setCurrentWidget(historyTab);

    window.resize(900, 600);
    window.show();
    QTest::qWait(50);
    const QSize before = window.size();

    auto *detail = window.findChild<QLabel *>(QStringLiteral("historyDetailInfo"));
    QVERIFY2(detail, "historyDetailInfo not found");

    QString rows;
    for (int i = 0; i < 200; ++i) {
        rows += QStringLiteral("<tr><td>file_%1_with_a_long_name.bin</td>"
                               "<td align='right'>4 MB</td>"
                               "<td align='center'>posted</td></tr>")
                    .arg(i);
    }
    detail->setText(QStringLiteral("<table>%1</table>").arg(rows));
    QApplication::processEvents();

    QCOMPARE(window.size(), before);
}

namespace
{
//! The choices of the Preparation page, in their order.
constexpr int kNoArchive = 0;
constexpr int kNamedArchive = 1;
constexpr int kRandomArchive = 2;
constexpr int kNoPassword = 0;
constexpr int kRandomPassword = 1;
constexpr int kFixedPassword = 2;

//! The Preparation page of the settings, every field as ngPost holds it.
PackingSettings &packingSettings(const MainWindow *window)
{
    auto *page = window->settingsPage()->findChild<PackingSettings *>();
    page->load();
    return *page;
}

//! What leaving the settings does: every field taken, then written.
void takePacking(NgPost &ngPost, PackingSettings &page)
{
    page.commit();
    ngPost.saveConfig();
}

//! \a choice picked in \a box by the user.
void pick(QComboBox *box, int choice)
{
    box->setCurrentIndex(choice);
    emit box->activated(choice);
}
} // namespace

void TestMainWindow::save_config_persists_rar_max_and_par2_pct()
{
    HomeSandbox sandbox;
    const QString confPath = PathHelper::configFilePath();
    {
        QFile conf(confPath);
        QVERIFY2(conf.open(QIODevice::WriteOnly | QIODevice::Text),
                 qPrintable(QStringLiteral("Could not write test config: %1").arg(confPath)));
        QTextStream s(&conf);
        s << "GROUPS = alt.binaries.test\n"
          << "TMP_DIR = " << sandbox.rootPath() << "\n"
          << "RAR_PATH = /bin/true\n"
          << "RAR_MAX = 99\n"
          << "PAR2_PCT = 8\n"
          << "PAR2_ARGS = -s1M --auto-slice-size -r1n*0.6 -m2048M --progress stdout -q\n";
    }

    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const QString parseError = ngPost.parseDefaultConfig();
    QVERIFY2(parseError.isEmpty(), qPrintable(parseError));

    MainWindow *window = ngPost.mainWindowForTest();
    QVERIFY2(window, "NgPost did not create a GUI MainWindow for the test");
    window->init(&ngPost);

    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    QVERIFY2(tabs, "postTabWidget not found");
    tabs->setCurrentIndex(historyAt());
    QWidget *quickTab = tabs->widget(quickAt());
    QVERIFY(quickTab);

    auto *redundancy = quickTab->findChild<QSpinBox *>(QStringLiteral("redundancySB"));
    auto *compress = quickTab->findChild<QCheckBox *>(QStringLiteral("compressCB"));
    auto *par2 = quickTab->findChild<QCheckBox *>(QStringLiteral("par2CB"));
    QVERIFY2(redundancy, "redundancySB not found on Quick tab");
    QVERIFY(compress);
    QVERIFY(par2);

    // The redundancy percentage follows PAR2 alone: PAR2 does not need the
    // compression of this post (see greyed_controls_say_what_they_need).
    compress->setChecked(false);
    par2->setChecked(false);
    QVERIFY(!redundancy->isEnabled());

    par2->setChecked(true);
    QVERIFY(redundancy->isEnabled());

    compress->setChecked(true);
    QVERIFY(redundancy->isEnabled());

    // The volume limit is a configuration value now: it is set in the settings. Per-post PAR2 overrides never replace the default.
    {
        PackingSettings &dlg = packingSettings(window);
        auto *rarMax = dlg.findChild<QCheckBox *>(QStringLiteral("rarMaxCB"));
        QVERIFY2(rarMax, "rarMaxCB not found in the settings");
        QVERIFY2(rarMax->isChecked(), "the dialog did not load RAR_MAX from the config");
        rarMax->setChecked(false);
        takePacking(ngPost, dlg);
    }
    redundancy->setValue(17);
    window->takeSettings();
    ngPost.saveConfig();

    QFile saved(confPath);
    QVERIFY(saved.open(QIODevice::ReadOnly | QIODevice::Text));
    QString content = QString::fromUtf8(saved.readAll());
    QVERIFY2(content.contains(QStringLiteral("\n#RAR_MAX = 99\n")), qPrintable(content));
    QVERIFY2(content.contains(QStringLiteral("\nPAR2_PCT = 8\n")), qPrintable(content));

    saved.close();
    {
        PackingSettings &dlg = packingSettings(window);
        auto *rarMax = dlg.findChild<QCheckBox *>(QStringLiteral("rarMaxCB"));
        QVERIFY(rarMax);
        QVERIFY2(!rarMax->isChecked(), "the dialog did not reload the state it just wrote");
        rarMax->setChecked(true);
        takePacking(ngPost, dlg);
    }
    redundancy->setValue(23);
    window->takeSettings();
    ngPost.saveConfig();

    QVERIFY(saved.open(QIODevice::ReadOnly | QIODevice::Text));
    content = QString::fromUtf8(saved.readAll());
    QVERIFY2(content.contains(QStringLiteral("\nRAR_MAX = 99\n")), qPrintable(content));
    QVERIFY2(!content.contains(QStringLiteral("\n#RAR_MAX = 99\n")), qPrintable(content));
    QVERIFY2(content.contains(QStringLiteral("\nPAR2_PCT = 8\n")), qPrintable(content));
}

namespace
{

//! Boots an NgPost on a sandboxed HOME with the given configuration and returns
//! its initialised MainWindow. Every test below needs the same six lines.
//! Clicks the stop of every post. With the queue engine it asks what to
//! stop (D11, lot C7a.5): answered "clear the queue", confirmed, which is what
//! it always did. A no-op wrapper otherwise.
//! Under the queue engine a sent post's tab goes once its post leaves the queue
//! (MainWindow::_settleTabOutOfBar): gone, it has finished.
bool postingFinished(const QPointer<PostingWidget> &post)
{
    return !post || post->isPostingFinished();
}

void clickStopAll(QPushButton *stop)
{
    QTimer answer;
    QObject::connect(&answer, &QTimer::timeout, stop, [] {
        for (QWidget *widget : QApplication::topLevelWidgets()) {
            auto *box = qobject_cast<QMessageBox *>(widget);
            if (!box || !box->isVisible()
                || (box->objectName() != QLatin1String("queueStopBox")
                    && box->objectName() != QLatin1String("queueStopClearBox")))
                continue;
            for (QAbstractButton *button : box->buttons())
                if (button->objectName() == QLatin1String("clear")) {
                    button->click();
                    return;
                }
        }
    });
    answer.start(5);
    stop->click();
    answer.stop();
}

MainWindow *bootWindow(NgPost &ngPost, const QString &confBody, QString *error)
{
    const QString confPath = PathHelper::configFilePath();
    {
        QFile conf(confPath);
        if (!conf.open(QIODevice::WriteOnly | QIODevice::Text)) {
            *error = QStringLiteral("Could not write test config: %1").arg(confPath);
            return nullptr;
        }
        QTextStream s(&conf);
        s << confBody;
    }

    *error = ngPost.parseDefaultConfig();
    if (!error->isEmpty())
        return nullptr;

    // Compare the parsed command with the fixture before any test can arm it.
    // The test build also refuses execution unless this check succeeded.
    for (const QString &line : confBody.split('\n')) {
        if (line.startsWith("SHUTDOWN_CMD = ")) {
            const QString expected = line.mid(QString("SHUTDOWN_CMD = ").size());
            const QString helper = QString("\"%1\" --ngpost-test-shutdown ")
                                       .arg(QCoreApplication::applicationFilePath());
            if (!expected.startsWith(helper) || !ngPost.allowShutdownCommandForTest(expected)) {
                *error = "The harmless test shutdown command was not applied";
                return nullptr;
            }
        }
    }

    MainWindow *window = ngPost.mainWindowForTest();
    if (!window) {
        *error = QStringLiteral("NgPost did not create a GUI MainWindow for the test");
        return nullptr;
    }
    window->init(&ngPost);
    return window;
}

//! objectName of the layout or of the widget held by one item of a box layout,
//! so a test can state the order of the lines rather than their contents.
QString itemName(QLayoutItem *item)
{
    if (!item)
        return QString();
    if (QLayout *l = item->layout())
        return l->objectName();
    if (QWidget *w = item->widget())
        return w->objectName();
    return QStringLiteral("<spacer>");
}

// The rows of the Auto Post page's two lists.
enum AutoArchive {
    kAutoRandomName,
    kAutoFileName,
    kAutoNoArchive
};
enum AutoPar2 {
    kAutoGeneralRate,
    kAutoOwnRate,
    kAutoNoPar2
};

QComboBox *autoArchive(QWidget *autoTab)
{
    return autoTab->findChild<QComboBox *>("archiveModeCB");
}

QComboBox *autoPar2(QWidget *autoTab)
{
    return autoTab->findChild<QComboBox *>("par2ModeCB");
}

// "Close all tabs", as the menu of the drafts shows it when opened.
QAction *closeAllAction(MainWindow *window)
{
    emit window->findChild<QPushButton *>("draftsMenuButton")->menu()->aboutToShow();
    return window->findChild<QAction *>("closeAllTabsAction");
}

} // namespace

void TestMainWindow::manual_update_popup_opens_the_release_page_data()
{
    QTest::addColumn<bool>("appimage");
    QTest::addColumn<QString>("tag");
    QTest::newRow("source-stable") << false << QString("v5.6");
    QTest::newRow("appimage-stable") << true << QString("v5.6");
    QTest::newRow("appimage-unstable") << true << QString("v5.6-unstable.20260923.200.abcdef0");
}

void TestMainWindow::manual_update_popup_opens_the_release_page()
{
    QFETCH(bool, appimage);
    QFETCH(QString, tag);
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nCHECK_FOR_UPDATES = false\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    const auto previous = qgetenv("APPIMAGE");
    const auto restoreEnvironment = qScopeGuard([previous] {
        if (previous.isNull())
            qunsetenv("APPIMAGE");
        else
            qputenv("APPIMAGE", previous);
    });
    if (appimage)
        qputenv("APPIMAGE", "/tmp/ngPost.AppImage");
    else
        qunsetenv("APPIMAGE");
    QVERIFY(!ngPost.updateChecker()->canInstallAutomatically());
    UpdateLinkReceiver receiver;
    QDesktopServices::setUrlHandler("https", &receiver, "open");
    const auto restoreHandler = qScopeGuard([] { QDesktopServices::unsetUrlHandler("https"); });

    // Answers each update popup once, with its main button or "Later".
    int popups = 0;
    bool acceptPopup = true, otherPopup = false;
    QString popupHeader, popupButton;
    QTimer answerPopup;
    connect(&answerPopup, &QTimer::timeout, window, [&] {
        QWidget *modal = QApplication::activeModalWidget();
        if (auto *box = qobject_cast<QMessageBox *>(modal)) {
            otherPopup = true;
            box->reject();
            return;
        }
        auto *dialog = qobject_cast<QDialog *>(modal);
        if (!dialog || dialog->objectName() != "updateDialog"
            || dialog->property("answered").toBool())
            return;
        dialog->setProperty("answered", true);
        ++popups;
        auto *header = dialog->findChild<QLabel *>("updateHeader");
        popupHeader = header ? header->text() : QString();
        auto *buttons = dialog->findChild<QDialogButtonBox *>();
        QPushButton *main = nullptr;
        for (QAbstractButton *button : buttons ? buttons->buttons() : QList<QAbstractButton *>())
            if (buttons->buttonRole(button) == QDialogButtonBox::AcceptRole)
                main = qobject_cast<QPushButton *>(button);
        popupButton = main ? main->text() : QString();
        if (acceptPopup && main)
            main->click();
        else
            dialog->reject();
    });
    answerPopup.start(10);

    // The first announcement of the day: the popup, whose button opens the
    // release page since this installation cannot replace itself.
    const QUrl release("https://github.com/Hydro74000/ngPost/releases/tag/" + tag);
    window->onNewVersionAvailable(tag, "notes", release);
    QCOMPARE(popups, 1);
    QVERIFY(popupHeader.contains(tag));
    QCOMPARE(popupButton, QString("Open Release Page"));
    QCOMPARE(receiver.url, release);

    auto *label = window->statusBar()->findChild<QLabel *>("updateAvailableLabel");
    QVERIFY(label);
    QVERIFY(label->text().contains(tag));
    QVERIFY(label->text().contains("color: #ff5252"));
    QVERIFY(!label->openExternalLinks());
    window->show();
    QCoreApplication::processEvents();
    // The zoom control stays the rightmost item, the link somewhere on its left.
    auto *zoom = window->statusBar()->findChild<QToolButton *>("zoomBtn");
    QVERIFY(zoom);
    QVERIFY2(label->geometry().right() < zoom->geometry().left(),
             qPrintable(QString("link %1..%2, zoom from %3")
                            .arg(label->geometry().left())
                            .arg(label->geometry().right())
                            .arg(zoom->geometry().left())));

    // A later check the same day updates the status item, without a popup
    // and without accumulating labels.
    const QString nextTag = tag + ".1";
    const QUrl nextRelease("https://github.com/Hydro74000/ngPost/releases/tag/" + nextTag);
    window->onNewVersionAvailable(nextTag, "", nextRelease);
    QCOMPARE(popups, 1);
    QCOMPARE(window->statusBar()->findChildren<QLabel *>("updateAvailableLabel").size(), 1);
    QVERIFY(label->text().contains(nextTag));

    // The link reopens the popup, of the release it names; "Later" opens nothing.
    receiver.url.clear();
    acceptPopup = false;
    QTest::mouseClick(label, Qt::LeftButton, Qt::NoModifier, label->rect().center());
    QCOMPARE(popups, 2);
    QVERIFY(popupHeader.contains(nextTag));
    QVERIFY(receiver.url.isEmpty());
    // And again, this time to the release page.
    acceptPopup = true;
    QTest::mouseClick(label, Qt::LeftButton, Qt::NoModifier, label->rect().center());
    QCOMPARE(popups, 3);
    QCOMPARE(receiver.url, nextRelease);
    QVERIFY(!otherPopup);
}

void TestMainWindow::posting_tab_lines_are_in_the_new_order()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost, QStringLiteral("GROUPS = alt.binaries.test\n"), &err);
    QVERIFY2(window, qPrintable(err));

    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    QVERIFY2(tabs, "postTabWidget not found");
    QWidget *quickTab = tabs->widget(quickAt());
    QVERIFY(quickTab);

    auto *column = quickTab->findChild<QVBoxLayout *>(QStringLiteral("verticalLayout"));
    QVERIFY2(column, "verticalLayout not found on the quick tab");

    QStringList order;
    for (int i = 0; i < column->count(); ++i)
        order << itemName(column->itemAt(i));

    const QStringList expected{
        QStringLiteral("filesStack"), // where to drop files, then their list
        QStringLiteral("recipeCard"), // how this post is protected
        QStringLiteral("postLayout"), // its NZB, and the button that posts it
    };
    QCOMPARE(order, expected);

    // The configuration widgets left the tab for the dialog; a leftover copy
    // here would silently overwrite what the dialog wrote.
    QVERIFY(!quickTab->findChild<QLineEdit *>(QStringLiteral("compressPathEdit")));
    QVERIFY(!quickTab->findChild<QLineEdit *>(QStringLiteral("rarEdit")));
    QVERIFY(!quickTab->findChild<QLineEdit *>(QStringLiteral("rarSizeEdit")));

    // The check box labels the field it commands, so there is no separate label.
    QVERIFY(!quickTab->findChild<QLabel *>(QStringLiteral("compressNameLbl")));
    auto *compressBox = quickTab->findChild<QCheckBox *>(QStringLiteral("compressCB"));
    QVERIFY(compressBox);
    QVERIFY(compressBox->text().contains(QStringLiteral("archive name")));

    // The volume limit followed the volume size into the dialog.
    QVERIFY(!quickTab->findChild<QCheckBox *>(QStringLiteral("rarMaxCB")));
}

void TestMainWindow::auto_tab_groups_its_controls_by_mode()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost, QStringLiteral("GROUPS = alt.binaries.test\n"), &err);
    QVERIFY2(window, qPrintable(err));
    AutoPostWidget *autoTab = window->autoWidget();
    QVERIFY(autoTab);

    auto *column = autoTab->findChild<QVBoxLayout *>(QStringLiteral("verticalLayout"));
    QVERIFY2(column, "verticalLayout not found on the auto tab");

    QStringList order;
    for (int i = 0; i < column->count(); ++i)
        order << itemName(column->itemAt(i));

    const QStringList expected{
        QStringLiteral("headerLayout"),  // the page, and whether it monitors
        QStringLiteral("autoDirLayout"), // the folder both modes share
        QStringLiteral("filesList"),
        QStringLiteral("scanBox"),     // its files, posted by hand
        QStringLiteral("recipeCard"),  // how each post is protected
        QStringLiteral("lockedLabel"), // why that is frozen while it monitors
        QStringLiteral("monitorCard"), // what the monitoring takes
    };
    QCOMPARE(order, expected);

    const auto isIn = [autoTab](const char *box, const char *name) {
        const auto *card = autoTab->findChild<QWidget *>(QString::fromLatin1(box));
        const auto *widget = autoTab->findChild<QWidget *>(QString::fromLatin1(name));
        return card && widget && card->isAncestorOf(widget);
    };
    for (const char *name : { "latestFilesFirstCB", "startJobsCB", "postButton" })
        QVERIFY2(isIn("scanBox", name), name);
    for (const char *name : { "archiveModeCB", "passModeCB", "par2ModeCB", "keepRarCB" })
        QVERIFY2(isIn("recipeCard", name), name);
    // What every post of the folder gets, in either mode, is said there as well.
    for (const char *name : { "extensionFilterEdit",
                              "dirAllowedCB",
                              "delFilesCB",
                              "copyNfoCB",
                              "autoPostInfoCB",
                              "autoPostInfoButton" })
        QVERIFY2(isIn("monitorCard", name), name);
}

void TestMainWindow::auto_tab_monitoring_leaves_nothing_to_post_by_hand()
{
    HomeSandbox sandbox;
    // Before ngPost: its destructor stops the monitoring before the folder goes.
    QTemporaryDir watched;
    QVERIFY(watched.isValid());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost, QStringLiteral("GROUPS = alt.binaries.test\n"), &err);
    QVERIFY2(window, qPrintable(err));
    AutoPostWidget *autoTab = window->autoWidget();
    QVERIFY(autoTab);

    auto *scanBox = autoTab->findChild<QWidget *>(QStringLiteral("scanBox"));
    auto *generate = autoTab->findChild<QPushButton *>(QStringLiteral("postButton"));
    auto *monitor = autoTab->findChild<QPushButton *>(QStringLiteral("monitorButton"));
    auto *addFolder = autoTab->findChild<QPushButton *>(
        QStringLiteral("addMonitoringFolderButton"));
    QVERIFY(scanBox && generate && monitor && addFolder);

    // Monitoring through the GUI needs compression and a readable folder.
    autoTab->findChild<QLineEdit *>(QStringLiteral("autoDirEdit"))->setText(watched.path());
    // Without an archive: not started, and said beside the choice to change.
    autoArchive(autoTab)->setCurrentIndex(kAutoNoArchive);
    monitor->click();
    QCOMPARE(monitor->text(), AutoPostWidget::tr("Monitor this folder"));
    const auto *note = autoTab->findChild<QLabel *>("autoRulesNote");
    QVERIFY(note && note->isVisibleTo(autoTab) && note->text().contains("Without an archive"));
    autoArchive(autoTab)->setCurrentIndex(kAutoRandomName);
    QVERIFY(!scanBox->isHidden());
    QVERIFY(addFolder->isHidden()); // one more folder, once one is monitored

    monitor->click();
    QCOMPARE(monitor->text(), AutoPostWidget::tr("Stop Monitoring"));
    QVERIFY2(scanBox->isHidden(), "nothing is posted by hand while monitoring");
    QVERIFY(!addFolder->isHidden() && addFolder->isEnabled());

    // A language change reloads the .ui texts and the packing rules: the button
    // must still say what it does, and the frozen options must stay frozen.
    autoTab->retranslate();
    QCOMPARE(monitor->text(), AutoPostWidget::tr("Stop Monitoring"));
    for (const char *name :
         { "archiveModeCB", "nameLengthSB", "passModeCB", "keepRarCB", "par2ModeCB" }) {
        QWidget *frozen = autoTab->findChild<QWidget *>(QString::fromLatin1(name));
        QVERIFY2(frozen && !frozen->isEnabled(), name);
    }

    monitor->click();
    QCOMPARE(monitor->text(), AutoPostWidget::tr("Monitor this folder"));
    QVERIFY(!scanBox->isHidden() && generate->isEnabled());
    QVERIFY(addFolder->isHidden());
}

//! A new server starts encrypted, on its port, and is refused without a host;
//! its card then says what it is, and each one has its own buttons.
void TestMainWindow::a_server_is_added_edited_and_removed_from_the_settings()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    auto *page = window->settingsPage();
    const auto saved = savedConfiguration;
    window->showSettings(true);
    page->showPage(SettingsPage::Page::Servers);
    QVERIFY(page->findChild<QLabel *>("noServerLabel")->isVisibleTo(window));

    QVERIFY(!fillServer(window, -1, [](ServerEditDialog *dialog) {
        QCOMPARE(dialog->findChild<QSpinBox *>("serverPortSB")->value(), 563);
        QVERIFY(dialog->findChild<QCheckBox *>("serverSslCB")->isChecked());
        dialog->findChild<QLineEdit *>("serverHostEdit")->setText("  ");
    }));
    QCOMPARE(ngPost.nntpServerCountForTest(), 0);

    QVERIFY(addServer(window, " one.example "));
    QVERIFY(addServer(window, "two.example"));
    QVERIFY(!page->findChild<QLabel *>("noServerLabel")->isVisibleTo(window));
    QCOMPARE(page->findChild<QLabel *>("serverHostLabel_0")->text(), QString("one.example"));
    QVERIFY(saved().contains("\nhost = one.example\n"));
    QVERIFY(saved().contains("\nhost = two.example\n"));

    QVERIFY(fillServer(window, 1, [](ServerEditDialog *dialog) {
        QCOMPARE(dialog->findChild<QLineEdit *>("serverHostEdit")->text(), QString("two.example"));
        // Read back without the spaces, and never on the plain port with SSL.
        dialog->findChild<QLineEdit *>("serverUserEdit")->setText(" bob ");
        dialog->findChild<QLineEdit *>("serverPassEdit")->setText("not a secret ");
        dialog->findChild<QSpinBox *>("serverPortSB")->setValue(119);
        dialog->findChild<QCheckBox *>("serverUseVpnCB")->setChecked(true);
        dialog->findChild<QCheckBox *>("serverNzbCheckCB")->setChecked(true);
    }));
    QVERIFY(page->findChild<QLabel *>("serverSummaryLabel_1")->text().contains("bob"));
    QVERIFY(ngPost.nntpServersForTest().at(1)->auth);
    QVERIFY(ngPost.nntpServersForTest().at(1)->useVpn);
    QVERIFY(ngPost.nntpServerChecksNzbForTest(1));
    QVERIFY(!ngPost.nntpServersForTest().at(0)->useVpn);
    QVERIFY(saved().contains("\nuser = bob\n"));
    QVERIFY(saved().contains("\npass = not a secret\n"));
    QCOMPARE(ngPost.nntpServersForTest().at(1)->pass, std::string("not a secret"));
    QCOMPARE(int(ngPost.nntpServersForTest().at(1)->port), 563);

    page->findChild<QCheckBox *>("serverEnabledCB_1")->click();
    QVERIFY(!ngPost.nntpServersForTest().at(1)->enabled);
    QVERIFY(saved().contains("\nenabled = false\n"));

    removeServer(window, 0, false);
    QCOMPARE(ngPost.nntpServerCountForTest(), 2);
    removeServer(window, 0);
    QCOMPARE(ngPost.nntpServerCountForTest(), 1);
    QCOMPARE(ngPost.nntpServerHostForTest(0), QString("two.example"));
    QVERIFY(!saved().contains("one.example"));
}

//! A change is written by itself, several at once; the page then says so.
void TestMainWindow::settings_are_saved_by_themselves_once_valid()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    ngPost.saveConfig();
    const QString before = savedConfiguration();
    auto *page = window->settingsPage();
    window->showSettings(true);
    page->showPage(SettingsPage::Page::Servers);
    auto *status = page->findChild<QLabel *>("settingsStatus");
    // At rest: what is there is saved. In between, only when it takes effect.
    const QString saved = status->text();
    const QString scope = saved.section(' ', 1);
    QVERIFY2(saved.startsWith("Saved. ") && !scope.isEmpty(), qPrintable(saved));

    QSignalSpy writes(&ngPost, &NgPost::configSaved);
    page->findChild<QSpinBox *>("threadSB")->setValue(7);
    page->findChild<QSpinBox *>("nbRetrySB")->setValue(9);
    page->findChild<QCheckBox *>("obfuscateFileNameCB")->click();
    page->findChild<QCheckBox *>("nzbCopyNfoCB")->click();
    QCOMPARE(savedConfiguration(), before);
    QCOMPARE(status->text(), scope); // not said before it is true
    QTRY_COMPARE_WITH_TIMEOUT(writes.size(), 1, 3000);
    QCOMPARE(status->text(), saved);
    for (const char *line : { "\nthread  =  7\n",
                              "\nretry = 9\n",
                              "\nobfuscate = filename\n",
                              "\nNZB_COPY_NFO = true\n" })
        QVERIFY2(savedConfiguration().contains(line), line);

    // Back to what it was: a change too. The same value again: none.
    page->findChild<QCheckBox *>("nzbCopyNfoCB")->click();
    QCOMPARE(status->text(), scope); // this one is not saved yet
    QTRY_COMPARE_WITH_TIMEOUT(writes.size(), 2, 3000);
    QVERIFY(savedConfiguration().contains("\n#NZB_COPY_NFO = true\n"));
    page->findChild<QPlainTextEdit *>("groupsEdit")->setPlainText("alt.binaries.test ,");
    QCOMPARE(status->text(), scope); // typed, not taken yet
    page->showSaved(true);           // another setting, meanwhile
    QCOMPARE(status->text(), scope);
    page->commit(); // the same group
    page->showSaved(true);
    QVERIFY(status->text() != scope);
    auto *attempts = page->findChild<QSpinBox *>("nbRetrySB")->findChild<QLineEdit *>();
    attempts->selectAll();
    QTest::keyClicks(attempts, "9"); // as it was, being typed
    QCOMPARE(status->text(), scope);
    attempts->selectAll();
    QTest::keyClicks(attempts, "1"); // of 12, maybe
    page->showSaved(true);
    QCOMPARE(status->text(), scope);
    QTest::keyClick(attempts, Qt::Key_Backspace);
    QTest::keyClicks(attempts, "9");
    page->findChild<QSpinBox *>("threadSB")->setValue(7);
    QTest::qWait(400);
    QCOMPARE(writes.size(), 2);
}

//! The settings opened, every page seen, and closed: not a byte of the file
//! changes, its values out of the usual ranges included, a post under way or not.
void TestMainWindow::settings_opened_and_closed_change_nothing_even_while_posting()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const QString root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.one,alt.two\nGROUP_POLICY = EACH_POST\n"
                                      "FROM = Some One &lt;me@here.com&gt;\nGEN_FROM = true\n"
                                      "thread = 64\nretry = 20\narticle_size = 99000\n"
                                      "nzbPath = %1/./\nobfuscate = article\n"
                                      "KEEP_NFO_EXTENSION = true\nNZB_COPY_NFO = true\n"
                                      "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                      "pass = without-a-user\nconnection = 1\nnzbCheck = true\n")
                                  .arg(root)
                                  .arg(mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    ngPost.saveConfig();
    const QString before = savedConfiguration();
    QVERIFY(before.contains("\nthread  =  64\n"));
    QSignalSpy writes(&ngPost, &NgPost::configSaved);
    const auto visit = [window] {
        window->showSettings(true);
        auto *nav = window->settingsPage()->findChild<QListWidget *>("settingsNav");
        for (int row = 0; row < nav->count(); ++row)
            nav->setCurrentRow(row);
        window->takeSettings();
        window->showSettings(false);
    };
    visit();
    QTest::qWait(400);
    QCOMPARE(writes.size(), 0);

    QFile file(root + "/sent.bin");
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(QByteArray(2 * 1024 * 1024, 's'));
    file.close();
    auto *post = window->addNewQuickTab();
    post->addPath(file.fileName(), 0);
    post->postFiles(true);
    QTRY_VERIFY_WITH_TIMEOUT(!mock.receivedArticles().isEmpty(), 20000);
    visit();
    QTest::qWait(400);
    QCOMPARE(writes.size(), 0);
    QVERIFY(ngPost.hasPostingJobs());
    ngPost.saveConfig();
    QCOMPARE(savedConfiguration(), before);
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs(), 60000);
}

void TestMainWindow::settings_say_when_they_could_not_be_saved()
{
#ifndef Q_OS_WIN
    if (geteuid() == 0)
        QSKIP("root writes anywhere");
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    ngPost.saveConfig();
    const QString before = savedConfiguration();
    const QString folder = QFileInfo(PathHelper::configFilePath()).absolutePath();
    const auto rights = QFile::permissions(folder);
    const auto writable = qScopeGuard([&] { QFile::setPermissions(folder, rights); });
    QVERIFY(QFile::setPermissions(folder, QFileDevice::ReadOwner | QFileDevice::ExeOwner));

    auto *page = window->settingsPage();
    window->showSettings(true);
    auto *status = page->findChild<QLabel *>("settingsStatus");
    page->findChild<QCheckBox *>("autoCloseCB")->click();
    QTRY_VERIFY_WITH_TIMEOUT(status->text().contains("could not be written"), 3000);
    QCOMPARE(savedConfiguration(), before);
    page->showPage(SettingsPage::Page::Preparation); // said there too
    QVERIFY(status->text().contains("could not be written"));
    // Written later, with the next change: the first one is there too.
    QVERIFY(QFile::setPermissions(folder, rights));
    page->findChild<QSpinBox *>("threadSB")->setValue(5);
    QTRY_VERIFY_WITH_TIMEOUT(!status->text().contains("could not be written"), 3000);
    QVERIFY(savedConfiguration().contains("\nAUTO_CLOSE_TABS = true\n"));
    QVERIFY(savedConfiguration().contains("\nthread  =  5\n"));
#else
    QSKIP("a folder's rights do not stop its owner on Windows");
#endif
}

//! Read all along a transfer, the number of attempts changes after it; the
//! file has the new one at once.
void TestMainWindow::attempts_change_once_the_transfer_is_over()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    const auto usual = NntpArticle::nbMaxTrySending();
    const auto restore = qScopeGuard([usual] { NntpArticle::setNbMaxRetry(usual); });
    NgPost ngPost(argc, argv);
    const QString root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nnzbPath = %1\nretry = 4\n"
                                      "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                      "connection = 1\n")
                                  .arg(root)
                                  .arg(mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    auto *attempts = window->settingsPage()->findChild<QSpinBox *>("nbRetrySB");
    attempts->setValue(6);
    QCOMPARE(NntpArticle::nbMaxTrySending(), ushort(6)); // nothing is sent: at once

    const auto send = [&](const QString &name) {
        QFile file(root + "/" + name);
        if (!file.open(QIODevice::WriteOnly))
            return;
        file.write(QByteArray(2 * 1024 * 1024, 's'));
        file.close();
        auto *post = window->addNewQuickTab();
        post->addPath(file.fileName(), 0);
        post->postFiles(true);
    };
    send("first.bin");
    QTRY_VERIFY_WITH_TIMEOUT(!mock.receivedArticles().isEmpty(), 20000);
    attempts->setValue(9);
    QCOMPARE(NntpArticle::nbMaxTrySending(), ushort(6));
    QTRY_VERIFY_WITH_TIMEOUT(savedConfiguration().contains("\nretry = 9\n"), 3000);
    window->settingsPage()->load();
    QCOMPARE(attempts->value(), 9);
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs(), 60000);
    const int sent = mock.receivedArticles().size();
    send("second.bin");
    QTRY_VERIFY_WITH_TIMEOUT(mock.receivedArticles().size() > sent, 20000);
    QCOMPARE(NntpArticle::nbMaxTrySending(), ushort(9));
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs(), 60000);
}

//! GEN_FROM and FROM, as one choice: a saved address waits while each post
//! draws its own, and goes once another address is wanted.
void TestMainWindow::the_poster_comes_from_where_it_is_chosen()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\nFROM = me@here.com\n", &error);
    QVERIFY2(window, qPrintable(error));
    auto *page = window->settingsPage();
    auto *mode = page->findChild<QComboBox *>("fromModeCB");
    auto *address = page->findChild<QLineEdit *>("fromEdit");
    const auto pick = [mode](int choice) {
        mode->setCurrentIndex(choice);
        emit mode->activated(choice);
    };
    const auto saved = [&ngPost] {
        ngPost.saveConfig();
        return savedConfiguration();
    };
    QCOMPARE(mode->currentIndex(), 2); // always this address
    QVERIFY(address->isEnabled());

    pick(0); // each post its own
    QVERIFY(!address->isEnabled());
    QVERIFY(saved().contains("\nFROM = me@here.com\n"));
    QVERIFY(saved().contains("\nGEN_FROM = true\n"));
    page->load();
    QCOMPARE(mode->currentIndex(), 0);

    pick(2); // the saved one again
    QCOMPARE(address->text(), QString("me@here.com"));
    QVERIFY(saved().contains("\n#GEN_FROM = true\n"));

    pick(1); // random, for the session: the saved address is not posted with
    QVERIFY(!address->isEnabled());
    QVERIFY(address->text() != "me@here.com");
    QVERIFY(saved().contains("\n#FROM = "));

    pick(3); // typed, for the session
    QVERIFY(address->isEnabled());
    address->setText("someone");
    emit address->editingFinished();
    QVERIFY(address->text().startsWith("someone@"));
    QVERIFY(saved().contains("\n#FROM = someone@"));
    page->load();
    QCOMPARE(mode->currentIndex(), 3);

    // Each article draws one with the subjects obfuscated: nothing to choose.
    page->findChild<QCheckBox *>("obfuscateMsgIdCB")->click();
    QVERIFY(!mode->isEnabled() && !address->isEnabled());
    QVERIFY(page->findChild<QLabel *>("fromHiddenLabel")
                ->isVisibleTo(page->findChild<QLabel *>("fromHiddenLabel")->parentWidget()));
}

//! X3: the box of a post is its own, the default is in the settings.
void TestMainWindow::the_nfo_choice_of_a_post_stays_its_own()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    const auto boxOf = [](PostingWidget *post) {
        return post->findChild<QCheckBox *>("copyNfoWithNzbCB");
    };
    boxOf(window->addNewQuickTab())->click();
    window->takeSettings();
    ngPost.saveConfig();
    QVERIFY(savedConfiguration().contains("\n#NZB_COPY_NFO = true\n"));
    QVERIFY(!boxOf(window->addNewQuickTab())->isChecked());
    // The fixed tab, emptied for the next post.
    auto *first = qobject_cast<PostingWidget *>(
        window->findChild<QTabWidget *>("postTabWidget")->widget(quickAt()));
    boxOf(first)->click();
    first->resetForNextPost();
    QVERIFY(!boxOf(first)->isChecked());

    window->settingsPage()->findChild<QCheckBox *>("nzbCopyNfoCB")->click();
    QVERIFY(boxOf(window->addNewQuickTab())->isChecked());
    QVERIFY(boxOf(first)->isChecked()); // still empty: a new post
}

void TestMainWindow::what_was_not_touched_is_never_written_over()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.one, alt.two\nFROM = Alice <alice@here.com>\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    ngPost.saveConfig();
    QString edited = savedConfiguration();
    // Never escaped in the file: it was once more at each start.
    QVERIFY(edited.contains("\nFROM = Alice <alice@here.com>\n"));
    edited.replace(QRegularExpression("\nGROUPS[^\n]*\n"), "\nGROUPS = alt.three\n");
    QVERIFY(edited.contains("alt.three"));
    QFile file(PathHelper::configFilePath());
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Text));
    file.write(edited.toUtf8());
    file.close();

    window->showSettings(true);
    window->showSettings(false);
    window->takeSettings();
    ngPost.saveConfig();
    QVERIFY(savedConfiguration().contains(QRegularExpression("\nGROUPS *= alt.three\n")));
    QCOMPARE(window->settingsPage()->findChild<QLineEdit *>("fromEdit")->text(),
             QString("Alice <alice@here.com>"));
}

void TestMainWindow::the_icons_take_the_ink_of_the_theme()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(
        ngPost,
        QString("GROUPS = alt.binaries.test\nnzbPath = %1\n").arg(sandbox.rootPath()),
        &error);
    QVERIFY2(window, qPrintable(error));
    const auto systemLook = qScopeGuard([window] { window->applyUiTheme("auto"); });
    const auto inkOf = [window](const char *name) {
        const QImage image = window->findChild<QAbstractButton *>(QLatin1String(name))
                                 ->icon()
                                 .pixmap(32, 32)
                                 .toImage();
        QColor ink; // the most opaque point
        for (int y = 0; y < image.height(); ++y)
            for (int x = 0; x < image.width(); ++x)
                if (const QColor c = image.pixelColor(x, y);
                    !ink.isValid() || c.alpha() > ink.alpha())
                    ink = c;
        return ink;
    };
    for (const char *name : { "navSettings", "navQueue", "addServerButton" }) {
        window->applyUiTheme("light");
        const QColor light = inkOf(name);
        window->applyUiTheme("dark");
        const QColor dark = inkOf(name);
        QVERIFY2(light.lightness() < 100 && dark.lightness() > 150, name);
    }
}

void TestMainWindow::the_settings_take_the_place_of_the_posts()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(
        ngPost,
        QString("GROUPS = alt.binaries.test\nnzbPath = %1\n").arg(sandbox.rootPath()),
        &error);
    QVERIFY2(window, qPrintable(error));
    window->show();
    QVERIFY(QTest::qWaitForWindowExposed(window));
    auto *button = window->findChild<QPushButton *>("navSettings");
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *page = window->settingsPage();
    QVERIFY(tabs->isVisible() && !page->isVisible());

    button->click();
    QVERIFY(page->isVisible() && !tabs->isVisible());
    // Files dropped here would go to a tab nobody sees.
    QMimeData files;
    files.setUrls({ QUrl::fromLocalFile(PathHelper::configFilePath()) });
    QDragEnterEvent enter(QPoint(50, 50), Qt::CopyAction, &files, Qt::LeftButton, Qt::NoModifier);
    enter.ignore();
    QCoreApplication::sendEvent(window, &enter);
    QVERIFY(!enter.isAccepted());

    // What is not valid says so, and goes with the page.
    page->showPage(SettingsPage::Page::AfterPosting);
    auto *folder = page->findChild<QLineEdit *>("nzbPathEdit");
    folder->setText(sandbox.rootPath() + "/nowhere");
    emit folder->editingFinished();
    QVERIFY(page->findChild<QLabel *>("nzbPathError")->isVisible());
    window->findChild<QPushButton *>("navPost")->click();
    QVERIFY(tabs->isVisible() && !button->isChecked());
    button->click();
    QCOMPARE(folder->text(), sandbox.rootPath());
    QVERIFY(!page->findChild<QLabel *>("nzbPathError")->isVisible());

    // A new tab, or the queue, is asked for: the posts are back.
    window->findChild<QToolButton *>("newQuickTabButton")->click();
    QVERIFY(tabs->isVisible());
    const int posts = tabs->count();
    button->click();
    QTest::keyClick(folder, Qt::Key_Escape);
    QTRY_VERIFY(tabs->isVisible());
    QCOMPARE(tabs->count(), posts);
}

void TestMainWindow::compression_settings_dialog_owns_the_configuration_widgets()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost, QStringLiteral("GROUPS = alt.binaries.test\n"), &err);
    QVERIFY2(window, qPrintable(err));

    // In the settings only: a post has its own boxes.
    QWidget *posts = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    PackingSettings &page = packingSettings(window);
    for (const char *name : { "archiveNameCB",
                              "archivePasswordCB",
                              "rarPassEdit",
                              "par2DefaultSB",
                              "rarTool",
                              "rarEdit",
                              "rarSizeSB",
                              "rarMaxCB",
                              "rarMaxSB",
                              "compressPathEdit",
                              "keepRarDefaultCB",
                              "keepNfoExtensionCB",
                              "nameLengthDefaultSB",
                              "passLengthDefaultSB" }) {
        QCOMPARE(page.findChildren<QWidget *>(QLatin1String(name)).size(), 1);
        QVERIFY2(!posts->findChild<QWidget *>(QLatin1String(name)), name);
    }
}

void TestMainWindow::compression_settings_dialog_persists_on_validation()
{
    HomeSandbox sandbox;
    const QString confPath = PathHelper::configFilePath();
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost,
                                    QStringLiteral("GROUPS = alt.binaries.test\n"
                                                   "RAR_SIZE = 50\n"),
                                    &err);
    QVERIFY2(window, qPrintable(err));

    PackingSettings &page = packingSettings(window);
    auto *rarSize = page.findChild<QSpinBox *>(QStringLiteral("rarSizeSB"));
    auto *password = page.findChild<QComboBox *>(QStringLiteral("archivePasswordCB"));
    auto *passEdit = page.findChild<QLineEdit *>(QStringLiteral("rarPassEdit"));
    QVERIFY(rarSize && password && passEdit);

    // What the page loaded is what the configuration said.
    QCOMPARE(rarSize->value(), 50);
    QCOMPARE(password->currentIndex(), kNoPassword);

    rarSize->setValue(42);
    pick(password, kFixedPassword);
    QVERIFY(!passEdit->isHidden());
    passEdit->setText(QStringLiteral("s3cret"));
    takePacking(ngPost, page);

    QFile saved(confPath);
    QVERIFY(saved.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString content = QString::fromUtf8(saved.readAll());
    QVERIFY2(content.contains(QStringLiteral("\nRAR_SIZE = 42\n")), qPrintable(content));
    QVERIFY2(content.contains(QStringLiteral("\nRAR_PASS = s3cret\n")), qPrintable(content));
}

void TestMainWindow::greyed_controls_say_what_they_need()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost, QStringLiteral("GROUPS = alt.binaries.test\n"), &err);
    QVERIFY2(window, qPrintable(err));

    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    QVERIFY(tabs);
    QWidget *quickTab = tabs->widget(quickAt());
    QVERIFY(quickTab);

    auto *compress = quickTab->findChild<QCheckBox *>(QStringLiteral("compressCB"));
    auto *par2 = quickTab->findChild<QCheckBox *>(QStringLiteral("par2CB"));
    auto *keepRar = quickTab->findChild<QCheckBox *>(QStringLiteral("keepRarCB"));
    auto *nzbPass = quickTab->findChild<QCheckBox *>(QStringLiteral("nzbPassCB"));
    auto *nzbPassEd = quickTab->findChild<QLineEdit *>(QStringLiteral("nzbPassEdit"));
    auto *redundancy = quickTab->findChild<QSpinBox *>(QStringLiteral("redundancySB"));
    QVERIFY(compress && par2 && keepRar && nzbPass && nzbPassEd && redundancy);

    compress->setChecked(false);
    par2->setChecked(false);

    // The archive settings mean nothing while this post is not compressed, so
    // they follow that one box. Keep Archives also keeps the PAR2 volumes, so
    // it waits for either.
    QVERIFY(!keepRar->isEnabled());
    QVERIFY(!nzbPass->isEnabled());
    QVERIFY(!nzbPassEd->isEnabled());
    QVERIFY(!redundancy->isEnabled());
    // PAR2 can protect the files as they are (Request #102): never greyed by
    // the compression, and its help says so instead of the opposite.
    QVERIFY(par2->isEnabled());
    QVERIFY2(!par2->toolTip().contains(QStringLiteral("must be selected")),
             qPrintable(par2->toolTip()));

    // The point of the change: a greyed control names its switch, so the user
    // is not left with a dead box and no way to find out why.
    QVERIFY2(keepRar->toolTip().contains(compress->text()), qPrintable(keepRar->toolTip()));
    QVERIFY2(keepRar->toolTip().contains(par2->text()), qPrintable(keepRar->toolTip()));
    QVERIFY2(nzbPass->toolTip().contains(compress->text()), qPrintable(nzbPass->toolTip()));
    QVERIFY2(redundancy->toolTip().contains(par2->text()), qPrintable(redundancy->toolTip()));
    // and it keeps the help it already carried.
    QVERIFY2(keepRar->toolTip().contains(QStringLiteral("instead of being deleted")),
             qPrintable(keepRar->toolTip()));

    // PAR2 alone: its volumes are generated, so they can be kept.
    par2->setChecked(true);
    QVERIFY(keepRar->isEnabled());
    QVERIFY(redundancy->isEnabled());
    QVERIFY(!nzbPass->isEnabled());
    par2->setChecked(false);

    compress->setChecked(true);

    QVERIFY(keepRar->isEnabled());
    QVERIFY(nzbPass->isEnabled());
    QVERIFY(par2->isEnabled());
    // Once reachable, the requirement is gone: it would be noise.
    QVERIFY2(!keepRar->toolTip().contains(compress->text()), qPrintable(keepRar->toolTip()));
    QVERIFY2(keepRar->toolTip().contains(QStringLiteral("instead of being deleted")),
             qPrintable(keepRar->toolTip()));

    // Two of them keep a second switch of their own, and name that one instead.
    nzbPass->setChecked(false);
    QVERIFY(!nzbPassEd->isEnabled());
    QVERIFY2(nzbPassEd->toolTip().contains(nzbPass->text()), qPrintable(nzbPassEd->toolTip()));
    nzbPass->setChecked(true);
    QVERIFY(nzbPassEd->isEnabled());

    par2->setChecked(false);
    QVERIFY(!redundancy->isEnabled());
    QVERIFY2(redundancy->toolTip().contains(par2->text()), qPrintable(redundancy->toolTip()));
    par2->setChecked(true);
    QVERIFY(redundancy->isEnabled());
}

void TestMainWindow::uncompressed_post_announces_no_password()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost, QStringLiteral("GROUPS = alt.binaries.test\n"), &err);
    QVERIFY2(window, qPrintable(err));

    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    QVERIFY(tabs);
    auto *quickTab = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QVERIFY(quickTab);
    auto *compress = quickTab->findChild<QCheckBox *>(QStringLiteral("compressCB"));
    auto *nzbPass = quickTab->findChild<QCheckBox *>(QStringLiteral("nzbPassCB"));
    auto *nzbPassEd = quickTab->findChild<QLineEdit *>(QStringLiteral("nzbPassEdit"));
    QVERIFY(compress && nzbPass && nzbPassEd);

    compress->setChecked(true);
    nzbPass->setChecked(true);
    nzbPassEd->setText(QStringLiteral("hunter2"));
    QCOMPARE(quickTab->_postInfoPreview().rarPass, QStringLiteral("hunter2"));

    // PAR2 alone or plain files: the box is greyed, still ticked, and ignored.
    compress->setChecked(false);
    QVERIFY(nzbPass->isChecked());
    QVERIFY(!nzbPass->isEnabled());
    QVERIFY2(quickTab->_postInfoPreview().rarPass.isEmpty(),
             qPrintable(quickTab->_postInfoPreview().rarPass));
}

void TestMainWindow::state_tooltips_survive_a_language_change()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost, QStringLiteral("GROUPS = alt.binaries.test\n"), &err);
    QVERIFY2(window, qPrintable(err));

    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    QVERIFY(tabs);
    auto *quickTab = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QVERIFY(quickTab);

    auto *compress = quickTab->findChild<QCheckBox *>(QStringLiteral("compressCB"));
    auto *par2 = quickTab->findChild<QCheckBox *>(QStringLiteral("par2CB"));
    auto *keepRar = quickTab->findChild<QCheckBox *>(QStringLiteral("keepRarCB"));
    QVERIFY(compress && par2 && keepRar);

    // Keep Archives waits for compression or PAR2: neither is on.
    compress->setChecked(false);
    par2->setChecked(false);
    QVERIFY(!keepRar->toolTip().isEmpty());

    // retranslateUi() resets every tooltip to the plain .ui text. Before the
    // fix, the requirement was written once and never put back.
    quickTab->retranslate();

    QVERIFY(!keepRar->isEnabled());
    QVERIFY2(keepRar->toolTip().contains(compress->text()), qPrintable(keepRar->toolTip()));
}

void TestMainWindow::auto_post_tab_greys_the_same_controls_as_a_posting_tab()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost, QStringLiteral("GROUPS = alt.binaries.test\n"), &err);
    QVERIFY2(window, qPrintable(err));

    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    QVERIFY(tabs);
    QWidget *autoTab = tabs->widget(autoAt());
    QVERIFY(autoTab);

    // The paths and the volume size are gone from here too: one dialog owns them.
    QVERIFY(!autoTab->findChild<QLineEdit *>(QStringLiteral("compressPathEdit")));
    QVERIFY(!autoTab->findChild<QLineEdit *>(QStringLiteral("rarEdit")));
    QVERIFY(!autoTab->findChild<QLineEdit *>(QStringLiteral("rarSizeEdit")));

    QVERIFY(!autoTab->findChild<QCheckBox *>(QStringLiteral("rarMaxCB")));

    QComboBox *archive = autoArchive(autoTab);
    QComboBox *par2 = autoPar2(autoTab);
    auto *keepRar = autoTab->findChild<QCheckBox *>(QStringLiteral("keepRarCB"));
    auto *nameLength = autoTab->findChild<QSpinBox *>(QStringLiteral("nameLengthSB"));
    auto *pass = autoTab->findChild<QComboBox *>(QStringLiteral("passModeCB"));
    auto *rate = autoTab->findChild<QSpinBox *>(QStringLiteral("redundancySB"));
    QVERIFY(archive && par2 && keepRar && nameLength && pass && rate);

    // This tab never posts files bare: without an archive, PAR2 comes back on,
    // and without PAR2 the archive does. Something is always there to be kept.
    par2->setCurrentIndex(kAutoNoPar2);
    archive->setCurrentIndex(kAutoNoArchive);
    QCOMPARE(par2->currentIndex(), int(kAutoGeneralRate));
    QVERIFY(keepRar->isEnabled());
    QVERIFY(!pass->isEnabled() && !nameLength->isEnabled());
    QVERIFY2(pass->toolTip().contains("Only with an archive"), qPrintable(pass->toolTip()));
    par2->setCurrentIndex(kAutoNoPar2);
    QVERIFY(archive->currentIndex() != kAutoNoArchive);
    QVERIFY(keepRar->isEnabled() && pass->isEnabled());

    // A length only goes with a random name, a rate of its own with that choice.
    archive->setCurrentIndex(kAutoRandomName);
    QVERIFY(nameLength->isEnabled());
    archive->setCurrentIndex(kAutoFileName);
    QVERIFY(!nameLength->isEnabled());
    QVERIFY(rate->isHidden());
    par2->setCurrentIndex(kAutoOwnRate);
    QVERIFY(!rate->isHidden() && rate->isEnabled());
}

void TestMainWindow::default_archive_password_still_reaches_the_posting_tabs()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost, QStringLiteral("GROUPS = alt.binaries.test\n"), &err);
    QVERIFY2(window, qPrintable(err));

    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    QVERIFY(tabs);
    QWidget *quickTab = tabs->widget(quickAt());
    QVERIFY(quickTab);
    auto *nzbPassEdit = quickTab->findChild<QLineEdit *>(QStringLiteral("nzbPassEdit"));
    QVERIFY(nzbPassEdit);
    QVERIFY(nzbPassEdit->text().isEmpty());

    PackingSettings &page = packingSettings(window);
    pick(page.findChild<QComboBox *>("archivePasswordCB"), kFixedPassword);
    page.findChild<QLineEdit *>("rarPassEdit")->setText(QStringLiteral("hunter2"));
    QVERIFY(nzbPassEdit->text().isEmpty()); // not while it is typed
    page.commit();
    QCOMPARE(nzbPassEdit->text(), QStringLiteral("hunter2"));
    QVERIFY(window->useFixedPassword());
    QCOMPARE(window->fixedArchivePassword(), QStringLiteral("hunter2"));

    // Taken away, a tab that is still empty does not keep it.
    pick(page.findChild<QComboBox *>("archivePasswordCB"), kNoPassword);
    QVERIFY(nzbPassEdit->text().isEmpty());
    QVERIFY(!window->useFixedPassword());
}

void TestMainWindow::default_quick_post_reset_restores_the_configured_packing_data()
{
    QTest::addColumn<QString>("fixedPass");
    QTest::newRow("default password") << QStringLiteral("hunter2");
    QTest::newRow("drawn password") << QString();
}

void TestMainWindow::default_quick_post_reset_restores_the_configured_packing()
{
    QFETCH(QString, fixedPass);
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString conf = QStringLiteral("GROUPS = alt.binaries.test\n"
                                  "PACK = COMPRESS, GEN_NAME, GEN_PASS, GEN_PAR2\n");
    if (!fixedPass.isEmpty())
        conf += QStringLiteral("RAR_PASS = %1\n").arg(fixedPass);
    QString err;
    MainWindow *window = bootWindow(ngPost, conf, &err);
    QVERIFY2(window, qPrintable(err));

    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    QVERIFY(tabs);
    auto *quick = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QVERIFY(quick);
    auto *compress = quick->findChild<QCheckBox *>(QStringLiteral("compressCB"));
    auto *par2 = quick->findChild<QCheckBox *>(QStringLiteral("par2CB"));
    auto *passCB = quick->findChild<QCheckBox *>(QStringLiteral("nzbPassCB"));
    auto *pass = quick->findChild<QLineEdit *>(QStringLiteral("nzbPassEdit"));
    auto *name = quick->findChild<QLineEdit *>(QStringLiteral("compressNameEdit"));
    auto *redundancy = quick->findChild<QSpinBox *>(QStringLiteral("redundancySB"));
    auto *clear = quick->findChild<QPushButton *>(QStringLiteral("clearFilesButton"));
    QVERIFY(compress && par2 && passCB && pass && name && redundancy && clear);
    QVERIFY(compress->isChecked() && par2->isChecked() && passCB->isChecked());
    QVERIFY(!pass->text().isEmpty());
    if (!fixedPass.isEmpty())
        QCOMPARE(pass->text(), fixedPass);

    // Clear starts a new post under PACK: a new draw, never over the default.
    const QString opened = pass->text();
    clear->click();
    if (fixedPass.isEmpty())
        QVERIFY(!pass->text().isEmpty() && pass->text() != opened);
    else
        QCOMPARE(pass->text(), fixedPass);

    // The choices of one post, written into NgPost the way a post does.
    pass->setText(QStringLiteral("typed-for-one-post"));
    par2->setChecked(false);
    redundancy->setValue(42);
    compress->setChecked(false);
    quick->udatePostingParams();

    // Auto close cannot close the default tab: it empties it for the next post.
    window->closeTab(quick);
    QVERIFY(compress->isChecked());
    QVERIFY(par2->isChecked());
    QVERIFY(passCB->isChecked());
    QCOMPARE(redundancy->value(), -1);
    QVERIFY(!name->text().isEmpty());
    if (fixedPass.isEmpty())
        QVERIFY(!pass->text().isEmpty() && pass->text() != QStringLiteral("typed-for-one-post"));
    else
        QCOMPARE(pass->text(), fixedPass);
}

void TestMainWindow::auto_posting_chooses_the_archive_password_data()
{
    QTest::addColumn<int>("row");
    QTest::addColumn<QString>("saved");
    QTest::newRow("no password") << 0 << QStringLiteral("\nAUTO_PASS = none\n");
    QTest::newRow("random password") << 1 << QStringLiteral("\nAUTO_PASS = random\n");
    // Written even when it is what an absent AUTO_PASS would give: the tab
    // keeps it whatever PACK becomes.
    QTest::newRow("default password") << 2 << QStringLiteral("\nAUTO_PASS = default\n");
}

void TestMainWindow::auto_posting_chooses_the_archive_password()
{
    QFETCH(int, row);
    QFETCH(QString, saved);
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost,
                                    QStringLiteral("GROUPS = alt.binaries.test\n"
                                                   "PACK = COMPRESS, GEN_NAME, GEN_PASS, GEN_PAR2\n"
                                                   "RAR_PASS = hunter2\n"),
                                    &err);
    QVERIFY2(window, qPrintable(err));
    auto *automatic = window->findChild<AutoPostWidget *>();
    QVERIFY(automatic);
    auto *choice = automatic->findChild<QComboBox *>(QStringLiteral("passModeCB"));
    auto *length = automatic->findChild<QSpinBox *>(QStringLiteral("passLengthSB"));
    auto *files = automatic->findChild<QListWidget *>(QStringLiteral("filesList"));
    QVERIFY(choice && length && files);
    // Without AUTO_PASS, what ngPost always did: the default password.
    QCOMPARE(choice->currentIndex(), 2);
    choice->setCurrentIndex(row);
    QCOMPARE(length->isEnabled(), row == 1);

    // Generate Posts hands each new tab the chosen password, not the default one.
    automatic->findChild<QCheckBox *>(QStringLiteral("startJobsCB"))->setChecked(false);
    QFile source(sandbox.rootPath() + QStringLiteral("/source.bin"));
    QVERIFY(source.open(QIODevice::WriteOnly));
    source.write("auto password");
    source.close();
    files->addItem(source.fileName());
    QVERIFY(QMetaObject::invokeMethod(automatic, "onGenQuickPosts"));
    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    // The last post tab: at the end of the bar.
    auto *post = qobject_cast<PostingWidget *>(tabs->widget(tabs->count() - 1));
    QVERIFY(post && post != tabs->widget(quickAt()));
    auto *passCB = post->findChild<QCheckBox *>(QStringLiteral("nzbPassCB"));
    QString const pass = post->findChild<QLineEdit *>(QStringLiteral("nzbPassEdit"))->text();
    // The same password reaches a monitored file.
    QString const monitored = ngPost.autoArchivePassword();
    if (row == 0) {
        QVERIFY(!passCB->isChecked() && pass.isEmpty() && monitored.isEmpty());
    } else if (row == 1) {
        QVERIFY(passCB->isChecked());
        QVERIFY(!pass.isEmpty() && pass != QStringLiteral("hunter2"));
        QVERIFY(!monitored.isEmpty() && monitored != QStringLiteral("hunter2"));
    } else {
        QVERIFY(passCB->isChecked());
        QCOMPARE(pass, QStringLiteral("hunter2"));
        QCOMPARE(monitored, QStringLiteral("hunter2"));
    }

    ngPost.saveConfig();
    QFile conf(PathHelper::configFilePath());
    QVERIFY(conf.open(QIODevice::ReadOnly | QIODevice::Text));
    QString const content = QString::fromUtf8(conf.readAll());
    QVERIFY2(content.contains(saved), qPrintable(content));
}

void TestMainWindow::auto_posting_password_choice_is_read_from_the_configuration_data()
{
    QTest::addColumn<QString>("conf");
    QTest::addColumn<int>("row"); // -1: the configuration is refused
    const QString pack = QStringLiteral("PACK = COMPRESS, GEN_PASS\n");
    const QString fixed = QStringLiteral("RAR_PASS = hunter2\n");
    QTest::newRow("none over a default password") << pack + fixed + "AUTO_PASS = none\n" << 0;
    QTest::newRow("random over a default password") << pack + fixed + "AUTO_PASS = Random\n" << 1;
    QTest::newRow("absent, GEN_PASS") << pack << 1;
    QTest::newRow("default without one") << pack + "AUTO_PASS = default\n" << 1;
    QTest::newRow("unknown value") << pack + "AUTO_PASS = sometimes\n" << -1;
}

void TestMainWindow::auto_posting_password_choice_is_read_from_the_configuration()
{
    QFETCH(QString, conf);
    QFETCH(int, row);
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n" + conf, &err);
    if (row < 0) {
        QVERIFY(!window);
        QVERIFY2(err.contains(QStringLiteral("AUTO_PASS")), qPrintable(err));
        return;
    }
    QVERIFY2(window, qPrintable(err));
    auto *automatic = window->findChild<AutoPostWidget *>();
    QVERIFY(automatic);
    auto *choice = automatic->findChild<QComboBox *>(QStringLiteral("passModeCB"));
    QVERIFY(choice);
    QCOMPARE(choice->currentIndex(), row);
    // The default password can only be chosen while there is one.
    auto *rows = qobject_cast<QStandardItemModel *>(choice->model());
    QVERIFY(rows);
    QCOMPARE(rows->item(2)->isEnabled(), conf.contains(QStringLiteral("RAR_PASS")));
}

void TestMainWindow::auto_posting_password_choice_is_saved_from_any_tab()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost,
                                    QStringLiteral("GROUPS = alt.binaries.test\n"
                                                   "PACK = COMPRESS, GEN_NAME, GEN_PASS\n"
                                                   "RAR_PASS = hunter2\n"),
                                    &err);
    QVERIFY2(window, qPrintable(err));
    auto *automatic = window->findChild<AutoPostWidget *>();
    QVERIFY(automatic);
    auto *choice = automatic->findChild<QComboBox *>(QStringLiteral("passModeCB"));
    QVERIFY(choice);
    QCOMPARE(choice->currentIndex(), 2);

    // The user picks "none", then saves with Quick Post #1 in front.
    choice->setCurrentIndex(0);
    emit choice->activated(0);
    window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"))->setCurrentIndex(quickAt());
    ngPost.saveConfig();
    QFile conf(PathHelper::configFilePath());
    QVERIFY(conf.open(QIODevice::ReadOnly | QIODevice::Text));
    QString const content = QString::fromUtf8(conf.readAll());
    // Else the default password would be back at the next start.
    QVERIFY2(content.contains(QStringLiteral("\nAUTO_PASS = none\n")), qPrintable(content));
}

void TestMainWindow::generated_auto_posts_all_keep_the_password_length()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    const QString suffix =
#ifdef Q_OS_WIN
        ".exe";
#else
        "";
#endif
    const QString broken = sandbox.rootPath() + "/ngpost-recording-fail" + suffix;
    QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), broken));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    // The archiver fails: the posts start, then stop before any transfer.
    MainWindow *window = bootWindow(
        ngPost,
        QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\nLENGTH_PASS = 15\n"
                "TMP_DIR = %1\nRAR_SOURCE = custom\nRAR_PATH = %2\n"
                "[server]\nhost = 127.0.0.1\nport = %3\nssl = false\nconnection = 1\n")
            .arg(sandbox.rootPath(), broken)
            .arg(mock.port()),
        &err);
    QVERIFY2(window, qPrintable(err));
    auto *automatic = window->findChild<AutoPostWidget *>();
    QVERIFY(automatic);
    autoArchive(automatic)->setCurrentIndex(kAutoRandomName);
    autoPar2(automatic)->setCurrentIndex(kAutoNoPar2);
    automatic->findChild<QComboBox *>(QStringLiteral("passModeCB"))->setCurrentIndex(1);
    automatic->findChild<QSpinBox *>(QStringLiteral("passLengthSB"))->setValue(37);
    automatic->findChild<QCheckBox *>(QStringLiteral("startJobsCB"))->setChecked(true);
    auto *files = automatic->findChild<QListWidget *>(QStringLiteral("filesList"));
    for (int i = 0; i < 2; ++i) {
        QFile source(sandbox.rootPath() + QString("/source-%1.bin").arg(i));
        QVERIFY(source.open(QIODevice::WriteOnly));
        source.write("password length");
        source.close();
        files->addItem(source.fileName());
    }
    const QList<PostingWidget *> before = window->findChildren<PostingWidget *>();
    QVERIFY(QMetaObject::invokeMethod(automatic, "onGenQuickPosts"));

    // The first post started wrote its tab's LENGTH_PASS over the shared one:
    // the second must still get the length chosen here. With the queue engine
    // they left the bar at once (lot C7a.6): found among the window's posts.
    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    QCOMPARE(tabs->count(), queueTabs() ? 4 : 5);
    QList<QPointer<PostingWidget>> generated;
    for (PostingWidget *post : window->findChildren<PostingWidget *>())
        if (!before.contains(post))
            generated << post;
    QCOMPARE(generated.size(), 2);
    for (const QPointer<PostingWidget> &post : std::as_const(generated))
        QCOMPARE(post->findChild<QLineEdit *>(QStringLiteral("nzbPassEdit"))->text().size(), 37);
    // The queue engine keeps a post whose archiver fails, blocked (lot F5).
    if (queueTabs())
        ngPost.cancelAllPostingJobs();
    QTRY_VERIFY(!ngPost.hasPostingJobs()
                && std::all_of(generated.cbegin(), generated.cend(), [](const auto &post) {
        return post.isNull() || post->isPostingFinished(); // sent, gone with its tab
    }));
}

void TestMainWindow::keep_archives_default_is_owned_by_the_dialog()
{
    HomeSandbox sandbox;
    const QString confPath = PathHelper::configFilePath();
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost, QStringLiteral("GROUPS = alt.binaries.test\n"), &err);
    QVERIFY2(window, qPrintable(err));

    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    QVERIFY(tabs);
    QWidget *quickTab = tabs->widget(quickAt());
    QVERIFY(quickTab);
    auto *keepRar = quickTab->findChild<QCheckBox *>(QStringLiteral("keepRarCB"));
    QVERIFY(keepRar);
    QVERIFY(!keepRar->isChecked());

    {
        PackingSettings &dlg = packingSettings(window);
        auto *def = dlg.findChild<QCheckBox *>(QStringLiteral("keepRarDefaultCB"));
        QVERIFY2(def, "keepRarDefaultCB not found in the settings");
        QVERIFY(!def->isChecked());
        def->setChecked(true);
        takePacking(ngPost, dlg);
    }

    QFile saved(confPath);
    QVERIFY(saved.open(QIODevice::ReadOnly | QIODevice::Text));
    QString content = QString::fromUtf8(saved.readAll());
    saved.close();
    QVERIFY2(content.contains(QStringLiteral("\nKEEP_RAR = true\n")), qPrintable(content));
    QVERIFY2(!content.contains(QStringLiteral("\n#KEEP_RAR = true\n")), qPrintable(content));

    // A tab opened afterwards starts from that default.
    PostingWidget *fresh = window->addNewQuickTab();
    QVERIFY(fresh);
    fresh->init();
    auto *freshKeep = fresh->findChild<QCheckBox *>(QStringLiteral("keepRarCB"));
    QVERIFY(freshKeep);
    QVERIFY2(freshKeep->isChecked(), "a new tab did not pick up the configured default");

    // But what one post decides stays with that post: saving from it must not
    // silently turn the default off for every post to come.
    freshKeep->setChecked(false);
    tabs->setCurrentIndex(tabs->indexOf(fresh));
    window->takeSettings();
    ngPost.saveConfig();

    QVERIFY(saved.open(QIODevice::ReadOnly | QIODevice::Text));
    content = QString::fromUtf8(saved.readAll());
    QVERIFY2(content.contains(QStringLiteral("\nKEEP_RAR = true\n")), qPrintable(content));
    QVERIFY2(!content.contains(QStringLiteral("\n#KEEP_RAR = true\n")), qPrintable(content));
}

void TestMainWindow::password_length_default_is_owned_by_the_dialog()
{
    HomeSandbox sandbox;
    const QString confPath = PathHelper::configFilePath();
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\nLENGTH_PASS = 15\n", &err);
    QVERIFY2(window, qPrintable(err));
    auto configText = [&confPath]() {
        QFile file(confPath);
        return file.open(QIODevice::ReadOnly | QIODevice::Text) ? QString::fromUtf8(file.readAll())
                                                                : QString();
    };

    // The quick post tab in front is still empty: it takes it too.
    {
        PackingSettings &dlg = packingSettings(window);
        auto *length = dlg.findChild<QSpinBox *>(QStringLiteral("passLengthDefaultSB"));
        QVERIFY(length);
        QCOMPARE(length->value(), 15);
        length->setValue(24);
        takePacking(ngPost, dlg);
    }
    QVERIFY2(configText().contains(QStringLiteral("\nLENGTH_PASS = 24\n")),
             qPrintable(configText()));

    // A tab opened afterwards starts from that default...
    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    QVERIFY(tabs);
    PostingWidget *fresh = window->addNewQuickTab();
    QVERIFY(fresh);
    fresh->init();
    auto *freshLength = fresh->findChild<QSpinBox *>(QStringLiteral("passLengthSB"));
    QVERIFY(freshLength);
    QCOMPARE(freshLength->value(), 24);

    // ...and the length one post uses stays with that post.
    freshLength->setValue(8);
    tabs->setCurrentIndex(tabs->indexOf(fresh));
    window->takeSettings();
    ngPost.saveConfig();
    QVERIFY2(configText().contains(QStringLiteral("\nLENGTH_PASS = 24\n")),
             qPrintable(configText()));
    PackingSettings &again = packingSettings(window);
    QCOMPARE(again.findChild<QSpinBox *>(QStringLiteral("passLengthDefaultSB"))->value(), 24);
}

namespace
{
//! The startup tab lives in the GUI preferences INI, next to the window
//! geometry -- not in ngPost.conf, which is the posting configuration.
QString guiSettingsPath()
{
    return PathHelper::configDir() + QStringLiteral("/ngPost_gui.ini");
}

//! Minimal configuration: these tests only need NgPost to parse and build its
//! window.
void writeMinimalConf(const QString &tmpDir)
{
    QFile conf(PathHelper::configFilePath());
    QVERIFY2(conf.open(QIODevice::WriteOnly | QIODevice::Text), "could not write the test config");
    QTextStream s(&conf);
    s << "GROUPS = alt.binaries.test\n"
      << "TMP_DIR = " << tmpDir << "\n";
}

//! Pick "Open this tab on startup" in the context menu of \a tabIndex, the
//! way a right click on that tab then a click on the entry would.
void pickStartupEntry(MainWindow *window, int tabIndex)
{
    QMenu menu;
    window->fillTabContextMenuForTest(menu, tabIndex);
    QAction *startup = menu.actions().value(0);
    QVERIFY2(startup && startup->isCheckable(),
             qPrintable(QStringLiteral("no startup entry on tab %1").arg(tabIndex)));
    startup->trigger();
}

//! The tab's menu offers "Open this tab on startup".
bool hasStartupEntry(MainWindow *window, int tabIndex)
{
    QMenu menu;
    window->fillTabContextMenuForTest(menu, tabIndex);
    for (const QAction *action : menu.actions())
        if (action->text() == QLatin1String("Open this tab on startup"))
            return true;
    return false;
}

//! Whether that entry is ticked in the context menu of \a tabIndex -- false
//! too when the entry is not there at all (hasStartupEntry() tells).
bool startupEntryIsTicked(MainWindow *window, int tabIndex)
{
    QMenu menu;
    window->fillTabContextMenuForTest(menu, tabIndex);
    QAction *startup = menu.actions().value(0);
    return startup && startup->isCheckable() && startup->isChecked();
}
} // namespace

void TestMainWindow::history_columns_can_be_resized_by_hand()
{
    HomeSandbox sandbox;
    writeMinimalConf(sandbox.rootPath());

    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const QString parseError = ngPost.parseDefaultConfig();
    QVERIFY2(parseError.isEmpty(), qPrintable(parseError));

    MainWindow *window = ngPost.mainWindowForTest();
    QVERIFY(window);
    window->init(&ngPost);

    auto *table = window->findChild<QTableWidget *>(QStringLiteral("historyTable"));
    QVERIFY2(table, "historyTable not found");
    QHeaderView *header = table->horizontalHeader();

    // Not one column is sized by the header: they all answer to the mouse.
    for (int col = 0; col < table->columnCount(); ++col)
        QCOMPARE(header->sectionResizeMode(col), QHeaderView::Interactive);

    // Until the user resizes one, ngPost still fits them to what it displays --
    // this is what every refresh calls.
    const int nameColumn = 1;
    window->fitHistoryColumnsForTest(true);
    QVERIFY(header->sectionSize(nameColumn) > 0);

    // Narrowing the name column is precisely what a Stretch section refused.
    header->resizeSection(nameColumn, 120);
    QCOMPARE(header->sectionSize(nameColumn), 120);

    // And it stays: a refresh no longer resizes the columns behind the user.
    window->fitHistoryColumnsForTest(true);
    QCOMPARE(header->sectionSize(nameColumn), 120);
}

void TestMainWindow::history_column_widths_survive_a_restart()
{
    HomeSandbox sandbox;
    writeMinimalConf(sandbox.rootPath());

    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    const QString columnsKey = QStringLiteral("MainWindow/historyColumns");
    const int nameColumn = 1;

    {
        NgPost ngPost(argc, argv);
        const QString parseError = ngPost.parseDefaultConfig();
        QVERIFY2(parseError.isEmpty(), qPrintable(parseError));
        MainWindow *window = ngPost.mainWindowForTest();
        QVERIFY(window);
        window->init(&ngPost);

        auto *table = window->findChild<QTableWidget *>(QStringLiteral("historyTable"));
        QVERIFY2(table, "historyTable not found");

        // Nothing is written as long as ngPost owns the widths.
        {
            QSettings guiSettings(guiSettingsPath(), QSettings::IniFormat);
            QVERIFY2(!guiSettings.contains(columnsKey), "widths saved before the user set any");
        }

        // What a drag does. The write is debounced, so it lands shortly after.
        table->horizontalHeader()->resizeSection(nameColumn, 137);
        QTRY_VERIFY(QSettings(guiSettingsPath(), QSettings::IniFormat).contains(columnsKey));
    }

    // Next run: the columns come back as they were left, and ngPost still does
    // not size them.
    {
        NgPost ngPost(argc, argv);
        const QString parseError = ngPost.parseDefaultConfig();
        QVERIFY2(parseError.isEmpty(), qPrintable(parseError));
        MainWindow *window = ngPost.mainWindowForTest();
        QVERIFY(window);
        window->init(&ngPost);

        auto *table = window->findChild<QTableWidget *>(QStringLiteral("historyTable"));
        QVERIFY2(table, "historyTable not found");
        QCOMPARE(table->horizontalHeader()->sectionSize(nameColumn), 137);

        window->fitHistoryColumnsForTest(true);
        QCOMPARE(table->horizontalHeader()->sectionSize(nameColumn), 137);

        // "Reset column widths" hands them back, and takes the setting away so
        // the next run starts from ngPost's own layout again.
        QVERIFY(QMetaObject::invokeMethod(window, "_resetHistoryColumns", Qt::DirectConnection));
        QSettings guiSettings(guiSettingsPath(), QSettings::IniFormat);
        QVERIFY2(!guiSettings.contains(columnsKey), "the reset left the widths behind");
    }
}

void TestMainWindow::startup_tab_is_the_quick_post_until_one_is_pinned()
{
    HomeSandbox sandbox;
    writeMinimalConf(sandbox.rootPath());

    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const QString parseError = ngPost.parseDefaultConfig();
    QVERIFY2(parseError.isEmpty(), qPrintable(parseError));

    MainWindow *window = ngPost.mainWindowForTest();
    QVERIFY(window);
    window->init(&ngPost);

    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    QVERIFY2(tabs, "postTabWidget not found");
    auto *tabBar = qobject_cast<StartupTabBar *>(tabs->tabBar());
    QVERIFY2(tabBar, "the post tab widget does not carry a StartupTabBar");

    // Nothing pinned: the quick post tab, and no title in bold.
    QCOMPARE(window->startupTabForTest(), -1);
    QCOMPARE(tabs->currentIndex(), quickAt());
    QCOMPARE(tabBar->startupTab(), -1);

    // The queue tab first, with the queue engine (design 154).
    QCOMPARE(tabs->count(), 3 + queueTabs());
    if (queueTabs())
        QCOMPARE(tabs->widget(0), window->queueTab());
    QVERIFY(tabs->widget(historyAt())->findChild<QTableWidget *>("historyTable"));
    QVERIFY(qobject_cast<AutoPostWidget *>(tabs->widget(autoAt())));
    auto *quick = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QVERIFY(quick);
    QCOMPARE(quick->jobNumber(), 1u);
    for (const QString &language : ngPost.languages()) {
        ngPost.changeLanguage(language);
        QCoreApplication::processEvents();
        QCOMPARE(tabs->tabText(historyAt()), QCoreApplication::translate("MainWindow", "History"));
        QCOMPARE(tabs->tabText(autoAt()), ngPost.folderMonitoringName());
        QCOMPARE(tabs->tabText(quickAt()), QString("%1 #1").arg(ngPost.quickJobName()));
        QCOMPARE(tabs->currentWidget(), quick);
    }
    // Fixed tabs must stay open, the queue tab and Quick Post #1 included.
    for (int index = 0; index < 3 + queueTabs(); ++index)
        QVERIFY(QMetaObject::invokeMethod(tabBar, "tabCloseRequested", Q_ARG(int, index)));
    QCOMPARE(tabs->count(), 3 + queueTabs());
    QCOMPARE(tabs->currentWidget(), quick);

    // The three fixed tabs, and the queue tab, offer the option, unticked...
    for (int tabIndex = 0; tabIndex < 3 + queueTabs(); ++tabIndex) {
        QMenu menu;
        window->fillTabContextMenuForTest(menu, tabIndex);
        QAction *startup = menu.actions().value(0);
        QVERIFY2(startup && startup->isCheckable(),
                 qPrintable(QStringLiteral("tab %1 has no startup entry").arg(tabIndex)));
        QVERIFY(!startup->isChecked());
    }
    // ... an added quick post tab does not: its menu starts with "Close All
    // finished Tabs".
    {
        const int added = tabs->indexOf(window->addNewQuickTab());
        QMenu menu;
        window->fillTabContextMenuForTest(menu, added);
        QAction *first = menu.actions().value(0);
        QVERIFY(first && !first->isCheckable());
        QVERIFY(QMetaObject::invokeMethod(tabBar, "tabCloseRequested", Q_ARG(int, added)));
    }

    // Pin the history tab: bold right away, saved right away, and the user is
    // left on the tab they were reading.
    pickStartupEntry(window, historyAt());
    QCOMPARE(window->startupTabForTest(), historyAt());
    QCOMPARE(tabBar->startupTab(), historyAt());
    QCOMPARE(tabs->currentIndex(), quickAt());
    {
        QSettings guiSettings(guiSettingsPath(), QSettings::IniFormat);
        QCOMPARE(guiSettings.value(QStringLiteral("MainWindow/startupTab")).toInt(), 2);
    }

    // The tick follows the pinned tab, and only it.
    QVERIFY(startupEntryIsTicked(window, historyAt()));
    QVERIFY(!startupEntryIsTicked(window, autoAt()));

    // Pinning another tab moves the setting rather than adding one.
    pickStartupEntry(window, autoAt());
    QCOMPARE(tabBar->startupTab(), autoAt());
    {
        QSettings guiSettings(guiSettingsPath(), QSettings::IniFormat);
        QCOMPARE(guiSettings.value(QStringLiteral("MainWindow/startupTab")).toInt(), 1);
    }

    // The queue tab can be the startup one too, under id 3 (design 154).
    if (queueTabs()) {
        pickStartupEntry(window, 0);
        QCOMPARE(tabBar->startupTab(), 0);
        QVERIFY(startupEntryIsTicked(window, 0));
        QVERIFY(!startupEntryIsTicked(window, autoAt()));
        {
            QSettings guiSettings(guiSettingsPath(), QSettings::IniFormat);
            QCOMPARE(guiSettings.value(QStringLiteral("MainWindow/startupTab")).toInt(), 3);
        }
        pickStartupEntry(window, autoAt());
        QCOMPARE(tabBar->startupTab(), autoAt());
    }

    // Picking it again on the tab that is already the startup one clears the
    // setting: back to unspecified, and the key leaves the file.
    pickStartupEntry(window, autoAt());
    QCOMPARE(window->startupTabForTest(), -1);
    QCOMPARE(tabBar->startupTab(), -1);
    {
        QSettings guiSettings(guiSettingsPath(), QSettings::IniFormat);
        QVERIFY2(!guiSettings.contains(QStringLiteral("MainWindow/startupTab")),
                 "unpinning left the setting behind");
    }
}

void TestMainWindow::pinned_startup_tab_opens_on_the_next_start()
{
    HomeSandbox sandbox;
    writeMinimalConf(sandbox.rootPath());

    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };

    // Existing preference IDs retain their meanings across the visual reorder;
    // the queue tab's, 3, is nothing picked without the queue engine, and kept
    // for when it is back (design 154).
    for (int savedId = 0; savedId < 4; ++savedId) {
        {
            QSettings guiSettings(guiSettingsPath(), QSettings::IniFormat);
            guiSettings.setValue(QStringLiteral("MainWindow/startupTab"), savedId);
        }
        NgPost ngPost(argc, argv);
        const QString parseError = ngPost.parseDefaultConfig();
        QVERIFY2(parseError.isEmpty(), qPrintable(parseError));
        MainWindow *window = ngPost.mainWindowForTest();
        QVERIFY(window);
        window->init(&ngPost);

        auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
        QVERIFY(tabs);
        auto *tabBar = qobject_cast<StartupTabBar *>(tabs->tabBar());
        QVERIFY(tabBar);

        const int pinned = savedId == 3
            ? (queueTabs() ? 0 : -1)
            : QList<int>{ quickAt(), autoAt(), historyAt() }.at(savedId);
        QCOMPARE(tabs->currentIndex(), pinned < 0 ? quickAt() : pinned);
        QCOMPARE(tabBar->startupTab(), pinned);
        if (pinned >= 0)
            QVERIFY(startupEntryIsTicked(window, pinned));
        else
            QVERIFY(!startupEntryIsTicked(window, quickAt()));
        QSettings guiSettings(guiSettingsPath(), QSettings::IniFormat);
        QCOMPARE(guiSettings.value(QStringLiteral("MainWindow/startupTab")).toInt(), savedId);
    }

    // The queue preview (NGPOST_QUEUE_PREVIEW) without the queue engine: its
    // tab is no queue tab to open at startup. Id 3 opens Quick Post, with
    // nothing in bold or ticked, and stays saved (design 154).
    if (!queueTabs()) {
        {
            QSettings guiSettings(guiSettingsPath(), QSettings::IniFormat);
            guiSettings.setValue(QStringLiteral("MainWindow/startupTab"), 3);
        }
        qputenv("NGPOST_QUEUE_PREVIEW", "1");
        const auto unsetPreview = qScopeGuard([] { qunsetenv("NGPOST_QUEUE_PREVIEW"); });
        NgPost ngPost(argc, argv);
        const QString parseError = ngPost.parseDefaultConfig();
        QVERIFY2(parseError.isEmpty(), qPrintable(parseError));
        MainWindow *window = ngPost.mainWindowForTest();
        QVERIFY(window);
        window->init(&ngPost);

        auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
        QVERIFY(tabs);
        auto *tabBar = qobject_cast<StartupTabBar *>(tabs->tabBar());
        QVERIFY(tabBar);
        QVERIFY(window->queueTab());
        QCOMPARE(tabs->indexOf(window->queueTab()), 0);
        const int quick = quickAt() + 1; // after the preview's tab
        QCOMPARE(tabs->currentIndex(), quick);
        QCOMPARE(tabBar->startupTab(), -1);
        QVERIFY(!hasStartupEntry(window, 0)); // not offered at all
        QVERIFY(hasStartupEntry(window, quick));
        QVERIFY(!startupEntryIsTicked(window, quick));
        QSettings guiSettings(guiSettingsPath(), QSettings::IniFormat);
        QCOMPARE(guiSettings.value(QStringLiteral("MainWindow/startupTab")).toInt(), 3);
    }

    // A value pointing at no fixed tab (an old setting, a hand edited file)
    // is ignored: the quick post tab, with nothing in bold.
    {
        QSettings guiSettings(guiSettingsPath(), QSettings::IniFormat);
        guiSettings.setValue(QStringLiteral("MainWindow/startupTab"), 7);
    }
    {
        NgPost ngPost(argc, argv);
        const QString parseError = ngPost.parseDefaultConfig();
        QVERIFY2(parseError.isEmpty(), qPrintable(parseError));
        MainWindow *window = ngPost.mainWindowForTest();
        QVERIFY(window);
        window->init(&ngPost);

        auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
        QVERIFY(tabs);
        auto *tabBar = qobject_cast<StartupTabBar *>(tabs->tabBar());
        QVERIFY(tabBar);

        QCOMPARE(tabs->currentIndex(), quickAt());
        QCOMPARE(tabBar->startupTab(), -1);
    }
}

void TestMainWindow::obfuscate_config_key_carries_both_kinds()
{
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };

    struct Case
    {
        const char *value;
        bool articles;
        bool fileName;
    };
    // "file_name" and "file name" are accepted too: the GUI has always called
    // this "File Name Obfuscation", and a user copying that wording into the
    // config should not be met with silence.
    const QVector<Case> cases = {
        { "article", true, false },          { "filename", false, true },
        { "article, filename", true, true }, { "filename, article", true, true },
        { "file_name", false, true },        { "FileName", false, true },
    };

    for (Case const &c : cases) {
        HomeSandbox sandbox;
        const QString confPath = PathHelper::configFilePath();
        {
            QFile conf(confPath);
            QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
            QTextStream s(&conf);
            s << "GROUPS = alt.binaries.test\n"
              << "obfuscate = " << c.value << "\n";
        }

        NgPost ngPost(argc, argv);
        QVERIFY2(ngPost.parseDefaultConfig().isEmpty(), c.value);
        QVERIFY2(ngPost.obfuscateArticlesForTest() == c.articles, c.value);
        QVERIFY2(ngPost.obfuscateFileNameForTest() == c.fileName, c.value);
    }
}

void TestMainWindow::obfuscate_config_key_survives_a_save()
{
    HomeSandbox sandbox;
    const QString confPath = PathHelper::configFilePath();
    {
        QFile conf(confPath);
        QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
        QTextStream s(&conf);
        s << "GROUPS = alt.binaries.test\n"
          << "obfuscate = article, filename\n";
    }

    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };

    {
        NgPost ngPost(argc, argv);
        QVERIFY2(ngPost.parseDefaultConfig().isEmpty(), "first parse failed");
        QVERIFY(ngPost.obfuscateArticlesForTest());
        QVERIFY(ngPost.obfuscateFileNameForTest());
        MainWindow *window = ngPost.mainWindowForTest();
        QVERIFY(window);
        window->init(&ngPost);
        ngPost.saveConfig();
    }

    {
        NgPost ngPost(argc, argv);
        QVERIFY2(ngPost.parseDefaultConfig().isEmpty(), "reparse of the saved config failed");
        QVERIFY2(ngPost.obfuscateArticlesForTest(), "article obfuscation lost on save");
        QVERIFY2(ngPost.obfuscateFileNameForTest(), "file name obfuscation lost on save");
    }

    // Nothing enabled must be written commented out, and must still name a
    // value the user can simply uncomment.
    {
        QFile conf(confPath);
        QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
        QTextStream s(&conf);
        s << "GROUPS = alt.binaries.test\n";
    }
    {
        NgPost ngPost(argc, argv);
        QVERIFY(ngPost.parseDefaultConfig().isEmpty());
        MainWindow *window = ngPost.mainWindowForTest();
        QVERIFY(window);
        window->init(&ngPost);
        ngPost.saveConfig();
    }
    QFile saved(confPath);
    QVERIFY(saved.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString content = QString::fromUtf8(saved.readAll());
    QVERIFY2(content.contains(QStringLiteral("#obfuscate = article")),
             "a disabled obfuscation must stay a commented, uncommentable example");
    {
        NgPost ngPost(argc, argv);
        QVERIFY(ngPost.parseDefaultConfig().isEmpty());
        QVERIFY2(!ngPost.obfuscateArticlesForTest(), "commented key must stay off");
        QVERIFY2(!ngPost.obfuscateFileNameForTest(), "commented key must stay off");
    }
}

void TestMainWindow::log_pane_stays_within_its_budget()
{
    MainWindow win;
    win.setLogBlockCapForTest(200);

    for (int i = 0; i < 5000; ++i)
        win.log(QStringLiteral("[builder #1] article %1 encoded").arg(i));

    // Cap plus one slice is the contract: the pane is cut back once it runs a
    // whole slice over, so that is the ceiling, not the cap itself.
    QVERIFY2(win.logBlockCountForTest() <= 200 + 1000 + 1,
             qPrintable(QStringLiteral("log pane held %1 blocks for a cap of 200")
                            .arg(win.logBlockCountForTest())));
    QVERIFY(win.logBlockCountForTest() >= 200);
}

void TestMainWindow::log_pane_keeps_the_newest_lines()
{
    MainWindow win;
    win.setLogBlockCapForTest(50);

    for (int i = 0; i < 3000; ++i)
        win.log(QStringLiteral("line %1").arg(i));

    const QString kept = win.findChild<QTextBrowser *>(QStringLiteral("logBrowser"))->toPlainText();
    QVERIFY2(kept.contains(QStringLiteral("line 2999")), "the newest line was trimmed away");
    QVERIFY2(!kept.contains(QStringLiteral("line 0\n")), "the oldest line survived the trim");
}

//! The foreground colour actually applied to the last character of the pane.
//! logError() used to emit an HTML fragment; it now sets a QTextCharFormat, so
//! the "errors are red" contract needs an assertion of its own.
static QColor lastLogColour(const QTextDocument *document)
{
    QTextBlock const last = document->lastBlock();
    QColor colour;
    for (QTextBlock::iterator it = last.begin(); !it.atEnd(); ++it) {
        QTextFragment const fragment = it.fragment();
        if (fragment.isValid())
            colour = fragment.charFormat().foreground().color();
    }
    return colour;
}

static int longestLogBlock(const QTextDocument *document)
{
    int longest = 0;
    for (QTextBlock block = document->begin(); block.isValid(); block = block.next())
        longest = qMax(longest, block.length() - 1); // exclude the block separator
    return longest;
}

void TestMainWindow::log_pane_bounds_fragments_without_newlines()
{
    MainWindow win;
    const int blockCharacterCap = win.logMaxBlockCharactersForTest();

    win.log(QStringLiteral("old-marker"), false);
    const QString fragment(100, QLatin1Char('*'));
    for (int i = 0; i < 2000; ++i)
        win.log(fragment, false);
    win.log(QStringLiteral("new-marker"), false);

    QTextBrowser *browser = win.findChild<QTextBrowser *>(QStringLiteral("logBrowser"));
    QVERIFY(browser);
    QVERIFY2(win.logBlockCountForTest() > 1, "the fragment stream remained one block");
    QCOMPARE(longestLogBlock(browser->document()), blockCharacterCap);

    QString kept = browser->toPlainText();
    kept.remove(QRegularExpression("\\[\\d{2}:\\d{2}:\\d{2}\\.\\d{3}\\] "));
    kept.remove(QLatin1Char('\n')); // only the deliberate safety boundaries
    QCOMPARE(kept,
             QStringLiteral("old-marker") + QString(200000, QLatin1Char('*'))
                 + QStringLiteral("new-marker"));
}

void TestMainWindow::log_pane_bounds_one_large_fragment_without_newline()
{
    MainWindow win;
    const QString payload(200021, QLatin1Char('x'));
    win.log(payload, false);

    QTextBrowser *browser = win.findChild<QTextBrowser *>(QStringLiteral("logBrowser"));
    QVERIFY(browser);
    QVERIFY(win.logBlockCountForTest() > 1);
    QCOMPARE(longestLogBlock(browser->document()), win.logMaxBlockCharactersForTest());

    QString kept = browser->toPlainText();
    kept.remove(QRegularExpression("\\[\\d{2}:\\d{2}:\\d{2}\\.\\d{3}\\] "));
    kept.remove(QLatin1Char('\n'));
    QCOMPARE(kept, payload);
}

void TestMainWindow::log_pane_fragment_splitting_preserves_text_boundaries()
{
    MainWindow win;
    const int cap = win.logMaxBlockCharactersForTest();
    const QString emoji = QString::fromUtf8("\xF0\x9F\x99\x82");
    const QString payload = QString(cap - 1, QLatin1Char('a')) + emoji
        + QStringLiteral("b\r\nc\rd\ne") + QChar(0x2028) + QStringLiteral("f") + QChar(0x2029)
        + QString(cap + 3, QLatin1Char('z'));
    win.log(payload, false);

    QTextBrowser *browser = win.findChild<QTextBrowser *>(QStringLiteral("logBrowser"));
    QVERIFY(browser);
    QVERIFY(longestLogBlock(browser->document()) <= cap);
    for (QTextBlock block = browser->document()->begin(); block.isValid(); block = block.next()) {
        const QString text = block.text();
        QVERIFY2(text.isEmpty() || !text.front().isLowSurrogate(),
                 "a block starts with the low half of a surrogate pair");
        QVERIFY2(text.isEmpty() || !text.back().isHighSurrogate(),
                 "a block ends with the high half of a surrogate pair");
    }

    QString flattened;
    for (QTextBlock block = browser->document()->begin(); block.isValid(); block = block.next())
        flattened += block.text();
    QString expected = payload;
    expected.remove(QLatin1Char('\r'));
    expected.remove(QLatin1Char('\n'));
    expected.remove(QChar(0x2028));
    expected.remove(QChar(0x2029));
    flattened.remove(QRegularExpression("\\[\\d{2}:\\d{2}:\\d{2}\\.\\d{3}\\] "));
    QCOMPARE(flattened, expected);
}

void TestMainWindow::vpn_affordances_follow_platform_support()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    const bool supported = VpnManager::vpnPlatformSupported();
    // Its page is in the list or not, and the box of each server with it.
    auto *nav = window->settingsPage()->findChild<QListWidget *>("settingsNav");
    QCOMPARE(!nav->item(static_cast<int>(SettingsPage::Page::Vpn))->isHidden(), supported);
    bool offered = !supported;
    QVERIFY(fillServer(window, -1, [&offered](ServerEditDialog *dialog) {
        dialog->findChild<QLineEdit *>("serverHostEdit")->setText("one.example");
        offered = dialog->findChild<QCheckBox *>("serverUseVpnCB")->isVisibleTo(dialog);
    }));
    QCOMPARE(offered, supported);
}

void TestMainWindow::log_pane_bounds_whole_lines_and_errors()
{
    MainWindow win;
    const int cap = win.logMaxBlockCharactersForTest();
    QTextBrowser *browser = win.findChild<QTextBrowser *>(QStringLiteral("logBrowser"));
    QVERIFY(browser);

    // A newline-terminated line far longer than one block.
    win.log(QString(cap * 4 + 17, QLatin1Char('a')), true);
    QVERIFY2(win.logBlockCountForTest() > 1, "a long whole line stayed in one block");
    QCOMPARE(longestLogBlock(browser->document()), cap);

    // The same through logError(), which used to build an HTML fragment.
    const QString marker = QStringLiteral("ERR-MARKER");
    win.logError(QString(cap * 3, QLatin1Char('b')) + marker);
    QCOMPARE(longestLogBlock(browser->document()), cap);
    QVERIFY2(browser->toPlainText().contains(marker),
             "the error text did not survive the bounded insertion");
    QCOMPARE(lastLogColour(browser->document()), QColor(Qt::red));

    // And an ordinary line that follows must not inherit the error colour.
    win.log(QStringLiteral("back to normal"), true);
    QVERIFY2(lastLogColour(browser->document()) != QColor(Qt::red),
             "a plain log line was rendered with the error colour");
}

void TestMainWindow::log_pane_shows_markup_as_plain_text()
{
    MainWindow win;
    QTextBrowser *browser = win.findChild<QTextBrowser *>(QStringLiteral("logBrowser"));
    QVERIFY(browser);

    // Pinned deliberately: rendering markup here would also mean rendering it
    // in the file names the log is full of, which is the caller's text and not
    // ngPost's. Emphasis belongs in a QTextCharFormat -- see logError().
    win.log(QStringLiteral("<h3>Start Post #1: movie.nzb</h3>"), true);
    QVERIFY2(browser->document()->toPlainText().contains(
                 QStringLiteral("<h3>Start Post #1: movie.nzb</h3>")),
             qPrintable(browser->document()->toPlainText()));
}

void TestMainWindow::no_log_call_passes_html_markup()
{
    // Only the tags a log line would plausibly carry, so a message that merely
    // says "a < b" is not an offender.
    static QRegularExpression const markupInLogCall(QStringLiteral(
        R"(_log\s*\(\s*(?:tr|QStringLiteral|QString)\s*\()"
        R"("[^"]*<\s*/?\s*(?:h[1-6]|b|i|u|p|br|div|span|font|a|em|strong|pre|code)\b)"));

    QStringList offenders;
    QDirIterator it(QStringLiteral(NGPOST_SOURCE_ROOT "/src"),
                    QStringList{ QStringLiteral("*.cpp") },
                    QDir::Files,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        QString const path = it.next();
        QFileInfo const info(path);
        // Generated and build-tree copies are not sources anyone edits.
        if (info.fileName().startsWith(QStringLiteral("moc_"))
            || path.contains(QStringLiteral("/build/")))
            continue;

        QFile file(path);
        if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
            continue;

        QRegularExpressionMatchIterator m = markupInLogCall.globalMatch(
            QString::fromUtf8(file.readAll()));
        while (m.hasNext())
            offenders << QStringLiteral("%1: %2").arg(info.fileName(),
                                                      m.next().captured().simplified());
    }

    QVERIFY2(offenders.isEmpty(),
             qPrintable(QStringLiteral("log messages carrying markup:\n%1")
                            .arg(offenders.join(QLatin1Char('\n')))));
}

#ifdef Q_OS_MACOS
namespace
{
//! macOS CI prints no stack for a crash. Installed before QTest::qExec, this
//! handler is the one QtTest chains back to once it has said which signal came:
//! it writes the frames to stderr, then lets the crash go on.
extern "C" void printCrashStack(int signum)
{
    void *frames[64];
    const int count = ::backtrace(frames, 64);
    static const char header[] = "----- stack of the crash -----\n";
    [[maybe_unused]] const auto written = ::write(2, header, sizeof header - 1);
    ::backtrace_symbols_fd(frames, count, 2);
    ::signal(signum, SIG_DFL);
    ::raise(signum);
}

void printStackOnCrash()
{
    void *warm[1];
    ::backtrace(warm, 1); // loads what backtrace() needs before any crash
    for (const int sig : { SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE })
        ::signal(sig, &printCrashStack);
}
} // namespace
#endif

int main(int argc, char **argv)
{
    // Queue runtimes run their tools under this binary, as under ngPost (lot C5.6).
    if (argc > 1 && std::strcmp(argv[1], toolsupervisor::kSwitch) == 0)
        return toolsupervisor::run(argc, argv);
#ifdef Q_OS_MACOS
    printStackOnCrash();
#endif
    QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication app(argc, argv);
    if (app.arguments().size() == 3 && app.arguments().at(1) == "--ngpost-test-shutdown") {
        QFile marker(app.arguments().at(2));
        if (!marker.open(QIODevice::WriteOnly | QIODevice::Append))
            return 1;
        // Leave an observable empty file before writing: existence is not completion.
        QThread::msleep(100);
        marker.write("shutdown\n");
        return 0;
    }
    const auto helperName = QFileInfo(app.applicationFilePath()).fileName();
    if (helperName.startsWith("ngpost-opencl-")) {
        QFile output;
        if (!output.open(stdout, QIODevice::WriteOnly))
            return 2;
        if (!app.arguments().contains("--opencl-list")) {
            output.write("ParPar test helper\n");
            return 0;
        }
        if (helperName.contains("slow"))
            QThread::msleep(400);
        if (helperName.contains("failed")) {
            output.write("Error: Could not load OpenCL runtime\n");
            return 1;
        }
        if (helperName.contains("invalid")) {
            output.write("not a device listing\n");
            return 0;
        }
        if (helperName.contains("none"))
            output.write("{\"platforms\":[]}");
        else if (helperName.contains("offline"))
            output.write(
                R"({"platforms":[{"devices":[{"name":"Offline","type":"GPU","available":false,"supported":true}]}]})");
        else
            output.write(
                R"({"platforms":[{"devices":[{"name":"Microsoft Basic Render Driver","type":"CPU","available":true,"supported":true}]}]})");
        return 0;
    }
    if (helperName.startsWith("ngpost-controlled-")) {
        if (app.arguments().contains("--help"))
            return 0;
        std::signal(SIGTERM, SIG_IGN);
        QFile started(app.applicationFilePath() + ".started");
        if (!started.open(QIODevice::WriteOnly))
            return 2;
        started.close();
        QElapsedTimer deadline;
        deadline.start();
        while (!QFile::exists(app.applicationFilePath() + ".release") && deadline.elapsed() < 15000)
            QThread::msleep(10);
        for (const QString &arg : app.arguments()) {
            if (!arg.endsWith(".rar") && !arg.endsWith(".par2"))
                continue;
            QFile output(arg);
            if (!output.open(QIODevice::WriteOnly))
                return 2;
            return output.write(QByteArray(8192, 'x')) == 8192 ? 0 : 3;
        }
        return 4;
    }
    if (QFileInfo(app.applicationFilePath()).fileName().startsWith("ngpost-recording-")) {
        const auto args = app.arguments().mid(1);
        if (args.isEmpty() || args.contains("--help"))
            return 0;
        if (helperName.contains("fail"))
            return 9;
        QFile recorded(app.applicationFilePath() + ".args");
        if (!recorded.open(QIODevice::WriteOnly))
            return 1;
        recorded.write(args.join('\n').toUtf8());
        recorded.close();
        for (const auto &arg : args) {
            if (!arg.endsWith(".rar") && !arg.endsWith(".par2"))
                continue;
            QFile output(arg);
            if (!output.open(QIODevice::WriteOnly))
                return 2;
            return output.write(QByteArray(8192, 'x')) == 8192 ? 0 : 3;
        }
        return 4;
    }
    TestMainWindow test;
    return QTest::qExec(&test, argc, argv);
}
#include "tst_MainWindow.moc"

void TestMainWindow::post_all_tabs_submits_only_prepared_posts()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "15" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    const QString conf =
        QString("GROUPS = alt.binaries.test\nthread = 1\nTMP_DIR = %1\nnzbPath = "
                "%1\n[server]\nhost = 127.0.0.1\nport = %2\nssl = false\nconnection = 1\n")
            .arg(sandbox.rootPath())
            .arg(mock.port());
    auto *window = bootWindow(ngPost, conf, &err);
    QVERIFY2(window, qPrintable(err));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *button = window->findChild<QPushButton *>("postAllTabsButton");
    QVERIFY(button && tabs);
    QVERIFY(!button->isEnabled());
    auto *first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    auto *second = window->addNewQuickTab();
    auto *third = window->addNewQuickTab();
    auto *missing = window->addNewQuickTab();
    window->addNewQuickTab(); // empty, deliberately ignored
    QStringList completionOrder;
    const QList<PostingWidget *> posts{ first, second, third, missing };
    for (int i = 0; i < posts.size(); ++i) {
        const QString path = sandbox.rootPath() + QString("/input%1.bin").arg(i);
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(160000, char('a' + i)));
        f.close();
        posts[i]->addPath(path, 0);
        connect(posts[i], &PostingWidget::submissionEligibilityChanged, window, [&, i] {
            if (posts[i]->isPostingFinished() && !completionOrder.contains(QString::number(i)))
                completionOrder << QString::number(i);
        });
        if (posts[i] == missing)
            QVERIFY(QFile::remove(path));
    }
    // The visual order, not the job number or creation order, controls submission.
    tabs->tabBar()->moveTab(tabs->indexOf(third), tabs->indexOf(second));
    QVERIFY(button->isEnabled());
    button->click();
    if (ngPost.queueEngineEnabled()) {
        // D12 (lot C7a.6): the prepared tabs leave the bar for the queue, in
        // their visual order; the one with a missing file stays a draft.
        for (PostingWidget *sent : { first, second, third })
            QCOMPARE(tabs->indexOf(sent), -1);
        QVERIFY(tabs->indexOf(missing) >= 0 && !missing->isPosting());
        QStringList names;
        for (const queue::QueueEntry &entry : ngPost.postQueue()->snapshot())
            names << entry.name;
        QCOMPARE(names, QStringList({ "input0", "input2", "input1" }));
        QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs() && mock.receivedArticles().size() == 3,
                                 20000);
        return;
    }
    QVERIFY(first->isPosting());
    QVERIFY(second->isPosting());
    QVERIFY(third->isPosting());
    QVERIFY(!missing->isPosting());
    button->click(); // the missing-file tab cannot duplicate or stop queued jobs
    QTRY_VERIFY_WITH_TIMEOUT(first->isPostingFinished() && second->isPostingFinished()
                                 && third->isPostingFinished(),
                             20000);
    QCOMPARE(completionOrder, QStringList({ "0", "2", "1" }));
    QCOMPARE(mock.receivedArticles().size(), 3);
    QVERIFY(!missing->isPostingFinished());
    window->closeTab(missing);
    QVERIFY(!button->isEnabled());
    // A retained finished tab can be cleared and used for a new post.
    QVERIFY(QMetaObject::invokeMethod(first, "onClearFilesClicked", Qt::DirectConnection));
    const QString path = sandbox.rootPath() + "/again.bin";
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("again");
    f.close();
    first->addPath(path, 0);
    QVERIFY(button->isEnabled());
    button->click();
    QTRY_VERIFY_WITH_TIMEOUT(first->isPostingFinished(), 15000);
    QCOMPARE(mock.receivedArticles().size(), 4);
}

void TestMainWindow::par2_dialog_defaults_overrides_and_cancel()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    // This executable accepts --help on all test platforms; no PAR2 generation is needed here.
    const auto conf = QString("GROUPS = alt.binaries.test\nPAR2_PCT = 8\nPAR2_TOOL = "
                              "par2cmdline\nPAR2_PATH = %1\nPAR2_ARGS = c -r8 -s65536 -l\n")
                          .arg(QCoreApplication::applicationFilePath());
    auto *window = bootWindow(ngPost, conf, &err);
    QVERIFY2(window, qPrintable(err));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    auto *second = window->addNewQuickTab();
    auto *firstPct = first->findChild<QSpinBox *>("redundancySB");
    auto *secondPct = second->findChild<QSpinBox *>("redundancySB");
    QComboBox *autoRate = autoPar2(window->findChild<AutoPostWidget *>());
    QCOMPARE(autoRate->currentIndex(), int(kAutoGeneralRate));
    QCOMPARE(firstPct->value(), -1);
    firstPct->setValue(23);
    {
        Par2SettingsDialog dialog(&ngPost, {}, false, false, window);
        QVERIFY(dialog.findChild<QLabel *>("par2Estimate")->text().contains("Prepare a post"));
        dialog.findChild<QSpinBox *>("par2DefaultPct")->setValue(49);
        dialog.reject();
    }
    QCOMPARE(ngPost.par2DefaultPercentage(), 8u);
    QFile sample(sandbox.rootPath() + "/preview.bin");
    QVERIFY(sample.open(QIODevice::WriteOnly));
    sample.write(QByteArray(1048576, 'p'));
    sample.close();
    {
        Par2SettingsDialog dialog(&ngPost, { QFileInfo(sample) }, true, true, window);
        dialog.findChild<QSpinBox *>("par2DefaultPct")->setValue(15);
        QTRY_VERIFY(dialog.findChild<QLabel *>("par2Estimate")->text().contains("source blocks"));
        QVERIFY(dialog.findChild<QLabel *>("par2Estimate")->text().contains("override"));
        dialog.accept();
        QCOMPARE(dialog.result(), int(QDialog::Accepted));
    }
    QCOMPARE(ngPost.par2DefaultPercentage(), 15u);
    QCOMPARE(firstPct->value(), 23);
    QCOMPARE(secondPct->value(), -1);
    QVERIFY(secondPct->text().contains("15"));
    QVERIFY(autoRate->currentText().contains("15"));
    window->takeSettings();
    ngPost.saveConfig();
    QFile config(PathHelper::configFilePath());
    QVERIFY(config.open(QIODevice::ReadOnly | QIODevice::Text));
    const auto saved = config.readAll();
    config.close();
    QVERIFY(saved.contains("PAR2_PCT = 15\n"));
    QVERIFY(saved.contains("PAR2_TOOL = par2cmdline\n"));
    {
        Par2SettingsDialog dialog(&ngPost, {}, false, false, window);
        dialog.accept(); // no change must not rewrite arguments or configuration
    }
    QVERIFY(config.open(QIODevice::ReadOnly | QIODevice::Text));
    QCOMPARE(config.readAll(), saved);
    config.close();
    autoRate->setCurrentIndex(kAutoOwnRate);
    auto *autoPct = window->autoWidget()->findChild<QSpinBox *>("redundancySB");
    autoPct->setValue(31);
    {
        Par2SettingsDialog dialog(&ngPost,
                                  { QFileInfo(sandbox.rootPath() + "/missing") },
                                  false,
                                  false,
                                  window);
        QTRY_VERIFY(
            dialog.findChild<QLabel *>("par2Estimate")->text().contains("could not be read"));
        dialog.findChild<QSpinBox *>("par2DefaultPct")->setValue(19);
        dialog.accept();
    }
    QCOMPARE(autoPct->value(), 31);
    QCOMPARE(firstPct->value(), 23);
    QVERIFY(secondPct->text().contains("19"));
}

void TestMainWindow::par2_dialog_preserves_exact_volume_bytes()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    const auto conf = QString(
                          "GROUPS = alt.binaries.test\nPAR2_PCT = 8\nPAR2_TOOL = parpar\n"
                          "PAR2_PATH = %1\nPAR2_ARGS = -r8% -s32B --max-input-slices=32B -p<32B\n")
                          .arg(QCoreApplication::applicationFilePath());
    auto *window = bootWindow(ngPost, conf, &error);
    QVERIFY2(window, qPrintable(error));
    Par2SettingsDialog dialog(&ngPost, {}, false, false, window);
    dialog.findChild<QSpinBox *>("par2DefaultPct")->setValue(12);
    dialog.accept();
    QCOMPARE(dialog.result(), int(QDialog::Accepted));
    QFile config(PathHelper::configFilePath());
    QVERIFY(config.open(QIODevice::ReadOnly | QIODevice::Text));
    QVERIFY(config.readAll().contains("PAR2_ARGS = -r12% -s32B --max-input-slices=32B -p<32B\n"));
}

void TestMainWindow::par2_dialog_detects_real_gpu()
{
    const auto deviceId = qEnvironmentVariable("NGPOST_TEST_OPENCL_DEVICE");
    if (deviceId.isEmpty())
        QSKIP("Set NGPOST_TEST_OPENCL_DEVICE to test a real OpenCL GPU.");
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto executable = par2::findExecutable(par2::Tool::ParPar);
    QVERIFY(!executable.isEmpty());
    QString error;
    auto *window = bootWindow(ngPost,
                              QString(
                                  "GROUPS = alt.binaries.test\nPAR2_TOOL = parpar\nPAR2_PATH = %1\n"
                                  "PAR2_PCT = 10\nPAR2_ARGS = -s1M --auto-slice-size -r10%\n")
                                  .arg(executable),
                              &error);
    QVERIFY2(window, qPrintable(error));
    Par2SettingsDialog dialog(&ngPost, {}, false, false, window);
    dialog.findChild<QCheckBox *>("par2Gpu")->setChecked(true);
    auto *devices = dialog.findChild<QComboBox *>("par2GpuDevice");
    dialog.findChild<QPushButton *>("par2FindGpus")->click();
    QTRY_VERIFY_WITH_TIMEOUT(devices->findData(deviceId) >= 0, 10000);
    devices->setCurrentIndex(devices->findData(deviceId));
    QVERIFY(!devices->currentText().isEmpty());
    dialog.accept();
    QCOMPARE(dialog.result(), int(QDialog::Accepted));
    QFile config(PathHelper::configFilePath());
    QVERIFY(config.open(QIODevice::ReadOnly | QIODevice::Text));
    const auto saved = config.readAll();
    QVERIFY(saved.contains("--opencl-process=100%"));
    QVERIFY(saved.contains("--opencl-device " + deviceId.toUtf8()));
}

void TestMainWindow::par2_dialog_refuses_gpu_without_opencl()
{
#ifdef Q_OS_WIN
    QSKIP("The stub tool below is a POSIX shell script.");
#else
    HomeSandbox sandbox;
    QTemporaryDir stubDir;
    QVERIFY(stubDir.isValid());
    // ParPar on a machine without any OpenCL driver: "--opencl-list" succeeds
    // and lists nothing, and a real run would then stop with "Unable to obtain
    // OpenCL device info" after writing no par2 at all, aborting the post.
    const QString stub = stubDir.filePath(QStringLiteral("parpar"));
    QFile file(stub);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Text));
    file.write("#!/bin/sh\n"
               "case \"$1\" in\n"
               "--opencl-list) echo '{\"type\":\"opencl_list\",\"platforms\":[]}' ;;\n"
               "*) echo 'ParPar v0.0.0-stub' ;;\n"
               "esac\n");
    file.close();
    QVERIFY(file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              QString(
                                  "GROUPS = alt.binaries.test\nPAR2_TOOL = parpar\nPAR2_PATH = %1\n"
                                  "PAR2_PCT = 10\nPAR2_ARGS = -s1M --auto-slice-size -r10%\n")
                                  .arg(stub),
                              &error);
    QVERIFY2(window, qPrintable(error));
    Par2SettingsDialog dialog(&ngPost, {}, false, false, window);
    auto *save = dialog.findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Save);
    auto *status = dialog.findChild<QLabel *>("par2Status");
    QVERIFY(save->isEnabled());
    dialog.findChild<QCheckBox *>("par2Gpu")->setChecked(true);
    // The listing is asynchronous: Save has to close once the answer arrives.
    QTRY_VERIFY_WITH_TIMEOUT(!save->isEnabled(), 10000);
    QVERIFY(status->text().contains(QStringLiteral("OpenCL")));
    dialog.accept();
    QCOMPARE(dialog.result(), 0); // still open, and nothing written
    QFile config(PathHelper::configFilePath());
    QVERIFY(config.open(QIODevice::ReadOnly | QIODevice::Text));
    QVERIFY(!config.readAll().contains("--opencl-process"));
    // The choice is the user's to undo, and Save comes back with it.
    dialog.findChild<QCheckBox *>("par2Gpu")->setChecked(false);
    QVERIFY(save->isEnabled());
    dialog.accept();
    QCOMPARE(dialog.result(), int(QDialog::Accepted));
#endif
}

static QString openClHelper(const QString &directory, const QString &mode)
{
    auto path = directory + "/ngpost-opencl-" + mode;
#ifdef Q_OS_WIN
    path += ".exe";
#endif
    return QFile::copy(QCoreApplication::applicationFilePath(), path) ? path : QString();
}

void TestMainWindow::par2_dialog_checks_opencl_data()
{
    QTest::addColumn<QString>("mode");
    QTest::addColumn<bool>("usable");
    for (const auto *mode : { "none", "failed", "invalid", "offline", "slow-cpu" })
        QTest::newRow(mode) << QString::fromLatin1(mode)
                            << (QString::fromLatin1(mode) == "slow-cpu");
}

void TestMainWindow::par2_dialog_checks_opencl()
{
    QFETCH(QString, mode);
    QFETCH(bool, usable);
    HomeSandbox sandbox;
    const auto stub = openClHelper(sandbox.rootPath(), mode);
    QVERIFY(!stub.isEmpty());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(
        ngPost,
        QString("GROUPS = alt.binaries.test\nPAR2_TOOL = parpar\nPAR2_PATH = %1\n"
                "PAR2_PCT = 10\nPAR2_ARGS = -s1M --auto-slice-size -r10% --opencl-process=100%\n")
            .arg(stub),
        &error);
    QVERIFY2(window, qPrintable(error));
    Par2SettingsDialog dialog(&ngPost, {}, false, false, window);
    auto *save = dialog.findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Save);
    auto *devices = dialog.findChild<QComboBox *>("par2GpuDevice");
    QVERIFY(!save->isEnabled()); // the asynchronous probe must finish first
    dialog.accept();
    QCOMPARE(dialog.result(), 0);
    QTRY_VERIFY_WITH_TIMEOUT(!devices->toolTip().isEmpty(), 10000);
    QCOMPARE(save->isEnabled(), usable);
    if (usable) {
        QVERIFY(devices->findData("0:0") >= 0); // CPU OpenCL is a usable choice
        devices->setCurrentIndex(devices->findData("0:0"));
        dialog.accept();
        QCOMPARE(dialog.result(), int(QDialog::Accepted));
        QFile config(PathHelper::configFilePath());
        QVERIFY(config.open(QIODevice::ReadOnly));
        QVERIFY(config.readAll().contains("--opencl-device 0:0"));
    } else {
        dialog.accept();
        QCOMPARE(dialog.result(), 0);
        dialog.findChild<QCheckBox *>("par2Gpu")->setChecked(false);
        QVERIFY(save->isEnabled());
    }
}

void TestMainWindow::par2_dialog_rechecks_changed_opencl_tool()
{
    HomeSandbox sandbox;
    const auto failed = openClHelper(sandbox.rootPath(), "failed");
    const auto cpu = openClHelper(sandbox.rootPath(), "slow-cpu");
    QVERIFY(!failed.isEmpty() && !cpu.isEmpty());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              QString(
                                  "GROUPS = alt.binaries.test\nPAR2_TOOL = parpar\nPAR2_PATH = %1\n"
                                  "PAR2_ARGS = -s1M --auto-slice-size --opencl-process=100%\n")
                                  .arg(failed),
                              &error);
    QVERIFY2(window, qPrintable(error));
    Par2SettingsDialog dialog(&ngPost, {}, false, false, window);
    auto *path = dialog.findChild<QLineEdit *>("par2Path");
    auto *devices = dialog.findChild<QComboBox *>("par2GpuDevice");
    auto *save = dialog.findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Save);
    QTRY_VERIFY_WITH_TIMEOUT(!devices->toolTip().isEmpty(), 10000);
    QVERIFY(!save->isEnabled());
    path->setText(cpu);
    QVERIFY(devices->toolTip().isEmpty());
    QVERIFY(!save->isEnabled());
    QTRY_VERIFY_WITH_TIMEOUT(save->isEnabled(), 10000);
    QVERIFY(devices->findData("0:0") >= 0);
    path->setText(failed);
    QVERIFY(devices->findData("0:0") < 0); // previous executable's list was discarded
    QVERIFY(!save->isEnabled());
    QTRY_VERIFY_WITH_TIMEOUT(!devices->toolTip().isEmpty(), 10000);
    QVERIFY(!save->isEnabled());
    // An obsolete slow result must not override the new executable's failure.
    path->setText(cpu);
    QTest::qWait(100);
    path->setText(failed);
    QTRY_VERIFY_WITH_TIMEOUT(!devices->toolTip().isEmpty(), 10000);
    QTest::qWait(500);
    QVERIFY(!save->isEnabled());
    QVERIFY(devices->findData("0:0") < 0);
}

void TestMainWindow::par2_dialog_runs_a_typed_path_only_once_typing_ends()
{
#ifdef Q_OS_WIN
    QSKIP("The stub tool below is a POSIX shell script.");
#else
    HomeSandbox sandbox;
    const QString calls = sandbox.rootPath() + "/calls.log";
    const QString prefix = sandbox.rootPath() + "/par2";
    const QString typed = prefix + "-stub";
    for (const QString &stub : { prefix, typed }) {
        QFile file(stub);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Text));
        file.write(QString("#!/bin/sh\necho \"$0\" >> '%1'\necho 'par2cmdline stub'\n")
                       .arg(calls)
                       .toUtf8());
        file.close();
        QVERIFY(file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              QStringLiteral(
                                  "GROUPS = alt.binaries.test\nPAR2_TOOL = par2cmdline\n"),
                              &error);
    QVERIFY2(window, qPrintable(error));
    Par2SettingsDialog dialog(&ngPost, {}, false, false, window);
    auto *path = dialog.findChild<QLineEdit *>("par2Path");
    dialog.findChild<QComboBox *>("par2PathMode")->setCurrentIndex(1);
    QVERIFY(path->text().isEmpty());
    for (const QChar c : typed)
        path->insert(QString(c));
    QCOMPARE(path->text(), typed);
    QTest::qWait(500);
    QVERIFY2(!QFile::exists(calls), "a path was run while it was still being typed");

    emit path->editingFinished();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(calls), 5000);
    QFile log(calls);
    QVERIFY(log.open(QIODevice::ReadOnly | QIODevice::Text));
    QCOMPARE(QString::fromUtf8(log.readAll()), typed + "\n");
#endif
}

void TestMainWindow::par2_dialog_multipar_clears_inexact_check_hint()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(
        ngPost,
        QString("GROUPS = alt.binaries.test\nPAR2_TOOL = multipar\nPAR2_PATH = %1\n"
                "PAR2_PCT = 10\nPAR2_ARGS = c /ss1048576 /rr10\nPAR2_BLOCK_SIZE = 1048576\n")
            .arg(QCoreApplication::applicationFilePath()),
        &error);
    QVERIFY2(window, qPrintable(error));
    Par2SettingsDialog dialog(&ngPost, {}, false, false, window);
    dialog.findChild<QSpinBox *>("par2DefaultPct")->setValue(12);
    dialog.accept();
    QCOMPARE(dialog.result(), int(QDialog::Accepted));
    QFile config(PathHelper::configFilePath());
    QVERIFY(config.open(QIODevice::ReadOnly));
    const auto saved = config.readAll();
    QVERIFY(!QRegularExpression("(?m)^PAR2_BLOCK_SIZE\\s*=\\s*1048576")
                 .match(QString::fromUtf8(saved))
                 .hasMatch());
    QVERIFY(saved.contains("/ss1048576"));
}

void TestMainWindow::sizing_dialogs_translations_fit_data()
{
    QTest::addColumn<QString>("language");
    for (const auto *language : { "en", "fr", "de", "es", "nl", "pt", "zh" })
        QTest::newRow(language) << QString::fromLatin1(language);
}

void TestMainWindow::sizing_dialogs_translations_fit()
{
    QFETCH(QString, language);
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nRAR_SIZE = 250\nRAR_MAX = 99\n"
                                      "PAR2_TOOL = par2cmdline\nPAR2_PATH = %1\nPAR2_PCT = 10\n")
                                  .arg(QCoreApplication::applicationFilePath()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    QTranslator translator;
    QVERIFY(translator.load(":/lang/ngPost_" + language + ".qm"));
    qApp->installTranslator(&translator);
    auto inspect = [&](QDialog &dialog, const QString &name) {
        dialog.show();
        QVERIFY(QTest::qWaitForWindowExposed(&dialog));
        if (name.startsWith("par2")) {
            const auto available = dialog.screen()->availableGeometry().size();
            QTRY_VERIFY(dialog.frameGeometry().height() <= available.height());
            QTRY_VERIFY(dialog.frameGeometry().width() <= available.width());
            for (auto *field : dialog.findChildren<QWidget *>()) {
                if (!field->isVisible())
                    continue;
                // Embedded editors use their parent's frame and deliberately
                // have less height than a standalone QLineEdit's size hint.
                if (qobject_cast<QAbstractSpinBox *>(field->parentWidget())
                    || qobject_cast<QComboBox *>(field->parentWidget()))
                    continue;
                if (qobject_cast<QComboBox *>(field) || qobject_cast<QAbstractSpinBox *>(field)
                    || qobject_cast<QLineEdit *>(field) || qobject_cast<QPlainTextEdit *>(field)) {
                    // The style sheet gives the spin boxes one height for all.
                    QTRY_VERIFY2(field->height() >= qMin(field->minimumSizeHint().height(),
                                                         field->maximumHeight()),
                                 qPrintable(field->objectName()));
                    QVERIFY(field->height() >= field->fontMetrics().height());
                    auto *scroll = dialog.findChild<QScrollArea *>("par2SettingsScroll");
                    if (scroll && scroll->widget()->isAncestorOf(field))
                        QTRY_VERIFY2(field->mapTo(scroll->widget(), QPoint()).x() + field->width()
                                         <= scroll->widget()->width(),
                                     qPrintable(field->objectName()));
                }
            }
        }
        for (auto *label : dialog.findChildren<QLabel *>()) {
            if (!label->wordWrap() || !label->isVisible())
                continue;
            QTRY_VERIFY2(label->height() >= label->heightForWidth(label->width()),
                         qPrintable(label->text()));
        }
        for (auto *box : dialog.findChildren<QDialogButtonBox *>())
            for (auto *button : box->buttons()) {
                QVERIFY(button->isVisible());
                QVERIFY(dialog.rect().contains(
                    QRect(button->mapTo(&dialog, QPoint()), button->size())));
            }
        const auto directory = qEnvironmentVariable("NGPOST_TEST_SCREENSHOT_DIR");
        if (!directory.isEmpty()) {
            QVERIFY(QDir().mkpath(directory));
            QVERIFY(dialog.grab().save(directory + '/' + name + '-' + language + ".png"));
        }
    };
    Par2SettingsDialog parDialog(&ngPost, {}, false, false, window);
    inspect(parDialog, "par2");
    parDialog.findChild<QToolButton *>()->setChecked(true);
    inspect(parDialog, "par2-advanced");
    auto *scroll = parDialog.findChild<QScrollArea *>("par2SettingsScroll");
    scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
    inspect(parDialog, "par2-advanced-bottom");
    // Exercise the GPU rows too: par2cmdline hides them. They must fit in the
    // basic form, including the editable device selector in every translation.
    parDialog.findChild<QToolButton *>()->setChecked(false);
    auto *tool = parDialog.findChild<QComboBox *>("par2Tool");
    tool->setCurrentIndex(tool->findData(int(par2::Tool::ParPar)));
    parDialog.findChild<QCheckBox *>("par2Gpu")->setChecked(true);
    scroll->ensureWidgetVisible(parDialog.findChild<QPushButton *>("par2FindGpus"));
    inspect(parDialog, "par2-parpar-gpu");
    tool->setCurrentIndex(tool->findData(int(par2::Tool::MultiPar)));
    scroll->ensureWidgetVisible(parDialog.findChild<QCheckBox *>("par2Gpu"));
    inspect(parDialog, "par2-multipar-gpu");
    parDialog.reject();
}

void TestMainWindow::rar_limit_value_persists_and_zero_is_rejected()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    {
        NgPost ngPost(argc, argv);
        QString err;
        auto *window = bootWindow(ngPost,
                                  "GROUPS = alt.binaries.test\nRAR_SIZE = 250\nRAR_MAX = 99\n",
                                  &err);
        QVERIFY2(window, qPrintable(err));
        PackingSettings &dialog = packingSettings(window);
        auto *maximum = dialog.findChild<QSpinBox *>("rarMaxSB");
        auto *enabled = dialog.findChild<QCheckBox *>("rarMaxCB");
        QVERIFY(maximum && enabled);
        QCOMPARE(maximum->minimum(), 1);
        maximum->setValue(42);
        QVERIFY(dialog.findChild<QLabel *>("volumeHelpLabel")->text().contains("priority"));
        window->showSettings(true);
        window->settingsPage()->showPage(SettingsPage::Page::Preparation);
        dialog.findChild<QPushButton *>("packingAdvancedButton")->setChecked(true);
        window->show();
        auto *help = dialog.findChild<QLabel *>("volumeHelpLabel");
        QTRY_VERIFY(help->height() >= help->heightForWidth(help->width()));
        takePacking(ngPost, dialog);
        PackingSettings &again = packingSettings(window);
        QCOMPARE(again.findChild<QSpinBox *>("rarMaxSB")->value(), 42);
        again.findChild<QCheckBox *>("rarMaxCB")->setChecked(false);
        QVERIFY(!again.findChild<QSpinBox *>("rarMaxSB")->isEnabled());
        takePacking(ngPost, again);
        QFile file(PathHelper::configFilePath());
        QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
        QVERIFY(file.readAll().contains("#RAR_MAX = 42\n"));
    }
    {
        NgPost restarted(argc, argv);
        QVERIFY(restarted.parseDefaultConfig().isEmpty());
        PackingSettings dialog(&restarted);
        QCOMPARE(dialog.findChild<QSpinBox *>("rarMaxSB")->value(), 42);
        QVERIFY(!dialog.findChild<QCheckBox *>("rarMaxCB")->isChecked());
    }
    QFile file(PathHelper::configFilePath());
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write("RAR_MAX = 0\n");
    file.close();
    NgPost invalid(argc, argv);
    QVERIFY(invalid.parseDefaultConfig().contains("RAR_MAX"));
}

void TestMainWindow::queued_post_keeps_rar_and_par2_settings_data()
{
    QTest::addColumn<int>("requestedSize");
    QTest::addColumn<bool>("limited");
    QTest::addColumn<int>("maximum");
    QTest::addColumn<qint64>("sourceSize");
    QTest::addColumn<QString>("volumeArgument");
    QTest::addColumn<int>("increasedSize");
    QTest::newRow("fixed250") << 250 << false << 99 << 12LL * 1048576 << QString("-v250m") << 0;
    QTest::newRow("under-limit") << 250 << true << 99 << 12LL * 1048576 << QString("-v250m") << 0;
    QTest::newRow("increased") << 1 << true << 2 << 12LL * 1048576 << QString("-v7m") << 7;
    QTest::newRow("unsplit") << 0 << false << 2 << 12LL * 1048576 << QString() << 0;
    QTest::newRow("automatic") << 0 << true << 2 << 12LL * 1048576 << QString("-v7m") << 7;
    QTest::newRow("rounding-below") << 1 << true << 2 << 3LL * 1048576 - 1 << QString("-v1m") << 0;
    QTest::newRow("rounding-above") << 1 << true << 2 << 3LL * 1048576 << QString("-v2m") << 2;
}

void TestMainWindow::queued_post_keeps_rar_and_par2_settings()
{
    QFETCH(int, requestedSize);
    QFETCH(bool, limited);
    QFETCH(int, maximum);
    QFETCH(qint64, sourceSize);
    QFETCH(QString, volumeArgument);
    QFETCH(int, increasedSize);
    HomeSandbox sandbox;
    const auto root = sandbox.rootPath();
    auto helper = [&](const QString &name) {
        auto path = root + "/ngpost-recording-" + name;
#ifdef Q_OS_WIN
        path += ".exe";
#endif
        // A native executable exercises QProcess quoting and Unicode paths on
        // Windows as well as Unix. Its small recording mode lives in main().
        if (!QFile::copy(QCoreApplication::applicationFilePath(), path))
            return QString();
        return path;
    };
    const auto rar = helper(QString::fromUtf8("archive helper é"));
    const auto par = helper(QString::fromUtf8("recovery helper é"));
    QVERIFY(!rar.isEmpty() && !par.isEmpty());
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "15" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    const auto conf = QString("GROUPS = alt.binaries.test\nthread = 1\nTMP_DIR = %1\nnzbPath = %1\n"
                              "RAR_PATH = %2\nRAR_SIZE = %5\n%6RAR_MAX = %7\nPAR2_PATH = "
                              "%3\nPAR2_TOOL = par2cmdline\n"
                              "PAR2_PCT = 8\nPAR2_ARGS = c -r8 -s4096\n[server]\nhost = "
                              "127.0.0.1\nport = %4\nssl = false\nconnection = 1\n")
                          .arg(root, rar, par)
                          .arg(mock.port())
                          .arg(requestedSize)
                          .arg(limited ? "" : "#")
                          .arg(maximum);
    auto *window = bootWindow(ngPost, conf, &err);
    QVERIFY2(window, qPrintable(err));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QPointer<PostingWidget> first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QPointer<PostingWidget> second = window->addNewQuickTab();
    QFile firstFile(root + "/first.bin"), secondFile(root + "/second.bin");
    QVERIFY(firstFile.open(QIODevice::WriteOnly));
    firstFile.write(QByteArray(500000, 'a'));
    firstFile.close();
    QVERIFY(secondFile.open(QIODevice::WriteOnly));
    QVERIFY(secondFile.resize(sourceSize));
    secondFile.close();
    first->addPath(firstFile.fileName(), 0);
    second->addPath(secondFile.fileName(), 0);
    second->findChild<QCheckBox *>("compressCB")->setChecked(true);
    second->findChild<QCheckBox *>("par2CB")->setChecked(true);
    second->setPar2PercentageOverride(17);
    tabs->setCurrentWidget(second);
    window->findChild<QPushButton *>("postAllTabsButton")->click();
    QVERIFY(first->isPosting() && second->isPosting());
    // The first post is on screen from the click, not once the queue moves on;
    // with the queue engine, the queue that runs them (lot C7a.6).
    QCOMPARE(tabs->currentWidget(),
             queueTabs() ? window->queueTab() : static_cast<QWidget *>(first.data()));
    QVERIFY(!QFileInfo::exists(rar + ".args")); // the second job is still waiting
    {
        PackingSettings &dialog = packingSettings(window);
        dialog.findChild<QSpinBox *>("rarMaxSB")->setValue(20);
        takePacking(ngPost, dialog);
        Par2SettingsDialog parDialog(&ngPost, {}, false, false, window);
        auto *tool = parDialog.findChild<QComboBox *>("par2Tool");
        tool->setCurrentIndex(tool->findData(int(par2::Tool::ParPar)));
        parDialog.findChild<QLineEdit *>("par2Path")
            ->setText(QCoreApplication::applicationFilePath());
        parDialog.findChild<QSpinBox *>("par2DefaultPct")->setValue(50);
        parDialog.accept();
        QCOMPARE(parDialog.result(), int(QDialog::Accepted));
    }
    // Sent, with the queue engine their tabs go with them.
    QTRY_VERIFY_WITH_TIMEOUT((first.isNull() || first->isPostingFinished())
                                 && (second.isNull() || second->isPostingFinished()),
                             20000);
    QFile rarArgs(rar + ".args"), parArgs(par + ".args");
    QVERIFY(rarArgs.open(QIODevice::ReadOnly));
    const auto recordedRar =
        QString::fromUtf8(rarArgs.readAll()).split('\n').filter(QRegularExpression("^-v"));
    QCOMPARE(recordedRar, volumeArgument.isEmpty() ? QStringList{} : QStringList{ volumeArgument });
    QVERIFY(parArgs.open(QIODevice::ReadOnly));
    const auto recorded = parArgs.readAll().split('\n');
    QVERIFY(recorded.contains("-r17"));
    QVERIFY(recorded.contains("-s4096"));
    QVERIFY(!recorded.contains("-r50%"));
    QCOMPARE(mock.receivedArticles().size(), 3);
    bool adjustmentLogged = false;
    for (auto *log : window->findChildren<QTextBrowser *>())
        adjustmentLogged |= log->toPlainText().contains(
            QString("increased from %1 MiB to %2 MiB").arg(requestedSize).arg(increasedSize));
    QCOMPARE(adjustmentLogged, requestedSize > 0 && increasedSize > 0);
}

void TestMainWindow::post_all_continues_after_overwrite_declined_and_auto_close()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    const auto conf =
        QString("GROUPS = alt.binaries.test\nthread = 1\nAUTO_CLOSE_TABS = true\nnzbPath = %1\n"
                "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\nconnection = 1\n")
            .arg(sandbox.rootPath())
            .arg(mock.port());
    auto *window = bootWindow(ngPost, conf, &err);
    QVERIFY2(window, qPrintable(err));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QPointer<PostingWidget> second = window->addNewQuickTab();
    for (auto *post : { first, second.data() }) {
        const QString path = sandbox.rootPath() + (post == first ? "/existing.bin" : "/fresh.bin");
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("sample");
        file.close();
        post->addPath(path, 0);
    }
    const auto nzbPath = first->findChild<QLineEdit *>("nzbFileEdit")->text();
    QFile existing(nzbPath.endsWith(".nzb") ? nzbPath : nzbPath + ".nzb");
    QVERIFY(existing.open(QIODevice::WriteOnly));
    existing.write("original nzb");
    existing.close();
    bool declined = false;
    QTimer dismiss;
    connect(&dismiss, &QTimer::timeout, window, [&] {
        for (auto *widget : QApplication::topLevelWidgets())
            if (auto *question = qobject_cast<QMessageBox *>(widget)) {
                declined = true;
                question->done(QMessageBox::No);
            }
    });
    dismiss.start(10);
    window->findChild<QPushButton *>("postAllTabsButton")->click();
    dismiss.stop();
    QVERIFY(declined);
    QVERIFY(first->canSubmit());
    QTRY_VERIFY_WITH_TIMEOUT(second.isNull(), 15000);
    QCOMPARE(mock.receivedArticles().size(), 1);
    QVERIFY(existing.open(QIODevice::ReadOnly));
    QCOMPARE(existing.readAll(), QByteArray("original nzb"));
    QVERIFY(!window->findChild<QPushButton *>("postAllTabsButton")->isEnabled());
}

void TestMainWindow::legacy_bundle_paths_become_automatic()
{
#ifndef Q_OS_LINUX
    QSKIP("AppImage migration is Linux-specific");
#else
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              QStringLiteral(
                                  "GROUPS = alt.binaries.test\nPAR2_TOOL = auto\nPAR2_PCT = 10\n"
                                  "PAR2_ARGS = -s1M --auto-slice-size -r1n*0.6 -q\n"
                                  "PAR2_PATH = /tmp/.mount_ngpostOLD/usr/bin/parpar\n"
                                  "RAR_PATH = /tmp/.mount_ngpostOLD/usr/bin/rar\n"),
                              &error);
    QVERIFY2(window, qPrintable(error));
    Par2SettingsDialog parity(&ngPost, {}, false, false, window);
    QCOMPARE(parity.findChild<QComboBox *>("par2PathMode")->currentData().toInt(), 0);
    QCOMPARE(parity.findChild<QComboBox *>("par2Tool")->currentData().toInt(),
             int(par2::Tool::ParPar));
    PackingSettings &compression = packingSettings(window);
    QCOMPARE(compression.findChild<QComboBox *>("rarPathMode")->currentData().toInt(), 0);
    ngPost.saveConfig();
    QFile config(PathHelper::configFilePath());
    QVERIFY(config.open(QIODevice::ReadOnly | QIODevice::Text));
    const auto saved = config.readAll();
    QVERIFY(saved.contains("PAR2_SOURCE = auto\n"));
    QVERIFY(saved.contains("PAR2_TOOL = parpar\n"));
    QVERIFY(saved.contains("RAR_SOURCE = auto\n"));
    QVERIFY(!saved.contains(".mount_ngpostOLD"));
    QVERIFY(
        !QRegularExpression("(?m)^(PAR2|RAR)_PATH =").match(QString::fromUtf8(saved)).hasMatch());
    const auto log = window->findChild<QTextBrowser *>("logBrowser")->toPlainText();
    QVERIFY(!log.contains("not an executable"));
    QVERIFY(ngPost.parseDefaultConfig().isEmpty());
    Par2SettingsDialog reloaded(&ngPost, {}, false, false, window);
    QCOMPARE(reloaded.findChild<QComboBox *>("par2PathMode")->currentData().toInt(), 0);
#endif
}

void TestMainWindow::tool_paths_keep_custom_choices_and_report_missing_tools()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    const QString custom = QCoreApplication::applicationFilePath();
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nPAR2_TOOL = "
                                      "par2cmdline\nPAR2_PCT = 8\nPAR2_PATH = %1\nRAR_PATH = %1\n")
                                  .arg(custom),
                              &error);
    QVERIFY2(window, qPrintable(error));
    {
        Par2SettingsDialog dialog(&ngPost, {}, false, false, window);
        auto *mode = dialog.findChild<QComboBox *>("par2PathMode");
        QCOMPARE(mode->currentData().toInt(), 1);
        QCOMPARE(dialog.findChild<QLineEdit *>("par2Path")->text(), custom);
        dialog.findChild<QSpinBox *>("par2DefaultPct")->setValue(9);
        dialog.accept();
        QCOMPARE(dialog.result(), int(QDialog::Accepted));
    }
    QFile config(PathHelper::configFilePath());
    QVERIFY(config.open(QIODevice::ReadOnly | QIODevice::Text));
    auto saved = config.readAll();
    config.close();
    QVERIFY(saved.contains("PAR2_SOURCE = custom\n"));
    QVERIFY(saved.contains(("PAR2_PATH = " + custom + "\n").toUtf8()));
    {
        Par2SettingsDialog dialog(&ngPost, {}, false, false, window);
        dialog.findChild<QLineEdit *>("par2Path")->setText(sandbox.rootPath() + "/missing-parpar");
        QVERIFY(
            !dialog.findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Save)->isEnabled());
        QVERIFY(dialog.findChild<QLabel *>("par2PathStatus")->text().contains("unavailable"));
        // An explicit engine choice must not persist an automatically resolved path.
        auto *tool = dialog.findChild<QComboBox *>("par2Tool");
        tool->setCurrentIndex(tool->findData(int(par2::Tool::ParPar)));
        QCOMPARE(dialog.findChild<QComboBox *>("par2PathMode")->currentData().toInt(), 0);
        dialog.accept();
        QCOMPARE(dialog.result(), int(QDialog::Accepted));
    }
    QVERIFY(config.open(QIODevice::ReadOnly | QIODevice::Text));
    saved = config.readAll();
    config.close();
    QVERIFY(saved.contains("PAR2_SOURCE = auto\n"));
    QVERIFY(!QRegularExpression("(?m)^PAR2_PATH =").match(QString::fromUtf8(saved)).hasMatch());
    {
        PackingSettings &dialog = packingSettings(window);
        QCOMPARE(dialog.findChild<QComboBox *>("rarPathMode")->currentData().toInt(), 1);
        dialog.findChild<QLineEdit *>("rarEdit")->setText(sandbox.rootPath() + "/missing-rar");
        QVERIFY(dialog.findChild<QLabel *>("rarPathStatus")->text().contains("unavailable"));
        takePacking(ngPost, dialog); // never taken, the one that works stays
        QVERIFY(config.open(QIODevice::ReadOnly | QIODevice::Text));
        QVERIFY(config.readAll().contains(("RAR_PATH = " + custom + "\n").toUtf8()));
        config.close();
        dialog.findChild<QComboBox *>("rarPathMode")->setCurrentIndex(0);
        takePacking(ngPost, dialog);
    }
    QVERIFY(config.open(QIODevice::ReadOnly | QIODevice::Text));
    saved = config.readAll();
    QVERIFY(saved.contains("RAR_SOURCE = auto\n"));
    QVERIFY(!QRegularExpression("(?m)^RAR_PATH =").match(QString::fromUtf8(saved)).hasMatch());
}

void TestMainWindow::log_timestamps_cover_debug_errors_and_fragments()
{
    MainWindow window;
    window.log("Normal entry");
    window.log("[Poster #1] debug details\nsecond debug line");
    window.log("process fragment", false);
    window.log(" completed\r", false);
    window.log("\nnext process line", false);
    window.logError("failure\nreason");
    window.log("[12:34:56.789] existing timestamp");
    const QString text = window.findChild<QTextBrowser *>("logBrowser")->toPlainText();
    const auto lines = text.split('\n', Qt::SkipEmptyParts);
    QCOMPARE(lines.size(), 8);
    const QRegularExpression stamp("^\\[\\d{2}:\\d{2}:\\d{2}\\.\\d{3}\\] ");
    for (const auto &line : lines)
        QVERIFY2(stamp.match(line).hasMatch(), qPrintable(line));
    QVERIFY(text.contains("process fragment completed\n"));
    QVERIFY(text.contains("[12:34:56.789] existing timestamp"));
    QVERIFY(!text.contains("] [12:34:56.789]"));
}

void TestMainWindow::log_file_keeps_timestamped_debug_fragments()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              QStringLiteral("GROUPS = alt.binaries.test\nLOG_IN_FILE = true\n"),
                              &error);
    QVERIFY2(window, qPrintable(error));
    emit ngPost.log("first debug fragment", false);
    emit ngPost.log(" completed\r", false);
    emit ngPost.log("\nsecond debug line", false);
    emit ngPost.log("\n3%\r4%\r", false);
    emit ngPost.log("normal entry", true);
    emit ngPost.error("test error");
    QCoreApplication::sendPostedEvents(&ngPost, QEvent::MetaCall);
    QFile log(PathHelper::configDir() + "/ngPost.log");
    QVERIFY(log.open(QIODevice::ReadOnly));
    // Written in text mode (CRLF on Windows). Not read in text mode: that would
    // also drop the bare CR a progress update rewrites its line with.
    const QString text = QString::fromUtf8(log.readAll()).replace("\r\n", "\n");
    const QRegularExpression stamp("^\\[\\d{2}:\\d{2}:\\d{2}\\.\\d{3}\\] ");
    QVERIFY2(text.contains("first debug fragment completed\n["), qPrintable(text));
    QVERIFY2(text.contains("second debug line\n["), qPrintable(text));
    // Progress rewrites its line in the file, as on a terminal.
    QVERIFY2(text.contains("3%\r[") && text.contains("4%\n["), qPrintable(text));
    QVERIFY(text.contains("ERR: test error"));
    for (const auto &line : text.split('\n', Qt::SkipEmptyParts))
        QVERIFY2(stamp.match(line).hasMatch(), qPrintable(line));
    const QString pane = window->findChild<QTextBrowser *>("logBrowser")->toPlainText();
    QVERIFY2(pane.contains("first debug fragment completed\n["), qPrintable(pane));
    QVERIFY(!QRegularExpression("\\[\\d{2}:\\d{2}:\\d{2}\\.\\d{3}\\] \\[\\d{2}:")
                 .match(pane)
                 .hasMatch());
}

namespace
{
//! An empty file Qt reports as executable, named as given (.exe added on Windows).
QString makeFakeExecutable(const QString &dir, const QString &name)
{
    QDir().mkpath(dir);
    QString path = QDir(dir).filePath(name);
#ifdef Q_OS_WIN
    path += QStringLiteral(".exe");
#endif
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return {};
    file.close();
    file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    return path;
}
} // namespace

void TestMainWindow::legacy_missing_tool_paths_fall_back_with_a_warning_data()
{
    QTest::addColumn<bool>("used");
    QTest::newRow("unused") << false;
    QTest::newRow("used") << true;
}

void TestMainWindow::legacy_missing_tool_paths_fall_back_with_a_warning()
{
    QFETCH(bool, used);
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const QString par2Path = sandbox.rootPath() + "/uninstalled/parpar";
    const QString rarPath = sandbox.rootPath() + "/uninstalled/7z";
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nPAR2_PATH = %1\n"
                                      "PAR2_ARGS = -s1M --auto-slice-size -r1n*0.6 -q\n"
                                      "RAR_PATH = %2\n%3")
                                  .arg(par2Path,
                                       rarPath,
                                       used ? "PACK = COMPRESS, GEN_PAR2\n" : ""),
                              &error);
    QVERIFY2(window, qPrintable(error));
    const QString log = window->findChild<QTextBrowser *>("logBrowser")->toPlainText();
    QVERIFY2(log.contains("PAR2_PATH = " + par2Path + " is not an executable file") == used,
             qPrintable(log));
    QVERIFY2(log.contains("RAR_PATH = " + rarPath + " is not an executable file") == used,
             qPrintable(log));

    // The file name still tells which engine PAR2_ARGS and the archive switches were written
    // for: those arguments keep ParPar even on a machine where it is not installed.
    Par2SettingsDialog parity(&ngPost, {}, false, false, window);
    QCOMPARE(parity.findChild<QComboBox *>("par2PathMode")->currentData().toInt(), 0);
    QCOMPARE(parity.findChild<QComboBox *>("par2Tool")->currentData().toInt(),
             int(par2::Tool::ParPar));
    PackingSettings &compression = packingSettings(window);
    QCOMPARE(compression.findChild<QComboBox *>("rarPathMode")->currentData().toInt(), 0);
    QCOMPARE(compression.findChild<QComboBox *>("rarTool")->currentData().toString(),
             QString("7zip"));

    ngPost.saveConfig();
    QFile config(PathHelper::configFilePath());
    QVERIFY(config.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString saved = QString::fromUtf8(config.readAll());
    QVERIFY(saved.contains("PAR2_TOOL = parpar\n"));
    QVERIFY(saved.contains("RAR_TOOL = 7zip\n"));
    QVERIFY(saved.contains("PAR2_PATH = " + par2Path + "\n"));
    QVERIFY(saved.contains("RAR_PATH = " + rarPath + "\n"));
    QVERIFY(!QRegularExpression("(?m)^(PAR2|RAR)_SOURCE =").match(saved).hasMatch());
    config.close();
    QVERIFY(ngPost.parseDefaultConfig().isEmpty());
    ngPost.saveConfig();
    QVERIFY(config.open(QIODevice::ReadOnly | QIODevice::Text));
    const auto reloaded = config.readAll();
    QVERIFY(reloaded.contains(("PAR2_PATH = " + par2Path + "\n").toUtf8()));
    QVERIFY(reloaded.contains(("RAR_PATH = " + rarPath + "\n").toUtf8()));
}

void TestMainWindow::legacy_parity_path_adopts_its_engine_only_when_usable_data()
{
    QTest::addColumn<bool>("bundled");
    QTest::addColumn<bool>("installed");
    QTest::newRow("vanished path, ParPar installed") << false << true;
    QTest::newRow("vanished path, ParPar missing") << false << false;
    QTest::newRow("bundled path, ParPar installed") << true << true;
    QTest::newRow("bundled path, ParPar missing") << true << false;
}

void TestMainWindow::legacy_parity_path_adopts_its_engine_only_when_usable()
{
#ifndef Q_OS_UNIX
    QSKIP("On Windows, automatic discovery also searches Program Files, beyond the test's PATH");
#else
    QFETCH(bool, bundled);
    QFETCH(bool, installed);
    HomeSandbox sandbox;
    const QString bin = sandbox.rootPath() + "/bin";
    QVERIFY(QDir().mkpath(bin));
    if (installed)
        QVERIFY(!makeFakeExecutable(bin, "parpar").isEmpty());
    // Only this folder is searched, whatever the machine running the test has installed.
    const QByteArray savedPath = qgetenv("PATH");
    qputenv("PATH", bin.toLocal8Bit());
    const auto restorePath = qScopeGuard([&savedPath] { qputenv("PATH", savedPath); });

    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    // A bundled path names the test binary's folder, which holds no ParPar: the
    // bundle a Windows installation without its optional ParPar leaves behind.
    const QString par2Path = bundled ? QCoreApplication::applicationDirPath() + "/parpar"
                                     : sandbox.rootPath() + "/uninstalled/parpar";
    QVERIFY(!QFile::exists(par2Path));
    QString error;
    auto *window = bootWindow(
        ngPost,
        QString("GROUPS = alt.binaries.test\nPAR2_PCT = 10\nPAR2_PATH = %1\n").arg(par2Path),
        &error);
    QVERIFY2(window, qPrintable(error));
    const QString log = window->findChild<QTextBrowser *>("logBrowser")->toPlainText();
    const QString unusable = "PAR2_PATH = " + par2Path + " is not an executable file";
    if (bundled) {
        // A bundle path is a migration, not a mistake of the user's: said nowhere.
        QVERIFY2(!log.contains(unusable), qPrintable(log));
    } else {
        const QString outcome = installed ? "; ngPost uses " + bin + "/parpar"
                                          : QString(". Posts that need this tool will stop");
        QVERIFY2(log.contains(unusable + outcome), qPrintable(log));
    }

    ngPost.saveConfig();
    QFile config(PathHelper::configFilePath());
    QVERIFY(config.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString saved = QString::fromUtf8(config.readAll());
    QVERIFY2(saved.contains(installed ? "PAR2_TOOL = parpar\n" : "PAR2_TOOL = auto\n"),
             qPrintable(saved));
    QCOMPARE(saved.contains("PAR2_SOURCE = auto\n"), bundled);
    QCOMPARE(QRegularExpression("(?m)^PAR2_PATH =").match(saved).hasMatch(), !bundled);
#endif
}

void TestMainWindow::tool_path_details_hide_with_an_unavailable_tool()
{
#ifndef Q_OS_UNIX
    QSKIP("On Windows, automatic discovery also searches Program Files, beyond the test's PATH");
#else
    HomeSandbox sandbox;
    const QString bin = sandbox.rootPath() + "/bin";
    QVERIFY(!makeFakeExecutable(bin, "parpar").isEmpty());
    const QByteArray savedPath = qgetenv("PATH");
    qputenv("PATH", bin.toLocal8Bit());
    const auto restorePath = qScopeGuard([&savedPath] { qputenv("PATH", savedPath); });

    ExternalToolPathWidget widget(QStringLiteral("parpar"),
                                  externaltool::PathMode::Automatic,
                                  {},
                                  QStringLiteral("par2"),
                                  nullptr);
    auto *details = widget.findChild<QToolButton *>("par2PathDetails");
    auto *path = widget.findChild<QLineEdit *>("par2Path");
    QVERIFY(details && path);
    QVERIFY(!details->isHidden());
    QVERIFY(path->isHidden());
    details->setChecked(true);
    QVERIFY(!path->isHidden());

    // No par2 in PATH: nothing detected, nothing to show, and no button left to hide it with.
    widget.selectTool(QStringLiteral("par2cmdline"));
    QVERIFY(details->isHidden());
    QVERIFY(path->isHidden());

    widget.selectTool(QStringLiteral("parpar"));
    QVERIFY(!details->isHidden());
    QVERIFY(!path->isHidden());
#endif
}

void TestMainWindow::explicit_tool_lines_that_cannot_apply_are_reported()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const QString sevenZip = makeFakeExecutable(sandbox.rootPath() + "/bin", "7z");
    QVERIFY(!sevenZip.isEmpty());
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nPAR2_SOURCE = auto\n"
                                      "PAR2_PATH = %1/par2\nRAR_TOOL = rar\nRAR_SOURCE = custom\n"
                                      "RAR_PATH = %2\n")
                                  .arg(sandbox.rootPath(), sevenZip),
                              &error);
    QVERIFY2(window, qPrintable(error));
    const QString log = window->findChild<QTextBrowser *>("logBrowser")->toPlainText();
    QVERIFY2(log.contains("PAR2_PATH is ignored because PAR2_SOURCE = auto"), qPrintable(log));
    QVERIFY2(log.contains("RAR_TOOL = rar does not match RAR_PATH = " + sevenZip), qPrintable(log));

    PackingSettings &compression = packingSettings(window);
    QCOMPARE(compression.findChild<QComboBox *>("rarPathMode")->currentData().toInt(), 1);
    QCOMPARE(compression.findChild<QComboBox *>("rarTool")->currentData().toString(),
             QString("7zip"));
    QCOMPARE(compression.findChild<QLineEdit *>("rarEdit")->text(), sevenZip);

    ngPost.saveConfig();
    QFile config(PathHelper::configFilePath());
    QVERIFY(config.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString saved = QString::fromUtf8(config.readAll());
    QVERIFY(saved.contains("RAR_TOOL = 7zip\n"));
    QVERIFY(saved.contains("RAR_SOURCE = custom\n"));
    QVERIFY(saved.contains("RAR_PATH = " + sevenZip + "\n"));
    QVERIFY(!QRegularExpression("(?m)^PAR2_PATH =").match(saved).hasMatch());
}

void TestMainWindow::tool_lines_are_lenient_and_missing_tools_reported_only_when_used()
{
    for (const bool used : { false, true }) {
        HomeSandbox sandbox;
        int argc = 1;
        QByteArray arg0("tst_MainWindow");
        char *argv[] = { arg0.data(), nullptr };
        NgPost ngPost(argc, argv);
        const QString missing = sandbox.rootPath() + "/missing";
        QString error;
        auto *window = bootWindow(ngPost,
                                  QString("GROUPS = alt.binaries.test\nRAR_TOOL = 7Zip\n"
                                          "RAR_SOURCE = Custom\nRAR_PATH = %1/7z\n"
                                          "PAR2_TOOL = par3\nPAR2_SOURCE = sometimes\n"
                                          "PAR2_PATH = %1/par2\n%2")
                                      .arg(missing, used ? "PACK = COMPRESS, GEN_PAR2\n" : ""),
                                  &error);
        QVERIFY2(window, qPrintable(error));
        const QString log = window->findChild<QTextBrowser *>("logBrowser")->toPlainText();
        QVERIFY2(!log.contains("RAR_TOOL must be"), qPrintable(log));
        QVERIFY2(log.contains("PAR2_SOURCE must be auto or custom."), qPrintable(log));
        QVERIFY2(log.contains("PAR2_TOOL must be auto, parpar, par2cmdline or multipar."),
                 qPrintable(log));
        QVERIFY2(log.contains("RAR_PATH = " + missing + "/7z is not an executable file") == used,
                 qPrintable(log));
        QVERIFY2(log.contains("PAR2_PATH = " + missing + "/par2 is not an executable file") == used,
                 qPrintable(log));

        PackingSettings &compression = packingSettings(window);
        QCOMPARE(compression.findChild<QComboBox *>("rarTool")->currentData().toString(),
                 QString("7zip"));
    }
}

void TestMainWindow::custom_archiver_path_keeps_the_cursor_and_selects_the_engine()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, QStringLiteral("GROUPS = alt.binaries.test\n"), &error);
    QVERIFY2(window, qPrintable(error));
    PackingSettings &dialog = packingSettings(window);
    auto *path = dialog.findChild<QLineEdit *>("rarEdit");
    auto *mode = dialog.findChild<QComboBox *>("rarPathMode");
    auto *tool = dialog.findChild<QComboBox *>("rarTool");
    tool->setCurrentIndex(tool->findData(QString("rar")));

    path->setText(sandbox.rootPath() + "/archiver");
    QCOMPARE(mode->currentData().toInt(), 1);
    const int middle = sandbox.rootPath().size() + 1;
    path->setCursorPosition(middle);
    path->insert(QStringLiteral("x"));
    QCOMPARE(path->text(), sandbox.rootPath() + "/xarchiver");
    QCOMPARE(path->cursorPosition(), middle + 1);
    QVERIFY(path->isUndoAvailable());
    QCOMPARE(tool->currentData().toString(), QString("rar"));

    const QString sevenZip = sandbox.rootPath() + "/bin/7zz";
    path->setText(sevenZip);
    QCOMPARE(tool->currentData().toString(), QString("7zip"));
    QCOMPARE(mode->currentData().toInt(), 1);
    QCOMPARE(path->text(), sevenZip);

    // An engine picked by hand still starts over with automatic discovery.
    tool->setCurrentIndex(tool->findData(QString("rar")));
    QCOMPARE(mode->currentData().toInt(), 0);

    // Typing goes through prefixes: "/7z" of "/7z-tools/winrar-cli" must not
    // leave 7-Zip selected once the whole name says neither archiver.
    mode->setCurrentIndex(1);
    QVERIFY(path->text().isEmpty());
    const QString typed = sandbox.rootPath() + "/7z-tools/winrar-cli";
    bool sevenZipOnTheWay = false;
    for (const QChar c : typed) {
        path->insert(QString(c));
        sevenZipOnTheWay |= tool->currentData().toString() == QLatin1String("7zip");
    }
    QVERIFY(sevenZipOnTheWay);
    QCOMPARE(path->text(), typed);
    QCOMPARE(tool->currentData().toString(), QString("rar"));
}

void TestMainWindow::parity_engine_falls_back_to_an_installed_one()
{
#ifndef Q_OS_UNIX
    QSKIP("The test isolates automatic discovery using PATH");
#else
    HomeSandbox sandbox;
    const QString binDir = sandbox.rootPath() + "/bin";
    QVERIFY(QDir().mkpath(binDir));
    const QString installed = binDir + "/par2";
    {
        QFile fake(installed);
        QVERIFY(fake.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(fake.write("#!/bin/sh\nexit 0\n") > 0);
        fake.close();
        QVERIFY(fake.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                    | QFileDevice::ExeOwner));
    }
    const QByteArray savedPath = qgetenv("PATH");
    qputenv("PATH", binDir.toLocal8Bit());
    const auto restorePath = qScopeGuard([&] { qputenv("PATH", savedPath); });
    QVERIFY(!QFile::exists(QCoreApplication::applicationDirPath() + "/parpar"));

    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const QString arguments = "-s1M --auto-slice-size -r1n*0.6 --progress stdout -q";
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nPAR2_TOOL = parpar\n"
                                      "PAR2_PCT = 10\nPAR2_ARGS = %1\n")
                                  .arg(arguments),
                              &error);
    QVERIFY2(window, qPrintable(error));
    const QString log = window->findChild<QTextBrowser *>("logBrowser")->toPlainText();
    QVERIFY2(log.contains("PAR2_TOOL = parpar is not installed here"), qPrintable(log));
    QVERIFY2(log.contains(installed), qPrintable(log));
    QVERIFY2(log.contains("default arguments"), qPrintable(log));

    // This run uses the engine that exists, with its own defaults: ParPar
    // switches would make par2 fail on every post.
    QCOMPARE(ngPost.par2ToolInUse(), par2::Tool::Par2cmdline);
    QVERIFY(!ngPost.useParPar());

    // The configuration keeps the choice and the arguments: a reinstall of
    // ParPar, or the Windows installer option, makes them valid again.
    ngPost.saveConfig();
    QFile config(PathHelper::configFilePath());
    QVERIFY(config.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString saved = QString::fromUtf8(config.readAll());
    QVERIFY2(saved.contains("PAR2_TOOL = parpar\n"), "the fallback must not be persisted");
    QVERIFY(saved.contains("PAR2_ARGS = " + arguments + "\n"));
#endif
}

void TestMainWindow::custom_parity_arguments_for_another_tool_are_reported()
{
    HomeSandbox sandbox;
    const QString par2j = sandbox.rootPath() + "/par2j64";
    {
        QFile fake(par2j);
        QVERIFY(fake.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(fake.write("#!/bin/sh\nexit 0\n") > 0);
        fake.close();
        QVERIFY(fake.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                    | QFileDevice::ExeOwner));
    }
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    // MultiPar reads /switches; these are ParPar's.
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nPAR2_PCT = 10\n"
                                      "PAR2_TOOL = multipar\nPAR2_SOURCE = custom\nPAR2_PATH = %1\n"
                                      "PAR2_ARGS_CUSTOM = -s1M --auto-slice-size -m1024M\n")
                                  .arg(par2j),
                              &error);
    QVERIFY2(window, qPrintable(error));
    const QString log = window->findChild<QTextBrowser *>("logBrowser")->toPlainText();
    QVERIFY2(log.contains("PAR2_ARGS_CUSTOM is written for another tool than multipar"),
             qPrintable(log));
}

void TestMainWindow::an_external_edit_is_merged_into_the_next_save()
{
    HomeSandbox sandbox;
    // MultiPar at a path of its own: found wherever the test runs. Left to
    // automatic discovery it is missing off Windows, and an engine installed on
    // the machine -- the macOS runner puts ParPar on PATH -- would replace it
    // with its default arguments, the ones this test then reads back.
#ifdef Q_OS_WIN
    const QString par2j = sandbox.rootPath() + "/par2j64.exe";
#else
    const QString par2j = sandbox.rootPath() + "/par2j64";
#endif
    {
        QFile fake(par2j);
        QVERIFY(fake.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(fake.write("#!/bin/sh\nexit 0\n") > 0);
        fake.close();
        QVERIFY(fake.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                    | QFileDevice::ExeOwner));
    }
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nPAR2_TOOL = multipar\n"
                                      "PAR2_SOURCE = custom\nPAR2_PATH = %1\nPAR2_PCT = 10\n")
                                  .arg(par2j),
                              &error);
    QVERIFY2(window, qPrintable(error));
    QCOMPARE(ngPost.par2ToolInUse(), par2::Tool::MultiPar);

    // What issue #15 describes: the file is edited by hand while ngPost runs.
    // The save that follows reads those lines back instead of erasing them.
    const QString mine = "c /rr10 /sn3000 /rd3 /ls2 /lr260000000";
    const QString conf = PathHelper::configFilePath();
    {
        QFile file(conf);
        QVERIFY(file.open(QIODevice::Append | QIODevice::Text));
        QVERIFY(
            file.write(
                QString("PAR2_ARGS_CUSTOM = %1\nMY_OWN_NOTE = keep-me\nMY_OTHER_NOTE = me-too\n")
                    .arg(mine)
                    .toUtf8())
            > 0);
    }
    ngPost.saveConfig();

    // Taken into memory, so this run already posts with those arguments.
    QCOMPARE(ngPost.par2ArgsInUse(), mine);
    const QString log = window->findChild<QTextBrowser *>("logBrowser")->toPlainText();
    QVERIFY2(log.contains("taken from your file: par2_args_custom"), qPrintable(log));
    QVERIFY2(log.contains("unused by ngPost: my_other_note, my_own_note"), qPrintable(log));

    auto configText = [&conf]() {
        QFile file(conf);
        return file.open(QIODevice::ReadOnly | QIODevice::Text) ? QString::fromUtf8(file.readAll())
                                                                : QString();
    };
    QString saved = configText();
    QCOMPARE(saved.count("PAR2_ARGS_CUSTOM = " + mine + "\n"), 1);
    QVERIFY2(saved.contains("MY_OWN_NOTE = keep-me\n"), qPrintable(saved));
    // A line ngPost does not write joins the other settings, above the
    // sections, where a reader of the file looks for it -- all of them under
    // one header, however many there are.
    QVERIFY(saved.indexOf("MY_OWN_NOTE") < saved.indexOf("[server]"));
    QVERIFY2(saved.contains("MY_OTHER_NOTE = me-too\n"), qPrintable(saved));
    QCOMPARE(saved.count("## Added to your configuration file, kept here"), 1);

    // No copy aside, and saving again neither duplicates nor drops anything.
    const QDir folder(QFileInfo(conf).absolutePath());
    QVERIFY(
        folder.entryInfoList({ QStringLiteral("ngPost.conf.edited-*") }, QDir::Files).isEmpty());
    ngPost.saveConfig();
    saved = configText();
    QCOMPARE(saved.count("PAR2_ARGS_CUSTOM = " + mine + "\n"), 1);
    QCOMPARE(saved.count("MY_OWN_NOTE = keep-me\n"), 1);
    QCOMPARE(saved.count("MY_OTHER_NOTE = me-too\n"), 1);
    QCOMPARE(saved.count("## Added to your configuration file, kept here"), 1);
    // Said once, when the line appeared: the saves that follow keep it silently.
    QCOMPARE(
        window->findChild<QTextBrowser *>("logBrowser")->toPlainText().count("unused by ngPost"),
        1);

    // And the file still reads back to the same state.
    QVERIFY(ngPost.parseDefaultConfig().isEmpty());
    QCOMPARE(ngPost.par2ArgsInUse(), mine);

    // Commenting the line out is how the configuration turns the setting off,
    // and doing it under ngPost must not bring the line back active.
    {
        QFile file(conf);
        QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
        QString text = QString::fromUtf8(file.readAll());
        file.close();
        text.replace("\nPAR2_ARGS_CUSTOM = ", "\n#PAR2_ARGS_CUSTOM = ");
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text));
        QVERIFY(file.write(text.toUtf8()) > 0);
    }
    ngPost.saveConfig();
    QVERIFY2(ngPost.par2ArgsInUse() != mine, "a commented out line must stop being used");
    saved = configText();
    QVERIFY2(!saved.contains("\nPAR2_ARGS_CUSTOM = "), qPrintable(saved));
    QVERIFY2(window->findChild<QTextBrowser *>("logBrowser")
                 ->toPlainText()
                 .contains("so it stops using them: par2_args_custom"),
             "the log must say the line was turned off");
}

void TestMainWindow::update_popup_shows_the_whole_release_notes()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    // Far past the 800 characters the popup used to cut at.
    QString notes = "# Release v99.0\n\n=====\n1. FUNCTIONAL CHANGES\n=====\n\n"
                    "--- Improvements ---\n\n<b>raw html</b>\n\n";
    for (int i = 0; i < 80; ++i)
        notes += QString("- Change %1:\n  * with a detail\n").arg(i);
    notes += "\nLast line.";
    const QUrl release("https://github.com/Hydro74000/ngPost/releases/tag/v99.0");
    const std::unique_ptr<QDialog> dialog(
        window->createUpdateDialogForTest("v99.0", notes, release));

    auto *header = dialog->findChild<QLabel *>("updateHeader");
    QVERIFY(header);
    QVERIFY(header->text().contains(release.toString()));
    QVERIFY(header->text().contains(UpdateChecker::stripVersionPrefix(UpdateChecker::buildTag())));
    auto *browser = dialog->findChild<QTextBrowser *>("updateNotesBrowser");
    QVERIFY(browser);
    const QString text = browser->toPlainText();
    QVERIFY2(text.contains("Last line."), "the notes must not be cut");
    QVERIFY2(text.contains("<b>raw html</b>"), "raw HTML must stay text");
    QVERIFY2(!text.contains("====="), qPrintable(text.left(300)));
    // Rendered, not dumped: headings and nested lists, no Markdown markers.
    QVERIFY(!text.contains("Release v99.0")); // the header names it already
    QVERIFY(!text.contains("--- Improvements ---"));
    QTextBlock block = browser->document()->begin();
    int headings = 0, nested = 0;
    for (; block.isValid(); block = block.next()) {
        headings += block.blockFormat().headingLevel() > 0 ? 1 : 0;
        nested += block.textList() && block.textList()->format().indent() > 1 ? 1 : 0;
    }
    QCOMPARE(headings, 2);
    QVERIFY(nested >= 80);
    QVERIFY(!browser->openLinks()); // only web links open, and outside the pane
    QCOMPARE(browser->frameShape(), QFrame::NoFrame);
    auto *buttons = dialog->findChild<QDialogButtonBox *>();
    QVERIFY(buttons);
    QCOMPARE(buttons->buttons().size(), 2);
    QCOMPARE(buttons->buttons().constFirst()->text(), QString("Install and Restart"));

    // Folded at first, under a link that unfolds them and grows the popup,
    // then turns around to fold them back and shrink it.
    auto *toggle = dialog->findChild<QToolButton *>("updateNotesToggle");
    QVERIFY(toggle);
    dialog->show();
    QCoreApplication::processEvents();
    QVERIFY(browser->isHidden());
    QCOMPARE(toggle->arrowType(), Qt::RightArrow);
    QCOMPARE(toggle->text(), QString("Show release notes"));
    const int folded = dialog->height();
    const QPoint foldedCentre = dialog->geometry().center();
    toggle->click();
    QCoreApplication::processEvents();
    QVERIFY(browser->isVisible());
    QCOMPARE(toggle->arrowType(), Qt::DownArrow);
    QCOMPARE(toggle->text(), QString("Hide release notes"));
    const int unfolded = dialog->height();
    QVERIFY2(unfolded > folded, qPrintable(QString("%1 -> %2").arg(folded).arg(unfolded)));
    QVERIFY2(browser->verticalScrollBar()->maximum() > 0, "long notes must scroll");
    QCOMPARE(browser->verticalScrollBar()->value(), 0); // from their top
    toggle->click();
    QCoreApplication::processEvents();
    QVERIFY(browser->isHidden());
    QCOMPARE(toggle->arrowType(), Qt::RightArrow);
    QVERIFY2(dialog->height() < unfolded,
             qPrintable(QString("%1 -> %2").arg(unfolded).arg(dialog->height())));
    // Grown and shrunk about its centre: folded again, it is back in place.
    QVERIFY((dialog->geometry().center() - foldedCentre).manhattanLength() <= 2);
}

void TestMainWindow::update_popup_without_notes_links_the_release()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    const QUrl release("https://github.com/Hydro74000/ngPost/releases/tag/v99.0");
    const std::unique_ptr<QDialog> dialog(
        window->createUpdateDialogForTest("v99.0", " \n", release));
    QVERIFY(!dialog->findChild<QTextBrowser *>("updateNotesBrowser"));
    QVERIFY(!dialog->findChild<QToolButton *>("updateNotesToggle"));
    auto *header = dialog->findChild<QLabel *>("updateHeader");
    QVERIFY(header);
    QVERIFY(header->text().contains(QString("href=\"%1\"").arg(release.toString())));
    QVERIFY(header->openExternalLinks());
}

void TestMainWindow::a_retired_update_timestamp_is_dropped_on_save()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    // Written by 5.5.1 and the first 5.6 unstables to pace a daily check.
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nLAST_UPDATE_CHECK = 1790196378\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    ngPost.saveConfig();

    QFile file(PathHelper::configFilePath());
    QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString saved = QString::fromUtf8(file.readAll());
    // Gone, not kept aside as a line the user added.
    QVERIFY2(!saved.contains("LAST_UPDATE_CHECK", Qt::CaseInsensitive), qPrintable(saved));
    QVERIFY2(!saved.contains("## Added to your configuration file"), qPrintable(saved));
    QVERIFY2(saved.contains("CHECK_FOR_UPDATES = true\n"), qPrintable(saved));
}

//! A local build says it is a stable one: every other channel is a choice.
void TestMainWindow::the_update_channel_chosen_is_saved_and_its_version_offered()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    // Not even the check at each start is needed: the choice itself asks.
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nCHECK_FOR_UPDATES = false\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    CannedGitHub github;
    const QString version = UpdateChecker::stripVersionPrefix(UpdateChecker::buildTag()),
                  preview = "v" + version + "-preview.20261230.300.a";
    github.publish({ preview, "v" + version + "-unstable.20261230.299.b", "v5.7" });
    ngPost.updateChecker()->setNetworkForTest(&github);
    connect(ngPost.updateChecker(),
            &UpdateChecker::newVersionAvailable,
            window,
            &MainWindow::onNewVersionAvailable);

    auto *channels = window->findChild<QComboBox *>("updateChannelCB");
    QVERIFY(channels);
    QCOMPARE(channels->currentText(), QString("Stable"));
    ngPost.saveConfig(true);
    QVERIFY2(savedConfiguration().contains("\n#UPDATE_CHANNEL = stable\n"),
             qPrintable(savedConfiguration()));

    QString header, title;
    int popups = 0;
    QTimer answer;
    connect(&answer, &QTimer::timeout, window, [&] {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog || dialog->property("answered").toBool())
            return;
        dialog->setProperty("answered", true);
        ++popups;
        title = dialog->windowTitle();
        if (auto *label = dialog->findChild<QLabel *>("updateHeader"))
            header = label->text();
        dialog->reject();
    });
    answer.start(10);
    channels->setCurrentIndex(2);
    emit channels->activated(2);
    QVERIFY2(savedConfiguration().contains("\nUPDATE_CHANNEL = preview\n"),
             qPrintable(savedConfiguration()));
    QTRY_COMPARE(popups, 1);
    QVERIFY2(header.contains(preview) && header.contains("Preview"), qPrintable(header));
    QVERIFY2(!header.contains("older than yours"), qPrintable(header));
    auto *link = window->statusBar()->findChild<QLabel *>("updateAvailableLabel");
    QVERIFY(link && !link->isHidden());

    // Another channel, the same day: its popup comes too, and the preview goes.
    channels->setCurrentIndex(1);
    emit channels->activated(1);
    QTRY_COMPARE(popups, 2);
    QVERIFY2(header.contains("-unstable.") && !header.contains("-preview."), qPrintable(header));
    QVERIFY(savedConfiguration().contains("\nUPDATE_CHANNEL = unstable\n"));
    QVERIFY(link->text().contains("-unstable."));
}

//! A newer offer comes in while the popup of the previous one is open.
void TestMainWindow::an_update_popup_never_installs_another_version()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nCHECK_FOR_UPDATES = false\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    UpdateLinkReceiver receiver;
    QDesktopServices::setUrlHandler("https", &receiver, "open");
    const auto restoreHandler = qScopeGuard([] { QDesktopServices::unsetUrlHandler("https"); });
    const QUrl second("https://github.com/Hydro74000/ngPost/releases/tag/v99.1");
    QStringList headers;
    QTimer answer;
    connect(&answer, &QTimer::timeout, window, [&] {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog || dialog->property("answered").toBool())
            return;
        dialog->setProperty("answered", true);
        headers << dialog->findChild<QLabel *>("updateHeader")->text();
        if (headers.size() == 1)
            window->onNewVersionAvailable("v99.1", "", second);
        dialog->accept();
    });
    answer.start(10);
    window->onNewVersionAvailable("v99.0", "", QUrl("https://github.com/first"));
    QCOMPARE(headers.size(), 2);
    QVERIFY(headers.first().contains("v99.0") && headers.last().contains("v99.1"));
    QCOMPARE(receiver.url, second);
}

void TestMainWindow::a_channel_with_nothing_to_offer_says_why_data()
{
    QTest::addColumn<QStringList>("published");
    QTest::addColumn<QString>("said");
    QTest::newRow("no-preview-yet") << QStringList{ "v5.7" } << "Nothing has been published";
    QTest::newRow("history-too-new")
        << QStringList{ "v5.7-preview.1.1.a" } << "cannot open your posting history";
    QTest::newRow("github-out-of-reach") << QStringList() << "GitHub could not be asked";
}

void TestMainWindow::a_channel_with_nothing_to_offer_says_why()
{
    QFETCH(QStringList, published);
    QFETCH(QString, said);
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nCHECK_FOR_UPDATES = false\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    CannedGitHub github;
    if (!published.isEmpty())
        github.publish(published);
    ngPost.updateChecker()->setNetworkForTest(&github);
    QStringList texts;
    QTimer answer;
    connect(&answer, &QTimer::timeout, window, [&] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            texts << box->text();
            box->reject();
        }
    });
    answer.start(10);
    // A check nobody asked for stays silent.
    ngPost.updateChecker()->chooseChannel(UpdateChecker::Channel::Preview);
    QSignalSpy nothing(ngPost.updateChecker(), &UpdateChecker::nothingOffered);
    QSignalSpy failed(ngPost.updateChecker(), &UpdateChecker::checkFailed);
    ngPost.updateChecker()->checkLatestRelease();
    QTRY_COMPARE(nothing.size() + failed.size(), 1);
    QTest::qWait(50);
    QCOMPARE(texts, QStringList());

    auto *channels = window->findChild<QComboBox *>("updateChannelCB");
    QVERIFY(channels);
    emit channels->activated(2);
    QTRY_COMPARE(texts.size(), 1);
    QVERIFY2(texts.first().contains(said), qPrintable(texts.first()));
}

//! UPDATE_CHANNEL added to the file while ngPost runs, then another one chosen
//! in the window: the last choice wins.
void TestMainWindow::a_channel_chosen_in_the_window_beats_a_line_just_added()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nCHECK_FOR_UPDATES = false\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    CannedGitHub github;
    ngPost.updateChecker()->setNetworkForTest(&github);
    QTimer answer;
    connect(&answer, &QTimer::timeout, window, [] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            box->reject();
    });
    answer.start(10);
    ngPost.saveConfig(true);
    QFile file(PathHelper::configFilePath());
    QVERIFY(file.open(QIODevice::Append | QIODevice::Text));
    // Above the [server] blocks or without any: a top level line either way.
    file.write("\nUPDATE_CHANNEL = unstable\n");
    file.close();
    auto *channels = window->findChild<QComboBox *>("updateChannelCB");
    QVERIFY(channels);
    QSignalSpy failed(ngPost.updateChecker(), &UpdateChecker::checkFailed);
    emit channels->activated(2);
    QCOMPARE(channels->currentText(), QString("Preview"));
    QCOMPARE(ngPost.updateChecker()->channel(), UpdateChecker::Channel::Preview);
    const QString saved = savedConfiguration();
    QVERIFY2(saved.contains("\nUPDATE_CHANNEL = preview\n"), qPrintable(saved));
    QVERIFY2(!saved.contains("\nUPDATE_CHANNEL = unstable"), qPrintable(saved));
    QTRY_COMPARE(failed.size(), 1);

    // Commented out in the file, then chosen again: still an explicit choice.
    QString text = savedConfiguration();
    text.replace("\nUPDATE_CHANNEL = ", "\n#UPDATE_CHANNEL = ");
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Text));
    file.write(text.toUtf8());
    file.close();
    emit channels->activated(0);
    QVERIFY(ngPost.updateChecker()->isChannelChosen());
    QVERIFY2(savedConfiguration().contains("\nUPDATE_CHANNEL = stable\n"),
             qPrintable(savedConfiguration()));
    QTRY_COMPARE(failed.size(), 2);
}

void TestMainWindow::the_update_channel_follows_the_configuration_file()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nCHECK_FOR_UPDATES = false\n"
                              "UPDATE_CHANNEL = Preview\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    auto *channels = window->findChild<QComboBox *>("updateChannelCB");
    QVERIFY(channels);
    QCOMPARE(channels->currentText(), QString("Preview"));
    ngPost.saveConfig(true);

    // Edited while ngPost runs: the next save takes it, the window follows and
    // what the previous channel offered goes.
    QTimer::singleShot(0, window, [] { // the popup of the day
        if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget()))
            dialog->reject();
    });
    window->onNewVersionAvailable("v99.0-preview.1.1.a", "", QUrl("https://github.com/x"));
    auto *link = window->statusBar()->findChild<QLabel *>("updateAvailableLabel");
    QVERIFY(link && !link->isHidden());
    QString text = savedConfiguration();
    QVERIFY(text.contains("\nUPDATE_CHANNEL = preview\n"));
    text.replace("\nUPDATE_CHANNEL = preview\n", "\nUPDATE_CHANNEL = unstable\n");
    QFile file(PathHelper::configFilePath());
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Text));
    file.write(text.toUtf8());
    file.close();
    ngPost.saveConfig(true);
    QCOMPARE(channels->currentText(), QString("Unstable"));
    QVERIFY(link->isHidden());
    QVERIFY(savedConfiguration().contains("\nUPDATE_CHANNEL = unstable\n"));
}

void TestMainWindow::an_external_edit_ngPost_cannot_take_now_stays_in_the_file()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nPAR2_TOOL = multipar\nPAR2_PCT = 10\n"
                              "ARTICLE_SIZE = 716800\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    const QString conf = PathHelper::configFilePath();

    // ARTICLE_SIZE is read once, when the posters are built, and PAR2_TOOL
    // picks an executable at startup: taking either now would leave the running
    // job disagreeing with itself. PAR2_PCT is edited on both sides.
    {
        QFile file(conf);
        QVERIFY(file.open(QIODevice::Append | QIODevice::Text));
        QVERIFY(file.write("PAR2_TOOL = par2\nARTICLE_SIZE = 1433600\nPAR2_PCT = 33\n"
                           "HOST = news.example.com\n")
                > 0);
    }
    Par2SettingsDialog parity(&ngPost, {}, false, false, window);
    auto *percentage = parity.findChild<QSpinBox *>("par2DefaultPct");
    QVERIFY(percentage);
    percentage->setValue(12);
    parity.accept();
    ngPost.saveConfig();

    QFile file(conf);
    QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString saved = QString::fromUtf8(file.readAll());
    const QString log = window->findChild<QTextBrowser *>("logBrowser")->toPlainText();

    // Kept in the file for the next start, while this run keeps its own values.
    QVERIFY2(saved.contains("PAR2_TOOL = par2\n"), qPrintable(saved));
    QVERIFY2(saved.contains("article_size = 1433600\n"), qPrintable(saved));
    QCOMPARE(NgPost::articleSize(), Q_INT64_C(716800));
    QVERIFY2(log.contains("used only after a restart: article_size"), qPrintable(log));

    // Edited on both sides: the window the user just validated wins, and the
    // value it drops is named so nothing disappears silently.
    QVERIFY2(saved.contains("PAR2_PCT = 12\n"), qPrintable(saved));
    QVERIFY2(log.contains("drops yours: par2_pct = 33"), qPrintable(log));

    // A [server] key written at the top level is not put back there: the server
    // it stands for goes in a block, as ngPost writes them.
    QVERIFY2(!saved.contains("HOST = news.example.com"), qPrintable(saved));
    QVERIFY2(saved.contains("\n[server]\nhost = news.example.com\n"), qPrintable(saved));
    QVERIFY2(log.contains("[server] section holds them now: host"), qPrintable(log));

    // Every save patches the two lines again, and says so only the first time.
    ngPost.saveConfig();
    file.close();
    QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString again = QString::fromUtf8(file.readAll());
    QVERIFY2(again.contains("PAR2_TOOL = par2\n"), qPrintable(again));
    QVERIFY2(again.contains("article_size = 1433600\n"), qPrintable(again));
    QCOMPARE(window->findChild<QTextBrowser *>("logBrowser")
                 ->toPlainText()
                 .count("used only after a restart"),
             1);
}

void TestMainWindow::a_hand_edited_server_block_is_reported()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\nPAR2_PCT = 10\n", &error);
    QVERIFY2(window, qPrintable(error));

    const QString conf = PathHelper::configFilePath();
    {
        QFile file(conf);
        QVERIFY(file.open(QIODevice::Append | QIODevice::Text));
        QVERIFY(file.write("\n[server]\nhost = news.hand.example\nport = 563\n"
                           "connection = 10\nenabled = true\n")
                > 0);
    }
    ngPost.saveConfig();

    const auto saved = [&conf] {
        QFile file(conf);
        return file.open(QIODevice::ReadOnly | QIODevice::Text) ? QString::fromUtf8(file.readAll())
                                                                : QString();
    };
    // ngPost changed none itself: the block is left as it is.
    QCOMPARE(saved().count("\n[server]\nhost = news.hand.example\nport = 563\n"), 1);
    auto log = [window]() {
        return window->findChild<QTextBrowser *>("logBrowser")->toPlainText();
    };
    QVERIFY2(log().contains("used after a restart"), qPrintable(log()));

    // Said for the edit, not for every save that follows.
    ngPost.saveConfig();
    QCOMPARE(saved().count("\n[server]\nhost = news.hand.example\nport = 563\n"), 1);
    QCOMPARE(log().count("used after a restart"), 1);

    // Read back, it is the server of the next start.
    QVERIFY(ngPost.parseDefaultConfig().isEmpty());
    QCOMPARE(ngPost.nntpServerCountForTest(), 1);
}

// Changed by hand and in ngPost: asked, and the answer is what is written.
void TestMainWindow::servers_changed_on_both_sides_are_asked_about()
{
    for (const bool fromFile : { true, false }) {
        HomeSandbox sandbox;
        int argc = 1;
        QByteArray arg0("tst_MainWindow");
        char *argv[] = { arg0.data(), nullptr };
        NgPost ngPost(argc, argv);
        QString error;
        auto *window = bootWindow(ngPost,
                                  "GROUPS = alt.binaries.test\n[server]\nhost = first.example\n"
                                  "port = 563\nconnection = 5\n",
                                  &error);
        QVERIFY2(window, qPrintable(error));
        ngPost.saveConfig();
        const QString conf = PathHelper::configFilePath();
        const auto saved = [&conf] {
            QFile file(conf);
            return file.open(QIODevice::ReadOnly | QIODevice::Text)
                ? QString::fromUtf8(file.readAll())
                : QString();
        };
        QString text = saved();
        QVERIFY(text.contains("host = first.example\n"));
        text.replace("host = first.example", "host = hand.example");
        QFile file(conf);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text));
        QVERIFY(file.write(text.toUtf8()) > 0);
        file.close();

        int asked = 0;
        QTimer answer;
        connect(&answer, &QTimer::timeout, this, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box || box->objectName() != QLatin1String("whichServersBox"))
                return;
            ++asked;
            ngPost.saveConfig(); // another save meanwhile waits for the answer
            for (QAbstractButton *button : box->buttons())
                if (box->buttonRole(button)
                    == (fromFile ? QMessageBox::RejectRole : QMessageBox::AcceptRole))
                    button->click();
        });
        answer.start(20);
        QVERIFY(renameServer(window, "window.example"));
        QCOMPARE(asked, 1);
        QCOMPARE(saved().contains("host = hand.example\n"), fromFile);
        QCOMPARE(saved().contains("host = window.example\n"), !fromFile);
        // Answered: not asked again until something changes.
        ngPost.saveConfig();
        QCOMPARE(asked, 1);
        QCOMPARE(saved().contains("host = hand.example\n"), fromFile);
        // Kept for a restart, the file's are still at stake when ngPost's change.
        QVERIFY(renameServer(window, "later.example"));
        QCOMPARE(asked, fromFile ? 2 : 1);
        if (fromFile)
            continue;
        // The same change on both sides is no question.
        text = saved().replace("host = later.example", "host = same.example");
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text));
        QVERIFY(file.write(text.toUtf8()) > 0);
        file.close();
        QVERIFY(renameServer(window, "same.example"));
        QCOMPARE(asked, 1);
        QCOMPARE(saved().count("host = same.example\n"), 1);
    }
}

// The file's blocks kept: nothing of it is lost, its legacy server nor its
// active profile, and an edit made while the question waits is asked about too.
void TestMainWindow::blocks_kept_from_the_file_are_whole()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    // Before [server] blocks: a single server above the settings.
    auto *window = bootWindow(ngPost,
                              "host = first.example\nssl = true\nport = 119\n"
                              "GROUPS = alt.binaries.test\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    const QString conf = PathHelper::configFilePath();
    const auto append = [&conf](const QByteArray &text) {
        QFile file(conf);
        return file.open(QIODevice::Append | QIODevice::Text) && file.write(text) > 0;
    };
    const auto saved = [&conf] {
        QFile file(conf);
        return file.open(QIODevice::ReadOnly | QIODevice::Text) ? QString::fromUtf8(file.readAll())
                                                                : QString();
    };
    QVERIFY(append("[server]\nhost = second.example\n"
                   "[vpn_profile]\nname = A\nbackend = openvpn\nconfig_file = a.ovpn\n"));
    ngPost.saveConfig();
    QCOMPARE(saved().count("\n[server]\nhost = first.example\nssl = true\nport = 119\n"), 1);
    QCOMPARE(saved().count("\n[server]\nhost = second.example\n"), 1);
    QCOMPARE(saved().count("\n[vpn_profile]\nname = A\n"), 1);

    // Edited again while it is asked: asked about that too, and kept.
    int asked = 0;
    bool edited = true;
    QTimer answer;
    connect(&answer, &QTimer::timeout, this, [&] {
        auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (!box || box->objectName() != QLatin1String("whichServersBox"))
            return;
        if (++asked == 1)
            edited = append("[server]\nhost = third.example\n");
        for (QAbstractButton *button : box->buttons())
            if (box->buttonRole(button) == QMessageBox::RejectRole)
                button->click();
    });
    answer.start(20);
    QVERIFY(renameServer(window, "window.example"));
    QCOMPARE(asked, 2);
    QVERIFY(edited);
    for (const char *kept : { "first", "second", "third" })
        QCOMPARE(saved().count(QString("host = %1.example\n").arg(kept)), 1);
    QVERIFY(!saved().contains("window.example"));

    // A profile ngPost alone knows is not named as the active one of the file's.
    QVERIFY(append("VPN_ACTIVE_PROFILE = A\n"));
    ngPost.saveConfig();
    QVERIFY2(saved().contains("\nVPN_ACTIVE_PROFILE = A\n"), qPrintable(saved()));
}

// A profile deleted in ngPost does not come back with the file's blocks: its
// tunnel file is gone, and the posts would go without the VPN.
void TestMainWindow::a_deleted_vpn_profile_does_not_come_back_data()
{
    QTest::addColumn<QString>("active");
    QTest::newRow("active in both") << "A";
    QTest::newRow("made active in the file") << "B";
}

void TestMainWindow::a_deleted_vpn_profile_does_not_come_back()
{
    QFETCH(const QString, active);
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    QDir folder(PathHelper::vpnDir());
    QVERIFY(folder.mkpath("."));
    for (const char *name : { "a.ovpn", "b.ovpn" }) {
        QFile file(folder.filePath(name));
        QVERIFY(file.open(QIODevice::WriteOnly) && file.write("client\n") > 0);
    }
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(
        ngPost,
        "GROUPS = alt.binaries.test\nVPN_ACTIVE_PROFILE = " + active
            + "\n[server]\nhost = first.example\n"
              "[vpn_profile]\nname = A\nbackend = openvpn\nconfig_file = a.ovpn\n"
              "[vpn_profile]\nname = B\nbackend = openvpn\nconfig_file = b.ovpn\n",
        &error);
    QVERIFY2(window, qPrintable(error));
    ngPost.saveConfig();
    const auto saved = [] {
        QFile file(PathHelper::configFilePath());
        return file.open(QIODevice::ReadOnly | QIODevice::Text) ? QString::fromUtf8(file.readAll())
                                                                : QString();
    };
    QString text = saved();
    QCOMPARE(text.count("[vpn_profile]"), 2);
    text.replace("host = first.example", "host = hand.example");
    text.replace("VPN_ACTIVE_PROFILE = B", "VPN_ACTIVE_PROFILE = A");
    {
        QFile file(PathHelper::configFilePath());
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text));
        QVERIFY(file.write(text.toUtf8()) > 0);
    }
    QTimer answer;
    connect(&answer, &QTimer::timeout, this, [] {
        auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (box && box->objectName() == QLatin1String("whichServersBox"))
            box->escapeButton()->click(); // those of the file
    });
    answer.start(20);
    QVERIFY(ngPost.vpnManager()->removeProfile("A"));
    text = saved();
    QVERIFY2(text.contains("\nhost = hand.example\n"), qPrintable(text));
    QVERIFY2(!text.contains("a.ovpn"), qPrintable(text));
    QVERIFY2(text.contains("config_file = b.ovpn\n"), qPrintable(text));
    QVERIFY2(text.contains("\nVPN_ACTIVE_PROFILE = B\n"), qPrintable(text));

    // ngPost's own kept: one made active in the file, and gone with it, is not
    // named either.
    text.replace("VPN_ACTIVE_PROFILE = B", "VPN_ACTIVE_PROFILE = C");
    text += "[vpn_profile]\nname = C\nbackend = openvpn\nconfig_file = c.ovpn\n";
    {
        QFile file(PathHelper::configFilePath());
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text));
        QVERIFY(file.write(text.toUtf8()) > 0);
    }
    answer.disconnect();
    connect(&answer, &QTimer::timeout, this, [] {
        auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (!box || box->objectName() != QLatin1String("whichServersBox"))
            return;
        for (QAbstractButton *button : box->buttons())
            if (box->buttonRole(button) == QMessageBox::AcceptRole)
                button->click();
    });
    QVERIFY(renameServer(window, "window.example"));
    text = saved();
    QVERIFY2(text.contains("\nhost = window.example\n"), qPrintable(text));
    QVERIFY2(!text.contains("c.ovpn"), qPrintable(text));
    QVERIFY2(text.contains("\nVPN_ACTIVE_PROFILE = B\n"), qPrintable(text));
}

// The default password asked for and missing: "random" is shown, and stays the
// choice once a default password is set.
void TestMainWindow::the_password_shown_by_auto_posting_is_the_one_used()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nAUTO_PACK = COMPRESS\n"
                              "AUTO_PASS = default\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    PackingSettings &dialog = packingSettings(window);
    auto *use = dialog.findChild<QComboBox *>("archivePasswordCB");
    auto *pass = dialog.findChild<QLineEdit *>("rarPassEdit");
    QVERIFY(use && pass);
    pick(use, kFixedPassword);
    pass->setText("hunter2");
    takePacking(ngPost, dialog);
    auto *choice = window->autoWidget()->findChild<QComboBox *>("passModeCB");
    QCOMPARE(choice->currentIndex(), 1);
    QCOMPARE(ngPost.autoPassChoice(), NgPost::AutoPass::Random);

    // Chosen, then taken away: saved at once as what is shown.
    choice->setCurrentIndex(2);
    QCOMPARE(ngPost.autoPassChoice(), NgPost::AutoPass::Default);
    PackingSettings &without = packingSettings(window);
    pick(without.findChild<QComboBox *>("archivePasswordCB"), kRandomPassword);
    takePacking(ngPost, without);
    QFile file(PathHelper::configFilePath());
    QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
    QVERIFY(file.readAll().contains("\nAUTO_PASS = random\n"));
}

// Out of the range its box shows, a value of the file stays until the user
// changes that very one; so does the password of a server without a user.
void TestMainWindow::a_value_nobody_touched_is_kept()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nretry = 20\nthread = 64\n"
                              "AUTO_LENGTH_NAME = 80\n"
                              "[server]\nhost = first.example\nuser = me\npass = secret\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    window->findChild<QCheckBox *>("autoCloseCB")->toggle();
    window->autoWidget()->findChild<QCheckBox *>("keepRarCB")->toggle();
    QVERIFY(fillServer(window, 0, [](ServerEditDialog *dialog) {
        dialog->findChild<QLineEdit *>("serverUserEdit")->clear();
    })); // saves
    const auto saved = [] {
        QFile file(PathHelper::configFilePath());
        return file.open(QIODevice::ReadOnly | QIODevice::Text) ? QString::fromUtf8(file.readAll())
                                                                : QString();
    };
    for (const char *line : { "\nretry = 20\n",
                              "\nthread  =  64\n",
                              "\nAUTO_LENGTH_NAME = 80\n",
                              "\npass = secret\n" })
        QVERIFY2(saved().contains(line), qPrintable(line + saved()));
    window->findChild<QSpinBox *>("threadSB")->setValue(3);
    ngPost.saveConfig();
    QVERIFY(saved().contains("\nthread  =  3\n"));
    QVERIFY(saved().contains("\nretry = 20\n"));
}

// What is half typed is never saved: the last valid value is, whatever saves.
void TestMainWindow::a_half_typed_setting_is_not_saved()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const QString root = sandbox.rootPath();
    QVERIFY(QDir(root).mkpath("nzb"));
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nFROM = me@here.com\n"
                                      "nzbPath = %1\ninputDir = %1\nMONITOR_EXTENSIONS = mkv\n"
                                      "[server]\nhost = first.example\nport = 563\n"
                                      "connection = 5\n")
                                  .arg(root),
                              &error);
    QVERIFY2(window, qPrintable(error));
    const auto saved = [] {
        QFile file(PathHelper::configFilePath());
        return file.open(QIODevice::ReadOnly | QIODevice::Text) ? QString::fromUtf8(file.readAll())
                                                                : QString();
    };
    ngPost.saveConfig();
    const QString before = saved();
    const auto edit = [window](const char *name) { return window->findChild<QLineEdit *>(name); };
    const auto type = [&](const char *name, const QString &text) { edit(name)->setText(text); };
    auto *size = window->findChild<QSpinBox *>("articleSizeSB");
    QVERIFY(size);
    auto *sizeText = size->findChild<QLineEdit *>();
    sizeText->setText("12"); // on its way to 1200000
    type("nzbPathEdit", root + "/nz");
    type("fromEdit", "");
    type("autoDirEdit", root + "/nowhere");
    type("extensionFilterEdit", "mk");
    window->findChild<QPlainTextEdit *>("groupsEdit")->setPlainText("alt.bin");
    ngPost.saveConfig(); // by the VPN, the theme, an update...
    QCOMPARE(saved(), before);

    // Asked for: what is valid is taken, and the rest keeps its last value.
    window->findChild<QPlainTextEdit *>("groupsEdit")
        ->setPlainText("alt.one, alt.two\nalt.three\n");
    type("nzbPathEdit", root + "/nzb");
    window->takeSettings();
    ngPost.saveConfig();
    const QString after = saved();
    for (const QString &line : { QString("GROUPS   = alt.one,alt.two,alt.three\n"),
                                 QString("nzbPath  = %1/nzb\n").arg(root),
                                 QString("inputDir = %1\n").arg(root),
                                 QString("MONITOR_EXTENSIONS = mk\n"),
                                 QString("host = first.example\nport = 563\n"),
                                 QString("connection = 5\n") })
        QVERIFY2(after.contains(line), qPrintable(line + after));
    const auto sizeLine = [](const QString &text) {
        return text.mid(text.indexOf("\narticle_size = "), 30).section('\n', 1, 1);
    };
    QCOMPARE(sizeLine(after), sizeLine(before));

    // Validated one by one, each goes with the next save.
    type("extensionFilterEdit", "mkv, iso");
    emit edit("extensionFilterEdit")->editingFinished();
    window->findChild<QCheckBox *>("autoCloseCB")->toggle();
    window->findChild<QSpinBox *>("nbRetrySB")->setValue(7);
    ngPost.saveConfig();
    QVERIFY(saved().contains("\nMONITOR_EXTENSIONS = mkv,iso\n"));
    QVERIFY(saved().contains("\nAUTO_CLOSE_TABS = true\n"));
    QVERIFY(saved().contains("\nretry = 7\n"));
}

// A file read empty is a reference: what is added to it since is an edit.
void TestMainWindow::what_is_added_to_an_empty_file_is_kept()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "", &error);
    QVERIFY2(window, qPrintable(error));
    {
        QFile file(PathHelper::configFilePath());
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text));
        QVERIFY(file.write("MY_OWN_NOTE = keep-me\nPAR2_PCT = 33\n"
                           "[server]\nhost = hand.example\n")
                > 0);
    }
    ngPost.saveConfig();
    QFile file(PathHelper::configFilePath());
    QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString saved = QString::fromUtf8(file.readAll());
    QVERIFY2(saved.contains("MY_OWN_NOTE = keep-me\n"), qPrintable(saved));
    QVERIFY2(saved.contains("\nPAR2_PCT = 33\n"), qPrintable(saved));
    QVERIFY2(saved.contains("\n[server]\nhost = hand.example\n"), qPrintable(saved));
}

void TestMainWindow::a_conflict_on_a_password_does_not_print_it()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nRAR_PASS = as-ngPost-read-it\n",
                              &error);
    QVERIFY2(window, qPrintable(error));

    const QString conf = PathHelper::configFilePath();
    const QString onlyOnDisk = QStringLiteral("edited-behind-ngPost-back");
    {
        QFile file(conf);
        QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
        QString text = QString::fromUtf8(file.readAll());
        file.close();
        text.replace("RAR_PASS = as-ngPost-read-it", "RAR_PASS = " + onlyOnDisk);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text));
        QVERIFY(file.write(text.toUtf8()) > 0);
    }

    // The window changes it too, which makes it a conflict: ngPost keeps its
    // own value and says which line it dropped.
    PackingSettings &dialog = packingSettings(window);
    auto *box = dialog.findChild<QComboBox *>("archivePasswordCB");
    auto *edit = dialog.findChild<QLineEdit *>("rarPassEdit");
    QVERIFY(box && edit);
    pick(box, kFixedPassword);
    edit->setText("typed-in-the-window");
    takePacking(ngPost, dialog);

    const QString log = window->findChild<QTextBrowser *>("logBrowser")->toPlainText();
    QVERIFY2(log.contains("rar_pass"), qPrintable(log));
    QVERIFY2(!log.contains(onlyOnDisk), "a credential must never reach the log");
}

void TestMainWindow::a_conflict_on_archiver_switches_does_not_print_them()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nRAR_TOOL = rar\nRAR_EXTRA = -m0\n",
                              &error);
    QVERIFY2(window, qPrintable(error));

    // A password glued to the switches in the file...
    const QString conf = PathHelper::configFilePath();
    const QString onlyOnDisk = QStringLiteral("edited-behind-ngPost-back");
    {
        QFile file(conf);
        QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
        QString text = QString::fromUtf8(file.readAll());
        file.close();
        QVERIFY2(text.contains("RAR_EXTRA = -m0"), qPrintable(text));
        text.replace("RAR_EXTRA = -m0", "RAR_EXTRA = -m0 -hp" + onlyOnDisk);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text));
        QVERIFY(file.write(text.toUtf8()) > 0);
    }

    // ...while the window switches archiver, which drops ngPost's own switches:
    // changed on both sides, so ngPost keeps its value and names the line.
    PackingSettings &dialog = packingSettings(window);
    auto *tool = dialog.findChild<QComboBox *>("rarTool");
    QVERIFY(tool);
    tool->setCurrentIndex(tool->findData(QStringLiteral("7zip")));
    takePacking(ngPost, dialog);

    const QString log = window->findChild<QTextBrowser *>("logBrowser")->toPlainText();
    QVERIFY2(log.contains("drops yours: rar_extra"), qPrintable(log));
    QVERIFY2(!log.contains(onlyOnDisk), "an archive password must never reach the log");
}

void TestMainWindow::commented_examples_survive_being_uncommented()
{
    // Everything after the = goes to the tool or the shell, so a note in
    // parentheses at the end of an example becomes an argument.
    const QRegularExpression example("^#([A-Za-z_0-9]+)\\s*=\\s*(.+)$");
    const QRegularExpression note("\\([^()]*\\)\\s*$");
    auto check = [&](QString const &text, QString const &what) {
        for (QString const &line : text.split(QLatin1Char('\n'))) {
            const auto m = example.match(line.trimmed());
            if (!m.hasMatch())
                continue;
            // A command may legitimately hold parentheses inside its own
            // quotes; only a note tacked on at the end is the trap.
            if (m.captured(2).contains(QLatin1Char('"')))
                continue;
            QVERIFY2(!note.match(m.captured(2)).hasMatch(),
                     qPrintable(what + ": " + line.trimmed()));
        }
    };

    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    ngPost.saveConfig();
    QFile written(PathHelper::configFilePath());
    QVERIFY(written.open(QIODevice::ReadOnly | QIODevice::Text));
    check(QString::fromUtf8(written.readAll()), "the configuration ngPost writes");

    for (QString const &name :
         { QStringLiteral("ngPost.conf.example"), QStringLiteral("ngPost_fr.conf") }) {
        QFile shipped(QStringLiteral(NGPOST_SOURCE_ROOT) + QLatin1Char('/') + name);
        QVERIFY2(shipped.open(QIODevice::ReadOnly | QIODevice::Text), qPrintable(name));
        check(QString::fromUtf8(shipped.readAll()), name);
    }
}

void TestMainWindow::custom_parity_arguments_are_never_rewritten()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    // The line of issue #15, next to the one the PAR2 Settings dialog maintains.
    const QString mine = "c /rr10 /sn3000 /rd3 /ls2 /lr260000000 /lc288";
    const QString ngPostLine = "c /rr10 /ss1048576 /rd3";
    const QString config = QString("GROUPS = alt.binaries.test\nPAR2_TOOL = multipar\n"
                                   "PAR2_PCT = 10\nPAR2_ARGS = %1\n%2PAR2_ARGS_CUSTOM = %3\n");

    {
        // Commented out, the custom line does not exist for ngPost.
        NgPost ngPost(argc, argv);
        QString error;
        auto *window = bootWindow(ngPost, config.arg(ngPostLine, "#", mine), &error);
        QVERIFY2(window, qPrintable(error));
        Par2SettingsDialog parity(&ngPost, {}, false, false, window);
        QVERIFY(!parity.findChild<QCheckBox *>("par2Custom")->isChecked());
        QCOMPARE(parity.findChild<QPlainTextEdit *>("par2Arguments")->toPlainText(), ngPostLine);
    }

    // Uncommented, it is what runs, and nothing may rewrite it.
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, config.arg(ngPostLine, "", mine), &error);
    QVERIFY2(window, qPrintable(error));

    Par2SettingsDialog parity(&ngPost, {}, false, false, window);
    auto *custom = parity.findChild<QCheckBox *>("par2Custom");
    QVERIFY(custom);
    QVERIFY2(custom->isChecked(), "an uncommented PAR2_ARGS_CUSTOM must reach the dialog");
    QCOMPARE(parity.findChild<QPlainTextEdit *>("par2Arguments")->toPlainText(), mine);
    // Touch another setting: the dialog now saves, and must still not touch them.
    auto *percentage = parity.findChild<QSpinBox *>("par2DefaultPct");
    QVERIFY(percentage);
    percentage->setValue(percentage->value() == 10 ? 12 : 10);
    parity.accept();

    ngPost.saveConfig();
    QFile file(PathHelper::configFilePath());
    QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString saved = QString::fromUtf8(file.readAll());
    QVERIFY2(saved.contains("PAR2_ARGS_CUSTOM = " + mine + "\n"), qPrintable(saved));

    // Reading it back keeps it, so the save that follows cannot drift either.
    QVERIFY(ngPost.parseDefaultConfig().isEmpty());
    ngPost.saveConfig();
    file.close();
    QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
    QVERIFY(QString::fromUtf8(file.readAll()).contains("PAR2_ARGS_CUSTOM = " + mine + "\n"));
}


void TestMainWindow::a_setting_appended_below_the_servers_is_merged()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    // No PAR2_TOOL: automatic discovery never falls back to another engine, so
    // the arguments read back below are the file's whatever is installed here.
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nPAR2_PCT = 10\n\n"
                              "[server]\nhost = news.example.com\nport = 563\nssl = true\n"
                              "user = me\npass = secret\nconnection = 5\nenabled = true\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    ngPost.saveConfig(); // the file as ngPost writes it: servers below the settings
    auto log = [window]() {
        return window->findChild<QTextBrowser *>("logBrowser")->toPlainText();
    };
    const QString conf = PathHelper::configFilePath();
    auto configText = [&conf]() {
        QFile file(conf);
        return file.open(QIODevice::ReadOnly | QIODevice::Text) ? QString::fromUtf8(file.readAll())
                                                                : QString();
    };

    // Appended at the very end, below the [server] block: ngPost reads both
    // lines as settings when it starts, so the merge must as well.
    const QString mine = "c -l -m1024 -r8";
    {
        QFile file(conf);
        QVERIFY(file.open(QIODevice::Append | QIODevice::Text));
        QVERIFY(
            file.write(QString("PAR2_ARGS_CUSTOM = %1\nMY_OWN_NOTE = keep-me\n").arg(mine).toUtf8())
            > 0);
    }
    ngPost.saveConfig();

    QCOMPARE(ngPost.par2ArgsInUse(), mine);
    QVERIFY2(log().contains("taken from your file: par2_args_custom"), qPrintable(log()));
    QVERIFY2(!log().contains("used after a restart"), "a setting is not a change to a block");
    QString saved = configText();
    QCOMPARE(saved.count("PAR2_ARGS_CUSTOM = " + mine + "\n"), 1);
    QVERIFY2(saved.contains("MY_OWN_NOTE = keep-me\n"), qPrintable(saved));
    QVERIFY(saved.indexOf("PAR2_ARGS_CUSTOM = " + mine) < saved.indexOf("\n[server]\n"));
    QVERIFY2(saved.contains("host = news.example.com\n"), qPrintable(saved));

    // A key the block owns is a change to that block: kept there, and said.
    {
        QFile file(conf);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text));
        QVERIFY(file.write(
                    saved.replace("host = news.example.com", "host = news.other.example").toUtf8())
                > 0);
    }
    ngPost.saveConfig();
    QVERIFY2(log().contains("used after a restart"), qPrintable(log()));
    QVERIFY(configText().contains("host = news.other.example\n"));
}

void TestMainWindow::lengths_edited_in_the_file_are_not_reverted_by_the_tabs()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nLENGTH_NAME = 22\nLENGTH_PASS = 15\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    ngPost.saveConfig();
    const QString conf = PathHelper::configFilePath();
    auto configText = [&conf]() {
        QFile file(conf);
        return file.open(QIODevice::ReadOnly | QIODevice::Text) ? QString::fromUtf8(file.readAll())
                                                                : QString();
    };
    {
        QString text = configText();
        QVERIFY2(text.contains("LENGTH_NAME = 22\n"), qPrintable(text));
        QVERIFY2(text.contains("LENGTH_PASS = 15\n"), qPrintable(text));
        // At the start of a line: AUTO_LENGTH_NAME and AUTO_LENGTH_PASS stay.
        text.replace("\nLENGTH_NAME = 22", "\nLENGTH_NAME = 30");
        text.replace("\nLENGTH_PASS = 15", "\nLENGTH_PASS = 20");
        QFile file(conf);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text));
        QVERIFY(file.write(text.toUtf8()) > 0);
    }

    // The second save is the one that used to write the spin box back over the
    // file, after the first had announced the value as taken.
    ngPost.saveConfig();
    ngPost.saveConfig();
    const QString saved = configText();
    QVERIFY2(saved.contains("LENGTH_NAME = 30\n"), qPrintable(saved));
    QVERIFY2(saved.contains("LENGTH_PASS = 20\n"), qPrintable(saved));
    const QString log = window->findChild<QTextBrowser *>("logBrowser")->toPlainText();
    QVERIFY2(log.contains("taken from your file: length_name, length_pass"), qPrintable(log));
    QVERIFY2(!log.contains("used only after a restart"), qPrintable(log));
    // A tab opened afterwards starts from them, and the dialog offers them.
    PostingWidget *fresh = window->addNewQuickTab();
    QCOMPARE(fresh->findChild<QSpinBox *>("nameLengthSB")->value(), 30);
    QCOMPARE(fresh->findChild<QSpinBox *>("passLengthSB")->value(), 20);
    PackingSettings &dialog = packingSettings(window);
    QCOMPARE(dialog.findChild<QSpinBox *>("nameLengthDefaultSB")->value(), 30);
    QCOMPARE(dialog.findChild<QSpinBox *>("passLengthDefaultSB")->value(), 20);
}

void TestMainWindow::parity_settings_taken_from_the_file_reach_the_posting_tabs()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\nPAR2_PCT = 10\n", &error);
    QVERIFY2(window, qPrintable(error));
    ngPost.saveConfig();
    const QString conf = PathHelper::configFilePath();
    const QString mine = "c -l -m1024 -r8";
    {
        QFile file(conf);
        QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
        QString text = QString::fromUtf8(file.readAll());
        file.close();
        QVERIFY2(text.contains("PAR2_PCT = 10\n"), qPrintable(text));
        text.replace("PAR2_PCT = 10", "PAR2_PCT = 33");
        text += QString("PAR2_ARGS_CUSTOM = %1\n").arg(mine);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text));
        QVERIFY(file.write(text.toUtf8()) > 0);
    }
    ngPost.saveConfig();
    QCOMPARE(ngPost.par2DefaultPercentage(), 33u);

    // Both the quick post and the auto post tab: their default redundancy and
    // the arguments their tooltip says a post runs with.
    auto *box = window->findChild<PostingWidget *>()->findChild<QSpinBox *>("redundancySB");
    QVERIFY(box);
    QVERIFY2(box->specialValueText().contains("33"), qPrintable(box->specialValueText()));
    QVERIFY2(box->toolTip().contains(mine), qPrintable(box->toolTip()));
    const QComboBox *rate = autoPar2(window->autoWidget());
    QVERIFY2(rate->itemText(kAutoGeneralRate).contains("33"), qPrintable(rate->itemText(0)));
    QVERIFY2(rate->toolTip().contains(mine), qPrintable(rate->toolTip()));
}

void TestMainWindow::saving_the_parity_dialog_keeps_the_engine_fallback_right()
{
#ifndef Q_OS_UNIX
    QSKIP("The test isolates automatic discovery using PATH");
#else
    HomeSandbox sandbox;
    const QString binDir = sandbox.rootPath() + "/bin";
    QVERIFY(QDir().mkpath(binDir));
    const QString installed = binDir + "/par2";
    {
        QFile fake(installed);
        QVERIFY(fake.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(fake.write("#!/bin/sh\nexit 0\n") > 0);
        fake.close();
        QVERIFY(fake.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                    | QFileDevice::ExeOwner));
    }
    const QByteArray savedPath = qgetenv("PATH");
    qputenv("PATH", binDir.toLocal8Bit());
    const auto restorePath = qScopeGuard([&] { qputenv("PATH", savedPath); });
    QVERIFY(!QFile::exists(QCoreApplication::applicationDirPath() + "/parpar"));

    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nPAR2_TOOL = parpar\nPAR2_PCT = 10\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    QCOMPARE(ngPost.par2ToolInUse(), par2::Tool::Par2cmdline);
    QCOMPARE(ngPost.par2PathForTest(), installed);
    auto log = [window]() {
        return window->findChild<QTextBrowser *>("logBrowser")->toPlainText();
    };

    {
        // Only the redundancy changes. ParPar is still missing, and this run
        // keeps posting with the engine it fell back to -- not with an empty
        // path, which is what the window's own path field holds for ParPar.
        Par2SettingsDialog parity(&ngPost, {}, false, false, window);
        auto *percentage = parity.findChild<QSpinBox *>("par2DefaultPct");
        QVERIFY(percentage);
        percentage->setValue(12);
        parity.accept();
    }
    QCOMPARE(ngPost.par2ToolInUse(), par2::Tool::Par2cmdline);
    QCOMPARE(ngPost.par2PathForTest(), installed);
    // The missing engine did not change: said at startup, not again.
    QCOMPARE(log().count("PAR2_TOOL = parpar is not installed here"), 1);

    {
        // Choosing the installed engine ends the fallback, and the arguments
        // the window builds for it are the ones this run passes.
        Par2SettingsDialog parity(&ngPost, {}, false, false, window);
        auto *tool = parity.findChild<QComboBox *>("par2Tool");
        QVERIFY(tool);
        tool->setCurrentIndex(tool->findData(int(par2::Tool::Par2cmdline)));
        auto *percentage = parity.findChild<QSpinBox *>("par2DefaultPct");
        QVERIFY(percentage);
        percentage->setValue(14);
        parity.accept();
    }
    QCOMPARE(ngPost.par2ToolInUse(), par2::Tool::Par2cmdline);
    QCOMPARE(ngPost.par2PathForTest(), installed);
    QVERIFY(!ngPost.par2ArgsInUse().isEmpty());
    QCOMPARE(ngPost.par2ArgsInUse(), ngPost.par2ArgsConfigured());
#endif
}


void TestMainWindow::explicit_missing_parity_engine_is_reported()
{
#ifndef Q_OS_UNIX
    QSKIP("The test isolates automatic discovery using PATH");
#else
    HomeSandbox sandbox;
    const QByteArray savedPath = qgetenv("PATH");
    qputenv("PATH", sandbox.rootPath().toLocal8Bit());
    const auto restorePath = qScopeGuard([&] { qputenv("PATH", savedPath); });
    QVERIFY(!QFile::exists(QCoreApplication::applicationDirPath() + "/parpar"));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nPAR2_TOOL = parpar\nPAR2_PCT = 10\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    const auto log = window->findChild<QTextBrowser *>("logBrowser")->toPlainText();
    QVERIFY2(log.contains("PAR2_TOOL = parpar: no executable was found"), qPrintable(log));
    QVERIFY(log.contains("PAR2_SOURCE = custom"));
#endif
}

void TestMainWindow::automatic_archiver_ignores_the_legacy_path()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(
        ngPost,
        "GROUPS = alt.binaries.test\nRAR_SOURCE = auto\nRAR_PATH = /ignored/7z\n",
        &error);
    QVERIFY2(window, qPrintable(error));
    PackingSettings &dialog = packingSettings(window);
    QCOMPARE(dialog.findChild<QComboBox *>("rarTool")->currentData().toString(), QString("rar"));
    QVERIFY(window->findChild<QTextBrowser *>("logBrowser")
                ->toPlainText()
                .contains("RAR_PATH is ignored because RAR_SOURCE = auto"));
}

void TestMainWindow::failed_compressor_reports_unrestored_sources()
{
#ifndef Q_OS_UNIX
    QSKIP("Uses an executable script with a missing interpreter");
#else
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    const QString source = sandbox.rootPath() + "/original.bin";
    QFile input(source);
    QVERIFY(input.open(QIODevice::WriteOnly));
    input.write("original contents");
    input.close();
    const auto compressor = makeFakeExecutable(sandbox.rootPath(), "rar");
    QFile script(compressor);
    QVERIFY(script.open(QIODevice::WriteOnly));
    script.write("#!/ngpost-test/missing-interpreter\n");
    script.close();
    PostingJobOptions options;
    options.files = { QFileInfo(source) };
    options.inputPaths = { source };
    options.nzbFilePath = sandbox.rootPath() + "/test.nzb";
    options.tmpPath = sandbox.rootPath();
    options.rarPath = compressor;
    options.rarName = "archive";
    options.doCompress = true;
    options.obfuscateFileName = true;
    QSignalSpy errors(&ngPost, &NgPost::error);
    {
        PostingJob job(&ngPost, options);
        // This job belongs to the test, not to NgPost's managed queue.
        disconnect(&job, &PostingJob::postingFinished, &ngPost, nullptr);
        QSignalSpy finished(&job, &PostingJob::postingFinished);
        QVERIFY(QMetaObject::invokeMethod(&job,
                                          "onStartPosting",
                                          Qt::DirectConnection,
                                          Q_ARG(bool, false)));
        QVERIFY(!QFile::exists(source));
        // Occupy the original name before the queued FailedToStart handler runs.
        QVERIFY(input.open(QIODevice::WriteOnly));
        input.write("replacement");
        input.close();
        QTRY_COMPARE(finished.count(), 1);
        QString messages;
        for (const auto &row : errors)
            messages += row.first().toString() + '\n';
        QVERIFY2(messages.contains("Couldn't restore") && messages.contains(source),
                 qPrintable(messages));
        QVERIFY2(messages.contains("Some source files are still under their obfuscated name"),
                 qPrintable(messages));
        QVERIFY(input.open(QIODevice::ReadOnly));
        QCOMPARE(input.readAll(), QByteArray("replacement"));
        input.close();
        QVERIFY(input.remove()); // destructor can now retry the restoration
    }
    QVERIFY(input.open(QIODevice::ReadOnly));
    QCOMPARE(input.readAll(), QByteArray("original contents"));
#endif
}

void TestMainWindow::shutdown_waits_for_every_post_data()
{
    QTest::addColumn<bool>("submitAll");
    QTest::addColumn<bool>("autoClose");
    QTest::addColumn<bool>("startDefault");
    QTest::addColumn<QString>("resolveBlockers");
    // These two rows protect the existing backend queue barrier.
    QTest::newRow("five queued posts") << true << false << true << QString("post");
    QTest::newRow("five queued posts, auto close") << true << true << true << QString("post");
    // Every row below requires the prepared-tab barrier and its deferred recheck.
    for (const bool autoClose : { false, true }) {
        const QByteArray suffix = autoClose ? ", auto close" : "";
        QTest::newRow("submit unstarted posts" + suffix)
            << false << autoClose << true << QString("post");
        QTest::newRow("submit default tab" + suffix)
            << false << autoClose << false << QString("post");
        QTest::newRow("clear unstarted posts" + suffix)
            << false << autoClose << true << QString("clear");
        QTest::newRow("clear default tab" + suffix)
            << false << autoClose << false << QString("clear");
        QTest::newRow("close unstarted posts" + suffix)
            << false << autoClose << true << QString("close");
    }
}

void TestMainWindow::closing_keeps_the_queue_before_the_window_goes()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("only the queue engine keeps posts when the window closes");
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    // ARTICLE_SIZE stays the default: it is process-wide and would leak into
    // the next tests. Slow replies keep a 20 MB post going long enough.
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                      "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                      "connection = 1\n")
                                  .arg(root)
                                  .arg(mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    window->show();
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QList<QPointer<PostingWidget>> posts{ qobject_cast<PostingWidget *>(tabs->widget(quickAt())),
                                          window->addNewQuickTab() };
    for (int i = 0; i < posts.size(); ++i) {
        QFile file(root + QString("/kept-%1.bin").arg(i));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(i == 0 ? 20 * 1024 * 1024 : 64000, char('a' + i)));
        file.close();
        posts[i]->addPath(file.fileName(), 0);
        posts[i]->postFiles(true);
    }
    QTRY_VERIFY_WITH_TIMEOUT(mock.receivedArticles().size() > 1, 20000);
    QVERIFY(ngPost.postQueue());
    const QList<qint64> order = ngPost.postQueue()->order();
    QCOMPARE(order.size(), 2);

    bool confirmed = false;
    QTimer confirm;
    connect(&confirm, &QTimer::timeout, window, [&] {
        for (auto *widget : QApplication::topLevelWidgets()) {
            auto *box = qobject_cast<QMessageBox *>(widget);
            if (box && box->objectName() == QLatin1String("queueCloseBox"))
                for (QAbstractButton *button : box->buttons())
                    if (button->text() == QLatin1String("Keep the queue and quit")) {
                        confirmed = true;
                        button->click();
                    }
        }
    });
    confirm.start(5);
    QVERIFY(!window->close()); // not yet: the queue is being kept
    confirm.stop();
    QVERIFY(confirmed);
    QVERIFY(window->isVisible());
    QVERIFY(!window->close()); // asked again meanwhile: no second question
    QTRY_VERIFY_WITH_TIMEOUT(!window->isVisible(), 20000);

    QCOMPARE(ngPost.postQueue()->order(), order);
    const queue::QueueEntry *first = ngPost.postQueue()->find(order.first());
    QCOMPARE(first->lifecycle, queue::Lifecycle::Queued);
    QVERIFY(first->transferManifestEngaged);
    const int received = mock.receivedArticles().size();
    QTest::qWait(300);
    QCOMPARE(mock.receivedArticles().size(), received);
}

// The drawer is the queue engine's own (lot C7a.1): it appears with the queue,
// folded while empty, counts its posts in the bottom bar and follows the
// transfer; its commands act on that queue.
void TestMainWindow::the_queue_drawer_shows_the_queue_that_posts()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("the drawer shows the queue engine's queue");
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                      "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                      "connection = 1\n")
                                  .arg(root)
                                  .arg(mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    window->show();
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QList<QPointer<PostingWidget>> posts{ qobject_cast<PostingWidget *>(tabs->widget(quickAt())),
                                          window->addNewQuickTab() };
    for (int i = 0; i < posts.size(); ++i) {
        QFile file(root + QString("/drawn-%1.bin").arg(i));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(i == 0 ? 20 * 1024 * 1024 : 64000, char('a' + i)));
        file.close();
        posts[i]->addPath(file.fileName(), 0);
        posts[i]->postFiles(true);
    }
    QTRY_VERIFY_WITH_TIMEOUT(window->queuePanel() != nullptr, 10000);
    QueuePanel *panel = window->queuePanel();
    auto *toggle = window->findChild<QPushButton *>("navQueue");
    auto *count = window->findChild<QLabel *>("queueCountBadge");
    QVERIFY(toggle && toggle->isVisible());
    QTRY_COMPARE_WITH_TIMEOUT(panel->model()->rowCount(), 2, 10000);
    QTRY_COMPARE_WITH_TIMEOUT(count->text(), QString("2"), 5000);
    // Posts made from files dropped on it (lot C7a.7b), and "Open".
    QVERIFY(panel->action(QueuePanel::Command::AddFiles)->isVisible());
    QVERIFY(panel->action(QueuePanel::Command::Edit)->isVisible());
    // The queue is a tab, first in the bar (D1, lot C7a.6, design 154).
    QVERIFY(window->queueTab());
    QCOMPARE(tabs->indexOf(window->queueTab()), 0);
    tabs->setCurrentIndex(historyAt());
    toggle->click();
    QCOMPARE(tabs->currentWidget(), window->queueTab());
    QVERIFY(panel->isVisible());
    // The transfer, as it goes.
    const QModelIndex first = panel->model()->index(0, 0);
    QTRY_VERIFY_WITH_TIMEOUT(panel->model()->data(first, QueueTableModel::PercentRole).toInt() >= 0,
                             20000);
    // Its commands act on that queue: the second one held.
    const qint64 second = ngPost.postQueue()->order().value(1);
    panel->selectPosts({ second });
    panel->trigger(QueuePanel::Command::Hold);
    QTRY_VERIFY_WITH_TIMEOUT(ngPost.postQueue()->find(second)->held, 5000);
    ngPost.postQueue()->setPaused(true); // nothing more is sent before the end
}

// The time left (lot C7b.7): the queue's by its button, the same as in its
// footer, and the transfer's after its counters, about that transfer only:
// gone as soon as it sends no more, its post still "posting" while the history
// refuses its confirmations; the next one's waits for its own counters
// (reviews 193, 194).
void TestMainWindow::the_time_left_goes_with_the_transfer_it_is_about()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("the time left is the queue engine's");
    qputenv("NGPOST_TEST_FLUSH_WAIT_MS", "300");
    const auto unset = qScopeGuard([] { qunsetenv("NGPOST_TEST_FLUSH_WAIT_MS"); });
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                      "POST_DB = %1/history.sqlite\n"
                                      "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                      "connection = 1\n")
                                  .arg(root)
                                  .arg(mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    QVERIFY(ngPost.ensureHistoryStoreForTest()); // on POST_DB
    window->show();
    auto sql = [&root](const QString &statement) {
        const QString name = QUuid::createUuid().toString();
        bool ok = false;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            db.setDatabaseName(root + "/history.sqlite");
            ok = db.open() && QSqlQuery(db).exec(statement);
        }
        QSqlDatabase::removeDatabase(name);
        return ok;
    };
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    const QList<QPointer<PostingWidget>> posts{ qobject_cast<PostingWidget *>(
                                                    tabs->widget(quickAt())),
                                                window->addNewQuickTab() };
    for (int i = 0; i < posts.size(); ++i) {
        QFile file(root + QString("/timed-%1.bin").arg(i));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(i == 0 ? 32 * 1024 * 1024 : 2 * 1024 * 1024, char('t' + i)));
        file.close();
        posts[i]->addPath(file.fileName(), 0);
        posts[i]->postFiles(true);
    }
    QTRY_VERIFY_WITH_TIMEOUT(window->queuePanel() != nullptr, 10000);
    QueuePanel *panel = window->queuePanel();
    auto *executor = qobject_cast<PostingJobExecutor *>(ngPost.queueExecutor());
    auto *total = window->findChild<QLabel *>("queueEtaLabel");
    auto *active = window->findChild<QLabel *>("queueActiveEtaLabel");
    QVERIFY(executor && total && active);
    QTRY_COMPARE_WITH_TIMEOUT(ngPost.postQueue()->order().size(), 2, 10000);
    const qint64 first = ngPost.postQueue()->order().value(0);
    const QString time = QStringLiteral("(\\d\\d+:\\d\\d:\\d\\d|--:--:--)");
    QTRY_VERIFY_WITH_TIMEOUT(active->isVisible(), 20000);
    QVERIFY2(QRegularExpression("^· " + time + " left$").match(active->text()).hasMatch(),
             qPrintable(active->text()));
    QVERIFY(total->isVisible());
    const QRegularExpressionMatch queueLeft = QRegularExpression("^· queue " + time + "$")
                                                  .match(total->text());
    QVERIFY2(queueLeft.hasMatch(), qPrintable(total->text()));
    const QString counts = panel->findChild<QLabel *>("queueCounts")->text();
    QVERIFY2(counts.endsWith(" · " + queueLeft.captured(1) + " left"), qPrintable(counts));

    // Told of a job other than the one the counters show, the bar says no time
    // left at their next refresh, then follows the job sending again.
    QPointer<PostingJob> sending = executor->runtime(first);
    QVERIFY(sending);
    // A runtime's: it writes nothing to the history (review 196.1).
    QPointer<PostingJob> stranger = new PostingJob(&ngPost,
                                                   PostingJobOptions(),
                                                   JobExecutionContext());
    const auto dropStranger = qScopeGuard([&stranger] { delete stranger; });
    auto *counters = window->findChild<QLabel *>("uploadLbl");
    QVERIFY(counters);
    window->showQueueTransfer(first, stranger);
    const QString counted = counters->text();
    QTRY_VERIFY_WITH_TIMEOUT(counters->text() != counted, 5000);
    QVERIFY(!active->isVisible());
    window->showQueueTransfer(first, sending);
    QTRY_VERIFY_WITH_TIMEOUT(active->isVisible(), 5000);

    // From now on the history refuses what is confirmed: the transfer ends
    // holding its confirmations, its post still "posting".
    QSignalSpy refused(executor, &queue::QueueExecutor::historyRefused);
    for (const char *when : { "INSERT", "UPDATE" })
        QVERIFY(sql(QStringLiteral("CREATE TRIGGER refuse_posted_%1 BEFORE %1 ON post_articles "
                                   "WHEN NEW.status='posted' BEGIN SELECT RAISE(ABORT, "
                                   "'injected'); END")
                        .arg(QLatin1String(when))));
    QTRY_VERIFY_WITH_TIMEOUT(!refused.isEmpty(), 60000);
    QCOMPARE(ngPost.postQueue()->find(first)->lifecycle, queue::Lifecycle::Posting);
    QVERIFY(!active->isVisible());
    const QString row = panel->model()
                            ->index(panel->model()->rowOf(first), QueueTableModel::ProgressColumn)
                            .data()
                            .toString();
    QVERIFY2(!row.contains(" left"), qPrintable(row));

    // The history takes them again: the next post's time left waits for its
    // own counters.
    int activated = 0;
    bool shownAhead = false;
    connect(executor, &PostingJobExecutor::runtimeActivated, window, [&](qint64 postId) {
        if (postId == first)
            return;
        ++activated;
        shownAhead = active->isVisible();
    });
    for (const char *when : { "INSERT", "UPDATE" })
        QVERIFY(sql(QStringLiteral("DROP TRIGGER refuse_posted_%1").arg(QLatin1String(when))));
    QTRY_COMPARE_WITH_TIMEOUT(activated, 1, 60000);
    QVERIFY(!shownAhead);
    // All sent: neither is said any more.
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs(), 60000);
    QTRY_VERIFY_WITH_TIMEOUT(!active->isVisible(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(!total->isVisible(), 5000);
}

// A blocked post says why in the drawer, the bottom bar counts it, and
// "Resolve…" says why again and tries it once more (lot C7a.2).
void TestMainWindow::a_blocked_post_says_why_and_is_tried_again()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("the queue engine blocks a post short of temporary space");
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    // A margin no disk has: every compression waits for room.
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                      "TMP_DIR = %1\nQUEUE_TMP_MARGIN = 1000000000\n"
                                      "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                      "connection = 1\n")
                                  .arg(root)
                                  .arg(mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    window->show();
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *post = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QVERIFY(post);
    QFile file(root + "/blocked.bin");
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(QByteArray(64000, 'b'));
    file.close();
    post->addPath(file.fileName(), 0);
    post->findChild<QCheckBox *>(QStringLiteral("compressCB"))->setChecked(true);
    post->postFiles(true);
    QTRY_VERIFY_WITH_TIMEOUT(window->queuePanel() != nullptr, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(
        ngPost.postQueue()->order().size() == 1
            && ngPost.postQueue()->find(ngPost.postQueue()->order().first())->blocked.code
                == QLatin1String("resources"),
        20000);
    const qint64 id = ngPost.postQueue()->order().first();
    QueuePanel *panel = window->queuePanel();
    // The table follows the queue a moment later.
    QTRY_VERIFY_WITH_TIMEOUT(panel->model()
                                 ->index(0, QueueTableModel::StateColumn)
                                 .data(Qt::ToolTipRole)
                                 .toString()
                                 .contains("QUEUE_TMP_MARGIN"),
                             5000);
    auto *badge = window->findChild<QToolButton *>("queueBlockedBadge");
    QTRY_VERIFY_WITH_TIMEOUT(badge && badge->isVisible(), 5000);

    // "Resolve…": the reason, then "Try again".
    const quint64 revision = ngPost.postQueue()->find(id)->recipeRevision;
    bool asked = false, stillBlocked = false;
    QTimer answer;
    connect(&answer, &QTimer::timeout, window, [&] {
        for (auto *widget : QApplication::topLevelWidgets()) {
            auto *box = qobject_cast<QMessageBox *>(widget);
            if (!box || box->objectName() != QLatin1String("queueResolveBox"))
                continue;
            asked = asked || box->informativeText().contains("QUEUE_TMP_MARGIN");
            for (QAbstractButton *button : box->buttons())
                if (button->text() == QLatin1String("Try again"))
                    button->click();
        }
        // Still no room: said at once, not lifted for nothing (review 66d.7).
        for (auto *widget : QApplication::topLevelWidgets())
            if (auto *box = qobject_cast<QMessageBox *>(widget);
                box && box->isVisible() && box->text().contains("is still blocked")) {
                stillBlocked = true;
                box->button(QMessageBox::Ok)->click();
            }
    });
    answer.start(5);
    panel->selectPosts({ id });
    panel->trigger(QueuePanel::Command::Resolve);
    answer.stop();
    QVERIFY(asked);
    QVERIFY(stillBlocked);
    // Tried again, still without room: blocked as it was, never failed.
    QTRY_VERIFY_WITH_TIMEOUT(ngPost.postQueue()->find(id)
                                 && ngPost.postQueue()->find(id)->blocked.code
                                     == QLatin1String("resources")
                                 && ngPost.postQueue()->find(id)->recipeRevision > revision,
                             20000);
    QCOMPARE(mock.receivedArticles().size(), 0);

    // Asked from a view older than the post (a menu left open while it was
    // blocked again): said so, and no "Try again" offered (reviews 101.3, 102.3).
    queue::QueueView stale = panel->model()->shownView();
    stale.recipeRevisions.insert(id, revision);
    bool refused = false, retryOffered = false;
    QTimer told;
    connect(&told, &QTimer::timeout, window, [&] {
        for (auto *widget : QApplication::topLevelWidgets()) {
            auto *box = qobject_cast<QMessageBox *>(widget);
            if (!box || !box->isVisible())
                continue;
            if (box->objectName() == QLatin1String("queueResolveBox")) {
                retryOffered = true;
                box->reject();
            } else if (box->text().contains("changed while this was open")) {
                refused = true;
                box->button(QMessageBox::Ok)->click();
            }
        }
    });
    told.start(5);
    emit panel->resolveRequested(id, stale);
    told.stop();
    QVERIFY(refused);
    QVERIFY(!retryOffered);
}

namespace
{
//! An earlier session: two posts queued, the queue paused before anything
//! starts, then gone without closing anything. Empty when it went so.
QString leaveTwoPausedPosts(const QString &root, const QString &conf)
{
    QFile file(PathHelper::configFilePath());
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text))
        return QStringLiteral("could not write %1").arg(file.fileName());
    file.write(conf.toUtf8());
    file.close();
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    auto earlier = std::make_unique<NgPost>(argc, argv);
    if (const QString error = earlier->parseDefaultConfig(); !error.isEmpty())
        return error;
    for (int i = 0; i < 2; ++i) {
        const QString path = root + QString("/restored-%1.bin").arg(i);
        QFile source(path);
        if (!source.open(QIODevice::WriteOnly))
            return QStringLiteral("could not write %1").arg(path);
        source.write(QByteArray(64000, char('r' + i)));
        source.close();
        PostingJobOptions options;
        options.files = { QFileInfo(path) };
        options.inputPaths = { path };
        options.nzbFilePath = root + QString("/restored-%1.nzb").arg(i);
        options.grpList = { "alt.binaries.test" };
        options.from = "poster@example.invalid";
        options.articleSizeBytes = 16384;
        if (!earlier->admitPost(options, queue::Origin::Cli).accepted)
            return QStringLiteral("%1 was not queued").arg(path);
        earlier->postQueue()->setPaused(true); // before anything starts
    }
    return QString();
}
} // namespace

void TestMainWindow::a_restored_queue_asks_in_the_drawer_data()
{
    QTest::addColumn<QString>("answer");
    QTest::newRow("resume") << QString("restoreResume");
    QTest::newRow("defer") << QString("restoreDefer");
    QTest::newRow("clear") << QString("restoreClear");
    QTest::newRow("hide") << QString("restoreClose");
}

// What an earlier session left comes back paused, and the drawer asks (lot
// C7a.3): resume the queue, set the lot aside, take it out, or hide the
// question and keep the queue paused.
void TestMainWindow::a_restored_queue_asks_in_the_drawer()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("only the queue engine restores what an earlier session left");
    QFETCH(QString, answer);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    const auto root = sandbox.rootPath();
    const QString conf = QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                 "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                 "connection = 1\n")
                             .arg(root)
                             .arg(mock.port());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    const QString left = leaveTwoPausedPosts(root, conf);
    QVERIFY2(left.isEmpty(), qPrintable(left));
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, conf, &error);
    QVERIFY2(window, qPrintable(error));
    window->show();
    ngPost.restorePersistedQueueForTest(true);
    QTRY_VERIFY_WITH_TIMEOUT(window->queuePanel() != nullptr, 10000);
    QueuePanel *panel = window->queuePanel();
    QTRY_VERIFY_WITH_TIMEOUT(panel->restoreBanner()->isVisible(), 5000);
    QVERIFY(panel->isVisible()); // opened for the question
    bool said = false;
    for (QLabel *label : panel->restoreBanner()->findChildren<QLabel *>())
        said = said || label->text().contains("2 posts restored");
    QVERIFY(said);
    QVERIFY(ngPost.postQueue()->isPaused());
    QCOMPARE(ngPost.restoredLot().size(), 2);

    QTimer confirm;
    QString refused; // any warning instead of the answer
    connect(&confirm, &QTimer::timeout, window, [&] {
        for (auto *widget : QApplication::topLevelWidgets()) {
            auto *box = qobject_cast<QMessageBox *>(widget);
            if (!box || !box->isVisible())
                continue;
            if (box->objectName() == QLatin1String("queueClearRestoredBox")) {
                for (QAbstractButton *button : box->buttons())
                    if (button->text() == QLatin1String("Clear"))
                        button->click();
            } else {
                refused = box->text();
                box->done(QMessageBox::Ok);
            }
        }
    });
    confirm.start(5);
    auto *button = panel->restoreBanner()->findChild<QAbstractButton *>(answer);
    QVERIFY(button);
    button->click();
    confirm.stop();
    QVERIFY2(refused.isEmpty(), qPrintable(refused));
    QTRY_VERIFY_WITH_TIMEOUT(!panel->restoreBanner()->isVisible(), 5000);
    queue::PostQueue *queue = ngPost.postQueue();
    if (answer == QLatin1String("restoreClose")) {
        QVERIFY(queue->isPaused()); // hidden, still paused
        QCOMPARE(queue->order().size(), 2);
    } else {
        QVERIFY(!queue->isPaused());
        if (answer == QLatin1String("restoreDefer")) {
            QVERIFY(queue->order().isEmpty());
            QCOMPARE(queue->order(queue::Domain::Deferred).size(), 2);
        } else if (answer == QLatin1String("restoreClear")) {
            QVERIFY(queue->order().isEmpty());
            QVERIFY(queue->order(queue::Domain::Deferred).isEmpty());
        }
    }
    queue->setPaused(true); // nothing more is sent before the end
}

void TestMainWindow::a_restored_queue_comes_before_the_pinned_tab_data()
{
    QTest::addColumn<int>("savedId");
    QTest::newRow("auto") << 1;
    QTest::newRow("history") << 2;
}

// Posts restored from an earlier session wait for a decision: the Queue tab is
// in front at startup, whichever tab is pinned, and the pin stays (design 154).
void TestMainWindow::a_restored_queue_comes_before_the_pinned_tab()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("only the queue engine restores what an earlier session left");
    QFETCH(int, savedId);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    const auto root = sandbox.rootPath();
    const QString conf = QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                 "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                 "connection = 1\n")
                             .arg(root)
                             .arg(mock.port());
    const QString left = leaveTwoPausedPosts(root, conf);
    QVERIFY2(left.isEmpty(), qPrintable(left));
    {
        QSettings guiSettings(guiSettingsPath(), QSettings::IniFormat);
        guiSettings.setValue(QStringLiteral("MainWindow/startupTab"), savedId);
    }
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const QString parseError = ngPost.parseDefaultConfig();
    QVERIFY2(parseError.isEmpty(), qPrintable(parseError));
    // Restored before the window is built, as at a real start.
    ngPost.restorePersistedQueueForTest(true);
    MainWindow *window = ngPost.mainWindowForTest();
    QVERIFY(window);
    window->init(&ngPost);
    window->show();

    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    QVERIFY(tabs);
    auto *tabBar = qobject_cast<StartupTabBar *>(tabs->tabBar());
    QVERIFY(tabBar);
    QVERIFY(window->queuePanel());
    QCOMPARE(tabs->currentWidget(), window->queueTab());
    QTRY_VERIFY_WITH_TIMEOUT(window->queuePanel()->restoreBanner()->isVisible(), 5000);
    const int pinned = savedId == 1 ? autoAt() : historyAt();
    QCOMPARE(tabBar->startupTab(), pinned); // still in bold
    QVERIFY(startupEntryIsTicked(window, pinned));
    QVERIFY(!startupEntryIsTicked(window, 0));
    QSettings guiSettings(guiSettingsPath(), QSettings::IniFormat);
    QCOMPARE(guiSettings.value(QStringLiteral("MainWindow/startupTab")).toInt(), savedId);
    ngPost.postQueue()->setPaused(true); // nothing is sent before the end
}

void TestMainWindow::closing_follows_queue_keep_on_close_data()
{
    QTest::addColumn<QString>("policy");
    QTest::addColumn<QString>("answer");
    QTest::addColumn<bool>("started");
    QTest::newRow("ask, cleared") << QString() << QString("Clear the queue and quit") << true;
    QTest::newRow("ask, cancelled") << QString() << QString("Cancel") << true;
    QTest::newRow("keep") << QString("keep") << QString() << true;
    QTest::newRow("clear") << QString("clear") << QString() << true;
    // Held as they are queued, the first one stopping to be kept: cleared all
    // the same, the window going with that one close (66d.3, 66d.4).
    QTest::newRow("clear, held as they start") << QString("clear") << QString() << false;
}

// Closing with posts queued: QUEUE_KEEP_ON_CLOSE keeps or clears them without
// a question; "ask" offers both, or staying open (lot C7a.4).
void TestMainWindow::closing_follows_queue_keep_on_close()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("only the queue engine keeps or clears posts when the window closes");
    QFETCH(QString, policy);
    QFETCH(QString, answer);
    QFETCH(bool, started);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                      "%3"
                                      "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                      "connection = 1\n")
                                  .arg(root)
                                  .arg(mock.port())
                                  .arg(policy.isEmpty()
                                           ? QString()
                                           : QString("QUEUE_KEEP_ON_CLOSE = %1\n").arg(policy)),
                              &error);
    QVERIFY2(window, qPrintable(error));
    window->show();
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QList<QPointer<PostingWidget>> posts{ qobject_cast<PostingWidget *>(tabs->widget(quickAt())),
                                          window->addNewQuickTab() };
    for (int i = 0; i < posts.size(); ++i) {
        QFile file(root + QString("/closing-%1.bin").arg(i));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(i == 0 ? 20 * 1024 * 1024 : 64000, char('c' + i)));
        file.close();
        posts[i]->addPath(file.fileName(), 0);
        posts[i]->postFiles(true);
    }
    if (started) {
        QTRY_VERIFY_WITH_TIMEOUT(mock.receivedArticles().size() > 1, 20000);
    } else {
        // Held at once: the first one, already started, stops to be kept.
        queue::PostQueue *queue = ngPost.postQueue();
        QVERIFY(queue->setHeld(queue->order(), true, queue->view()).ok());
    }
    const QList<qint64> order = ngPost.postQueue()->order();
    QCOMPARE(order.size(), 2);

    bool asked = false;
    QTimer reply;
    connect(&reply, &QTimer::timeout, window, [&] {
        for (auto *widget : QApplication::topLevelWidgets()) {
            auto *box = qobject_cast<QMessageBox *>(widget);
            if (!box || box->objectName() != QLatin1String("queueCloseBox"))
                continue;
            asked = true;
            for (QAbstractButton *button : box->buttons())
                if (button->text() == answer)
                    button->click();
        }
    });
    reply.start(5);
    QVERIFY(!window->close()); // never at once: a question, or the queue settled first
    reply.stop();
    QCOMPARE(asked, policy.isEmpty());
    if (answer == QLatin1String("Cancel")) {
        QTest::qWait(300);
        QVERIFY(window->isVisible());
        QCOMPARE(ngPost.postQueue()->order(), order);
        ngPost.postQueue()->setPaused(true);
        return;
    }
    QTRY_VERIFY_WITH_TIMEOUT(!window->isVisible(), 20000);
    if (policy == QLatin1String("keep")) {
        QCOMPARE(ngPost.postQueue()->order(), order);
        QVERIFY(ngPost.postQueue()->find(order.first())->transferManifestEngaged);
    } else {
        QVERIFY(ngPost.postQueue()->order().isEmpty());
    }
}

void TestMainWindow::the_stop_button_says_what_stops_data()
{
    QTest::addColumn<QString>("answer");
    QTest::newRow("pause") << QString("pause");
    QTest::newRow("stop the post being sent") << QString("stopActive");
    QTest::newRow("clear") << QString("clear");
    QTest::newRow("cancel") << QString();
}

// With the queue engine, the stop of every post says what it stops (D11, lot
// C7a.5): pausing first, the post being sent alone, or the whole queue.
void TestMainWindow::the_stop_button_says_what_stops()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("the historical engine cancels every post at once");
    QFETCH(QString, answer);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                      "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                      "connection = 1\n")
                                  .arg(root)
                                  .arg(mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    window->show();
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QList<QPointer<PostingWidget>> posts{ qobject_cast<PostingWidget *>(tabs->widget(quickAt())),
                                          window->addNewQuickTab() };
    for (int i = 0; i < posts.size(); ++i) {
        QFile file(root + QString("/stopped-%1.bin").arg(i));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(i == 0 ? 20 * 1024 * 1024 : 64000, char('s' + i)));
        file.close();
        posts[i]->addPath(file.fileName(), 0);
        posts[i]->postFiles(true);
    }
    QTRY_VERIFY_WITH_TIMEOUT(mock.receivedArticles().size() > 1, 20000);
    queue::PostQueue *queue = ngPost.postQueue();
    const QList<qint64> order = queue->order();
    QCOMPARE(order.size(), 2);

    bool asked = false;
    QTimer reply;
    connect(&reply, &QTimer::timeout, window, [&] {
        for (auto *widget : QApplication::topLevelWidgets()) {
            auto *box = qobject_cast<QMessageBox *>(widget);
            if (!box || !box->isVisible())
                continue;
            if (box->objectName() == QLatin1String("queueStopBox")) {
                asked = true;
                if (answer.isEmpty()) {
                    box->button(QMessageBox::Cancel)->click();
                    return;
                }
                for (QAbstractButton *button : box->buttons())
                    if (button->objectName() == answer) {
                        button->click();
                        return;
                    }
            } else if (box->objectName() == QLatin1String("queueStopClearBox")) {
                for (QAbstractButton *button : box->buttons())
                    if (button->objectName() == QLatin1String("clear")) {
                        button->click();
                        return;
                    }
            }
        }
    });
    reply.start(5);
    window->findChild<QPushButton *>("stopAllTabsButton")->click();
    reply.stop();
    QVERIFY(asked);
    if (answer == QLatin1String("pause")) {
        QVERIFY(ngPost.isPaused());
        QCOMPARE(queue->order(), order); // every post where it is
    } else if (answer == QLatin1String("stopActive")) {
        QTRY_VERIFY_WITH_TIMEOUT(!queue->find(order.first()), 20000);
        QVERIFY(queue->find(order.last())); // the next one stays
    } else if (answer == QLatin1String("clear")) {
        QTRY_VERIFY_WITH_TIMEOUT(queue->order().isEmpty(), 20000);
    } else {
        QVERIFY(!ngPost.isPaused());
        QCOMPARE(queue->order(), order);
    }
    queue->setPaused(true); // nothing more is sent before the end
}

void TestMainWindow::the_stop_dialogs_act_on_what_they_showed_data()
{
    QTest::addColumn<QString>("change");
    QTest::newRow("the post named ended") << QString("ended");
    QTest::newRow("a post queued meanwhile") << QString("queued");
}

// The stop dialogs run an event loop: the post being sent may end, another be
// queued, while they are open. What they do is what they showed (66d.1, 66d.2).
void TestMainWindow::the_stop_dialogs_act_on_what_they_showed()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("the historical engine cancels every post at once");
    QFETCH(QString, change);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                      "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                      "connection = 1\n")
                                  .arg(root)
                                  .arg(mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    window->show();
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QList<QPointer<PostingWidget>> posts{ qobject_cast<PostingWidget *>(tabs->widget(quickAt())),
                                          window->addNewQuickTab() };
    for (int i = 0; i < posts.size(); ++i) {
        QFile file(root + QString("/shown-%1.bin").arg(i));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(20 * 1024 * 1024, char('s' + i)));
        file.close();
        posts[i]->addPath(file.fileName(), 0);
        posts[i]->postFiles(true);
    }
    QTRY_VERIFY_WITH_TIMEOUT(mock.receivedArticles().size() > 1, 20000);
    queue::PostQueue *queue = ngPost.postQueue();
    const QList<qint64> order = queue->order();
    QCOMPARE(order.size(), 2);
    const auto clickNamed = [](QMessageBox *box, const QString &name) {
        for (QAbstractButton *button : box->buttons())
            if (button->objectName() == name) {
                button->click();
                return;
            }
    };

    bool removing = false, toldNothingStopped = false;
    int clearAsked = 0;
    qint64 added = 0;
    QTimer reply;
    connect(&reply, &QTimer::timeout, window, [&] {
        for (auto *widget : QApplication::topLevelWidgets()) {
            auto *box = qobject_cast<QMessageBox *>(widget);
            if (!box || !box->isVisible())
                continue;
            if (box->objectName() == QLatin1String("queueStopBox")) {
                if (change == QLatin1String("queued")) {
                    clickNamed(box, QStringLiteral("clear"));
                } else if (queue->find(order.first())) {
                    // The post the box names ends while it is open.
                    if (!removing)
                        removing = queue
                                       ->remove({ order.first() },
                                                queue::RemovePolicy::Default,
                                                queue->view())
                                       .status
                            != queue::QueueCommandResult::Status::Rejected;
                } else {
                    clickNamed(box, QStringLiteral("stopActive"));
                }
                return;
            }
            if (box->objectName() == QLatin1String("queueStopClearBox")) {
                if (++clearAsked == 1) {
                    // A post queued while the box is open: asked about again.
                    QFile file(root + "/meanwhile.bin");
                    if (file.open(QIODevice::WriteOnly)) {
                        file.write(QByteArray(64000, 'm'));
                        file.close();
                    }
                    PostingJobOptions options;
                    options.files = { QFileInfo(file.fileName()) };
                    options.inputPaths = { file.fileName() };
                    options.nzbFilePath = root + "/meanwhile.nzb";
                    options.grpList = { "alt.binaries.test" };
                    options.from = "poster@example.invalid";
                    options.articleSizeBytes = 16384;
                    added = ngPost.admitPost(options, queue::Origin::Cli).postId;
                    clickNamed(box, QStringLiteral("clear"));
                } else {
                    QVERIFY(box->text().contains(QString::number(3)));
                    box->button(QMessageBox::Cancel)->click();
                }
                return;
            }
            if (box->text().contains(QLatin1String("nothing was stopped"))) {
                toldNothingStopped = true;
                box->button(QMessageBox::Ok)->click();
                return;
            }
        }
    });
    reply.start(5);
    window->findChild<QPushButton *>("stopAllTabsButton")->click();
    reply.stop();
    if (change == QLatin1String("ended")) {
        QVERIFY(toldNothingStopped);
        QTest::qWait(300);
        QVERIFY(queue->find(order.last())); // the post now sent is left alone
    } else {
        QCOMPARE(clearAsked, 2);
        QVERIFY(added > 0);
        QCOMPARE(queue->order().size(), 3); // nothing cleared: the second box said no
    }
    queue->setPaused(true); // nothing more is sent before the end
}

// "Post now" names the post it sets aside; confirmed once another is being
// sent, it asks about that one instead of interrupting it unasked (66d.8).
void TestMainWindow::post_now_asks_again_when_the_post_sent_changed()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("only the queue engine posts a queued post now");
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                      "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                      "connection = 1\n")
                                  .arg(root)
                                  .arg(mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    window->show();
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QList<QPointer<PostingWidget>> posts{ qobject_cast<PostingWidget *>(tabs->widget(quickAt())),
                                          window->addNewQuickTab(),
                                          window->addNewQuickTab() };
    for (int i = 0; i < posts.size(); ++i) {
        QFile file(root + QString("/now-%1.bin").arg(i));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(20 * 1024 * 1024, char('n' + i)));
        file.close();
        posts[i]->addPath(file.fileName(), 0);
        posts[i]->postFiles(true);
    }
    QTRY_VERIFY_WITH_TIMEOUT(mock.receivedArticles().size() > 1, 20000);
    queue::PostQueue *queue = ngPost.postQueue();
    const QList<qint64> order = queue->order();
    QCOMPARE(order.size(), 3);
    const QString secondName = queue->find(order.at(1))->name;
    QueuePanel *panel = window->queuePanel();
    QTRY_VERIFY_WITH_TIMEOUT((panel->selectPosts({ order.last() }),
                              panel->selectedPostIds() == QList<qint64>{ order.last() }),
                             5000);

    int asked = 0;
    bool removing = false, secondNamed = false;
    QTimer reply;
    connect(&reply, &QTimer::timeout, window, [&] {
        for (auto *widget : QApplication::topLevelWidgets()) {
            auto *box = qobject_cast<QMessageBox *>(widget);
            // By its name: macOS shows no title on a message box.
            if (!box || !box->isVisible() || box->objectName() != QLatin1String("queuePostNowBox"))
                continue;
            const queue::QueueEntry *active = queue->activeEntry();
            if (asked == 0) {
                // The first box: the post it names ends, the next one starts.
                if (!removing)
                    removing = queue
                                   ->remove({ order.first() },
                                            queue::RemovePolicy::Default,
                                            queue->view())
                                   .status
                        != queue::QueueCommandResult::Status::Rejected;
                if (!active || active->postId != order.at(1)
                    || active->lifecycle != queue::Lifecycle::Posting)
                    return;
                ++asked;
                box->button(QMessageBox::Yes)->click();
            } else {
                ++asked;
                secondNamed = box->text().contains(secondName);
                box->button(QMessageBox::Cancel)->click();
            }
            return;
        }
    });
    reply.start(5);
    panel->trigger(QueuePanel::Command::PostNow);
    reply.stop();
    QCOMPARE(asked, 2);
    QVERIFY(secondNamed);
    QCOMPARE(queue->activeEntry()->postId, order.at(1)); // never interrupted unasked
    QCOMPARE(queue->order(), (QList<qint64>{ order.at(1), order.at(2) }));
    queue->setPaused(true); // nothing more is sent before the end
}

// The tabs prepare, the queue runs (D12, lot C7a.6): a post the queue takes
// leaves the bar, a new draft taking the default place; "Open" brings its tab
// back, following its progress, and closing it again leaves the post alone;
// a post with no tab gets one; sent, its tab goes; stopped, it comes back.
void TestMainWindow::a_queued_post_leaves_its_tab_and_opens_again()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("the historical engine keeps a tab for every post");
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                      "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                      "connection = 1\n")
                                  .arg(root)
                                  .arg(mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    window->show();
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QVERIFY(window->queueTab());
    QPointer<PostingWidget> first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QPointer<PostingWidget> second = window->addNewQuickTab();
    QCOMPARE(tabs->indexOf(window->queueTab()), 0);
    QCOMPARE(tabs->indexOf(second), tabs->count() - 1); // new tabs at the end
    for (int i = 0; i < 2; ++i) {
        QFile file(root + QString("/tabbed-%1.bin").arg(i));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(i == 0 ? 20 * 1024 * 1024 : 64000, char('t' + i)));
        file.close();
        (i == 0 ? first : second)->addPath(file.fileName(), 0);
    }
    first->postFiles(true);
    // Out of the bar, its post queued; a new draft in the default place.
    QCOMPARE(tabs->indexOf(first), -1);
    QCOMPARE(tabs->currentWidget(), window->queueTab());
    auto *draft = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QVERIFY(draft && draft != first);
    QVERIFY(draft->jobNumber() > second->jobNumber());
    second->postFiles(true);
    QCOMPARE(tabs->indexOf(second), -1);
    const QList<qint64> order = ngPost.postQueue()->order();
    QCOMPARE(order.size(), 2);
    QTRY_VERIFY_WITH_TIMEOUT(mock.receivedArticles().size() > 1, 20000);

    // "Open": its own tab back, following its transfer, at the end of the
    // bar, after the Quick Post tabs already there (design 154).
    QPointer<PostingWidget> extra = window->addNewQuickTab();
    QCOMPARE(tabs->indexOf(extra), tabs->count() - 1);
    QueuePanel *panel = window->queuePanel();
    QAction *open = panel->action(QueuePanel::Command::Edit);
    panel->selectPosts({ order.first() });
    QCOMPARE(open->text(), QStringLiteral("Open"));
    panel->trigger(QueuePanel::Command::Edit);
    QCOMPARE(tabs->indexOf(first), tabs->count() - 1);
    QVERIFY(tabs->indexOf(extra) >= 0 && tabs->indexOf(extra) < tabs->indexOf(first));
    QCOMPARE(tabs->currentWidget(), first.data());
    QVERIFY(first->isPosting());
    // Its tab in the bar: "Go to tab", which shows it (sequence 100.6).
    QCOMPARE(open->text(), QStringLiteral("Go to tab"));
    tabs->setCurrentWidget(window->queueTab());
    panel->trigger(QueuePanel::Command::Edit);
    QCOMPARE(tabs->currentWidget(), first.data());
    QCOMPARE(tabs->indexOf(first), tabs->count() - 1);
    // Closed again: out of the bar, the post goes on, no question.
    emit tabs->tabBar()->tabCloseRequested(tabs->indexOf(first)); // its cross
    QCOMPARE(tabs->indexOf(first), -1);
    QVERIFY(ngPost.postQueue()->find(order.first()));
    QCOMPARE(open->text(), QStringLiteral("Open"));

    // A post with no tab (command line) gets one when opened.
    const QString path = root + "/cli.bin";
    QFile cli(path);
    QVERIFY(cli.open(QIODevice::WriteOnly));
    cli.write(QByteArray(32000, 'c'));
    cli.close();
    PostingJobOptions options;
    options.files = { QFileInfo(path) };
    options.inputPaths = { path };
    options.nzbFilePath = root + "/cli.nzb";
    options.grpList = { "alt.binaries.test" };
    options.from = "poster@example.invalid";
    options.articleSizeBytes = 16384;
    const NgPost::QueueAdmission admitted = ngPost.admitPost(options, queue::Origin::Cli);
    QVERIFY(admitted.accepted);
    const int before = tabs->count();
    QTRY_COMPARE_WITH_TIMEOUT(panel->model()->rowCount(), 3, 5000); // its line, a moment later
    panel->selectPosts({ admitted.postId });
    panel->trigger(QueuePanel::Command::Edit);
    QCOMPARE(tabs->count(), before + 1);
    auto *opened = qobject_cast<PostingWidget *>(tabs->currentWidget());
    QVERIFY(opened && opened->queuedPostId() == admitted.postId);
    QCOMPARE(open->text(), QStringLiteral("Go to tab")); // its new tab follows it (161.1)
    QCOMPARE(tabs->indexOf(window->queueTab()), 0);
    QCOMPARE(tabs->indexOf(opened), tabs->count() - 1); // back at the end of the bar

    // Stopped: the first one's tab comes back, a draft to post again; the
    // second, sent, has no tab left.
    QTRY_VERIFY_WITH_TIMEOUT(ngPost.postQueue()->activeEntry()
                                 && ngPost.postQueue()->activeEntry()->postId == order.first(),
                             10000);
    QVERIFY(
        ngPost.postQueue()
            ->remove({ order.first() }, queue::RemovePolicy::Default, ngPost.postQueue()->view())
            .ok());
    QTRY_VERIFY_WITH_TIMEOUT(first && tabs->indexOf(first) >= 0 && first->canSubmit(), 20000);
    QCOMPARE(tabs->indexOf(first), tabs->count() - 1); // at the end again
    QVERIFY(tabs->indexOf(extra) >= 0);
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.postQueue()->find(order.last()), 30000);
    QTRY_VERIFY_WITH_TIMEOUT(second.isNull(), 5000);
    ngPost.postQueue()->setPaused(true); // nothing more is sent before the end
}

// A waiting post opened from the queue (lot C7a.7a): its recipe, to change and
// save; closing it with changes asks; dropped, the queue keeps what was saved;
// started meanwhile, what was typed is not applied.
void TestMainWindow::a_waiting_queued_post_is_edited_from_its_tab()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("editing a queued post is the queue engine's");
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                      "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                      "connection = 1\n")
                                  .arg(root)
                                  .arg(mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    window->show();
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QPointer<PostingWidget> first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QPointer<PostingWidget> second = window->addNewQuickTab();
    for (int i = 0; i < 2; ++i) {
        QFile file(root + QString("/edited-%1.bin").arg(i));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(i == 0 ? 20 * 1024 * 1024 : 64000, char('e' + i)));
        file.close();
        (i == 0 ? first : second)->addPath(file.fileName(), 0);
    }
    first->postFiles(true);
    second->postFiles(true);
    queue::PostQueue *queue = ngPost.postQueue();
    const QList<qint64> order = queue->order();
    QCOMPARE(order.size(), 2);
    QTRY_VERIFY_WITH_TIMEOUT(queue->activeEntry() && queue->activeEntry()->postId == order.first(),
                             10000);
    const qint64 waiting = order.last();
    auto nzbName = [&] {
        return QFileInfo(queue->find(waiting)->options.job.nzbFilePath).fileName();
    };

    // Opened while it waits: editable, nothing to save yet.
    QVERIFY(openQueuedTab(window, second));
    QVERIFY(second->isEditingQueuedPost());
    auto *save = second->findChild<QPushButton *>("saveQueuedPostButton");
    QVERIFY(save && save->isVisible() && !save->isEnabled());
    // Without PAR2, its redundancy is the configured one, as in a new tab.
    QCOMPARE(second->findChild<QSpinBox *>("redundancySB")->value(), -1);
    // Its NFO copy was frozen when it was queued: shown, not editable (82.5).
    QVERIFY(!second->findChild<QCheckBox *>("copyNfoWithNzbCB")->isEnabled());
    auto *nzb = second->findChild<QLineEdit *>("nzbFileEdit");
    nzb->setText(root + "/renamed.nzb");
    QVERIFY(save->isEnabled());
    const auto directory = qEnvironmentVariable("NGPOST_TEST_SCREENSHOT_DIR");
    if (!directory.isEmpty()) {
        QVERIFY(QDir().mkpath(directory));
        QVERIFY(window->grab().save(directory + "/queued-post-edit.png"));
    }

    // Closed with a change: asked; Cancel keeps the tab and what was typed.
    QStringList asked;
    QMessageBox::StandardButton answer = QMessageBox::Cancel;
    QTimer modal;
    connect(&modal, &QTimer::timeout, window, [&asked, &answer] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            asked << box->text();
            box->button(answer)->click();
        }
    });
    modal.start(5);
    emit tabs->tabBar()->tabCloseRequested(tabs->indexOf(second));
    QCOMPARE(asked.size(), 1);
    QVERIFY(tabs->indexOf(second) >= 0);
    QVERIFY(second->hasUnsavedQueueEdits());

    // Saved: the queue holds it, its line named after it; closing asks nothing.
    save->click();
    QVERIFY(!second->hasUnsavedQueueEdits());
    QCOMPARE(nzbName(), QString("renamed.nzb"));
    QCOMPARE(queue->find(waiting)->name, QString("renamed"));
    // Free, nothing to replace: no right to replace one that would come (80.1).
    QVERIFY(!queue->find(waiting)->options.job.overwriteNzb);
    emit tabs->tabBar()->tabCloseRequested(tabs->indexOf(second));
    QCOMPARE(asked.size(), 1);
    QCOMPARE(tabs->indexOf(second), -1);

    // Changed again, then dropped: the queue keeps what was saved, and the
    // tab shows it when opened again.
    QVERIFY(openQueuedTab(window, second));
    nzb->setText(root + "/dropped.nzb");
    answer = QMessageBox::Discard;
    emit tabs->tabBar()->tabCloseRequested(tabs->indexOf(second));
    QCOMPARE(asked.size(), 2);
    QCOMPARE(tabs->indexOf(second), -1);
    QCOMPARE(nzbName(), QString("renamed.nzb"));
    QVERIFY(openQueuedTab(window, second));
    QCOMPARE(QFileInfo(nzb->text()).fileName(), QString("renamed.nzb"));

    // Another NZB already there: replaced only if asked, and agreed (80.1).
    QFile taken(root + "/taken.nzb");
    QVERIFY(taken.open(QIODevice::WriteOnly));
    taken.write("<nzb/>");
    taken.close();
    nzb->setText(taken.fileName());
    answer = QMessageBox::No;
    save->click();
    QCOMPARE(asked.size(), 3);
    QVERIFY(second->hasUnsavedQueueEdits());
    QCOMPARE(nzbName(), QString("renamed.nzb"));
    answer = QMessageBox::Yes;
    save->click();
    QCOMPARE(asked.size(), 4);
    QCOMPARE(nzbName(), QString("taken.nzb"));
    QVERIFY(queue->find(waiting)->options.job.overwriteNzb);
    modal.stop();

    // Its tab loaded again while asked: the answer is for an edit that is no
    // longer there, nothing saved (81.7).
    QFile other(root + "/other-taken.nzb");
    QVERIFY(other.open(QIODevice::WriteOnly));
    other.write("<nzb/>");
    other.close();
    nzb->setText(other.fileName());
    QTimer reload;
    connect(&reload, &QTimer::timeout, window, [&second, nzb, &root] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            second->discardQueueEdits();             // a new edit, then
            nzb->setText(root + "/typed-after.nzb"); // changed again
            box->button(QMessageBox::Yes)->click();
        }
    });
    reload.start(5);
    save->click();
    reload.stop();
    QCOMPARE(nzbName(), QString("taken.nzb")); // the answer was for the earlier edit
    QVERIFY(second->hasUnsavedQueueEdits());   // the one typed after stays to save
    QCOMPARE(QFileInfo(nzb->text()).fileName(), QString("typed-after.nzb"));
    second->discardQueueEdits();

    // Its post information confirmed after its tab loaded again: for the
    // earlier edit, nothing changed (82.3).
    second->findChild<QCheckBox *>("postInfoCB")->setChecked(true); // its dialog at hand
    auto *infoButton = second->findChild<QPushButton *>("postInfoButton");
    QVERIFY(infoButton && infoButton->isEnabled());
    QTimer infoDialog;
    connect(&infoDialog, &QTimer::timeout, window, [&second] {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog || qobject_cast<QMessageBox *>(dialog))
            return;
        second->discardQueueEdits(); // loaded again while it is open
        dialog->accept();
    });
    infoDialog.start(5);
    infoButton->click();
    infoDialog.stop();
    QVERIFY(!second->hasUnsavedQueueEdits());

    // Started while being changed: what was typed is not applied, and said;
    // its recipe is the queue's from then on (80.6).
    QVERIFY(nzb->isEnabled());
    nzb->setText(root + "/late.nzb");
    QVERIFY(queue->remove({ order.first() }, queue::RemovePolicy::Default, queue->view()).ok());
    QTRY_VERIFY_WITH_TIMEOUT(!second->isEditingQueuedPost(), 20000);
    QVERIFY(!save->isVisible());
    QVERIFY(!nzb->isEnabled());
    QVERIFY(!second->findChild<QCheckBox *>("compressCB")->isEnabled());
    // Refreshed by a change of the PAR2 settings, PAR2 ticked: still the
    // queue's (81.6, 82.6).
    second->findChild<QCheckBox *>("par2CB")->setChecked(true);
    QVERIFY(!second->findChild<QSpinBox *>("redundancySB")->isEnabled());
    second->refreshPar2Default();
    QVERIFY(!second->findChild<QSpinBox *>("redundancySB")->isEnabled());
    QVERIFY(!second->findChild<QCheckBox *>("keepRarCB")->isEnabled());
    QCOMPARE(QFileInfo(nzb->text()).fileName(), QString("taken.nzb"));
    QVERIFY(window->findChild<QTextBrowser *>("logBrowser")
                ->toPlainText()
                .contains("were not applied"));
    queue->setPaused(true); // nothing more is sent before the end
}

// Editing a waiting post (review 80): a file gone is never left out quietly;
// Remove All is a change; saved sources are what comes back if it leaves the
// queue; a tab gone while its question is open is left alone.
void TestMainWindow::a_queued_post_edit_keeps_to_what_it_holds()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("editing a queued post is the queue engine's");
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                      "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                      "connection = 1\n")
                                  .arg(root)
                                  .arg(mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    window->show();
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto make = [&root](const QString &name, int bytes) {
        QFile file(root + "/" + name);
        if (file.open(QIODevice::WriteOnly))
            file.write(QByteArray(bytes, 'h'));
        return file.fileName();
    };
    QPointer<PostingWidget> first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QPointer<PostingWidget> second = window->addNewQuickTab();
    first->addPath(make("held-big.bin", 20 * 1024 * 1024), 0);
    const QString kept = make("held-a.bin", 32000);
    const QString gone = make("held-b.bin", 32000);
    second->addPath(kept, 0);
    second->addPath(gone, 1);
    first->postFiles(true);
    second->postFiles(true);
    queue::PostQueue *queue = ngPost.postQueue();
    const QList<qint64> order = queue->order();
    QTRY_VERIFY_WITH_TIMEOUT(queue->activeEntry() && queue->activeEntry()->postId == order.first(),
                             10000);
    const qint64 waiting = order.last();

    // Its tab opened while it runs shows what its post holds, whatever the
    // tab's fields say (84.4, 84.5).
    first->findChild<QCheckBox *>("compressCB")->setChecked(true); // not its recipe's
    QVERIFY(openQueuedTab(window, first));
    QVERIFY(!first->isEditingQueuedPost());
    QVERIFY(!first->findChild<QCheckBox *>("compressCB")->isChecked());

    // Its own redundancy, above what a new tab offers, shown as it is (81.5).
    PostingJobOptions par2;
    par2.files = { QFileInfo(make("held-par2.bin", 32000)) };
    par2.inputPaths = { par2.files.first().absoluteFilePath() };
    par2.nzbFilePath = root + "/held-par2.nzb";
    par2.grpList = { "alt.binaries.test" };
    par2.from = "poster@example.invalid";
    par2.articleSizeBytes = 16384;
    par2.doPar2 = true;
    par2.par2Pct = 150;
    par2.copyNfoWithNzb = true; // not what the configuration says
    const NgPost::QueueAdmission withPar2 = ngPost.admitPost(par2, queue::Origin::Cli);
    QVERIFY2(withPar2.accepted, qPrintable(withPar2.error));
    QTRY_COMPARE_WITH_TIMEOUT(window->queuePanel()->model()->rowCount(), 3, 5000);
    window->queuePanel()->selectPosts({ withPar2.postId });
    window->queuePanel()->trigger(QueuePanel::Command::Edit);
    auto *opened = qobject_cast<PostingWidget *>(tabs->currentWidget());
    QVERIFY(opened && opened->isEditingQueuedPost());
    QCOMPARE(opened->findChild<QSpinBox *>("redundancySB")->value(), 150);
    QVERIFY(opened->findChild<QCheckBox *>("copyNfoWithNzbCB")->isChecked()); // its own (83.3)

    // Picked for an edit no longer there (its tab loaded again meanwhile):
    // nothing added (83.2).
    const QString picked1 = make("held-picked.bin", 32000);
    const int listed = opened->findChild<QListWidget *>("filesList")->count();
    QTimer stalePick;
    connect(&stalePick, &QTimer::timeout, window, [opened, &picked1] {
        auto *dialog = qobject_cast<QFileDialog *>(QApplication::activeModalWidget());
        if (!dialog)
            return;
        opened->discardQueueEdits(); // loaded again while it is open
        // Typed in, as selectFile() leaves alone a name field that has the focus.
        if (auto *name = dialog->findChild<QLineEdit *>("fileNameEdit"))
            name->setText(picked1);
        static_cast<QDialog *>(dialog)->accept(); // QFileDialog's own, protected there
    });
    stalePick.start(5);
    opened->findChild<QPushButton *>("selectFilesButton")->click();
    stalePick.stop();
    QCOMPARE(opened->findChild<QListWidget *>("filesList")->count(), listed);
    QVERIFY(!opened->hasUnsavedQueueEdits());
    // A picker open when its post would close its tab (Auto Close Tabs): the
    // tab waits for it, then goes (82.2).
    QPointer<PostingWidget> picked = opened;
    QTimer picker;
    bool pickerSeen = false;
    bool keptMeanwhile = false;
    connect(&picker, &QTimer::timeout, window, [&picked, window, &pickerSeen, &keptMeanwhile] {
        auto *dialog = qobject_cast<QFileDialog *>(QApplication::activeModalWidget());
        if (!dialog)
            return;
        pickerSeen = true;
        window->closeTab(picked);
        keptMeanwhile = !picked.isNull(); // not under the picker's feet
        dialog->reject();
    });
    picker.start(5);
    opened->findChild<QPushButton *>("selectFilesButton")->click();
    picker.stop();
    QVERIFY(pickerSeen);
    QVERIFY(keptMeanwhile);
    QTRY_VERIFY_WITH_TIMEOUT(picked.isNull(), 5000); // closed once it was
    QVERIFY(queue->remove({ withPar2.postId }, queue::RemovePolicy::Default, queue->view()).ok());

    QVERIFY(openQueuedTab(window, second));
    auto *log = window->findChild<QTextBrowser *>("logBrowser");

    // A file listed and gone: refused, the queue keeps both (80.3).
    QVERIFY(QFile::remove(gone));
    second->findChild<QLineEdit *>("nzbFileEdit")->setText(root + "/held.nzb");
    QVERIFY(!second->saveQueueEdits());
    QVERIFY(log->toPlainText().contains("is no longer there"));
    QCOMPARE(queue->find(waiting)->options.job.files.size(), 2);

    // Remove All on a clean tab is a change (80.5); saved with another file,
    // that one comes back if the post leaves the queue (80.7).
    second->discardQueueEdits();
    QVERIFY(!second->hasUnsavedQueueEdits());
    second->findChild<QPushButton *>("clearFilesButton")->click();
    QVERIFY(second->hasUnsavedQueueEdits());
    const QString other = make("held-c.bin", 32000);
    second->addPath(other, 0);
    QVERIFY(second->saveQueueEdits());
    QCOMPARE(queue->find(waiting)->options.job.files.size(), 1);
    QCOMPARE(queue->find(waiting)->options.job.files.first().absoluteFilePath(),
             QFileInfo(other).absoluteFilePath());

    // Taken out from its own tab: the sources it was saved with come back,
    // not those it was first posted with (80.7).
    second->findChild<QPushButton *>("postButton")->click(); // Cancel Posting
    QTRY_VERIFY_WITH_TIMEOUT(second->canSubmit(), 10000);
    QVERIFY(second->findChild<QCheckBox *>("copyNfoWithNzbCB")->isEnabled()); // a draft's again
    auto *list = second->findChild<QListWidget *>("filesList");
    QCOMPARE(list->count(), 1);
    QCOMPARE(list->item(0)->text(), QFileInfo(other).absoluteFilePath());

    // Queued again and changed: a tab gone while a question is open, the one
    // of its closing (80.2) or the one of its Save (81.2), is left alone.
    second->postFiles(true);
    const qint64 requeued = queue->order().last();
    QVERIFY(requeued != waiting);
    QVERIFY(openQueuedTab(window, second));
    second->findChild<QLineEdit *>("nzbFileEdit")->setText(make("gone-tab.nzb", 10));
    QTimer modal;
    connect(&modal, &QTimer::timeout, window, [&second] {
        auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (!box)
            return;
        if (box->button(QMessageBox::Save)) { // closing: save it
            box->button(QMessageBox::Save)->click();
            return;
        }
        delete second.data();                   // its post ended, its tab closed meanwhile
        box->button(QMessageBox::Yes)->click(); // replace that NZB
    });
    modal.start(5);
    emit tabs->tabBar()->tabCloseRequested(tabs->indexOf(second));
    modal.stop();
    QVERIFY(second.isNull());
    QVERIFY(!QFileInfo(queue->find(requeued)->options.job.nzbFilePath)
                 .fileName()
                 .startsWith("gone-tab"));
    queue->setPaused(true); // nothing more is sent before the end
}

// A queued post's frozen NFO choice, shown in its tab, is not the default of
// the posts to come: saving the configuration with that tab in front, while
// it waits or once it is sent, leaves NZB_COPY_NFO alone (reviews 84.3, 85.4).
// Nothing is sent while the configuration is saved (review 85.2).
void TestMainWindow::saving_the_config_keeps_the_nfo_default_of_a_queued_post()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("a queued post's tab is the queue engine's");
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                      "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                      "connection = 1\n")
                                  .arg(root)
                                  .arg(mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    window->show();
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto admitted = [&ngPost, &root](const QString &name) {
        QFile file(root + "/" + name + ".bin");
        if (file.open(QIODevice::WriteOnly))
            file.write(QByteArray(32000, 'n'));
        file.close();
        PostingJobOptions options;
        options.files = { QFileInfo(file.fileName()) };
        options.inputPaths = { file.fileName() };
        options.nzbFilePath = root + "/" + name + ".nzb";
        options.grpList = { "alt.binaries.test" };
        options.from = "poster@example.invalid";
        options.articleSizeBytes = 16384;
        options.copyNfoWithNzb = true; // not what the configuration says
        return ngPost.admitPost(options, queue::Origin::Cli);
    };
    const NgPost::QueueAdmission sent = admitted("nfo-sent");
    QVERIFY2(sent.accepted, qPrintable(sent.error));
    ngPost.postQueue()->setPaused(true); // before anything starts
    const NgPost::QueueAdmission again = admitted("nfo-again");
    QVERIFY2(again.accepted, qPrintable(again.error));
    QTRY_COMPARE_WITH_TIMEOUT(window->queuePanel()->model()->rowCount(), 2, 5000);
    auto open = [window, tabs](qint64 postId) {
        window->queuePanel()->selectPosts({ postId });
        window->queuePanel()->trigger(QueuePanel::Command::Edit);
        return QPointer<PostingWidget>(qobject_cast<PostingWidget *>(tabs->currentWidget()));
    };
    auto defaultOfNewTabs = [window, tabs] {
        PostingWidget *fresh = window->addNewQuickTab();
        const bool ticked = fresh->findChild<QCheckBox *>("copyNfoWithNzbCB")->isChecked();
        tabs->removeTab(tabs->indexOf(fresh));
        delete fresh;
        return ticked;
    };
    auto saveConfig = [window, &ngPost] {
        window->takeSettings();
        ngPost.saveConfig();
        return true;
    };
    // Waiting, its tab in front.
    QPointer<PostingWidget> shown = open(sent.postId);
    QVERIFY(shown && shown->queuedPostId() == sent.postId);
    QVERIFY(shown->findChild<QCheckBox *>("copyNfoWithNzbCB")->isChecked());
    QVERIFY(saveConfig());
    QVERIFY(!defaultOfNewTabs());
    // Taken out from its tab, a draft again: still its choice, not the
    // default (85.4); posted again, that choice goes with it (86.2).
    QPointer<PostingWidget> back = open(again.postId);
    QVERIFY(back && back->queuedPostId() == again.postId);
    back->findChild<QPushButton *>("postButton")->click(); // Cancel Posting
    QTRY_VERIFY_WITH_TIMEOUT(back->canSubmit(), 10000);
    QVERIFY(back->findChild<QCheckBox *>("copyNfoWithNzbCB")->isChecked());
    QVERIFY(saveConfig());
    QVERIFY(!defaultOfNewTabs());
    back->postFiles(true);
    const qint64 reposted = ngPost.postQueue()->order().last();
    QVERIFY(reposted != again.postId && reposted != sent.postId);
    QVERIFY(ngPost.postQueue()->find(reposted)->options.job.copyNfoWithNzb);
    // Sent, its tab still in front: still its own choice (85.4, 87.4).
    ngPost.postQueue()->setPaused(false);
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs(), 20000);
    QVERIFY(shown);
    QVERIFY(shown->postSent()); // sent indeed, not failed
    QVERIFY(shown->findChild<QCheckBox *>("copyNfoWithNzbCB")->isChecked()); // its choice still
    tabs->setCurrentWidget(shown);
    QVERIFY(saveConfig());
    QVERIFY(!defaultOfNewTabs());
}

// The server list rebuilt while a post is sent (Save Config, Post, Post All,
// a server removed): the parameters its connections read are kept until
// nothing posts, then freed. One connection is dropped at its first post and
// signs in again, reading them then (found 2026-12-02: a crash).
void TestMainWindow::servers_replaced_while_posting_stay_until_nothing_posts()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    // Every connection dropped after about one article: it signs in again all
    // along the transfer, after the rebuild too (review 86.3).
    QVERIFY(mock.start({ "--slow-mode-ms",
                         "100",
                         "--drop-after-bytes",
                         "800000",
                         "--require-auth",
                         "someone:secret" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                      "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                      "user = someone\npass = secret\nconnection = 1\n"
                                      "nzbCheck = true\n")
                                  .arg(root)
                                  .arg(mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    QFile file(root + "/servers-kept.bin");
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(QByteArray(3 * 1024 * 1024, 's'));
    file.close();
    auto *post = window->addNewQuickTab();
    post->addPath(file.fileName(), 0);
    post->postFiles(true);
    // Its connection made, with the servers it read then.
    QTRY_VERIFY_WITH_TIMEOUT(!mock.receivedArticles().isEmpty(), 20000);
    QVERIFY(ngPost.hasPostingJobs());
    const qint64 rebuiltAt = QFileInfo(mock.logFile()).size();
    ngPost.setNntpServers(ngPost.nntpServers()); // what editing one does
    QVERIFY(ngPost.retiredServersForTest() > 0); // still read by its connection
    // It ends, never on a server freed under it...
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs(), 60000);
    // ...after a session opened since signed in with it and posted (87.2).
    QFile log(mock.logFile());
    QVERIFY(log.open(QIODevice::ReadOnly | QIODevice::Text));
    QVERIFY(log.seek(rebuiltAt));
    const QString after = QString::fromUtf8(log.readAll());
    bool signedInAndPosted = false;
    const QRegularExpression connected(QStringLiteral("\\[([^\\]]+)\\] connect "));
    for (auto found = connected.globalMatch(after); found.hasNext();) {
        const QRegularExpressionMatch match = found.next();
        signedInAndPosted = signedInAndPosted
            || after.indexOf("[" + match.captured(1) + "] article dumped", match.capturedEnd())
                >= 0;
    }
    QVERIFY2(signedInAndPosted, qPrintable(after));
    ngPost.setNntpServers(ngPost.nntpServers()); // nothing posts: freed
    QCOMPARE(ngPost.retiredServersForTest(), 0);

    // A server keeps all it is through the changes of the others: another one
    // added then removed, the first keeps checking NZBs (87.1).
    QVERIFY(ngPost.nntpServerChecksNzbForTest(0));
    QVERIFY(addServer(window, "127.0.0.2"));
    QCOMPARE(ngPost.nntpServerCountForTest(), 2);
    removeServer(window, 1);
    QCOMPARE(ngPost.nntpServerCountForTest(), 1);
    QVERIFY(ngPost.nntpServerChecksNzbForTest(0));
    // The server loaded at start removed after the list was made again (86.1,
    // 87.3); the other one is what stays.
    QVERIFY(addServer(window, "127.0.0.3"));
    removeServer(window, 0);
    QCOMPARE(ngPost.nntpServerCountForTest(), 1);
    QCOMPARE(ngPost.nntpServerHostForTest(0), QString("127.0.0.3"));
    QCOMPARE(ngPost.retiredServersForTest(), 0);
}

// Files dropped on the queue or picked by "Add files…" (lot C7a.7b, arbitrage
// 79.5): one item is a post at once; several, as asked (one post each, one
// with all, or nothing); each with a new tab's defaults, no tab, at the end of
// the queue; a folder without compression, or a file replaced while asked, is
// refused and said; an NZB already there is never replaced.
void TestMainWindow::files_dropped_on_the_queue_become_posts()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("posts made from files dropped on the queue are the queue engine's");
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                      "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                      "connection = 1\n")
                                  .arg(root)
                                  .arg(mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto make = [&root](const QString &name) {
        QFile file(root + "/" + name);
        if (file.open(QIODevice::WriteOnly))
            file.write(QByteArray(32000, 'd'));
        return file.fileName();
    };
    // The queue made and paused first: what is dropped stays in it.
    PostingJobOptions first;
    first.files = { QFileInfo(make("dropped-first.bin")) };
    first.inputPaths = { first.files.first().absoluteFilePath() };
    first.nzbFilePath = root + "/dropped-first.nzb";
    first.grpList = { "alt.binaries.test" };
    first.from = "poster@example.invalid";
    first.articleSizeBytes = 16384;
    QVERIFY(ngPost.admitPost(first, queue::Origin::Cli).accepted);
    queue::PostQueue *queue = ngPost.postQueue();
    queue->setPaused(true);
    QTRY_VERIFY_WITH_TIMEOUT(window->queuePanel(), 5000);
    QueuePanel *panel = window->queuePanel();
    QVERIFY(panel->action(QueuePanel::Command::AddFiles)->isVisible());
    const int tabsBefore = tabs->count();
    auto *log = window->findChild<QTextBrowser *>("logBrowser");

    // One item: a post at once, no question, no tab; never replacing an NZB.
    emit panel->addFilesRequested({ make("dropped-one.bin") });
    QCOMPARE(queue->order().size(), 2);
    QCOMPARE(tabs->count(), tabsBefore);
    const queue::QueueEntry *one = queue->find(queue->order().last());
    QCOMPARE(one->origin, queue::Origin::Drop);
    QCOMPARE(one->options.job.files.size(), 1);
    QVERIFY(!one->options.job.overwriteNzb);

    // Several: asked, and as answered.
    QString answer;
    QStringList asked;
    std::function<void()> whileAsked;
    QTimer modal;
    connect(&modal, &QTimer::timeout, window, [&] {
        auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (!box)
            return;
        asked << box->text();
        const auto shots = qEnvironmentVariable("NGPOST_TEST_SCREENSHOT_DIR");
        if (asked.size() == 1 && !shots.isEmpty() && QDir().mkpath(shots))
            box->grab().save(shots + "/queue-drop-question.png");
        if (whileAsked)
            std::exchange(whileAsked, nullptr)();
        for (QAbstractButton *button : box->buttons())
            if (button->text() == answer
                || (answer.isEmpty() && box->buttonRole(button) == QMessageBox::RejectRole))
                return button->click();
    });
    modal.start(5);
    answer = "One post per item";
    emit panel->addFilesRequested({ make("dropped-a.bin"), make("dropped-b.bin") });
    QCOMPARE(asked.size(), 1);
    QCOMPARE(queue->order().size(), 4);
    answer = "One post with all";
    emit panel->addFilesRequested({ make("dropped-c.bin"), make("dropped-d.bin") });
    QCOMPARE(queue->order().size(), 5);
    QCOMPARE(queue->find(queue->order().last())->options.job.files.size(), 2);
    answer.clear(); // Cancel
    emit panel->addFilesRequested({ make("dropped-e.bin"), make("dropped-f.bin") });
    QCOMPARE(asked.size(), 3);
    QCOMPARE(queue->order().size(), 5);

    // A file replaced while asked is another one: refused, the other added.
    const QString kept = make("dropped-kept.bin");
    const QString swapped = make("dropped-swapped.bin");
    answer = "One post per item";
    whileAsked = [&swapped] {
        const QFileInfo before(swapped);
        QFile other(swapped + ".other");
        if (other.open(QIODevice::WriteOnly)) {
            other.write(QByteArray(int(before.size()), 'x'));
            other.flush();
            other.setFileTime(before.lastModified(), QFileDevice::FileModificationTime);
            other.close();
        }
        QFile::remove(swapped);
        QFile::rename(swapped + ".other", swapped);
    };
    emit panel->addFilesRequested({ kept, swapped });
    QCOMPARE(queue->order().size(), 6);
    QVERIFY(log->toPlainText().contains("changed while"));

    // All in one, one of them gone while asked: refused, and that one named (91.1).
    const QString gone = make("dropped-gone.bin");
    answer = "One post with all";
    whileAsked = [&gone] { QFile::remove(gone); };
    emit panel->addFilesRequested({ make("dropped-stays.bin"), gone });
    QCOMPARE(queue->order().size(), 6);
    QVERIFY(log->toPlainText().contains(gone + " is no longer there"));
    modal.stop();

    // A folder, without compression by default: refused, and said.
    QVERIFY(QDir().mkpath(root + "/dropped-folder"));
    make("dropped-folder/inside.bin");
    emit panel->addFilesRequested({ root + "/dropped-folder" });
    QCOMPARE(queue->order().size(), 6);
    QVERIFY(log->toPlainText().contains("without using compression"));

    // "Add files…": its picker, then the same as a drop (90.4).
    const QString picked = make("dropped-picked.bin");
    QTimer picker;
    connect(&picker, &QTimer::timeout, window, [&picked] {
        if (auto *dialog = qobject_cast<QFileDialog *>(QApplication::activeModalWidget())) {
            // Typed in, as selectFile() leaves alone a name field that has the focus.
            auto *name = dialog->findChild<QLineEdit *>("fileNameEdit");
            QVERIFY(name);
            name->setText(picked);
            static_cast<QDialog *>(dialog)->accept();
        }
    });
    picker.start(5);
    panel->trigger(QueuePanel::Command::AddFiles);
    picker.stop();
    QCOMPARE(queue->order().size(), 7);
    QCOMPARE(QFileInfo(queue->find(queue->order().last())->options.job.files.value(0)).fileName(),
             QString("dropped-picked.bin"));

    // Its NZB taken by a file already there: another name, nothing replaced.
    QFile taken(root + "/dropped-named.nzb");
    QVERIFY(taken.open(QIODevice::WriteOnly));
    taken.write("<nzb>someone else's</nzb>");
    taken.close();
    emit panel->addFilesRequested({ make("dropped-named.bin") });
    QCOMPARE(queue->order().size(), 8);
    QCOMPARE(QFileInfo(queue->find(queue->order().last())->options.job.nzbFilePath).fileName(),
             QString("dropped-named_1.nzb"));
    QCOMPARE(tabs->count(), tabsBefore);
    const auto shots = qEnvironmentVariable("NGPOST_TEST_SCREENSHOT_DIR");
    if (!shots.isEmpty() && QDir().mkpath(shots)) {
        window->show();
        tabs->setCurrentWidget(window->queueTab());
        QTRY_COMPARE_WITH_TIMEOUT(panel->model()->rowCount(), 8, 5000);
        QVERIFY(window->grab().save(shots + "/queue-after-drops.png"));
    }
}

// Files dropped on the window are read, never taken: a source proposing a move
// is answered with a copy, a move alone is refused (review 90.1).
void TestMainWindow::files_dropped_on_the_window_are_copied_never_moved()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    QFile file(sandbox.rootPath() + "/moved.bin");
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("moved");
    file.close();
    QMimeData mime;
    mime.setUrls({ QUrl::fromLocalFile(file.fileName()) });
    QDragEnterEvent enter(QPoint(10, 10),
                          Qt::CopyAction | Qt::MoveAction,
                          &mime,
                          Qt::LeftButton,
                          Qt::ShiftModifier);
    enter.setDropAction(Qt::MoveAction); // what the source proposes
    static_cast<QObject *>(window)->event(&enter);
    QVERIFY(enter.isAccepted());
    QCOMPARE(enter.dropAction(), Qt::CopyAction);
    QDropEvent drop(QPointF(10, 10),
                    Qt::CopyAction | Qt::MoveAction,
                    &mime,
                    Qt::LeftButton,
                    Qt::ShiftModifier);
    drop.setDropAction(Qt::MoveAction);
    static_cast<QObject *>(window)->event(&drop);
    QCOMPARE(drop.dropAction(), Qt::CopyAction);
    QDragEnterEvent moveOnly(QPoint(10, 10), Qt::MoveAction, &mime, Qt::LeftButton, Qt::NoModifier);
    static_cast<QObject *>(window)->event(&moveOnly);
    QVERIFY(!moveOnly.isAccepted());
    // On the History tab, nothing takes them: never confirmed (91.2).
    window->findChild<QTabWidget *>("postTabWidget")->setCurrentIndex(historyAt());
    QVERIFY(window->findChild<QTabWidget *>("postTabWidget")
                ->currentWidget()
                ->findChild<QTableWidget *>("historyTable"));
    QDragEnterEvent history(QPoint(10, 10), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    static_cast<QObject *>(window)->event(&history);
    QVERIFY(!history.isAccepted());
    // The Auto Posting tab takes them, but not while it monitors (92.2).
    window->findChild<QTabWidget *>("postTabWidget")->setCurrentIndex(autoAt());
    QVERIFY(qobject_cast<AutoPostWidget *>(
        window->findChild<QTabWidget *>("postTabWidget")->currentWidget()));
    auto dragged = [&] {
        QDragEnterEvent onAuto(QPoint(10, 10), Qt::CopyAction, &mime, Qt::LeftButton, {});
        static_cast<QObject *>(window)->event(&onAuto);
        return onAuto.isAccepted();
    };
    QVERIFY(dragged());
    AutoPostWidget *autoTab = window->autoWidget();
    QVERIFY(QDir().mkpath(sandbox.rootPath() + "/watched"));
    autoTab->findChild<QLineEdit *>("autoDirEdit")->setText(sandbox.rootPath() + "/watched");
    autoArchive(autoTab)->setCurrentIndex(kAutoRandomName);
    auto *monitor = autoTab->findChild<QPushButton *>("monitorButton");
    monitor->click();
    QVERIFY(!autoTab->takesDrops());
    QVERIFY(!dragged());
    QDropEvent ignored(QPointF(10, 10), Qt::CopyAction, &mime, Qt::LeftButton, {});
    static_cast<QObject *>(window)->event(&ignored);
    QVERIFY(!ignored.isAccepted());
    monitor->click(); // stopped: nothing posts
    QVERIFY(dragged());
}

// Posts an earlier session left, kept "not restored" (QUEUE_RESTORE = never),
// shown as a lot and taken up again (lot C7b.3): at the end of the session,
// the queue's pause left as it is, and so written in the history.
void TestMainWindow::posts_not_restored_come_back_as_a_lot()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("posts not restored are the queue engine's");
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    const auto root = sandbox.rootPath();
    const QString conf = QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                 "POST_DB = %1/history.sqlite\nQUEUE_RESTORE = never\n"
                                 "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                 "connection = 1\n")
                             .arg(root)
                             .arg(mock.port());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    {
        QFile file(PathHelper::configFilePath());
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Text));
        file.write(conf.toUtf8());
        file.close();
        auto earlier = std::make_unique<NgPost>(argc, argv);
        QVERIFY(earlier->parseDefaultConfig().isEmpty());
        for (int i = 0; i < 2; ++i) {
            const QString path = root + QString("/kept-%1.bin").arg(i);
            QFile source(path);
            QVERIFY(source.open(QIODevice::WriteOnly));
            source.write(QByteArray(64000, char('k' + i)));
            source.close();
            PostingJobOptions options;
            options.files = { QFileInfo(path) };
            options.inputPaths = { path };
            options.nzbFilePath = root + QString("/kept-%1.nzb").arg(i);
            options.grpList = { "alt.binaries.test" };
            options.from = "poster@example.invalid";
            options.articleSizeBytes = 16384;
            QVERIFY(earlier->admitPost(options, queue::Origin::Cli).accepted);
            earlier->postQueue()->setPaused(true);
        }
    }
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, conf, &error);
    QVERIFY2(window, qPrintable(error));
    ngPost.restorePersistedQueueForTest(true);
    QTRY_VERIFY_WITH_TIMEOUT(window->queuePanel() != nullptr, 10000);
    queue::PostQueue *queue = ngPost.postQueue();
    QTRY_COMPARE_WITH_TIMEOUT(queue->order(queue::Domain::Deferred).size(), 2, 5000);
    QVERIFY(queue->order().isEmpty());
    queue->setPaused(true); // taken up during a pause, they wait
    QueuePanel *panel = window->queuePanel();
    auto *deferred = panel->findChild<QPushButton *>("queueDomain_deferred");
    QTRY_VERIFY_WITH_TIMEOUT(deferred && deferred->isVisibleTo(panel), 5000);
    QCOMPARE(deferred->text(), QString("Not restored (2)"));
    deferred->click();
    panel->findChild<QPushButton *>("queueRestoreLot")->click();
    QTRY_COMPARE_WITH_TIMEOUT(queue->order().size(), 2, 5000);
    QVERIFY(queue->order(queue::Domain::Deferred).isEmpty());
    QVERIFY(queue->isPaused());
    // Written so: a later session finds them in its own queue, not apart.
    const QString name = QUuid::createUuid().toString();
    int deferredRows = -1;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        db.setDatabaseName(root + "/history.sqlite");
        if (db.open()) {
            QSqlQuery query(db);
            if (query.exec(QStringLiteral("SELECT COUNT(*) FROM post_queue "
                                          "WHERE restore_state='deferred'"))
                && query.next())
                deferredRows = query.value(0).toInt();
        }
    }
    QSqlDatabase::removeDatabase(name);
    QCOMPARE(deferredRows, 0);
    QCOMPARE(mock.receivedArticles().size(), 0); // paused: nothing sent
}

// Abandoning a lot not restored (lot C7b.3, review 128.6): its post leaves the
// queue, sends nothing more, and keeps in the history the articles already
// confirmed, to be taken up again from there.
void TestMainWindow::an_abandoned_lot_keeps_what_a_resume_needs()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("posts not restored are the queue engine's");
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    const auto root = sandbox.rootPath();
    const QString conf = QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                 "POST_DB = %1/history.sqlite\nQUEUE_RESTORE = never\n"
                                 "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                 "connection = 1\n")
                             .arg(root)
                             .arg(mock.port());
    const auto count = [&root](const QString &sql) {
        const QString name = QUuid::createUuid().toString();
        int value = -1;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            db.setDatabaseName(root + "/history.sqlite");
            if (db.open()) {
                QSqlQuery query(db);
                if (query.exec(sql) && query.next())
                    value = query.value(0).toInt();
            }
        }
        QSqlDatabase::removeDatabase(name);
        return value;
    };
    const QString posted = QStringLiteral("SELECT COUNT(*) FROM post_articles "
                                          "WHERE status='posted'");
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    qint64 postId = 0;
    int sent = 0;
    {
        QFile file(PathHelper::configFilePath());
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Text));
        file.write(conf.toUtf8());
        file.close();
        auto earlier = std::make_unique<NgPost>(argc, argv);
        QVERIFY(earlier->parseDefaultConfig().isEmpty());
        QVERIFY(earlier->ensureHistoryStoreForTest());
        const QString path = root + "/started.bin";
        QFile source(path);
        QVERIFY(source.open(QIODevice::WriteOnly));
        source.write(QByteArray(2 * 1024 * 1024, 's'));
        source.close();
        PostingJobOptions options;
        options.files = { QFileInfo(path) };
        options.inputPaths = { path };
        options.nzbFilePath = root + "/started.nzb";
        options.grpList = { "alt.binaries.test" };
        options.from = "poster@example.invalid";
        options.articleSizeBytes = 16384;
        const NgPost::QueueAdmission admission = earlier->admitPost(options, queue::Origin::Cli);
        QVERIFY(admission.accepted);
        postId = admission.postId;
        QTRY_VERIFY_WITH_TIMEOUT(mock.receivedArticles().size() > 5, 20000);
        QSignalSpy closed(earlier.get(), &NgPost::queueClosed);
        earlier->closeQueueKeeping(); // the next session finds it started
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 20000);
        QVERIFY(closed.at(0).at(0).toBool());
        QTest::qWait(500); // what was on its way has landed
        sent = static_cast<int>(mock.receivedArticles().size());
    }
    const int confirmed = count(posted);
    QVERIFY2(confirmed > 0, qPrintable(QString::number(confirmed)));
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, conf, &error);
    QVERIFY2(window, qPrintable(error));
    ngPost.restorePersistedQueueForTest(true);
    QTRY_VERIFY_WITH_TIMEOUT(window->queuePanel() != nullptr, 10000);
    queue::PostQueue *queue = ngPost.postQueue();
    QTRY_COMPARE_WITH_TIMEOUT(queue->order(queue::Domain::Deferred),
                              (QList<qint64>{ postId }),
                              5000);
    QueuePanel *panel = window->queuePanel();
    auto *deferred = panel->findChild<QPushButton *>("queueDomain_deferred");
    QTRY_VERIFY_WITH_TIMEOUT(deferred && deferred->isVisibleTo(panel), 5000);
    deferred->click();
    // The history read before the abandon, the post not to resume there: the
    // worker answers in turn, the read asked at start-up first.
    QString before;
    const auto earlierCandidates = ngPost.historyService()->resumeCandidates(&before);
    QVERIFY2(before.isEmpty(), qPrintable(before));
    QTest::qWait(200); // its answer delivered
    const auto resumeShows = [window, postId] {
        const QTableWidget *table = window->resumeTableForTest();
        for (int row = 0; row < table->rowCount(); ++row)
            if (table->item(row, 0) && table->item(row, 0)->data(Qt::UserRole) == postId)
                return true;
        return false;
    };
    QVERIFY(!resumeShows());
    QVERIFY(std::none_of(earlierCandidates.cbegin(),
                         earlierCandidates.cend(),
                         [postId](const auto &post) { return post.id == postId; }));
    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    tabs->setCurrentIndex(quickAt()); // away from the history
    QTimer answer;
    connect(&answer, &QTimer::timeout, this, [] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            box->button(QMessageBox::Yes)->click();
    });
    answer.start(5);
    panel->findChild<QPushButton *>("queueAbandonLot")->click();
    answer.stop();
    QTRY_VERIFY_WITH_TIMEOUT(queue->order(queue::Domain::Deferred).isEmpty(), 5000);
    QVERIFY(!queue->find(postId));
    QCOMPARE(count(QStringLiteral("SELECT COUNT(*) FROM post_queue")), 0);
    QCOMPARE(count(QStringLiteral("SELECT COUNT(*) FROM posts WHERE id=%1").arg(postId)), 1);
    QCOMPARE(count(posted), confirmed); // the articles confirmed are kept
    QString why;
    const auto candidates = ngPost.historyService()->resumeCandidates(&why);
    QVERIFY2(why.isEmpty(), qPrintable(why));
    QVERIFY(std::any_of(candidates.cbegin(), candidates.cend(), [postId](const auto &post) {
        return post.id == postId;
    }));                                // taken up again from the history
    tabs->setCurrentIndex(historyAt()); // shown there as soon as opened, without Refresh (129.2)
    QTRY_VERIFY_WITH_TIMEOUT(resumeShows(), 5000);
    QTest::qWait(500);
    QCOMPARE(static_cast<int>(mock.receivedArticles().size()), sent); // nothing more sent
}

// The resume actions act on the posts selected when asked (review 130.1): a
// history read rebuilding the table during the question changes nothing.
void TestMainWindow::resume_actions_act_on_the_posts_asked_about()
{
    HomeSandbox sandbox;
    const auto root = sandbox.rootPath();
    const QString conf = QString("GROUPS = alt.binaries.test\nnzbPath = %1\n"
                                 "POST_DB = %1/history.sqlite\n"
                                 "[server]\nhost = 127.0.0.1\nport = 9\nssl = false\n"
                                 "connection = 1\n")
                             .arg(root);
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, conf, &error);
    QVERIFY2(window, qPrintable(error));
    QVERIFY(ngPost.ensureHistoryStoreForTest()); // on POST_DB
    PostHistoryService *history = ngPost.historyService();
    QVERIFY(history);
    // The read asked at start-up answered first: the worker goes in turn.
    history->listPosts({}, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QTest::qWait(200);
    qint64 asked = 0;
    qint64 other = 0;
    QString why;
    const QString name = QUuid::createUuid().toString();
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        db.setDatabaseName(root + "/history.sqlite");
        if (!db.open())
            why = db.lastError().text();
        else {
            QSqlQuery query(db);
            for (qint64 *id : { &asked, &other }) {
                if (query.exec(QStringLiteral("INSERT INTO posts(created_at, nzb_name, status) "
                                              "VALUES(datetime('now'), 'p', 'resumable')")))
                    *id = query.lastInsertId().toLongLong();
                else
                    why = query.lastError().text();
            }
        }
    }
    QSqlDatabase::removeDatabase(name);
    QVERIFY2(asked > 0 && other > 0, qPrintable(why));
    QTableWidget *table = window->resumeTableForTest();
    const auto showOn = [table](qint64 postId) { // as a history read leaves it
        const QSignalBlocker quiet(table);
        table->setRowCount(1);
        auto *item = new QTableWidgetItem(QString::number(postId));
        item->setData(Qt::UserRole, postId);
        table->setItem(0, 0, item);
        table->selectRow(0);
    };
    showOn(asked);
    bool rebuilt = false;
    QTimer answer;
    connect(&answer, &QTimer::timeout, this, [&] {
        auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (!box)
            return;
        answer.stop();
        showOn(other); // read again while asked: another post on that row
        rebuilt = true;
        box->button(QMessageBox::Yes)->click();
    });
    answer.start(5);
    QVERIFY(QMetaObject::invokeMethod(window, "_onResumeDeleteEntries", Qt::DirectConnection));
    answer.stop();
    QVERIFY(rebuilt);
    QList<qint64> left;
    for (const auto &post : history->listPosts({}, &error))
        left << post.id;
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(!left.contains(asked)); // the post asked about
    QVERIFY(left.contains(other));  // never the one shown since
}

// Regenerating an NZB from the history keeps the post it was asked for
// (review 131.1): a history read during its file dialog changes nothing.
void TestMainWindow::regenerating_an_nzb_keeps_the_post_asked_about()
{
    HomeSandbox sandbox;
    const auto root = sandbox.rootPath();
    const QString conf = QString("GROUPS = alt.binaries.test\nnzbPath = %1\n"
                                 "POST_DB = %1/history.sqlite\n"
                                 "[server]\nhost = 127.0.0.1\nport = 9\nssl = false\n"
                                 "connection = 1\n")
                             .arg(root);
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, conf, &error);
    QVERIFY2(window, qPrintable(error));
    QVERIFY(ngPost.ensureHistoryStoreForTest()); // on POST_DB
    // A post of the history everything was posted for.
    qint64 id = 0;
    {
        PostHistoryStore store(root + "/history.sqlite", false);
        QVERIFY2(store.initialize(&error), qPrintable(error));
        PostHistoryStore::PostRecord post;
        post.nzbName = QStringLiteral("asked");
        post.nzbPath = root + "/asked.nzb";
        post.from = QStringLiteral("poster@example.invalid");
        post.groups = { QStringLiteral("alt.binaries.test") };
        PostHistoryStore::PostInfo info;
        info.articleSizeBytes = 16384;
        id = store.createPost(post, info, {}, &error);
        QVERIFY2(id > 0, qPrintable(error));
        PostHistoryStore::FileRecord file;
        file.postId = id;
        file.ordinal = 1;
        file.postedName = QStringLiteral("asked.bin");
        file.sizeBytes = 20000;
        file.totalArticles = 2;
        file.groups = post.groups;
        const qint64 fileId = store.upsertFile(file, &error);
        QVERIFY2(fileId > 0, qPrintable(error));
        for (int part = 1; part <= 2; ++part) {
            PostHistoryStore::ArticleRecord article;
            article.fileId = fileId;
            article.part = part;
            article.pos = (part - 1) * 16384;
            article.bytes = part == 1 ? 16384 : 20000 - 16384;
            QVERIFY2(store.upsertArticle(article, &error)
                         && store.markArticlePosted(fileId,
                                                    part,
                                                    QStringLiteral("asked%1@x").arg(part),
                                                    &error),
                     qPrintable(error));
        }
        QVERIFY2(store.updatePostStatus(id, QStringLiteral("success"), 1, 2, 0, 20000, {}, &error),
                 qPrintable(error));
    }
    QVERIFY(QMetaObject::invokeMethod(window, "_onHistoryRefresh", Qt::DirectConnection));
    auto *table = window->findChild<QTableWidget *>(QStringLiteral("historyTable"));
    QVERIFY(table);
    QTRY_COMPARE_WITH_TIMEOUT(table->rowCount(), 1, 5000);
    table->setCurrentCell(0, 0); // the post asked about
    const QString out = root + "/regenerated.nzb";
    bool reread = false;
    QString said;
    QTimer answer;
    connect(&answer, &QTimer::timeout, window, [&] {
        QWidget *modal = QApplication::activeModalWidget();
        if (auto *dialog = qobject_cast<QFileDialog *>(modal)) {
            table->setRowCount(0); // read again meanwhile: no row selected any more
            reread = true;
            // Typed in, as selectFile() leaves alone a name field that has the focus.
            if (auto *name = dialog->findChild<QLineEdit *>("fileNameEdit"))
                name->setText(out);
            static_cast<QDialog *>(dialog)->accept(); // QFileDialog's own, protected there
        } else if (auto *box = qobject_cast<QMessageBox *>(modal)) {
            said = box->text();
            box->accept();
        }
    });
    answer.start(5);
    QVERIFY(QMetaObject::invokeMethod(window, "_onHistoryRegenNzb", Qt::DirectConnection));
    answer.stop();
    QVERIFY(reread);
    QVERIFY2(said.startsWith(QStringLiteral("NZB written to:")), qPrintable(said));
    QFile nzb(out);
    QVERIFY(nzb.open(QIODevice::ReadOnly));
    const QByteArray written = nzb.readAll();
    QVERIFY(written.contains("asked1@x") && written.contains("asked2@x"));
}

// Another instance's queue on the same history (lot C7b.4): offered and shown
// read only in the queue tab, read again by Refresh, never claimed.
void TestMainWindow::other_instances_queues_are_shown_read_only()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("other instances' queues are the queue engine's");
    HomeSandbox sandbox;
    const auto root = sandbox.rootPath();
    const QString conf = QString("GROUPS = alt.binaries.test\nnzbPath = %1\n"
                                 "POST_DB = %1/history.sqlite\n"
                                 "[server]\nhost = 127.0.0.1\nport = 9\nssl = false\n"
                                 "connection = 1\n")
                             .arg(root);
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, conf, &error);
    QVERIFY2(window, qPrintable(error));
    ngPost.restorePersistedQueueForTest(true);
    QTRY_VERIFY_WITH_TIMEOUT(window->queuePanel() != nullptr, 10000);
    QueuePanel *panel = window->queuePanel();
    // Another instance, running: its lock held, a post in its own queue.
    const QString db = root + "/history.sqlite";
    queue::OwnerLock live(db);
    QVERIFY(live.acquire());
    PostHistoryStore theirStore(db, true);
    theirStore.setOwnerId(live.ownerId());
    HistoryQueueStore theirAdapter(&theirStore);
    const QString theirQueue = QStringLiteral("e7e7e7e7-their-queue");
    queue::PostQueue theirs(&theirAdapter, theirQueue);
    const qint64 post = theirs
                            .submit(queuetest::makeOptions(QStringLiteral("theirs")),
                                    queue::Origin::Auto,
                                    0)
                            .postIds.value(0);
    QVERIFY(post > 0);
    // Looked at: read, then offered.
    window->show();
    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    tabs->setCurrentIndex(quickAt());
    tabs->setCurrentWidget(window->queueTab());
    auto *other = panel->findChild<QPushButton *>(QStringLiteral("queueDomain_foreign"));
    QTRY_VERIFY_WITH_TIMEOUT(other->isVisibleTo(panel), 5000);
    QCOMPARE(other->text(), QString("Other instances (1)"));
    other->click();
    auto *tree = panel->findChild<QTreeWidget *>(QStringLiteral("queueForeignTree"));
    QVERIFY(tree && tree->isVisible());
    QCOMPARE(tree->topLevelItemCount(), 1);
    QVERIFY2(tree->topLevelItem(0)->text(0).startsWith(QString("Instance e7e7e7e7, running")),
             qPrintable(tree->topLevelItem(0)->text(0)));
    QCOMPARE(tree->topLevelItem(0)->child(0)->data(0, Qt::UserRole).toLongLong(), post);
    // Never claimed: in no list of this session, its owner and queue as they were.
    QVERIFY(!ngPost.postQueue()->find(post));
    const auto stored = [&root, post](const QString &column) {
        const QString name = QUuid::createUuid().toString();
        QString value;
        {
            QSqlDatabase base = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            base.setDatabaseName(root + "/history.sqlite");
            if (base.open()) {
                QSqlQuery query(base);
                if (query.exec(QStringLiteral("SELECT %1 FROM posts p JOIN post_queue q ON "
                                              "q.post_id=p.id WHERE p.id=%2")
                                   .arg(column)
                                   .arg(post))
                    && query.next())
                    value = query.value(0).toString();
            }
        }
        QSqlDatabase::removeDatabase(name);
        return value;
    };
    QCOMPARE(stored(QStringLiteral("p.owner_id")), live.ownerId());
    QCOMPARE(stored(QStringLiteral("q.queue_id")), theirQueue);
    // Emptied there: Refresh says so.
    QVERIFY(theirs.remove({ post }, queue::RemovePolicy::Default, theirs.view()).ok());
    panel->findChild<QPushButton *>(QStringLiteral("queueForeignRefresh"))->click();
    QTRY_COMPARE_WITH_TIMEOUT(tree->topLevelItemCount(), 0, 5000);
}

// Post All while a restored queue is paused (lot C7a.7c, arbitrage 79.6-79.7):
// one question for all the tabs, each admitted or refused on its own and said
// in a summary; a stop during the admissions leaves the rest unhandled and the
// queue not resumed; a single Post asks nothing and says the queue stays paused.
void TestMainWindow::post_all_with_a_restored_paused_queue_asks_once_data()
{
    QTest::addColumn<QString>("answer");
    QTest::newRow("resume") << "Resume and post all";
    QTest::newRow("keep") << "Queue them, keeping the pause";
    QTest::newRow("cancel") << QString();
    // Every post stopped while the first tab asks to overwrite its NZB, or
    // while the question for all of them is open (review 94).
    QTest::newRow("stopped") << "Resume and post all";
    QTest::newRow("stopped-asked") << "Resume and post all";
    // A stop that cannot be written leaves the queue paused: still not resumed.
    QTest::newRow("stop-refused") << "Resume and post all";
}

void TestMainWindow::post_all_with_a_restored_paused_queue_asks_once()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("a restored queue is the queue engine's");
    QFETCH(QString, answer);
    const QByteArray row(QTest::currentDataTag());
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    const auto root = sandbox.rootPath();
    const QString conf = QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                 "POST_DB = %1/history.sqlite\n"
                                 "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                 "connection = 1\n")
                             .arg(root)
                             .arg(mock.port());
    auto sql = [&root](const QString &statement) {
        const QString name = QUuid::createUuid().toString();
        bool ok = false;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            db.setDatabaseName(root + "/history.sqlite");
            ok = db.open() && QSqlQuery(db).exec(statement); // open before the query (97.1)
        }
        QSqlDatabase::removeDatabase(name);
        return ok;
    };
    auto make = [&root](const QString &name) {
        QFile file(root + "/" + name);
        if (file.open(QIODevice::WriteOnly))
            file.write(QByteArray(32000, 'p'));
        return file.fileName();
    };
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    {
        // An earlier session left one post queued, paused before it started.
        QFile file(PathHelper::configFilePath());
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Text));
        file.write(conf.toUtf8());
        file.close();
        auto earlier = std::make_unique<NgPost>(argc, argv);
        QVERIFY(earlier->parseDefaultConfig().isEmpty());
        PostingJobOptions options;
        options.files = { QFileInfo(make("restored.bin")) };
        options.inputPaths = { options.files.first().absoluteFilePath() };
        options.nzbFilePath = root + "/restored.nzb";
        options.grpList = { "alt.binaries.test" };
        options.from = "poster@example.invalid";
        options.articleSizeBytes = 16384;
        QVERIFY(earlier->admitPost(options, queue::Origin::Cli).accepted);
        earlier->postQueue()->setPaused(true);
    }
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, conf, &error);
    QVERIFY2(window, qPrintable(error));
    ngPost.restorePersistedQueueForTest(true);
    QTRY_VERIFY_WITH_TIMEOUT(window->queuePanel() != nullptr, 10000);
    QVERIFY(ngPost.queuePausedByRestoration());
    queue::PostQueue *queue = ngPost.postQueue();
    QCOMPARE(queue->order().size(), 1);
    auto *log = window->findChild<QTextBrowser *>("logBrowser");

    // Two posts ready, and a folder without compression, refused.
    QPointer<PostingWidget> first = window->addNewQuickTab();
    first->addPath(make("all-a.bin"), 0);
    QPointer<PostingWidget> second = window->addNewQuickTab();
    second->addPath(make("all-b.bin"), 0);
    QVERIFY(QDir().mkpath(root + "/all-folder"));
    make("all-folder/inside.bin");
    QPointer<PostingWidget> folder = window->addNewQuickTab();
    folder->findChild<QCheckBox *>("compressCB")->setChecked(false);
    folder->addPath(root + "/all-folder", 0, true);
    if (row == "stopped") { // the first tab asks to overwrite its NZB
        QFile taken(root + "/all-a.nzb");
        QVERIFY(taken.open(QIODevice::WriteOnly));
        taken.write("<nzb/>");
    }
    // Already queued from its tab: not Post All's, even back and ready after
    // the stop removed its post while the question was open (review 95.1).
    QPointer<PostingWidget> queued;
    if (row == "stopped-asked") {
        queued = window->addNewQuickTab();
        queued->addPath(make("queued.bin"), 0);
        QVERIFY(queued->postFiles(true).admitted);
        QVERIFY(!queued->canSubmit());
    }
    int asked = 0;
    bool stopIssued = false;
    int waited = 0;
    int overwriteAsked = 0;
    QString other; // any other question
    QTimer modal;
    connect(&modal, &QTimer::timeout, window, [&] {
        auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (!box)
            return;
        if (box->objectName() != QLatin1String("postAllRestoredBox")) {
            if (row == "stopped" && box->text().contains("already exists")) {
                ++overwriteAsked;
                ngPost.cancelAllPostingJobs(); // while it is open
                return box->button(QMessageBox::Yes)->click();
            }
            other = box->text();
            return box->reject();
        }
        if (row == "stopped-asked") { // stopped while it is open, its tab back first
            if (!std::exchange(stopIssued, true))
                ngPost.cancelAllPostingJobs();
            if (!(queued && queued->canSubmit()) && ++waited < 400)
                return;
        }
        if (row == "stop-refused" && !std::exchange(stopIssued, true)) {
            // The history refuses to take the restored post out (as in
            // tst_NgPostQueue::aCancelThatCannotBeWrittenStartsNothing).
            if (!sql("CREATE TRIGGER refuse_removal BEFORE DELETE ON post_queue "
                     "BEGIN SELECT RAISE(ABORT, 'injected'); END"))
                other = "trigger not created";
            ngPost.cancelAllPostingJobs();
        }
        ++asked;
        const auto shots = qEnvironmentVariable("NGPOST_TEST_SCREENSHOT_DIR");
        if (!shots.isEmpty() && QDir().mkpath(shots))
            box->grab().save(shots + "/post-all-restored-question.png");
        for (QAbstractButton *button : box->buttons())
            if (button->text() == answer
                || (answer.isEmpty() && box->buttonRole(button) == QMessageBox::RejectRole))
                return button->click();
    });
    modal.start(5);
    auto *postAll = window->findChild<QPushButton *>("postAllTabsButton");
    QTRY_VERIFY_WITH_TIMEOUT(postAll->isEnabled(), 5000);
    const qsizetype before = log->toPlainText().size();
    postAll->click();
    QCOMPARE(asked, 1);
    QVERIFY2(other.isEmpty(), qPrintable(other));
    const QString said = log->toPlainText().mid(before);
    QVERIFY(!said.contains("which stays paused")); // each tab leaves it to the summary
    if (row == "cancel") {
        QCOMPARE(queue->order().size(), 1); // nothing posted, nothing resumed
        QVERIFY(ngPost.queuePausedByRestoration());
        QVERIFY(first->canSubmit() && second->canSubmit());
        modal.stop();
        return;
    }
    if (row.startsWith("stop")) {
        // Nothing admitted after the stop, nothing resumed by Post All.
        QCOMPARE(overwriteAsked, row == "stopped" ? 1 : 0);
        QVERIFY2(said.contains("Post all tabs: 0 added to the queue, 0 refused, 3 not handled"),
                 qPrintable(said));
        QVERIFY(said.contains("every post was stopped"));
        for (qint64 id : queue->order())
            QVERIFY(!queue->find(id)->options.job.nzbFilePath.contains("/all-"));
        QVERIFY(first->canSubmit() && second->canSubmit());
        if (queued)
            QVERIFY(queued->canSubmit()); // back, ready, and left alone
        if (row == "stop-refused") {
            // The restored post still held, the queue still paused (96.1).
            QCOMPARE(queue->order().size(), 1);
            QTest::qWait(200); // a resume would have let it start meanwhile
            QVERIFY(queue->isPaused());
            QCOMPARE(queue->find(queue->order().first())->lifecycle, queue::Lifecycle::Queued);
            QVERIFY(sql("DROP TRIGGER refuse_removal"));
        }
        modal.stop();
        return;
    }
    QVERIFY2(said.contains("Post all tabs: 2 added to the queue, 1 refused, 0 not handled"),
             qPrintable(said));
    QVERIFY(said.contains(QString("Not added to the queue (%1 #%2): You can't post folders")
                              .arg(NgPost::quickJobName())
                              .arg(folder->displayNumber())));
    QCOMPARE(queue->order().size(), 3);
    if (row == "resume") {
        QVERIFY(!ngPost.queuePausedByRestoration());
        QVERIFY(!queue->isPaused());
        modal.stop();
        queue->setPaused(true); // nothing more is sent before the end
        return;
    }
    QVERIFY(ngPost.queuePausedByRestoration());
    QVERIFY(said.contains("The queue stays paused"));
    // Still paused: a single Post asks nothing, and says so.
    QPointer<PostingWidget> single = window->addNewQuickTab();
    single->addPath(make("single.bin"), 0);
    single->findChild<QPushButton *>("postButton")->click();
    modal.stop();
    QCOMPARE(asked, 1);
    QCOMPARE(queue->order().size(), 4);
    QVERIFY(log->toPlainText().contains("Added to the queue, which stays paused"));
    const auto shots = qEnvironmentVariable("NGPOST_TEST_SCREENSHOT_DIR");
    if (!shots.isEmpty() && QDir().mkpath(shots)) {
        window->resize(1100, 760);
        window->show();
        window->findChild<QTabWidget *>("postTabWidget")->setCurrentWidget(window->queueTab());
        QTest::qWait(200);
        QVERIFY(window->grab().save(shots + "/post-all-restored-after.png"));
    }
}

// A tab closed while its post information is open (its post ended, Auto
// Close Tabs on) leaves the dialog alone and changes nothing (review 81.3).
void TestMainWindow::a_tab_closed_while_its_post_info_is_open_is_left_alone()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    QPointer<PostingWidget> post = window->addNewQuickTab();
    auto *info = post->findChild<QCheckBox *>("postInfoCB");
    QVERIFY(info);
    info->setChecked(true);
    auto *edit = post->findChild<QPushButton *>("postInfoButton");
    QVERIFY(edit && edit->isEnabled());
    bool seen = false;
    QTimer modal;
    connect(&modal, &QTimer::timeout, window, [&post, &seen] {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog || qobject_cast<QMessageBox *>(dialog))
            return;
        seen = true;
        delete post.data();
        dialog->accept();
    });
    modal.start(5);
    edit->click();
    modal.stop();
    QVERIFY(seen);
    QVERIFY(post.isNull());
}

void TestMainWindow::stop_request_closes_a_posting_window_without_asking()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "20" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                      "[server]\nhost = 127.0.0.1\nport = %2\nssl = false\n"
                                      "connection = 1\n")
                                  .arg(root)
                                  .arg(mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    window->show();
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *post = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QFile source(root + "/source.bin");
    QVERIFY(source.open(QIODevice::WriteOnly));
    QVERIFY(source.resize(8 * 1024 * 1024));
    source.close();
    PostingJobOptions options;
    options.files = { QFileInfo(source) };
    options.inputPaths = { source.fileName() };
    options.nzbFilePath = root + "/stopped.nzb";
    options.grpList = { "alt.binaries.test" };
    options.from = "poster@example.invalid";
    options.articleSizeBytes = 4096;
    // A post of the historical engine, being sent.
    QPointer<PostingJob> job = new PostingJob(&ngPost, options, post);
    post->attachResumeJob(job, options.files, true);
    QVERIFY(ngPost.startPostingJob(job));
    QTRY_VERIFY_WITH_TIMEOUT(job && job->nbArticlesUploaded() > 0, 15000);

    bool asked = false;
    QTimer watch;
    connect(&watch, &QTimer::timeout, window, [&] {
        for (auto *widget : QApplication::topLevelWidgets())
            if (auto *box = qobject_cast<QMessageBox *>(widget)) {
                asked = true;
                box->done(QMessageBox::No);
            }
    });
    watch.start(5);
    ngPost.requestGracefulExit(); // what a stop signal does on the event loop
    QVERIFY(ngPost.isExiting());
    QVERIFY(window->close()); // what Qt does on quit() and at the end of a session
    watch.stop();
    QVERIFY(!asked);
    QVERIFY(!window->isVisible());
    QTRY_VERIFY_WITH_TIMEOUT(job.isNull(), 15000); // stopped as a "Yes" would have
}

void TestMainWindow::shutdown_waits_for_every_post()
{
    QFETCH(bool, submitAll);
    QFETCH(bool, autoClose);
    QFETCH(bool, startDefault);
    QFETCH(QString, resolveBlockers);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "40" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    const auto markerPath = root + "/shutdown-marker";
    QString error;
    auto *window = bootWindow(
        ngPost,
        QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                "AUTO_CLOSE_TABS = %2\nSHUTDOWN_CMD = \"%3\" --ngpost-test-shutdown \"%4\"\n"
                "[server]\nhost = 127.0.0.1\nport = %5\nssl = false\nconnection = 1\n")
            .arg(root,
                 autoClose ? "true" : "false",
                 QCoreApplication::applicationFilePath(),
                 markerPath)
            .arg(mock.port()),
        &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QList<QPointer<PostingWidget>> posts{ first };
    for (int i = 1; i < 5; ++i)
        posts << window->addNewQuickTab();
    for (int i = 0; i < posts.size(); ++i) {
        QFile file(root + QString("/source-%1.bin").arg(i));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(64000, 'a' + i));
        file.close();
        posts[i]->addPath(file.fileName(), 0);
    }
    QPointer<PostingWidget> started = posts[startDefault ? 0 : 4];
    // Empty tabs must not prevent shutdown once the five real posts finish.
    window->addNewQuickTab();
    bool confirmed = false;
    QTimer confirm;
    connect(&confirm, &QTimer::timeout, window, [&] {
        for (auto *widget : QApplication::topLevelWidgets())
            if (auto *question = qobject_cast<QMessageBox *>(widget)) {
                confirmed = true;
                question->done(QMessageBox::Yes);
            }
    });
    confirm.start(5);
    window->findChild<QComboBox *>("atEndCB")->setCurrentIndex(1);
    confirm.stop();
    QVERIFY(confirmed);

    if (submitAll)
        window->findChild<QPushButton *>("postAllTabsButton")->click();
    else
        started->postFiles(true);

    QTRY_VERIFY_WITH_TIMEOUT(!started
                                 || (autoClose ? started->previewFiles().isEmpty()
                                               : started->isPostingFinished()),
                             15000);
    QVERIFY2(!QFile::exists(markerPath), "Shutdown ran while posts remained queued or unstarted");
    if (!submitAll) {
        const QString blockedMessage =
            "Shutdown postponed: some posting tabs have not been submitted.";
        auto *log = window->findChild<QTextBrowser *>("logBrowser");
        QTRY_COMPARE(log->toPlainText().count(blockedMessage), 1);
        QList<QPointer<PostingWidget>> blockers;
        for (const auto &post : posts)
            if (post && post != started) {
                QVERIFY(post->canSubmit());
                blockers << post;
                emit post->submissionEligibilityChanged();
            }
        QTest::qWait(150);
        QVERIFY2(!QFile::exists(markerPath), "Shutdown ignored prepared tabs");
        QCOMPARE(log->toPlainText().count(blockedMessage), 1);
        if (resolveBlockers == "post") {
            window->findChild<QPushButton *>("postAllTabsButton")->click();
        } else {
            for (int i = 0; i < blockers.size(); ++i) {
                auto &post = blockers[i];
                const bool last = i == blockers.size() - 1;
                if (resolveBlockers == "close") {
                    emit tabs->tabBar()->tabCloseRequested(tabs->indexOf(post));
                    QVERIFY(post.isNull());
                } else {
                    auto *clear = post->findChild<QPushButton *>("clearFilesButton");
                    QVERIFY(clear);
                    if (last) {
                        // A transiently empty list must not trigger shutdown inside
                        // its mutation: re-add before the deferred check runs.
                        const auto source = post->previewFiles().first().filePath();
                        clear->click();
                        post->addPath(source, 0);
                        QTest::qWait(150);
                        QVERIFY(!QFile::exists(markerPath));
                        QCOMPARE(log->toPlainText().count(blockedMessage), 1);
                    }
                    clear->click();
                    QVERIFY(post->previewFiles().isEmpty());
                }
                if (!last) {
                    QTest::qWait(50);
                    QVERIFY(!QFile::exists(markerPath));
                    QCOMPARE(log->toPlainText().count(blockedMessage), 1);
                }
            }
        }
    }
    const auto readMarker = [&] {
        QFile marker(markerPath);
        return marker.open(QIODevice::ReadOnly) ? marker.readAll() : QByteArray();
    };
    // Wait for the content, not for the child to have merely opened the file.
    // No explicit maybeFinishApplication() here: UI changes must wake it up.
    QTRY_COMPARE_WITH_TIMEOUT(readMarker(), QByteArray("shutdown\n"), 20000);
    QCOMPARE(mock.receivedArticles().size(), resolveBlockers == "post" ? 5 : 1);
    for (const auto &post : posts)
        QVERIFY(!post || post->isPostingFinished() || post->previewFiles().isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.shutdownInProgressForTest(), 15000);
    QCOMPARE(ngPost.shutdownStartCountForTest(), 1);
    // Count launches directly after the first process has exited. A second
    // launch is observable even before the child starts or writes anything.
    for (int i = 0; i < 3; ++i) {
        ngPost.maybeFinishApplication();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        QCOMPARE(ngPost.shutdownStartCountForTest(), 1);
    }
    QCOMPARE(readMarker(), QByteArray("shutdown\n"));
}

namespace
{
bool armTestShutdown(MainWindow *window)
{
    bool confirmed = false;
    QTimer confirm;
    QObject::connect(&confirm, &QTimer::timeout, window, [&] {
        for (auto *widget : QApplication::topLevelWidgets())
            if (auto *question = qobject_cast<QMessageBox *>(widget)) {
                confirmed = true;
                question->done(QMessageBox::Yes);
            }
    });
    confirm.start(5);
    window->findChild<QComboBox *>("atEndCB")->setCurrentIndex(1);
    return confirmed;
}

QString shutdownTestConfig(const QString &root, quint16 port)
{
    return QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                   "SHUTDOWN_CMD = \"%2\" --ngpost-test-shutdown \"%1/shutdown-marker\"\n"
                   "[server]\nhost = 127.0.0.1\nport = %3\nssl = false\nconnection = 1\n")
        .arg(root, QCoreApplication::applicationFilePath())
        .arg(port);
}

bool addShutdownTestFile(PostingWidget *post, const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    file.write(QByteArray(64000, 'a'));
    file.close();
    post->addPath(path, 0);
    return true;
}
}

void TestMainWindow::shutdown_requires_new_completed_post_data()
{
    QTest::addColumn<bool>("withHistory");
    QTest::addColumn<bool>("startDefault");
    QTest::addColumn<bool>("rearm");
    QTest::newRow("nothing ever posted") << false << true << false;
    QTest::newRow("clear finished default tab") << true << true << false;
    QTest::newRow("close old finished tab") << true << false << false;
    QTest::newRow("rearm after deferred completion") << true << true << true;
}

void TestMainWindow::shutdown_requires_new_completed_post()
{
    QFETCH(bool, withHistory);
    QFETCH(bool, startDefault);
    QFETCH(bool, rearm);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "40" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost, shutdownTestConfig(root, mock.port()), &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QPointer<PostingWidget> defaultPost = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QPointer<PostingWidget> other = window->addNewQuickTab();
    QPointer<PostingWidget> completed = startDefault ? defaultPost : other;
    QPointer<PostingWidget> blocker = startDefault ? other : defaultPost;
    if (withHistory) {
        QVERIFY(addShutdownTestFile(completed, root + "/old.bin"));
        if (rearm) {
            QVERIFY(addShutdownTestFile(blocker, root + "/blocker.bin"));
            QVERIFY(armTestShutdown(window));
        }
        completed->postFiles(true);
        // The queue engine: a post sent goes with its tab (lot C7a.6).
        QTRY_VERIFY_WITH_TIMEOUT(completed.isNull() || completed->isPostingFinished(), 15000);
        QCOMPARE(mock.receivedArticles().size(), 1);
        if (rearm) {
            QTRY_VERIFY(window->findChild<QTextBrowser *>("logBrowser")
                            ->toPlainText()
                            .contains("Shutdown postponed:"));
            window->findChild<QComboBox *>("atEndCB")->setCurrentIndex(0);
        }
    }
    QVERIFY(armTestShutdown(window));
    // The queue engine put a new draft in the place of a default tab sent.
    defaultPost = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    // Finish-check signals from old tabs must never grant shutdown eligibility.
    defaultPost->findChild<QPushButton *>("clearFilesButton")->click();
    if (other)
        emit tabs->tabBar()->tabCloseRequested(tabs->indexOf(other));
    QVERIFY(other.isNull());
    QVERIFY(addShutdownTestFile(defaultPost, root + "/temporary.bin"));
    defaultPost->findChild<QPushButton *>("clearFilesButton")->click();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    ngPost.maybeFinishApplication();
    QCOMPARE(ngPost.shutdownStartCountForTest(), 0);
    QVERIFY(!QFile::exists(root + "/shutdown-marker"));

    // The same armed request becomes eligible after a genuinely new transfer.
    QVERIFY(addShutdownTestFile(defaultPost, root + "/new.bin"));
    defaultPost->postFiles(true);
    QTRY_COMPARE_WITH_TIMEOUT(ngPost.shutdownStartCountForTest(), 1, 15000);
    QCOMPARE(window->findChild<QComboBox *>("atEndCB")->currentIndex(), 0); // asked once
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.shutdownInProgressForTest(), 15000);
    QCOMPARE(mock.receivedArticles().size(), withHistory ? 2 : 1);
}

void TestMainWindow::shutdown_waits_during_vpn_confirmation_data()
{
    QTest::addColumn<bool>("proceed");
    QTest::newRow("continue") << true;
    QTest::newRow("cancel") << false;
}

void TestMainWindow::shutdown_waits_during_vpn_confirmation()
{
    QFETCH(bool, proceed);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "40" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost, shutdownTestConfig(root, mock.port()), &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QPointer<PostingWidget> first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    auto *last = window->addNewQuickTab();
    QVERIFY(addShutdownTestFile(first, root + "/first.bin"));
    QVERIFY(addShutdownTestFile(last, root + "/last.bin"));
    QVERIFY(armTestShutdown(window));
    first->postFiles(true);
    QTRY_VERIFY_WITH_TIMEOUT(postingFinished(first), 15000);
    QCOMPARE(ngPost.shutdownStartCountForTest(), 0);
    // Fake only detection of installed prerequisites; no helper is executed.
    auto *vpn = ngPost.vpnManager();
    vpn->setHelperInstalledForTest(true);
    vpn->setAutoConnect(true);
    QVERIFY(vpn->shouldConfirmMasterSwitchWithoutProfile());
    bool sawDialog = false;
    bool blocked = false;
    QTimer respond;
    connect(&respond, &QTimer::timeout, window, [&] {
        for (auto *widget : QApplication::topLevelWidgets()) {
            auto *question = qobject_cast<QMessageBox *>(widget);
            // macOS ignores QMessageBox titles: recognise the box by its text.
            if (!question || !question->text().startsWith("VPN is enabled globally"))
                continue;
            respond.stop();
            sawDialog = true;
            // Run the real queued checks while the confirmation is open.
            QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
            ngPost.maybeFinishApplication();
            blocked = ngPost.shutdownStartCountForTest() == 0;
            for (auto *button : question->buttons())
                if (question->buttonRole(button)
                    == (proceed ? QMessageBox::AcceptRole : QMessageBox::RejectRole)) {
                    button->click();
                    return;
                }
        }
    });
    respond.start(5);
    last->postFiles(true);
    respond.stop();
    QVERIFY(sawDialog);
    QVERIFY2(blocked, "Shutdown started inside the VPN confirmation");
    if (!proceed) {
        QVERIFY(last->canSubmit());
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        ngPost.maybeFinishApplication();
        QCOMPARE(ngPost.shutdownStartCountForTest(), 0);
        last->findChild<QPushButton *>("clearFilesButton")->click();
    }
    QTRY_COMPARE_WITH_TIMEOUT(ngPost.shutdownStartCountForTest(), 1, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.shutdownInProgressForTest(), 15000);
    QCOMPARE(mock.receivedArticles().size(), proceed ? 2 : 1);
}

void TestMainWindow::shutdown_waits_for_posts_added_after_completion()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "40" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost, shutdownTestConfig(root, mock.port()), &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QPointer<PostingWidget> first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QPointer<PostingWidget> second = window->addNewQuickTab();
    QVERIFY(addShutdownTestFile(first, root + "/first.bin"));
    QVERIFY(addShutdownTestFile(second, root + "/second.bin"));
    QVERIFY(armTestShutdown(window));
    first->postFiles(true);
    QTRY_VERIFY_WITH_TIMEOUT(postingFinished(first), 15000);
    QCOMPARE(ngPost.shutdownStartCountForTest(), 0);
    // Completion is latched, but the queue is never snapshotted at arming.
    QPointer<PostingWidget> late = window->addNewQuickTab();
    QVERIFY(addShutdownTestFile(late, root + "/late.bin"));
    second->postFiles(true);
    QTRY_VERIFY_WITH_TIMEOUT(postingFinished(second), 15000);
    QCOMPARE(ngPost.shutdownStartCountForTest(), 0);
    QVERIFY(late->canSubmit());
    // A further job is submitted while this last transfer is still active.
    late->postFiles(true);
    QPointer<PostingWidget> queued = window->addNewQuickTab();
    QVERIFY(addShutdownTestFile(queued, root + "/queued.bin"));
    queued->postFiles(true);
    QCOMPARE(ngPost.shutdownStartCountForTest(), 0);
    QTRY_COMPARE_WITH_TIMEOUT(ngPost.shutdownStartCountForTest(), 1, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.shutdownInProgressForTest(), 15000);
    QVERIFY(postingFinished(late));
    QVERIFY(postingFinished(queued));
    QCOMPARE(mock.receivedArticles().size(), 4);
}

void TestMainWindow::shutdown_requires_an_actual_transfer()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(
        ngPost,
        QString("TMP_DIR = %1\nRAR_SOURCE = custom\nRAR_PATH = %1/missing-rar\n").arg(root)
            + shutdownTestConfig(root, mock.port()),
        &error);
    QVERIFY2(window, qPrintable(error));
    auto *post = qobject_cast<PostingWidget *>(
        window->findChild<QTabWidget *>("postTabWidget")->widget(quickAt()));
    QVERIFY(addShutdownTestFile(post, root + "/failed.bin"));
    QVERIFY(armTestShutdown(window));
    post->findChild<QCheckBox *>("compressCB")->setChecked(true);
    post->postFiles(true);
    if (queueTabs()) {
        // The queue engine keeps it blocked (lot F5); taken out, it is over.
        queue::PostQueue *queue = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((queue = ngPost.postQueue()) && queue->order().size() == 1
                                     && queue->find(queue->order().first())->blocked.isBlocked(),
                                 15000);
        QVERIFY(queue->remove(queue->order(), queue::RemovePolicy::Default, queue->view()).ok());
    }
    QTRY_VERIFY_WITH_TIMEOUT(post->isPostingFinished(), 15000);
    QCOMPARE(mock.receivedArticles().size(), 0);
    post->findChild<QPushButton *>("clearFilesButton")->click();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    ngPost.maybeFinishApplication();
    QCOMPARE(ngPost.shutdownStartCountForTest(), 0);
    const QString waiting = "Shutdown postponed: waiting for a completed post";
    auto *log = window->findChild<QTextBrowser *>("logBrowser");
    QTRY_COMPARE(log->toPlainText().count(waiting), 1);
    ngPost.maybeFinishApplication();
    QCOMPARE(log->toPlainText().count(waiting), 1);
    // A failure does not disarm the request: a later real post can satisfy it.
    post->findChild<QCheckBox *>("compressCB")->setChecked(false);
    QVERIFY(addShutdownTestFile(post, root + "/posted.bin"));
    post->postFiles(true);
    QTRY_COMPARE_WITH_TIMEOUT(ngPost.shutdownStartCountForTest(), 1, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.shutdownInProgressForTest(), 15000);
    QCOMPARE(mock.receivedArticles().size(), 1);
}

void TestMainWindow::shutdown_handles_terminal_connection_loss_data()
{
    QTest::addColumn<bool>("autoResume");
    QTest::addColumn<bool>("preparedPost");
    QTest::newRow("lost connections, queue empty") << false << false;
    QTest::newRow("lost connections, another post prepared") << false << true;
    QTest::newRow("automatic reconnection still pending") << true << false;
}

void TestMainWindow::shutdown_handles_terminal_connection_loss()
{
    QFETCH(bool, autoResume);
    QFETCH(bool, preparedPost);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "30" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("NO_RESUME_AUTO = %1\n").arg(autoResume ? "false" : "true")
                                  + shutdownTestConfig(root, mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *prepared = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    if (preparedPost)
        QVERIFY(addShutdownTestFile(prepared, root + "/later.bin"));
    QFile file(root + "/large.bin");
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.resize(8 * 1024 * 1024));
    file.close();
    PostingJobOptions options;
    options.files = { QFileInfo(file) };
    options.inputPaths = { file.fileName() };
    options.nzbFilePath = root + "/large.nzb";
    options.grpList = { "alt.binaries.test" };
    options.from = "poster@example.invalid";
    options.articleSizeBytes = 4096;
    QPointer<PostingJob> job = new PostingJob(&ngPost, options);
    QSignalSpy lostConnections(job, &PostingJob::noMoreConnection);
    bool incomplete = false;
    bool transferred = false;
    connect(job, &PostingJob::noMoreConnection, window, [&] {
        incomplete = !job->hasPostFinished();
        transferred = job->nbArticlesUploaded() > job->nbArticlesFailed();
    }, Qt::DirectConnection);
    QVERIFY(armTestShutdown(window));
    QVERIFY(ngPost.startPostingJob(job));
    QTRY_VERIFY_WITH_TIMEOUT(job && job->nbArticlesUploaded() > job->nbArticlesFailed(), 15000);
    QVERIFY(!job->hasPostFinished());
    mock.stop(); // cut the actual transport after at least one confirmed article
    if (autoResume) {
        QTRY_VERIFY_WITH_TIMEOUT(job && job->isPaused(), 15000);
        QCOMPARE(job->pauseReason(), PostingJob::PauseReason::ConnectionBackoff);
        QCOMPARE(lostConnections.count(), 0);
        ngPost.maybeFinishApplication();
        QCOMPARE(ngPost.shutdownStartCountForTest(), 0);
        // Stopping the paused job preserves it for resume; it does not authorize shutdown.
        job->onStopPosting();
        QTRY_VERIFY_WITH_TIMEOUT(job.isNull(), 15000);
        ngPost.maybeFinishApplication();
        QCOMPARE(ngPost.shutdownStartCountForTest(), 0);
        return;
    } else {
        QTRY_COMPARE_WITH_TIMEOUT(lostConnections.count(), 1, 15000);
        QVERIFY(incomplete);
        QVERIFY(transferred);
    }
    if (preparedPost) {
        QTRY_VERIFY_WITH_TIMEOUT(job.isNull(), 15000);
        ngPost.maybeFinishApplication();
        QCOMPARE(ngPost.shutdownStartCountForTest(), 0);
        QVERIFY(prepared->canSubmit());
        prepared->findChild<QPushButton *>("clearFilesButton")->click();
    }
    QTRY_COMPARE_WITH_TIMEOUT(ngPost.shutdownStartCountForTest(), 1, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.shutdownInProgressForTest(), 15000);
    QVERIFY(!mock.receivedArticles().isEmpty());
}

void TestMainWindow::shutdown_ignores_completion_queued_before_arming_data()
{
    QTest::addColumn<bool>("previouslyArmed");
    QTest::newRow("arm after actual finish, before queued notification") << false;
    QTest::newRow("rearm after actual finish, before queued notification") << true;
}

void TestMainWindow::shutdown_ignores_completion_queued_before_arming()
{
    QFETCH(bool, previouslyArmed);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost, shutdownTestConfig(root, mock.port()), &error);
    QVERIFY2(window, qPrintable(error));
    QFile file(root + "/source.bin");
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("payload");
    file.close();
    PostingJobOptions options;
    options.files = { QFileInfo(file) };
    options.inputPaths = { file.fileName() };
    options.nzbFilePath = root + "/old.nzb";
    options.grpList = { "alt.binaries.test" };
    options.from = "poster@example.invalid";
    QPointer<PostingJob> old = new PostingJob(&ngPost, options);
    bool armedAfterFinish = false;
    connect(old, &PostingJob::postingFinished, window, [&] {
        // Direct delivery runs after _finishPosting but before NgPost's queued
        // completion handler. No timestamps or artificial delays are involved.
        ngPost.setShutdownWhenDone(false);
        ngPost.setShutdownWhenDone(true);
        armedAfterFinish = true;
    }, Qt::DirectConnection);
    if (previouslyArmed)
        QVERIFY(armTestShutdown(window));
    QVERIFY(ngPost.startPostingJob(old));
    QTRY_VERIFY_WITH_TIMEOUT(old.isNull(), 15000);
    QVERIFY(armedAfterFinish);
    ngPost.maybeFinishApplication();
    QCOMPARE(ngPost.shutdownStartCountForTest(), 0);
    options.nzbFilePath = root + "/new.nzb";
    QVERIFY(ngPost.startPostingJob(new PostingJob(&ngPost, options)));
    QTRY_COMPARE_WITH_TIMEOUT(ngPost.shutdownStartCountForTest(), 1, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.shutdownInProgressForTest(), 15000);
    QCOMPARE(mock.receivedArticles().size(), 2);
}

void TestMainWindow::shutdown_ignores_requested_cancellation_data()
{
    QTest::addColumn<QString>("stopAction");
    QTest::addColumn<bool>("previousCompletion");
    for (const auto &action :
         { "button", "monitoring", "vpn", "all", "completion", "close", "close_completion" }) {
        QTest::newRow(action) << QString(action) << false;
        QTest::newRow(qPrintable(QString("previous completion, %1").arg(action)))
            << QString(action) << true;
    }
}

void TestMainWindow::shutdown_ignores_requested_cancellation()
{
    QFETCH(QString, stopAction);
    QFETCH(bool, previousCompletion);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "20" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost, shutdownTestConfig(root, mock.port()), &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *post = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QFile source(root + "/source.bin");
    QVERIFY(source.open(QIODevice::WriteOnly));
    QVERIFY(source.resize(stopAction.endsWith("completion") ? 4096 : 8 * 1024 * 1024));
    source.close();
    PostingJobOptions options;
    options.files = { QFileInfo(source) };
    options.inputPaths = { source.fileName() };
    options.nzbFilePath = root + "/stopped.nzb";
    options.grpList = { "alt.binaries.test" };
    options.from = "poster@example.invalid";
    options.articleSizeBytes = 4096;
    const bool monitoring = stopAction == "monitoring";
    QVERIFY(armTestShutdown(window));
    if (previousCompletion) {
        // A finishes while B is still prepared, granting shutdown eligibility.
        post->addPath(source.fileName(), 0);
        QPointer<PostingWidget> first = window->addNewQuickTab();
        QVERIFY(addShutdownTestFile(first, root + "/first.bin"));
        first->postFiles(true);
        QTRY_VERIFY_WITH_TIMEOUT(postingFinished(first), 15000);
        QCOMPARE(ngPost.shutdownStartCountForTest(), 0);
        post->findChild<QPushButton *>("clearFilesButton")->click();
    }
    QPointer<PostingJob> job = new PostingJob(&ngPost, options, monitoring ? nullptr : post);
    if (!monitoring)
        post->attachResumeJob(job, options.files, true);
    bool canceledOnCompletion = false;
    if (stopAction == "completion") {
        connect(job, &PostingJob::filePosted, window, [&] {
            // onNntpFilePosted will finish naturally as soon as this returns,
            // before the queued stop handler can run. Record intent at click time.
            post->findChild<QPushButton *>("postButton")->click();
            canceledOnCompletion = true;
        }, Qt::DirectConnection);
    }
    QVERIFY(ngPost.startPostingJob(job));
    if (stopAction != "completion") {
        if (stopAction != "close_completion") {
            QTRY_VERIFY_WITH_TIMEOUT(job && job->nbArticlesUploaded() > job->nbArticlesFailed(),
                                     15000);
            QVERIFY(!job->hasPostFinished());
        }
        if (stopAction == "button") {
            post->findChild<QPushButton *>("postButton")->click();
        } else if (monitoring) {
            // Called by the confirmed Stop Monitoring action.
            ngPost.closeAllMonitoringJobs();
        } else if (stopAction.startsWith("close")) {
            bool confirmed = false;
            bool blocked = false;
            QElapsedTimer deadline;
            deadline.start();
            QTimer confirm;
            connect(&confirm, &QTimer::timeout, window, [&] {
                for (auto *widget : QApplication::topLevelWidgets()) {
                    auto *box = qobject_cast<QMessageBox *>(widget);
                    if (box && box->text().startsWith("ngPost is currently posting.")) {
                        if (stopAction == "close_completion" && job && deadline.elapsed() < 15000)
                            continue;
                        ngPost.maybeFinishApplication();
                        blocked = ngPost.shutdownStartCountForTest() == 0;
                        confirmed = true;
                        box->done(QMessageBox::Yes);
                    }
                }
            });
            confirm.start(5);
            window->close();
            QVERIFY(confirmed);
            QVERIFY(blocked);
            if (stopAction == "close_completion")
                QVERIFY(job.isNull());
        } else if (stopAction == "all") {
            ngPost.closeAllPostingJobs();
        } else {
            job->pause(PostingJob::PauseReason::VpnRecovery);
            bool chosePreserve = false;
            QTimer choose;
            connect(&choose, &QTimer::timeout, window, [&] {
                for (auto *widget : QApplication::topLevelWidgets()) {
                    auto *box = qobject_cast<QMessageBox *>(widget);
                    if (!box || !box->text().startsWith("The posting job is paused"))
                        continue;
                    for (auto *button : box->buttons())
                        if (box->buttonRole(button) == QMessageBox::RejectRole) {
                            chosePreserve = true;
                            button->click();
                            return;
                        }
                }
            });
            choose.start(5);
            emit ngPost.vpnManager()->recoveryExhausted(VpnManager::FailureKind::TunnelLost);
            choose.stop();
            QVERIFY(chosePreserve);
        }
    }
    QTRY_VERIFY_WITH_TIMEOUT(job.isNull(), 15000);
    QCOMPARE(canceledOnCompletion, stopAction == "completion");
    ngPost.maybeFinishApplication();
    QCOMPARE(ngPost.shutdownStartCountForTest(), 0);
    QVERIFY(!mock.receivedArticles().isEmpty());
    // Cleaning the canceled tab must not accidentally turn its earlier data
    // transfer into an authorization to shut down.
    post->findChild<QPushButton *>("clearFilesButton")->click();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    ngPost.maybeFinishApplication();
    QCOMPARE(ngPost.shutdownStartCountForTest(), 0);
    QVERIFY(!QFile::exists(root + "/shutdown-marker"));
    // A later, normally completed post can still fulfill the armed request.
    QVERIFY(addShutdownTestFile(post, root + "/next.bin"));
    post->postFiles(true);
    QTRY_COMPARE_WITH_TIMEOUT(ngPost.shutdownStartCountForTest(), 1, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.shutdownInProgressForTest(), 15000);
}

void TestMainWindow::shutdown_test_command_must_match()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    const QString expected = QString("\"%1\" --ngpost-test-shutdown \"%2/shutdown-marker\"")
                                 .arg(QCoreApplication::applicationFilePath(), sandbox.rootPath());
    QVERIFY(!ngPost.allowShutdownCommandForTest(expected));
    QVERIFY(!ngPost.allowShutdownCommandForTest(QString()));
}

void TestMainWindow::shutdown_waits_during_input_dialogs_data()
{
    QTest::addColumn<QString>("dialogKind");
    QTest::addColumn<bool>("selectInput");
    QTest::newRow("history resume, cancel") << QString("history") << false;
    QTest::newRow("resume center, cancel") << QString("resume") << false;
    QTest::newRow("select files, cancel") << QString("files") << false;
    QTest::newRow("select files, accept") << QString("files") << true;
    QTest::newRow("select folder, cancel") << QString("folder") << false;
    QTest::newRow("select folder, accept") << QString("folder") << true;
}

void TestMainWindow::shutdown_waits_during_input_dialogs()
{
    QFETCH(QString, dialogKind);
    QFETCH(bool, selectInput);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "40" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost, shutdownTestConfig(root, mock.port()), &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QPointer<PostingWidget> first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    auto *empty = window->addNewQuickTab();
    QVERIFY(addShutdownTestFile(first, root + "/first.bin"));
    QVERIFY(QDir().mkpath(root + "/input"));
    QFile input(root + "/input/next.bin");
    QVERIFY(input.open(QIODevice::WriteOnly));
    QCOMPARE(input.write(QByteArray(64000, 'b')), qint64(64000));
    input.close();
    QVERIFY(armTestShutdown(window));
    bool sawDialog = false;
    bool blocked = false;
    QTimer answer;
    connect(&answer, &QTimer::timeout, window, [&] {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog || !postingFinished(first))
            return;
        answer.stop();
        sawDialog = true;
        // A real post finished in the nested event loop. Neither a queued
        // recheck nor a direct check may start shutdown before the answer.
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        ngPost.maybeFinishApplication();
        blocked = ngPost.shutdownStartCountForTest() == 0;
        if (auto *files = qobject_cast<QFileDialog *>(dialog)) {
            if (selectInput) {
                // selectFile() does not update the line edit of an already
                // visible dialog on every Qt platform. Enter the path as a user would.
                auto *name = files->findChild<QLineEdit *>("fileNameEdit");
                if (name) {
                    name->setText(dialogKind == "folder" ? root + "/input" : input.fileName());
                    QMetaObject::invokeMethod(files, "accept", Qt::DirectConnection);
                } else
                    files->reject();
            } else
                files->reject();
        } else
            dialog->done(QMessageBox::No);
    });
    // Bound failures: a missed completion must fail instead of hanging CI. A
    // Windows runner once got here with sawDialog false: say which half was
    // missing, the dialog or the end of the post behind it.
    QTimer timeout;
    QString timedOut;
    timeout.setSingleShot(true);
    connect(&timeout, &QTimer::timeout, window, [&] {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        timedOut = QString("timed out: modal dialog %1, first post finished %2, posting %3")
                       .arg(dialog ? dialog->metaObject()->className() : "none")
                       .arg(postingFinished(first))
                       .arg(first && first->isPosting());
        if (dialog)
            dialog->reject();
    });
    answer.start(5);
    timeout.start(30000);
    first->postFiles(true);
    if (dialogKind == "history")
        QVERIFY(!window->resumePostForTest(1));
    else if (dialogKind == "resume") {
        auto *table = window->resumeTableForTest();
        const QSignalBlocker selectionSignals(table);
        table->setRowCount(1);
        auto *item = new QTableWidgetItem("test resume");
        item->setData(Qt::UserRole, 1);
        table->setItem(0, 0, item);
        table->selectRow(0);
        QVERIFY(QMetaObject::invokeMethod(window, "_onResumePost", Qt::DirectConnection));
    } else
        QVERIFY(QMetaObject::invokeMethod(empty,
                                          dialogKind == "files" ? "onSelectFilesClicked"
                                                                : "onSelectFolderClicked",
                                          Qt::DirectConnection));
    answer.stop();
    timeout.stop();
    QVERIFY2(sawDialog,
             qPrintable(timedOut.isEmpty() ? QString("the dialog closed unanswered") : timedOut));
    QVERIFY2(blocked, "Shutdown started while waiting for user input");
    if (selectInput) {
        QVERIFY(empty->canSubmit());
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        ngPost.maybeFinishApplication();
        QCOMPARE(ngPost.shutdownStartCountForTest(), 0);
        if (dialogKind == "folder")
            // A folder requires compression. Clearing it resolves the blocker
            // without relying on an installed archiver in this dialog test.
            empty->findChild<QPushButton *>("clearFilesButton")->click();
        else
            empty->postFiles(true);
    }
    QTRY_COMPARE_WITH_TIMEOUT(ngPost.shutdownStartCountForTest(), 1, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.shutdownInProgressForTest(), 15000);
    QCOMPARE(mock.receivedArticles().size(), selectInput && dialogKind == "files" ? 2 : 1);
}

void TestMainWindow::shutdown_waits_during_post_all_overwrite_data()
{
    QTest::addColumn<bool>("overwrite");
    QTest::newRow("overwrite") << true;
    QTest::newRow("keep existing nzb") << false;
}

void TestMainWindow::shutdown_waits_during_post_all_overwrite()
{
    QFETCH(bool, overwrite);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "40" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost, shutdownTestConfig(root, mock.port()), &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QPointer<PostingWidget> running = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    auto *prepared = window->addNewQuickTab();
    QVERIFY(addShutdownTestFile(running, root + "/running.bin"));
    QVERIFY(addShutdownTestFile(prepared, root + "/prepared.bin"));
    const auto nzbPath = prepared->findChild<QLineEdit *>("nzbFileEdit")->text();
    QFile existing(nzbPath.endsWith(".nzb") ? nzbPath : nzbPath + ".nzb");
    QVERIFY(existing.open(QIODevice::WriteOnly));
    existing.write("original nzb");
    existing.close();
    QVERIFY(armTestShutdown(window));
    running->postFiles(true);

    bool askedWhileRunning = false;
    bool blocked = false;
    QElapsedTimer waited;
    QTimer answer;
    connect(&answer, &QTimer::timeout, window, [&] {
        for (auto *widget : QApplication::topLevelWidgets()) {
            auto *question = qobject_cast<QMessageBox *>(widget);
            if (!question || !question->text().contains("already exists"))
                continue;
            if (!waited.isValid()) {
                waited.start();
                askedWhileRunning = !postingFinished(running);
            }
            // Let the running post end inside the question's own event loop.
            if (!postingFinished(running) && waited.elapsed() < 15000)
                return;
            QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
            ngPost.maybeFinishApplication();
            blocked = postingFinished(running) && ngPost.shutdownStartCountForTest() == 0;
            answer.stop();
            question->done(overwrite ? QMessageBox::Yes : QMessageBox::No);
            return;
        }
    });
    answer.start(5);
    window->findChild<QPushButton *>("postAllTabsButton")->click();
    answer.stop();
    QVERIFY(askedWhileRunning);
    QVERIFY2(blocked, "Shutdown started while Post All was asking about an existing nzb");
    if (!overwrite) {
        QVERIFY(prepared->canSubmit());
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        ngPost.maybeFinishApplication();
        QCOMPARE(ngPost.shutdownStartCountForTest(), 0);
        prepared->findChild<QPushButton *>("clearFilesButton")->click();
    }
    QTRY_COMPARE_WITH_TIMEOUT(ngPost.shutdownStartCountForTest(), 1, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.shutdownInProgressForTest(), 15000);
    QCOMPARE(mock.receivedArticles().size(), overwrite ? 2 : 1);
}

void TestMainWindow::shutdown_rechecks_are_coalesced_and_only_when_armed()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost, shutdownTestConfig(root, mock.port()), &error);
    QVERIFY2(window, qPrintable(error));
    auto *post = qobject_cast<PostingWidget *>(
        window->findChild<QTabWidget *>("postTabWidget")->widget(quickAt()));
    const auto addBurst = [&](const QString &prefix) {
        for (int i = 0; i < 50; ++i)
            if (!addShutdownTestFile(post, root + QString("/%1-%2.bin").arg(prefix).arg(i)))
                return false;
        return true;
    };

    QVERIFY(addBurst("idle"));
    post->findChild<QPushButton *>("clearFilesButton")->click();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    QCOMPARE(ngPost.shutdownRecheckCountForTest(), 0);

    QVERIFY(armTestShutdown(window));
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    const int armed = ngPost.shutdownRecheckCountForTest();
    QVERIFY(addBurst("armed"));
    post->findChild<QPushButton *>("clearFilesButton")->click();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    QCOMPARE(ngPost.shutdownRecheckCountForTest(), armed + 1);
    QCOMPARE(ngPost.shutdownStartCountForTest(), 0);
}

void TestMainWindow::global_post_controls_pause_resume_and_cancel_data()
{
    QTest::addColumn<bool>("dark");
    QTest::newRow("dark") << true;
    QTest::newRow("light") << false;
}

void TestMainWindow::global_post_controls_pause_resume_and_cancel()
{
    QFETCH(bool, dark);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "100" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    auto *window = bootWindow(
        ngPost,
        QString("GROUPS = alt.binaries.test\nthread = 1\nTMP_DIR = %1\nnzbPath = "
                "%1\n[server]\nhost = 127.0.0.1\nport = %2\nssl = false\nconnection = 1\n")
            .arg(sandbox.rootPath())
            .arg(mock.port()),
        &err);
    QVERIFY2(window, qPrintable(err));
    window->applyUiTheme(dark ? "dark" : "light");
    const auto systemLook = qScopeGuard([window] { window->applyUiTheme("auto"); });
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *all = window->findChild<QPushButton *>("postAllTabsButton");
    auto *pause = window->findChild<QPushButton *>("pauseButton");
    auto *stop = window->findChild<QPushButton *>("stopAllTabsButton");
    QVERIFY(all && pause && stop);
    QVERIFY(!pause->isEnabled());
    QVERIFY(!stop->isEnabled());
    QVERIFY(!all->icon().isNull());
    QVERIFY(!stop->icon().isNull());
    QCOMPARE(pause->iconSize(), all->iconSize());
    QCOMPARE(stop->iconSize(), all->iconSize());
    QCOMPARE(pause->sizeHint(), stop->sizeHint());
    QCOMPARE(stop->icon().pixmap(stop->iconSize()).toImage(),
             queueicons::inkIcon(queueicons::Glyph::Stop).pixmap(stop->iconSize()).toImage());
    auto *first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    auto *second = window->addNewQuickTab();
    auto *third = window->addNewQuickTab();
    auto *empty = window->addNewQuickTab();
    const QList<PostingWidget *> posts{ first, second, third };
    for (int i = 0; i < posts.size(); ++i) {
        QCOMPARE(posts[i]->findChild<QPushButton *>("postButton")->text(), QString("Post"));
        const QString path = sandbox.rootPath() + QString("/global%1.bin").arg(i);
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write(QByteArray(4000000, 'a' + i)), qint64(4000000));
        f.close();
        posts[i]->addPath(path, 0);
    }
    all->click();
    QVERIFY(pause->isEnabled());
    QVERIFY(stop->isEnabled());
    for (auto *post : posts)
        QVERIFY(openQueuedTab(window, post)); // the queue engine: their tabs left the bar
    tabs->setCurrentWidget(first);            // in sight in a fuller bar
    // The queue engine starts the transfer at the next turn of the event loop.
    QTRY_COMPARE(tabs->tabBar()->tabTextColor(tabs->indexOf(first)),
                 dark ? QColor(0x4c, 0xff, 0x4c) : QColor(Qt::darkGreen));
    // Antialiased, a thin glyph may hold no pixel of the very colour.
    const auto isClose = [](const QColor &a, const QColor &b) {
        return qAbs(a.red() - b.red()) < 32 && qAbs(a.green() - b.green()) < 32
            && qAbs(a.blue() - b.blue()) < 32;
    };
    const auto textIsRendered = [tabs, first, isClose](QColor color) {
        const QImage image = tabs->tabBar()->grab().toImage();
        const QRect area = tabs->tabBar()->tabRect(tabs->indexOf(first)).intersected(image.rect());
        for (int y = area.top(); y <= area.bottom(); ++y)
            for (int x = area.left(); x <= area.right(); ++x)
                if (isClose(image.pixelColor(x, y), color))
                    return true;
        return false;
    };
    QVERIFY(textIsRendered(dark ? QColor(0x4c, 0xff, 0x4c) : QColor(Qt::darkGreen)));

    pause->click();
    QVERIFY(ngPost.isPaused());
    QCOMPARE(pause->toolTip(), QString("Resume the posts"));
    QCOMPARE(pause->icon().pixmap(pause->iconSize()).toImage(),
             queueicons::inkIcon(queueicons::Glyph::Play).pixmap(pause->iconSize()).toImage());
    QVERIFY(textIsRendered(dark ? QColor(Qt::yellow) : QColor(160, 110, 0)));
    for (auto *post : posts)
        QCOMPARE(tabs->tabBar()->tabTextColor(tabs->indexOf(post)),
                 dark ? QColor(Qt::yellow) : QColor(160, 110, 0));
    QCOMPARE(tabs->tabBar()->tabTextColor(tabs->indexOf(empty)),
             window->palette().color(QPalette::WindowText));
    // Finishing the active tab while globally paused must leave the queue held.
    first->findChild<QPushButton *>("postButton")->click();
    QTRY_VERIFY_WITH_TIMEOUT(first->isPostingFinished() && !ngPost.isPosting(), 10000);
    QVERIFY(ngPost.hasPostingJobs());
    QVERIFY(pause->isEnabled());
    QVERIFY(stop->isEnabled());
    QVERIFY(second->isPosting());
    // Only what the stopped post had on its way may land: then nothing more
    // while the queue is held.
    QTest::qWait(500);
    const qsizetype held = mock.receivedArticles().size();
    QTest::qWait(500);
    QCOMPARE(mock.receivedArticles().size(), held);
    pause->click();
    QVERIFY(!ngPost.isPaused());
    QVERIFY(ngPost.isPosting());
    QCOMPARE(pause->toolTip(), QString("Pause the posts"));
    QCOMPARE(pause->icon().pixmap(pause->iconSize()).toImage(),
             queueicons::inkIcon(queueicons::Glyph::Pause).pixmap(pause->iconSize()).toImage());
    QTRY_VERIFY_WITH_TIMEOUT(mock.receivedArticles().size() > held, 10000);
    pause->click();
    QVERIFY(ngPost.isPaused());
    clickStopAll(stop);
    QVERIFY(!stop->isEnabled());
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs(), 10000);
    QTRY_VERIFY(second->isPostingFinished() && third->isPostingFinished());
    QVERIFY(!ngPost.isPaused());
    QVERIFY(!pause->isEnabled());
    QVERIFY(!stop->isEnabled());
    QVERIFY(!empty->isPostingFinished());
    for (auto *post : posts) {
        QCOMPARE(tabs->tabBar()->tabTextColor(tabs->indexOf(post)),
                 window->palette().color(QPalette::WindowText));
        QCOMPARE(post->findChild<QPushButton *>("postButton")->text(), QString("Post"));
    }
    // A new workflow can be submitted after global cancellation.
    empty->addPath(sandbox.rootPath() + "/global0.bin", 0);
    empty->findChild<QLineEdit *>("nzbFileEdit")->setText(sandbox.rootPath() + "/again.nzb");
    empty->onPostFiles();
    QVERIFY(pause->isEnabled());
    clickStopAll(stop);
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs() && empty->isPostingFinished(), 10000);
}

void TestMainWindow::global_post_controls_translations()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    auto *window = bootWindow(ngPost, shutdownTestConfig(sandbox.rootPath(), mock.port()), &err);
    QVERIFY2(window, qPrintable(err));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    auto *second = window->addNewQuickTab();
    auto *third = window->addNewQuickTab();
    for (auto *post : { first, second }) {
        QVERIFY(
            addShutdownTestFile(post,
                                sandbox.rootPath() + QString("/%1.bin").arg(post->jobNumber())));
        post->onPostFiles();
    }
    ngPost.pause();
    for (const QString lang : { "en", "fr", "de", "es", "nl", "pt", "zh" }) {
        QTranslator translator;
        QVERIFY(translator.load(QString(":/lang/ngPost_%1.qm").arg(lang)));
        qApp->installTranslator(&translator);
        QCoreApplication::processEvents();
        QCOMPARE(third->findChild<QPushButton *>("postButton")->text(),
                 QCoreApplication::translate("PostingWidget", "Add to the queue"));
        QVERIFY(tabs->tabText(tabs->indexOf(third)).endsWith("#3"));
        QCOMPARE(window->findChild<QPushButton *>("pauseButton")->toolTip(),
                 QCoreApplication::translate("MainWindow", "Resume the posts"));
        QCOMPARE(window->findChild<QPushButton *>("stopAllTabsButton")->accessibleName(),
                 QCoreApplication::translate("MainWindow", "Stop the posts"));
        QCOMPARE(first->findChild<QPushButton *>("postButton")->text(),
                 QCoreApplication::translate("PostingWidget", "Stop Posting"));
        QCOMPARE(second->findChild<QPushButton *>("postButton")->text(),
                 QCoreApplication::translate("PostingWidget", "Cancel Posting"));
        QVERIFY(ngPost.isPaused());
        for (const char *source : { "Resume the posts", "Stop the posts" })
            QVERIFY2(!translator.translate("MainWindow", source).isEmpty(), source);
        QVERIFY(
            !translator.translate("MainWindow", "Cancel all active and queued posts").isEmpty());
        qApp->removeTranslator(&translator);
    }
    ngPost.cancelAllPostingJobs();
    QTRY_VERIFY(!ngPost.hasPostingJobs());
}

void TestMainWindow::stopped_post_tab_icon_data()
{
    QTest::addColumn<bool>("withPending");
    QTest::newRow("alone") << false;
    QTest::newRow("with a queued tab") << true;
}

void TestMainWindow::stopped_post_tab_icon()
{
    QFETCH(bool, withPending);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "300" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    auto *window = bootWindow(ngPost, shutdownTestConfig(sandbox.rootPath(), mock.port()), &err);
    QVERIFY2(window, qPrintable(err));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    auto *second = withPending ? window->addNewQuickTab() : nullptr;
    for (auto *post : { first, second }) {
        if (!post)
            continue;
        const QString path = sandbox.rootPath() + QString("/big%1.bin").arg(post->jobNumber());
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(4 * 1024 * 1024, 'a'));
        file.close();
        post->addPath(path, 0);
        post->onPostFiles();
    }
    QTRY_VERIFY_WITH_TIMEOUT(!mock.receivedArticles().isEmpty(), 10000);
    const auto iconImage = [](const QIcon &icon) { return icon.pixmap(16, 16).toImage(); };
    QVERIFY(openQueuedTab(window, first)); // the queue engine: its tab left the bar
    const int idx = tabs->indexOf(first);
    QCOMPARE(iconImage(tabs->tabIcon(idx)), iconImage(QIcon(MainWindow::sPostingIcon)));
    first->findChild<QPushButton *>("postButton")->click();
    QTRY_VERIFY_WITH_TIMEOUT(first->isPostingFinished(), 10000);
    QCoreApplication::processEvents();
    QVERIFY(tabs->tabIcon(idx).isNull()); // no state left to show
    ngPost.cancelAllPostingJobs();
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs(), 10000);
}

void TestMainWindow::global_cancel_during_confirmation()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "100" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    // The stopped jobs are deleteLater()'d from inside the confirmation's modal
    // loop, and the QTRY_VERIFY below can pass without running the event loop
    // again. QTest would then delete them once this function has returned, and
    // ~PostingJob would read the ngPost this frame no longer holds.
    const auto deleteStoppedJobs = qScopeGuard(
        [] { QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete); });
    QString error;
    auto *window = bootWindow(ngPost, shutdownTestConfig(sandbox.rootPath(), mock.port()), &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    auto *second = window->addNewQuickTab();
    auto *third = window->addNewQuickTab();
    for (auto *post : { first, second, third })
        QVERIFY(
            addShutdownTestFile(post,
                                sandbox.rootPath() + QString("/%1.bin").arg(post->jobNumber())));
    QFile existing(second->findChild<QLineEdit *>("nzbFileEdit")->text());
    QVERIFY(existing.open(QIODevice::WriteOnly));
    existing.write("original nzb");
    existing.close();
    bool canceled = false;
    QTimer answer;
    connect(&answer, &QTimer::timeout, window, [&] {
        for (auto *widget : QApplication::topLevelWidgets()) {
            auto *box = qobject_cast<QMessageBox *>(widget);
            if (!box || !box->text().contains("already exists"))
                continue;
            if (!canceled) {
                clickStopAll(window->findChild<QPushButton *>("stopAllTabsButton"));
                canceled = true;
            }
            // The global stop has already finished before the user answers Yes.
            if (ngPost.hasPostingJobs())
                return;
            answer.stop();
            box->done(QMessageBox::Yes);
        }
    });
    answer.start(5);
    window->findChild<QPushButton *>("postAllTabsButton")->click();
    answer.stop();
    QVERIFY(canceled);
    QTRY_VERIFY(!ngPost.hasPostingJobs());
    QVERIFY(second->canSubmit());
    QVERIFY(third->canSubmit());
    QVERIFY(existing.open(QIODevice::ReadOnly));
    QCOMPARE(existing.readAll(), QByteArray("original nzb"));
}

void TestMainWindow::global_cancel_external_tool_data()
{
    QTest::addColumn<bool>("successfulExit");
    QTest::addColumn<bool>("parity");
    QTest::addColumn<bool>("prepack");
    QTest::newRow("compressor ignores terminate") << false << false << false;
    QTest::newRow("compressor exits zero after stop") << true << false << false;
    QTest::newRow("parity ignores terminate") << false << true << false;
    QTest::newRow("parity exits zero after stop") << true << true << false;
    QTest::newRow("cancel compression ahead of active post") << false << false << true;
    QTest::newRow("cancel parity ahead of active post") << false << true << true;
}

void TestMainWindow::global_cancel_external_tool()
{
    QFETCH(bool, successfulExit);
    QFETCH(bool, parity);
    QFETCH(bool, prepack);
    HomeSandbox sandbox;
    const QString helper = sandbox.rootPath() + "/ngpost-controlled-tool"
#ifdef Q_OS_WIN
        + ".exe"
#endif
        ;
    QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), helper));
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "50" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              shutdownTestConfig(sandbox.rootPath(), mock.port())
                                  + (prepack ? "PREPARE_PACKING = true\n" : ""),
                              &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *post = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    if (prepack) {
        QFile input(sandbox.rootPath() + "/active.bin");
        QVERIFY(input.open(QIODevice::WriteOnly));
        QCOMPARE(input.write(QByteArray(16000000, 'a')), qint64(16000000));
        input.close();
        post->addPath(input.fileName(), 0);
        post->onPostFiles();
        QTRY_VERIFY_WITH_TIMEOUT(!mock.receivedArticles().isEmpty(), 10000);
        post = window->addNewQuickTab();
    }
    QVERIFY(addShutdownTestFile(post, sandbox.rootPath() + "/source.bin"));
    PostingJobOptions options;
    options.files = post->previewFiles();
    options.nzbFilePath = sandbox.rootPath() + "/packed.nzb";
    options.tmpPath = sandbox.rootPath();
    options.rarName = "packed";
    options.rarPath = helper;
    options.rarTool = "rar";
    options.doCompress = !parity;
    options.doPar2 = parity;
    options.par2Tool = par2::Tool::Par2cmdline;
    options.par2Path = helper;
    options.par2Arguments = "c -r10";
    QPointer<PostingJob> job = new PostingJob(&ngPost, options, post);
    QSignalSpy started(job, &PostingJob::postingStarted);
    post->attachResumeJob(job, options.files, !prepack);
    QCOMPARE(ngPost.startPostingJob(job), !prepack);
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(helper + ".started"), 10000);
    if (successfulExit) {
        QFile release(helper + ".release");
        QVERIFY(release.open(QIODevice::WriteOnly));
    }
    QElapsedTimer elapsed;
    elapsed.start();
    clickStopAll(window->findChild<QPushButton *>("stopAllTabsButton"));
    int heartbeats = 0;
    QTimer heartbeat;
    connect(&heartbeat, &QTimer::timeout, window, [&] { ++heartbeats; });
    heartbeat.start(10);
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs() && post->isPostingFinished(), 5000);
    QVERIFY2(elapsed.elapsed() < 5000,
             "Cancellation must kill an uncooperative external tool promptly");
    if (!successfulExit)
        QVERIFY2(heartbeats > 5, "Cancellation froze the GUI thread");
    QCOMPARE(started.count(), 0);
    if (!prepack)
        QCOMPARE(mock.receivedArticles().size(), 0);
    QVERIFY(QFile::exists(sandbox.rootPath() + "/source.bin"));
}

void TestMainWindow::canceled_job_never_starts()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, shutdownTestConfig(sandbox.rootPath(), mock.port()), &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *post = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QVERIFY(addShutdownTestFile(post, sandbox.rootPath() + "/source.bin"));
    PostingJobOptions options;
    options.files = post->previewFiles();
    options.nzbFilePath = sandbox.rootPath() + "/never-created.nzb";
    QPointer<PostingJob> job = new PostingJob(&ngPost, options, post);
    QSignalSpy started(job, &PostingJob::postingStarted);
    post->attachResumeJob(job, options.files, true);
    QVERIFY(ngPost.startPostingJob(job));
    ngPost.cancelAllPostingJobs();
    QTRY_VERIFY(!ngPost.hasPostingJobs() && post->isPostingFinished());
    QCOMPARE(started.count(), 0);
    QVERIFY(!QFile::exists(options.nzbFilePath));
    QCOMPARE(mock.receivedArticles().size(), 0);
}

void TestMainWindow::auto_post_failing_before_transfer_closes_its_line()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const QString root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(
        ngPost,
        QString(
            "TMP_DIR = %1\nRAR_SOURCE = custom\nRAR_PATH = %1/missing-rar\nAUTO_PACK = COMPRESS\n")
                .arg(root)
            + shutdownTestConfig(root, mock.port()),
        &error);
    QVERIFY2(window, qPrintable(error));
    QFile incoming(root + "/watched.bin");
    QVERIFY(incoming.open(QIODevice::WriteOnly));
    incoming.write(QByteArray(20000, 'w'));
    incoming.close();
    const QFileInfo file(incoming.fileName());
    auto *list = window->autoWidget()->findChild<QListWidget *>("filesList");
    QVERIFY(list);
    // What the tab shows while it monitors: its folder first, then the files.
    list->addItem(QString("Monitoring %1").arg(root));
    QVERIFY(QMetaObject::invokeMethod(&ngPost,
                                      "onNewFileToProcess",
                                      Qt::DirectConnection,
                                      Q_ARG(QFileInfo, file)));
    if (queueTabs()) {
        // The queue engine keeps it, blocked, its line saying why (lot F5),
        // until it is taken out: then its line closes as before.
        queue::PostQueue *queue = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((queue = ngPost.postQueue()) && queue->order().size() == 1
                                     && queue->find(queue->order().first())->blocked.code
                                         == QLatin1String("tool_missing"),
                                 15000);
        QTRY_VERIFY_WITH_TIMEOUT(!list->findItems("[Its archiver or PAR2 engine is missing]",
                                                  Qt::MatchEndsWith)
                                      .isEmpty(),
                                 5000);
        QVERIFY(queue->remove(queue->order(), queue::RemovePolicy::Default, queue->view()).ok());
    }
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs(), 15000);
    QListWidgetItem *line = nullptr;
    for (int i = 0; i < list->count(); ++i)
        if (list->item(i)->text().startsWith("- " + file.absoluteFilePath()))
            line = list->item(i);
    QVERIFY(line);
    QTRY_VERIFY2(!line->data(Qt::UserRole).toBool(), // no longer shown as waiting
                 qPrintable(line->text()));
    QVERIFY2(line->text().endsWith("[0 err / 0]"), qPrintable(line->text()));
    QCOMPARE(mock.receivedArticles().size(), 0);
    QVERIFY(file.exists()); // the source is left as it was
}

void TestMainWindow::global_pause_holds_pending_and_new_posts_data()
{
    QTest::addColumn<bool>("preparePacking");
    QTest::addColumn<bool>("cancelPending");
    QTest::newRow("resume queued posts") << false << false;
    QTest::newRow("cancel queued posts") << false << true;
    QTest::newRow("resume with prepare packing") << true << false;
    QTest::newRow("cancel with prepare packing") << true << true;
}

void TestMainWindow::global_pause_holds_pending_and_new_posts()
{
    QFETCH(bool, preparePacking);
    QFETCH(bool, cancelPending);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "50" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              shutdownTestConfig(sandbox.rootPath(), mock.port())
                                  + (preparePacking ? "PREPARE_PACKING = true\n" : ""),
                              &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QPointer<PostingWidget> first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QPointer<PostingWidget> second = window->addNewQuickTab();
    QPointer<PostingWidget> third = window->addNewQuickTab();
    for (PostingWidget *post : { first.data(), second.data(), third.data() })
        QVERIFY(
            addShutdownTestFile(post,
                                sandbox.rootPath() + QString("/%1.bin").arg(post->jobNumber())));
    first->onPostFiles();
    second->onPostFiles();
    auto *pause = window->findChild<QPushButton *>("pauseButton");
    auto *stop = window->findChild<QPushButton *>("stopAllTabsButton");
    pause->click();
    // Pause retains its meaning after the current post has been canceled.
    first->onPostFiles();
    QTRY_VERIFY(postingFinished(first) && !ngPost.isPosting());
    third->onPostFiles();
    QVERIFY(third->isPosting());
    QVERIFY(ngPost.isPaused());
    QVERIFY(!ngPost.isPosting());
    QVERIFY(pause->isEnabled() && stop->isEnabled());
    if (cancelPending)
        clickStopAll(stop);
    else
        pause->click();
    QTRY_VERIFY_WITH_TIMEOUT(postingFinished(second) && postingFinished(third), 10000);
    QTRY_VERIFY(!ngPost.hasPostingJobs());
    QCOMPARE(mock.receivedArticles().size(), cancelPending ? 0 : 2);
    QVERIFY(!pause->isEnabled() && !stop->isEnabled());
    QVERIFY(!ngPost.isPaused());
}

void TestMainWindow::resumed_queue_packs_one_post_at_a_time_data()
{
    QTest::addColumn<bool>("parity");
    QTest::newRow("compression") << false;
    QTest::newRow("parity") << true;
}

void TestMainWindow::resumed_queue_packs_one_post_at_a_time()
{
    QFETCH(bool, parity);
    HomeSandbox sandbox;
    QStringList helpers;
    for (const char *name : { "first", "second" }) {
        helpers << sandbox.rootPath() + "/ngpost-controlled-" + name
#ifdef Q_OS_WIN
                + ".exe"
#endif
            ;
        QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), helpers.last()));
    }
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "50" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              shutdownTestConfig(sandbox.rootPath(), mock.port())
                                  + "PREPARE_PACKING = true\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *pause = window->findChild<QPushButton *>("pauseButton");
    auto *blocker = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QVERIFY(addShutdownTestFile(blocker, sandbox.rootPath() + "/blocker.bin"));
    blocker->onPostFiles();
    pause->click();
    QList<PostingWidget *> posts;
    QList<QPointer<PostingJob>> jobs;
    for (int i = 0; i < helpers.size(); ++i) {
        auto *post = window->addNewQuickTab();
        QVERIFY(addShutdownTestFile(post, sandbox.rootPath() + QString("/source%1.bin").arg(i)));
        PostingJobOptions options;
        options.files = post->previewFiles();
        options.nzbFilePath = sandbox.rootPath() + QString("/packed%1.nzb").arg(i);
        options.tmpPath = sandbox.rootPath();
        options.rarName = QString("packed%1").arg(i);
        options.rarPath = helpers.at(i);
        options.rarTool = "rar";
        options.doCompress = !parity;
        options.doPar2 = parity;
        options.par2Tool = par2::Tool::Par2cmdline;
        options.par2Path = helpers.at(i);
        options.par2Arguments = "c -r10";
        auto *job = new PostingJob(&ngPost, options, post);
        post->attachResumeJob(job, options.files, false);
        QVERIFY(!ngPost.startPostingJob(job));
        posts << post;
        jobs << job;
    }
    bool preparedDuringUpload = false;
    connect(jobs.last(),
            &PostingJob::startPosting,
            window,
            [first = jobs.first(), &preparedDuringUpload](bool isActive) {
        preparedDuringUpload = !isActive && first && first->isPacked() && first->hasPostStarted()
            && !first->hasPostFinished();
    });
    // Cancel the running post: the paused queue now restarts with nothing pre-packed.
    blocker->onPostFiles();
    QTRY_VERIFY(blocker->isPostingFinished() && !ngPost.isPosting());
    pause->click();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(helpers.at(0) + ".started"), 10000);
    QTest::qWait(1000);
    QVERIFY2(!QFile::exists(helpers.at(1) + ".started"),
             "The next post was compressed at the same time as the active one");
    QVERIFY(QFile(helpers.at(0) + ".release").open(QIODevice::WriteOnly));
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(helpers.at(1) + ".started"), 10000);
    QVERIFY2(preparedDuringUpload, "The next packing must start during the active upload");
    QVERIFY(QFile(helpers.at(1) + ".release").open(QIODevice::WriteOnly));
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs(), 20000);
    for (auto *post : posts)
        QVERIFY(post->isPostingFinished());
    QCOMPARE(mock.receivedArticles().size(), parity ? 4 : 2);
}

void TestMainWindow::quick_post_numbers_icons_and_palette()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *second = window->addNewQuickTab();
    auto *third = window->addNewQuickTab();
    window->closeTab(second);
    auto *fourth = window->addNewQuickTab();
    tabs->tabBar()->moveTab(tabs->indexOf(fourth), tabs->indexOf(third));
    for (auto *post : { third, fourth }) {
        QVERIFY(
            tabs->tabText(tabs->indexOf(post)).endsWith(QString("#%1").arg(post->displayNumber())));
    }
    QCOMPARE(fourth->displayNumber(), 4u);
    QVERIFY(tabs->tabIcon(quickAt()).isNull()); // an icon says the state of a post sent
    const auto systemLook = qScopeGuard([window] { window->applyUiTheme("auto"); });
    for (bool dark : { true, false, true }) {
        window->applyUiTheme(dark ? "dark" : "light");
        QCoreApplication::processEvents();
        QCOMPARE(tabs->tabBar()->tabTextColor(quickAt()), uitheme::colors(dark).text);
    }
}

void TestMainWindow::quick_post_numbering_lifecycle_and_reset()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QVERIFY(first);
    QCOMPARE(first->jobNumber(), 1u);
    QCOMPARE(first->displayNumber(), 1u);
    QVERIFY(tabs->tabText(quickAt()).endsWith("#1"));

    // 1. Sequential additions when idle
    auto *second = window->addNewQuickTab();
    auto *third = window->addNewQuickTab();
    auto *fourth = window->addNewQuickTab();
    QCOMPARE(second->displayNumber(), 2u);
    QCOMPARE(third->displayNumber(), 3u);
    QCOMPARE(fourth->displayNumber(), 4u);
    QCOMPARE(second->jobNumber(), 2u);
    QCOMPARE(third->jobNumber(), 3u);
    QCOMPARE(fourth->jobNumber(), 4u);

    // 2. Close an intermediate tab (#2) while others remain open: must not reuse #2
    window->closeTab(second);
    auto *fifth = window->addNewQuickTab();
    QCOMPARE(fifth->displayNumber(), 5u);
    QCOMPARE(fifth->jobNumber(), 5u);

    // 3. Close the highest tab (#5) while others (#3, #4) remain open: must not reuse #5
    window->closeTab(fifth);
    auto *sixth = window->addNewQuickTab();
    QCOMPARE(sixth->displayNumber(), 6u);
    QCOMPARE(sixth->jobNumber(), 6u);

    // 4. Simulate active queue / running post on first tab
    PostingJobOptions options;
    options.grpList = { "alt.binaries.test" };
    options.from = "test@example.invalid";
    options.nzbFilePath = sandbox.rootPath() + "/test.nzb";
    QPointer<PostingJob> job = new PostingJob(&ngPost, options, first);
    first->attachResumeJob(job, {}, true);
    QVERIFY(first->isPosting());

    // Close all remaining extra tabs while the queue is running
    window->closeTab(third);
    window->closeTab(fourth);
    window->closeTab(sixth);
    QCOMPARE(window->findChild<QTabWidget *>("postTabWidget")->count(), 3 + queueTabs());

    // Adding a tab while the queue is running must NOT go backwards or reset to 2
    auto *seventh = window->addNewQuickTab();
    QCOMPARE(seventh->displayNumber(), 7u);
    QCOMPARE(seventh->jobNumber(), 7u);

    // 5. Job finishes, but extra tab #7 is still open: must not reset
    first->onPostingJobDone();
    delete job;
    QVERIFY(!first->isPosting());
    auto *eighth = window->addNewQuickTab();
    QCOMPARE(eighth->displayNumber(), 8u);

    // 6. Close all extra tabs now that everything is idle: reset occurs
    window->closeTab(seventh);
    window->closeTab(eighth);
    QCOMPARE(window->findChild<QTabWidget *>("postTabWidget")->count(), 3 + queueTabs());

    // Now tout est terminé ET fermé: next tab resets cleanly to #2
    auto *resetTab = window->addNewQuickTab();
    QCOMPARE(resetTab->displayNumber(), 2u);
    QCOMPARE(resetTab->jobNumber(), 2u);
    QVERIFY(tabs->tabText(tabs->indexOf(resetTab)).endsWith("#2"));

    // Next tab continues monotonically to #3
    auto *afterReset = window->addNewQuickTab();
    QCOMPARE(afterReset->displayNumber(), 3u);
    QCOMPARE(afterReset->jobNumber(), 3u);
}

void TestMainWindow::quick_post_numbering_with_backend_queue_data()
{
    QTest::addColumn<bool>("pendingOnly");
    QTest::newRow("active monitor job") << false;
    QTest::newRow("paused pending monitor job") << true;
}

void TestMainWindow::quick_post_numbering_with_backend_queue()
{
    QFETCH(bool, pendingOnly);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, shutdownTestConfig(sandbox.rootPath(), mock.port()), &error);
    QVERIFY2(window, qPrintable(error));
    auto *extra = window->addNewQuickTab();
    QCOMPARE(extra->jobNumber(), 2u);
    auto *first = qobject_cast<PostingWidget *>(
        window->findChild<QTabWidget *>("postTabWidget")->widget(quickAt()));
    QVERIFY(addShutdownTestFile(first, sandbox.rootPath() + "/source.bin"));
    PostingJobOptions options;
    options.files = first->previewFiles();
    options.grpList = { "alt.binaries.test" };
    options.from = "test@example.invalid";
    options.nzbFilePath = sandbox.rootPath() + "/monitor.nzb";
    QPointer<PostingJob> active = new PostingJob(&ngPost, options);
    QVERIFY(ngPost.startPostingJob(active));
    ngPost.pause();
    if (pendingOnly) {
        options.nzbFilePath = sandbox.rootPath() + "/pending.nzb";
        auto *pending = new PostingJob(&ngPost, options);
        QVERIFY(!ngPost.startPostingJob(pending));
        emit active->stopPosting();
        QTRY_VERIFY(!ngPost.isPosting());
    }
    QVERIFY(ngPost.hasPostingJobs());
    QVERIFY(!first->isPosting());
    window->closeTab(extra);
    auto *next = window->addNewQuickTab();
    QCOMPARE(next->jobNumber(), 3u);
    window->closeTab(next);
    ngPost.cancelAllPostingJobs();
    QTRY_VERIFY(!ngPost.hasPostingJobs());
    auto *reset = window->addNewQuickTab();
    QCOMPARE(reset->jobNumber(), 2u);
    QCOMPARE(mock.receivedArticles().size(), 0);
}

void TestMainWindow::quick_post_numbering_from_new_and_auto_tabs()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *add = window->findChild<QToolButton *>("newQuickTabButton");
    QVERIFY(add);
    add->click();
    auto *second = qobject_cast<PostingWidget *>(tabs->widget(quickAt() + 1));
    QVERIFY(second);
    QCOMPARE(second->jobNumber(), 2u);
    QCOMPARE(tabs->currentWidget(), second);
    auto *automatic = window->findChild<AutoPostWidget *>();
    QVERIFY(automatic);
    autoArchive(automatic)->setCurrentIndex(kAutoNoArchive);
    automatic->findChild<QCheckBox *>("startJobsCB")->setChecked(false);
    auto *files = automatic->findChild<QListWidget *>("filesList");
    QVERIFY(files);
    for (int i = 0; i < 2; ++i) {
        QFile file(sandbox.rootPath() + QString("/auto-%1.bin").arg(i));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("test");
        file.close();
        files->addItem(file.fileName());
    }
    QVERIFY(QMetaObject::invokeMethod(automatic, "onGenQuickPosts"));
    QCOMPARE(tabs->count(), 6 + queueTabs());
    for (int index = quickAt() + 2; index <= quickAt() + 3; ++index) {
        auto *post = qobject_cast<PostingWidget *>(tabs->widget(index));
        QVERIFY(post);
        QCOMPARE(post->jobNumber(), uint(index - quickAt() + 1));
        QCOMPARE(post->previewFiles().size(), 1);
        QCOMPARE(tabs->tabText(index), post->postName()); // by its name, once it has one
    }
    // The UI close path also preserves the high-water mark.
    QVERIFY(
        QMetaObject::invokeMethod(tabs->tabBar(), "tabCloseRequested", Q_ARG(int, quickAt() + 3)));
    QCOMPARE(window->addNewQuickTab()->jobNumber(), 5u);
    QVERIFY(!ngPost.hasPostingJobs());
}

void TestMainWindow::progress_label_tracks_the_running_post_data()
{
    QTest::addColumn<int>("number");
    QTest::newRow("default quick post") << 1;
    QTest::newRow("moved quick post after closing a tab") << 3;
    QTest::newRow("monitor job without a posting tab") << -1;
}

void TestMainWindow::progress_label_tracks_the_running_post()
{
    QFETCH(int, number);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, shutdownTestConfig(sandbox.rootPath(), mock.port()), &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *label = window->findChild<QLabel *>("jobLabel");
    QVERIFY(label);
    auto *idle = window->findChild<QLabel *>("idleLabel");
    QVERIFY(idle);
    QVERIFY(label->isHidden() && !idle->isHidden()); // nothing sent: ready, and by which servers
    QVERIFY2(idle->text().startsWith("Ready"), qPrintable(idle->text()));
    auto *post = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    if (number == 3) {
        auto *second = window->addNewQuickTab();
        post = window->addNewQuickTab();
        window->closeTab(second);
        auto *fourth = window->addNewQuickTab();
        tabs->tabBar()->moveTab(tabs->indexOf(post), tabs->indexOf(fourth));
    }
    QVERIFY(addShutdownTestFile(post, sandbox.rootPath() + "/source.bin"));
    PostingJobOptions options;
    options.files = post->previewFiles();
    options.grpList = { "alt.binaries.test" };
    options.from = "test@example.invalid";
    options.nzbFilePath = sandbox.rootPath() + "/progress.nzb";
    auto *job = new PostingJob(&ngPost, options, number > 0 ? post : nullptr);
    QSignalSpy started(job, &PostingJob::postingStarted);
    if (number > 0)
        post->attachResumeJob(job, options.files, true);
    QVERIFY(ngPost.startPostingJob(job));
    // Hold the real transfer while exercising selection and language changes.
    ngPost.pause();
    QTRY_COMPARE(started.count(), 1);
    // The post by its number, then by its name, in the language in use.
    const auto saysThePost = [label, idle, number] {
        const QString expected = number > 0 ? MainWindow::tr("Post #%1").arg(number)
                                            : MainWindow::tr("Auto post");
        return !label->isHidden() && idle->isHidden()
            && label->toolTip() == expected + QStringLiteral(" · progress")
            && label->text().startsWith(expected);
    };
    QTRY_VERIFY2(saysThePost(), qPrintable(label->text() + " / " + label->toolTip()));
    if (number > 0) {
        QFile incoming(sandbox.rootPath() + "/incoming.bin");
        QVERIFY(incoming.open(QIODevice::WriteOnly));
        incoming.write("queued monitor input");
        incoming.close();
        QVERIFY(QMetaObject::invokeMethod(&ngPost,
                                          "onNewFileToProcess",
                                          Qt::DirectConnection,
                                          Q_ARG(QFileInfo, QFileInfo(incoming.fileName()))));
        QVERIFY2(saysThePost(), qPrintable(label->text() + " / " + label->toolTip()));
    }
    // Select History, whose index is unrelated to the running post's number.
    tabs->setCurrentIndex(historyAt());
    for (const QString &language : ngPost.languages()) {
        ngPost.changeLanguage(language);
        QCoreApplication::processEvents();
        QVERIFY2(saysThePost(), qPrintable(label->text() + " / " + label->toolTip()));
    }
    ngPost.cancelAllPostingJobs();
    QTRY_VERIFY(!ngPost.hasPostingJobs());
    // Over: the bar is at rest again, and stays so after another retranslation.
    QTRY_VERIFY(label->isHidden() && !idle->isHidden());
    QEvent languageChange(QEvent::LanguageChange);
    QCoreApplication::sendEvent(window, &languageChange);
    QVERIFY(label->isHidden() && !idle->isHidden());
}

void TestMainWindow::global_cancel_preserves_history_and_resume_data()
{
    QTest::addColumn<bool>("compressed");
    QTest::newRow("source files") << false;
    QTest::newRow("generated archive") << true;
}

void TestMainWindow::global_cancel_preserves_history_and_resume()
{
    QFETCH(bool, compressed);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "60" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, shutdownTestConfig(sandbox.rootPath(), mock.port()), &error);
    QVERIFY2(window, qPrintable(error));
    auto *history = ngPost.historyService();
    QVERIFY(history);
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    auto *queued = window->addNewQuickTab();
    const QString source = sandbox.rootPath() + "/source.bin";
    QFile file(source);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(QByteArray(8192, 'h')), qint64(8192));
    file.close();
    PostingJobOptions options;
    options.files = { QFileInfo(source) };
    options.inputPaths = { source };
    options.grpList = { "alt.binaries.test" };
    options.from = "test@example.invalid";
    options.nzbFilePath = sandbox.rootPath() + "/first.nzb";
    options.articleSizeBytes = 512;
    options.tmpPath = sandbox.rootPath();
    options.rarName = "archive";
    options.rarTool = "rar";
    options.doCompress = compressed;
    if (compressed) {
        options.rarPath = sandbox.rootPath() + "/ngpost-recording-history"
#ifdef Q_OS_WIN
            + ".exe"
#endif
            ;
        QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), options.rarPath));
    }
    QPointer<PostingJob> active = new PostingJob(&ngPost, options, first);
    const qint64 activeId = active->historyPostId();
    QSignalSpy activeFinished(active, &PostingJob::postingFinished);
    first->attachResumeJob(active, options.files, true);
    QVERIFY(ngPost.startPostingJob(active));
    options.nzbFilePath = sandbox.rootPath() + "/queued.nzb";
    options.doCompress = false;
    QPointer<PostingJob> pending = new PostingJob(&ngPost, options, queued);
    const qint64 pendingId = pending->historyPostId();
    QSignalSpy pendingFinished(pending, &PostingJob::postingFinished);
    queued->attachResumeJob(pending, options.files, false);
    QVERIFY(!ngPost.startPostingJob(pending));
    QTRY_VERIFY_WITH_TIMEOUT(active && active->nbArticlesUploaded() > 0, 10000);
    ngPost.pause();
    QVERIFY(ngPost.isPaused());
    QVERIFY(history->flush(&error));
    PostHistoryStore::PostDetails paused;
    QVERIFY(history->loadPostDetails(activeId, &paused, &error));
    QCOMPARE(paused.post.status, QString("posting"));
    int expectedArticles = 0;
    qint64 expectedSize = 0;
    for (const auto &storedFile : paused.files) {
        expectedArticles += storedFile.totalArticles;
        expectedSize += storedFile.sizeBytes;
    }
    QVERIFY(expectedArticles > 1);
    ngPost.cancelAllPostingJobs();
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs() && first->isPostingFinished()
                                 && queued->isPostingFinished(),
                             10000);
    // A stop leaves both ready to be posted again from scratch.
    QVERIFY(first->canSubmit() && queued->canSubmit());
    QCOMPARE(activeFinished.count(), 1);
    QCOMPARE(pendingFinished.count(), 1);
    QVERIFY(history->flush(&error));
    auto posts = history->listPosts({}, &error);
    QCOMPARE(posts.size(), 2);
    PostHistoryStore::PostDetails stopped, unstarted;
    QVERIFY(history->loadPostDetails(activeId, &stopped, &error));
    QVERIFY(history->loadPostDetails(pendingId, &unstarted, &error));
    QCOMPARE(stopped.post.status, QString("failed"));
    QCOMPARE(stopped.post.nbArticles, expectedArticles);
    QCOMPARE(stopped.post.sizeBytes, expectedSize);
    QVERIFY(!stopped.post.finishedAt.isEmpty());
    QCOMPARE(unstarted.post.status, QString("failed"));
    QVERIFY(unstarted.files.isEmpty());
    QCOMPARE(unstarted.post.nbArticles, 0);
    QMap<QString, QString> confirmedIds;
    for (const auto &articles : stopped.articlesByFile)
        for (const auto &article : articles) {
            QVERIFY(article.status != "posting");
            if (article.status == "posted")
                confirmedIds.insert(QString::number(article.fileId) + ":"
                                        + QString::number(article.part),
                                    article.msgId);
        }
    QVERIFY(!confirmedIds.isEmpty());
    for (const auto &storedFile : stopped.files)
        QVERIFY2(QFile::exists(storedFile.originalPath), qPrintable(storedFile.originalPath));
    PostHistoryService::ResumeRow decision;
    QVERIFY(history->checkResume(activeId, &decision, &error));
    QVERIFY2(decision.state != "not_resumable" && !decision.state.isEmpty(),
             qPrintable(decision.reason));
    QVERIFY(!history->checkResume(pendingId, &decision, &error));
    QCOMPARE(decision.state, QString("not_resumable"));
    // Cancel a retry before its queued start: no new row, no rewritten outcome.
    auto *retry = window->addNewQuickTab();
    QVERIFY2(ngPost.resumePostGui(activeId, retry, &error), qPrintable(error));
    ngPost.cancelAllPostingJobs();
    QTRY_VERIFY(!ngPost.hasPostingJobs() && retry->isPostingFinished());
    PostHistoryStore::PostDetails unchanged;
    QVERIFY(history->loadPostDetails(activeId, &unchanged, &error));
    QCOMPARE(unchanged.post.status, stopped.post.status);
    QCOMPARE(unchanged.post.finishedAt, stopped.post.finishedAt);
    QCOMPARE(unchanged.post.avgSpeed, stopped.post.avgSpeed);
    QCOMPARE(unchanged.post.nbFailedArticles, stopped.post.nbFailedArticles);
    QCOMPARE(history->listPosts({}, &error).size(), 2);
    // Exercise the history UI caller too: it must create the next numbered tab.
    QTimer::singleShot(0, window, [] {
        if (auto *question = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            question->done(QMessageBox::Yes);
    });
    QVERIFY(window->resumePostForTest(activeId));
    if (ngPost.queueEngineEnabled()) {
        // D12 (lot C7a.6): its tab left the bar for the queue, shown instead.
        QCOMPARE(tabs->currentWidget(), window->queueTab());
        PostingWidget *view = ngPost.queueViewOf(activeId);
        QVERIFY(view && tabs->indexOf(view) < 0);
        QCOMPARE(view->jobNumber(), retry->jobNumber() + 1);
        QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs(), 15000);
    } else {
        auto *resumed = qobject_cast<PostingWidget *>(tabs->currentWidget());
        QVERIFY(resumed);
        QCOMPARE(resumed->jobNumber(), retry->jobNumber() + 1);
        QVERIFY(tabs->tabText(tabs->indexOf(resumed))
                    .endsWith(QString("#%1").arg(resumed->jobNumber())));
        // A real retry completes the same historical post and consolidates its NZB.
        QTRY_VERIFY_WITH_TIMEOUT(resumed->isPostingFinished() && !ngPost.hasPostingJobs(), 15000);
    }
    PostHistoryStore::PostDetails done;
    QVERIFY(history->loadPostDetails(activeId, &done, &error));
    QCOMPARE(done.post.status, QString("success"));
    QCOMPARE(done.post.nbArticles, expectedArticles);
    QCOMPARE(done.post.sizeBytes, expectedSize);
    QCOMPARE(done.post.nbFailedArticles, 0);
    QCOMPARE(history->listPosts({}, &error).size(), 2);
    int total = 0;
    for (const auto &articles : done.articlesByFile)
        for (const auto &article : articles) {
            ++total;
            QCOMPARE(article.status, QString("posted"));
            const auto key = QString::number(article.fileId) + ":" + QString::number(article.part);
            if (confirmedIds.contains(key))
                QCOMPARE(article.msgId, confirmedIds.value(key));
        }
    QCOMPARE(total, expectedArticles);
    QFile nzb(done.nzbPath);
    QVERIFY(nzb.open(QIODevice::ReadOnly));
    QCOMPARE(nzb.readAll().count("<segment "), expectedArticles);
    QVERIFY(QMetaObject::invokeMethod(window, "_onHistoryRefresh", Qt::DirectConnection));
    QTRY_COMPARE(window->resumeTableForTest()->rowCount(), 0);
}

void TestMainWindow::stop_then_post_all_restarts_stopped_tabs_data()
{
    QTest::addColumn<bool>("compressed");
    QTest::newRow("source files") << false;
    QTest::newRow("generated archive") << true;
}

void TestMainWindow::stop_then_post_all_restarts_stopped_tabs()
{
    QFETCH(bool, compressed);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "60" }));
    const QString root = sandbox.rootPath();
    const QString helper = root + "/ngpost-recording-restart"
#ifdef Q_OS_WIN
        + ".exe"
#endif
        ;
    QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), helper));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    // ARTICLE_SIZE lands in a static that every later test of this process
    // reads: put the original back, whichever way this test ends.
    const qint64 articleSize = NgPost::articleSize();
    const auto restoreArticleSize = qScopeGuard([&ngPost, articleSize] {
        QFile conf(PathHelper::configFilePath());
        if (conf.open(QIODevice::WriteOnly | QIODevice::Text))
            conf.write("ARTICLE_SIZE = " + QByteArray::number(articleSize) + "\n");
        conf.close();
        ngPost.parseDefaultConfig();
    });
    QString error;
    auto *window = bootWindow(ngPost,
                              shutdownTestConfig(root, mock.port())
                                  + QString(
                                        "ARTICLE_SIZE = 1024\nTMP_DIR = %1\nRAR_SOURCE = custom\n"
                                        "RAR_PATH = %2\n")
                                        .arg(root, helper),
                              &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *all = window->findChild<QPushButton *>("postAllTabsButton");
    auto *stop = window->findChild<QPushButton *>("stopAllTabsButton");
    QVERIFY(all && stop);
    // Held by QPointer: under the queue engine a posted tab leaves the bar and goes.
    const QList<QPointer<PostingWidget>> posts{ qobject_cast<PostingWidget *>(
                                                    tabs->widget(quickAt())),
                                                window->addNewQuickTab() };
    QList<QFileInfoList> sources;
    for (PostingWidget *post : posts) {
        QFile source(root + QString("/restart%1.bin").arg(post->jobNumber()));
        QVERIFY(source.open(QIODevice::WriteOnly));
        QCOMPARE(source.write(QByteArray(16384, 'r')), qint64(16384));
        source.close();
        post->addPath(source.fileName(), 0);
        sources << post->previewFiles();
        post->findChild<QCheckBox *>("compressCB")->setChecked(compressed);
        post->findChild<QCheckBox *>("par2CB")->setChecked(false);
        post->findChild<QLineEdit *>("compressNameEdit")
            ->setText(QString("restart-%1").arg(post->jobNumber()));
    }

    all->click();
    QVERIFY(stop->isEnabled() && !closeAllAction(window)->isEnabled());
    QTRY_VERIFY_WITH_TIMEOUT(!mock.receivedArticles().isEmpty(), 10000);
    clickStopAll(stop);
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs(), 10000);
    QVERIFY(!stop->isEnabled() && closeAllAction(window)->isEnabled());
    QVERIFY(all->isEnabled());
    for (int i = 0; i < posts.size(); ++i) {
        QVERIFY(posts[i]->canSubmit());
        // Packing had replaced the list with the archive: the sources are back.
        QCOMPARE(posts[i]->previewFiles(), sources[i]);
        QCOMPARE(posts[i]->findChild<QPushButton *>("postButton")->text(), QString("Post"));
    }
    QVERIFY(ngPost.historyService()->flush(&error));
    QCOMPARE(ngPost.historyService()->listPosts({}, &error).size(), 2);
    QStringList stoppedSets;
    if (compressed) { // kept for a resume until the tab posts again
        // The queue engine prepares in one folder per set (lot C5.8).
        if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") != QLatin1String("0")) {
            stoppedSets = QDir(root).entryList({ QStringLiteral("ngpost-*-g*") }, QDir::Dirs);
            QVERIFY(!stoppedSets.isEmpty());
        } else
            QVERIFY(QFileInfo::exists(root + "/restart-1"));
    }
    QVERIFY(QFileInfo::exists(posts.first()->findChild<QLineEdit *>("nzbFileEdit")->text()));

    // The NZB the stop left is the tab's own: posting again asks nothing.
    QStringList questions;
    QTimer answer;
    connect(&answer, &QTimer::timeout, window, [&questions] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            questions << box->text();
            box->done(QMessageBox::No);
        }
    });
    answer.start(5);
    all->click();
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs() && (!posts[0] || !posts[0]->canSubmit())
                                 && (!posts[1] || !posts[1]->canSubmit()),
                             20000);
    answer.stop();
    QVERIFY2(questions.isEmpty(), qPrintable(questions.join('\n')));
    QVERIFY(!all->isEnabled());
    QVERIFY(ngPost.historyService()->flush(&error));
    const auto history = ngPost.historyService()->listPosts({}, &error);
    QCOMPARE(history.size(), 4);
    QMap<QString, int> statuses;
    for (const auto &post : history)
        ++statuses[post.status];
    QCOMPARE(statuses.value("success"), 2);
    QCOMPARE(statuses.value("cancelled"), 2);
    QVERIFY2(
        !window->findChild<QTextBrowser *>("logBrowser")->toPlainText().contains("already exists"),
        "the stopped post's archives blocked the new compression");
    for (const auto &source : sources)
        QVERIFY(source.first().exists());
    // Replaced by the new posts, unless nothing proves their tool stopped
    // (macOS): those stay where it may still use them.
    for (const QString &set : stoppedSets)
        QCOMPARE(QFileInfo::exists(root + "/" + set + "/archives"),
                 !ExternalToolProcess::provesStops());
}

void TestMainWindow::queue_engine_posts_a_par2_only_tab()
{
    if (qEnvironmentVariable("NGPOST_QUEUE_ENGINE") == QLatin1String("0"))
        QSKIP("only the queue engine records what a PAR2 alone posts");
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    const QString root = sandbox.rootPath();
    const QString par2 = root + "/ngpost-recording-par2"
#ifdef Q_OS_WIN
        + ".exe"
#endif
        ;
    QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), par2));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nthread = 1\nnzbPath = %1\n"
                                      "TMP_DIR = %1\nPAR2_TOOL = par2cmdline\nPAR2_PATH = %2\n"
                                      "[server]\nhost = 127.0.0.1\nport = %3\nssl = false\n"
                                      "connection = 1\n")
                                  .arg(root, par2)
                                  .arg(mock.port()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *post = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QFile source(root + "/parity-only.bin");
    QVERIFY(source.open(QIODevice::WriteOnly));
    source.write(QByteArray(64000, 'p'));
    source.close();
    post->addPath(source.fileName(), 0);
    post->findChild<QCheckBox *>("compressCB")->setChecked(false);
    post->findChild<QCheckBox *>("par2CB")->setChecked(true);
    post->findChild<QPushButton *>("postButton")->click();
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs() && !mock.receivedArticles().isEmpty(), 20000);
    QVERIFY(ngPost.historyService()->flush(&error));
    const auto history = ngPost.historyService()->listPosts({}, &error);
    QCOMPARE(history.size(), 1);
    QCOMPARE(history.first().status, QStringLiteral("success"));
    // Read from the history: with the queue engine, the tab went with its post.
    QFile nzb(history.first().nzbPath);
    QVERIFY(nzb.open(QIODevice::ReadOnly));
    const QByteArray content = nzb.readAll();
    QVERIFY2(content.contains("parity-only.bin") && content.contains(".par2"), content.constData());
}

void TestMainWindow::nzb_path_change_offers_to_move_prepared_tabs_data()
{
    QTest::addColumn<bool>("accept");
    QTest::newRow("yes") << true;
    QTest::newRow("no") << false;
}

void TestMainWindow::nzb_path_change_offers_to_move_prepared_tabs()
{
    QFETCH(bool, accept);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    const QString root = QDir(sandbox.rootPath()).absolutePath();
    QVERIFY(QDir(root).mkpath("mine") && QDir(root).mkpath("moved"));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, shutdownTestConfig(root, mock.port()), &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    const QList<PostingWidget *> posts{ qobject_cast<PostingWidget *>(tabs->widget(quickAt())),
                                        window->addNewQuickTab() };
    auto *blank = window->addNewQuickTab();
    for (auto *post : posts)
        QVERIFY(addShutdownTestFile(post, root + QString("/tab%1.bin").arg(post->jobNumber())));
    auto *custom = posts[1]->findChild<QLineEdit *>("nzbFileEdit");
    custom->setText(root + "/mine/" + QFileInfo(custom->text()).fileName());
    QCOMPARE(posts[0]->nzbFolder(), root);

    QStringList questions;
    QTimer answer;
    connect(&answer, &QTimer::timeout, window, [&questions, accept] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            questions << box->text();
            box->button(accept ? QMessageBox::Yes : QMessageBox::No)->click();
        }
    });
    answer.start(5);

    // Typing asks nothing: only Enter or a save confirm the new path.
    auto *path = window->findChild<QLineEdit *>("nzbPathEdit");
    path->setText(root + "/moved");
    QTest::qWait(50);
    QVERIFY(questions.isEmpty());
    QTest::keyClick(path, Qt::Key_Return);
    QTRY_COMPARE(questions.size(), 1);
    QVERIFY2(questions.first().contains("posted: 2."), qPrintable(questions.first()));
    const QString moved = root + "/moved";
    QCOMPARE(posts[0]->nzbFolder(), accept ? moved : root);
    QCOMPARE(posts[1]->nzbFolder(), accept ? moved : root + "/mine");
    QVERIFY(blank->nzbFolder().isEmpty());

    // Asked once per path; the save keeps the configured one whatever the tab.
    tabs->setCurrentWidget(posts[1]);
    window->takeSettings();
    ngPost.saveConfig();
    QTest::qWait(50);
    QCOMPARE(questions.size(), 1);
    QFile conf(PathHelper::configFilePath());
    QVERIFY(conf.open(QIODevice::ReadOnly | QIODevice::Text));
    const QRegularExpression saved("^nzbPath\\s*=\\s*" + QRegularExpression::escape(moved) + "$",
                                   QRegularExpression::MultilineOption);
    QVERIFY2(saved.match(QString::fromUtf8(conf.readAll())).hasMatch(),
             "a tab's nzb folder was saved as NZB_PATH");
    conf.close();

    // Leaving the settings confirms a new path too.
    window->showSettings(true);
    path->setText(root);
    window->showSettings(false);
    QTRY_COMPARE(questions.size(), 2);
    answer.stop();
    QCOMPARE(posts[0]->nzbFolder(), root);
}

void TestMainWindow::close_all_tabs_resets_to_quick_post_one()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "60" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, shutdownTestConfig(sandbox.rootPath(), mock.port()), &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *stop = window->findChild<QPushButton *>("stopAllTabsButton");
    QVERIFY(stop && closeAllAction(window));
    auto *first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    // Nothing to close yet, nor to stop.
    QVERIFY(!stop->isEnabled() && !closeAllAction(window)->isEnabled());
    QCOMPARE(closeAllAction(window)->text(), QString("Close all tabs"));
    QVERIFY(addShutdownTestFile(first, sandbox.rootPath() + "/1.bin"));
    QVERIFY(closeAllAction(window)->isEnabled());
    QPointer<PostingWidget> second = window->addNewQuickTab();
    window->addNewQuickTab();
    QVERIFY(addShutdownTestFile(second, sandbox.rootPath() + "/2.bin"));
    // While a post is in progress, it can be stopped but not closed.
    second->onPostFiles();
    QVERIFY(stop->isEnabled() && !closeAllAction(window)->isEnabled());
    // The queue engine: sent, its tab goes with it (lot C7a.6).
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs()
                                 && (second.isNull() || second->isPostingFinished()),
                             10000);
    QVERIFY(!stop->isEnabled() && closeAllAction(window)->isEnabled());

    QString asked;
    const auto answerWith = [&](QMessageBox::StandardButton button) {
        QTimer::singleShot(0, window, [&asked, button] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                asked = box->text();
                box->button(button)->click(); // question() reads the clicked button
            }
        });
    };
    answerWith(QMessageBox::No);
    closeAllAction(window)->trigger();
    QCOMPARE(asked, QString("Are you sure? All tabs will be lost."));
    QCOMPARE(tabs->count(), 5);
    QVERIFY(!first->isBlank());

    answerWith(QMessageBox::Yes);
    closeAllAction(window)->trigger();
    QCOMPARE(tabs->count(), 3 + queueTabs()); // History, Auto and Quick Post #1
    QCOMPARE(tabs->currentWidget(), first);
    QVERIFY(first->isBlank());
    QVERIFY(!closeAllAction(window)->isEnabled());
    // Numbering starts over from #1.
    QCOMPARE(window->addNewQuickTab()->jobNumber(), 2u);
}

void TestMainWindow::auto_posts_can_retry_preparation_failures_data()
{
    QTest::addColumn<bool>("compress");
    QTest::addColumn<bool>("missing");
    QTest::newRow("missing par2") << false << true;
    QTest::newRow("failed par2") << false << false;
    QTest::newRow("missing compressor") << true << true;
    QTest::newRow("failed compressor") << true << false;
}

void TestMainWindow::auto_posts_can_retry_preparation_failures()
{
    QFETCH(bool, compress);
    QFETCH(bool, missing);
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    const QString suffix =
#ifdef Q_OS_WIN
        ".exe";
#else
        "";
#endif
    const QString broken = sandbox.rootPath() + "/ngpost-recording-fail" + suffix;
    const QString working = sandbox.rootPath() + "/ngpost-recording-retry" + suffix;
    QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), broken));
    QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), working));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(
        ngPost,
        shutdownTestConfig(sandbox.rootPath(), mock.port())
            + QString("TMP_DIR = %1\nRAR_SOURCE = custom\nRAR_PATH = %2\n"
                      "PAR2_TOOL = par2cmdline\nPAR2_SOURCE = custom\nPAR2_PATH = %2\n")
                  .arg(sandbox.rootPath(), broken),
        &error);
    QVERIFY2(window, qPrintable(error));
    if (missing)
        QVERIFY(QFile::remove(broken));
    auto *automatic = window->findChild<AutoPostWidget *>();
    autoArchive(automatic)->setCurrentIndex(compress ? kAutoRandomName : kAutoNoArchive);
    autoPar2(automatic)->setCurrentIndex(compress ? kAutoNoPar2 : kAutoGeneralRate);
    automatic->findChild<QCheckBox *>("startJobsCB")->setChecked(true);
    auto *files = automatic->findChild<QListWidget *>("filesList");
    for (int i = 0; i < 2; ++i) {
        QFile source(sandbox.rootPath() + QString("/source-%1.bin").arg(i));
        QVERIFY(source.open(QIODevice::WriteOnly));
        source.write("retry source");
        source.close();
        files->addItem(source.fileName());
    }
    QVERIFY(QMetaObject::invokeMethod(automatic, "onGenQuickPosts"));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    const auto fixTheTool = [&] {
        if (compress) {
            PackingSettings &dialog = packingSettings(window);
            dialog.findChild<QLineEdit *>("rarEdit")->setText(working);
            takePacking(ngPost, dialog);
        } else {
            Par2SettingsDialog dialog(&ngPost, {}, false, false, window);
            dialog.findChild<QLineEdit *>("par2Path")->setText(working);
            dialog.accept();
            QCOMPARE(dialog.result(), int(QDialog::Accepted));
        }
    };
    if (queueTabs()) {
        // The queue engine keeps a failed preparation in the queue, blocked,
        // for "Resolve…" (lot F5): tried again unchanged, blocked again; once
        // the tool is fixed, sent.
        queue::PostQueue *queue = nullptr;
        const QString why = missing ? QStringLiteral("tool_missing")
                                    : QStringLiteral("preparation_failed");
        const auto allBlocked = [&] {
            if (!queue || queue->order().size() != 2)
                return false;
            for (qint64 id : queue->order())
                if (queue->find(id)->blocked.code != why)
                    return false;
            return true;
        };
        QTRY_VERIFY_WITH_TIMEOUT((queue = ngPost.postQueue()) && allBlocked(), 20000);
        QCOMPARE(mock.receivedArticles().size(), 0);
        const QList<qint64> ids = queue->order();
        for (qint64 id : ids)
            queue->revalidate(id, queue->view());
        QTRY_VERIFY_WITH_TIMEOUT(allBlocked(), 20000);
        fixTheTool();
        for (qint64 id : ids)
            QVERIFY(queue->revalidate(id, queue->view()).ok());
        QTRY_VERIFY_WITH_TIMEOUT(queue->order().isEmpty() && !ngPost.hasPostingJobs(), 20000);
        QVERIFY(!mock.receivedArticles().isEmpty());
        QVERIFY(ngPost.historyService()->flush(&error));
        const auto history = ngPost.historyService()->listPosts({}, &error);
        QCOMPARE(history.size(), 2); // the same two posts, tried again
        for (const auto &post : history)
            QCOMPARE(post.status, QStringLiteral("success"));
        return;
    }
    QTRY_COMPARE(tabs->count(), 5);
    QPointer<PostingWidget> first = qobject_cast<PostingWidget *>(tabs->widget(3));
    QPointer<PostingWidget> second = qobject_cast<PostingWidget *>(tabs->widget(4));
    QVERIFY(first && second);
    QTRY_VERIFY(!ngPost.hasPostingJobs() && first->isPostingFinished()
                && second->isPostingFinished());
    QCOMPARE(mock.receivedArticles().size(), 0);
    auto *all = window->findChild<QPushButton *>("postAllTabsButton");
    auto *stop = window->findChild<QPushButton *>("stopAllTabsButton");
    QVERIFY(first->canSubmit() && second->canSubmit());
    QVERIFY(all->isEnabled());
    QVERIFY(!stop->isEnabled());
    const auto sources = first->previewFiles();
    const auto nzb = first->findChild<QLineEdit *>("nzbFileEdit")->text();
    const auto password = first->findChild<QLineEdit *>("nzbPassEdit")->text();
    // An unchanged configuration may fail repeatedly without locking the tabs.
    all->click();
    QTRY_VERIFY(!ngPost.hasPostingJobs() && first->canSubmit() && second->canSubmit());
    QCOMPARE(first->previewFiles(), sources);
    QCOMPARE(first->findChild<QLineEdit *>("nzbFileEdit")->text(), nzb);
    QCOMPARE(first->findChild<QLineEdit *>("nzbPassEdit")->text(), password);
    fixTheTool();
    all->click();
    QVERIFY(stop->isEnabled());
    // Sent, with the queue engine their tabs go with them.
    const auto finished = [](const QPointer<PostingWidget> &post) {
        return queueTabs() ? post.isNull() : post->isPostingFinished();
    };
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs() && finished(first) && finished(second),
                             10000);
    QVERIFY(!mock.receivedArticles().isEmpty());
    QVERIFY(queueTabs() || (!first->canSubmit() && !second->canSubmit()));
    QVERIFY(!all->isEnabled() && !stop->isEnabled());
    QCOMPARE(tabs->count(), queueTabs() ? 4 : 5);
    QVERIFY(ngPost.historyService()->flush(&error));
    const auto history = ngPost.historyService()->listPosts({}, &error);
    QCOMPARE(history.size(), 6);
    int successes = 0;
    for (const auto &post : history)
        successes += post.status == "success";
    QCOMPARE(successes, 2);
}

void TestMainWindow::preparation_retry_restores_sources_after_packing()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    const QString helper = sandbox.rootPath() + "/ngpost-recording-retry-source"
#ifdef Q_OS_WIN
        + ".exe"
#endif
        ;
    QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), helper));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              shutdownTestConfig(sandbox.rootPath(), mock.port())
                                  + QString("TMP_DIR = %1\nRAR_SOURCE = custom\nRAR_PATH = %2\n")
                                        .arg(sandbox.rootPath(), helper),
                              &error);
    QVERIFY2(window, qPrintable(error));
    QPointer<PostingWidget> post = window->addNewQuickTab();
    const QString source = sandbox.rootPath() + "/source.bin";
    QVERIFY(addShutdownTestFile(post, source));
    post->findChild<QCheckBox *>("compressCB")->setChecked(true);
    post->findChild<QCheckBox *>("par2CB")->setChecked(false);
    post->findChild<QLineEdit *>("compressNameEdit")->setText("retry-archive");
    auto *nzb = post->findChild<QLineEdit *>("nzbFileEdit");
    nzb->setText(sandbox.rootPath() + "/missing/output.nzb");
    post->onPostFiles();
    QTRY_VERIFY(!ngPost.hasPostingJobs() && post->isPostingFinished());
    QVERIFY(post->canSubmit());
    QCOMPARE(mock.receivedArticles().size(), 0);
    QCOMPARE(post->previewFiles(), QFileInfoList{ QFileInfo(source) });
    nzb->setText(sandbox.rootPath() + "/fixed.nzb");
    // Individual retry uses the restored sources too.
    post->findChild<QPushButton *>("postButton")->click();
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs() && postingFinished(post), 10000);
    QVERIFY2(!mock.receivedArticles().isEmpty(),
             qPrintable(window->findChild<QTextBrowser *>("logBrowser")->toPlainText()));
    QVERIFY(!post || !post->canSubmit());
    QVERIFY(QFile::exists(source));
}

void TestMainWindow::posting_controls_do_not_overlap_tab_scrollers()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QWidget *corner = tabs->cornerWidget(Qt::TopRightCorner);
    QVERIFY(corner);
    for (int i = 0; i < 20; ++i)
        window->addNewQuickTab();
    window->show();
    for (const QString &language : { QString("fr"), QString("en"), QString("de") }) {
        ngPost.changeLanguage(language);
        for (int width : { 900, 1200 }) {
            window->resize(width, 800);
            QCoreApplication::processEvents();
            const QRect controls(corner->mapTo(tabs, QPoint()), corner->size());
            int visibleScrollers = 0;
            for (auto *button : tabs->tabBar()->findChildren<QToolButton *>()) {
                if (!button->isVisible())
                    continue;
                ++visibleScrollers;
                const QRect arrow(button->mapTo(tabs, QPoint()), button->size());
                QVERIFY2(!arrow.intersects(controls),
                         qPrintable(QString("%1 at %2px: arrow [%3,%4], controls [%5,%6]")
                                        .arg(language)
                                        .arg(width)
                                        .arg(arrow.left())
                                        .arg(arrow.right())
                                        .arg(controls.left())
                                        .arg(controls.right())));
                QVERIFY(tabs->rect().contains(arrow));
            }
            QCOMPARE(visibleScrollers, 2);
        }
    }
}

void TestMainWindow::new_quick_tab_button_stays_visible_and_answers_ctrl_t()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *add = window->findChild<QToolButton *>("newQuickTabButton");
    QVERIFY(tabs && add);
    // Ctrl+T itself: QKeySequence::AddTab is Ctrl+Shift+N under KDE.
    const QKeySequence ctrlT(Qt::CTRL | Qt::Key_T);
    QCOMPARE(add->defaultAction()->shortcut(), ctrlT);
    QVERIFY(add->toolTip().contains(ctrlT.toString(QKeySequence::NativeText)));
    for (int i = 0; i < 20; ++i)
        window->addNewQuickTab();
    window->resize(900, 800);
    window->show();
    window->activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(window));

    // Scrolled all the way left, then all the way right: the "+" never moves.
    QTabBar *bar = tabs->tabBar();
    tabs->setCurrentIndex(tabs->count() - 1);
    QCoreApplication::processEvents();
    const QRect addRect(add->mapTo(window, QPoint()), add->size());
    for (int index : { quickAt(), static_cast<int>(tabs->count()) - 1 }) {
        tabs->setCurrentIndex(index);
        QCoreApplication::processEvents();
        QVERIFY(add->isVisible());
        QCOMPARE(QRect(add->mapTo(window, QPoint()), add->size()), addRect);
    }

    tabs->setCurrentIndex(quickAt());
    add->click();
    QCOMPARE(tabs->count(), 24 + queueTabs());
    auto *clicked = qobject_cast<PostingWidget *>(tabs->currentWidget());
    QVERIFY(clicked);
    QCOMPARE(tabs->currentIndex(), tabs->count() - 1); // at the end of the bar
    QCOMPARE(clicked->jobNumber(), 22u);
    QTRY_VERIFY(bar->rect().contains(bar->tabRect(bar->currentIndex())));

    tabs->setCurrentIndex(0);
    QTest::keySequence(window, ctrlT);
    QCOMPARE(tabs->count(), 25 + queueTabs());
    auto *typed = qobject_cast<PostingWidget *>(tabs->currentWidget());
    QVERIFY(typed && typed != clicked);
    QCOMPARE(typed->jobNumber(), 23u);
}

void TestMainWindow::full_tab_bar_shrinks_quick_posts_but_keeps_their_number()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QTabBar *bar = tabs->tabBar();
    window->addNewQuickTab();
    if (queueTabs()) // a count of several digits (design 154)
        tabs->setTabText(0, QStringLiteral("Queue (1284)"));
    window->resize(1600, 800);
    window->show();
    tabs->setCurrentIndex(quickAt()); // the same tab in front for both measures
    QCoreApplication::processEvents();
    const int queueWidth = bar->tabRect(0).width();
    const int historyWidth = bar->tabRect(historyAt()).width();
    const int autoWidth = bar->tabRect(autoAt()).width();
    const int quickWidth = bar->tabRect(quickAt() + 1).width();

    for (int i = 0; i < 20; ++i)
        window->addNewQuickTab();
    window->resize(900, 800);
    tabs->setCurrentIndex(quickAt());
    QCoreApplication::processEvents();
    QCOMPARE(bar->tabRect(0).width(), queueWidth);
    QCOMPARE(bar->tabRect(historyAt()).width(), historyWidth);
    QCOMPARE(bar->tabRect(autoAt()).width(), autoWidth);
    QVERIFY(bar->tabRect(quickAt() + 1).width() < quickWidth);

    QFont bold = bar->font();
    bold.setBold(true);
    const QFontMetrics metrics(bold);
    for (int index = quickAt(); index < tabs->count(); ++index) {
        const QString text = tabs->tabText(index);
        const QString number = text.mid(text.lastIndexOf('#'));
        const int least = metrics.horizontalAdvance(QChar(0x2026) + number)
            + bar->iconSize().width();
        QVERIFY2(bar->tabRect(index).width() >= least,
                 qPrintable(QString("%1: %2px, needs %3px")
                                .arg(text)
                                .arg(bar->tabRect(index).width())
                                .arg(least)));
    }
}

namespace
{
QImage iconImage(const QIcon &icon)
{
    return icon.pixmap(32, 32).toImage();
}
} // namespace

void TestMainWindow::posting_control_icons_follow_the_palette()
{
    using queueicons::Glyph;
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    auto *add = window->findChild<QToolButton *>("newQuickTabButton");
    auto *pause = window->findChild<QPushButton *>("pauseButton");
    auto *stop = window->findChild<QPushButton *>("stopAllTabsButton");
    QVERIFY(add && pause && stop);
    const auto systemLook = qScopeGuard([window] { window->applyUiTheme("auto"); });
    QImage light;
    for (const QString theme : { "light", "dark", "light" }) {
        window->applyUiTheme(theme);
        QCOMPARE(iconImage(add->icon()), iconImage(queueicons::inkIcon(Glyph::Plus)));
        QCOMPARE(iconImage(pause->icon()), iconImage(queueicons::inkIcon(Glyph::Pause)));
        QCOMPARE(iconImage(stop->icon()), iconImage(queueicons::inkIcon(Glyph::Stop)));
        if (light.isNull())
            light = iconImage(stop->icon());
        QCOMPARE(iconImage(stop->icon()) == light, theme == "light");
    }
}

void TestMainWindow::tab_scroll_arrows_ctrl_click_run_to_either_end()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QTabBar *bar = tabs->tabBar();
    auto *left = bar->findChild<QToolButton *>("ScrollLeftButton");
    auto *right = bar->findChild<QToolButton *>("ScrollRightButton");
    QVERIFY(left && right);
    const QString ctrl = QKeySequence(Qt::CTRL).toString(QKeySequence::NativeText);
    QVERIFY(left->toolTip().contains(ctrl));
    QVERIFY(right->toolTip().contains(ctrl));
    ngPost.changeLanguage("fr");
    QCoreApplication::processEvents();
    QVERIFY(left->toolTip().contains(QString("%1clic").arg(ctrl)));
    ngPost.changeLanguage("en");

    for (int i = 0; i < 20; ++i)
        window->addNewQuickTab();
    window->resize(900, 800);
    window->show();
    tabs->setCurrentIndex(12);
    QCoreApplication::processEvents();
    const int last = tabs->count() - 1;
    QVERIFY(left->isEnabled() && right->isEnabled());

    QTest::mouseClick(right, Qt::LeftButton, Qt::ControlModifier);
    QVERIFY(!right->isEnabled());
    QVERIFY(bar->rect().contains(bar->tabRect(last)));
    QCOMPARE(tabs->currentIndex(), 12);

    QTest::mouseClick(left, Qt::LeftButton, Qt::ControlModifier);
    QVERIFY(!left->isEnabled());
    QVERIFY(bar->tabRect(0).left() >= 0);
    if (queueTabs())
        QCOMPARE(tabs->widget(0), window->queueTab());
    QCOMPARE(tabs->currentIndex(), 12);

    // A plain click still scrolls one step at a time.
    QTest::mouseClick(right, Qt::LeftButton);
    QVERIFY(left->isEnabled() && right->isEnabled());
}

void TestMainWindow::double_click_on_the_empty_tab_strip_opens_a_tab()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QTabBar *bar = tabs->tabBar();
    QVERIFY(QString(window->findChild<QToolButton *>("newQuickTabButton")->toolTip())
                .contains("double-click"));
    window->resize(1400, 800);
    window->show();
    QCoreApplication::processEvents();
    // The strip shows once there are several drafts; the pages of the rail have
    // no tab in it.
    window->addNewQuickTab();
    QCoreApplication::processEvents();

    // On a tab: nothing new, and that tab is not closed or changed either.
    QTest::mouseDClick(bar, Qt::LeftButton, {}, bar->tabRect(quickAt()).center());
    QCOMPARE(tabs->count(), 4 + queueTabs());

    // Past the last tab and its "+", before the corner widget: the tab widget itself.
    const QRect strip = bar->geometry();
    const QWidget *add = window->findChild<QToolButton *>("newQuickTabButton");
    const QPoint empty(add->mapTo(tabs, QPoint(add->width() + 30, 0)).x(), strip.center().y());
    QVERIFY(empty.x() < tabs->cornerWidget(Qt::TopRightCorner)->geometry().left());
    QCOMPARE(tabs->childAt(empty), nullptr);
    QTest::mouseDClick(tabs, Qt::LeftButton, {}, empty);
    QCOMPARE(tabs->count(), 5 + queueTabs());
    auto *added = qobject_cast<PostingWidget *>(tabs->currentWidget());
    QVERIFY(added);
    QCOMPARE(added->jobNumber(), 3u);

    // Not with the right button, and not below the strip.
    QTest::mouseDClick(tabs, Qt::RightButton, {}, empty);
    QTest::mouseDClick(tabs, Qt::LeftButton, {}, QPoint(empty.x(), strip.bottom() + 3));
    QCOMPARE(tabs->count(), 5 + queueTabs());
}

void TestMainWindow::startup_tab_bar_reports_double_clicks_off_its_tabs()
{
    StartupTabBar bar;
    bar.addTab("History");
    bar.addTab("Quick Post #1");
    bar.setExpanding(false);
    bar.resize(bar.tabRect(1).right() + 200, bar.sizeHint().height());
    bar.show();
    QSignalSpy spy(&bar, &StartupTabBar::emptyAreaDoubleClicked);
    QSignalSpy onTab(&bar, &QTabBar::tabBarDoubleClicked);

    QTest::mouseDClick(&bar, Qt::LeftButton, {}, bar.tabRect(0).center());
    QCOMPARE(spy.count(), 0);
    QCOMPARE(onTab.count(), 1);

    const QPoint empty(bar.tabRect(1).right() + 100, bar.height() / 2);
    QCOMPARE(bar.tabAt(empty), -1);
    QTest::mouseDClick(&bar, Qt::RightButton, {}, empty);
    QCOMPARE(spy.count(), 0);
    QTest::mouseDClick(&bar, Qt::LeftButton, {}, empty);
    QCOMPARE(spy.count(), 1);
}

void TestMainWindow::tabs_match_posting_controls_height()
{
    HomeSandbox sandbox;
    // Zooming sets the application font: the slots after this one must not
    // inherit the last zoom level.
    const QFont appFont = QApplication::font();
    const auto restoreFont = qScopeGuard([&appFont] { QApplication::setFont(appFont); });
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *all = window->findChild<QPushButton *>("postAllTabsButton");
    auto *add = window->findChild<QToolButton *>("newQuickTabButton");
    QVERIFY(tabs && all && add);
    // Enough tabs for the scroll arrows to show.
    for (int i = 0; i < 20; ++i)
        window->addNewQuickTab();
    window->resize(900, 800);
    window->show();
    // The tabs, their arrows, the "+" and the buttons beside them stand on one
    // line, whatever the zoom.
    QTabBar *bar = tabs->tabBar();
    for (int zoom : { 100, 130, 80 }) {
        window->applyUiZoom(zoom);
        QCoreApplication::processEvents();
        const int height = all->sizeHint().height();
        const int middle = bar->geometry().center().y();
        const auto offLine = [tabs, middle](const QWidget *widget) {
            return qAbs(widget->mapTo(tabs, widget->rect().center()).y() - middle);
        };
        QTRY_VERIFY2(offLine(all) <= 2, qPrintable(QString::number(offLine(all))));
        QVERIFY2(offLine(add) <= 2, qPrintable(QString::number(offLine(add))));
        QCOMPARE(all->height(), height);
        QVERIFY(bar->height() >= height);
        QVERIFY(tabs->rect().contains(QRect(add->mapTo(tabs, QPoint()), add->size())));
        QCOMPARE(bar->tabRect(quickAt()).height(), bar->height());
        int visibleScrollers = 0;
        for (auto *arrow : bar->findChildren<QToolButton *>()) {
            if (!arrow->isVisible())
                continue;
            ++visibleScrollers;
            QCOMPARE(arrow->height(), bar->height());
        }
        QCOMPARE(visibleScrollers, 2);
        const auto directory = qEnvironmentVariable("NGPOST_TEST_SCREENSHOT_DIR");
        if (!directory.isEmpty()) {
            QVERIFY(QDir().mkpath(directory));
            const QRect strip(0, 0, tabs->width(), height + 12);
            QVERIFY(tabs->grab(strip).save(QString("%1/tabs-%2.png").arg(directory).arg(zoom)));
        }
    }
}

void TestMainWindow::posting_widget_copies_the_name_and_the_password()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));

    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QVERIFY(tabs);
    auto *post = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QVERIFY(post);

    auto *compressEdit = post->findChild<QLineEdit *>("compressNameEdit");
    auto *passEdit = post->findChild<QLineEdit *>("nzbPassEdit");
    QVERIFY(compressEdit);
    QVERIFY(passEdit);

    // Beside each field, a button that says what it copies.
    auto *copyName = post->findChild<QPushButton *>("copyNameButton");
    auto *copyPass = post->findChild<QPushButton *>("copyPassButton");
    QVERIFY(copyName && copyPass);
    for (const QPushButton *button : { copyName, copyPass }) {
        QVERIFY(!button->icon().isNull());
        QVERIFY(!button->toolTip().isEmpty() && !button->accessibleName().isEmpty());
        QCOMPARE(button->cursor().shape(), Qt::PointingHandCursor);
    }
    post->findChild<QCheckBox *>("compressCB")->setChecked(true);
    post->findChild<QCheckBox *>("nzbPassCB")->setChecked(true);

    // Test copying archive name
    QApplication::clipboard()->setText(QStringLiteral("initial_clipboard"));
    compressEdit->setText(QStringLiteral("my_sample_archive"));
    copyName->click();
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("my_sample_archive"));

    // Test copying password
    passEdit->setText(QStringLiteral("my_secret_pass_456"));
    copyPass->click();
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("my_secret_pass_456"));

    // Empty edit does not overwrite clipboard
    passEdit->clear();
    copyPass->click();
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("my_secret_pass_456"));

    // Another tab copies its own.
    auto *secondPost = window->addNewQuickTab();
    QVERIFY(secondPost);
    auto *secCompressEdit = secondPost->findChild<QLineEdit *>("compressNameEdit");
    QVERIFY(secCompressEdit);
    secondPost->findChild<QCheckBox *>("compressCB")->setChecked(true);
    secCompressEdit->setText(QStringLiteral("second_tab_archive"));
    secondPost->findChild<QPushButton *>("copyNameButton")->click();
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("second_tab_archive"));
}

void TestMainWindow::pending_clock_icon_adapts_to_dark_mode()
{
    // 1. Static and path helpers
    QCOMPARE(MainWindow::pendingColor(false), QColor(Qt::darkBlue));
    QCOMPARE(MainWindow::pendingColor(true), QColor(0x66, 0xAA, 0xFF));
    QCOMPARE(MainWindow::pendingIconPath(false), QStringLiteral(":/icons/pending.png"));
    QCOMPARE(MainWindow::pendingIconPath(true), QStringLiteral(":/icons/pending_light.png"));

    // 2. Icon color rendering verification
    const auto hasLightBlue = [](const QIcon &icon) {
        const QImage img = icon.pixmap(24, 24).toImage();
        for (int y = 0; y < img.height(); ++y)
            for (int x = 0; x < img.width(); ++x) {
                const QColor c = img.pixelColor(x, y);
                if (c.alpha() > 200 && c.red() > 80 && c.green() > 150 && c.blue() > 230)
                    return true;
            }
        return false;
    };
    const auto hasDarkBlue = [](const QIcon &icon) {
        const QImage img = icon.pixmap(24, 24).toImage();
        for (int y = 0; y < img.height(); ++y)
            for (int x = 0; x < img.width(); ++x) {
                const QColor c = img.pixelColor(x, y);
                if (c.alpha() > 200 && c.red() < 50 && c.green() < 50 && c.blue() > 200)
                    return true;
            }
        return false;
    };

    QVERIFY(!hasLightBlue(MainWindow::pendingIcon(false)));
    QVERIFY(hasDarkBlue(MainWindow::pendingIcon(false)));
    QVERIFY(hasLightBlue(MainWindow::pendingIcon(true)));
    QVERIFY(!hasDarkBlue(MainWindow::pendingIcon(true)));

    // 3. Tab integration with theme switching
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, shutdownTestConfig(sandbox.rootPath(), mock.port()), &error);
    QVERIFY2(window, qPrintable(error));

    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QVERIFY(tabs);
    auto *first = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QVERIFY(first);

    const auto systemLook = qScopeGuard([window] { window->applyUiTheme("auto"); });

    // Set dark theme first
    window->applyUiTheme("dark");
    QCoreApplication::processEvents();

    QVERIFY(window->isDarkMode());
    QCOMPARE(window->pendingColor(), QColor(0x66, 0xAA, 0xFF));
    QVERIFY(hasLightBlue(window->pendingIcon()));

    // Submit first job (active), then second job (pending)
    const QString sample1 = sandbox.rootPath() + "/sample1.bin";
    QFile f1(sample1);
    QVERIFY(f1.open(QIODevice::WriteOnly));
    f1.write("payload1");
    f1.close();
    first->addPath(sample1, 0);

    auto *second = window->addNewQuickTab();
    QVERIFY(second);
    const QString sample2 = sandbox.rootPath() + "/sample2.bin";
    QFile f2(sample2);
    QVERIFY(f2.open(QIODevice::WriteOnly));
    f2.write("payload2");
    f2.close();
    second->addPath(sample2, 0);

    first->postFiles(true);
    ngPost.pause(); // Hold the queue before the first queued start is processed.
    second->postFiles(true);
    QVERIFY(openQueuedTab(window, second)); // the queue engine: its tab left the bar

    const int secondIdx = tabs->indexOf(second);
    QCOMPARE(second->findChild<QPushButton *>("postButton")->text(),
             QStringLiteral("Cancel Posting"));

    // In dark mode, pending tab must display light blue clock icon
    QVERIFY(hasLightBlue(tabs->tabIcon(secondIdx)));
    QVERIFY(!hasDarkBlue(tabs->tabIcon(secondIdx)));

    // Switch to light mode: tab icon must change to dark blue clock
    window->applyUiTheme("light");
    QCoreApplication::processEvents();

    QVERIFY(!window->isDarkMode());
    QCOMPARE(window->pendingColor(), QColor(Qt::darkBlue));
    QVERIFY(hasDarkBlue(tabs->tabIcon(secondIdx)));
    QVERIFY(!hasLightBlue(tabs->tabIcon(secondIdx)));

    // Switch back to dark mode: tab icon must return to light blue clock
    window->applyUiTheme("dark");
    QCoreApplication::processEvents();

    QVERIFY(hasLightBlue(tabs->tabIcon(secondIdx)));
    QVERIFY(!hasDarkBlue(tabs->tabIcon(secondIdx)));

    // Cancel pending and active jobs before exiting
    second->findChild<QPushButton *>("postButton")->click();
    first->findChild<QPushButton *>("postButton")->click();
    QTRY_VERIFY(!ngPost.hasPostingJobs());
    QCOMPARE(mock.receivedArticles().size(), 0);
}

void TestMainWindow::copy_feedback_recovers_after_repeated_clicks()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    auto *post = window->addNewQuickTab();
    post->findChild<QCheckBox *>("compressCB")->setChecked(true);
    post->findChild<QCheckBox *>("nzbPassCB")->setChecked(true);
    auto *edit = post->findChild<QLineEdit *>("nzbPassEdit");
    auto *button = post->findChild<QPushButton *>("copyPassButton");
    QVERIFY(button && button->isEnabled());
    edit->setText("repeat-copy-password");
    const auto original = button->icon().pixmap(24, 24).toImage();
    button->click();
    QCOMPARE(QApplication::clipboard()->text(), edit->text());
    QVERIFY(window->statusBar()->currentMessage().isEmpty());
    QVERIFY(button->icon().pixmap(24, 24).toImage() != original);
    button->click();
    QTest::qWait(1500);
    QCOMPARE(button->icon().pixmap(24, 24).toImage(), original);
    // Closing the tab while feedback is active must safely destroy its timer.
    button->click();
    QPointer<PostingWidget> closed(post);
    window->closeTab(post);
    QTRY_VERIFY(closed.isNull());
    QTest::qWait(1300);
}

void TestMainWindow::auto_post_pending_rows_follow_palette_changes()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    auto *automatic = window->findChild<AutoPostWidget *>();
    QVERIFY(automatic);
    auto *list = automatic->findChild<QListWidget *>("filesList");
    list->addItem("monitoring folder");
    const QString completedPath = sandbox.rootPath() + "/complete.bin";
    automatic->newFileToProcess(QFileInfo(completedPath));
    auto *completed = list->item(list->count() - 1);
    automatic->updateFinishedJob(completedPath, 1, 1, 0);
    QCOMPARE(completed->foreground().color(), MainWindow::sDoneOKColor);
    automatic->newFileToProcess(QFileInfo(sandbox.rootPath() + "/pending.bin"));
    auto *pending = list->item(list->count() - 1);
    const auto systemLook = qScopeGuard([window] { window->applyUiTheme("auto"); });
    for (bool dark : { true, false, true }) {
        window->applyUiTheme(dark ? "dark" : "light");
        QCoreApplication::processEvents();
        QCOMPARE(pending->foreground().color(), MainWindow::pendingColor(dark));
        QCOMPARE(completed->foreground().color(), MainWindow::sDoneOKColor);
        automatic->newFileToProcess(QFileInfo(sandbox.rootPath() + "/another.bin"));
        QCOMPARE(list->item(list->count() - 1)->foreground().color(),
                 MainWindow::pendingColor(dark));
    }
}

void TestMainWindow::canceled_job_ignores_queued_file_notifications()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "100" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, shutdownTestConfig(sandbox.rootPath(), mock.port()), &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *post = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QVERIFY(addShutdownTestFile(post, sandbox.rootPath() + "/late.bin"));
    PostingJobOptions options;
    options.files = post->previewFiles();
    options.grpList = { "alt.binaries.test" };
    options.from = "test@example.invalid";
    options.nzbFilePath = sandbox.rootPath() + "/late.nzb";
    QPointer<PostingJob> job = new PostingJob(&ngPost, options, post);
    post->attachResumeJob(job, options.files, true);
    QVERIFY(ngPost.startPostingJob(job));
    QTRY_VERIFY(job->startedAtWall().isValid());
    QSignalSpy finished(job, &PostingJob::postingFinished);
    QSignalSpy filePosted(job, &PostingJob::filePosted);
    auto *lateFile = new NntpFile(job, options.files.first(), 1, 1, 1, options.grpList);
    lateFile->setParent(job);
    QVERIFY(connect(lateFile,
                    SIGNAL(allArticlesArePosted()),
                    job,
                    SLOT(onNntpFilePosted()),
                    Qt::QueuedConnection));
    QVERIFY(connect(lateFile,
                    SIGNAL(errorReadingFile()),
                    job,
                    SLOT(onNntpErrorReading()),
                    Qt::QueuedConnection));
    // The worker's notifications are already queued when cancellation closes the NZB.
    emit lateFile->allArticlesArePosted();
    emit lateFile->errorReadingFile();
    job->onStopPosting();
    QCOMPARE(finished.count(), 1);
    QCoreApplication::sendPostedEvents(job, QEvent::MetaCall);
    QCOMPARE(filePosted.count(), 0);
    QCOMPARE(finished.count(), 1);
    QVERIFY(!job->hasPostFinishedSuccessfully());
    QTRY_VERIFY(!ngPost.hasPostingJobs());
}

void TestMainWindow::post_splitter_log_toggle_button_collapses_and_restores()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    window->show();
    QCoreApplication::processEvents();

    QPushButton *btn = window->logToggleBtnForTest();
    QVERIFY(btn);
    auto *splitter = window->findChild<QSplitter *>("postSplitter");
    QVERIFY(splitter);
    QCOMPARE(splitter->count(), 2);
    QVERIFY(btn->isVisible());
    QCOMPARE(window->childAt(btn->mapTo(window, btn->rect().center())), btn);
    // Collapsed by default on fresh boot
    QVERIFY(window->isLogBoxCollapsedForTest());
    QVERIFY(!btn->isChecked());
    QCOMPARE(btn->toolTip(), MainWindow::tr("Open Posting Log"));

    QTest::mouseClick(window->windowHandle(),
                      Qt::LeftButton,
                      Qt::NoModifier,
                      btn->mapTo(window, btn->rect().center()));
    QCoreApplication::processEvents();
    QVERIFY(btn->isVisible());
    QCOMPARE(window->childAt(btn->mapTo(window, btn->rect().center())), btn);
    QVERIFY(!window->isLogBoxCollapsedForTest());
    QVERIFY(btn->isChecked());
    QCOMPARE(btn->toolTip(), MainWindow::tr("Close Posting Log"));

    QTest::mouseClick(window->windowHandle(),
                      Qt::LeftButton,
                      Qt::NoModifier,
                      btn->mapTo(window, btn->rect().center()));
    QCoreApplication::processEvents();
    QVERIFY(btn->isVisible());
    QCOMPARE(window->childAt(btn->mapTo(window, btn->rect().center())), btn);
    QVERIFY(window->isLogBoxCollapsedForTest());
    QVERIFY(!btn->isChecked());
    QCOMPARE(btn->toolTip(), MainWindow::tr("Open Posting Log"));
}

void TestMainWindow::log_box_auto_opens_on_error_and_persists_state()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    window->show();
    QCoreApplication::processEvents();

    QVERIFY(window->isLogBoxCollapsedForTest());

    // Calling logError auto-opens the collapsed log box
    window->logError("Simulated posting error");
    QCoreApplication::processEvents();
    QVERIFY(!window->isLogBoxCollapsedForTest());
    QVERIFY(window->logToggleBtnForTest()->isChecked());

    // Boot a second window in same sandbox to verify persisted open state
    NgPost ngPost2(argc, argv);
    auto *window2 = bootWindow(ngPost2, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window2, qPrintable(error));
    window2->show();
    QCoreApplication::processEvents();
    QVERIFY(!window2->isLogBoxCollapsedForTest());

    // Collapse in second window and verify it persists to a third window
    window2->logToggleBtnForTest()->click();
    QCoreApplication::processEvents();
    QVERIFY(window2->isLogBoxCollapsedForTest());

    NgPost ngPost3(argc, argv);
    auto *window3 = bootWindow(ngPost3, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window3, qPrintable(error));
    window3->show();
    QCoreApplication::processEvents();
    QVERIFY(window3->isLogBoxCollapsedForTest());
}

void TestMainWindow::posting_panes_remain_resizable()
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 3, 0)
    QTest::failOnWarning("This plugin supports grabbing the mouse only for popup windows");
#endif
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    window->resize(2500, 950);
    window->show();
    QCoreApplication::processEvents();

    auto *posting = window->findChild<QSplitter *>("postSplitter");
    QVERIFY(posting);
    QCOMPARE(posting->count(), 2);
    QVERIFY(posting->maximumHeight() > 800);
    const auto drag = [window](QSplitterHandle *handle, const QPoint &delta) {
        const QPoint point = handle->orientation() == Qt::Horizontal
            ? QPoint(handle->width() / 2, 10)
            : QPoint(10, handle->height() / 2);
        const QPoint start = handle->mapTo(window, point);
        QTest::mousePress(window->windowHandle(), Qt::LeftButton, Qt::NoModifier, start);
        QTest::mouseMove(window->windowHandle(), start + delta);
        QTest::mouseRelease(window->windowHandle(), Qt::LeftButton, Qt::NoModifier, start + delta);
        QCoreApplication::processEvents();
    };
    // Reload the active style: KDE reinstalls its splitter input filters.
    const QString styleName = QApplication::style()->objectName();
    auto *reloadedStyle = QStyleFactory::create(styleName);
    QVERIFY(reloadedStyle);
    QApplication::setStyle(reloadedStyle);
    QCoreApplication::processEvents();
    QCOMPARE(QApplication::style()->objectName(), styleName);

    window->logToggleBtnForTest()->click();
    QCoreApplication::processEvents();
    const int originalWidth = posting->sizes().at(1);
    drag(posting->handle(1), QPoint(-80, 0));
    QVERIFY(posting->sizes().at(1) > originalWidth + 40);
    const int expandedWidth = posting->sizes().at(1);
    window->logToggleBtnForTest()->click();
    window->resize(2500, 1000);
    QCoreApplication::processEvents();
    auto *button = window->logToggleBtnForTest();
    QVERIFY(button->isVisible());
    QCOMPARE(window->childAt(button->mapTo(window, button->rect().center())), button);
    QTest::mouseClick(window->windowHandle(),
                      Qt::LeftButton,
                      Qt::NoModifier,
                      button->mapTo(window, button->rect().center()));
    QCoreApplication::processEvents();
    QVERIFY(qAbs(posting->sizes().at(1) - expandedWidth) < 10);
    const int openMinimumWidth = window->minimumSizeHint().width();
    drag(posting->handle(1), QPoint(posting->sizes().at(1) + posting->handleWidth() / 2, 0));
    QVERIFY(window->isLogBoxCollapsedForTest());
    QVERIFY(!button->isChecked());
    QVERIFY(button->isVisible());
    QVERIFY(window->minimumSizeHint().width() < openMinimumWidth);
    window->resize(window->minimumSizeHint());
    QCoreApplication::processEvents();
    QCOMPARE(window->childAt(button->mapTo(window, button->rect().center())), button);
    QTest::mouseClick(window->windowHandle(),
                      Qt::LeftButton,
                      Qt::NoModifier,
                      button->mapTo(window, button->rect().center()));
    QCoreApplication::processEvents();
    QVERIFY(!window->isLogBoxCollapsedForTest());
    QVERIFY(posting->sizes().at(1) > 0);
}

void TestMainWindow::log_box_restores_width_after_restart()
{
    HomeSandbox sandbox;
    QDir().mkpath(PathHelper::configDir());
    QSettings settings(PathHelper::configDir() + "/ngPost_gui.ini", QSettings::IniFormat);
    settings.setValue("MainWindow/logBoxCollapsed", true);
    settings.setValue("MainWindow/logBoxWidth", 420);
    settings.sync();
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    window->resize(2500, 950);
    window->show();
    QCoreApplication::processEvents();
    auto *splitter = window->findChild<QSplitter *>("postSplitter");
    QVERIFY(splitter);
    QVERIFY(window->isLogBoxCollapsedForTest());
    window->logToggleBtnForTest()->click();
    QCoreApplication::processEvents();
    QVERIFY(qAbs(splitter->sizes().at(1) - 420) < 10);

    NgPost ngPost2(argc, argv);
    auto *window2 = bootWindow(ngPost2, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window2, qPrintable(error));
    window2->resize(2500, 950);
    window2->show();
    QCoreApplication::processEvents();
    QVERIFY(!window2->isLogBoxCollapsedForTest());
    auto *splitter2 = window2->findChild<QSplitter *>("postSplitter");
    QVERIFY(splitter2);
    QVERIFY(qAbs(splitter2->sizes().at(1) - 420) < 10);
}

void TestMainWindow::ui_zoom_control_adjusts_font_and_persists_setting()
{
    HomeSandbox sandbox;
    // Zooming sets the application font: the slots after this one must not
    // inherit the last zoom level.
    const QFont appFont = QApplication::font();
    const auto restoreFont = qScopeGuard([&appFont] { QApplication::setFont(appFont); });
    MainWindow window;
    window.show();
    QCoreApplication::processEvents();
    QToolButton *zoomBtn = window.zoomButton();
    QVERIFY(zoomBtn);
    QCOMPARE(zoomBtn->text(), QStringLiteral("100 %"));

    QWidget *popup = window.zoomPopup();
    QVERIFY(popup);
    QVERIFY(!popup->isVisible());

    // Toggle popup open
    zoomBtn->click();
    QCoreApplication::processEvents();
    QVERIFY(popup->isVisible());
    QCOMPARE(popup->parent(), &window);
    // Above the button, which sits in the status bar: compare in the window's
    // coordinates, not in those of two different parents.
    QVERIFY(popup->geometry().bottom() < zoomBtn->mapTo(&window, QPoint(0, 0)).y());

    // A press inside the popup, even on a label that lets it through to its
    // parents, leaves it open.
    auto *popupLabel = popup->findChild<QLabel *>(QStringLiteral("zoomValueLabel"));
    QVERIFY(popupLabel);
    QTest::mouseClick(popupLabel, Qt::LeftButton);
    QCoreApplication::processEvents();
    QVERIFY(popup->isVisible());

    // Test dismissal by clicking outside
    QTest::mouseClick(&window, Qt::LeftButton, Qt::NoModifier, QPoint(10, 10));
    QCoreApplication::processEvents();
    QVERIFY(!popup->isVisible());

    // Reopen and test dismissal via Escape
    zoomBtn->click();
    QCoreApplication::processEvents();
    QVERIFY(popup->isVisible());
    QTest::keyClick(&window, Qt::Key_Escape);
    QCoreApplication::processEvents();
    QVERIFY(!popup->isVisible());

    // Open again to test slider and scaling
    zoomBtn->click();
    QCoreApplication::processEvents();
    QVERIFY(popup->isVisible());

    QSlider *slider = window.zoomSlider();
    QVERIFY(slider);
    QCOMPARE(slider->value(), 100);

    // Change zoom via slider
    slider->setValue(125);
    QCoreApplication::processEvents();
    QCOMPARE(zoomBtn->text(), QStringLiteral("125 %"));

    // Reset button
    auto *resetBtn = popup->findChild<QPushButton *>(QStringLiteral("zoomResetBtn"));
    QVERIFY(resetBtn);
    resetBtn->click();
    QCoreApplication::processEvents();
    QCOMPARE(slider->value(), 100);
    QCOMPARE(zoomBtn->text(), QStringLiteral("100 %"));

    // Toggle popup closed
    zoomBtn->click();
    QCoreApplication::processEvents();
    QVERIFY(!popup->isVisible());

    // Test persistence when booted with an existing UI_ZOOM config
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    MainWindow *booted = bootWindow(ngPost, "GROUPS = alt.binaries.test\nUI_ZOOM = 130\n", &error);
    QVERIFY2(booted, qPrintable(error));
    QCOMPARE(ngPost.uiZoom(), 130u);
    QCOMPARE(booted->zoomButton()->text(), QStringLiteral("130 %"));
    QCOMPARE(booted->zoomSlider()->value(), 130);
    // ngPost owns the window it created and deletes it.
}

void TestMainWindow::display_mode_button_sits_before_the_zoom_and_keeps_its_choice()
{
    HomeSandbox sandbox;
    const QColor systemWindow = QApplication::palette().color(QPalette::Window);
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    MainWindow *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    // Never left to the tests after this one, whatever happens here.
    const auto systemLook = qScopeGuard([window] { window->applyUiTheme("auto"); });
    window->show();
    QVERIFY(QTest::qWaitForWindowExposed(window));
    const auto savedConfiguration = [] {
        QFile config(PathHelper::configFilePath());
        return config.open(QIODevice::ReadOnly | QIODevice::Text) ? config.readAll() : QByteArray();
    };
    QToolButton *theme = window->themeButton();
    QToolButton *zoom = window->zoomButton();
    QVERIFY(theme && zoom);
    // An icon, no text, in the status bar just before the zoom.
    QCOMPARE(theme->toolButtonStyle(), Qt::ToolButtonIconOnly);
    QVERIFY(theme->text().isEmpty());
    QVERIFY(!theme->icon().isNull());
    QCOMPARE(theme->parentWidget(), zoom->parentWidget());
    QVERIFY(theme->mapTo(window, QPoint()).x() < zoom->mapTo(window, QPoint()).x());
    QVERIFY(theme->toolTip().contains("Auto"));

    // A field under a style sheet keeps the palette it was polished with
    // unless polished again (a user saw the previous mode there).
    auto *field = window->findChild<QLineEdit *>("nzbFileEdit");
    QVERIFY(field);
    QVERIFY(!window->styleSheet().isEmpty());
    const auto follows = [field] {
        return field->palette().color(QPalette::Base)
            == QApplication::palette().color(QPalette::Base);
    };

    // Each click goes to the next mode: light, dark, then the system's.
    theme->click();
    QCOMPARE(ngPost.uiTheme(), QStringLiteral("light"));
    QVERIFY(QApplication::palette().color(QPalette::Window).lightness() >= 128);
    QVERIFY(follows());
    QVERIFY(theme->toolTip().contains("Light"));
    QTRY_VERIFY(savedConfiguration().contains("UI_THEME = light\n"));

    theme->click();
    QCOMPARE(ngPost.uiTheme(), QStringLiteral("dark"));
    QVERIFY(QApplication::palette().color(QPalette::Window).lightness() < 128);
    QVERIFY(follows());
    QTRY_VERIFY(savedConfiguration().contains("UI_THEME = dark\n"));

    // Auto: whichever of the two the system uses.
    theme->click();
    QCOMPARE(ngPost.uiTheme(), QStringLiteral("auto"));
    QCOMPARE(QApplication::palette().color(QPalette::Window),
             uitheme::colors(systemWindow.lightness() < 128).window);
    QVERIFY(follows());
    QTRY_VERIFY(savedConfiguration().contains("UI_THEME = auto\n"));
}

void TestMainWindow::display_mode_is_read_from_the_configuration()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    {
        NgPost ngPost(argc, argv);
        QString error;
        MainWindow *window = bootWindow(ngPost,
                                        "GROUPS = alt.binaries.test\nUI_THEME = Dark\n",
                                        &error);
        QVERIFY2(window, qPrintable(error));
        const auto systemLook = qScopeGuard([window] { window->applyUiTheme("auto"); });
        QCOMPARE(ngPost.uiTheme(), QStringLiteral("dark"));
        QVERIFY(QApplication::palette().color(QPalette::Window).lightness() < 128);
        QVERIFY(window->themeButton()->toolTip().contains("Dark"));
    }
    NgPost ngPost(argc, argv);
    QString error;
    MainWindow *window = bootWindow(ngPost,
                                    "GROUPS = alt.binaries.test\nUI_THEME = purple\n",
                                    &error);
    QVERIFY2(window, qPrintable(error));
    QVERIFY(window->findChild<QTextBrowser *>("logBrowser")
                ->toPlainText()
                .contains("UI_THEME must be auto, light or dark."));
    QCOMPARE(ngPost.uiTheme(), QStringLiteral("auto"));
    QVERIFY(window->themeButton()->toolTip().contains("Auto"));
}

void TestMainWindow::ui_zoom_is_saved_without_a_log_line()
{
    HomeSandbox sandbox;
    const QFont appFont = QApplication::font();
    const auto restoreFont = qScopeGuard([&appFont] { QApplication::setFont(appFont); });
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    MainWindow *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    auto *log = window->findChild<QTextBrowser *>(QStringLiteral("logBrowser"));
    QVERIFY(log);
    const QString announce("file has been updated");
    const int announced = log->toPlainText().count(announce);
    const auto savedConfig = [] {
        QFile config(PathHelper::configFilePath());
        return config.open(QIODevice::ReadOnly | QIODevice::Text) ? config.readAll() : QByteArray();
    };

    // The zoom is window layout, written as quietly as the window geometry.
    window->zoomSlider()->setValue(120);
    QTRY_VERIFY(savedConfig().contains("UI_ZOOM = 120\n"));
    QCOMPARE(log->toPlainText().count(announce), announced);

    // Every other save still says so.
    ngPost.saveConfig();
    QCOMPARE(log->toPlainText().count(announce), announced + 1);
}

void TestMainWindow::posting_widget_and_auto_post_auto_scroll_to_active_files()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    MainWindow *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));

    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QVERIFY(tabs);
    auto *quick = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QVERIFY(quick);
    auto *filesList = quick->findChild<QListWidget *>("filesList");
    QVERIFY(filesList);

    // Populate with 25 files
    for (int i = 0; i < 25; ++i)
        filesList->addItem(QStringLiteral("/path/to/test_file_%1.bin").arg(i, 2, 10, QChar('0')));

    QCOMPARE(filesList->count(), 25);

    // setPosting(): first file should become highlighted in sPostingColor
    quick->setPosting();
    QCOMPARE(filesList->item(0)->foreground().color(), window->sPostingColor);

    // File 0 completes: file 0 turns green and file 1 becomes sPostingColor
    quick->onFilePosted(QStringLiteral("/path/to/test_file_00.bin"), 10, 0);
    QCOMPARE(filesList->item(0)->foreground().color(), window->sDoneOKColor);
    QVERIFY(filesList->item(0)->text().contains(QStringLiteral("[10 ok]")));
    QCOMPARE(filesList->item(1)->foreground().color(), window->sPostingColor);

    // Simulate completion of files 1 through 23
    for (int i = 1; i < 24; ++i) {
        quick->onFilePosted(QStringLiteral("/path/to/test_file_%1.bin").arg(i, 2, 10, QChar('0')),
                            10,
                            0);
    }
    // File 24 should now be highlighted
    QCOMPARE(filesList->item(24)->foreground().color(), window->sPostingColor);
    QVERIFY(filesList->item(24)->text().contains(QStringLiteral("test_file_24.bin")));

    // Finish the last file
    quick->onFilePosted(QStringLiteral("/path/to/test_file_24.bin"), 10, 0);
    QCOMPARE(filesList->item(24)->foreground().color(), window->sDoneOKColor);

    // AutoPostWidget test
    auto *autoWidget = window->autoWidget();
    QVERIFY(autoWidget);
    auto *autoList = autoWidget->findChild<QListWidget *>("filesList");
    QVERIFY(autoList);
    autoList->addItem(QStringLiteral("Monitoring /test"));
    for (int i = 0; i < 15; ++i)
        autoList->addItem(QStringLiteral("- /test/folder_%1").arg(i));

    // Test updateFinishedJob
    autoWidget->updateFinishedJob(QStringLiteral("/test/folder_10"), 5, 5, 0);
    QCOMPARE(autoList->item(11)->foreground().color(), window->sDoneOKColor);
    QVERIFY(autoList->item(11)->text().contains(QStringLiteral("[5 ok]")));
}

namespace
{
QString followedPath(int i)
{
    return QStringLiteral("/path/to/follow_%1.bin").arg(i, 3, 10, QChar('0'));
}

bool rowShown(QListWidget *list, int row)
{
    return list->viewport()->rect().contains(list->visualItemRect(list->item(row)));
}

//! The row is in sight, about the middle of the list: centring snaps to whole rows.
bool rowCentred(QListWidget *list, int row)
{
    const QRect rect = list->visualItemRect(list->item(row));
    const QRect area = list->viewport()->rect();
    return rowShown(list, row) && qAbs(rect.center().y() - area.center().y()) <= rect.height();
}

//! A shown main window on its Quick Post #1 tab, whose list holds 200 files.
QListWidget *showQuickPostWithManyFiles(MainWindow *window, PostingWidget **quick)
{
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    *quick = tabs ? qobject_cast<PostingWidget *>(tabs->widget(quickAt())) : nullptr;
    if (!*quick)
        return nullptr;
    tabs->setCurrentWidget(*quick);
    window->resize(1000, 700);
    window->show();
    if (!QTest::qWaitForWindowExposed(window))
        return nullptr;
    auto *filesList = (*quick)->findChild<QListWidget *>("filesList");
    for (int i = 0; filesList && i < 200; ++i)
        filesList->addItem(followedPath(i));
    return filesList;
}
} // namespace

void TestMainWindow::quick_post_list_follows_the_file_in_progress()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    MainWindow *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    PostingWidget *quick = nullptr;
    QListWidget *filesList = showQuickPostWithManyFiles(window, &quick);
    QVERIFY(filesList);
    QScrollBar *bar = filesList->verticalScrollBar();

    quick->setPosting();
    for (int i = 0; i < 100; ++i)
        quick->onFilePosted(followedPath(i), 10, 0);
    QCOMPARE(filesList->item(100)->foreground().color(), window->sPostingColor);
    QVERIFY(rowCentred(filesList, 100));

    // Files finish out of order: the first one still going stays the one shown.
    quick->onFilePosted(followedPath(102), 10, 0);
    QCOMPARE(filesList->item(100)->foreground().color(), window->sPostingColor);
    quick->onFilePosted(followedPath(100), 10, 0);
    quick->onFilePosted(followedPath(101), 10, 0);
    QCOMPARE(filesList->item(102)->foreground().color(), window->sDoneOKColor);
    QCOMPARE(filesList->item(103)->foreground().color(), window->sPostingColor);
    QVERIFY(rowCentred(filesList, 103));

    // The user scrolls back to the top: the list stays there...
    bar->triggerAction(QAbstractSlider::SliderToMinimum);
    QCOMPARE(bar->value(), 0);
    quick->onFilePosted(followedPath(103), 10, 0);
    QCOMPARE(filesList->item(104)->foreground().color(), window->sPostingColor);
    QCOMPARE(bar->value(), 0);
    // ...and follows again once the file in progress is back in sight.
    filesList->scrollToItem(filesList->item(104));
    quick->onFilePosted(followedPath(104), 10, 0);
    QVERIFY(rowCentred(filesList, 105));

    // Keys move the list as well: Home goes to look at the first files.
    QTest::keyClick(filesList, Qt::Key_Home);
    QCOMPARE(bar->value(), 0);
    quick->onFilePosted(followedPath(105), 10, 0);
    QCOMPARE(filesList->item(106)->foreground().color(), window->sPostingColor);
    QCOMPARE(bar->value(), 0);
}

void TestMainWindow::quick_post_list_scrolls_only_on_the_shown_tab()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    MainWindow *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    PostingWidget *quick = nullptr;
    QListWidget *filesList = showQuickPostWithManyFiles(window, &quick);
    QVERIFY(filesList);
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QScrollBar *bar = filesList->verticalScrollBar();

    // Near the top a row cannot be centred: the list stops at its first row, and
    // how many it shows depends on the platform's font. In sight is all it can do.
    quick->setPosting();
    for (int i = 0; i < 10; ++i)
        quick->onFilePosted(followedPath(i), 10, 0);
    QVERIFY(rowShown(filesList, 10));
    for (int i = 10; i < 100; ++i)
        quick->onFilePosted(followedPath(i), 10, 0);
    QVERIFY(rowCentred(filesList, 100));

    // In a background tab the list is only recoloured, never scrolled.
    tabs->setCurrentIndex(0);
    QVERIFY(!filesList->isVisible());
    const int backgroundValue = bar->value();
    for (int i = 100; i < 150; ++i)
        quick->onFilePosted(followedPath(i), 10, 0);
    QCOMPARE(bar->value(), backgroundValue);
    QCOMPARE(filesList->item(150)->foreground().color(), window->sPostingColor);

    // Back on the tab, it shows the file in progress at once.
    tabs->setCurrentWidget(quick);
    QVERIFY(filesList->isVisible());
    QVERIFY(rowCentred(filesList, 150));

    // Even after the user had scrolled away: that position is stale by then.
    bar->triggerAction(QAbstractSlider::SliderToMinimum);
    quick->onFilePosted(followedPath(150), 10, 0);
    QCOMPARE(bar->value(), 0);
    tabs->setCurrentIndex(0);
    tabs->setCurrentWidget(quick);
    QVERIFY(rowCentred(filesList, 151));
}

namespace
{
// Drag events go straight to the window's handlers: QApplication::notify reads
// the drag manager's current target, which only a real drag sets.
bool dragEnterAccepted(MainWindow *window, const QString &path)
{
    QMimeData mime;
    mime.setUrls({ QUrl::fromLocalFile(path) });
    QDragEnterEvent enter(QPoint(10, 10), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    static_cast<QObject *>(window)->event(&enter);
    return enter.isAccepted();
}

void dropOnWindow(MainWindow *window, const QString &path)
{
    QMimeData mime;
    mime.setUrls({ QUrl::fromLocalFile(path) });
    QDropEvent drop(QPointF(10, 10), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    static_cast<QObject *>(window)->event(&drop);
}

//! Tries every way of changing \a post's list with \a extra: none may.
void verifyFilesLocked(MainWindow *window,
                       PostingWidget *post,
                       const QString &extra,
                       bool clearable)
{
    QVERIFY(openQueuedTab(window, post)); // the queue engine: its tab left the bar
    window->findChild<QTabWidget *>("postTabWidget")->setCurrentWidget(post);
    auto *list = post->findChild<QListWidget *>("filesList");
    const int rows = list->count();
    QVERIFY(rows > 0);
    QVERIFY(!post->acceptsFiles());
    QVERIFY(!post->findChild<QPushButton *>("selectFilesButton")->isEnabled());
    QVERIFY(!post->findChild<QPushButton *>("selectFolderButton")->isEnabled());
    QCOMPARE(post->findChild<QPushButton *>("clearFilesButton")->isEnabled(), clearable);

    QVERIFY(!dragEnterAccepted(window, extra));
    dropOnWindow(window, extra);
    post->addPath(extra, rows);
    QApplication::clipboard()->setText(extra);
    QKeyEvent paste(QEvent::KeyPress, Qt::Key_V, Qt::ControlModifier);
    post->handleKeyEvent(&paste);
    list->item(0)->setSelected(true);
    QTest::keyClick(list, Qt::Key_Delete);
    QKeyEvent remove(QEvent::KeyPress, Qt::Key_Delete, Qt::NoModifier);
    post->handleKeyEvent(&remove);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    QCOMPARE(list->count(), rows);
}
}

void TestMainWindow::quick_post_files_are_locked_until_the_post_is_stopped()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "300" }));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    auto *window = bootWindow(ngPost, shutdownTestConfig(sandbox.rootPath(), mock.port()), &err);
    QVERIFY2(window, qPrintable(err));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *active = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    auto *queued = window->addNewQuickTab();
    const QString extra = sandbox.rootPath() + "/extra.bin";
    QFile extraFile(extra);
    QVERIFY(extraFile.open(QIODevice::WriteOnly));
    extraFile.write("extra");
    extraFile.close();
    for (auto *post : { active, queued }) {
        const QString path = sandbox.rootPath() + QString("/big%1.bin").arg(post->jobNumber());
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(4 * 1024 * 1024, 'a'));
        file.close();
        post->addPath(path, 0);
        post->onPostFiles();
    }
    QTRY_VERIFY_WITH_TIMEOUT(!mock.receivedArticles().isEmpty(), 10000);
    // The job took its list when submitted: queued, running or paused alike.
    verifyFilesLocked(window, active, extra, false);
    if (queueTabs()) {
        // The queue engine: a post that waits, opened, is edited instead; the
        // queue knows nothing of it until it is saved (lot C7a.7a).
        QVERIFY(openQueuedTab(window, queued));
        QVERIFY(queued->isEditingQueuedPost());
        QVERIFY(!queued->acceptsFiles()); // never submitted again from here
        QVERIFY(queued->findChild<QPushButton *>("selectFilesButton")->isEnabled());
        auto *list = queued->findChild<QListWidget *>("filesList");
        const int rows = list->count();
        queued->addPath(extra, rows);
        QCOMPARE(list->count(), rows + 1);
        QCOMPARE(ngPost.postQueue()->find(queued->queuedPostId())->options.job.files.size(), rows);
        queued->discardQueueEdits();
        QCOMPARE(list->count(), rows);
    } else
        verifyFilesLocked(window, queued, extra, false);
    ngPost.pause();
    QVERIFY(ngPost.isPaused());
    verifyFilesLocked(window, active, extra, false);
    if (QTest::currentTestFailed())
        return;
    // Stop and Cancel stay at hand.
    QVERIFY(active->findChild<QPushButton *>("postButton")->isEnabled());
    QVERIFY(queued->findChild<QPushButton *>("postButton")->isEnabled());

    // Stopped for good, the post can start over: its list is the user's again.
    ngPost.resume();
    active->findChild<QPushButton *>("postButton")->click();
    QTRY_VERIFY_WITH_TIMEOUT(active->isPostingFinished(), 10000);
    QVERIFY(active->acceptsFiles());
    QVERIFY(active->findChild<QPushButton *>("selectFilesButton")->isEnabled());
    QVERIFY(active->findChild<QPushButton *>("clearFilesButton")->isEnabled());
    QVERIFY(active->findChild<QPushButton *>("postButton")->isEnabled());
    tabs->setCurrentWidget(active);
    QVERIFY(dragEnterAccepted(window, extra));
    auto *list = active->findChild<QListWidget *>("filesList");
    active->addPath(extra, list->count());
    QCOMPARE(list->count(), 2);
    ngPost.cancelAllPostingJobs();
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs(), 10000);
    QTRY_VERIFY(queued->acceptsFiles());
}

void TestMainWindow::quick_post_files_stay_locked_once_posted()
{
    if (queueTabs())
        QSKIP("with the queue engine, a post sent goes with its tab (lot C7a.6)");
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const auto root = sandbox.rootPath();
    QString err;
    auto *window = bootWindow(ngPost, shutdownTestConfig(root, mock.port()), &err);
    QVERIFY2(window, qPrintable(err));
    auto *post = qobject_cast<PostingWidget *>(
        window->findChild<QTabWidget *>("postTabWidget")->widget(quickAt()));
    QVERIFY(addShutdownTestFile(post, root + "/posted.bin"));
    QFile extra(root + "/extra.bin");
    QVERIFY(extra.open(QIODevice::WriteOnly));
    extra.write("extra");
    extra.close();
    post->postFiles(true);
    QTRY_VERIFY_WITH_TIMEOUT(post->isPostingFinished(), 15000);
    QCOMPARE(mock.receivedArticles().size(), 1);

    // Done, the list is the record of what was posted: this tab won't post it again.
    verifyFilesLocked(window, post, root + "/extra.bin", true);
    if (QTest::currentTestFailed())
        return;
    QVERIFY(!post->canSubmit());
    QVERIFY(!post->findChild<QPushButton *>("postButton")->isEnabled());
    post->postFiles(true);
    QVERIFY(!post->isPosting());
    QCOMPARE(mock.receivedArticles().size(), 1);

    // Emptying it is how a finished tab serves again; the default one never closes.
    post->findChild<QPushButton *>("clearFilesButton")->click();
    QVERIFY(post->acceptsFiles());
    QVERIFY(post->findChild<QPushButton *>("selectFilesButton")->isEnabled());
    QVERIFY(post->findChild<QPushButton *>("postButton")->isEnabled());
    QVERIFY(dragEnterAccepted(window, root + "/extra.bin"));
    dropOnWindow(window, root + "/extra.bin");
    QCOMPARE(post->findChild<QListWidget *>("filesList")->count(), 1);
    QVERIFY(post->canSubmit());
}

void TestMainWindow::auto_post_list_follows_the_started_job()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    MainWindow *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QVERIFY(tabs);
    AutoPostWidget *autoWidget = window->autoWidget();
    QVERIFY(autoWidget);
    auto *autoList = autoWidget->findChild<QListWidget *>("filesList");
    QVERIFY(autoList);
    tabs->setCurrentWidget(autoWidget);
    window->resize(1000, 700);
    window->show();
    QVERIFY(QTest::qWaitForWindowExposed(window));
    autoList->addItem(QStringLiteral("Monitoring /test"));
    for (int i = 0; i < 200; ++i)
        autoList->addItem(QStringLiteral("- /test/folder_%1").arg(i));
    QScrollBar *bar = autoList->verticalScrollBar();

    autoWidget->updateStartedJob(QStringLiteral("/test/folder_120"));
    QCOMPARE(autoList->item(121)->foreground().color(), window->sPostingColor);
    QVERIFY(rowCentred(autoList, 121));

    // A finished job is recoloured where it is: the next start moves the list.
    const int startedValue = bar->value();
    autoWidget->updateFinishedJob(QStringLiteral("/test/folder_120"), 5, 5, 0);
    QCOMPARE(autoList->item(121)->foreground().color(), window->sDoneOKColor);
    QCOMPARE(bar->value(), startedValue);

    // Nothing scrolls while the Auto tab is in the background.
    tabs->setCurrentIndex(quickAt());
    QVERIFY(!autoList->isVisible());
    autoWidget->updateStartedJob(QStringLiteral("/test/folder_160"));
    QCOMPARE(autoList->item(161)->foreground().color(), window->sPostingColor);
    QCOMPARE(bar->value(), startedValue);
    tabs->setCurrentWidget(autoWidget);
    QVERIFY(rowCentred(autoList, 161));
}

namespace
{

//! A file to post, whose archive would be named "My.Release" after it.
QString releaseFile(HomeSandbox const &sandbox)
{
    QString const path = sandbox.rootPath() + QStringLiteral("/My.Release.mkv");
    QFile file(path);
    if (file.open(QIODevice::WriteOnly))
        file.write("release");
    return path;
}

bool isTicked(QWidget const *parent, char const *name)
{
    auto const *box = parent->findChild<QAbstractButton *>(QLatin1String(name));
    return box && box->isChecked();
}

} // namespace

void TestMainWindow::auto_posting_tab_never_changes_new_quick_posts()
{
    HomeSandbox sandbox;
    QString const release = releaseFile(sandbox);
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost,
                                    QStringLiteral(
                                        "GROUPS = alt.binaries.test\n"
                                        "PACK = COMPRESS, GEN_NAME, GEN_PASS, GEN_PAR2\n"),
                                    &err);
    QVERIFY2(window, qPrintable(err));
    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    auto *quick = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    AutoPostWidget *automatic = window->autoWidget();
    QVERIFY(quick && automatic);

    // PAR2 alone and no random name in the Auto Posting tab, a Generate Posts
    // run, then a save with that tab in front.
    autoArchive(automatic)->setCurrentIndex(kAutoNoArchive);
    automatic->findChild<QCheckBox *>(QStringLiteral("startJobsCB"))->setChecked(false);
    automatic->findChild<QListWidget *>(QStringLiteral("filesList"))->addItem(release);
    QVERIFY(QMetaObject::invokeMethod(automatic, "onGenQuickPosts"));
    auto *generated = qobject_cast<PostingWidget *>(tabs->widget(tabs->count() - 1));
    QVERIFY(generated && generated != quick);
    QVERIFY(!isTicked(generated, "compressCB"));
    QVERIFY(isTicked(generated, "par2CB"));
    tabs->setCurrentWidget(automatic);
    ngPost.saveConfig();
    QString const saved = savedConfiguration();
    QVERIFY2(saved.contains(QStringLiteral("\nPACK = COMPRESS, GEN_NAME, GEN_PASS, GEN_PAR2\n")),
             qPrintable(saved));
    QVERIFY2(saved.contains(QStringLiteral("\nAUTO_PACK = GEN_PAR2\n")), qPrintable(saved));

    // A new tab and an emptied one: compressed, under a random name.
    quick->findChild<QPushButton *>(QStringLiteral("clearFilesButton"))->click();
    for (PostingWidget *post : { window->addNewQuickTab(), quick }) {
        auto *name = post->findChild<QLineEdit *>(QStringLiteral("compressNameEdit"));
        QVERIFY(isTicked(post, "compressCB") && isTicked(post, "par2CB"));
        QVERIFY(!name->text().isEmpty());
        post->addPath(release, 0);
        QVERIFY2(name->text() != QStringLiteral("My.Release"), qPrintable(name->text()));
    }
}

void TestMainWindow::quick_post_choices_never_rewrite_the_defaults()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost,
                                    QStringLiteral("GROUPS = alt.binaries.test\n"
                                                   "PACK = COMPRESS, GEN_NAME, GEN_PASS, GEN_PAR2\n"
                                                   "LENGTH_NAME = 20\n"),
                                    &err);
    QVERIFY2(window, qPrintable(err));
    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    auto *quick = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    QVERIFY(quick);
    tabs->setCurrentWidget(quick);
    quick->findChild<QCheckBox *>(QStringLiteral("compressCB"))->setChecked(false);
    quick->findChild<QCheckBox *>(QStringLiteral("par2CB"))->setChecked(false);
    quick->findChild<QSpinBox *>(QStringLiteral("nameLengthSB"))->setValue(40);
    ngPost.saveConfig();
    QString const saved = savedConfiguration();
    QVERIFY2(saved.contains(QStringLiteral("\nPACK = COMPRESS, GEN_NAME, GEN_PASS, GEN_PAR2\n")),
             qPrintable(saved));
    QVERIFY2(saved.contains(QStringLiteral("\nLENGTH_NAME = 20\n")), qPrintable(saved));

    PostingWidget *next = window->addNewQuickTab();
    QVERIFY(isTicked(next, "compressCB") && isTicked(next, "par2CB"));
    QCOMPARE(next->findChild<QSpinBox *>(QStringLiteral("nameLengthSB"))->value(), 20);
    QCOMPARE(next->findChild<QLineEdit *>(QStringLiteral("compressNameEdit"))->text().size(), 20);
}

void TestMainWindow::auto_posting_settings_survive_a_restart()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    QString saved;
    {
        NgPost ngPost(argc, argv);
        QString err;
        // Written before the Auto Posting tab had settings of its own.
        MainWindow *window = bootWindow(ngPost,
                                        QStringLiteral("GROUPS = alt.binaries.test\n"
                                                       "PACK = COMPRESS, GEN_PASS\n"
                                                       "LENGTH_NAME = 20\n"
                                                       "LENGTH_PASS = 16\n"
                                                       "KEEP_RAR = true\n"),
                                        &err);
        QVERIFY2(window, qPrintable(err));
        AutoPostWidget *automatic = window->autoWidget();
        auto *nameLength = automatic->findChild<QSpinBox *>(QStringLiteral("nameLengthSB"));
        auto *passLength = automatic->findChild<QSpinBox *>(QStringLiteral("passLengthSB"));
        auto *redundancy = automatic->findChild<QSpinBox *>(QStringLiteral("redundancySB"));
        auto *pass = automatic->findChild<QComboBox *>(QStringLiteral("passModeCB"));
        QVERIFY(nameLength && passLength && redundancy && pass);
        // What it used to take from PACK and the defaults.
        QCOMPARE(autoArchive(automatic)->currentIndex(), int(kAutoFileName));
        QCOMPARE(autoPar2(automatic)->currentIndex(), int(kAutoNoPar2));
        QVERIFY(isTicked(automatic, "keepRarCB"));
        QCOMPARE(nameLength->value(), 20);
        QCOMPARE(passLength->value(), 16);
        QCOMPARE(pass->currentIndex(), 1);

        autoArchive(automatic)->setCurrentIndex(kAutoRandomName);
        autoPar2(automatic)->setCurrentIndex(kAutoOwnRate);
        automatic->findChild<QCheckBox *>(QStringLiteral("keepRarCB"))->setChecked(false);
        nameLength->setValue(30);
        passLength->setValue(25);
        redundancy->setValue(12);
        pass->setCurrentIndex(0);
        // Saved with a Quick Post in front.
        window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"))
            ->setCurrentIndex(quickAt());
        ngPost.saveConfig();
        saved = savedConfiguration();
    }
    QStringList const expected{ QStringLiteral("\nAUTO_PACK = COMPRESS, GEN_NAME, GEN_PAR2\n"),
                                QStringLiteral("\nAUTO_LENGTH_NAME = 30\n"),
                                QStringLiteral("\nAUTO_LENGTH_PASS = 25\n"),
                                QStringLiteral("\nAUTO_KEEP_RAR = false\n"),
                                QStringLiteral("\nAUTO_PAR2_PCT = 12\n"),
                                QStringLiteral("\nAUTO_PASS = none\n"),
                                QStringLiteral("\nPACK = COMPRESS, GEN_PASS\n"),
                                QStringLiteral("\nLENGTH_NAME = 20\n"),
                                QStringLiteral("\nLENGTH_PASS = 16\n"),
                                QStringLiteral("\nKEEP_RAR = true\n") };
    for (QString const &line : expected)
        QVERIFY2(saved.contains(line), qPrintable(line + saved));

    // PACK and the defaults changed since: the tab keeps its own settings.
    saved.replace(QStringLiteral("\nPACK = COMPRESS, GEN_PASS\n"),
                  QStringLiteral("\nPACK = GEN_PAR2\n"));
    saved.replace(QStringLiteral("\nKEEP_RAR = true\n"), QStringLiteral("\n"));
    // bootWindow() only runs the harmless shutdown command of the tests.
    saved.remove(QRegularExpression(QStringLiteral("\nSHUTDOWN_CMD = [^\n]*")));
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost, saved, &err);
    QVERIFY2(window, qPrintable(err));
    AutoPostWidget *automatic = window->autoWidget();
    QCOMPARE(autoArchive(automatic)->currentIndex(), int(kAutoRandomName));
    QCOMPARE(autoPar2(automatic)->currentIndex(), int(kAutoOwnRate));
    QVERIFY(!isTicked(automatic, "keepRarCB"));
    QCOMPARE(automatic->findChild<QSpinBox *>(QStringLiteral("nameLengthSB"))->value(), 30);
    QCOMPARE(automatic->findChild<QSpinBox *>(QStringLiteral("passLengthSB"))->value(), 25);
    QCOMPARE(automatic->findChild<QSpinBox *>(QStringLiteral("redundancySB"))->value(), 12);
    QCOMPARE(automatic->findChild<QComboBox *>(QStringLiteral("passModeCB"))->currentIndex(), 0);
}

void TestMainWindow::auto_pack_is_checked_when_read_data()
{
    QTest::addColumn<QString>("autoPack");
    QTest::addColumn<bool>("accepted");
    QTest::addColumn<bool>("compress");
    QTest::addColumn<bool>("par2");
    QTest::newRow("compress and par2")
        << QStringLiteral("COMPRESS, GEN_PAR2") << true << true << true;
    QTest::newRow("lower case") << QStringLiteral("compress") << true << true << false;
    // Neither: the tab never posts files bare, as when its boxes are clicked.
    QTest::newRow("name alone") << QStringLiteral("GEN_NAME") << true << false << true;
    QTest::newRow("password is AUTO_PASS")
        << QStringLiteral("COMPRESS, GEN_PASS") << false << false << false;
    QTest::newRow("unknown") << QStringLiteral("COMPRESS, ZIP") << false << false << false;
}

void TestMainWindow::auto_pack_is_checked_when_read()
{
    QFETCH(QString, autoPack);
    QFETCH(bool, accepted);
    QFETCH(bool, compress);
    QFETCH(bool, par2);
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost,
                                    QStringLiteral("GROUPS = alt.binaries.test\n"
                                                   "PACK = COMPRESS, GEN_NAME, GEN_PASS, GEN_PAR2\n"
                                                   "AUTO_PACK = %1\n")
                                        .arg(autoPack),
                                    &err);
    if (!accepted) {
        QVERIFY(!window);
        QVERIFY2(err.contains(QStringLiteral("AUTO_PACK")), qPrintable(err));
        return;
    }
    QVERIFY2(window, qPrintable(err));
    QCOMPARE(autoArchive(window->autoWidget())->currentIndex() != kAutoNoArchive, compress);
    QCOMPARE(autoPar2(window->autoWidget())->currentIndex() != kAutoNoPar2, par2);
}

void TestMainWindow::monitored_posts_use_the_auto_posting_settings()
{
    HomeSandbox sandbox;
    QString const release = releaseFile(sandbox);
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost,
                                    QStringLiteral("GROUPS = alt.binaries.test\n"
                                                   "PACK = GEN_PAR2\n"
                                                   "LENGTH_NAME = 20\n"
                                                   "AUTO_PACK = COMPRESS, GEN_NAME\n"
                                                   "AUTO_PASS = random\n"
                                                   "AUTO_LENGTH_NAME = 31\n"
                                                   "AUTO_LENGTH_PASS = 27\n"
                                                   "AUTO_KEEP_RAR = true\n"
                                                   "AUTO_PAR2_PCT = 9\n"),
                                    &err);
    QVERIFY2(window, qPrintable(err));
    // The post in front, with choices of its own, is saved first: that used to
    // write them where a monitored file read its packing.
    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    auto *quick = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    tabs->setCurrentWidget(quick);
    quick->findChild<QSpinBox *>(QStringLiteral("nameLengthSB"))->setValue(12);
    quick->findChild<QCheckBox *>(QStringLiteral("keepRarCB"))->setChecked(false);
    ngPost.saveConfig();
    window->takeSettings(); // what starting to monitor does

    PostingJobOptions const options = ngPost.monitoredPostOptionsForTest(QFileInfo(release));
    QVERIFY(options.doCompress);
    QVERIFY(!options.doPar2);
    QVERIFY(options.keepRar);
    QCOMPARE(options.par2Pct, 9u);
    QCOMPARE(options.lengthName, 31u);
    QCOMPARE(options.rarName.size(), 31);
    QCOMPARE(options.rarPass.size(), 27);
    QVERIFY(options.passwordGenerated);
}

void TestMainWindow::compression_settings_choose_what_new_posts_start_with()
{
    HomeSandbox sandbox;
    QString const release = releaseFile(sandbox);
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString err;
    MainWindow *window = bootWindow(ngPost,
                                    QStringLiteral("GROUPS = alt.binaries.test\n"
                                                   "PACK = COMPRESS, GEN_NAME, GEN_PASS, GEN_PAR2\n"
                                                   "PAR2_PCT = 10\n"),
                                    &err);
    QVERIFY2(window, qPrintable(err));
    auto *tabs = window->findChild<QTabWidget *>(QStringLiteral("postTabWidget"));
    AutoPostWidget *automatic = window->autoWidget();

    // Saved for something else, the dialog leaves the post in front alone.
    PostingWidget *post = window->addNewQuickTab();
    tabs->setCurrentWidget(post);
    post->findChild<QCheckBox *>(QStringLiteral("par2CB"))->setChecked(false);
    PackingSettings &page = packingSettings(window);
    auto *archive = page.findChild<QComboBox *>(QStringLiteral("archiveNameCB"));
    auto *password = page.findChild<QComboBox *>(QStringLiteral("archivePasswordCB"));
    auto *repair = page.findChild<QSpinBox *>(QStringLiteral("par2DefaultSB"));
    QCOMPARE(archive->currentIndex(), kRandomArchive);
    QCOMPARE(password->currentIndex(), kRandomPassword);
    takePacking(ngPost, page);
    QVERIFY(!isTicked(post, "par2CB"));

    pick(archive, kNamedArchive);
    repair->setValue(0);
    page.findChild<QSpinBox *>(QStringLiteral("nameLengthDefaultSB"))->setValue(25);
    takePacking(ngPost, page);
    QString saved = savedConfiguration();
    QVERIFY2(saved.contains(QStringLiteral("\nPACK = COMPRESS, GEN_PASS\n")), qPrintable(saved));
    QVERIFY2(saved.contains(QStringLiteral("\nLENGTH_NAME = 25\n")), qPrintable(saved));
    QVERIFY2(saved.contains(QStringLiteral("\nAUTO_PACK = COMPRESS, GEN_NAME, GEN_PAR2\n")),
             qPrintable(saved));
    // A new post is compressed under the name of its file, without PAR2...
    PostingWidget *next = window->addNewQuickTab();
    QVERIFY(isTicked(next, "compressCB") && isTicked(next, "nzbPassCB"));
    QVERIFY(!isTicked(next, "par2CB"));
    QCOMPARE(next->findChild<QSpinBox *>(QStringLiteral("nameLengthSB"))->value(), 25);
    next->addPath(release, 0);
    QCOMPARE(next->findChild<QLineEdit *>(QStringLiteral("compressNameEdit"))->text(),
             QStringLiteral("My.Release"));
    // ...while the Auto Posting tab keeps its own options.
    QCOMPARE(autoArchive(automatic)->currentIndex(), int(kAutoRandomName));
    QCOMPARE(autoPar2(automatic)->currentIndex(), int(kAutoGeneralRate));

    // Nothing packed is PACK commented out, for the empty tabs too.
    pick(archive, kNoArchive);
    takePacking(ngPost, page);
    QVERIFY(!window->hasAutoCompress());
    QCOMPARE(page.level(), PackingSettings::Level::Direct);
    QVERIFY(!isTicked(window->addNewQuickTab(), "compressCB"));
    saved = savedConfiguration();
    QVERIFY2(!saved.contains(QStringLiteral("\nPACK = ")), qPrintable(saved));

    // The lengths stay editable: the dice buttons of a post use them.
    QVERIFY(!password->isEnabled());
    QVERIFY(page.findChild<QSpinBox *>(QStringLiteral("nameLengthDefaultSB"))->isEnabled());
    QVERIFY(page.findChild<QSpinBox *>(QStringLiteral("passLengthDefaultSB"))->isEnabled());
    // An archive again: protected, unless the user then says otherwise.
    pick(archive, kNamedArchive);
    QCOMPARE(password->currentIndex(), kRandomPassword);
    pick(password, kNoPassword);
    pick(archive, kRandomArchive);
    QCOMPARE(password->currentIndex(), kNoPassword);
}

//! The level is read from the options, whoever set them, and sets them: PACK,
//! "article" of obfuscate and, at 0 %, the PAR2 rate. Nothing else moves.
void TestMainWindow::the_protection_level_stands_for_the_options_below_it()
{
    using Level = PackingSettings::Level;
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    const QString tool = QCoreApplication::applicationFilePath();
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nobfuscate = filename\n"
                                      "RAR_SOURCE = custom\nRAR_PATH = %1\nPAR2_TOOL = "
                                      "par2cmdline\nPAR2_SOURCE = custom\nPAR2_PATH = %1\n"
                                      "PAR2_PCT = 0\nAUTO_PACK = COMPRESS\n")
                                  .arg(tool),
                              &error);
    QVERIFY2(window, qPrintable(error));
    PostingWidget *begun = window->addNewQuickTab();
    begun->addPath(tool, 0);
    PostingWidget *blank = window->addNewQuickTab();

    PackingSettings &page = packingSettings(window);
    const auto choose = [&page](const char *level) {
        auto *button = page.findChild<QPushButton *>(level);
        button->click();
        return button->isChecked();
    };
    QCOMPARE(page.level(), Level::Direct);
    QVERIFY(choose("levelSecret"));
    QCOMPARE(page.level(), Level::Secret);
    takePacking(ngPost, page);
    QString saved = savedConfiguration();
    for (const char *line : { "\nPACK = COMPRESS, GEN_NAME, GEN_PASS, GEN_PAR2\n",
                              "\nobfuscate = article, filename\n",
                              "\nPAR2_PCT = 10\n",
                              "\nAUTO_PACK = COMPRESS\n" })
        QVERIFY2(saved.contains(line), qPrintable(line + saved));
    // A post that was begun keeps its choices; an empty tab is a new post.
    QVERIFY(!isTicked(begun, "compressCB") && !isTicked(begun, "par2CB"));
    QVERIFY(isTicked(blank, "compressCB") && isTicked(blank, "par2CB"));
    QVERIFY(!blank->findChild<QLineEdit *>("nzbPassEdit")->text().isEmpty());

    // One option away from it, and back.
    page.findChild<QCheckBox *>("obfuscateMsgIdCB")->click();
    QCOMPARE(page.level(), Level::Protected);
    page.findChild<QSpinBox *>("par2DefaultSB")->setValue(0);
    QCOMPARE(page.level(), Level::Custom);
    QVERIFY(page.findChild<QPushButton *>("levelCustom")->isChecked());
    page.findChild<QSpinBox *>("par2DefaultSB")->stepUp();
    QCOMPARE(page.findChild<QSpinBox *>("par2DefaultSB")->value(), 10);
    QCOMPARE(page.level(), Level::Protected);

    // Advised back from no password, "Protected" says it brings one.
    pick(page.findChild<QComboBox *>("archivePasswordCB"), kNoPassword);
    QCOMPARE(page.level(), Level::Custom);
    const auto advised = page.advice();
    QVERIFY(!advised.empty());
    QCOMPARE(advised.front().value, QString("Protected (with a random password)"));

    // The password of every archive does for a level, which keeps it.
    pick(page.findChild<QComboBox *>("archivePasswordCB"), kFixedPassword);
    page.findChild<QLineEdit *>("rarPassEdit")->setText("  hunter2 ");
    page.commit();
    QCOMPARE(page.level(), Level::Protected);
    QVERIFY(choose("levelRepairable"));
    QVERIFY(choose("levelProtected"));
    takePacking(ngPost, page);
    saved = savedConfiguration();
    QVERIFY2(saved.contains("\nRAR_PASS = hunter2\n"), qPrintable(saved));
    QVERIFY2(saved.contains("\nobfuscate = filename\n"), qPrintable(saved));

    // "Custom" is what the options make: choosing it changes none.
    QVERIFY(!choose("levelCustom"));
    QCOMPARE(page.level(), Level::Protected);
    QVERIFY(choose("levelDirect"));
    takePacking(ngPost, page);
    QVERIFY(!savedConfiguration().contains("\nPACK = "));
}

void TestMainWindow::a_level_whose_tool_is_missing_says_so()
{
#ifndef Q_OS_UNIX
    QSKIP("The test isolates automatic discovery using PATH");
#else
    HomeSandbox sandbox;
    const QByteArray savedPath = qgetenv("PATH");
    qputenv("PATH", sandbox.rootPath().toLocal8Bit());
    const auto restorePath = qScopeGuard([&] { qputenv("PATH", savedPath); });
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nPAR2_TOOL = par2cmdline\n"
                                      "PAR2_SOURCE = custom\nPAR2_PATH = %1\n")
                                  .arg(QCoreApplication::applicationFilePath()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    PackingSettings &page = packingSettings(window);
    for (const char *level : { "levelDirect", "levelRepairable" })
        QVERIFY2(page.findChild<QPushButton *>(level)->isEnabled(), level);
    const QString why = "No archive tool was found";
    for (const char *level : { "levelProtected", "levelSecret" }) {
        QVERIFY2(!page.findChild<QPushButton *>(level)->isEnabled(), level);
        QVERIFY(page.findChild<QPushButton *>(level)->toolTip().contains(why));
    }
    QVERIFY(page.findChild<QLabel *>("levelLabel")->text().contains(why));

    // Given its path, they can be chosen at once.
    page.findChild<QLineEdit *>("rarEdit")->setText(QCoreApplication::applicationFilePath());
    QVERIFY(page.findChild<QPushButton *>("levelSecret")->isEnabled());
    QVERIFY(!page.findChild<QLabel *>("levelLabel")->text().contains(why));
#endif
}

//! WCAG AA: 4.5 for the texts, 3 for what outlines a control.
void TestMainWindow::the_colours_of_both_themes_can_be_read()
{
    const auto luminance = [](const QColor &color) {
        const auto linear = [](qreal part) {
            return part <= 0.04045 ? part / 12.92 : std::pow((part + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * linear(color.redF()) + 0.7152 * linear(color.greenF())
            + 0.0722 * linear(color.blueF());
    };
    const auto contrast = [&luminance](const QColor &one, const QColor &other) {
        const qreal a = luminance(one), b = luminance(other);
        return (qMax(a, b) + 0.05) / (qMin(a, b) + 0.05);
    };
    for (const bool dark : { false, true }) {
        const uitheme::Colors &c = uitheme::colors(dark);
        for (const QColor &paper : { c.window, c.base, c.rail })
            for (const QColor &ink : { c.text, c.mute, c.link, c.ok, c.warn, c.bad })
                QVERIFY2(contrast(ink, paper) >= 4.5,
                         qPrintable(ink.name() + " on " + paper.name()));
        QVERIFY(contrast(c.text, c.soft) >= 4.5);
        QVERIFY(contrast(QColor(Qt::white), c.accent) >= 4.5);
        QVERIFY(contrast(c.ok, c.okSoft) >= 4.5 && contrast(c.warn, c.warnSoft) >= 4.5);
        QVERIFY(contrast(c.control, c.base) >= 3 && contrast(c.control, c.window) >= 3);
    }
}

// A post takes a level, then its own options: the next post and the general
// settings keep theirs, and what is hidden is hidden for that post alone.
void TestMainWindow::a_post_takes_a_level_and_its_own_obfuscation()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start());
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              shutdownTestConfig(sandbox.rootPath(), mock.port())
                                  + QString("RAR_SOURCE = custom\nRAR_PATH = %1\n"
                                            "PAR2_TOOL = par2cmdline\nPAR2_SOURCE = custom\n"
                                            "PAR2_PATH = %1\n")
                                        .arg(QCoreApplication::applicationFilePath()),
                              &error);
    QVERIFY2(window, qPrintable(error));
    QPointer<PostingWidget> hidden = window->addNewQuickTab();
    QPointer<PostingWidget> shown = window->addNewQuickTab();
    const auto choose = [&hidden](const char *level) {
        auto *button = hidden->findChild<QPushButton *>(level);
        button->click();
        return button->isChecked();
    };
    QVERIFY(choose("postLevelSecret"));
    for (const char *box : { "compressCB", "nzbPassCB", "par2CB", "hideSubjectsCB" })
        QVERIFY2(isTicked(hidden, box), box);
    QVERIFY(!isTicked(hidden, "hideNamesCB")); // an extra, only when asked for
    auto *name = hidden->findChild<QLineEdit *>("compressNameEdit");
    QVERIFY(!name->text().isEmpty());
    QVERIFY(!hidden->findChild<QLineEdit *>("nzbPassEdit")->text().isEmpty());
    // Readable subjects again: the level says so by itself.
    hidden->findChild<QCheckBox *>("hideSubjectsCB")->setChecked(false);
    QVERIFY(hidden->findChild<QPushButton *>("postLevelProtected")->isChecked());
    // A name typed stays, whatever the level.
    name->setText("Typed.Name");
    QVERIFY(choose("postLevelRepairable"));
    QVERIFY(!isTicked(hidden, "compressCB") && isTicked(hidden, "par2CB"));
    hidden->findChild<QPushButton *>("postLevelSecret")->click();
    QCOMPARE(name->text(), QString("Typed.Name"));
    QVERIFY(choose("postLevelDirect"));
    for (const char *box : { "compressCB", "par2CB", "hideSubjectsCB" })
        QVERIFY2(!isTicked(hidden, box) && !isTicked(shown, box), box);

    hidden->findChild<QCheckBox *>("hideSubjectsCB")->setChecked(true);
    QVERIFY(addShutdownTestFile(hidden, sandbox.rootPath() + "/hidden.bin"));
    QVERIFY(addShutdownTestFile(shown, sandbox.rootPath() + "/shown.bin"));
    ngPost.saveConfig();
    QVERIFY(!savedConfiguration().contains("\nobfuscate = "));
    hidden->postFiles(true);
    shown->postFiles(true);
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs() && mock.receivedArticles().size() == 2,
                             15000);
    QStringList subjects;
    for (const QString &article : mock.receivedArticles())
        for (const QByteArray &line : mock.readArticle(article).split('\n'))
            if (line.startsWith("Subject:"))
                subjects << QString::fromUtf8(line.trimmed());
    QCOMPARE(subjects.size(), 2);
    QCOMPARE(subjects.filter("shown.bin").size(), 1);
    QVERIFY2(subjects.filter("hidden.bin").isEmpty(), qPrintable(subjects.join('\n')));
}

// The level of the Auto Post page is its own, obfuscation included, and is
// still there at the next start.
void TestMainWindow::the_auto_page_keeps_its_own_level()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    QString saved;
    {
        NgPost ngPost(argc, argv);
        QString error;
        auto *window = bootWindow(ngPost,
                                  QString("GROUPS = alt.binaries.test\nRAR_SOURCE = custom\n"
                                          "RAR_PATH = %1\nPAR2_TOOL = par2cmdline\n"
                                          "PAR2_SOURCE = custom\nPAR2_PATH = %1\n")
                                      .arg(QCoreApplication::applicationFilePath()),
                                  &error);
        QVERIFY2(window, qPrintable(error));
        AutoPostWidget *automatic = window->autoWidget();
        QVERIFY(!automatic->findChild<QPushButton *>("autoLevelDirect")->isEnabled());
        auto *secret = automatic->findChild<QPushButton *>("autoLevelSecret");
        secret->click();
        QVERIFY(secret->isChecked());
        QCOMPARE(autoArchive(automatic)->currentIndex(), int(kAutoRandomName));
        QVERIFY(isTicked(automatic, "hideSubjectsCB"));
        QVERIFY(!isTicked(window->addNewQuickTab(), "hideSubjectsCB"));
        ngPost.saveConfig();
        saved = savedConfiguration();
    }
    for (const char *line : { "\nAUTO_PACK = COMPRESS, GEN_NAME, GEN_PAR2\n",
                              "\nAUTO_PASS = random\n",
                              "\nAUTO_OBFUSCATE = article\n" })
        QVERIFY2(saved.contains(line), qPrintable(line + saved));
    QVERIFY(!saved.contains("\nobfuscate = "));
    // bootWindow() only runs the harmless shutdown command of the tests.
    saved.remove(QRegularExpression(QStringLiteral("\nSHUTDOWN_CMD = [^\n]*")));
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, saved, &error);
    QVERIFY2(window, qPrintable(error));
    QVERIFY(window->autoWidget()->findChild<QPushButton *>("autoLevelSecret")->isChecked());
    QVERIFY(!isTicked(window->addNewQuickTab(), "hideSubjectsCB"));
}

void TestMainWindow::files_copied_elsewhere_are_pasted_in_a_post()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    const QString first = sandbox.rootPath() + "/first.bin";
    const QString second = sandbox.rootPath() + "/second.bin";
    for (const QString &path : { first, second }) {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("pasted");
    }
    PostingWidget *post = window->addNewQuickTab();
    auto *copied = new QMimeData;
    copied->setUrls({ QUrl::fromLocalFile(first) });
    QApplication::clipboard()->setMimeData(copied);
    post->pasteFiles();
    // The paths, one a line; what is no file is left out.
    QApplication::clipboard()->setText(second + "\n" + sandbox.rootPath() + "/none.bin\n");
    post->pasteFiles();
    QCOMPARE(post->previewFiles(), (QFileInfoList{ QFileInfo(first), QFileInfo(second) }));

    // With the keys too, in the first tab as in any other (review 259.10).
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    auto *quick = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    tabs->setCurrentWidget(quick);
    QTest::keyClick(tabs, Qt::Key_V, Qt::ControlModifier);
    QCOMPARE(quick->previewFiles(), QFileInfoList{ QFileInfo(second) });
}

void TestMainWindow::a_post_without_a_name_takes_its_first_files()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    const auto listed = [&](const QString &name) {
        const QString path = sandbox.rootPath() + "/" + name;
        QFile file(path);
        if (file.open(QIODevice::WriteOnly))
            file.write("content");
        PostingWidget *post = window->addNewQuickTab();
        post->addPath(path, 0, 0);
        return post;
    };
    PostingWidget *first = listed("first.bin");
    first->findChild<QLineEdit *>("nzbFileEdit")->clear();
    listed("second.bin"); // names its own NZB meanwhile
    PostingJobOptions options;
    QVERIFY2(first->draftOptions(&options, &error), qPrintable(error));
    QCOMPARE(QFileInfo(options.nzbFilePath).fileName(), QStringLiteral("first.nzb"));
}

void TestMainWindow::a_monitored_post_has_the_sheet_the_auto_page_shows()
{
    HomeSandbox sandbox;
    QString const release = releaseFile(sandbox);
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nPAR2_PCT = 150\n"
                              "AUTO_PACK = COMPRESS, GEN_PAR2\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    auto *sheet = window->autoWidget()->findChild<QCheckBox *>("autoPostInfoCB");
    QVERIFY(sheet);
    for (bool wanted : { true, false }) {
        sheet->setChecked(wanted);
        QCOMPARE(ngPost.monitoredPostOptionsForTest(QFileInfo(release)).writePostInfoFile, wanted);
    }
    // A rate of its own is one its field can show, and the next start reads.
    autoPar2(window)->setCurrentIndex(kAutoOwnRate);
    QCOMPARE(ngPost.monitoredPostOptionsForTest(QFileInfo(release)).par2Pct, 100u);
}

void TestMainWindow::a_setting_is_found_by_its_words_or_its_key()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    window->showSettings(true);
    auto *page = window->settingsPage();
    auto *search = page->findChild<QLineEdit *>("settingsSearch");
    const auto *title = page->findChild<QLabel *>("settingsTitle");
    const auto *none = page->findChild<QWidget *>("settingsEmpty");
    const auto *margin = page->findChild<QDoubleSpinBox *>("queueMarginSB");
    const auto *lost = page->findChild<QComboBox *>("connectionLostCB");
    QVERIFY(search && title && none && margin && lost);
    page->showPage(SettingsPage::Page::Servers);
    QVERIFY(lost->isVisibleTo(page) && !margin->isVisibleTo(page));
    const QString servers = title->text();

    for (const char *words : { "queue_tmp_margin", "SPACE to  keep" }) {
        search->setText(words);
        QTRY_VERIFY(margin->isVisibleTo(page));
        QVERIFY(!lost->isVisibleTo(page));
        QVERIFY2(title->text().startsWith("1 "), qPrintable(title->text()));
    }
    search->setText("no such setting");
    QTRY_VERIFY(none->isVisibleTo(page));
    QVERIFY(!margin->isVisibleTo(page) && !lost->isVisibleTo(page));
    search->clear();
    QTRY_VERIFY(!none->isVisibleTo(page));
    page->showPage(SettingsPage::Page::Servers);
    QVERIFY(lost->isVisibleTo(page) && !margin->isVisibleTo(page));
    QCOMPARE(title->text(), servers);
    QVERIFY(title->isVisibleTo(page));

    // By the words beside a box of a group too, and the key as it is written.
    const auto *subjects = page->findChild<QCheckBox *>("obfuscateMsgIdCB");
    search->setText(subjects->text());
    QTRY_VERIFY(subjects->isVisibleTo(page) && !lost->isVisibleTo(page));
    search->setText("useVpn");
    QTRY_VERIFY(!subjects->isVisibleTo(page));
    QVERIFY(!none->isVisibleTo(page));
}

void TestMainWindow::what_is_typed_in_the_settings_outlives_another_change()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nPAR2_PCT = 20\nPACK = COMPRESS\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    window->showSettings(true);
    auto *page = window->settingsPage();
    page->showPage(SettingsPage::Page::Preparation);

    // A rate of 1 % typed is 1 %, not a step up from none.
    auto *rate = page->findChild<QSpinBox *>("par2DefaultSB");
    QCOMPARE(rate->value(), 0);
    rate->setFocus();
    rate->selectAll();
    QTest::keyClicks(rate, "1");
    QTest::keyClick(rate, Qt::Key_Return);
    QCOMPARE(rate->value(), 1);

    // A folder to correct stays there, and why.
    auto *folder = page->findChild<QLineEdit *>("compressPathEdit");
    QVERIFY(folder);
    const QString missing = sandbox.rootPath() + "/missing/folder";
    folder->setText(missing);
    emit folder->editingFinished();
    auto *keep = page->findChild<QCheckBox *>("historyPasswordsCB");
    QVERIFY(keep);
    keep->toggle();
    QCOMPARE(folder->text(), missing);
    // Not once the page is opened again.
    window->showSettings(false);
    window->showSettings(true);
    QVERIFY(folder->text() != missing);
}

void TestMainWindow::the_queue_settings_change_only_what_was_changed()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    // A margin the box can only show rounded.
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nQUEUE_TMP_MARGIN = 1500\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    window->showSettings(true);
    auto *page = window->settingsPage();
    page->showPage(SettingsPage::Page::Queue);
    QSignalSpy writes(&ngPost, &NgPost::configSaved);
    pick(page->findChild<QComboBox *>("queueRestoreCB"), 2);
    pick(page->findChild<QComboBox *>("queueKeepOnCloseCB"), 2);
    QTRY_VERIFY_WITH_TIMEOUT(writes.size() > 0, 3000);
    QString saved = savedConfiguration();
    for (const char *line : { "\nQUEUE_RESTORE = auto\n",
                              "\nQUEUE_KEEP_ON_CLOSE = clear\n",
                              "\nQUEUE_TMP_MARGIN = 1500\n" })
        QVERIFY2(saved.contains(line), qPrintable(line + saved));
    writes.clear();
    page->findChild<QDoubleSpinBox *>("queueMarginSB")->setValue(2);
    QTRY_VERIFY_WITH_TIMEOUT(writes.size() > 0, 3000);
    saved = savedConfiguration();
    QVERIFY2(saved.contains("\nQUEUE_TMP_MARGIN = 2048\n"), qPrintable(saved));
}

// The file had no such key when it was read: what the window chose is no less
// a change, and wins over the file as for any other (review 261.1).
void TestMainWindow::a_choice_wins_over_the_file_for_a_key_it_did_not_have()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    QFile file(PathHelper::configFilePath());
    QVERIFY(file.open(QIODevice::Append | QIODevice::Text));
    file.write("\nQUEUE_KEEP_ON_CLOSE = clear\nQUEUE_TMP_MARGIN = 3072\n");
    file.close();
    window->showSettings(true);
    auto *page = window->settingsPage();
    page->showPage(SettingsPage::Page::Queue);
    QSignalSpy writes(&ngPost, &NgPost::configSaved);
    pick(page->findChild<QComboBox *>("queueKeepOnCloseCB"), 1);
    QTRY_VERIFY_WITH_TIMEOUT(writes.size() > 0, 3000);
    const QString saved = savedConfiguration();
    QVERIFY2(saved.contains("\nQUEUE_KEEP_ON_CLOSE = keep\n"), qPrintable(saved));
    // The one changed in the file alone is taken from there.
    QVERIFY2(saved.contains("\nQUEUE_TMP_MARGIN = 3072\n"), qPrintable(saved));
}

void TestMainWindow::the_history_is_filtered_and_counts_its_successes()
{
    HomeSandbox sandbox;
    const QString root = sandbox.rootPath();
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(
        ngPost,
        QString("GROUPS = alt.binaries.test\nPOST_DB = %1/history.sqlite\n").arg(root),
        &error);
    QVERIFY2(window, qPrintable(error));
    QVERIFY(ngPost.ensureHistoryStoreForTest());
    {
        PostHistoryStore store(root + "/history.sqlite", false);
        QVERIFY2(store.initialize(&error), qPrintable(error));
        for (const char *status : { "success", "failed", "partial", "cancelled" }) {
            PostHistoryStore::PostRecord post;
            post.nzbName = QStringLiteral("a-%1-post").arg(QLatin1String(status));
            post.nzbPath = root + "/" + post.nzbName + ".nzb";
            post.groups = { QStringLiteral("alt.binaries.test") };
            const qint64 id = store.createPost(post, &error);
            QVERIFY2(id > 0
                         && store.updatePostStatus(id,
                                                   QLatin1String(status),
                                                   1,
                                                   2,
                                                   0,
                                                   4096,
                                                   QString(),
                                                   &error),
                     qPrintable(error));
        }
    }
    window->findChild<QTabWidget *>("postTabWidget")->setCurrentIndex(historyAt());
    auto *table = window->findChild<QTableWidget *>("historyTable");
    auto *status = window->findChild<QComboBox *>("historyStatusCB");
    auto *search = window->findChild<QLineEdit *>("historySearch");
    auto *clear = window->findChild<QPushButton *>("historyClearButton");
    window->findChild<QPushButton *>("historyRefreshButton")->click();
    QTRY_COMPARE(table->rowCount(), 4);
    QVERIFY(clear->isHidden());
    status->setCurrentIndex(status->findData("failed"));
    QTRY_COMPARE(table->rowCount(), 1);
    QVERIFY(!clear->isHidden());
    clear->click();
    QTRY_COMPARE(table->rowCount(), 4);
    QCOMPARE(status->currentIndex(), 0);
    search->setText("a-partial"); // as it is typed
    QTRY_COMPARE(table->rowCount(), 1);
    search->clear();
    QTRY_COMPARE(table->rowCount(), 4);
    // Read again, the post selected is still the one its details are about; of
    // another one just selected, nothing can be done before it is read.
    const auto *remove = window->findChild<QPushButton *>("historyDeleteButton");
    auto *detail = window->findChild<QLabel *>("historyDetailName");
    QVERIFY(remove && detail);
    table->setCurrentCell(1, 0);
    QTRY_VERIFY(remove->isEnabled());
    const QString name = detail->text();
    detail->clear();
    window->findChild<QPushButton *>("historyRefreshButton")->click();
    QTRY_VERIFY(remove->isEnabled() && !detail->text().isEmpty());
    QCOMPARE(detail->text(), name);
    QCOMPARE(table->currentRow(), 1);
    table->setCurrentCell(2, 0);
    QVERIFY(!remove->isEnabled());
    QTRY_VERIFY(remove->isEnabled());
    QVERIFY(detail->text() != name);

    // A post cancelled neither succeeded nor failed: one out of three.
    const auto *rate = window->findChild<QLabel *>("statsFigure2");
    const auto *failed = window->findChild<QLabel *>("statsNote2");
    QVERIFY(rate && failed);
    QTRY_COMPARE(rate->text(), QLocale().toString(33.3, 'f', 1) + " %");
    QCOMPARE(failed->text(), QString("2 failed"));
}

// Polished anew, the style sheets tell of a palette again: answered, that one
// kept the window drawing itself for ever.
void TestMainWindow::a_change_of_theme_comes_to_an_end()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    const auto systemLook = qScopeGuard([window] { window->applyUiTheme("auto"); });
    window->show();
    struct Counter : QObject
    {
        int styled = 0;
        bool eventFilter(QObject *, QEvent *event) override
        {
            styled += event->type() == QEvent::StyleChange ? 1 : 0;
            return false;
        }
    } counter;
    window->installEventFilter(&counter);
    for (const char *theme : { "dark", "light" }) {
        window->applyUiTheme(theme);
        QTest::qWait(200);
        QVERIFY(counter.styled > 0);
        counter.styled = 0;
        QTest::qWait(300);
        QCOMPARE(counter.styled, 0);
    }
}

void TestMainWindow::the_settings_take_the_theme_and_the_zoom()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    const auto usual = qScopeGuard([window] {
        window->applyUiZoom(100);
        window->applyUiTheme("auto");
    });
    SettingsPage *page = window->settingsPage();
    auto *title = page->findChild<QLabel *>("settingsTitle");
    window->showSettings(true);
    window->show();
    for (const bool dark : { false, true }) {
        window->applyUiTheme(dark ? "dark" : "light");
        QVERIFY(window->styleSheet().contains(uitheme::colors(dark).soft.name()));
        QVERIFY(!window->styleSheet().contains(uitheme::colors(!dark).soft.name()));
        QCOMPARE(title->palette().color(QPalette::WindowText), uitheme::colors(dark).text);
    }
    const int before = QFontInfo(title->font()).pixelSize();
    window->applyUiZoom(150);
    QVERIFY(QFontInfo(title->font()).pixelSize() > before * 1.3);
    // Nothing goes out of a page: its fields come under one another.
    for (auto *area : page->findChildren<QScrollArea *>())
        QVERIFY(area->widget()->minimumSizeHint().width() <= window->width());
}

void TestMainWindow::what_a_lost_connection_does_is_a_setting()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nNO_RESUME_AUTO = true\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    window->showSettings(true);
    auto *lost = window->settingsPage()->findChild<QComboBox *>("connectionLostCB");
    QCOMPARE(lost->currentIndex(), 1);
    pick(lost, 0);
    QTRY_VERIFY(savedConfiguration().contains("\n#NO_RESUME_AUTO = true\n"));
    pick(lost, 1);
    QTRY_VERIFY(savedConfiguration().contains("\nNO_RESUME_AUTO = true\n"));
}

//! The settings that had no field: shown as the file says them, not touched by
//! being shown, then changed from their page.
void TestMainWindow::what_only_the_file_said_is_in_the_settings()
{
    HomeSandbox sandbox;
    const QString root = sandbox.rootPath();
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    // Both are read by every later test of this process.
    const auto usual = qScopeGuard([&ngPost, suffix = ngPost.msgIdSuffix()] {
        QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::NoProxy));
        ngPost.setMsgIdSuffix(suffix);
    });
    QString error;
    const QStringList held = { "SOCK_TIMEOUT = 45",
                               "RESUME_WAIT = 90",
                               "GROUP_POLICY = EACH_POST",
                               "msg_id  =  example.org",
                               "RAR_NO_ROOT_FOLDER = true",
                               "TMP_RAM = " + root,
                               "TMP_RAM_RATIO = 1.5",
                               "POST_INFO_OUTPUT = __nzbDir__/sheet.txt",
                               "POST_INFO_ONLY_ON_SUCCESS = false",
                               "NZB_POST_CMD = first \"__nzbPath__\"",
                               QStringLiteral("NZB_POST_CMD = second \"a\u00a0b\""),
                               "POST_CMD_TIMEOUT = 60",
                               "POST_CMD_FAIL_IS_ERROR = true",
                               "NZB_UPLOAD_URL = https://me:p%40ss@example.org/up?key=a%20",
                               "NZB_UPLOAD_TIMEOUT = 20",
                               "NZB_RM_ACCENTS = true",
                               "POST_HISTORY = " + root + "/posts.csv",
                               "FIELD_SEPARATOR = |",
                               "PROXY_SOCKS5 = you:secret@127.0.0.1:5999" };
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test,alt.binaries.other\n"
                                  + held.join(QLatin1Char('\n')) + QLatin1Char('\n'),
                              &error);
    QVERIFY2(window, qPrintable(error));
    auto *page = window->settingsPage();
    const auto line = [page](const char *name) { return page->findChild<QLineEdit *>(name); };
    const auto number = [page](const char *name) { return page->findChild<QSpinBox *>(name); };
    window->showSettings(true);
    QCOMPARE(number("socketTimeoutSB")->value(), 45);
    QCOMPARE(number("resumeWaitSB")->value(), 90);
    QCOMPARE(page->findChild<QComboBox *>("groupPolicyCB")->currentIndex(), 1);
    QCOMPARE(line("msgIdEdit")->text(), QString("example.org"));
    QVERIFY(page->findChild<QCheckBox *>("rarNoRootFolderCB")->isChecked());
    QCOMPARE(QDir::fromNativeSeparators(line("ramFolderEdit")->text()), root);
    auto *commands = page->findChild<QPlainTextEdit *>("postCommandsEdit");
    QCOMPARE(commands->toPlainText(), QString("first \"__nzbPath__\"\nsecond \"a b\""));
    // Credentials have fields of their own, hidden for the passwords.
    QCOMPARE(line("nzbUploadEdit")->text(), QString("https://example.org/up?key=a%20"));
    QCOMPARE(line("nzbUploadUserEdit")->text(), QString("me"));
    QCOMPARE(line("nzbUploadPassEdit")->text(), QString("p@ss"));
    QCOMPARE(line("nzbUploadPassEdit")->echoMode(), QLineEdit::Password);
    QCOMPARE(line("proxyEdit")->text(), QString("127.0.0.1:5999"));
    QCOMPARE(line("proxyUserEdit")->text(), QString("you"));
    QCOMPARE(line("proxyPassEdit")->echoMode(), QLineEdit::Password);
    // Shown and left is not changed.
    window->showSettings(false);
    ngPost.saveConfig(true);
    for (const QString &setting : held)
        QVERIFY2(savedConfiguration().contains(QLatin1Char('\n') + setting + QLatin1Char('\n')),
                 qPrintable(setting));

    window->showSettings(true);
    const auto type = [](QLineEdit *edit, const QString &text) {
        edit->setText(text);
        edit->setModified(true);
        emit edit->editingFinished();
    };
    number("socketTimeoutSB")->setValue(50);
    pick(page->findChild<QComboBox *>("groupPolicyCB"), 2);
    type(line("msgIdEdit"), "other.org");
    type(line("ramFolderEdit"), QString());
    commands->setPlainText("third\n\n  fourth  \n");
    type(line("nzbUploadEdit"), "ftp://example.net/a%20");
    QCOMPARE(line("nzbUploadUserEdit")->text(), QString("me")); // the same one
    line("proxyPassEdit")->clear();
    line("proxyPassEdit")->setModified(true);
    type(line("proxyEdit"), "me:other@127.0.0.1:6000"); // its own user and password
    QCOMPARE(QNetworkProxy::applicationProxy().user(), QString("me"));
    QCOMPARE(QNetworkProxy::applicationProxy().password(), QString("other"));
    QCOMPARE(line("proxyEdit")->text(), QString("127.0.0.1:6000"));
    type(line("proxyEdit"), QString());
    type(line("postDbEdit"), root + "/other.db");
    window->showSettings(false);
    QCOMPARE(NgPost::aticleSignature(), std::string("other.org"));
    QCOMPARE(QNetworkProxy::applicationProxy().type(), QNetworkProxy::NoProxy);
    QVERIFY(!ngPost.useTmpRam());
    QTRY_VERIFY(savedConfiguration().contains("\nNZB_POST_CMD = third\nNZB_POST_CMD = fourth\n"));
    const QString saved = savedConfiguration();
    for (const QString &setting : { QString("SOCK_TIMEOUT = 50"),
                                    QString("GROUP_POLICY = EACH_FILE"),
                                    QString("msg_id  =  other.org"),
                                    QString("NZB_UPLOAD_URL = ftp://me:p%40ss@example.net/a%20"),
                                    "POST_DB = " + root + "/other.db" })
        QVERIFY2(saved.contains(QLatin1Char('\n') + setting + QLatin1Char('\n')),
                 qPrintable(setting));
    QVERIFY(!saved.contains("\nPROXY_SOCKS5"));
    QVERIFY(!saved.contains("\nTMP_RAM ="));
    // Read once: the history of this session stays where it is.
    QVERIFY(!QFileInfo::exists(root + "/other.db"));
}

void TestMainWindow::a_field_that_is_not_valid_says_why_and_changes_nothing()
{
    HomeSandbox sandbox;
    const auto usual = qScopeGuard(
        [] { QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::NoProxy)); });
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    ngPost.saveConfig(true);
    const QString before = savedConfiguration();
    const QString text = sandbox.rootPath() + "/notes.txt";
    {
        QFile notes(text);
        QVERIFY(notes.open(QIODevice::WriteOnly));
        notes.write("not a database, whatever its name");
    }
    window->showSettings(true);
    auto *page = window->settingsPage();
    const std::initializer_list<std::array<QString, 3>> fields = {
        { "proxyEdit", "127.0.0.1", "proxyError" },
        { "proxyEdit", "127.0.0.1:70000", "proxyError" },
        { "msgIdEdit", "a b", "msgIdError" },
        { "shutdownCommandEdit", " ", "shutdownCommandError" },
        { "nzbUploadEdit", "sftp://example.org", "nzbUploadError" },
        { "postInfoTemplateEdit", "missing.txt", "postInfoTemplateError" },
        { "postDbEdit", text, "postDbError" },
        { "postHistoryEdit", sandbox.rootPath(), "postHistoryError" },
        { "ramFolderEdit", text, "ramFolderError" },
    };
    for (const auto &[name, typed, reason] : fields) {
        auto *edit = page->findChild<QLineEdit *>(name);
        auto *why = page->findChild<QLabel *>(reason);
        QVERIFY2(edit && why, qPrintable(name));
        edit->setText(typed);
        edit->setModified(true);
        emit edit->editingFinished();
        QVERIFY2(!why->isHidden() && !why->text().isEmpty(), qPrintable(name));
        QCOMPARE(edit->text(), typed); // to be corrected
    }
    // "<32 letters@suffix>" stays an identifier the servers take.
    QCOMPARE(page->findChild<QLineEdit *>("msgIdEdit")->maxLength(), 215);
    // Left, then opened again: as they were, with nothing written.
    window->showSettings(false);
    window->showSettings(true);
    for (const auto &[name, typed, reason] : fields) {
        QVERIFY2(page->findChild<QLabel *>(reason)->isHidden(), qPrintable(name));
        QVERIFY(page->findChild<QLineEdit *>(name)->text() != typed);
    }
    ngPost.saveConfig(true);
    QCOMPARE(savedConfiguration(), before);
}

void TestMainWindow::the_csv_list_is_never_the_database()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    window->showSettings(true);
    auto *page = window->settingsPage();
    auto *csv = page->findChild<QLineEdit *>("postHistoryEdit");
    auto *database = page->findChild<QLineEdit *>("postDbEdit");
    const auto taken = [](QLineEdit *edit, const QString &path) {
        edit->setText(path);
        edit->setModified(true);
        emit edit->editingFinished();
        return !edit->isModified();
    };
    const QString root = sandbox.rootPath(), later = root + "/later.db";
    QVERIFY(taken(database, later));
    QVERIFY(!QFileInfo::exists(later)); // made at the next start
    QVERIFY(!taken(csv, later));
    QVERIFY(!taken(csv, root + "/./later.db"));
#ifndef Q_OS_WIN // a link there needs a privilege
    QVERIFY(QFile::link(later, root + "/list.csv"));
    QVERIFY(!taken(csv, root + "/list.csv"));
    QVERIFY(QDir().mkpath(root + "/a/sub") && QFile::link(root + "/a/sub", root + "/way"));
    QVERIFY(taken(database, root + "/a/later.db"));
    QCOMPARE(::symlink("way/../later.db", QFile::encodeName(root + "/far.csv").constData()), 0);
    QVERIFY(!taken(csv, root + "/far.csv")); // the "way" link first, then ".."
    QVERIFY(!QFileInfo::exists(root + "/a/later.db"));
    QVERIFY(QDir().mkpath(root + "/real") && QFile::link(root + "/real", root + "/alias"));
    QVERIFY(taken(csv, root + "/real/posts.csv"));
    QVERIFY(QFile::remove(root + "/real/posts.csv"));
    QVERIFY(!taken(database, root + "/alias/posts.csv"));
#endif
    QVERIFY(!QFileInfo::exists(later));
    window->showSettings(false);
}

void TestMainWindow::the_window_and_its_first_page_are_settings()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    const auto usual = qScopeGuard([window] {
        window->applyUiZoom(100);
        window->applyUiTheme("auto");
    });
    window->showSettings(true);
    auto *page = window->settingsPage();
    auto *theme = page->findChild<QComboBox *>("themeCB");
    auto *zoom = page->findChild<QSpinBox *>("zoomSB");
    pick(theme, 2);
    QCOMPARE(ngPost.uiTheme(), QString("dark"));
    zoom->setValue(120);
    QCOMPARE(ngPost.uiZoom(), 120u);
    QTRY_VERIFY(savedConfiguration().contains("\nUI_ZOOM = 120\n"));
    QVERIFY(savedConfiguration().contains("\nUI_THEME = dark\n"));
    // Changed from the bottom bar, it is said here too.
    window->applyUiZoom(90);
    window->applyUiTheme("light");
    QCOMPARE(zoom->value(), 90);
    QCOMPARE(theme->currentIndex(), 1);

    auto *start = page->findChild<QComboBox *>("startPageCB");
    QCOMPARE(start->currentData().toInt(), 0); // the posts, nothing being picked
    pick(start, start->findData(2));
    QCOMPARE(window->startupTabForTest(), historyAt());

    auto *log = page->findChild<QCheckBox *>("logInFileCB");
    QVERIFY(!log->isChecked());
    log->setChecked(true);
    QVERIFY(ngPost.logsInFile());
    QVERIFY(QFileInfo::exists(NgPost::logFilePath()));
    QTRY_VERIFY(savedConfiguration().contains("\nLOG_IN_FILE = true\n"));
    log->setChecked(false);
    QVERIFY(!ngPost.logsInFile());
    QTRY_VERIFY(savedConfiguration().contains("\n#LOG_IN_FILE = true\n"));
}

//! NZB_POST_CMD has a line for each command: one changed in the file while
//! ngPost runs used to take the place of another one.
void TestMainWindow::the_settings_fit_in_the_window_when_zoomed()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    const auto usual = qScopeGuard([window] { window->applyUiZoom(100); });
    window->resize(1280, 800);
    window->show();
    QVERIFY(QTest::qWaitForWindowExposed(window));
    window->applyUiZoom(150);
    window->showSettings(true);
    auto *page = window->settingsPage();
    const QWidget *content = page->findChild<QWidget *>("settingsPages");
    for (auto *link : page->findChildren<QPushButton *>(QRegularExpression("AdvancedButton$")))
        link->setChecked(true);
    QStringList tooWide;
    for (int at = 0; at <= static_cast<int>(SettingsPage::Page::Vpn); ++at) {
        page->showPage(static_cast<SettingsPage::Page>(at));
        QCoreApplication::processEvents();
        const int room = content->parentWidget()->width();
        const int needed = content->minimumSizeHint().width();
        if (needed > room)
            tooWide << QString("page %1: %2 > %3").arg(at).arg(needed).arg(room);
    }
    QVERIFY2(tooWide.isEmpty(), qPrintable(tooWide.join(", ")));
}

void TestMainWindow::every_command_edited_in_the_file_counts()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\nNZB_POST_CMD = one\n"
                              "NZB_POST_CMD = two\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    ngPost.saveConfig(true);
    QString edited = savedConfiguration();
    QVERIFY(edited.contains("\nNZB_POST_CMD = one\nNZB_POST_CMD = two\n"));
    edited.replace("\nNZB_POST_CMD = two\n", "\nNZB_POST_CMD = three\nNZB_POST_CMD = four\n");
    {
        QFile conf(PathHelper::configFilePath());
        QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
        conf.write(edited.toUtf8());
    }
    ngPost.saveConfig(true);
    const QString all("\nNZB_POST_CMD = one\nNZB_POST_CMD = three\nNZB_POST_CMD = four\n");
    QVERIFY(savedConfiguration().contains(all));
    window->showSettings(true);
    auto *commands = window->settingsPage()->findChild<QPlainTextEdit *>("postCommandsEdit");
    QCOMPARE(commands->toPlainText(), QString("one\nthree\nfour"));
    ngPost.saveConfig(true);
    QVERIFY(savedConfiguration().contains(all));
    QCOMPARE(savedConfiguration().count("\nNZB_POST_CMD = "), 3);
}

void TestMainWindow::a_saved_proxy_is_still_there_at_the_next_start_data()
{
    QTest::addColumn<QString>("line");
    QTest::addColumn<QString>("proxy");
    const QString plain = QStringLiteral("demo:secret@127.0.0.1:5999");
    const QString equal = QStringLiteral("demo:sec=ret@127.0.0.1:5999");
    QTest::newRow("kept") << "PROXY_SOCKS5 = " + plain << plain;
    QTest::newRow("repaired") << plain << plain;
    QTest::newRow("repaired, '=' in its password") << equal << equal;
    QTest::newRow("repaired, no login") << "127.0.0.1:5999" << "127.0.0.1:5999";
}

void TestMainWindow::a_saved_proxy_is_still_there_at_the_next_start()
{
    QFETCH(QString, line);
    QFETCH(QString, proxy);
    HomeSandbox sandbox;
    // Application wide: the next tests connect without it.
    const auto noProxy = qScopeGuard(
        [] { QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::NoProxy)); });
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    QString conf = "GROUPS = alt.binaries.test\n" + line + "\n[server]\nhost = 127.0.0.1\n";
    for (int start = 0; start < 2; ++start) {
        QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::NoProxy));
        NgPost ngPost(argc, argv);
        QString error;
        QVERIFY2(bootWindow(ngPost, conf, &error), qPrintable(error));
        QCOMPARE(QNetworkProxy::applicationProxy().type(), QNetworkProxy::Socks5Proxy);
        QCOMPARE(QNetworkProxy::applicationProxy().port(), quint16(5999));
        ngPost.saveConfig();
        ngPost.saveConfig();
        conf = savedConfiguration();
        QVERIFY(conf.contains("\nPROXY_SOCKS5 = " + proxy + "\n"));
        QCOMPARE(conf.count(QStringLiteral("127.0.0.1:5999")), 1);
        conf.remove(QRegularExpression("(?m)^SHUTDOWN_CMD = .*\n"));
    }
}

void TestMainWindow::deleting_posted_files_spares_the_posts_under_way()
{
    HomeSandbox sandbox;
    ngpost::tests::MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "150" }));
    const QString root = sandbox.rootPath();
    const QString helper = root + "/ngpost-recording-delete"
#ifdef Q_OS_WIN
        + ".exe"
#endif
        ;
    QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), helper));
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    // ARTICLE_SIZE lands in a static that every later test of this process reads.
    const qint64 articleSize = NgPost::articleSize();
    const auto restoreArticleSize = qScopeGuard([&ngPost, articleSize] {
        QFile conf(PathHelper::configFilePath());
        if (conf.open(QIODevice::WriteOnly | QIODevice::Text))
            conf.write("ARTICLE_SIZE = " + QByteArray::number(articleSize) + "\n");
        conf.close();
        ngPost.parseDefaultConfig();
    });
    QString error;
    auto *window = bootWindow(ngPost,
                              shutdownTestConfig(root, mock.port())
                                  + QString("ARTICLE_SIZE = 1024\nTMP_DIR = %1\nRAR_SOURCE = "
                                            "custom\nRAR_PATH = %2\nAUTO_PACK = COMPRESS\n")
                                        .arg(root, helper),
                              &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QPointer<PostingWidget> post = qobject_cast<PostingWidget *>(tabs->widget(quickAt()));
    const QString source = root + "/family/photo.bin", watched = root + "/watched.bin";
    QVERIFY(QDir().mkpath(root + "/family"));
    for (const QString &path : { source, watched }) {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(QByteArray(4096, 'p')), qint64(4096));
    }
    post->addPath(root + "/family", 0, true);
    post->findChild<QLineEdit *>("compressNameEdit")->setText("family-archive");
    post->findChild<QCheckBox *>("compressCB")->setChecked(true);
    post->findChild<QCheckBox *>("par2CB")->setChecked(false);
    post->findChild<QPushButton *>("postButton")->click();
    QTRY_VERIFY_WITH_TIMEOUT(!mock.receivedArticles().isEmpty(), 15000);

    QTimer answer;
    connect(&answer, &QTimer::timeout, window, [] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            box->accept();
    });
    answer.start(5);
    window->autoWidget()->findChild<QCheckBox *>("delFilesCB")->setChecked(true);
    answer.stop();
    QVERIFY(ngPost.hasPostingJobs()); // ticked while it was still posting
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs() && postingFinished(post), 20000);
    QTest::qWait(300);
    QVERIFY(QFileInfo::exists(source));

    // The next file the Auto Posting tab posts goes, as the box says.
    QVERIFY(QMetaObject::invokeMethod(&ngPost,
                                      "onNewFileToProcess",
                                      Qt::DirectConnection,
                                      Q_ARG(QFileInfo, QFileInfo(watched))));
    QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(watched), 20000);
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs(), 20000);
    QVERIFY(QFileInfo::exists(source));
    // The default tab, replaced once its post was queued, still never closes.
    QVERIFY(!tabs->tabBar()->tabButton(quickAt(), QTabBar::RightSide)
            && !tabs->tabBar()->tabButton(quickAt(), QTabBar::LeftSide));
}

void TestMainWindow::a_server_port_stays_a_valid_one()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(
        ngPost,
        "GROUPS = alt.binaries.test\n[server]\nhost = 127.0.0.1\nport = 563\n",
        &error);
    QVERIFY2(window, qPrintable(error));
    const auto savedWith = [&](const QString &text) {
        const bool filled = fillServer(window, 0, [&text](ServerEditDialog *dialog) {
            auto *port = dialog->findChild<QSpinBox *>("serverPortSB");
            port->findChild<QLineEdit *>()->setText(text);
            port->interpretText();
        });
        const auto match = QRegularExpression("(?m)^port\\s*=\\s*(\\d+)$")
                               .match(savedConfiguration());
        return filled ? match.captured(1) : QString("not saved");
    };
    QCOMPARE(savedWith("119"), QString("119"));
    // Emptied, or above what a port can be: the last valid one, never 0.
    QCOMPARE(savedWith(""), QString("119"));
    QCOMPARE(savedWith("70000"), QString("119"));
    QCOMPARE(savedWith("65535"), QString("65535"));
}

void TestMainWindow::a_new_file_meets_the_filters_the_tab_shows()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const QString root = sandbox.rootPath();
    QString error;
    auto *window = bootWindow(ngPost,
                              QString("GROUPS = alt.binaries.test\nTMP_DIR = %1\nnzbPath = %1\n"
                                      "MONITOR_EXTENSIONS = mkv\nAUTO_PACK = COMPRESS\n"
                                      "RAR_SOURCE = custom\nRAR_PATH = %1/missing-rar\n")
                                  .arg(root),
                              &error);
    QVERIFY2(window, qPrintable(error));
    auto *list = window->autoWidget()->findChild<QListWidget *>("filesList");
    list->addItem(QString("Monitoring %1").arg(root));
    const auto arrives = [&](const QString &name) {
        QFile file(root + '/' + name);
        const bool written = file.open(QIODevice::WriteOnly) && file.write("content") == 7;
        file.close();
        return written
            && QMetaObject::invokeMethod(&ngPost,
                                         "onNewFileToProcess",
                                         Qt::DirectConnection,
                                         Q_ARG(QFileInfo, QFileInfo(file.fileName())));
    };
    QVERIFY(arrives("first.iso"));
    QCOMPARE(list->count(), 1); // filtered out
    auto *extensions = window->autoWidget()->findChild<QLineEdit *>("extensionFilterEdit");
    extensions->setText("iso");
    emit extensions->editingFinished();
    QVERIFY(arrives("second.iso"));
    QCOMPARE(list->count(), 2);
    QVERIFY(arrives("third.mkv"));
    QCOMPARE(list->count(), 2);
    ngPost.cancelAllPostingJobs();
    QTRY_VERIFY_WITH_TIMEOUT(!ngPost.hasPostingJobs(), 10000);
}

void TestMainWindow::only_tabs_that_close_have_a_close_button()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    window->addNewQuickTab();
    const auto closes = [tabs](int index) {
        QTabBar *bar = tabs->tabBar();
        return bar->tabButton(index, QTabBar::LeftSide)
            || bar->tabButton(index, QTabBar::RightSide);
    };
    for (int index = 0; index < tabs->count(); ++index)
        QVERIFY2(closes(index) == (index > quickAt()), qPrintable(tabs->tabText(index)));
}

namespace
{

//! An ngPost whose configuration names a history ngPost 5.7 left, nothing of
//! it opened yet.
bool configureOnOlderHistory(NgPost &ngPost, const QString &history)
{
    if (!oldhistory::write(history, 5, 3))
        return false;
    QFile conf(PathHelper::configFilePath());
    if (!QDir().mkpath(QFileInfo(conf.fileName()).path())
        || !conf.open(QIODevice::WriteOnly | QIODevice::Text)
        || conf.write(QStringLiteral("POST_DB = %1\n").arg(history).toUtf8()) <= 0)
        return false;
    conf.close();
    return ngPost.parseDefaultConfig().isEmpty();
}

QString schemaOf(const QString &history)
{
    return oldhistory::value(history,
                             QStringLiteral("SELECT value FROM schema_meta WHERE key='version'"))
        .toString();
}

//! Runs @p work on the question once it is shown.
void onHistoryQuestion(QObject *context, std::function<void(QDialog *)> work)
{
    auto *timer = new QTimer(context);
    QObject::connect(timer, &QTimer::timeout, context, [timer, work] {
        auto *dialog = qobject_cast<HistoryUpgradeDialog *>(QApplication::activeModalWidget());
        if (!dialog)
            return;
        timer->stop();
        timer->deleteLater();
        work(dialog);
    });
    timer->start(20);
}

} // namespace

void TestMainWindow::an_older_history_is_upgraded_only_when_agreed_data()
{
    QTest::addColumn<QString>("way");
    for (const char *way : { "upgrade", "close", "escape", "window" })
        QTest::newRow(way) << way;
}

void TestMainWindow::an_older_history_is_upgraded_only_when_agreed()
{
    QFETCH(QString, way);
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const QString history = QFileInfo(sandbox.rootPath()).canonicalFilePath() + "/old.sqlite";
    QVERIFY(configureOnOlderHistory(ngPost, history));
    const auto bytes = [&history] {
        QFile file(history);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    };
    const QByteArray before = bytes();
    bool shown = false;
    onHistoryQuestion(this, [&](QDialog *dialog) {
        shown = dialog->findChild<QLabel *>("historyUpgradeKept")->text().contains('3')
            && dialog->findChild<QLabel *>("historyUpgradeImpact")->text().contains("5.7")
            && !dialog->findChild<QCheckBox *>("historyUpgradeNoBackup")->isVisible()
            && dialog->findChild<QLineEdit *>("historyUpgradeFolder")->text()
                == QDir::toNativeSeparators(QFileInfo(history).path());
        const QString shots = qEnvironmentVariable("NGPOST_TEST_SHOTS");
        if (!shots.isEmpty())
            dialog->grab().save(shots + "/history-upgrade.png");
        if (way == "upgrade")
            dialog->findChild<QPushButton *>("historyUpgradeStart")->click();
        else if (way == "close")
            dialog->findChild<QPushButton *>("historyUpgradeClose")->click();
        else if (way == "escape")
            QTest::keyClick(dialog, Qt::Key_Escape);
        else
            dialog->close();
    });
    const bool upgrade = way == "upgrade";
    QCOMPARE(ngPost.askHistoryUpgradeForTest(), upgrade);
    QVERIFY(shown);
    QCOMPARE(QFileInfo::exists(history + ".v5-backup"), upgrade);
    QCOMPARE(schemaOf(history), upgrade ? QStringLiteral("6") : QStringLiteral("5"));
    if (!upgrade)
        QCOMPARE(bytes(), before);
    else
        QVERIFY(ngPost.askHistoryUpgradeForTest()); // nothing to ask any more
}

void TestMainWindow::without_room_the_history_upgrade_offers_to_go_on_without_a_backup()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    const QString root = QFileInfo(sandbox.rootPath()).canonicalFilePath();
    const QString history = root + "/old.sqlite";
    QVERIFY(configureOnOlderHistory(ngPost, history));
    // Room for the upgrade, not for a backup beside it.
    historyupgrade::setFreeBytesForTest([](const QString &) { return 20LL * 1024 * 1024; });
    const auto real = qScopeGuard([] { historyupgrade::setFreeBytesForTest(nullptr); });
    QSqlDatabase other = QSqlDatabase::addDatabase("QSQLITE", "another-ngpost");
    other.setDatabaseName(history);
    QVERIFY(other.open());
    QVERIFY(QSqlQuery(other).exec("SELECT COUNT(*) FROM posts"));
    QStringList seen;
    onHistoryQuestion(this, [&](QDialog *dialog) {
        auto *start = dialog->findChild<QPushButton *>("historyUpgradeStart");
        auto *without = dialog->findChild<QCheckBox *>("historyUpgradeNoBackup");
        auto *failure = dialog->findChild<QLabel *>("historyUpgradeFailure");
        if (!start->isEnabled() && without->isVisible() && !without->isChecked())
            seen << "asked";
        const QString shots = qEnvironmentVariable("NGPOST_TEST_SHOTS");
        if (!shots.isEmpty())
            dialog->grab().save(shots + "/history-upgrade-no-room.png");
        without->setChecked(true);
        if (start->isEnabled())
            seen << "agreed";
        start->click();
        // Another ngPost has it open: said, and tried again once it is closed.
        if (QTest::qWaitFor([failure] { return failure->isVisible(); }, 10000))
            seen << "in use";
        if (!shots.isEmpty())
            dialog->grab().save(shots + "/history-upgrade-in-use.png");
        other.close();
        if (without->isChecked() && start->isEnabled())
            start->click();
        else
            dialog->reject();
    });
    const bool goOn = ngPost.askHistoryUpgradeForTest();
    other = QSqlDatabase();
    QSqlDatabase::removeDatabase("another-ngpost");
    QCOMPARE(seen, QStringList({ "asked", "agreed", "in use" }));
    QVERIFY(goOn);
    QCOMPARE(schemaOf(history), QStringLiteral("6"));
    QCOMPARE(QDir(root).entryList({ "*backup*" }).size(), 0);
}

namespace
{
//! ngPost started without any configuration file.
MainWindow *firstWindow(NgPost &ngPost, QString *error)
{
    *error = ngPost.parseDefaultConfig();
    MainWindow *window = error->isEmpty() ? ngPost.mainWindowForTest() : nullptr;
    if (window)
        window->init(&ngPost);
    return window;
}

//! What is done in the welcome while MainWindow::welcome() waits for it.
bool inWelcome(MainWindow *window, const std::function<void(QDialog *)> &act)
{
    bool seen = false;
    QTimer::singleShot(0, window, [&seen, &act] {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog)
            return;
        seen = dialog->objectName() == QLatin1String("welcomeDialog");
        if (seen)
            act(dialog);
        if (dialog->isVisible())
            dialog->reject();
    });
    window->welcome();
    return seen;
}
} // namespace

void TestMainWindow::the_first_start_asks_for_a_server_and_the_protection()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = firstWindow(ngPost, &error);
    QVERIFY2(window, qPrintable(error));
    QVERIFY(ngPost.isFirstStart());
    QVERIFY(QFile::exists(PathHelper::configFilePath()));
    const QString nzb = sandbox.rootPath() + "/my nzb";
    bool startable = true, refused = false;
    QVERIFY(inWelcome(window, [&](QDialog *dialog) {
        auto *start = dialog->findChild<QPushButton *>("welcomeStartButton");
        startable = start->isEnabled(); // not without a server
        dialog->findChild<QLineEdit *>("welcomeHostEdit")->setText(" news.example.net:8119 ");
        dialog->findChild<QCheckBox *>("welcomeSslCB")->setChecked(false);
        dialog->findChild<QLineEdit *>("welcomeUserEdit")->setText("me");
        dialog->findChild<QLineEdit *>("welcomePassEdit")->setText("wo\nrd ");
        dialog->findChild<QSpinBox *>("welcomeConnectionsSB")->setValue(7);
        dialog->findChild<QRadioButton *>("welcomeDirect")->setChecked(true);
        auto *folder = dialog->findChild<QLineEdit *>("welcomeFolderEdit");
        folder->setText(PathHelper::configFilePath() + "/nzb"); // below a file
        start->click();
        refused = dialog->isVisible()
            && !dialog->findChild<QLabel *>("welcomeFolderError")->isHidden();
        folder->setText(QDir::toNativeSeparators(nzb));
        start->click();
    }));
    QVERIFY(!startable);
    QVERIFY(refused);
    QVERIFY(QFileInfo(nzb).isDir());
    QCOMPARE(ngPost.nntpServers().size(), 1);
    QVERIFY(window->findChild<QLabel *>("idleLabel")->text().contains("7"));
    const auto *post = window->findChild<QTabWidget *>("postTabWidget")->widget(quickAt());
    QVERIFY(post->findChild<QLineEdit *>("nzbFileEdit")->placeholderText().contains("my nzb"));
    QTRY_VERIFY(savedConfiguration().contains("\nhost = news.example.net\n"));
    const QString saved = savedConfiguration().replace(QRegularExpression(" +="), " =");
    for (const QString &line : { QString("port = 8119"),
                                 QString("ssl = false"),
                                 QString("user = me"),
                                 QString("pass = word"),
                                 QString("connection = 7"),
                                 "nzbPath = " + nzb })
        QVERIFY2(saved.contains("\n" + line + "\n"), qPrintable(line + "\n" + saved));
    QVERIFY(!QRegularExpression("^PACK = .*(COMPRESS|PAR2)", QRegularExpression::MultilineOption)
                 .match(saved)
                 .hasMatch());
}

void TestMainWindow::the_welcome_put_off_keeps_what_was_prepared()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = firstWindow(ngPost, &error);
    QVERIFY2(window, qPrintable(error));
    QVERIFY(inWelcome(window, [](QDialog *dialog) {
        dialog->findChild<QLineEdit *>("welcomeHostEdit")->setText("news.example.net");
        dialog->findChild<QPushButton *>("welcomeLaterButton")->click();
    }));
    QVERIFY(ngPost.nntpServers().isEmpty());
    const QString saved = savedConfiguration();
    QVERIFY(!saved.contains("news.example.net"));
    for (const char *line :
         { "PAR2_PCT = 10", "LENGTH_PASS = 16", "GEN_FROM = true", "QUEUE_PREPARED_MAX = 2" })
        QVERIFY2(saved.contains(QString("\n%1\n").arg(line)), qPrintable(line + ("\n" + saved)));
    // Asked once: what is there from now on is a configuration, which starts
    // without the empty folder that was made for it too.
    const QString nzb = sandbox.rootPath() + "/Documents/NZB";
    QVERIFY(QDir().rmdir(nzb));
    NgPost again(argc, argv);
    QVERIFY2(firstWindow(again, &error), qPrintable(error));
    QVERIFY(QFileInfo(nzb).isDir());
    QVERIFY(!again.isFirstStart());
}

void TestMainWindow::a_computer_that_has_ngpost_is_not_welcomed()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    QVERIFY(bootWindow(ngPost, "# nothing\n", &error));
    QVERIFY(!ngPost.isFirstStart());
    QCOMPARE(savedConfiguration(), QString("# nothing\n"));
}

namespace
{
//! How much two colours differ, from 1 to 21 (WCAG 2).
double contrast(const QColor &one, const QColor &other)
{
    const auto light = [](const QColor &color) {
        const auto part = [](double value) {
            return value <= 0.03928 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * part(color.redF()) + 0.7152 * part(color.greenF())
            + 0.0722 * part(color.blueF());
    };
    const double a = light(one), b = light(other);
    return (qMax(a, b) + 0.05) / (qMin(a, b) + 0.05);
}
} // namespace

//! WCAG 2, level AA: 4.5 for a text on all it is drawn on, at rest, under the
//! pointer or pressed; 3 for the outline of a field.
void TestMainWindow::both_themes_can_be_read()
{
    for (const bool dark : { false, true }) {
        const uitheme::Colors &c = uitheme::colors(dark);
        const auto check = [dark](const QColor &ink, const QList<QColor> &papers, double least) {
            for (const QColor &paper : papers)
                QVERIFY2(contrast(ink, paper) >= least,
                         qPrintable(QString("%1 on %2, %3: %4")
                                        .arg(ink.name(), paper.name(), dark ? "dark" : "light")
                                        .arg(contrast(ink, paper))));
        };
        const double text = 4.5, outline = 3;
        check(c.text,
              { c.window,
                c.base,
                c.rail,
                c.soft,
                c.softHover,
                c.hover,
                c.press,
                c.baseHover,
                c.basePress,
                c.match },
              text);
        check(c.mute, { c.window, c.base, c.rail, c.hover, c.press }, text);
        check(c.link, { c.window, c.base, c.rail, c.soft, c.softHover }, text);
        check(c.ok, { c.window, c.base, c.okSoft }, text);
        check(c.warn, { c.window, c.base, c.warnSoft, c.warnHover }, text);
        check(c.bad, { c.window, c.base, c.badSoft, c.badPress }, text);
        check(Qt::white, { c.accent, c.accentHover, c.accentPress }, text);
        check(c.control, { c.window, c.base, c.rail }, outline);
        check(c.controlHover, { c.window, c.base, c.rail }, outline);
        check(c.accent, { c.window, c.base, c.rail }, outline);
    }
}

//! A screen reader says what a field or a button is by its name.
void TestMainWindow::whatever_takes_the_keyboard_has_a_name()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost,
                              "GROUPS = alt.binaries.test\n[server]\nhost = news.example.net\n",
                              &error);
    QVERIFY2(window, qPrintable(error));
    QStringList nameless;
    const auto look = [&nameless](const QWidget *top) {
        for (QWidget *widget : top->findChildren<QWidget *>()) {
            const bool field = qobject_cast<QAbstractButton *>(widget)
                || qobject_cast<QLineEdit *>(widget) || qobject_cast<QComboBox *>(widget)
                || qobject_cast<QAbstractSpinBox *>(widget)
                || qobject_cast<QPlainTextEdit *>(widget)
                || qobject_cast<QAbstractItemView *>(widget);
            // The parts of a spin box, a list or a table are named by it.
            if (!field || widget->focusPolicy() == Qt::NoFocus || widget->objectName().isEmpty()
                || widget->objectName().startsWith("qt_"))
                continue;
            // Never shown where ngPost has no VPN, nor given a text.
            if (widget->objectName() == "navVpn" && !VpnManager::vpnPlatformSupported())
                continue;
            QAccessibleInterface *said = QAccessible::queryAccessibleInterface(widget);
            // On Unix, the name of a list is its value when it has none.
            const bool unnamedList = qobject_cast<QComboBox *>(widget)
                && widget->accessibleName().isEmpty() && said
                && said->relations(QAccessible::Label).isEmpty();
            if (unnamedList || (said && said->text(QAccessible::Name).trimmed().isEmpty()))
                nameless << widget->objectName();
        }
    };
    look(window);
    WelcomeDialog welcome(&ngPost, protection::Level::Direct, window);
    look(&welcome);
    nameless.removeDuplicates();
    QVERIFY2(nameless.isEmpty(), qPrintable(nameless.join(", ")));
}

//! 853 x 480: 1280 x 720 seen at 150 %, where the entries of the rail are
//! icons; 960: the narrowest window where they have their names.
void TestMainWindow::every_page_fits_a_small_window_in_every_language()
{
    HomeSandbox sandbox;
    int argc = 1;
    QByteArray arg0("tst_MainWindow");
    char *argv[] = { arg0.data(), nullptr };
    NgPost ngPost(argc, argv);
    QString error;
    auto *window = bootWindow(ngPost, "GROUPS = alt.binaries.test\n", &error);
    QVERIFY2(window, qPrintable(error));
    const auto usual = qScopeGuard([&ngPost] { ngPost.changeLanguage("en"); });
    window->show();
    QVERIFY(QTest::qWaitForWindowExposed(window));
    auto *tabs = window->findChild<QTabWidget *>("postTabWidget");
    QStringList tooWide;
    for (const int width : { 853, 960 }) {
        for (const char *language : { "de", "en", "es", "fr", "nl", "pt", "zh" }) {
            ngPost.changeLanguage(language);
            for (int at = 0; at < tabs->count(); ++at) {
                window->resize(width, 480);
                tabs->setCurrentIndex(at);
                QCoreApplication::processEvents();
                // Of this page in this language, not the last one measured.
                window->centralWidget()->layout()->activate();
                const int needed = window->minimumSizeHint().width();
                if (needed > width)
                    tooWide
                        << QString("%1 %2: %3 > %4").arg(language).arg(at).arg(needed).arg(width);
            }
        }
    }
    QVERIFY2(tooWide.isEmpty(), qPrintable(tooWide.join(", ")));
}
