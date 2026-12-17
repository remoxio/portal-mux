#pragma once

#include <QWidget>

#include <functional>
#include <map>

class QLabel;
class QListWidget;
class QStackedWidget;

// A guest's tab: a rail of pages on the left. A console page makes its console when first shown and keeps it while the tab is open.
class GuestTab : public QWidget {
    Q_OBJECT
public:
    using MakeConsole = std::function<QWidget*(const QString& which)>; // which: "" its screen, else a serial port; null: none
    bool consoleShown() const;
    QWidget* shownConsole() const; // the console on the shown page, once made
    void setFullScreen(bool on);  // its console alone
    void setPagesShown(bool on);  // off: a console page fills the tab

signals:
    void pageChanged();

protected:
    GuestTab(MakeConsole makeConsole, QWidget* parent);
    void addWidgetPage(const QString& title, const char* icon, QWidget* widget);
    QWidget* addConsolePage(const QString& title, const char* icon, const QString& which, int at = -1); // at: its row, -1 last
    virtual void shown() {} // another page is shown

    MakeConsole makeConsole_;
    QListWidget* rail_;
    QStackedWidget* stack_;
    QLabel* note_; // under the pages

private:
    void place();
    QWidget* railBox_;
    bool fullScreen_ = false, pagesShown_ = true;
    std::map<QWidget*, QString> consoles_; // console pages: which
};
