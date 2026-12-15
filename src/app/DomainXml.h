#pragma once

#include "app/VmSettings.h"
#include "core/Connection.h"

#include <QDomElement>
#include <QString>

#include <optional>
#include <vector>

// A live libvirt domain as a SPICE/VNC connection; none without a TCP display
std::optional<rdc::Connection> connectionFromDomainXml(const QString& xml);

// A <domainsnapshot>; `current` left false
VmSnapshot snapshotFromXml(const QString& xml);

// A libvirt definition as the rows of a VM's Hardware and Options pages
namespace domxml {

struct Row {
    QString id;    // the same in its live and persistent definitions: "memory", "disk:vda", "interface:52:54:00:12:34:56", "graphics:0"
    QString title; // as virt-manager names it: "VirtIO Disk 1", "NIC :12:34:56"
    QString value;
    QString same;  // compared with the other definition's: changes waiting for its next start
    QString icon;  // Lucide
    QString tag;   // its element under <devices>; empty: not a device
    int index = -1; // among the <devices> children
};
std::vector<Row> hardware(const QDomElement& domain, bool runtime); // runtime: a live definition, its CPU model expanded
std::vector<Row> options(const QDomElement& domain);                // "autostart" without a value: not in the definition
QDomElement device(const QDomElement& domain, int index);
QDomElement child(QDomElement parent, const QString& name); // appended if missing
void setText(QDomElement e, const QString& text);
QString elementXml(const QDomElement& e);
QString escaped(const QString& text);
void removeAll(QDomElement parent, const QString& name); // its children of that name
QString randomMac();                                     // libvirt's prefix, as virt-manager's // for XML text and '…' attributes: toHtmlEscaped() leaves the quote
QString busName(const QString& bus);                              // "VirtIO", "SATA"
QString nextTarget(const QDomElement& domain, const QString& bus); // a new disk's: "vdb", "sdc"
std::vector<QDomElement> bootDevices(const QDomElement& domain);  // with a <boot order>, first first
void setBootOrder(QDomElement domain, const std::vector<QDomElement>& devices); // these, in this order; no other
QString firmware(const QDomElement& domain);                      // "BIOS", "UEFI"

} // namespace domxml
