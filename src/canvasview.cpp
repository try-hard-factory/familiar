#include "canvasview.h"
#include "canvasscene.h"
#include "commands.h"
#include "core/controls.h"
#include "core/settings.h"
#include "export.h"
#include "fileio.h"
#include "gltf_import.h"
#include "obj_import.h"
#include "mainwindow.h"
#include "moveitem.h"
#include "modelitem.h"
#include "model_preview.h"
#include "project_settings.h"
#include "pureref_import.h"
#include "ui/gif_playback_toolbar.h"
#include "ui/group_toolbar.h"
#include "ui/model_toolbar.h"
#include "ui/text_edit_toolbar.h"
#include "widgets/color_gamut.h"
#include "widgets/dialogs.h"
#include "widgets/file_browser_dialog.h"
#include "widgets/message_box.h"
#include "widgets/raw_import_dialog.h"
#include "widgets/welcome_overlay.h"
#include <algorithm>
#include <cmath>
#include <QAbstractAnimation>
#include <QApplication>
#include <QChildEvent>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QCoreApplication>
#include <QCursor>
#include <QDesktopServices>
#include <QDialog>
#include <QFileDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFrame>
#include <QGraphicsView>
#include <QImage>
#include <QImageReader>
#include <QKeyEvent>
#include <QLatin1String>
#include <QList>
#include <QMessageBox>
#include <QQuickItem>
#include <QQuickWidget>
#include <QShortcut>
#include <QMimeData>
#include <QPaintDevice>
#include <QPainter>
#include <QPoint>
#include <QProcess>
#include <QRegularExpression>
#include <QScrollBar>
#include <QStandardPaths>
#include <QStringView>
#include <QTextCursor>
#include <QTextDocument>
#include <QTemporaryFile>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUndoStack>
#include <QUrl>
#include <QUuid>
#include <QVariant>
#include <QVariantAnimation>
#include <Qt>
#include <QtContainerFwd>
#include <QtMinMax>
#include <QtNumeric>
#include <QtPreprocessorSupport>
#include <QtTypes>

#include <core/settingshandler.h>

#include "log/log.h"
#include <functional>
#include <memory>
#include <optional>
using namespace familiar::log;

namespace {

// One wheel notch: QWheelEvent::angleDelta().y() is 120 per detent, and
// the zoom actions deliberately step by the same amount so Ctrl+= and
// scrolling to zoom move the view identically.
constexpr double kwheelNotch = 120.0;
// Wheel panning moves half a pixel per angle unit - a whole notch of
// scroll shifts the canvas by kwheelNotch/2 pixels.
constexpr double kpanPerAngleUnit = 0.5;
// Drag-to-zoom: pointer travel in pixels times this becomes a zoom delta
// in the same units as kwheelNotch.
constexpr double kdragZoomPerPixel = 20.0;

// Zoom clamp, measured on the items' own bounding box in view pixels: stop
// zooming in once the content is this huge, and out once it is this tiny.
constexpr double kmaxContentExtent = 10000000.0;
constexpr double kminContentExtent = 10.0;

// Selection outline fade when the window loses focus.
constexpr int kselectionFadeMs = 600;
// Gap between a floating toolbar and the item it belongs to.
constexpr int ktoolbarGap = 8;

} // namespace


CanvasView::CanvasView(MainWindow& mw, [[maybe_unused]] QWidget* parent)
    : //MainControlsMixin<CanvasView, QGraphicsView>()
    selectionFadeAnim_(new QVariantAnimation(this))
    , textToolbar_(new TextEditToolbar(viewport()))
    , gifToolbar_(new GifPlaybackToolbar(viewport()))
    , groupToolbar_(new GroupToolbar(viewport()))
    , modelToolbar_(new ModelToolbar(viewport()))
    , mainwindow_(mw)
    , welcomeOverlay_(new WelcomeOverlay(this, &mw))
    , undoStack_(std::make_unique<QUndoStack>(this))
{
    // TODOLATER:
    set_control_target(this);
    setFrameShape(QFrame::NoFrame);
    setRenderHint(QPainter::Antialiasing, true);

    // QUndoStack::setUndoLimit() only takes effect while the stack is
    // empty (Qt silently no-ops + warns otherwise) - read once here, at
    // construction, rather than trying to live-update already-open tabs
    // when the setting changes; a tab opened after the setting changes
    // picks up the new value naturally since this constructor runs
    // fresh for it. The row (widgets/setting_row.h's
    // UndoHistorySizeRow) is a plain spinbox with range [0, 10000] -
    // 0 already matches Qt's own "0 means no limit" for this property,
    // no translation needed.
    undoStack_->setUndoLimit(SettingsHandler::undo_history_size());
    connect(undoStack_.get(),
            &QUndoStack::cleanChanged,
            this,
            &CanvasView::on_undo_clean_changed);
    // indexChanged(), not cleanChanged(): the latter only fires when the
    // stack crosses its clean position, while this has to move for every
    // command, undo and redo - see content_revision() (canvasview.h).
    connect(undoStack_.get(), &QUndoStack::indexChanged, this, [this](int) {
        ++contentRevision_;
    });

    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setTransformationAnchor(QGraphicsView::NoAnchor);
    setViewportUpdateMode(QGraphicsView::FullViewportUpdate);
    setMouseTracking(true);

    scene_ = new CanvasScene(mw, zCounter_, undoStack_.get());
    connect(scene_, &CanvasScene::changed, this, &CanvasView::on_scene_changed);
    connect(scene_,
            &CanvasScene::selectionChanged,
            this,
            &CanvasView::on_selection_changed);
    connect(scene_,
            &CanvasScene::cursor_changed,
            this,
            &CanvasView::on_cursor_changed);
    connect(scene_,
            &CanvasScene::cursor_cleared,
            this,
            &CanvasView::on_cursor_cleared);
    connect(scene_,
            &CanvasScene::edit_item_changed,
            this,
            &CanvasView::on_edit_item_changed);
    setScene(scene_);

    // Floating text-format toolbar; hidden until a
    // TextItem enters edit mode. Pans move the view via the (hidden)
    // scrollbars, so their valueChanged covers repositioning; zoom is
    // handled in doScale(), resizes in resizeEvent().

    textToolbar_->hide();

    // Floating GIF-playback toolbar; hidden until a
    // GifItem is selected (see on_selection_changed()) - unlike the text
    // toolbar, this doesn't need a dedicated "entered edit mode" signal.

    gifToolbar_->hide();
    // Toggling the frames filmstrip (or anything else) resizes the
    // toolbar without CanvasView calling move() again - reposition
    // whenever that happens so it doesn't drift off its centered/clamped
    // spot (see GifPlaybackToolbar::geometryChanged()'s doc comment).
    connect(gifToolbar_,
            &GifPlaybackToolbar::geometry_changed,
            this,
            &CanvasView::update_gif_toolbar_pos);

    // Floating group toolbar; hidden until a
    // GroupItem is selected - same "applies as soon as simply selected,
    // no dedicated mode-entered signal" reasoning as the GIF toolbar.

    groupToolbar_->hide();
    connect(groupToolbar_,
            &GroupToolbar::geometry_changed,
            this,
            &CanvasView::update_group_toolbar_pos);

    modelToolbar_->hide();
    connect(modelToolbar_, &ModelToolbar::edit_toggled, this,
            [this](ModelItem* item, bool editing) {
                if (editing) {
                    start_model_edit(item);
                } else {
                    end_model_edit();
                }
                modelToolbar_->set_editing(activeModel_ == item);
            });

    connect(horizontalScrollBar(), &QScrollBar::valueChanged, this, [this] {
        update_text_toolbar_pos();
        update_gif_toolbar_pos();
        update_group_toolbar_pos();
        update_model_toolbar_pos();
        update_model_viewer_pos();
    });
    connect(verticalScrollBar(), &QScrollBar::valueChanged, this, [this] {
        update_text_toolbar_pos();
        update_gif_toolbar_pos();
        update_group_toolbar_pos();
        update_model_toolbar_pos();
        update_model_viewer_pos();
    });

    connect(SettingsHandler::get_instance(),
            &SettingsHandler::settings_changed,
            this,
            &CanvasView::settings_changed_slot);
    settings_changed_slot();

    init_main_controls(&mw);
    setContextMenuPolicy(Qt::DefaultContextMenu);
    viewport()->setMouseTracking(true);

    // QQuickWidget changes the top-level window's rendering setup when it is
    // first added. Create it before the main window is shown, so unlocking a
    // model cannot make the application window briefly vanish.
    modelViewer_ = new QQuickWidget(viewport());
    modelViewer_->setResizeMode(QQuickWidget::SizeRootObjectToView);
    modelViewer_->setFocusPolicy(Qt::StrongFocus);
    modelViewer_->setSource(QUrl(QStringLiteral("qrc:/model/model_viewer.qml")));
    modelViewer_->hide();
    auto* modelEscape = new QShortcut(QKeySequence(Qt::Key_Escape), modelViewer_);
    modelEscape->setContext(Qt::WidgetWithChildrenShortcut);
    connect(modelEscape, &QShortcut::activated, this, &CanvasView::end_model_edit);

    // See selectionOutlineOpacity(): fades selection chrome out after
    // this window loses activation and the cursor isn't hovering it
    // either. Values chosen to feel like a quick "peek" fade, not a
    // proper design pass - revisit if it feels off.

    selectionFadeAnim_->setStartValue(1.0);
    selectionFadeAnim_->setEndValue(0.0);
    selectionFadeAnim_->setDuration(kselectionFadeMs);
    connect(selectionFadeAnim_,
            &QVariantAnimation::valueChanged,
            this,
            [this](const QVariant& value) {
                selectionOutlineOpacity_ = value.toReal();
                viewport()->update();
            });
}

CanvasView::~CanvasView()
{
    // QProcess can emit finished() from its own destructor. Stop and delete
    // converters while CanvasView's members are still alive; otherwise its
    // completion callback can access preparingModels_ after destruction.
    for (QProcess* process : findChildren<QProcess*>(QString(),
                                                    Qt::FindDirectChildrenOnly)) {
        QObject::disconnect(process, nullptr, this, nullptr);
        if (process->state() != QProcess::NotRunning) {
            process->kill();
            process->waitForFinished(1000);
        }
        delete process;
    }
    preparingModels_.clear();
    if (modelViewer_) {
        modelViewer_->hide();
        if (QObject* root = modelViewer_->rootObject()) {
            root->setProperty("modelSource", QUrl());
            root->setProperty("preparedSource", QUrl());
            root->setProperty("previewSource", QUrl());
        }
        activeModel_ = nullptr;
    }
    // FIRST, before anything the workers read is torn down: every worker
    // function body captures `this` and goes through it -
    // imageImportSession_, imagesExporter_ and sceneExporter_ are all
    // members, and the import session additionally holds scene_, which
    // this destructor deletes below. A thread still inside one of those
    // bodies after the capture is gone reads freed memory. Qt's own
    // receiver-side disconnect does not help here: the danger is the
    // captured pointer the lambda runs on, not the signals it emits.
    //
    // Reachable, not theoretical. ProgressDialog is WindowModal only
    // while it is visible, and QDialog::reject() - what both Cancel and
    // Esc do - hides it immediately, whereas cancellation itself is just
    // a flag the worker notices at its next poll. Encoding and file
    // writes have no poll point at all. Between those two moments the
    // main window is live again and the tab can be closed.
    //
    // wait() blocks the GUI thread, which is the intent: there is
    // nothing useful to do until the thread is out of code that reads
    // this object. Deleting afterwards is safe even for the worker that
    // also has a deleteLater() pending - ~QObject drops posted events
    // for itself - while deleting one that is still RUNNING would be
    // qFatal("QThread: Destroyed while thread is still running").
    for (ThreadedIO* worker : {imageImportWorker_,
                               imageExportWorker_,
                               sceneExportWorker_.data()}) {
        if (!worker) {
            continue;
        }
        worker->on_canceled();
        worker->wait();
        delete worker;
    }
    for (ThreadedIO* worker : modelImportWorkers_) {
        worker->on_canceled();
        worker->wait();
        delete worker;
    }
    modelImportWorkers_.clear();
    imageImportWorker_ = nullptr;
    imageExportWorker_ = nullptr;

    // undoStack_.reset() below (via QUndoStack::clear() inside
    // ~QUndoStack()) fires cleanChanged(), and scene_'s own destruction
    // can fire changed()/selectionChanged() - both are still connected to
    // slots on this half-destroyed CanvasView at this point (Qt only
    // drops a connection once the receiving QObject's own destructor has
    // fully run, not partway through it). cleanChanged() in particular
    // reaches on_undo_clean_changed() -> setModified() ->
    // project_settings::modified() -> TabPane::setCurrentTabTitle(),
    // which touches the QTabWidget that's *also* mid-destruction right
    // now: this CanvasView is being destroyed as part of that same
    // QTabWidget's own teardown cascade (e.g. "close without saving"
    // closing every tab). Same class of bug as CanvasScene::
    // ~CanvasScene()'s disconnect() - fixed the same way.
    undoStack_->disconnect(this);
    scene_->disconnect(this);

    // undoStack_ must be destroyed before scene_: commands like
    // InsertItemsCommand hold item pointers and, in their own
    // destructor, check item->scene() to decide whether they still own
    // the item and must free it. If scene_ (and the items still attached
    // to it) were destroyed first, those checks - and the dynamic_cast
    // before them - would run on already-freed items.
    undoStack_.reset();
    delete scene_;
    delete welcomeOverlay_;
}

