#!/usr/bin/env python3
"""Mock Proxmox VE server for trying Portal Mux's Proxmox view.

    python3 -I tests/proxmox_mock.py --dir DIR            # writes DIR/{ca-cert,server-cert,server-key}.pem once
    qemu-system-x86_64 -nodefaults -vga qxl -display none -m 128 \
        -object secret,id=spw,data=t1ck3t -spice tls-port=15931,addr=127.0.0.1,x509-dir=DIR,password-secret=spw \
        -object secret,id=vpw,data=PVEVNC:6 -vnc 127.0.0.1:20,password-secret=vpw

Logins: root@pam / pvepass (ticket), root@pam!rdc / tok-secret (API token), tfa@pam / pvepass (asks for 2FA).
Container 200's console (termproxy) is a bash in a pty, started in DIR.
"""
import argparse
import base64
import hashlib
import http.server
import json
import os
import pty
import random
import re
import secrets
import signal
import select
import socket
import ssl
import struct
import subprocess
import termios
import threading
import time
import urllib.parse
import fcntl

SUBJECT = "/OU=PVE Cluster Node/O=Proxmox Virtual Environment/CN=pve1.mock"
HOST_SUBJECT = "OU=PVE Cluster Node,O=Proxmox Virtual Environment,CN=pve1.mock"
TICKET, CSRF = "PVE:root@pam:6738A1B2::mocksignature", "6738A1B2:mockcsrf"
TOKEN = "root@pam!rdc=tok-secret"
SPICE_PASSWORD = "t1ck3t"
VNC_TICKET = "PVEVNC:6738A1B2::bW9jayB2bmMgdGlja2V0"
VNC_PROXY_PORT = 5901  # the websocket must ask for it
TERM_TICKET = "PVEVNC:6738A1C0::dGVybXByb3h5IHRpY2tldA=="
TERM_PROXY_PORT = 5902
STARTED = time.time()

GUESTS = {  # vmid: guest; "spice": its display is SPICE
    100: dict(type="qemu", node="pve1", name="win11", status="running", spice=True),
    101: dict(type="qemu", node="pve1", name="debian", status="stopped", spice=False),
    102: dict(type="qemu", node="pve1", name="ubuntu-template", status="stopped", template=1),
    200: dict(type="lxc", node="pve1", name="nginx", status="running"),
    110: dict(type="qemu", node="pve2", name="backup", status="stopped", spice=True),
}
NODES = {"pve1": "online", "pve2": "online"}
CONFIGS = {  # a VM's changes wait for its next start while it runs, as Proxmox's without hotplug
    100: {"name": "win11", "sockets": 1, "cores": 4, "memory": "8192", "scsi0": "local-lvm:vm-100-disk-0,size=64G", "ide2": "local:iso/Win11_24H2.iso,media=cdrom",
          "boot": "order=scsi0;ide2;net0", "net0": "virtio=BC:24:11:00:01:00,bridge=vmbr0", "scsihw": "virtio-scsi-single", "bios": "ovmf",
          "efidisk0": "local-lvm:vm-100-disk-1,efitype=4m,size=4M", "ostype": "win11", "onboot": 1, "agent": "1", "description": "Windows 11\nfor tests"},
    101: {"name": "debian", "sockets": 2, "cores": 1, "memory": "current=2048", "virtio0": "local-lvm:vm-101-disk-0,size=16G", "ide2": "none,media=cdrom",
          "boot": "cdn", "net0": "e1000=BC:24:11:00:01:01,bridge=vmbr0,firewall=1"},
    102: {"cores": 2, "memory": 2048, "scsi0": "local-lvm:base-102-disk-0,size=8G", "template": 1},
    110: {"cores": 2, "memory": 4096, "sata0": "local-lvm:vm-110-disk-0,size=32G", "boot": "order=sata0"},
    200: {"cores": 2, "memory": 1024, "swap": 512, "rootfs": "local-lvm:subvol-200-disk-0,size=8G", "hostname": "nginx", "ostype": "debian",
          "unprivileged": 1, "net0": "name=eth0,bridge=vmbr0,hwaddr=BC:24:11:00:02:00,ip=dhcp,type=veth"},
}
PENDING = {}  # vmid: {key: value}
PENDING_DELETE = {}  # vmid: {key}
COLD = {"sockets", "cores", "memory", "boot", "cpu", "bios", "machine", "vga", "scsihw"}  # wait for a running VM's next start, as without hotplug
DRIVE = re.compile(r"(ide|sata|scsi|virtio|mp)\d+|rootfs|efidisk0|tpmstate0")
KEY = re.compile(r"(name|hostname|description|onboot|startup|ostype|boot|tablet|hotplug|acpi|kvm|freeze|localtime|agent|protection|tags|"
                 r"memory|balloon|shares|swap|sockets|cores|cpu|vcpus|cpulimit|cpuunits|numa|affinity|bios|vga|machine|scsihw|console|tty|cmode|"
                 r"features|arch|spice_enhancements|vmstatestorage|audio0|rng0|(ide|sata|scsi|virtio|net|usb|hostpci|serial|unused|mp|ipconfig)\d+|"
                 r"rootfs|efidisk0|tpmstate0|ciuser|cipassword|searchdomain|nameserver|sshkeys|ciupgrade|citype|cicustom|smbios1|startdate|vmgenid)")
