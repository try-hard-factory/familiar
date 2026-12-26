#ifndef CANVASVIEW_H
#define CANVASVIEW_H

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <widgets/main_controls.h>
#include <widgets/welcome_overlay.h>
#include <QGraphicsView>
#include <QPointer>
#include <QMimeData>
#include <QMouseEvent>
#include <QObject>
#include <QScrollBar>
#include <QSet>
#include <QTransform>
#include <QUrl>
#include <QUuid>
#include <QWheelEvent>

class MainWindow;
class ProjectSettings;
class CanvasScene;
class QUndoStack;
class IBaseItem;
class PixmapItem;
class TextItem;
class GifItem;
class SampleColorWidget;
class ThreadedIO;
class ImageImportSession;
class ProgressDialog;
class SceneExporterBase;
class ImagesToDirectoryExporter;
class QVariantAnimation;
class TextEditToolbar;
class GifPlaybackToolbar;
class GroupItem;
class GroupToolbar;
class ModelToolbar;
class ModelItem;
class QQuickWidget;
class QTemporaryFile;

struct PreviousTransform
{
    QGraphicsItem* toggleItem = nullptr;
    QTransform transform;
    QPointF center;
};

class CanvasView : public MainControlsMixin<CanvasView, QGraphicsView>
{
    Q_OBJECT
public:
    enum class ActiveMode : std::uint8_t {
        ModeNone,
        ModePan,
        ModeZoom,
        ModeSampleColor
    };

    CanvasView(MainWindow& mw, QWidget* parent = nullptr);
    ~CanvasView() override;
    // QObject identity is not copyable - QObject itself declares
    // Q_DISABLE_COPY, so copies were already impossible; this states it
    // on the class that has the destructor, which is what the rule of
    // five (and cppcoreguidelines-special-member-functions) asks for.
    Q_DISABLE_COPY_MOVE(CanvasView)

    void set_project_settings(ProjectSettings* ps);
    void do_insert_images(const QList<QUrl>& urls,
                          std::optional<QPoint> pos = std::nullopt);
    void handle_drop(const QMimeData* mimedata, const QPoint& pos);
    void import_pureref(const QString& path,
                        std::optional<QPoint> pos = std::nullopt);

    // Folder-picker + threaded export, factored out of
    // on_action_export_images() so HierarchyPanel's per-picture/
    // per-group "Export" context menu item can reuse the exact same
    // flow (conflict-resolution dialog, progress dialog, ...) for an
    // explicit subset instead of every picture in the scene.
    void export_pictures(const QList<PixmapItem*>& pictures);

    // Used by MainWindow to (re)wire action enabled-state to whichever
    // tab is currently active (see MainWindow::resyncActionsForTab).
    CanvasScene* scene() const { return scene_; }
    QUndoStack* undo_stack() const { return undoStack_.get(); }

    qreal get_scale() const { return transform().m11(); }
    QPointF get_view_center() const;

    // 1.0 while this window is active or the cursor is hovering this
    // view ("peek" - see updateSelectionVisibility()),
    // fading to 0.0 otherwise. SelectableMixin::paint_selectable()
    // (selector.h) multiplies the multi-select bounding box's alpha by
    // this so it doesn't stay visible while the user's working in
    // another window, but still glances back on hover. Individual
    // items' own selection outlines are unaffected - see
    // MultiSelectItem::fades_with_window_focus() in selector.h.
    qreal selection_outline_opacity() const { return selectionOutlineOpacity_; }

    // Recomputes whether selection chrome should be visible right now
    // (this window active, or the cursor hovering this view) and either
    // snaps selectionOutlineOpacity_ back to 1.0 or starts the fade-out
    // animation toward 0.0. Called from enterEvent()/leaveEvent() here,
    // and from MainWindow::changeEvent() (ActivationChange isn't
    // delivered to child widgets like this one, only to the actual
    // top-level window).
    void update_selection_visibility();

    void reset_previous_transform(QGraphicsItem* toggleItem = nullptr);
    void fit_rect(const QRectF& rect, QGraphicsItem* toggleItem = nullptr);

    void cancel_active_modes();
    void end_model_edit();
    void cancel_sample_color_mode();

    void cleanup_workplace();
    QString path();
    void set_path(const QString& path);
    QString project_name();
    void set_project_name(const QString& pn);
    bool is_modified();
    void set_modified(bool mod);
    bool is_untitled();
    QUuid recovery_id();

