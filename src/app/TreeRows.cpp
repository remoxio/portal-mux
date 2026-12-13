#include "app/TreeRows.h"

#include "app/Icons.h"
#include "app/Look.h"

#include <QAction>
#include <QApplication>
#include <QLineEdit>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QTreeView>

#include <algorithm>
#include <utility>

QSize TreeDelegate::sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    return {160, std::max(26, option.fontMetrics.height() + 10) + (spaced(index) ? gap : 0)};
}

void TreeDelegate::paint(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    QStyleOptionViewItem opt(option);
    initStyleOption(&opt, index);
    opt.rect = body(opt.rect, index);
    const bool selected = opt.state & QStyle::State_Selected;
    const QVariant data = index.data(RowRole);
    const TreeRow row = data.value<TreeRow>();
    const QColor text = opt.palette.color(QPalette::Normal, selected ? QPalette::HighlightedText : QPalette::Text);
    QColor dim = text;
    dim.setAlphaF(0.55);
    if (data.isValid() && row.kind == TreeRow::Header && !selected) {
        QColor band = text;
        band.setAlphaF(0.06);
        p->fillRect(opt.rect, band);
    }
    const QWidget* widget = opt.widget;
    (widget ? widget->style() : QApplication::style())->drawPrimitive(QStyle::PE_PanelItemViewItem, &opt, p, widget);
    const auto* view = qobject_cast<const QTreeView*>(parent());
    const int cy = opt.rect.center().y();
    const QRect chevron = chevronRect(option.rect, index);
    p->save();
    if (data.isValid() && row.kind == TreeRow::Item) { // the guide down from its group's chevron
        QColor guide = text;
        guide.setAlphaF(0.15);
        p->setPen(guide);
        p->drawLine(chevron.center().x() - indent, opt.rect.top(), chevron.center().x() - indent, opt.rect.bottom());
    }
    if (view && index.model()->hasChildren(index))
        icons::lucide(view->isExpanded(index) ? "chevron-down" : "chevron-right", dim).paint(p, chevron);
    int left = chevron.right() + 3, right = dotsRect(opt.rect).left() - 6;
    if (!data.isValid()) { // a hint
        p->setPen(selected ? text : index.data(ColorRole).value<QColor>());
        p->drawText(QRect(left, opt.rect.top(), right - left, opt.rect.height()), Qt::AlignLeft | Qt::AlignVCenter,
                    opt.fontMetrics.elidedText(opt.text, Qt::ElideRight, right - left));
        return p->restore();
    }
    if (selected) icons::lucide("ellipsis", text).paint(p, dotsRect(opt.rect));
    const bool muted = row.dim && !selected;
    icons::lucide(row.icon, muted ? dim : text).paint(p, QRect(left, cy - 8, 16, 16));
    left += 22;
    const QRect slot(right - 15, cy - 8, 16, 16); // a state icon's, a header's dot
    const QColor normal = selected ? text : opt.palette.color(QPalette::Highlight); // a bar's or graph's below 75%
    if (row.kind == TreeRow::Header) {
        p->setRenderHint(QPainter::Antialiasing);
        p->setPen(Qt::NoPen);
        p->setBrush(row.mark);
        p->drawEllipse(QRectF(slot).center(), 4, 4);
        right = slot.left() - 6;
    } else if (row.kind == TreeRow::Group && row.memory >= 0) {
        const QString percent = QStringLiteral("%1%").arg(qRound(row.memory * 100));
        const int w = opt.fontMetrics.horizontalAdvance(QStringLiteral("100%"));
        p->setPen(dim);
        p->drawText(QRect(right - w + 1, opt.rect.top(), w, opt.rect.height()), Qt::AlignRight | Qt::AlignVCenter, percent);
        const QRectF bar(right - w - 6 - 44, cy - 2, 44, 4);
        QColor track = text;
        track.setAlphaF(0.15);
        p->setRenderHint(QPainter::Antialiasing);
        p->setPen(Qt::NoPen);
        p->setBrush(track);
        p->drawRoundedRect(bar, 2, 2);
        p->setBrush(look::usageColor(row.memory, normal));
        p->drawRoundedRect(QRectF(bar.left(), bar.top(), bar.width() * std::clamp(row.memory, 0.0, 1.0), bar.height()), 2, 2);
        right = int(bar.left()) - 8;
    } else if (row.kind == TreeRow::Item) {
        if (row.state) icons::lucide(row.state, selected ? text : row.mark).paint(p, slot);
        right = slot.left() - 8;
        const int w = std::max(opt.fontMetrics.horizontalAdvance(QStringLiteral("0000")), opt.fontMetrics.horizontalAdvance(row.right));
        p->setPen(dim);
        p->drawText(QRect(right - w + 1, opt.rect.top(), w, opt.rect.height()), Qt::AlignRight | Qt::AlignVCenter, row.right);
        right -= w + 8;
    }
    if (row.graph) { // coloured by the newest sample
        const QRect graph(right - 35, cy - 7, 36, 14);
        paintCpuGraph(p, graph, row.cpu, dim, look::usageColor(row.cpu.empty() ? 0 : row.cpu.back() / 100.0, normal));
        right = graph.left() - 8;
    }
    if (!row.right.isEmpty() && row.kind == TreeRow::Group) {
        p->setPen(dim);
        p->drawText(QRect(left, opt.rect.top(), right - left, opt.rect.height()), Qt::AlignRight | Qt::AlignVCenter, row.right);
        right -= opt.fontMetrics.horizontalAdvance(row.right) + 8;
    }
    QFont font = opt.font;
    if (row.kind != TreeRow::Item) font.setWeight(QFont::DemiBold);
    const QFontMetrics metrics(font);
    p->setFont(font);
    p->setPen(muted ? dim : text);
    p->drawText(QRect(left, opt.rect.top(), std::max(0, right - left), opt.rect.height()), Qt::AlignLeft | Qt::AlignVCenter,
                metrics.elidedText(row.name, Qt::ElideRight, std::max(0, right - left)));
    p->restore();
}

