#include "mainwindow.h"

#include "actions/action_mixin.h"
#include "actions/actions.h"
#include "file_actions.h"
#include <QApplication>
#include <QDesktopServices>
#include <QDialog>
#include <QGraphicsOpacityEffect>
#include <QLabel>
#include <QLayout>
#include <QList>
#include <QMainWindow>
#include <QMenuBar>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPushButton>
#include <QResizeEvent>
#include <QShortcut>
#include <QSignalBlocker>
#include <QStatusBar>
#include <QTabBar>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QVariantAnimation>
#include <QWindow>

#include "canvasscene.h"
#include "project_settings.h"
#include "recovery.h"
#include "tabpane.h"
#include "utils/utils.h"
#include "widgets/about_dialog.h"
#include "widgets/command_palette.h"
#include "widgets/dialog_style.h"
#include "widgets/dialogs.h"
#include "widgets/help_dialog.h"
#include "widgets/save_all_dialog.h"
#include <actions/action_mouse_dispatch.h>
#include <core/held_buttons_tracker.h>
#include <core/settings.h>
#include <core/settingshandler.h>
#include <map>
#include <memory>
#include <ui/hierarchy_panel.h>
#include <ui/settings_window.h>
#include <QUndoStack>
#include <Qt>
#include <QtTypes>

#include "log/log.h"
using namespace familiar::log;

namespace {

// The transparent-to-mouse confirmation dialog.
constexpr int kconfirmDialogWidth = 360;
constexpr int kconfirmDialogSpacing = 12;

// Default window size, and the width below which QMenuBar starts showing
// its own unstylable overflow popup - see setMinimumWidth()'s own comment.
constexpr int kdefaultWindowWidth = 800;
constexpr int kdefaultWindowHeight = 600;
constexpr int kminWindowWidth = 850;

// How often the crash-recovery snapshot is written.
constexpr int krecoveryIntervalMs = 30 * 1000;
constexpr int kmillisecondsPerSecond = 1000;

// Auto-hiding chrome: how long the pointer has to sit still before the
// menu bar fades out, and how long each direction of the fade takes.
constexpr int kuiHideDelayMs = 400;
constexpr int kuiRevealFadeMs = 200;
constexpr int kuiHideFadeMs = 600;

// Alphas for the QSS hover and pressed tints of the window controls.
constexpr int khoverAlpha = 90;
constexpr int kpressedAlpha = 170;

// Confirmation before entering transparent-to-mouse mode
// (MainWindow::on_action_transparent_to_mouse()) - shown every time, no
// "don't show again" (deliberately no such option): it's the one
// place explaining the escape hatch, and skipping it after the first
// time would mean a user who forgot could turn this on with no idea how
// to get back. Same custom-chrome convention as every other dialog in
// this app (dialog_style.h) - "QDialog", not our own class name, as the
// panelStyleSheet() selector: this is a plain local class with no
// Q_OBJECT/moc, so metaObject()->className() reports the Qt base class,
// not ours (see RenameDialog, ui/hierarchy_panel.cpp, for the exact same
// reasoning - passing our own name there silently matched nothing and
// left the dialog unpainted).
class TransparentToMouseConfirmDialog : public QDialog
{
public:
    explicit TransparentToMouseConfirmDialog(QWidget* parent)
        : QDialog(parent)
    {
        setWindowFlags(Qt::Dialog | Qt::FramelessWindowHint);
        setAttribute(Qt::WA_TranslucentBackground, false);
        setAttribute(Qt::WA_StyledBackground);
        setWindowModality(Qt::ApplicationModal);
        setFixedWidth(kconfirmDialogWidth);

        auto colorPreset
            = SettingsHandler::get_instance()->get_current_color_preset();
        const QColor& textColor = colorPreset[EPresetsColorIdx::TextColor];
        const QColor& background
            = colorPreset[EPresetsColorIdx::BackgroundColor];
        const QColor& border = colorPreset[EPresetsColorIdx::BorderColor];
        const QColor& accent = colorPreset[EPresetsColorIdx::SelectionColor];

        familiar::dialog_style::apply_dialog_shadow(this);

        auto* outer = new QVBoxLayout(this);
        familiar::dialog_style::apply_dialog_margins(outer);
        outer->setSpacing(kconfirmDialogSpacing);

        auto* topRow = new QHBoxLayout();
        auto* titleLabel = new QLabel(tr("Transparent to Mouse"), this);
        QFont titleFont = titleLabel->font();
        titleFont.setBold(true);
        titleFont.setPointSize(titleFont.pointSize() + 1);
        titleLabel->setFont(titleFont);
        topRow->addWidget(titleLabel, 1);

        auto* closeBtn = familiar::dialog_style::make_close_button(
            this, "transparentConfirmCloseBtn");
        connect(closeBtn, &QPushButton::clicked, this, &QDialog::reject);
        topRow->addWidget(closeBtn);
        outer->addLayout(topRow);

        const QString appName = QCoreApplication::applicationName();
        auto* messageLabel = new QLabel(
            tr("Are you sure you want %1 to ignore mouse events?\n\n"
               "Disable this mode by giving the %1 window focus.")
                .arg(appName),
            this);
        messageLabel->setWordWrap(true);
        outer->addWidget(messageLabel);

        auto* buttonRow = new QHBoxLayout();
        buttonRow->addStretch();
        auto* cancelBtn = new QPushButton(tr("Cancel"), this);
        familiar::dialog_style::style_secondary_button(cancelBtn,
                                                       textColor,
                                                       border);
        connect(cancelBtn, &QPushButton::clicked, this, &QDialog::reject);
        buttonRow->addWidget(cancelBtn);
        auto* okBtn = new QPushButton(tr("OK"), this);
        familiar::dialog_style::style_primary_button(okBtn, accent);
        okBtn->setDefault(true);
        connect(okBtn, &QPushButton::clicked, this, &QDialog::accept);
        buttonRow->addWidget(okBtn);
        outer->addLayout(buttonRow);

        setStyleSheet(familiar::dialog_style::panel_style_sheet("QDialog",
                                                                background,
                                                                border,
                                                                textColor,
                                                                /*radiusPx=*/0)
                      + familiar::dialog_style::close_button_style_sheet(
                          "transparentConfirmCloseBtn", textColor, accent));
    }

protected:
    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton && windowHandle()) {
            windowHandle()->startSystemMove();
            event->accept();
            return;
        }
        QDialog::mousePressEvent(event);
    }
};

} // namespace

