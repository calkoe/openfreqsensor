# HTTP API

Base URL: `http://<device>/`. JSON is UTF-8. All uptimes (`...Up`) are seconds since boot.
`epoch0` is the Unix time of uptime 0, so `time = epoch0 + startUp`. It is `0` until the clock is synchronised.

## Access

| Level | Who |
|---|---|
| public | everyone if `web.publicLive` is on, otherwise like *session* |
| token | session, or header `Authorization: Bearer <token>` (read-only token) |
| session | cookie `ofs` from `/api/login` |

Every request that is not GET needs a session and the header `X-CSRF: <csrf>` (exception: login).
If an `Origin` header is present, its host must equal `Host`.
While the initial password (= access point password on the LCD) is in use, `mustChange` is true and all
session writes except `/api/password` and `/api/logout` return 403 `must_change`.

`boot` (in `/api/live`, `/api/history`, `/api/history/info`, `/api/system`) is a random non-zero 16-bit id
that is new at every start; a different value means the device restarted. (Log lines carry a separate
boot counter that survives resets but restarts at 1 after power loss.)

DNS rebinding protection: for `/api/*` the `Host` header must be an IP literal, the device host name,
`<hostname>.local` or `<hostname>.<suffix>`; otherwise 403 `csrf`. 401 is only for a missing/expired session
or a failed login. Password failures are counted per client address (30 s, doubling to 15 min after 5
failures) and by a mild global limit (a few seconds).

Errors: HTTP 4xx/5xx with `{"error":"code","field":"mqtt.port","msg":"English text"}` (`field` optional).
Codes: `auth`, `csrf`, `must_change`, `locked` (with `retryS`), `invalid`, `not_found`, `busy`, `too_large`, `internal`.

## Endpoints

| Method, path | Level | Request | Response |
|---|---|---|---|
| GET `/` | open | | the page (gzip, ETag) |
| GET `/api/session` | open | | `{"name","fw","auth":bool,"csrf":"..."\|null,"mustChange":bool,"publicLive":bool}` |
| POST `/api/login` | open | `{"password"}` | `{"csrf","mustChange"}` + cookie; 401 `auth` (wrong password); 429 `locked` |
| POST `/api/logout` | session | | `{}` |
| POST `/api/password` | session | `{"old","new"}` (10-64 bytes) | `{}`; all other sessions end; wrong `old`: 400 `invalid` field `old` |
| POST `/api/token` | session | `{}` or `{"revoke":true}` | `{"token"}` shown only once / `{}` |
| GET `/api/live?since=N` | public | | see below |
| GET `/api/history/info` | public | | `{"boot","up","epoch0","tiers":[{"id","step","rec","cap","count","oldestUp"}]}` |
| GET `/api/history?tier=T&from=UP` | public | | binary, see below |
| GET `/api/events?before=ID&limit=20` | public | | `{"epoch0","total","events":[...]}` newest first, limit <= 32 |
| POST `/api/events/ack` | session | `{"id":7}` or `{"all":true}` | `{}` |
| GET `/api/config` | session | | flat object, keys as in `lib/settings/settings.cpp`; secrets only as `"<key>Set":bool` |
| PATCH `/api/config` | session | partial flat object | `{"changed":n,"restart":bool}`; 400 `invalid` with `field`, nothing saved |
| POST `/api/wifi/scan` | session | | 202 `{}` |
| GET `/api/wifi/scan` | session | | `{"state":"idle\|running\|done","nets":[{"ssid","rssi","ch","open"}]}` |
| POST `/api/wifi/join` | session | `{"ssid","pass"}` | 202 `{}`; saved only after it worked |
| GET `/api/wifi/join` | session | | `{"state":"none\|running\|ok\|failed","ip"}` |
| POST `/api/ap` | session | `{"on":bool}` or `{"newPassword":true}` | `{}` |
| POST `/api/mesh/scan` | session | | 202 `{}`; 400 while MeshCore is off or a restart is pending |
| GET `/api/mesh/scan` | session | | `{"state","nodes":[{"name","addr","addrType":"public\|random","rssi"}]}` |
| POST `/api/mesh/test` | session | | `{"queued":bool}` |
| POST `/api/push/test` | session | `{"account":1..3,"kind":"test"}`; simulated alarms: `alert`, `l1`, `l2`, `rocof`, `signal`, `update`, `clear`, `all` | `{"queued":bool}`; `false` if token or user key are missing. The result shows up in `/api/system` |
| GET `/api/system` | token | | see below |
| GET `/api/log?since=N` | token | | `{"next":N,"lines":[{"n","up","boot","lvl","tag","msg"}]}` at most 40 lines; repeat with `since=next` until empty. A first `n` > `since` means lines were lost; a `since` beyond the newest line + 1 (device was power-cycled) counts as 0 |
| GET `/api/coredump` | session | | binary ELF core dump, 404 if none |
| DELETE `/api/coredump` | session | | `{}` |
| POST `/api/ota` | session | raw firmware.bin, headers `Content-Length`, `X-SHA256` (hex) | `{"ok":true}`, then the device restarts |
| POST `/api/reboot` | session | | `{}` |
| POST `/api/factory-reset` | session | `{"password"}` | `{}`, then restart; wrong password: 400 `invalid` field `password` |

