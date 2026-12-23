#!/usr/bin/env python3
"""Command line client for OpenFreqSensor 2 (Python 3 standard library only).

  ofs.py [--host H] log [-f]          system log (token)
  ofs.py system                       runtime state (token)
  ofs.py live [-f]                    current frequency
  ofs.py events                       alarm events
  ofs.py coredump [-o FILE]           download the crash dump (password)
  ofs.py ota firmware.bin             firmware update (password)

Host: --host or OFS_HOST. Token: OFS_TOKEN or ~/.config/ofs/token (create it in
the web interface). Password for session commands: OFS_PASSWORD or prompt.
"""
import argparse
import getpass
import hashlib
import http.client
import json
import os
import sys
import time
from datetime import datetime

TIMEOUT = 10


class ApiError(Exception):
    pass


class Device:
    def __init__(self, host, token=None):
        self.host = host
        self.token = token
        self.cookie = None
        self.csrf = None
        self.password = None

    # -- transport
    def _conn(self, timeout=TIMEOUT):
        host, _, port = self.host.partition(":")
        return http.client.HTTPConnection(host, int(port) if port else 80, timeout=timeout)

    def request(self, method, path, body=None, headers=None, timeout=TIMEOUT, raw=False):
        h = dict(headers or {})
        if self.cookie:
            h["Cookie"] = self.cookie
        elif self.token:
            h["Authorization"] = "Bearer " + self.token
        if self.csrf and method != "GET":
            h["X-CSRF"] = self.csrf
        if isinstance(body, (dict, list)):
            body = json.dumps(body).encode()
            h["Content-Type"] = "application/json"
        c = self._conn(timeout)
        try:
            c.request(method, path, body=body, headers=h)
            r = c.getresponse()
            data = r.read()
            for k, v in r.getheaders():
                if k.lower() == "set-cookie" and v.startswith("ofs=") and not v.startswith("ofs=;"):
                    self.cookie = v.split(";")[0]
            if r.status >= 400:
                try:
                    e = json.loads(data)
                    msg = e.get("msg") or e.get("error")
                    if e.get("retryS"):
                        msg += " (noch %s s)" % e["retryS"]
                    raise ApiError("%s: %s (%s)" % (r.status, msg, e.get("error")))
                except ValueError:
                    raise ApiError("HTTP %s" % r.status)
            return data if raw else (json.loads(data) if data else {})
        except (OSError, http.client.HTTPException) as e:
            raise ApiError("Keine Verbindung zu %s: %s" % (self.host, e))
        finally:
            c.close()

    def get(self, path, **kw):
        return self.request("GET", path, **kw)

    # -- session
    def login(self):
        if self.password is None:
            self.password = os.environ.get("OFS_PASSWORD") or getpass.getpass("Passwort: ")
        self.cookie = None
        self.csrf = None
        r = self.request("POST", "/api/login", {"password": self.password})
        self.csrf = r["csrf"]
        if r.get("mustChange"):
            raise ApiError("Noch das Initialpasswort aktiv: bitte zuerst im Web-Interface ein eigenes Passwort setzen")
        return r


def load_token(args):
    t = os.environ.get("OFS_TOKEN")
    if not t:
        p = os.path.expanduser("~/.config/ofs/token")
        if os.path.exists(p):
            with open(p) as f:
                t = f.read().strip()
    return t or None


