#!/usr/bin/env python3
"""Mock Azure sign-in and Resource Manager for trying Portal Mux's Azure view, plain HTTP on 127.0.0.1.

    python3 -I tests/azure_mock.py [--port 18443] [--linux-ip 127.0.0.1] [--linux-admin azureuser] [--windows-ip 127.0.0.1] [--expire 3599] [--deny]
    PORTAL_MUX_AZURE_LOGIN=http://127.0.0.1:18443 PORTAL_MUX_AZURE_ARM=http://127.0.0.1:18443 portal-mux

The sign-in page answers at once with a redirect to the app's local port (code + PKCE checked); --deny refuses it.
Refresh tokens rotate on every use; access tokens last --expire seconds. Subscription "Pay-As-You-Go" lists three VMs
over two pages (web-linux running, win-app deallocated, db-private stopped with only a private IP); "Old Trial" is
disabled. Power actions take 4 s through starting/stopping/deallocating.
Serial console (--serial-disabled: switched off for the subscription): win-app has no boot diagnostics; the others
answer the token with a getty-like "login:" (any user, password "serial"), then a bash in a pty in --dir.
A VM's tab: disks (web-linux has a data disk) and snapshots, sizes and resizing, metrics, an activity log of what was
done here, boot diagnostics (a made-up screenshot and serial log), Run Command (a Linux VM's script runs in bash in --dir),
VM access (password and SSH key resets are logged), auto-shutdown schedules. Long-running operations take 3 s.
Azure Bastion "bastion-demo" (Standard, native client support) serves vnet-demo: its tunnels go to --bastion-ssh for
port 22 and --bastion-rdp for 3389 (host:port).
"""
import argparse
import base64
import hashlib
import http.server
import json
import os
import pty
import re
import secrets
import select
import signal
import struct
import sys
import tempfile
import threading
import time
import urllib.parse

TENANT_ID = "11111111-2222-3333-4444-555555555555"
USER = "ann@contoso.example"
lock = threading.Lock()
codes, access, refresh = {}, {}, set()  # code -> (challenge, redirect); token -> (expiry, scope)
vms = {}  # name -> dict
disks, snapshots, schedules, ops, bastion_tokens = {}, {}, {}, {}, {}  # lower-case ID -> dict; op ID -> dict; token -> port
events = []  # newest last
RG = "/subscriptions/sub-1/resourceGroups/RG-Demo"
SUBNET = RG + "/providers/Microsoft.Network/virtualNetworks/vnet-demo/subnets/default"
SIZES = [("Standard_B1s", 1, 1024, 2, 4096), ("Standard_B2s", 2, 4096, 4, 8192), ("Standard_B2ms", 2, 8192, 4, 16384),
         ("Standard_D2s_v5", 2, 8192, 4, 0), ("Standard_D4s_v5", 4, 16384, 8, 0)]
RUN_COMMANDS = [
    {"id": "RunShellScript", "osType": "Linux", "label": "Executes a Linux shell script", "description": "Custom multiline shell script"},
    {"id": "ifconfig", "osType": "Linux", "label": "List network configuration", "description": "Get the configuration of all network interfaces.",
     "script": ["ip addr"]},
    {"id": "RunPowerShellScript", "osType": "Windows", "label": "Executes a PowerShell script", "description": "Custom multiline PowerShell script"},
    {"id": "IPConfig", "osType": "Windows", "label": "List IP configuration", "description": "Shows detailed information for the IP address",
     "script": ["ipconfig /all"]},
    {"id": "SetRDPPort", "osType": "Windows", "label": "Set Remote Desktop port", "description": "Sets the default or user specified port",
     "script": ["param ([string]$RDPPort)", "Set-ItemProperty ... PortNumber $RDPPort"],
     "parameters": [{"name": "RDPPort", "type": "string", "defaultValue": "3389", "required": False}]},
]
LOGIN = r"""
import getpass, os, sys
name = sys.argv[1]
print(f"\nUbuntu 24.04.1 LTS {name} ttyS0\n")
while True:
    user = input(f"{name} login: ")
    if getpass.getpass("Password: ") == "serial" and user:
        break
    print("\nLogin incorrect\n")
os.execvp("bash", ["bash", "--norc", "--noprofile", "-i"])
"""


def b64url(data):
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode()


def vm(name, system, admin, power, private, public, boot=True):
    os_disk = add_disk(f"{name}_OsDisk_1", 30 if system == "Linux" else 127, "Premium_LRS", name)
    data = [add_disk(f"{name}-data", 64, "StandardSSD_LRS", name)] if name == "web-linux" else []
    log(vm_id(name), "Create or Update Virtual Machine", "Succeeded", time.time() - 86400 * 3)
    return {"name": name, "os": system, "admin": admin, "power": power, "until": 0, "next": power, "private": private, "public": public,
            "boot": boot, "size": "Standard_B2s", "os_disk": os_disk, "data": data, "users": {}}


def add_disk(name, size, sku, owner, source=None):
    did = f"{RG}/providers/Microsoft.Compute/disks/{name}"
    disks[did.lower()] = {"id": did, "name": name, "size": size, "sku": sku, "owner": owner, "source": source}
    return did


