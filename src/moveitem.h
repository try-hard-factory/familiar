#ifndef MOVEITEM_H
#define MOVEITEM_H

#include "commands.h"
#include "core/settingshandler.h"
#include "selector.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <optional>
#include <QAbstractTextDocumentLayout>
#include <QBuffer>
#include <QClipboard>
#include <QCursor>
#include <QDesktopServices>
#include <QFileInfo>
#include <QGraphicsItem>
#include <QGraphicsSceneMouseEvent>
#include <QImageReader>
#include <QMap>
#include <QMovie>
#include <QObject>
#include <QPainter>
#include <QPair>
#include <QSet>
#include <QStyle>
#include <QStyleOptionGraphicsItem>
#include <QTextCursor>
#include <QUrl>
#include <QUuid>
#include <QVariantMap>
#include <QWheelEvent>
#include <QtGlobal>

#include "log/log.h"

namespace item_consts {

// ─── Image storage ────────────────────────────────────────────────────────
// "best" format picks PNG for anything with transparency or small enough
// that the file size hardly matters, JPEG otherwise - see
// PixmapItem::get_imgformat().
constexpr int ksmallImageSide = 500;
constexpr int kjpegQuality = 90;

// ─── Colour-gamut sampling ────────────────────────────────────────────────
// Pixels too close to transparent, white or black carry no useful hue, so
// they are skipped when building the gamut histogram.
constexpr int kgamutMinAlpha = 5;
constexpr int kgamutMaxChannel = 250;
constexpr int kgamutMinChannel = 5;

// ─── Highlight / outline ──────────────────────────────────────────────────
constexpr int kdropTargetAlpha = 100;
constexpr int khighlightAlpha = 230;
constexpr int kthinOutlineAlpha = 160;
constexpr qreal khighlightStroke = 4.0;
// Default note fill: black at low alpha, so text stays readable over it.
constexpr int knoteFillAlpha = 40;
// A group's own backdrop - near-black, fully opaque.
constexpr int kgroupFillChannel = 20;
// ErrorItem's placeholder rectangle.
constexpr int kerrorRed = 200;

// ─── Misc ─────────────────────────────────────────────────────────────────
// Below this scale a pre-downscaled cache pays off - see
// PixmapItem::downscale_factor_for()'s own comment.
constexpr qreal kdownscaleThreshold = 0.5;
constexpr qreal kdownscaleBase = 2.0;
// GIF filmstrip thumbnails.
constexpr int kframeThumbSide = 48;
// Characters of the item's own text used in its to_string() debug label.
constexpr int kdebugLabelChars = 40;
constexpr int kfullSpeedPercent = 100;

} // namespace item_consts

template<typename U, typename T>
class ItemMixin : public SelectableMixin<U, T>
{
    // Same CRTP gate as MainControlsMixin (widgets/main_controls.h) - see
    // its comment. Works here because every user constructs this through
    // U itself: PixmapItem/TextItem/GroupItem/ErrorItem, and GifItem via
    // PixmapItem's own constructor.
    explicit ItemMixin(T* parent = nullptr)
        : SelectableMixin<U, T>(parent)
    {}
    friend U;

public:
    virtual void set_pos_center(const QPointF& pos)
    {
        this->setPos(pos - this->center_scene_coords());
    }

    virtual bool has_selection_outline() const { return this->isSelected(); }

    // See MultiSelectItem::fades_with_window_focus() (selector.h): an
    // individual item's own selection outline always stays fully
    // visible, regardless of window activation/hover - only the
    // multi-select bounding box participates in that fade.
    virtual bool fades_with_window_focus() const { return false; }

    virtual bool has_selection_handles() const
    {
        auto* scene = dynamic_cast<CanvasScene*>(this->scene());
        return this->isSelected() && scene && scene->has_single_selection();
    }

    // Draw square (not round) corner markers instead of the interactive
    // scale handles - TextItem returns true while in edit mode
    // (visual cue that clicks now edit text, not resize).
    virtual bool paints_edit_mode_handles() const { return false; }

    // Edit-mode (square-handle) drag target: resize the FIELD itself
    // (width/height) instead of the uniform set_scale() the round
    // handles use. anchorRight/anchorBottom say which side must stay
    // visually fixed (true = the right/bottom edge is the anchor,
    // i.e. the left/top handle is what's being dragged) - see
    // selector.h's FieldResizeMode for how these are derived. Only
    // TextItem overrides this with a real implementation - everything
    // else never has paints_edit_mode_handles() true, so this is never
    // actually invoked for them; it only needs to exist so the CRTP call
    // in selector.h compiles for every Mixin.
    virtual void resize_field(qreal newWidth,
                              qreal newHeight,
                              bool anchorRight,
                              bool anchorBottom)
    {
        Q_UNUSED(newWidth);
        Q_UNUSED(newHeight);
        Q_UNUSED(anchorRight);
        Q_UNUSED(anchorBottom);
    }

    // Pushes the undo command for a completed FieldResizeMode drag
    // (selector.h mouseReleaseEvent()). A separate hook from
    // resize_field() itself (which only applies the live value, called
    // on every mouseMove) because the actual QUndoCommand
    // (ResizeTextFieldCommand, commands.h) takes a concrete TextItem* -
    // selector.h can't construct one directly (it's included FROM
    // moveitem.h, so TextItem is only ever an incomplete forward
    // declaration from selector.h's side); only TextItem's own override
    // does anything, same reasoning as resize_field() above.
    virtual void commit_field_resize(qreal oldWidth,
                                     qreal oldHeight,
                                     bool anchorRight,
                                     bool anchorBottom)
    {
        Q_UNUSED(oldWidth);
        Q_UNUSED(oldHeight);
        Q_UNUSED(anchorRight);
        Q_UNUSED(anchorBottom);
    }

    virtual QList<QGraphicsItem*> selection_action_items()
    {
        return QList<QGraphicsItem*>() << this;
    }


    virtual void on_selected_change(bool value)
    {
        auto* scene = dynamic_cast<CanvasScene*>(this->scene());
        Q_ASSERT(scene);
        // Only bring to front when the user directly clicked this item
        // (MoveMode). During a rubber-band drag (RubberbandMode),
        // stacked/overlapping images would otherwise get reshuffled in
        // z-order just by being swept over, which is surprising and
        // unwanted - selecting shouldn't itself change stacking order.
        if (value && scene && !scene->has_selection()
            && scene->active_mode() == CanvasScene::ESceneMode::MoveMode) {
            this->bring_to_front();
        }

        // fixed:
        // Ctrl+click excluding this item from an existing multi-selection:
        // send it behind whatever is still selected, so the remaining
        // selected images stay visually on top of the one just excluded
        // instead of it covering them.
        if (!value && scene
            && scene->active_mode() == CanvasScene::ESceneMode::MoveMode) {
            QList<QGraphicsItem*> others;
            for (QGraphicsItem* other : scene->selectedItems(true)) {
                if (other != this) {
                    others.append(other);
                }
            }
            if (!others.isEmpty()) {
                qreal minZ = others.first()->zValue();
                for (const QGraphicsItem* other : others) {
                    minZ = qMin(minZ, other->zValue());
                }
                this->set_z_value(minZ - scene->z_step());
            }
        }
    }

    void update_from_data()
    {
        // TODOLATER:
    }
};

class PixmapItem : public ItemMixin<PixmapItem, QGraphicsPixmapItem>
{
public:
    using ColorGamut = QMap<QPair<int, int>, int>;
    using CropHandleFn = QRectF (PixmapItem::*)() const;

    const QString& filename() const { return filename_; }
    void set_filename(const QString& value) { filename_ = value; }
    const QRectF& crop() const { return crop_; }

private:
    const std::string type = "pixmap"; // static constexpr
    const qreal cropHandleSize = 15;   // static constexpr
    QString filename_;
    bool isImage_{true};
    bool cropMode_ = false;
    bool grayscale_ = false;
    QPixmap grayscalePixmap_;
    mutable std::optional<ColorGamut> colorGamut_;

    // Mipmap-style cache: this picture's own pixmap, pre-downscaled once
    // with a proper area-averaging scale, for whenever it's rendered far
    // smaller than its own resolution. See paint()'s own comment for the
    // real aliasing bug this exists to fix. Keyed on both the chosen
    // power-of-two factor AND the source pixmap's cacheKey(), so any
    // pixmap replacement (setPixmap(), a grayscale toggle, a GIF frame)
    // invalidates it automatically instead of silently rendering stale
    // content.
    mutable QPixmap downscaleCache_;
    mutable qreal downscaleCacheFactor_ = 0.0;
    mutable qint64 downscaleCacheSrcKey_ = 0;
    // A small copy prepared by the file-loading worker. The GUI thread
    // uses it as the source for overview mip levels instead of reading
    // every pixel of the full image on a wheel event.
    QPixmap renderPreview_;
    qint64 renderPreviewSrcKey_ = 0;

    // The encoded bytes this picture should be STORED as, so a save does
    // not re-encode what is already encoded. Keyed on the source pixmap's
    // cacheKey(), exactly like downscaleCache_ above: a QPixmap's cache
    // key is unique to its pixel data, so any replacement - setPixmap(),
    // a grayscale toggle, a GIF frame arriving through
    // QGraphicsPixmapItem::setPixmap() directly - makes the key stop
    // matching and the cache is simply ignored. Nothing has to remember
    // to invalidate it.
    //
    // Without this, every save re-ran pixmap_to_bytes() over the DECODED
    // pixmap, so a picture stored as JPEG (which is what "best" picks for
    // anything over kSmallImageSide without an alpha channel, originally
    // a PNG included) was re-compressed on every single save->load->save
    // round. Measured on an 800x600 noise image, mean per-channel error:
    // 28.3 -> 29.6 -> 30.0 -> 30.1 -> 30.2 over five generations. Autosave
    // and the crash-recovery snapshot go through the same path, so it
    // degraded with no user action at all.
    QByteArray encodedCache_;
    QString encodedCacheFormat_;
    qint64 encodedCacheSrcKey_ = 0;

    bool isEditable_ = false;
    QRectF crop_;
    std::optional<QRectF> cropTemp_;
    std::optional<QPointF> cropModeEventStart_;
    std::optional<CropHandleFn> cropModeMove_;
    // Attach generalized from TextItem to IBaseItem - see
    // IBaseItem::attachedToUid()'s own comment (selector.h) for the
    // full picture. A GifItem attaching to
    // another picture (or having one attach to it) IS-A PixmapItem, so
    // this covers that for free.
    QUuid attachedToUid_;

public:
    PixmapItem(const QImage& image,
               const QString& filename = QString(),
               QGraphicsPixmapItem* parent = nullptr)
        : ItemMixin<PixmapItem, QGraphicsPixmapItem>(parent)
        , filename_(filename)
    {
        setPixmap(QPixmap::fromImage(image));
        reset_crop();
        FLOG_DEBUG(familiar::log::Ch::Items, "Initialized {}", to_string());
        cropMode_ = false;
        init_selectable();
        // ItemPositionChange/ItemPositionHasChanged notifications are
        // OFF by default since Qt 4.6 - needed here (like GroupItem,
        // moveitem.h) to carry along any items attached to THIS picture
        // (attachedToUid_ above) when it moves. See itemChange() below.
        this->setFlag(QGraphicsItem::ItemSendsGeometryChanges, true);
    }

    void set_render_preview(const QImage& preview)
    {
        if (preview.isNull()) {
            return;
        }
        renderPreview_ = QPixmap::fromImage(preview);
        renderPreviewSrcKey_ = pixmap().cacheKey();
    }

    bool is_image() const override { return isImage_; }

    QString to_string() const
    {
        const QSize size = pixmap().size();
        return QString("Image \"%1\" %2 x %3")
            .arg(filename_)
            .arg(size.width())
            .arg(size.height());
    }

    // TODOLATER:
    // static PixmapItem* create_from_data() {}

    QRectF crop() { return crop_; }
    void set_crop(const QRectF& crop)
    {
        FLOG_DEBUG(familiar::log::Ch::Items,
                   "Setting crop for {} to {}",
                   to_string(),
                   crop);
        this->prepareGeometryChange();
        this->crop_ = crop;
        this->update();
    }

    bool grayscale() const { return grayscale_; }
    void set_grayscale(bool value)
    {
        FLOG_DEBUG(familiar::log::Ch::Items,
                   "Setting grayscale for {} to {}",
                   to_string(),
                   value);
        grayscale_ = value;
        if (value) {
            QImage img(pixmap().size(), QImage::Format_Grayscale8);
            auto colorPreset
                = SettingsHandler::get_instance()->get_current_color_preset();
            img.fill(colorPreset[EPresetsColorIdx::CanvasColor]);
            QPainter painter(&img);
            painter.drawPixmap(0, 0, pixmap());
            painter.end();
            grayscalePixmap_ = QPixmap::fromImage(img);
        } else {
            grayscalePixmap_ = QPixmap();
        }
        update();
    }
    // TODOTALER: use standart type func
    std::string get_type() const override { return type; }

    QColor sample_color_at(const QPointF& pos)
    {
        const QPointF ipos = this->mapFromScene(pos);
        const QPixmap pm = grayscale_ ? grayscalePixmap_ : pixmap();
        const QImage img = pm.toImage();

        // Only where the user can actually SEE a pixel. Two ways this
        // gets asked about one they cannot:
        //
        // - shape() (selector.h) claims a margin of
        //   select_resize_size()/2 beyond the visible edge, plus the
        //   rotate corner areas, so itemAt() hands this item points
        //   outside crop_ - and crop_ is exactly the part that gets
        //   drawn (paint() below renders pm's crop_ rect AT crop_, so
        //   coordinates inside it map straight through). Sampling there
        //   returned the colour of a pixel the crop hides.
        // - Those same points fall outside the image itself wherever
        //   crop_ meets the pixmap border. QImage::pixelColor() answers
        //   that with an invalid colour AND a qWarning, which
        //   log/qt_bridge.cpp routes into this app's own log - once per
        //   mouse move, since the eyedropper samples on every move.
        //
        // Intersected with the image rather than trusting crop_ alone:
        // it comes back from apply_extra_save_data() with nothing
        // validating it against the pixmap, so a hand-edited .fml can
        // put it outside.
        if (!crop_.intersected(QRectF(img.rect())).contains(ipos)) {
            return {};
        }

        QColor color = img.pixelColor(static_cast<int>(ipos.x()),
                                      static_cast<int>(ipos.y()));
        if (color.alpha()) {
            return color;
        }
        return {};
    }

    QRectF bounding_rect_unselected() const override
    {
        if (cropMode_) {
            //ItemMixin<PixmapItem, QGraphicsPixmapItem>::bounding_rect_unselected();
            // NOLINTNEXTLINE(bugprone-parent-virtual-call) would recurse
            return QGraphicsPixmapItem::boundingRect();
        }

        return crop_;
    }

    QVariantMap get_extra_save_data() const override
    {
        QVariantMap data;
        data[QStringLiteral("filename")] = filename_;
        data[QStringLiteral("opacity")] = opacity();
        data[QStringLiteral("grayscale")] = grayscale_;
        data[QStringLiteral("crop")] = QVariantList{crop_.topLeft().x(),
                                                    crop_.topLeft().y(),
                                                    crop_.width(),
                                                    crop_.height()};
        if (!attachedToUid_.isNull()) {
            data[QStringLiteral("attached_to")] = attachedToUid_.toString(
                QUuid::WithoutBraces);
        }
        return data;
    }

