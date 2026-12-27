#include "fml_archive.h"

#include "canvasscene.h"
#include "fileio.h"
#include "moveitem.h"
#include "modelitem.h"

#include "miniz.h"
#include "miniz_zip.h"

#include <QAbstractGraphicsShapeItem>
#include <QDataStream>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QHashFunctions>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QList>
#include <QMap>
#include <QPointF>
#include <QRectF>
#include <QSaveFile>
#include <QSet>
#include <QStringView>
#include <QUuid>
#include <QVariantMap>
#include <QtAssert>
#include <QtContainerFwd>
#include <QtTypes>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <miniz_common.h>
#include <optional>

#include "log/log.h"
using namespace familiar::log;

// ============================================================================
// Manifest DTOs and JSON (de)serialization.
//
// Per docs/fml_format_design.md §7.1, Qt JSON types (QJsonDocument/Object/
// Array/Value) never leave this file. Everything outside this translation
// unit deals in the plain structs below - swapping the JSON backend later
// means rewriting only write_manifest()/parse_manifest().
// ============================================================================

namespace {

constexpr int kformatVersion = 1;
const char kformatMagic[] = "familiar";
const unsigned char kzipMagic[4] = {'P', 'K', 0x03, 0x04};

// ── Format versioning ────────────────────────────────────────────────
// Documented in docs/fml_format_design.md §6 but never implemented until
// now - mirrors settings.json's analogous mechanism in
// core/settingshandler.cpp (applySettingsMigrations()/
// settingsMigrations()), applied here to manifest.json instead. A
// formatVersion newer than kFormatVersion is still a hard load refusal
// (see the check in parse_manifest() below, unchanged) - unlike
// settings.json, this is a user's actual artwork, not just preferences,
// so silently best-effort-loading a schema we don't fully understand is
// the wrong tradeoff here.
//
// {fromVersion: transform} - migrations[N] rewrites `root` (the parsed
// manifest.json object, before any of its fields are read into Manifest/
// ManifestItem) from formatVersion N to N+1 in place; applyFormatMigrations()
// below runs every migration from the document's own formatVersion up to
// kFormatVersion in ascending order. Empty for now - kFormatVersion has
// never been bumped, so there's nothing real to migrate from yet. Only
// bump kFormatVersion, and add an entry here, for a change that breaks
// reading old data (a renamed/restructured/reinterpreted field) - purely
// additive fields don't need one, since unknown fields are already
// ignored on read (§6, "Незнакомое поле JSON — молча игнорировать").
const QMap<int, std::function<void(QJsonObject&)>>& format_migrations()
{
    static const QMap<int, std::function<void(QJsonObject&)>> migrations = {
        // {1, [](QJsonObject& root) { ... }},
    };
    return migrations;
}

void apply_format_migrations(QJsonObject& root, int fromVersion)
{
    const auto& migrations = format_migrations();
    for (int v = fromVersion; v < kformatVersion; ++v) {
        auto it = migrations.find(v);
        if (it != migrations.end()) {
            it.value()(root);
        }
    }
    root[QStringLiteral("formatVersion")] = kformatVersion;
}

struct ManifestItem
{
    QUuid id;
    QString type;
    qreal x = 0;
    qreal y = 0;
    qreal z = 0;
    qreal scale = 1;
    qreal rotation = 0;
    int flip = 1;
    QString image; // empty for non-pixmap items
    QVariantMap data;
};

struct Manifest
{
    int formatVersion = kformatVersion;
    QString appVersion;
    // The scene's remembered bounding rect (CanvasScene::
    // remembered_bounding_rect()) - empty if the scene never had content.
    // Round-tripped so a project saved with zero items still shows its
    // old "empty space" frame instead of looking brand-new on reload.
    QRectF sceneBoundingRect;
    QList<ManifestItem> items;
};

QByteArray write_manifest(const Manifest& manifest)
{
    QJsonObject root;
    root[QStringLiteral("format")] = QString::fromLatin1(kformatMagic);
    root[QStringLiteral("formatVersion")] = manifest.formatVersion;
    root[QStringLiteral("appVersion")] = manifest.appVersion;

    QJsonObject sceneObj;
    if (!manifest.sceneBoundingRect.isEmpty()) {
        sceneObj[QStringLiteral("boundingRect")]
            = QJsonArray{manifest.sceneBoundingRect.x(),
                         manifest.sceneBoundingRect.y(),
                         manifest.sceneBoundingRect.width(),
                         manifest.sceneBoundingRect.height()};
    }
    root[QStringLiteral("scene")] = sceneObj;

    QJsonArray items;
    for (const ManifestItem& item : manifest.items) {
        QJsonObject obj;
        obj[QStringLiteral("id")] = item.id.toString(QUuid::WithoutBraces);
        obj[QStringLiteral("type")] = item.type;
        obj[QStringLiteral("x")] = item.x;
        obj[QStringLiteral("y")] = item.y;
        obj[QStringLiteral("z")] = item.z;
        obj[QStringLiteral("scale")] = item.scale;
        obj[QStringLiteral("rotation")] = item.rotation;
        obj[QStringLiteral("flip")] = item.flip;
        if (!item.image.isEmpty()) {
            obj[QStringLiteral("image")] = item.image;
        }
        obj[QStringLiteral("data")] = QJsonObject::fromVariantMap(item.data);
        items.append(obj);
    }
    root[QStringLiteral("items")] = items;

    return QJsonDocument(root).toJson(QJsonDocument::Indented);
}

// Returns nullopt on a fatal problem (not JSON, not a familiar manifest,
// or from a formatVersion we don't understand yet) with `error` set.
// A manifest item with a missing/duplicate id is not fatal - see the
// per-item warning below (docs/fml_format_design.md §5.1).
//
// Everything this reports goes to `itemRepairs`, not itemErrors: the
// only messages it produces come from the two sanitize passes below,
// which fix an item in place rather than drop it.
std::optional<Manifest> parse_manifest(const QByteArray& json,
                                       QString& error,
                                       QStringList& itemRepairs)
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(json, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        error = QStringLiteral("Invalid manifest.json: %1")
                    .arg(parseError.errorString());
        FLOG_ERROR(Ch::IO, "{}", error);
        return std::nullopt;
    }
    if (!doc.isObject()) {
        error = QStringLiteral("manifest.json is not a JSON object");
        FLOG_ERROR(Ch::IO, "{}", error);
        return std::nullopt;
    }

