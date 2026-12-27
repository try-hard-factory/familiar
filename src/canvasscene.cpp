#include "canvasscene.h"
#include "mainwindow.h"
#include "moveitem.h"
#include "modelitem.h"
#include "model_preview.h"

#include <QApplication>
#include <QClipboard>
#include <QColor>
#include <QGraphicsItem>
#include <QHash>
#include <QKeyEvent>
#include <QLatin1String>
#include <QList>
#include <QMimeData>
#include <QMutexLocker>
#include <QObject>
#include <QPainter>
#include <QPen>
#include <QSet>

#include "log/log.h"
using namespace familiar::log;

#include "project_settings.h"
#include "selector.h"
#include <core/settingshandler.h>

#include "commands.h"
#include <QStringView>
#include <QUndoStack>
#include <QUuid>
#include <Qt>
#include <QtAssert>
#include <QtContainerFwd>
#include <QtTypes>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <numeric>
#include <string>

namespace {

QString item_filename(QGraphicsItem* item)
{
    if (auto* pixmapItem = dynamic_cast<PixmapItem*>(item)) {
        return pixmapItem->filename();
    }
    return {};
}

QList<QGraphicsItem*> sort_by_filename(const QList<QGraphicsItem*>& items)
{
    QList<QGraphicsItem*> byFilename;
    QList<QGraphicsItem*> remaining;

    for (QGraphicsItem* item : items) {
        if (!item_filename(item).isEmpty()) {
            byFilename.append(item);
        } else {
            remaining.append(item);
        }
    }

    std::ranges::sort(byFilename,

                      [](QGraphicsItem* a, QGraphicsItem* b) {
                          return item_filename(a) < item_filename(b);
                      });

    return byFilename + remaining;
}

} // namespace

CanvasScene::CanvasScene(MainWindow& mw,
                         uint64_t& zc,
                         QUndoStack* undoStack,
                         QGraphicsScene* scene)
    : undoStack_(undoStack)
    , mainwindow_(mw)
    , zCounter_(zc)
{
    connect(this,
            &CanvasScene::selectionChanged,
            this,
            &CanvasScene::on_selection_change);
    connect(this, &CanvasScene::changed, this, &CanvasScene::on_change);
    (void) scene;
    clear();


    connect(SettingsHandler::get_instance(),
            &SettingsHandler::settings_changed,
            this,
            &CanvasScene::settings_changed_slot);
    settings_changed_slot();

    connect(QApplication::clipboard(),
            &QClipboard::dataChanged,
            this,
            &CanvasScene::clipboard_changed);
}

CanvasScene::~CanvasScene()
{
    // Disconnect everything involving this before ~QGraphicsScene() runs:
    // it deletes remaining items, which can fire selectionChanged()/
    // changed(). By then this object's own (CanvasScene) destructor has
    // already run, so Qt asserts ("class destructor may have already
    // run") if it tries to invoke a slot declared on this class.
    disconnect(this, nullptr, nullptr, nullptr);
    disconnect(SettingsHandler::get_instance(), nullptr, this, nullptr);
    disconnect(QApplication::clipboard(), nullptr, this, nullptr);

    // Same reasoning as clear(): detach rubberbandItem_/multiselectItem_
    // and every remaining user item via our own removeItem() before
    // ~QGraphicsScene() runs, so attachedItems_ releases its shared_ptr
    // references properly instead of racing Qt's own direct-delete of
    // whatever's still attached.
    if (rubberbandItem_->scene()) {
        removeItem(rubberbandItem_);
    }
    delete rubberbandItem_;
    if (multiselectItem_->scene()) {
        removeItem(multiselectItem_);
    }
    delete multiselectItem_;
    detach_all_items();

    delete projectSettings_;
}

void CanvasScene::clear()
{
    clearOngoing_ = true;

    // rubberbandItem_/multiselectItem_ are our own long-lived helper
    // items (not user content); on repeat calls (e.g. "New Scene") the
    // previous instances would otherwise leak when overwritten below.
    // Detach first if still in the scene so QGraphicsScene::clear()
    // below doesn't also try to delete them (double free).
    if (rubberbandItem_) {
        if (rubberbandItem_->scene()) {
            removeItem(rubberbandItem_);
        }
        delete rubberbandItem_;
    }
    if (multiselectItem_) {
        if (multiselectItem_->scene()) {
            removeItem(multiselectItem_);
        }
        delete multiselectItem_;
    }

    detach_all_items();
    QGraphicsScene::clear();
    // QGraphicsScene::clear() deletes items directly, without going
    // through our own removeItem() above.
    invalidate_group_ownership();
    // internal_clipboard is intentionally NOT cleared here - it's shared
    // across all tabs (see its declaration) and holds self-contained
    // snapshots rather than anything belonging to this scene, so wiping
    // it just because this one scene is being reset would break paste on
    // other tabs.
    rubberbandItem_ = new RubberbandItem();
    multiselectItem_ = new MultiSelectItem();
    clearOngoing_ = false;
}

void CanvasScene::addItem(QGraphicsItem* item)
{
    FLOG_DEBUG(Ch::Scene, "Adding item {}", debug_string(item));
    QGraphicsScene::addItem(item);
    // Unconditional rather than only for a GroupItem: a group's
    // child_ids() can name a uid whose item does not exist yet (nothing
    // orders a group against its own children in manifest.json - see
    // add_queued_items()), so "did a group just arrive" is not the only
    // way this index can go stale.
    invalidate_group_ownership();
    // rubberbandItem_/multiselectItem_ implement IBaseItem too (needed
    // for corners_scene_coords()/get_type()/etc.) but aren't part of the
    // shared-ownership system at all - they're singletons with manual
    // new/delete lifetime in clear() and get repeatedly attached/detached
    // as selection changes. item_add_by_user() is the existing filter for
    // "real" pixmap/text items (see itemsBoundingRect()); without it,
    // the first attach here would hand out the item's only shared_ptr,
    // and detaching it on deselect would free it out from under the
    // scene's own still-live raw pointer.
    if (item_add_by_user(item)) {
        auto* baseItem = dynamic_cast<IBaseItem*>(item);
        attachedItems_.insert(item, baseItem->acquire_shared());
    }
    // A background load can finish into a tab that is not the open one
    // (add_queued_items()), and a GifItem starts animating as soon as it
    // is constructed - so a newly arrived animation has to be told about
    // a suspension that was decided before it existed.
    if (animationsSuspended_) {
        if (auto* gif = dynamic_cast<GifItem*>(item)) {
            gif->suspend();
        }
    }
}

// Both driven by which tab is open (MainWindow::sync_animation_playback())
// - see GifItem::suspend() for what an unseen animation costs.
void CanvasScene::suspend_animations()
{
    animationsSuspended_ = true;
    for (QGraphicsItem* item : items_by_type("gif")) {
        if (auto* gif = dynamic_cast<GifItem*>(item)) {
            gif->suspend();
        }
    }
}

void CanvasScene::resume_animations()
{
    animationsSuspended_ = false;
    for (QGraphicsItem* item : items_by_type("gif")) {
        if (auto* gif = dynamic_cast<GifItem*>(item)) {
            gif->resume();
        }
    }
}

void CanvasScene::removeItem(QGraphicsItem* item)
{
    FLOG_DEBUG(Ch::Scene, "Removing item {}", debug_string(item));
    QGraphicsScene::removeItem(item);
    attachedItems_.remove(item);
    invalidate_group_ownership();
}

void CanvasScene::detach_all_items()
{
    const QList<QGraphicsItem*> current = items();
    for (QGraphicsItem* item : current) {
        removeItem(item);
    }
}

void CanvasScene::cancel_active_modes()
{
    cancel_crop_mode();
    end_rubberband_mode();
}

void CanvasScene::end_rubberband_mode()
{
    Q_ASSERT_X(rubberbandItem_,
               "end_rubberband_mode",
               "rubberbandItem_ == null!");
    if (rubberbandItem_->scene()) {
        FLOG_DEBUG(Ch::Scene, "End rubberband mode");
        removeItem(rubberbandItem_);
    }
    activeMode_ = ESceneMode::NoneMode;
}

void CanvasScene::cancel_crop_mode()
{
    if (cropItem_) {
        FLOG_DEBUG(Ch::Scene, "End crop mode");
        cropItem_->exit_crop_mode(false);
    }
}

QList<QGraphicsItem*> CanvasScene::with_related_items(
    const QList<QGraphicsItem*>& items) const
{
    // QList + QSet (not QSet alone) - insertion ORDER matters to at
    // least one caller (InsertItemsCommand::redo(), paste time, calls
    // bring_to_front() on copy_selection_to_internal_clipboard()'s
    // result in list order, and a group's fill has to stay BEHIND its
    // own members - established invariant, see AddToGroupCommand::
    // redo()'s own comment). Adding `item` itself before recursing into
    // its children below already gives exactly that group-before-
    // members order for free; a QSet's hash-based iteration order would
    // NOT have, and could easily have pasted (or, for delete/undo,
    // reinserted) a group in FRONT of its own members instead.
    QList<QGraphicsItem*> expanded;
    QSet<QGraphicsItem*> seen;
    std::function<void(QGraphicsItem*)> addWithRelated =
        [&](QGraphicsItem* item) {
            if (seen.contains(item)) {
                return;
            }
            seen.insert(item);
            expanded.append(item);
            if (auto* group = dynamic_cast<GroupItem*>(item)) {
                for (QGraphicsItem* child : group->resolve_children()) {
                    addWithRelated(child);
                }
            }
            if (auto* base = dynamic_cast<IBaseItem*>(item)) {
                for (QGraphicsItem* attachedItem :
                     find_attached_items(base->uid())) {
                    addWithRelated(attachedItem);
                }
            }
        };
    for (QGraphicsItem* item : items) {
        addWithRelated(item);
    }
    return expanded;
}

