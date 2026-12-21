#include "setting_row.h"

#include "core/settings.h"
#include <widgets/flat_checkbox.h>
#include <widgets/flat_combobox.h>
#include <widgets/flat_spinbox.h>
#include <widgets/setting_descriptions.h>
#include <widgets/settings_style.h>

#include <QChildEvent>
#include <QConstOverload>
#include <QFont>
#include <QGraphicsDropShadowEffect>
#include <QHashFunctions>
#include <QLabel>
#include <QLayout>
#include <QList>
#include <QMargins>
#include <QMouseEvent>
#include <QPoint>
#include <QScreen>
#include <QVBoxLayout>
#include <QVariant>
#include <QWidget>
#include <Qt>
#include <QtMinMax>
#include <QtVersionChecks>

#include "log/log.h"
using namespace familiar::log;
namespace {
constexpr char kchangedSymbol[] = "✎";

constexpr int kcontrolWidth = 200;
constexpr int kinfoPopupWidth = 320;

// Rows are laid out tighter than a dialog - several stack vertically.
constexpr int krowSpacing = 8;
// How far the spin box's border is darkened against its own background.
constexpr int kborderDarkenPercent = 112;
// Upper bounds come from core/settings.h, NOT from local copies: the same
// numbers are what that file's validate() lambdas check against, and the
// two must not drift.
using setting_limits::kmaxArrangeGap;
using setting_limits::kmaxAutosaveIntervalSeconds;
using setting_limits::kmaxImageSizeMb;
using setting_limits::kmaxUndoHistory;
// The in-row checkbox, matching FlatCheckBox's own minimum height.
constexpr int kcheckboxSide = 22;
} // namespace

// ─── SettingInfoPopup ───────────────────────────────────────────────────────

SettingInfoPopup::SettingInfoPopup(QWidget* parent)
    : QWidget(parent)
    , titleLabel_(new QLabel(this))
    , bodyLabel_(new QLabel(this))
    , defaultLabel_(new QLabel(this))
{
    setWindowFlags(Qt::ToolTip | Qt::FramelessWindowHint);
    setAttribute(Qt::WA_ShowWithoutActivating);
    // Never intercepts a click/double-click meant for whatever's under
    // it - critical for the Ctrl+double-click-to-reset gesture this
    // popup's own footer hint describes: the popup often visually
    // overlaps the row it's attached to.
    setAttribute(Qt::WA_TransparentForMouseEvents);
    // A plain QWidget (this isn't a QFrame) doesn't auto-paint a QSS
    // background-color at all without this - without it the panel fell
    // back to a solid black plate (confirmed visually) instead of white.
    // Same attribute every dialog_style::panelStyleSheet() consumer sets
    // (ChangeOpacityDialog etc., widgets/dialogs.h) - missed here at
    // first.
    setAttribute(Qt::WA_StyledBackground);
    setFixedWidth(kinfoPopupWidth);

    // Square, not dialog_style::panelStyleSheet()'s usual rounded panel
    // (border-radius baked into that shared helper, paired with
    // applyRoundedMask() to clip the actual window shape to match) -
    // this hit the same square-window-under-a-rounded-QSS-paint artifact
    // this whole app's dialogs already ran into once (see
    // SettingsWindow's own history: rounded corners reverted to square
    // for the same reason), so this popup just skips rounding outright
    // rather than reaching for applyRoundedMask() again.
    const auto& sp = familiar::settings_style::palette();
    setStyleSheet(
        QStringLiteral("SettingInfoPopup {"
                       "  background-color: %1;"
                       "  border: 1px solid %2;"
                       "}"
                       "QLabel { background: transparent; color: %3; }")
            .arg(sp.background.name(), sp.border.name(), sp.text.name()));

    // Its own, lighter alpha - NOT dialog_style::apply_dialog_shadow()'s
    // 150. This popup floats over the settings list rather than over the
    // whole window, and 150 reads as too heavy there.
    constexpr int kshadowBlurRadius = 24;
    constexpr int kshadowYOffset = 4;
    constexpr int kshadowAlpha = 110;
    auto* shadow = new QGraphicsDropShadowEffect(this);
    shadow->setBlurRadius(kshadowBlurRadius);
    shadow->setOffset(0, kshadowYOffset);
    shadow->setColor(QColor(0, 0, 0, kshadowAlpha));
    setGraphicsEffect(shadow);

    auto* layout = new QVBoxLayout(this);
    constexpr QMargins kpopupMargins{16, 12, 16, 10};
    layout->setContentsMargins(kpopupMargins);
    layout->setSpacing(krowSpacing);


    QFont titleFont = titleLabel_->font();
    titleFont.setBold(true);
    titleLabel_->setFont(titleFont);
    layout->addWidget(titleLabel_);


    bodyLabel_->setWordWrap(true);
    bodyLabel_->setTextFormat(Qt::RichText);
    layout->addWidget(bodyLabel_);


    defaultLabel_->setStyleSheet(
        QStringLiteral("color: %1;").arg(sp.mutedText.name()));
    layout->addWidget(defaultLabel_);

    hintLabel_ = new QLabel(tr("Ctrl + Dbl click to restore default"), this);
    QFont hintFont = hintLabel_->font();
    hintFont.setPointSize(hintFont.pointSize() - 1);
    hintLabel_->setFont(hintFont);
    hintLabel_->setStyleSheet(
        QStringLiteral("color: %1;").arg(sp.mutedText.name()));
    hintLabel_->setAlignment(Qt::AlignRight);
    layout->addWidget(hintLabel_);
}