// ─── Scene slots ──────────────────────────────────────────────────────────────

void CanvasView::on_scene_changed()
{
    update_model_viewer_pos();
    const QRectF currentItemsRect = scene_->itemsBoundingRect();
    if (!currentItemsRect.isEmpty()) {
        canvasRect_ = canvasRect_.united(currentItemsRect);
    } else if (!sceneEverHadItems_) {
        // Only wipe the drawn canvas frame for a tab that never had any
        // content. Once it has, going back to zero items - deleting the
        // last image, a Cut, whatever - keeps showing the frame: it's
        // still the same (modified) project, just emptied out, not a
        // fresh/untitled scene, so there's no reason to reset the view
        // or bring back the welcome/recent-files overlay for it either.
        canvasRect_ = QRectF();
    }

    if (scene_->items().isEmpty()) {
        if (!sceneEverHadItems_) {
            // Stays set across every redundant on_scene_changed() firing
            // while the scene remains empty (setTransform() below itself
            // re-triggers scene_->changed(), so this can fire several
            // times in a row for one Cut) - only cleared once real
            // content is back (the else branch), not "used up" on the
            // first call.
            if (!suppressNextEmptySceneReset_) {
                setTransform(QTransform());
            }
            welcomeOverlay_->setFocus();
            clearFocus();
            welcomeOverlay_->show();
        } else {
            // An existing (sceneEverHadItems_) project that's currently
            // empty - e.g. just loaded from a file saved with zero items
            // (see CanvasView::restoreCanvasRect()), which never took the
            // else branch below to hide this in the first place, since
            // add_queued_items() added nothing. Keep it hidden either way.
            setFocus();
            welcomeOverlay_->clearFocus();
            welcomeOverlay_->hide();
        }
    } else {
        sceneEverHadItems_ = true;
        suppressNextEmptySceneReset_ = false;
        setFocus();
        welcomeOverlay_->clearFocus();
        welcomeOverlay_->hide();
    }
    recalc_scene_rect();
    // Keeps the GIF/group toolbars glued to their item while it's being
    // dragged (this fires on every scene change, animation ticks
    // included, but repositioning to an unchanged position is cheap -
    // simpler than hooking drag-specific events separately).
    update_gif_toolbar_pos();
    update_group_toolbar_pos();
    update_model_toolbar_pos();
}

void CanvasView::on_selection_changed()
{
    // TODOLATER: update grayscale action checked state from selected item
    viewport()->repaint();

    // GIF playback toolbar: shown for exactly a single selected GifItem,
    // unlike the text toolbar it doesn't need a dedicated "entered edit
    // mode" signal - selecting the item is enough.
    GifItem* gifItem = nullptr;
    QList<QGraphicsItem*> selected = scene_->selectedItems(true);
    if (selected.size() == 1) {
        gifItem = dynamic_cast<GifItem*>(selected.first());
    }

    gifToolbar_->attach(gifItem);
    if (gifItem) {
        gifToolbar_->show();
        gifToolbar_->raise();
        update_gif_toolbar_pos();
    } else {
        gifToolbar_->hide();
    }

    // Group toolbar - same "single selected item is enough" shape.
    GroupItem* groupItem = nullptr;
    if (selected.size() == 1) {
        groupItem = dynamic_cast<GroupItem*>(selected.first());
    }

    groupToolbar_->attach(groupItem);
    if (groupItem) {
        groupToolbar_->show();
        groupToolbar_->raise();
        update_group_toolbar_pos();
    } else {
        groupToolbar_->hide();
    }

    ModelItem* modelItem = nullptr;
    if (selected.size() == 1) {
        modelItem = dynamic_cast<ModelItem*>(selected.first());
    }
    if (activeModel_ && activeModel_ != modelItem) {
        end_model_edit();
    }
    modelToolbar_->attach(modelItem);
    modelToolbar_->set_editing(activeModel_ == modelItem && modelItem);
    if (modelItem) {
        modelToolbar_->show();
        modelToolbar_->raise();
        update_model_toolbar_pos();
    } else {
        modelToolbar_->hide();
    }
}

void CanvasView::on_context_menu(const QPoint& point)
{
    mainwindow_.context_menu()->exec(mapToGlobal(point));
}

void CanvasView::on_cursor_changed(const QCursor& cursor)
{
    if (activeMode_ == ActiveMode::ModeNone) {
        viewport()->setCursor(cursor);
    }
}

void CanvasView::on_cursor_cleared()
{
    if (activeMode_ == ActiveMode::ModeNone) {
        viewport()->unsetCursor();
    }
}

void CanvasView::on_undo_clean_changed(bool clean)
{
    set_modified(!clean);
}

void CanvasView::settings_changed_slot()
{
    auto* settings = SettingsHandler::get_instance();
    auto colorPreset = settings->get_current_color_preset();
    canvasColor_ = colorPreset[EPresetsColorIdx::CanvasColor];
    borderColor_ = colorPreset[EPresetsColorIdx::BorderColor];
    currentOpacity_ = settings->get_current_opacity();
    if (textToolbar_) {
        textToolbar_->restyle_from_preset();
    }
    if (gifToolbar_) {
        gifToolbar_->restyle_from_preset();
    }
    if (groupToolbar_) {
        groupToolbar_->restyle_from_preset();
    }
    if (modelToolbar_) {
        modelToolbar_->restyle_from_preset();
    }
}

// ─── Active modes ─────────────────────────────────────────────────────────────

void CanvasView::cancel_sample_color_mode()
{
    activeMode_ = ActiveMode::ModeNone;
    viewport()->unsetCursor();
    if (sampleColorWidget_) {
        delete sampleColorWidget_;
        sampleColorWidget_ = nullptr;
    }
    if (scene_->has_multi_selection()) {
        scene_->multiselect_item()->bring_to_front();
    }
}

void CanvasView::cancel_active_modes()
{
    end_model_edit();
    scene_->cancel_active_modes();
    cancel_sample_color_mode();
    activeMode_ = ActiveMode::ModeNone;
}

// ─── View geometry ────────────────────────────────────────────────────────────

QPointF CanvasView::get_view_center() const
{
    // Explicit QPointF(...), not a braced list: qRound() yields int, and
    // int -> qreal inside a braced-init-list is a narrowing conversion,
    // which is an error there (a constructor call allows it).
    const qreal halfWidth = size().width() / 2.0;
    const qreal halfHeight = size().height() / 2.0;
    // NOLINTNEXTLINE(modernize-return-braced-init-list)
    return QPointF(qRound(halfWidth), qRound(halfHeight));
}

void CanvasView::recalc_scene_rect()
{
    if (previousTransform_) {
        return;
    }

    // Falls back to the remembered extent so the view's actual
    // navigable/scrollable sceneRect() still covers it when there are no
    // items - without this, fitInView(canvasRect_) in on_action_fit_scene()
    // computes a transform aiming at that area, but QGraphicsView clamps
    // scrolling back to whatever (tiny/default) sceneRect() Qt derives on
    // its own from zero items, so nothing ever actually scrolls there and
    // drawBackground() never gets asked to paint it.
    const QRectF itemsRect = scene_->itemsBoundingRect();
    const QRectF rect = itemsRect.isEmpty() ? canvasRect_ : itemsRect;
    if (rect.isEmpty()) {
        return;
    }

    QPoint topleft = mapFromScene(rect.topLeft());
    topleft = mapToScene(QPoint(topleft.x() - size().width(),
                                topleft.y() - size().height()))
                  .toPoint();
    QPoint bottomright = mapFromScene(rect.bottomRight());
    bottomright = mapToScene(QPoint(bottomright.x() + size().width(),
                                    bottomright.y() + size().height()))
                      .toPoint();
    setSceneRect(QRectF(topleft, bottomright));
}

void CanvasView::reset_previous_transform(QGraphicsItem* toggleItem)
{
    if (previousTransform_ && previousTransform_->toggleItem != toggleItem) {
        // TODOLATER: std::optional ???
        previousTransform_.reset();
    }
}

void CanvasView::fit_rect(const QRectF& rect, QGraphicsItem* toggleItem)
{
    if (toggleItem && previousTransform_) {
        setTransform(previousTransform_->transform);
        centerOn(previousTransform_->center);
        previousTransform_.reset();
        return;
    }
    if (toggleItem) {
        previousTransform_ = std::make_unique<PreviousTransform>();
        previousTransform_->toggleItem = toggleItem;
        previousTransform_->transform = transform();
        previousTransform_->center = mapToScene(get_view_center().toPoint());
    } else {
        previousTransform_.reset();
    }
    fitInView(rect, Qt::KeepAspectRatio);
    recalc_scene_rect();
    fitInView(rect, Qt::KeepAspectRatio);
}

// ─── Zoom / pan ───────────────────────────────────────────────────────────────

void CanvasView::do_scale(qreal sx, qreal sy)
{
    QGraphicsView::scale(sx, sy);
    scene_->on_view_scale_change();
    recalc_scene_rect();
    update_text_toolbar_pos();
    update_gif_toolbar_pos();
    update_group_toolbar_pos();
    update_model_toolbar_pos();
    update_model_viewer_pos();
}

void CanvasView::on_edit_item_changed(TextItem* item)
{
    textToolbar_->attach(item);
    if (item) {
        textToolbar_->show();
        textToolbar_->raise();
        update_text_toolbar_pos();
    } else {
        textToolbar_->hide();
    }
}

void CanvasView::update_text_toolbar_pos()
{
    if (!textToolbar_ || !textToolbar_->isVisible() || !textToolbar_->item()) {
        return;
    }
    const QRectF itemRect = textToolbar_->item()->sceneBoundingRect();
    const QPoint top = mapFromScene(itemRect.topLeft());
    int x = top.x();
    int y = top.y() - textToolbar_->height() - ktoolbarGap;
    // Keep it inside the viewport; when the item is at the very top the
    // toolbar drops below the top edge (over the note) rather than
    // getting clipped away.
    x = qBound(0, x, qMax(0, viewport()->width() - textToolbar_->width()));
    y = qMax(0, y);
    textToolbar_->move(x, y);
}

void CanvasView::update_gif_toolbar_pos()
{
    if (!gifToolbar_ || !gifToolbar_->isVisible() || !gifToolbar_->item()) {
        return;
    }
    // Below the item and horizontally centered under it. Near the edge
    // of the visible canvas, the qBound() clamp
    // below takes over and slides the toolbar to stay on-screen - that's
    // the only case it should ever look "snapped" rather than centered.
    const QRectF itemRect = gifToolbar_->item()->sceneBoundingRect();
    const int leftView = mapFromScene(itemRect.bottomLeft()).x();
    const int rightView = mapFromScene(itemRect.bottomRight()).x();
    const int itemCenterView = (leftView + rightView) / 2;
    int x = itemCenterView - (gifToolbar_->width() / 2);
    int y = mapFromScene(itemRect.bottomLeft()).y() + ktoolbarGap;
    x = qBound(0, x, qMax(0, viewport()->width() - gifToolbar_->width()));
    y = qMin(y, qMax(0, viewport()->height() - gifToolbar_->height()));
    gifToolbar_->move(x, y);
    // The control row is positioned separately from the toolbar's own
    // move() above, using the item's center re-expressed in
    // toolbar-local coordinates - if the toolbar itself just got clamped
    // against the viewport edge (item near the edge of the canvas, wide
    // filmstrip open), the toolbar's own center no longer lines up with
    // the item's, and a row simply centered within the toolbar would
    // drift away from the item towards the middle of the filmstrip.
    gifToolbar_->position_controls_row(itemCenterView - x);
}

void CanvasView::update_group_toolbar_pos()
{
    if (!groupToolbar_ || !groupToolbar_->isVisible()
        || !groupToolbar_->item()) {
        return;
    }
    // Same bottom-center placement (with edge clamp) as the GIF toolbar
    // above - no left-snap/positionControlsRow complexity needed here,
    // this toolbar has no filmstrip-like element that can outgrow the
    // item it's attached to.
    const QRectF itemRect = groupToolbar_->item()->sceneBoundingRect();
    const int leftView = mapFromScene(itemRect.bottomLeft()).x();
    const int rightView = mapFromScene(itemRect.bottomRight()).x();
    const int itemCenterView = (leftView + rightView) / 2;
    int x = itemCenterView - (groupToolbar_->width() / 2);
    int y = mapFromScene(itemRect.bottomLeft()).y() + ktoolbarGap;
    x = qBound(0, x, qMax(0, viewport()->width() - groupToolbar_->width()));
    y = qMin(y, qMax(0, viewport()->height() - groupToolbar_->height()));
    groupToolbar_->move(x, y);
}

void CanvasView::update_model_toolbar_pos()
{
    if (!modelToolbar_ || !modelToolbar_->isVisible()
        || !modelToolbar_->item()) {
        return;
    }
    if (!scene_->items().contains(modelToolbar_->item())) {
        modelToolbar_->attach(nullptr);
        modelToolbar_->hide();
        return;
    }
    const QRectF itemRect = modelToolbar_->item()->sceneBoundingRect();
    const int centerX = mapFromScene(itemRect.center()).x();
    int x = centerX - modelToolbar_->width() / 2;
    int y = mapFromScene(itemRect.bottomLeft()).y() + ktoolbarGap;
    x = qBound(0, x, qMax(0, viewport()->width() - modelToolbar_->width()));
    y = qMin(y, qMax(0, viewport()->height() - modelToolbar_->height()));
    modelToolbar_->move(x, y);
}

