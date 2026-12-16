#include "app/GuestCharts.h"
#include "app/Icons.h"
#include "app/Look.h"

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QRegularExpression>
#include <QStyle>
#include <QToolButton>
#include <QToolTip>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

ChartPage::ChartPage(QWidget* header, std::vector<QWidget*> cells, QWidget* parent) : QScrollArea(parent), cells_(std::move(cells))
{
    auto* content = new QWidget;
    grid_ = new QGridLayout(content);
    grid_->setContentsMargins(0, 0, 8, 0);
    grid_->addWidget(header, 0, 0, 1, 2);
    cells_.front()->installEventFilter(this); // its width grows once its values are in
    setWidgetResizable(true);
    setFrameShape(QFrame::NoFrame);
    setWidget(content);
    arrange();
}

void ChartPage::resizeEvent(QResizeEvent* event)
{
    QScrollArea::resizeEvent(event);
    arrange();
}

bool ChartPage::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == cells_.front() && event->type() == QEvent::LayoutRequest) arrange();
    return QScrollArea::eventFilter(watched, event);
}

void ChartPage::arrange()
{
    // from its own width, not the viewport's: a scroll bar coming and going can't flip it
    const int room = width() - 8 - style()->pixelMetric(QStyle::PM_ScrollBarExtent) - grid_->horizontalSpacing();
    const int columns = cells_.size() < 2 || room < 2 * cells_.front()->minimumSizeHint().width() ? 1 : 2;
    for (int c : {0, 1}) grid_->setColumnMinimumWidth(c, columns == 2 ? room / 2 : 0); // equal: the grid would give the first its preferred width first
    if (columns == columns_) return;
    columns_ = columns;
    for (int r = 0; r < grid_->rowCount(); ++r) grid_->setRowStretch(r, 0);
    for (int i = 0; i < int(cells_.size()); ++i) {
        grid_->removeWidget(cells_[i]);
        if (columns == 2) grid_->addWidget(cells_[i], 1 + i / 2, i % 2);
        else grid_->addWidget(cells_[i], 1 + i, 0, 1, 2);
    }
    grid_->setColumnStretch(0, 1);
    grid_->setColumnStretch(1, columns == 2 ? 1 : 0);
    grid_->setRowStretch(columns == 2 ? 2 + int(cells_.size() - 1) / 2 : 1 + int(cells_.size()), 1);
}