BRIDGES = ["vmbr0", "vmbr1"]
STORAGES = [dict(storage="local", type="dir", content="iso,vztmpl,images", avail=80 << 30), dict(storage="local-lvm", type="lvmthin", content="images,rootdir", avail=200 << 30)]
SNAPSHOTS = {100: [dict(name="before-update", snaptime=int(time.time()) - 86400, vmstate=0, description="Clean install")]}
CURRENT = {100: "before-update"}
ISOS = {"local": ["local:iso/Win11_24H2.iso", "local:iso/debian-12.8.0-amd64-netinst.iso"], "nas-iso": ["nas-iso:iso/ubuntu-24.04.1-live-server-amd64.iso"]}
TASKS = {}  # upid: (ends at, exit status)
lock = threading.Lock()


def digest(vmid):
    return hashlib.sha1(json.dumps([CONFIGS[vmid], PENDING.get(vmid), sorted(PENDING_DELETE.get(vmid, ()))], sort_keys=True).encode()).hexdigest()  # the whole file


def volume(value):
    return value.split(",")[0]


def remove(vmid, key):
    """Deletes a key now: a disk becomes an unused one, an unused one is gone."""
    config = CONFIGS[vmid]
    value = config.pop(key, None)
    if value and DRIVE.fullmatch(key) and "media=cdrom" not in value:
        n = next(i for i in range(256) if f"unused{i}" not in config)
        config[f"unused{n}"] = volume(value)


def allocate(vmid, key, value, kind):
    """"local-lvm:8,format=qcow2" makes a disk; "virtio,bridge=…" gets an address."""
    if key == "cipassword":
        return "**********"  # Proxmox keeps a hash and shows this
    if DRIVE.fullmatch(key) and (m := re.fullmatch(r"([\w-]+):cloudinit", value)):
        return f"{m[1]}:vm-{vmid}-cloudinit,media=cdrom"
    if (DRIVE.fullmatch(key) or key.startswith("unused")) and (m := re.fullmatch(r"([\w-]+):(\d+)((,.*)?)", value)):
        storage, size, rest = m[1], m[2], ",".join(x for x in m[3].split(",") if x and not x.startswith("format="))
        used = " ".join(map(str, CONFIGS[vmid].values())) + " ".join(map(str, PENDING.get(vmid, {}).values()))
        n = next(i for i in range(256) if f"disk-{i}" not in used)
        name = f"{vmid}/vm-{vmid}-disk-{n}.qcow2" if storage == "local" else f"vm-{vmid}-disk-{n}"
        return f"{storage}:{name}" + ("," + rest if rest else "") + f",size={size}G"
    if key.startswith("net"):
        mac = "BC:24:11:%02X:%02X:%02X" % tuple(random.randrange(256) for _ in range(3))
        first = value.split(",")[0]
        if kind == "qemu" and "=" not in first:
            return first + "=" + mac + value[len(first):]
        if kind == "lxc" and "hwaddr=" not in value:
            return value + ",hwaddr=" + mac
    return value


def update(vmid, g, form):
    """PUT/POST …/config: None, or (status, message, errors)."""
    if form.pop("digest", digest(vmid)) != digest(vmid):
        return 500, "detected modified configuration - file changed by other user? Try again.\n", None
    config, pending, dels = CONFIGS[vmid], PENDING.setdefault(vmid, {}), PENDING_DELETE.setdefault(vmid, set())
    reverts = [k for k in form.pop("revert", "").split(",") if k]
    deletes = [k for k in form.pop("delete", "").split(",") if k]
    bad = {k: "property is not defined in schema and the schema does not allow additional properties" for k in form if not KEY.fullmatch(k)}
    if bad:
        return 400, None, bad
    merged = {**config, **pending, **form}
    if int(merged.get("sockets", 1)) * int(merged.get("cores", 1)) > 8:
        return 500, "MAX 8 vcpus allowed per VM on this node\n", None
    if "memory" in form and form["memory"].isdigit() and int(form["memory"]) < 16:
        return 400, None, {"memory": "value must have a minimum value of 16"}
    cold = g["status"] == "running" and g["type"] == "qemu"
    for k in reverts:
        pending.pop(k, None)
        dels.discard(k)
    for k in deletes:
        if k in pending and k not in config:
            pending.pop(k)
        elif cold and (k in COLD or DRIVE.fullmatch(k) or k.startswith("net")):
            dels.add(k)
        else:
            remove(vmid, k)
    for k, v in form.items():
        v = allocate(vmid, k, v, g["type"])
        if cold and k in COLD:
            pending[k] = v
        else:
            config[k] = v
    used = {volume(v) for k, v in config.items() if DRIVE.fullmatch(k)}
    for k in [k for k in config if k.startswith("unused") and config[k] in used]:
        del config[k]  # attached again
    print("config:", vmid, "set", form, "delete", deletes, "revert", reverts, flush=True)
    return None