MainWindow::MainWindow(QWidget* parent)
    // ActionsMixin<T>'s constructor only forwards `parent` (no extra
    // QMainWindow flags argument); the custom flags this used to pass
    // are unconditionally overwritten later in this same constructor by
    // setWindowFlags(Qt::Window | Qt::FramelessWindowHint) below, so
    // dropping them here is not a behavior change.
    : ActionsMixin<QMainWindow>(parent)
    , hierarchyPanel_(new HierarchyPanel(this))
    , fileactions_(std::make_unique<FileActions>(*this))
    , tabpane_(new TabPane(this, *this))
    , autosaveTimer_(new QTimer(this))
    , recoveryTimer_(new QTimer(this))
{
    // FIRST, before anything below can possibly create the native window
    // (e.g. fireInitialCheckableCallbacks_() inside
    // build_menu_and_actions() invokes window-management action slots):
    // an X11 window's ARGB visual is fixed at creation time, so if the
    // window is ever created before WA_TranslucentBackground is set,
    // transparency is silently dead for the whole session.
    setAttribute(Qt::WA_TranslucentBackground);
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint);

    // tabpane_ is built here (constructor body), not via the
    // member-initializer list: building it constructs the first
    // CanvasView. Constructing it too early, before this class's own
    // setup is done, previously let Qt Designer's generated setupUi()
    // silently discard the real menu bar right after it was set (now
    // moot since setupUi() is gone, but the ordering still matters for
    // build_menu_and_actions() below).


    addDockWidget(Qt::LeftDockWidgetArea, hierarchyPanel_);
    // Actual initial visibility comes from the persisted "hierarchy"
    // action state via fireInitialCheckableCallbacks_() below (same
    // mechanism show_menubar/auto_hide_ui/always_on_top already use) -
    // this hide() is just so it isn't briefly visible before that fires.
    hierarchyPanel_->hide();

    build_menu_and_actions();
    connect(tabpane_,
            &TabPane::current_tab_changed,
            this,
            &MainWindow::on_current_tab_changed);
    // The first tab's own currentChanged(0) already fired inside
    // TabPane's constructor, before the connect() above existed - sync
    // manually here so the initial action enabled-state is correct.
    resync_actions_for_tab(tabpane_->current_widget());
    setWindowTitle("Familiar");
    // mainwindow.ui used to set this via its geometry property (800x600);
    // now that ui->setupUi() is gone, set a sane default size explicitly.
    resize(kdefaultWindowWidth, kdefaultWindowHeight);
    // Below this, the menu bar (File/Edit/.../Settings + the window
    // control icons) runs out of room and QMenuBar falls back to its own
    // built-in "»" overflow popup - which, over this frameless/
    // translucent window, paints as a solid black plate the instant it's
    // shown (no public hook to style/fix that popup itself - confirmed
    // visually). Simplest real fix: never let the window get that
    // narrow in the first place. Approximate, not measured against the
    // exact current font/DPI - nudge up if "»" still shows up at this
    // width.
    setMinimumWidth(kminWindowWidth);
    statusBar()->hide();

    setMouseTracking(true);

    connect(SettingsHandler::get_instance(),
            &SettingsHandler::settings_changed,
            this,
            &MainWindow::settings_changed_slot);
    settings_changed_slot();

    tabpane_->setWindowFlags(Qt::FramelessWindowHint);
    tabpane_->setAttribute(Qt::WA_TranslucentBackground);
    // Tab bar styling is set by settingsChangedSlot() above (line 65),
    // which already ran once with the initial settings - no need to
    // duplicate it here.
    setCentralWidget(tabpane_);
    // The menu bar already exists (built by the initial checkable
    // callbacks inside build_menu_and_actions() above); re-raise it above
    // the freshly-installed central widget.
    update_menubar_geometry();

    // WA_TranslucentBackground + frameless flags are set at the very top
    // of this constructor (see comment there) - don't re-apply here:
    // setWindowFlags() with identical flags is a no-op, but keeping a
    // second copy invites the two call sites drifting apart.

    setStyleSheet(
        "background: transparent; background-color: transparent;"); // + rgbaBackGroundStr_);
    setMouseTracking(true);

    // Central widget (tabpane_) covers the whole frameless window, so this
    // watches every mouse move to keep the border-resize cursor in sync.
    qApp->installEventFilter(this);

    // Dispatches Action mouse-chord/mixed aliases (Action::
    // get_mouse_bindings(), see widgets/controls/binding_dialogs.cpp) -
    // the mouse-side counterpart to Qt's native keyboard shortcut
    // dispatch. HeldButtonsTracker just observes; install it first so the
    // dispatcher can query held mouse buttons from a later keyPressEvent.
    qApp->installEventFilter(&HeldButtonsTracker::instance());
    qApp->installEventFilter(new ActionMouseDispatcher(this, this));

    // Periodic autosave - see onAutosaveTimeout_()/
    // restartAutosaveTimer_() in mainwindow.h for the full picture.

    connect(autosaveTimer_,
            &QTimer::timeout,
            this,
            &MainWindow::on_autosave_timeout);
    connect(&SettingsEvents::instance(),
            &SettingsEvents::autosave_settings_changed,
            this,
            &MainWindow::restart_autosave_timer);
    restart_autosave_timer();

    // Crash recovery - see onRecoveryTimeout_() in
    // mainwindow.h. Always-on (unlike autosaveTimer_ above, not gated by
    // Save/autosave_enabled): it writes into its own recovery/ folder,
    // never the tab's real file, so there's no user-facing reason to
    // ever disable it.

    connect(recoveryTimer_,
            &QTimer::timeout,
            this,
            &MainWindow::on_recovery_timeout);
    recoveryTimer_->start(krecoveryIntervalMs);

    // A clean exit means every tab's fate (saved or explicitly discarded)
    // has already been decided - nothing left in the recovery folder at
    // this point still needs recovering next launch. aboutToQuit() fires
    // exactly once on any normal shutdown path (qApp->exit() from
    // exitProject(), or the default quitOnLastWindowClosed after
    // closeEvent() accepts) - a real crash never reaches it, which is
    // exactly the point.
    connect(qApp, &QApplication::aboutToQuit, this, [this] {
        // In this order, and the timer stopped first: snapshots are
        // written on a background thread now, so a tick landing between
        // here and the event loop actually stopping would read a tab
        // and queue an archive for the folder that is about to be
        // wiped. shutdown() alone would cover it (it refuses anything
        // further), stopping the timer says why.
        recoveryTimer_->stop();
        familiar::recovery::shutdown();
        familiar::recovery::clear();
    });

    // The startup recovery CHECK itself deliberately does NOT happen
    // here - see showOrOfferRecovery()'s comment (mainwindow.h): it has
    // to run before this window is ever shown, which main() controls,
    // not this constructor.
}


MainWindow::~MainWindow()
{
    delete tabpane_;
}


void MainWindow::quit_project()
{
    if (check_save()) {
        exit_project();
    }
}


void MainWindow::save_all()
{
    for (int i = tabpane_->count() - 1; i >= 0; --i) {
        tabpane_->set_current_index(i);

        auto ret = fileactions_->save_file();
        (void) ret;
    }
}

void MainWindow::on_autosave_timeout()
{
    // Unlike saveAll() above, this never touches tabpane_->setCurrentIndex()
    // - flipping the visibly-active tab every autosave tick would be a
    // jarring background interruption. FileActions::saveFile(CanvasView*,
    // path) exists specifically so this can save each tab in place.
    const int count = tabpane_->count();
    for (int i = 0; i < count; ++i) {
        CanvasView* cv = tabpane_->widget_at(i);
        if (cv->is_modified() && !cv->is_untitled()) {
            FLOG_INFO(Ch::IO, "Autosaving {}", cv->path().toStdString());
            fileactions_->save_file(cv, cv->path());
        }
    }
}