    QJsonObject root = doc.object();

    if (root.value(QStringLiteral("format")).toString()
        != QString::fromLatin1(kformatMagic)) {
        error = QStringLiteral(
            "Not a familiar project file (missing format marker)");
        FLOG_ERROR(Ch::IO, "{}", error);
        return std::nullopt;
    }

    const int formatVersion
        = root.value(QStringLiteral("formatVersion")).toInt(-1);
    if (formatVersion <= 0 || formatVersion > kformatVersion) {
        error = QStringLiteral("This file was created by a newer version of "
                               "familiar (formatVersion %1)")
                    .arg(formatVersion);
        FLOG_ERROR(Ch::IO, "{}", error);
        return std::nullopt;
    }
    // No-op today (formatVersion is always already kFormatVersion, since
    // it's never been bumped) - see applyFormatMigrations() above for why
    // this is here regardless.
    if (formatVersion < kformatVersion) {
        apply_format_migrations(root, formatVersion);
    }

    // Before anything reads the item list: a cycle in the group graph is
    // an infinite loop in GroupItem's ancestor walks, not a cosmetic
    // problem - see sanitize_item_graph()'s own comment.
    itemRepairs += FmlArchive::sanitize_item_graph(root);
    // Same for the transform numbers: nothing downstream of here checks
    // them either, and a scale of 0 is not recoverable by hand once it
    // is in - see the definition's own comment.
    itemRepairs += FmlArchive::sanitize_item_transforms(root);

    Manifest manifest;
    manifest.formatVersion = kformatVersion;
    manifest.appVersion = root.value(QStringLiteral("appVersion")).toString();

    QJsonArray boundingRect = root.value(QStringLiteral("scene"))
                                  .toObject()
                                  .value(QStringLiteral("boundingRect"))
                                  .toArray();
    if (boundingRect.size() == 4) {
        manifest.sceneBoundingRect = QRectF(boundingRect[0].toDouble(),
                                            boundingRect[1].toDouble(),
                                            boundingRect[2].toDouble(),
                                            boundingRect[3].toDouble());
    }

    QSet<QUuid> seenIds;
    const QJsonArray items = root.value(QStringLiteral("items")).toArray();
    for (const auto& v : items) {
        const QJsonObject obj = v.toObject();
        ManifestItem item;

        QUuid id = QUuid::fromString(obj.value(QStringLiteral("id")).toString());
        if (id.isNull() || seenIds.contains(id)) {
            FLOG_WARN(Ch::IO,
                      "manifest.json item has a missing or duplicate id; "
                      "generating a new one");
            id = QUuid::createUuid();
        }
        seenIds.insert(id);

        item.id = id;
        item.type = obj.value(QStringLiteral("type")).toString();
        item.x = obj.value(QStringLiteral("x")).toDouble();
        item.y = obj.value(QStringLiteral("y")).toDouble();
        item.z = obj.value(QStringLiteral("z")).toDouble();
        item.scale = obj.value(QStringLiteral("scale")).toDouble(1.0);
        item.rotation = obj.value(QStringLiteral("rotation")).toDouble();
        item.flip = obj.value(QStringLiteral("flip")).toInt(1);
        item.image = obj.value(QStringLiteral("image")).toString();
        item.data = obj.value(QStringLiteral("data")).toObject().toVariantMap();

        manifest.items.append(item);
    }

    return manifest;
}

// RAII for mz_zip_archive. miniz's C API needs an explicit matching
// mz_zip_writer_end()/mz_zip_reader_end() call, and save()/load() below
// each have several early-return error paths; binding the call to scope
// removes the need to get every one of those right by hand. Both _end()
// functions are safe to call even if init (below) was never reached or
// failed - they check the archive's internal state and no-op.
class ZipWriter
{
public:
    ZipWriter() = default;
    ~ZipWriter() { mz_zip_writer_end(&archive_); }

    ZipWriter(const ZipWriter&) = delete;
    ZipWriter& operator=(const ZipWriter&) = delete;
    ZipWriter(ZipWriter&&) = delete;
    ZipWriter& operator=(ZipWriter&&) = delete;

    bool init_heap() { return mz_zip_writer_init_heap(&archive_, 0, 0); }
    mz_zip_archive* get() { return &archive_; }

private:
    mz_zip_archive archive_{};
};

class ZipReader
{
public:
    ZipReader() = default;
    ~ZipReader() { mz_zip_reader_end(&archive_); }

    ZipReader(const ZipReader&) = delete;
    ZipReader& operator=(const ZipReader&) = delete;
    ZipReader(ZipReader&&) = delete;
    ZipReader& operator=(ZipReader&&) = delete;

    bool init_mem(const void* mem, size_t size)
    {
        return mz_zip_reader_init_mem(&archive_, mem, size, 0);
    }
    mz_zip_archive* get() { return &archive_; }

private:
    mz_zip_archive archive_{};
};

bool looks_like_zip(QFile& file)
{
    const QByteArray header = file.peek(4);
    return header.size() == 4
           && std::memcmp(header.constData(), kzipMagic, 4) == 0;
}

// ============================================================================
// Legacy pre-zip .fml reader (docs/fml_format_design.md §10). The format
// this reads from was written by fml_file_buffer.h's save_to_file() /
// CanvasScene::fml_payload(); both fml_payload() and CanvasView::addImage()
// were stubs that never actually produced or consumed image data, so no
// real file with content is known to exist for this branch - it exists as
// a safety net, not a verified-working migration path.
// ============================================================================