double CanvasView::get_zoom_size(
    const std::function<double(double, double)>& func) const
{
    const QRectF rect = scene_->itemsBoundingRect();
    const QPoint tl = mapFromScene(rect.topLeft());
    const QPoint br = mapFromScene(rect.bottomRight());
    return func(double(br.x() - tl.x()), double(br.y() - tl.y()));
}

void CanvasView::zoom(double delta, QPointF anchor)
{
    // Blocked only for a scene that's never had content (where the
    // welcome overlay is showing and eating wheel events anyway) - once
    // it has (sceneEverHadItems_), the user can still be looking at a
    // real, empty-for-now canvas and should be able to zoom/pan it, e.g.
    // to reposition before pasting something back in.
    if (scene_->items().isEmpty() && !sceneEverHadItems_) {
        return;
    }

    const QPoint anchorPt(qRound(anchor.x()), qRound(anchor.y()));
    const QPointF refPoint = mapToScene(anchorPt);

    if (delta == 0.0) {
        return;
    }

    const double factor = 1.0 + std::abs(delta / 1000.0);
    // The min/max-size clamp below is measured against the items
    // themselves (getZoomSize() -> scene_->itemsBoundingRect()), so it's
    // meaningless with no items - an empty (but sceneEverHadItems_)
    // canvas has nothing to clamp against and should just zoom freely.
    const bool hasItems = !scene_->items().isEmpty();
    if (delta > 0) {
        if (!hasItems || get_zoom_size([](double w, double h) {
                             return std::max(w, h);
                         }) < kmaxContentExtent) {
            do_scale(factor, factor);
        } else {
            return;
        }
    } else {
        if (!hasItems || get_zoom_size([](double w, double h) {
                             return std::min(w, h);
                         }) > kminContentExtent) {
            do_scale(1.0 / factor, 1.0 / factor);
        } else {
            return;
        }
    }

    pan(QPointF(mapFromScene(refPoint)) - QPointF(anchorPt));
    reset_previous_transform();
}

void CanvasView::pan(QPointF delta)
{
    // See zoom() for why this only blocks a never-had-content scene.
    if (scene_->items().isEmpty() && !sceneEverHadItems_) {
        return;
    }
    horizontalScrollBar()->setValue(
        qRound(horizontalScrollBar()->value() + delta.x()));
    verticalScrollBar()->setValue(
        qRound(verticalScrollBar()->value() + delta.y()));
}

// ─── Event handlers ───────────────────────────────────────────────────────────

void CanvasView::wheelEvent(QWheelEvent* event)
{
    // Plain scroll-to-zoom isn't user-configurable (obvious default, not
    // worth exposing as a Control - see KeyboardSettings::
    // mousewheelActions()) - handled directly, before the configurable
    // pan bindings below.
    if (event->modifiers() == Qt::NoModifier) {
        // angleDelta().y() is positive for a wheel-up/forward notch (the
        // conventional "zoom in" direction) - zoom() itself already
        // treats a positive delta as zoom-in, so pass it straight
        // through instead of negating it.
        zoom(event->angleDelta().y(), event->position());
        event->accept();
        return;
    }

    auto match = SettingsHandler::mousewheel_action_for_event(event);
    if (!match) {
        return;
    }

    double delta = event->angleDelta().y();
    if (match->inverted) {
        delta = -delta;
    }

    if (match->group == QLatin1String("pan_horizontal")) {
        pan(QPointF(0.0, kpanPerAngleUnit * delta));
        event->accept();
    } else if (match->group == QLatin1String("pan_vertical")) {
        pan(QPointF(kpanPerAngleUnit * delta, 0.0));
        event->accept();
    }
}

void CanvasView::mousePressEvent(QMouseEvent* event)
{
    if (activeModel_) {
        end_model_edit();
    }
    if (mouse_press_event_main_controls(event)) {
        return;
    }

    if (activeMode_ == ActiveMode::ModeSampleColor) {
        if (event->button() == Qt::LeftButton) {
            const QColor color = scene_->sample_color_at(
                mapToScene(event->pos()));
            if (color.isValid()) {
                const QString name = color.name();
                QApplication::clipboard()->setText(name);
                CanvasScene::internalClipboard.clear();
                FLOG_DEBUG(Ch::View, "Copied color to clipboard: {}", name);
                new FamNotification(this,
                                    QString("Copied color to clipboard: %1")
                                        .arg(name));
            } else {
                FLOG_DEBUG(Ch::View, "No color found");
            }
        }
        cancel_sample_color_mode();
        event->accept();
        return;
    }

    auto match = SettingsHandler::mouse_action_for_event(event);
    if (match) {
        if (match->group == QLatin1String("zoom")) {
            activeMode_ = ActiveMode::ModeZoom;
            eventStart_ = event->position();
            eventAnchor_ = event->position();
            eventInverted_ = match->inverted;
            event->accept();
            return;
        }
        if (match->group == QLatin1String("pan")) {
            activeMode_ = ActiveMode::ModePan;
            eventStart_ = event->position();
            viewport()->setCursor(Qt::ClosedHandCursor);
            event->accept();
            return;
        }
    }

    // Hide the GIF/group toolbars for whatever's about to happen below
    // (resize/move/click-elsewhere) - see mouseReleaseEvent(), which
    // re-shows them once the interaction is over. Left visible, they
    // stay anchored to the item's PRE-drag bounding rect and visibly
    // lag/overlap the resize handles while dragging.
    if (gifToolbar_->isVisible()) {
        gifToolbar_->hide();
    }
    if (groupToolbar_->isVisible()) {
        groupToolbar_->hide();
    }
    if (modelToolbar_->isVisible()) {
        modelToolbar_->hide();
    }

    QGraphicsView::mousePressEvent(event);
}

void CanvasView::mouseMoveEvent(QMouseEvent* event)
{
    if (activeMode_ == ActiveMode::ModePan) {
        reset_previous_transform();
        const QPointF pos = event->position();
        pan(eventStart_ - pos);
        eventStart_ = pos;
        event->accept();
        return;
    }

    if (activeMode_ == ActiveMode::ModeZoom) {
        reset_previous_transform();
        const QPointF pos = event->position();
        double delta = (eventStart_ - pos).y();
        if (eventInverted_) {
            delta *= -1;
        }
        eventStart_ = pos;
        zoom(delta * kdragZoomPerPixel, eventAnchor_);
        event->accept();
        return;
    }

    if (activeMode_ == ActiveMode::ModeSampleColor) {
        sampleColorWidget_->update(event->position(),
                                   scene_->sample_color_at(
                                       mapToScene(event->pos())));
        event->accept();
        return;
    }

    if (mouse_move_event_main_controls(event)) {
        return;
    }

    // Covers the case mousePressEvent()'s own hide can't: pressing on a
    // not-yet-selected GIF/group selects it (synchronously, inside
    // QGraphicsView::mousePressEvent() below) and that selection change
    // shows the toolbar via on_selection_changed() - AFTER
    // mousePressEvent()'s hide line already ran. Without this, that
    // select-and-drag-in-one-motion case leaves the toolbar visible and
    // lagging behind the item for the whole drag.
    if (event->buttons() & Qt::LeftButton) {
        if (gifToolbar_->isVisible()) {
            gifToolbar_->hide();
        }
        if (groupToolbar_->isVisible()) {
            groupToolbar_->hide();
        }
        if (modelToolbar_->isVisible()) {
            modelToolbar_->hide();
        }
    }

    QGraphicsView::mouseMoveEvent(event);
}

void CanvasView::mouseReleaseEvent(QMouseEvent* event)
{
    FLOG_DEBUG(Ch::View,
               "CanvasView::mouseReleaseEvent activeMode_={} spontaneous={}",
               int(activeMode_),
               event->spontaneous());
    if (activeMode_ == ActiveMode::ModePan) {
        viewport()->unsetCursor();
        activeMode_ = ActiveMode::ModeNone;
        event->accept();
        return;
    }
    if (activeMode_ == ActiveMode::ModeZoom) {
        activeMode_ = ActiveMode::ModeNone;
        event->accept();
        return;
    }
    if (mouse_release_event_main_controls(event)) {
        return;
    }
    QGraphicsView::mouseReleaseEvent(event);

    // Re-show the GIF/group toolbars hidden in mousePressEvent(), but
    // only if their item is still the sole selection - a click that
    // deselected it (or selected something else) already got it hidden/
    // detached via on_selection_changed(), and re-showing it here too
    // would undo that.
    QList<QGraphicsItem*> selected = scene_->selectedItems(true);
    if (const GifItem* item = gifToolbar_->item()) {
        if (!gifToolbar_->isVisible() && selected.size() == 1
            && selected.first() == item) {
            gifToolbar_->show();
            gifToolbar_->raise();
            update_gif_toolbar_pos();
        }
    }
    if (const GroupItem* item = groupToolbar_->item()) {
        if (!groupToolbar_->isVisible() && selected.size() == 1
            && selected.first() == item) {
            groupToolbar_->show();
            groupToolbar_->raise();
            update_group_toolbar_pos();
        }
    }
    if (const ModelItem* item = modelToolbar_->item()) {
        if (!modelToolbar_->isVisible() && selected.size() == 1
            && selected.first() == item) {
            modelToolbar_->show();
            modelToolbar_->raise();
            update_model_toolbar_pos();
        }
    }
}

void CanvasView::mouseDoubleClickEvent(QMouseEvent* event)
{
    // Let the scene drill into a locked group before entering 3D mode.
    auto* model = dynamic_cast<ModelItem*>(itemAt(event->pos()));
    if (model && event->button() == Qt::LeftButton
        && model->flags().testFlag(QGraphicsItem::ItemIsSelectable)) {
        if (modelToolbar_->item() != model) {
            scene_->clearSelection();
            model->setSelected(true);
        }
        start_model_edit(model);
        event->accept();
        return;
    }
    QGraphicsView::mouseDoubleClickEvent(event);
}

void CanvasView::start_model_edit(ModelItem* model)
{
    end_model_edit();
    const QUrl source = model->model_url();
    if (source.isEmpty()) {
        QMessageBox::warning(this, tr("3D model"), tr("Could not prepare the model file."));
        return;
    }
    if (modelViewer_->status() != QQuickWidget::Ready || !modelViewer_->rootObject()) {
        QMessageBox::warning(this, tr("3D model"), tr("Could not start the 3D viewer."));
        return;
    }
    QObject* root = modelViewer_->rootObject();
    root->setProperty("yaw", model->yaw());
    root->setProperty("pitch", model->pitch());
    root->setProperty("distance", model->distance());
    modelPreviewFile_ = std::make_unique<QTemporaryFile>(
        QDir::tempPath() + QStringLiteral("/familiar-preview-XXXXXX.png"));
    if (modelPreviewFile_->open()
        && model->pixmap().toImage().save(modelPreviewFile_.get(), "PNG")
        && modelPreviewFile_->flush()) {
        root->setProperty("previewSource",
                          QUrl::fromLocalFile(modelPreviewFile_->fileName()));
    } else {
        modelPreviewFile_.reset();
        root->setProperty("previewSource", QUrl());
    }
    root->setProperty("errorMessage", QString());
    root->setProperty("preparing", model->prepared_url().isEmpty());
    activeModel_ = model;
    update_model_viewer_pos();
    modelViewer_->show();
    modelViewer_->raise();
    modelToolbar_->set_editing(true);
    modelToolbar_->show();
    modelToolbar_->raise();
    update_model_toolbar_pos();
    modelViewer_->setFocus();

    // Balsam converts the GLB in a separate process. Loader3D then creates
    // the prepared QML scene asynchronously on the GUI thread.
    QTimer::singleShot(0, this, [this, model, source] {
        if (activeModel_ == model && modelViewer_->isVisible()) {
            if (QObject* viewer = modelViewer_->rootObject()) {
                if (!model->prepared_url().isEmpty()) {
                    viewer->setProperty("preparedCenter",
                                        QVariant::fromValue(model->bounds().center));
                    viewer->setProperty("preparedExtent", model->bounds().extent);
                    viewer->setProperty("preparedSource", model->prepared_url());
                    viewer->setProperty("preparing", false);
                } else if (QStandardPaths::findExecutable(QStringLiteral("balsam"))
                               .isEmpty()) {
                    // Keep the original importer available in builds that
                    // do not ship the Qt conversion tool.
                    viewer->setProperty("modelSource", source);
                    viewer->setProperty("preparing", false);
                } else {
                    prepare_model(model);
                }
            }
        }
    });
}

