#!/usr/bin/env python3
"""Mock of the OpenFreqSensor HTTP API (docs/API.md) with simulated data.

Standard library only.  Start:  python3 web/mock_server.py [--scenario normal] [--port 8088]
Password: "testpasswort" (scenario "fresh": initial password "anfangspw1234", mustChange).
"""
import argparse, bisect, hashlib, json, math, os, random, secrets, struct, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

HERE = os.path.dirname(os.path.abspath(__file__))
TIERS = [(1, 1800, 6), (10, 1080, 8), (120, 1536, 8)]
SEV_ORDER = {"alert": 1, "l1": 2, "l2": 3}

# ---- Settings: (type, min, max, options, secret, default) --------------------------------
SEV = ["none", "alert", "l1", "l2"]
FIELDS = {
    "dev.name": ("s", 1, 32, None, False, "FreqSensor"), "dev.tz": ("s", 1, 48, None, False, "CET-1CEST,M3.5.0,M10.5.0/3"),
    "dev.ntp": ("s", 1, 64, None, False, "pool.ntp.org"), "web.publicLive": ("b", 0, 1, None, False, True),
    "wifi.ssid": ("s", 0, 32, None, False, ""), "wifi.pass": ("s", 0, 63, None, True, ""),
    "ap.mode": ("e", 0, 1, ["auto", "manual"], False, "auto"), "ap.delayS": ("i", 30, 900, None, False, 120),
    "ap.pass": ("s", 8, 63, None, True, "apPasswort42"),
    "mqtt.on": ("b", 0, 1, None, False, False), "mqtt.tls": ("e", 0, 2, ["off", "verify", "insecure"], False, "off"),
    "mqtt.host": ("s", 0, 64, None, False, ""), "mqtt.port": ("i", 1, 65535, None, False, 1883),
    "mqtt.user": ("s", 0, 64, None, False, ""), "mqtt.pass": ("s", 0, 64, None, True, ""),
    "mqtt.topic": ("s", 0, 96, None, False, "netz/frequenz"), "mqtt.sensorId": ("s", 0, 64, None, False, "sensor1"),
    "mqtt.intervalMs": ("i", 100, 60000, None, False, 1000),
    "lim.std": ("f", .01, 1, None, False, .05), "lim.alert": ("f", .02, 2, None, False, .2), "lim.l1": ("f", .05, 3, None, False, .8),
    "lim.l2": ("f", .1, 4.5, None, False, 2.5), "lim.rocof": ("f", .05, 5, None, False, .5), "lim.hyst": ("f", 0, .1, None, False, .01),
    "lim.holdMs": ("i", 0, 10000, None, False, 500), "sig.minAmp": ("f", 5, 2000, None, False, 100), "sig.adcPpm": ("f", -500, 500, None, False, 0),
    "meas.rateHz": ("e", 0, 4, ["1", "2", "4", "5", "10"], False, "4"),
    "ack.afterMin": ("i", 0, 1440, None, False, 0),
    "buz.on": ("b", 0, 1, None, False, True), "buz.maxS": ("i", 5, 600, None, False, 60), "buz.minSev": ("e", 1, 3, SEV, False, "l1"),
    "lcd.ascii": ("b", 0, 1, None, False, False),
    "mesh.on": ("b", 0, 1, None, False, False), "mesh.addr": ("s", 0, 17, None, False, ""), "mesh.addrType": ("e", 0, 1, ["public", "random"], False, "public"),
    "mesh.pin": ("i", 0, 999999, None, True, 0), "mesh.target": ("e", 0, 1, ["channel", "contact"], False, "channel"),
    "mesh.channel": ("i", 0, 39, None, False, 0), "mesh.contact": ("s", 0, 64, None, False, ""), "mesh.minSev": ("e", 1, 3, SEV, False, "l1"),
    "mesh.gapS": ("i", 5, 3600, None, False, 300), "mesh.clear": ("b", 0, 1, None, False, True),
    "mesh.node": ("s", 0, 32, None, False, ""), "mesh.chName": ("s", 0, 31, None, False, ""),
    "mesh.query": ("b", 0, 1, None, False, False),
    "push.token": ("s", 0, 30, None, True, ""),
}
for _n in "123":
    FIELDS.update({
        "push%s.on" % _n: ("b", 0, 1, None, False, False), "push%s.name" % _n: ("s", 0, 24, None, False, ""),
        "push%s.user" % _n: ("s", 0, 30, None, True, ""), "push%s.device" % _n: ("s", 0, 64, None, False, ""),
        "push%s.minSev" % _n: ("e", 1, 3, SEV, False, "l1"), "push%s.prio" % _n: ("e", 0, 2, ["normal", "high", "emergency"], False, "high"),
        "push%s.clear" % _n: ("b", 0, 1, None, False, True), "push%s.gapS" % _n: ("i", 5, 43200, None, False, 300), "push%s.updates" % _n: ("b", 0, 1, None, False, True)})