void MainWindow::restart_autosave_timer()
{
    autosaveTimer_->stop();
    const bool enabled = FamSettings::value_or_default(
                             QStringLiteral("Save/autosave_enabled"))
                             .toBool();
    const int seconds = FamSettings::value_or_default(
                            QStringLiteral("Save/autosave_interval_seconds"))
                            .toInt();
    if (enabled) {
        autosaveTimer_->start(seconds * kmillisecondsPerSecond);
    }
}

void MainWindow::on_recovery_timeout()
{
    const int count = tabpane_->count();
    for (int i = 0; i < count; ++i) {
        CanvasView* cv = tabpane_->widget_at(i);
        // Unlike onAutosaveTimeout_() above, untitled tabs are NOT
        // skipped here - they're exactly the highest-risk data (never
        // written anywhere else) that this feature exists to protect.
        //
        // needs_recovery_snapshot(), not is_modified(): the latter stays
        // true until the next manual save, so a dirty tab nobody is
        // touching used to be rewritten in full on every single tick.
        if (cv->needs_recovery_snapshot()) {
            familiar::recovery::save(cv);
        }
    }
}

void MainWindow::show_or_offer_recovery(const QString& startupFile)
{
    const QList<familiar::recovery::Entry> entries = familiar::recovery::scan();

    if (entries.isEmpty()) {
        show();
        if (!startupFile.isEmpty()) {
            fileactions_->process_open_file(startupFile);
        }
        return;
    }
    // Parented to nullptr, not `this` - this window isn't shown yet, and
    // shouldn't be implied as this dialog's owner while it's invisible.
    auto* dlg = new RecoveryDialog(*fileactions_, entries, nullptr);
    // Both show() and the startupFile load wait for the dialog to
    // actually close now - previously processOpenFile(startupFile) ran
    // synchronously in main() right after this function returned, i.e.
    // BEFORE the (non-modal) dialog had a chance to process a Restore
    // click, so a recovery snapshot for that exact file raced its own
    // restore: whichever tab processOpenFile() had already claimed for
    // it was no longer "blank" by the time Restore ran, so restoring
    // landed in a SECOND, duplicate tab instead. Deferring here
    // instead lets processOpenFile()'s own existing "already open ->
    // switch to that tab" dedup (see its top) do the right thing
    // either way: if the user restored it, that tab already exists and
    // this just switches to it; if they declined/unchecked it, no such
    // tab exists yet and this loads it fresh from disk exactly as
    // before.
    connect(dlg, &QObject::destroyed, this, [this, startupFile]() {
        show();
        if (!startupFile.isEmpty()) {
            fileactions_->process_open_file(startupFile);
        }
    });
}

void MainWindow::new_file()
{
    fileactions_->new_file();
}


void MainWindow::settings_window()
{
    auto* widget = new SettingsWindow(this, this->parentWidget());

    widget->show();
    centered_widget(this, widget);
}

void MainWindow::open_keyboard_shortcuts_settings()
{
    auto* widget = new SettingsWindow(this, this->parentWidget());
    widget->select_category(tr("Keyboard Shortcuts"));
    widget->show();
    centered_widget(this, widget);
}


void MainWindow::save_file()
{
    fileactions_->save_file();
}


void MainWindow::quit()
{
    quit_project();
}

void MainWindow::open_file()
{
    fileactions_->open_file();
}


void MainWindow::save_file_as()
{
    fileactions_->save_file_as();
}

void MainWindow::settings_changed_slot()
{
    auto* settings = SettingsHandler::get_instance();
    auto colorPreset = settings->get_current_color_preset();
    backGroundColor_ = colorPreset[EPresetsColorIdx::BackgroundColor];
    currentOpacity_ = settings->get_current_opacity();
    rgbaBackGroundStr_ = QString("rgba(%1, %2, %3, %4);")
                             .arg(backGroundColor_.red())
                             .arg(backGroundColor_.green())
                             .arg(backGroundColor_.blue())
                             .arg(currentOpacity_);

    const QColor& textColor = colorPreset[EPresetsColorIdx::TextColor];
    // All tabs share the same background color; the selected one is
    // marked only by a selection-color underline. Unselected tabs get the
    // same 2px border in a transparent color rather than no border at
    // all, so the box model stays identical and tabs don't resize when
    // the selection changes.
    const QColor& selectionColor = colorPreset[EPresetsColorIdx::SelectionColor];
    const QColor& borderColor = colorPreset[EPresetsColorIdx::BorderColor];
    auto rgb = [](const QColor& c) {
        return QString("rgb(%1, %2, %3)")
            .arg(c.red())
            .arg(c.green())
            .arg(c.blue());
    };
    // Same unstyled-tooltip-over-translucent-window issue as
    // updateWindowControlsStyle_(): without an explicit QToolTip rule,
    // hovering the tab close button shows a solid black plate. Tooltips
    // have no alpha channel - keep the color fully opaque.
    tabpane_->setStyleSheet(
        QString("QTabBar::tab { background: %1; color: %2; "
                "border-bottom: 2px solid transparent; "
                "padding: 6px 14px; } "
                "QTabBar::tab:selected { border-bottom: 2px solid %3; } "
                "QTabWidget::pane { border: 1px solid lightgray; top:-1px; "
                "background: transparent; } "
                "QToolTip { background-color: %1; color: %2; "
                "border: 1px solid %4; }")
            .arg(rgb(backGroundColor_),
                 rgb(textColor),
                 rgb(selectionColor),
                 rgb(borderColor)));
    setStyleSheet(
        "background: transparent; background-color: transparent; "); // + rgbaBackGroundStr_);
    update_window_controls_style();
    update_menubar_style();
    refresh_menu_style();
    update();
}


bool MainWindow::check_save()
{
    bool found = false;
    std::map<int, QString> items;
    const int count = tabpane_->count();
    for (int i = 0; i < count; i++) {
        auto* canvas = tabpane_->widget_at(i);
        canvas->end_model_edit();
        if (canvas->is_modified()) {
            found = true;
            items.emplace(i, canvas->path());
        }
    }

    if (found) {
        // Fire-and-forget, same as RecoveryDialog - SaveAllDialog shows
        // and self-deletes (WA_DeleteOnClose) on its own.
        new SaveAllDialog(this, items);
        return false;
    }
    return true;
}