FmlResult load_legacy(QFile& file, CanvasScene* scene, ThreadedIO* worker)
{
    FmlResult result;

    QDataStream stream(&file);

    qint16 count = 0;
    stream >> count;
    if (stream.status() != QDataStream::Ok || count < 0) {
        result.error = QStringLiteral("Not a valid familiar project file");
        FLOG_ERROR(Ch::IO, "{}", result.error);
        return result;
    }

    if (worker) {
        emit worker->begin_processing(count);
    }

    for (int i = 0; i < count; ++i) {
        if (worker && worker->is_canceled()) {
            break;
        }

        QPointF scenePos;
        stream >> scenePos;
        qint32 h = 0;
        qint32 w = 0;
        stream >> h >> w;
        QRectF br;
        stream >> br;
        quint16 format = 0;
        stream >> format;
        quint64 size = 0;
        stream >> size;

        if (stream.status() != QDataStream::Ok) {
            result.itemErrors.append(
                QStringLiteral("Item %1: truncated file").arg(i));
            FLOG_WARN(Ch::IO, "load_legacy: item {} truncated file", i);
            break;
        }

        const QByteArray compressed = file.read(static_cast<qint64>(size));
        const QByteArray raw = qUncompress(compressed);
        if (raw.isEmpty() && size > 0) {
            result.itemErrors.append(
                QStringLiteral("Item %1: could not decompress image data")
                    .arg(i));
            FLOG_WARN(Ch::IO,
                      "load_legacy: item {} could not decompress image data",
                      i);
            if (worker) {
                emit worker->progress(i);
            }
            continue;
        }

        // Own buffer + memcpy, NOT the (const uchar*, w, h, format)
        // QImage constructor this used to use. That one neither copies nor
        // knows how big the buffer is: it derives bytesPerLine from w and
        // format, and the copy() that followed then read h*bytesPerLine
        // bytes - while w, h and format all come straight off the stream
        // above, unvalidated. A file declaring larger dimensions than it
        // carries data for read past the end of `raw`, in a loader whose
        // input is by definition untrusted.
        //
        // isNull() rejects a bogus format value (it is a quint16 from the
        // file, cast to an enum) and zero dimensions; the size comparison
        // rejects the dimensions/data mismatch. Deliberately >=, not ==:
        // extra trailing bytes loaded fine before and still do, only a
        // short buffer is now refused instead of overread. bytesPerLine
        // stays QImage's own (aligned) value rather than whatever the
        // writer used - same as before, and see the comment above for why
        // no real file with content is known to exist here anyway.
        QImage image(w, h, QImage::Format(format));
        if (image.isNull() || raw.size() < image.sizeInBytes()) {
            result.itemErrors.append(
                QStringLiteral("Item %1: image data does not match its "
                               "declared size/format")
                    .arg(i));
            FLOG_WARN(Ch::IO,
                      "load_legacy: item {} image data does not match its "
                      "declared size/format (w={} h={} format={} bytes={})",
                      i,
                      w,
                      h,
                      format,
                      raw.size());
            if (worker) {
                emit worker->progress(i);
            }
            continue;
        }
        std::memcpy(image.bits(),
                    raw.constData(),
                    static_cast<size_t>(image.sizeInBytes()));

        QVariantMap itemData;
        itemData[QStringLiteral("type")] = QStringLiteral("pixmap");
        itemData[QStringLiteral("image")] = image;
        itemData[QStringLiteral("x")] = scenePos.x();
        itemData[QStringLiteral("y")] = scenePos.y();
        scene->add_item_later(itemData, false);

        if (worker) {
            emit worker->progress(i);
        }
    }

    return result;
}

} // namespace

// A .fml's group-membership graph has to be a forest. GroupItem climbs it
// with plain unguarded walks - `for (a = this; a; a = find_owning_group(a))`
// in fit_to_contain_children() and paint(), the same shape in
// apply_lock_to_children() (moveitem.h) - so a cycle there is not a wrong
// picture, it is an infinite loop: a group containing itself, or A
// containing B while B contains A, hangs the application on load (a repro
// had to be killed on a 25s timeout). Nothing in the UI can build such a
// graph - every grouping path goes through CanvasScene, which keeps a
// single owner per item - but a truncated, corrupted or deliberately
// crafted file can, and the loader otherwise only ever checked ids for
// duplicates.
//
// Deliberately operating on the raw manifest JSON rather than on the
// parsed Manifest: this is the untrusted shape, straight out of the
// archive, and it is what a test can hand over verbatim.
//
// The offending MEMBERSHIPS are dropped, not the items: the file still
// opens, the affected pictures simply end up ungrouped, and every drop is
// reported through FmlResult::itemErrors like any other per-item problem.
// Same treatment for "attached_to", whose chain is walked the same way
// (CanvasScene::would_create_attach_cycle() guards its own walk, but
// nothing ever validated the stored value).
//
// A child id no manifest item claims is left alone: it cannot resolve,
// cannot close a cycle, and resolve_children() already ignores it.
namespace {

// Upper bounds on what a single archive entry is allowed to expand to.
//
// mz_zip_reader_extract_to_heap() takes the uncompressed size straight
// out of the zip's own central directory and allocates that much before
// inflating anything, so an entry that merely CLAIMS to be enormous is
// enough: deflate reaches roughly 1032:1 on uniform data, which turns a
// 1.5MB .fml into ~1.8GB of RSS and a ten-second hang (measured). The
// size has to be checked BEFORE the allocation, which means asking
// mz_zip_reader_file_stat() first - extract_to_heap() itself offers no
// ceiling parameter.
//
// Items/image_allocation_limit deliberately NOT reused here: that one
// caps the DECODED image inside Qt's own decoder
// (QImageReader::setAllocationLimit(), core/settings.cpp), which this
// path never reaches - the memory is gone while the bytes are still
// compressed input.
//
// Both limits are also what makes the size_t -> int narrowing below safe
// by construction: 1GiB and 64MiB are each well under INT_MAX, so
// QByteArray's and QImage::loadFromData()'s int lengths cannot overflow.
constexpr mz_uint64 kmaxImageEntryBytes = 1024ULL * 1024 * 1024;
// A manifest is JSON text; 64MiB is hundreds of thousands of items.
constexpr mz_uint64 kmaxManifestBytes = 64ULL * 1024 * 1024;

// How far an image entry is allowed to expand relative to its stored
// size. This catches what the absolute limit above cannot: a bomb sized
// just under kMaxImageEntryBytes passes the size check, but it still
// needs an enormous ratio to exist at all.
//
// Safe to keep tight because save() stores images with
// MZ_NO_COMPRESSION (ratio 1:1), and the formats involved - JPEG, PNG,
// GIF - are already compressed, so deflate over them wins percent, not
// multiples. 10:1 leaves room for a third-party writer that does
// compress its entries while still being orders of magnitude below what
// a bomb needs.
//
// Deliberately NOT applied to manifest.json: write_manifest()'s output
// goes in with MZ_DEFAULT_LEVEL, and JSON text legitimately compresses
// five- to fifteen-fold. The absolute limit is the only usable check
// there.
constexpr mz_uint64 kmaxImageEntryRatio = 10;

// What the archive itself declares about entry `index`, or std::nullopt
// if its header cannot be read. Nothing is allocated.
struct EntrySizes
{
    mz_uint64 uncompressed = 0;
    mz_uint64 compressed = 0;
};

std::optional<EntrySizes> entry_sizes(mz_zip_archive* zip, int index)
{
    mz_zip_archive_file_stat stat;
    if (!mz_zip_reader_file_stat(zip, static_cast<mz_uint>(index), &stat)) {
        return std::nullopt;
    }
    return EntrySizes{.uncompressed = stat.m_uncomp_size,
                      .compressed = stat.m_comp_size};
}

// Ceilings for the transform fields, used by sanitize_item_transforms()
// below. The point of them is arithmetic, not taste: the largest number
// JSON can carry is ~1.8e308, and a scale or a coordinate anywhere near
// that overflows to inf the moment it is multiplied by an item's own
// size, after which the inf propagates through every bounding-rect,
// anchor and scene-index computation that touches the item.
//
// Both are far above anything the interactive paths can produce - scale
// comes from a drag measured against the item's current size, and the
// scene's own coordinates stay within a few hundred thousand units even
// for a very large board - so a real project never meets either.
constexpr double kmaxItemScale = 1e6;
constexpr double kmaxSceneCoord = 1e9;
constexpr double kfullTurnDegrees = 360.0;

} // namespace

