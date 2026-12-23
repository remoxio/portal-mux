// Plain assert-based tests; no framework until there is enough to justify one.
#undef NDEBUG
#include "android/ScrcpyMessages.h"
#include "app/Addresses.h"
#include "app/Azure.h"
#include "app/ConnectionStore.h"
#include "app/DomainXml.h"
#include "app/HyperV.h"
#include "app/KrdcImport.h"
#include "app/Imports.h"
#include "app/Proxmox.h"
#include "core/Connection.h"
#include "core/Framebuffer.h"
#include "core/Properties.h"
#include "media/VideoDecoder.h"
#include "moonlight/GameStream.h"
#include "local/LocalTerminalSession.h"
#include "ssh/SshConfig.h"
#include "ssh/SshForwards.h"
#include "ssh/SshTunnel.h"
#include "stream/Telnet.h"
#include "terminal/VtermResize.h"

#include <winpr/input.h>

#include <QDomDocument>
#include <QFile>
#include <QUrlQuery>
#include "app/CodeSyntax.h"

#include <QJsonDocument>
#include <QRegularExpression>
#include <QTemporaryDir>

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <vector>

using rdc::Framebuffer;
using rdc::Rect;

static void rectTests()
{
    assert((Rect{}.united({1, 2, 3, 4}) == Rect{1, 2, 3, 4}));
    assert((Rect{0, 0, 2, 2}.united({5, 5, 1, 1}) == Rect{0, 0, 6, 6}));
    assert((Rect{0, 0, 10, 10}.intersected({5, 5, 10, 10}) == Rect{5, 5, 5, 5}));
    assert((Rect{0, 0, 2, 2}.intersected({3, 3, 1, 1}).empty()));
}

static void framebufferTests()
{
    Framebuffer fb;
    int calls = 0;
    auto take = [&] {
        Rect got;
        fb.consume([&](const uint8_t*, int, int, int, Rect d) { got = d; ++calls; });
        return got;
    };

    fb.resize(8, 4);
    assert((take() == Rect{0, 0, 8, 4}));
    assert(take().empty() && calls == 1);

    // source wider than the framebuffer (stride != width * 4)
    const int srcStride = 16 * 4;
    std::vector<uint8_t> src(size_t(srcStride) * 4);
    for (size_t i = 0; i < src.size(); ++i) src[i] = uint8_t(i);

    fb.update({1, 1, 2, 1}, src.data(), srcStride);
    fb.update({6, 2, 10, 10}, src.data(), srcStride);
    fb.consume([&](const uint8_t* px, int w, int h, int stride, Rect d) {
        assert(w == 8 && h == 4 && stride == 32);
        assert((d == Rect{1, 1, 7, 3}));
        assert(px[1 * stride + 1 * 4] == src[1 * srcStride + 1 * 4]);
        assert(px[3 * stride + 7 * 4 + 2] == src[3 * srcStride + 7 * 4 + 2]);
        assert(px[3 * stride + 7 * 4 + 3] == 0xFF); // X byte forced opaque
        assert(px[0] == 0 && px[3] == 0xFF);
    });

    fb.update({100, 100, 5, 5}, src.data(), srcStride);
    assert(take().empty());
}

static void connectionTests()
{
    rdc::Connection c;
    c.protocol = rdc::Protocol::VNC;
    assert(c.effectivePort() == 5900);
    c.port = 1;
    assert(c.effectivePort() == 5901);
    c.port = 5912;
    assert(c.effectivePort() == 5912);
    c.protocol = rdc::Protocol::RDP;
    c.port = 0;
    assert(c.effectivePort() == 3389);

    auto p = rdc::SshTunnel::parse("alice@jump.example:2222");
    assert(p.user == "alice" && p.host == "jump.example" && p.port == 2222);
    p = rdc::SshTunnel::parse("jump.example");
    assert(p.user.empty() && p.host == "jump.example" && p.port == 22);
    p = rdc::SshTunnel::parse("::1"); // bare IPv6 address: no port split
    assert(p.host == "::1" && p.port == 22);
}

static void propertyTests()
{
    using rdc::PropertyKind;
    for (auto protocol : {rdc::Protocol::RDP, rdc::Protocol::VNC, rdc::Protocol::SPICE, rdc::Protocol::SSH, rdc::Protocol::Android,
                          rdc::Protocol::Moonlight, rdc::Protocol::Local, rdc::Protocol::Telnet, rdc::Protocol::Serial, rdc::Protocol::Container}) {
        std::set<std::string> keys;
        for (const rdc::PropertyDef& d : rdc::properties(protocol)) {
            assert(keys.insert(d.key).second);
            assert(!d.label.empty() && !d.tab.empty());
            if (d.kind == PropertyKind::Bool) assert(d.defaultValue == "true" || d.defaultValue == "false");
            if (d.kind == PropertyKind::Int) {
                const int v = std::atoi(d.defaultValue.c_str());
                assert(d.min <= v && v <= d.max);
            }
            if (d.kind == PropertyKind::Choice) {
                bool found = false;
                for (const rdc::Choice& c : d.choices) found = found || c.value == d.defaultValue;
                assert(found);
            }
        }
    }
    const rdc::PropertyDef* shell = rdc::findProperty(rdc::Protocol::Local, "shell");
    assert(shell && shell->choices.front().value.empty()); // the login shell first, then existing absolute paths
    for (size_t i = 1; i < shell->choices.size(); ++i)
        assert(shell->choices[i].value.starts_with('/') && std::filesystem::exists(shell->choices[i].value));
    rdc::Connection c;
    c.protocol = rdc::Protocol::VNC;
    assert(c.option("jpegQuality") == "8" && c.flag("clipboard") && !c.flag("viewOnly"));
    c.options["jpegQuality"] = "3";
    assert(c.number("jpegQuality") == 3);
    assert(c.option("no-such-key").empty());
}

static void krdcImportTests()
{
    const QByteArray xbel = R"(<?xml version="1.0" encoding="UTF-8"?>
<xbel>
 <folder><title>History</title>
  <info><metadata owner="http://www.kde.org"><krdc-history>historyfolder</krdc-history></metadata></info>
  <bookmark href="rdp://Admin@10.0.0.5"><title>rdp://Admin@10.0.0.5</title></bookmark>
  <bookmark href="vnc://me@mac.local:5900"><title>vnc://me@mac.local:5900</title></bookmark>
  <bookmark href="rdp://sys@cloud.example?domain=AzureAD"><title>Cloud</title></bookmark>
 </folder>
 <folder><title>Lab</title>
  <bookmark href="rdp://admin@10.0.0.5"><title>Build</title></bookmark>
 </folder>
 <bookmark href="vnc://me@10.0.0.9:5901"><title>Mac</title></bookmark>
</xbel>)";
    const QByteArray rc = "[hostpreferences][rdp://admin@10.0.0.5]\nresolution=3\nacceleration=3\nshareMedia=/home/me/share\n"
                          "securityNLA=false\nsecurityTLS=true\nsecurityRDP=true\nsound=2\n"
                          "[hostpreferences][vnc://mac.local:5900]\nquality=3\nwindowedScale=true\n"
                          "[hostpreferences][rdp://sys@cloud.example?domain=AzureAD]\nresolution=1\nscaleToSize=true\n"
                          "use_ssh_tunnel=true\nssh_tunnel_user_name=jo\nssh_tunnel_port=2222\nuse_ssh_tunnel_loopback=true\n";
    const std::vector<rdc::Connection> list = importKrdc(xbel, rc);
    assert(list.size() == 4); // Admin@ history entry is a duplicate of the bookmark
    const rdc::Connection &build = list[0], &mac = list[1], &mac2 = list[2], &cloud = list[3];
    assert(build.name == "Build" && build.group == "Lab" && build.username == "admin" && build.host == "10.0.0.5");
    assert(build.option("scaling") == "scale" && !build.flag("gfx") && build.option("drives") == "/home/me/share");
    assert(build.option("security") == "tls" && build.option("audio") == "off");
    assert(mac.name == "Mac" && mac.group.empty() && mac.protocol == rdc::Protocol::VNC && mac.port == 5901);
    assert(mac2.name == "mac.local" && mac2.group == "KRDC history" && mac2.port == 0);
    assert(mac2.option("scaling") == "scale" && mac2.number("jpegQuality") == 1 && mac2.number("compression") == 9);
    assert(cloud.name == "Cloud" && cloud.option("domain") == "AzureAD" && cloud.option("scaling") == "scale");
    assert(cloud.number("width") == 1600 && cloud.number("height") == 900);
    assert(cloud.option("tunnel") == "jo@cloud.example:2222" && cloud.host == "localhost");
}

static void sshConfigTests()
{
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "portal-mux-sshconfig-test";
    fs::remove_all(dir);
    fs::create_directories(dir / "config.d");
    std::ofstream(dir / "key") << "x";
    std::ofstream(dir / "config") << "Compression yes\n"
                                     "Host web db # two aliases\n"
                                     "  HostName %h.example.com\n"
                                     "  User=alice\n"
                                     "Host db\n"
                                     "  User bob\n" // ignored: first value wins
                                     "  Port 2200\n"
                                     "  ProxyJump jump@gw:2222\n"
                                     "Match host web\n"
                                     "  Port 1\n" // Match blocks are skipped
                                     "Include config.d/*\n"
                                     "Host * !db\n"
                                     "  IdentityFile \"" + (dir / "key").string() + "\"\n"
                                     "  ServerAliveInterval 30\n";
    std::ofstream(dir / "config.d" / "lab") << "Host lab\n  HostName 10.0.0.7\n  IdentityFile /no/such/key\n";
    const std::vector<rdc::Connection> hosts = rdc::readSshConfig((dir / "config").string());
    fs::remove_all(dir);
    assert(hosts.size() == 3);
    const rdc::Connection &web = hosts[0], &db = hosts[1], &lab = hosts[2];
    assert(web.id == "ssh-config:web" && web.name == "web" && web.protocol == rdc::Protocol::SSH);
    assert(web.host == "web.example.com" && web.username == "alice" && web.port == 0 && web.flag("compression"));
    assert(web.option("keyFile") == (dir / "key").string() && web.number("keepalive") == 30);
    assert(db.host == "db.example.com" && db.username == "alice" && db.port == 2200 && db.option("jumpHost") == "jump@gw:2222");
    assert(db.option("keyFile").empty() && db.number("keepalive") == 0); // "!db" excludes it
    assert(lab.host == "10.0.0.7" && lab.username.empty() && lab.option("keyFile") == web.option("keyFile"));
    assert(rdc::readSshConfig((dir / "missing").string()).empty());
}