void CanvasView::prepare_model(ModelItem* model)
{
    const QUuid modelId = model->uid();
    if (preparingModels_.contains(modelId)) {
        return;
    }
    const QString converter = QStandardPaths::findExecutable(QStringLiteral("balsam"));
    if (converter.isEmpty()) {
        return;
    }
    const QUrl source = model->model_url();
    if (source.isEmpty()) {
        return;
    }
    auto directory = std::make_shared<QTemporaryDir>(
        QDir::tempPath() + QStringLiteral("/familiar-balsam-XXXXXX"));
    if (!directory->isValid()) {
        if (activeModel_ == model) {
            if (QObject* viewer = modelViewer_->rootObject()) {
                viewer->setProperty("preparing", false);
                viewer->setProperty("errorMessage", tr("Could not prepare 3D model"));
            }
        }
        return;
    }
    preparingModels_.insert(modelId);
    auto* process = new QProcess(this);
    process->setProcessChannelMode(QProcess::MergedChannels);
    connect(process, &QProcess::finished, this,
            [this, process, directory, modelId](int exitCode,
                                                QProcess::ExitStatus status) {
                preparingModels_.remove(modelId);
                auto* item = dynamic_cast<ModelItem*>(scene_->find_by_uid(modelId));
                const QStringList qmlFiles = QDir(directory->path()).entryList(
                    {QStringLiteral("*.qml")}, QDir::Files);
                const bool ready = item && status == QProcess::NormalExit
                                   && exitCode == 0 && qmlFiles.size() == 1;
                if (ready) {
                    const QUrl prepared = QUrl::fromLocalFile(
                        directory->filePath(qmlFiles.first()));
                    item->set_prepared_assets(directory, prepared);
                    if (activeModel_ == item) {
                        if (QObject* viewer = modelViewer_->rootObject()) {
                            viewer->setProperty("preparedCenter",
                                                QVariant::fromValue(item->bounds().center));
                            viewer->setProperty("preparedExtent", item->bounds().extent);
                            viewer->setProperty("preparedSource", prepared);
                            viewer->setProperty("preparing", false);
                        }
                    }
                } else if (item && activeModel_ == item) {
                    if (QObject* viewer = modelViewer_->rootObject()) {
                        viewer->setProperty("preparing", false);
                        viewer->setProperty("errorMessage",
                                            tr("Could not prepare 3D model"));
                    }
                }
                process->deleteLater();
            });
    connect(process, &QProcess::errorOccurred, this,
            [this, process, modelId](QProcess::ProcessError error) {
                if (error != QProcess::FailedToStart) {
                    return;
                }
                preparingModels_.remove(modelId);
                if (auto* item = dynamic_cast<ModelItem*>(scene_->find_by_uid(modelId))) {
                    if (activeModel_ == item) {
                        if (QObject* viewer = modelViewer_->rootObject()) {
                            viewer->setProperty("preparing", false);
                            viewer->setProperty("errorMessage",
                                                tr("Could not prepare 3D model"));
                        }
                    }
                }
                process->deleteLater();
            });
    process->start(converter,
                   {QStringLiteral("-o"), directory->path(), source.toLocalFile()});
}

void CanvasView::end_model_edit()
{
    if (!activeModel_ || !modelViewer_) {
        return;
    }
    ModelItem* model = activeModel_;
    activeModel_ = nullptr;
    const bool stillOnScene = scene_->items().contains(model);
    QObject* root = modelViewer_->rootObject();
    if (stillOnScene && root && root->property("loaded").toBool()) {
        const qreal yaw = root->property("yaw").toReal();
        const qreal pitch = root->property("pitch").toReal();
        const qreal distance = root->property("distance").toReal();
        // A different widget size can change the captured pixels even if
        // the user only unlocked the viewer. Only camera edits dirty the board.
        if (model->yaw() != yaw || model->pitch() != pitch
            || model->distance() != distance) {
            root->setProperty("previewVisible", false);
            root->setProperty("showHint", false);
            const QImage frame = modelViewer_->grabFramebuffer();
            root->setProperty("showHint", true);
            const QImage before = model->pixmap().toImage();
            const QImage after = frame.isNull()
                                     ? before
                                     : frame.scaled(400, 400, Qt::IgnoreAspectRatio,
                                                    Qt::SmoothTransformation);
            undoStack_->push(new ModelViewCommand(model, before, after,
                                                   model->yaw(), model->pitch(),
                                                   model->distance(), yaw,
                                                   pitch, distance));
        }
    }
    modelViewer_->hide();
    modelToolbar_->set_editing(false);
    if (modelToolbar_->item() == model) {
        modelToolbar_->show();
        modelToolbar_->raise();
        update_model_toolbar_pos();
    }
    if (root) {
        root->setProperty("modelSource", QUrl());
        root->setProperty("preparedSource", QUrl());
        root->setProperty("previewSource", QUrl());
        root->setProperty("preparing", false);
    }
    modelPreviewFile_.reset();
    setFocus();
}

void CanvasView::update_model_viewer_pos()
{
    if (!activeModel_ || !modelViewer_) {
        return;
    }
    if (!scene_->items().contains(activeModel_)) {
        activeModel_ = nullptr;
        modelViewer_->hide();
        if (QObject* root = modelViewer_->rootObject()) {
            root->setProperty("modelSource", QUrl());
            root->setProperty("preparedSource", QUrl());
            root->setProperty("previewSource", QUrl());
            root->setProperty("preparing", false);
        }
        modelPreviewFile_.reset();
        modelToolbar_->attach(nullptr);
        modelToolbar_->hide();
        return;
    }
    const QRect rect = mapFromScene(activeModel_->sceneBoundingRect()).boundingRect();
    modelViewer_->setGeometry(rect);
}

void CanvasView::keyPressEvent(QKeyEvent* event)
{
    if (key_press_event_main_controls(event)) {
        return;
    }
    if (activeMode_ == ActiveMode::ModeSampleColor) {
        cancel_sample_color_mode();
        event->accept();
        return;
    }
    if (try_control_key_nudge(event)) {
        event->accept();
        return;
    }
    QGraphicsView::keyPressEvent(event);

    // Escape clears the selection - but strictly as a LAST resort, after
    // everything with a more specific claim on Escape has had its turn.
    // Both crop mode (PixmapItem::keyPressEvent) and text editing
    // (TextItem::keyPressEvent) exit on Escape, and they only ever see
    // the key because QGraphicsView::keyPressEvent() above forwards it to
    // the focused item - so this has to run after that call and only if
    // the event came back unaccepted.
    //
    // Deliberately NOT an Escape shortcut on the deselect_all action
    // (actions.cpp, which binds Ctrl+Shift+D): a window-level QAction
    // shortcut is dispatched as a QShortcutEvent BEFORE the focus item
    // ever sees the key, so it would silently break both of those modes.
    if (!event->isAccepted() && event->key() == Qt::Key_Escape
        && event->modifiers() == Qt::NoModifier) {
        scene_->deselect_all_items();
        event->accept();
    }
}

bool CanvasView::try_control_key_nudge(QKeyEvent* event)
{
    const QString pressed = key_event_to_sequence_string(event);
    if (pressed.isEmpty()) {
        return false;
    }

    for (const MouseConfig& cfg : KeyboardSettings::mouse_actions()) {
        if (cfg.group() != QLatin1String("zoom")) {
            continue;
        }
        for (const Binding& b : cfg.get_bindings()) {
            if (b.key_sequence() == pressed) {
                zoom(kwheelNotch, get_view_center());
                return true;
            }
        }
    }

    for (const MouseWheelConfig& cfg : KeyboardSettings::mousewheel_actions()) {
        for (const Binding& b : cfg.get_bindings()) {
            if (b.key_sequence() != pressed) {
                continue;
            }
            const double delta = b.is_inverted() ? -kwheelNotch : kwheelNotch;
            if (cfg.group() == QLatin1String("pan_horizontal")) {
                pan(QPointF(0.0, kpanPerAngleUnit * delta));
                return true;
            }
            if (cfg.group() == QLatin1String("pan_vertical")) {
                pan(QPointF(kpanPerAngleUnit * delta, 0.0));
                return true;
            }
        }
    }
    return false;
}

void CanvasView::resizeEvent(QResizeEvent* event)
{
    const QSize oldSize = event->oldSize();
    const QSize newSize = event->size();
    int dx = 0;
    int dy = 0;
    if (oldSize.isValid() && newSize.isValid()) {
        dx = (oldSize.width() - newSize.width()) / 2;
        dy = (oldSize.height() - newSize.height()) / 2;
    }

    QGraphicsView::resizeEvent(event);
    recalc_scene_rect();
    if (dx != 0) {
        horizontalScrollBar()->setValue(horizontalScrollBar()->value() + dx);
    }
    if (dy != 0) {
        verticalScrollBar()->setValue(verticalScrollBar()->value() + dy);
    }
    welcomeOverlay_->resize(size());
    update_text_toolbar_pos();
    update_gif_toolbar_pos();
    update_group_toolbar_pos();
    update_model_toolbar_pos();
    update_model_viewer_pos();
}


void CanvasView::drawBackground(QPainter* painter,
                                [[maybe_unused]] const QRectF& rect)
{
    const qreal opacity = qreal(currentOpacity_) / 255.0;
    painter->setOpacity(opacity);
    setCacheMode(CacheNone);
    painter->save();
    scene_->setBackgroundBrush(QBrush(canvasColor_));
    // Not scene_->sceneRect(): QGraphicsScene's own sceneRect grows with
    // items but never shrinks back (documented Qt behavior), so after Cut
    // removed the only item it stayed stuck at the old bounds forever.
    // canvasRect_ (see on_scene_changed()) reimplements the same
    // grow-never-shrink look ourselves, with an explicit reset to empty
    // when the scene genuinely has zero items.
    static constexpr qreal kcanvasMargin = 10;
    const QRectF paddedCanvasRect = canvasRect_.isEmpty()
                                        ? canvasRect_
                                        : canvasRect_.marginsAdded(
                                              QMarginsF(kcanvasMargin,
                                                        kcanvasMargin,
                                                        kcanvasMargin,
                                                        kcanvasMargin));
    painter->fillRect(paddedCanvasRect, scene_->backgroundBrush());
    // Cosmetic: keeps the border a constant width in screen pixels
    // regardless of zoom, matching the selection outline's pen (see
    // SelectableMixin::paint_selectable() in selector.h) instead of
    // scaling up with the view like a plain scene-space pen would.
    QPen borderPen(borderColor_, 2);
    borderPen.setCosmetic(true);
    painter->setPen(borderPen);
    painter->drawRect(paddedCanvasRect);
    painter->restore();
}