QStringList FmlArchive::sanitize_item_graph(QJsonObject& root)
{
    const QString childIdsKey = QStringLiteral("child_ids");
    const QString attachedToKey = QStringLiteral("attached_to");
    const QString dataKey = QStringLiteral("data");

    QStringList reports;
    const auto reportDrop = [&reports](const QString& what, const QString& id) {
        const QString message = QStringLiteral("%1 for item %2").arg(what, id);
        reports.append(message);
        FLOG_WARN(Ch::IO, "FmlArchive::load: {}", message);
    };

    // Walk up from `from`; reaching `target` means the new edge
    // target -> from would close a loop. Both maps below are kept acyclic
    // at every insertion, so this always terminates.
    const auto closesCycle = [](const QHash<QString, QString>& edges,
                                 const QString& from,
                                 const QString& target) {
        QString cursor = from;
        while (!cursor.isEmpty()) {
            if (cursor == target) {
                return true;
            }
            cursor = edges.value(cursor);
        }
        return false;
    };

    // Not const: the QJsonValueRef loops below write back through it.
    // NOLINTNEXTLINE(misc-const-correctness)
    QJsonArray items = root.value(QStringLiteral("items")).toArray();

    // child id -> the group that owns it, built claim by claim so the
    // first claim wins and every later one is corruption.
    QHash<QString, QString> ownerOf;
    for (QJsonValueRef itemRef : items) {
        QJsonObject item = itemRef.toObject();
        if (item.value(QStringLiteral("type")).toString()
            != QStringLiteral("group")) {
            continue;
        }
        const QString groupId = item.value(QStringLiteral("id")).toString();
        QJsonObject data = item.value(dataKey).toObject();
        const QJsonArray stored = data.value(childIdsKey).toArray();
        QJsonArray kept;
        for (const auto& v : stored) {
            const QString child = v.toString();
            if (child.isEmpty()) {
                continue; // apply_extra_save_data() drops these anyway
            }
            if (child == groupId) {
                reportDrop(QStringLiteral("Dropped a group that contained itself"),
                       groupId);
                continue;
            }
            if (ownerOf.contains(child)) {
                reportDrop(QStringLiteral("Dropped a second group membership "
                                      "(already owned elsewhere)"),
                       child);
                continue;
            }
            if (closesCycle(ownerOf, groupId, child)) {
                reportDrop(QStringLiteral(
                           "Dropped a group membership that formed a cycle"),
                       child);
                continue;
            }
            ownerOf.insert(child, groupId);
            kept.append(v);
        }
        if (kept.size() != stored.size()) {
            data[childIdsKey] = kept;
            item[dataKey] = data;
            itemRef = item;
        }
    }

    // attachee id -> what it is attached to, same invariant.
    QHash<QString, QString> attachedTo;
    for (QJsonValueRef itemRef : items) {
        QJsonObject item = itemRef.toObject();
        QJsonObject data = item.value(dataKey).toObject();
        const QString target = data.value(attachedToKey).toString();
        if (target.isEmpty()) {
            continue;
        }
        const QString id = item.value(QStringLiteral("id")).toString();
        const bool selfAttached = target == id;
        if (selfAttached || closesCycle(attachedTo, target, id)) {
            reportDrop(selfAttached
                       ? QStringLiteral("Dropped an item attached to itself")
                       : QStringLiteral(
                             "Dropped an attachment that formed a cycle"),
                   id);
            data.remove(attachedToKey);
            item[dataKey] = data;
            itemRef = item;
            continue;
        }
        attachedTo.insert(id, target);
    }

    if (!reports.isEmpty()) {
        root[QStringLiteral("items")] = items;
    }
    return reports;
}