void MainWindow::save_all_window_save_cb(SaveAllDialog* w,
                                         const std::map<int, bool>& m)
{
    w->close();

    // `m` is keyed by tab index, captured by check_save() before this
    // dialog was even shown - and every close below shifts every index
    // after it. So the indices are turned into views FIRST, while they
    // still mean what they meant, and re-derived from the view right
    // before each use (TabPane::index_of()).
    //
    // `m` holds exactly the MODIFIED tabs check_save() offered, checked =
    // save. The unmodified ones were never in the dialog and must not be
    // touched: this loop used to walk every remaining tab instead, so an
    // unmodified untitled tab - the blank one every session starts with -
    // reached save_file(), whose path does not exist, which falls back to
    // save_file_as() and popped a Save As dialog on the way out of the
    // application. An unmodified titled tab got its file pointlessly
    // rewritten for the same reason.
    QList<CanvasView*> toDiscard;
    QList<CanvasView*> toSave;
    for (const auto& [index, save] : m) {
        if (CanvasView* view = tabpane_->widget_at(index)) {
            (save ? toSave : toDiscard).append(view);
        }
    }

    // recovery::remove() per closed tab even though a clean exit wipes
    // the whole folder anyway (the aboutToQuit hook in this class's
    // constructor): this function does NOT always end in an exit. A
    // cancelled save below leaves the application running with these
    // tabs already gone, and a later crash in that same run would then
    // offer to recover work the user explicitly discarded here. Exactly
    // the case recovery::remove() exists for - see its comment
    // (recovery.h) - and the same ordering TabPane::on_tab_closed()
    // uses: only once the tab's fate is actually settled.
    for (CanvasView* view : toDiscard) {
        FLOG_DEBUG(Ch::UI, "discarding {}", view->path().toStdString());
        familiar::recovery::remove(view->recovery_id());
        tabpane_->close_tab_by_index(tabpane_->index_of(view));
    }

    bool everythingSaved = true;
    for (CanvasView* view : toSave) {
        FLOG_DEBUG(Ch::UI, "saving {}", view->path().toStdString());
        // save_file() works on the current tab, and so does the
        // save_file_as() it falls back to for an untitled one - which a
        // modified, never-saved tab in this list genuinely is. Same
        // reason TabPane::on_tab_closed() activates the tab it is asking
        // about.
        tabpane_->set_current_index(tabpane_->index_of(view));
        if (fileactions_->save_file() != QDialog::Accepted) {
            // Cancelled or failed: keep this tab (and the application)
            // open rather than discarding work nobody agreed to lose.
            everythingSaved = false;
            continue;
        }
        familiar::recovery::remove(view->recovery_id());
        tabpane_->close_tab_by_index(tabpane_->index_of(view));
    }

    if (everythingSaved) {
        exit_project();
    }
}

void MainWindow::cleanup_workplace()
{
    //    canvasWidget->cleanupWorkplace();
}

void MainWindow::exit_project()
{
    qApp->exit(0); // Is it correct way?
}

TabPane& MainWindow::tab_pane()
{
    return *tabpane_;
}

FileActions& MainWindow::file_actions()
{
    return *fileactions_;
}

// ─── Window-level actions ─────────────────────────────────────────────────────
// Owned by MainWindow: a single QAction set for the whole app (ActionsMixin),
// since the menu bar/shortcuts are shared across all tabs.

// File
void MainWindow::on_action_new_scene()
{
    file_actions().new_file();
}

void MainWindow::on_action_open()
{
    file_actions().open_file();
}

void MainWindow::on_action_import_pureref()
{
    if (auto* cv = tab_pane().current_widget()) {
        cv->on_action_import_pureref();
    }
}

void MainWindow::on_action_open_recent_file(const QString& filename)
{
    file_actions().process_open_file(filename);
}

void MainWindow::on_action_quit()
{
    quit_project();
}

// View
void MainWindow::on_action_fullscreen(bool checked)
{
    // fireInitialCheckableCallbacks_() (action_mixin.h) invokes this at
    // startup, inside the constructor - showNormal()/showFullScreen()
    // would map the native window before WA_TranslucentBackground and
    // the frameless flags are set (they come later in the ctor), and an
    // X11 window keeps the non-ARGB visual it was created with forever:
    // transparency silently dies for the whole session. Only act on real
    // user toggles of an already-shown window.
    if (!isVisible()) {
        return;
    }
    if (checked) {
        showFullScreen();
    } else {
        showNormal();
    }
}

void MainWindow::on_action_always_on_top(bool checked)
{
    // Same startup-callback guard as on_action_fullscreen() above - the
    // unconditional destroy()/create()/show() below used to run inside
    // the constructor (before the translucency attributes were set) and
    // permanently broke WA_TranslucentBackground for the session.
    if (windowFlags().testFlag(Qt::WindowStaysOnTopHint) == checked) {
        return;
    }
    setWindowFlag(Qt::WindowStaysOnTopHint, checked);
    // destroy()+create(), not hide()+show(): the window manager (X11's
    // WindowStaysOnTopHint maps to _NET_WM_STATE_ABOVE) can ignore a flag
    // change on an already-mapped window - hide/show remaps the same
    // native window handle, while destroy/create forces Qt to hand the
    // WM a brand new one with the current flags applied from scratch.
    destroy();
    create();
    show();
}

void MainWindow::on_action_transparent_to_mouse(bool checked)
{
    // Click-through overlay mode - for tracing over another
    // app (Photoshop etc.): the window stays visible (and, combined with
    // Always On Top below, stays on screen above everything) but every
    // mouse event passes straight through to whatever's underneath, as
    // if this window weren't there at all.
    if (windowFlags().testFlag(Qt::WindowTransparentForInput) == checked) {
        return;
    }

    if (checked) {
        TransparentToMouseConfirmDialog confirm(this);
        if (confirm.exec() != QDialog::Accepted) {
            // Un-check without re-entering this slot - QAction::toggled
            // is what got us here in the first place (ActionsMixin, see
            // action_mixin.h), so a plain setChecked() would recurse
            // right back into "checked=false" territory above and
            // return early anyway (harmless), but blocking it is more
            // direct about "this click didn't actually happen".
            if (const Action* a = get_actions().find("transparent_to_mouse");
                a && a->qaction()) {
                const QSignalBlocker blocker(a->qaction());
                a->qaction()->setChecked(false);
            }
            return;
        }
        // Always forced on alongside transparent-to-mouse -
        // without it, the window can just as easily end up buried under
        // whatever you're tracing over instead of staying visible above
        // it. Routed through the real action (not setWindowFlag()
        // directly) so its own checkbox/corner pin button stay in sync -
        // one extra destroy()/create() cycle, not worth special-casing
        // away. Only tracked (forcedAlwaysOnTopForTransparency_) - and so
        // only reverted below on the way back out - if it was actually
        // WE who flipped it; already-on beforehand means it's the user's
        // own independent choice, left alone either way.
        forcedAlwaysOnTopForTransparency_ = false;
        if (const Action* a = get_actions().find("always_on_top");
            a && a->qaction() && !a->qaction()->isChecked()) {
            a->qaction()->setChecked(true);
            forcedAlwaysOnTopForTransparency_ = true;
        }
        // The very act of destroy()+create()+show() below re-activating
        // this window would otherwise immediately satisfy changeEvent()'s
        // own "regained focus -> auto-exit" check before the user ever
        // left - sawDeactivationSinceTransparentEnabled_ gates that on a
        // real intervening Alt-Tab-away first.
        sawDeactivationSinceTransparentEnabled_ = false;
    } else if (forcedAlwaysOnTopForTransparency_) {
        forcedAlwaysOnTopForTransparency_ = false;
        if (const Action* a = get_actions().find("always_on_top");
            a && a->qaction()) {
            a->qaction()->setChecked(false);
        }
    }

    setWindowFlag(Qt::WindowTransparentForInput, checked);
    // Same destroy()+create()+show() as on_action_always_on_top() above -
    // the window manager can ignore a flag change on an already-mapped
    // window.
    destroy();
    create();
    show();
}