static void domainXmlTests()
{
    auto domain = [](const char* devices) {
        return QStringLiteral("<domain type='kvm' id='1'><name>Win 10</name><uuid>d074d338-31c5</uuid>"
                              "<metadata><app:x xmlns:app='urn:x'><app:name>not this</app:name></app:x></metadata>"
                              "<devices><disk><name>nor this</name></disk>%1</devices></domain>")
            .arg(QLatin1String(devices));
    };
    auto spice = connectionFromDomainXml(domain("<graphics type='spice' port='5900' autoport='yes' listen='127.0.0.1' passwd='pw'>"
                                                "<listen type='address' address='127.0.0.1'/><image compression='off'/></graphics>"));
    assert(spice && spice->protocol == rdc::Protocol::SPICE && spice->name == "Win 10" && spice->id == "libvirt:d074d338-31c5");
    assert(spice->host == "127.0.0.1" && spice->port == 5900 && spice->password == "pw" && spice->number("tlsPort") == 0);
    auto vnc = connectionFromDomainXml(domain("<graphics type='spice'><listen type='socket' socket='/run/x.sock'/></graphics>"
                                              "<graphics type='vnc' port='5901' listen='0.0.0.0'/>"));
    assert(vnc && vnc->protocol == rdc::Protocol::VNC && vnc->host == "127.0.0.1" && vnc->port == 5901 && vnc->password.empty());
    auto tls = connectionFromDomainXml(domain("<graphics type='spice' port='-1' tlsPort='5902'><listen type='address' address='192.168.1.5'/></graphics>"));
    assert(tls && tls->port == 0 && tls->number("tlsPort") == 5902 && tls->host == "192.168.1.5");
    assert(!connectionFromDomainXml(domain("<graphics type='spice' port='-1'><listen type='none'/></graphics>")));
    assert(!connectionFromDomainXml(domain("<graphics type='egl-headless'/><video/>")));
    assert(!connectionFromDomainXml(domain("")));

    const QString vm = QStringLiteral(
        "<domain type='kvm'><name>t</name><vcpu placement='static' current='2'>4</vcpu><memory unit='GiB'>4</memory>"
        "<currentMemory unit='KiB'>2097152</currentMemory><os firmware='efi'><type machine='pc-q35-9.2'>hvm</type><boot dev='hd'/></os>"
        "<cpu mode='host-passthrough'><topology sockets='1' cores='2' threads='2'/></cpu><devices><emulator>/usr/bin/qemu</emulator>"
        "<disk type='file' device='disk'><driver type='qcow2'/><source file='/v/a.qcow2'/><target dev='vda' bus='virtio'/><boot order='2'/></disk>"
        "<disk type='file' device='cdrom'><target dev='sda' bus='sata'/><readonly/><address type='drive'/></disk>"
        "<controller type='pci' index='1' model='pcie-root-port'/><controller type='usb' index='0' model='qemu-xhci'/>"
        "<interface type='network'><mac address='52:54:00:12:34:56'/><source network='default'/><model type='virtio'/><boot order='1'/></interface>"
        "<serial type='pty'><target port='0'/></serial><console type='pty'><target type='serial' port='0'/></console>"
        "<graphics type='spice' autoport='yes'><listen type='address' address='127.0.0.1'/></graphics><memballoon model='virtio'/></devices></domain>");
    QDomDocument doc;
    doc.setContent(vm);
    QDomElement root = doc.documentElement();
    const std::vector<domxml::Row> rows = domxml::hardware(root, false);
    QStringList titles;
    for (const domxml::Row& r : rows) titles << r.title;
    assert(titles.join(u'|') == "Memory|Processors|VirtIO Disk 1|SATA CDROM 1|NIC :12:34:56|Display Spice|Serial 1|Controller USB 0");
    assert(rows[0].value == "2 GiB, at most 4 GiB" && rows[1].value.startsWith("2 of 4 (1 sockets, 2 cores, 2 threads), host-passthrough"));
    assert(rows[1].same == "2 of 4 (1 sockets, 2 cores, 2 threads)" && rows[2].id == "disk:vda" && rows[2].value == "/v/a.qcow2 (qcow2)");
    assert(rows[3].value == "Empty" && rows[4].id == "interface:52:54:00:12:34:56" && rows[4].value == "Virtual network 'default', virtio");
    assert(rows[5].value == "Spice, listening on 127.0.0.1, port automatic" && domxml::device(root, rows[2].index).tagName() == "disk");
    assert(domxml::nextTarget(root, "virtio") == "vdb" && domxml::nextTarget(root, "sata") == "sdb" && domxml::firmware(root) == "UEFI");
    auto option = [&](const char* id) {
        for (const domxml::Row& r : domxml::options(root))
            if (r.id == id) return r.value;
        return QString("?");
    };
    assert(option("boot") == "NIC :12:34:56, VirtIO Disk 1, Hard disk" && option("machine") == "Q35 (pc-q35-9.2)" && option("autostart").isEmpty());
    std::vector<QDomElement> order = domxml::bootDevices(root);
    std::reverse(order.begin(), order.end());
    order.push_back(domxml::device(root, rows[3].index));
    domxml::setBootOrder(root, order);
    assert(option("boot") == "VirtIO Disk 1, NIC :12:34:56, SATA CDROM 1");
    assert(domxml::elementXml(domxml::device(root, rows[3].index)).simplified().contains("<readonly/> <boot order=\"3\"/> <address"));

    const VmSnapshot running = snapshotFromXml("<domainsnapshot><name>before update</name><description>x</description><state>running</state>"
                                               "<creationTime>1763640000</creationTime><memory snapshot='internal'/><domain><name>vm</name></domain></domainsnapshot>");
    assert(running.name == "before update" && running.description == "x" && running.memory && running.created.toSecsSinceEpoch() == 1763640000);
    assert(!snapshotFromXml("<domainsnapshot><name>a</name><state>shutoff</state><memory snapshot='no'/></domainsnapshot>").memory);
    assert(!snapshotFromXml("<domainsnapshot><name>b</name><state>running</state><memory snapshot='no'/></domainsnapshot>").memory);
}

static void videoDecoderTests()
{
    std::ifstream in(TEST_DATA_DIR "/red-64x48.h264", std::ios::binary);
    const std::vector<uint8_t> h264((std::istreambuf_iterator<char>(in)), {});
    assert(!h264.empty());
    rdc::VideoDecoder decoder;
    std::string error;
    assert(decoder.open(rdc::VideoDecoder::Codec::H264, false, &error));
    rdc::Framebuffer fb;
    assert(decoder.decode(h264.data(), h264.size(), 0, fb) == 1);
    assert(decoder.width() == 64 && decoder.height() == 48);
    bool seen = false;
    fb.consume([&](const uint8_t* px, int w, int h, int, Rect) {
        seen = w == 64 && h == 48;
        assert(px[0] < 16 && px[1] < 16 && px[2] > 235 && px[3] == 0xFF); // B, G, R, X of pure red
    });
    assert(seen);
    assert(decoder.decode(h264.data(), 3, 1, fb) == 0); // garbage is skipped, not fatal

    rdc::VideoDecoder gpu; // the same picture whether the GPU takes it or software does
    assert(gpu.open(rdc::VideoDecoder::Codec::H264, true, &error));
    rdc::Framebuffer fb2;
    assert(gpu.decode(h264.data(), h264.size(), 0, fb2) == 1);
    fb2.consume([&](const uint8_t* px, int w, int h, int, Rect) { assert(w == 64 && h == 48 && px[2] > 235 && px[1] < 16); });
    std::printf("video: GPU decoding %s\n", gpu.hardwareFrames() ? "used" : "not used (software)");
}

static void scrcpyMessageTests()
{
    namespace s = rdc::scrcpy;
    const s::Bytes key = s::keycode(s::KeyDown, 29, s::MetaShift);
    assert(key.size() == 14 && key[0] == 0 && key[1] == 0 && key[5] == 29 && key[13] == 0x41);
    const s::Bytes t = s::touch(s::TouchDown, 0x0102, 0x0304, 1080, 2400, true, s::ButtonPrimary, s::ButtonPrimary);
    assert(t.size() == 32 && t[0] == 2 && t[1] == 0);
    assert(t[2] == 0xFF && t[9] == 0xFF);
    assert(t[12] == 0x01 && t[13] == 0x02 && t[16] == 0x03 && t[17] == 0x04);
    assert(t[18] == (1080 >> 8) && t[19] == (1080 & 0xFF) && t[20] == (2400 >> 8));
    assert(t[22] == 0xFF && t[23] == 0xFF && t[27] == 1 && t[31] == 1);
    const s::Bytes sc = s::scroll(1, 2, 3, 4, 0, 1.0f, 0);
    assert(sc.size() == 21 && sc[0] == 3 && sc[15] == 0x08 && sc[16] == 0x00); // 1 notch = 1/16 -> 0x0800
    assert(s::scroll(0, 0, 1, 1, 0, -40.0f, 0)[15] == 0x80);
    const s::Bytes clip = s::setClipboard(7, "hi");
    assert(clip.size() == 1 + 8 + 1 + 4 + 2 && clip[0] == 9 && clip[8] == 7 && clip[9] == 0 && clip[13] == 2);
    const s::Bytes text = s::text(std::string(299, 'a') + "\xc3\xa9"); // 'é' straddles the 300-byte limit
    assert(text.size() == 1 + 4 + 299);
    assert(s::androidKeycode('q') == 45 && s::androidKeycode('Q') == 45 && s::androidKeycode(0xFF0D) == 66);
    assert(s::androidKeycode('1') == 0 && s::androidKeycode(0xFE03) == 0); // digits and AltGr: sent as text

    // UHID_CREATE: id, vendor, product, name, descriptor
    const s::Bytes create = s::uhidCreate(1, "Portal Mux", s::HidKeyboardDescriptor, sizeof s::HidKeyboardDescriptor);
    assert(create.size() == 1 + 6 + 1 + 10 + 2 + sizeof s::HidKeyboardDescriptor && create[0] == 12 && create[2] == 1);
    assert(create[7] == 10 && create[18] == 0 && create[19] == sizeof s::HidKeyboardDescriptor && create.back() == 0xC0);
    const uint8_t report[8] = {0x02, 0, 0x04};
    const s::Bytes input = s::uhidInput(1, report, 8);
    assert(input.size() == 13 && input[0] == 13 && input[4] == 8 && input[5] == 0x02 && input[7] == 0x04);
    assert(s::hidUsage(0x1E) == 0x04 && s::hidUsage(0x10) == 0x14 && s::hidUsage(0x0B) == 0x27);
    assert(s::hidUsage(0x56) == 0x64 && s::hidUsage(0x138) == 0xE6 && s::hidUsage(0x14B) == 0x50);
    assert(s::hidUsage(0x54) == 0 && s::hidUsage(0x200) == 0);
}