void CanvasScene::copy_selection_to_internal_clipboard() const
{
    internalClipboard.clear();
    // Deep copy - with_related_items() expands the flat
    // Qt selection to also pull in every group's descendants
    // (recursively - nested subgroups included) and every anchor's
    // attached items (recursively - a chain of pictures attached to
    // pictures), neither of which is itself individually Qt-selected
    // when only the group/anchor is (group members and attached notes
    // are always independently selectable, never auto-selected
    // alongside their owner). One-directional for attach: walks from an
    // anchor OUT to what's attached TO it, never the reverse - copying
    // a lone note without its picture selected shouldn't silently pull
    // in an unrelated picture (and everything ITS group might contain)
    // the user never selected. Cross-reference REMAPPING (GroupItem::
    // child_ids_ / IBaseItem::attachedToUid_, from original uids to
    // whatever fresh uids the eventual copies get) happens later, at
    // actual paste time (build_from_snapshots()), since the fresh uids
    // only exist then. What's stored here is a SNAPSHOT of each item's
    // state right now (snapshot_of()), not a reference to the live
    // item - see that function for what sharing the originals instead
    // used to get wrong.
    for (QGraphicsItem* item : with_related_items(selectedItems(true))) {
        if (auto* baseItem = dynamic_cast<IBaseItem*>(item)) {
            internalClipboard.append(snapshot_of(baseItem));
        }
    }
}

// Builds one item from the same QVariantMap shape manifest.json's item
// objects use (FmlArchive::write_manifest()), WITHOUT touching the scene:
// everything here is pure construction plus the transform fields, so the
// result can either be handed straight to addItem() (add_queued_items())
// or stay detached until an undo command inserts it
// (build_from_snapshots()). Returns nullptr only if the payload an item
// of that type needs is missing; an unknown type yields an ErrorItem, as
// it always did, so a file from a newer version still shows SOMETHING
// where the item was rather than silently losing it.
IBaseItem* CanvasScene::create_item_from_data(const QVariantMap& data)
{
    const QString typ = data.value("type").toString();

    QGraphicsItem* item = nullptr;
    if (typ == "model") {
        const QByteArray bytes = data.value(QStringLiteral("modelBytes")).toByteArray();
        QImage preview = data.value(QStringLiteral("image")).value<QImage>();
        if (!bytes.isEmpty() && !preview.isNull()) {
            const QVariantMap extra = data.value(QStringLiteral("data")).toMap();
            const bool oldDefaultView
                = extra.value(QStringLiteral("previewVersion")).toInt()
                      < ModelItem::kPreviewVersion
                  && std::abs(extra.value(QStringLiteral("yaw"), 25).toDouble() - 25) < 0.001
                  && std::abs(extra.value(QStringLiteral("pitch"), -15).toDouble() + 15) < 0.001
                  && std::abs(extra.value(QStringLiteral("distance"), 450).toDouble() - 450) < 0.001;
            bool rebuiltPreview = false;
            if (oldDefaultView) {
                const QImage corrected = render_model_preview(bytes);
                if (!corrected.isNull()) {
                    preview = corrected;
                    rebuiltPreview = true;
                }
            }
            auto* model = new ModelItem(preview, bytes,
                                        data.value(QStringLiteral("filename")).toString());
            model->apply_extra_save_data(extra);
            if (!rebuiltPreview) {
                model->set_encoded_source(
                    data.value(QStringLiteral("encodedBytes")).toByteArray(),
                    data.value(QStringLiteral("encodedFormat")).toString());
            }
            item = model;
        }
    } else if (typ == "pixmap") {
        const QVariant imageVariant = data.value("image");
        if (imageVariant.isValid()) {
            const auto image = imageVariant.value<QImage>();
            const QString filename = data.value("filename").toString();
            auto* pixmapItem = new PixmapItem(image, filename);
            pixmapItem->set_render_preview(
                data.value(QStringLiteral("renderPreview")).value<QImage>());

            // Present for a picture loaded from a .fml, where the
            // encoded bytes are known to be exactly what `image` was
            // decoded from (FmlArchive::load()), and for one carried
            // through the internal clipboard (snapshot_of()).
            pixmapItem->set_encoded_source(
                data.value(QStringLiteral("encodedBytes")).toByteArray(),
                data.value(QStringLiteral("encodedFormat")).toString());

            // Present for a freshly imported file instead, where the
            // bytes are the file's own and only usable if they are
            // already in the storage format - the item decides, since
            // that depends on a setting and on the image itself. See
            // PixmapItem::adopt_import_source().
            pixmapItem->adopt_import_source(
                data.value(QStringLiteral("sourceBytes")).toByteArray(),
                data.value(QStringLiteral("sourceFormat")).toString());

            // "crop" and "attached_to" -
            // see PixmapItem::apply_extra_save_data() (moveitem.h).
            const QVariant extraData = data.value("data");
            if (extraData.isValid()) {
                pixmapItem->apply_extra_save_data(extraData.toMap());
                pixmapItem->setOpacity(
                    extraData.toMap().value(QStringLiteral("opacity"), 1.0)
                        .toReal());
            }
            item = pixmapItem;
        }
    } else if (typ == "gif") {
        const QVariant gifVariant = data.value("gifBytes");
        if (gifVariant.isValid()) {
            const QByteArray gifBytes = gifVariant.toByteArray();
            const QString filename = data.value("filename").toString();
            auto* gifItem = new GifItem(gifBytes, filename);

            // "crop"/"attached_to" (via the PixmapItem base call inside
            // GifItem::apply_extra_save_data()) plus GIF-specific
            // "speed" - all live under the same "data" extra-map.
            const QVariant extraData = data.value("data");
            if (extraData.isValid()) {
                gifItem->apply_extra_save_data(extraData.toMap());
                gifItem->setOpacity(
                    extraData.toMap().value(QStringLiteral("opacity"), 1.0)
                        .toReal());
            }
            item = gifItem;
        }
    } else if (typ == "text") {
        const QVariantMap extraMap = data.value("data").toMap();
        QString text = extraMap.value("text").toString();
        if (text.isEmpty()) {
            text = "Text";
        }
        auto* textItem = new TextItem();
        textItem->setPlainText(text);
        // Rich text ("html") and note fill ("fill_color") override the
        // plain-text fallback when present.
        textItem->apply_extra_save_data(extraMap);
        item = textItem;
    } else if (typ == "group") {
        auto* groupItem = new GroupItem();
        // child_ids/fill_color/rect size - see GroupItem::
        // apply_extra_save_data() (moveitem.h). Membership resolves
        // lazily against the scene on first actual use, not here - other
        // members may not exist yet at this point in the load (no
        // ordering guarantee between a group and its children in
        // manifest.json's flat item list, and none either in the order a
        // snapshot list happens to be in).
        groupItem->apply_extra_save_data(data.value("data").toMap());
        item = groupItem;
    } else {
        FLOG_WARN(Ch::Scene, "Encountered item of unknown type: {}", typ);
        item = new ErrorItem(QString("Item of unknown type: %1").arg(typ));
    }

    auto* baseItem = dynamic_cast<IBaseItem*>(item);
    if (!baseItem) {
        delete item;
        return nullptr;
    }

    // Restore identity when loading a saved file (see
    // docs/fml_format_design.md 5.1/9). Absent for an item that must get
    // a fresh identity instead (paste, legacy .fml) - it already has the
    // uid its constructor generated.
    const QUuid uid = data.value("id").toUuid();
    if (!uid.isNull()) {
        baseItem->set_uid(uid);
    }

    item->setPos(data.value("x", 0.0).toReal(), data.value("y", 0.0).toReal());
    item->setZValue(data.value("z", 0.0).toReal());
    // These are QGraphicsItem's own setters rather than
    // BaseItemMixin::set_scale()/set_rotation(), which would fight the
    // anchor-preserving repositioning those do - the saved x/y above is
    // already the final position. That also means set_scale()'s refusal
    // of a non-positive scale does not apply here, hence the guard:
    // FmlArchive::sanitize_item_transforms() normally keeps such a value
    // from reaching this function at all, but nothing in the signature
    // says so, and a zero scale is unrecoverable by hand once applied.
    const qreal scale = data.value("scale", 1.0).toReal();
    item->setScale(scale > 0 ? scale : 1.0);
    item->setRotation(data.value("rotation", 0.0).toReal());
    if (data.value("flip", 1).toInt() == -1) {
        baseItem->do_flip(false, {});
    }

    return baseItem;
}

// The inverse of create_item_from_data(), and the whole point of the
// internal clipboard holding these instead of the live items it used to
// share ownership of: a snapshot is the item's state AT COPY TIME.
// Sharing the originals meant create_copy() ran at PASTE time, so
// rotating the original 45 degrees between Ctrl+C and Ctrl+V pasted it
// rotated. It also kept QGraphicsItems (and their QPixmaps) in a static
// container outliving QApplication; a QVariantMap of QImage/QByteArray
// has no such problem.
//
// Same field names as manifest.json so create_item_from_data() serves
// both, but the payload stays live data rather than an archive path: the
// QImage itself for a picture (plus its encoded bytes when it has them,
// so a paste does not re-encode), the GIF stream for a GifItem.
QVariantMap CanvasScene::snapshot_of(IBaseItem* baseItem)
{
    auto* item = dynamic_cast<QGraphicsItem*>(baseItem);
    if (!item) {
        return {};
    }

    QVariantMap data;
    data[QStringLiteral("type")] = QString::fromStdString(
        baseItem->get_type());
    data[QStringLiteral("id")] = baseItem->uid();
    data[QStringLiteral("x")] = item->pos().x();
    data[QStringLiteral("y")] = item->pos().y();
    data[QStringLiteral("z")] = item->zValue();
    data[QStringLiteral("scale")] = item->scale();
    data[QStringLiteral("rotation")] = item->rotation();
    data[QStringLiteral("flip")] = (baseItem->flip() == -1) ? -1 : 1;
    data[QStringLiteral("data")] = baseItem->get_extra_save_data();

    // GifItem before PixmapItem: it IS one, so the picture branch would
    // match it too and flatten the animation to its current frame - the
    // same ordering FmlArchive::save() needs for the same reason.
    if (auto* model = dynamic_cast<ModelItem*>(baseItem)) {
        data[QStringLiteral("modelBytes")] = model->model_bytes();
        data[QStringLiteral("image")] = model->pixmap().toImage();
        data[QStringLiteral("filename")] = model->filename();
        const QByteArray encoded = model->encoded_source();
        if (!encoded.isEmpty()) {
            data[QStringLiteral("encodedBytes")] = encoded;
            data[QStringLiteral("encodedFormat")]
                = model->encoded_source_format();
        }
    } else if (auto* gifItem = dynamic_cast<GifItem*>(baseItem)) {
        data[QStringLiteral("gifBytes")] = gifItem->gif_bytes();
        data[QStringLiteral("filename")] = gifItem->filename();
    } else if (auto* pixmapItem = dynamic_cast<PixmapItem*>(baseItem)) {
        data[QStringLiteral("image")] = pixmapItem->pixmap().toImage();
        data[QStringLiteral("filename")] = pixmapItem->filename();
        const QByteArray encoded = pixmapItem->encoded_source();
        if (!encoded.isEmpty()) {
            data[QStringLiteral("encodedBytes")] = encoded;
            data[QStringLiteral("encodedFormat")]
                = pixmapItem->encoded_source_format();
        }
    }

    return data;
}