    // Counterpart of get_extra_save_data() - covers "crop" (previously
    // parsed inline, separately, by both the "pixmap" AND "gif" branches
    // of CanvasScene::add_queued_items(); pulled out here so GifItem::
    // apply_extra_save_data() can just call this base first, same
    // pattern TextItem/GroupItem already use) and "attached_to".
    void apply_extra_save_data(const QVariantMap& data)
    {
        const QVariant cropVariant = data.value(QStringLiteral("crop"));
        if (cropVariant.isValid()) {
            const QList<QVariant> cropList = cropVariant.toList();
            if (cropList.size() == 4) {
                const QRectF stored(cropList[0].toReal(),
                                    cropList[1].toReal(),
                                    cropList[2].toReal(),
                                    cropList[3].toReal());
                // crop_ IS the item's unselected bounding rect
                // (bounding_rect_unselected() below), and the export
                // path copies exactly this rect out of the pixmap, so a
                // rect from a corrupted file is not a cosmetic problem:
                // negative extents make width()/height() negative for
                // every handle and hit-test computation, and an enormous
                // one turns the export's pixmap copy into an allocation
                // that cannot succeed.
                //
                // Nothing legitimate is narrowed by this.
                // ensure_point_within_crop_bounds() already confines
                // interactive cropping to the pixmap, so a rect that
                // needs clamping here could only have been hand-edited.
                // Normalized first so a negative-extent rect is read as
                // the region the writer presumably meant rather than
                // discarded outright.
                const QRectF usable
                    = stored.normalized().intersected(QRectF(pixmap().rect()));
                if (usable.isEmpty()) {
                    FLOG_WARN(familiar::log::Ch::Items,
                              "Crop {} for {} lies outside the image; "
                              "keeping the full image",
                              stored,
                              to_string());
                } else {
                    set_crop(usable);
                }
            }
        }
        const QString attachedTo
            = data.value(QStringLiteral("attached_to")).toString();
        if (!attachedTo.isEmpty()) {
            attachedToUid_ = QUuid::fromString(attachedTo);
        }
    }

    QUuid attached_to_uid() const override { return attachedToUid_; }
    void set_attached_to(const QUuid& uid) override { attachedToUid_ = uid; }

    // TODOLATER: not wired up to a caller yet (batch export).
    QString get_filename_for_export(const QString& imgformat) const
    {
        const QString id = uid().toString(QUuid::WithoutBraces);

        if (!filename_.isEmpty()) {
            const QString basename = QFileInfo(filename_).completeBaseName();
            return QString("%1-%2.%3").arg(id, basename, imgformat);
        }
        return QString("%1.%2").arg(id, imgformat);
    }

    // Determines the format for storing this image.
    QString get_imgformat(const QImage& img) const
    {
        QString formt = SettingsHandler::image_storage_format();

        // "original" decides only whether an IMPORTED file's own bytes
        // are kept verbatim (adopt_import_source()). An item that has no
        // such bytes - pasted, screenshotted, cropped, grayscaled - still
        // has to be encoded as something, and "best" is that rule.
        if (formt == QLatin1String("original")) {
            formt = QStringLiteral("best");
        }

        if (formt == QLatin1String("best")) {
            if (img.hasAlphaChannel()
                || (img.height() < item_consts::ksmallImageSide
                    && img.width() < item_consts::ksmallImageSide)) {
                formt = QStringLiteral("png");
            } else {
                formt = QStringLiteral("jpg");
            }
        }

        FLOG_DEBUG(familiar::log::Ch::Items,
                   "Found format {} for {}",
                   formt,
                   to_string());
        return formt;
    }

    // Everything encode() needs in order to produce this item's bytes,
    // captured as plain values. It exists so an export can read the
    // item ONCE, on the GUI thread, and do the actual (slow) encoding
    // somewhere else: QPixmap, the item's caches and SettingsHandler
    // are all touched here and none of them afterwards. See export.h.
    struct ExportSource
    {
        // The item's own stored bytes, reused verbatim when they still
        // match the current pixmap - this is the cache that keeps a
        // picture from being re-encoded generation after generation.
        // Empty when `image` has to be encoded instead.
        QByteArray encoded;
        QImage image;
        QString format;
        // Whether encoding `image` produces the bytes this item stores,
        // i.e. whether the result may be fed back into
        // set_encoded_source(). False for a grayscale or cropped
        // rendering, which is a DIFFERENT image from the stored one and
        // only the export path ever asks for.
        bool cacheable = false;
    };

    ExportSource export_source(bool applyGrayscale = false,
                               bool applyCrop = false)
    {
        const bool plain = !(applyGrayscale && grayscale_) && !applyCrop;
        if (plain && !encodedCache_.isEmpty()
            && encodedCacheSrcKey_ == pixmap().cacheKey()) {
            return {.encoded = encodedCache_,
                    .image = {},
                    .format = encodedCacheFormat_,
                    .cacheable = true};
        }

        QPixmap pm = (applyGrayscale && grayscale_) ? grayscalePixmap_
                                                    : pixmap();
        if (applyCrop) {
            pm = pm.copy(crop_.toRect());
        }

        // Raster-backed, so this is a refcounted shallow copy, not a
        // pixel-by-pixel conversion (measured: 0.0-0.1us at 3/20/48
        // Mpx). The buffer it shares stays alive for as long as the
        // QImage does, which is what makes the result safe to hand to
        // another thread even if the item's pixmap is replaced - a GIF
        // frame tick - or the item itself is deleted meanwhile.
        const QImage img = pm.toImage();
        return {.encoded = {},
                .image = img,
                .format = get_imgformat(img),
                .cacheable = plain};
    }

    // Pure: no item state, no QPixmap, no settings. This is the half an
    // exporter is allowed to run off the GUI thread.
    static std::pair<QByteArray, QString> encode(const ExportSource& source)
    {
        if (!source.encoded.isEmpty()) {
            return {source.encoded, source.format};
        }

        QByteArray barray;
        QBuffer buffer(&barray);
        buffer.open(QIODevice::WriteOnly);
        source.image.save(&buffer,
                          source.format.toUpper().toUtf8().constData(),
                          item_consts::kjpegQuality);
        return {barray, source.format};
    }

    std::pair<QByteArray, QString> pixmap_to_bytes(bool applyGrayscale = false,
                                                   bool applyCrop = false)
    {
        const ExportSource source = export_source(applyGrayscale, applyCrop);
        auto [bytes, imgformat] = encode(source);
        if (source.cacheable) {
            set_encoded_source(bytes, imgformat);
        }
        return {bytes, imgformat};
    }

    // The cached bytes for the CURRENT pixmap, or empty if there are
    // none (never encoded, or the pixmap has been replaced since). Lets
    // a snapshot carry them along - see CanvasScene::snapshot_of(), so
    // copy/paste does not quietly re-encode a picture either.
    QByteArray encoded_source() const
    {
        return encodedCacheSrcKey_ == pixmap().cacheKey() ? encodedCache_
                                                          : QByteArray();
    }

    QString encoded_source_format() const
    {
        return encodedCacheSrcKey_ == pixmap().cacheKey() ? encodedCacheFormat_
                                                          : QString();
    }

    // For whoever already holds the exact bytes this item's pixmap was
    // decoded from - FmlArchive::load() has them straight out of the zip
    // entry, extension included - so the next save stores them verbatim
    // instead of running them through the encoder a second time.
    void set_encoded_source(const QByteArray& bytes, const QString& format)
    {
        if (bytes.isEmpty() || format.isEmpty()) {
            return;
        }
        encodedCache_ = bytes;
        encodedCacheFormat_ = format;
        encodedCacheSrcKey_ = pixmap().cacheKey();
    }

    // Same idea as set_encoded_source() above, for a freshly imported
    // file whose own bytes the importer still holds
    // (ImageImportSession::run(), fileio.cpp) - except that those bytes
    // are in whatever format the file happened to be, not a format this
    // app chose. Adopted only when it IS the format get_imgformat()
    // would pick anyway, so the very first save stops re-compressing a
    // JPEG import into another JPEG: generation loss before the user
    // edited anything, and autosave alone was enough to trigger it (see
    // encodedCache_ for the measured error).
    //
    // A mismatch deliberately falls through to a re-encode. The format
    // Items/image_storage_format asks for is also a size decision -
    // "best" stores a photo as JPEG on purpose - and preferring the
    // source over it would quietly put a 50 MB PNG in the archive of
    // someone who chose otherwise.
    //
    // Unless that someone asked for exactly this: "original" keeps the
    // file's own bytes whatever they are. The size decision is then the
    // user's, and in exchange nothing is ever re-compressed. It is the
    // only setting under which a format this app cannot pick at all -
    // WebP, say - survives a save, and the only one under which
    // importing a PureRef project that is mostly PNG does not silently
    // turn it into JPEG.
    void adopt_import_source(const QByteArray& bytes, const QString& format)
    {
        if (bytes.isEmpty() || format.isEmpty()) {
            return;
        }
        // Lossless by construction: every caller withholds these bytes
        // as soon as they stop describing the pixels in pixmap() (EXIF
        // rotation, a downscale, a RAW decode), so there is nothing to
        // compare here - they ARE this picture, in the format it
        // arrived in.
        if (SettingsHandler::image_storage_format()
            == QLatin1String("original")) {
            set_encoded_source(bytes, format);
            return;
        }
        // pixmap().toImage() is the same (refcounted, non-converting)
        // view of the pixels the save path's own export_source() asks
        // get_imgformat() about, so this answer matches the one the save
        // would have reached.
        const QString stored = get_imgformat(pixmap().toImage());
        if (format != stored) {
            FLOG_DEBUG(familiar::log::Ch::Items,
                       "Not keeping the {} source of {}: it is stored as {}",
                       format,
                       to_string(),
                       stored);
            return;
        }
        set_encoded_source(bytes, format);
    }

    void setPixmap(const QPixmap& pixmap)
    {
        QGraphicsPixmapItem::setPixmap(pixmap);
        this->reset_crop();
    }

    void pixmap_from_bytes(const QByteArray& bytes)
    {
        QPixmap pixmap;
        pixmap.loadFromData(bytes);
        this->setPixmap(pixmap);
    }

    // set_image function
    bool is_editable() override { return isEditable_; }


    IBaseItem* create_copy() override
    {
        auto* item = new PixmapItem(QImage(), filename_);
        item->setPixmap(pixmap());
        item->setPos(pos());
        item->setZValue(zValue());
        item->setScale(scale());
        item->setRotation(rotation());
        item->setOpacity(opacity());
        item->set_grayscale(grayscale_);
        if (flip() == -1) {
            item->do_flip(false, {});
        }
        item->set_crop(crop_);
        // The copy's pixmap is the same refcounted QPixmap, so it carries
        // the same cacheKey() and the cached bytes stay valid for it.
        if (encodedCacheSrcKey_ == pixmap().cacheKey()) {
            item->set_encoded_source(encodedCache_, encodedCacheFormat_);
        }
        // Copied AS-IS (still pointing at the ORIGINAL anchor's uid) -
        // CanvasScene::paste_from_internal_clipboard() remaps this to
        // the anchor's own copy afterward, or clears it if the anchor
        // wasn't part of this copy - see its own comment.
        item->attachedToUid_ = attachedToUid_;
        return item;
    }

    // The histogram itself, as a plain function of an image. Split out
    // of color_gamut() so GamutPainterThread can run it off the GUI
    // thread: QPixmap may only be touched on the GUI thread, so the
    // caller hands over an image taken there (gamut_source_image()),
    // and nothing in here reaches back into the item or its cache.
    //
    // "cancelled" is polled once per sampled column; when it answers
    // true the walk stops and the partial result is discarded by
    // returning an empty gamut.
    static ColorGamut color_gamut_from_image(
        const QImage& img,
        const std::function<bool()>& cancelled = {})
    {
        ColorGamut gamut;
        // Don't evaluate every pixel for larger images:
        const int step = std::max(1, std::max(img.width(), img.height()) / 1000);
        FLOG_DEBUG(familiar::log::Ch::Items,
                   "Calculating color gamut, considering every {}. row/column",
                   step);

        for (int i = 0; i < img.width(); i += step) {
            if (cancelled && cancelled()) {
                FLOG_DEBUG(familiar::log::Ch::Items,
                           "Color gamut calculation cancelled");
                return {};
            }
            for (int j = 0; j < img.height(); j += step) {
                const QColor rgb = img.pixelColor(i, j);
                const int r = rgb.red();
                const int g = rgb.green();
                const int b = rgb.blue();
                if (rgb.alpha() > item_consts::kgamutMinAlpha
                    && std::min({r, g, b}) < item_consts::kgamutMaxChannel
                    && std::max({r, g, b}) > item_consts::kgamutMinChannel) {
                    // Only consider pixels that aren't close to
                    // transparent, white or black
                    gamut[qMakePair(rgb.hue(), rgb.saturation())]++;
                }
            }
        }

        FLOG_DEBUG(familiar::log::Ch::Items,
                   "Got {} color gamut values",
                   gamut.size());
        return gamut;
    }

    // GUI thread only - QPixmap::toImage().
    QImage gamut_source_image() const { return pixmap().toImage(); }

    // The lazy cache below has no synchronisation of its own, so every
    // one of these three is GUI-thread-only as well.
    bool has_color_gamut() const { return colorGamut_.has_value(); }
    // By value: ColorGamut is a QMap, so a copy is a refcount bump, and
    // handing the optional back whole saves every caller a guard.
    std::optional<ColorGamut> cached_color_gamut() const { return colorGamut_; }
    void cache_color_gamut(ColorGamut gamut) const
    {
        colorGamut_ = std::move(gamut);
    }

    const ColorGamut& color_gamut() const
    {
        if (!colorGamut_) {
            FLOG_DEBUG(familiar::log::Ch::Items,
                       "Calculating color gamut for {}",
                       to_string());
            colorGamut_ = color_gamut_from_image(pixmap().toImage());
        }
        return *colorGamut_;
    }

    void copy_to_clipboard(QClipboard* clipboard)
    {
        clipboard->setPixmap(this->pixmap());
    }

    void reset_crop()
    {
        crop_ = QRectF(0,
                       0,
                       this->pixmap().size().width(),
                       this->pixmap().size().height());
    }

    qreal crop_handle_size() const
    {
        return this->fixed_length_for_viewport(cropHandleSize);
    }

    QRectF crop_handle_topleft() const
    {
        if (!cropTemp_) {
            return {};
        }
        const QPointF topLeft = cropTemp_->topLeft();
        return {topLeft.x(),
                topLeft.y(),
                crop_handle_size(),
                crop_handle_size()};
    }

    QRectF crop_handle_bottomleft() const
    {
        if (!cropTemp_) {
            return {};
        }
        const QPointF bottomLeft = cropTemp_->bottomLeft();
        return {bottomLeft.x(),
                bottomLeft.y() - crop_handle_size(),
                crop_handle_size(),
                crop_handle_size()};
    }

    QRectF crop_handle_bottomright() const
    {
        if (!cropTemp_) {
            return {};
        }
        const QPointF bottomRight = cropTemp_->bottomRight();
        return {bottomRight.x() - crop_handle_size(),
                bottomRight.y() - crop_handle_size(),
                crop_handle_size(),
                crop_handle_size()};
    }

    QRectF crop_handle_topright() const
    {
        if (!cropTemp_) {
            return {};
        }
        const QPointF topRight = cropTemp_->topRight();
        return {topRight.x() - crop_handle_size(),
                topRight.y(),
                crop_handle_size(),
                crop_handle_size()};
    }

    static QList<CropHandleFn> crop_handles()
    {
        return {&PixmapItem::crop_handle_topleft,
                &PixmapItem::crop_handle_bottomleft,
                &PixmapItem::crop_handle_bottomright,
                &PixmapItem::crop_handle_topright};
    }

    QRectF crop_edge_top() const
    {
        if (!cropTemp_) {
            return {};
        }
        const QPointF topLeft = cropTemp_->topLeft();
        return {topLeft.x() + crop_handle_size(),
                topLeft.y(),
                cropTemp_->width() - (2 * crop_handle_size()),
                crop_handle_size()};
    }

    QRectF crop_edge_left() const
    {
        if (!cropTemp_) {
            return {};
        }
        const QPointF topLeft = cropTemp_->topLeft();
        return {topLeft.x(),
                topLeft.y() + crop_handle_size(),
                crop_handle_size(),
                cropTemp_->height() - (2 * crop_handle_size())};
    }

    QRectF crop_edge_bottom() const
    {
        if (!cropTemp_) {
            return {};
        }
        const QPointF bottomLeft = cropTemp_->bottomLeft();
        return {bottomLeft.x() + crop_handle_size(),
                bottomLeft.y() - crop_handle_size(),
                cropTemp_->width() - (2 * crop_handle_size()),
                crop_handle_size()};
    }

