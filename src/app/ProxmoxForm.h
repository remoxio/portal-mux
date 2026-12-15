#pragma once

#include "app/Proxmox.h"

#include <QDialog>

class QAbstractButton;
class QCheckBox;
class QComboBox;
class QFormLayout;
class QLineEdit;
class QDoubleSpinBox;
class QSpinBox;

// The web UI's edit windows: "Edit: Processors", fields in two columns, more behind Advanced, Reset.
// Each field remembers what it showed first: Reset goes back to it, and a window saves only what was changed.
namespace proxmox::form {

using Items = QList<std::pair<QString, QString>>; // what is saved, what it shows
Items items(std::initializer_list<std::pair<const char*, const char*>> list); // the texts translated
Items named(const QStringList& names);                                        // each saved as it shows

class Window : public QDialog {
public:
    Window(QWidget* parent, const QString& title);
    enum Column { Left, Right, Wide };
    void add(Column column, const QString& label, QWidget* field, const QString& tip = {}, bool advanced = false);
    void keepHidden(QWidget* field); // not shown, still the window's
    bool run();                      // true: OK

private:
    QFormLayout* rows_[2][3]; // [advanced][column]
    QWidget* more_;
    bool hasAdvanced_ = false, hasRight_ = false;
};

QComboBox* choice(const Items& items, const QString& current, bool editable = false); // editable: typed text is taken as it is
// a choice whose drop-down is a table: the first column is what the box shows
QComboBox* grid(const QStringList& headers, const std::vector<GridRow>& rows, const QString& current, bool editable = false);
void setRows(QComboBox* grid, const std::vector<GridRow>& rows, const QString& current); // another list, as an ISO storage's
QString picked(const QComboBox* box);
QSpinBox* number(int min, int max, int value, const QString& special = {}); // special: the minimum's text, the default
QDoubleSpinBox* decimal(double max, double value, const QString& special); // a rate as 12.5 MB/s; 0: special
QCheckBox* check(const QString& text, bool on);
QLineEdit* line(const QString& text, const QString& placeholder = {});
bool changed(const QWidget* field);
Items choicesOf(const QString& key, bool container); // a key's fixed choices: "ostype", "bios", "scsihw", "cache", "model", "vga"…
Items displayTypes();
QComboBox* storageGrid(const std::vector<proxmox::Storage>& storages, const QString& current); // Name, Type, Available, Size
std::vector<GridRow> storageRows(const std::vector<proxmox::Storage>& storages);

// a whole key: as it was, unless changed; a spin box's special value and an empty text are the default
QString keep(const QComboBox* box, const QString& was);
QString keep(const QSpinBox* box, const QString& was);
QString keep(const QCheckBox* box, const QString& was, const QString& on = QStringLiteral("1"), const QString& off = {});
QString keep(const QLineEdit* box, const QString& was);
// one property of a property string, if changed
void put(Props& p, const QComboBox* box, const QString& name);
void put(Props& p, const QCheckBox* box, const QString& name, const QString& on = QStringLiteral("1"), const QString& off = {});
void put(Props& p, const QSpinBox* box, const QString& name, int fallback); // Proxmox's default is left out
void put(Props& p, const QDoubleSpinBox* box, const QString& name);           // 0 is left out
void put(Props& p, const QLineEdit* box, const QString& name);
// the first item, bare or named: "host" in "host,flags=…" as in "cputype=host,flags=…"
QString head(const Props& p, const QString& name);
void setHead(Props& p, const QString& name, const QString& value);
void putHead(Props& p, const QComboBox* box, const QString& name);

} // namespace proxmox::form