// Rebuilds a batch of snapshots as fresh, detached items. Each one gets
// the uid its constructor generated rather than the recorded one (the
// originals are still on the canvas under those uids), so every
// cross-reference between them has to be re-pointed at the new identities
// - see remap_cross_references().
QList<IBaseItem*> CanvasScene::build_from_snapshots(
    const QList<QVariantMap>& snapshots)
{
    QList<IBaseItem*> copies;
    QHash<QUuid, QUuid> oldToNewUid;
    copies.reserve(snapshots.size());
    for (const QVariantMap& snapshot : snapshots) {
        QVariantMap data = snapshot;
        const QUuid originalUid = data.take(QStringLiteral("id")).toUuid();
        IBaseItem* copy = create_item_from_data(data);
        if (!copy) {
            continue;
        }
        oldToNewUid.insert(originalUid, copy->uid());
        copies.append(copy);
    }
    remap_cross_references(copies, oldToNewUid);
    return copies;
}

QList<IBaseItem*> CanvasScene::clone_with_remap(
    const QList<std::shared_ptr<IBaseItem>>& sources)
{
    // create_copy() is a shallow per-item field copy - the caller has
    // already expanded `sources` to include every group descendant and
    // attached item, so all of them get cloned here too, but each
    // clone's cross-references (GroupItem::child_ids_, IBaseItem::
    // attachedToUid_) still point at the ORIGINAL uids until remapped
    // below. Without this, a cloned group would look empty (its
    // child_ids_ still names the ORIGINALS, which are still on the
    // canvas at their old spot, not part of this clone batch), and a
    // cloned attached copy would stay silently attached to the ORIGINAL
    // anchor instead of its own freshly-cloned one.
    QList<IBaseItem*> copies;
    QHash<QUuid, QUuid> oldToNewUid;
    copies.reserve(sources.size());
    for (const std::shared_ptr<IBaseItem>& item : sources) {
        IBaseItem* copy = item->create_copy();
        oldToNewUid.insert(item->uid(), copy->uid());
        copies.append(copy);
    }
    remap_cross_references(copies, oldToNewUid);
    return copies;
}

void CanvasScene::remap_cross_references(const QList<IBaseItem*>& copies,
                                         const QHash<QUuid, QUuid>& oldToNewUid)
{
    for (IBaseItem* copy : copies) {
        if (auto* group = dynamic_cast<GroupItem*>(copy)) {
            QList<QUuid> remapped;
            for (const QUuid& oldChildUid : group->child_ids()) {
                auto it = oldToNewUid.find(oldChildUid);
                if (it != oldToNewUid.end()) {
                    remapped.append(it.value());
                }
                // else: that member wasn't part of THIS clone operation
                // (shouldn't normally happen given how both callers
                // already pull in every descendant - but drop it rather
                // than pointing at the ORIGINAL, un-cloned member if it
                // somehow still does).
            }
            group->set_child_ids(remapped);
        }
        if (!copy->attached_to_uid().isNull()) {
            auto it = oldToNewUid.find(copy->attached_to_uid());
            // Anchor wasn't part of this clone (a lone attached item
            // cloned without its anchor selected) - land it unattached
            // rather than staying silently pinned to the ORIGINAL.
            copy->set_attached_to(it != oldToNewUid.end() ? it.value()
                                                          : QUuid());
        }
    }
}

void CanvasScene::paste_from_internal_clipboard(QPointF position)
{
    const QList<IBaseItem*> copies = build_from_snapshots(internalClipboard);
    undoStack_->push(new InsertItemsCommand(this, copies, position));
}

void CanvasScene::duplicate_selection()
{
    // Same deep expansion as copy (group descendants, attached items,
    // recursively - see with_related_items()'s own comment), but sourced
    // straight from the live selection instead of internal_clipboard, so
    // this never disturbs whatever the user separately Ctrl+C'd.
    QList<std::shared_ptr<IBaseItem>> sources;
    for (QGraphicsItem* item : with_related_items(selectedItems(true))) {
        if (auto* baseItem = dynamic_cast<IBaseItem*>(item)) {
            sources.append(baseItem->acquire_shared());
        }
    }
    if (sources.isEmpty()) {
        return;
    }

    const QList<IBaseItem*> copies = clone_with_remap(sources);

    // A copy still sits at its original's exact position (create_copy()
    // doesn't offset it) - InsertItemsCommand::redo() only recenters
    // items on `position` when one is given, computed as item->pos() +
    // position - bounds.center(); passing the ORIGINAL bounding center
    // plus a small offset (rather than paste's cursor position) shifts
    // every copy by exactly that offset from where it started, reading
    // as "duplicated right next to the original" instead of "pasted
    // here".
    QList<QGraphicsItem*> copyGraphicsItems;
    for (IBaseItem* copy : copies) {
        copyGraphicsItems.append(dynamic_cast<QGraphicsItem*>(copy));
    }
    const QRectF bounds = itemsBoundingRect(false, copyGraphicsItems);
    // Scene units are real image pixels here, not screen pixels - a flat
    // offset (e.g. 24) is imperceptible next to a typical multi-hundred-
    // or thousand-pixel-wide picture, and way too much for something
    // tiny. Scale with the duplicated selection's own size instead (15%
    // of its average dimension), clamped to stay visible either way.
    const qreal offset = std::clamp((bounds.width() + bounds.height()) * 0.15,
                                    40.0,
                                    400.0);
    const QPointF position = bounds.center() + QPointF(offset, offset);

    undoStack_->push(new InsertItemsCommand(this, copies, position));
}

void CanvasScene::raise_to_top()
{
    cancel_active_modes();
    const QList<QGraphicsItem*> items = selectedItems(true);
    if (items.isEmpty()) {
        // *min_element() on an empty range dereferences end() - UB, not a
        // graceful no-op. The "active_when_selection" action group
        // normally keeps this unreachable with nothing selected, but
        // that is a UI-level guard, not a real one (see
        // widgets/recent_files_view.h's own sizeHint(), unguarded and
        // confirmed to actually crash this way).
        return;
    }
    // The LOWEST item in the selection is the one that has to clear the
    // current top, so the whole selection keeps its internal order.
    const auto lowest = std::ranges::min_element(items,
                                                 {},
                                                 [](const QGraphicsItem* i) {
                                                     return i->zValue();
                                                 });
    const qreal delta = maxZ_ + zStep_ - (*lowest)->zValue();
    FLOG_DEBUG(Ch::Scene, "Raise to top, delta: {}", delta);
    push_z_shift(items, delta, QObject::tr("Raise to top"));
}

void CanvasScene::push_z_shift(const QList<QGraphicsItem*>& items,
                               qreal delta,
                               const QString& text)
{
    QList<qreal> newZValues;
    newZValues.reserve(items.size());
    for (const QGraphicsItem* item : items) {
        newZValues.append(item->zValue() + delta);
    }
    undoStack_->push(new ChangeZOrderCommand(items, newZValues, text));
}

void CanvasScene::raise_selection_to_front() const
{
    QSet<QGraphicsItem*> seen;
    QList<QGraphicsItem*> ordered;
    std::function<void(QGraphicsItem*)> appendCluster =
        [&](QGraphicsItem* item) {
            if (seen.contains(item)) {
                return;
            }
            seen.insert(item);
            ordered.append(item);
            if (auto* group = dynamic_cast<GroupItem*>(item)) {
                QList<QGraphicsItem*> children = group->resolve_children();
                std::ranges::sort(children,

                                  [](QGraphicsItem* a, QGraphicsItem* b) {
                                      return a->zValue() < b->zValue();
                                  });
                for (QGraphicsItem* child : children) {
                    appendCluster(child);
                }
            }
        };

    const QList<QGraphicsItem*> initialSelected = selectedItems(true);
    QList<QGraphicsItem*> roots = with_attached_items(initialSelected);
    for (QGraphicsItem* item : initialSelected) {
        if (dynamic_cast<GroupItem*>(item)) {
            continue;
        }
        auto* baseItem = dynamic_cast<IBaseItem*>(item);
        if (!baseItem) {
            continue;
        }
        if (GroupItem* owner = find_owning_group(baseItem->uid())) {
            roots.append(owner);
        }
    }
    std::ranges::sort(roots,

                      [](QGraphicsItem* a, QGraphicsItem* b) {
                          return a->zValue() < b->zValue();
                      });
    for (QGraphicsItem* root : roots) {
        appendCluster(root);
    }

    if (ordered.isEmpty()) {
        return;
    }

    qreal z = maxZ_ + zStep_;
    for (QGraphicsItem* item : ordered) {
        if (auto* baseItem = dynamic_cast<IBaseItem*>(item)) {
            baseItem->set_z_value(z);
            z += zStep_;
        }
    }
}

void CanvasScene::lower_to_bottom()
{
    cancel_active_modes();
    const QList<QGraphicsItem*> items = selectedItems(true);
    if (items.isEmpty()) {
        // Same reason as raise_to_top()'s own guard above.
        return;
    }
    // Mirror image of raise_to_top(): the HIGHEST item in the selection
    // is the one that has to clear the current bottom.
    const auto highest = std::ranges::max_element(items,
                                                  {},
                                                  [](const QGraphicsItem* i) {
                                                      return i->zValue();
                                                  });
    const qreal delta = minZ_ - zStep_ - (*highest)->zValue();
    FLOG_DEBUG(Ch::Scene, "Lower to bottom, delta: {}", delta);
    push_z_shift(items, delta, QObject::tr("Lower to bottom"));
}