    QRectF crop_edge_right() const
    {
        if (!cropTemp_) {
            return {};
        }
        const QPointF topRight = cropTemp_->topRight();
        return {topRight.x() - crop_handle_size(),
                topRight.y() + crop_handle_size(),
                crop_handle_size(),
                cropTemp_->height() - (2 * crop_handle_size())};
    }

    // Function to return all crop edge functions as a tuple
    static QList<CropHandleFn> crop_edges()
    {
        return {&PixmapItem::crop_edge_top,
                &PixmapItem::crop_edge_left,
                &PixmapItem::crop_edge_bottom,
                &PixmapItem::crop_edge_right};
    }

    Qt::CursorShape get_crop_handle_cursor(CropHandleFn handle)
    {
        const bool isTopleftOrBottomright
            = (handle == &PixmapItem::crop_handle_topleft
               || handle == &PixmapItem::crop_handle_bottomright);
        return get_diag_cursor(isTopleftOrBottomright);
    }

    Qt::CursorShape get_crop_edge_cursor(CropHandleFn edge)
    {
        const bool topOrBottom = (edge == &PixmapItem::crop_edge_top
                                  || edge == &PixmapItem::crop_edge_bottom);

        const bool sideways = (45 < rotation() && rotation() < 135)
                              || (225 < rotation() && rotation() < 315);

        return (topOrBottom == sideways) ? Qt::SizeHorCursor
                                         : Qt::SizeVerCursor;
    }

    // Returns the point, or the nearest point within the pixmap.
    QPointF ensure_point_within_crop_bounds(const QPointF& point,
                                            CropHandleFn handle) const
    {
        if (!cropTemp_) {
            return point;
        }
        QPointF topleft;
        QPointF bottomright;
        const QSize pixmapSize = pixmap().size();

        if (handle == &PixmapItem::crop_handle_topleft) {
            topleft = QPointF(0, 0);
            bottomright = cropTemp_->bottomRight();
        } else if (handle == &PixmapItem::crop_handle_bottomleft) {
            topleft = QPointF(0, cropTemp_->top());
            bottomright = QPointF(cropTemp_->right(), pixmapSize.height());
        } else if (handle == &PixmapItem::crop_handle_bottomright) {
            topleft = cropTemp_->topLeft();
            bottomright = QPointF(pixmapSize.width(), pixmapSize.height());
        } else if (handle == &PixmapItem::crop_handle_topright) {
            topleft = QPointF(cropTemp_->left(), 0);
            bottomright = QPointF(pixmapSize.width(), cropTemp_->bottom());
        } else if (handle == &PixmapItem::crop_edge_top) {
            topleft = QPointF(0, 0);
            bottomright = QPointF(pixmapSize.width(), cropTemp_->bottom());
        } else if (handle == &PixmapItem::crop_edge_bottom) {
            topleft = QPointF(0, cropTemp_->top());
            bottomright = QPointF(pixmapSize.width(), pixmapSize.height());
        } else if (handle == &PixmapItem::crop_edge_left) {
            topleft = QPointF(0, 0);
            bottomright = QPointF(cropTemp_->right(), pixmapSize.height());
        } else if (handle == &PixmapItem::crop_edge_right) {
            topleft = QPointF(cropTemp_->left(), 0);
            bottomright = QPointF(pixmapSize.width(), pixmapSize.height());
        }

        QPointF result = point;
        result.setX(
            std::min(bottomright.x(), std::max(topleft.x(), result.x())));
        result.setY(
            std::min(bottomright.y(), std::max(topleft.y(), result.y())));
        return result;
    }

    static void draw_crop_rect(QPainter& painter, const QRectF& rect)
    {
        QPen pen(Qt::white);
        pen.setWidth(2);
        pen.setCosmetic(true);
        painter.setPen(pen);
        painter.drawRect(rect);
        pen.setColor(Qt::black);
        pen.setStyle(Qt::DotLine);
        painter.setPen(pen);
        painter.drawRect(rect);
    }

    // Whether paint() below may keep a pre-downscaled copy of this
    // item's pixmap around (see downscaleCache_). True for an ordinary
    // still picture; GifItem overrides it to false - that one replaces
    // its whole pixmap on every animation frame, so the cache could
    // never be reused across frames and would just mean a full
    // area-averaged rescale per frame instead of a one-off.
    virtual bool caches_downscaled_render() const { return true; }

    // Largest power-of-two fraction that is still >= `scale`, or 1.0 for
    // "don't bother". Power-of-two (rather than exactly the displayed
    // size) so that ordinary zooming/panning keeps hitting the same
    // cached copy instead of rebuilding it every frame; >= `scale` so
    // the cached copy is never SMALLER than what's actually shown (which
    // would mean upscaling a downscaled copy - visibly soft).
    //
    // Only kicks in below 0.5: at exactly 2x downscale bilinear already
    // samples the right 2x2 source area, so there's nothing to fix, and
    // the cache would just cost memory.
    static qreal downscale_factor_for(qreal scale)
    {
        if (!(scale > 0.0) || scale >= item_consts::kdownscaleThreshold) {
            return 1.0;
        }
        return std::min(1.0,
                        std::pow(item_consts::kdownscaleBase,
                                 std::ceil(std::log2(scale))));
    }

    // Rebuilds downscaleCache_ if needed; returns false if paint()
    // should just draw `pm` directly at full resolution.
    bool ensure_downscale_cache(const QPixmap& pm, qreal scale) const
    {
        if (pm.isNull() || !caches_downscaled_render()) {
            return false;
        }
        const qreal factor = downscale_factor_for(scale);
        if (factor >= 1.0) {
            return false;
        }
        if (downscaleCache_.isNull() || downscaleCacheFactor_ != factor
            || downscaleCacheSrcKey_ != pm.cacheKey()) {
            const QSize target = (QSizeF(pm.size()) * factor).toSize();
            if (target.isEmpty()) {
                return false;
            }
            // Qt::SmoothTransformation on a whole QPixmap/QImage is a
            // real area-averaging rescale (every source pixel
            // contributes), unlike QPainter's SmoothPixmapTransform
            // render hint - see paint()'s own comment.
            const QPixmap& source = renderPreviewSrcKey_ == pm.cacheKey()
                                            && renderPreview_.width() >= target.width()
                                            && renderPreview_.height() >= target.height()
                                        ? renderPreview_
                                        : pm;
            downscaleCache_ = source.size() == target
                                  ? source
                                  : source.scaled(target,
                                                  Qt::IgnoreAspectRatio,
                                                  Qt::SmoothTransformation);
            downscaleCacheFactor_ = factor;
            downscaleCacheSrcKey_ = pm.cacheKey();
        }
        return !downscaleCache_.isNull();
    }

    void paint(QPainter* painter,
               const QStyleOptionGraphicsItem* option,
               QWidget* widget) override
    {
        if (std::abs(painter->combinedTransform().m11()) < 2) {
            painter->setRenderHint(QPainter::RenderHint::SmoothPixmapTransform);
        }
        if (cropMode_ && cropTemp_) {
            // TODOLATER:
            // paint_debug(painter, option, widget);

            // Darken image outside of cropped area
            painter->drawPixmap(0, 0, pixmap());
            QPainterPath path;
            path.addRect(cropTemp_.value());
            QColor color(0, 0, 0);
            color.setAlpha(item_consts::kdropTargetAlpha);
            painter->setBrush(QBrush(color));
            painter->setPen(Qt::NoPen);
            painter->drawPath(path);
            painter->setBrush(Qt::NoBrush);

            // Draw crop handles
            for (auto handle : crop_handles()) {
                draw_crop_rect(*painter, (this->*handle)());
            }

            draw_crop_rect(*painter, *cropTemp_);
        } else {
            const QPixmap& pm = grayscale_ ? grayscalePixmap_ : pixmap();
            // Real bug this fixes: a big photo (a 6048x4024 RAW import,
            // but any large image counts) shown on the board at a few
            // hundred pixels wide came out visibly grainy/shimmering.
            // Not a decoding problem - QPainter's SmoothPixmapTransform
            // render hint is BILINEAR: it averages 2x2 source pixels per
            // output pixel, which is exactly right down to 2x downscale
            // and increasingly wrong past that. At ~30x downscale it
            // samples ~4 of the ~900 source pixels each output pixel
            // should represent, so which 4 it happens to land on is
            // essentially arbitrary - that's the "graininess", plain
            // aliasing. A 1280px web JPEG only downscales 3-4x, which is
            // why this never showed up before RAW imports.
            //
            // So: do the big reduction ONCE, properly (area-averaged,
            // every source pixel contributing - ensure_downscale_cache()
            // above), cache it, and let the painter do only the small
            // leftover step, which is the range bilinear is actually
            // good at.
            const QTransform t = painter->combinedTransform();
            const qreal renderScale = std::max(std::hypot(t.m11(), t.m12()),
                                               std::hypot(t.m21(), t.m22()));
            if (ensure_downscale_cache(pm, renderScale)) {
                // Source rect expressed in the CACHE's own (smaller)
                // pixel coordinates - derived from its real dimensions
                // rather than the requested factor, since scaled()'s own
                // rounding can differ by a pixel.
                const qreal fx = downscaleCache_.width() / qreal(pm.width());
                const qreal fy = downscaleCache_.height() / qreal(pm.height());
                painter->drawPixmap(crop_,
                                    downscaleCache_,
                                    QRectF(crop_.x() * fx,
                                           crop_.y() * fy,
                                           crop_.width() * fx,
                                           crop_.height() * fy));
            } else {
                painter->drawPixmap(crop_, pm, crop_);
            }
            paint_selectable(painter, option, widget);

            // Attached-picture indicator (current) - exact
            // same block as TextItem::paint()'s own attached-note
            // indicator (moveitem.h), just keyed off THIS picture's own
            // attachedToUid_ instead of a note's. While the anchor this
            // picture is attached to is selected, outline this picture
            // too, so it reads as "belongs to that picture" even though
            // it isn't part of the selection itself.
            if (!attachedToUid_.isNull()) {
                if (auto* scene = dynamic_cast<CanvasScene*>(this->scene())) {
                    if (const QGraphicsItem* anchor = scene->find_by_uid(
                            attachedToUid_);
                        anchor && anchor->isSelected()) {
                        auto colorPreset = SettingsHandler::get_instance()
                                               ->get_current_color_preset();
                        QColor highlightColor
                            = colorPreset[EPresetsColorIdx::SelectionColor];
                        highlightColor.setAlpha(item_consts::khighlightAlpha);
                        painter->save();
                        QPen highlightPen(highlightColor);
                        highlightPen.setWidthF(1.0);
                        highlightPen.setCosmetic(true);
                        painter->setPen(highlightPen);
                        painter->setBrush(Qt::NoBrush);
                        painter->drawRect(this->bounding_rect_unselected());
                        painter->restore();
                    }
                }
            }
        }
    }

    void enter_crop_mode() override
    {
        FLOG_DEBUG(familiar::log::Ch::Items,
                   "Entering crop mode on {}",
                   to_string());
        this->prepareGeometryChange();
        cropMode_ = true;
        cropTemp_ = crop();
        cropModeMove_ = std::nullopt;
        cropModeEventStart_ = std::nullopt;
        this->grabKeyboard();
        this->update();
        auto* scene = dynamic_cast<CanvasScene*>(this->scene());
        scene->set_crop_item(this);
    }

    void exit_crop_mode(bool confirm)
    {
        FLOG_DEBUG(familiar::log::Ch::Items,
                   "Exiting crop mode with {} on {}",
                   confirm,
                   to_string());
        // Copied out right after the check instead of being read twice:
        // the crop() call in between is opaque to the optional-access
        // check, which then treats the second read as unchecked again.
        if (confirm && cropTemp_) {
            const QRectF pending = *cropTemp_;
            if (crop() != pending) {
                auto* scene = dynamic_cast<CanvasScene*>(this->scene());
                // TODOLATER: interface
                scene->undo_stack()->push(new CropItemCommand(this, pending));
            }
        }

        this->prepareGeometryChange();
        cropMode_ = false;
        cropTemp_ = std::nullopt;
        cropModeMove_ = std::nullopt;
        cropModeEventStart_ = std::nullopt;
        this->ungrabKeyboard();
        this->update();
        auto* scene = dynamic_cast<CanvasScene*>(this->scene());
        scene->set_crop_item(nullptr);
    }

    // Attached items (a note, or picture-to-picture)
    // draw their own selection-color outline - TextItem::paint() or
    // this same class's own paint() (see its attached-picture indicator
    // block) - while THIS picture is selected, so they need repainting
    // the instant that flag flips - Qt only schedules a repaint for the
    // item whose own state actually changed, not for other items merely
    // watching it.
    void on_selected_change(bool value) override
    {
        ItemMixin<PixmapItem, QGraphicsPixmapItem>::on_selected_change(value);
        if (auto* scene = dynamic_cast<CanvasScene*>(this->scene())) {
            for (QGraphicsItem* attachedItem :
                 scene->find_attached_items(this->uid())) {
                attachedItem->update();
            }
        }
    }

    // Attached items stay exactly in place while THIS picture rotates -
    // no longer swing around with it (bug report: rotating a picture
    // used to drag its attached notes/pictures along an arc around the
    // anchor, which is unwanted now). begin/end_group_batch() still
    // needed even though nothing is applied to attached items here
    // anymore - it suppresses itemChange()'s own plain position cascade
    // (above), which would otherwise still nudge them by the anchor-
    // compensating setPos() BaseItemMixin's default set_rotation() does
    // internally.
    void set_rotation(qreal value, const QPointF& anchor) override
    {
        auto* scene = dynamic_cast<CanvasScene*>(this->scene());
        if (scene) {
            scene->begin_group_batch();
        }
        BaseItemMixin<QGraphicsPixmapItem>::set_rotation(value, anchor);
        if (scene) {
            scene->end_group_batch();
        }
    }

    // Same "stays exactly in place" treatment as set_rotation() above,
    // for a flip - BaseItemMixin::do_flip()'s default implementation
    // (selector.h) internally calls set_rotation() for a VERTICAL flip
    // (already covered by the override above) but ALSO does its own
    // final anchor-compensating setPos() unconditionally (horizontal
    // flip included), which needs its own suppression here too, or
    // attached items would still get nudged by that.
    void do_flip(bool vertical, const QPointF& anchor) override
    {
        auto* scene = dynamic_cast<CanvasScene*>(this->scene());
        if (scene) {
            scene->begin_group_batch();
        }
        BaseItemMixin<QGraphicsPixmapItem>::do_flip(vertical, anchor);
        if (scene) {
            scene->end_group_batch();
        }
    }

    // Attached items track THIS picture's POSITION as it resizes (same
    // delta the picture's own anchor-compensating setPos() below just
    // moved it by) but do NOT get bigger/smaller themselves anymore
    // (bug: resizing a picture was blowing up its attached notes/
    // pictures right along with it, by the same factor) - a plain
    // moveBy(), not a scaled set_scale() call like before. Still needs
    // its own begin/end_group_batch() (unlike relying on the plain
    // itemChange() cascade above) - resize-handle drags always run
    // inside an OUTER begin_group_batch() already (SelectableMixin::
    // mouseMoveEvent()'s ScaleMode branch, selector.h, wraps EVERY
    // handle-driven set_scale() call this way, lone item or not), which
    // would otherwise suppress itemChange()'s position cascade entirely
    // and leave attached items completely frozen in place mid-resize
    // instead of tracking along.
    void set_scale(qreal value, const QPointF& anchor) override
    {
        if (value <= 0) {
            return; // same validation BaseItemMixin::set_scale() itself does
        }
        auto* scene = dynamic_cast<CanvasScene*>(this->scene());
        const QPointF posBefore = this->pos();
        if (scene) {
            scene->begin_group_batch();
        }
        BaseItemMixin<QGraphicsPixmapItem>::set_scale(value, anchor);
        if (scene) {
            const QPointF pictureDelta = this->pos() - posBefore;
            if (!pictureDelta.isNull()) {
                for (QGraphicsItem* note :
                     scene->find_attached_items(this->uid())) {
                    if (note->isSelected()
                        && (note->flags() & QGraphicsItem::ItemIsMovable)) {
                        continue;
                    }
                    note->moveBy(pictureDelta.x(), pictureDelta.y());
                }
            }
            scene->end_group_batch();
        }
    }

protected:
    QVariant itemChange(GraphicsItemChange change,
                        const QVariant& value) override
    {
        if (change == QGraphicsItem::ItemPositionChange && this->scene()) {
            const QPointF delta = value.toPointF() - this->pos();
            if (!delta.isNull()) {
                if (auto* scene = dynamic_cast<CanvasScene*>(this->scene())) {
                    if (!scene->in_group_batch()) {
                        for (QGraphicsItem* note :
                             scene->find_attached_items(this->uid())) {
                            if (note->isSelected()
                                && (note->flags()
                                    & QGraphicsItem::ItemIsMovable)) {
                                continue;
                            }
                            note->moveBy(delta.x(), delta.y());
                        }
                    }
                }
            }
        }
        // SelectableMixin, not QGraphicsPixmapItem directly - same
        // reasoning as GroupItem::itemChange()'s own base-class call
        // (moveitem.h): SelectableMixin has its own itemChange()
        // override reacting to ItemSelectedChange, which a direct Qt
        // base class call would silently skip.
        return SelectableMixin<PixmapItem,
                               QGraphicsPixmapItem>::itemChange(change, value);
    }