PUSH = [{"sent": 0, "failed": 0, "lastOkUp": 0, "lastError": ""} for _ in range(3)]
NETS = [("HomeNet", -48, 6, False), ("Guest", -63, 1, False), ("FRITZ!Box 7590 GH", -71, 11, False), ("Neighbour 2.4", -82, 3, False), ("Offenes Café", -77, 9, True)]
DELAY, ONE = 0, threading.Lock()
MESH_NODES = [("MeshCore-Alpha", "aa:bb:cc:11:22:33", "public", -58), ("MeshCore-Attic", "de:ad:be:ef:00:42", "random", -74)]


def smooth(t, period, seed):
    """Smooth random curve between -1 and 1 that changes about once per period."""
    x = t / period
    i = math.floor(x)
    f = x - i
    a, b = ((math.sin((k * 12.9898 + seed * 78.233) % 6283.1853) * 43758.5453) % 1 * 2 - 1 for k in (i, i + 1))
    return a + (b - a) * f * f * (3 - 2 * f)


class Fail(Exception):
    def __init__(self, status, code, msg="", field=None, **extra):
        self.status, self.body = status, {"error": code, "msg": msg}
        if field:
            self.body["field"] = field
        self.body.update(extra)


def fmt(n):
    return ("%g" % n)


def check_field(k, v):
    t, lo, hi, opts, secret, _ = FIELDS[k]
    if t == "s":
        if not isinstance(v, str):
            raise Fail(400, "invalid", "Wrong data type", k)
        n = len(v.encode())
        if n < lo or n > hi:
            raise Fail(400, "invalid", "Must be %s to %s characters long" % (fmt(lo), fmt(hi)), k)
        if any(ord(c) < 32 or ord(c) == 127 for c in v):
            raise Fail(400, "invalid", "Contains invalid control characters", k)
    elif t == "b":
        if not isinstance(v, bool):
            raise Fail(400, "invalid", "Wrong data type", k)
    elif t == "e":
        if not isinstance(v, str):
            raise Fail(400, "invalid", "Wrong data type", k)
        if v not in opts or not (lo <= opts.index(v) <= hi):
            raise Fail(400, "invalid", "Invalid choice", k)
    else:
        if isinstance(v, bool) or not isinstance(v, (int, float)) or (t == "i" and not isinstance(v, int)):
            raise Fail(400, "invalid", "Wrong data type", k)
        if not lo <= v <= hi:
            raise Fail(400, "invalid", "Must be between %s and %s" % (fmt(lo), fmt(hi)), k)


def validate(c):
    def bad(k, m):
        raise Fail(400, "invalid", m, k)
    if not c["lim.std"] < c["lim.alert"]:
        bad("lim.alert", "Must be greater than the normal range")
    if not c["lim.alert"] < c["lim.l1"]:
        bad("lim.l1", "Must be greater than the alert limit")
    if not c["lim.l1"] < c["lim.l2"]:
        bad("lim.l2", "Must be greater than level 1")
    gap = min(c["lim.alert"] - c["lim.std"], c["lim.l1"] - c["lim.alert"], c["lim.l2"] - c["lim.l1"])
    if c["lim.hyst"] >= gap or c["lim.hyst"] >= c["lim.alert"]:
        bad("lim.hyst", "Must be smaller than the distance between the limits")
    if 0 < len(c["wifi.pass"]) < 8:
        bad("wifi.pass", "WiFi password needs at least 8 characters")
    if c["mqtt.on"]:
        if not c["mqtt.host"]:
            bad("mqtt.host", "Server missing")
        if not c["mqtt.topic"]:
            bad("mqtt.topic", "Topic missing")
    if "+" in c["mqtt.topic"] or "#" in c["mqtt.topic"] or c["mqtt.topic"].startswith("$"):
        bad("mqtt.topic", "Must not contain +, # or a leading $")
    if c["mqtt.pass"] and not c["mqtt.user"]:
        bad("mqtt.user", "User name for the password missing")
    a = c["mesh.addr"]
    if a:
        import re
        if not re.fullmatch(r"([0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}", a):
            bad("mesh.addr", "Format: aa:bb:cc:dd:ee:ff")
    ct = c["mesh.contact"]
    if len(ct.encode()) > 31 and (len(ct) % 2 or any(ch not in "0123456789abcdefABCDEF" for ch in ct)):
        bad("mesh.contact", "Name (at most 31 characters) or public key as hex")
    if c["mqtt.on"] and c["mqtt.tls"] != "off" and c["mesh.on"]:
        bad("mqtt.tls", "TLS and MeshCore cannot be used together (memory)")
    if c["mesh.on"]:
        if c["mesh.target"] == "contact" and not ct:
            bad("mesh.contact", "Contact missing")
    for n in "123":
        if c["push%s.on" % n] and not c["push%s.user" % n]:
            bad("push%s.user" % n, "User key missing")
        if c["push%s.on" % n] and not c["push.token"]:
            bad("push.token", "Application token missing")