void RrdChart::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const QColor text = palette().color(QPalette::WindowText), dim = palette().color(QPalette::PlaceholderText);
    QFont bold = font();
    bold.setBold(true);
    p.setFont(bold);
    p.setPen(text);
    p.drawText(QRect(4, 0, width(), 22), Qt::AlignLeft | Qt::AlignVCenter, title_);
    p.setFont(font());
    int lx = width() - 10;
    for (auto f = fields_.rbegin(); f != fields_.rend(); ++f) {
        const int w = fontMetrics().horizontalAdvance(f->label);
        lx -= w;
        p.setPen(text);
        p.drawText(QRect(lx, 0, w, 22), Qt::AlignVCenter, f->label);
        lx -= 16;
        p.fillRect(QRect(lx, 6, 10, 10), f->color);
        lx -= 14;
    }
    const QRect r = plot();
    if (!rrd_ || rrd_->times.size() < 2) {
        p.setPen(dim);
        p.drawText(r, Qt::AlignCenter, tr("No data"));
        return;
    }
    double most = 0;
    for (const Field& f : fields_)
        if (const auto* v = values(f))
            for (double d : *v)
                if (!std::isnan(d)) most = std::max(most, d);
    if (most <= 0) most = unit_ == Percent ? 0.01 : 1024;
    double base = 1; // sizes in steps of a whole unit, as 2 GiB
    if (unit_ != Percent)
        while (most / base >= 1024) base *= 1024;
    const double rough = most / base / 4, power = std::pow(10.0, std::floor(std::log10(rough))), m = rough / power;
    const double step = (m <= 1 ? 1 : m <= 2 ? 2 : m <= 2.5 ? 2.5 : m <= 5 ? 5 : 10) * power * base;
    top_ = step * 4;
    QColor grid = dim;
    grid.setAlpha(60);
    for (int i = 0; i <= 4; ++i) {
        const int y = r.bottom() - r.height() * i / 4;
        p.setPen(grid);
        p.drawLine(r.left(), y, r.right(), y);
        p.setPen(dim);
        static const QRegularExpression zeros(QStringLiteral("\\.0+(?=\\D|$)"));
        p.drawText(QRect(0, y - 10, r.left() - 6, 20), Qt::AlignRight | Qt::AlignVCenter, format(step * i).remove(zeros));
    }
    const qint64 t0 = rrd_->times.front(), t1 = rrd_->times.back();
    const QString timeFormat = t1 - t0 <= 2 * 86400 ? QStringLiteral("HH:mm") : t1 - t0 <= 62 * 86400 ? QStringLiteral("MMM d") : QStringLiteral("MMM yyyy");
    for (int i = 0; i <= 4; ++i) {
        const int px = r.left() + r.width() * i / 4;
        const QString label = QDateTime::fromSecsSinceEpoch(t0 + (t1 - t0) * i / 4).toString(timeFormat);
        const int w = fontMetrics().horizontalAdvance(label);
        p.drawText(QRect(std::clamp(px - w / 2, r.left() - 20, width() - w), r.bottom() + 4, w, 18), Qt::AlignCenter, label);
    }
    auto y = [&](double v) { return r.bottom() - v / top_ * r.height(); };
    for (const Field& f : fields_) {
        const auto* v = values(f);
        if (!v) continue;
        QPainterPath line, area;
        bool open = false;
        double startX = 0, lastX = 0;
        auto close = [&] {
            if (!open) return;
            area.lineTo(lastX, r.bottom());
            area.lineTo(startX, r.bottom());
            area.closeSubpath();
            open = false;
        };
        for (size_t i = 0; i < v->size(); ++i) {
            const double d = (*v)[i];
            if (std::isnan(d)) {
                close();
                continue;
            }
            const QPointF pt(x(i), y(d));
            if (!open) {
                line.moveTo(pt);
                area.moveTo(pt.x(), r.bottom());
                area.lineTo(pt);
                startX = pt.x();
                open = true;
            } else {
                line.lineTo(pt);
                area.lineTo(pt);
            }
            lastX = pt.x();
        }
        close();
        QColor fill = f.color;
        fill.setAlpha(70);
        p.fillPath(area, fill);
        p.setPen(QPen(f.color, 1.5));
        p.drawPath(line);
    }
    if (hover_ >= 0) {
        p.setPen(QPen(dim, 1, Qt::DashLine));
        p.drawLine(QPointF(x(size_t(hover_)), r.top()), QPointF(x(size_t(hover_)), r.bottom()));
    }
}

void RrdChart::mouseMoveEvent(QMouseEvent* event)
{
    const QRect r = plot();
    if (!rrd_ || rrd_->times.size() < 2 || !r.contains(event->position().toPoint())) {
        hover_ = -1;
        QToolTip::hideText();
        return update();
    }
    size_t best = 0;
    for (size_t i = 1; i < rrd_->times.size(); ++i)
        if (std::abs(x(i) - event->position().x()) < std::abs(x(best) - event->position().x())) best = i;
    hover_ = int(best);
    QStringList lines = {QLocale().toString(QDateTime::fromSecsSinceEpoch(rrd_->times[best]), QLocale::ShortFormat)};
    for (const Field& f : fields_)
        if (const auto* v = values(f); v && !std::isnan((*v)[best])) lines << QStringLiteral("%1: %2").arg(f.label, format((*v)[best]));
    QToolTip::showText(event->globalPosition().toPoint(), lines.join(QLatin1Char('\n')), this);
    update();
}

QString usageText(double used, double max)
{
    if (max <= 0) return proxmox::humanSize((long long)used);
    return QCoreApplication::translate("GuestCharts", "%1% (%2 of %3)")
        .arg(used / max * 100, 0, 'f', 2)
        .arg(proxmox::humanSize((long long)used), proxmox::humanSize((long long)max));
}

QString uptimeText(long long seconds)
{
    const long long days = seconds / 86400;
    const QString time = QStringLiteral("%1:%2:%3")
                             .arg(seconds / 3600 % 24, 2, 10, QLatin1Char('0'))
                             .arg(seconds / 60 % 60, 2, 10, QLatin1Char('0'))
                             .arg(seconds % 60, 2, 10, QLatin1Char('0'));
    if (!days) return time;
    return (days == 1 ? QCoreApplication::translate("GuestCharts", "1 day %1") : QCoreApplication::translate("GuestCharts", "%1 days %2").arg(days)).arg(time);
}

