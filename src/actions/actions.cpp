#include "actions.h"
#include "core/controls.h"
#include <core/settingshandler.h>
#include <utility>
#include <QAction>
#include <QHashFunctions>
#include <QKeySequence>
#include <QLatin1String>
#include <QList>
#include <QSet>
#include <QtContainerFwd>

namespace {

bool same_modifiers(const QStringList& a, const QStringList& b)
{
    return QSet<QString>(a.begin(), a.end())
           == QSet<QString>(b.begin(), b.end());
}

} // namespace

// ─── Action methods ───────────────────────────────────────────────────────────

Action Action::make(const QString& id,
                    const QString& text,
                    const QString& callback,
                    const QStringList& shortcuts,
                    bool checkable,
                    bool checked,
                    const QString& group,
                    const QString& settingsKey,
                    bool enabled,
                    const QString& menuId)
{
    // Field-by-field, not a braced aggregate init: the members are private
    // now, which rules out aggregate initialization.
    Action a;
    a.id_ = id;
    a.text_ = text;
    a.callback_ = callback;
    a.shortcuts_ = shortcuts;
    a.checkable_ = checkable;
    a.checked_ = checked;
    a.group_ = group;
    a.settingsKey_ = settingsKey;
    a.enabled_ = enabled;
    a.menuId_ = menuId;
    return a;
}

QStringList Action::get_shortcuts() const
{
    return SettingsHandler::get_shortcuts(QString::fromLatin1(ksettingsGroup),
                                          id_,
                                          shortcuts_);
}

void Action::set_shortcuts(const QStringList& values)
{
    SettingsHandler::set_shortcuts(QString::fromLatin1(ksettingsGroup),
                                   id_,
                                   values);
    if (qaction_) {
        QList<QKeySequence> seqs;
        for (const QString& s : values) {
            seqs.append(QKeySequence(s));
        }
        qaction_->setShortcuts(seqs);
    }
}

QKeySequence Action::get_key_sequence(int index) const
{
    const QStringList sc = get_shortcuts();
    if (index < sc.size()) {
        return {sc[index]};
    }
    return {};
}

bool Action::shortcuts_changed() const
{
    return get_shortcuts() != shortcuts_;
}

QString Action::get_default_shortcut(int index) const
{
    if (index < shortcuts_.size()) {
        return shortcuts_[index];
    }
    return {};
}

QList<Binding> Action::get_mouse_bindings() const
{
    const QStringList serialized
        = KeyboardSettings::get_list(QString::fromLatin1(ksettingsGroup),
                                     id_ + QStringLiteral("_mouse"),
                                     {});
    QList<Binding> out;
    for (const QString& s : serialized) {
        out.append(Binding::deserialize(s));
    }
    return out;
}

void Action::set_mouse_bindings(const QList<Binding>& values)
{
    QStringList serialized;
    for (const Binding& b : values) {
        serialized.append(b.serialize());
    }
    KeyboardSettings::set_list(QString::fromLatin1(ksettingsGroup),
                               id_ + QStringLiteral("_mouse"),
                               serialized,
                               {});
}

QString Action::display_text() const
{
    QString t = text_;
    t.replace(QLatin1String("&&"), QLatin1String("\x01"));
    t.remove(QLatin1Char('&'));
    t.replace(QLatin1String("\x01"), QLatin1String("&"));
    return t;
}

// ─── ActionRegistry ───────────────────────────────────────────────────────────

void ActionRegistry::add(Action action)
{
    const QString id = action.id();
    if (!map_.contains(id)) {
        order_.append(id);
    }
    map_[id] = std::move(action);
}

Action& ActionRegistry::operator[](const QString& id)
{
    return map_[id];
}

Action* ActionRegistry::find(const QString& id)
{
    auto it = map_.find(id);
    return (it != map_.end()) ? &it.value() : nullptr;
}

void ActionRegistry::remove(const QString& id)
{
    map_.remove(id);
    order_.removeAll(id);
}

bool ActionRegistry::contains(const QString& id) const
{
    return map_.contains(id);
}

QList<Action*> ActionRegistry::all()
{
    QList<Action*> result;
    result.reserve(order_.size());
    for (const QString& id : order_) {
        result.append(&map_[id]);
    }
    return result;
}

