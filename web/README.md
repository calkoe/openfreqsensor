# Weboberfläche

- `index.html`: die gesamte Oberfläche in einer Datei (HTML, CSS, JS, keine externen Anfragen). `python3 tools/build_web.py` erzeugt daraus das gzip-Array für die Firmware.
- `mock_server.py`: Simulation des API aus `docs/API.md` (nur Python-Standardbibliothek).

```
python3 web/mock_server.py [--scenario normal|alarm|nosignal|nosync|flaky|fresh] [--port 8088]
```

Passwort im Mock: `testpasswort` (Szenario `fresh`: Anfangspasswort `anfangspw1234`, erzwingt Passwortwechsel).
Szenarien: `alarm` aktiver Notfall 1, `nosignal` Signalverlust, `nosync` Uhr nicht synchronisiert (relative Zeiten), `flaky` Verbindungsabbrüche und Verzögerungen, `fresh` Neugerät ohne WLAN.

Hinweise: Zeiten werden in der Zeitzone des Browsers angezeigt. Der Verlauf-Cache liegt nur im Arbeitsspeicher der Seite. Der SHA-256-Code steht zwischen den Markern `//#sha-begin` und `//#sha-end` und ist mit Testvektoren geprüft.