# ---- Simulation ----------------------------------------------------------------------------------
class Sim:
    def __init__(self, scenario):
        self.sc = scenario
        self.lock = threading.RLock()
        self.cfg = {k: v[5] for k, v in FIELDS.items()}
        self.password = "anfangspw1234" if scenario == "fresh" else "testpasswort"
        self.must_change = scenario == "fresh"
        self.sessions = {}
        self.fails = 0
        self.locked_until = 0
        self.token = None
        self.boot = random.randrange(1, 65536)
        self.first_boot = True
        self.fw = "2.0.0-mock"
        self.ota_pending = False
        self.down_until = 0
        self.acked = set()
        self.coredump = scenario == "alarm"
        self.scan = {"state": "idle", "at": 0}
        self.mscan = {"state": "idle", "at": 0}
        self.join = {"state": "none", "at": 0, "ssid": "", "ok": False}
        self.ap_on = scenario in ("fresh",)
        self.ap_pw = "apPasswort42"
        self.wifi_ok = scenario != "fresh"
        if scenario != "fresh":
            self.cfg["wifi.ssid"] = "HomeNet"
            self.cfg["wifi.pass"] = "wlanpasswort1"
        if scenario == "fresh":
            self.cfg["dev.name"] = "FreqSensor-4F2A"
        self.logs = []
        self.lognum = 0
        self.reset_time(86412 if scenario not in ("fresh",) else 95)
        self.rng = random.Random(7)
        for i in range(60):
            self.log("I", "boot", "Start message %d" % i)
        threading.Thread(target=self._logger, daemon=True).start()

    # time
    def reset_time(self, up0):
        self.t0 = time.time() - up0
        self.build_world()

    def up(self):
        return time.time() - self.t0

    def epoch0(self):
        return 0 if self.sc == "nosync" else int(self.t0)

    def build_world(self):
        r = random.Random(11 + self.boot)
        up = self.up()
        ex, t = [], 900.0
        while t < up + 200000:
            peak = r.choice([.08, .12, .25, .4, .9, 1.4, 3.0, .15, .3])
            d = r.choice([40, 90, 150, 240]) if peak < 3 else 120
            ex.append([t, d, peak, r.choice([-1, 1]), "deviation"])
            t += d + r.uniform(700, 3000)
        if self.sc == "alarm":
            ex = [e for e in ex if e[0] + e[1] < up - 400 or e[0] > up + 50]
            ex.append([up - 40, 300, 1.0, -1, "deviation"])
            ex.sort()
        self.ex = ex
        self.ex_starts = [e[0] for e in ex]
        win, t = [], 3000.0  # (start, end, kind)  1=no signal 2=no measurement
        while t < up + 200000:
            d = r.uniform(20, 90)
            win.append((t, t + d, 1))
            t += d + r.uniform(4000, 9000)
        k = 0
        while 5000 + 10800 * k < up + 200000:
            win.append((5000 + 10800 * k, 5075 + 10800 * k, 2))
            k += 1
        if self.sc == "nosignal":
            win.append((up - 400, 1e12, 1))
        win.sort()
        self.win = win
        self.win_starts = [w[0] for w in win]
        evs = []
        for e in ex:
            if e[2] >= self.cfg["lim.alert"]:
                sev = "l2" if e[2] >= self.cfg["lim.l2"] else "l1" if e[2] >= self.cfg["lim.l1"] else "alert"
                evs.append({"startUp": int(e[0]), "dur": e[1], "type": "deviation", "sev": sev, "peakHz": round(50 + e[3] * e[2], 3), "peakRocof": round(e[3] * e[2] / e[1] * 3, 3)})
        for w in win:
            if w[2] == 1 and w[1] - w[0] >= 20:
                evs.append({"startUp": int(w[0]), "dur": min(w[1] - w[0], 1e9), "type": "signal", "sev": "alert", "peakHz": None, "peakRocof": 0})
        evs.sort(key=lambda e: e["startUp"])
        for i, e in enumerate(evs):
            e["id"] = i + 1
        self.evs = evs
        self.acked = set(e["id"] for e in evs if e["startUp"] + e["dur"] < up - 200 and e["id"] % 3) if self.sc != "fresh" else set()
        if self.sc == "fresh":
            self.evs = []

    # Modell
    def kind(self, t):
        i = bisect.bisect_right(self.win_starts, t) - 1
        if i >= 0 and t < self.win[i][1]:
            return self.win[i][2]
        if i > 0 and t < self.win[i - 1][1]:
            return self.win[i - 1][2]
        return 0

    def dev(self, t):
        # like the real grid: slow drift, faster fluctuation, a little noise
        v = .024 * smooth(t, 900, 1) + .016 * smooth(t, 190, 2) + .008 * smooth(t, 41, 3) + .003 * smooth(t, 9, 4) + .0006 * smooth(t, .2, 5)
        i = bisect.bisect_right(self.ex_starts, t) - 1
        if i >= 0:
            s, d, p, sg, _ = self.ex[i]
            if t < s + d:
                v += sg * p * math.sin(math.pi * (t - s) / d) ** 2
        return v

    def live_active(self):
        up = self.up()
        act = [e for e in self.evs if e["startUp"] <= up < e["startUp"] + e["dur"]]
        return act

    def event_obj(self, e):
        up = self.up()
        active = e["startUp"] <= up < e["startUp"] + e["dur"]
        return {"id": e["id"], "type": e["type"], "sev": e["sev"], "startUp": e["startUp"], "durS": int((up if active else e["startUp"] + e["dur"]) - e["startUp"]),
                "peakHz": e["peakHz"], "peakRocof": e["peakRocof"], "active": active, "acked": e["id"] in self.acked}

    def record(self, tier, idx):
        step = TIERS[tier][0]
        key = (self.boot, tier, idx)
        c = self.cache.get(key) if hasattr(self, "cache") else None
        if c is not None:
            return c
        if not hasattr(self, "cache") or len(self.cache) > 20000:
            self.cache = {}
        dt = [.25, 1, 2][tier]
        n = int(step / dt)
        devs, kinds, rf, prev = [], [0, 0, 0], 0.0, None
        for j in range(n):
            t = idx * step + j * dt + dt / 2
            k = self.kind(t)
            kinds[k] += 1
            if k == 0:
                d = self.dev(t)
                devs.append(d)
                if prev is not None:
                    rf = max(rf, abs(d - prev) / dt)
                prev = d
            else:
                prev = None
        if not devs:
            avg = -32768 if kinds[1] >= kinds[2] else -32767
            rec = (0, avg, 0, 0, 0)
        else:
            u = lambda x: max(-32760, min(32760, int(round(x / 0.0002))))
            cov = int(round(100 * len(devs) / n))
            rec = (u(min(devs)), u(sum(devs) / len(devs)), u(max(devs)), cov, min(255, int(round(rf / .02))))
        self.cache[key] = rec
        return rec

    def history(self, tier, frm):
        step, cap, rs = TIERS[tier]
        up = self.up()
        last = int(up // step) - 1
        first = max(0, last - cap + 1)
        start = max(first, int(math.ceil(frm / step)))
        idxs = range(start, last + 1) if start <= last else range(0)
        out = bytearray()
        for i in idxs:
            mn, av, mx, cov, rf = self.record(tier, i)
            out += struct.pack("<hhh", mn, av, mx) if rs == 6 else struct.pack("<hhhBB", mn, av, mx, cov, rf)
        hdr = struct.pack("<4sBBBBHHIIIII", b"OFH1", 1, tier, rs, 0, step, self.boot & 0xFFFF, len(idxs), start * step, self.epoch0(), int(up), 0)
        return bytes(hdr + out)

    # Log
    def log(self, lvl, tag, msg):
        with self.lock:
            self.lognum += 1
            self.logs.append({"n": self.lognum, "up": int(self.up()), "boot": self.boot, "lvl": lvl, "tag": tag, "msg": msg})
            del self.logs[:-300]

    def _logger(self):
        msgs = [("I", "net", "RSSI %d dBm"), ("D", "meas", "Block %d ok"), ("W", "mqtt", "Publishing delayed (%d ms)"), ("I", "heap", "Free %d KiB"), ("E", "i2c", "Timeout at address 0x27 (%d)")]
        while True:
            time.sleep(2.2)
            l, tag, m = random.choice(msgs)
            self.log(l, tag, m % random.randint(20, 200))

    # network
    def net(self):
        up = self.up()
        if self.sc == "fresh":
            return {"state": "unconfigured", "ssid": "", "ip": "", "rssi": 0, "ap": True, "apSsid": "FreqSensor-4F2A", "apClients": 1, "time": False}
        n = {"state": "online", "ssid": self.cfg["wifi.ssid"], "ip": "192.168.1.5", "rssi": -61 + int(4 * math.sin(up / 30)), "ap": self.ap_on, "apSsid": "FreqSensor-4F2A", "apClients": 0, "time": self.sc != "nosync"}
        if self.sc == "nosync":
            n["time"] = False
        return n


SIM = None


def pw_ok(p):
    return p == SIM.password


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "OFS-Mock"

    def log_message(self, *a):
        pass

    # --- Helfer
    def send(self, status, body, ctype="application/json", extra=None):
        if isinstance(body, (dict, list)):
            body = json.dumps(body, ensure_ascii=False, separators=(",", ":")).encode()
        elif isinstance(body, str):
            body = body.encode()
        self.send_response(status)
        self.send_header("Content-Type", ctype + ("; charset=utf-8" if ctype.startswith("text") or "json" in ctype else ""))
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def session(self):
        ck = self.headers.get("Cookie", "")
        for part in ck.split(";"):
            k, _, v = part.strip().partition("=")
            if k == "ofs" and v in SIM.sessions:
                return SIM.sessions[v]
        return None

    def need(self, level):
        s = self.session()
        if level == "public":
            if SIM.cfg["web.publicLive"] or s:
                return s
            raise Fail(401, "auth", "Login required")
        if level == "token":
            a = self.headers.get("Authorization", "")
            if s or (SIM.token and a == "Bearer " + SIM.token):
                return s
            raise Fail(401, "auth", "Login required")
        if not s:
            raise Fail(401, "auth", "Login required")
        if self.command != "GET":
            if self.headers.get("X-CSRF") != s["csrf"]:
                raise Fail(403, "csrf", "CSRF check failed")
            if SIM.must_change and not self.path.startswith(("/api/password", "/api/logout")):
                raise Fail(403, "must_change", "Please change the password first")
        return s

    def body_json(self):
        n = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(n) if n else b""
        if not raw:
            return {}
        try:
            v = json.loads(raw)
        except ValueError:
            raise Fail(400, "invalid", "Invalid JSON")
        if not isinstance(v, dict):
            raise Fail(400, "invalid", "Object expected")
        return v

    def handle_any(self):
        try:
            if SIM.down_until > time.time():
                self.close_connection = True
                self.connection.close()
                return
            if DELAY and self.path != "/":
                with ONE:
                    time.sleep(DELAY)   # the sensor answers one request at a time
            u = urlparse(self.path)
            q = {k: v[0] for k, v in parse_qs(u.query).items()}
            self.path_only = u.path
            if self.command != "GET":
                o = self.headers.get("Origin")
                if o and o.split("://", 1)[-1] != self.headers.get("Host"):
                    raise Fail(403, "csrf", "Invalid origin")
            if SIM.sc == "flaky" and u.path.startswith("/api/") and random.random() < .3:
                r = random.random()
                if r < .4:
                    self.close_connection = True
                    self.connection.close()
                    return
                if r < .6:
                    time.sleep(6)
                else:
                    raise Fail(503, "internal", "Device overloaded")
            self.route(u.path, q)
        except Fail as f:
            self.send(f.status, f.body)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as e:  # noqa
            import traceback
            traceback.print_exc()
            try:
                self.send(500, {"error": "internal", "msg": "Internal error: %s" % e})
            except Exception:
                pass

    do_GET = do_POST = do_PATCH = do_DELETE = handle_any

    # --- Routen
    def route(self, p, q):
        m = self.command
        S = SIM
        if m == "GET" and p in ("/", "/index.html"):
            with open(os.path.join(HERE, "index.html"), "rb") as f:
                return self.send(200, f.read(), "text/html", {"Content-Security-Policy": "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; connect-src 'self'; img-src 'self' data: blob:; base-uri 'none'; form-action 'none'"})
        if not p.startswith("/api/"):
            raise Fail(404, "not_found", "Not found")
        if m == "GET" and p == "/api/session":
            s = self.session()
            return self.send(200, {"name": S.cfg["dev.name"], "fw": S.fw, "auth": bool(s), "csrf": s["csrf"] if s else None, "mustChange": S.must_change if s else False, "publicLive": S.cfg["web.publicLive"]})
        if m == "POST" and p == "/api/login":
            b = self.body_json()
            if S.locked_until > time.time():
                raise Fail(429, "locked", "Too many failed attempts", retryS=int(S.locked_until - time.time()) + 1)
            if not isinstance(b.get("password"), str) or not pw_ok(b["password"]):
                S.fails += 1
                if S.fails >= 5:
                    S.fails = 0
                    S.locked_until = time.time() + 30
                time.sleep(.4)
                raise Fail(401, "auth", "Wrong password")
            S.fails = 0
            sid, csrf = secrets.token_hex(16), secrets.token_hex(12)
            S.sessions[sid] = {"csrf": csrf}
            return self.send(200, {"csrf": csrf, "mustChange": S.must_change}, extra={"Set-Cookie": "ofs=%s; Path=/; HttpOnly; SameSite=Strict" % sid})
        if m == "POST" and p == "/api/logout":
            s = self.need("session")
            for k, v in list(S.sessions.items()):
                if v is s:
                    del S.sessions[k]
            return self.send(200, {})
        if m == "POST" and p == "/api/password":
            s = self.need("session")
            b = self.body_json()
            if not pw_ok(b.get("old", "")):
                raise Fail(400, "invalid", "The current password is wrong", "old")
            n = b.get("new", "")
            if not isinstance(n, str) or not 10 <= len(n.encode()) <= 64:
                raise Fail(400, "invalid", "The new password must be 10 to 64 characters long", "new")
            S.password, S.must_change = n, False
            for k, v in list(S.sessions.items()):
                if v is not s:
                    del S.sessions[k]
            return self.send(200, {})
        if m == "POST" and p == "/api/token":
            self.need("session")
            b = self.body_json()
            if b.get("revoke"):
                S.token = None
                return self.send(200, {})
            S.token = secrets.token_hex(20)
            return self.send(200, {"token": S.token})
        if m == "GET" and p == "/api/live":
            self.need("public")
            return self.send(200, self.live(int(q.get("since", 0) or 0)))
        if m == "GET" and p == "/api/history/info":
            self.need("public")
            up = S.up()
            return self.send(200, {"boot": S.boot, "up": int(up), "epoch0": S.epoch0(), "tiers": [
                {"id": i, "step": st, "rec": rs, "cap": cap, "count": min(cap, int(up // st)), "oldestUp": max(0, int(up // st) - cap) * st} for i, (st, cap, rs) in enumerate(TIERS)]})
        if m == "GET" and p == "/api/history":
            self.need("public")
            t = int(q.get("tier", -1))
            if t not in (0, 1, 2):
                raise Fail(400, "invalid", "Invalid tier", "tier")
            return self.send(200, S.history(t, int(q.get("from", 0) or 0)), "application/octet-stream")
        if m == "GET" and p == "/api/events":
            self.need("public")
            lim = min(32, max(1, int(q.get("limit", 20))))
            up = S.up()
            evs = [e for e in S.evs if e["startUp"] <= up]
            if q.get("before"):
                evs = [e for e in evs if e["id"] < int(q["before"])]
            evs.sort(key=lambda e: -e["id"])
            allc = len([e for e in S.evs if e["startUp"] <= up])
            return self.send(200, {"epoch0": S.epoch0(), "total": allc, "events": [S.event_obj(e) for e in evs[:lim]]})
        if m == "POST" and p == "/api/events/ack":
            self.need("session")
            b = self.body_json()
            up = S.up()
            if b.get("all"):
                S.acked |= {e["id"] for e in S.evs if e["startUp"] <= up}
            elif "id" in b:
                if not any(e["id"] == b["id"] for e in S.evs):
                    raise Fail(404, "not_found", "Message not found")
                S.acked.add(b["id"])
            return self.send(200, {})
        if p == "/api/config":
            self.need("session")
            if m == "GET":
                out = {}
                for k, (t, lo, hi, opts, secret, _) in FIELDS.items():
                    v = S.cfg[k]
                    if secret:
                        out[k + "Set"] = bool(v) if t == "s" else True
                    else:
                        out[k] = v
                return self.send(200, out)
            if m == "PATCH":
                b = self.body_json()
                new = dict(S.cfg)
                changed = 0
                for k, v in b.items():
                    if k not in FIELDS:
                        raise Fail(400, "invalid", "Unknown setting", k)
                    t, lo, hi, opts, secret, _ = FIELDS[k]
                    if secret and t == "s" and v is None:
                        v = ""
                    check_field(k, v)
                    if new[k] != v:
                        new[k] = v
                        changed += 1
                validate(new)
                need_restart = new["mesh.on"] != S.cfg["mesh.on"]
                S.cfg = new
                if "lim.alert" in b or "lim.l1" in b or "lim.l2" in b:
                    S.build_world()
                return self.send(200, {"changed": changed, "restart": need_restart})
        if p == "/api/wifi/scan":
            self.need("session")
            if m == "POST":
                S.scan = {"state": "running", "at": time.time()}
                return self.send(202, {})
            if S.scan["state"] == "running" and time.time() - S.scan["at"] > 2:
                S.scan["state"] = "done"
            return self.send(200, {"state": S.scan["state"], "nets": [{"ssid": n, "rssi": r, "ch": c, "open": o} for n, r, c, o in NETS] if S.scan["state"] == "done" else []})
        if p == "/api/wifi/join":
            self.need("session")
            if m == "POST":
                b = self.body_json()
                ssid, pw = b.get("ssid", ""), b.get("pass", "")
                if not isinstance(ssid, str) or not 1 <= len(ssid) <= 32:
                    raise Fail(400, "invalid", "SSID: 1 to 32 characters", "ssid")
                if not isinstance(pw, str) or (pw and len(pw) < 8):
                    raise Fail(400, "invalid", "WiFi password needs at least 8 characters", "pass")
                S.join = {"state": "running", "at": time.time(), "ssid": ssid, "ok": "falsch" not in pw}
                return self.send(202, {})
            j = S.join
            if j["state"] == "running" and time.time() - j["at"] > 5:
                if j["ok"]:
                    j["state"] = "ok"
                    S.cfg["wifi.ssid"] = j["ssid"]
                    S.cfg["wifi.pass"] = "x" * 8
                    S.wifi_ok = True
                else:
                    j["state"] = "failed"
            return self.send(200, {"state": j["state"], "ip": "192.168.1.5" if j["state"] == "ok" else ""})
        if m == "POST" and p == "/api/ap":
            self.need("session")
            b = self.body_json()
            if "on" in b:
                S.ap_on = bool(b["on"])
            if b.get("newPassword"):
                S.ap_pw = secrets.token_hex(6)
                S.log("I", "ap", "New AP password generated")
            return self.send(200, {})
        if p == "/api/mesh/scan":
            self.need("session")
            if m == "POST":
                if not S.cfg["mesh.on"]:
                    raise Fail(400, "invalid", "MeshCore is switched off", "mesh.on")
                S.mscan = {"state": "running", "at": time.time()}
                return self.send(202, {})
            if S.mscan["state"] == "running" and time.time() - S.mscan["at"] > 3:
                S.mscan["state"] = "done"
            return self.send(200, {"state": S.mscan["state"], "nodes": [{"name": n, "addr": a, "addrType": t, "rssi": r} for n, a, t, r in MESH_NODES] if S.mscan["state"] == "done" else []})
        if m == "POST" and p == "/api/mesh/test":
            self.need("session")
            return self.send(200, {"queued": bool(S.cfg["mesh.on"])})
        if m == "POST" and p == "/api/push/test":
            self.need("session")
            n = self.body_json().get("account")
            if n not in (1, 2, 3):
                raise Fail(400, "invalid", "account must be 1 to 3", "account")
            ok = bool(S.cfg["push.token"] and S.cfg["push%d.user" % n])
            if ok and S.cfg["push%d.user" % n].startswith("bad"):
                PUSH[n - 1].update(failed=PUSH[n - 1]["failed"] + 1, lastError="user identifier is invalid")
            elif ok:
                PUSH[n - 1].update(sent=PUSH[n - 1]["sent"] + 1, lastError="", lastOkUp=int(S.up()))
            return self.send(200, {"queued": ok})
        if m == "GET" and p == "/api/system":
            self.need("token")
            return self.send(200, self.system())
        if m == "GET" and p == "/api/log":
            self.need("token")
            since = int(q.get("since", 0) or 0)
            with S.lock:
                lines = [l for l in S.logs if l["n"] > since][:40]
                nxt = lines[-1]["n"] if lines else max(since, S.lognum) if since == 0 and not S.logs else since
            return self.send(200, {"next": nxt, "lines": lines})
        if p == "/api/coredump":
            self.need("session")
            if not S.coredump:
                raise Fail(404, "not_found", "No core dump available")
            if m == "GET":
                return self.send(200, b"\x7fELF" + bytes(2048), "application/octet-stream", {"Content-Disposition": "attachment; filename=coredump.elf"})
            if m == "DELETE":
                S.coredump = False
                return self.send(200, {})
        if m == "POST" and p == "/api/ota":
            self.need("session")
            n = int(self.headers.get("Content-Length") or 0)
            if n <= 0 or n > 4 * 1024 * 1024:
                raise Fail(413, "too_large", "File too large or empty")
            h = hashlib.sha256()
            left = n
            while left:
                c = self.rfile.read(min(65536, left))
                if not c:
                    break
                h.update(c)
                left -= len(c)
            want = (self.headers.get("X-SHA256") or "").lower()
            if want != h.hexdigest():
                raise Fail(400, "invalid", "Checksum does not match. Please repeat the upload.")
            self.send(200, {"ok": True})
            threading.Thread(target=restart, args=(True,), daemon=True).start()
            return
        if m == "POST" and p == "/api/reboot":
            self.need("session")
            self.send(200, {})
            threading.Thread(target=restart, daemon=True).start()
            return
        if m == "POST" and p == "/api/factory-reset":
            self.need("session")
            b = self.body_json()
            if not pw_ok(b.get("password", "")):
                raise Fail(400, "invalid", "Wrong password", "password")
            self.send(200, {})
            def fr():
                S.cfg = {k: v[5] for k, v in FIELDS.items()}
                S.password, S.must_change, S.sessions = "anfangspw1234", True, {}
                restart()
            threading.Thread(target=fr, daemon=True).start()
            return
        raise Fail(404, "not_found", "Not found")

    def live(self, since):
        S = SIM
        up = S.up()
        hz = int(S.cfg["meas.rateHz"])
        seq = int(up * hz)
        lo = max(since + 1, seq - 239)
        samples = []
        for s in range(lo, seq + 1):
            t = s / hz
            k = S.kind(t)
            samples.append([s, None if k else round(50 + S.dev(t), 4)])
        k = S.kind(up)
        valid = k == 0
        d = S.dev(up) if valid else 0
        act = [e for e in S.evs if e["startUp"] <= up < e["startUp"] + e["dur"]]
        al = None
        if act:
            e = max(act, key=lambda x: SEV_ORDER[x["sev"]])
            al = S.event_obj(e)
        unacked = len([e for e in S.evs if e["startUp"] <= up and e["id"] not in S.acked])
        ngen = len([e for e in S.evs if e["startUp"] <= up]) * 1000 + len(S.acked) + len(act)
        return {"boot": S.boot, "up": int(up), "epoch0": S.epoch0(), "seq": seq, "hz": hz, "t": round(seq / hz, 3), "valid": valid, "suspect": valid and abs(d) > 1.5,
                "f": round(50 + d, 4) if valid else 0, "rocof": round((S.dev(up) - S.dev(up - 1)) if valid else 0, 4), "amp": round(612 + 15 * math.sin(up / 9), 1) if valid else 3.2,
                "residual": .0012, "lim": {"std": S.cfg["lim.std"], "alert": S.cfg["lim.alert"], "l1": S.cfg["lim.l1"], "l2": S.cfg["lim.l2"], "rocof": S.cfg["lim.rocof"]},
                "samples": samples, "alarm": al, "unacked": unacked, "eventGen": ngen, "net": S.net(),
                "mqtt": {"on": S.cfg["mqtt.on"], "up": S.cfg["mqtt.on"] and S.sc != "fresh" and int(up / 40) % 7 != 0},
                "mesh": {"on": S.cfg["mesh.on"], "state": "idle" if S.cfg["mesh.on"] else "off"},
                "push": {"on": any(S.cfg["push%d.on" % n] for n in (1, 2, 3)), "ok": not any(x["lastError"] for x in PUSH)}}

    def system(self):
        S = SIM
        up = S.up()
        n = S.net()
        return {"name": S.cfg["dev.name"], "fw": S.fw, "build": "2026-12-23 10:15", "sdk": "5.1.4", "up": int(up), "boot": S.boot, "reset": "Power on" if S.first_boot else "Restart", "crash": S.coredump,
                "partition": "ota_0", "otaPending": S.ota_pending and time.time() < S.pending_until if hasattr(S, "pending_until") else False, "coredump": S.coredump,
                "heap": {"free": 142000 + int(3000 * math.sin(up / 20)), "min": 118000, "block": 86000},
                "tasks": [{"name": nm, "stackMin": sm, "beatMs": 40 + i * 13} for i, (nm, sm) in enumerate([("measure", 2840), ("ui", 1980), ("net", 2210), ("mqtt", 3300), ("mesh", 2650), ("http", 5120)])],
                "measure": {"running": True, "rate": 4000.0 if S.sc != "nosignal" else 4000.0, "overflows": 0 if S.sc != "flaky" else 3, "suspects": 2, "adcMin": 410, "adcMax": 3690, "amp": 612.4, "residual": .0012},
                "net": {"state": n["state"], "ssid": n["ssid"], "ip": n["ip"], "rssi": n["rssi"], "sinceUp": 120, "reconnects": 2, "lastReason": "Beacon-Timeout (200)", "ap": n["ap"], "apClients": n["apClients"]},
                "mqtt": {"on": S.cfg["mqtt.on"], "up": S.cfg["mqtt.on"] and S.cfg["mqtt.host"] != "falsch", "lastError": -2 if S.cfg["mqtt.host"] == "falsch" else 0, "reconnects": 1, "published": 4821, "dropped": 0},
                "mesh": {"state": "idle" if S.cfg["mesh.on"] else "off", "up": S.cfg["mesh.on"] and S.cfg["mesh.query"], "node": S.cfg["mesh.node"] or S.cfg["mesh.addr"], "rssi": -62, "queued": 0, "sent": 3, "failed": 0, "lastOkUp": int(up) - 900, "lastError": ""},
                "push": {"sending": False, "accounts": [dict(x, on=S.cfg["push%d.on" % (i + 1)], queued=0) for i, x in enumerate(PUSH)]},
                "ui": {"lcd": True, "i2cErrors": 1}}


def restart(ota=False):
    S = SIM
    time.sleep(.3)
    S.down_until = time.time() + 4
    time.sleep(4)
    S.boot = random.randrange(1, 65536)
    S.first_boot = False
    S.sessions = {}
    S.logs.clear()
    S.cache = {}
    if ota:
        S.fw = "2.0.1-mock"
        S.ota_pending = True
        S.pending_until = time.time() + 25
    S.reset_time(6)
    S.log("I", "boot", "Restart, version %s" % S.fw)


def main():
    global SIM
    ap = argparse.ArgumentParser()
    ap.add_argument("--scenario", default="normal", choices=["normal", "alarm", "nosignal", "nosync", "flaky", "fresh"])
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8088)
    ap.add_argument("--delay", type=float, default=0, help="seconds per request, like the real sensor")
    a = ap.parse_args()
    globals()["DELAY"] = a.delay
    SIM = Sim(a.scenario)
    srv = ThreadingHTTPServer((a.host, a.port), H)
    srv.daemon_threads = True
    print("OpenFreqSensor mock (%s) at http://%s:%d/  password: %s" % (a.scenario, a.host, a.port, SIM.password), flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