QStringList FmlArchive::sanitize_item_transforms(QJsonObject& root)
{
    QStringList reports;
    const auto report = [&reports](const QString& what, const QString& id) {
        const QString message = QStringLiteral("%1 for item %2").arg(what, id);
        reports.append(message);
        FLOG_WARN(Ch::IO, "FmlArchive::load: {}", message);
    };

    // Not const: the QJsonValueRef loop below writes back through it.
    // NOLINTNEXTLINE(misc-const-correctness)
    QJsonArray items = root.value(QStringLiteral("items")).toArray();

    // Tracked separately from `reports`: the rotation normalization
    // below rewrites the value without reporting anything, so an empty
    // report list does not mean the array is unchanged.
    bool changed = false;

    for (QJsonValueRef itemRef : items) {
        QJsonObject item = itemRef.toObject();
        const QString id = item.value(QStringLiteral("id")).toString();
        bool itemChanged = false;

        // CanvasScene::create_item_from_data() applies this with
        // QGraphicsItem::setScale(), not BaseItemMixin::set_scale(), so
        // the "refuse a non-positive scale" guard in the latter never
        // sees a value that arrived from a file. Zero is the worse of
        // the two: every later handle-driven scale is computed as
        // scale_orig_factor() * factor, which stays zero forever, so the
        // picture cannot be scaled back by hand at all - only "Reset
        // scale" gets it out. 1.0 rather than the nearest legal value
        // because there is no meaningful minimum to snap to.
        const QJsonValue scaleValue = item.value(QStringLiteral("scale"));
        if (!scaleValue.isUndefined()) {
            const double scale = scaleValue.toDouble(1.0);
            double usable = scale;
            if (!(scale > 0)) {
                usable = 1.0;
                report(QStringLiteral("Reset a non-positive scale"), id);
            } else if (scale > kmaxItemScale) {
                usable = kmaxItemScale;
                report(QStringLiteral("Clamped an out-of-range scale"), id);
            }
            if (usable != scale) {
                item[QStringLiteral("scale")] = usable;
                itemChanged = true;
            }
        }

        // Folded into [0, 360) because the cursor logic reads rotation()
        // as if it already were - is_edge_vertical() and
        // get_diag_cursor() (selector.h) both test it against fixed
        // sector ranges, which a negative or >360 angle silently misses.
        //
        // Deliberately NOT reported: set_rotation() stores whatever it
        // is given, so a -90 or a 450 in the file is ordinary output
        // from a previous session, not corruption. Folding is lossless
        // either way - the item ends up pointing the same direction.
        const QJsonValue rotationValue = item.value(QStringLiteral("rotation"));
        if (!rotationValue.isUndefined()) {
            const double rotation = rotationValue.toDouble();
            double usable = std::fmod(rotation, kfullTurnDegrees);
            if (usable < 0) {
                usable += kfullTurnDegrees;
            }
            if (usable != rotation) {
                item[QStringLiteral("rotation")] = usable;
                itemChanged = true;
            }
        }

        const QString coordKeys[] = {QStringLiteral("x"),
                                     QStringLiteral("y"),
                                     QStringLiteral("z")};
        for (const QString& key : coordKeys) {
            const QJsonValue value = item.value(key);
            if (value.isUndefined()) {
                continue;
            }
            const double coord = value.toDouble();
            const double usable
                = std::clamp(coord, -kmaxSceneCoord, kmaxSceneCoord);
            if (usable != coord) {
                item[key] = usable;
                itemChanged = true;
                report(QStringLiteral("Clamped an out-of-range %1").arg(key),
                       id);
            }
        }

        if (itemChanged) {
            itemRef = item;
            changed = true;
        }
    }

    if (changed) {
        root[QStringLiteral("items")] = items;
    }
    return reports;
}


// ============================================================================
// FmlArchive
// ============================================================================

FmlResult FmlArchive::save(CanvasScene* scene,
                           const QRectF& canvasRect,
                           const QString& filename,
                           ThreadedIO* worker)
{
    FmlSnapshot snapshot;
    if (!capture(scene, canvasRect, snapshot, worker)) {
        // Cancelled. Don't write anything to disk - the previous file
        // (if any) stays untouched. Mirrors ImageImportSession::run()'s
        // silent-stop-on-cancel convention (empty error, no dialog).
        return {};
    }
    return write(snapshot, filename);
}

bool FmlArchive::capture(CanvasScene* scene,
                         const QRectF& canvasRect,
                         FmlSnapshot& snapshot,
                         ThreadedIO* worker,
                         Encode encode)
{
    QList<QGraphicsItem*> items = scene->items_for_save();

    Manifest manifest;
#ifdef FAMILIAR_VERSION_STRING
    manifest.appVersion = QStringLiteral(FAMILIAR_VERSION_STRING);
#endif
    manifest.sceneBoundingRect = canvasRect;

    if (worker) {
        emit worker->begin_processing(static_cast<int>(items.size()));
    }

    for (int i = 0; i < items.size(); ++i) {
        if (worker && worker->is_canceled()) {
            return false;
        }

        auto* baseItem = dynamic_cast<IBaseItem*>(items[i]);
        Q_ASSERT_X(baseItem, "FmlArchive::capture", "item is not an IBaseItem");

        ManifestItem mi;
        mi.id = baseItem->uid();
        mi.type = QString::fromStdString(baseItem->get_type());
        mi.x = items[i]->pos().x();
        mi.y = items[i]->pos().y();
        mi.z = items[i]->zValue();
        mi.scale = items[i]->scale();
        mi.rotation = items[i]->rotation();
        mi.flip = (baseItem->flip() == -1) ? -1 : 1;
        mi.data = baseItem->get_extra_save_data();

        const QString idStr = mi.id.toString(QUuid::WithoutBraces);

        if (auto* model = dynamic_cast<ModelItem*>(items[i])) {
            const QString archiveName = QStringLiteral("models/%1.glb").arg(idStr);
            mi.data[QStringLiteral("model")] = archiveName;
            snapshot.models.append({archiveName, idStr, model->model_bytes()});
        }

        // GifItem checked BEFORE PixmapItem: it IS one (inherits it), so
        // the PixmapItem branch below would also match it - and
        // pixmap_to_bytes() only ever encodes the CURRENTLY DISPLAYED
        // frame as a static raster, silently discarding the animation.
        // Store the original GIF bytes verbatim instead - lossless, and
        // exactly what GifItem's own constructor expects back on load.
        if (auto* gifItem = dynamic_cast<GifItem*>(items[i])) {
            mi.image = QStringLiteral("images/%1.gif").arg(idStr);
            // Nothing to encode, ever - and deliberately NOT cacheable:
            // these are the animation's own bytes, not an encoding of
            // the frame the item's pixmap currently holds.
            snapshot.images.append(
                {.archiveName = mi.image,
                 .itemId = idStr,
                 .source = {.encoded = gifItem->gif_bytes(),
                            .image = {},
                            .format = QStringLiteral("gif"),
                            .cacheable = false},
                 // The real key of the frame this item is showing, even
                 // though cacheable = false already keeps these bytes
                 // out of its cache: a key that means something is one
                 // less thing to be wrong later.
                 .pixmapKey = gifItem->pixmap().cacheKey()});
        } else if (auto* pixmapItem = dynamic_cast<PixmapItem*>(items[i])) {
            // Either way the format is settled here, because the archive
            // entry is named after it.
            PixmapItem::ExportSource source;
            if (encode == Encode::Now) {
                auto [bytes, imgformat] = pixmapItem->pixmap_to_bytes();
                // Not cacheable: pixmap_to_bytes() has already put
                // these in the item's own cache.
                source = {.encoded = bytes,
                          .image = {},
                          .format = imgformat,
                          .cacheable = false};
            } else {
                source = pixmapItem->export_source();
            }
            mi.image = QStringLiteral("images/%1.%2").arg(idStr, source.format);
            snapshot.images.append(
                {.archiveName = mi.image,
                 .itemId = idStr,
                 .source = source,
                 .pixmapKey = pixmapItem->pixmap().cacheKey()});
        }

        manifest.items.append(mi);

        if (worker) {
            emit worker->progress(i);
        }
    }

    snapshot.manifestJson = write_manifest(manifest);
    return true;
}