// ── Menu bar ─────────────────────────────────────────────────────────────────
// One long-lived QMenuBar laid at the top of the window (see mainwindow.h
// for why it is not installed via setMenuBar()). Two independent checkable
// actions drive it: show_menubar (exists/visible at all) and auto_hide_ui
// (fade the menu bar and the tab bar out when the cursor leaves the top
// strip, fade them back in when it returns). Both slots funnel into
// applyMenubarState_() so their initial firing order
// (fireInitialCheckableCallbacks_) is irrelevant.

void MainWindow::on_action_show_menubar(bool /*checked*/)
{
    apply_menubar_state();
}

void MainWindow::on_action_auto_hide_ui(bool /*checked*/)
{
    apply_menubar_state();
}

void MainWindow::on_action_hierarchy(bool checked)
{
    hierarchyPanel_->setVisible(checked);
}

void MainWindow::ensure_menubar()
{
    if (menubar_) {
        return;
    }

    menubar_ = create_menubar();
    menubar_->setParent(this);
    update_menubar_style();

    // Window controls in the top-right corner. They live inside the menu
    // bar on purpose: with show_menubar off the app is a "clean" overlay
    // and the controls disappear together with it (actions/shortcuts keep
    // working).
    auto* corner = new QWidget(menubar_);
    windowControls_ = corner;
    auto* lay = new QHBoxLayout(corner);
    lay->setContentsMargins(4, 0, 4, 0);
    lay->setSpacing(2);
    auto makeButton = [corner, lay](const QString& glyph,
                                    const QString& tooltip) {
        auto* b = new QToolButton(corner);
        b->setText(glyph);
        b->setToolTip(tooltip);
        b->setAutoRaise(true);
        lay->addWidget(b);
        return b;
    };

    QToolButton* onTopBtn = makeButton("▲", "Always on top");
    const QToolButton* minBtn = makeButton("–", "Minimize");
    const QToolButton* maxBtn = makeButton("□", "Maximize / Restore");
    const QToolButton* closeBtn = makeButton("✕", "Close");

    // Mirror the existing checkable always_on_top action instead of
    // duplicating its destroy()/create() logic - toggling either side
    // keeps the other in sync through the QAction.
    if (const Action* a = get_actions().find("always_on_top");
        a && a->qaction()) {
        onTopBtn->setCheckable(true);
        onTopBtn->setChecked(a->qaction()->isChecked());
        connect(onTopBtn,
                &QToolButton::clicked,
                a->qaction(),
                &QAction::setChecked);
        connect(a->qaction(),
                &QAction::toggled,
                onTopBtn,
                &QToolButton::setChecked);
    }
    connect(minBtn, &QToolButton::clicked, this, &MainWindow::showMinimized);
    connect(maxBtn, &QToolButton::clicked, this, [this] {
        if (isMaximized()) {
            showNormal();
        } else {
            showMaximized();
        }
    });
    // close() runs closeEvent() -> checkSave(), same as quitting from the
    // window manager.
    connect(closeBtn, &QToolButton::clicked, this, &MainWindow::close);

    menubar_->setCornerWidget(corner, Qt::TopRightCorner);
    update_window_controls_style();

    // Fade machinery - same QVariantAnimation pattern as the selection
    // outline fade in CanvasView. One animation drives both opacity
    // effects (menu bar + tab bar); the effects are only enabled while
    // hidden or animating, so fully-shown UI paints directly.
    menubarOpacity_ = new QGraphicsOpacityEffect(menubar_);
    menubarOpacity_->setOpacity(1.0);
    menubarOpacity_->setEnabled(false);
    menubar_->setGraphicsEffect(menubarOpacity_);

    tabbarOpacity_ = new QGraphicsOpacityEffect(tabpane_->tab_bar());
    tabbarOpacity_->setOpacity(1.0);
    tabbarOpacity_->setEnabled(false);
    tabpane_->tab_bar()->setGraphicsEffect(tabbarOpacity_);

    uiFadeAnim_ = new QVariantAnimation(this);
    connect(uiFadeAnim_,
            &QVariantAnimation::valueChanged,
            this,
            [this](const QVariant& value) {
                uiOpacity_ = value.toReal();
                menubarOpacity_->setOpacity(uiOpacity_);
                tabbarOpacity_->setOpacity(uiOpacity_);
                // The window's own background fill under the strip fades
                // too (paintEvent).
                update();
            });
    connect(uiFadeAnim_, &QVariantAnimation::finished, this, [this] {
        // Fully shown again - drop back to direct (effect-less) painting.
        if (uiFadeTargetVisible_) {
            menubarOpacity_->setEnabled(false);
            tabbarOpacity_->setEnabled(false);
        }
    });

    uiHideTimer_ = new QTimer(this);
    uiHideTimer_->setSingleShot(true);
    uiHideTimer_->setInterval(kuiHideDelayMs);
    connect(uiHideTimer_,
            &QTimer::timeout,
            this,
            &MainWindow::on_ui_hide_timeout);
}

void MainWindow::update_window_controls_style()
{
    if (!windowControls_) {
        return;
    }

    auto colorPreset
        = SettingsHandler::get_instance()->get_current_color_preset();
    const QColor& text = colorPreset[EPresetsColorIdx::TextColor];
    const QColor& background = colorPreset[EPresetsColorIdx::BackgroundColor];
    const QColor& border = colorPreset[EPresetsColorIdx::BorderColor];
    const QColor& selection = colorPreset[EPresetsColorIdx::SelectionColor];
    auto rgba = [](const QColor& c, int alpha) {
        return QStringLiteral("rgba(%1, %2, %3, %4)")
            .arg(c.red())
            .arg(c.green())
            .arg(c.blue())
            .arg(alpha);
    };

    // The window-wide "background: transparent" stylesheet strips
    // QToolButton's native hover/checked rendering, so spell the states
    // out explicitly. The QToolTip rule is here for the same reason the
    // context menu gets one in action_mixin.h: an unstyled tooltip over a
    // translucent window paints as a solid black plate. Tooltips have no
    // alpha channel - keep their colors fully opaque.
    windowControls_->setStyleSheet(
        QStringLiteral("QToolButton {"
                       "  background: transparent;"
                       "  color: %1;"
                       "  border: none;"
                       "  border-radius: 4px;"
                       "  padding: 2px 6px;"
                       "}"
                       "QToolButton:hover { background-color: %2; }"
                       "QToolButton:pressed { background-color: %3; }"
                       "QToolButton:checked { background-color: %3; }"
                       "QToolTip {"
                       "  background-color: %4;"
                       "  color: %1;"
                       "  border: 1px solid %5;"
                       "}")
            .arg(text.name(),
                 rgba(selection, khoverAlpha),
                 rgba(selection, kpressedAlpha),
                 background.name(),
                 border.name()));
}