    // The file FmlArchive::load() had to repair to open this project
    // (FmlResult::itemRepairs) - empty when nothing was repaired.
    //
    // Saving over that same file replaces it with the repaired content:
    // the group memberships that were dropped for being cyclic, the
    // scales that were clamped, the original bytes - all gone, with only
    // a dialog at open time having mentioned it. So the first save over
    // it keeps a copy alongside; see FileActions::write_to_path(), which
    // also clears this once that has happened.
    //
    // The path, not a bool, so a Save As somewhere else does not trigger
    // a pointless backup of a file it is not going to touch.
    const QString& repaired_source_path() const
    {
        return repairedSourcePath_;
    }
    void set_repaired_source_path(const QString& path)
    {
        repairedSourcePath_ = path;
    }

    // ── Crash-recovery snapshot bookkeeping ───────────────────────────────
    // MainWindow's recovery timer used to snapshot every tab whose
    // is_modified() was true, which stays true until the next MANUAL
    // save - so an untouched-but-dirty tab was rewritten in full every
    // 30 seconds forever. The snapshot is not cheap: FmlArchive::save()
    // assembles the whole archive in heap memory and writes it through
    // QSaveFile::commit() (an fdatasync), synchronously on the GUI
    // thread - measured at 2.1s per snapshot on a 300-picture board,
    // 180ms on a 100-picture one, with nothing at all having changed.
    //
    // contentRevision_ is a monotonic counter, NOT the undo stack's
    // index. The index does not identify a state: a new command after
    // an undo truncates the stack, so `edit A, undo, edit B` lands back
    // on index 1 while holding completely different content, and
    // comparing indices would skip that snapshot and leave A on disk.
    // The counter also moves for a modification that never went
    // through the undo stack at all: a project restored from a recovery
    // snapshot is marked modified with an undo index of 0 (see
    // markModifiedAfterLoad, file_actions.h), and that is exactly the
    // project most in need of another snapshot.
    quint64 content_revision() const { return contentRevision_; }
    // is_modified() AND something changed since the snapshot on disk.
    // std::nullopt for lastSnapshotRevision_ means there is no snapshot
    // yet, so the first one always happens.
    bool needs_recovery_snapshot()
    {
        return is_modified()
               && (!lastSnapshotRevision_
                   || *lastSnapshotRevision_ != contentRevision_);
    }
    // Called by familiar::recovery::save() once the .fml is actually on
    // disk - a failed write deliberately leaves this alone so the next
    // tick retries instead of silently giving up.
    //
    // `revision` is content_revision() as it was when the snapshot was
    // READ, passed back rather than re-read here: the archive is
    // assembled and written on a background thread, so by the time it
    // lands this tab may already have moved on, and that edit is not in
    // the file. Marking the current revision would call it saved.
    void mark_recovery_snapshot_taken(quint64 revision)
    {
        lastSnapshotRevision_ = revision;
    }

    // The drawn canvas frame's extent - see canvasRect_ and
    // CanvasScene::remembered_bounding_rect().
    QRectF canvas_rect() const { return canvasRect_; }
    // Applied right after loading a project (see FileActions::
    // loadFmlIntoCurrentTab()): seeds canvasRect_ from the manifest's
    // stored value and marks this tab as an existing (not fresh/
    // untitled) scene, regardless of whether it currently has any items.
    void restore_canvas_rect(const QRectF& rect)
    {
        canvasRect_ = rect;
        sceneEverHadItems_ = true;
        // Reuses on_scene_changed() rather than duplicating its overlay-
        // show/hide and focus logic here: with sceneEverHadItems_ already
        // true and (typically) zero items at this point, it'll leave
        // canvasRect_ as just set and make sure the welcome overlay is
        // hidden - on_scene_changed() otherwise never runs for a load
        // that added no items (add_queued_items() calling addItem()
        // zero times never fires QGraphicsScene::changed()).
        on_scene_changed();
    }

    // moc requires the access level to be spelled out on a slots
    // section, even when it repeats the enclosing one.
    // NOLINTNEXTLINE(readability-redundant-access-specifiers)
public slots:
    void on_scene_changed();
    void on_selection_changed();
    void on_context_menu(const QPoint& point);
    void on_cursor_changed(const QCursor& cursor);
    void on_cursor_cleared();
    void on_undo_clean_changed(bool clean);
    void settings_changed_slot();