static void gameStreamTests()
{
    namespace g = rdc::gamestream;
    const std::string xml = R"(<?xml version="1.0" encoding="utf-8"?>
<root status_code="200"><hostname>WIN10-MI</hostname><appversion>7.1.431.-1</appversion><HttpsPort>47984</HttpsPort>
<PairStatus>1</PairStatus><currentgame>0</currentgame><App><AppTitle>Desktop &amp; more</AppTitle><ID>881448767</ID></App></root>)";
    std::string message;
    assert(g::xmlStatus(xml, &message) == 200 && message.empty());
    assert(g::xmlValue(xml, "hostname") == "WIN10-MI" && g::xmlValue(xml, "AppTitle") == "Desktop & more");
    assert(g::xmlValue(xml, "missing").empty());
    assert(g::xmlStatus(R"(<root status_code="401" status_message="The client is not authorized">)", &message) == 401 &&
           message == "The client is not authorized");
    assert(g::xmlStatus("<html>", &message) == -1);
    assert(g::toHex(std::string("\x00\xab", 2)) == "00ab");
    assert(g::xmlValue("<a>R&amp;amp;D</a>", "a") == "R&amp;D"); // unescaped once
    int status = 0;
    assert(g::httpBody("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n", &status) == "abcde" && status == 200);
    assert(g::httpBody("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nFFFFFFFFFFFFFFEC\r\nX", &status) == "X"); // a size that wrapped: no endless loop

    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "portal-mux-identity-test";
    fs::remove_all(dir);
    g::Identity first, second;
    std::string error;
    assert(g::loadIdentity(dir.string(), first, &error) && first.uniqueId.size() == 16);
    assert(first.certPem.starts_with("-----BEGIN CERTIFICATE-----") && first.keyPem.find("PRIVATE KEY") != std::string::npos);
#ifndef _WIN32 // no group bits on Windows
    assert((fs::status(dir / "key.pem").permissions() & fs::perms::group_read) == fs::perms::none);
#endif
    assert(g::loadIdentity(dir.string(), second, &error) && second.certPem == first.certPem && second.uniqueId == first.uniqueId);
    fs::remove_all(dir);

    // US-layout VK codes; modifiers as left/right codes
    assert((GetVirtualKeyCodeFromVirtualScanCode(0x1E, WINPR_KBD_TYPE_IBM_ENHANCED) & 0xFF) == 'A');
    assert((GetVirtualKeyCodeFromVirtualScanCode(0x2A, WINPR_KBD_TYPE_IBM_ENHANCED) & 0xFF) == VK_LSHIFT);
    assert((GetVirtualKeyCodeFromVirtualScanCode(0x138, WINPR_KBD_TYPE_IBM_ENHANCED) & 0xFF) == VK_RMENU);
}

static void titleFolderTests()
{
    const QString home = QStringLiteral("/home/al");
    assert(titleFolder(QStringLiteral("al@box: ~/src/my dir"), home) == QStringLiteral("/home/al/src/my dir")); // Debian
    assert(titleFolder(QStringLiteral("al@box:~"), home) == home);                                              // Fedora
    assert(titleFolder(QStringLiteral("al@box:/etc"), home) == QStringLiteral("/etc"));
    for (const char* none : {"vim notes.txt", "al@box: ~bob/x", "box: /etc", "al@box: relative/dir"})
        assert(titleFolder(QLatin1String(none), home).isEmpty());
    assert(titleFolder(QStringLiteral("al@box: ~/x"), {}).isEmpty());
    assert(shellQuoted(QStringLiteral("/etc/ssh/sshd_config")) == QStringLiteral("/etc/ssh/sshd_config"));
    assert(shellQuoted(QStringLiteral("/srv/my dir/$x")) == QStringLiteral("'/srv/my dir/$x'"));
    assert(shellQuoted(QStringLiteral("/tmp/it's")) == QStringLiteral("'/tmp/it'\\''s'"));
}

static void addressTests()
{
    using rdc::Protocol;
    QString error;
    auto c = connectionFromAddress(QStringLiteral("myhost"), Protocol::VNC, &error);
    assert(c && c->protocol == Protocol::VNC && c->host == "myhost" && c->port == 0 && c->name == "myhost");
    c = connectionFromAddress(QStringLiteral(" rdp://bob:pw@win.example:3390/ "), Protocol::SSH, &error);
    assert(c && c->protocol == Protocol::RDP && c->host == "win.example" && c->port == 3390 && c->username == "bob" &&
           c->password == "pw" && c->name == "bob@win.example:3390");
    c = connectionFromAddress(QStringLiteral("SSH://[::1]:2222"), Protocol::RDP, &error);
    assert(c && c->protocol == Protocol::SSH && c->host == "::1" && c->port == 2222 && c->name == "[::1]:2222");
    c = connectionFromAddress(QStringLiteral("al@box:1"), Protocol::VNC, &error);
    assert(c && c->username == "al" && c->port == 1 && c->effectivePort() == 5901);
    for (const char* bad : {"", "http://x", "rdp://", "my host", "rdp://h:99999", "rdp://h/path"}) {
        error.clear();
        assert(!connectionFromAddress(QString::fromLatin1(bad), Protocol::RDP, &error) && !error.isEmpty());
    }

    QTemporaryDir dir;
    auto write = [&dir](const char* name, const QByteArray& data) {
        QFile f(dir.filePath(QLatin1String(name)));
        assert(f.open(QIODevice::WriteOnly) && f.write(data) == data.size());
        return f.fileName();
    };
    const QString rdp = QStringLiteral("screen mode id:i:2\r\nfull address:s:win.example:3391\r\nusername:s:CORP\\bob\r\n"
                                       "gatewayhostname:s:gw.example\r\ngatewayusagemethod:i:1\r\naudiomode:i:2\r\n"
                                       "redirectclipboard:i:0\r\nloadbalanceinfo:s:tsv://MS Terminal Services Plugin.1.Desk\r\nuse multimon:i:1\r\n");
    const QByteArray utf16 = QByteArray("\xFF\xFE", 2) + QByteArray(reinterpret_cast<const char*>(rdp.utf16()), rdp.size() * 2);
    c = connectionFromFile(write("Office PC.rdp", utf16), &error);
    assert(c && c->protocol == Protocol::RDP && c->name == "Office PC" && c->host == "win.example" && c->port == 3391);
    assert(c->username == "bob" && c->option("domain") == "CORP" && c->option("gateway.host") == "gw.example");
    assert(c->option("gateway.usage") == "direct" && c->option("audio") == "off" && !c->flag("clipboard"));
    assert(c->option("loadBalanceInfo") == "tsv://MS Terminal Services Plugin.1.Desk" && c->flag("multimon"));
    c = connectionFromFile(write("v6.rdp", "full address:s:[fe80::1]\nserver port:i:3390\ngatewayhostname:s:gw\ngatewayusagemethod:i:0\n"), &error);
    assert(c && c->host == "fe80::1" && c->port == 3390 && c->option("gateway.host").empty() && c->option("gateway.usage") == "direct");
    c = connectionFromFile(write("real.vnc", "[Connection]\nHost=box:1\nUserName=al\n"), &error);
    assert(c && c->protocol == Protocol::VNC && c->host == "box" && c->effectivePort() == 5901 && c->username == "al");
    c = connectionFromFile(write("tiger.tigervnc", "TigerVNC Configuration file Version 1.0\r\nServerName=box::5999\r\n"), &error);
    assert(c && c->host == "box" && c->effectivePort() == 5999);
    c = connectionFromFile(write("app.rdp", "full address:s:apps.example\nremoteapplicationmode:i:1\nremoteapplicationprogram:s:||calc\n"
                                            "remoteapplicationcmdline:s:/x\nenablerdsaadauth:i:1\n"), &error);
    assert(c && c->option("remoteApp") == "||calc" && c->option("remoteAppArgs") == "/x" && c->option("security") == "aad");
    assert(!connectionFromFile(write("empty.rdp", "username:s:x\n"), &error) && error.contains(QLatin1String("full address")));
    assert(!connectionFromFile(write("notes.txt", "Host=box\n"), &error));
    assert(!connectionFromFile(dir.filePath(QStringLiteral("missing.rdp")), &error));

    const QByteArray packet = magicPacket(QStringLiteral("00:11:22:33:44:5f"));
    assert(packet.size() == 102 && packet.startsWith(QByteArray(6, char(0xFF))) && packet.endsWith(QByteArray("\x00\x11\x22\x33\x44\x5f", 6)));
    assert(magicPacket(QStringLiteral("00-11-22-33-44-5F")) == packet && magicPacket(QStringLiteral("0011223344 5f")).isEmpty());
    assert(magicPacket(QStringLiteral("001122334455")).size() == 102 && magicPacket(QStringLiteral("0011223344")).isEmpty());
    {
        const QString proc = QStringLiteral("IP address       HW type     Flags       HW address            Mask     Device\n"
                                             "10.0.0.10     0x1         0x2         aa:bb:cc:dd:ee:0f     *        enp5s0\n"
                                             "10.0.0.100    0x1         0x2         11:22:33:44:55:66     *        enp5s0\n"
                                             "10.0.0.7      0x1         0x0         00:00:00:00:00:00     *        enp5s0\n");
        assert(macFromNeighbours(proc, QStringLiteral("10.0.0.10")) == QLatin1String("AA:BB:CC:DD:EE:0F")); // not .100's
        assert(macFromNeighbours(proc, QStringLiteral("10.0.0.7")).isEmpty() && macFromNeighbours(proc, QStringLiteral("10.0.0.1")).isEmpty());
        const QString windows = QStringLiteral("Interface: 192.168.1.20 --- 0x5\n  Internet Address      Physical Address      Type\n"
                                               "  192.168.1.1           00-11-22-33-44-55     dynamic\n");
        assert(macFromNeighbours(windows, QStringLiteral("192.168.1.1")) == QLatin1String("00:11:22:33:44:55"));
        const QString mac = QStringLiteral("? (192.168.1.1) at 0:11:2:33:44:5 on en0 ifscope [ethernet]\n");
        assert(macFromNeighbours(mac, QStringLiteral("192.168.1.1")) == QLatin1String("00:11:02:33:44:05"));
    }
    assert(magicPacket(QStringLiteral("zz:11:22:33:44:55")).isEmpty());
}