    void keyPressEvent(QKeyEvent* event) override
    {
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            exit_crop_mode(true);
        } else if (event->key() == Qt::Key_Escape) {
            exit_crop_mode(false);
        } else {
            // Call the base class implementation for other keys
            QGraphicsItem::keyPressEvent(event);
        }
    }

    void hoverMoveEvent(QGraphicsSceneHoverEvent* event) override
    {
        if (!cropMode_) {
            ItemMixin<PixmapItem, QGraphicsPixmapItem>::hoverMoveEvent(event);
            return;
        }

        for (auto handle : crop_handles()) {
            if ((this->*handle)().contains(event->pos())) {
                set_cursor(get_crop_handle_cursor(handle));
                return;
            }
        }

        for (auto edge : crop_edges()) {
            if ((this->*edge)().contains(event->pos())) {
                set_cursor(get_crop_edge_cursor(edge));
                return;
            }
        }

        unset_cursor();
        // setCursor(Qt::ArrowCursor);
        // unset_cursor();
    }

    void mousePressEvent(QGraphicsSceneMouseEvent* event) override
    {
        if (!cropMode_) {
            ItemMixin<PixmapItem, QGraphicsPixmapItem>::mousePressEvent(event);
            return;
        }

        event->accept();

        for (auto handle : crop_handles()) {
            // Click into a handle?
            if ((this->*handle)().contains(event->pos())) {
                cropModeEventStart_ = event->pos();
                cropModeMove_ = handle;
                return;
            }
        }

        for (auto edge : crop_edges()) {
            // Click into an edge handle?
            if ((this->*edge)().contains(event->pos())) {
                cropModeEventStart_ = event->pos();
                cropModeMove_ = edge;
                return;
            }
        }

        // Click not in handle, end cropping mode. No cropTemp_ means
        // nothing was ever set up to confirm, so leave without applying.
        exit_crop_mode(cropTemp_ && cropTemp_->contains(event->pos()));
    }

    void mouseMoveEvent(QGraphicsSceneMouseEvent* event) override
    {
        if (cropMode_ && cropTemp_ && cropModeMove_ && cropModeEventStart_) {
            const QPointF diff = event->pos() - *cropModeEventStart_;
            const CropHandleFn move = *cropModeMove_;

            if (move == &PixmapItem::crop_handle_topleft) {
                const QPointF newPoint
                    = ensure_point_within_crop_bounds(cropTemp_->topLeft()
                                                          + diff,
                                                      move);
                cropTemp_->setTopLeft(newPoint);
            } else if (move == &PixmapItem::crop_handle_bottomleft) {
                const QPointF newPoint
                    = ensure_point_within_crop_bounds(cropTemp_->bottomLeft()
                                                          + diff,
                                                      move);
                cropTemp_->setBottomLeft(newPoint);
            } else if (move == &PixmapItem::crop_handle_bottomright) {
                const QPointF newPoint
                    = ensure_point_within_crop_bounds(cropTemp_->bottomRight()
                                                          + diff,
                                                      move);
                cropTemp_->setBottomRight(newPoint);
            } else if (move == &PixmapItem::crop_handle_topright) {
                const QPointF newPoint
                    = ensure_point_within_crop_bounds(cropTemp_->topRight()
                                                          + diff,
                                                      move);
                cropTemp_->setTopRight(newPoint);
            } else if (move == &PixmapItem::crop_edge_top) {
                const QPointF newPoint
                    = ensure_point_within_crop_bounds(cropTemp_->topLeft()
                                                          + diff,
                                                      move);
                cropTemp_->setTop(newPoint.y());
            } else if (move == &PixmapItem::crop_edge_left) {
                const QPointF newPoint
                    = ensure_point_within_crop_bounds(cropTemp_->topLeft()
                                                          + diff,
                                                      move);
                cropTemp_->setLeft(newPoint.x());
            } else if (move == &PixmapItem::crop_edge_bottom) {
                const QPointF newPoint
                    = ensure_point_within_crop_bounds(cropTemp_->bottomLeft()
                                                          + diff,
                                                      move);
                cropTemp_->setBottom(newPoint.y());
            } else if (move == &PixmapItem::crop_edge_right) {
                const QPointF newPoint
                    = ensure_point_within_crop_bounds(cropTemp_->topRight()
                                                          + diff,
                                                      move);
                cropTemp_->setRight(newPoint.x());
            }

            update();
            cropModeEventStart_ = event->pos();
            event->accept();
        } else {
            ItemMixin<PixmapItem, QGraphicsPixmapItem>::mouseMoveEvent(event);
        }
    }

    void mouseReleaseEvent(QGraphicsSceneMouseEvent* event) override
    {
        if (cropMode_) {
            cropModeMove_ = std::nullopt;
            cropModeEventStart_ = std::nullopt;
            event->accept();
        } else {
            ItemMixin<PixmapItem, QGraphicsPixmapItem>::mouseReleaseEvent(event);
        }
    }
};

// Animated GIF, playable on the canvas. Inherits
// PixmapItem rather than building on ItemMixin directly - crop/scale/
// rotate/flip/opacity/color-gamut all keep working unmodified, since to
// Qt's rendering this is still "a QGraphicsPixmapItem with a pixmap set
// on it"; only WHICH pixmap is set changes, once per animation frame.
//
// Not a QObject (QGraphicsItem/QGraphicsPixmapItem aren't either) - the
// playback engine is QMovie, a real QObject we own and connect to via a
// context-less lambda connect() (safe: movie_ is destroyed together with
// this GifItem, in ~GifItem() below, which is the only thing that could
// ever stop it emitting).
class GifItem : public PixmapItem
{
    const std::string type = "gif"; // static constexpr

public:
    explicit GifItem(const QByteArray& gifBytes,
                     const QString& filename = QString(),
                     QGraphicsPixmapItem* parent = nullptr)
        : PixmapItem(QImage(), filename, parent)
        , gifBytes_(gifBytes)
    {
        count_frames();
        init_movie(); // connects frameChanged, jumps to frame 0
        // Base PixmapItem's ctor already ran reset_crop() against the
        // empty placeholder QImage() above - redo it now that pixmap()
        // reflects the real first frame's actual size.
        reset_crop();
        movie_->start();
        FLOG_DEBUG(familiar::log::Ch::Items, "Initialized {}", to_string());
    }

    ~GifItem() override
    {
        delete movie_;
        delete gifBuffer_;
    }

    // Owns movie_/gifBuffer_ by raw pointer and deletes them above, so a
    // copy would double-delete. Already impossible - QGraphicsItem is
    // non-copyable - but the destructor above is what makes the rule of
    // five apply, so say it rather than leave it implied.
    GifItem(const GifItem&) = delete;
    GifItem& operator=(const GifItem&) = delete;
    GifItem(GifItem&&) = delete;
    GifItem& operator=(GifItem&&) = delete;

    std::string get_type() const override { return type; }

    // See PixmapItem::caches_downscaled_render()'s own comment: this
    // item's pixmap is replaced on every animation frame (init_movie_()'s
    // frameChanged handler below), so a pre-downscaled cache could never
    // survive to be reused - it would just turn into one full
    // area-averaged rescale per frame. Animated GIFs are also small
    // enough in practice that the aliasing this guards against isn't the
    // problem it is for a full-resolution photo.
    bool caches_downscaled_render() const override { return false; }

    QVariantMap get_extra_save_data() const override
    {
        QVariantMap data = PixmapItem::get_extra_save_data();
        data[QStringLiteral("speed")] = speed_percent();
        return data;
    }

    // Counterpart of get_extra_save_data()'s "speed" - called by
    // canvasscene.cpp after construction, same naming/shape as
    // TextItem::apply_extra_save_data(). Base call picks up "crop" and
    // "attached_to", same as the plain "pixmap" branch there.
    void apply_extra_save_data(const QVariantMap& data)
    {
        PixmapItem::apply_extra_save_data(data);
        if (data.contains(QStringLiteral("speed"))) {
            set_speed_percent(data.value(QStringLiteral("speed")).toInt());
        }
    }

    IBaseItem* create_copy() override
    {
        auto* item = new GifItem(gifBytes_, filename());
        item->setPos(pos());
        item->setZValue(zValue());
        item->setScale(scale());
        item->setRotation(rotation());
        item->setOpacity(opacity());
        if (this->flip() == -1) {
            item->do_flip(false, {});
        }
        item->set_crop(crop());
        item->set_speed_percent(speed_percent());
        // See PixmapItem::create_copy()'s own comment - remapped (or
        // cleared) later by CanvasScene::paste_from_internal_clipboard().
        item->set_attached_to(attached_to_uid());
        return item;
    }

    // Exposed so GifPlaybackToolbar can connect directly to
    // frameChanged() itself (a real QObject signal) instead of polling -
    // same rationale as exposing document() from QGraphicsTextItem.
    QMovie* movie() const { return movie_; }
    const QByteArray& gif_bytes() const { return gifBytes_; }
    // Small pre-scaled thumbnails, one per frame, for the "show all
    // frames" filmstrip - built on the first request rather than up
    // front, because building them decodes every frame of the animation
    // at full size and only GifPlaybackToolbar's filmstrip, which starts
    // hidden and opens on a button, ever asks. Measured on a 150-frame
    // 1920x1080 GIF: 1869 ms, synchronously in the constructor, which
    // meant that long a freeze per animated picture on import, on paste
    // and on every .fml load (create_item_from_data() runs on the GUI
    // thread, out of add_queued_items()).
    const QList<QPixmap>& frame_thumbnails()
    {
        if (!thumbnailsBuilt_) {
            build_thumbnails();
        }
        return frameThumbnails_;
    }
    // Whether that has happened yet. Exposed so a test can tell "not
    // built" apart from "built, and this animation has no frames".
    bool thumbnails_built() const { return thumbnailsBuilt_; }
    int frame_count() const { return frameCount_; }

    bool is_playing() const
    {
        return movie_ && movie_->state() == QMovie::Running;
    }
    // play()/pause() are the USER asking (the GIF toolbar's own button,
    // and stepping/scrubbing, which pause on purpose). The answer is
    // remembered so that resume() below - which is this app deciding
    // that something can see this animation again - never restarts an
    // animation the user deliberately stopped.
    void play()
    {
        userPaused_ = false;
        start_or_unpause();
    }
    void pause()
    {
        userPaused_ = true;
        if (movie_) {
            movie_->setPaused(true);
        }
    }

    // Stops the clock for an animation nothing can currently see - a
    // tab that is not the open one. QMovie runs off a timer on the event
    // loop and knows nothing about whether its frames reach a screen, so
    // without this a hidden tab's GIFs keep decoding a frame and
    // repainting an item for as long as the app is open.
    void suspend()
    {
        if (movie_) {
            movie_->setPaused(true);
        }
    }
    void resume()
    {
        if (!userPaused_) {
            start_or_unpause();
        }
    }
    void toggle_play_pause()
    {
        if (!movie_) {
            return;
        }
        if (is_playing()) {
            pause();
        } else {
            play();
        }
    }
    int current_frame() const
    {
        return movie_ ? movie_->currentFrameNumber() : 0;
    }
    // Pauses (stepping/scrubbing while it's still playing would just get
    // immediately overridden by the next natural tick) and jumps by
    // `delta` frames, wrapping around either end.
    void step_frame(int delta)
    {
        if (!movie_ || frameCount_ <= 0) {
            return;
        }
        pause();
        const int count = frameCount_;
        int next = (current_frame() + delta) % count;
        if (next < 0) {
            next += count;
        }
        movie_->jumpToFrame(next);
    }
    void jump_to_frame(int index)
    {
        if (!movie_ || frameCount_ <= 0) {
            return;
        }
        pause();
        movie_->jumpToFrame(qBound(0, index, frameCount_ - 1));
    }
    // QMovie's own convention: 100 = normal speed, 25 = x0.25, 200 = x2 -
    // matches the x0.25-x2 steps this app's own UI displays directly, no
    // remapping needed.
    void set_speed_percent(int percent)
    {
        if (movie_) {
            movie_->setSpeed(percent);
        }
    }
    int speed_percent() const
    {
        return movie_ ? movie_->speed() : item_consts::kfullSpeedPercent;
    }

    // An animation that is not in a scene cannot be seen by anyone, and
    // it is not simply hidden - it is in the undo stack, waiting for an
    // undo to bring it back, which is where a deleted GIF lives.
    // Suspending it would stop the clock but keep QMovie's frame cache,
    // and that cache is the expensive part: measured 1195 MB for a
    // 150-frame 1920x1080 GIF (7.97 MB per frame, never evicted). So the
    // movie goes away entirely and is rebuilt on the way back in.
    //
    // The still frame the item was showing stays in its pixmap, so an
    // item sitting in the undo stack still looks like itself.
    QVariant itemChange(GraphicsItemChange change,
                        const QVariant& value) override
    {
        if (change == QGraphicsItem::ItemSceneHasChanged) {
            if (this->scene()) {
                rebuild_movie();
            } else {
                release_movie();
            }
        }
        return PixmapItem::itemChange(change, value);
    }

private:
    // QMovie::setPaused(false) does nothing to a movie that was never
    // started, which is the state a rebuilt one is left in when it comes
    // back paused - without this, such a GIF could never be played
    // again.
    void start_or_unpause()
    {
        if (!movie_) {
            return;
        }
        if (movie_->state() == QMovie::NotRunning) {
            movie_->start();
        } else {
            movie_->setPaused(false);
        }
    }

    void release_movie()
    {
        if (!movie_) {
            return;
        }
        releasedPlaying_ = is_playing();
        releasedSpeed_ = speed_percent();
        delete movie_;
        movie_ = nullptr;
        delete gifBuffer_;
        gifBuffer_ = nullptr;
    }

    // Deliberately does NOT restore the frame it was on: reaching frame
    // N on a fresh movie means decoding every frame up to it (measured
    // 1687 ms to reach frame 100 of that same 1080p GIF), which would
    // turn undoing a delete into a multi-second freeze. A playing
    // animation starting its loop over is invisible; a paused one jumps
    // back to its first frame, which is the price.
    void rebuild_movie()
    {
        if (movie_) {
            return;
        }
        init_movie();
        movie_->setSpeed(releasedSpeed_);
        // Started either way, so that it is Paused rather than
        // NotRunning - see start_or_unpause() above.
        movie_->start();
        if (!releasedPlaying_) {
            movie_->setPaused(true);
        }
    }