void SettingInfoPopup::set_content(const QString& title,
                                   const QString& bodyHtml,
                                   const QString& defaultText,
                                   bool showResetHint)
{
    titleLabel_->setText(title);
    bodyLabel_->setText(bodyHtml);
    bodyLabel_->setVisible(!bodyHtml.isEmpty());
    defaultLabel_->setText(defaultText);
    defaultLabel_->setVisible(!defaultText.isEmpty());
    hintLabel_->setVisible(showResetHint);
    adjustSize();
    // adjustSize() asks the layout how tall it needs to be at the width
    // the layout would PREFER, not at the fixed kinfoPopupWidth this
    // popup actually has (QWidgetPrivate::adjustedSize() derives
    // heightForWidth from sizeHint().width()). For a word-wrapped
    // rich-text body those two widths differ in both directions: a long
    // body prefers more than 320 and so comes back too SHORT, clipping
    // its last lines - measured at -17px for the telemetry row's own
    // description, which predates any of the per-shortcut copy - while a
    // one-line body prefers less and comes back too tall, leaving dead
    // space under the text. Re-asking at the width that is really in
    // effect fixes both.
    if (const QLayout* l = layout()) {
        resize(width(), l->totalHeightForWidth(width()));
    }
}

// ─── HoverInfoLabel ─────────────────────────────────────────────────────────

HoverInfoLabel::HoverInfoLabel(const QString& text, QWidget* parent)
    : QLabel(text, parent)
    , title_(text)
{
    // No native hand-cursor for "this has a tooltip" in Qt - WhatsThis
    // is the closest stock cursor that reads as "hover for more info".
    setCursor(Qt::WhatsThisCursor);
}

void HoverInfoLabel::set_info_text(const QString& html)
{
    infoHtml_ = html;
    // Kept in sync even though the native tooltip never actually
    // renders any more (event() below intercepts QEvent::ToolTip before
    // QLabel's own handling gets a chance) - still what screen readers/
    // anything else reading QWidget::toolTip() sees.
    setToolTip(html);
}

void HoverInfoLabel::set_default_text(const QString& text)
{
    defaultText_ = text;
}

void HoverInfoLabel::set_show_reset_hint(bool show)
{
    showResetHint_ = show;
}

bool HoverInfoLabel::event(QEvent* event)
{
    if (event->type() == QEvent::ToolTip) {
        if (!infoHtml_.isEmpty()) {
            if (!popup_) {
                popup_ = new SettingInfoPopup(window());
            }
            popup_->set_content(title_, infoHtml_, defaultText_, showResetHint_);

            QPoint pos = mapToGlobal(QPoint(0, height() + 4));
            // Clamp to the screen this label is actually on, same idea
            // as any other popup that can open near a screen edge - a
            // 320px-wide panel opened from a row near the right edge of
            // a narrow Settings window would otherwise run off-screen.
            if (const QScreen* screen = this->screen()) {
                const QRect avail = screen->availableGeometry();
                // No adjustSize() here - set_content() above already
                // sized the popup, and at the width it really has (see
                // its own comment). A second adjustSize() would put the
                // wrong height back, and this clamp reads height()
                // right after.
                pos.setX(qBound(avail.left(),
                                pos.x(),
                                avail.right() - popup_->width()));
                pos.setY(qBound(avail.top(),
                                pos.y(),
                                avail.bottom() - popup_->height()));
            }
            popup_->move(pos);
            popup_->show();
        }
        return true;
    }
    return QLabel::event(event);
}