Action* ActionRegistry::find_by_shortcut(const QString& excludeId,
                                         const QString& shortcut)
{
    if (shortcut.isEmpty()) {
        return nullptr;
    }
    for (Action* a : all()) { // NOLINT(misc-const-correctness)
        if (a->id() == excludeId) {
            continue;
        }
        if (a->get_shortcuts().contains(shortcut)) {
            return a;
        }
    }
    return nullptr;
}

Action* ActionRegistry::find_by_mouse_binding(const QString& excludeId,
                                              const Binding& candidate)
{
    if (candidate.mouse_button().isEmpty()) {
        return nullptr;
    }
    for (Action* a : all()) { // NOLINT(misc-const-correctness)
        if (a->id() == excludeId) {
            continue;
        }
        for (const Binding& b : a->get_mouse_bindings()) {
            if (b.mouse_button() == candidate.mouse_button()
                && same_modifiers(b.mouse_modifiers(),
                                  candidate.mouse_modifiers())) {
                return a;
            }
        }
    }
    return nullptr;
}

QStringList ActionRegistry::keys() const
{
    return order_;
}

// ─── Global actions registry ──────────────────────────────────────────────────

namespace {

ActionRegistry build_registry()
{
    using A = Action;
    ActionRegistry r;

    // ── File ──────────────────────────────────────────────────────────────────
    r.add(A::make("new_scene", "New Scene", "on_action_new_scene", {"Ctrl+E"}));
    r.add(A::make("open", "Open", "on_action_open", {"Ctrl+O"}));
    r.add(A::make("import_pureref",
                  "Import PureRef Project...",
                  "on_action_import_pureref"));
    r.add(A::make("save",
                  "Save",
                  "on_action_save",
                  {"Ctrl+S"},
                  false,
                  false,
                  "active_when_items_in_scene"));
    r.add(A::make("save_as",
                  "Save As...",
                  "on_action_save_as",
                  {"Ctrl+Shift+S"},
                  false,
                  false,
                  "active_when_items_in_scene"));
    r.add(A::make("export_scene",
                  "Export Scene...",
                  "on_action_export_scene",
                  {"Ctrl+Shift+E"},
                  false,
                  false,
                  "active_when_items_in_scene"));
    r.add(A::make("export_images",
                  "Export Images...",
                  "on_action_export_images",
                  {"Ctrl+Shift+I"},
                  false,
                  false,
                  "active_when_items_in_scene"));
    r.add(A::make("quit", "Quit", "on_action_quit", {"Ctrl+Q"}));

    // ── Edit ──────────────────────────────────────────────────────────────────
    r.add(A::make("command_palette",
                  "Command Palette...",
                  "on_action_command_palette",
                  {"Ctrl+Shift+P"}));
    r.add(A::make("undo",
                  "Undo",
                  "on_action_undo",
                  {"Ctrl+Z"},
                  false,
                  false,
                  "active_when_can_undo"));
    r.add(A::make("redo",
                  "Redo",
                  "on_action_redo",
                  {"Ctrl+Shift+Z"},
                  false,
                  false,
                  "active_when_can_redo"));
    r.add(
        A::make("select_all", "Select All", "on_action_select_all", {"Ctrl+A"}));
    r.add(A::make("deselect_all",
                  "Deselect All",
                  "on_action_deselect_all",
                  {"Ctrl+Shift+D"}));
    r.add(A::make("cut",
                  "Cut",
                  "on_action_cut",
                  {"Ctrl+X"},
                  false,
                  false,
                  "active_when_selection"));
    r.add(A::make("copy",
                  "Copy",
                  "on_action_copy",
                  {"Ctrl+C"},
                  false,
                  false,
                  "active_when_selection"));
    r.add(A::make("paste", "Paste", "on_action_paste", {"Ctrl+V"}));
    r.add(A::make("duplicate",
                  "Duplicate",
                  "on_action_duplicate",
                  {"Ctrl+D"},
                  false,
                  false,
                  "active_when_selection"));
    r.add(A::make("delete",
                  "Delete",
                  "on_action_delete_items",
                  {"Del"},
                  false,
                  false,
                  "active_when_selection"));
    r.add(A::make("raise_to_top",
                  "Raise to Top",
                  "on_action_raise_to_top",
                  {"PgUp"},
                  false,
                  false,
                  "active_when_selection"));
    r.add(A::make("lower_to_bottom",
                  "Lower to Bottom",
                  "on_action_lower_to_bottom",
                  {"PgDown"},
                  false,
                  false,
                  "active_when_selection"));
    r.add(A::make("group",
                  "Group",
                  "on_action_group",
                  {"Ctrl+G"},
                  false,
                  false,
                  "active_when_multi_selection"));
    r.add(A::make("ungroup",
                  "Ungroup",
                  "on_action_ungroup",
                  {"Ctrl+Shift+G"},
                  false,
                  false,
                  "active_when_group_selected"));

    // ── View ──────────────────────────────────────────────────────────────────
    r.add(A::make("fit_scene", "Fit Scene", "on_action_fit_scene", {"1"}));
    r.add(A::make("fit_selection",
                  "Fit Selection",
                  "on_action_fit_selection",
                  {"2"},
                  false,
                  false,
                  "active_when_selection"));
    r.add(A::make("zoom_in",
                  "Zoom In",
                  "on_action_zoom_in",
                  {"Ctrl++", "Ctrl+="}));
    r.add(A::make("zoom_out", "Zoom Out", "on_action_zoom_out", {"Ctrl+-"}));
    r.add(A::make("fullscreen",
                  "Fullscreen",
                  "on_action_fullscreen",
                  {"F11"},
                  true));
    r.add(A::make("always_on_top",
                  "Always On Top",
                  "on_action_always_on_top",
                  {"Ctrl+Shift+A"},
                  true));
    // Explicit default shortcut, unlike always_on_top above - this is
    // the ONLY way to turn it back off once it's on (mouse clicks no
    // longer reach this window at all, menu included - see
    // on_action_transparent_to_mouse()'s own comment).
    r.add(A::make("transparent_to_mouse",
                  "Transparent to Mouse",
                  "on_action_transparent_to_mouse",
                  {"Ctrl+T"},
                  true));
    r.add(A::make("show_menubar",
                  "Show Menu Bar",
                  "on_action_show_menubar",
                  {"Ctrl+M"},
                  true,
                  false,
                  {},
                  "View/show_menubar"));
    // Fades the menu bar and the tab bar out while the cursor is away
    // from the top strip. Only meaningful while the menu bar is shown;
    // MainWindow::applyMenubarState_() keeps the QAction disabled
    // otherwise.
    r.add(A::make("auto_hide_ui",
                  "Auto-Hide Interface",
                  "on_action_auto_hide_ui",
                  {"Ctrl+H"},
                  true,
                  false,
                  {},
                  "View/auto_hide_ui"));
    // Scene outliner dock (ui/hierarchy_panel.h) - persisted like
    // show_menubar/auto_hide_ui above, not just a one-shot toggle.
    r.add(A::make("hierarchy",
                  "Hierarchy",
                  "on_action_hierarchy",
                  {"Ctrl+J"},
                  true,
                  false,
                  {},
                  "View/hierarchy_panel"));

    // ── Insert ────────────────────────────────────────────────────────────────
    r.add(A::make("insert_images",
                  "Images...",
                  "on_action_insert_images",
                  {"Ctrl+I"}));
    r.add(A::make("insert_model", "3D model (.glb, .gltf)...", "on_action_insert_model"));
    // Was Ctrl+T - freed up for the new "transparent_to_mouse" action
    // above (Ctrl+T there matches a reference app's own binding for it).
    r.add(A::make("insert_text", "Text", "on_action_insert_text", {"Ctrl+N"}));

    // ── Transform ─────────────────────────────────────────────────────────────
    r.add(A::make("crop",
                  "Crop",
                  "on_action_crop",
                  {"Shift+C"},
                  false,
                  false,
                  "active_when_single_image"));
    r.add(A::make("flip_horizontally",
                  "Flip Horizontally",
                  "on_action_flip_horizontally",
                  {"H"},
                  false,
                  false,
                  "active_when_selection"));
    r.add(A::make("flip_vertically",
                  "Flip Vertically",
                  "on_action_flip_vertically",
                  {"V"},
                  false,
                  false,
                  "active_when_selection"));
    r.add(A::make("reset_scale",
                  "Reset Scale",
                  "on_action_reset_scale",
                  {"Ctrl+Shift+L"},
                  false,
                  false,
                  "active_when_selection"));
    r.add(A::make("reset_rotation",
                  "Reset Rotation",
                  "on_action_reset_rotation",
                  {"Ctrl+Shift+R"},
                  false,
                  false,
                  "active_when_selection"));
    r.add(A::make("reset_flip",
                  "Reset Flip",
                  "on_action_reset_flip",
                  {"Ctrl+Shift+F"},
                  false,
                  false,
                  "active_when_selection"));
    r.add(A::make("reset_crop",
                  "Reset Crop",
                  "on_action_reset_crop",
                  {"Ctrl+Shift+C"},
                  false,
                  false,
                  "active_when_selection"));
    r.add(A::make("reset_transforms",
                  "Reset All",
                  "on_action_reset_transforms",
                  {"Ctrl+Shift+T"},
                  false,
                  false,
                  "active_when_selection"));

    // ── Normalize ─────────────────────────────────────────────────────────────
    r.add(A::make("normalize_height",
                  "Normalize Height",
                  "on_action_normalize_height",
                  {"Shift+H"},
                  false,
                  false,
                  "active_when_selection"));
    r.add(A::make("normalize_width",
                  "Normalize Width",
                  "on_action_normalize_width",
                  {"Shift+W"},
                  false,
                  false,
                  "active_when_selection"));
    r.add(A::make("normalize_size",
                  "Normalize Size",
                  "on_action_normalize_size",
                  {"Shift+S"},
                  false,
                  false,
                  "active_when_selection"));

    // ── Arrange ───────────────────────────────────────────────────────────────
    r.add(A::make("arrange_optimal",
                  "Arrange Optimal",
                  "on_action_arrange_optimal",
                  {"Ctrl+P"},
                  false,
                  false,
                  "active_when_items_in_scene"));
    r.add(A::make("arrange_horizontal",
                  "Arrange Horizontal (by filename)",
                  "on_action_arrange_horizontal",
                  {"Ctrl+Shift+H"},
                  false,
                  false,
                  "active_when_items_in_scene"));
    r.add(A::make("arrange_vertical",
                  "Arrange Vertical (by filename)",
                  "on_action_arrange_vertical",
                  {"Ctrl+Shift+V"},
                  false,
                  false,
                  "active_when_items_in_scene"));
    r.add(A::make("arrange_square",
                  "Arrange Square (by filename)",
                  "on_action_arrange_square",
                  {"Ctrl+Shift+Q"},
                  false,
                  false,
                  "active_when_items_in_scene"));

    // ── Images ────────────────────────────────────────────────────────────────
    r.add(A::make("change_opacity",
                  "Change Image Opacity",
                  "on_action_change_opacity",
                  {"O"},
                  false,
                  false,
                  "active_when_selection"));
    r.add(A::make("grayscale",
                  "Toggle Grayscale",
                  "on_action_grayscale",
                  {"G"},
                  false,
                  false,
                  "active_when_selection"));
    r.add(A::make("show_color_gamut",
                  "Show Color Gamut",
                  "on_action_show_color_gamut",
                  {"C"},
                  false,
                  false,
                  "active_when_single_image"));
    r.add(A::make("sample_color",
                  "Sample Color",
                  "on_action_sample_color",
                  {"S"},
                  false,
                  false,
                  "active_when_items_in_scene"));

    // ── Settings ──────────────────────────────────────────────────────────────
    r.add(A::make("settings", "Settings", "on_action_settings", {"Ctrl+U"}));
    r.add(A::make("open_settings_dir",
                  "Open Settings Folder",
                  "on_action_open_settings_dir"));

    // ── Help ──────────────────────────────────────────────────────────────────
    r.add(A::make("help", "Help", "on_action_help", {"F1"}));
    r.add(A::make("about", "About", "on_action_about", {"Shift+F1"}));
    r.add(A::make("debuglog", "Show Debug Log", "on_action_debuglog"));

    return r;
}

} // namespace

ActionRegistry& get_actions()
{
    static ActionRegistry inst = build_registry();
    return inst;
}