    // How many frames this animation has, without decoding any of them
    // where the format allows it: QImageReader::imageCount() answered in
    // 2 ms on a 150-frame 1920x1080 GIF, against 1869 ms for the full
    // decode pass build_thumbnails() does.
    //
    // It is documented as being determined lazily for some formats, and
    // Qt's own docs note it may be unreliable before a full read, so a
    // non-answer falls back to that pass - which keeps its thumbnails,
    // since it has already paid for the decode.
    void count_frames()
    {
        QBuffer buf;
        buf.setData(gifBytes_);
        buf.open(QIODevice::ReadOnly);
        const int count = QImageReader(&buf).imageCount();
        if (count > 0) {
            frameCount_ = count;
            return;
        }
        build_thumbnails();
    }

    // Decodes every frame once via QImageReader (independent of movie_ -
    // its own read position isn't disturbed) into small thumbnails for
    // the filmstrip. QImageReader::read()/canRead() auto-advance through
    // an animated source's frames, same idiom as Qt's own animated-image
    // examples - no explicit jumpToNextImage() needed.
    void build_thumbnails()
    {
        QBuffer buf;
        buf.setData(gifBytes_);
        buf.open(QIODevice::ReadOnly);
        QImageReader reader(&buf);
        while (reader.canRead()) {
            const QImage frame = reader.read();
            if (frame.isNull()) {
                break;
            }
            frameThumbnails_.append(
                QPixmap::fromImage(frame).scaled(item_consts::kframeThumbSide,
                                                 item_consts::kframeThumbSide,
                                                 Qt::KeepAspectRatio,
                                                 Qt::SmoothTransformation));
        }
        // Set once, whatever the outcome: a stream nothing can decode
        // must not be re-attempted on every single frame_thumbnails()
        // call.
        thumbnailsBuilt_ = true;
        // This pass walked the real frames, so it overrules whatever
        // imageCount() guessed - the filmstrip and the frame count can
        // then never disagree.
        if (!frameThumbnails_.isEmpty()) {
            frameCount_ = static_cast<int>(frameThumbnails_.size());
        }
    }

    void init_movie()
    {
        gifBuffer_ = new QBuffer();
        gifBuffer_->setData(gifBytes_);
        gifBuffer_->open(QIODevice::ReadOnly);
        movie_ = new QMovie(gifBuffer_);
        movie_->setCacheMode(QMovie::CacheAll);
        // QObject::connect(), qualified: GifItem itself isn't a QObject
        // (QGraphicsItem/QGraphicsPixmapItem aren't either), so the bare
        // connect() free function - which only resolves via QObject's
        // OWN member/static lookup inside a QObject-derived class - isn't
        // in scope here. Calling the static method explicitly works
        // regardless of what class we're in, as long as the sender
        // (movie_) is a real QObject, which it is.
        QObject::connect(movie_, &QMovie::frameChanged, [this](int) {
            // QGraphicsPixmapItem::setPixmap(), NOT our own
            // PixmapItem::setPixmap() override - that one also calls
            // reset_crop(), which would wipe out any crop the user
            // applied, every single animation tick.
            this->QGraphicsPixmapItem::setPixmap(movie_->currentPixmap());
            this->update();
        });
        movie_->jumpToFrame(0);
    }

    QByteArray gifBytes_;
    QBuffer* gifBuffer_ = nullptr;
    QMovie* movie_ = nullptr;
    QList<QPixmap> frameThumbnails_;
    // Kept separately from frameThumbnails_.size() now that the
    // thumbnails are built lazily: stepping and scrubbing need the count
    // from the moment the item exists, the filmstrip does not.
    int frameCount_ = 0;
    bool thumbnailsBuilt_ = false;
    // Set by pause()/play() only, so that suspend()/resume() can leave
    // the user's own choice alone.
    bool userPaused_ = false;
    // What release_movie() has to put back - see rebuild_movie() for
    // what it deliberately does not.
    bool releasedPlaying_ = true;
    int releasedSpeed_ = item_consts::kfullSpeedPercent;
};

class TextItem : public ItemMixin<TextItem, QGraphicsTextItem>
{
    const std::string type = "text"; // static constexpr
    bool editMode_ = false;
    QString oldHtml_;

public:
    // Default note fill - the backdrop TextItem always painted, now
    // per-item and persisted.
    static QColor default_fill_color()
    {
        QColor fill(Qt::black);
        fill.setAlpha(item_consts::knoteFillAlpha);
        return fill;
    }

    TextItem(const QString& text = QString(),
             QGraphicsTextItem* parent = nullptr)
        : ItemMixin<TextItem, QGraphicsTextItem>(parent)
        , fillColor_(default_fill_color())
    {
        setPlainText(text.isEmpty() ? QStringLiteral("Text") : text);

        init_selectable();

        auto colorPreset
            = SettingsHandler::get_instance()->get_current_color_preset();
        setDefaultTextColor(colorPreset[EPresetsColorIdx::TextColor]);
        FLOG_DEBUG(familiar::log::Ch::Items, "Initialized {}", to_string());
    }

    bool is_image() const override { return false; }
    std::string get_type() const override { return type; }
    // int type() const override { return 666; }
    bool is_editable() override { return true; }

    QString to_string() const
    {
        return QString("Text \"%1\"")
            .arg(this->toPlainText().left(item_consts::kdebugLabelChars));
    }

    static TextItem* create_from_data(const QVariantMap& data = QVariantMap())
    {
        auto* item = new TextItem(data.value(QStringLiteral("text")).toString());
        item->apply_extra_save_data(data);
        return item;
    }

    QVariantMap get_extra_save_data() const override
    {
        QVariantMap data;
        // Plain text stays alongside the html: forward-compatible
        // fallback and greppable manifests (docs/fml_format_design.md).
        data[QStringLiteral("text")] = this->toPlainText();
        data[QStringLiteral("html")] = this->toHtml();
        if (fillColor_ != default_fill_color()) {
            data[QStringLiteral("fill_color")] = fillColor_.name(
                QColor::HexArgb);
        }
        // Manual field size from the edit-mode square handles
        // (resize_field()) - absent entirely for the common case (never
        // manually resized), same -1-is-auto convention as
        // document()->textWidth() itself.
        if (this->document()->textWidth() >= 0) {
            data[QStringLiteral("field_width")] = this->document()->textWidth();
        }
        if (manualHeight_ >= 0) {
            data[QStringLiteral("field_height")] = manualHeight_;
        }
        if (!attachedToUid_.isNull()) {
            data[QStringLiteral("attached_to")] = attachedToUid_.toString(
                QUuid::WithoutBraces);
        }
        return data;
    }

    // Counterpart of get_extra_save_data() minus "text" (the caller
    // decides how the initial plain text reaches the constructor).
    void apply_extra_save_data(const QVariantMap& data)
    {
        const QString html = data.value(QStringLiteral("html")).toString();
        if (!html.isEmpty()) {
            this->setHtml(html);
        }
        const QString fill = data.value(QStringLiteral("fill_color")).toString();
        if (!fill.isEmpty()) {
            const QColor c(fill);
            if (c.isValid()) {
                fillColor_ = c;
            }
        }
        if (data.contains(QStringLiteral("field_width"))) {
            this->document()->setTextWidth(
                data.value(QStringLiteral("field_width")).toReal());
        }
        if (data.contains(QStringLiteral("field_height"))) {
            manualHeight_ = data.value(QStringLiteral("field_height")).toReal();
        }
        const QString attachedTo
            = data.value(QStringLiteral("attached_to")).toString();
        if (!attachedTo.isEmpty()) {
            attachedToUid_ = QUuid::fromString(attachedTo);
        }
    }

    QColor fill_color() const { return fillColor_; }
    void set_fill_color(const QColor& color)
    {
        // TEMPORARY debug logging (fill-color
        // investigation) - remove once the BG/H no-op bug is confirmed
        // fixed.
        FLOG_DEBUG(familiar::log::Ch::Items,
                   "set_fill_color: {},{},{},{} -> {},{},{},{}",
                   fillColor_.red(),
                   fillColor_.green(),
                   fillColor_.blue(),
                   fillColor_.alpha(),
                   color.red(),
                   color.green(),
                   color.blue(),
                   color.alpha());
        fillColor_ = color;
        update();
    }

    bool contains(const QPointF& point) const override
    {
        return this->boundingRect().contains(point);
    }

    // Natural content size unless the edit-mode square handles
    // (resize_field() below) stretched the field taller than the text
    // actually needs - width never needs the same treatment, since
    // setTextWidth() already directly drives QGraphicsTextItem's own
    // boundingRect(), wrapping included.
    QRectF bounding_rect_unselected() const override
    {
        // NOLINTNEXTLINE(bugprone-parent-virtual-call) would recurse
        QRectF rect = QGraphicsTextItem::boundingRect();
        if (manualHeight_ > rect.height()) {
            rect.setHeight(manualHeight_);
        }
        return rect;
    }

    // Edit-mode (square handle) drag target - see moveitem.h's
    // ItemMixin::resize_field() and selector.h's FieldResizeMode.
    // Unlike the round handles' uniform set_scale(), this changes the
    // field's own width (word-wrap via setTextWidth(), Qt handles the
    // rest) and height (manualHeight_, only ever pads empty space below
    // the text - see bounding_rect_unselected() above).
    //
    // anchorRight/anchorBottom say which side must stay visually fixed.
    // Unlike set_scale()/set_rotation(), setTextWidth()/manualHeight_
    // only change the DOCUMENT layout, never this item's own transform -
    // so the "capture mapToScene(anchor) before and after, shift pos() by
    // the difference" trick those use doesn't apply here at all: with no
    // transform change, that difference is always exactly zero
    // regardless of which point you pick. What actually has to happen
    // instead: work out in LOCAL terms how far the near (unanchored) side
    // moved by directly (deltaWidth/deltaHeight), then shift pos() by
    // that LOCAL vector re-expressed in scene space (mapToScene(v) -
    // mapToScene(origin) isolates just the rotation/scale part of the
    // transform, which is exactly the part a plain size change needs to
    // go through - the translation cancels out of the subtraction, so
    // this part of the trick is still valid).
    //
    // newWidth/newHeight < 0 means "auto" for that dimension (matching
    // QTextDocument::textWidth()'s own -1-is-auto convention) - used by
    // reset_manual_size() and by ResizeTextFieldCommand's undo() (the
    // "old" side of an undo can itself be "was auto" if the very first
    // manual resize is undone).
    void resize_field(qreal newWidth,
                      qreal newHeight,
                      bool anchorRight,
                      bool anchorBottom) override
    {
        constexpr qreal kminFieldSize = 20.0;
        this->prepareGeometryChange();

        // NOLINTBEGIN(bugprone-parent-virtual-call) natural text size
        const qreal oldWidth = document()->textWidth() < 0
                                   ? QGraphicsTextItem::boundingRect().width()
                                   : document()->textWidth();
        const qreal oldHeight = manualHeight_ < 0
                                    ? QGraphicsTextItem::boundingRect().height()
                                    : manualHeight_;
        // NOLINTEND(bugprone-parent-virtual-call)

        const qreal clampedWidth = newWidth < 0 ? -1
                                                : qMax(newWidth, kminFieldSize);
        const qreal clampedHeight = newHeight < 0
                                        ? -1
                                        : qMax(newHeight, kminFieldSize);

        document()->setTextWidth(clampedWidth);
        manualHeight_ = clampedHeight;

        const qreal deltaW = (clampedWidth < 0 ? oldWidth : clampedWidth)
                             - oldWidth;
        const qreal deltaH = (clampedHeight < 0 ? oldHeight : clampedHeight)
                             - oldHeight;
        const QPointF localShift(anchorRight ? -deltaW : 0.0,
                                 anchorBottom ? -deltaH : 0.0);
        if (!localShift.isNull()) {
            const QPointF origin = this->mapToScene(QPointF(0, 0));
            const QPointF shifted = this->mapToScene(localShift);
            this->setPos(this->pos() + (shifted - origin));
        }
        update();
    }

    // Pushes the undo command for a completed drag (selector.h
    // mouseReleaseEvent(), FieldResizeMode) - the live values were
    // already applied by resize_field() on every mouseMove, so this
    // just needs the "old" side and ignoreFirstRedo (see
    // ResizeTextFieldCommand, commands.h).
    void commit_field_resize(qreal oldWidth,
                             qreal oldHeight,
                             bool anchorRight,
                             bool anchorBottom) override
    {
        auto* scene = dynamic_cast<CanvasScene*>(this->scene());
        if (!scene) {
            return;
        }
        scene->undo_stack()->push(
            new ResizeTextFieldCommand(this,
                                       document()->textWidth(),
                                       manualHeight_,
                                       oldWidth,
                                       oldHeight,
                                       anchorRight,
                                       anchorBottom,
                                       /*ignoreFirstRedo=*/true));
    }

    // "Autosize" toolbar button (ui/text_edit_toolbar.cpp) - undoes any
    // manual field sizing from resize_field(), snapping back to however
    // big the text naturally needs to be. anchorRight=anchorBottom=false
    // (top-left/origin side is the anchor) since there's no dragged
    // handle here to determine a side from, and the origin never moves
    // due to size alone anyway.
    void reset_manual_size()
    {
        const qreal oldWidth = document()->textWidth();
        const qreal oldHeight = manualHeight_;
        if (oldWidth < 0 && oldHeight < 0) {
            return; // already natural size
        }
        resize_field(-1, -1, false, false);
        if (auto* scene = dynamic_cast<CanvasScene*>(this->scene())) {
            scene->undo_stack()->push(new ResizeTextFieldCommand(
                this, -1, -1, oldWidth, oldHeight, false, false, true));
        }
    }

    bool has_manual_size() const
    {
        return document()->textWidth() >= 0 || manualHeight_ >= 0;
    }

    void paint(QPainter* painter,
               const QStyleOptionGraphicsItem* option,
               QWidget* widget) override
    {
        // TEMPORARY debug logging (fill-color
        // investigation) - remove once the BG/H no-op bug is confirmed
        // fixed. Throttled to once per actual value (paint() runs every
        // frame) so this doesn't flood the log.
        if (fillColor_ != lastPaintLoggedFillColor_) {
            lastPaintLoggedFillColor_ = fillColor_;
            FLOG_DEBUG(familiar::log::Ch::Items,
                       "paint(): drawing fill_color_ = {},{},{},{}",
                       fillColor_.red(),
                       fillColor_.green(),
                       fillColor_.blue(),
                       fillColor_.alpha());
        }
        painter->setPen(Qt::NoPen);
        painter->setBrush(QBrush(fillColor_));
        // bounding_rect_unselected(), not QGraphicsTextItem::boundingRect()
        // directly: the manual-height padding from resize_field() needs
        // to actually show up as extra colored space, not just affect
        // hit-testing/selection UI.
        painter->drawRect(this->bounding_rect_unselected());
        QStyleOptionGraphicsItem updatedOption(*option);
        updatedOption.state = QStyle::State_Enabled;
        // NOLINTNEXTLINE(bugprone-parent-virtual-call) draws the text
        QGraphicsTextItem::paint(painter, &updatedOption, widget);

        // Attached-note indicator: while the picture this
        // note is attached to is selected, outline the note itself too,
        // so it reads as "belongs to that picture" even though the note
        // isn't part of the selection. Same color/alpha/width convention
        // as GroupItem's drop-target highlight (highlighted_ above) -
        // both source from RubberbandItem's own selection-color fill.
        if (!attachedToUid_.isNull()) {
            if (auto* scene = dynamic_cast<CanvasScene*>(this->scene())) {
                if (const QGraphicsItem* picture = scene->find_by_uid(
                        attachedToUid_);
                    picture && picture->isSelected()) {
                    auto colorPreset = SettingsHandler::get_instance()
                                           ->get_current_color_preset();
                    QColor highlightColor
                        = colorPreset[EPresetsColorIdx::SelectionColor];
                    highlightColor.setAlpha(item_consts::khighlightAlpha);
                    painter->save();
                    QPen highlightPen(highlightColor);
                    highlightPen.setWidthF(1.0);
                    highlightPen.setCosmetic(true);
                    painter->setPen(highlightPen);
                    painter->setBrush(Qt::NoBrush);
                    painter->drawRect(this->bounding_rect_unselected());
                    painter->restore();
                }
            }
        }

        this->paint_selectable(painter, option, widget);
    }

