#pragma once

#include "app/Proxmox.h"

class ProxmoxClient;
class QWidget;

// A guest's settings and snapshots, in the KVM Manager's dialogs, over the Proxmox API
namespace proxmox {

void editSettings(ProxmoxClient* client, const Guest& guest, QWidget* parent);
void editSnapshots(ProxmoxClient* client, const Guest& guest, QWidget* parent);

} // namespace proxmox
