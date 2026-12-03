#include "app/SplitView.h"

#include <QApplication>
#include <QSplitter>
#include <QVBoxLayout>

#include <algorithm>

SplitView::SplitView(QWidget* first, QWidget* parent) : QWidget(parent), layout_(new QVBoxLayout(this))
{
    layout_->setContentsMargins(0, 0, 0, 0);
    layout_->addWidget(first);
    first->show(); // the tab widget may have hidden it
    watch(first);
    current_ = first;
    connect(qApp, &QApplication::focusChanged, this, [this](QWidget*, QWidget* now) {
        for (QWidget* p : pages_)
            if (now && (now == p || p->isAncestorOf(now)) && p != current_) {
                current_ = p;
                emit currentChanged();
            }
    });
}

SplitView::~SplitView()
{
    // QWidget deletes the pages after our members are gone, so their signals must not reach us
    disconnect(qApp, nullptr, this, nullptr);
    for (QWidget* p : pages_) disconnect(p, nullptr, this, nullptr);
}

void SplitView::watch(QWidget* page)
{
    pages_.push_back(page);
    connect(page, &QObject::destroyed, this, [this, page] { // the session ended or was disconnected
        std::erase(pages_, page);
        if (current_ == page) current_ = nullptr; // QPointer clears only after destroyed()
        if (pages_.empty()) return emit emptied();
        QMetaObject::invokeMethod(this, [this] { // once its splitter has let go of it
            tidy();
            if (QWidget* c = current()) c->setFocus();
            emit pagesChanged();
            emit currentChanged();
        }, Qt::QueuedConnection);
    });
    emit pagesChanged();
}

void SplitView::split(QWidget* beside, QWidget* page, Qt::Orientation orientation)
{
    auto* parent = qobject_cast<QSplitter*>(beside->parentWidget());
    if (parent && parent->orientation() == orientation) {
        parent->insertWidget(parent->indexOf(beside) + 1, page);
        parent->setSizes(QList<int>(parent->count(), 1000)); // all as large
    } else {
        auto* splitter = new QSplitter(orientation);
        splitter->setChildrenCollapsible(false);
        if (parent) parent->replaceWidget(parent->indexOf(beside), splitter);
        else delete layout_->replaceWidget(beside, splitter);
        splitter->addWidget(beside);
        splitter->addWidget(page);
        splitter->setSizes({1000, 1000});
        beside->show();
    }
    page->show();
    watch(page);
    page->setFocus();
}

void SplitView::replace(QWidget* old, QWidget* page)
{
    disconnect(old, &QObject::destroyed, this, nullptr);
    std::erase(pages_, old);
    if (auto* parent = qobject_cast<QSplitter*>(old->parentWidget())) parent->replaceWidget(parent->indexOf(old), page);
    else {
        delete layout_->replaceWidget(old, page);
        old->setParent(nullptr);
    }
    page->show();
    watch(page);
    if (current_ == old || !current_) current_ = page;
}

QWidget* SplitView::current() const
{
    return current_ ? current_.data() : pages_.empty() ? nullptr : pages_.front();
}

void SplitView::tidy()
{
    for (bool again = true; again;) {
        again = false;
        for (QSplitter* s : findChildren<QSplitter*>()) {
            if (s->count() > 1) continue;
            if (QWidget* only = s->count() ? s->widget(0) : nullptr) {
                if (auto* parent = qobject_cast<QSplitter*>(s->parentWidget())) parent->replaceWidget(parent->indexOf(s), only);
                else delete layout_->replaceWidget(s, only);
                only->show();
            }
            delete s;
            again = true;
            break;
        }
    }
}