    IBaseItem* create_copy() override
    {
        auto* newItem = new TextItem(this->toPlainText());
        newItem->setHtml(this->toHtml());
        newItem->set_fill_color(fillColor_);
        newItem->document()->setTextWidth(this->document()->textWidth());
        newItem->manualHeight_ = manualHeight_;
        newItem->setPos(this->pos());
        newItem->setZValue(this->zValue());
        newItem->setScale(this->scale());
        newItem->setRotation(this->rotation());
        if (this->flip() == -1) {
            newItem->do_flip(false, {});
        }
        // Copied AS-IS (still pointing at the ORIGINAL anchor's uid) -
        // CanvasScene::paste_from_internal_clipboard() remaps this to
        // the anchor's own copy afterward, or clears it if the anchor
        // wasn't part of this copy - see its own comment.
        newItem->attachedToUid_ = attachedToUid_;

        return newItem;
    }

    void enter_edit_mode()
    {
        FLOG_DEBUG(familiar::log::Ch::Items,
                   "Entering edit mode on {}",
                   to_string());
        editMode_ = true;
        // html, not plain text: the same commit-on-exit diff also carries
        // any formatting the floating toolbar applied during the session.
        oldHtml_ = this->toHtml();
        oldFillColor_ = fillColor_;
        this->setTextInteractionFlags(Qt::TextEditorInteraction);
        auto* scene = dynamic_cast<CanvasScene*>(this->scene());
        scene->set_edit_item(this);
        scene->notify_edit_item_changed(this);
    }

    void exit_edit_mode(bool commit = true)
    {
        FLOG_DEBUG(familiar::log::Ch::Items,
                   "Exiting edit mode on {}",
                   to_string());
        editMode_ = false;
        // Reset selection:
        this->setTextCursor(QTextCursor(document()));
        this->setTextInteractionFlags(Qt::NoTextInteraction);
        auto* scene = dynamic_cast<CanvasScene*>(this->scene());
        scene->set_edit_item(nullptr);
        scene->notify_edit_item_changed(nullptr);
        if (commit) {
            scene->undo_stack()->push(new ChangeTextCommand(this,
                                                            this->toHtml(),
                                                            oldHtml_,
                                                            fillColor_,
                                                            oldFillColor_));
            if (this->toPlainText().trimmed().isEmpty()) {
                FLOG_DEBUG(familiar::log::Ch::Items, "Removing empty text item");
                scene->undo_stack()->push(
                    new DeleteItemsCommand(scene, QList<QGraphicsItem*>{this}));
            }
        } else {
            setHtml(oldHtml_);
            set_fill_color(oldFillColor_);
        }
    }

    bool has_selection_handles() const override
    {
        // Handles stay live in edit mode too - a note can be resized
        // while typing. paints_edit_mode_handles() below switches
        // corners to resize-only/square (see selector.h paint_selectable/
        // hoverMoveEvent/mousePressEvent/shape()) instead of disabling
        // them outright, which used to make clicking near the item's
        // edges do nothing while editing.
        return ItemMixin<TextItem, QGraphicsTextItem>::has_selection_handles();
    }

    bool paints_edit_mode_handles() const override { return editMode_; }

    void copy_to_clipboard(QClipboard* clipboard)
    {
        clipboard->setText(this->toPlainText());
    }
    void enter_crop_mode() override
    {
        Q_ASSERT_X(false, "TextItem::enter_crop_mode", "Should not be called");
    }


protected:
    void mousePressEvent(QGraphicsSceneMouseEvent* event) override
    {
        // Ctrl+click a hyperlink (inserted via the floating toolbar's
        // link popup, ui/text_edit_toolbar.cpp) to open it - same
        // convention as most code/text editors, so a PLAIN click while
        // editing still just moves the text cursor there like normal
        // typing, instead of yanking focus away to a browser/file
        // manager every time you click near a link to keep editing.
        // Not gated on editMode_: the document layout can be queried
        // regardless, so this works the same whether the note is
        // currently being edited or just selected.
        if (event->button() == Qt::LeftButton
            && event->modifiers() == Qt::ControlModifier) {
            const QString href = document()->documentLayout()->anchorAt(
                event->pos());
            if (!href.isEmpty()) {
                QDesktopServices::openUrl(QUrl(href));
                event->accept();
                return;
            }
        }
        ItemMixin<TextItem, QGraphicsTextItem>::mousePressEvent(event);
    }

    void keyPressEvent(QKeyEvent* event) override
    {
        // Enter/Return used to commit-and-exit here, back when notes
        // were effectively single-line. Now that editing supports real
        // multi-line content (lists, wrapped paragraphs), it has to
        // insert a newline like any other text editor instead - exiting
        // is Escape or clicking elsewhere on the canvas (both commit, see
        // CanvasScene::mousePressEvent()'s edit_item check).
        if (event->key() == Qt::Key_Escape
            && event->modifiers() == Qt::NoModifier) {
            exit_edit_mode(true);
            event->accept();
            return;
        }
        // QGraphicsTextItem's default handling inserts a literal tab
        // character - since that's plain text, not list/indent
        // formatting, it silently survives even after the list itself is
        // later removed via the toolbar. Swallow Tab/Shift+Tab instead of
        // letting anything be typed.
        if (event->key() == Qt::Key_Tab || event->key() == Qt::Key_Backtab) {
            event->accept();
            return;
        }
        QGraphicsTextItem::keyPressEvent(event);
    }

public:
    QUuid attached_to_uid() const override { return attachedToUid_; }
    void set_attached_to(const QUuid& uid) override { attachedToUid_ = uid; }

private:
    QColor fillColor_;
    QColor oldFillColor_;
    // TEMPORARY (see paint() above) - remove together with that logging.
    QColor lastPaintLoggedFillColor_;
    // -1 = natural (content-driven) height, matching document()->
    // textWidth()'s own -1-means-auto convention - see
    // bounding_rect_unselected()/resize_field()/reset_manual_size().
    qreal manualHeight_{-1};
    QUuid attachedToUid_;
};

// A persistent container - unlike MultiSelectItem (an
// ephemeral overlay over CanvasScene::selectedItems(), owns nothing,
// never saved), a GroupItem is a real, saved item whose membership
// survives deselection and save/load. Members stay independent
// top-level scene items - nothing in this codebase uses real Qt
// scene-graph parenting (see MultiSelectItem/RubberbandItem, the same
// QGraphicsRectItem base this uses) - membership is tracked purely by
// uid, exactly as docs/fml_format_design.md's "future grouping" note
// anticipated.
class GroupItem : public ItemMixin<GroupItem, QGraphicsRectItem>
{
    const std::string type = "group"; // static constexpr

public:
    static QColor default_fill_color()
    {
        return {item_consts::kgroupFillChannel,
                item_consts::kgroupFillChannel,
                item_consts::kgroupFillChannel,
                kfullOpacity};
    }
    // Visual breathing room kept between the members' own tight bounding
    // box and the group's fill rect - single source of truth for both
    // CanvasScene::group_selection() (initial fit, on creation) and
    // fit_to_contain_children() below (continuous refit). A flat scene-
    // unit constant looked fine for small test images but was
    // effectively invisible against multi-thousand-unit photos - the
    // margin should always read as a small but visible
    // border, regardless of how big the grouped
    // images actually are - so this is proportional to the group's own
    // content size, with a floor for tiny groups.
    static constexpr qreal kminPadding = 20.0;
    static constexpr qreal kpaddingRatio = 0.03;
    static qreal compute_padding(const QRectF& contentRect)
    {
        const qreal averageSide = (contentRect.width() + contentRect.height())
                                  / 2.0;
        return qMax(kminPadding, averageSide * kpaddingRatio);
    }

    GroupItem(QGraphicsRectItem* parent = nullptr)
        : ItemMixin<GroupItem, QGraphicsRectItem>(parent)
        , fillColor_(default_fill_color())
    {
        init_selectable();
        // ItemPositionChange/ItemPositionHasChanged notifications are
        // OFF by default since Qt 4.6 (a performance opt-out most items
        // in this app never needed, since nothing else here overrides
        // itemChange() for geometry) - GroupItem is the first thing that
        // actually needs them, to drag its members along with it (see
        // itemChange() below). Only set here, not in the shared
        // init_selectable(), so every other item type's behavior/
        // performance stays exactly as before.
        this->setFlag(QGraphicsItem::ItemSendsGeometryChanges, true);
        FLOG_DEBUG(familiar::log::Ch::Items, "Initialized {}", to_string());
    }

    QString to_string() const
    {
        return QString("Group (%1 items)").arg(childIds_.size());
    }

    bool is_image() const override { return false; }
    std::string get_type() const override { return type; }
    bool is_editable() override { return false; }
    void enter_crop_mode() override
    {
        Q_ASSERT_X(false, "GroupItem::enter_crop_mode", "Should not be called");
    }

    // selection_action_items() above is recursive - a deeply nested
    // grandchild gets its OWN independent, anchor-relative set_scale()/
    // set_rotation() call from the SAME handle drag that's calling this
    // one. The setPos() anchor-compensation inside these (BaseItemMixin)
    // ALSO fires ItemPositionChange, which itemChange() below would
    // otherwise treat as a genuine standalone move and cascade to MY
    // children via moveBy() - double-applying on top of their own
    // already-correct, independent transform. scalingOrRotating_ tells
    // itemChange() to skip that cascade specifically while one of these
    // is in progress.
    // Save/restore, NOT a blind set-true-then-false - do_flip()'s own
    // vertical-flip path calls set_rotation() INTERNALLY (see below), so
    // a blind reset-to-false in set_rotation() would clear the flag
    // while the OUTER do_flip() call is still in progress and about to
    // do its own setPos(), leaving THAT one unprotected and cascading
    // an extra, incorrect moveBy() to every child (confirmed for
    // vertical flip specifically, not horizontal, since only vertical
    // takes this nested path - the group visibly drifted from its own
    // members). Restoring to whatever it was before (not unconditionally
    // false) makes this safe to nest.
    void set_scale(qreal value, const QPointF& anchor) override
    {
        const bool wasFlagged = scalingOrRotating_;
        scalingOrRotating_ = true;
        BaseItemMixin<QGraphicsRectItem>::set_scale(value, anchor);
        scalingOrRotating_ = wasFlagged;
    }
    void set_rotation(qreal value, const QPointF& anchor) override
    {
        const bool wasFlagged = scalingOrRotating_;
        scalingOrRotating_ = true;
        BaseItemMixin<QGraphicsRectItem>::set_rotation(value, anchor);
        scalingOrRotating_ = wasFlagged;
    }
    void do_flip(bool vertical, const QPointF& anchor) override
    {
        const bool wasFlagged = scalingOrRotating_;
        scalingOrRotating_ = true;
        BaseItemMixin<QGraphicsRectItem>::do_flip(vertical, anchor);
        scalingOrRotating_ = wasFlagged;
    }

    IBaseItem* create_copy() override
    {
        // childIds_ copied AS-IS (still pointing at the ORIGINAL
        // members' uids) - deliberately not this class's job to fix up:
        // create_copy() only ever clones ONE item in isolation, with no
        // way to know whether those members are ALSO being copied right
        // now (and if so, what fresh uids their own copies will get).
        // CanvasScene::paste_from_internal_clipboard() does that
        // remapping afterward, once every clone in the batch actually
        // exists - see its own comment for the full picture.
        auto* newItem = new GroupItem();
        newItem->set_local_rect(localRect_);
        newItem->fillColor_ = fillColor_;
        newItem->childIds_ = childIds_;
        newItem->locked_ = locked_;
        newItem->dragDropEnabled_ = dragDropEnabled_;
        newItem->setPos(this->pos());
        newItem->setZValue(this->zValue());
        newItem->setScale(this->scale());
        newItem->setRotation(this->rotation());
        if (this->flip() == -1) {
            newItem->do_flip(false, {});
        }
        return newItem;
    }

    // Membership (child_ids) + fill color + the group's own local
    // footprint - everything x/y/z/scale/rotation/flip already covers
    // generically (CanvasScene::add_queued_items()) for every item type.
    // Put straight into manifest.json's per-item "data" object, the same
    // spot TextItem/GifItem stash their own type-specific payload in -
    // needs zero changes to ManifestItem/write_manifest()/parse_manifest()
    // (fml_archive.cpp), which already round-trip "data" as an opaque map.
    QVariantMap get_extra_save_data() const override
    {
        QVariantMap data;
        QVariantList idList;
        for (const QUuid& id : childIds_) {
            idList.append(id.toString(QUuid::WithoutBraces));
        }
        data[QStringLiteral("child_ids")] = idList;
        if (fillColor_ != default_fill_color()) {
            data[QStringLiteral("fill_color")] = fillColor_.name(
                QColor::HexArgb);
        }
        data[QStringLiteral("rect_width")] = localRect_.width();
        data[QStringLiteral("rect_height")] = localRect_.height();
        if (locked_) {
            data[QStringLiteral("locked")] = true;
        }
        if (!dragDropEnabled_) {
            data[QStringLiteral("drag_drop_enabled")] = false;
        }
        return data;
    }

    // Counterpart of get_extra_save_data() - child_ids are set as-is
    // (raw uids, not yet resolved to live pointers); resolve_children()
    // resolves them lazily against the scene on first actual use, by
    // which point every item in this load batch already exists (see
    // CanvasScene::add_queued_items()'s own belt-and-suspenders
    // invalidate_children_cache() pass, for why "lazily" is safe here
    // despite manifest.json having no parent-before/after-child
    // ordering guarantee).
    void apply_extra_save_data(const QVariantMap& data)
    {
        QList<QUuid> ids;
        for (const QVariant& v :
             data.value(QStringLiteral("child_ids")).toList()) {
            const QUuid id = QUuid::fromString(v.toString());
            if (!id.isNull()) {
                ids.append(id);
            }
        }
        set_child_ids(ids);

        const QString fill = data.value(QStringLiteral("fill_color")).toString();
        if (!fill.isEmpty()) {
            const QColor c(fill);
            if (c.isValid()) {
                fillColor_ = c;
            }
        }

        const qreal w = data.value(QStringLiteral("rect_width"), 0.0).toReal();
        const qreal h = data.value(QStringLiteral("rect_height"), 0.0).toReal();
        if (w > 0 && h > 0) {
            set_local_rect(QRectF(0, 0, w, h));
        }

        // Raw field, not set_locked() - this item isn't attached to a
        // scene yet at this point in the load (see
        // CanvasScene::add_queued_items()), so apply_lock_to_children()
        // (which set_locked() would trigger) couldn't resolve any
        // members yet anyway; the same post-load pass that calls
        // invalidate_children_cache() also calls apply_lock_to_children()
        // once every item in the batch actually exists.
        locked_ = data.value(QStringLiteral("locked"), false).toBool();
        // Raw field too, same reasoning as locked_ above. Default true
        // (drag-and-drop-to-add-a-member is the expected default
        // behavior; the checkbox is an opt-OUT per group, not opt-in).
        dragDropEnabled_
            = data.value(QStringLiteral("drag_drop_enabled"), true).toBool();
    }

    // See apply_extra_save_data()'s comment - the safety net
    // CanvasScene::add_queued_items() invokes after a whole load batch.
    // Goes through mark_membership_changed() rather than touching the
    // flag directly, so that stays the single place either cache is
    // dropped from. The scene's owner index does not actually need it
    // here (apply_extra_save_data() sets membership via
    // set_child_ids(), and CanvasScene::addItem() invalidates after
    // that anyway) - this just keeps the two from drifting apart.
    void invalidate_children_cache() { mark_membership_changed(); }

    QColor fill_color() const { return fillColor_; }
    void set_fill_color(const QColor& color)
    {
        fillColor_ = color;
        update();
    }

    QRectF bounding_rect_unselected() const override { return localRect_; }

    // Sets the group's own local footprint - called once at creation
    // (fit to the union of the items being grouped, see
    // CanvasScene::group_selection()) and later by auto-expand a member is dragged outside it.
    void set_local_rect(const QRectF& rect)
    {
        this->prepareGeometryChange();
        localRect_ = rect;
        this->setRect(rect);
    }