void HoverInfoLabel::leaveEvent(QEvent* event)
{
    QLabel::leaveEvent(event);
    if (popup_) {
        popup_->hide();
    }
}

// ─── SettingRowBase ─────────────────────────────────────────────────────────

SettingRowBase::SettingRowBase(const QString& label,
                               const QString& key,
                               QWidget* parent)
    : QWidget(parent)
    , key_(key)
    , baseLabel_(label)
    , hbox_(new QHBoxLayout(this))
    , label_(new HoverInfoLabel(label, this))
{
    // Searchable by the search box's applyGroupFilter() (ui/
    // settings_window.cpp) - raw label, no "✎" changed-marker.
    setObjectName(label);
    hbox_->setContentsMargins(0, 4, 0, 4);
    label_->set_info_text(familiar::setting_descriptions::for_settings_key(key));
    hbox_->addWidget(label_);
    hbox_->addStretch(1);

    connect(&SettingsEvents::instance(),
            &SettingsEvents::restore_defaults,
            this,
            &SettingRowBase::on_restore_defaults);

    update_label();
}

void SettingRowBase::update_label()
{
    QString text = baseLabel_;
    if (FamSettings::value_changed(key_)) {
        text += QStringLiteral(" ") + QString::fromUtf8(kchangedSymbol);
    }
    label_->setText(text);
}

void SettingRowBase::on_value_changed(const QVariant& value)
{
    if (ignoreValueChanged_) {
        return;
    }

    const QVariant converted = convert_value_from_qt(value);
    if (converted != FamSettings::value_or_default(key_)) {
        FamSettings::set_value(key_, converted);
        update_label();
    }
}

void SettingRowBase::on_restore_defaults()
{
    ignoreValueChanged_ = true;
    set_value(FamSettings::value_or_default(key_));
    ignoreValueChanged_ = false;
    update_label();
}

QString SettingRowBase::default_value_display_text() const
{
    return FamSettings::value_or_default(key_).toString();
}

void SettingRowBase::refresh_info_popup()
{
    label_->set_default_text(
        tr("Default: %1").arg(default_value_display_text()));
    label_->set_show_reset_hint(true);
}