### `/api/live`

```json
{"boot":3,"up":86412,"epoch0":1766400000,"seq":345648,"hz":4,"t":86412.250,
 "valid":true,"suspect":false,"f":49.9874,"rocof":-0.0021,"amp":612.4,"residual":0.0012,
 "lim":{"std":0.05,"alert":0.2,"l1":0.8,"l2":2.5,"rocof":0.5},
 "samples":[[345645,49.9871],[345646,null]],
 "alarm":null,
 "unacked":2,"eventGen":17,
 "net":{"state":"unconfigured|connecting|online|fallback","ssid":"x","ip":"192.168.1.5","rssi":-61,
        "ap":false,"apSsid":"FreqSensor-4F2A","apClients":0,"time":true},
 "mqtt":{"on":true,"up":true},"mesh":{"on":false,"state":"off|idle|connecting|sending|error"},
 "push":{"on":true,"ok":true}}
```

- `hz`: values per second (`meas.rateHz`). `t`: uptime of value `seq` in seconds.
- `samples`: at most the last 240 values with sequence number > `since`; `null` = no valid signal.
  A changed `boot` means the device restarted: drop caches and start again with `since=0`.
- `alarm`: currently active alarm of the highest severity as an event object, or `null`.
- `amp` is the peak amplitude in ADC counts.

### Event object

```json
{"id":7,"type":"signal|rocof|deviation","sev":"alert|l1|l2","startUp":4711,"durS":102,
 "peakHz":49.187,"peakRocof":-0.61,"active":false,"acked":true}
```

`peakHz` is `null` for signal loss.

### `/api/history` (binary, little endian)

32-byte header, then `count` records in chronological order without holes, one per step:

| Offset | Type | Field |
|---|---|---|
| 0 | char[4] | `OFH1` |
| 4 | u8 | version = 1 |
| 5 | u8 | tier |
| 6 | u8 | record size |
| 7 | u8 | reserved |
| 8 | u16 | step in seconds |
| 10 | u16 | boot |
| 12 | u32 | count |
| 16 | u32 | uptime of the first record (start of the step) |
| 20 | u32 | epoch0 |
| 24 | u32 | current uptime |
| 28 | u32 | reserved |

Records (values are offsets from 50 Hz in units of 0.2 mHz):

- Tier 0 (6 bytes): `i16 min, avg, max`
- Tier 1 and 2 (8 bytes): `i16 min, avg, max; u8 coverage (0-100 %); u8 max |RoCoF| in 0.02 Hz/s, saturating`
- `avg = -32768`: no signal, `avg = -32767`: no measurement (device was not measuring). `min`/`max` are then 0.

Tiers: 0 = 1 s x 1800, 1 = 10 s x 1080, 2 = 120 s x 1536. The step in progress is not included.

### `/api/system`

```json
{"name","fw","build","sdk","up","boot","reset","crash":bool,"partition","otaPending":bool,"coredump":bool,
 "heap":{"free","min","block"},
 "tasks":[{"name","stackMin","beatMs"}],
 "measure":{"running","rate","overflows","suspects","adcMin","adcMax","amp","residual"},
 "net":{"state","ssid","ip","rssi","sinceUp","reconnects","lastReason","ap","apClients"},
 "mqtt":{"on","up","lastError","reconnects","published","dropped"},
 "mesh":{"state","up","node","rssi","queued","sent","failed","lastOkUp","lastError"},
 "push":{"sending":bool,"accounts":[{"on","queued","sent","failed","lastOkUp","lastError"}]},
 "ui":{"lcd","i2cErrors"}}
```