void MainWindow::update_menubar_style()
{
    if (!menubar_) {
        return;
    }

    auto colorPreset
        = SettingsHandler::get_instance()->get_current_color_preset();
    const QColor& text = colorPreset[EPresetsColorIdx::TextColor];
    const QColor& background = colorPreset[EPresetsColorIdx::BackgroundColor];
    const QColor& selection = colorPreset[EPresetsColorIdx::SelectionColor];
    auto rgba = [](const QColor& c, int alpha) {
        return QStringLiteral("rgba(%1, %2, %3, %4)")
            .arg(c.red())
            .arg(c.green())
            .arg(c.blue())
            .arg(alpha);
    };

    // Opaque background (not transparent like windowControls_'s own
    // QToolButtons) - this bar is the one thing at the very top of the
    // frameless/translucent window that should read as a solid strip,
    // same as tabpane_'s own QTabBar::tab fill just below it
    // (settingsChangedSlot() above).
    menubar_->setStyleSheet(QStringLiteral("QMenuBar {"
                                           "  background-color: %1;"
                                           "  color: %2;"
                                           "}"
                                           "QMenuBar::item {"
                                           "  background: transparent;"
                                           "  color: %2;"
                                           "  padding: 4px 6px;"
                                           "}"
                                           "QMenuBar::item:selected {"
                                           "  background-color: %3;"
                                           "}"
                                           "QMenuBar::item:pressed {"
                                           "  background-color: %4;"
                                           "}")
                                .arg(background.name(),
                                     text.name(),
                                     rgba(selection, khoverAlpha),
                                     rgba(selection, kpressedAlpha)));
}

void MainWindow::apply_menubar_state()
{
    ensure_menubar();

    const Action* show = get_actions().find("show_menubar");
    const Action* autoHide = get_actions().find("auto_hide_ui");
    const bool shown = show && show->qaction() && show->qaction()->isChecked();
    const bool wantAutoHide = autoHide && autoHide->qaction()
                              && autoHide->qaction()->isChecked();

    // Auto-hide is meaningless without a menu bar - grey it out.
    if (autoHide && autoHide->qaction()) {
        autoHide->qaction()->setEnabled(shown);
    }

    autoHideUi_ = shown && wantAutoHide;

    // Reset any in-flight fade to a clean, fully-opaque state.
    uiFadeAnim_->stop();
    uiHideTimer_->stop();
    menubarOpacity_->setEnabled(false);
    menubarOpacity_->setOpacity(1.0);
    tabbarOpacity_->setEnabled(false);
    tabbarOpacity_->setOpacity(1.0);
    uiFadeTargetVisible_ = true;
    uiOpacity_ = 1.0;

    menubar_->setVisible(shown);
    if (autoHideUi_) {
        // Start visible, then fade away unless the cursor is over the
        // strip (the timeout re-checks).
        uiHideTimer_->start();
    }

    update_menubar_geometry();
    update();
}

void MainWindow::update_menubar_geometry()
{
    if (!menubar_) {
        return;
    }
    const int h = menubar_->sizeHint().height();
    menubar_->setGeometry(0, 0, width(), h);
    // The central widget is (re)set after the initial applyMenubarState_()
    // call in the constructor, which would stack it above us.
    menubar_->raise();

    const Action* show = get_actions().find("show_menubar");
    const bool shown = show && show->qaction() && show->qaction()->isChecked();
    // The strip is reserved whenever the menu bar is enabled, auto-hide
    // included: the tab bar sits at the very top of the central widget,
    // i.e. exactly under the reveal zone - an overlaying bar would cover
    // the tabs the moment the cursor approaches them. With the strip
    // always reserved, auto-hide only blanks the strip visually and the
    // canvas/tabs never move or get covered.
    setContentsMargins(0, shown ? h : 0, 0, 0);
}

void MainWindow::start_ui_fade(bool visible)
{
    uiFadeTargetVisible_ = visible;
    menubarOpacity_->setEnabled(true);
    tabbarOpacity_->setEnabled(true);
    uiFadeAnim_->stop();
    uiFadeAnim_->setStartValue(menubarOpacity_->opacity());
    uiFadeAnim_->setEndValue(visible ? 1.0 : 0.0);
    // Reveal must feel immediate; hiding matches the unhurried selection
    // outline fade (canvasview.cpp).
    uiFadeAnim_->setDuration(visible ? kuiRevealFadeMs : kuiHideFadeMs);
    uiFadeAnim_->start();
}

void MainWindow::on_ui_hide_timeout()
{
    if (!autoHideUi_ || !uiFadeTargetVisible_) {
        return;
    }
    // Keep the UI while one of the menu bar's popups is open, or if the
    // cursor came back without generating a move (e.g. menu closed via
    // Esc) - re-arm and check again later.
    if (qApp->activePopupWidget()
        || ui_strip_contains(mapFromGlobal(QCursor::pos()))) {
        uiHideTimer_->start();
        return;
    }
    start_ui_fade(false);
}

void MainWindow::handle_ui_hover(const QPoint& pos)
{
    if (!autoHideUi_) {
        return;
    }

    if (ui_strip_contains(pos)) {
        uiHideTimer_->stop();
        if (!uiFadeTargetVisible_) {
            start_ui_fade(true);
        }
    } else if (uiFadeTargetVisible_ && !uiHideTimer_->isActive()) {
        uiHideTimer_->start();
    }
}

bool MainWindow::try_start_window_drag(const QPoint& pos)
{
    if (!windowHandle()) {
        return false;
    }

    // Empty menu bar space drags the window; a menu title opens its
    // menu, the corner controls keep their clicks.
    if (menubar_ && menubar_->isVisible()) {
        const QPoint local = menubar_->mapFromParent(pos);
        if (menubar_->rect().contains(local)) {
            if (menubar_->actionAt(local) || menubar_->childAt(local)) {
                return false;
            }
            windowHandle()->startSystemMove();
            return true;
        }
    }

    // Same for the tab-bar row: a click on a tab (or its close button)
    // switches/closes it, anywhere else in the row - including the empty
    // space right of the last tab, which belongs to the QTabWidget, not
    // the QTabBar - drags the window.
    if (const QTabBar* tb = tabpane_ ? tabpane_->tab_bar() : nullptr;
        tb && tb->isVisible()) {
        const QRect row(0,
                        tb->mapTo(this, QPoint(0, 0)).y(),
                        width(),
                        tb->height());
        if (row.contains(pos)) {
            const QPoint local = tb->mapFrom(this, pos);
            if (tb->rect().contains(local)
                && (tb->tabAt(local) >= 0 || tb->childAt(local))) {
                return false;
            }
            windowHandle()->startSystemMove();
            return true;
        }
    }
    return false;
}

bool MainWindow::ui_strip_contains(const QPoint& pos) const
{
    return QRect(0, 0, width(), ui_strip_height()).contains(pos);
}

int MainWindow::ui_strip_height() const
{
    if (!menubar_) {
        return 0;
    }
    // Menu bar strip plus the tab bar right under it - the reveal zone,
    // the "don't hide yet" zone and the background region that fades
    // along with the widgets (paintEvent).
    int h = menubar_->sizeHint().height();
    if (const QTabBar* tb = tabpane_ ? tabpane_->tab_bar() : nullptr) {
        h += tb->height();
    }
    return h;
}