void UsageBar::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    QColor track = palette().color(QPalette::Text);
    track.setAlphaF(0.15);
    p.setBrush(track);
    p.drawRoundedRect(QRectF(rect()), 2.5, 2.5);
    p.setBrush(look::usageColor(share_, palette().color(QPalette::Highlight)));
    p.drawRoundedRect(QRectF(0, 0, width() * std::clamp(share_, 0.0, 1.0), height()), 2.5, 2.5);
}

AddressLines::AddressLines(QWidget* parent) : QWidget(parent)
{
    auto* column = new QVBoxLayout(this);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(0);
    auto* none = new QLabel(QStringLiteral("…"));
    none->setTextInteractionFlags(Qt::TextSelectableByMouse);
    none->setWordWrap(true);
    none_ = none;
    column->addWidget(none_);
    lines_ = new QWidget;
    auto* lines = new QVBoxLayout(lines_);
    lines->setContentsMargins(0, 0, 0, 0);
    lines->setSpacing(0);
    column->addWidget(lines_);
    more_ = new QPushButton(tr("More"));
    more_->setToolTip(tr("Every network interface: name, MAC address, addresses"));
    more_->hide();
    connect(more_, &QPushButton::clicked, this, &AddressLines::showNics);
    column->addWidget(more_, 0, Qt::AlignLeft);
}

void AddressLines::setNics(const std::vector<proxmox::GuestNic>& nics, const QString& none)
{
    nics_ = nics;
    more_->setVisible(!nics.empty());
    const QStringList ips = proxmox::defaultAddresses(nics);
    static_cast<QLabel*>(none_)->setText(none);
    none_->setVisible(ips.isEmpty());
    if (ips == shown_) return; // the lines kept: a selection or hover in them stays
    shown_ = ips;
    QLayout* lines = lines_->layout();
    while (lines->count() > 0) {
        QLayoutItem* item = lines->takeAt(0);
        delete item->widget();
        delete item;
    }
    for (const QString& ip : ips) {
        auto* line = new QWidget;
        auto* layout = new QHBoxLayout(line);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(2);
        auto* address = new QLabel(ip);
        address->setTextInteractionFlags(Qt::TextSelectableByMouse);
        auto* copy = new QToolButton;
        copy->setIcon(icons::lucide("copy"));
        copy->setIconSize(QSize(14, 14));
        copy->setAutoRaise(true);
        copy->setToolTip(tr("Copy %1").arg(ip));
        connect(copy, &QToolButton::clicked, copy, [copy, ip] {
            QGuiApplication::clipboard()->setText(ip);
            QToolTip::showText(copy->mapToGlobal(QPoint(0, copy->height())), tr("Copied"), copy);
        });
        layout->addWidget(address);
        layout->addWidget(copy);
        layout->addStretch();
        lines->addWidget(line);
    }
}

void AddressLines::showNics()
{
    auto* dialog = new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(tr("Network Information"));
    dialog->setProperty("resizable", true); // a list: not held to one size on Wayland
    auto* list = new QTreeWidget;
    list->setHeaderLabels({tr("Name"), tr("MAC address"), tr("IP address")});
    list->setRootIsDecorated(false);
    list->setSelectionBehavior(QAbstractItemView::SelectItems);
    for (const proxmox::GuestNic& nic : nics_) {
        auto* item = new QTreeWidgetItem(list, {nic.name, nic.mac, nic.addresses.join(QLatin1Char('\n'))});
        item->setTextAlignment(2, Qt::AlignRight | Qt::AlignVCenter);
    }
    list->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    list->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    list->header()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    list->headerItem()->setTextAlignment(2, Qt::AlignRight | Qt::AlignVCenter);
    auto* copy = new QAction(icons::lucide("copy"), tr("&Copy"), list);
    copy->setShortcut(QKeySequence::Copy);
    copy->setShortcutContext(Qt::WidgetShortcut);
    connect(copy, &QAction::triggered, list, [list] {
        if (const QTreeWidgetItem* item = list->currentItem()) QGuiApplication::clipboard()->setText(item->text(list->currentColumn()));
    });
    list->addAction(copy);
    list->setContextMenuPolicy(Qt::ActionsContextMenu);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    auto* layout = new QVBoxLayout(dialog);
    layout->addWidget(list);
    layout->addWidget(buttons);
    dialog->resize(600, 300);
    dialog->show();
}
