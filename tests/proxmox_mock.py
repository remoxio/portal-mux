#!/usr/bin/env python3
"""Mock Proxmox VE server for trying Portal Mux's Proxmox view.

    python3 -I tests/proxmox_mock.py --dir DIR            # writes DIR/{ca-cert,server-cert,server-key}.pem once
    qemu-system-x86_64 -nodefaults -vga qxl -display none -m 128 \
        -object secret,id=spw,data=t1ck3t -spice tls-port=15931,addr=127.0.0.1,x509-dir=DIR,password-secret=spw \
        -object secret,id=vpw,data=PVEVNC:6 -vnc 127.0.0.1:20,password-secret=vpw

Logins: root@pam / pvepass (ticket), root@pam!rdc / tok-secret (API token), tfa@pam / pvepass (asks for 2FA: TOTP 123456 or recovery abcd-efgh).
Container 200's console and a node's Shell (termproxy) are a bash in a pty, started in DIR.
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
          "efidisk0": "local-lvm:vm-100-disk-1,efitype=4m,size=4M", "ostype": "win11", "onboot": 1, "agent": "1", "description": "Windows 11\nfor tests",
          "serial0": "socket"},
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
STORAGES = [dict(storage="local", type="dir", content="iso,vztmpl,images,backup", avail=80 << 30, total=100 << 30),
            dict(storage="local-lvm", type="lvmthin", content="images,rootdir", avail=200 << 30, total=400 << 30),
            dict(storage="pbs", type="pbs", content="backup", avail=2 << 40, total=4 << 40)]
BACKUPS = {  # storage: its backups
    "local": [dict(volid="local:backup/vzdump-qemu-100-2026_12_01-02_00_00.vma.zst", vmid=100, ctime=int(time.time()) - 12 * 86400, size=21 << 30,
                   format="vma.zst", notes="win11, before the update", protected=1),
              dict(volid="local:backup/vzdump-qemu-100-2026_12_08-02_00_00.vma.zst", vmid=100, ctime=int(time.time()) - 5 * 86400, size=22 << 30,
                   format="vma.zst", notes="win11"),
              dict(volid="local:backup/vzdump-lxc-200-2026_12_08-02_10_00.tar.zst", vmid=200, ctime=int(time.time()) - 5 * 86400, size=310 << 20,
                   format="tar.zst", notes="nginx")],
    "pbs": [dict(volid="pbs:backup/vm/100/2026-12-12T02:00:00Z", vmid=100, ctime=int(time.time()) - 86400, size=64 << 30, format="pbs-vm",
                 notes="win11", encrypted="", verification={"state": "ok", "upid": "UPID:pve1:x"})],
}
SNAPSHOTS = {100: [dict(name="before-update", snaptime=int(time.time()) - 86400, vmstate=0, description="Clean install")]}
CURRENT = {100: "before-update"}
MACROS = [{"macro": "SSH", "descr": "Secure shell traffic"}, {"macro": "HTTP", "descr": "Hypertext Transfer Protocol (WWW)"},
          {"macro": "HTTPS", "descr": "Hypertext Transfer Protocol (WWW) over SSL"}, {"macro": "Ping", "descr": "ICMP echo request"},
          {"macro": "DNS", "descr": "Domain Name System traffic (upd and tcp)"}]
GROUPS = [{"group": "webservers", "comment": "80 and 443 from anywhere", "digest": "g1"}]
DC_ALIASES = [{"name": "office", "cidr": "192.168.1.0/24", "comment": "", "digest": "d1"}]
FIREWALL = {  # vmid: rules, options, aliases, ipsets
    100: {"rules": [{"type": "in", "action": "ACCEPT", "macro": "SSH", "enable": 1, "source": "dc/office", "comment": "admins"},
                    {"type": "in", "action": "DROP", "proto": "tcp", "dport": "3389", "enable": 1, "log": "info"},
                    {"type": "group", "action": "webservers", "enable": 0}],
          "options": {"enable": 1, "policy_in": "DROP"},
          "aliases": [{"name": "jumphost", "cidr": "192.168.1.50", "comment": "the bastion"}],
          "ipsets": {"blocked": {"comment": "bad actors", "entries": [{"cidr": "192.168.1.0/24", "nomatch": 0, "comment": ""},
                                                                     {"cidr": "192.168.1.1", "nomatch": 1, "comment": "gateway"}]}}},
}
FIREWALL["cluster"] = {"rules": [{"type": "in", "action": "ACCEPT", "macro": "SSH", "enable": 1, "source": "dc/office"}],
                      "options": {"enable": 1}, "aliases": DC_ALIASES, "ipsets": {}}
FIREWALL["group/webservers"] = {"rules": [{"type": "in", "action": "ACCEPT", "macro": "HTTP", "enable": 1},
                                          {"type": "in", "action": "ACCEPT", "macro": "HTTPS", "enable": 1}], "options": {}, "aliases": [], "ipsets": {}}
UPDATES = [dict(Package="pve-manager", OldVersion="8.3.1", Version="8.3.2", Title="Proxmox Virtual Environment Management Tools", Origin="Proxmox"),
           dict(Package="openssl", OldVersion="3.0.15-1~deb12u1", Version="3.0.16-1~deb12u1", Title="Secure Sockets Layer toolkit", Origin="Debian")]
RULE_KEYS = ("type", "action", "macro", "iface", "proto", "source", "dest", "sport", "dport", "icmp-type", "log", "comment", "enable")
TEMPLATES = {"local": ["local:vztmpl/debian-12-standard_12.7-1_amd64.tar.zst", "local:vztmpl/alpine-3.20-default_20240908_amd64.tar.xz"]}
ISOS = {"local": ["local:iso/Win11_24H2.iso", "local:iso/debian-12.8.0-amd64-netinst.iso"], "nas-iso": ["nas-iso:iso/ubuntu-24.04.1-live-server-amd64.iso"]}
TASKS = {}  # upid: (ends at, exit status)
TASK_STARTS = {}  # upid: started at
REPLICATION = {"100-0": dict(id="100-0", type="local", guest=100, jobnum=0, target="pve2", source="pve1", schedule="*/15", comment="to the second node")}
REPLICATION_STATE = {"100-0": dict(last_sync=int(time.time()) - 600, next_sync=int(time.time()) + 300, duration=2.31, fail_count=0)}
ACL = [dict(path="/vms/100", type="user", ugid="alice@pve", roleid="PVEVMUser", propagate=1),
       dict(path="/", type="group", ugid="admins", roleid="Administrator", propagate=1)]
USERS = [dict(userid="root@pam", tokens=[dict(tokenid="rdc")]), dict(userid="alice@pve", tokens=[])]
ACCESS_GROUPS = [dict(groupid="admins", comment="")]
ROLES = [dict(roleid=r) for r in ("Administrator", "NoAccess", "PVEAuditor", "PVEVMAdmin", "PVEVMUser")]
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


def rrd(vmid, timeframe, maximum):
    step = {"hour": 60, "day": 1800, "week": 10800, "month": 43200, "year": 604800}.get(timeframe, 60)
    rng, now = random.Random(vmid * 7 + step), int(time.time()) // step * step
    out, cpu, mem = [], 0.1, 0.4
    for i in range(70):
        cpu = min(1, max(0, cpu + rng.uniform(-0.05, 0.05)))
        mem = min(0.95, max(0.1, mem + rng.uniform(-0.03, 0.03)))
        sample = dict(time=now - (69 - i) * step, maxcpu=4, maxmem=4 << 30)
        if i > 5:  # older samples empty, as before it was created
            k = 1.5 if maximum else 1
            sample.update(cpu=cpu * k, mem=mem * (4 << 30), memhost=mem * (4 << 30) * 1.1, netin=rng.uniform(1e3, 5e5) * k, netout=rng.uniform(1e3, 2e5) * k,
                          diskread=rng.uniform(0, 2e7) * k, diskwrite=rng.uniform(0, 5e6) * k, pressurecpusome=cpu * 0.05, pressurecpufull=0,
                          pressureiosome=rng.uniform(0, 0.02), pressureiofull=0, pressurememorysome=0, pressurememoryfull=0)
        out.append(sample)
    return out


def guest_config_text(vmid):
    return "".join(f"{k}: {v}\n" for k, v in CONFIGS.get(vmid, {}).items() if k != "description") + "#qmdump#map:scsi0:drive-scsi0:local-lvm:raw:\n"


def task(node, vmid, kind, exitstatus="OK", started=None, lasts=1.5):
    upid = f"UPID:{node}:{secrets.token_hex(4).upper()}:{kind}:{vmid}:root@pam:"
    TASK_STARTS[upid] = started or time.time()
    TASKS[upid] = (TASK_STARTS[upid] + lasts, exitstatus)
    return upid


def task_info(upid):  # as GET …/tasks lists one
    _, node, pid, kind, vmid, user, _ = upid.split(":")
    ends, exitstatus = TASKS[upid]
    info = dict(upid=upid, node=node, pid=int(pid, 16), type=kind, id=vmid, user=user, starttime=int(TASK_STARTS[upid]))
    if time.time() >= ends:
        info.update(endtime=int(ends), status=exitstatus)
    return info


def task_log(upid):
    info = task_info(upid)
    lines = [f"starting {info['type']} of {info['id']}"]
    lines += [f"progress {min(99, i * 5)}%" for i in range(1, int(time.time() - TASK_STARTS[upid]) // 2 + 1)][:20]
    if "endtime" in info:
        lines.append("TASK OK" if info["status"] == "OK" else f"TASK ERROR: {info['status']}")
    return [dict(n=i + 1, t=t) for i, t in enumerate(lines)]


SEEDED = time.time()  # some history for VM 100's Task History: done, failed, one still running
task("pve1", 100, "qmstart", started=SEEDED - 86400)
task("pve1", 100, "vzdump", "job errors", started=SEEDED - 7200, lasts=40)
task("pve1", 100, "vzdump", started=SEEDED - 30, lasts=3600)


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


BUSY = {200}  # near 100% CPU, 88% memory: the usage colours


def usage(vmid):
    return (random.uniform(0.97, 1.0), 3584 << 20) if vmid in BUSY else (random.uniform(0.03, 0.6), 1536 << 20)


def resources():
    out = []
    for n, s in NODES.items():
        node = dict(type="node", id="node/" + n, node=n, status=s)
        if s == "online":
            node.update(cpu=random.uniform(0.02, 0.35), maxcpu=8, mem=(30 << 30) if n == "pve2" else random.randint(9 << 30, 11 << 30), maxmem=32 << 30,
                        uptime=int(time.time() - STARTED) + 273600)
        out.append(node)
    for vmid, g in GUESTS.items():
        running = g["status"] == "running"
        out.append(dict(type=g["type"], id=f"{g['type']}/{vmid}", vmid=vmid, node=g["node"], name=g["name"], status=g["status"],
                        template=g.get("template", 0), cpu=usage(vmid)[0] if running else 0, mem=usage(vmid)[1] if running else 0,
                        maxmem=4096 << 20, **({"lock": g["lock"]} if g.get("lock") else {})))
    return out


class Api(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    ca = ""
    proxy_port = 0
    tls_port = 61000
    vnc_port = 5920

    def reply(self, status, data=None, message=None, reason=None, errors=None, **extra):
        body = json.dumps({"data": data, **({"message": message} if message else {}), **({"errors": errors} if errors else {}), **extra}).encode()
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
        ctype = self.headers.get("Content-Type", "")
        if ctype.startswith("multipart/form-data"):  # an upload: its fields, the file's name and size
            raw, out = self.rfile.read(n), {}
            for part in raw.split(b"--" + ctype.split("boundary=")[1].strip('"').encode()):
                head, _, data = part.partition(b"\r\n\r\n")
                m = re.search(rb'name="([^"]+)"(?:; filename="([^"]*)")?', head)
                if not m:
                    continue
                data = data[:-2] if data.endswith(b"\r\n") else data
                if m.group(2) is not None:
                    out[m.group(1).decode()], out["size"] = m.group(2).decode(), len(data)
                else:
                    out[m.group(1).decode()] = data.decode()
            return out
        body = self.rfile.read(n).decode().replace(";", "&")  # as Proxmox's Perl URI: ";" splits too
        return dict(urllib.parse.parse_qsl(body, keep_blank_values="/firewall/" in self.path))  # firewall: empty clears

    def firewall(self, method, vmid, rest, form):
        """A guest's firewall: rules, options, aliases, ipset, refs, log."""
        if str(vmid) == "110":  # as a token without VM.Config.Network on it
            return self.reply(403, message="Permission check failed (/vms/110, VM.Audit)\n")
        with lock:
            fw = FIREWALL.setdefault(int(vmid) if str(vmid).isdigit() else vmid, {"rules": [], "options": {}, "aliases": [], "ipsets": {}})
            what = rest[0].split("?")[0]
            digest = lambda o: hashlib.sha1(json.dumps(o, sort_keys=True).encode()).hexdigest()[:16]
            if what == "rules":
                rules = fw["rules"]
                if len(rest) == 1 and method == "GET":
                    return self.reply(200, [{**r, "pos": i, "digest": digest(rules)} for i, r in enumerate(rules)])
                if len(rest) == 1 and method == "POST":
                    rule = {k: (int(v) if k == "enable" else v) for k, v in form.items() if k in RULE_KEYS and v != ""}
                    if error := self.bad_rule(rule):
                        return self.reply(400, message="Parameter verification failed.\n", errors=error)
                    rules.insert(int(form.get("pos", 0)), rule)
                    print("firewall:", vmid, "add", rule, flush=True)
                    return self.reply(200)
                pos = int(rest[1].split("?")[0])
                if pos >= len(rules):
                    return self.reply(400, message="no rule at position %d\n" % pos)
                if form.get("digest") and form["digest"] != digest(rules):
                    return self.reply(500, message="detected modified configuration - file changed by other user? Try again.\n")
                if method == "DELETE":
                    print("firewall:", vmid, "delete", pos, rules.pop(pos), flush=True)
                    return self.reply(200)
                if "moveto" in form:
                    to, rule = int(form["moveto"]), rules[pos]
                    moved = [r for i, r in enumerate(rules) if i != pos]
                    moved.insert(to if to < pos else to - 1, rule)
                    rules[:] = moved
                    print("firewall:", vmid, "move", pos, "->", form["moveto"], flush=True)
                    return self.reply(200)
                if form.get("iface") == "":
                    return self.reply(400, message="Parameter verification failed.\n", errors={"iface": "invalid format - invalid network interface name ''"})
                rule = dict(rules[pos])
                for k in filter(None, form.get("delete", "").split(",")):
                    rule.pop(k, None)
                for k, v in form.items():
                    if k in RULE_KEYS:
                        if v == "":
                            rule.pop(k, None)
                        else:
                            rule[k] = int(v) if k == "enable" else v
                if error := self.bad_rule(rule):
                    return self.reply(400, message="Parameter verification failed.\n", errors=error)
                rules[pos] = rule
                print("firewall:", vmid, "update", pos, {k: v for k, v in form.items() if k != "digest"}, flush=True)
                return self.reply(200)
            if what == "options":
                if method == "GET":
                    return self.reply(200, {**fw["options"], "digest": digest(fw["options"])})
                for k, v in form.items():
                    if k not in ("digest", "delete"):
                        fw["options"][k] = int(v) if v.isdigit() else v
                for k in form.get("delete", "").split(","):
                    fw["options"].pop(k, None)
                print("firewall:", vmid, "options", {k: v for k, v in form.items() if k != "digest"}, flush=True)
                return self.reply(200)
            if what == "aliases":
                aliases = fw["aliases"]
                if method == "GET":
                    return self.reply(200, [{**a, "digest": digest(aliases)} for a in aliases])
                if method == "POST":
                    if any(a["name"] == form.get("name") for a in aliases):
                        return self.reply(500, message=f"alias '{form.get('name')}' already exists\n")
                    aliases.append({"name": form["name"], "cidr": form["cidr"], "comment": form.get("comment", "")})
                    print("firewall:", vmid, "alias add", form, flush=True)
                    return self.reply(200)
                name = rest[1].split("?")[0]
                alias = next((a for a in aliases if a["name"] == name), None)
                if not alias:
                    return self.reply(500, message=f"no such alias '{name}'\n")
                if method == "DELETE":
                    aliases.remove(alias)
                    print("firewall:", vmid, "alias delete", name, flush=True)
                    return self.reply(200)
                alias.update(name=form.get("rename", name), cidr=form.get("cidr", alias["cidr"]), comment=form.get("comment", ""))
                print("firewall:", vmid, "alias update", name, {k: v for k, v in form.items() if k != "digest"}, flush=True)
                return self.reply(200)
            if what == "ipset":
                sets = fw["ipsets"]
                if len(rest) == 1 and method == "GET":
                    return self.reply(200, [{"name": n, "comment": s["comment"], "digest": digest(sets)} for n, s in sets.items()])
                if len(rest) == 1 and method == "POST":
                    if form.get("rename"):
                        sets[form["name"]] = sets.pop(form["rename"])
                        sets[form["name"]]["comment"] = form.get("comment", "")
                    elif form["name"] in sets:
                        return self.reply(500, message=f"IPSet '{form['name']}' already exists\n")
                    else:
                        sets[form["name"]] = {"comment": form.get("comment", ""), "entries": []}
                    print("firewall:", vmid, "ipset", form, flush=True)
                    return self.reply(200)
                name = rest[1]
                if name not in sets:
                    return self.reply(500, message=f"no such IPSet '{name}'\n")
                entries = sets[name]["entries"]
                if len(rest) == 2:
                    if method == "GET":
                        return self.reply(200, [{**e, "digest": digest(entries)} for e in entries])
                    if method == "DELETE":
                        if entries:
                            return self.reply(500, message=f"IPSet '{name}' is not empty\n")
                        del sets[name]
                        print("firewall:", vmid, "ipset delete", name, flush=True)
                        return self.reply(200)
                    entries.append({"cidr": form["cidr"], "nomatch": int(form.get("nomatch", 0)), "comment": form.get("comment", "")})
                    print("firewall:", vmid, "ipset", name, "add", form, flush=True)
                    return self.reply(200)
                cidr = "/".join(rest[2:]).split("?")[0]
                entry = next((e for e in entries if e["cidr"] == cidr), None)
                if not entry:
                    return self.reply(500, message=f"no such IP/Network '{cidr}'\n")
                if method == "DELETE":
                    entries.remove(entry)
                    print("firewall:", vmid, "ipset", name, "delete", cidr, flush=True)
                    return self.reply(200)
                entry.update(nomatch=int(form.get("nomatch", 0)), comment=form.get("comment", ""))
                print("firewall:", vmid, "ipset", name, "update", cidr, {k: v for k, v in form.items() if k != "digest"}, flush=True)
                return self.reply(200)
            if what == "refs":
                refs = [{"type": "alias", "name": a["name"], "ref": "dc/" + a["name"], "scope": "dc", "comment": a["comment"]} for a in DC_ALIASES]
                refs += [{"type": "alias", "name": a["name"], "ref": "guest/" + a["name"], "scope": "guest", "comment": a["comment"]} for a in fw["aliases"]]
                refs += [{"type": "ipset", "name": n, "ref": "+guest/" + n, "scope": "guest", "comment": s["comment"]} for n, s in fw["ipsets"].items()]
                return self.reply(200, refs)
            if what == "log":
                lines = [f"{vmid} 6 tap{vmid}i0-IN 13/Dec/2026:10:{m:02d}:00 +0100 policy DROP: IN=fwbr{vmid}i0 SRC=192.168.1.{m} DST=192.168.1.100 PROTO=TCP DPT=3389"
                         for m in range(60)] * 12
                start, limit = int(form.get("start", 0)), int(form.get("limit", 50))
                return self.reply(200, [{"n": i + 1, "t": t} for i, t in enumerate(lines[start:start + limit], start)], total=len(lines))
            return self.reply(501)

    @staticmethod
    def bad_rule(rule):
        if rule.get("type") == "group":
            return None if any(g["group"] == rule.get("action") for g in GROUPS) else {"action": "no such security group"}
        if rule.get("action") not in ("ACCEPT", "REJECT", "DROP"):
            return {"action": "value does not match the regex pattern"}
        if (rule.get("dport") or rule.get("sport")) and not rule.get("proto") and not rule.get("macro"):
            return {"proto": "missing property - 'proto' is required with 'dport' or 'sport'"}
        return None

    def scoped_firewall(self, method, form):
        """A node's firewall, the datacenter's and its security groups."""
        url = urllib.parse.urlsplit(self.path)
        parts = url.path.split("/")
        if method in ("GET", "DELETE"):
            form = {**form, **dict(urllib.parse.parse_qsl(url.query))}
        if len(parts) >= 7 and parts[3] == "nodes" and parts[5] == "firewall":
            return self.firewall(method, "node/" + parts[4], parts[6:], form) or True
        if parts[1:5] != ["api2", "json", "cluster", "firewall"] or len(parts) < 6 or parts[5] == "macros":
            return False
        if parts[5] != "groups":
            return self.firewall(method, "cluster", parts[5:], form) or True
        with lock:
            if len(parts) == 6:
                if method == "GET":
                    return self.reply(200, GROUPS) or True
                name = form.get("group", "")
                if any(g["group"] == name for g in GROUPS):
                    return self.reply(500, message=f"security group '{name}' already exists\n") or True
                GROUPS.append({"group": name, "comment": form.get("comment", ""), "digest": "g"})
                print("firewall: group add", name, flush=True)
                return self.reply(200) or True
            name = parts[6]
            if not any(g["group"] == name for g in GROUPS):
                return self.reply(500, message=f"no such security group '{name}'\n") or True
            if len(parts) == 7 and method == "DELETE":
                if FIREWALL.get("group/" + name, {}).get("rules"):
                    return self.reply(500, message=f"security group '{name}' is not empty\n") or True
                GROUPS[:] = [g for g in GROUPS if g["group"] != name]
                print("firewall: group delete", name, flush=True)
                return self.reply(200) or True
        return self.firewall(method, "group/" + name, ["rules"] + parts[7:], form) or True

    def node_pages(self):
        """A node's status, graphs, disks, updates, journal; the datacenter's storage and tasks."""
        url = urllib.parse.urlsplit(self.path)
        parts, query = url.path.split("/"), dict(urllib.parse.parse_qsl(url.query))
        if url.path == "/api2/json/storage":
            return self.reply(200, [dict(storage=s["storage"], type=s["type"], content=s["content"], path=f"/mnt/{s['storage']}",
                                         shared=int(s["type"] != "dir")) for s in STORAGES]) or True
        if url.path == "/api2/json/cluster/tasks":
            with lock:
                rows = sorted((task_info(u) for u in TASKS), key=lambda t: -t["starttime"])
            return self.reply(200, rows) or True
        if len(parts) < 6 or parts[3] != "nodes" or parts[4] not in NODES:
            return False
        node, what = parts[4], "/".join(parts[5:])
        if what == "status":
            return self.reply(200, dict(cpu=random.uniform(0.02, 0.3), loadavg=["0.42", "0.37", "0.31"], uptime=int(time.time() - STARTED) + 273600,
                                        cpuinfo=dict(cpus=8, sockets=1, cores=8, model="AMD Ryzen 7 5800X 8-Core Processor", mhz="3800.000"),
                                        memory=dict(total=32 << 30, used=11 << 30, free=21 << 30), swap=dict(total=8 << 30, used=1 << 28, free=(8 << 30) - (1 << 28)),
                                        rootfs=dict(total=100 << 30, used=23 << 30, avail=77 << 30), kversion="Linux 6.8.12-5-pve #1 SMP PREEMPT_DYNAMIC PMX 6.8.12-5",
                                        pveversion="pve-manager/8.3.2/3e76eec21c4a14a7", **{"boot-info": {"mode": "efi", "secureboot": 0}})) or True
        if what == "rrddata":
            out = []
            for r in rrd(sum(map(ord, node)), query.get("timeframe"), query.get("cf") == "MAX"):
                out.append(dict(time=r["time"], **({} if "cpu" not in r else dict(cpu=r["cpu"] / 2, iowait=r["cpu"] / 20, memtotal=32 << 30,
                                memused=r["mem"] * 8, netin=r["netin"] * 3, netout=r["netout"] * 3, loadavg=r["cpu"] * 4))))
            return self.reply(200, out) or True
        if what == "disks/list":
            return self.reply(200, [dict(devpath="/dev/nvme0n1", type="nvme", used="partitions", size=1000204886016, gpt=1, model="Samsung SSD 980 PRO 1TB",
                                         serial="S5GXNX0T123456", health="PASSED", wearout=97),
                                    dict(devpath="/dev/sda", type="hdd", used="ZFS", size=4000787030016, gpt=1, model="WDC WD40EFRX-68N32N0",
                                         serial="WD-WCC7K1234567", health="PASSED", wearout="N/A")]) or True
        if what == "apt/update":
            if self.command == "POST":
                with lock:
                    return self.reply(200, task(node, "", "aptupdate", lasts=2)) or True
            return self.reply(200, UPDATES) or True
        if what == "journal":
            lines = [f"Dec 23 10:{m:02d}:00 {node} pvedaemon[1234]: <root@pam> successful auth for user 'root@pam'" for m in range(60)]
            return self.reply(200, ["-- cursor: s=1"] + lines[-int(query.get("lastentries", 500)):] + ["-- cursor: s=2"]) or True
        if what == "network" and not query.get("type"):
            return self.reply(200, [dict(iface="enp5s0", type="eth", active=1, autostart=1, exists=1),
                                    dict(iface="vmbr0", type="bridge", active=1, autostart=1, bridge_ports="enp5s0", bridge_vlan_aware=1,
                                         cidr="10.0.0.2/24", gateway="10.0.0.1", comments="LAN\n"),
                                    dict(iface="vmbr1", type="bridge", active=1, autostart=1, bridge_ports="", cidr="10.10.10.1/24")]) or True
        if what == "storage" and not query.get("content"):
            return self.reply(200, [dict(storage=s["storage"], type=s["type"], content=s["content"], active=1, enabled=1, shared=int(s["type"] != "dir"),
                                         total=s["total"], used=s["total"] - s["avail"], avail=s["avail"]) for s in STORAGES]) or True
        return False

    def pages(self, method, form):
        """Task History, Monitor, Replication and Permissions; True when it answered."""
        url = urllib.parse.urlsplit(self.path)
        path, parts, query = url.path, url.path.split("/"), dict(urllib.parse.parse_qsl(url.query))
        with lock:
            if method == "GET" and len(parts) == 6 and parts[3] == "nodes" and parts[5] == "tasks":
                vmid = query.get("vmid")
                rows = [task_info(u) for u in TASKS if u.split(":")[1] == parts[4] and (not vmid or u.split(":")[4] == vmid)]
                rows.sort(key=lambda t: -t["starttime"])
                self.reply(200, rows[: int(query.get("limit", 50))])
            elif len(parts) >= 7 and parts[3] == "nodes" and parts[5] == "tasks" and urllib.parse.unquote(parts[6]) not in TASKS:
                self.reply(500, message=f"no such task '{urllib.parse.unquote(parts[6])}'\n")
            elif method == "GET" and len(parts) == 8 and parts[3] == "nodes" and parts[5] == "tasks" and parts[7] == "log":
                self.reply(200, task_log(urllib.parse.unquote(parts[6])))
            elif method == "DELETE" and len(parts) == 7 and parts[3] == "nodes" and parts[5] == "tasks":
                upid = urllib.parse.unquote(parts[6])
                if time.time() < TASKS[upid][0]:
                    TASKS[upid] = (time.time(), "interrupted by signal")
                self.reply(200, None)
            elif method == "POST" and len(parts) == 8 and parts[3] == "nodes" and parts[7] == "monitor":
                g = GUESTS.get(int(parts[6]))
                command = form.get("command", "")
                if not g or g["status"] != "running":
                    self.reply(500, message=f"VM {parts[6]} not running\n")
                elif command == "help":
                    self.reply(200, "info [subcommand] -- show various information about the system state\nhelp|? [cmd] -- show the help\n")
                elif command == "info status":
                    self.reply(200, "VM status: running\n")
                else:
                    self.reply(200, f"unknown command: '{command.split(' ')[0]}'\n")
            elif method == "GET" and len(parts) == 6 and parts[3] == "nodes" and parts[5] == "replication":
                guest = query.get("guest")
                self.reply(200, [dict(j, **REPLICATION_STATE.get(j["id"], {})) for j in REPLICATION.values()
                                 if j["source"] == parts[4] and (not guest or str(j["guest"]) == guest)])
            elif method == "GET" and len(parts) == 8 and parts[3] == "nodes" and parts[5] == "replication" and parts[7] == "log":
                self.reply(200, [dict(n=1, t=f"{time.strftime('%Y-%m-%d %H:%M:%S')} {parts[6]}: start replication job"),
                                 dict(n=2, t=f"{time.strftime('%Y-%m-%d %H:%M:%S')} {parts[6]}: end replication job")])
            elif method == "POST" and len(parts) == 8 and parts[3] == "nodes" and parts[5] == "replication" and parts[7] == "schedule_now":
                REPLICATION_STATE.setdefault(parts[6], {})["next_sync"] = int(time.time())
                self.reply(200, None)
            elif path == "/api2/json/cluster/replication":
                if method == "GET":
                    return self.reply(200, list(REPLICATION.values())) or True
                m = re.fullmatch(r"(\d+)-(\d+)", form.get("id", ""))
                if not m:
                    return self.reply(400, reason="Parameter verification failed.", errors={"id": "invalid format"}) or True
                if form["id"] in REPLICATION:
                    return self.reply(500, message=f"replication job '{form['id']}' already exists\n") or True
                g = GUESTS.get(int(m.group(1)))
                if form.get("target") not in NODES or (g and form["target"] == g["node"]):
                    return self.reply(500, message=f"target '{form.get('target')}' is the local node or unknown\n") or True
                REPLICATION[form["id"]] = dict({k: v for k, v in form.items() if k != "disable"}, guest=int(m.group(1)), jobnum=int(m.group(2)),
                                               source=g["node"] if g else "pve1", **({"disable": 1} if form.get("disable") == "1" else {}))
                print("replication: add", form, flush=True)
                self.reply(200, None)
            elif parts[1:5] == ["api2", "json", "cluster", "replication"] and len(parts) == 6:
                job = REPLICATION.get(parts[5])
                if not job:
                    return self.reply(500, message=f"replication job '{parts[5]}' does not exist\n") or True
                if method == "DELETE":
                    del REPLICATION[parts[5]]
                else:
                    for k in filter(None, form.pop("delete", "").split(",")):
                        job.pop(k, None)
                    job.update({k: (1 if k == "disable" else v) for k, v in form.items()})
                    print("replication: edit", parts[5], job, flush=True)
                self.reply(200, None)
            elif method == "POST" and len(parts) == 8 and parts[3] == "nodes" and parts[5] == "storage" and parts[7] in ("upload", "download-url"):
                storage, content, name = parts[6], form.get("content", ""), form.get("filename", "")
                s = next((s for s in STORAGES if s["storage"] == storage), None)
                if not s or content not in s["content"].split(","):
                    return self.reply(500, message=f"storage '{storage}' does not support content-type '{content}'\n") or True
                if not name or "/" in name or (content == "iso" and not re.search(r"\.(iso|img)$", name)):
                    return self.reply(400, reason="Parameter verification failed.", errors={"filename": "wrong file extension"}) or True
                if parts[7] == "download-url" and not form.get("url", "").startswith(("http://", "https://")):
                    return self.reply(400, reason="Parameter verification failed.", errors={"url": "invalid URL"}) or True
                (ISOS if content == "iso" else TEMPLATES).setdefault(storage, []).append(f"{storage}:{content}/{name}")
                print(parts[7] + ":", storage, content, name, form.get("size", form.get("url")), flush=True)
                self.reply(200, task(parts[4], "", "imgcopy" if parts[7] == "upload" else "download", lasts=1 if parts[7] == "upload" else 8))
            elif method == "GET" and path == "/api2/json/access/acl":
                self.reply(200, ACL)
            elif method == "GET" and path == "/api2/json/access/users":
                self.reply(200, USERS if query.get("full") == "1" else [{"userid": u["userid"]} for u in USERS])
            elif method == "GET" and path == "/api2/json/access/groups":
                self.reply(200, ACCESS_GROUPS)
            elif method == "GET" and path == "/api2/json/access/roles":
                self.reply(200, ROLES)
            elif method == "PUT" and path == "/api2/json/access/acl":
                roles = form.get("roles", "").split(",")
                if any(r not in [x["roleid"] for x in ROLES] for r in roles):
                    return self.reply(500, message=f"role '{roles[0]}' does not exist\n") or True
                kinds = {"users": "user", "groups": "group", "tokens": "token"}
                for param, kind in kinds.items():
                    for who in filter(None, form.get(param, "").split(",")):
                        for role in roles:
                            entry = dict(path=form["path"], type=kind, ugid=who, roleid=role)
                            ACL[:] = [a for a in ACL if {k: a[k] for k in entry} != entry]
                            if form.get("delete") != "1":
                                ACL.append(dict(entry, propagate=int(form.get("propagate", "1"))))
                print("acl:", form, flush=True)
                self.reply(200, None)
            else:
                return False
        return True

    def do_GET(self):
        if not self.auth(False):
            return
        if self.pages("GET", {}):
            return
        if self.scoped_firewall("GET", {}):
            return
        if self.node_pages():
            return
        url = urllib.parse.urlsplit(self.path)
        parts = url.path.split("/")
        if url.path == "/api2/json/cluster/firewall/macros":
            return self.reply(200, MACROS)
        if url.path == "/api2/json/cluster/firewall/groups":
            return self.reply(200, GROUPS)
        if len(parts) >= 9 and parts[3] == "nodes" and parts[7] == "firewall":
            return self.firewall("GET", parts[6], parts[8:], dict(urllib.parse.parse_qsl(url.query)))
        if url.path == "/api2/json/cluster/nextid":
            with lock:
                return self.reply(200, str(next(i for i in range(100, 1000000) if i not in GUESTS)))
        if len(parts) == 8 and parts[3] == "nodes" and parts[7] == "migrate":
            with lock:
                vmid, target = int(parts[6]), dict(urllib.parse.parse_qsl(url.query)).get("target", "")
                g, config = GUESTS.get(vmid), CONFIGS.get(int(parts[6]), {})
                if not g:
                    return self.reply(500, message=f"VM {vmid} does not exist\n")
                local = [dict(volid=volume(v), size=8 << 30, **({"cdrom": 1} if "media=cdrom" in v else {})) for k, v in config.items()
                         if DRIVE.fullmatch(k) and volume(v).split(":")[0] in ("local", "local-lvm")]
                pinned = [k for k in config if k.startswith("hostpci") or (k.startswith("usb") and "spice" not in str(config[k]))]
                return self.reply(200, {"running": int(g["status"] == "running"), "allowed_nodes": [] if local else [n for n in NODES if n != g["node"]],
                                        "not_allowed_nodes": {n: {"unavailable_storages": ["local-lvm"]} for n in NODES if n != g["node"] and local},
                                        "local_disks": [d for d in local if "none" not in d["volid"]], "local_resources": pinned})
        if url.path == "/api2/json/cluster/resources":
            with lock:
                return self.reply(200, resources())
        if len(parts) == 9 and parts[3] == "nodes" and parts[7:] == ["status", "current"]:
            with lock:
                g = GUESTS.get(int(parts[6]))
                if not g or g["node"] != parts[4] or g["type"] != parts[5]:
                    return self.reply(500, message="does not exist\n")
                running = g["status"] == "running"
                status = {"status": g["status"], "vmid": int(parts[6]), "name": g["name"], "qmpstatus": g.get("qmp", g["status"]), "cpus": 4,
                          "cpu": usage(int(parts[6]))[0] if running else 0, "mem": usage(int(parts[6]))[1] if running else 0, "maxmem": 4 << 30,
                          "disk": (3 << 30) if g["type"] == "lxc" and running else 0, "maxdisk": 32 << 30, "uptime": int(time.time() - STARTED) + 93784 if running else 0,
                          "ha": {"managed": 0}, "agent": 1 if str(CONFIGS.get(int(parts[6]), {}).get("agent", "0")).startswith("1") else 0}
                if g["type"] == "qemu":
                    status["memhost"] = (1700 << 20) if running else 0
                else:
                    status.update(swap=(12 << 20) if running else 0, maxswap=512 << 20)
                if g.get("spice"):
                    status["spice"] = 1
                return self.reply(200, status)
        if len(parts) == 8 and parts[3] == "nodes" and parts[5] == "tasks" and parts[7] == "status":
            with lock:
                upid = urllib.parse.unquote(parts[6])
                ends, exitstatus = TASKS.get(upid, (0, "no such task"))
                running = time.time() < ends
                info = {k: v for k, v in task_info(upid).items() if k not in ("status", "endtime")} if upid in TASKS else {}
                return self.reply(200, {**info, "status": "running" if running else "stopped", **({} if running else {"exitstatus": exitstatus})})
        if len(parts) == 6 and parts[3] == "nodes" and parts[5] == "storage":
            content = dict(urllib.parse.parse_qsl(url.query)).get("content", "iso")
            if content == "iso":
                return self.reply(200, [{"storage": name, "content": "iso", "enabled": 1, "active": 1} for name in ISOS])
            return self.reply(200, [dict(s, enabled=1, active=1) for s in STORAGES if content in s["content"].split(",")])  # shortcut: one list for both nodes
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
            q = dict(urllib.parse.parse_qsl(url.query))
            if q.get("content") == "vztmpl":
                return self.reply(200, [{"volid": v, "content": "vztmpl", "format": "tzst", "size": 120 << 20} for v in TEMPLATES.get(parts[6], [])])
            if q.get("content") == "backup":
                with lock:
                    return self.reply(200, [dict(b, content="backup") for b in BACKUPS.get(parts[6], []) if not q.get("vmid") or str(b["vmid"]) == q["vmid"]])
            return self.reply(200, [{"volid": v, "content": "iso", "format": "iso", "size": 1 << 30} for v in ISOS.get(parts[6], [])])
        if len(parts) == 7 and parts[3] == "nodes" and parts[5:] == ["vzdump", "extractconfig"]:
            volid = dict(urllib.parse.parse_qsl(url.query)).get("volume", "")
            with lock:
                b = next((b for bs in BACKUPS.values() for b in bs if b["volid"] == volid), None)
                if not b:
                    return self.reply(500, message=f"volume '{volid}' does not exist\n")
                return self.reply(200, guest_config_text(b["vmid"]))
        if len(parts) == 8 and parts[3] == "nodes" and parts[7] == "rrddata":
            q = dict(urllib.parse.parse_qsl(url.query))
            return self.reply(200, rrd(int(parts[6]), q.get("timeframe"), q.get("cf") == "MAX"))
        if parts[3:4] == ["nodes"] and parts[7:] in (["agent", "network-get-interfaces"], ["interfaces"]):
            with lock:
                g = GUESTS.get(int(parts[6]))
                if not g or g["status"] != "running":
                    return self.reply(500, message=f"VM {parts[6]} is not running\n")
                if parts[7] == "interfaces":
                    def nic(name, mac, *ips):  # as Proxmox VE 9: both forms
                        return {"name": name, "hwaddr": mac, "hardware-address": mac, "inet": ips[0], "inet6": ips[-1],
                                "ip-addresses": [{"ip-address": ip.split("/")[0], "prefix": int(ip.split("/")[1]),
                                                  "ip-address-type": "inet6" if ":" in ip else "inet"} for ip in ips]}
                    return self.reply(200, [nic("lo", "00:00:00:00:00:00", "127.0.0.1/8", "::1/128"),
                                            nic("eth0", "bc:24:11:00:02:00", "192.168.1.200/24", "fe80::be24:11ff:fe00:200/64")])
                if not str(CONFIGS.get(int(parts[6]), {}).get("agent", "0")).startswith("1"):
                    return self.reply(500, message="No QEMU guest agent configured\n")
                return self.reply(200, {"result": [{"name": "lo", "ip-addresses": [{"ip-address": "127.0.0.1", "ip-address-type": "ipv4", "prefix": 8}]},
                                                   {"name": "Ethernet", "hardware-address": "bc:24:11:00:01:00", "ip-addresses": [
                                                       {"ip-address": "192.168.1.100", "ip-address-type": "ipv4", "prefix": 24},
                                                       {"ip-address": "fe80::1c2b:3a4d:5e6f:7081", "ip-address-type": "ipv6", "prefix": 64}]},
                                                   {"name": "vEthernet (Default Switch)", "hardware-address": "00:15:5d:01:02:03", "ip-addresses": [
                                                       {"ip-address": "172.17.0.1", "ip-address-type": "ipv4", "prefix": 20}]}]})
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
        if (len(parts) == 8 and parts[3] == "nodes" and parts[7] == "vncwebsocket") or (len(parts) == 6 and parts[3] == "nodes" and parts[5] == "vncwebsocket"):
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
            if form.get("username") == "tfa@pam" and form.get("tfa-challenge") == "PVE:!tfa!...":
                if form.get("password") not in ("totp:123456", "recovery:abcd-efgh"):
                    return self.reply(401, reason="authentication failure")
                return self.reply(200, {"username": "tfa@pam", "ticket": TICKET, "CSRFPreventionToken": CSRF})
            if form.get("password") == TICKET:  # a ticket renews itself
                return self.reply(200, {"username": form.get("username"), "ticket": TICKET, "CSRFPreventionToken": CSRF})
            if form.get("password") != "pvepass" or form.get("username") not in ("root@pam", "tfa@pam"):
                return self.reply(401, reason="authentication failure")
            if form["username"] == "tfa@pam":
                return self.reply(200, {"username": "tfa@pam", "ticket": "PVE:!tfa!...", "NeedTFA": 1})
            return self.reply(200, {"username": "root@pam", "ticket": TICKET, "CSRFPreventionToken": CSRF})
        if not self.auth(True):
            return
        if self.pages("POST", form):
            return
        if self.scoped_firewall("POST", form):
            return
        if self.node_pages():
            return
        if len(parts) >= 9 and parts[3] == "nodes" and parts[7] == "firewall":
            return self.firewall("POST", parts[6], parts[8:], form)
        if len(parts) == 6 and parts[3] == "nodes" and parts[5] == "termproxy":  # the node's shell
            print("termproxy: node", parts[4], flush=True)
            return self.reply(200, {"port": TERM_PROXY_PORT, "ticket": TERM_TICKET, "user": self.user(), "upid": f"UPID:{parts[4]}:0003:vncshell::root@pam:"})
        if len(parts) == 6 and parts[3] == "nodes" and parts[5] == "vzdump":
            with lock:
                vmid, storage = int(form.get("vmid", 0)), form.get("storage", "")
                g = GUESTS.get(vmid)
                if not g or g["node"] != parts[4]:
                    return self.reply(500, message=f"guest {vmid} does not exist on node {parts[4]}\n")
                if storage not in BACKUPS and not any(s["storage"] == storage and "backup" in s["content"] for s in STORAGES):
                    return self.reply(500, message=f"storage '{storage}' does not exist\n")
                stamp = time.strftime("%Y_%m_%d-%H_%M_%S")
                kind = "qemu" if g["type"] == "qemu" else "lxc"
                ext = {"0": "", "lzo": ".lzo", "gzip": ".gz", "zstd": ".zst"}.get(form.get("compress", "0"), "")
                volid = f"pbs:backup/{'vm' if kind == 'qemu' else 'ct'}/{vmid}/{time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())}" if storage == "pbs" \
                    else f"{storage}:backup/vzdump-{kind}-{vmid}-{stamp}.{'vma' if kind == 'qemu' else 'tar'}{ext}"
                notes = form.get("notes-template", "").replace("{{guestname}}", g["name"]).replace("{{vmid}}", str(vmid)).replace("{{node}}", g["node"])
                BACKUPS.setdefault(storage, []).append(dict(volid=volid, vmid=vmid, ctime=int(time.time()), size=random.randint(1 << 30, 9 << 30),
                                                            format="pbs-vm" if storage == "pbs" else ("vma" if kind == "qemu" else "tar") + ext, notes=notes,
                                                            **({"protected": 1} if form.get("protected") == "1" else {})))
                print("vzdump:", vmid, storage, "mode", form.get("mode"), "compress", form.get("compress"), "remove", form.get("remove"),
                      "protected", form.get("protected", "0"), "notes", repr(notes), flush=True)
                return self.reply(200, task(parts[4], vmid, "vzdump"))
        if len(parts) == 6 and parts[3] == "nodes" and parts[5] in ("qemu", "lxc") and (form.get("archive") or form.get("restore") == "1"):
            with lock:
                vmid, kind = int(form.get("vmid", 0)), parts[5]
                volid = form.get("archive") or form.get("ostemplate", "")
                g = GUESTS.get(vmid)
                if not any(b["volid"] == volid for bs in BACKUPS.values() for b in bs):
                    return self.reply(500, message=f"volume '{volid}' does not exist\n")
                if g and form.get("force") != "1":
                    return self.reply(500, message=f"unable to restore VM {vmid} - VM {vmid} already exists on node '{g['node']}'\n")
                if g and g["status"] == "running":
                    return self.reply(500, message=f"unable to restore VM {vmid} - VM is running\n")
                print("restore:", kind, vmid, volid, {k: v for k, v in form.items() if k not in ("vmid", "archive", "ostemplate")}, flush=True)
                if form.get("start") == "1" and g:
                    g["status"] = "running"
                return self.reply(200, task(parts[4], vmid, "qmrestore" if kind == "qemu" else "vzrestore"))
        if len(parts) == 6 and parts[3] == "nodes" and parts[5] in ("qemu", "lxc"):
            with lock:
                vmid, kind = int(form.get("vmid", 0)), parts[5]
                if vmid in GUESTS:
                    return self.reply(500, message=f"unable to create VM {vmid} - VM {vmid} already exists on node '{GUESTS[vmid]['node']}'\n")
                if kind == "lxc" and not any(form.get("ostemplate") in t for t in TEMPLATES.values()):
                    return self.reply(500, message=f"volume '{form.get('ostemplate')}' does not exist\n")
                start = form.pop("start", None) == "1"
                config = {k: v for k, v in form.items() if k not in ("vmid", "ostemplate", "password", "ssh-public-keys", "start")}
                GUESTS[vmid] = dict(type=kind, node=parts[4], name=form.get("name") or form.get("hostname") or f"{'VM' if kind == 'qemu' else 'CT'} {vmid}",
                                    status="running" if start else "stopped", spice=False)
                CONFIGS[vmid] = {}
                for k, v in config.items():
                    CONFIGS[vmid][k] = allocate(vmid, k, v, kind)
                print("create:", kind, vmid, form, flush=True)
                return self.reply(200, task(parts[4], vmid, "qmcreate" if kind == "qemu" else "vzcreate"))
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
                        g.pop("lock", None)  # a hibernated one resumes
                        CONFIGS[vmid].update(PENDING.pop(vmid, {}))
                        for k in PENDING_DELETE.pop(vmid, set()):
                            remove(vmid, k)
                    elif action in ("stop", "shutdown"):
                        g["status"] = "stopped"
                    elif action == "suspend":
                        if g["status"] != "running":
                            return self.reply(500, message=f"VM {vmid} not running\n")
                        g["status"], todisk = ("stopped", True) if form.get("todisk") == "1" else ("paused", False)
                        if todisk:
                            g["lock"] = "suspended"
                    elif action == "resume":
                        if g["status"] != "paused":
                            return self.reply(500, message=f"VM {vmid} not paused\n")
                        g["status"] = "running"
                    elif action not in ("reboot", "reset"):
                        return self.reply(501, reason=f"Method 'POST {self.path}' not implemented")
                    return self.reply(200, f"UPID:{node}:0001:{action}:{vmid}:root@pam:")
                if parts[7] == "clone":
                    newid = int(form.get("newid", 0))
                    if newid in GUESTS:
                        return self.reply(500, message=f"unable to create VM {newid}: config file already exists\n")
                    if not g.get("template") and form.get("full") != "1":
                        return self.reply(500, message="Linked clone feature is not supported for drive 'scsi0'\n")
                    target = form.get("target", node)
                    GUESTS[newid] = dict(type=kind, node=target, name=form.get("name") or form.get("hostname") or f"Copy-of-VM-{g['name']}", status="stopped", spice=False)
                    CONFIGS[newid] = {k: (v.replace(f"-{vmid}-", f"-{newid}-") if DRIVE.fullmatch(k) else v) for k, v in CONFIGS[vmid].items() if k != "template"}
                    print("clone:", vmid, "->", newid, form, flush=True)
                    return self.reply(200, task(node, vmid, "qmclone"))
                if parts[7] == "template":
                    if g["status"] == "running":
                        return self.reply(500, message="you can't convert a running VM to a template\n")
                    g["template"] = 1
                    CONFIGS[vmid]["template"] = 1
                    print("template:", vmid, flush=True)
                    return self.reply(200, task(node, vmid, "qmtemplate") if kind == "qemu" else None)
                if parts[7] == "migrate":
                    target = form.get("target", "")
                    if target not in NODES or target == node:
                        return self.reply(500, message=f"target is local node or unknown node '{target}'\n")
                    if g["status"] == "running" and kind == "qemu" and form.get("online") != "1":
                        return self.reply(500, message="can't migrate running VM without --online\n")
                    g["node"] = target
                    print("migrate:", vmid, node, "->", target, form, flush=True)
                    return self.reply(200, task(node, vmid, "qmigrate"))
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
                    if form.get("target-vmid"):  # Reassign Owner
                        tid, tkey = int(form["target-vmid"]), form.get("target-disk") or form.get("target-volume", "")
                        other = GUESTS.get(tid)
                        if not value or key == "rootfs":
                            return self.reply(500, message=f"disk '{key}' does not exist\n")
                        if not other or other["node"] != node or other["type"] != kind or tid == vmid:
                            return self.reply(500, message=f"target guest {tid} does not exist on node '{node}'\n")
                        if tkey in CONFIGS[tid] or key.startswith("unused") != tkey.startswith("unused"):
                            return self.reply(500, message=f"target key '{tkey}' is taken or does not fit\n")
                        CONFIGS[tid][tkey] = value.replace(f"-{vmid}-", f"-{tid}-")
                        del CONFIGS[vmid][key]
                        print("reassign:", vmid, key, "->", tid, tkey, flush=True)
                        return self.reply(200, task(node, vmid, "qmmove"))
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
                    if kind == "qemu" and form.get("serial", "") not in CONFIGS[vmid]:
                        return self.reply(400, reason="Parameter verification failed.", errors={"serial": "configuration does not have a serial port"})
                    print("termproxy:", kind, vmid, form.get("serial", ""), flush=True)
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
        if self.pages("PUT", form):
            return
        if self.scoped_firewall("PUT", form):
            return
        if len(parts) >= 9 and parts[3] == "nodes" and parts[7] == "firewall":
            return self.firewall("PUT", parts[6], parts[8:], form)
        if len(parts) >= 9 and parts[3] == "nodes" and parts[5] == "storage" and parts[7] == "content":
            volid = urllib.parse.unquote("/".join(parts[8:]))
            with lock:
                b = next((b for b in BACKUPS.get(parts[6], []) if b["volid"] == volid), None)
                if not b:
                    return self.reply(500, message=f"volume '{volid}' does not exist\n")
                if "notes" in form:
                    b["notes"] = form["notes"]
                if "protected" in form:
                    b["protected"] = int(form["protected"])
                print("content:", volid, form, flush=True)
                return self.reply(200, None)
        if len(parts) == 10 and parts[3] == "nodes" and parts[7] == "snapshot" and parts[9] == "config":
            with lock:
                snap = next((x for x in SNAPSHOTS.get(int(parts[6]), []) if x["name"] == parts[8]), None)
                if not snap:
                    return self.reply(500, message=f"snapshot '{parts[8]}' does not exist\n")
                snap["description"] = form.get("description", "")
                return self.reply(200, None)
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
        if self.pages("DELETE", {}):
            return
        if self.scoped_firewall("DELETE", {}):
            return
        if len(parts) >= 9 and parts[3] == "nodes" and parts[7] == "firewall":
            url = urllib.parse.urlsplit(self.path)
            return self.firewall("DELETE", parts[6], url.path.split("/")[8:], dict(urllib.parse.parse_qsl(url.query)))
        if len(parts) >= 9 and parts[3] == "nodes" and parts[5] == "storage" and parts[7] == "content":
            volid = urllib.parse.unquote("/".join(parts[8:]))
            with lock:
                backups = BACKUPS.get(parts[6], [])
                b = next((b for b in backups if b["volid"] == volid), None)
                if not b:
                    return self.reply(500, message=f"volume '{volid}' does not exist\n")
                if b.get("protected"):
                    return self.reply(500, message="can't delete protected backup\n")
                backups.remove(b)
                print("content: delete", volid, flush=True)
                return self.reply(200, task(parts[4], b["vmid"], "imgdel"))
        if len(parts) == 7 and parts[3] == "nodes" and parts[5] in ("qemu", "lxc"):
            path, _, query = parts[6].partition("?")
            vmid, q = int(path), dict(urllib.parse.parse_qsl(query))
            with lock:
                g = GUESTS.get(vmid)
                if not g:
                    return self.reply(500, message=f"Configuration file 'nodes/{parts[4]}/qemu-server/{vmid}.conf' does not exist\n")
                if g["status"] == "running":
                    return self.reply(500, message=f"VM {vmid} is running - destroy failed\n")
                del GUESTS[vmid]
                CONFIGS.pop(vmid, None)
                print("destroy:", vmid, q, flush=True)
                return self.reply(200, task(parts[4], vmid, "qmdestroy"))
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