def task(node, vmid, kind, exitstatus="OK"):
    upid = f"UPID:{node}:{secrets.token_hex(4).upper()}:{kind}:{vmid}:root@pam:"
    TASKS[upid] = (time.time() + 1.5, exitstatus)
    return upid


def make_certs(d):
    if os.path.exists(os.path.join(d, "server-cert.pem")):
        return
    os.makedirs(d, exist_ok=True)
    p = lambda name: os.path.join(d, name)
    run = lambda *a: subprocess.run(a, check=True, capture_output=True)
    run("openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "30", "-subj", "/CN=Proxmox Virtual Environment/OU=mock/O=PVE Cluster Manager CA",
        "-keyout", p("ca-key.pem"), "-out", p("ca-cert.pem"))
    run("openssl", "req", "-newkey", "rsa:2048", "-nodes", "-subj", SUBJECT, "-keyout", p("server-key.pem"), "-out", p("server.csr"))
    with open(p("ext.cnf"), "w") as f:
        f.write("subjectAltName=IP:127.0.0.1,DNS:localhost,DNS:pve1.mock\n")
    run("openssl", "x509", "-req", "-in", p("server.csr"), "-CA", p("ca-cert.pem"), "-CAkey", p("ca-key.pem"), "-CAcreateserial",
        "-days", "30", "-extfile", p("ext.cnf"), "-out", p("server-cert.pem"))
    os.chmod(p("server-key.pem"), 0o644)  # qemu reads it


def resources():
    out = []
    for n, s in NODES.items():
        node = dict(type="node", id="node/" + n, node=n, status=s)
        if s == "online":
            node.update(cpu=random.uniform(0.02, 0.35), maxcpu=8, mem=random.randint(9 << 30, 11 << 30), maxmem=32 << 30,
                        uptime=int(time.time() - STARTED) + 273600)
        out.append(node)
    for vmid, g in GUESTS.items():
        running = g["status"] == "running"
        out.append(dict(type=g["type"], id=f"{g['type']}/{vmid}", vmid=vmid, node=g["node"], name=g["name"], status=g["status"],
                        template=g.get("template", 0), cpu=random.uniform(0.03, 0.6) if running else 0, mem=(1536 << 20) if running else 0,
                        maxmem=4096 << 20))
    return out