static void forwardTests()
{
    std::string error;
    auto f = rdc::parseForwards('L', "8080:localhost:80, 0.0.0.0:5432:db.internal:5432\n[::1]:2222:[fe80::1]:22", &error);
    assert(error.empty() && f.size() == 3);
    assert(f[0].kind == 'L' && f[0].bind.empty() && f[0].port == 8080 && f[0].host == "localhost" && f[0].hostPort == 80);
    assert(f[1].bind == "0.0.0.0" && f[1].port == 5432 && f[1].host == "db.internal");
    assert(f[2].bind == "::1" && f[2].port == 2222 && f[2].host == "fe80::1" && f[2].hostPort == 22);
    f = rdc::parseForwards('R', "9000:localhost:3000,8080:host,99999:h:1,x:h:1,1:h:0", &error);
    assert(f.size() == 1 && f[0].kind == 'R' && f[0].port == 9000 && error.find("8080:host") != std::string::npos);
    error.clear();
    assert(rdc::parseForwards('L', "  ", &error).empty() && error.empty());

    // X11 setup, little-endian: the fake cookie becomes the display's; the client's next bytes stay
    const std::string fake(16, 'f'), real(16, 'r');
    auto setup = [](char order, const std::string& name, const std::string& data) {
        std::string p{order, 0, 11, 0, 0, 0};
        for (size_t v : {name.size(), data.size()}) p += order == 'B' ? std::string{char(v >> 8), char(v)} : std::string{char(v), char(v >> 8)};
        p.append(2, 0);
        p += name + std::string((4 - name.size() % 4) % 4, 0) + data + std::string((4 - data.size() % 4) % 4, 0);
        return p;
    };
    std::string packet = setup('l', "MIT-MAGIC-COOKIE-1", fake);
    std::string part = packet.substr(0, 20);
    assert(rdc::x11Authorize(part, fake, "MIT-MAGIC-COOKIE-1", real) == 0);
    packet += "next";
    assert(rdc::x11Authorize(packet, fake, "MIT-MAGIC-COOKIE-1", real) == 1 && packet == setup('l', "MIT-MAGIC-COOKIE-1", real) + "next");
    packet = setup('B', "MIT-MAGIC-COOKIE-1", fake);
    assert(rdc::x11Authorize(packet, fake, {}, {}) == 1 && packet == setup('B', {}, {})); // the display takes anyone
    packet = setup('l', "MIT-MAGIC-COOKIE-1", real);
    assert(rdc::x11Authorize(packet, fake, "MIT-MAGIC-COOKIE-1", real) == -1);
    packet = setup('l', "XDM-AUTHORIZATION-1", fake);
    assert(rdc::x11Authorize(packet, fake, "MIT-MAGIC-COOKIE-1", real) == -1);
}

static void telnetTests()
{
    namespace t = rdc::telnet;
    using S = std::string;
    auto cmd = [](unsigned char verb, unsigned char option) { return S{char(t::IAC), char(verb), char(option)}; };
    t::Protocol p("xterm-256color");
    assert(p.resize(80, 24).empty()); // NAWS not agreed yet
    assert(p.start() == cmd(t::WILL, t::WindowSize) + cmd(t::WILL, t::TerminalType) + cmd(t::DO, t::SuppressGoAhead));
    S text;
    const S naws = S{char(t::IAC), char(t::SB), char(t::WindowSize), 0, 80, 0, 24, char(t::IAC), char(t::SE)};
    assert(p.receive(cmd(t::DO, t::WindowSize), text) == naws); // the answer to our offer: no WILL again, the size
    assert(p.receive(cmd(t::DO, t::TerminalType) + cmd(t::WILL, t::SuppressGoAhead), text).empty());
    const S send = S{char(t::IAC), char(t::SB), char(t::TerminalType), 1, char(t::IAC), char(t::SE)};
    assert((p.receive(send, text) == S{char(t::IAC), char(t::SB), char(t::TerminalType), 0} + "xterm-256color" + S{char(t::IAC), char(t::SE)}));
    assert((p.receive(S{char(t::IAC), char(t::SB), 99} + S(100000, 'x') + S{char(t::IAC), char(t::SE)} + send, text) ==
            S{char(t::IAC), char(t::SB), char(t::TerminalType), 0} + "xterm-256color" + S{char(t::IAC), char(t::SE)})); // a long one is dropped
    assert(p.receive(cmd(t::WILL, t::Echo), text) == cmd(t::DO, t::Echo));
    assert(p.receive(cmd(t::WILL, t::Echo), text).empty()); // no loop
    assert(p.receive(cmd(t::DO, 34), text) == cmd(t::WONT, 34) && p.receive(cmd(t::WILL, 5), text) == cmd(t::DONT, 5));
    assert(text.empty());
    // width 255 has an IAC byte: doubled
    assert((p.resize(255, 50) == S{char(t::IAC), char(t::SB), char(t::WindowSize), 0, char(255), char(255), 0, 50, char(t::IAC), char(t::SE)}));
    assert(p.receive(S("a\xff\xff" "b\r", 5) + S(1, '\0') + "c\r\n" + S{char(t::IAC), char(241)} + "d", text).empty());
    assert(text == S("a\xff" "b\rc\r\nd"));
    text.clear();
    assert(p.receive(S(1, char(t::IAC)), text).empty() && p.receive(S{char(t::DO), char(t::Binary)}, text) == cmd(t::WILL, t::Binary)); // split
    assert(p.encode("\r") == S("\r") && text.empty()); // binary: CR alone
    t::Protocol q("vt100");
    q.start();
    assert(q.encode(S("x\xffy\r", 4)) == S("x\xff\xffy\r", 5) + S(1, '\0') && q.encode("a\r\nb") == "a\r\nb");
    assert(q.receive(cmd(t::DONT, t::WindowSize), text).empty() && q.receive(cmd(t::DO, t::WindowSize), text).size() == 3 + 9);
    assert(q.receive(cmd(t::DONT, t::WindowSize), text) == cmd(t::WONT, t::WindowSize)); // was on: acknowledged
}