namespace {

// Some browsers only put rendered HTML on the clipboard/drag data for a
// copied image (no text/uri-list, no raw image/* data) - pull the first
// <img> src out of it as a last resort before falling back to pasting
// the literal HTML source as plain text.
QString extract_first_img_src(const QString& html)
{
    static const QRegularExpression
        re(QStringLiteral("<img[^>]*\\ssrc=[\"']([^\"']*)[\"']"),
           QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch match = re.match(html);
    return match.hasMatch() ? match.captured(1) : QString();
}

} // namespace

void CanvasView::dropEvent(QDropEvent* event)
{
    const QPoint pos(qRound(event->position().x()),
                     qRound(event->position().y()));
    handle_drop(event->mimeData(), pos);
    event->acceptProposedAction();
}

void CanvasView::enterEvent(QEnterEvent* event)
{
    QGraphicsView::enterEvent(event);
    selectionOutlineHover_ = true;
    update_selection_visibility();
}

void CanvasView::leaveEvent(QEvent* event)
{
    QGraphicsView::leaveEvent(event);
    selectionOutlineHover_ = false;
    update_selection_visibility();
}

void CanvasView::update_selection_visibility()
{
    // qApp->activeWindow(), not isActiveWindow(): the latter is specific
    // to THIS top-level window, so it goes false the moment any other
    // window of ours - a modal-ish dialog like ChangeOpacityDialog, a
    // color picker, the settings window - takes OS focus, triggering the
    // same "user switched away" fade this was designed for (see the
    // fades_with_window_focus() comment above) even though the user
    // never left the app. qApp->activeWindow() stays non-null as long as
    // ANY window of this application has focus, and is only null once
    // focus genuinely moves to a different application.
    const bool visible = qApp->activeWindow() != nullptr
                         || selectionOutlineHover_;

    if (visible) {
        selectionFadeAnim_->stop();
        selectionOutlineOpacity_ = 1.0;
        viewport()->update();
    } else if (selectionFadeAnim_->state() != QAbstractAnimation::Running) {
        selectionFadeAnim_->setStartValue(selectionOutlineOpacity_);
        selectionFadeAnim_->start();
    }
}

void CanvasView::handle_drop(const QMimeData* mimedata, const QPoint& pos)
{
    FLOG_DEBUG(Ch::View,
               "CanvasView::Handling file drop: {}",
               debug_string(mimedata->formats()));

    if (mimedata->hasUrls()) {
        FLOG_DEBUG(Ch::View,
                   "Found dropped urls: {}",
                   debug_string(mimedata->urls()));

        QList<QUrl> urls = mimedata->urls();
        // A PureRef scene is a project, not an image. Import it through
        // the same path as File > Import so its layout stays intact.
        if (urls.size() == 1 && urls.first().isLocalFile()
            && QFileInfo(urls.first().toLocalFile()).suffix().compare(
                   QStringLiteral("pur"), Qt::CaseInsensitive) == 0) {
            import_pureref(urls.first().toLocalFile(), pos);
            return;
        }
        // Some sites' drag data doesn't give a direct image link at all -
        // Google Images gives its own search-result page ("imgres?...");
        // kp.ru (and presumably others) gives the containing article
        // page. Either way the actual target can be slow/wrong to fetch
        // (observed: a real site taking 15s+ to serve one image, or an
        // HTML page instead of image bytes), while the browser's own
        // rendered thumbnail is right there in text/html's <img src> -
        // prefer that as a fast preview instead.
        // Only for a single-image drag: with several URLs dropped at
        // once there's no way to tell which one (if any) this one <img>
        // match corresponds to.
        QList<int> nonLocalIdx;
        for (int i = 0; i < urls.size(); ++i) {
            // Matches do_insert_images()'s own filter below: a second
            // uri-list entry with no scheme at all (e.g. Google's/kp.ru's
            // alt-text-as-a-"URL" quirk) isn't a real candidate either.
            if (!urls[i].isEmpty() && urls[i].isValid()
                && !urls[i].isLocalFile() && !urls[i].scheme().isEmpty()) {
                nonLocalIdx.append(i);
            }
        }
        if (nonLocalIdx.size() == 1 && mimedata->hasHtml()) {
            const QString htmlSrc = extract_first_img_src(mimedata->html());
            if (!htmlSrc.isEmpty()) {
                const QUrl htmlUrl(htmlSrc);
                FLOG_DEBUG(Ch::View,
                           "Preferring rendered thumbnail over dropped page "
                           "URL: {}",
                           htmlUrl);
                urls[nonLocalIdx.first()] = htmlUrl;
            }
        }

        if (scene_->items().isEmpty()) {
            // TODOLATER:
        }
        this->do_insert_images(urls, pos);
    } else if (mimedata->hasImage()) {
        const auto img = qvariant_cast<QImage>(mimedata->imageData());
        if (!img.isNull()) {
            // TODOLATER: create PixmapItem and insert via InsertItems command
            FLOG_DEBUG(Ch::View, "Image drop not yet implemented");
        }
    } else {
        FLOG_DEBUG(Ch::View, "Drop not an image");
    }
}

// ─── File actions ─────────────────────────────────────────────────────────────

void CanvasView::on_action_save()
{
    cancel_active_modes();
    mainwindow_.file_actions().save_file();
}

void CanvasView::on_action_save_as()
{
    cancel_active_modes();
    mainwindow_.file_actions().save_file_as();
}

void CanvasView::on_action_export_scene()
{
    cancel_active_modes();

    if (scene_->itemsBoundingRect().isEmpty()) {
        show_message_box(QMessageBox::Information,
                         &mainwindow_,
                         tr("Export Scene"),
                         tr("The scene is empty - nothing to export."));
        return;
    }

    // showSaveFileDialog() already appends the right extension for
    // whichever filter is selected (its primaryExt) if the typed name
    // doesn't have one, so the old manual ".png" fallback isn't needed
    // separately.
    const QString filename
        = show_save_file_dialog(this,
                                tr("Export Scene to Image"),
                                path().isEmpty()
                                    ? QDir::homePath()
                                    : QFileInfo(path()).absolutePath(),
                                tr("Image Files (*.png *.jpg *.jpeg *.svg)"
                                   ";;PNG (*.png)"
                                   ";;JPEG (*.jpg *.jpeg)"
                                   ";;SVG (*.svg)"));
    if (filename.isEmpty()) {
        return;
    }

    sceneExporter_ = create_scene_exporter(QFileInfo(filename).suffix(), scene_);
    if (!sceneExporter_->get_user_input(this)) {
        sceneExporter_.reset();
        return;
    }

    // Everything that reads the scene happens here, before the worker
    // exists - see export.h's threading note on SceneExporterBase.
    sceneExporter_->prepare();

    auto* worker = new ThreadedIO([this, filename](ThreadedIO* w) {
        sceneExporter_->export_to(filename, w);
    });
    // Remembered only so ~CanvasView() can stop it before sceneExporter_
    // (which that lambda dereferences through `this`) is destroyed.
    sceneExportWorker_ = worker;
    connect(worker,
            &ThreadedIO::work_finished,
            this,
            &CanvasView::on_export_scene_finished);
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);

    new ProgressDialog(tr("Exporting %1").arg(filename), worker, 0, this);
    worker->start();
}

void CanvasView::on_export_scene_finished(const QString& filename,
                                          const QStringList& errors)
{
    sceneExporter_.reset();
    if (!errors.isEmpty()) {
        show_message_box(QMessageBox::Warning,
                         &mainwindow_,
                         tr("Problem writing file"),
                         tr("<p>Problem writing file %1</p><p>%2</p>")
                             .arg(filename,
                                  errors.join(QStringLiteral("<br/>"))));
    }
}

void CanvasView::on_action_export_images()
{
    export_pictures(scene_->pictures());
}

void CanvasView::export_pictures(const QList<PixmapItem*>& pictures)
{
    cancel_active_modes();

    if (pictures.isEmpty()) {
        show_message_box(QMessageBox::Information,
                         &mainwindow_,
                         tr("Export Images"),
                         tr("There are no images to export."));
        return;
    }

    const QString directory
        = show_select_folder_dialog(this,
                                    tr("Export Images"),
                                    path().isEmpty()
                                        ? QDir::homePath()
                                        : QFileInfo(path()).absolutePath());
    if (directory.isEmpty()) {
        return;
    }

    imagesExporter_ = std::make_unique<ImagesToDirectoryExporter>(pictures,
                                                                  directory);
    // Same rule as the scene exporters: the pictures are read here, on
    // the GUI thread, and the worker only encodes and writes.
    imagesExporter_->prepare();

    imageExportWorker_ = new ThreadedIO(
        [this](ThreadedIO* w) { imagesExporter_->export_to(w); });
    connect(imageExportWorker_,
            &ThreadedIO::user_input_required,
            this,
            &CanvasView::on_export_images_file_exists);
    connect(imageExportWorker_,
            &ThreadedIO::work_finished,
            this,
            &CanvasView::on_export_images_finished);
    // Deliberately not deleteLater-on-QThread::finished here (unlike
    // loadFmlIntoCurrentTab's worker): QThread::finished() also fires on
    // every pause-for-conflict-resolution, and the same worker gets
    // start()ed again on resume (see on_export_images_file_exists()).
    // Cleanup happens once, in on_export_images_finished().

    new ProgressDialog(tr("Exporting to %1").arg(directory),
                       imageExportWorker_,
                       0,
                       this);
    imageExportWorker_->start();
}

void CanvasView::on_export_images_file_exists(const QString& filename)
{
    ExportImagesFileExistsDialog dlg(this, filename);
    if (dlg.exec() == QDialog::Accepted) {
        imagesExporter_->set_handle_existing(dlg.get_answer());
        new ProgressDialog(tr("Exporting to %1").arg(imagesExporter_->dirname()),
                           imageExportWorker_,
                           0,
                           this);
        imageExportWorker_->start();
    } else {
        imageExportWorker_->deleteLater();
        imageExportWorker_ = nullptr;
        imagesExporter_.reset();
    }
}

void CanvasView::on_export_images_finished(const QString& dirname,
                                           const QStringList& errors)
{
    Q_UNUSED(dirname)
    if (!errors.isEmpty()) {
        show_message_box(QMessageBox::Warning,
                         &mainwindow_,
                         tr("Problem writing file"),
                         tr("<p>Problem writing files</p><p>%1</p>")
                             .arg(errors.join(QStringLiteral("<br/>"))));
    }
    if (imageExportWorker_) {
        imageExportWorker_->deleteLater();
        imageExportWorker_ = nullptr;
    }
    imagesExporter_.reset();
}

// ─── Edit actions ─────────────────────────────────────────────────────────────

void CanvasView::on_action_undo()
{
    cancel_active_modes();
    // Mirrors the suppression on_action_delete_items()/on_action_cut()
    // set for the initial action: undoing an InsertItemsCommand can
    // empty the scene the same way a delete does, and on_scene_changed()
    // would otherwise jarringly reset the zoom/pan for what's often just
    // one step in a longer undo/redo sequence.
    if (dynamic_cast<const InsertItemsCommand*>(
            undoStack_->command(undoStack_->index() - 1))) {
        suppressNextEmptySceneReset_ = true;
    }
    undoStack_->undo();
    // ChangeGroupFillColorCommand (and anything else touching the
    // attached group's properties) changes the item directly, not
    // through GroupToolbar - re-attach to re-sync the toolbar's own
    // displayed state (fill swatch, lock checkbox) with whatever undo
    // just reverted it to.
    if (groupToolbar_->item()) {
        groupToolbar_->attach(groupToolbar_->item());
    }
}

void CanvasView::on_action_redo()
{
    cancel_active_modes();
    // See on_action_undo(): redoing a DeleteItemsCommand re-empties the
    // scene the same way the original delete/cut action did, but that
    // action's own suppressNextEmptySceneReset_ was already consumed by
    // the first empty-scene transition - without this, a second delete
    // via redo resets the transform, leaving it unfitted if the scene
    // then gets un-emptied again by a later undo.
    if (dynamic_cast<const DeleteItemsCommand*>(
            undoStack_->command(undoStack_->index()))) {
        suppressNextEmptySceneReset_ = true;
    }
    undoStack_->redo();
    // See on_action_undo() above - same re-sync, needed after redo too.
    if (groupToolbar_->item()) {
        groupToolbar_->attach(groupToolbar_->item());
    }
}

void CanvasView::on_action_select_all()
{
    scene_->select_all_items();
}

void CanvasView::on_action_deselect_all()
{
    scene_->deselect_all_items();
}

void CanvasView::on_action_delete_items()
{
    cancel_active_modes();
    // Dropping items can include whatever previousTransform_->toggleItem
    // points to (set by double-click zoom-to-fit); left dangling, it
    // would permanently block recalcSceneRect()'s early-return guard.
    reset_previous_transform();
    // Same as on_action_cut(): don't snap the zoom back to identity for
    // what might just be a transient empty scene - e.g. Undo bringing
    // the deleted item(s) straight back. suppressNextEmptySceneReset_
    // stays armed until the scene is non-empty again (on_scene_changed()),
    // however that happens, so this covers undo just as well as paste.
    suppressNextEmptySceneReset_ = true;
    // with_related_items() - deleting a picture also deletes any notes
    // pinned to it, and deleting a group deletes its whole subtree
    // (nested subgroups included), all bundled into this same
    // DeleteItemsCommand so one undo restores everything.
    undoStack_->push(new DeleteItemsCommand(scene_,
                                            scene_->with_related_items(
                                                scene_->selectedItems(true))));
}

void CanvasView::on_action_cut()
{
    // on_action_copy() (via CanvasScene::copy_selection_to_internal_
    // clipboard()) and the delete below both expand the selection
    // through the SAME with_related_items() - what gets deleted here
    // always matches what just got copied, so Cut never leaves orphaned
    // group members or attached items behind on the canvas.
    on_action_copy();
    suppressNextEmptySceneReset_ = true;
    reset_previous_transform();
    undoStack_->push(new DeleteItemsCommand(scene_,
                                            scene_->with_related_items(
                                                scene_->selectedItems(true))));
}

void CanvasView::on_action_copy()
{
    FLOG_DEBUG(Ch::View, "Copying to clipboard...");
    cancel_active_modes();
    QClipboard* clipboard = QApplication::clipboard();
    QList<QGraphicsItem*> items = scene_->selectedItems(true);
    if (items.isEmpty()) {
        return;
    }

    // At the moment, we can only copy one image to the global
    // clipboard. (Later, we might create an image of the whole
    // selection for external copying.)
    if (auto* pixmapItem = dynamic_cast<PixmapItem*>(items.first())) {
        pixmapItem->copy_to_clipboard(clipboard);
    } else if (auto* textItem = dynamic_cast<TextItem*>(items.first())) {
        textItem->copy_to_clipboard(clipboard);
    }

    // However, we can copy all items to the internal clipboard:
    scene_->copy_selection_to_internal_clipboard();

    // We set a marker for ourselves in the clipboard so that we know to
    // look up the internal clipboard when pasting. copy_to_clipboard()
    // above already replaced the clipboard's QMimeData via
    // setPixmap()/setText(), and QClipboard::mimeData() only returns a
    // const snapshot, so the marker has to go in via a fresh QMimeData
    // that also carries over whatever was just set.
    auto* mimeData = new QMimeData();
    for (const QString& format : clipboard->mimeData()->formats()) {
        mimeData->setData(format, clipboard->mimeData()->data(format));
    }
    mimeData->setData(QStringLiteral("familiar/items"),
                      QByteArray::number(items.size()));
    clipboard->setMimeData(mimeData);
}

void CanvasView::on_action_duplicate()
{
    cancel_active_modes();
    scene_->duplicate_selection();
}