class Api(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    ca = ""
    proxy_port = 0
    tls_port = 61000
    vnc_port = 5920

    def reply(self, status, data=None, message=None, reason=None, errors=None):
        body = json.dumps({"data": data, **({"message": message} if message else {}), **({"errors": errors} if errors else {})}).encode()
        self.send_response(status, reason)
        self.send_header("Content-Type", "application/json;charset=UTF-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def user(self):
        return "root@pam!rdc" if self.headers.get("Authorization") == "PVEAPIToken=" + TOKEN else "root@pam"

    def auth(self, post):
        if self.headers.get("Authorization") == "PVEAPIToken=" + TOKEN:
            return True
        cookie = self.headers.get("Cookie", "")
        if "PVEAuthCookie=" + urllib.parse.quote(TICKET, safe="") not in cookie and "PVEAuthCookie=" + TICKET not in cookie:
            self.reply(401, reason="No ticket")
            return False
        if post and self.headers.get("CSRFPreventionToken") != CSRF:
            self.reply(401, reason="Permission check failed (invalid csrf token)")
            return False
        return True

    def form(self):
        n = int(self.headers.get("Content-Length") or 0)
        return dict(urllib.parse.parse_qsl(self.rfile.read(n).decode().replace(";", "&")))  # as Proxmox's Perl URI: ";" splits too

    def do_GET(self):
        if not self.auth(False):
            return
        url = urllib.parse.urlsplit(self.path)
        parts = url.path.split("/")
        if url.path == "/api2/json/cluster/resources":
            with lock:
                return self.reply(200, resources())
        if len(parts) == 9 and parts[3] == "nodes" and parts[7:] == ["status", "current"]:
            with lock:
                g = GUESTS.get(int(parts[6]))
                if not g or g["node"] != parts[4] or g["type"] != parts[5]:
                    return self.reply(500, message="does not exist\n")
                status = {"status": g["status"], "vmid": int(parts[6]), "name": g["name"], "qmpstatus": g["status"]}
                if g.get("spice"):
                    status["spice"] = 1
                return self.reply(200, status)
        if len(parts) == 8 and parts[3] == "nodes" and parts[5] == "tasks" and parts[7] == "status":
            with lock:
                ends, exitstatus = TASKS.get(urllib.parse.unquote(parts[6]), (0, "no such task"))
                running = time.time() < ends
                return self.reply(200, {"status": "running" if running else "stopped", **({} if running else {"exitstatus": exitstatus})})
        if len(parts) == 6 and parts[3] == "nodes" and parts[5] == "storage":
            content = dict(urllib.parse.parse_qsl(url.query)).get("content", "iso")
            if content == "iso":
                return self.reply(200, [{"storage": name, "content": "iso", "enabled": 1, "active": 1} for name in ISOS])
            return self.reply(200, [dict(s, enabled=1, active=1) for s in STORAGES if content in s["content"].split(",")])
        if len(parts) == 7 and parts[3] == "nodes" and parts[5:] == ["hardware", "usb"]:
            return self.reply(200, [dict(busnum=1, devnum=1, **{"class": 9}, vendid="1d6b", prodid="0002", product="xHCI Host Controller"),
                                    dict(busnum=1, devnum=2, **{"class": 0}, vendid="046d", prodid="c52b", manufacturer="Logitech", product="USB Receiver")])
        if len(parts) == 7 and parts[3] == "nodes" and parts[5:] == ["hardware", "pci"]:
            return self.reply(200, [{"id": "0000:01:00.0", "class": "0x030000", "device_name": "GA102 [GeForce RTX 3080]", "vendor_name": "NVIDIA", "iommugroup": 14},
                                    {"id": "0000:01:00.1", "class": "0x040300", "device_name": "GA102 High Definition Audio", "vendor_name": "NVIDIA", "iommugroup": 14}])
        if len(parts) == 8 and parts[3] == "nodes" and parts[5:] == ["capabilities", "qemu", "cpu"]:
            return self.reply(200, [{"custom": 0, "name": n, "vendor": v} for n, v in (("kvm64", "default"), ("qemu64", "default"), ("x86-64-v2-AES", "default"),
                                    ("x86-64-v3", "default"), ("EPYC", "AuthenticAMD"), ("EPYC-Genoa", "AuthenticAMD"), ("athlon", "AuthenticAMD"),
                                    ("Skylake-Client", "GenuineIntel"), ("Haswell", "GenuineIntel"), ("SapphireRapids", "GenuineIntel"))])
        if len(parts) == 8 and parts[3] == "nodes" and parts[5:] == ["capabilities", "qemu", "machines"]:
            return self.reply(200, [{"id": f"pc-{t}-{v}", "type": t, "version": v, "changes": c} for v, c in (("9.2+pve1", "Enable hv_emcs"), ("9.0", ""), ("8.1", ""))
                                    for t in ("i440fx", "q35")])
        if len(parts) == 6 and parts[3] == "nodes" and parts[5] == "network":
            return self.reply(200, [{"iface": b, "type": "bridge", "active": 1} for b in BRIDGES])
        if len(parts) == 8 and parts[3] == "nodes" and parts[5] == "storage" and parts[7] == "content":
            return self.reply(200, [{"volid": v, "content": "iso", "format": "iso", "size": 1 << 30} for v in ISOS.get(parts[6], [])])
        if len(parts) == 8 and parts[3] == "nodes" and parts[7] in ("config", "pending", "snapshot"):
            with lock:
                vmid = int(parts[6])
                g = GUESTS.get(vmid)
                if not g or g["node"] != parts[4] or g["type"] != parts[5]:
                    return self.reply(500, message=f"Configuration file 'nodes/{parts[4]}/{parts[5]}-server/{vmid}.conf' does not exist\n")
                config, pending, dels = CONFIGS[vmid], PENDING.get(vmid, {}), PENDING_DELETE.get(vmid, set())
                if parts[7] == "config":
                    return self.reply(200, {**{k: v for k, v in config.items() if k not in dels}, **pending, "digest": digest(vmid)})
                if parts[7] == "pending":  # as Proxmox's config_with_pending_array
                    items = [{"key": k, "value": v, **({"pending": pending[k]} if k in pending else {}), **({"delete": 1} if k in dels else {})}
                             for k, v in config.items()]
                    items += [{"key": k, "pending": v} for k, v in pending.items() if k not in config]
                    items += [{"key": k, "delete": 1} for k in dels if k not in config and k not in pending]
                    return self.reply(200, items + [{"key": "digest", "value": digest(vmid)}])
                snaps = [dict(s, **({"parent": SNAPSHOTS[vmid][i - 1]["name"]} if i else {})) for i, s in enumerate(SNAPSHOTS.get(vmid, []))]
                return self.reply(200, snaps + [{"name": "current", "description": "You are here!", **({"parent": CURRENT[vmid]} if CURRENT.get(vmid) else {}),
                                                 **({"running": 1} if g["status"] == "running" else {})}])
        if len(parts) == 8 and parts[3] == "nodes" and parts[7] == "vncwebsocket":
            return self.websocket(dict(urllib.parse.parse_qsl(url.query)))
        self.reply(501, reason=f"Method 'GET {self.path}' not implemented")

    def websocket(self, query):
        """vncwebsocket: protocol "binary", raw RFB in binary frames; or termproxy's messages."""
        term = query.get("vncticket") == TERM_TICKET and query.get("port") == str(TERM_PROXY_PORT)
        if not term and (query.get("vncticket") != VNC_TICKET or query.get("port") != str(VNC_PROXY_PORT)):
            return self.reply(401, reason="permission denied - invalid vnc ticket")
        protocols = [p.strip() for p in (self.headers.get("Sec-WebSocket-Protocol") or "").split(",")]
        if self.headers.get("Upgrade", "").lower() != "websocket" or "binary" not in protocols:
            return self.reply(400, reason="unsupported websocket-protocol protocol")
        accept = base64.b64encode(hashlib.sha1((self.headers["Sec-WebSocket-Key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest())
        self.send_response(101, "Switching Protocols")
        self.send_header("Upgrade", "websocket")
        self.send_header("Connection", "Upgrade")
        self.send_header("Sec-WebSocket-Accept", accept.decode())
        self.send_header("Sec-WebSocket-Protocol", "binary")
        self.end_headers()
        self.close_connection = True
        print("websocket: open", "(termproxy)" if term else "", flush=True)
        if term:
            return self.termproxy()
        upstream = socket.create_connection(("127.0.0.1", self.vnc_port))
        client = self.connection
        buf = b""
        try:
            while True:
                readable = select.select([client, upstream], [], [], 0.2)[0]
                if client.pending():
                    readable.append(client)
                if upstream in readable:
                    data = upstream.recv(65536)
                    if not data:
                        return client.sendall(ws_frame(8, b""))
                    client.sendall(ws_frame(2, data))
                if client in readable:
                    data = client.recv(65536)
                    if not data:
                        return
                    buf += data
                    while (frame := ws_parse(buf)) is not None:
                        op, payload, buf = frame
                        if op in (0, 2):
                            upstream.sendall(payload)
                        elif op == 9:
                            client.sendall(ws_frame(10, payload))
                        elif op == 8:
                            client.sendall(ws_frame(8, payload[:2]))
                            return
        except OSError:
            pass
        finally:
            upstream.close()
            print("websocket: closed", flush=True)

    def termproxy(self):
        """As Proxmox's termproxy: "user:ticket\n", then "OK"; 0:LEN:DATA input, 1:COLS:ROWS: resize, 2 ping."""
        client, buf, data, pid, fd = self.connection, b"", b"", 0, -1
        try:
            while True:
                readable = select.select([client] + ([fd] if fd >= 0 else []), [], [], 0.2)[0]
                if client.pending():
                    readable.append(client)
                if fd in readable:
                    try:
                        out = os.read(fd, 65536)
                    except OSError:
                        out = b""
                    if not out:
                        return client.sendall(ws_frame(8, b"\x03\xe8"))
                    client.sendall(ws_frame(2, out))
                if client not in readable:
                    continue
                chunk = client.recv(65536)
                if not chunk:
                    return
                buf += chunk
                while (frame := ws_parse(buf)) is not None:
                    op, payload, buf = frame
                    if op == 8:
                        return client.sendall(ws_frame(8, payload[:2]))
                    if op == 9:
                        client.sendall(ws_frame(10, payload))
                    if op in (0, 1, 2):
                        data += payload
                if pid == 0:
                    if b"\n" not in data:
                        continue
                    line, data = data.split(b"\n", 1)
                    print("termproxy: login", line.split(b":", 1)[0].decode(errors="replace"), flush=True)
                    if line not in (b"root@pam:" + TERM_TICKET.encode(), b"root@pam!rdc:" + TERM_TICKET.encode()):
                        return client.sendall(ws_frame(8, b"\x03\xe8"))
                    pid, fd = pty.fork()
                    if pid == 0:
                        env = dict(os.environ, TERM="xterm-256color", PS1="root@nginx:\\w# ")
                        os.chdir(Api.home)
                        os.execvpe("bash", ["bash", "--norc", "--noprofile", "-i"], env)
                    client.sendall(ws_frame(2, b"OK"))
                while data:
                    if data[:1] == b"2":
                        data = data[1:]
                    elif m := re.match(rb"1:(\d+):(\d+):", data):
                        print("termproxy: resize", m[1].decode(), m[2].decode(), flush=True)
                        fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", int(m[2]), int(m[1]), 0, 0))
                        data = data[m.end():]
                    elif m := re.match(rb"0:(\d+):", data):
                        if len(data) < m.end() + int(m[1]):
                            break  # the rest comes in the next frame
                        os.write(fd, data[m.end():m.end() + int(m[1])])
                        data = data[m.end() + int(m[1]):]
                    elif re.fullmatch(rb"[01](:\d*)?(:\d*)?", data):
                        break  # the rest comes in the next frame
                    else:
                        print("termproxy: bad message", data[:20], flush=True)
                        return client.sendall(ws_frame(8, b"\x03\xea"))
        except OSError:
            pass
        finally:
            if pid:
                os.kill(pid, signal.SIGHUP)
                os.waitpid(pid, 0)
                os.close(fd)
            print("websocket: closed (termproxy)", flush=True)

    def do_POST(self):
        form = self.form()
        parts = self.path.split("/")  # ['', 'api2', 'json', 'nodes', node, type, vmid, ...]
        if self.path == "/api2/json/access/ticket":
            if form.get("password") != "pvepass" or form.get("username") not in ("root@pam", "tfa@pam"):
                return self.reply(401, reason="authentication failure")
            if form["username"] == "tfa@pam":
                return self.reply(200, {"username": "tfa@pam", "ticket": "PVE:!tfa!...", "NeedTFA": 1})
            return self.reply(200, {"username": "root@pam", "ticket": TICKET, "CSRFPreventionToken": CSRF})
        if not self.auth(True):
            return
        if len(parts) >= 8 and parts[3] == "nodes":
            node, kind, vmid = parts[4], parts[5], int(parts[6])
            with lock:
                g = GUESTS.get(vmid)
                if not g or g["node"] != node or g["type"] != kind:
                    return self.reply(500, message=f"Configuration file 'nodes/{node}/{kind}-server/{vmid}.conf' does not exist\n")
                if parts[7] == "status" and len(parts) == 9:
                    action = parts[8]
                    if g.get("template"):
                        return self.reply(500, message="you can't start a vm if it's a template\n")
                    if action == "start":
                        g["status"] = "running"
                        CONFIGS[vmid].update(PENDING.pop(vmid, {}))
                        for k in PENDING_DELETE.pop(vmid, set()):
                            remove(vmid, k)
                    elif action in ("stop", "shutdown"):
                        g["status"] = "stopped"
                    elif action not in ("reboot", "reset", "suspend", "resume"):
                        return self.reply(501, reason=f"Method 'POST {self.path}' not implemented")
                    return self.reply(200, f"UPID:{node}:0001:{action}:{vmid}:root@pam:")
                if parts[7] == "snapshot":
                    snaps = SNAPSHOTS.setdefault(vmid, [])
                    if g.get("template"):
                        return self.reply(500, message="you can't snapshot a template\n")
                    if len(parts) == 10 and parts[9] == "rollback":
                        snap = next((x for x in snaps if x["name"] == parts[8]), None)
                        if not snap:
                            return self.reply(500, message=f"snapshot '{parts[8]}' does not exist\n")
                        CURRENT[vmid] = snap["name"]
                        g["status"] = "running" if snap.get("vmstate") else "stopped"
                        return self.reply(200, task(node, vmid, "qmrollback"))
                    name = form.get("snapname", "")
                    if not re.fullmatch(r"[A-Za-z][A-Za-z0-9_-]+", name):
                        return self.reply(400, reason="Parameter verification failed.", errors={"snapname": "invalid format - invalid configuration ID 'snapname'"})
                    if any(x["name"] == name for x in snaps):
                        return self.reply(500, message=f"snapshot name '{name}' already used\n")
                    if name == "fail":  # a task that fails, as with storage without snapshots
                        return self.reply(200, task(node, vmid, "qmsnapshot", "snapshot feature is not available"))
                    snaps.append(dict(name=name, snaptime=int(time.time()), vmstate=int(form.get("vmstate") == "1"), description=form.get("description", "")))
                    CURRENT[vmid] = name
                    return self.reply(200, task(node, vmid, "qmsnapshot"))
                if parts[7] in ("move_disk", "move_volume") and len(parts) == 8:
                    if form.pop("digest", digest(vmid)) != digest(vmid):
                        return self.reply(500, message="detected modified configuration - file changed by other user? Try again.\n")
                    key = form.get("disk") or form.get("volume", "")
                    value, target = CONFIGS[vmid].get(key), form.get("storage", "")
                    if not value or not DRIVE.fullmatch(key):
                        return self.reply(500, message=f"disk '{key}' does not exist\n")
                    if not any(s["storage"] == target for s in STORAGES):
                        return self.reply(500, message=f"storage '{target}' does not exist\n")
                    if volume(value).split(":")[0] == target:
                        return self.reply(500, message=f"unable to move disk '{key}' - target storage is the same as source\n")
                    if form.get("delete") != "1":
                        n = next(i for i in range(256) if f"unused{i}" not in CONFIGS[vmid])
                        CONFIGS[vmid][f"unused{n}"] = volume(value)
                    CONFIGS[vmid][key] = target + ":" + volume(value).split(":", 1)[1].split("/")[-1].replace(".qcow2", "") + value[len(volume(value)):]
                    print("move:", vmid, key, target, "delete" if form.get("delete") == "1" else "keep", flush=True)
                    return self.reply(200, task(node, vmid, "qmmove"))
                if parts[7] == "config" and len(parts) == 8 and kind == "qemu":
                    failed = update(vmid, g, form)
                    if failed:
                        return self.reply(failed[0], message=failed[1], reason="Parameter verification failed." if failed[2] else None, errors=failed[2])
                    return self.reply(200, task(node, vmid, "qmconfig"))
                if parts[7] == "vncproxy":
                    if g["status"] != "running":
                        return self.reply(500, message=f"CT {vmid} not running\n" if kind == "lxc" else f"VM {vmid} not running\n")
                    if form.get("websocket") != "1":
                        return self.reply(501, reason="only websocket=1 is mocked")
                    return self.reply(200, {"port": str(VNC_PROXY_PORT), "ticket": VNC_TICKET, "user": "root@pam", "cert": "-----BEGIN CERTIFICATE-----\n…",
                                            "upid": f"UPID:{node}:0002:vncproxy:{vmid}:root@pam:"})
                if parts[7] == "termproxy":
                    if g["status"] != "running":
                        return self.reply(500, message=f"CT {vmid} not running\n" if kind == "lxc" else f"VM {vmid} not running\n")
                    return self.reply(200, {"port": TERM_PROXY_PORT, "ticket": TERM_TICKET, "user": self.user(),
                                            "upid": f"UPID:{node}:0003:vncterm:{vmid}:root@pam:"})
                if parts[7] == "spiceproxy" and kind == "qemu":
                    if g["status"] != "running":
                        return self.reply(500, message=f"VM {vmid} not running\n")
                    if not g.get("spice"):
                        return self.reply(500, message="No spice port\n")
                    proxy_host = form.get("proxy") or "127.0.0.1"
                    return self.reply(200, {
                        "type": "spice", "title": f"VM {vmid} - {g['name']}", "password": SPICE_PASSWORD,
                        "host": f"pvespiceproxy:{secrets.token_hex(4)}:{vmid}:{node}::{secrets.token_hex(8)}",
                        "proxy": f"http://{proxy_host}:{self.proxy_port}", "tls-port": self.tls_port,
                        "host-subject": HOST_SUBJECT, "ca": self.ca.replace("\n", "\\n"), "delete-this-file": 1,
                        "toggle-fullscreen": "Shift+F11", "release-cursor": "Ctrl+Alt+R", "secure-attention": "Ctrl+Alt+Ins"})
        self.reply(501, reason=f"Method 'POST {self.path}' not implemented")

    def do_PUT(self):
        form = self.form()
        parts = self.path.split("/")
        if not self.auth(True):
            return
        if len(parts) != 8 or parts[3] != "nodes" or parts[7] not in ("config", "resize", "cloudinit"):
            return self.reply(501, reason=f"Method 'PUT {self.path}' not implemented")
        with lock:
            vmid = int(parts[6])
            g = GUESTS.get(vmid)
            if not g or g["node"] != parts[4] or g["type"] != parts[5]:
                return self.reply(500, message=f"VM {vmid} does not exist\n")
            if parts[7] == "cloudinit":
                if form:
                    return self.reply(400, reason="Parameter verification failed.", errors={k: "property is not defined in schema" for k in form})
                print("cloudinit: regenerate", vmid, flush=True)
                return self.reply(200, None)
            if parts[7] == "resize":
                if form.pop("digest", digest(vmid)) != digest(vmid):
                    return self.reply(500, message="detected modified configuration - file changed by other user? Try again.\n")
                key, value = form.get("disk", ""), CONFIGS[vmid].get(form.get("disk", ""))
                if not value or not DRIVE.fullmatch(key):
                    return self.reply(500, message=f"disk '{key}' does not exist\n")
                if "media=cdrom" in value:
                    return self.reply(500, message="you can't resize a cdrom\n")
                m, grow = re.search(r"size=(\d+)G", value), re.fullmatch(r"\+(\d+)G", form.get("size", ""))
                if not grow:
                    return self.reply(400, reason="Parameter verification failed.", errors={"size": "value does not match the regex pattern"})
                CONFIGS[vmid][key] = re.sub(r"size=\d+G", f"size={int(m[1]) + int(grow[1])}G", value) if m else value + f",size={grow[1]}G"
                print("resize:", vmid, key, form["size"], flush=True)
                return self.reply(200, task(parts[4], vmid, "resize"))
            failed = update(vmid, g, form)
            if failed:
                return self.reply(failed[0], message=failed[1], reason="Parameter verification failed." if failed[2] else None, errors=failed[2])
            return self.reply(200, None)

    def do_DELETE(self):
        parts = self.path.split("/")
        if not self.auth(True):
            return
        if len(parts) != 9 or parts[3] != "nodes" or parts[7] != "snapshot":
            return self.reply(501, reason=f"Method 'DELETE {self.path}' not implemented")
        with lock:
            vmid = int(parts[6])
            snaps = SNAPSHOTS.get(vmid, [])
            i = next((i for i, x in enumerate(snaps) if x["name"] == parts[8]), None)
            if i is None:
                return self.reply(500, message=f"snapshot '{parts[8]}' does not exist\n")
            if CURRENT.get(vmid) == parts[8]:
                CURRENT[vmid] = snaps[i - 1]["name"] if i else None
            del snaps[i]
            return self.reply(200, task(parts[4], vmid, "qmdelsnapshot"))

    def log_message(self, fmt, *args):
        print("api:", self.command if hasattr(self, "command") else "", fmt % args, flush=True)


def ws_parse(buf):
    if len(buf) < 2:
        return None
    op, masked, n, i = buf[0] & 0x0F, buf[1] & 0x80, buf[1] & 0x7F, 2
    if n == 126:
        if len(buf) < 4:
            return None
        n, i = struct.unpack(">H", buf[2:4])[0], 4
    elif n == 127:
        if len(buf) < 10:
            return None
        n, i = struct.unpack(">Q", buf[2:10])[0], 10
    mask = buf[i:i + 4] if masked else b"\0\0\0\0"
    i += 4 if masked else 0
    if len(buf) < i + n:
        return None
    payload = bytes(b ^ mask[k % 4] for k, b in enumerate(buf[i:i + n]))
    return op, payload, buf[i + n:]


def ws_frame(op, payload):
    n = len(payload)
    head = bytes([0x80 | op]) + (bytes([n]) if n < 126 else bytes([126]) + struct.pack(">H", n) if n < 65536 else bytes([127]) + struct.pack(">Q", n))
    return head + payload


def proxy(port, spice_port):
    """CONNECT pvespiceproxy:…:<tls port> -> local SPICE TLS port."""
    server = socket.create_server(("127.0.0.1", port))

    def serve(client):
        head = b""
        while b"\r\n\r\n" not in head:
            chunk = client.recv(4096)
            if not chunk:
                return client.close()
            head += chunk
        line = head.split(b"\r\n", 1)[0].decode(errors="replace")
        print("proxy:", line, flush=True)
        if not line.startswith("CONNECT pvespiceproxy:"):
            client.sendall(b"HTTP/1.0 501 proxy not implemented\r\n\r\n")
            return client.close()
        upstream = socket.create_connection(("127.0.0.1", spice_port))
        client.sendall(b"HTTP/1.0 200 OK\r\n\r\n")
        rest = head.split(b"\r\n\r\n", 1)[1]
        if rest:
            upstream.sendall(rest)
        socks = [client, upstream]
        while True:
            for s in select.select(socks, [], [])[0]:
                data = s.recv(65536)
                if not data:
                    client.close(), upstream.close()
                    return
                (upstream if s is client else client).sendall(data)

    while True:
        c, _ = server.accept()
        threading.Thread(target=serve, args=(c,), daemon=True).start()


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("--dir", required=True, help="certificates (made if missing)")
    a.add_argument("--port", type=int, default=18006)
    a.add_argument("--proxy-port", type=int, default=13128)
    a.add_argument("--spice-port", type=int, default=15931, help="the local SPICE server's TLS port")
    a.add_argument("--vnc-port", type=int, default=5920, help="the local VNC server, password PVEVNC:6")
    args = a.parse_args()
    make_certs(args.dir)
    with open(os.path.join(args.dir, "ca-cert.pem")) as f:
        Api.ca = f.read()
    Api.proxy_port = args.proxy_port
    Api.home = os.path.abspath(args.dir)
    Api.vnc_port = args.vnc_port
    threading.Thread(target=proxy, args=(args.proxy_port, args.spice_port), daemon=True).start()
    httpd = http.server.ThreadingHTTPServer(("127.0.0.1", args.port), Api)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(os.path.join(args.dir, "server-cert.pem"), os.path.join(args.dir, "server-key.pem"))
    httpd.socket = context.wrap_socket(httpd.socket, server_side=True)
    print(f"mock Proxmox on https://127.0.0.1:{args.port}, spiceproxy on {args.proxy_port} → SPICE TLS {args.spice_port}", flush=True)
    httpd.serve_forever()


if __name__ == "__main__":
    main()