// Settings / Help
void MainWindow::on_action_command_palette()
{
    CommandPalette palette(get_actions(), this);
    palette.move(mapToGlobal(QPoint((width() - palette.width()) / 2, 18)));
    if (palette.exec() == QDialog::Accepted) {
        if (QAction* action = palette.selected_action(); action
            && action->isEnabled()) {
            action->trigger();
        }
    }
}

void MainWindow::on_action_settings()
{
    settings_window();
}

// A public slot, dispatched BY NAME through QMetaObject::invokeMethod (its
// name is a callback string in actions/actions.cpp). moc doesn't register
// static members as slots, so making this static would compile fine and
// then fail to find the method at runtime.
// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
void MainWindow::on_action_open_settings_dir()
{
    const QString dir
        = QFileInfo(SettingsHandler::settings_file_name()).absolutePath();
    QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
}

void MainWindow::on_action_help()
{
    new HelpDialog(this);
}

void MainWindow::on_action_about()
{
    new AboutDialog(this);
}

void MainWindow::on_action_debuglog()
{
    new DebugLogDialog(this);
}

// ─── Per-tab actions ───────────────────────────────────────────────────────────
// Thin forwarders to the currently active tab. Real logic lives on
// CanvasView. Guarded against a null currentWidget(): TabPane::onTabClosed()
// briefly has zero tabs while replacing the last closed one with a fresh
// untitled tab, which can surface here via Qt's synchronous signal delivery.

// File
void MainWindow::on_action_save()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_save();
    }
}
void MainWindow::on_action_save_as()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_save_as();
    }
}
void MainWindow::on_action_export_scene()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_export_scene();
    }
}
void MainWindow::on_action_export_images()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_export_images();
    }
}

// Edit
void MainWindow::on_action_undo()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_undo();
    }
}
void MainWindow::on_action_redo()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_redo();
    }
}
void MainWindow::on_action_select_all()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_select_all();
    }
}
void MainWindow::on_action_deselect_all()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_deselect_all();
    }
}
void MainWindow::on_action_cut()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_cut();
    }
}
void MainWindow::on_action_copy()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_copy();
    }
}
void MainWindow::on_action_paste()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_paste();
    }
}
void MainWindow::on_action_duplicate()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_duplicate();
    }
}
void MainWindow::on_action_delete_items()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_delete_items();
    }
}
void MainWindow::on_action_raise_to_top()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_raise_to_top();
    }
}
void MainWindow::on_action_lower_to_bottom()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_lower_to_bottom();
    }
}
void MainWindow::on_action_group()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_group();
    }
}
void MainWindow::on_action_ungroup()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_ungroup();
    }
}

// View
void MainWindow::on_action_fit_scene()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_fit_scene();
    }
}
void MainWindow::on_action_fit_selection()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_fit_selection();
    }
}
void MainWindow::on_action_zoom_in()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_zoom_in();
    }
}
void MainWindow::on_action_zoom_out()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_zoom_out();
    }
}
// Insert
void MainWindow::on_action_insert_images()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_insert_images();
    }
}
void MainWindow::on_action_insert_model()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_insert_model();
    }
}
void MainWindow::on_action_insert_text()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_insert_text();
    }
}

// Transform
void MainWindow::on_action_crop()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_crop();
    }
}
void MainWindow::on_action_flip_horizontally()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_flip_horizontally();
    }
}
void MainWindow::on_action_flip_vertically()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_flip_vertically();
    }
}
void MainWindow::on_action_reset_scale()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_reset_scale();
    }
}
void MainWindow::on_action_reset_rotation()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_reset_rotation();
    }
}
void MainWindow::on_action_reset_flip()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_reset_flip();
    }
}
void MainWindow::on_action_reset_crop()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_reset_crop();
    }
}
void MainWindow::on_action_reset_transforms()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_reset_transforms();
    }
}

// Normalize
void MainWindow::on_action_normalize_height()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_normalize_height();
    }
}
void MainWindow::on_action_normalize_width()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_normalize_width();
    }
}
void MainWindow::on_action_normalize_size()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_normalize_size();
    }
}

// Arrange
void MainWindow::on_action_arrange_optimal()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_arrange_optimal();
    }
}
void MainWindow::on_action_arrange_horizontal()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_arrange_horizontal();
    }
}
void MainWindow::on_action_arrange_vertical()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_arrange_vertical();
    }
}
void MainWindow::on_action_arrange_square()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_arrange_square();
    }
}

// Images
void MainWindow::on_action_change_opacity()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_change_opacity();
    }
}
void MainWindow::on_action_grayscale()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_grayscale();
    }
}
void MainWindow::on_action_show_color_gamut()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_show_color_gamut();
    }
}
void MainWindow::on_action_sample_color()
{
    if (auto* cv = tabpane_->current_widget()) {
        cv->on_action_sample_color();
    }
}

// ─── Tab-switch action resync ─────────────────────────────────────────────────

void MainWindow::resync_actions_for_tab(CanvasView* cv)
{
    // hookedScene_/hookedUndoStack_ are QPointer: if the previously-hooked
    // tab's scene/undoStack were already destroyed (this function can be
    // re-entered from inside the old tab's own ~CanvasView(), since Qt
    // emits currentChanged(-1) synchronously while QTabWidget removes the
    // about-to-be-destroyed widget), they've already nulled themselves
    // out and these disconnect() calls safely no-op instead of touching
    // freed memory.
    if (hookedScene_) {
        disconnect(hookedScene_, nullptr, this, nullptr);
    }
    if (hookedUndoStack_) {
        disconnect(hookedUndoStack_, nullptr, this, nullptr);
    }
    hookedScene_ = nullptr;
    hookedUndoStack_ = nullptr;

    if (!cv) {
        // Transient zero-tab moment (TabPane::onTabClosed replacing the
        // last closed tab); the very next currentTabChanged call, still
        // in the same call stack, corrects this.
        hierarchyPanel_->set_scene(nullptr, nullptr);
        return;
    }

    hookedScene_ = cv->scene();
    hookedUndoStack_ = cv->undo_stack();

    connect(hookedScene_,
            &CanvasScene::changed,
            this,
            &MainWindow::on_active_scene_changed);
    connect(hookedScene_,
            &CanvasScene::selectionChanged,
            this,
            &MainWindow::on_active_selection_changed);
    connect(hookedUndoStack_,
            &QUndoStack::canUndoChanged,
            this,
            &MainWindow::on_active_can_undo_changed);
    connect(hookedUndoStack_,
            &QUndoStack::canRedoChanged,
            this,
            &MainWindow::on_active_can_redo_changed);
    // Hierarchy panel rebuild trigger. NOT CanvasScene::changed() (used
    // to be - see hierarchy_panel.h's own history comment): that signal
    // also fires continuously for as long as any GifItem is animating,
    // which starved a debounce forever and, even throttled, meant a
    // pointless rebuild every ~150ms just from a gif playing.
    // indexChanged only fires for real command-driven mutations -
    // animation doesn't push undo commands. The one gap this leaves
    // (background file loads, which bypass the undo stack via
    // add_queued_items()) is covered by an explicit
    // notifyStructuralChange() call from that call site instead.
    // Receiver is `this`, not hierarchyPanel_ directly: the disconnect()
    // calls at the top of this function only tear down connections whose
    // receiver is `this` (that's what makes switching tabs clean), so
    // routing through a MainWindow slot keeps that guarantee instead of
    // silently leaking a stale connection from the previous tab's
    // QUndoStack straight into the (still shared) hierarchy panel.
    connect(hookedUndoStack_,
            &QUndoStack::indexChanged,
            this,
            &MainWindow::notify_structural_change);

    hierarchyPanel_->set_scene(cv->scene(), cv);

    // Push current values immediately: the four signals above are
    // edge-triggered and don't replay the current state on connect.
    actiongroup_set_enabled("active_when_items_in_scene",
                            !cv->scene()->items().isEmpty());
    actiongroup_set_enabled("active_when_selection",
                            cv->scene()->has_selection());
    actiongroup_set_enabled("active_when_single_image",
                            cv->scene()->has_single_image_selection());
    actiongroup_set_enabled("active_when_multi_selection",
                            cv->scene()->has_multi_selection());
    actiongroup_set_enabled("active_when_group_selected",
                            cv->scene()->has_group_selected());
    actiongroup_set_enabled("active_when_can_undo", cv->undo_stack()->canUndo());
    actiongroup_set_enabled("active_when_can_redo", cv->undo_stack()->canRedo());
}

