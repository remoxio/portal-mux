#pragma once

#include "app/Proxmox.h"

class ProxmoxClient;
class QWidget;

namespace proxmox {

void editSnapshots(ProxmoxClient* client, const Guest& guest, QWidget* parent); // in the KVM Manager's dialog
// its pages, as the web UI's; page: the one shown first ("summary", "backup"), empty: its settings
void editConfig(ProxmoxClient* client, const Guest& guest, QWidget* parent, const QString& page = {});

} // namespace proxmox
