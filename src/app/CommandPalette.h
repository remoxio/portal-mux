#pragma once

#include <QIcon>
#include <QString>

#include <functional>
#include <vector>

class QWidget;

// One search box over tabs, connections and menu commands (Ctrl+Shift+P)
namespace palette {

struct Entry {
    QIcon icon;
    QString text, detail; // detail: dimmed after the text, also searched
    std::function<void()> run;
};

// every word of the query is in the text or detail, case ignored
bool matches(const Entry& e, const QString& query);

void show(QWidget* over, std::vector<Entry> entries);

} // namespace palette