void FmlArchive::adopt_encoded_images(CanvasScene* scene,
                                      const FmlSnapshot& snapshot)
{
    QHash<qint64, const FmlSnapshot::Image*> encoded;
    for (const FmlSnapshot::Image& image : snapshot.images) {
        // cacheable is ExportSource's own word for "encoding this
        // produces the bytes the item should store" - false for a gif's
        // verbatim stream, and for anything capture() already cached.
        if (image.source.cacheable && !image.source.encoded.isEmpty()) {
            encoded.insert(image.pixmapKey, &image);
        }
    }
    if (encoded.isEmpty()) {
        return;
    }

    // Walked from the pictures rather than from the snapshot so that
    // copies, which share one QPixmap and therefore one cache key, all
    // get the bytes rather than just whichever one a lookup happened to
    // find.
    for (PixmapItem* picture : scene->pictures()) {
        const FmlSnapshot::Image* image
            = encoded.value(picture->pixmap().cacheKey(), nullptr);
        if (image) {
            picture->set_encoded_source(image->source.encoded,
                                        image->source.format);
        }
    }
}

FmlResult FmlArchive::write(FmlSnapshot& snapshot, const QString& filename)
{
    FmlResult result;

    ZipWriter zip;
    if (!zip.init_heap()) {
        result.error = QStringLiteral("Could not initialize zip writer");
        FLOG_ERROR(Ch::IO, "FmlArchive::write: {}", result.error);
        return result;
    }

    // Same convention ODF (.odt/.ods/.odp) and EPUB use to make a
    // zip-based format identifiable by content, not just by extension -
    // verified against the OASIS ODF spec's own package rules
    // (https://docs.oasis-open.org/office/v1.2/cs01/OpenDocument-v1.2-cs01-part3.html):
    // a "mimetype" entry, STORED (no compression) and with no extra
    // field, as the very FIRST entry in the archive. That pins its
    // content to a fixed byte offset (30 for the 8-byte name "mimetype"
    // itself, 38 for the content that follows - standard 30-byte PKZIP
    // local file header + an 8-byte filename with no extra field), which
    // is what makes it usable as a `file`/libmagic-style magic-number
    // rule (see packaging/linux/org.tryhardfactory.Familiar.xml's own
    // <magic> block). Purely additive - old readers (including this
    // app's own FmlArchive::load(), which never looks for this entry)
    // just ignore it, so no formatVersion bump. Must be written FIRST,
    // before the image loop below, or the offset promise breaks.
    static const char kMimetypeContent[] = "application/x-familiar-fml";
    if (!mz_zip_writer_add_mem(zip.get(),
                               "mimetype",
                               kMimetypeContent,
                               sizeof(kMimetypeContent) - 1, // no trailing NUL
                               MZ_NO_COMPRESSION)) {
        result.error = QStringLiteral("Could not write mimetype marker");
        FLOG_ERROR(Ch::IO, "FmlArchive::write: {}", result.error);
        return result;
    }

    for (FmlSnapshot::Image& image : snapshot.images) {
        // Encodes only what capture() left for this half, and keeps the
        // result in the snapshot: adopt_encoded_images() hands it back
        // to the item afterwards, so this is paid once per picture
        // rather than once per snapshot. A no-op when the bytes are
        // already there - that is what encode() does with them.
        image.source.encoded = PixmapItem::encode(image.source).first;
        const QByteArray archiveName = image.archiveName.toUtf8();
        if (!mz_zip_writer_add_mem(zip.get(),
                                   archiveName.constData(),
                                   image.source.encoded.constData(),
                                   static_cast<size_t>(
                                       image.source.encoded.size()),
                                   MZ_NO_COMPRESSION)) {
            result.itemErrors.append(
                QStringLiteral("Could not store image for item %1")
                    .arg(image.itemId));
            FLOG_WARN(Ch::IO,
                      "FmlArchive::write: could not store {} for item {}",
                      image.archiveName.toStdString(),
                      image.itemId.toStdString());
        }
    }

    for (const FmlSnapshot::Model& model : snapshot.models) {
        const QByteArray name = model.archiveName.toUtf8();
        if (!mz_zip_writer_add_mem(zip.get(), name.constData(),
                                   model.bytes.constData(),
                                   static_cast<size_t>(model.bytes.size()),
                                   MZ_NO_COMPRESSION)) {
            result.itemErrors.append(
                QStringLiteral("Could not store model for item %1").arg(model.itemId));
        }
    }

    if (!mz_zip_writer_add_mem(zip.get(),
                               "manifest.json",
                               snapshot.manifestJson.constData(),
                               static_cast<size_t>(snapshot.manifestJson.size()),
                               MZ_DEFAULT_LEVEL)) {
        result.error = QStringLiteral("Could not write manifest.json");
        FLOG_ERROR(Ch::IO, "FmlArchive::write: {}", result.error);
        return result;
    }

    void* buf = nullptr;
    size_t size = 0;
    if (!mz_zip_writer_finalize_heap_archive(zip.get(), &buf, &size)) {
        result.error = QStringLiteral("Could not finalize archive");
        FLOG_ERROR(Ch::IO, "FmlArchive::write: {}", result.error);
        return result;
    }

    QSaveFile file(filename);
    if (!file.open(QIODevice::WriteOnly)) {
        result.error = QStringLiteral("Could not open %1 for writing: %2")
                           .arg(filename, file.errorString());
        FLOG_ERROR(Ch::IO, "FmlArchive::write: {}", result.error);
        mz_free(buf);
        return result;
    }
    const auto expected = static_cast<qint64>(size);
    const qint64 written = file.write(static_cast<const char*>(buf), expected);
    mz_free(buf);

    // Checked, and checked SEPARATELY from commit() below: an archive is
    // far larger than QIODevice's own ~16KB write buffer, so these bytes
    // go straight to the file descriptor and a write(2) that stops early
    // - a full disk, a quota, RLIMIT_FSIZE - is reported right here.
    // commit() would then happily replace the real file with the
    // truncated archive and return true. Same reasoning as
    // write_file_atomically() (utils/utils.h), which documents why BOTH
    // checks are needed; the payload sizes just put this one firmly on
    // the short-write side.
    if (written != expected) {
        result.error = QStringLiteral("Could not save %1: wrote %2 of %3 bytes")
                           .arg(filename)
                           .arg(written)
                           .arg(expected);
        FLOG_ERROR(Ch::IO, "FmlArchive::write: {}", result.error);
        file.cancelWriting();
        return result;
    }

    if (!file.commit()) {
        result.error = QStringLiteral("Could not save %1: %2")
                           .arg(filename, file.errorString());
        FLOG_ERROR(Ch::IO, "FmlArchive::write: {}", result.error);
        return result;
    }

    return result;
}

