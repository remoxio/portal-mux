#include "app/CommandPalette.h"

#include <QApplication>
#include <QDialog>
#include <QKeyEvent>
#include <QLineEdit>
#include <QListWidget>
#include <QPointer>
#include <QVBoxLayout>

namespace palette {

bool matches(const Entry& e, const QString& query)
{
    const QString hay = e.text + QLatin1Char(' ') + e.detail;
    for (const QString& word : query.split(QLatin1Char(' '), Qt::SkipEmptyParts))
        if (!hay.contains(word, Qt::CaseInsensitive)) return false;
    return true;
}

void show(QWidget* over, std::vector<Entry> entries)
{
    auto* dialog = new QDialog(over->window(), Qt::Popup | Qt::FramelessWindowHint);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    auto* layout = new QVBoxLayout(dialog);
    layout->setContentsMargins(6, 6, 6, 6);
    auto* search = new QLineEdit;
    search->setPlaceholderText(QApplication::translate("Palette", "Search tabs, connections and commands"));
    search->setClearButtonEnabled(true);
    auto* list = new QListWidget;
    list->setUniformItemSizes(true);
    list->setFocusPolicy(Qt::NoFocus); // keys stay in the search box
    layout->addWidget(search);
    layout->addWidget(list);

    auto shared = std::make_shared<std::vector<Entry>>(std::move(entries));
    auto fill = [list, search, shared] {
        list->clear();
        for (size_t i = 0; i < shared->size(); ++i) {
            const Entry& e = (*shared)[i];
            if (!matches(e, search->text())) continue;
            auto* item = new QListWidgetItem(e.icon, e.detail.isEmpty() ? e.text : e.text + QStringLiteral("  —  ") + e.detail, list);
            item->setData(Qt::UserRole, int(i));
        }
        list->setCurrentRow(0);
    };
    auto run = [dialog, list, shared](QListWidgetItem* item) {
        if (!item) return;
        std::function<void()> f = (*shared)[item->data(Qt::UserRole).toInt()].run;
        dialog->close();
        if (f) f(); // after closing: it may open a window or move focus
    };
    QObject::connect(search, &QLineEdit::textChanged, list, fill);
    QObject::connect(search, &QLineEdit::returnPressed, list, [list, run] { run(list->currentItem()); });
    QObject::connect(list, &QListWidget::itemClicked, list, run);

    // Up, Down, Page Up and Page Down move the list from the search box
    struct Keys : QObject {
        QListWidget* list;
        explicit Keys(QListWidget* l) : QObject(l), list(l) {}
        bool eventFilter(QObject*, QEvent* event) override
        {
            if (event->type() != QEvent::KeyPress) return false;
            const int key = static_cast<QKeyEvent*>(event)->key();
            if (key != Qt::Key_Up && key != Qt::Key_Down && key != Qt::Key_PageUp && key != Qt::Key_PageDown) return false;
            QApplication::sendEvent(list, event);
            return true;
        }
    };
    search->installEventFilter(new Keys(list));

    fill();
    QWidget* window = over->window();
    const int width = qMin(640, window->width() - 40);
    dialog->resize(width, qMin(420, window->height() - 80));
    dialog->move(window->mapToGlobal(QPoint((window->width() - width) / 2, 40)));
    dialog->show();
    search->setFocus();
}

} // namespace palette
