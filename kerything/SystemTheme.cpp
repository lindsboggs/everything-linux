// SPDX-License-Identifier: GPL-3.0-or-later
#include "SystemTheme.h"
#include <QApplication>
#include <QPalette>
#include <QStyleHints>
#include <gio/gio.h>

namespace {
struct Colors {
    const char *window, *windowText, *base, *alternateBase, *button, *text, *toolTipBase, *highlight,
        *light, *midlight, *mid, *dark, *shadow, *link, *linkVisited, *placeholder, *disabledText,
        *disabledButton, *inactiveHighlight;
};
// Adwaita-like light and dark palettes, built from scratch so switching never
// starts from a palette that platform integration already darkened (or not).
constexpr Colors LightColors{"#f6f5f4", "#2e3436", "#ffffff", "#f3f3f2", "#ededec", "#2e3436", "#ffffff", "#3584e4",
    "#ffffff", "#f8f8f7", "#c0bfbc", "#9a9996", "#77767b", "#1b6acb", "#803378", "#6f7474", "#929595",
    "#f1f0ef", "#c3d7f3"};
constexpr Colors DarkColors{"#242424", "#eeeeec", "#1e1e1e", "#292929", "#303030", "#eeeeec", "#303030", "#3584e4",
    "#505050", "#3a3a3a", "#454545", "#181818", "#000000", "#78aeed", "#c061cb", "#a3a3a1", "#808080",
    "#2a2a2a", "#2c4a70"};
QPalette makePalette(const Colors& c) {
    QPalette palette;
    for (auto group : {QPalette::Active, QPalette::Inactive, QPalette::Disabled}) {
        palette.setColor(group, QPalette::Window, QColor(c.window));
        palette.setColor(group, QPalette::Base, QColor(c.base));
        palette.setColor(group, QPalette::AlternateBase, QColor(c.alternateBase));
        palette.setColor(group, QPalette::Button, QColor(c.button));
        palette.setColor(group, QPalette::ToolTipBase, QColor(c.toolTipBase));
        for (auto role : {QPalette::WindowText, QPalette::Text, QPalette::ButtonText, QPalette::ToolTipText})
            palette.setColor(group, role, QColor(group == QPalette::Disabled ? c.disabledText : c.text));
        palette.setColor(group, QPalette::BrightText, Qt::white);
        palette.setColor(group, QPalette::Highlight, QColor(c.highlight));
        palette.setColor(group, QPalette::HighlightedText, Qt::white);
        palette.setColor(group, QPalette::Light, QColor(c.light));
        palette.setColor(group, QPalette::Midlight, QColor(c.midlight));
        palette.setColor(group, QPalette::Mid, QColor(c.mid));
        palette.setColor(group, QPalette::Dark, QColor(c.dark));
        palette.setColor(group, QPalette::Shadow, QColor(c.shadow));
        palette.setColor(group, QPalette::Link, QColor(c.link));
        palette.setColor(group, QPalette::LinkVisited, QColor(c.linkVisited));
        // Search box placeholder and the filter dropdown's "Manage Filters" hint.
        palette.setColor(group, QPalette::PlaceholderText, QColor(group == QPalette::Disabled ? c.disabledText : c.placeholder));
        palette.setColor(group, QPalette::Accent, QColor(c.highlight));
    }
    palette.setColor(QPalette::Disabled, QPalette::Button, QColor(c.disabledButton));
    palette.setColor(QPalette::Disabled, QPalette::Highlight, QColor(c.mid));
    palette.setColor(QPalette::Inactive, QPalette::Highlight, QColor(c.inactiveHighlight));
    palette.setColor(QPalette::Inactive, QPalette::HighlightedText, QColor(c.text));
    return palette;
}
class Theme final : public QObject {
    QApplication& app_;
    GSettings* settings_ = nullptr;
    bool applying_ = false;
    int applied_ = -1; // -1 none yet, 0 light, 1 dark
public:
    explicit Theme(QApplication& app) : QObject(&app), app_(app) {
        auto* source = g_settings_schema_source_get_default();
        auto* schema = source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.interface", TRUE) : nullptr;
        if (schema) {
            settings_ = g_settings_new_full(schema, nullptr, nullptr); g_settings_schema_unref(schema);
            g_signal_connect(settings_, "changed::color-scheme", G_CALLBACK(changed), this);
            g_signal_connect(settings_, "changed::gtk-theme", G_CALLBACK(changed), this);
        }
        connect(app.styleHints(), &QStyleHints::colorSchemeChanged, this, [this] { apply(); });
        apply();
    }
    ~Theme() override { if (settings_) { g_signal_handlers_disconnect_by_data(settings_, this); g_object_unref(settings_); } }
    static void changed(GSettings*, gchar*, gpointer self) { static_cast<Theme*>(self)->apply(); }
    void apply() {
        if (applying_) return;
        applying_ = true;
        bool dark = app_.styleHints()->colorScheme() == Qt::ColorScheme::Dark;
        if (settings_) {
            char* scheme = g_settings_get_string(settings_, "color-scheme");
            char* theme = g_settings_get_string(settings_, "gtk-theme");
            const QString preference = QString::fromUtf8(scheme);
            if (preference == "prefer-dark") dark = true;
            else if (preference == "prefer-light") dark = false;
            else dark = QString::fromUtf8(theme).endsWith("-dark", Qt::CaseInsensitive);
            g_free(scheme); g_free(theme);
        }
        app_.styleHints()->setColorScheme(dark ? Qt::ColorScheme::Dark : Qt::ColorScheme::Light);
        // GTK3 + Fusion/offscreen can report a light palette despite prefer-dark
        // (and a stale dark one after switching back), so set both explicitly.
        if (applied_ == int(dark)) { applying_ = false; return; }
        applied_ = int(dark);
        const auto palette = makePalette(dark ? DarkColors : LightColors);
        app_.setPalette(palette);
        applying_ = false;
    }
};
}
void SystemTheme::install(QApplication& app) { new Theme(app); }
