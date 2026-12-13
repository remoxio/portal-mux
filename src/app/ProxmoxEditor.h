#pragma once

#include "app/Proxmox.h"

class ProxmoxClient;
class QWidget;

namespace proxmox {

void editSnapshots(ProxmoxClient* client, const Guest& guest, QWidget* parent); // in the KVM Manager's dialog
void editConfig(ProxmoxClient* client, const Guest& guest, QWidget* parent);    // all its settings, as the web UI's

} // namespace proxmox