    // Closes the slots/signals section above - moc needs it, even
    // though to the compiler it repeats the enclosing access level.
    // NOLINTNEXTLINE(readability-redundant-access-specifiers)
public:
    // Per-tab action bodies. No longer QMetaObject::invokeMethod-driven
    // slots: MainWindow now owns the single QAction set (see
    // ActionsMixin<QMainWindow> there) and forwards to
    // tabpane_->currentWidget() for whichever of these applies to the
    // active tab. Plain methods, called by ordinary C++ call from there.

    // File
    void on_action_save();
    void on_action_save_as();
    void on_action_export_scene();
    void on_action_export_images();

    // Edit
    void on_action_undo();
    void on_action_redo();
    void on_action_select_all();
    void on_action_deselect_all();
    void on_action_cut();
    void on_action_copy();
    void on_action_paste();
    void on_action_duplicate();
    void on_action_delete_items();
    void on_action_raise_to_top();
    void on_action_lower_to_bottom();
    void on_action_group();
    void on_action_ungroup();

    // View
    void on_action_fit_scene();
    void on_action_fit_selection();
    void on_action_zoom_in();
    void on_action_zoom_out();

    // Insert
    void on_action_insert_images();
    void on_action_import_pureref();
    void on_action_insert_model();
    void on_action_insert_text();

    // Transform
    void on_action_crop();
    void on_action_flip_horizontally();
    void on_action_flip_vertically();
    void on_action_reset_scale();
    void on_action_reset_rotation();
    void on_action_reset_flip();
    void on_action_reset_crop();
    void on_action_reset_transforms();

    // Normalize
    void on_action_normalize_height();
    void on_action_normalize_width();
    void on_action_normalize_size();

    // Arrange
    void on_action_arrange_optimal();
    void on_action_arrange_horizontal();
    void on_action_arrange_vertical();
    void on_action_arrange_square();

    // Images
    void on_action_change_opacity();
    void on_action_grayscale();
    void on_action_show_color_gamut();
    void on_action_sample_color();

private slots:
    // do_insert_images callbacks (see fileio::load_images / ThreadedIO).
    // Mirrors Python's CanvasView.on_items_loaded/on_insert_images_finished.
    void on_items_loaded(int value);
    void on_insert_images_finished(const QString& filename,
                                   const QStringList& errors);
    // ImageImportSession's own pause point - see fileio.h's
    // ThreadedIO::rawImportChoiceRequired.
    void on_raw_import_choice_required(const QString& filename);

    void on_export_scene_finished(const QString& filename,
                                  const QStringList& errors);
    void on_export_images_file_exists(const QString& filename);
    void on_export_images_finished(const QString& dirname,
                                   const QStringList& errors);

    // Shows/hides the floating text-format toolbar when a TextItem
    // enters/leaves edit mode (CanvasScene::edit_item_changed).
    void on_edit_item_changed(TextItem* item);

protected:
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void drawBackground(QPainter* painter, const QRectF& rect) override;
    void dropEvent(QDropEvent* event) override;
    void enterEvent(QEnterEvent* event) override;
    void leaveEvent(QEvent* event) override;

private:
    void recalc_scene_rect();
    void do_scale(qreal sx, qreal sy);
    double get_zoom_size(const std::function<double(double, double)>& func) const;
    // Discrete one-step nudge for a Control keyboard-alias (see
    // widgets/controls/binding_dialogs.cpp - Controls can now carry a
    // keySequence too), reusing wheelEvent()'s existing single-notch step
    // convention. Only Zoom and the two wheel Pan groups have a
    // well-defined single-press meaning; the drag-based mouse Pan group
    // doesn't and is left unhandled here - returns false for that.
    bool try_control_key_nudge(QKeyEvent* event);
    void zoom(double delta, QPointF anchor);
    void pan(QPointF delta);
    static QString get_supported_image_formats();
    // Keeps the floating text toolbar glued above the item being edited
    // through pans (scrollbar valueChanged), zooms (doScale) and view
    // resizes.
    void update_text_toolbar_pos();
    // Same idea, for the GIF playback toolbar - glued below the item
    // instead of above (see updateGifToolbarPos_()'s own comment for
    // why), shown/hidden from on_selection_changed() rather than a
    // dedicated signal: unlike text editing, GIF playback controls apply
    // as soon as the item is simply selected.
    void update_gif_toolbar_pos();
    // Same idea again, for the group toolbar -
    // shown/hidden from on_selection_changed() same as the GIF one.
    void update_group_toolbar_pos();
    void update_model_toolbar_pos();
    void start_model_edit(ModelItem* model);
    void prepare_model(ModelItem* model);
    void update_model_viewer_pos();
    ModelItem* insert_model_file(const QString& filename,
                                 const QPointF& scenePos);
    ModelItem* insert_prepared_model(const QString& filename,
                                    const QPointF& scenePos,
                                    QByteArray bytes,
                                    const QImage& preview);
    // Shows RawImportDialog and applies the answer to imageImportSession_
    // (setQueueChoice()/setOneShotChoice(), plus persisting to
    // Items/raw_import_choice if "Remember choice" was checked) - shared
    // by do_insert_images()'s own up-front pre-check (so the choice
    // dialog is settled BEFORE any ProgressDialog/loading starts at all,
    // not popping awkwardly over one that just appeared) and
    // on_raw_import_choice_required()'s mid-load pause for any LATER RAW
    // file in the same batch, if "Apply choice to this queue" wasn't
    // checked the first time. Returns false if the user canceled.
    bool resolve_raw_import_choice(const QString& filename);

