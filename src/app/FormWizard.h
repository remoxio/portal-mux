#pragma once

#include <QCheckBox>
#include <QCoreApplication>
#include <QDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QMessageBox>
#include <QPushButton>
#include <QTabWidget>
#include <QTreeWidget>
#include <QUrlQuery>
#include <QVBoxLayout>

#include <functional>

namespace proxmox::form {

// The web UI's wizards: tabs of two columns, Back and Next, a Confirm tab with what is sent and "Start after created".
class Wizard : public QDialog {
    static QString text(const char* s) { return QCoreApplication::translate("ProxmoxGuestActions", s); }

public:
    struct Tab {
        QFormLayout *left, *right;
        QVBoxLayout* below;
    };
    Wizard(QWidget* parent, const QString& title) : QDialog(parent)
    {
        setWindowTitle(title);
        tabs_ = new QTabWidget;
        back_ = new QPushButton(text("&Back"));
        next_ = new QPushButton(text("&Next"));
        finish_ = new QPushButton(text("&Finish"));
        auto* cancel = new QPushButton(text("Cancel"));
        for (QPushButton* b : {back_, next_, finish_, cancel}) b->setAutoDefault(false);
        next_->setDefault(true);
        connect(back_, &QPushButton::clicked, this, [this] { tabs_->setCurrentIndex(tabs_->currentIndex() - 1); });
        connect(next_, &QPushButton::clicked, this, [this] {
            if (valid()) tabs_->setCurrentIndex(tabs_->currentIndex() + 1);
        });
        connect(finish_, &QPushButton::clicked, this, [this] {
            if (valid()) accept();
        });
        connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
        connect(tabs_, &QTabWidget::currentChanged, this, [this](int i) {
            back_->setEnabled(i > 0);
            const bool last = i == tabs_->count() - 1;
            next_->setVisible(!last);
            finish_->setVisible(last);
            (last ? finish_ : next_)->setDefault(true);
            if (last && list_) showParams();
        });
        auto* buttons = new QHBoxLayout;
        buttons->addStretch();
        for (QPushButton* b : {back_, next_, finish_, cancel}) buttons->addWidget(b);
        auto* layout = new QVBoxLayout(this);
        layout->addWidget(tabs_, 1);
        layout->addLayout(buttons);
        resize(760, 480);
    }
    Tab add(const QString& title)
    {
        auto* page = new QWidget;
        auto* columns = new QHBoxLayout;
        columns->setSpacing(24);
        Tab t{new QFormLayout, new QFormLayout, new QVBoxLayout(page)};
        for (QFormLayout* f : {t.left, t.right}) {
            f->setVerticalSpacing(8);
            columns->addLayout(f, 1);
        }
        t.below->addLayout(columns);
        tabs_->addTab(page, title);
        return t;
    }
    // last: the parameters, a check of the tabs (an error moves there and says why)
    bool run(std::function<QUrlQuery()> params, std::function<std::pair<int, QString>()> check)
    {
        params_ = std::move(params);
        check_ = std::move(check);
        Tab confirm = add(text("Confirm"));
        list_ = new QTreeWidget;
        list_->setHeaderLabels({text("Key"), text("Value")});
        list_->setRootIsDecorated(false);
        confirm.below->addWidget(list_, 1);
        start_ = new QCheckBox(text("Start after created"));
        confirm.below->addWidget(start_);
        tabs_->setCurrentIndex(0);
        back_->setEnabled(false);
        finish_->hide();
        next_->show();
        next_->setDefault(true);
        return exec() == QDialog::Accepted;
    }
    bool startAfter() const { return start_->isChecked(); }
    QUrlQuery params() const
    {
        QUrlQuery q = params_();
        if (start_->isChecked()) q.addQueryItem(QStringLiteral("start"), QStringLiteral("1"));
        return q;
    }

private:
    bool valid()
    {
        const auto [tab, error] = check_();
        if (error.isEmpty() || tab > tabs_->currentIndex()) return true;
        tabs_->setCurrentIndex(tab);
        QMessageBox::warning(this, windowTitle(), error);
        return false;
    }
    void showParams()
    {
        list_->clear();
        for (const auto& [key, value] : params_().queryItems(QUrl::FullyDecoded))
            new QTreeWidgetItem(list_, {key, key.contains(QLatin1String("password")) ? QStringLiteral("********") : value});
        list_->resizeColumnToContents(0);
    }

    QTabWidget* tabs_;
    QPushButton *back_, *next_, *finish_;
    QTreeWidget* list_ = nullptr;
    QCheckBox* start_ = nullptr;
    std::function<QUrlQuery()> params_;
    std::function<std::pair<int, QString>()> check_;
};

} // namespace proxmox::form