void CanvasView::on_action_paste()
{
    cancel_active_modes();
    FLOG_DEBUG(Ch::View, "Pasting from clipboard...");
    const QClipboard* clipboard = QApplication::clipboard();
    QPoint pos = mapFromGlobal(QCursor::pos());

    // See if we need to look up the internal clipboard:
    const QByteArray marker = clipboard->mimeData()->data(
        QStringLiteral("familiar/items"));
    FLOG_DEBUG(Ch::View, "Custom data in clipboard: {}", debug_string(marker));
    if (!marker.isEmpty() && !CanvasScene::internalClipboard.isEmpty()) {
        // Checking that the internal clipboard exists since the user
        // may have opened a new scene since copying.
        const bool wasEmpty = scene_->items().isEmpty();
        scene_->paste_from_internal_clipboard(mapToScene(pos));
        if (wasEmpty) {
            // First items in this scene
            // paste_from_internal_clipboard, since it's single-scene and
            // can never hit this: there's nowhere to have copied from
            // otherwise. Our internal clipboard is shared across tabs, so
            // copy-on-tab-A/paste-into-fresh-tab-B is a real path here.
            on_action_fit_scene();
        }
        return;
    }

    // Raw pixel data, when present, is unambiguous ground truth - prefer
    // it over any URL representation, which can point to something we
    // can't actually fetch (e.g. web apps like Telegram Web/Discord Web
    // copy images as a browser-internal "blob:" URL, resolvable only
    // inside that page's own JS context, alongside the real image bytes
    // under image/* - grabbing that directly sidesteps the unusable URL
    // entirely rather than trying and failing to "download" it).
    const QImage img = clipboard->image();
    if (!img.isNull()) {
        const bool wasEmpty = scene_->items().isEmpty();
        auto* item = new PixmapItem(img);
        undoStack_->push(new InsertItemsCommand(scene_,
                                                QList<IBaseItem*>{item},
                                                mapToScene(pos)));
        if (wasEmpty) {
            // This is the first image in the scene
            on_action_fit_scene();
        }
        return;
    }

    // A file copied in a file manager (e.g. Nautilus) puts a list of
    // file:// URLs on the clipboard rather than actual image data - load
    // it the same way as drag-and-dropped/inserted images, instead of
    // falling through to pasting the raw path as text below.
    if (clipboard->mimeData()->hasUrls()) {
        do_insert_images(clipboard->mimeData()->urls(), pos);
        return;
    }

    // Last resort before falling through to plain text: some browsers
    // (e.g. copying an image from certain pages) only put rendered HTML
    // on the clipboard, with neither a text/uri-list nor raw image/*
    // data - pull the <img> src out and load it the same way as a
    // dropped URL (handles a plain http(s) link, an embedded data: URI,
    // or a Google Images redirect - see fileio.cpp's ImageImportSession::run()).
    if (clipboard->mimeData()->hasHtml()) {
        const QString src = extract_first_img_src(clipboard->mimeData()->html());
        if (!src.isEmpty()) {
            do_insert_images(QList<QUrl>{QUrl(src)}, pos);
            return;
        }
    }

    const QString text = clipboard->text();
    if (!text.isEmpty()) {
        auto* item = new TextItem(text);
        item->setScale(1.0 / get_scale());
        undoStack_->push(new InsertItemsCommand(scene_,
                                                QList<IBaseItem*>{item},
                                                mapToScene(pos)));
        return;
    }

    // TODOLATER: user-facing notification (Python shows a BeeNotification)
    FLOG_DEBUG(Ch::View, "No image data or text in clipboard or image too big");
}

void CanvasView::on_action_raise_to_top()
{
    scene_->raise_to_top();
}

void CanvasView::on_action_lower_to_bottom()
{
    scene_->lower_to_bottom();
}

void CanvasView::on_action_group()
{
    scene_->group_selection();
}

void CanvasView::on_action_ungroup()
{
    scene_->ungroup_selection();
}

// ─── View actions ─────────────────────────────────────────────────────────────

void CanvasView::on_action_fit_scene()
{
    // Falls back to the remembered (possibly item-less) extent so
    // fitting still does something sensible right after loading a
    // project that was saved with zero items - QGraphicsView::
    // fitInView() silently no-ops on a null rect, so this is a no-op
    // itself for a scene that's genuinely never had any content either.
    const QRectF rect = scene_->itemsBoundingRect();
    fit_rect(rect.isEmpty() ? canvasRect_ : rect);
}

void CanvasView::on_action_fit_selection()
{
    fit_rect(scene_->itemsBoundingRect(true));
}

void CanvasView::on_action_zoom_in()
{
    zoom(kwheelNotch, get_view_center());
}

void CanvasView::on_action_zoom_out()
{
    zoom(-kwheelNotch, get_view_center());
}

// ─── Insert actions ───────────────────────────────────────────────────────────

QString CanvasView::get_supported_image_formats()
{
    QStringList formats;
    for (const QByteArray& f : QImageReader::supportedImageFormats()) {
        formats << QStringLiteral("*.%1").arg(QString::fromLatin1(f));
    }
    return formats.join(QStringLiteral(" "));
}

void CanvasView::on_action_insert_images()
{
    cancel_active_modes();
    const QString formats = get_supported_image_formats();
    FLOG_DEBUG(Ch::View, "Supported image types for reading: {}", formats);

    const QStringList filenames
        = show_open_files_dialog(&mainwindow_,
                                 tr("Select one or more images to open"),
                                 QString(),
                                 tr("Images (%1)").arg(formats));
    if (filenames.isEmpty()) {
        return;
    }
    QList<QUrl> urls;
    urls.reserve(filenames.size());
    for (const QString& fn : filenames) {
        urls.append(QUrl::fromLocalFile(fn));
    }
    do_insert_images(urls);
}

void CanvasView::on_action_import_pureref()
{
    const QString file = show_open_file_dialog(
        &mainwindow_, tr("Import PureRef project"), QDir::homePath(),
        QStringLiteral("PureRef projects (*.pur)"));
    if (!file.isEmpty()) {
        import_pureref(file);
    }
}

void CanvasView::import_pureref(const QString& path, std::optional<QPoint> pos)
{
    cancel_active_modes();
    const QPointF target = mapToScene(pos.value_or(get_view_center().toPoint()));
    auto result = std::make_shared<familiar::pureref::ImportResult>();
    auto* worker = new ThreadedIO([path, result](ThreadedIO* thread) {
        *result = familiar::pureref::read_project(
            path, [thread] { return thread->is_canceled(); });
        emit thread->work_finished(result->error, result->warnings);
    });
    connect(worker,
            &ThreadedIO::work_finished,
            this,
            [this, result, target, worker](const QString& error,
                                   const QStringList& warnings) {
                if (worker->is_canceled()) {
                    return;
                }
                if (!error.isEmpty()) {
                    show_message_box(QMessageBox::Critical,
                                     this,
                                     tr("Could not import PureRef project"),
                                     error);
                    return;
                }
                if (result->items.isEmpty()) {
                    show_message_box(QMessageBox::Information,
                                     this,
                                     tr("PureRef project is empty"),
                                     tr("No supported items were found in this project."));
                    return;
                }
                const bool wasEmpty = scene_->items().isEmpty();
                const QPointF offset = wasEmpty || result->bounds.isEmpty()
                                           ? QPointF()
                                           : target - result->bounds.center();
                qreal minImportedZ = result->items.first()
                                         .value(QStringLiteral("z"))
                                         .toReal();
                for (const QVariantMap& item : result->items) {
                    minImportedZ = qMin(minImportedZ,
                                        item.value(QStringLiteral("z")).toReal());
                }
                const qreal zOffset = wasEmpty ? 0.0
                                               : scene_->max_z()
                                                     + scene_->z_step()
                                                     - minImportedZ;
                for (QVariantMap item : result->items) {
                    item[QStringLiteral("z")] = item.value(QStringLiteral("z")).toReal()
                                                + zOffset;
                    if (item.value(QStringLiteral("type")).toString()
                        != QLatin1String("group")) {
                        item[QStringLiteral("x")] = item.value(QStringLiteral("x")).toDouble()
                                                    + offset.x();
                        item[QStringLiteral("y")] = item.value(QStringLiteral("y")).toDouble()
                                                    + offset.y();
                    }
                    scene_->add_item_later(item, false);
                }
                const QList<IBaseItem*> added = scene_->add_queued_items();
                if (!added.isEmpty()) {
                    scene_->deselect_all_items();
                    undoStack_->push(new InsertItemsCommand(scene_, added,
                                                            std::nullopt, true));
                    welcomeOverlay_->hide();
                    if (wasEmpty) {
                        on_action_fit_scene();
                    }
                }
                if (!warnings.isEmpty()) {
                    QStringList lines;
                    for (const QString& warning : warnings) {
                        lines << QStringLiteral("<li>%1</li>")
                                     .arg(warning.toHtmlEscaped());
                    }
                    show_message_box(QMessageBox::Warning,
                                     this,
                                     tr("PureRef import notes"),
                                     QStringLiteral("<ul>%1</ul>")
                                         .arg(lines.join(QString())));
                }
            });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    new ProgressDialog(tr("Importing %1").arg(QFileInfo(path).fileName()),
                       worker, 0, this);
    worker->start();
}

void CanvasView::on_action_insert_model()
{
    const QString filename = QFileDialog::getOpenFileName(
        this, tr("Insert 3D model"), {},
        tr("3D models (*.glb *.gltf *.obj)"));
    if (filename.isEmpty()) {
        return;
    }
    insert_model_files({filename}, mapToScene(viewport()->rect().center()));
}

namespace {
struct PreparedModel
{
    QString filename;
    QByteArray bytes;
    QImage preview;
};

struct ModelBatch
{
    QList<PreparedModel> models;
    QStringList errors;
};

GltfImportResult read_model(const QString& filename)
{
    const QString suffix = QFileInfo(filename).suffix().toLower();
    if (suffix == QLatin1String("obj")) {
        return import_obj(filename);
    }
    if (suffix == QLatin1String("gltf")) {
        return import_gltf(filename);
    }
    return import_glb(filename);
}

QImage render_in_subprocess(const QString& program, const QByteArray& bytes,
                            const ThreadedIO& worker)
{
    QTemporaryDir directory;
    if (!directory.isValid()) {
        return {};
    }
    const QString glbPath = directory.filePath(QStringLiteral("model.glb"));
    const QString imagePath = directory.filePath(QStringLiteral("preview.png"));
    QFile file(glbPath);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()
        || !file.flush()) {
        return {};
    }
    file.close();
    QProcess renderer;
    renderer.setProcessChannelMode(QProcess::ForwardedChannels);
    renderer.start(program, {QStringLiteral("--render-model-thumbnail"),
                             glbPath, imagePath});
    if (!renderer.waitForStarted(2000)) {
        return {};
    }
    QElapsedTimer elapsed;
    elapsed.start();
    while (renderer.state() != QProcess::NotRunning) {
        if (worker.is_canceled() || elapsed.elapsed() >= 60000) {
            renderer.kill();
            renderer.waitForFinished(1000);
            return {};
        }
        renderer.waitForFinished(100);
    }
    if (renderer.exitStatus() != QProcess::NormalExit || renderer.exitCode() != 0) {
        return {};
    }
    return QImage(imagePath);
}
} // namespace

void CanvasView::insert_model_files(const QStringList& filenames,
                                    const QPointF& scenePos)
{
    cancel_active_modes();
    const QString program = QCoreApplication::applicationFilePath();
    auto batch = std::make_shared<ModelBatch>();
    auto* worker = new ThreadedIO(
        [filenames, program, batch](ThreadedIO* running) {
            if (filenames.size() > 1) {
                emit running->begin_processing(static_cast<int>(filenames.size()));
            }
            int completed = 0;
            for (const QString& filename : filenames) {
                if (running->is_canceled()) {
                    break;
                }
                const QString name = QFileInfo(filename).fileName();
                emit running->current_item_changed(name);
                auto imported = read_model(filename);
                if (running->is_canceled()) {
                    break;
                }
                if (!imported.error.isEmpty()) {
                    batch->errors.append(name + QStringLiteral(" — ") + imported.error);
                } else {
                    QImage preview = render_in_subprocess(program, imported.glb, *running);
                    if (preview.isNull() && !running->is_canceled()) {
                        preview = render_model_preview(imported.glb);
                    }
                    batch->models.append({filename, std::move(imported.glb),
                                          std::move(preview)});
                }
                emit running->progress(++completed);
            }
            emit running->work_finished({}, batch->errors);
        }, this);

    const qreal spacing = 24.0 / get_scale();
    // Let work_finished close the progress dialog before showing any warnings.
    connect(worker, &QThread::finished, this,
            [this, worker, batch, scenePos, spacing] {
                if (worker->is_canceled()) {
                    return;
                }
                if (!batch->models.isEmpty()) {
                    const bool wasEmpty = scene_->items().isEmpty();
                    QList<IBaseItem*> items;
                    ModelItem* last = nullptr;
                    qreal offset = 0;
                    for (auto& model : batch->models) {
                        last = new ModelItem(model.preview, std::move(model.bytes),
                                             model.filename);
                        last->setPos(offset, offset);
                        items.append(last);
                        offset += spacing;
                    }
                    undoStack_->push(new InsertItemsCommand(scene_, items, scenePos));
                    on_scene_changed();
                    if (wasEmpty) {
                        on_action_fit_scene();
                    }
                    // Warm up only a single selection. Batch members are
                    // converted on demand when the user unlocks them.
                    if (items.size() == 1) {
                        prepare_model(last);
                    }
                }
                if (!batch->errors.isEmpty()) {
                    show_message_box(QMessageBox::Warning, this, tr("3D model"),
                                     Qt::convertFromPlainText(
                                         batch->errors.join(QLatin1Char('\n')),
                                         Qt::WhiteSpaceNormal));
                }
            });
    connect(worker, &QThread::finished, this, [this, worker] {
        modelImportWorkers_.removeFirst();
        worker->deleteLater();
        start_next_model_import();
    });
    modelImportWorkers_.append(worker);
    if (modelImportWorkers_.size() == 1) {
        start_next_model_import();
    }
}

