#include "app/ProxmoxEditor.h"
#include "app/ProxmoxConfigDialog.h"

namespace proxmox {

void editConfig(ProxmoxClient* client, const Guest& guest, QWidget* parent, const QString& page)
{
    auto* dialog = new ProxmoxConfigDialog(client, guest, page, parent);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->open();
}

} // namespace proxmox