void CanvasScene::group_selection()
{
    const QList<QGraphicsItem*> selected = selectedItems(true);
    if (selected.size() < 2) {
        return;
    }

    // If exactly one of the selected items is already a group, and every
    // other selected item is a loose (not-yet-grouped) item, "Group"
    // should just fold those loose items into the existing group instead
    // of wrapping everything (group included) in a brand new outer group
    // - a redundant extra nesting level for a case that isn't actually
    // nesting anything new. Selecting 2+ groups together (or a group
    // plus an item that's already a member of a DIFFERENT group) still
    // falls through to the generic wrap-in-a-new-group path below -
    // that's exactly how a group-of-groups gets created.
    GroupItem* existingGroup = nullptr;
    int groupCount = 0;
    QList<QGraphicsItem*> loose;
    bool looseAlreadyGrouped = false;
    for (QGraphicsItem* item : selected) {
        if (auto* group = dynamic_cast<GroupItem*>(item)) {
            existingGroup = group;
            ++groupCount;
        } else {
            loose.append(item);
            auto* baseItem = dynamic_cast<IBaseItem*>(item);
            if (baseItem && find_owning_group(baseItem->uid())) {
                looseAlreadyGrouped = true;
            }
        }
    }

    if (groupCount == 1 && !loose.isEmpty() && !looseAlreadyGrouped) {
        undoStack_->push(new AddToGroupCommand(this, existingGroup, loose));
        return;
    }

    QList<QUuid> ids;
    for (QGraphicsItem* item : selected) {
        auto* baseItem = dynamic_cast<IBaseItem*>(item);
        if (!baseItem) {
            continue;
        }
        // A selection can contain a group and any of its descendants.
        // The descendant is already included through that group, even
        // when several nesting levels separate them.
        bool coveredBySelectedAncestor = false;
        for (GroupItem* owner : owning_group_chain(baseItem->uid())) {
            if (selected.contains(owner)) {
                coveredBySelectedAncestor = true;
                break;
            }
        }
        if (coveredBySelectedAncestor) {
            continue;
        }
        ids.append(baseItem->uid());
    }
    if (ids.size() < 2) {
        return;
    }

    QList<QGraphicsItem*> members = selected;
    for (int i = 0; i < ids.size(); ++i) {
        auto* picture = dynamic_cast<PixmapItem*>(find_by_uid(ids[i]));
        if (!picture) {
            continue;
        }
        for (QGraphicsItem* attachedItem : find_attached_items(picture->uid())) {
            auto* attachedBase = dynamic_cast<IBaseItem*>(attachedItem);
            if (attachedBase && !ids.contains(attachedBase->uid())) {
                ids.append(attachedBase->uid());
            }
            if (!members.contains(attachedItem)) {
                members.append(attachedItem);
            }
        }
    }

    // GroupItem::compute_padding(), not a local calculation -
    // fit_to_contain_children() (moveitem.h) uses the exact same formula
    // for every later refit, and both need to agree or the group would
    // visibly jump in size the first time it re-fits after creation.
    const QRectF bounds = itemsBoundingRect(false, members);
    const qreal padding = GroupItem::compute_padding(bounds);
    const QRectF padded = bounds.adjusted(-padding, -padding, padding, padding);

    auto* group = new GroupItem();
    group->setPos(padded.topLeft());
    group->set_local_rect(QRectF(0, 0, padded.width(), padded.height()));
    group->set_child_ids(ids);

    undoStack_->push(new GroupCommand(this, group, members));
}

void CanvasScene::ungroup_selection()
{
    QList<QGraphicsItem*> selected = selectedItems(true);
    if (selected.size() != 1) {
        return;
    }

    auto* baseItem = dynamic_cast<IBaseItem*>(selected.first());
    if (!baseItem) {
        return;
    }

    // Ownership (leaving whatever outer group this item is a member of,
    // if any) takes priority over dissolving - a nested subgroup that's
    // itself a member of an outer group should just LEAVE that outer
    // group and stay intact as a group, the exact same logic as
    // ungrouping a single element: a plain member leaving
    // its group doesn't get dissolved either, it just stops being a
    // member. Only a TOP-LEVEL group (no owner) actually dissolves via
    // UngroupCommand.
    if (GroupItem* owner = find_owning_group(baseItem->uid())) {
        undoStack_->push(new RemoveFromGroupCommand(owner, baseItem->uid()));
        return;
    }

    if (auto* group = dynamic_cast<GroupItem*>(selected.first())) {
        undoStack_->push(new UngroupCommand(this, group));
    }
}

GroupItem* CanvasScene::find_drop_target_group(
    const QPointF& scenePos, const QSet<GroupItem*>& excluded) const
{
    // Topmost by z wins if scenePos lands somewhere multiple groups'
    // areas overlap (e.g. a subgroup nested inside an outer group that
    // also contains that point) - a subgroup always has higher z than
    // its own outer parent (the group-behind-its-members invariant), so
    // this naturally prefers the subgroup there without needing to
    // reason about area/nesting explicitly.
    GroupItem* target = nullptr; // NOLINT(misc-const-correctness)
    qreal targetZ = 0;
    for (QGraphicsItem* other : items()) {
        auto* group = dynamic_cast<GroupItem*>(other);
        if (!group || !group->drag_drop_enabled() || group->locked()) {
            continue;
        }
        if (excluded.contains(group)) {
            continue;
        }
        const QRectF groupSceneRect = group->mapRectToScene(
            group->bounding_rect_unselected());
        if (!groupSceneRect.contains(scenePos)) {
            continue;
        }
        if (!target || group->zValue() > targetZ) {
            target = group;
            targetZ = group->zValue();
        }
    }
    return target;
}

QSet<GroupItem*> CanvasScene::forbidden_drop_targets(
    const QList<QGraphicsItem*>& draggedItems)
{
    QSet<GroupItem*> forbidden;
    for (QGraphicsItem* item : draggedItems) {
        auto* group = dynamic_cast<GroupItem*>(item);
        if (!group) {
            continue;
        }
        // selection_action_items() is `this` + every descendant,
        // recursively (moveitem.h) - exactly the subtree that would
        // become a cycle if offered back as a drop target.
        for (QGraphicsItem* nested : group->selection_action_items()) {
            if (auto* nestedGroup = dynamic_cast<GroupItem*>(nested)) {
                forbidden.insert(nestedGroup);
            }
        }
    }
    return forbidden;
}

void CanvasScene::clear_drop_target_highlight()
{
    if (highlightedGroup_) {
        highlightedGroup_->set_highlighted(false);
        highlightedGroup_ = nullptr;
    }
}

void CanvasScene::maybe_add_dropped_items_to_group(
    const QList<QGraphicsItem*>& movedItems, const QPointF& cursorScenePos)
{
    // ANY item is a candidate, whether loose, already a member of some
    // other group (see the transfer branch below), or a GroupItem
    // itself - dragging a whole subgroup onto another group nests it
    // the same way "select both + Ctrl+G" would
    const QList<QGraphicsItem*>& candidates = movedItems;
    if (candidates.isEmpty()) {
        return;
    }

    // One target for the whole drag, chosen by the CURSOR alone - not
    // per item. forbidden_drop_targets(): never offer a dragged group
    // itself, or one of its own descendants, as its own target - that
    // would be a membership cycle.
    GroupItem* target = find_drop_target_group(cursorScenePos,
                                               forbidden_drop_targets(
                                                   candidates));
    if (!target) {
        return;
    }

    // Loose (ungrouped) candidates all get batched into one
    // AddToGroupCommand, same as before. A candidate that's ALREADY a
    // member of some OTHER group (e.g. it was dropped into the outer
    // group earlier, and is now being dragged further, INTO one of the
    // outer's own subgroups that has drag_drop_enabled() on) gets
    // TRANSFERRED instead - remove from its old group, add to the new
    // one, bundled as one undo step. Already being a member of the TARGET itself is a no-op -
    // dropping it back where it already lives shouldn't push a command.
    QList<QGraphicsItem*> toAdd;
    bool changed = false;
    for (QGraphicsItem* item : candidates) {
        auto* baseItem = dynamic_cast<IBaseItem*>(item);
        if (!baseItem) {
            continue;
        }
        GroupItem* currentOwner = find_owning_group(baseItem->uid());
        if (currentOwner == target) {
            continue;
        }
        if (currentOwner) {
            undoStack_->beginMacro(tr("Move to group"));
            undoStack_->push(
                new RemoveFromGroupCommand(currentOwner, baseItem->uid()));
            // reselectOnUndo=false: this whole call is itself already
            // nested inside the drag's own undo macro
            // (CanvasScene::mouseReleaseEvent) - forcing a
            // group+item selection here would just get immediately
            // overwritten by whatever ran before it in that macro's
            // undo anyway, and is exactly the bug where everything lit up
            // like a rubber-band.
            undoStack_->push(new AddToGroupCommand(this, target, {item}, false));
            undoStack_->endMacro();
            changed = true;
        } else {
            toAdd.append(item);
        }
    }
    if (!toAdd.isEmpty()) {
        undoStack_->push(new AddToGroupCommand(this, target, toAdd, false));
        changed = true;
    }

    // Whatever just got added/transferred should visually land on top -
    // same reasoning as raise_selection_to_front() elsewhere.
    if (changed) {
        raise_group_cluster_to_front(target);
    }
}

void CanvasScene::add_to_group(QGraphicsItem* item, GroupItem* target)
{
    auto* base = dynamic_cast<IBaseItem*>(item);
    if (!base || !target || item == target) {
        return;
    }
    // Attached items don't take a group
    // membership independently of their anchor - CanvasScene::
    // attach_item_to() is what keeps that invariant, this call is only
    // for a plain grouped/loose item or a nested subgroup.
    if (!base->attached_to_uid().isNull()) {
        return;
    }
    // Same cycle guard as the canvas drag-drop path - dragging a group
    // onto itself or one of its own descendants would nest it inside its
    // own subtree. forbidden_drop_targets() is a no-op set for a
    // non-group item, so this is safe to call unconditionally.
    if (forbidden_drop_targets({item}).contains(target)) {
        return;
    }

    GroupItem* currentOwner = find_owning_group(base->uid());
    if (currentOwner == target) {
        return; // already a member here
    }

    if (currentOwner) {
        undoStack_->beginMacro(tr("Move to group"));
        undoStack_->push(new RemoveFromGroupCommand(currentOwner, base->uid()));
        undoStack_->push(new AddToGroupCommand(this, target, {item}, false));
        undoStack_->endMacro();
    } else {
        undoStack_->push(new AddToGroupCommand(this, target, {item}, false));
    }
    raise_group_cluster_to_front(target);
}

