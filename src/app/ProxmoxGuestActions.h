#pragma once

#include "app/Proxmox.h"

#include <functional>

class ProxmoxClient;
class QWidget;

// A guest's More actions, as the web UI's: each asks in its own window, then starts its task;
// errors in a message box, progress and the end through report (the status bar).
namespace proxmox {

using Report = std::function<void(const QString& text)>;
void cloneGuest(ProxmoxClient* client, const Guest& guest, QWidget* parent, Report report);
void convertToTemplate(ProxmoxClient* client, const Guest& guest, QWidget* parent, Report report);
void migrateGuest(ProxmoxClient* client, const Guest& guest, QWidget* parent, Report report);
void removeGuest(ProxmoxClient* client, const Guest& guest, QWidget* parent, Report report);
// the web UI's Create VM and Create CT wizards, on a node
void createVm(ProxmoxClient* client, const QString& node, QWidget* parent, Report report);
void createCt(ProxmoxClient* client, const QString& node, QWidget* parent, Report report);
// an ISO image or container template into one of the node's storages: from this computer, or fetched by the node from a URL
void uploadToStorage(ProxmoxClient* client, const QString& node, QWidget* parent, Report report);
void downloadToStorage(ProxmoxClient* client, const QString& node, QWidget* parent, Report report);

} // namespace proxmox
