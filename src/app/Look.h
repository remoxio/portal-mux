#pragma once

#include <QColor>
#include <QFont>
#include <QFontDatabase>

class QAction;
class QFormLayout;
class QLabel;
class QMenu;
class QPoint;
class QPainter;
class QPalette;
class QRectF;
class QWidget;

// Where Qt's look differs from the platform's own apps
namespace look {

// Windows: WinUI's fonts; elsewhere Qt's
QFont systemFont(QFontDatabase::SystemFont kind);
QColor usageColor(double share, const QColor& normal); // as Proxmox's web UI: amber over 75%, red over 90%
// Windows: WinUI's metrics and fonts; macOS: AppKit's (Look_mac.mm)
void apply();
// a selected row as Dolphin's: the accent faint inside and a line of it around; the text keeps its colour
void paintSelection(QPainter* p, const QRectF& rect, const QPalette& palette, qreal radius);
// a form row with a hint under its field, small and dimmed, hidden while empty; the label stands for the row (setRowVisible, removeRow)
struct HintedRow {
    QLabel* label;
    QLabel* hint;
};
HintedRow hintedRow(QFormLayout* form, const QString& label, QWidget* field, const QString& hint = {});
// once the form is in its dialog: shown, a widget without a parent would be a window
void setHint(QLabel* hint, const QString& text);
// a context menu at `at` in `over`: AppKit's on macOS (Look_mac.mm), else Qt's; the action picked
QAction* popUp(QMenu* menu, QWidget* over, const QPoint& at);
#ifdef Q_OS_MACOS
// a dialog's title bar: the close button only, no line under it (Look_mac.mm)
void dialogTitleBar(QWidget* dialog);
// AppKit's Window and Help menus: tiling and the windows, the menu search
void systemMenus(QMenu* windows, QMenu* help);
#endif

} // namespace look