def stamp(up, epoch0):
    if epoch0:
        return datetime.fromtimestamp(epoch0 + up).strftime("%Y-%m-%d %H:%M:%S")
    return "up %02d:%02d:%02d" % (up // 3600, up // 60 % 60, up % 60)


def need_token(dev):
    if not dev.token:
        raise ApiError("Kein Token: OFS_TOKEN setzen oder ~/.config/ofs/token anlegen (im Web-Interface erzeugen)")


# -- commands
def cmd_log(dev, args):
    need_token(dev)
    since = 0
    while True:
        r = dev.get("/api/log?since=%d" % since)
        lines = r["lines"]
        if lines and lines[0]["n"] > since and since:
            print("-- %d Zeilen verloren --" % (lines[0]["n"] - since))
        for l in lines:
            print("%5d b%-3d %8ss %-5s %-7s %s" % (l["n"], l["boot"], l["up"], l["lvl"], l["tag"], l["msg"]))
        sys.stdout.flush()
        since = r["next"]
        if not lines:
            if not args.f:
                return
            time.sleep(1)


def cmd_system(dev, args):
    need_token(dev)
    s = dev.get("/api/system")
    print("%s  fw %s  build %s  sdk %s" % (s["name"], s["fw"], s["build"], s["sdk"]))
    print("Laufzeit %ss  Boot #%s  Reset: %s%s" % (s["up"], s["boot"], s["reset"], " (ABSTURZ)" if s["crash"] else ""))
    print("Partition %s  otaPending=%s  coredump=%s" % (s["partition"], s["otaPending"], s["coredump"]))
    h = s["heap"]
    print("Heap frei %d  min %d  groesster Block %d" % (h["free"], h["min"], h["block"]))
    for t in s["tasks"]:
        print("  Task %-8s Stack frei min %5d  Herzschlag vor %d ms" % (t["name"], t["stackMin"], t["beatMs"]))
    for k in ("measure", "net", "mqtt", "mesh", "ui"):
        print("%-8s %s" % (k, json.dumps(s[k], ensure_ascii=False)))


def cmd_live(dev, args):
    since, boot = 0, None
    while True:
        r = dev.get("/api/live?since=%d" % since)
        if boot is not None and r["boot"] != boot:
            print("-- Neustart erkannt --")
            since = 0
        boot = r["boot"]
        since = r["seq"]
        f = "%.4f Hz" % r["f"] if r["valid"] else "kein Signal"
        n = r["net"]
        print("%s  %-11s rocof %s  amp %.0f  alarm %s  unquittiert %d  net %s %s rssi %s  mqtt %s" % (
            stamp(r["up"], r["epoch0"]), f, "%+.4f" % r["rocof"] if r["valid"] else "-", r["amp"],
            r["alarm"]["sev"] if r["alarm"] else "-", r["unacked"], n["state"], n["ip"], n["rssi"],
            "up" if r["mqtt"]["up"] else "down"))
        sys.stdout.flush()
        if not args.f:
            return
        time.sleep(1)


def cmd_events(dev, args):
    r = dev.get("/api/events?limit=32")
    print("%d Ereignisse gesamt" % r["total"])
    for e in r["events"]:
        hz = "kein Signal" if e["peakHz"] is None else "%.3f Hz" % e["peakHz"]
        print("#%-4d %s  %-9s %-5s %5ds  %s  rocof %+.3f  %s%s" % (
            e["id"], stamp(e["startUp"], r["epoch0"]), e["type"], e["sev"], e["durS"], hz, e["peakRocof"],
            "AKTIV " if e["active"] else "", "quittiert" if e["acked"] else "offen"))


def cmd_coredump(dev, args):
    dev.login()
    data = dev.get("/api/coredump", raw=True)
    out = args.o or "coredump.bin"
    with open(out, "wb") as f:
        f.write(data)
    print("%d Bytes -> %s" % (len(data), out))
    print("Auswerten: espcoredump.py info_corefile -t raw -c %s <firmware.elf>" % out)


class Progress:
    def __init__(self, path):
        self.f = open(path, "rb")
        self.size = os.fstat(self.f.fileno()).st_size
        self.sent = 0
        self.t0 = time.time()

    def read(self, n=-1):
        b = self.f.read(n)
        self.sent += len(b)
        sys.stderr.write("\r%3d %%  %d / %d Bytes" % (100 * self.sent // self.size, self.sent, self.size))
        sys.stderr.flush()
        return b


def cmd_ota(dev, args):
    path = args.firmware
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 1024 or data[0] != 0xE9:
        raise ApiError("%s ist keine ESP32-Firmware (.bin der App, nicht bootloader/partitions)" % path)
    digest = hashlib.sha256(data).hexdigest()
    del data
    dev.login()
    before = dev.get("/api/session")
    print("Aktuell: %s, lade %s (sha256 %s...)" % (before["fw"], path, digest[:12]))
    body = Progress(path)
    try:
        r = dev.request("POST", "/api/ota", body, {"Content-Length": str(body.size), "X-SHA256": digest}, timeout=60)
        if not r.get("ok"):
            raise ApiError("Gerät hat das Update nicht angenommen")
    finally:
        sys.stderr.write("\n")
    print("Upload ok, Gerät startet neu ...")
    time.sleep(3)
    deadline = time.time() + 120
    while time.time() < deadline:
        try:
            dev.cookie = None
            dev.csrf = None
            dev.login()
            s = dev.get("/api/system")
            print("Gerät ist zurück: fw %s  Partition %s  otaPending=%s" % (s["fw"], s["partition"], s["otaPending"]))
            if s["otaPending"]:
                print("Die neue Firmware ist noch nicht bestätigt; sie wird nach der Prüfphase automatisch bestätigt.")
            return
        except ApiError as e:
            if "Passwort" in str(e) or "Initial" in str(e) or str(e).startswith("401") or str(e).startswith("429"):
                raise
            time.sleep(2)
    raise ApiError("Gerät meldet sich nach 120 s nicht zurück")


def main():
    ap = argparse.ArgumentParser(description="OpenFreqSensor 2 Kommandozeile")
    ap.add_argument("--host", default=os.environ.get("OFS_HOST"), help="Adresse (oder OFS_HOST)")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("log"); p.add_argument("-f", action="store_true", help="fortlaufend"); p.set_defaults(fn=cmd_log)
    p = sub.add_parser("system"); p.set_defaults(fn=cmd_system)
    p = sub.add_parser("live"); p.add_argument("-f", action="store_true", help="fortlaufend"); p.set_defaults(fn=cmd_live)
    p = sub.add_parser("events"); p.set_defaults(fn=cmd_events)
    p = sub.add_parser("coredump"); p.add_argument("-o", metavar="FILE"); p.set_defaults(fn=cmd_coredump)
    p = sub.add_parser("ota"); p.add_argument("firmware"); p.set_defaults(fn=cmd_ota)
    args = ap.parse_args()
    if not args.host:
        ap.error("Host fehlt: --host oder OFS_HOST")
    dev = Device(args.host, load_token(args))
    try:
        args.fn(dev, args)
    except ApiError as e:
        print("Fehler: %s" % e, file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130
    return 0


if __name__ == "__main__":
    sys.exit(main())