void CanvasScene::raise_group_cluster_to_front(GroupItem* group) const
{
    // with_attached_items(): a note attached to one of the group's
    // pictures isn't itself a group child (attachment is a uid
    // reference, not membership), so selection_action_items() alone
    // misses it - without this it stayed behind at whatever z
    // AddToGroupCommand::redo() had just bumped it to while the picture
    // itself got raised way above it here, visibly landing the note
    // under the picture it's supposed to be pinned to.
    QList<QGraphicsItem*> cluster = with_attached_items(
        group->selection_action_items());
    std::ranges::sort(cluster,

                      [](QGraphicsItem* a, QGraphicsItem* b) {
                          return a->zValue() < b->zValue();
                      });
    qreal z = maxZ_ + zStep_;
    for (QGraphicsItem* item : cluster) {
        if (auto* baseItem = dynamic_cast<IBaseItem*>(item)) {
            baseItem->set_z_value(z);
            z += zStep_;
        }
    }
}

void CanvasScene::normalize_width_or_height(const QString& mode)
{
    cancel_active_modes();
    QList<qreal> values;
    const QList<QGraphicsItem*> items = selectedItems(true);
    for (QGraphicsItem* item : items) {
        const QRectF rect = itemsBoundingRect(false,
                                              QList<QGraphicsItem*>{item});
        values.append(mode == "width" ? rect.width() : rect.height());
    }
    if (values.size() < 2) {
        return;
    }
    const qreal avg = std::accumulate(values.constBegin(),
                                      values.constEnd(),
                                      0.0)
                      / static_cast<qreal>(values.size());
    FLOG_DEBUG(Ch::Scene, "Calculated average {} {}", mode, avg);

    QList<qreal> scaleFactors;
    for (QGraphicsItem* item : items) {
        const QRectF rect = itemsBoundingRect(false,
                                              QList<QGraphicsItem*>{item});
        scaleFactors.append(avg
                            / (mode == "width" ? rect.width() : rect.height()));
    }

    undoStack_->push(new NormalizeItemsCommand(items, scaleFactors));
}

void CanvasScene::normalize_height()
{
    normalize_width_or_height("height");
}

void CanvasScene::normalize_width()
{
    normalize_width_or_height("width");
}

void CanvasScene::normalize_size()
{
    cancel_crop_mode();
    QList<qreal> sizes;
    const QList<QGraphicsItem*> items = selectedItems(true);
    for (QGraphicsItem* item : items) {
        const QRectF rect = itemsBoundingRect(false,
                                              QList<QGraphicsItem*>{item});
        sizes.append(rect.width() * rect.height());
    }
    if (sizes.size() < 2) {
        return;
    }
    const qreal avg = std::accumulate(sizes.constBegin(), sizes.constEnd(), 0.0)
                      / static_cast<qreal>(sizes.size());
    FLOG_DEBUG(Ch::Scene, "Calculated average size {}", avg);

    QList<qreal> scaleFactors;
    for (QGraphicsItem* item : items) {
        const QRectF rect = itemsBoundingRect(false,
                                              QList<QGraphicsItem*>{item});
        scaleFactors.append(std::sqrt(avg / (rect.width() * rect.height())));
    }

    undoStack_->push(new NormalizeItemsCommand(items, scaleFactors));
}

QList<QGraphicsItem*> CanvasScene::arrange_targets()
{
    // See the declaration (canvasscene.h) for the full reasoning.
    QList<QGraphicsItem*> candidates = selectedItems(true);

    // Whose direct members are we arranging? nullptr = the scene's own
    // top level. Set to a group when exactly that group is selected, so
    // "arrange" then means "lay out what's inside it" - the one case
    // where reaching INTO a group is what the user asked for.
    const GroupItem* expectedOwner = nullptr;

    if (candidates.size() == 1) {
        if (auto* group = dynamic_cast<GroupItem*>(candidates.first())) {
            expectedOwner = group;
            candidates = group->resolve_children();
        }
    } else if (candidates.isEmpty()) {
        for (QGraphicsItem* item : items()) {
            if (item_add_by_user(item)) {
                candidates.append(item);
            }
        }
    }

    QList<QGraphicsItem*> targets;
    for (QGraphicsItem* item : candidates) {
        auto* base = dynamic_cast<IBaseItem*>(item);
        if (!base) {
            continue;
        }
        if (!base->attached_to_uid().isNull()) {
            continue; // a note/picture pinned to another picture
        }
        // Exactly one level, never deeper: a DIRECT member of whatever
        // we're arranging passes; anything owned by something else does
        // not. With expectedOwner == nullptr that's "top-level only"; with
        // a selected group it's "that group's own members only", so a
        // nested sub-group travels as one block (it passes - its owner IS
        // the selected group) while the sub-group's own contents do not
        // (their owner is the sub-group).
        if (find_owning_group(base->uid()) != expectedOwner) {
            continue;
        }
        targets.append(item);
    }
    return targets;
}

void CanvasScene::arrange_default()
{
    const QString mode = SettingsHandler::arrange_default();
    if (mode == QLatin1String("horizontal")) {
        arrange(false);
    } else if (mode == QLatin1String("vertical")) {
        arrange(true);
    } else if (mode == QLatin1String("square")) {
        arrange_square();
    } else { // "optimal"
        arrange_optimal();
    }
}
// ============================================================================
// Rectangle Packer для arrange_optimal
// ============================================================================

class RectPacker
{
public:
    struct Size
    {
        int width;
        int height;
    };

    struct Position
    {
        int x = 0;
        int y = 0;
    };

    struct Shelf
    {
        int x = 0;
        int y = 0;
        int maxHeight = 0;
    };

    struct FreeRect
    {
        int x, y, width, height;
    };

    static QList<Position> pack(const QList<Size>& sizes,
                                int maxWidth,
                                int maxHeight,
                                int& outWidth,
                                int& outHeight)
    {
        QList<Position> positions;
        QList<FreeRect> freeRects;
        freeRects.append(
            {.x = 0, .y = 0, .width = maxWidth, .height = maxHeight});

        for (const auto& size : sizes) {
            Position pos;
            if (!pack_rect(size.width, size.height, freeRects, pos)) {
                return {}; // Packing impossible
            }
            positions.append(pos);
        }

        // Calculate bounding box
        outWidth = 0;
        outHeight = 0;
        for (int i = 0; i < positions.size(); ++i) {
            outWidth = std::max(outWidth, positions[i].x + sizes[i].width);
            outHeight = std::max(outHeight, positions[i].y + sizes[i].height);
        }

        return positions;
    }

private:
    static bool pack_rect(int width,
                          int height,
                          QList<FreeRect>& freeRects,
                          Position& pos)
    {
        // Find best free rectangle
        int bestIndex = -1;
        // qint64, not int: the container is grown until it fits (see
        // arrange_optimal()), and its side passes 46341 - where side*side
        // no longer fits in an int - as soon as the items' total area
        // passes INT_MAX, i.e. at ~259 items of 3840x2160.
        qint64 bestArea = std::numeric_limits<qint64>::max();

        for (int i = 0; i < freeRects.size(); ++i) {
            const auto& fr = freeRects[i];
            if (fr.width >= width && fr.height >= height) {
                const qint64 area = static_cast<qint64>(fr.width) * fr.height;
                if (area < bestArea) {
                    bestArea = area;
                    bestIndex = i;
                }
            }
        }

        if (bestIndex == -1) {
            return false;
        }

        const FreeRect fr = freeRects[bestIndex];
        pos.x = fr.x;
        pos.y = fr.y;

        // Split free rectangle
        if (width < fr.width) {
            freeRects.append({.x = fr.x + width,
                              .y = fr.y,
                              .width = fr.width - width,
                              .height = height});
        }
        if (height < fr.height) {
            freeRects.append({.x = fr.x,
                              .y = fr.y + height,
                              .width = fr.width,
                              .height = fr.height - height});
        }

        // Remove used free rectangle
        freeRects.removeAt(bestIndex);

        return true;
    }
};
void CanvasScene::arrange(bool vertical)
{
    cancel_active_modes();

    const QList<QGraphicsItem*> items = arrange_targets();
    if (items.size() < 2) {
        return;
    }

    const qreal gap = SettingsHandler::arrange_gap();
    // Centre of what's actually being arranged, NOT get_selection_center()
    // - that one measures the selection, which is both empty in the
    // arrange-the-whole-scene case and wrong whenever arrange_targets()
    // dropped group members that the raw selection still included.
    const QRectF targetBounds = itemsBoundingRect(false, items);
    const QPointF center = targetBounds.center();
    QList<QPointF> positions;

    // Структура для хранения прямоугольника и элемента
    struct ItemRect
    {
        QRectF rect;
        QGraphicsItem* item;
    };

    QList<ItemRect> rects;
    for (QGraphicsItem* item : items) {
        rects.append(
            {.rect = itemsBoundingRect(false, QList<QGraphicsItem*>{item}),
             .item = item});
    }

    if (vertical) {
        // Сортировка по вертикали (y)
        std::ranges::sort(rects,

                          [](const ItemRect& a, const ItemRect& b) {
                              return a.rect.topLeft().y()
                                     < b.rect.topLeft().y();
                          });

        qreal sumHeight = 0;
        for (const auto& r : rects) {
            sumHeight += r.rect.height();
        }

        qreal y = std::round(center.y() - (sumHeight / 2));
        for (const auto& rect : rects) {
            positions.append(
                QPointF(std::round(center.x() - (rect.rect.width() / 2)), y));
            y += rect.rect.height() + gap;
        }
    } else {
        // Сортировка по горизонтали (x)
        std::ranges::sort(rects,

                          [](const ItemRect& a, const ItemRect& b) {
                              return a.rect.topLeft().x()
                                     < b.rect.topLeft().x();
                          });

        qreal sumWidth = 0;
        for (const auto& r : rects) {
            sumWidth += r.rect.width();
        }

        qreal x = std::round(center.x() - (sumWidth / 2));
        for (const auto& rect : rects) {
            positions.append(
                QPointF(x, std::round(center.y() - (rect.rect.height() / 2))));
            x += rect.rect.width() + gap;
        }
    }

    // Извлекаем отсортированные элементы
    QList<QGraphicsItem*> sortedItems;
    for (const auto& r : rects) {
        sortedItems.append(r.item);
    }

    undoStack_->push(new ArrangeItemsCommand(this, sortedItems, positions));
}
void CanvasScene::arrange_optimal()
{
    cancel_active_modes();

    const QList<QGraphicsItem*> items = arrange_targets();
    if (items.size() < 2) {
        return;
    }

    const qreal gap = SettingsHandler::arrange_gap();

    // Получаем размеры элементов
    QList<RectPacker::Size> sizes;
    for (QGraphicsItem* item : items) {
        const QRectF rect = itemsBoundingRect(false,
                                              QList<QGraphicsItem*>{item});
        sizes.append(
            {.width = static_cast<int>(std::round(rect.width() + gap)),
             .height = static_cast<int>(std::round(rect.height() + gap))});
    }

    // See arrange()'s own comment for why not get_selection_center().
    const QPointF center = itemsBoundingRect(false, items).center();

    // Минимальная площадь элементов
    // qint64: as int this overflowed at ~259 items of 3840x2160 (signed
    // overflow, so formally UB), sqrt() of the wrapped negative gave NaN,
    // the cast gave INT_MIN, and INT_MIN * 1.2 stays INT_MIN - the
    // grow-until-it-fits loop below then never terminated and the UI hung.
    qint64 minArea = 0;
    for (const auto& size : sizes) {
        minArea += static_cast<qint64>(size.width) * size.height;
    }

    // Side of a square of that area, not a width - sqrt() of an area is a
    // square's side by construction, which is why pack() below gets it for
    // both of its bounds.
    int side = static_cast<int>(
        std::ceil(std::sqrt(static_cast<double>(minArea))));

    QList<RectPacker::Position> positions;
    int boundsWidth = 0;
    int boundsHeight = 0;

    // Пробуем увеличить размер контейнера пока не получится упаковать
    while (positions.isEmpty()) {
        positions
            = RectPacker::pack(sizes, side, side, boundsWidth, boundsHeight);
        if (positions.isEmpty()) {
            constexpr qreal kgrowthFactor = 1.2;
            side = static_cast<int>(std::ceil(side * kgrowthFactor));
        }
    }

    // Центрируем элементы вокруг центра выделения
    const QPointF diff(center.x() - (boundsWidth / 2.0),
                       center.y() - (boundsHeight / 2.0));

    QList<QPointF> scenePositions;
    for (const auto& pos : positions) {
        scenePositions.append(QPointF(pos.x + diff.x(), pos.y + diff.y()));
    }

    undoStack_->push(new ArrangeItemsCommand(this, items, scenePositions));
}