    // Fits (grows OR shrinks) the group's footprint to tightly contain
    // every member plus compute_padding(), called from CanvasScene::on_change() -
    // same hook MultiSelectItem's own live refit already uses, so this
    // responds during an active drag, not just after release. Recomputed
    // from the members' OWN current positions every time (not seeded
    // from the group's existing rect) - seeding from the existing rect
    // would only ever let it grow, since united() can't shrink past
    // whatever it started from; a member dragged back toward the others
    // should let the group shrink back down too, not stay stretched from
    // wherever it had been. No-op if already an exact fit (avoids an
    // infinite setPos()/set_local_rect() -> changed() -> on_change()
    // loop; it only recurses the one extra time needed to notice
    // "already settled").
    // Repairs "a group always sits behind its own members" if it's ever
    // gotten out of sync - e.g. a member got sent to the very back
    // individually via CanvasScene::lower_to_bottom(), which has no idea
    // it's part of a group and can push it below the group's own z. Left
    // unrepaired, that member's own group fill (or, for a nested group,
    // a grandparent's fill - each level checks only its OWN direct
    // children, but since this runs for every group on every tick, a fix
    // at one level keeps the invariant transitively correct at every
    // level above it too) can end up rendering ON TOP of it. Called
    // alongside fit_to_contain_children() below - same on_change() tick,
    // same "children" list, so this doesn't add its own resolve_children()
    // pass.
    void keep_below_children(const QList<QGraphicsItem*>& children)
    {
        if (children.isEmpty()) {
            return;
        }
        qreal minChildZ = children.first()->zValue();
        for (const QGraphicsItem* child : children) {
            minChildZ = qMin(minChildZ, child->zValue());
        }
        if (this->zValue() >= minChildZ) {
            if (auto* scene = dynamic_cast<CanvasScene*>(this->scene())) {
                FLOG_DEBUG(familiar::log::Ch::Items,
                           "GroupItem::keep_below_children() {} uid={} was "
                           "AT OR ABOVE its own children (z={}, min child "
                           "z={}) - correcting",
                           to_string(),
                           uid().toString(QUuid::WithoutBraces).toStdString(),
                           this->zValue(),
                           minChildZ);
                this->set_z_value(minChildZ - scene->z_step());
            }
        }
    }

    void fit_to_contain_children()
    {
        // While this group (or any ancestor it's nested inside) is
        // CURRENTLY the mouse grabber - i.e. its own body is being
        // rigidly dragged right now - every member is already moving in
        // perfect lockstep via itemChange()'s cascade, so this group's
        // footprint relative to them hasn't actually changed and a
        // refit is a no-op at best. At worst (confirmed via a live
        // debug capture), this setPos() call still perturbs
        // this SAME item's position mid-drag, which fights with Qt's
        // own native drag-delta bookkeeping for whichever item is
        // currently grabbed and produces visible jitter (the delta
        // logged in itemChange() oscillating between the real per-frame
        // drag delta and roughly double/negative versions of it).
        // Nested groups need the walk-up-to-root check, not just a
        // self-check - dragging an OUTER group cascades down to an INNER
        // one too, and the inner one isn't itself the grabber.
        if (auto* scene = dynamic_cast<CanvasScene*>(this->scene())) {
            if (scene->mouseGrabberItem() == this) {
                return;
            }
            for (const GroupItem* ancestor :
                 scene->owning_group_chain(uid())) {
                if (scene->mouseGrabberItem() == ancestor) {
                    return;
                }
            }
        }

        const QList<QGraphicsItem*> children = resolve_children();
        if (children.isEmpty()) {
            return;
        }

        keep_below_children(children);

        // Computed entirely in THIS group's OWN local coordinate frame
        // (mapFromScene()), not scene space - a prior version computed
        // the union in scene space and wrote the raw width/height
        // straight into set_local_rect() (which takes LOCAL
        // dimensions), only round-tripping correctly while scale() == 1
        // and rotation() == 0. The moment this (or an ancestor) group
        // was actually resized via its handle, that produced a
        // non-converging refit loop (confirmed - identical before/after
        // values repeating forever, spamming/hanging the app) - and
        // would have been simply WRONG for a rotated group
        // regardless (the axis-aligned bounding box of a rotated
        // rectangle isn't the rectangle's own width/height, there's no
        // single correct answer working backward from scene-space AABB
        // alone). Working in local coordinates from the start sidesteps
        // both problems at once: mapFromScene() already divides out
        // scale and un-rotates, so the resulting unionRect direcly IS
        // the correct local footprint, no separate conversion needed.
        QRectF unionRect;
        bool haveRect = false;
        for (QGraphicsItem* child : children) {
            auto* baseItem = dynamic_cast<IBaseItem*>(child);
            if (!baseItem) {
                continue;
            }
            for (const QPointF& corner : baseItem->corners_scene_coords()) {
                const QPointF localCorner = this->mapFromScene(corner);
                if (!haveRect) {
                    unionRect = QRectF(localCorner, localCorner);
                    haveRect = true;
                    continue;
                }
                if (localCorner.x() < unionRect.left()) {
                    unionRect.setLeft(localCorner.x());
                }
                if (localCorner.x() > unionRect.right()) {
                    unionRect.setRight(localCorner.x());
                }
                if (localCorner.y() < unionRect.top()) {
                    unionRect.setTop(localCorner.y());
                }
                if (localCorner.y() > unionRect.bottom()) {
                    unionRect.setBottom(localCorner.y());
                }
            }
        }
        if (!haveRect) {
            return;
        }
        const qreal padding = compute_padding(unionRect);
        unionRect = unionRect.adjusted(-padding, -padding, padding, padding);

        // Tolerance, not exact ==. mapFromScene() then, once this
        // completes, mapToScene() again (below) is a round-trip through
        // the group's transform matrix - unionRect and localRect_ can
        // come out differing by ~1e-12 purely from floating-point noise
        // even when nothing meaningfully changed, which an exact
        // comparison never resolves to "equal", looping forever
        // (confirmed - width/height already identical, only the
        // position differing at the 1e-12 level). 1e-6 is far above that
        // noise floor and far below anything visually meaningful at any
        // sane zoom level.
        constexpr qreal keps = 1e-6;
        const bool unchanged = qAbs(unionRect.x() - localRect_.x()) < keps
                               && qAbs(unionRect.y() - localRect_.y()) < keps
                               && qAbs(unionRect.width() - localRect_.width())
                                      < keps
                               && qAbs(unionRect.height() - localRect_.height())
                                      < keps;
        if (unchanged) {
            return;
        }

        FLOG_DEBUG(familiar::log::Ch::Items,
                   "GroupItem::fit_to_contain_children() {} uid={} z={} "
                   "refitting (local) {},{} {}x{} -> {},{} {}x{} ({} "
                   "children)",
                   to_string(),
                   uid().toString(QUuid::WithoutBraces).toStdString(),
                   this->zValue(),
                   localRect_.x(),
                   localRect_.y(),
                   localRect_.width(),
                   localRect_.height(),
                   unionRect.x(),
                   unionRect.y(),
                   unionRect.width(),
                   unionRect.height(),
                   children.size());
        for (QGraphicsItem* child : children) {
            auto* baseItem = dynamic_cast<IBaseItem*>(child);
            FLOG_DEBUG(familiar::log::Ch::Items,
                       "  child uid={} type={} scenePos=({},{}) z={}",
                       baseItem ? baseItem->uid()
                                      .toString(QUuid::WithoutBraces)
                                      .toStdString()
                                : "?",
                       baseItem ? baseItem->get_type() : "?",
                       child->scenePos().x(),
                       child->scenePos().y(),
                       child->zValue());
        }

        // Shift MY OWN origin (in scene space, using the CURRENT
        // transform - computed before setPos() changes it) so that
        // unionRect's local top-left becomes the new local (0,0), same
        // as set_local_rect() always assumes. autoExpanding_ tells
        // itemChange() below not to treat this setPos() as a body drag
        // needing to carry members along - the members are exactly why
        // we're repositioning in the first place (one of them moved
        // outside/back-inside the old rect); shifting them AGAIN by the
        // group's own repositioning delta would compound that move
        // instead of just visually catching up to it.
        const QPointF newOriginScene = this->mapToScene(unionRect.topLeft());
        autoExpanding_ = true;
        this->setPos(newOriginScene);
        autoExpanding_ = false;
        set_local_rect(QRectF(0, 0, unionRect.width(), unionRect.height()));
    }

    // ── Lock ──────────────────────────────────────────────────────────
    // Locked: clicking any member selects the GROUP instead (see
    // CanvasScene::getFirstItemUnderCursor()) - implemented by turning
    // OFF the members' own ItemIsSelectable/ItemIsMovable, so Qt's
    // normal hit-testing/event dispatch falls through to whatever's
    // underneath (the group's own fill) on its own, rather than this
    // class reimplementing Qt's press/selection/drag-arming machinery by
    // hand. Double-click still drills in and selects the actual member -
    // CanvasScene::mouseDoubleClickEvent() forces that one item's flags
    // back on right before selecting it (see its own comment for the one
    // known, accepted rough edge: that item stays individually
    // selectable until the group's lock state next changes, not
    // re-disabled immediately after).
    bool locked() const { return locked_; }
    void set_locked(bool locked)
    {
        if (locked_ == locked) {
            return;
        }
        locked_ = locked;
        apply_lock_to_children();
    }

    // ── Drag-and-drop-to-add ─────────────────────────────────────────
    // Per-group opt-out (default on) for CanvasScene's drag-a-loose-item-
    // onto-this-group-to-add-it-as-a-member behavior - unlike locked(),
    // this doesn't touch child flags at all, it's read directly by
    // whatever handles the drop.
    bool drag_drop_enabled() const { return dragDropEnabled_; }
    void set_drag_drop_enabled(bool enabled) { dragDropEnabled_ = enabled; }

    // Live "you're about to drop here" indicator while dragging a loose/
    // already-grouped item over this group's area (CanvasView's
    // mouseMoveEvent, mirroring CanvasScene::maybe_add_dropped_items_to_group()'s
    // own target-finding, but evaluated every move instead of just on
    // release). Deliberately separate from isSelected() - selection
    // drives the resize/rotate corner handles too (paint_selectable()
    // below), which shouldn't appear just because the cursor is
    // hovering over a potential drop target while dragging something
    // else - the corners shouldn't show up there.
    bool highlighted() const { return highlighted_; }
    void set_highlighted(bool value)
    {
        if (highlighted_ == value) {
            return;
        }
        highlighted_ = value;
        update();
    }

    // Applies the CURRENT locked() state to every resolved member's
    // ItemIsSelectable/ItemIsMovable flags - called after set_locked()
    // itself, after membership changes (set_child_ids()/add_child_id()
    // below - a member added to an already-locked group should start
    // locked too), and once after a full load batch (CanvasScene::
    // add_queued_items(), alongside invalidate_children_cache() - a
    // freshly-loaded group's children need their flags synced to its
    // loaded locked() state). Recurses into nested subgroups - a
    // locked OUTER group only disabled its DIRECT children (before this)
    // - the subgroups themselves - leaving their own grandchildren (the
    // actual leaf images) still individually clickable via a single
    // plain click, bypassing the whole point of locking. First walks UP to
    // fold in whatever an ANCESTOR's own lock state already requires -
    // this group can be reached directly (set_locked() on ME) or
    // indirectly (a membership change on some ancestor recursing down
    // into me), so this always computes the correct combined state
    // regardless of which one triggered it.
    void apply_lock_to_children()
    {
        bool ancestorLocked = false;
        if (auto* scene = dynamic_cast<CanvasScene*>(this->scene())) {
            for (const GroupItem* owner : scene->owning_group_chain(uid())) {
                if (owner->locked()) {
                    ancestorLocked = true;
                    break;
                }
            }
        }
        apply_effective_lock(ancestorLocked);
    }

    // Applies `ancestorLocked || locked_` (the COMBINED effective lock -
    // true if this group OR any ancestor up the chain is locked) to
    // every direct child, then recurses into nested subgroups with that
    // same combined state as THEIR ancestor context - so a grandchild
    // ends up locked if ANY group above it in the chain is locked,
    // regardless of depth, while a subgroup's OWN independent lock()
    // still protects ITS children even after an unlocked ancestor's own
    // pass would otherwise re-enable them (see set_locked()'s class
    // comment).
    // The descending counterpart of the ancestor walk
    // CanvasScene::owning_group_chain() guards, and it needs the same
    // protection for the same reason: nothing enforces that group
    // nesting is acyclic. add_child_id() only LOGS when a uid gains a
    // second owner, so two groups can end up listing each other, and
    // this used to recurse between them until the stack ran out -
    // reachable from the ordinary add-a-member path, since
    // add_child_id() calls apply_lock_to_children() itself.
    void apply_effective_lock(bool ancestorLocked)
    {
        QSet<const GroupItem*> seen;
        apply_effective_lock(ancestorLocked, seen);
    }

    // ── Membership (uid-based - see class comment) ─────────────────────
    const QList<QUuid>& child_ids() const { return childIds_; }
    void set_child_ids(const QList<QUuid>& ids)
    {
        childIds_ = ids;
        mark_membership_changed();
        apply_lock_to_children();
    }
    void add_child_id(const QUuid& id)
    {
        if (!childIds_.contains(id)) {
            // Diagnostic (added while chasing a "clicking
            // an unrelated item turns everything black" report) - if
            // this uid is ALREADY listed by some OTHER group, it's about
            // to be a member of two groups at once, which nothing else
            // in this codebase expects or handles (fit_to_contain_children()
            // would pull that group's rect toward wherever this item
            // ends up, however far that is). Nothing currently in this
            // class prevents that from happening; this just makes it
            // visible in the log if it does.
            if (auto* scene = dynamic_cast<CanvasScene*>(this->scene())) {
                for (QGraphicsItem* other : scene->items()) {
                    if (other == this) {
                        continue;
                    }
                    auto* otherGroup = dynamic_cast<GroupItem*>(other);
                    if (otherGroup && otherGroup->child_ids().contains(id)) {
                        FLOG_WARN(familiar::log::Ch::Items,
                                  "GroupItem::add_child_id(): {} is "
                                  "already a member of ANOTHER group ({}, "
                                  "uid={}) - {} is about to become a SECOND "
                                  "owner of it",
                                  id.toString(QUuid::WithoutBraces).toStdString(),
                                  otherGroup->to_string(),
                                  otherGroup->uid()
                                      .toString(QUuid::WithoutBraces)
                                      .toStdString(),
                                  to_string());
                    }
                }
            }
            childIds_.append(id);
        }
        mark_membership_changed();
        apply_lock_to_children();
    }
    void remove_child_id(const QUuid& id)
    {
        // Restore the departing item's own selectability/movability
        // BEFORE it stops being tracked as a member - see set_locked()
        // above for why those get disabled on a locked group's members
        // in the first place; once it's no longer a member, being stuck
        // unable to select/move it at all would be a real (and
        // confusing) regression, not just a cosmetic leftover.
        if (locked_) {
            auto* scene = dynamic_cast<CanvasScene*>(this->scene());
            if (QGraphicsItem* item = scene ? scene->find_by_uid(id) : nullptr) {
                item->setFlag(QGraphicsItem::ItemIsSelectable, true);
                item->setFlag(QGraphicsItem::ItemIsMovable, true);
            }
        }
        childIds_.removeAll(id);
        mark_membership_changed();
    }

    // Both caches that depend on this group's membership, dropped
    // together: resolvedChildren_ here, and the scene's member-uid ->
    // owner index (CanvasScene::invalidate_group_ownership()). The
    // scene half is a no-op while this group is not in a scene yet -
    // group_selection() and clone() both fill childIds_ before the
    // group is added - and CanvasScene::addItem() invalidates anyway.
    void mark_membership_changed()
    {
        resolvedChildrenDirty_ = true;
        if (auto* scene = dynamic_cast<CanvasScene*>(this->scene())) {
            scene->invalidate_group_ownership();
        }
    }