def log(resource, operation, status, at=None, caller=None, message=""):
    events.append({"eventTimestamp": time.strftime("%Y-%m-%dT%H:%M:%S.000Z", time.gmtime(at or time.time())), "caller": caller or USER,
                   "operationName": {"value": operation, "localizedValue": operation}, "status": {"value": status, "localizedValue": status},
                   "level": "Error" if status == "Failed" else "Informational", "resourceId": resource,
                   "properties": {"statusMessage": message}, "eventDataId": secrets.token_hex(8)})


def operation(result=None, error=None, delay=3.0):
    oid = secrets.token_hex(6)
    ops[oid] = {"until": time.time() + delay, "result": result, "error": error}
    return oid


def find_vm(path):
    m = re.match(r"/subscriptions/sub-1/resourcegroups/rg-demo/providers/microsoft\.compute/virtualmachines/([^/]+)(.*)", path, re.IGNORECASE)
    return (vms.get(m.group(1)), m.group(2)) if m else (None, None)


def bmp(width, height, seed):
    rows = b""
    pad = (4 - width * 3 % 4) % 4
    for y in range(height):
        rows += bytes(c for x in range(width) for c in ((x * 255 // width) ^ seed, (y * 255 // height), 80 if (x // 16 + y // 16) % 2 else 30)) + b"\0" * pad
    header = b"BM" + struct.pack("<IHHI", 54 + len(rows), 0, 0, 54) + struct.pack("<IiiHHIIiiII", 40, width, height, 1, 24, 0, len(rows), 2835, 2835, 0, 0)
    return header + rows


def vm_id(name, lower=False):
    rid = f"/subscriptions/sub-1/resourceGroups/RG-Demo/providers/Microsoft.Compute/virtualMachines/{name}"
    return rid.lower() if lower else rid


def tick():
    for v in vms.values():
        if v["until"] and time.time() >= v["until"]:
            v["power"], v["until"] = v["next"], 0
    for o in ops.values():
        if o.get("then") and time.time() >= o["until"]:
            o.pop("then")()


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"  # a websocket upgrade needs it

    def log_message(self, fmt, *args):
        print(self.command, self.path.split("?")[0], fmt % args, flush=True)

    def send_json(self, status, body, headers=()):
        data = json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        for k, v in headers:
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(data)
        return True  # answered

    def arm_error(self, status, code, message):
        return self.send_json(status, {"error": {"code": code, "message": message}})

    def tokens(self, scope):
        token = secrets.token_urlsafe(24)
        access[token] = (time.time() + args.expire, scope)
        new_refresh = "rt+" + secrets.token_urlsafe(24) + "/="  # characters a form must encode
        refresh.add(new_refresh)
        claims = b64url(json.dumps({"preferred_username": USER, "tid": TENANT_ID}).encode())
        return {"token_type": "Bearer", "expires_in": args.expire, "access_token": token, "refresh_token": new_refresh,
                "id_token": f"{b64url(b'{}')}.{claims}.sig"}

    def do_GET(self):
        url = urllib.parse.urlsplit(self.path)
        q = dict(urllib.parse.parse_qsl(url.query))
        if m := re.fullmatch(r"/serial/([^/]+)/client", url.path):
            return self.serial(m.group(1))
        if m := re.fullmatch(r"/blob/([^/]+)/(screenshot\.bmp|serial\.log)", url.path):
            v = vms.get(m.group(1))
            if not v or q.get("sig") != "mock":
                return self.send_json(403, {"error": "AuthenticationFailed"})
            data = bmp(320, 240, len(v["name"])) if m.group(2) == "screenshot.bmp" else (
                f"[    0.000000] Linux version 6.8.0-azure\n[    1.234567] {v['name']} systemd[1]: Started OpenSSH server.\n\n"
                f"Ubuntu 24.04.1 LTS {v['name']} ttyS0\n\n{v['name']} login: ").encode()
            self.send_response(200)
            self.send_header("Content-Type", "image/bmp" if m.group(2) == "screenshot.bmp" else "text/plain")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            return self.wfile.write(data)
        if m := re.fullmatch(r"/webtunnelv2/([^/]+)", url.path):
            return self.tunnel(m.group(1), q)
        if re.fullmatch(r"/[^/]+/oauth2/v2\.0/authorize", url.path):
            redirect = q.get("redirect_uri", "")
            if not re.fullmatch(r"http://localhost:\d+", redirect) or q.get("code_challenge_method") != "S256":
                return self.send_json(400, {"error": "invalid_request", "error_description": "bad redirect_uri or PKCE"})
            if args.deny:
                target = redirect + "/?" + urllib.parse.urlencode({"error": "access_denied", "error_description": "The user said no", "state": q["state"]})
            else:
                code = "0.A" + secrets.token_urlsafe(16)
                codes[code] = (q["code_challenge"], redirect)
                target = redirect + "/?" + urllib.parse.urlencode({"code": code, "state": q["state"], "session_state": "x"})
            self.send_response(302)
            self.send_header("Location", target)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if not self.authorized():
            return
        with lock:
            tick()
            if url.path == "/subscriptions":
                return self.send_json(200, {"value": [
                    {"subscriptionId": "sub-1", "displayName": "Pay-As-You-Go", "state": "Enabled", "tenantId": TENANT_ID},
                    {"subscriptionId": "sub-2", "displayName": "Old Trial", "state": "Disabled", "tenantId": TENANT_ID}]})
            if url.path == "/subscriptions/sub-1/providers/Microsoft.SerialConsole/consoleServices/default":
                return self.send_json(200, {"properties": {"disabled": args.serial_disabled}})
            if re.fullmatch(r"/subscriptions/sub-2/.*", url.path):
                return self.arm_error(409, "ReadOnlyDisabledSubscription", "The subscription is disabled.")
            if url.path == "/subscriptions/sub-1/providers/Microsoft.Compute/virtualMachines":
                if q.get("statusOnly") == "true":
                    return self.send_json(200, {"value": [
                        {"id": vm_id(v["name"], lower=True), "name": v["name"], "properties": {"instanceView": {"statuses": [
                            {"code": "ProvisioningState/succeeded"}, {"code": "PowerState/" + v["power"]}]}}} for v in vms.values()]})
                page = [self.model(v) for v in vms.values()]
                if q.get("$skiptoken") == "2":
                    return self.send_json(200, {"value": page[1:]})
                return self.send_json(200, {"value": page[:1], "nextLink": f"http://127.0.0.1:{args.port}{url.path}?api-version={q['api-version']}&$skiptoken=2"})
            if url.path == "/subscriptions/sub-1/providers/Microsoft.Network/networkInterfaces":
                return self.send_json(200, {"value": [{"id": f"/subscriptions/sub-1/resourceGroups/rg-demo/providers/Microsoft.Network/networkInterfaces/{v['name']}-nic",
                    "properties": {"ipConfigurations": [{"properties": {"primary": True, "privateIPAddress": v["private"], "subnet": {"id": SUBNET}, **(
                        {"publicIPAddress": {"id": f"/subscriptions/sub-1/resourceGroups/rg-demo/providers/Microsoft.Network/publicIPAddresses/{v['name']}-ip"}}
                        if v["public"] is not None else {})}}]}} for v in vms.values()]})
            if (r := self.get_more(url, q)) is not None:
                return r
            if url.path == "/subscriptions/sub-1/providers/Microsoft.Network/publicIPAddresses":
                return self.send_json(200, {"value": [{"id": f"/subscriptions/sub-1/resourceGroups/RG-DEMO/providers/Microsoft.Network/publicIPAddresses/{v['name']}-ip",
                    "properties": {"ipAddress": v["public"] if v["power"] in ("running", "starting", "stopped") else None}}
                    for v in vms.values() if v["public"] is not None]})
        self.arm_error(404, "NotFound", "No such resource: " + url.path)

    def model(self, v):
        def disk(did, lun=None):
            d = disks[did.lower()]
            r = {"name": d["name"], "caching": "ReadWrite" if lun is None else "ReadOnly", "createOption": "FromImage" if lun is None else "Attach",
                 "managedDisk": {"id": d["id"], "storageAccountType": d["sku"]}}
            if lun is not None:
                r["lun"] = lun
            return r
        image = ({"publisher": "Canonical", "offer": "ubuntu-24_04-lts", "sku": "server", "version": "latest", "exactVersion": "24.04.202412010"}
                 if v["os"] == "Linux" else {"publisher": "MicrosoftWindowsServer", "offer": "WindowsServer", "sku": "2022-datacenter-azure-edition",
                                             "version": "latest", "exactVersion": "20348.2849.241206"})
        return {"id": vm_id(v["name"]), "name": v["name"], "location": "westeurope", "zones": ["1"], "tags": {"env": "demo", "owner": "ann"},
                "resources": [{"id": vm_id(v["name"]) + "/extensions/AzureMonitorAgent"}], "properties": {
            "vmId": "0000-" + v["name"], "timeCreated": "2026-12-10T09:30:00.0000000+00:00", "provisioningState": "Succeeded",
            "hardwareProfile": {"vmSize": v["size"]},
            "storageProfile": {"imageReference": image, "osDisk": {"osType": v["os"], **disk(v["os_disk"])},
                               "dataDisks": [disk(d, i) for i, d in enumerate(v["data"])]},
            "osProfile": {"computerName": v["name"], "adminUsername": v["admin"]},
            "diagnosticsProfile": {"bootDiagnostics": {"enabled": v["boot"]}},
            "networkProfile": {"networkInterfaces": [{"id": f"/subscriptions/sub-1/resourceGroups/RG-Demo/providers/Microsoft.Network/networkInterfaces/{v['name']}-nic"}]}}}

    def accepted(self, oid, status=202, location=False, async_op=True, body=None):
        base = f"http://127.0.0.1:{args.port}/operations/{oid}"
        headers = ([("Azure-AsyncOperation", base)] if async_op else []) + ([("Location", base + "/result")] if location else [])
        return self.send_json(status, body or {}, headers)

    def get_more(self, url, q):
        """A VM tab's reads; None: not one of them."""
        path = url.path
        if m := re.fullmatch(r"/operations/([0-9a-f]+)(/result)?", path):
            o = ops.get(m.group(1))
            if not o:
                return self.arm_error(404, "NotFound", "No such operation.")
            done = time.time() >= o["until"]
            if m.group(2):
                return self.send_json(200 if done else 202, o["result"] or {})
            if not done:
                return self.send_json(200, {"status": "InProgress"})
            if o["error"]:
                return self.send_json(200, {"status": "Failed", "error": {"code": "Conflict", "message": o["error"]}})
            return self.send_json(200, {"status": "Succeeded", "properties": {"output": o["result"]} if o["result"] else {}})
        v, rest = find_vm(path)
        if v and rest == "":
            return self.send_json(200, self.model(v))
        if v and rest.lower() == "/instanceview":
            on = v["power"] == "running"
            return self.send_json(200, {"computerName": v["name"], **({"osName": "ubuntu" if v["os"] == "Linux" else "Windows Server 2022 Datacenter Azure Edition",
                                                                      "osVersion": "24.04" if v["os"] == "Linux" else "10.0.20348",
                                                                      "vmAgent": {"vmAgentVersion": "2.12.0.2", "statuses": [{"displayStatus": "Ready"}]}} if on else {}),
                                        "statuses": [{"code": "PowerState/" + v["power"]}]})
        if v and rest.lower() == "/vmsizes":
            offered = SIZES if v["power"] != "running" else SIZES[:3]  # as Azure: fewer while it runs
            return self.send_json(200, {"value": [{"name": n, "numberOfCores": c, "memoryInMB": mem, "maxDataDiskCount": dd, "resourceDiskSizeInMB": rd,
                                                   "osDiskSizeInMB": 1047552} for n, c, mem, dd, rd in offered]})
        if v and rest.lower() == "/extensions":
            return self.send_json(200, {"value": [{"name": n, "properties": {"type": t}} for n, t in v.get("extensions", {}).items()]})
        if v and rest.lower() == "/providers/microsoft.insights/metrics":
            import calendar
            start, end = (calendar.timegm(time.strptime(t[:19], "%Y-%m-%dT%H:%M:%S")) for t in q["timespan"].split("/"))
            step = {"PT1M": 60, "PT5M": 300, "PT30M": 1800, "PT6H": 21600}[q["interval"]]
            names = q["metricnames"].split(",")
            points = [start + i * step for i in range(int((end - start) // step))]
            def value(name, t):
                import math
                wave = 1 + math.sin(t / 900 + len(v["name"]))
                return {"Percentage CPU": {"average": 5 + 20 * wave}, "Available Memory Bytes": {"average": 2.5e9 + 3e8 * wave},
                        "Network In Total": {"total": 4e5 * wave * step / 60}, "Network Out Total": {"total": 1.5e5 * wave * step / 60},
                        "Disk Read Bytes": {"total": 2e6 * wave * step / 60}, "Disk Write Bytes": {"total": 6e6 * wave * step / 60}}[name]
            return self.send_json(200, {"interval": q["interval"], "value": [{"name": {"value": n, "localizedValue": n}, "timeseries": [{"data": [
                {"timeStamp": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(t)), **(value(n, t) if v["power"] == "running" else {})} for t in points]}]}
                for n in names]})
        if path == "/subscriptions/sub-1/providers/Microsoft.Insights/eventtypes/management/values":
            m = re.search(r"resourceUri eq '([^']+)'", q.get("$filter", ""))
            if not m or "eventTimestamp ge" not in q.get("$filter", ""):
                return self.arm_error(400, "BadRequest", "The filter needs a start time and resourceUri.")
            return self.send_json(200, {"value": [e for e in reversed(events) if e["resourceId"].lower() == m.group(1).lower()]})
        if d := disks.get(path.lower()):
            return self.send_json(200, {"id": d["id"], "name": d["name"], "location": "westeurope", "zones": ["1"], "sku": {"name": d["sku"]},
                                        "properties": {"diskSizeGB": d["size"], "diskState": "Attached" if d["owner"] else "Unattached",
                                                       "creationData": {"createOption": "Copy", "sourceResourceId": d["source"]} if d["source"] else {"createOption": "FromImage"}}})
        if path == "/subscriptions/sub-1/providers/Microsoft.Compute/snapshots":
            return self.send_json(200, {"value": list(snapshots.values())})
        if m := re.fullmatch(r"/subscriptions/sub-1/providers/Microsoft\.Compute/locations/westeurope/runCommands(?:/([^/]+))?", path):
            if m.group(1):
                c = next((c for c in RUN_COMMANDS if c["id"] == m.group(1)), None)
                return self.send_json(200, c) if c else self.arm_error(404, "NotFound", "No such command.")
            return self.send_json(200, {"value": [{k: c[k] for k in ("id", "osType", "label", "description")} for c in RUN_COMMANDS]})
        if path.lower() == "/subscriptions/sub-1/resourcegroups/rg-demo/providers/microsoft.devtestlab/schedules":
            return self.send_json(200, {"value": list(schedules.values())})
        if path == "/subscriptions/sub-1/providers/Microsoft.Network/bastionHosts":
            return self.send_json(200, {"value": [{"id": RG + "/providers/Microsoft.Network/bastionHosts/bastion-demo", "name": "bastion-demo",
                                                   "sku": {"name": "Standard"}, "properties": {"dnsName": f"127.0.0.1:{args.port}", "enableTunneling": True,
                                                   "ipConfigurations": [{"properties": {"subnet": {"id": SUBNET.replace("/default", "/AzureBastionSubnet")}}}]}}]})
        if path.lower() == SUBNET.rsplit("/subnets/", 1)[0].lower():
            return self.send_json(200, {"id": SUBNET.rsplit("/subnets/", 1)[0], "properties": {"virtualNetworkPeerings": []}})
        return None

    def write_more(self, method, url, body):
        """A VM tab's changes, under the lock; None: not one of them."""
        path = url.path
        v, rest = find_vm(path)
        rest = (rest or "").lower()
        if v and method == "POST" and rest == "/retrievebootdiagnosticsdata":
            if not v["boot"]:
                return self.arm_error(409, "OperationNotAllowed", "Boot diagnostics are not enabled for this VM.")
            base = f"http://127.0.0.1:{args.port}/blob/{v['name']}"
            return self.send_json(200, {"consoleScreenshotBlobUri": base + "/screenshot.bmp?sig=mock", "serialConsoleLogBlobUri": base + "/serial.log?sig=mock"})
        if v and method == "POST" and rest == "/runcommand":
            if v["power"] != "running":
                return self.arm_error(409, "OperationNotAllowed", "Cannot run a command in a VM that is not running.")
            if v.get("running_command"):
                return self.arm_error(409, "Conflict", "Run command extension execution is in progress. Please wait for completion before invoking a run command.")
            command = next((c for c in RUN_COMMANDS if c["id"] == body.get("commandId")), None)
            if not command or command["osType"] != v["os"]:
                return self.arm_error(400, "InvalidParameter", "The command is not supported for this OS.")
            script = "\n".join(body.get("script") or command.get("script", []))
            if v["os"] == "Linux":
                import subprocess
                try:
                    done = subprocess.run(["bash", "-c", script], cwd=args.dir, capture_output=True, text=True, timeout=20)
                    out, err = done.stdout, done.stderr
                except subprocess.TimeoutExpired:
                    out, err = "", "timed out"
                result = {"value": [{"code": "ProvisioningState/succeeded", "level": "Info", "displayStatus": "Provisioning succeeded",
                                     "message": f"Enable succeeded: \n[stdout]\n{out}\n[stderr]\n{err}"}]}
            else:
                params = " ".join(f"-{p['name']} {p['value']}" for p in body.get("parameters", []))
                result = {"value": [{"code": "ComponentStatus/StdOut/succeeded", "message": f"PS C:\\> {script} {params}".strip()},
                                    {"code": "ComponentStatus/StdErr/succeeded", "message": ""}]}
            v["running_command"] = True
            oid = operation(result, delay=3)
            ops[oid]["then"] = lambda: v.pop("running_command", None)
            log(vm_id(v["name"]), "Run Command on Virtual Machine", "Succeeded")
            return self.accepted(oid, location=True)
        if v and method in ("PATCH", "PUT") and rest == "":
            p = body.get("properties", {})
            if size := p.get("hardwareProfile", {}).get("vmSize"):
                if size not in [n for n, *_ in SIZES]:
                    return self.arm_error(400, "InvalidParameter", f"The VM size {size} is not available.")
                v["size"] = size
                if v["power"] == "running":
                    v.update(power="starting", next="running", until=time.time() + 4)
            if "bootDiagnostics" in p.get("diagnosticsProfile", {}):
                v["boot"] = bool(p["diagnosticsProfile"]["bootDiagnostics"].get("enabled"))
            if method == "PUT":
                if "resources" in body or "provisioningState" in p:
                    return self.arm_error(400, "InvalidParameter", "Read-only properties were sent.")
                storage = p.get("storageProfile", {})
                if v["power"] not in ("deallocated", "stopped") and storage.get("osDisk", {}).get("managedDisk", {}).get("id", "").lower() != v["os_disk"].lower():
                    return self.arm_error(409, "OperationNotAllowed", "The OS disk can only be swapped while the VM is stopped (deallocated).")
                new_os = storage.get("osDisk", {}).get("managedDisk", {}).get("id")
                if new_os and new_os.lower() != v["os_disk"].lower():
                    if new_os.lower() not in disks:
                        return self.arm_error(404, "NotFound", "No such disk: " + new_os)
                    disks[v["os_disk"].lower()]["owner"] = None
                    disks[new_os.lower()]["owner"] = v["name"]
                    v["os_disk"] = disks[new_os.lower()]["id"]
                data = [d.get("managedDisk", {}).get("id") for d in sorted(storage.get("dataDisks", []), key=lambda d: d.get("lun", 0))]
                if data and None not in data:
                    for d in v["data"]:
                        disks[d.lower()]["owner"] = None
                    v["data"] = [disks[d.lower()]["id"] for d in data]
                    for d in v["data"]:
                        disks[d.lower()]["owner"] = v["name"]
            log(vm_id(v["name"]), "Create or Update Virtual Machine", "Succeeded")
            return self.accepted(operation(), status=200, body=self.model(v))
        if v and method == "PUT" and (m := re.fullmatch(r"/extensions/([^/]+)", rest)):
            props = body.get("properties", {})
            secret = props.get("protectedSettings", {})
            error = None if v["power"] == "running" else "The VM is not running: its agent can't take the extension."
            if props.get("type") == "VMAccessAgent" and not error:
                if len(secret.get("Password", "")) < 12:
                    error = "VMAccess: the password does not meet the length requirement (12 characters)."
                v["users"][props.get("settings", {}).get("UserName")] = "password"
            elif props.get("type") == "VMAccessForLinux" and not error:
                if secret.get("reset_ssh"):
                    print("vmaccess: sshd reset", v["name"], flush=True)
                if secret.get("username"):
                    v["users"][secret["username"]] = "key" if secret.get("ssh_key") else "password"
            if not error:
                v.setdefault("extensions", {})[m.group(1)] = props.get("type")
                print("vmaccess:", v["name"], {k: ("***" if k in ("password", "Password") else val) for k, val in secret.items()}, flush=True)
            log(vm_id(v["name"]), "Create or Update Virtual Machine Extension", "Failed" if error else "Succeeded", message=json.dumps({"error": {"message": error}}) if error else "")
            return self.accepted(operation(error=error), status=201)
        if method == "PUT" and (m := re.fullmatch(r"/subscriptions/sub-1/resourcegroups/rg-demo/providers/microsoft\.compute/(snapshots|disks)/([^/]+)", path, re.IGNORECASE)):
            kind, name = m.group(1).lower(), urllib.parse.unquote(m.group(2))
            source = body.get("properties", {}).get("creationData", {}).get("sourceResourceId", "")
            if kind == "snapshots":
                d = disks.get(source.lower())
                if not d:
                    return self.arm_error(404, "NotFound", "No such disk: " + source)
                sid = f"{RG}/providers/Microsoft.Compute/snapshots/{name}"
                snapshots[sid.lower()] = {"id": sid, "name": name, "location": body.get("location"), "sku": body.get("sku"),
                                          "properties": {"creationData": {"createOption": "Copy", "sourceResourceId": d["id"]}, "diskSizeGB": d["size"],
                                                         "incremental": body.get("properties", {}).get("incremental", False),
                                                         "timeCreated": time.strftime("%Y-%m-%dT%H:%M:%S.0000000+00:00", time.gmtime())}}
                log(d["id"], "Create or Update Snapshot", "Succeeded")
            else:
                snap = snapshots.get(source.lower())
                if not snap:
                    return self.arm_error(404, "NotFound", "No such snapshot: " + source)
                add_disk(name, snap["properties"]["diskSizeGB"], (body.get("sku") or {}).get("name", "Premium_LRS"), None, snap["id"])
            return self.accepted(operation(), status=201)
        if method == "DELETE" and (snap := snapshots.get(path.lower())):
            del snapshots[path.lower()]
            log(snap["properties"]["creationData"]["sourceResourceId"], "Delete Snapshot", "Succeeded")
            return self.accepted(operation(), location=True, async_op=False)
        if method == "PUT" and re.fullmatch(r"/subscriptions/sub-1/resourcegroups/rg-demo/providers/microsoft\.devtestlab/schedules/[^/]+", path, re.IGNORECASE):
            if args.devtestlab_unregistered:
                return self.arm_error(409, "MissingSubscriptionRegistration", "The subscription is not registered to use namespace 'Microsoft.DevTestLab'.")
            p = body.get("properties", {})
            if not re.fullmatch(r"\d{4}", p.get("dailyRecurrence", {}).get("time", "")) or not p.get("timeZoneId"):
                return self.arm_error(400, "InvalidParameter", "A time as HHmm and a time zone are needed.")
            schedules[path.lower()] = {"id": path, "name": path.rsplit("/", 1)[1], "location": body.get("location"), "properties": p}
            log(p.get("targetResourceId", ""), "Add or modify Schedules", "Succeeded")
            return self.send_json(200, schedules[path.lower()])
        if method == "POST" and path == "/subscriptions/sub-1/providers/Microsoft.DevTestLab/register":
            args.devtestlab_unregistered = False
            return self.send_json(200, {"namespace": "Microsoft.DevTestLab", "registrationState": "Registering"})
        return None

    def do_PUT(self):
        self.write("PUT")

    def do_PATCH(self):
        self.write("PATCH")

    def do_DELETE(self):
        url = urllib.parse.urlsplit(self.path)
        if m := re.fullmatch(r"/api/tokens/([^/]+)", url.path):
            bastion_tokens.pop(urllib.parse.unquote(m.group(1)), None)
            self.send_response(204)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        self.write("DELETE")

    def write(self, method):
        url = urllib.parse.urlsplit(self.path)
        data = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        if not self.authorized():
            return
        if method != "DELETE" and self.headers.get("Content-Type") != "application/json":
            return self.send_json(415, {})
        try:
            body = json.loads(data or b"{}")
        except ValueError:
            return self.arm_error(400, "InvalidRequestContent", "The request content was invalid JSON.")
        with lock:
            tick()
            if self.write_more(method, url, body) is None:
                self.arm_error(404, "NotFound", "No such resource: " + url.path)

    def tokens_for_bastion(self, form):
        if access.get(form.get("aztoken", ""), (0, ""))[0] < time.time():
            return self.send_json(401, {"message": "The Azure token is not valid."})
        if not form.get("resourceId", "").lower().startswith("/subscriptions/sub-1/") or form.get("protocol") != "tcptunnel":
            return self.send_json(400, {"message": "Bad request."})
        v, _ = find_vm(form["resourceId"])
        if not v or v["power"] != "running":
            return self.send_json(404, {"message": "The VM is not running."})
        token = secrets.token_urlsafe(16)
        bastion_tokens[token] = int(form.get("workloadHostPort", 0))
        print("bastion: token for", v["name"], form.get("workloadHostPort"), "node", self.headers.get("X-Node-Id"), flush=True)
        return self.send_json(200, {"authToken": token, "nodeId": self.headers.get("X-Node-Id") or "node-1", "websocketToken": token})

    def tunnel(self, token, q):
        """As Bastion's webtunnelv2: the websocket's binary messages carry one TCP connection to the VM's port."""
        port = bastion_tokens.get(token)
        target = {22: args.bastion_ssh, 3389: args.bastion_rdp}.get(port)
        if not target or q.get("X-Node-Id") != "node-1":
            return self.send_json(403, {"message": "Bad tunnel token."})
        import socket
        host, tport = target.rsplit(":", 1)
        try:
            remote = socket.create_connection((host, int(tport)), timeout=5)
        except OSError as e:
            return self.send_json(502, {"message": str(e)})
        accept = base64.b64encode(hashlib.sha1((self.headers["Sec-WebSocket-Key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest())
        self.send_response(101)
        self.send_header("Upgrade", "websocket")
        self.send_header("Connection", "Upgrade")
        self.send_header("Sec-WebSocket-Accept", accept.decode())
        self.end_headers()
        self.wfile.flush()
        self.close_connection = True
        client, buf = self.connection, b""
        print("bastion: tunnel open to", target, flush=True)
        try:
            while True:
                readable = select.select([client, remote], [], [], 1)[0]
                if remote in readable:
                    out = remote.recv(65536)
                    if not out:
                        return client.sendall(ws_frame(8, struct.pack(">H", 1000)))
                    client.sendall(ws_frame(2, out))
                if client in readable:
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
                            remote.sendall(payload)
        except OSError:
            pass
        finally:
            remote.close()
            print("bastion: tunnel closed", flush=True)

    def authorized(self):
        token = self.headers.get("Authorization", "").removeprefix("Bearer ")
        if access.get(token, (0, ""))[0] < time.time():
            self.arm_error(401, "ExpiredAuthenticationToken", "The access token expired.")
            return False
        return True

    def do_POST(self):
        url = urllib.parse.urlsplit(self.path)
        body = self.rfile.read(int(self.headers.get("Content-Length", 0))).decode()
        form = dict(urllib.parse.parse_qsl(body))
        if re.fullmatch(r"/[^/]+/oauth2/v2\.0/token", url.path):
            with lock:
                if form.get("grant_type") == "authorization_code":
                    challenge, redirect = codes.pop(form.get("code"), (None, None))
                    if challenge != b64url(hashlib.sha256(form.get("code_verifier", "").encode()).digest()) or redirect != form.get("redirect_uri"):
                        return self.send_json(400, {"error": "invalid_grant", "error_description": "AADSTS70008: Bad code or verifier.\r\nTrace ID: 1"})
                    return self.send_json(200, self.tokens(form.get("scope", "")))
                if form.get("grant_type") == "refresh_token" and form.get("refresh_token") in refresh:
                    refresh.discard(form["refresh_token"])
                    return self.send_json(200, self.tokens(form.get("scope", "")))
            return self.send_json(400, {"error": "invalid_grant", "error_description": "AADSTS700082: The refresh token has expired.\r\nTrace ID: 2"})
        if url.path == "/api/tokens":
            with lock:
                return self.tokens_for_bastion(form)
        if not self.authorized():
            return
        if self.headers.get("Content-Length") is None:
            return self.arm_error(411, "LengthRequired", "Content-Length is required.")
        if m := re.fullmatch(r"/subscriptions/sub-1/resourcegroups/rg-demo/providers/microsoft\.compute/virtualmachines/([^/]+)"
                             r"/providers/Microsoft\.SerialConsole/serialPorts/0/connect", url.path, re.IGNORECASE):
            if m.group(1) not in vms:
                return self.arm_error(404, "NotFound", "No such VM.")
            if self.headers.get("Content-Type") != "application/json":  # as the real one
                return self.send_json(415, {})
            return self.send_json(200, {"connectionString": f"ws://127.0.0.1:{args.port}/serial/{m.group(1)}/client"})
        if self.headers.get("Content-Type") != "application/json":
            return self.send_json(415, {})
        with lock:
            tick()
            if self.write_more("POST", url, json.loads(body or "{}")) is not None:
                return
        m = re.fullmatch(r"/subscriptions/sub-1/resourcegroups/rg-demo/providers/microsoft\.compute/virtualmachines/([^/]+)/(start|restart|deallocate|poweroff)",
                         url.path, re.IGNORECASE)
        with lock:
            tick()
            v = vms.get(m.group(1)) if m else None
            if not v:
                return self.arm_error(404, "NotFound", "No such VM.")
            action = m.group(2).lower()
            if action == "start" and v["power"] in ("deallocated", "stopped"):
                v.update(power="starting", next="running", until=time.time() + 4)
            elif action == "deallocate" and v["power"] != "deallocated":
                v.update(power="deallocating", next="deallocated", until=time.time() + 4)
            elif action == "poweroff" and v["power"] == "running":
                v.update(power="stopping", next="stopped", until=time.time() + 4)
            elif action == "restart" and v["power"] == "running":
                pass
            else:
                return self.arm_error(409, "OperationNotAllowed", f"Cannot {action} a VM that is {v['power']}.")
            log(vm_id(v["name"]), {"start": "Start Virtual Machine", "deallocate": "Deallocate Virtual Machine", "poweroff": "Power Off Virtual Machine",
                                   "restart": "Restart Virtual Machine"}[action], "Succeeded")
        self.send_json(202, {}, [("Azure-AsyncOperation", "http://127.0.0.1/op"), ("Retry-After", "4")])

    def serial(self, name):
        """As the serial console's websocket: a first message, the token as the answer, then the port's text both ways."""
        accept = base64.b64encode(hashlib.sha1((self.headers["Sec-WebSocket-Key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest())
        self.send_response(101)
        self.send_header("Upgrade", "websocket")
        self.send_header("Connection", "Upgrade")
        self.send_header("Sec-WebSocket-Accept", accept.decode())
        self.end_headers()
        self.wfile.flush()
        self.close_connection = True  # no HTTP after it
        client, buf, pid, fd = self.connection, b"", 0, -1
        v = vms.get(name)
        if not v or v["power"] not in ("running", "starting"):
            print("serial: not running", name, flush=True)
            return client.sendall(ws_frame(8, struct.pack(">H", 1011) + b"The VM is not running."))
        client.sendall(ws_frame(1, b'{"status":"connected"}'))
        try:
            while True:
                readable = select.select([client] + ([fd] if fd >= 0 else []), [], [], 0.5)[0]
                if fd in readable:
                    try:
                        out = os.read(fd, 65536)
                    except OSError:
                        out = b""
                    if not out:
                        return client.sendall(ws_frame(8, struct.pack(">H", 1000)))
                    try:  # text frames when they can be, as the real one may
                        out.decode()
                        client.sendall(ws_frame(1, out))
                    except UnicodeDecodeError:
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
                    if op not in (0, 1, 2):
                        continue
                    if pid == 0:
                        expiry, scope = access.get(payload.decode(errors="replace"), (0, ""))
                        if expiry < time.time() or "https://management.core.windows.net/" not in scope:  # as the real one: the CLI's audience only
                            print("serial: token refused", scope, flush=True)
                            return client.sendall(ws_frame(8, struct.pack(">H", 1008) + b"Connection not trusted"))
                        print("serial: token accepted", name, flush=True)
                        pid, fd = pty.fork()
                        if pid == 0:
                            os.chdir(args.dir)
                            os.execvpe(sys.executable, [sys.executable, "-I", "-c", LOGIN, name],
                                       dict(os.environ, TERM="xterm-256color", PS1=f"azureuser@{name}:\\w$ "))
                    else:
                        os.write(fd, payload)
        except OSError:
            pass
        finally:
            if pid:
                os.kill(pid, signal.SIGHUP)
                os.waitpid(pid, 0)
                os.close(fd)
            print("serial: closed", name, flush=True)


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


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("--port", type=int, default=18443)
    p.add_argument("--linux-ip", default="127.0.0.1")
    p.add_argument("--linux-admin", default="azureuser")
    p.add_argument("--windows-ip", default="127.0.0.1")
    p.add_argument("--expire", type=int, default=3599)
    p.add_argument("--deny", action="store_true")
    p.add_argument("--serial-disabled", action="store_true")
    p.add_argument("--dir", default=None, help="where the serial console's shell starts (a new temporary folder)")
    p.add_argument("--bastion-ssh", default=None, help="host:port the Bastion's tunnels to port 22 go to")
    p.add_argument("--bastion-rdp", default=None, help="host:port the Bastion's tunnels to port 3389 go to")
    p.add_argument("--devtestlab-unregistered", action="store_true", help="auto-shutdown needs Microsoft.DevTestLab registered first")
    args = p.parse_args()
    args.dir = args.dir or tempfile.mkdtemp(prefix="azure-mock-")
    for v in (vm("web-linux", "Linux", args.linux_admin, "running", "10.0.0.4", args.linux_ip),
              vm("win-app", "Windows", "portaladmin", "deallocated", "10.0.0.5", args.windows_ip, boot=False),
              vm("db-private", "Linux", "azureuser", "stopped", "10.0.0.6", None)):
        vms[v["name"]] = v
    http.server.ThreadingHTTPServer(("127.0.0.1", args.port), Handler).serve_forever()