static void proxmoxTests()
{
    std::string host;
    int port = 0;
    assert(proxmox::parseAddress(QStringLiteral(" pve.lan "), host, port) && host == "pve.lan" && port == 8006);
    assert(proxmox::parseAddress(QStringLiteral("10.0.0.5:443"), host, port) && host == "10.0.0.5" && port == 443);
    assert(proxmox::parseAddress(QStringLiteral("[fd00::5]:8007"), host, port) && host == "fd00::5" && port == 8007);
    assert(proxmox::parseAddress(QStringLiteral("[fd00::5]"), host, port) && host == "fd00::5" && port == 8006);
    for (const char* bad : {"", "pve:0", "pve:99999", "[fd00::5", ":8006"}) assert(!proxmox::parseAddress(QString::fromLatin1(bad), host, port));
    assert(proxmox::isApiToken("root@pam!portalmux") && !proxmox::isApiToken("root@pam"));

    QString error;
    auto r = proxmox::parseResources(R"({"data":[
        {"type":"qemu","node":"pve2","vmid":101,"name":"win","status":"running","cpu":0.25,"mem":1073741824,"maxmem":4294967296},
        {"type":"node","node":"pve2","status":"online","cpu":0.07,"maxcpu":16,"mem":2147483648,"maxmem":34359738368,"uptime":90061},{"type":"storage","node":"pve1","storage":"local"},
        {"type":"lxc","node":"pve1","vmid":200,"status":"stopped"},{"type":"node","node":"pve1","status":"offline"},
        {"type":"qemu","node":"pve1","vmid":9000,"name":"tpl","status":"stopped","template":1},
        {"type":"qemu","node":"pve1","vmid":100,"name":"db","status":"stopped"}]})", &error);
    assert(r && r->nodes.size() == 2 && r->nodes[0].name == "pve1" && !r->nodes[0].online && r->nodes[1].online);
    assert(r->nodes[1].cpu == 0.07 && r->nodes[1].maxcpu == 16 && r->nodes[1].mem == 2147483648LL && r->nodes[1].maxmem == 34359738368LL &&
           r->nodes[1].uptime == 90061 && r->nodes[0].maxmem == 0);
    assert(r->guests.size() == 4 && r->guests[0].vmid == 100 && r->guests[1].vmid == 200 && r->guests[2].isTemplate);
    assert(r->guests[1].type == "lxc" && r->guests[1].name == "200" && r->guests[3].key() == "pve2/qemu/101");
    assert(r->guests[3].mem == 1073741824 && r->guests[3].maxmem == 4294967296LL && r->guests[3].cpu == 0.25);
    assert(!proxmox::parseResources("<html>", &error) && !error.isEmpty());
    error.clear();
    assert(!proxmox::parseResources(R"({"data":null})", &error) && !error.isEmpty());

    // As Proxmox sends it: the CA's line breaks as "\n" in the string.
    const QByteArray spice = R"({"data":{"type":"spice","host":"pvespiceproxy:65f1:101:pve2::ab12","password":"t1ck3t",
        "proxy":"http://pve.lan:3128","tls-port":61000,"host-subject":"OU=PVE Cluster Node,O=Proxmox Virtual Environment,CN=pve2",
        "ca":"-----BEGIN CERTIFICATE-----\nMIIB\n-----END CERTIFICATE-----\n"}})";
    assert(proxmox::spiceCa(spice) == "-----BEGIN CERTIFICATE-----\nMIIB\n-----END CERTIFICATE-----\n");
    auto c = proxmox::spiceConnection(spice, "win", "/tmp/ca.pem", &error);
    assert(c && c->protocol == rdc::Protocol::SPICE && c->name == "win" && c->host == "pvespiceproxy:65f1:101:pve2::ab12");
    assert(c->port == 0 && c->password == "t1ck3t" && c->option("tlsPort") == "61000" && c->option("proxy") == "http://pve.lan:3128");
    assert(c->option("hostSubject") == "OU=PVE Cluster Node,O=Proxmox Virtual Environment,CN=pve2" && c->option("caFile") == "/tmp/ca.pem");
    c = proxmox::spiceConnection(R"({"data":{"host":"h","port":5900,"tls-port":"0"}})", "x", "/tmp/ca.pem", &error);
    assert(c && c->port == 5900 && c->number("tlsPort") == 0 && c->option("caFile").empty());
    error.clear();
    assert(!proxmox::spiceConnection(R"({"data":null})", "x", {}, &error) && !error.isEmpty());

    assert(proxmox::errorText(R"({"data":null,"message":"Parameter verification failed.\n","errors":{"vmid":"invalid"}})") ==
           "Parameter verification failed.; vmid: invalid");
    assert(proxmox::errorText("").isEmpty());

    auto vnc = proxmox::parseVncProxy(R"({"data":{"port":"5901","ticket":"PVEVNC:6738A1B2::c2ln","user":"root@pam","cert":"x"}})", &error);
    assert(vnc && vnc->port == 5901 && vnc->ticket == "PVEVNC:6738A1B2::c2ln" && vnc->password == vnc->ticket && vnc->user == "root@pam");
    vnc = proxmox::parseVncProxy(R"({"data":{"port":5902,"ticket":"t","password":"gen12345"}})", &error);
    assert(vnc && vnc->port == 5902 && vnc->password == "gen12345");
    error.clear();
    assert(!proxmox::parseVncProxy(R"({"data":{"port":0}})", &error) && !error.isEmpty());
    assert(proxmox::termInput("l\xc3\xa9s\r") == "0:5:l\xc3\xa9s\r" && proxmox::termInput("") == "0:0:");
    assert(proxmox::termResize(132, 43) == "1:132:43:");
    assert(proxmox::usesSpice(R"({"data":{"status":"running","spice":1}})") && proxmox::usesSpice(R"({"data":{"spice":true}})"));
    assert(!proxmox::usesSpice(R"({"data":{"status":"running"}})") && !proxmox::usesSpice("x"));

    const auto isos = proxmox::isoImages(R"({"data":[{"volid":"nas:iso/b.iso","size":3221225472},{"volid":"local:iso/A.iso","size":1048576}]})");
    assert(isos.size() == 2 && isos[0].value == "local:iso/A.iso" && isos[0].columns == QStringList({"A.iso", "1.00 MiB"}) && isos[1].columns[1] == "3.00 GiB");
    const auto snaps = proxmox::parseSnapshots(R"({"data":[{"name":"current","parent":"second","running":1},
        {"name":"second","snaptime":1700000200,"vmstate":1,"parent":"first","description":"after updates\n"},
        {"name":"first","snaptime":1700000100}]})");
    assert(snaps.size() == 2 && snaps[0].name == "first" && !snaps[0].current && !snaps[0].memory);
    assert(snaps[1].name == "second" && snaps[1].current && snaps[1].memory && snaps[1].description == "after updates");
    error.clear();
    assert(!proxmox::taskEnded(R"({"data":{"status":"running"}})", &error) && error.isEmpty());
    assert(proxmox::taskEnded(R"({"data":{"status":"stopped","exitstatus":"OK"}})", &error) && error.isEmpty());
    assert(proxmox::taskEnded(R"({"data":{"status":"stopped","exitstatus":"WARNINGS: 1"}})", &error) && error.isEmpty());
    assert(proxmox::taskEnded(R"({"data":{"status":"stopped","exitstatus":"snapshot feature is not available"}})", &error) &&
           error == "snapshot feature is not available");
    QUrlQuery form;
    form.addQueryItem("password", "a+b c&d");
    assert(proxmox::formBody(form) == "password=a%2Bb%20c%26d");
    QUrlQuery boot;
    boot.addQueryItem("boot", "order=ide2;scsi0");
    assert(proxmox::formBody(boot) == "boot=order%3Dide2%3Bscsi0");
    QUrlQuery keys; // a value that is itself percent-encoded, as sshkeys: "%" escaped first
    proxmox::addItem(keys, "sshkeys", "ssh-ed25519%20AAAA");
    proxmox::addItem(keys, "password", "Ab%41c+d;");
    assert(proxmox::formBody(keys) == "sshkeys=ssh-ed25519%2520AAAA&password=Ab%2541c%2Bd%3B");

    QString digest;
    const auto all = proxmox::configRows(R"({"data":[{"key":"digest","value":"abc"},{"key":"cores","value":2,"pending":4},
        {"key":"net0","value":"virtio=BC:24:11:00:00:01,bridge=vmbr0"},{"key":"scsi0","value":"local:105/vm-105-disk-0.qcow2,size=1G"},
        {"key":"ide2","value":"none,media=cdrom"},{"key":"unused0","value":"local:105/vm-105-disk-1.qcow2","delete":1},{"key":"name","value":"t"},
        {"key":"memory","value":"512"},{"key":"scsi1","pending":"local:2,format=qcow2"},{"key":"onboot","value":1},{"key":"parent","value":"s1"},
        {"key":"scsihw","value":"virtio-scsi-single"},{"key":"net10","value":"e1000,bridge=vmbr1"}]})", &digest);
    assert(digest == "abc" && all.size() == 12);
    auto ids = [](const std::vector<proxmox::Item>& items) {
        QStringList out;
        for (const auto& i : items) out << i.id;
        return out.join(' ');
    };
    const auto hw = proxmox::pageItems(all, false, "hardware");
    assert(ids(hw) == "memory processors bios vga machine scsihw ide2 scsi0 scsi1 net0 net10 unused0");
    assert(hw[1].keys.contains("cores") && hw[5].keys == QStringList({"scsihw"}));
    assert(all[0].key == "cores" && all[0].hasPending && all[0].shown() == "4" && all[4].deleting && !all[7].hasValue);
    assert(!proxmox::isDisk(all[3]) && proxmox::isDisk(all[2]) && proxmox::isDisk(all[7]) && !proxmox::isDisk(all[1]));
    assert(ids(proxmox::pageItems(all, false, "options")) ==
           "name onboot startup ostype boot tablet hotplug acpi kvm freeze localtime startdate smbios1 agent protection spice_enhancements vmstatestorage "
           "description");
    assert(ids(proxmox::pageItems(all, false, "cloudinit")) == "ciuser cipassword searchdomain nameserver sshkeys ciupgrade ipconfig0 ipconfig10");
    assert(proxmox::pageOf("parent", false).isEmpty() && proxmox::pageOf("args", false) == "options" && proxmox::pageOf("sshkeys", false) == "cloudinit");
    assert(proxmox::pageOf("nameserver", true) == "dns" && proxmox::pageOf("mp3", true) == "resources" && proxmox::pageOf("net1", true) == "network");
    assert(proxmox::freeKey(all, "scsi", 31) == "scsi2" && proxmox::freeKey(all, "net", 32) == "net1" && proxmox::freeKey(all, "ide", 3) == "ide0");
    assert(proxmox::freeKey(all, "scsi", 2).isEmpty());
    auto props = proxmox::splitProps("virtio=BC:24:11:00:00:01,bridge=vmbr0,firewall=1");
    assert(props.size() == 3 && props[0].first == "virtio" && proxmox::prop(props, "bridge") == "vmbr0");
    proxmox::setProp(props, "tag", "10");
    proxmox::setProp(props, "firewall", "");
    proxmox::setProp(props, "bridge", "vmbr1");
    assert(proxmox::joinProps(props) == "virtio=BC:24:11:00:00:01,bridge=vmbr1,tag=10");
    assert(proxmox::splitProps("e1000,bridge=vmbr0")[0] == std::pair(QString(), QString("e1000")));
    const auto storages = proxmox::parseStorages(R"({"data":[{"storage":"zfs","type":"zfspool","avail":1073741824},{"storage":"local","type":"dir"}]})");
    assert(storages.size() == 2 && storages[0].name == "local" && storages[1].avail == 1073741824);
    assert(proxmox::newDisk(storages[0], 8, {}) == "local:8,format=qcow2" && proxmox::newDisk(storages[1], 8, {}) == "zfs:8");
    assert(proxmox::newDisk(storages[1], 4, "/srv") == "zfs:4,mp=/srv");
    assert(proxmox::bridgeNames(R"({"data":[{"iface":"vmbr1"},{"iface":"vmbr0"}]})") == QStringList({"vmbr0", "vmbr1"}));
    const QByteArray usbJson = R"({"data":[{"class":9,"vendid":"1d6b","prodid":"0002","product":"xHCI Host Controller","busnum":1},
        {"class":0,"vendid":"0d8c","prodid":"0014","manufacturer":"C-Media","product":"USB Audio","speed":"12","busnum":3,"usbpath":"1"},
        {"class":0,"vendid":"0d8c","prodid":"0014","busnum":3,"usbpath":"2"},{"class":224,"vendid":"8087","prodid":"0029","speed":"480"}]})";
    const auto usb = proxmox::usbDevices(usbJson, false);
    assert(usb.size() == 2 && usb[0].value == "0d8c:0014" && usb[0].columns == QStringList({"0d8c:0014", "C-Media", "USB Audio", "USB 1.x"}));
    assert(usb[1].columns[3] == "USB 2.0");
    const auto ports = proxmox::usbDevices(usbJson, true);
    assert(ports.size() == 2 && ports[0].value == "3-1" && ports[1].value == "3-2");
    const auto pci = proxmox::pciDevices(R"({"data":[{"id":"0000:02:00.0","device_name":"I226-V","iommugroup":12},{"id":"0000:01:00.0","iommugroup":-1}]})");
    assert(pci.size() == 2 && pci[0].value == "0000:01:00.0" && pci[0].columns[1].isEmpty() && pci[1].columns[1] == "12" && pci[1].columns[3] == "I226-V");
    const auto cpus = proxmox::cpuModels(R"({"data":[{"name":"kvm64","vendor":"default"},{"name":"Skylake","vendor":"GenuineIntel"},
        {"name":"EPYC","vendor":"AuthenticAMD"},{"name":"athlon","vendor":"AuthenticAMD"}]})");
    QStringList models;
    for (const auto& c : cpus) models << c.value;
    assert(models.join(' ') == "athlon EPYC Skylake host kvm64 max" && cpus[0].columns[1] == "AMD" && cpus[2].columns[1] == "Intel");
    const auto machines = proxmox::machineVersions(R"({"data":[{"id":"pc-q35-9.2+pve1","type":"q35","version":"9.2+pve1","changes":"x"}]})");
    assert(machines.size() == 1 && machines[0].value == "pc-q35-9.2+pve1" && machines[0].columns == QStringList({"9.2+pve1", "q35", "x"}));
    assert(proxmox::humanSize(8ll << 30) == "8.00 GiB" && proxmox::humanSize(512) == "512 B");
    {
        const auto rrd = proxmox::parseRrd(R"({"data":[{"time":60,"cpu":0.5},{"time":120,"cpu":0.25,"mem":1024},{"time":180}]})");
        assert(rrd.times.size() == 3 && rrd.times[2] == 180);
        assert(rrd.values["cpu"].size() == 3 && rrd.values["cpu"][1] == 0.25 && std::isnan(rrd.values["cpu"][2]));
        assert(rrd.values["mem"].size() == 3 && std::isnan(rrd.values["mem"][0]) && rrd.values["mem"][1] == 1024);
        const auto nics = proxmox::guestNics(R"({"data":{"result":[{"name":"lo","hardware-address":"00:00:00:00:00:00","ip-addresses":[{"ip-address":"127.0.0.1","prefix":8}]},)"
                                             R"({"name":"eth0","hardware-address":"bc:24:11:00:01:00","ip-addresses":[{"ip-address":"192.168.1.100","prefix":24},)"
                                             R"({"ip-address":"fe80::1","prefix":64},{"ip-address":"2001:db8::5","prefix":64}]},{"name":"tun0","ip-addresses":[{"ip-address":"10.8.0.1","prefix":24}]}]}})");
        assert(nics.size() == 3 && nics[0].addresses == QStringList({"127.0.0.1/8"}) && nics[1].mac == "bc:24:11:00:01:00");
        assert(nics[1].addresses == QStringList({"192.168.1.100/24", "fe80::1/64", "2001:db8::5/64"}));
        assert(proxmox::defaultAddresses(nics) == QStringList({"192.168.1.100", "fe80::1"})); // the web UI's: two, link-local too, not lo or tun0
        const auto old = proxmox::guestNics(R"({"data":[{"name":"lo","hwaddr":"00:00:00:00:00:00","inet":"127.0.0.1/8"},)"
                                            R"({"name":"eth0","hwaddr":"bc:24:11:00:02:00","inet":"10.0.0.5/24","inet6":"fe80::2/64"}]})");
        assert(old.size() == 2 && old[1].addresses == QStringList({"10.0.0.5/24", "fe80::2/64"}) && proxmox::defaultAddresses(old) == QStringList({"10.0.0.5", "fe80::2"}));
        const auto backups = proxmox::parseBackups(R"({"data":[{"volid":"local:backup/a.vma.zst","ctime":100,"size":5,"format":"vma.zst"},)"
                                                   R"({"volid":"local:backup/b.vma.zst","ctime":200,"protected":1,"notes":"n","verification":{"state":"ok"}}]})");
        assert(backups.size() == 2 && backups[0].volid == "local:backup/b.vma.zst" && backups[0].isProtected && backups[0].notes == "n");
        assert(backups[0].verified == "ok" && !backups[1].isProtected && backups[1].size == 5);
        const auto ok = proxmox::migrateCheck(R"({"data":{"running":0,"allowed_nodes":["pve2"],"local_disks":[{"volid":"local-lvm:vm-101-disk-0","size":1073741824},)"
                                              R"({"volid":"local-lvm:vm-101-cloudinit","cdrom":1}],"local_resources":[]}})", 101, "pve2");
        assert(ok.errors.isEmpty() && ok.localDisks && ok.warnings.size() == 1 && ok.warnings[0].contains("vm-101-disk-0 (1.00 GiB)"));
        const auto refused = proxmox::migrateCheck(R"({"data":{"running":0,"allowed_nodes":[],"not_allowed_nodes":{"pve2":{"unavailable_storages":["local-lvm"]}},)"
                                                   R"("local_disks":[{"volid":"local:iso/x.iso","cdrom":1}],"local_resources":["hostpci0"]}})", 101, "pve2");
        assert(refused.errors.size() == 3 && refused.errors[0].contains("(local-lvm)") && refused.errors[1].contains("hostpci0") && !refused.localDisks);
    }
    const auto ctRows = proxmox::configRows(R"({"data":[{"key":"rootfs","value":"local:8"},{"key":"mp0","value":"local:1,mp=/a"},
        {"key":"hostname","value":"c"},{"key":"swap","value":512},{"key":"memory","value":1024},{"key":"net0","value":"name=eth0"}]})", nullptr);
    assert(ids(proxmox::pageItems(ctRows, true, "resources")) == "memory swap cores rootfs mp0" && proxmox::isDisk(ctRows[1]));
    assert(ids(proxmox::pageItems(ctRows, true, "dns")) == "hostname searchdomain nameserver" && ids(proxmox::pageItems(ctRows, true, "network")) == "net0");
}

