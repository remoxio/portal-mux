#pragma once

#include "app/AzureClient.h"
#include "app/GuestTab.h"

#include <QPointer>

#include <functional>
#include <map>

class QLabel;

// An Azure VM's tab, its pages as the Azure portal's: Overview, Serial Console, Metrics, Activity Log, Boot Diagnostics,
// Run Command, Disks with their snapshots, Size, Auto-shutdown, Reset Password
class AzureGuest : public GuestTab {
    Q_OBJECT
public:
    AzureGuest(AzureClient* client, std::string key, MakeConsole makeConsole, QWidget* parent = nullptr);
    QString name() const;

protected:
    void shown() override;

private:
    const azure::Vm* vm() const;
    QString path(const QString& tail) const; // the VM's resource path, then tail
    QString subscriptionPath(const QString& tail) const;
    QString groupPath(const QString& tail) const; // its resource group's
    template <class F>
    auto later(F f); // f, unless the tab has closed
    AzureClient::Fail failure(QLabel* note);
    void warn(const QString& text);
    void addLoaded(const QString& title, const char* icon, QWidget* page, std::function<void()> load); // load: each time it is shown
    void putVm(std::function<void(QJsonObject& vm)> change, std::function<void()> done, const AzureClient::Fail& onFail); // as `az vm update`

    QWidget* overviewPage();
    QWidget* metricsPage();
    QWidget* activityPage();
    QWidget* bootPage();
    QWidget* runPage();
    QWidget* disksPage();
    QWidget* sizePage();
    QWidget* shutdownPage();
    QWidget* passwordPage();

    QPointer<AzureClient> client_;
    std::string key_;
    std::map<QWidget*, std::function<void()>> loaders_;
    std::vector<std::function<void()>> follow_; // on the client's changes
};
