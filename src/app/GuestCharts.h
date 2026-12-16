#pragma once

#include "app/Proxmox.h"

#include <QScrollArea>
#include <QWidget>

#include <memory>
#include <vector>

class QGridLayout;
class QPushButton;

// a guest's Summary: a header row, then the cells in pairs as Proxmox's web UI when the first fits twice, else one under another
class ChartPage : public QScrollArea {
public:
    ChartPage(QWidget* header, std::vector<QWidget*> cells, QWidget* parent = nullptr);

protected:
    void resizeEvent(QResizeEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void arrange();
    QGridLayout* grid_;
    std::vector<QWidget*> cells_;
    int columns_ = 0;
};

// One of Proxmox's web UI graphs: fields over time, with a tooltip of the values under the mouse.
class RrdChart : public QWidget {
public:
    enum Unit { Percent, Bytes, Rate };
    struct Field {
        QString key, label;
        QColor color;
    };
    RrdChart(const QString& title, std::vector<Field> fields, Unit unit) : title_(title), fields_(std::move(fields)), unit_(unit)
    {
        setMouseTracking(true);
        setMinimumHeight(200);
    }
    void setData(std::shared_ptr<const proxmox::Rrd> rrd)
    {
        rrd_ = std::move(rrd);
        hover_ = -1;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void leaveEvent(QEvent*) override
    {
        hover_ = -1;
        update();
    }

private:
    QRect plot() const { return rect().adjusted(84, 30, -10, -24); }
    QString format(double v) const
    {
        if (unit_ == Percent) return QStringLiteral("%1%").arg(v * 100, 0, 'f', v * 100 < 10 ? 2 : 1);
        const QString size = proxmox::humanSize((long long)std::llround(v));
        return unit_ == Rate ? size + QStringLiteral("/s") : size;
    }
    double x(size_t i) const
    {
        const QRect r = plot();
        const double t0 = double(rrd_->times.front()), t1 = double(rrd_->times.back());
        return r.left() + (double(rrd_->times[i]) - t0) / std::max(1.0, t1 - t0) * r.width();
    }
    const std::vector<double>* values(const Field& f) const
    {
        const auto v = rrd_->values.constFind(f.key);
        return v == rrd_->values.constEnd() ? nullptr : &*v;
    }

    QString title_;
    std::vector<Field> fields_;
    Unit unit_;
    std::shared_ptr<const proxmox::Rrd> rrd_;
    double top_ = 1;
    int hover_ = -1;
};

// A usage bar as Proxmox's web UI's: amber over 75%, red over 90%
class UsageBar : public QWidget {
public:
    UsageBar() { setFixedHeight(5); }
    void set(double share)
    {
        share_ = share;
        update();
    }
    void set(double used, double max) // hidden without a maximum
    {
        setVisible(max > 0);
        set(max > 0 ? used / max : 0);
    }

protected:
    void paintEvent(QPaintEvent*) override;

private:
    double share_ = 0;
};

// "12.50% (1.00 GiB of 8.00 GiB)"; without a maximum the size alone
QString usageText(double used, double max);
QString uptimeText(long long seconds); // "1 day 02:03:04"

// A guest's IP addresses as Proxmox's web UI shows them: the first two, each with a copy button; More: every interface
class AddressLines : public QWidget {
    Q_OBJECT
public:
    explicit AddressLines(QWidget* parent = nullptr);
    void setNics(const std::vector<proxmox::GuestNic>& nics, const QString& none); // none: the text without addresses

private:
    void showNics(); // the web UI's Network Information

    QWidget* none_;
    QWidget* lines_;
    QPushButton* more_;
    std::vector<proxmox::GuestNic> nics_;
    QStringList shown_;
};