static void hypervTests()
{
    using hyperv::Action;
    using hyperv::State;
    QString error;
    const auto l = hyperv::parseListing(R"({"vms":[{"id":"8d1c0e2a-0b5e-4c4b-9a55-0123456789ab","name":"Xubuntu","state":"Running","cpu":12,
        "memory":2147483648,"uptime":75,"generation":2,"status":"Operating normally","ip":"192.168.122.80"},
        {"id":"9d1c0e2a-0b5e-4c4b-9a55-0123456789ab","name":"W","state":"FastSavedCritical","cpu":0,"memory":0,"uptime":0,
        "generation":1,"status":"","ip":""}],"errors":["'W' failed to start."]})", &error);
    assert(l && l->vms.size() == 2 && l->vms[0].state == State::Running && l->vms[0].memory == 2147483648LL && l->vms[0].cpu == 12);
    assert(l->vms[0].ip == "192.168.122.80" && l->vms[1].state == State::Saved && l->errors.size() == 1 && !l->noModule);
    assert(hyperv::parseListing(R"({"noModule":true})", &error)->noModule);
    assert(!hyperv::parseListing("Get-VM : You do not have the required permission", &error) && !error.isEmpty());
    assert(hyperv::parseState(QStringLiteral("Reset")) == State::Resetting && hyperv::parseState(QStringLiteral("Hibernated")) == State::Other);
    assert(hyperv::actionScript(Action::Start, "x'; Remove-Item C:\\ -Recurse; '").isEmpty()); // only GUIDs reach PowerShell
    assert(hyperv::actionScript(Action::TurnOff, "8d1c0e2a-0b5e-4c4b-9a55-0123456789ab").contains(QLatin1String("Stop-VM -VM $vm -TurnOff")));
    assert(hyperv::answerEnd("<<portal-mux ok>>") == true && hyperv::answerEnd("<<portal-mux error>>") == false && !hyperv::answerEnd("ok"));
    assert(hyperv::allowed(Action::Start, State::Saved) && !hyperv::allowed(Action::Start, State::Running));
    assert(hyperv::allowed(Action::TurnOff, State::Stopping) && !hyperv::allowed(Action::TurnOff, State::Off));
    const std::string loop = hyperv::loopCommand();
    assert(loop.rfind("powershell ", 0) == 0 && loop.size() < 8000); // cmd.exe's limit
}

