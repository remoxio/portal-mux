#include "app/GuestTab.h"
#include "app/Icons.h"
#include "app/PageRail.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QScrollArea>
#include <QStackedWidget>
#include <QVBoxLayout>

GuestTab::GuestTab(MakeConsole makeConsole, QWidget* parent) : QWidget(parent), makeConsole_(std::move(makeConsole))
{
    rail_ = new QListWidget;
    stack_ = new QStackedWidget;
    connect(rail_, &QListWidget::currentRowChanged, this, [this](int row) {
        for (int i = 0; i < stack_->count(); ++i) // only the shown page's width counts: the scroll bar is for it alone
            stack_->widget(i)->setSizePolicy(i == row ? QSizePolicy::Preferred : QSizePolicy::Ignored, QSizePolicy::Preferred);
        stack_->setCurrentIndex(row);
        QWidget* page = stack_->currentWidget();
        if (const auto c = consoles_.find(page); c != consoles_.end() && page->layout()->isEmpty() && makeConsole_)
            if (QWidget* console = makeConsole_(c->second)) page->layout()->addWidget(console);
        place();
        shown();
        emit pageChanged();
    });
    note_ = new QLabel;
    note_->setWordWrap(true);
    note_->hide();
    auto* right = new QVBoxLayout;
    auto* scroll = new QScrollArea; // a narrow window scrolls the page rather than growing past the screen
    scroll->setWidget(stack_);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    right->addWidget(scroll, 1);
    right->addWidget(note_);
    auto* body = new QHBoxLayout;
    body->setSpacing(12);
    railBox_ = pageRail(rail_);
    body->addWidget(railBox_);
    body->addLayout(right, 1);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 12, 12, 12);
    layout->addLayout(body, 1);
}

bool GuestTab::consoleShown() const { return consoles_.count(stack_->currentWidget()); }

QWidget* GuestTab::shownConsole() const
{
    QLayoutItem* item = consoleShown() ? stack_->currentWidget()->layout()->itemAt(0) : nullptr;
    return item ? item->widget() : nullptr;
}

void GuestTab::setFullScreen(bool on)
{
    fullScreen_ = on;
    place();
}

void GuestTab::setPagesShown(bool on)
{
    pagesShown_ = on;
    place();
}

void GuestTab::place()
{
    const bool alone = fullScreen_ || (!pagesShown_ && consoleShown()); // other pages keep the list: it leads back
    railBox_->setVisible(!alone);
    layout()->setContentsMargins(alone ? QMargins() : QMargins(12, 12, 12, 12));
}

void GuestTab::addWidgetPage(const QString& title, const char* icon, QWidget* widget)
{
    new QListWidgetItem(icons::lucide(icon), title, rail_);
    stack_->addWidget(widget);
}

QWidget* GuestTab::addConsolePage(const QString& title, const char* icon, const QString& which, int at)
{
    auto* page = new QWidget;
    (new QVBoxLayout(page))->setContentsMargins(0, 0, 0, 0);
    page->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    consoles_[page] = which;
    if (at < 0) at = stack_->count();
    stack_->insertWidget(at, page); // the stack first: the rail's shifted row then shows the same page
    rail_->insertItem(at, new QListWidgetItem(icons::lucide(icon), title));
    return page;
}