void CanvasScene::arrange_square()
{
    cancel_active_modes();
    qreal maxWidth = 0;
    qreal maxHeight = 0;
    const qreal gap = SettingsHandler::arrange_gap();
    const QList<QGraphicsItem*> items = sort_by_filename(arrange_targets());

    if (items.size() < 2) {
        return;
    }

    for (QGraphicsItem* item : items) {
        const QRectF rect = itemsBoundingRect(false,
                                              QList<QGraphicsItem*>{item});
        maxWidth = std::max(maxWidth, rect.width() + gap);
        maxHeight = std::max(maxHeight, rect.height() + gap);
    }

    // We want the items to center around the selection's center,
    // not (0, 0)
    const int numRows = static_cast<int>(std::ceil(std::sqrt(items.size())));
    // See arrange()'s own comment for why not get_selection_center().
    const QPointF center = itemsBoundingRect(false, items).center();
    const QPointF diff = center
                         - (numRows / 2.0) * QPointF(maxWidth, maxHeight);

    QList<QPointF> positions;
    auto it = items.constBegin();
    for (int j = 0; j < numRows && it != items.constEnd(); ++j) {
        for (int i = 0; i < numRows && it != items.constEnd(); ++i) {
            QGraphicsItem* item = *it;
            ++it;
            const QRectF rect = itemsBoundingRect(false,
                                                  QList<QGraphicsItem*>{item});
            const QPointF point((i * maxWidth)
                                    + ((maxWidth - rect.width()) / 2.0),
                                (j * maxHeight)
                                    + ((maxHeight - rect.height()) / 2.0));
            positions.append(point + diff);
        }
    }

    undoStack_->push(new ArrangeItemsCommand(this, items, positions));
}

void CanvasScene::flip_items(bool vertical)
{
    cancel_active_modes();
    // Expand any selected GroupItem into itself + every descendant
    // recursively (GroupItem::selection_action_items(), moveitem.h) -
    // same reasoning as raise_selection_to_front()/the resize-handle
    // path: FlipItemsCommand flips each item in the list independently
    // around the SAME shared anchor, so without expanding here, only
    // the group's own fill rect would flip and its members would stay
    // exactly where they were.
    QList<QGraphicsItem*> items;
    QSet<QGraphicsItem*> seen;
    for (QGraphicsItem* item : selectedItems(true)) {
        QList<QGraphicsItem*> expanded;
        if (auto* group = dynamic_cast<GroupItem*>(item)) {
            expanded = group->selection_action_items();
        } else {
            expanded = {item};
        }
        for (QGraphicsItem* member : expanded) {
            if (!seen.contains(member)) {
                seen.insert(member);
                items.append(member);
            }
        }
    }
    undoStack_->push(
        new FlipItemsCommand(items, get_selection_center(), vertical));
}

void CanvasScene::crop_items()
{
    if (cropItem_) {
        return;
    }
    if (has_single_image_selection()) {
        IBaseItem* item = dynamic_cast<IBaseItem*>(selectedItems(true).first());
        Q_ASSERT_X(item, "CanvasScene::crop_items", "item == null");
        if (item->is_image()) {
            item->enter_crop_mode();
        }
    }
}

QColor CanvasScene::sample_color_at(const QPointF& position)
{
    auto* itemAtPos = itemAt(position, views().first()->transform());
    if (itemAtPos) {
        if (auto* pixmapItem = dynamic_cast<PixmapItem*>(itemAtPos)) {
            return pixmapItem->sample_color_at(position);
        }
    }
    return {};
}

void CanvasScene::select_all_items()
{
    cancel_active_modes();
    QPainterPath path;
    path.addRect(itemsBoundingRect());
    setSelectionArea(path);
}

void CanvasScene::deselect_all_items()
{
    cancel_active_modes();
    clearSelection();
}

bool CanvasScene::has_selection() const
{
    return !(selectedItems(true).isEmpty());
}

bool CanvasScene::has_single_selection() const
{
    return selectedItems(true).size() == 1;
}

bool CanvasScene::has_multi_selection() const
{
    return selectedItems(true).size() > 1;
}

bool CanvasScene::has_single_image_selection() const
{
    if (has_single_selection()) {
        auto* item = dynamic_cast<IBaseItem*>(selectedItems(true).first());
        Q_ASSERT_X(item,
                   "CanvasScene::has_single_image_selection",
                   "item == null");
        return item->is_image();
    }
    return false;
}

bool CanvasScene::has_group_selected() const
{
    if (!has_single_selection()) {
        return false;
    }
    QGraphicsItem* item = selectedItems(true).first();
    if (dynamic_cast<GroupItem*>(item)) {
        return true;
    }
    auto* baseItem = dynamic_cast<IBaseItem*>(item);
    return baseItem && find_owning_group(baseItem->uid()) != nullptr;
}

QGraphicsItem* CanvasScene::find_by_uid(const QUuid& uid) const
{
    for (QGraphicsItem* item : items()) {
        auto* baseItem = dynamic_cast<IBaseItem*>(item);
        if (baseItem && baseItem->uid() == uid) {
            return item;
        }
    }
    return nullptr;
}

void CanvasScene::rebuild_owner_index() const
{
    ownerOf_.clear();
    for (QGraphicsItem* item : items()) {
        if (auto* group = dynamic_cast<GroupItem*>(item)) {
            for (const QUuid& childUid : group->child_ids()) {
                // Two owners for one uid is already diagnosed where it
                // can be caught at the source (GroupItem::
                // add_child_id()). Here the first group wins, which is
                // what the old linear scan did too - it returned the
                // first match in items() order.
                if (!ownerOf_.contains(childUid)) {
                    ownerOf_.insert(childUid, group);
                }
            }
        }
    }
    ownerIndexDirty_ = false;
}

GroupItem* CanvasScene::find_owning_group(const QUuid& memberUid) const
{
    if (ownerIndexDirty_) {
        rebuild_owner_index();
    }
    return ownerOf_.value(memberUid, nullptr);
}

QList<GroupItem*> CanvasScene::owning_group_chain(const QUuid& memberUid) const
{
    QList<GroupItem*> chain;
    // memberUid itself seeds the set: a group listed among its own
    // child_ids() is the shortest possible cycle.
    QSet<QUuid> seen{memberUid};
    for (GroupItem* owner = find_owning_group(memberUid); owner;
         owner = find_owning_group(owner->uid())) {
        if (seen.contains(owner->uid())) {
            FLOG_WARN(Ch::Scene,
                      "owning_group_chain(): ownership cycle at {} "
                      "uid={} - stopping the walk after {} group(s)",
                      owner->to_string(),
                      owner->uid().toString(QUuid::WithoutBraces).toStdString(),
                      chain.size());
            break;
        }
        seen.insert(owner->uid());
        chain.append(owner);
    }
    return chain;
}

QList<QGraphicsItem*> CanvasScene::find_attached_items(
    const QUuid& pictureUid) const
{
    QList<QGraphicsItem*> attached;
    for (QGraphicsItem* item : items()) {
        auto* base = dynamic_cast<IBaseItem*>(item);
        if (base && base->attached_to_uid() == pictureUid) {
            attached.append(item);
        }
    }
    return attached;
}

QList<QGraphicsItem*> CanvasScene::with_attached_items(
    const QList<QGraphicsItem*>& items) const
{
    // Expansion is now recursive (walks the whole chain via a
    // grow-while-iterating loop over `expanded` itself), not just one
    // level deep - now that a picture can be attached to another
    // picture, a chain like A -> B (attached to A) -> C (attached to B)
    // is possible, and e.g. deleting/grouping A needs to pull in C too,
    // not just its direct attachment B. `items.contains()` guards
    // against revisiting/duplicating - fine at this app's scale, same
    // style as the rest of this class.
    QList<QGraphicsItem*> expanded = items;
    for (int i = 0; i < expanded.size(); ++i) {
        auto* picture = dynamic_cast<PixmapItem*>(expanded[i]);
        if (!picture) {
            continue;
        }
        for (QGraphicsItem* attachedItem : find_attached_items(picture->uid())) {
            if (!expanded.contains(attachedItem)) {
                expanded.append(attachedItem);
            }
        }
    }
    return expanded;
}