static void azureTests()
{
    QString error;
    const auto page = azure::parsePage(R"({"value":[{"id":"a"}],"nextLink":"https://next"})", &error);
    assert(page && page->value.size() == 1 && page->next == "https://next");
    assert(!azure::parsePage("<html>", &error) && !error.isEmpty());

    const QJsonArray model = QJsonDocument::fromJson(R"([
        {"id":"/subscriptions/S1/resourceGroups/RG1/providers/Microsoft.Compute/virtualMachines/web","name":"web","location":"westeurope",
         "properties":{"hardwareProfile":{"vmSize":"Standard_B1s"},"storageProfile":{"osDisk":{"osType":"Linux"}},
                       "osProfile":{"adminUsername":"azureuser"},"diagnosticsProfile":{"bootDiagnostics":{"enabled":true}},
                       "networkProfile":{"networkInterfaces":[{"id":"/x/nic-b"},{"id":"/x/NIC-A","properties":{"primary":true}}]}}},
        {"id":"/subscriptions/S1/resourceGroups/rg2/providers/Microsoft.Compute/virtualMachines/App","name":"App",
         "properties":{"storageProfile":{"osDisk":{"osType":"Windows"}},"networkProfile":{"networkInterfaces":[{"id":"/x/nic-c"}]}}}
    ])").array();
    std::vector<azure::Vm> vms = azure::vms(model);
    assert(vms.size() == 2 && vms[0].name == "App" && vms[1].name == "web"); // by name, case ignored
    const azure::Vm& web = vms[1];
    assert(web.subscription == "S1" && web.resourceGroup == "RG1" && web.size == "Standard_B1s" && web.os == "Linux" && web.admin == "azureuser");
    assert(web.nics.size() == 2 && web.nics[0] == "/x/NIC-A"); // the primary first
    assert(web.bootDiagnostics && !vms[0].bootDiagnostics);

    azure::applyPower(vms, QJsonDocument::fromJson(R"([
        {"id":"/SUBSCRIPTIONS/s1/resourcegroups/rg1/providers/Microsoft.Compute/virtualMachines/WEB",
         "properties":{"instanceView":{"statuses":[{"code":"ProvisioningState/succeeded"},{"code":"PowerState/running"}]}}}
    ])").array());
    assert(vms[1].power == "running" && vms[0].power.empty()); // Azure changes the IDs' case

    azure::applyAddresses(vms, QJsonDocument::fromJson(R"([
        {"id":"/x/nic-a","properties":{"ipConfigurations":[
            {"properties":{"privateIPAddress":"10.0.0.5"}},
            {"properties":{"primary":true,"privateIPAddress":"10.0.0.4","publicIPAddress":{"id":"/x/IP1"},"subnet":{"id":"/x/n/subnets/s"}}}]}},
        {"id":"/x/nic-c","properties":{"ipConfigurations":[{"properties":{"privateIPAddress":"10.1.0.4"}}]}}
    ])").array(), QJsonDocument::fromJson(R"([{"id":"/x/ip1","properties":{"ipAddress":"20.1.2.3"}}])").array());
    assert(vms[1].privateIp == "10.0.0.4" && vms[1].publicIp == "20.1.2.3" && vms[1].subnet == "/x/n/subnets/s");
    assert(vms[0].privateIp == "10.1.0.4" && vms[0].publicIp.empty());

    assert(azure::vnetOf(QStringLiteral("/S/rg/providers/Microsoft.Network/virtualNetworks/VNet/subnets/default")) ==
           "/s/rg/providers/microsoft.network/virtualnetworks/vnet");

    const QJsonObject vmModel = QJsonDocument::fromJson(R"({"properties":{"storageProfile":{
        "osDisk":{"name":"os","caching":"ReadWrite","managedDisk":{"id":"/d/OS","storageAccountType":"Premium_LRS"}},
        "dataDisks":[{"lun":3,"name":"d3","managedDisk":{"id":"/d/d3"},"diskSizeGB":8},{"lun":0,"name":"d0","managedDisk":{"id":"/d/d0"}}]}}})").object();
    const auto disks = azure::disks(vmModel, QJsonDocument::fromJson(R"([
        {"id":"/d/os","location":"westeurope","zones":["1"],"sku":{"name":"StandardSSD_LRS"},"properties":{"diskSizeGB":30,"diskState":"Attached"}}
    ])").array());
    assert(disks.size() == 3 && disks[0].lun == -1 && disks[0].sizeGb == 30 && disks[0].sku == "StandardSSD_LRS" && disks[0].zones == QStringList{"1"});
    assert(disks[1].name == "d0" && disks[2].lun == 3 && disks[2].sizeGb == 8); // by LUN after the OS disk
    const auto snaps = azure::snapshots(QJsonDocument::fromJson(R"([
        {"id":"/s/a","name":"a","properties":{"creationData":{"sourceResourceId":"/D/OS"},"timeCreated":"2026-12-01T10:00:00Z"}},
        {"id":"/s/b","name":"b","properties":{"creationData":{"sourceResourceId":"/d/d0"},"timeCreated":"2026-12-02T10:00:00Z"}},
        {"id":"/s/c","name":"c","properties":{"creationData":{"sourceResourceId":"/d/other"}}}])").array(), disks);
    assert(snaps.size() == 2 && snaps[0].name == "b" && snaps[1].name == "a" && snaps[1].disk == "/d/OS"); // its disks' only, the newest first
    auto restored = disks;
    restored[0].id = QStringLiteral("/d/os2");
    restored[0].source = QStringLiteral("/s/A"); // made from snapshot a: a's disk's snapshots are still its own
    const auto after = azure::snapshots(QJsonDocument::fromJson(R"([
        {"id":"/s/a","name":"a","properties":{"creationData":{"sourceResourceId":"/D/OS"}}},
        {"id":"/s/d","name":"d","properties":{"creationData":{"sourceResourceId":"/d/os2"}}}])").array(), restored);
    assert(after.size() == 2 && after[0].disk == "/d/os2" && after[1].disk == "/d/os2");

    const proxmox::Rrd m = azure::metrics(R"({"value":[
        {"name":{"value":"Percentage CPU"},"timeseries":[{"data":[{"timeStamp":"2026-12-14T10:00:00Z","average":50},{"timeStamp":"2026-12-14T10:01:00Z"}]}]},
        {"name":{"value":"Network In Total"},"timeseries":[{"data":[{"timeStamp":"2026-12-14T10:00:00Z","total":6000}]}]}]})", 60);
    assert(m.times.size() == 2 && m.values["cpu"][0] == 0.5 && std::isnan(m.values["cpu"][1]) && m.values["netin"][0] == 100);

    bool failed = true;
    assert(azure::runOutput(R"({"value":[{"code":"ComponentStatus/StdOut/succeeded","message":"hi"},
                                          {"code":"ComponentStatus/StdErr/succeeded","message":"oops"}]})", &failed) == "hi\noops" && !failed);
    assert(azure::runOutput(R"({"status":"Succeeded","properties":{"output":{"value":[{"code":"ProvisioningState/failed","message":"x"}]}}})", &failed) == "x" && failed);

    const auto log = azure::events(QJsonDocument::fromJson(R"([
        {"eventTimestamp":"2026-12-01T10:00:00Z","operationName":{"value":"a/start/action","localizedValue":"Start Virtual Machine"},
         "status":{"value":"Failed"},"properties":{"statusMessage":"{\"error\":{\"message\":\"No quota.\"}}"}},
        {"eventTimestamp":"2026-12-02T10:00:00Z","operationName":{"value":"a/write"}}])").array());
    assert(log.size() == 2 && log[0].operation == "a/write" && log[1].status == "Failed" && log[1].message == "No quota.");

    const auto hosts = azure::bastions(QJsonDocument::fromJson(R"([{"id":"/b","name":"b","sku":{"name":"Standard"},"properties":{"dnsName":"bst.example",
        "enableTunneling":true,"ipConfigurations":[{"properties":{"subnet":{"id":"/S/v/virtualNetworks/N/subnets/AzureBastionSubnet"}}}]}}])").array());
    assert(hosts.size() == 1 && hosts[0].tunneling && hosts[0].vnet == "/s/v/virtualnetworks/n" && hosts[0].dns == "bst.example");

    assert(azure::errorText(R"({"error":{"code":"AuthorizationFailed","message":"No access."}})") == "No access.");
    assert(azure::errorText(R"({"error":"invalid_grant","error_description":"AADSTS70008: Expired.\r\nTrace ID: 1"})") == "AADSTS70008: Expired.");

    // as Python: base64.urlsafe_b64encode(hashlib.sha256(v).digest()).rstrip(b"=")
    assert(azure::challenge("dBjftJeZ4CVP-mJ92K27uhbUJU1p1r_wW1gFWFOEjXk") == "ngF5GsXcbwljx6u133FFr3Xht9xooA_DuaX_3QwODtc");
    assert(azure::newVerifier().size() == 43 && azure::newVerifier() != azure::newVerifier());

    azure::Account account;
    account.tenant = "contoso.onmicrosoft.com";
    const QUrl url = azure::authorizeUrl(account, QStringLiteral("http://localhost:4711"), "ch", QStringLiteral("st"));
    assert(url.path() == "/contoso.onmicrosoft.com/oauth2/v2.0/authorize");
    const QUrlQuery query(url);
    assert(query.queryItemValue(QStringLiteral("redirect_uri"), QUrl::FullyDecoded) == "http://localhost:4711");
    assert(query.queryItemValue(QStringLiteral("client_id")) == azure::cliClientId && query.queryItemValue(QStringLiteral("state")) == "st");
    assert(query.queryItemValue(QStringLiteral("scope"), QUrl::FullyDecoded).startsWith("https://management.core.windows.net//.default "));
    account.clientId = "my-app";
    assert(azure::refreshForm(account, QStringLiteral("r")).contains("management.core.windows.net%2F%2Fuser_impersonation"));
    account.clientId.clear();
    assert(azure::refreshForm(account, QStringLiteral("a+b/c=")).contains("refresh_token=a%2Bb%2Fc%3D"));

    const auto r = azure::parseRedirect("GET /?code=0.AX-y&state=st HTTP/1.1\r\nHost: localhost\r\n\r\n");
    assert(r && r->code == "0.AX-y" && r->state == "st" && r->error.isEmpty());
    const auto denied = azure::parseRedirect("GET /?error=access_denied&error_description=The+user+said+no&state=st HTTP/1.1\r\n\r\n");
    assert(denied && denied->code.isEmpty() && denied->error == "The user said no");
    assert(!azure::parseRedirect("GET /favicon.ico HTTP/1.1\r\n\r\n"));

    const QByteArray claims = QByteArray(R"({"preferred_username":"ann@contoso.com","tid":"T1"})")
                                  .toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);
    const auto tokens = azure::parseTokens(R"({"access_token":"A","refresh_token":"R","expires_in":"3599","id_token":"h.)" + claims + R"(.s"})", &error);
    assert(tokens && tokens->access == "A" && tokens->refresh == "R" && tokens->expiresIn == 3599 && tokens->user == "ann@contoso.com" &&
           tokens->tenantId == "T1");
    assert(!azure::parseTokens(R"({"error":"invalid_grant","error_description":"AADSTS50173: Revoked."})", &error) && error == "AADSTS50173: Revoked.");
}