    // Live QGraphicsItem*s for child_ids(), resolved against the scene
    // and cached until membership changes - re-resolving via a linear
    // scan on every mouse-move of an active drag would be wasteful. A
    // member that's been deleted out from under the group (dangling
    // uid) is silently skipped, not treated as an error - DeleteItemsCommand
    // (commands.cpp) prunes childIds_ (via remove_child_id(), which also
    // marks this cache dirty) as part of the delete itself now, so this
    // is just defensive: it was NOT harmless before that existed -
    // resolvedChildren_ being a CACHE (not a fresh lookup) meant a
    // deleted-but-still-alive-for-undo item's C++ object kept getting
    // returned here and re-added to HierarchyPanel's tree, even though
    // find_by_uid() itself already correctly stopped finding it (only
    // reproduced for a GROUPED member, never a top-level item.
    QList<QGraphicsItem*> resolve_children()
    {
        auto* scene = dynamic_cast<CanvasScene*>(this->scene());
        if (!scene) {
            return {};
        }
        if (resolvedChildrenDirty_) {
            resolvedChildren_.clear();
            for (const QUuid& id : childIds_) {
                if (QGraphicsItem* item = scene->find_by_uid(id)) {
                    resolvedChildren_.append(item);
                }
            }
            resolvedChildrenDirty_ = false;
        }
        return resolvedChildren_;
    }

    // Drives the standard resize/rotate handles (SelectableMixin,
    // selector.h) to scale/rotate the group's own fill rect AND every
    // member together, each independently anchored - the same mechanism
    // MultiSelectItem's own selection_action_items() already uses for an
    // ephemeral multi-selection, just with the fill rect itself (`this`)
    // included this time, since GroupItem (unlike MultiSelectItem) is
    // the persistent, always-visible container - see itemChange() below
    // for why including `this` here doesn't double-move members during
    // an active handle drag. Recursive (not just direct children) - a
    // NESTED group's own grandchildren (leaf images two or more levels
    // down) need their OWN independent, anchor-relative set_scale()/
    // set_rotation() call too, same as every other entry in this list;
    // without recursing, resizing an outer group only rescaled its
    // direct subgroup children and left the actual leaf images at their
    // old size, just shifted in position by the subgroup's own
    // itemChange() cascade (confirmed via testing - visibly broken/
    // mismatched sizing after a nested-group resize).
    QList<QGraphicsItem*> selection_action_items() override
    {
        QList<QGraphicsItem*> items;
        QSet<QGraphicsItem*> seen;
        QList<QGraphicsItem*> queue;
        queue << this;
        while (!queue.isEmpty()) {
            QGraphicsItem* item = queue.takeFirst();
            if (seen.contains(item)) {
                continue;
            }
            seen.insert(item);
            items << item;
            if (auto* group = dynamic_cast<GroupItem*>(item)) {
                queue << group->resolve_children();
            }
        }
        return items;
    }

    // IBaseItem::nested_selection_action_items() override - reached when
    // this group is ONE ITEM within a flat multi-selection (MultiSelectItem,
    // selector.h) rather than being the sole selected item driving its
    // own handle drag directly. Same descendants selection_action_items()
    // above already computes, minus `this` itself (MultiSelectItem's own
    // scene()->selectedItems() call already includes this group directly,
    // no need to duplicate it).
    QList<QGraphicsItem*> nested_selection_action_items() override
    {
        QList<QGraphicsItem*> items = selection_action_items();
        items.removeAll(this);
        return items;
    }

    void paint(QPainter* painter,
               const QStyleOptionGraphicsItem* option,
               QWidget* widget) override
    {
        painter->setPen(Qt::NoPen);
        painter->setBrush(QBrush(fillColor_));
        painter->drawRect(bounding_rect_unselected());

        // Nested groups: if ANY ancestor of mine (direct parent, or
        // however many levels further up - walking the whole ownership
        // chain, not just one hop) is currently selected, draw a thin
        // border around MYSELF, right here, as part of MY OWN paint()
        // call - so it sits at MY OWN z, always below my own members
        // (the group-behind-its-members invariant), never covering my
        // own images. Two things were tried and rejected first:
        // drawing it from the OUTER group's paint() instead (sits at
        // the outer's z, so a sibling subgroup's opaque fill can cover
        // it where their rects overlap) and a separate always-on-top
        // overlay item (paints over literally everything, including
        // this group's own member images, which looks worse than the
        // sibling-overlap case it was meant to fix). Checking only the
        // DIRECT owner (one hop) missed a subgroup nested 2+ levels
        // below whichever ancestor was actually selected - confirmed:
        // selecting the outermost group didn't outline a deeply-nested
        // subgroup's boundary at all.
        if (auto* scene = dynamic_cast<CanvasScene*>(this->scene())) {
            bool ancestorSelected = false;
            for (const GroupItem* owner : scene->owning_group_chain(uid())) {
                if (owner->isSelected()) {
                    ancestorSelected = true;
                    break;
                }
            }
            if (ancestorSelected) {
                painter->save();
                QColor thinColor(Qt::white);
                thinColor.setAlpha(item_consts::kthinOutlineAlpha);
                QPen thinPen(thinColor);
                thinPen.setWidthF(1.0);
                thinPen.setCosmetic(true);
                painter->setPen(thinPen);
                painter->setBrush(Qt::NoBrush);
                painter->drawRect(bounding_rect_unselected());
                painter->restore();
            }
        }

        // Drop-target highlight - a thick accent border, independent of
        // isSelected() (see highlighted()'s own comment for why: no
        // corner handles just from hovering a potential drop target).
        // Same color as RubberbandItem's own selection-color fill
        // (selector.h) - the two should visually match, full
        // opacity here since this is a border, not a translucent fill.
        if (highlighted_) {
            auto colorPreset
                = SettingsHandler::get_instance()->get_current_color_preset();
            QColor highlightColor
                = colorPreset[EPresetsColorIdx::SelectionColor];
            highlightColor.setAlpha(item_consts::khighlightAlpha);
            painter->save();
            QPen highlightPen(highlightColor);
            highlightPen.setWidthF(item_consts::khighlightStroke);
            highlightPen.setCosmetic(true);
            painter->setPen(highlightPen);
            painter->setBrush(Qt::NoBrush);
            painter->drawRect(bounding_rect_unselected());
            painter->restore();
        }

        this->paint_selectable(painter, option, widget);
    }

    // A group must always sit BEHIND its members (it's a background
    // fill, see GroupCommand's z-value handling in commands.cpp) -
    // letting the stock bring-to-front-on-select behavior
    // (ItemMixin::on_selected_change()) run for a GroupItem the same as
    // for any other item would cover its own children with the fill the
    // instant it's clicked. Groups don't participate in that per-item
    // z-reordering at all (same reasoning as MultiSelectItem's identical
    // no-op override, selector.h) - raising a selected group's whole
    // cluster (fill + members) together is instead handled ONE level up,
    // generically, by CanvasScene::raise_selection_to_front() (which
    // expands a selected GroupItem into group+members specifically so
    // this doesn't need its own copy of that logic here).
    void on_selected_change(bool value) override { Q_UNUSED(value) }

protected:
    QVariant itemChange(GraphicsItemChange change,
                        const QVariant& value) override
    {
        // Only for a plain Qt-native body drag (ItemIsMovable) - during
        // an active resize/rotate handle drag of THIS item directly,
        // activeMode_ is already ScaleMode/RotateMode and every
        // member already gets its OWN independent set_scale()/
        // set_rotation() call in the very same loop (see
        // selection_action_items() above feeding SelectableMixin's
        // handle code, selector.h) - activeMode_ == NoneMode is exactly
        // "not mid-handle-drag of ME", i.e. a real independent body drag.
        // !scalingOrRotating_ covers the OTHER case: THIS group being
        // scaled/rotated not as the directly-grabbed item but as a
        // nested descendant of one (selection_action_items() is
        // recursive - my own set_scale()/set_rotation() override sets
        // this flag around the same anchor-compensating setPos() that
        // would otherwise look like a plain move here). Without it, my
        // children would get double-transformed: once correctly via
        // their OWN entry in that same recursive list, and again via
        // this cascade's plain moveBy() (which doesn't even apply the
        // scale/rotation, just a position delta - confirmed via testing:
        // resized fine but children didn't resize, everything ended up
        // wrong). !autoExpanding_ - see fit_to_contain_children() above:
        // that method's own setPos() is repositioning the group TO catch
        // up with a member that already moved, not a body drag that
        // should carry members along.
        if (change == QGraphicsItem::ItemPositionChange && this->scene()
            && active_mode() == EItemMode::NoneMode && !autoExpanding_
            && !scalingOrRotating_) {
            const QPointF delta = value.toPointF() - this->pos();
            if (!delta.isNull()) {
                FLOG_DEBUG(
                    familiar::log::Ch::Items,
                    "GroupItem::itemChange() {} uid={} ItemPositionChange "
                    "delta=({},{}) selected={} - cascading to {} "
                    "children",
                    to_string(),
                    uid().toString(QUuid::WithoutBraces).toStdString(),
                    delta.x(),
                    delta.y(),
                    this->isSelected(),
                    resolve_children().size());
                // begin/end_group_batch(): tells PixmapItem::itemChange()
                // that an attached note sharing this
                // group's membership is ALREADY being carried along by
                // THIS cascade (or, several stack frames up, by an
                // ancestor group's own cascade in the nested case) - its
                // own separate attach-cascade must not ALSO move it.
                auto* scene = dynamic_cast<CanvasScene*>(this->scene());
                if (scene) {
                    scene->begin_group_batch();
                }
                for (QGraphicsItem* child : resolve_children()) {
                    // A rubber-band sweep (or ctrl+click accumulation)
                    // can select this group AND, independently, one of
                    // its own members at the same time - Qt has no
                    // notion of group membership, it just tests each
                    // item's shape on its own. A child in that state is
                    // ALREADY being carried along by Qt's own native
                    // "move every selected+movable item together" body-
                    // drag behavior; shifting it again here would double-
                    // apply the same delta and make the drag jitter. Only
                    // explicitly move children that aren't independently
                    // selected - Qt is already handling those.
                    auto* baseItem = dynamic_cast<IBaseItem*>(child);
                    const bool skip = child->isSelected()
                                      && (child->flags()
                                          & QGraphicsItem::ItemIsMovable);
                    FLOG_DEBUG(
                        familiar::log::Ch::Items,
                        "  child uid={} type={} selected={} movable={} -> {}",
                        baseItem ? baseItem->uid()
                                       .toString(QUuid::WithoutBraces)
                                       .toStdString()
                                 : "?",
                        baseItem ? baseItem->get_type() : "?",
                        child->isSelected(),
                        bool(child->flags() & QGraphicsItem::ItemIsMovable),
                        skip ? "SKIP (Qt native)" : "moveBy (explicit)");
                    if (skip) {
                        continue;
                    }
                    child->moveBy(delta.x(), delta.y());
                }
                if (scene) {
                    scene->end_group_batch();
                }
            }
        }
        // NOT QGraphicsRectItem::itemChange() directly - SelectableMixin
        // has its own itemChange() override (selector.h) that reacts to
        // ItemSelectedChange (bring-to-front-on-select/push-behind-on-
        // deselect, via ItemMixin::on_selected_change()); calling the Qt
        // base directly here would silently skip that for every group.
        return SelectableMixin<GroupItem, QGraphicsRectItem>::itemChange(change,
                                                                         value);
    }

private:
    QRectF localRect_;
    QColor fillColor_;
    QList<QUuid> childIds_;
    // NOLINTNEXTLINE(misc-no-recursion) terminates: see `seen`
    void apply_effective_lock(bool ancestorLocked,
                              QSet<const GroupItem*>& seen)
    {
        if (seen.contains(this)) {
            FLOG_WARN(familiar::log::Ch::Items,
                      "GroupItem::apply_effective_lock(): membership cycle "
                      "back at {} uid={} - not descending again",
                      to_string(),
                      uid().toString(QUuid::WithoutBraces).toStdString());
            return;
        }
        seen.insert(this);
        const bool effective = ancestorLocked || locked_;
        for (QGraphicsItem* child : resolve_children()) {
            child->setFlag(QGraphicsItem::ItemIsSelectable, !effective);
            child->setFlag(QGraphicsItem::ItemIsMovable, !effective);
            if (auto* childGroup = dynamic_cast<GroupItem*>(child)) {
                childGroup->apply_effective_lock(effective, seen);
            }
        }
    }

    QList<QGraphicsItem*> resolvedChildren_;
    bool resolvedChildrenDirty_ = true;
    bool autoExpanding_ = false;
    bool scalingOrRotating_ = false;
    bool locked_ = false;
    bool dragDropEnabled_ = true;
    bool highlighted_ = false;
};

// Displayed instead of an item that couldn't be loaded from a save file.
// Won't itself be saved; the original item's data is preserved unless this
// stand-in gets deleted or the file is saved again.
class ErrorItem : public ItemMixin<ErrorItem, QGraphicsTextItem>
{
    const std::string type = "error"; // static constexpr
    // The uid of the manifest item this stand-in couldn't load (see
    // docs/fml_format_design.md §5.1/§6) - preserved so a re-save doesn't
    // mint a new identity for data that's otherwise round-tripped as-is.
    // Null if unknown (e.g. the manifest item itself was malformed).
    QUuid originalUid_;

public:
    const QUuid& original_uid_value() const { return originalUid_; }
    void set_original_uid(const QUuid& uid) { originalUid_ = uid; }

    ErrorItem(const QString& text = QString(),
              QGraphicsTextItem* parent = nullptr)
        : ItemMixin<ErrorItem, QGraphicsTextItem>(parent)
    {
        setPlainText(text.isEmpty() ? QStringLiteral("Text") : text);
        init_selectable();
        auto colorPreset
            = SettingsHandler::get_instance()->get_current_color_preset();
        setDefaultTextColor(colorPreset[EPresetsColorIdx::TextColor]);
        FLOG_DEBUG(familiar::log::Ch::Items, "Initialized {}", to_string());
    }

    bool is_image() const override { return false; }
    std::string get_type() const override { return type; }
    bool is_editable() override { return false; }

    QString to_string() const
    {
        return QString("Error \"%1\"")
            .arg(this->toPlainText().left(item_consts::kdebugLabelChars));
    }

    static ErrorItem* create_from_data(const QVariantMap& data = QVariantMap())
    {
        return new ErrorItem(data.value(QStringLiteral("text")).toString());
    }

    bool contains(const QPointF& point) const override
    {
        return this->boundingRect().contains(point);
    }

    void paint(QPainter* painter,
               const QStyleOptionGraphicsItem* option,
               QWidget* widget) override
    {
        painter->setPen(Qt::NoPen);
        painter->setBrush(QBrush(QColor(item_consts::kerrorRed, 0, 0)));
        // NOLINTNEXTLINE(bugprone-parent-virtual-call) text's own rect
        painter->drawRect(QGraphicsTextItem::boundingRect());
        QStyleOptionGraphicsItem updatedOption(*option);
        updatedOption.state = QStyle::State_Enabled;
        // NOLINTNEXTLINE(bugprone-parent-virtual-call) draws the text
        QGraphicsTextItem::paint(painter, &updatedOption, widget);
        this->paint_selectable(painter, option, widget);
    }

    void update_from_data()
    {
        // TODOLATER: kwargs-driven data loading isn't wired up yet;
        // Python sets original_uid/pos/z/scale/rotation from the
        // loaded data here.
    }

    IBaseItem* create_copy() override
    {
        auto* newItem = new ErrorItem(this->toPlainText());
        newItem->setPos(this->pos());
        newItem->setZValue(this->zValue());
        newItem->setScale(this->scale());
        newItem->setRotation(this->rotation());
        return newItem;
    }

    // Never display error messages flipped.
    qreal flip() const override { return 1; }

    // Never flip error messages.
    void do_flip(bool vertical, const QPointF& anchor) override
    {
        Q_UNUSED(vertical);
        Q_UNUSED(anchor);
    }

    void enter_crop_mode() override
    {
        Q_ASSERT_X(false, "ErrorItem::enter_crop_mode", "Should not be called");
    }

    void copy_to_clipboard(QClipboard* clipboard)
    {
        clipboard->setText(this->toPlainText());
    }
};


#endif // MOVEITEM_H