void SettingRowBase::mouseDoubleClickEvent(QMouseEvent* event)
{
    if (event->modifiers().testFlag(Qt::ControlModifier)) {
        // Unlike onRestoreDefaults() above (the page-wide button already
        // cleared the whole JSON group before emitting
        // SettingsEvents::restoreDefaults(), so that path only needs to
        // resync the widget's displayed value) - this is the one place
        // that actually removes just THIS field's stored override.
        // FamSettings::remove() also fires its postSaveCallback with the
        // resulting default, so real runtime effects (e.g.
        // QImageReader::setAllocationLimit() for Maximum Image Size)
        // re-apply immediately too, not just the display.
        FamSettings::remove(key_);
        ignoreValueChanged_ = true;
        set_value(FamSettings::value_or_default(key_));
        ignoreValueChanged_ = false;
        update_label();
        event->accept();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}

// ─── ComboSettingRow ────────────────────────────────────────────────────────

ComboSettingRow::ComboSettingRow(const QString& label,
                                 const QString& key,
                                 const QList<ComboOption>& options,
                                 QWidget* parent)
    : SettingRowBase(label, key, parent)
    , input_([&] {
        const auto& sp = familiar::settings_style::palette();
        FLOG_DEBUG(Ch::UI, "popupItemHover {}", sp.popupItemHover);
        return new FlatComboBox(sp.chipBackground,
                                sp.text,
                                sp.popupItemHover,
                                sp.mutedText,
                                this);
    }())
    , options_(options)
{
    for (const ComboOption& opt : options_) {
        input_->addItem(opt.label);
    }
    input_->setFixedWidth(kcontrolWidth);
    // setValue() (via setCurrentIndex) happens before this connect(), so
    // it can't fire onValueChanged() with nothing listening yet - no
    // ignoreValueChanged_ guard needed.
    ComboSettingRow::set_value(FamSettings::value_or_default(settings_key()));
    hbox()->addWidget(input_);
    set_ignore_value_changed(false);

    connect(input_,
            QOverload<int>::of(&QComboBox::currentIndexChanged),
            this,
            [this](int index) {
                if (index >= 0 && index < options_.size()) {
                    on_value_changed(options_[index].value);
                }
            });

    // options_ (used by defaultValueDisplayText() below) is fully set by
    // now - see that method's own comment for why this can't happen from
    // SettingRowBase's constructor instead.
    refresh_info_popup();
}

void ComboSettingRow::set_value(const QVariant& value)
{
    const QString str = value.toString();
    for (int i = 0; i < options_.size(); ++i) {
        if (options_[i].value == str) {
            input_->setCurrentIndex(i);
            return;
        }
    }
}

QString ComboSettingRow::default_value_display_text() const
{
    QString def = FamSettings::value_or_default(settings_key()).toString();
    for (const ComboOption& opt : options_) {
        if (opt.value == def) {
            return opt.label;
        }
    }
    return def;
}

void ComboSettingRow::set_control_enabled(bool enabled)
{
    input_->setEnabled(enabled);
}

// ─── CheckboxSettingRow ─────────────────────────────────────────────────────

CheckboxSettingRow::CheckboxSettingRow(const QString& label,
                                       const QString& key,
                                       QWidget* parent)
    : SettingRowBase(label, key, parent)
    , input_([&] {
        const auto& sp = familiar::settings_style::palette();
        return new FlatCheckBox(QString(),
                                sp.text,
                                sp.text,
                                sp.navSelectedBg,
                                this);
    }())
{
    // QCheckBox::sizeHint() with an empty label came out degenerate (a
    // sliver, not a square) - the indicator+spacing+text-width math it
    // does apparently doesn't cope with zero-length text the way it
    // does with save_all_dialog.cpp's FlatCheckBox usage (always has a
    // real filename). Pin an explicit size instead of trusting it.
    input_->setFixedSize(kcheckboxSide, kcheckboxSide);

    CheckboxSettingRow::set_value(FamSettings::value_or_default(settings_key()));
    hbox()->addWidget(input_);
    set_ignore_value_changed(false);

    // checkStateChanged(Qt::CheckState) only exists from Qt 6.9 on;
    // stateChanged(int) is deprecated there but still present. This
    // project's Linux packaging (deb/rpm) builds against each distro's
    // own system Qt, which can be older (confirmed: Ubuntu 24.04's
    // qt6-base-dev is ~6.4) - so both branches need to keep compiling.
    // #ifdef instead of always using stateChanged() because -Werror is
    // planned for later; once that lands, stateChanged()'s deprecation
    // warning on Qt >= 6.9 would break the build.
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    connect(input_,
            &QCheckBox::checkStateChanged,
            this,
            [this](Qt::CheckState state) {
                on_value_changed(QVariant::fromValue(state));
                emit toggled(state == Qt::Checked);
            });
#else
    connect(input_, &QCheckBox::stateChanged, this, [this](int stateInt) {
        const Qt::CheckState state = Qt::CheckState(stateInt);
        onValueChanged(QVariant::fromValue(state));
        emit toggled(state == Qt::Checked);
    });
#endif

    refresh_info_popup();
}

void CheckboxSettingRow::set_value(const QVariant& value)
{
    input_->setChecked(value.toBool());
}

QVariant CheckboxSettingRow::convert_value_from_qt(const QVariant& value)
{
    return value.value<Qt::CheckState>() == Qt::Checked;
}

QString CheckboxSettingRow::default_value_display_text() const
{
    return FamSettings::value_or_default(settings_key()).toBool()
               ? tr("Checked")
               : tr("Unchecked");
}

void CheckboxSettingRow::set_control_enabled(bool enabled)
{
    input_->setEnabled(enabled);
}

// ─── IntegerSettingRow ──────────────────────────────────────────────────────

IntegerSettingRow::IntegerSettingRow(
    const QString& label, const QString& key, int min, int max, QWidget* parent)
    : SettingRowBase(label, key, parent)
    , input_([&] {
        const auto& sp = familiar::settings_style::palette();
        return new FlatSpinBox(sp.chipBackground,
                               sp.text,
                               sp.chipBackground.darker(kborderDarkenPercent),
                               this);
    }())
{
    input_->setRange(min, max);
    input_->setFixedWidth(kcontrolWidth);
    IntegerSettingRow::set_value(FamSettings::value_or_default(settings_key()));
    hbox()->addWidget(input_);
    set_ignore_value_changed(false);

    connect(input_, &QSpinBox::valueChanged, this, [this](int v) {
        on_value_changed(v);
    });

    refresh_info_popup();
}

void IntegerSettingRow::set_value(const QVariant& value)
{
    input_->setValue(value.toInt());
}

void IntegerSettingRow::set_control_enabled(bool enabled)
{
    input_->setEnabled(enabled);
}

// ─── Concrete Performance-page rows ─────────────────────────────────────────

UndoHistorySizeRow::UndoHistorySizeRow(QWidget* parent)
    : IntegerSettingRow(QStringLiteral("Undo History Size"),
                        QStringLiteral("Items/undo_history_size"),
                        0,
                        kmaxUndoHistory,
                        parent)
{}

AutoOptimizeImportedImagesRow::AutoOptimizeImportedImagesRow(QWidget* parent)
    : ComboSettingRow(QStringLiteral("Auto Optimize Imported Images"),
                      QStringLiteral("Items/auto_optimize_imported_images"),
                      {
                          {.value = QStringLiteral("off"),
                           .label = QStringLiteral("Off")},
                          {.value = QStringLiteral("warn"),
                           .label = QStringLiteral("Large image warning")},
                          {.value = QStringLiteral("optimize_large"),
                           .label = QStringLiteral("Optimize large images")},
                      },
                      parent)
{}

RawImportChoiceRow::RawImportChoiceRow(QWidget* parent)
    : ComboSettingRow(QStringLiteral("RAW Import"),
                      QStringLiteral("Items/raw_import_choice"),
                      {
                          {.value = QStringLiteral("ask"),
                           .label = QStringLiteral("Ask every time")},
                          {.value = QStringLiteral("always_optimize"),
                           .label = QStringLiteral("Always optimize")},
                          {.value = QStringLiteral("always_keep_original"),
                           .label = QStringLiteral("Always keep original")},
                      },
                      parent)
{}

AutosaveEnabledRow::AutosaveEnabledRow(QWidget* parent)
    : CheckboxSettingRow(QStringLiteral("Enable Autosave"),
                         QStringLiteral("Save/autosave_enabled"),
                         parent)
{}

AutosaveIntervalRow::AutosaveIntervalRow(QWidget* parent)
    : IntegerSettingRow(QStringLiteral("Autosave Interval (seconds)"),
                        QStringLiteral("Save/autosave_interval_seconds"),
                        1,
                        kmaxAutosaveIntervalSeconds,
                        parent)
{}

TelemetryEnabledRow::TelemetryEnabledRow(QWidget* parent)
    : CheckboxSettingRow(QStringLiteral("Send Anonymous Usage Count"),
                         QStringLiteral("Telemetry/enabled"),
                         parent)
{}

// ─── Concrete Images & Items-page rows ──────────────────────────────────────

ArrangeGapRow::ArrangeGapRow(QWidget* parent)
    : IntegerSettingRow(QStringLiteral("Arrange Gap"),
                        QStringLiteral("Items/arrange_gap"),
                        0,
                        kmaxArrangeGap,
                        parent)
{}

MaximumImageSizeRow::MaximumImageSizeRow(QWidget* parent)
    : IntegerSettingRow(QStringLiteral("Maximum Image Size (MB)"),
                        QStringLiteral("Items/image_allocation_limit"),
                        0,
                        kmaxImageSizeMb,
                        parent)
{}

ArrangeDefaultRow::ArrangeDefaultRow(QWidget* parent)
    : ComboSettingRow(QStringLiteral("Default Arrange Method"),
                      QStringLiteral("Items/arrange_default"),
                      {
                          {.value = QStringLiteral("optimal"),
                           .label = QStringLiteral("Optimal")},
                          {.value = QStringLiteral("horizontal"),
                           .label = QStringLiteral("Horizontal (by filename)")},
                          {.value = QStringLiteral("vertical"),
                           .label = QStringLiteral("Vertical (by filename)")},
                          {.value = QStringLiteral("square"),
                           .label = QStringLiteral("Square (by filename)")},
                      },
                      parent)
{}

ImageStorageFormatRow::ImageStorageFormatRow(QWidget* parent)
    : ComboSettingRow(QStringLiteral("Image Storage Format"),
                      QStringLiteral("Items/image_storage_format"),
                      {
                          {.value = QStringLiteral("best"),
                           .label = QStringLiteral("Best (per picture)")},
                          {.value = QStringLiteral("original"),
                           .label = QStringLiteral("Keep original file")},
                          {.value = QStringLiteral("png"),
                           .label = QStringLiteral("PNG")},
                          {.value = QStringLiteral("jpg"),
                           .label = QStringLiteral("JPEG")},
                      },
                      parent)
{}