static void importTests()
{
    auto one = [](const std::vector<rdc::Connection>& v) { assert(v.size() == 1); return v[0]; };
    rdc::Connection c = one(importRemmina("[remmina]\nname=Office PC\ngroup=Work/Desk\nprotocol=RDP\nserver=pc.lan:3390\n"
                                         "username=ann\ndomain=CORP\n"));
    assert(c.protocol == rdc::Protocol::RDP && c.name == "Office PC" && c.group == "Work/Desk" && c.host == "pc.lan" && c.port == 3390 &&
           c.username == "ann" && c.option("domain") == "CORP");
    c = one(importRemmina("[remmina]\nprotocol=VNC\nserver=[fe80::1]:5900\n"));
    assert(c.host == "fe80::1" && c.port == 0 && c.name == "fe80::1");
    assert(importRemmina("[remmina]\nprotocol=X2GO\nserver=a\n").empty() && importRemmina("[remmina]\nprotocol=RDP\n").empty());

    c = one(importPutty("web%20box", "HostName=root@web.example\nPortNumber=2222\nProtocol=ssh\nUserName=\n"));
    assert(c.protocol == rdc::Protocol::SSH && c.name == "web box" && c.host == "web.example" && c.port == 2222 && c.username == "root");
    c = one(importPutty("router", "Protocol=serial\nSerialLine=/dev/ttyUSB0\nSerialSpeed=9600\n"));
    assert(c.protocol == rdc::Protocol::Serial && c.host == "/dev/ttyUSB0" && c.option("baud") == "9600");
    assert(importPutty("Default%20Settings", "HostName=x\nProtocol=ssh\n").empty() && importPutty("r", "HostName=x\nProtocol=rlogin\n").empty());

    const auto moba = importMobaXterm("[Bookmarks]\r\nSubRep=\r\nImgNum=42\r\n"
                                      "db= #109#0%db.lan%22%<default>%%-1%-1%%%%%0%0%0%%%-1%0%0%0%%1080%%0%0%1#MobaFont%10#0# #-1\r\n"
                                      "[Bookmarks_1]\r\nSubRep=Lab\\Win\r\nImgNum=41\r\n"
                                      "win desk= #91#4%10.0.0.5%3390%admin%0%-1#MobaFont%10#0# #-1\r\n"
                                      "vnc=; logout#128#5%pi.lan%5901%%#MobaFont#0# #-1\r\n"
                                      "web= #313#11%https://x%%#MobaFont#0# #-1\r\n");
    assert(moba.size() == 3);
    assert(moba[0].protocol == rdc::Protocol::SSH && moba[0].name == "db" && moba[0].host == "db.lan" && moba[0].port == 0 &&
           moba[0].username.empty() && moba[0].group.empty());
    assert(moba[1].protocol == rdc::Protocol::RDP && moba[1].name == "win desk" && moba[1].port == 3390 && moba[1].username == "admin" &&
           moba[1].group == "Lab/Win");
    assert(moba[2].protocol == rdc::Protocol::VNC && moba[2].host == "pi.lan" && moba[2].port == 5901);

    QString error;
    const auto nodes = importMremoteng(R"(<?xml version="1.0" encoding="utf-8"?>
<Connections Name="Connections" Export="False" FullFileEncryption="False" ConfVersion="2.6">
  <Node Name="Folder1" Type="Container"><Node Name="Sub" Type="Container">
    <Node Name="dc" Type="Connection" Protocol="RDP" Hostname="dc.corp" Port="3389" Username="admin" Domain="CORP" Password="xx"/>
  </Node></Node>
  <Node Name="sw" Type="Connection" Protocol="SSH2" Hostname="10.1.1.1" Port="2022" Username="ops"/>
  <Node Name="web" Type="Connection" Protocol="HTTPS" Hostname="w" Port="443"/>
</Connections>)", &error);
    assert(error.isEmpty() && nodes.size() == 2);
    assert(nodes[0].protocol == rdc::Protocol::RDP && nodes[0].group == "Folder1/Sub" && nodes[0].host == "dc.corp" && nodes[0].port == 0 &&
           nodes[0].username == "admin" && nodes[0].option("domain") == "CORP");
    assert(nodes[1].protocol == rdc::Protocol::SSH && nodes[1].group.empty() && nodes[1].port == 2022 && nodes[1].username == "ops");
    assert(importMremoteng(R"(<Connections FullFileEncryption="True">xyz</Connections>)", &error).empty() && error.contains("encrypted"));
}

static void codeSyntaxTests()
{
    using namespace Qt::StringLiterals;
    using syntax::Kind;
    using syntax::Language;
    auto kinds = [](Language l, const QString& line, int& state) {
        QList<std::tuple<int, int, Kind>> out;
        for (const syntax::Span& s : syntax::spans(l, line, state)) out.append({s.start, s.length, s.kind});
        return out;
    };
    int state = 0;
    assert(kinds(Language::Xml, u"<disk type=\"file\"> <!-- a"_s, state) ==
           (QList<std::tuple<int, int, Kind>>{{0, 5, Kind::Tag}, {6, 4, Kind::Attribute}, {11, 6, Kind::Value}, {17, 1, Kind::Tag}, {19, 6, Kind::Comment}}));
    assert(kinds(Language::Xml, u"b --> <a/>"_s, state) == (QList<std::tuple<int, int, Kind>>{{0, 5, Kind::Comment}, {6, 2, Kind::Tag}, {8, 2, Kind::Tag}}));
    assert(state == 0 && kinds(Language::Xml, u"<a>x=\"y\" > </a>"_s, state).size() == 4); // text isn't attributes
    assert(kinds(Language::Xml, u"<source"_s, state).size() == 1 && kinds(Language::Xml, u"  file=\"/x\"/>"_s, state).size() == 3 && state == 0);
    assert(kinds(Language::Shell, u"echo \"a # b\" # c $HOME"_s, state) == (QList<std::tuple<int, int, Kind>>{{5, 7, Kind::Value}, {13, 9, Kind::Comment}}));
    assert(kinds(Language::Shell, u"if [ $x ]; then a#b; fi"_s, state).size() == 4); // "a#b" isn't a comment
    assert(kinds(Language::PowerShell, u"Get-Item $p -EQ 1 # x"_s, state) ==
           (QList<std::tuple<int, int, Kind>>{{0, 8, Kind::Command}, {9, 2, Kind::Variable}, {12, 3, Kind::Keyword}, {18, 3, Kind::Comment}}));
    assert(kinds(Language::PowerShell, u"<# a"_s, state).size() == 1 && state == 1);
    assert(kinds(Language::PowerShell, u"b #> 'it''s'"_s, state) == (QList<std::tuple<int, int, Kind>>{{0, 4, Kind::Comment}, {5, 7, Kind::Value}}) && state == 0);
    assert(syntax::spans(Language::Plain, u"<a>"_s, state).isEmpty());
}

static void localTerminalTests()
{
    ConnectionStore empty(QStringLiteral("/nonexistent/connections.json"));
    assert(empty.ensureLocalTerminal() && !empty.ensureLocalTerminal());
    assert(empty.all().size() == 1 && empty.find(localTerminalId)->protocol == rdc::Protocol::Local && empty.all()[0].name == "localhost");

    ConnectionStore mine(QStringLiteral("/nonexistent/connections.json")); // one made by hand: it becomes the built-in one
    rdc::Connection rdp, local;
    rdp.name = "rdp";
    local.protocol = rdc::Protocol::Local;
    local.name = "my shell";
    local.group = "Homelab";
    mine.upsert(rdp);
    const std::string id = mine.upsert(local);
    assert(mine.ensureLocalTerminal() && mine.all().size() == 2 && !mine.find(id));
    assert(mine.find(localTerminalId)->name == "my shell" && mine.find(localTerminalId)->group == "Homelab");

    rdc::Connection secret; // connections.json and exports: never a password, no defaults, no unknown options
    secret.protocol = rdc::Protocol::RDP;
    secret.name = "rdp";
    secret.password = "hunter2";
    secret.options = {{"gateway.password", "hunter3"}, {"gateway.host", "gw"}, {"nonsense", "x"}};
    const QByteArray json = QJsonDocument(ConnectionStore::toJson({secret})).toJson();
    assert(!json.contains("hunter") && !json.contains("nonsense") && json.contains("gateway.host"));
    const auto back = ConnectionStore::fromJson(ConnectionStore::toJson({secret}));
    assert(back.size() == 1 && back[0].option("gateway.host") == "gw" && back[0].name == "rdp" && back[0].password.empty());

    rdc::Connection box; // a container's shell: quoted, only the three tools
    box.protocol = rdc::Protocol::Container;
    box.host = "web";
    const std::string any = " sh -c 'command -v bash >/dev/null && exec bash || exec sh'";
    assert(rdc::containerCommand(box) == "exec docker exec -it 'web'" + any);
    box.options = {{"tool", "kubectl"}, {"namespace", "prod"}, {"container", "app"}, {"context", "k3s"}, {"containerShell", "zsh"}};
    assert(rdc::containerCommand(box) == "exec kubectl --context 'k3s' exec -it -n 'prod' -c 'app' 'web' -- 'zsh'");
    box.host = "a'b";
    box.options = {{"tool", "/tmp/evil"}, {"user", "root"}};
    assert(rdc::containerCommand(box) == "exec docker exec -it -u 'root' 'a'\\''b'" + any);
}

static void vtermResizeTests()
{
    VTerm* vt = vterm_new(24, 80);
    VTermScreen* screen = vterm_obtain_screen(vt);
    vterm_screen_enable_reflow(screen, true);
    vterm_screen_reset(screen, 1);
    const std::string line(1990, 'x'); // more than a screen, the cursor still in it: vterm_set_size aborts
    vterm_input_write(vt, line.data(), line.size());
    resizeVterm(vt, 10, 30);
    resizeVterm(vt, 24, 80);
    vterm_input_write(vt, "\r\n$ ", 4);
    resizeVterm(vt, 1, 2); // a pane on its way into a split
    vterm_input_write(vt, "\r\x1b[J$ ", 6);
    resizeVterm(vt, 18, 55);
    VTermPos at;
    vterm_state_get_cursorpos(vterm_obtain_state(vt), &at);
    assert(at.row >= 0 && at.row < 18 && at.col >= 0 && at.col < 55);
    vterm_free(vt);

    vt = vterm_new(24, 80); // the cursor's wrapped line fits, but not with the lines under it
    screen = vterm_obtain_screen(vt);
    vterm_screen_enable_reflow(screen, true);
    vterm_screen_reset(screen, 1);
    const std::string wrapped(200, 'y');
    vterm_input_write(vt, wrapped.data(), wrapped.size());
    for (int i = 0; i < 7; ++i) vterm_input_write(vt, "\r\nbelow", 7);
    vterm_input_write(vt, "\x1b[3;41H", 7);
    resizeVterm(vt, 8, 80);
    vterm_state_get_cursorpos(vterm_obtain_state(vt), &at);
    assert(at.row >= 0 && at.row < 8);
    vterm_free(vt);
}

int main()
{
    vtermResizeTests();
    importTests();
    codeSyntaxTests();
    localTerminalTests();
    azureTests();
    hypervTests();
    forwardTests();
    telnetTests();
    proxmoxTests();
    addressTests();
    gameStreamTests();
    scrcpyMessageTests();
    videoDecoderTests();
    sshConfigTests();
    domainXmlTests();
    titleFolderTests();
    krdcImportTests();
    propertyTests();
    rectTests();
    framebufferTests();
    connectionTests();
    std::puts("core_tests: OK");
}
