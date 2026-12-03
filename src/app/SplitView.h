#pragma once

#include <QPointer>
#include <QWidget>

#include <vector>

class QVBoxLayout;

// One tab's sessions side by side or stacked, in splitters; the last one focused is current
class SplitView : public QWidget {
    Q_OBJECT

public:
    explicit SplitView(QWidget* first, QWidget* parent = nullptr);
    ~SplitView() override;
    void split(QWidget* beside, QWidget* page, Qt::Orientation orientation); // Horizontal: page right of beside; Vertical: below
    void replace(QWidget* old, QWidget* page);                               // old is left to its owner
    QWidget* current() const;
    int count() const { return int(pages_.size()); }

signals:
    void currentChanged();
    void emptied(); // the last page closed
    void pagesChanged();

private:
    void watch(QWidget* page);
    void tidy(); // splitters with one page left give it to their parent

    QVBoxLayout* layout_;
    std::vector<QWidget*> pages_;
    QPointer<QWidget> current_;
};