void CanvasView::start_next_model_import()
{
    if (modelImportWorkers_.isEmpty()) {
        return;
    }
    auto* worker = modelImportWorkers_.first();
    new ProgressDialog(tr("Preparing 3D model"), worker, 0, this);
    worker->start();
}

void CanvasView::on_action_insert_text()
{
    cancel_active_modes();
    auto* item = new TextItem();
    QPointF pos = mapToScene(mapFromGlobal(QCursor::pos()));
    item->setScale(1.0 / get_scale());
    // Auto-attach - if exactly one picture/gif is
    // currently selected, the new note pins to it. GifItem IS-A
    // PixmapItem, covered by the same dynamic_cast.
    QList<QGraphicsItem*> selected = scene_->selectedItems(true);
    GroupItem* targetGroup = nullptr;
    if (selected.size() == 1) {
        if (auto* picture = dynamic_cast<PixmapItem*>(selected.first())) {
            item->set_attached_to(picture->uid());
            // Park the note just above its picture instead of at the
            // cursor - right after clicking a picture to select it the
            // cursor sits somewhere in the middle of it, so the note
            // landed on top of the very image it annotates.
            // InsertItemsCommand centers the item on the position it's
            // given, hence the half-height. The gap is in screen pixels
            // (same 1/get_scale() convention as the note's own scale
            // above), so it looks the same at any zoom.
            constexpr qreal knoteGap = 10.0;
            const QRectF pictureRect
                = scene_->itemsBoundingRect(false,
                                            QList<QGraphicsItem*>{picture});
            const QRectF noteRect
                = scene_->itemsBoundingRect(false, QList<QGraphicsItem*>{item});
            const qreal noteHalfHeight = noteRect.height() / 2.0;
            pos = QPointF(pictureRect.center().x(),
                          pictureRect.top() - (knoteGap / get_scale())
                              - noteHalfHeight);
        } else if (auto* group = dynamic_cast<GroupItem*>(selected.first())) {
            targetGroup = group;
        }
    }
    if (targetGroup) {
        // Same "add text with a group selected -> lands inside it"
        // expectation as the picture-attach case above. Bundled
        // as one undo step, same pattern as the drag-drop-transfer
        // macro in CanvasScene::maybe_add_dropped_items_to_group().
        undoStack_->beginMacro(tr("Insert text"));
        undoStack_->push(
            new InsertItemsCommand(scene_, QList<IBaseItem*>{item}, pos));
        undoStack_->push(new AddToGroupCommand(scene_, targetGroup, {item}));
        undoStack_->endMacro();
    } else {
        undoStack_->push(
            new InsertItemsCommand(scene_, QList<IBaseItem*>{item}, pos));
    }
    // Drop straight into edit mode - same enter_edit_mode() a
    // double-click on an existing note triggers
    // (CanvasScene::mousePressEvent()). item is already on the scene by
    // now (both branches above pushed InsertItemsCommand, whose redo()
    // ran synchronously).
    //
    // Re-select it explicitly first: the targetGroup branch's
    // AddToGroupCommand::redo() ends by deselecting everything and
    // selecting the GROUP instead (matches the "Group" button's own
    // convention) - has_selection_outline()/has_selection_handles()
    // (moveitem.h) both key off isSelected(), so without this the new
    // note would enter edit mode with no selection rectangle or square
    // handles at all. Select-all over the "Text" placeholder so the first
    // keystroke replaces it outright, instead of inserting into the
    // middle of it.
    scene_->deselect_all_items();
    item->setSelected(true);
    item->enter_edit_mode();
    item->setFocus();
    QTextCursor cursor = item->textCursor();
    cursor.select(QTextCursor::Document);
    item->setTextCursor(cursor);
}

// ─── Transform actions ────────────────────────────────────────────────────────

void CanvasView::on_action_crop()
{
    scene_->crop_items();
}

void CanvasView::on_action_flip_horizontally()
{
    scene_->flip_items(false);
}

void CanvasView::on_action_flip_vertically()
{
    scene_->flip_items(true);
}

void CanvasView::on_action_reset_scale()
{
    cancel_active_modes();
    undoStack_->push(new ResetScaleCommand(scene_->selectedItems(true),
                                           scene_->get_selection_center()));
}

void CanvasView::on_action_reset_rotation()
{
    cancel_active_modes();
    undoStack_->push(new ResetRotationCommand(scene_->selectedItems(true),
                                              scene_->get_selection_center()));
}

void CanvasView::on_action_reset_flip()
{
    cancel_active_modes();
    undoStack_->push(new ResetFlipCommand(scene_->selectedItems(true),
                                          scene_->get_selection_center()));
}

void CanvasView::on_action_reset_crop()
{
    cancel_active_modes();
    QList<IBaseItem*> items;
    for (QGraphicsItem* item : scene_->selectedItems(true)) {
        items.append(dynamic_cast<IBaseItem*>(item));
    }
    undoStack_->push(new ResetCropCommand(items));
}

void CanvasView::on_action_reset_transforms()
{
    cancel_active_modes();
    QList<IBaseItem*> items;
    for (QGraphicsItem* item : scene_->selectedItems(true)) {
        items.append(dynamic_cast<IBaseItem*>(item));
    }
    undoStack_->push(
        new ResetTransformsCommand(items, scene_->get_selection_center()));
}

// ─── Normalize actions ────────────────────────────────────────────────────────

void CanvasView::on_action_normalize_height()
{
    scene_->normalize_height();
}

void CanvasView::on_action_normalize_width()
{
    scene_->normalize_width();
}

void CanvasView::on_action_normalize_size()
{
    scene_->normalize_size();
}

// ─── Arrange actions ──────────────────────────────────────────────────────────

void CanvasView::on_action_arrange_optimal()
{
    scene_->arrange_optimal();
}

void CanvasView::on_action_arrange_horizontal()
{
    scene_->arrange(false);
}

void CanvasView::on_action_arrange_vertical()
{
    scene_->arrange(true);
}

void CanvasView::on_action_arrange_square()
{
    scene_->arrange_square();
    // TODOLATER: implement arrange_square in CanvasScene
}

// ─── Image actions ────────────────────────────────────────────────────────────

void CanvasView::on_action_change_opacity()
{
    QList<QGraphicsItem*> images;
    for (QGraphicsItem* item : scene_->selectedItems(true)) {
        auto* baseItem = dynamic_cast<IBaseItem*>(item);
        if (baseItem && baseItem->is_image()) {
            images.append(item);
        }
    }
    new ChangeOpacityDialog(this, images, undoStack_.get());
}

void CanvasView::on_action_grayscale()
{
    QList<PixmapItem*> images;
    for (QGraphicsItem* item : scene_->selectedItems(true)) {
        auto* baseItem = dynamic_cast<IBaseItem*>(item);
        if (baseItem && baseItem->is_image()) {
            images.append(dynamic_cast<PixmapItem*>(item));
        }
    }
    if (!images.isEmpty()) {
        undoStack_->push(new ToggleGrayscaleCommand(images));
    }
}

void CanvasView::on_action_show_color_gamut()
{
    // userOnly, to match the active_when_single_image group that gates
    // this action (CanvasScene::has_single_image_selection()): the plain
    // overload also returns the multi-select outline and other UI items,
    // and QGraphicsScene::selectedItems() has no defined order, so
    // first() on it is not necessarily the picture.
    const QList<QGraphicsItem*> selected = scene_->selectedItems(true);
    if (selected.size() != 1) {
        FLOG_WARN(Ch::View,
                  "Show color gamut with {} selected items, ignoring",
                  selected.size());
        return;
    }
    auto* item = dynamic_cast<PixmapItem*>(selected.first());
    if (item == nullptr) {
        FLOG_WARN(Ch::View, "Show color gamut on a non-image item, ignoring");
        return;
    }
    new GamutDialog(this, item);
}

void CanvasView::on_action_sample_color()
{
    cancel_active_modes();
    FLOG_DEBUG(Ch::View, "Entering sample color mode");
    viewport()->setCursor(Qt::CrossCursor);
    activeMode_ = ActiveMode::ModeSampleColor;

    if (scene_->has_multi_selection()) {
        // We don't want to sample the multi select item, so temporarily
        // send it to the back:
        scene_->multiselect_item()->lower_behind_selection();
    }

    const QPoint pos = mapFromGlobal(QCursor::pos());
    sampleColorWidget_ = new SampleColorWidget(this,
                                               pos,
                                               scene_->sample_color_at(
                                                   mapToScene(pos)));
}

// ─── Project helpers (existing interface) ────────────────────────────────────

void CanvasView::set_project_settings(ProjectSettings* ps)
{
    scene_->set_project_settings(ps);
}

namespace {

QString list_as_html(const QStringList& names)
{
    QStringList items;
    for (const QString& fn : names) {
        items.append(QStringLiteral("<li>%1</li>").arg(fn));
    }
    return items.join(QString());
}

} // namespace

void CanvasView::on_insert_images_finished(const QString& /*filename*/,
                                           const QStringList& /*errors*/)
{
    FLOG_DEBUG(Ch::View, "Insert images finished");
    insertImagesInsertedItems_ += scene_->add_queued_items();

    // Explicit, not left to on_scene_changed()'s own hide - that's wired
    // to QGraphicsScene::changed(), which Qt only delivers once control
    // returns to the event loop, not synchronously from addItem() above.
    // Confirmed via real diagnostic logging (not just theory) that
    // hide() itself already runs before any showMessageBox() below and
    // scene_->items() is already correct at that point - the remaining
    // symptom (a stale "Recent Files" heading briefly visible behind the
    // very first warning dialog) was purely that hide()'s own repaint
    // hadn't been flushed to screen yet - QWidget::hide() schedules an
    // update, it doesn't paint synchronously, and any of the
    // showMessageBox() calls below starts its own nested event loop
    // immediately afterward, before the normal event loop gets a turn to
    // actually process that pending repaint. processEvents() forces it
    // to happen right here, before any dialog can steal the screen.
    if (!insertImagesInsertedItems_.isEmpty()) {
        setFocus();
        welcomeOverlay_->clearFocus();
        welcomeOverlay_->hide();
        // Qt's own isVisible() confirms this widget IS logically hidden
        // well before any dialog below shows (verified via real
        // diagnostic logging) - the leftover "Recent Files" heading
        // some users still see behind the very first dialog isn't a
        // logic bug at that point, it reads as a stale backing-store
        // artifact (no compositor to guarantee an exposed region gets
        // redrawn - X11/xcb, this app's own forced QPA platform on
        // Linux, main.cpp). repaint() (synchronous, immediate - unlike
        // update()/processEvents(), which only guarantee the paint
        // EVENT gets queued/dispatched, not that anything was actually
        // blitted to screen right now) on the whole top-level window
        // forces a real redraw of everything, including wherever
        // welcomeOverlay_ used to be, before a modal dialog can freeze
        // that stale region on screen for its whole duration.
        if (QWidget* top = window()) {
            top->repaint();
        }
    }

    // Three separate causes (ImageLoadFailure, fileio.h) - each with a
    // genuinely different fix for the user, so each gets its own message
    // instead of one generic "unknown format or too big?" that used to
    // guess at both simultaneously. Populated by the connect() to
    // ThreadedIO::imageLoadFailures() below (do_insert_images()).
    if (!insertImagesUnsupportedFormat_.isEmpty()) {
        show_message_box(
            QMessageBox::Warning,
            this,
            tr("Problem loading images"),
            tr("%1 image(s) use a format familiar doesn't support.<ul>%2</ul>")
                .arg(insertImagesUnsupportedFormat_.size())
                .arg(list_as_html(insertImagesUnsupportedFormat_)));
    }
    if (!insertImagesTooLarge_.isEmpty()) {
        show_message_box(
            QMessageBox::Warning,
            this,
            tr("Problem loading images"),
            tr("%1 image(s) are too large to load with the current memory "
               "limit.<br/>Raise \"Maximum Image Size\" under Performance "
               "settings to allow bigger files.<ul>%2</ul>")
                .arg(insertImagesTooLarge_.size())
                .arg(list_as_html(insertImagesTooLarge_)));
    }
    if (!insertImagesCorrupt_.isEmpty()) {
        show_message_box(
            QMessageBox::Warning,
            this,
            tr("Problem loading images"),
            tr("%1 image(s) could not be read - the file may be corrupt or "
               "truncated.<ul>%2</ul>")
                .arg(insertImagesCorrupt_.size())
                .arg(list_as_html(insertImagesCorrupt_)));
    }

    if (!insertImagesLargeItems_.isEmpty()) {
        QStringList names;
        for (const QString& fn : insertImagesLargeItems_) {
            names.append(QStringLiteral("<li>%1</li>").arg(fn));
        }
        show_message_box(
            QMessageBox::Information,
            this,
            tr("Large images imported"),
            tr("%1 image(s) are larger than %2px on their long side and "
               "were imported as-is.<br/>Enable \"Optimize large images\" "
               "under Performance settings to downscale these "
               "automatically.<ul>%3</ul>")
                .arg(insertImagesLargeItems_.size())
                .arg(klargeImageMaxDimension)
                .arg(names.join(QStringLiteral("\n"))));
    }

    if (!insertImagesInsertedItems_.isEmpty()) {
        undoStack_->push(new InsertItemsCommand(scene_,
                                                insertImagesInsertedItems_,
                                                std::nullopt,
                                                true));
        scene_->arrange_default();
    }

    // Items were added one at a time as they loaded (see on_items_loaded()),
    // each triggering its own repaint at whatever raw/overlapping position
    // add_queued_items() gave it - visible as a flicker/scatter before
    // arrange_default() above snaps them into their final layout.
    // Suppressed since do_insert_images() below; one repaint now shows
    // only the already-arranged result.
    setUpdatesEnabled(true);

    if (insertImagesNewScene_) {
        on_action_fit_scene();
    }

    // True completion (this slot is only ever reached via
    // ThreadedIO::work_finished, never on a RAW-choice pause - see
    // do_insert_images()'s own comment) - safe to clean up now, same
    // pattern as on_export_images_finished().
    // DIAG (ProgressDialog SIGSEGV investigation): the crash's last log
    // line has consistently been the "cleaning up ..." one just below,
    // with nothing after it - these extra lines narrow down WHICH of
    // the 3 statements in this tail actually crashes.
    FLOG_DEBUG(Ch::View,
               "on_insert_images_finished: cleaning up worker={} dialog={} "
               "isRunning={} isFinished={}",
               static_cast<void*>(imageImportWorker_),
               static_cast<void*>(imageImportProgressDialog_),
               imageImportWorker_ ? imageImportWorker_->isRunning() : false,
               imageImportWorker_ ? imageImportWorker_->isFinished() : false);
    if (imageImportWorker_) {
        FLOG_DEBUG(Ch::View, "about to call worker->deleteLater()");
        imageImportWorker_->deleteLater();
        FLOG_DEBUG(Ch::View, "worker->deleteLater() returned");
        imageImportWorker_ = nullptr;
    }
    FLOG_DEBUG(Ch::View,
               "about to reset imageImportSession_ (session={})",
               static_cast<void*>(imageImportSession_.get()));
    imageImportSession_.reset();
    FLOG_DEBUG(Ch::View, "imageImportSession_ reset OK");
    // imageImportProgressDialog_ is deliberately NOT touched here
    // anymore (used to be deleteLater()'d, then nulled) - it's a single
    // long-lived instance now, reused by do_insert_images() via
    // ProgressDialog::rebind() next time instead of being recreated.
    // It already hid itself (ProgressDialog::on_finished()); nothing
    // else to do with it until the next import.
    FLOG_DEBUG(Ch::View, "on_insert_images_finished: cleanup done");
}