bool CanvasScene::would_create_attach_cycle(const QUuid& itemUid,
                                            const QUuid& targetUid) const
{
    if (itemUid == targetUid) {
        return true;
    }
    QUuid cursor = targetUid;
    QSet<QUuid> seen;
    while (!cursor.isNull()) {
        if (cursor == itemUid) {
            return true;
        }
        if (seen.contains(cursor)) {
            break; // already-corrupt chain elsewhere - bail rather than spin forever
        }
        seen.insert(cursor);
        auto* base = dynamic_cast<IBaseItem*>(find_by_uid(cursor));
        cursor = base ? base->attached_to_uid() : QUuid();
    }
    return false;
}

void CanvasScene::attach_item_to(QGraphicsItem* item, const QUuid& targetUid)
{
    auto* base = dynamic_cast<IBaseItem*>(item);
    if (!base) {
        return;
    }
    auto* target = dynamic_cast<PixmapItem*>(find_by_uid(targetUid));
    if (!target) {
        return; // can only attach to a picture - see IBaseItem::attachedToUid()'s comment
    }
    if (base->attached_to_uid() == targetUid) {
        return; // already attached here
    }
    if (would_create_attach_cycle(base->uid(), targetUid)) {
        return;
    }

    GroupItem* oldGroup = find_owning_group(base->uid());
    GroupItem* newGroup = find_owning_group(targetUid);

    // Two separate commands (attach + group-transfer), same "each does
    // one job" split as the drag-drop-to-group path bundling
    // MoveItemsByCommand with AddToGroupCommand - always macro'd, even
    // when there's no group-transfer half, so the undo stack always
    // shows one "Attach" entry rather than sometimes falling back to
    // SetAttachedToCommand's own text.
    undoStack_->beginMacro(tr("Attach"));
    undoStack_->push(
        new SetAttachedToCommand(base, base->attached_to_uid(), targetUid));
    if (oldGroup != newGroup) {
        if (oldGroup) {
            undoStack_->push(new RemoveFromGroupCommand(oldGroup, base->uid()));
        }
        if (newGroup) {
            undoStack_->push(
                new AddToGroupCommand(this, newGroup, {item}, false));
        }
    }
    undoStack_->endMacro();
}

void CanvasScene::detach_item(QGraphicsItem* item)
{
    auto* base = dynamic_cast<IBaseItem*>(item);
    if (!base) {
        return;
    }
    const bool wasAttached = !base->attached_to_uid().isNull();
    GroupItem* owner = find_owning_group(base->uid());
    if (!wasAttached && !owner) {
        return; // already fully top-level
    }

    undoStack_->beginMacro(tr("Detach"));
    if (wasAttached) {
        undoStack_->push(
            new SetAttachedToCommand(base, base->attached_to_uid(), QUuid()));
    }
    if (owner) {
        undoStack_->push(new RemoveFromGroupCommand(owner, base->uid()));
    }
    undoStack_->endMacro();
}

void CanvasScene::mousePressEvent(QGraphicsSceneMouseEvent* event)
{
    if (event->button() == Qt::RightButton) {
        return;
    }

    if (event->button() == Qt::LeftButton) {
        eventStart_ = event->scenePos();
        auto* itemAtPos = itemAt(eventStart_, views().first()->transform());

        if (editItem_) {
            if (itemAtPos != editItem_) {
                editItem_->exit_edit_mode();
            } else {
                QGraphicsScene::mousePressEvent(event);
                return;
            }
        }

        if (cropItem_) {
            if (itemAtPos != cropItem_) {
                cancel_crop_mode();
            } else {
                QGraphicsScene::mousePressEvent(event);
                return;
            }
        }

        if (itemAtPos) {
            activeMode_ = ESceneMode::MoveMode;
        } else if (!items().isEmpty()) {
            activeMode_ = ESceneMode::RubberbandMode;
        }
    }

    QGraphicsScene::mousePressEvent(event);
}

void CanvasScene::mouseDoubleClickEvent(QGraphicsSceneMouseEvent* event)
{
    cancel_active_modes();
    auto* item = itemAt(event->scenePos(), views().first()->transform());
    if (item) {
        // A locked group's member has ItemIsSelectable/ItemIsMovable
        // turned OFF (see GroupItem::set_locked(), moveitem.h) so a
        // plain click falls through to the group underneath instead of
        // selecting the member directly - but a double-click is an
        // explicit "drill into this specific item" request, so force
        // those flags back on right here, before
        // selecting it (setSelected() on a non-ItemIsSelectable item is
        // a silent no-op). Left on only while the item stays selected -
        // restore_drilled_in_members() (called from on_selection_change())
        // turns them back off the moment it's deselected, so re-selecting
        // it again requires another explicit double-click.
        const bool wasLockedGroupMember = !(item->flags()
                                            & QGraphicsItem::ItemIsSelectable);
        item->setFlag(QGraphicsItem::ItemIsSelectable, true);
        item->setFlag(QGraphicsItem::ItemIsMovable, true);
        if (wasLockedGroupMember) {
            // The group underneath already grabbed the first press of
            // this double-click (the child was still non-selectable at
            // that point, so the click fell through to it - see the
            // comment above) and got itself selected. A plain
            // setSelected(true) here would only add the member on top of
            // that, leaving both selected at once instead of drilling in
            // exclusively - so clear the stale group selection first.
            clearSelection();
        }
        if (!item->isSelected()) {
            item->setSelected(true);
        }
        // This double-click was consumed just drilling past the lock -
        // it's not the usual "double-click this item" gesture, so don't
        // also fit/enter-edit-mode on it. A follow-up double-click (now
        // that the item is selectable again) behaves normally.
        if (wasLockedGroupMember) {
            if (!drilledInMembers_.contains(item)) {
                drilledInMembers_.append(item);
            }
            return;
        }
        if (dynamic_cast<IBaseItem*>(item)->is_editable()) {
            dynamic_cast<TextItem*>(item)->enter_edit_mode();
            // TODOLATER:
            QGraphicsScene::mousePressEvent(event);
        } else {
            auto* view = qobject_cast<CanvasView*>(views().first());
            view->fit_rect(itemsBoundingRect(false, QList<QGraphicsItem*>{item}),
                           item);
        }
        return;
    }

    QGraphicsScene::mouseDoubleClickEvent(event);
}

void CanvasScene::mouseMoveEvent(QGraphicsSceneMouseEvent* event)
{
    if (activeMode_ == ESceneMode::RubberbandMode) {
        if (!rubberbandItem_->scene()) {
            FLOG_DEBUG(Ch::Scene, "Activating rubberband selection");
            addItem(rubberbandItem_);
        }
        rubberbandItem_->fit(eventStart_, event->scenePos());
        setSelectionArea(rubberbandItem_->shape());
        // Re-assert on top *after* setSelectionArea: selecting an item
        // here can itself trigger ItemMixin::on_selected_change(), which
        // brings that item to front too - without this, the first image
        // touched by the drag would end up with a higher z-value than
        // the rubberband and visually cover it.
        rubberbandItem_->bring_to_front();
        auto* view = qobject_cast<CanvasView*>(views().first());
        Q_ASSERT_X(view, "CanvasScene::mouseMoveEvent", "view == null");
        view->reset_previous_transform();
    }

    if (activeMode_ == ESceneMode::MoveMode && has_selection()
        && !multiselectItem_->is_action_active()
        && !dynamic_cast<IBaseItem*>(selectedItems().first())
                ->is_action_active()) {
        const QList<QGraphicsItem*> dragged = selectedItems(true);
        GroupItem* target = find_drop_target_group(event->scenePos(),
                                                   forbidden_drop_targets(
                                                       dragged));
        if (target != highlightedGroup_) {
            clear_drop_target_highlight();
            if (target) {
                target->set_highlighted(true);
                highlightedGroup_ = target;
            }
        }
    } else {
        clear_drop_target_highlight();
    }

    QGraphicsScene::mouseMoveEvent(event);
}

void CanvasScene::mouseReleaseEvent(QGraphicsSceneMouseEvent* event)
{
    FLOG_DEBUG(Ch::Scene,
               "CanvasScene::mouseReleaseEvent activeMode_={}",
               int(activeMode_));
    if (activeMode_ == ESceneMode::RubberbandMode) {
        end_rubberband_mode();
    }
    if (activeMode_ == ESceneMode::MoveMode && has_selection()
        && !multiselectItem_->is_action_active()
        && !dynamic_cast<IBaseItem*>(selectedItems().first())
                ->is_action_active()) {
        auto delta = event->scenePos() - eventStart_;
        if (!delta.isNull()) {
            // One undo step for the whole drag, not two - a drag that
            // happens to end over a group both moves the item AND joins
            // it (maybe_add_dropped_items_to_group() below, itself
            // pushing an AddToGroupCommand/RemoveFromGroupCommand pair
            // on a transfer). Without the macro, Ctrl+Z only unwound the
            // group join and left the item wherever it was dropped
            // instead of back where the drag started.
            undoStack_->beginMacro(tr("Move"));
            undoStack_->push(
                new MoveItemsByCommand(selectedItems(), delta, true));
            maybe_add_dropped_items_to_group(selectedItems(true),
                                             event->scenePos());
            undoStack_->endMacro();
        }
    }
    // The drag (if any) is over either way - don't leave a stale
    // highlight on whatever group was last under the cursor.
    clear_drop_target_highlight();
    // Reset after the base call, not before (unlike Python's exact
    // ordering): Qt defers a ctrl+click deselect-toggle on an
    // already-selected item to this base mouseReleaseEvent call, and
    // ItemMixin::on_selected_change() needs active_mode() to still read
    // MoveMode when that fires.
    QGraphicsScene::mouseReleaseEvent(event);
    activeMode_ = ESceneMode::NoneMode;
}

QList<QGraphicsItem*> CanvasScene::selectedItems(bool userOnly) const
{
    // If user_only is set to true, only return items added by the user
    // (i.e. no multi select outlines and other UI items) - see
    // item_add_by_user().
    QList<QGraphicsItem*> items = QGraphicsScene::selectedItems();
    if (userOnly) {
        QList<QGraphicsItem*> userItems;
        for (QGraphicsItem* item : items) {
            if (item_add_by_user(item)) {
                userItems.append(item);
            }
        }
        return userItems;
    }
    return items;
}

QList<QGraphicsItem*> CanvasScene::items_by_type(const std::string& type)
{
    QList<QGraphicsItem*> itemsl;
    for (QGraphicsItem* item : items()) {
        auto* baseItem = dynamic_cast<IBaseItem*>(item);
        if (baseItem && baseItem->get_type() == type) {
            itemsl.append(item);
        }
    }
    return itemsl;
}