FmlResult FmlArchive::load(const QString& filename,
                           CanvasScene* scene,
                           ThreadedIO* worker)
{
    FmlResult result;

    QFile file(filename);
    if (!file.open(QIODevice::ReadOnly)) {
        result.error = QStringLiteral("Could not open %1: %2")
                           .arg(filename, file.errorString());
        FLOG_ERROR(Ch::IO, "FmlArchive::load: {}", result.error);
        return result;
    }

    if (!looks_like_zip(file)) {
        return load_legacy(file, scene, worker);
    }

    const QByteArray bytes = file.readAll();
    file.close();

    ZipReader zip;
    if (!zip.init_mem(bytes.constData(), static_cast<size_t>(bytes.size()))) {
        result.error
            = QStringLiteral("%1 is not a valid zip archive").arg(filename);
        FLOG_ERROR(Ch::IO, "FmlArchive::load: {}", result.error);
        return result;
    }

    const int manifestIndex
        = mz_zip_reader_locate_file(zip.get(), "manifest.json", nullptr, 0);
    if (manifestIndex < 0) {
        result.error = QStringLiteral("%1 has no manifest.json").arg(filename);
        FLOG_ERROR(Ch::IO, "FmlArchive::load: {}", result.error);
        return result;
    }

    const std::optional<EntrySizes> manifestDeclared
        = entry_sizes(zip.get(), manifestIndex);
    if (!manifestDeclared) {
        result.error = QStringLiteral("Could not read manifest.json from %1")
                           .arg(filename);
        FLOG_ERROR(Ch::IO, "FmlArchive::load: {}", result.error);
        return result;
    }
    if (manifestDeclared->uncompressed > kmaxManifestBytes) {
        result.error = QStringLiteral(
                           "manifest.json in %1 claims to be %2 bytes, over "
                           "the %3 byte limit")
                           .arg(filename)
                           .arg(manifestDeclared->uncompressed)
                           .arg(kmaxManifestBytes);
        FLOG_ERROR(Ch::IO, "FmlArchive::load: {}", result.error);
        return result;
    }

    size_t manifestSize = 0;
    void* manifestBuf = mz_zip_reader_extract_to_heap(zip.get(),
                                                      static_cast<mz_uint>(
                                                          manifestIndex),
                                                      &manifestSize,
                                                      0);
    if (!manifestBuf) {
        result.error = QStringLiteral("Could not read manifest.json from %1")
                           .arg(filename);
        FLOG_ERROR(Ch::IO, "FmlArchive::load: {}", result.error);
        return result;
    }
    const QByteArray manifestJson(static_cast<const char*>(manifestBuf),
                                  static_cast<int>(manifestSize));
    mz_free(manifestBuf);

    QString parseError;
    std::optional<Manifest> manifest = parse_manifest(manifestJson,
                                                      parseError,
                                                      result.itemRepairs);
    if (!manifest) {
        result.error = parseError;
        return result;
    }

    // Written before `finished` is emitted below, so the GUI-thread
    // caller (FileActions::loadFmlIntoCurrentTab(), reading this via
    // CanvasView::restoreCanvasRect() once that signal arrives) always
    // sees this value - Qt's queued cross-thread signal delivery
    // provides the necessary happens-before ordering, so no extra
    // locking is needed for this single write-before-emit.
    scene->set_remembered_bounding_rect(manifest->sceneBoundingRect);

    if (worker) {
        emit worker->begin_processing(static_cast<int>(manifest->items.size()));
    }

    for (int i = 0; i < manifest->items.size(); ++i) {
        if (worker && worker->is_canceled()) {
            break;
        }

        const ManifestItem& mi = manifest->items.at(i);

        QVariantMap itemData;
        itemData[QStringLiteral("type")] = mi.type;
        itemData[QStringLiteral("id")] = mi.id;
        itemData[QStringLiteral("x")] = mi.x;
        itemData[QStringLiteral("y")] = mi.y;
        itemData[QStringLiteral("z")] = mi.z;
        itemData[QStringLiteral("scale")] = mi.scale;
        itemData[QStringLiteral("rotation")] = mi.rotation;
        itemData[QStringLiteral("flip")] = mi.flip;
        itemData[QStringLiteral("data")] = mi.data;

        if (mi.type == QStringLiteral("pixmap")
            || mi.type == QStringLiteral("model")
            || mi.type == QStringLiteral("gif")) {
            const QByteArray imagePath = mi.image.toUtf8();
            const int imageIndex
                = mz_zip_reader_locate_file(zip.get(),
                                            imagePath.constData(),
                                            nullptr,
                                            0);

            bool ok = false;
            // Checked before extract_to_heap() allocates anything - see
            // kMaxImageEntryBytes. An over-limit entry is treated like any
            // other unreadable image: this one item is reported and
            // skipped, the rest of the project still loads.
            const std::optional<EntrySizes> declaredSize
                = imageIndex >= 0 ? entry_sizes(zip.get(), imageIndex)
                                  : std::nullopt;
            const bool withinSize = declaredSize
                                    && declaredSize->uncompressed
                                           <= kmaxImageEntryBytes;
            const bool withinRatio = declaredSize
                                     && declaredSize->uncompressed
                                            <= declaredSize->compressed
                                                   * kmaxImageEntryRatio;
            const bool withinLimit = withinSize && withinRatio;
            if (declaredSize && !withinLimit) {
                FLOG_WARN(Ch::IO,
                          "FmlArchive::load: {} claims {} bytes from {} "
                          "stored ({} byte limit, {}:1 ratio limit) - "
                          "skipping",
                          mi.image.toStdString(),
                          declaredSize->uncompressed,
                          declaredSize->compressed,
                          kmaxImageEntryBytes,
                          kmaxImageEntryRatio);
            }
            if (withinLimit) {
                size_t imgSize = 0;
                void* imgBuf
                    = mz_zip_reader_extract_to_heap(zip.get(),
                                                    static_cast<mz_uint>(
                                                        imageIndex),
                                                    &imgSize,
                                                    0);
                if (imgBuf) {
                    if (mi.type == QStringLiteral("gif")) {
                        // Raw bytes, not decoded to a static QImage -
                        // GifItem's constructor needs the whole animated
                        // stream, not just one frame.
                        itemData[QStringLiteral("gifBytes")]
                            = QByteArray(static_cast<const char*>(imgBuf),
                                         static_cast<int>(imgSize));
                        itemData[QStringLiteral("filename")] = mi.data.value(
                            QStringLiteral("filename"));
                        ok = true;
                    } else {
                        QImage image;
                        ok = image.loadFromData(static_cast<const uchar*>(
                                                    imgBuf),
                                                static_cast<int>(imgSize));
                        if (ok) {
                            itemData[QStringLiteral("image")] = image;
                            if (image.width() > 512 || image.height() > 512) {
                                itemData[QStringLiteral("renderPreview")]
                                    = image.scaled(image.size() / 8,
                                                   Qt::IgnoreAspectRatio,
                                                   Qt::SmoothTransformation);
                            }
                            itemData[QStringLiteral("filename")]
                                = mi.data.value(QStringLiteral("filename"));
                            // Handed to PixmapItem::set_encoded_source()
                            // by add_queued_items() so the next save
                            // writes these exact bytes back instead of
                            // re-encoding the decoded pixmap - see that
                            // cache's own comment in moveitem.h for the
                            // generational quality loss this avoids.
                            itemData[QStringLiteral("encodedBytes")]
                                = QByteArray(static_cast<const char*>(imgBuf),
                                             static_cast<int>(imgSize));
                            itemData[QStringLiteral("encodedFormat")]
                                = QFileInfo(mi.image).suffix();
                        }
                    }
                    mz_free(imgBuf);
                }
            }

            if (!ok) {
                result.itemErrors.append(
                    QStringLiteral("Could not load image for item %1")
                        .arg(mi.id.toString(QUuid::WithoutBraces)));
                FLOG_WARN(Ch::IO,
                          "FmlArchive::load: could not load image for item "
                          "{}",
                          mi.id.toString(QUuid::WithoutBraces));
                if (worker) {
                    emit worker->progress(i);
                }
                continue;
            }
        }

        if (mi.type == QStringLiteral("model")) {
            const QString modelPath = mi.data.value(QStringLiteral("model")).toString();
            const QByteArray entryName = modelPath.toUtf8();
            const int modelIndex = modelPath.startsWith(QStringLiteral("models/"))
                                       ? mz_zip_reader_locate_file(zip.get(), entryName.constData(), nullptr, 0)
                                       : -1;
            const auto sizes = modelIndex >= 0 ? entry_sizes(zip.get(), modelIndex)
                                               : std::nullopt;
            constexpr mz_uint64 kmaxModelBytes = 128ULL * 1024 * 1024;
            if (sizes && sizes->uncompressed > 0
                && sizes->uncompressed <= kmaxModelBytes) {
                size_t modelSize = 0;
                void* buffer = mz_zip_reader_extract_to_heap(
                    zip.get(), static_cast<mz_uint>(modelIndex), &modelSize, 0);
                if (buffer) {
                    itemData[QStringLiteral("modelBytes")]
                        = QByteArray(static_cast<const char*>(buffer),
                                     static_cast<int>(modelSize));
                    mz_free(buffer);
                }
            }
            if (!itemData.contains(QStringLiteral("modelBytes"))) {
                result.itemErrors.append(QStringLiteral("Could not load model for item %1")
                                             .arg(mi.id.toString(QUuid::WithoutBraces)));
                continue;
            }
        }

        scene->add_item_later(itemData, false);

        if (worker) {
            emit worker->progress(i);
        }
    }

    return result;
}
