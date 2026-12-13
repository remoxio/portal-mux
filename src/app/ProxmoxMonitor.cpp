#include "app/ProxmoxMonitor.h"
#include "app/ProxmoxClient.h"

#include <QFontDatabase>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QUrlQuery>
#include <QVBoxLayout>

ProxmoxMonitor::ProxmoxMonitor(ProxmoxClient* client, proxmox::Guest guest, QWidget* parent)
    : QWidget(parent), client_(client), guest_(std::move(guest))
{
    output_ = new QPlainTextEdit;
    output_->setReadOnly(true);
    output_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    output_->setPlainText(tr("Type 'help' for help."));
    input_ = new QLineEdit;
    input_->setFont(output_->font());
    input_->setPlaceholderText(tr("A QEMU monitor command, as info status"));
    input_->installEventFilter(this);
    connect(input_, &QLineEdit::returnPressed, this, &ProxmoxMonitor::send);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(output_, 1);
    layout->addWidget(input_);
}

bool ProxmoxMonitor::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == input_ && event->type() == QEvent::KeyPress) {
        const int key = static_cast<QKeyEvent*>(event)->key();
        if ((key == Qt::Key_Up && at_ > 0) || (key == Qt::Key_Down && at_ < history_.size())) {
            at_ += key == Qt::Key_Up ? -1 : 1;
            input_->setText(at_ < history_.size() ? history_.at(at_) : QString());
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void ProxmoxMonitor::send()
{
    const QString command = input_->text().trimmed();
    if (command.isEmpty() || !client_) return;
    history_.removeAll(command);
    history_ << command;
    at_ = history_.size();
    input_->clear();
    auto show = [self = QPointer<ProxmoxMonitor>(this), command](const QString& answer) {
        if (!self) return;
        self->output_->appendPlainText(QStringLiteral("\n# ") + command + QLatin1Char('\n') + answer.trimmed());
        self->output_->verticalScrollBar()->setValue(self->output_->verticalScrollBar()->maximum());
    };
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("command"), QString(command).replace(QLatin1Char('%'), QStringLiteral("%25")));
    client_->call("POST", ProxmoxClient::guestPath(guest_, QStringLiteral("monitor")), proxmox::formBody(form), [show](const QByteArray& body) {
        show(QJsonDocument::fromJson(body).object().value(QLatin1String("data")).toString());
    }, [show](const QString& error) { show(tr("ERROR: %1").arg(error)); });
}