    qreal selectionOutlineOpacity_ = 1.0;
    bool selectionOutlineHover_ = false;
    QVariantAnimation* selectionFadeAnim_ = nullptr;
    TextEditToolbar* textToolbar_ = nullptr;
    GifPlaybackToolbar* gifToolbar_ = nullptr;
    GroupToolbar* groupToolbar_ = nullptr;
    ModelToolbar* modelToolbar_ = nullptr;
    QQuickWidget* modelViewer_ = nullptr;
    std::unique_ptr<QTemporaryFile> modelPreviewFile_;
    QSet<QUuid> preparingModels_;
    QSet<ThreadedIO*> modelImportWorkers_;
    ModelItem* activeModel_ = nullptr;

    MainWindow& mainwindow_;
    WelcomeOverlay* welcomeOverlay_;
    std::unique_ptr<QUndoStack> undoStack_;

    QString repairedSourcePath_;

    // See content_revision() above for why this is a counter of its own
    // rather than undoStack_->index().
    quint64 contentRevision_ = 0;
    std::optional<quint64> lastSnapshotRevision_;
    CanvasScene* scene_;
    uint64_t zCounter_ = 0;

    ActiveMode activeMode_ = ActiveMode::ModeNone;
    QPointF eventStart_;
    QPointF eventAnchor_;
    bool eventInverted_ = false;
    // Live color-preview swatch shown while ModeSampleColor is active;
    // owned here (not self-deleting) since it must survive across
    // multiple mouseMoveEvent updates, unlike FamNotification.
    SampleColorWidget* sampleColorWidget_ = nullptr;

    std::unique_ptr<PreviousTransform> previousTransform_;

    // Set by on_action_cut() right before removing the cut items, so the
    // resulting (transient) empty-scene state doesn't reset the view's
    // zoom in on_scene_changed(). Only matters pre-sceneEverHadItems_
    // (see below) - once a scene has had content, going back to zero
    // items never resets the view at all regardless of this flag.
    // scene_->changed() is emitted asynchronously (Qt batches updates),
    // so this can't be a simple before/after-push() bracket: it's
    // consumed - cleared to false - the very next time on_scene_changed()
    // runs, whatever the outcome, so it suppresses exactly one reaction
    // and nothing beyond that even if paste (or nothing at all) follows
    // much later.
    bool suppressNextEmptySceneReset_ = false;

    // Latches true the first time this tab's scene has >=1 item, never
    // reset back to false (no in-place "clear this tab back to blank"
    // action exists - see CanvasScene::clear(), only called from its own
    // constructor). Gates the empty-scene handling in on_scene_changed():
    // a tab that's had content is still "the same project", just emptied
    // out by deleting everything - unlike a genuinely fresh/untitled tab,
    // it should keep its view/canvas frame as-is and not resurface the
    // welcome/recent-files overlay.
    bool sceneEverHadItems_ = false;