bool TreeDelegate::editorEvent(QEvent* event, QAbstractItemModel* model, const QStyleOptionViewItem& option, const QModelIndex& index)
{
    auto* view = qobject_cast<QTreeView*>(parent());
    const QEvent::Type type = event->type();
    const QRect dots = dotsRect(body(option.rect, index));
    if (view && index.data(RowRole).isValid() && view->selectionModel()->isSelected(index) &&
        (type == QEvent::MouseButtonPress || type == QEvent::MouseButtonRelease || type == QEvent::MouseButtonDblClick) &&
        dots.adjusted(-4, -5, 4, 5).contains(static_cast<QMouseEvent*>(event)->position().toPoint())) {
        if (type == QEvent::MouseButtonRelease && static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton)
            emit view->customContextMenuRequested(dots.bottomLeft()); // as a right-click on the row
        return true;
    }
    return PanelDelegate::editorEvent(event, model, option, index);
}

QRect TreeDelegate::chevronRect(const QRect& row, const QModelIndex& index) const
{
    int depth = 0;
    for (QModelIndex i = index.parent(); i.isValid(); i = i.parent()) ++depth;
    const QRect b = body(row, index);
    return {b.left() + 4 + depth * indent, b.center().y() - 8, 16, 16};
}
QLineEdit* filterBox(std::function<void()> changed)
{
    auto* box = new QLineEdit;
    box->setPlaceholderText(QCoreApplication::translate("TreeRows", "Filter resources…"));
    box->setClearButtonEnabled(true);
    box->addAction(icons::lucide("search"), QLineEdit::LeadingPosition);
    QObject::connect(box, &QLineEdit::textChanged, box, std::move(changed));
    return box;
}

QAction* menuAction(const char* icon, const QString& text, const QList<QAction*>& items, QObject* owner)
{
    auto* a = new QAction(icons::lucide(icon), text, owner);
    auto* menu = new QMenu;
    QObject::connect(a, &QObject::destroyed, menu, &QObject::deleteLater);
    for (QAction* item : items) {
        if (item) menu->addAction(item);
        else menu->addSeparator();
    }
    a->setMenu(menu);
    return a;
}