void MainWindow::on_current_tab_changed(int index)
{
    resync_actions_for_tab(tabpane_->widget_at(index));
    sync_animation_playback();
}

// Every tab is walked rather than just the two that swapped: this also
// covers a tab being added or closed (both emit currentChanged too), and
// it is a handful of pointer comparisons per tab.
void MainWindow::sync_animation_playback()
{
    const CanvasView* current = tabpane_->current_widget();
    for (int i = 0; i < tabpane_->count(); ++i) {
        const CanvasView* view = tabpane_->widget_at(i);
        if (!view || !view->scene()) {
            continue;
        }
        if (view == current) {
            view->scene()->resume_animations();
        } else {
            view->scene()->suspend_animations();
        }
    }
}

void MainWindow::on_active_scene_changed()
{
    actiongroup_set_enabled("active_when_items_in_scene",
                            !hookedScene_->items().isEmpty());
}

void MainWindow::notify_structural_change()
{
    FLOG_DEBUG(Ch::UI, "notifyStructuralChange");
    hierarchyPanel_->schedule_refresh();
}

void MainWindow::on_active_selection_changed()
{
    actiongroup_set_enabled("active_when_selection",
                            hookedScene_->has_selection());
    actiongroup_set_enabled("active_when_single_image",
                            hookedScene_->has_single_image_selection());
    actiongroup_set_enabled("active_when_multi_selection",
                            hookedScene_->has_multi_selection());
    actiongroup_set_enabled("active_when_group_selected",
                            hookedScene_->has_group_selected());
    hierarchyPanel_->sync_selection_from_scene();
}

void MainWindow::on_active_can_undo_changed(bool canUndo)
{
    actiongroup_set_enabled("active_when_can_undo", canUndo);
}

void MainWindow::on_active_can_redo_changed(bool canRedo)
{
    actiongroup_set_enabled("active_when_can_redo", canRedo);
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    if (check_save()) {
        event->accept();
    } else {
        event->ignore();
    }
}

void MainWindow::changeEvent(QEvent* event)
{
    QMainWindow::changeEvent(event);
    // QEvent::ActivationChange is only delivered to the actual top-level
    // window, not to arbitrary descendants like CanvasView - push the
    // recompute down to every tab (not just the current one) so a tab
    // switched to later already has the right state, not just whichever
    // was visible when the window (de)activated.
    if (event->type() == QEvent::ActivationChange) {
        for (int i = 0; i < tabpane_->count(); ++i) {
            tabpane_->widget_at(i)->update_selection_visibility();
        }

        // Auto-exit from transparent-to-mouse: regaining
        // window focus (Alt-Tab back, clicking the taskbar entry, ...)
        // is the documented way out (TransparentToMouseConfirmDialog's
        // own message), no re-pressing the shortcut needed. Gated on a
        // real intervening deactivation first - see
        // sawDeactivationSinceTransparentEnabled_'s own comment for why
        // (otherwise the mode would immediately cancel itself the
        // instant it's turned on).
        if (windowFlags().testFlag(Qt::WindowTransparentForInput)) {
            if (!isActiveWindow()) {
                sawDeactivationSinceTransparentEnabled_ = true;
            } else if (sawDeactivationSinceTransparentEnabled_) {
                // Deferred, not called straight from here - this whole
                // branch runs from INSIDE Qt's own window-activation
                // notification (QApplicationPrivate::
                // notifyActiveWindowChange(), still on the call stack
                // above us). destroy()+create() (on_action_
                // transparent_to_mouse()'s own toggle path) tears down
                // the native QWindow that same notification is still
                // actively processing - confirmed crashing right there
                // (QMetaObject::cast() on a QWindow* that's gone by the
                // time the notification call unwinds back to it).
                // Posting this for the next event loop iteration lets
                // Qt's own notification finish first.
                QTimer::singleShot(0, this, [] {
                    if (const Action* a = get_actions().find(
                            "transparent_to_mouse");
                        a && a->qaction()) {
                        a->qaction()->setChecked(false);
                    }
                });
            }
        }
    }
}

void MainWindow::resizeEvent(QResizeEvent* event)
{
    QMainWindow::resizeEvent(event);
    update_menubar_geometry();
}

void MainWindow::paintEvent(QPaintEvent* event)
{
    QPainter painter(this);
    const qreal opacity = static_cast<qreal>(currentOpacity_) / 255;

    // In auto-hide-UI mode the window's own background fill in the top
    // strip (menu bar + tab bar) fades together with the widgets sitting
    // there - once hidden, the strip is fully transparent and only the
    // canvas remains visible. The strip still belongs to the window, so
    // it keeps receiving the hover events that reveal the UI again.
    const int stripH = autoHideUi_ ? ui_strip_height() : 0;
    if (stripH > 0) {
        const QRect strip
            = QRect(0, 0, width(), stripH).intersected(event->rect());
        const QRect below = QRect(0, stripH, width(), height() - stripH)
                                .intersected(event->rect());
        if (!strip.isEmpty()) {
            painter.setOpacity(opacity * uiOpacity_);
            painter.fillRect(strip, backGroundColor_);
        }
        if (!below.isEmpty()) {
            painter.setOpacity(opacity);
            painter.fillRect(below, backGroundColor_);
        }
        return;
    }

    painter.setOpacity(opacity);
    painter.fillRect(
        event->rect(),
        backGroundColor_); // тут поменяем цвет из настроек и сделаем доп функцию где будем менять опасити
    // Нарисуйте другие элементы интерфейса здесь
    //QMainWindow::paintEvent(event); // Вызов базовой реализации
}