QList<PixmapItem*> CanvasScene::pictures()
{
    QList<PixmapItem*> found;
    for (QGraphicsItem* item : items()) {
        if (auto* picture = dynamic_cast<PixmapItem*>(item)) {
            found.append(picture);
        }
    }
    return found;
}

QList<QGraphicsItem*> CanvasScene::items_for_save()
{
    QList<QGraphicsItem*> userItems;
    for (QGraphicsItem* item : items(Qt::AscendingOrder)) {
        if (item_add_by_user(item)) {
            userItems.append(item);
        }
    }

    return userItems;
}

void CanvasScene::on_view_scale_change() const
{
    for (QGraphicsItem* item : selectedItems()) {
        if (auto* baseItem = dynamic_cast<IBaseItem*>(item)) {
            baseItem->on_view_scale_change();
        }
    }
}

QRectF CanvasScene::itemsBoundingRect(bool selectionOnly,
                                      const QList<QGraphicsItem*>& itemsIn) const
{
    auto filterUserItems =
        [](const QList<QGraphicsItem*>& itemList) -> QList<QGraphicsItem*> {
        QList<QGraphicsItem*> userItems;
        for (QGraphicsItem* item : itemList) {
            if (CanvasScene::item_add_by_user(item)) {
                userItems.append(item);
            }
        }
        return userItems;
    };

    QList<QGraphicsItem*> base;

    if (selectionOnly) {
        base = filterUserItems(selectedItems());
    } else if (!itemsIn.isEmpty()) {
        base = itemsIn;
    } else {
        base = filterUserItems(items());
    }

    if (base.isEmpty()) {
        return {0, 0, 0, 0};
    }

    QList<qreal> x;
    QList<qreal> y;

    for (QGraphicsItem* item : base) {
        const IBaseItem* baseItem = dynamic_cast<IBaseItem*>(item);
        Q_ASSERT_X(baseItem,
                   "CanvasScene::itemsBoundingRect",
                   "item is not an IBaseItem");
        const QVector<QPointF> corners = baseItem->corners_scene_coords();
        for (const QPointF& corner : corners) {
            x.append(corner.x());
            y.append(corner.y());
        }
    }

    const qreal minX = *std::min_element(x.constBegin(), x.constEnd());
    const qreal maxX = *std::max_element(x.constBegin(), x.constEnd());
    const qreal minY = *std::min_element(y.constBegin(), y.constEnd());
    const qreal maxY = *std::max_element(y.constBegin(), y.constEnd());

    return {QPointF(minX, minY), QPointF(maxX, maxY)};
}

QPointF CanvasScene::get_selection_center() const
{
    auto rect = itemsBoundingRect(true);
    return (rect.topLeft() + rect.bottomRight()) / 2;
}

void CanvasScene::on_selection_change()
{
    if (clearOngoing_) {
        return;
    }

    // Same mode guard ItemMixin::on_selected_change() (moveitem.h) uses
    // for its own (single-item, first-of-a-fresh-selection-only)
    // bring-to-front - keeps this from firing during a file load
    // restoring a saved selection (activeMode_ is NoneMode then, no mouse
    // interaction in progress) or any other non-click-driven selection
    // change, only for an actual user click (MoveMode) or rubber-band
    // sweep (RubberbandMode, so a multi-select-by-dragging ends up on
    // top too, not just ctrl+click accumulation).
    FLOG_DEBUG(Ch::Scene,
               "CanvasScene::on_selection_change() activeMode_={} "
               "selectedCount={}",
               int(activeMode_),
               selectedItems(true).size());
    if (activeMode_ == ESceneMode::MoveMode
        || activeMode_ == ESceneMode::RubberbandMode) {
        raise_selection_to_front();
    }

    if (has_multi_selection()) {
        multiselectItem_->fit_selection_area(itemsBoundingRect(true));
    }

    if (has_multi_selection() && !multiselectItem_->scene()) {
        addItem(multiselectItem_);
        multiselectItem_->bring_to_front();
    }

    if (!has_multi_selection() && multiselectItem_->scene()) {
        removeItem(multiselectItem_);
    }

    restore_drilled_in_members();
}

void CanvasScene::restore_drilled_in_members()
{
    for (int i = static_cast<int>(drilledInMembers_.size()) - 1; i >= 0; --i) {
        QGraphicsItem* item = drilledInMembers_[i];
        if (item->isSelected()) {
            continue;
        }
        auto* baseItem = dynamic_cast<IBaseItem*>(item);
        const GroupItem* owner = baseItem ? find_owning_group(baseItem->uid())
                                          : nullptr;
        if (owner && owner->locked()) {
            item->setFlag(QGraphicsItem::ItemIsSelectable, false);
            item->setFlag(QGraphicsItem::ItemIsMovable, false);
        }
        drilledInMembers_.removeAt(i);
    }
}

void CanvasScene::on_change()
{
    // Ignore events while clearing the scene since the
    // multiselect item will get cleared, too
    if (clearOngoing_) {
        return;
    }

    if (multiselectItem_->scene() && !multiselectItem_->is_action_active()) {
        multiselectItem_->fit_selection_area(itemsBoundingRect(true));
    }

    // Auto-fit: grows OR shrinks every group's fill to
    // tightly contain its members - e.g. one was just dragged outside
    // it (grows), or back in after having been outside (shrinks back
    // down). Same live-during-drag hook as multiselect's own refit
    // above; fit_to_contain_children() itself is a no-op once a group
    // already fits, so this is cheap on the (common) frame where nothing
    // changed.
    for (QGraphicsItem* item : items()) {
        if (auto* group = dynamic_cast<GroupItem*>(item)) {
            group->fit_to_contain_children();
        }
    }
}

void CanvasScene::add_item_later(const QVariantMap& itemdata, bool selected)
{
    const QMutexLocker locker(&itemsToAddMutex_);
    itemsToAdd_.push({itemdata, selected});
}

QList<IBaseItem*> CanvasScene::add_queued_items()
{
    QList<IBaseItem*> addedItems;

    while (true) {
        QueuedItemData queuedData;
        {
            const QMutexLocker locker(&itemsToAddMutex_);
            if (itemsToAdd_.empty()) {
                break;
            }
            queuedData = itemsToAdd_.front();
            itemsToAdd_.pop();
        }

        const QVariantMap& data = queuedData.data;
        const bool selected = queuedData.selected;
        const QString typ = data.value("type").toString();

        IBaseItem* baseItem = create_item_from_data(data);
        auto* item = dynamic_cast<QGraphicsItem*>(baseItem);
        if (!item) {
            continue;
        }

        addItem(item);

        // Force recalculation of min/max z values - must go through
        // set_z_value() (not the raw setZValue() create_item_from_data()
        // did), since that's the only one wired to update
        // scene->max_z/minZ_ (QGraphicsItem::setZValue() isn't virtual,
        // so it can't be overridden directly).
        baseItem->set_z_value(item->zValue());

        if (selected) {
            item->setSelected(true);
            // A saved-as-selected group must NOT jump in front of its
            // own members - see GroupItem's class comment (moveitem.h)
            // on why it never bring_to_front()s.
            if (typ != "group") {
                baseItem->bring_to_front();
            }
        }

        addedItems.append(baseItem);
    }

    // Belt-and-suspenders: force every group added in this batch to
    // re-resolve its members fresh now that every item in the batch
    // exists. QGraphicsScene::changed() (which on_change()/
    // GroupItem::fit_to_contain_children() react to) is batched/
    // deferred by Qt, so nothing should have resolved children mid-loop
    // with an incomplete set already - but this costs nothing and
    // removes any doubt, given manifest.json has no ordering guarantee
    // between a group and its own children (see the "group" branch
    // above).
    for (IBaseItem* addedItem : addedItems) {
        if (auto* group = dynamic_cast<GroupItem*>(addedItem)) {
            group->invalidate_children_cache();
            // Loaded locked() state (GroupItem::apply_extra_save_data())
            // couldn't be applied to members yet - the group wasn't
            // attached to a scene at that point in the load, so
            // resolve_children() had nothing to resolve against.
            group->apply_lock_to_children();
        }
    }

    return addedItems;
}

CanvasScene::ESceneMode CanvasScene::active_mode() const
{
    return activeMode_;
}

bool CanvasScene::item_add_by_user(QGraphicsItem* item)
{
    auto* baseItem = dynamic_cast<IBaseItem*>(item);
    if (!baseItem) {
        return false;
    }
    const std::string type = baseItem->get_type();
    return type == "pixmap" || type == "model" || type == "text" || type == "gif"
           || type == "group";
}

// ============================================================================
// Legacy
// ============================================================================

void CanvasScene::copy_to_clipboard()
{
    // TODOLATER: copy selected items to clipboard
}

void CanvasScene::paste_from_clipboard()
{
    // TODOLATER: paste items from clipboard
}

void CanvasScene::set_project_settings(ProjectSettings* ps)
{
    projectSettings_ = ps;
}

void CanvasScene::cleanup_workplace() {}

QString CanvasScene::path()
{
    return projectSettings_->path();
}

void CanvasScene::set_path(const QString& path)
{
    projectSettings_->path(path);
}

QString CanvasScene::project_name()
{
    return projectSettings_->project_name();
}

void CanvasScene::set_project_name(const QString& pn)
{
    projectSettings_->project_name(pn);
}

bool CanvasScene::is_modified()
{
    return projectSettings_->modified();
}

void CanvasScene::set_modified(bool mod)
{
    projectSettings_->modified(mod);
}

bool CanvasScene::is_untitled()
{
    return projectSettings_->is_default_project_name();
}

QUuid CanvasScene::recovery_id()
{
    return projectSettings_->recovery_id();
}

void CanvasScene::settings_changed_slot()
{
    auto* settings = SettingsHandler::get_instance();
    auto colorPreset = settings->get_current_color_preset();
    selectionColor_ = colorPreset[EPresetsColorIdx::SelectionColor];
}

void CanvasScene::clipboard_changed()
{
    mainwindow_.clear_clipboard_items();
}

qint16 CanvasScene::objects_count() const
{
    // TODO: type.h header with all types (image, textline, multitextline)
    const int targetObjectType = 3;
    return static_cast<qint16>(std::count_if(items().begin(),
                                             items().end(),
                                             [](const QGraphicsItem* item) {
                                                 return item->type()
                                                        == targetObjectType;
                                             }));
}
