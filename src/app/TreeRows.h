#pragma once

#include "app/PanelTree.h"

#include <QColor>
#include <QList>
#include <QString>

#include <functional>
#include <vector>

class QAction;
class QLineEdit;
class QObject;

// A row of the sidebar's resource trees (Proxmox, Azure), drawn on one line by TreeDelegate
struct TreeRow {
    enum Kind { Header, Group, Item } kind = Item; // a server or account, a node or subscription, a guest or VM
    const char* icon = "monitor"; // Lucide
    QString name, right;          // right: an item's ID or size, a group's note
    bool dim = false;
    const char* state = nullptr;  // an item's state icon
    QColor mark;                  // its colour, a header's dot
    double memory = -1;           // a group's used share: a bar
    bool graph = false;           // a CPU graph of `cpu`
    std::vector<float> cpu;       // percent, the newest last
};

// An indented tree with chevrons on the left; a hint row has no TreeRow, its text colour in ColorRole; the selected row's … opens its menu
class TreeDelegate : public PanelDelegate {
public:
    static constexpr int RowRole = Qt::UserRole + 1, ColorRole = Qt::UserRole + 2;

    using PanelDelegate::PanelDelegate;
    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override;
    void paint(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index) const override;
    bool editorEvent(QEvent* event, QAbstractItemModel* model, const QStyleOptionViewItem& option, const QModelIndex& index) override;

protected:
    std::optional<GuestRow> row(const QModelIndex&) const override { return std::nullopt; }
    QRect chevronRect(const QRect& row, const QModelIndex& index) const override;

private:
    static constexpr int indent = 16, gap = 8;
    static bool spaced(const QModelIndex& index) { return !index.parent().isValid() && index.row() > 0; } // a gap above each next header
    static QRect body(const QRect& row, const QModelIndex& index) { return row.adjusted(0, spaced(index) ? gap : 0, 0, 0); }
    static QRect dotsRect(const QRect& body) { return {body.right() - 19, body.center().y() - 8, 16, 16}; }
};

QLineEdit* filterBox(std::function<void()> changed); // "Filter resources…", with a search icon and a clear button
QAction* menuAction(const char* icon, const QString& text, const QList<QAction*>& items, QObject* owner); // a title button's menu; null: a separator