void CanvasView::do_insert_images(const QList<QUrl>& urls,
                                  std::optional<QPoint> pos)
{
    const QPoint insertPos = pos.value_or(get_view_center().toPoint());
    const QPointF scenePos = mapToScene(insertPos);

    insertImagesNewScene_ = scene_->items().isEmpty();
    insertImagesInsertedItems_.clear();
    insertImagesLargeItems_.clear();
    insertImagesUnsupportedFormat_.clear();
    insertImagesTooLarge_.clear();
    insertImagesCorrupt_.clear();

    scene_->deselect_all_items();

    // Drop mime data's text/uri-list sometimes has extra entries that
    // aren't real image sources at all: a trailing blank line becomes a
    // spurious empty QUrl, and some browsers (seen from Google Images)
    // add a second, schemeless entry that's really just descriptive
    // alt-text (e.g. "Image of ..."), not a link. Neither is something
    // to try loading, and definitely not worth reporting as a failed
    // image - skip both silently.
    QList<QUrl> validUrls;
    for (const QUrl& url : urls) {
        if (url.isEmpty() || !url.isValid()) {
            FLOG_DEBUG(Ch::View, "Skipping invalid/empty dropped URL");
            continue;
        }
        if (!url.isLocalFile() && url.scheme().isEmpty()) {
            FLOG_DEBUG(Ch::View, "Skipping non-URI dropped entry: {}", url);
            continue;
        }
        validUrls.append(url);
    }

    QList<QUrl> imageUrls;
    QStringList modelFiles;
    for (const QUrl& url : validUrls) {
        const QString suffix = url.isLocalFile()
                                   ? QFileInfo(url.toLocalFile()).suffix() : QString();
        if (suffix.compare(QStringLiteral("glb"), Qt::CaseInsensitive) == 0
            || suffix.compare(QStringLiteral("gltf"), Qt::CaseInsensitive) == 0
            || suffix.compare(QStringLiteral("obj"), Qt::CaseInsensitive) == 0) {
            modelFiles.append(url.toLocalFile());
        } else {
            imageUrls.append(url);
        }
    }
    if (!modelFiles.isEmpty()) {
        insert_model_files(modelFiles, scenePos);
    }
    if (imageUrls.isEmpty()) {
        return;
    }

    imageImportSession_ = std::make_unique<ImageImportSession>(imageUrls,
                                                               scenePos,
                                                               scene_);

    // Ask up front, before any ProgressDialog/loading starts at all, if
    // the batch's FIRST RAW file (if any) doesn't already have a decided
    // answer - real UX fix: starting the worker/ProgressDialog right
    // away meant the choice dialog could pop up right on top of one that
    // had barely appeared, if the very first dropped file was RAW. A
    // LATER RAW file in the same batch (if "Apply choice to this queue"
    // wasn't checked) still pauses normally mid-load via
    // on_raw_import_choice_required() - only the very first decision
    // point moves up front.
    const QString rawImportSetting = FamSettings::value_or_default(
                                         QStringLiteral(
                                             "Items/raw_import_choice"))
                                         .toString();
    if (rawImportSetting == QLatin1String("ask")) {
        for (const QUrl& url : imageUrls) {
            if (url.isLocalFile() && is_raw_file(url.toLocalFile())) {
                if (!resolve_raw_import_choice(url.toLocalFile())) {
                    imageImportSession_.reset();
                    return;
                }
                break;
            }
        }
    }

    imageImportWorker_ = new ThreadedIO(
        [this](ThreadedIO* w) { imageImportSession_->run(w); });

    connect(imageImportWorker_,
            &ThreadedIO::progress,
            this,
            &CanvasView::on_items_loaded);
    connect(imageImportWorker_,
            &ThreadedIO::work_finished,
            this,
            &CanvasView::on_insert_images_finished);
    connect(imageImportWorker_,
            &ThreadedIO::large_images_found,
            this,
            [this](const QStringList& filenames) {
                insertImagesLargeItems_ += filenames;
            });
    connect(imageImportWorker_,
            &ThreadedIO::image_load_failures,
            this,
            [this](const QStringList& unsupportedFormat,
                   const QStringList& tooLarge,
                   const QStringList& corrupt) {
                insertImagesUnsupportedFormat_ += unsupportedFormat;
                insertImagesTooLarge_ += tooLarge;
                insertImagesCorrupt_ += corrupt;
            });
    connect(imageImportWorker_,
            &ThreadedIO::raw_import_choice_required,
            this,
            &CanvasView::on_raw_import_choice_required);

    // Deliberately NOT connect(worker, &QThread::finished, ...,
    // deleteLater) here, unlike loadFmlIntoCurrentTab's worker -
    // QThread::finished() also fires on every pause-for-RAW-choice
    // (imageImportSession_->run() just returning IS what ends run(),
    // same as ImagesToDirectoryExporter's own analogous conflict-pause -
    // see exportPictures()'s identical comment), and the same worker
    // gets start()ed again on resume. Cleanup happens once, explicitly,
    // in on_insert_images_finished() and on_raw_import_choice_required()'s
    // own Cancel path instead.

    // ONE instance for the WHOLE CanvasView, not per import - created
    // lazily the first time, reused (ProgressDialog::rebind()) every
    // time after. Two real problems this replaced, in order: (1) a
    // confirmed UAF crash from destroying/recreating this dialog every
    // import (a crash backtrace's `this=` pointer matched an address
    // this class's own destructor had already logged as destroyed); (2)
    // that fix's own real problem (correctly called out by Max): never
    // destroying it but still `new`-ing one per import left every
    // previous one alive-but-hidden forever as a child of this
    // CanvasView - N imports over a session == N permanently leaked
    // dialogs until the tab itself closed. rebind() is the actual fix
    // for both: one object, reused, memory bounded regardless of import
    // count. See ProgressDialog::rebind()'s own doc comment.
    if (!imageImportProgressDialog_) {
        imageImportProgressDialog_ = new ProgressDialog(tr("Loading images"),
                                                        imageImportWorker_,
                                                        0,
                                                        this);
        // Marks THIS ProgressDialog (and only this one - every other
        // ProgressDialog in the app is a genuine one-shot and must NOT
        // call this, see setReusable()'s own doc comment) as exempt from
        // on_finished()'s normal self-delete, since do_insert_images()
        // reuses it (rebind(), below) instead of constructing a fresh
        // one every import.
        imageImportProgressDialog_->set_reusable(true);
    } else {
        imageImportProgressDialog_->rebind(imageImportWorker_);
    }
    // DIAG (ProgressDialog SIGSEGV investigation): correlate these two
    // addresses against ThreadedIO's/ProgressDialog's own DIAG logs.
    FLOG_DEBUG(Ch::View,
               "do_insert_images: worker={} dialog={}",
               static_cast<void*>(imageImportWorker_),
               static_cast<void*>(imageImportProgressDialog_));

    // NOT setUpdatesEnabled(false) anymore - that used to be safe when
    // this whole operation was always fast (items snap into their final
    // arrange_default() position within a fraction of a second either
    // way), avoiding a brief "scatter then snap" flicker as they were
    // added one at a time. A RAW file breaks that assumption badly - a
    // full-resolution demosaic alone can take 10+ seconds (fileio.cpp's
    // decode_raw_via_demosaic()), and a RawImportDialog pause can sit open for
    // however long the user takes to answer it - real bug this fixes:
    // the canvas just went fully blank (updates suppressed) for that
    // whole stretch, reading as "everything's gone", not "still
    // working". A little visible flicker on the fast/common path beats
    // that.
    imageImportWorker_->start();
}

void CanvasView::on_raw_import_choice_required(const QString& filename)
{
    if (!resolve_raw_import_choice(filename)) {
        // Cancel - matches on_export_images_file_exists()'s own Reject
        // branch: this session is simply abandoned. Anything already
        // added to the scene before this pause stays (same as the
        // export path leaving already-written files on disk) - only
        // this file and anything after it in the queue never happens.
        // Just hide, don't touch the pointer - it's a single long-lived
        // instance now (see do_insert_images()'s own comment), reused
        // via ProgressDialog::rebind() next time rather than being
        // recreated. rebind() resets finished_/disconnects the old
        // (about to be deleteLater()'d) worker itself, so nothing more
        // to do with it here.
        if (imageImportProgressDialog_) {
            imageImportProgressDialog_->hide();
        }
        imageImportWorker_->deleteLater();
        imageImportWorker_ = nullptr;
        imageImportSession_.reset();
        setUpdatesEnabled(true);
        return;
    }

    // Last thing done on this thread before the worker runs again:
    // run() reads no Settings of its own, so a value the dialog above
    // just wrote ("remember my choice") only reaches the rest of the
    // queue through here. See ImageImportSession::reread_settings().
    imageImportSession_->reread_settings();

    // NOT a new ProgressDialog here - imageImportProgressDialog_ (created
    // once in do_insert_images()) is still alive and still correctly
    // connected to this same imageImportWorker_; just resume it.
    imageImportWorker_->start();
}

bool CanvasView::resolve_raw_import_choice(const QString& filename)
{
    RawImportDialog dialog(this, filename);
    if (dialog.exec() != QDialog::Accepted) {
        return false;
    }

    if (dialog.apply_to_queue()) {
        imageImportSession_->set_queue_choice(dialog.choice());
    } else {
        imageImportSession_->set_one_shot_choice(dialog.choice());
    }
    if (dialog.remember_choice()) {
        FamSettings::set_value(QStringLiteral("Items/raw_import_choice"),
                               dialog.choice() == RawImportChoice::Optimize
                                   ? QStringLiteral("always_optimize")
                                   : QStringLiteral("always_keep_original"));
    }
    return true;
}

void CanvasView::on_items_loaded(int /*value*/)
{
    FLOG_DEBUG(Ch::View, "On items loaded: add queued items");
    insertImagesInsertedItems_ += scene_->add_queued_items();
}

void CanvasView::cleanup_workplace()
{
    scene_->cleanup_workplace();
}

QString CanvasView::path()
{
    return scene_->path();
}
void CanvasView::set_path(const QString& path)
{
    scene_->set_path(path);
}
QString CanvasView::project_name()
{
    return scene_->project_name();
}
void CanvasView::set_project_name(const QString& pn)
{
    scene_->set_project_name(pn);
}
bool CanvasView::is_modified()
{
    return scene_->is_modified();
}
void CanvasView::set_modified(bool mod)
{
    // Only becoming modified counts as a content change. Clearing the
    // flag is what a successful save does, and that must not look like
    // a reason to take another snapshot.
    if (mod) {
        ++contentRevision_;
    }
    scene_->set_modified(mod);
}
bool CanvasView::is_untitled()
{
    return scene_->is_untitled();
}
QUuid CanvasView::recovery_id()
{
    return scene_->recovery_id();
}