    // The visible "canvas" rect drawn in drawBackground(): grows to
    // include items as they're added/moved (united() only ever expands),
    // but never shrinks back on its own - matching how it used to look
    // when drawBackground read QGraphicsScene::sceneRect() (which has
    // that exact "grows but never shrinks" behavior built in). Reset to
    // empty the moment the scene has zero items, but (see
    // sceneEverHadItems_ above) only for a tab that never had content in
    // the first place - deliberately does stay stuck at the largest-ever
    // item bounds otherwise now, which is what a previous fix here
    // avoided in general (see git history), but deliberately kept
    // for "this project's tab, now emptied out" (2026-07-26). Updated in
    // on_scene_changed().
    QRectF canvasRect_;

    // Right-click: drag → move window, click → context menu
    bool rightPressed_ = false;
    bool rightDragging_ = false;
    QPoint rightPressPos_;
    QPoint rightWndPos_;

    QColor canvasColor_;
    QColor borderColor_;
    int currentOpacity_ = kfullOpacity;

    // State for the in-flight do_insert_images() operation, read by
    // on_items_loaded()/on_insert_images_finished(). Assumes at most one
    // insert-images operation runs at a time (matches Python storing
    // these on self.worker/instance state directly).
    bool insertImagesNewScene_ = false;
    QList<IBaseItem*> insertImagesInsertedItems_;
    // Filenames flagged by ImageImportSession::run() as over the large-image
    // threshold (Items/auto_optimize_imported_images == "warn") -
    // reported to the user once in on_insert_images_finished().
    QStringList insertImagesLargeItems_;
    // ThreadedIO::imageLoadFailures()' own 3-way breakdown of what
    // couldn't be loaded at all (unrelated to insertImagesLargeItems_
    // above, which is about images that DID load) - also reported once
    // in on_insert_images_finished().
    QStringList insertImagesUnsupportedFormat_;
    QStringList insertImagesTooLarge_;
    QStringList insertImagesCorrupt_;
    // ImageImportSession (src/fileio.h) is resumable the same way
    // ImagesToDirectoryExporter is below: run() pauses via
    // ThreadedIO::rawImportChoiceRequired the first time it hits a RAW
    // file with no decided handling yet, and resumes (same worker,
    // QThread::start() again) once the user answers in
    // on_raw_import_choice_required().
    std::unique_ptr<ImageImportSession> imageImportSession_;
    ThreadedIO* imageImportWorker_ = nullptr;
    // ONE ProgressDialog for the whole CanvasView's lifetime, not per
    // import - created lazily the first time do_insert_images() runs,
    // reused (ProgressDialog::rebind(), widgets/dialogs.h) every import
    // after that instead of being recreated. Real history: a fresh
    // ProgressDialog per import/resume raced its own predecessor's
    // teardown against a still-in-flight queued signal from the worker -
    // confirmed via a real crash backtrace whose `this=` pointer matched
    // an address ProgressDialog's own destructor had already logged as
    // destroyed (genuine use-after-free, not a same-object re-entry).
    // Fixed in two steps: first by never destroying it mid-session at
    // all (which then leaked one hidden instance per import instead -
    // real problem, correctly called out by Max), then by reusing this
    // single instance instead of `new`-ing a fresh one each time -
    // memory bounded regardless of import count. Never cleared to
    // nullptr - stays alive, hidden between imports, parented to `this`,
    // destroyed normally whenever the tab itself closes.
    ProgressDialog* imageImportProgressDialog_ = nullptr;

    // State for the in-flight on_action_export_scene() operation - kept
    // alive across the async ThreadedIO call, released in
    // on_export_scene_finished(). See src/export.h.
    std::unique_ptr<SceneExporterBase> sceneExporter_;
    // The worker running that export. Held only so the destructor can
    // stop it - see ~CanvasView(). QPointer, not a raw one: this worker
    // deletes itself on QThread::finished (unlike the two below, which
    // are deleted explicitly), and a raw member would be left dangling
    // by that.
    QPointer<ThreadedIO> sceneExportWorker_;

    // State for the in-flight on_action_export_images() operation.
    // ImagesToDirectoryExporter (src/export.h) is resumable: exportTo()
    // pauses via ThreadedIO::userInputRequired when a target file
    // already exists, and resumes (same worker, QThread::start() again)
    // once the user picks a conflict policy in
    // on_export_images_file_exists().
    std::unique_ptr<ImagesToDirectoryExporter> imagesExporter_;
    ThreadedIO* imageExportWorker_ = nullptr;
};

#endif // CANVASVIEW_H
