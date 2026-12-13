#pragma once

#include "app/Proxmox.h"

#include <functional>
#include <string>

class LibvirtVms;
class QWidget;

// virt-manager's New VM, Clone and Delete for a libvirt host, each in its own window
namespace kvm {

using Opened = std::function<void(const std::string& uuid)>; // the new VM's tab
void newVm(LibvirtVms* host, QWidget* parent, Opened opened);
void cloneVm(LibvirtVms* host, const std::string& uuid, QWidget* parent);
void deleteVm(LibvirtVms* host, const std::string& uuid, QWidget* parent);
std::vector<proxmox::GridRow> osRows(); // libosinfo's systems: id, name and short id

} // namespace kvm
