# OpenFreqSensor

Open source mains frequency monitor for the 50 Hz grid, built on an ESP32. It measures frequency and
rate of change continuously, raises local alarms without any network, and offers a web interface,
MQTT, Pushover notifications and MeshCore messages.

[Live dashboard](https://grafana.fastalert.nrw/public-dashboards/0828674a5dd54280aab2e0723ffaba71?orgId=3&refresh=1s) ·
[Installation](#installation) · [Operation](#operation) · [MeshCore](#meshcore) · [Pushover](#pushover) · [MQTT](#mqtt) ·
[Calculation](#how-the-values-are-calculated) · [HTTP API](docs/API.md)

> [!WARNING]
> This device is connected to **230 V mains voltage, which can kill**. Build and install it only if you are
> qualified to do so. Never connect USB while the device is connected to mains. See [Safety](#safety).

![Web interface, live view](docs/images/web-live.jpg)

| History with limits and alarms | Messages |
| --- | --- |
| ![Web interface, history](docs/images/web-history.jpg) | ![Web interface, messages](docs/images/web-messages.jpg) |
| **Settings with connection status** | **Phone** |
| ![Web interface, settings](docs/images/web-settings.jpg) | <img src="docs/images/web-mobile.jpg" alt="Web interface on a phone" width="240"> |

The screenshots above show simulated data.

**Real measurement** on the 230 V grid in Germany, December 2026. The hatched area is the time before the
sensor was connected to mains. These two pictures still show the former German interface.

| Frequency, last 5 minutes | History, last 10 minutes |
| --- | --- |
| <img src="docs/images/real-live.jpg" alt="Live view with a real measurement" width="380"> | <img src="docs/images/real-history.jpg" alt="History with a real measurement" width="380"> |

## Features

- **Measurement:** ADC sampling by DMA, frequency and RoCoF from the phase, detection of lost samples
- **Display:** frequency, deviation and RoCoF; bar graph from an exact centre line, with a thin line for the range of the last 15 min
- **Alarms:** LCD and buzzer, independent of any network; optional automatic acknowledgement
- **Web interface:** live view, history, messages, settings, system log; for desktop and phone, no cloud
- **Network:** automatic reconnect, own password-protected access point while WiFi is missing
- **MQTT:** optional TLS with or without certificate check
- **MeshCore:** alarm messages through a nearby node (Bluetooth LE), answers requests such as `get frequency`
- **Pushover:** notifications for up to three accounts, each with its own level, priority, devices
  and cooldown; messages include statistics, every alarm can be simulated
- **Maintenance:** updates over the air with automatic rollback, crash-proof system log

## Hardware

| Part | Example |
| --- | --- |
| ESP32 development board (ESP32-WROOM) | [AZ-Delivery](https://www.az-delivery.de/en/products/esp32-developmentboard) |
| LCD 20x4 with I2C adapter (optional) | [AZ-Delivery](https://www.az-delivery.de/en/products/hd44780-2004-lcd-display-bundle-4x20-zeichen-mit-i2c-schnittstelle) |
| 3 push buttons | [Amazon](https://www.amazon.de/-/en/pieces-momentary-pressure-lockless-dashboard/dp/B0DJNWWRSL) |
| Passive buzzer module | [AZ-Delivery](https://www.az-delivery.de/products/buzzer-modul-passiv) |
| ZMPT101B voltage transformer module | [Amazon](https://www.amazon.de/ANGEEK-ZMPT101B-Voltage-Transformer-Arduino/dp/B07ZDJS7CD) |
| 5 V UPS module | [AliExpress](https://de.aliexpress.com/item/1005009864874228.html) |
| Power supply Mean Well HDR-15 | [Amazon](https://www.amazon.de/-/en/Amazon-Parent-MeanWell-Series-HDR-15/dp/B06XWQSJGW) |

| Signal | GPIO |
| --- | --- |
| Measuring input (ADC) | 34 |
| LCD SDA / SCL | 21 / 22 |
| Buttons UP / DOWN / MUTE | 23 / 19 / 18 |
| Buzzer | 25 |

The firmware reads **GPIO34**. The schematic still shows the measuring input at GPIO35.

![Schematic](schematic.png)

**Case:** [base](Part1.stl), [display frame](Part2.stl) and [cover](Part3.stl) for 3D printing.
PETG or ABS, 0.2 mm layers, 25 % infill.

<img src="build.jpeg" alt="Assembled device" width="480">

## Installation

Requires [PlatformIO](https://platformio.org/). Disconnect the device from mains first.

```bash
git clone https://github.com/calkoe/OpenFreqSensor
cd OpenFreqSensor
pio run -t upload
```

The first installation and the upgrade from 1.x need USB, because version 2 uses a different partition
table. Later updates work over the air.

**First start**

1. Without WiFi settings the sensor opens the access point `FreqSensor-XXXX`.
2. The LCD shows name, password and address under *WiFi / AP → Credentials*.
3. Connect a phone, open `http://192.168.4.1` and log in with the access point password.
4. Choose your own password and enter your WiFi.

**Without a display**

The LCD is optional and is detected automatically, the firmware is the same. If none is found at the first
start (or after a factory reset), the password of the access point and the first login is `12345678`. Everybody
knows it, so set your own access point password under *Settings → WiFi & AP* right after the setup. Buttons and
buzzer are optional too. The address of the sensor is listed in your router. A display that is connected later
is found while the sensor is running.

`include/config.h` can preset the settings for the first start, see `include/config.template.h`.

## Operation

### Buttons

| Button | Main screen | Menu |
| --- | --- | --- |
| MUTE short | open the menu | select |
| MUTE long | | back |
| UP / DOWN | open the menu | move, hold to repeat |

*Messages* is the first menu entry, so pressing MUTE twice opens the messages. While an alarm is on
display, MUTE silences and acknowledges it (long: all of them). Messages are kept.

### Unplugging the sensor

Choose *Standby* in the menu before you unplug the sensor. It signs off from MQTT, switches the radio
off and pauses measurement and alarms, so no false values or alarms are sent. Any key activates it again.
The state is not stored: after a power loss the sensor starts normally.

After every start and activation, values are shown and alarms enabled only once the signal has been stable.

### Alarms

Default values; limits and hold time are adjustable.

| Alarm | Raised | Cleared |
| --- | --- | --- |
| Deviation: alert / level 1 / level 2 | beyond ±0.2 / ±0.8 / ±2.5 Hz for 1 s | 20 mHz inside the alert limit for 5 s |
| RoCoF | 0.5 Hz/s or more for 250 ms | below 0.3 Hz/s for 2 s |
| No signal | signal missing for 500 ms | valid signal for 1 s |

Ended alarms can be acknowledged automatically after an adjustable time (off by default).

### Rates

| Setting | Range | Default |
| --- | --- | --- |
| Values per second (display, history, MQTT) | 1, 2, 4, 5, 10 | 4 |
| MQTT interval | 100 to 60000 ms | 250 ms |

MQTT never sends more often than new values are produced. Alarm detection always uses 20 values per second. The
web interface refreshes twice per second.

### Network

- If the WiFi is lost, the sensor keeps reconnecting. After 2 minutes (adjustable) it also opens its access
  point. It keeps looking for the WiFi every 30 seconds (every minute while a device uses the access point),
  reconnects and closes the access point a few seconds later.
- An access point switched on by hand while the WiFi works stays open until 30 minutes without a device.
- Measurement, alarms and display do not depend on the network. Missing WiFi never restarts the device.
- The generated access point password has 8 characters (without a display: `12345678`). Setting a longer one of your own is recommended.
- The web interface uses plain HTTP. Do not expose it to the internet.

### History

Kept in RAM to protect the flash, so it is lost on restart. Each value has minimum, average and maximum.

| Resolution | Period |
| --- | --- |
| 1 s | 30 minutes (15 with MeshCore) |
| 10 s | 3 hours |
| 2 min | about 51 hours |

The last 64 messages are kept as well.

### MeshCore

1. Set a **fixed PIN** on the companion node.
2. Settings, *MeshCore*, *Switch on and restart*. The search needs Bluetooth, which is only available then.
3. Search for the node or type its name, enter the PIN.
4. Choose the recipient: a channel by name or number, or a contact by name or public key.

Names are looked up on the node. Channel 0 is usually the public channel. The sensor connects
only while it sends. A node accepts one Bluetooth connection at a time, so a phone that stays connected
blocks the alarm messages. Messages to a contact are confirmed, messages to a channel are not.

**Requests:** with *Answer requests* enabled, the configured channel or contact can query the sensor.
Upper and lower case do not matter.

| Message | Answer |
| --- | --- |
| `get frequency` | current frequency, minimum and maximum of the last 15 min, 1 h and 24 h |
| `get rocof` | current rate of change and its alarm limit |
| `get alarm` | running alarm, otherwise the last one with peak, duration and age |
| `get limits` | alarm limits |
| `get status` | signal, uptime, WiFi strength, MQTT, free memory, version |
| `get help` | list of the requests |

```text
50.012 Hz. Min/Max 15min 49.985/50.021, 1h 49.970/50.034, 24h 49.921/50.061 [OpenFreqSensor]
Measurement OK, uptime 25 h 1 min, WiFi -61 dBm, MQTT off, 20 KB free, v2.0.0 [OpenFreqSensor]
```

For this the sensor stays connected and fetches the messages of the node, so a phone can no longer connect to
that node. Use a separate node. To save air time, the same request is answered at most every 20 seconds.

MeshCore and MQTT over TLS cannot be used together, because the memory is not sufficient for both.

### Pushover

1. Create an application on [pushover.net](https://pushover.net) and enter its token under *Settings → Pushover*.
2. Enable up to three accounts, each with its user or group key.
3. Save and send a test. You can also simulate every alarm, or all of them one after the other, to see what
   the messages look like. They are marked as TEST and have the real priority.

| Setting per account | Meaning |
| --- | --- |
| Devices | device names separated by commas, empty: all devices |
| Send from level | alert, level 1 or level 2 |
| Priority of level 1 and 2 | normal, high (ignores quiet hours) or emergency (repeats until confirmed); warnings, updates and the all-clear are always normal |
| Cooldown | 5 s to 12 h, see below |
| Updates | further messages while an alarm lasts: one per cooldown, less often the longer it lasts |
| All-clear | message when the alarm ends |

Every message contains the current frequency and RoCoF, minimum and maximum of the last 15 minutes, 1 and 24 hours
and the number of alarms in 24 hours. The title is `OpenFreqSensor` with the device name.

```text
OpenFreqSensor-1A2B
GRID ALARM level 1: 49.187 Hz (-0.813), RoCoF -0.20 Hz/s, 14:05:07

Now: 49.201 Hz (-0.799), RoCoF +0.021 Hz/s
15 min: 49.187 to 50.021 Hz
1 h: 49.187 to 50.034 Hz
24 h: 49.187 to 50.061 Hz
Alarms in 24 h: 1
```

A running alarm is followed up with `STILL ACTIVE for 2 min 5 s: ...`, its end with `ALL CLEAR: ...`.

The sensor checks the certificate of the server, so it needs the time (NTP). Messages wait while the WiFi is
missing. MeshCore pauses for some seconds during sending, because the memory is not sufficient for both.

### Rules for alarm messages

They are the same for MeshCore and for every Pushover account. Only the updates are limited to Pushover, to save
air time on the radio.

- After an alarm message no further one is sent during the cooldown, unless the alarm is more severe.
- Updates while an alarm lasts come once per cooldown, later at intervals of a tenth of its duration. They never
  delay an alarm.
- The all-clear for a reported alarm is always sent at once and does not prolong the cooldown.
- An alarm held back by the cooldown is sent afterwards if it is still active. Otherwise it only appears under
  *Messages*.
- Failed deliveries are repeated for up to 30 minutes.

MQTT always receives every alarm transition.

### Updates and diagnosis

```bash
export OFS_HOST=192.168.1.50
python3 tools/ofs.py ota .pio/build/esp32dev/firmware.bin   # asks for the web password
python3 tools/ofs.py log -f                                 # needs a read-only token
python3 tools/ofs.py system
```

Create the read-only token under *Settings → Device & security* and store it in `~/.config/ofs/token`.
A new firmware must run healthy for 60 s, otherwise the previous one is restored. The system log survives
crashes and restarts, but not a power loss.

## MQTT

| Topic | Content |
| --- | --- |
| `<topic>` | telemetry, see below |
| `<topic>/alarm` | alarm transitions: `raised`, `escalated`, `cleared` |
| `<topic>/status` | `online` or `offline`, retained |

```json
{
  "device": "OpenFreqSensor",
  "name": "FreqSensor-1A2B",
  "sensorId": "freqsensor/koecher1",
  "time": 1761407894423,
  "freq": 49.964,
  "amp": 84456.0,
  "quality": 0.001,
  "alert": false,
  "alertType": "none",
  "deviation": 0.036,
  "ramp": 0.002990723,
  "analyzingDelay": 250,
  "freeHeap": 111228,
  "heapUsage": 65.4,
  "cpuFreq": 240,
  "wifiRSSI": -60,
  "rocof": -0.002991,
  "valid": true
}
```

| Field | Meaning |
| --- | --- |
| `device`, `name` | always `OpenFreqSensor`, and the device name; also part of the alarm messages |
| `time` | Unix time in milliseconds |
| `freq` | frequency in Hz, regression over 1 s |
| `valid` | `false`: no usable signal, ignore `freq` |
| `deviation` | absolute deviation from 50 Hz |
| `rocof` | signed rate of change in Hz/s |
| `ramp` | absolute rate of change in Hz/s; 1.x reported about 4 times too much |
| `amp` | signal amplitude (ADC counts x 138, comparable with 1.x) |
| `quality` | phase residual in rad, lower is better; other scale than 1.x |
| `alertType` | `none`, `AMPL`, `ROCOF`, `ALERT_RANGE_THRESHOLD`, `LEVEL1_EMERGENCY_THRESHOLD`, `LEVEL2_EMERGENCY_THRESHOLD` |

## How the values are calculated

The sensor does not count zero crossings. It measures how fast the phase of the mains voltage runs away from an
exact 50 Hz reference. This uses every sample and is insensitive to noise and harmonics.

**1. Sampling and mixing.** ADC1 is sampled by DMA at $f_s \approx 20\,\text{kHz}$, so WiFi and flash activity
cannot disturb the timing. Each sample $x_n$ is multiplied with a reference of $f_0 = f_s/400 \approx 50\,\text{Hz}$
and weighted with a Hann window $w_n$ of 200 ms:

$$z = \sum_n w_n \, x_n \, e^{-j 2\pi n / 400}$$

**2. Phase.** Every 50 ms this gives one phase value $\varphi_k = \arg(z_k)$, which is unwrapped at $\pm\pi$. The
magnitude $|z|$ is the signal amplitude.

**3. Frequency.** A deviation from the reference makes the phase rise or fall linearly. Its slope is determined by
least squares over $N$ phase values:

$$f = f_0 + \frac{1}{2\pi T} \cdot \frac{\sum_i t_i \, \varphi_i}{\sum_i t_i^2}, \qquad t_i = i - \frac{N-1}{2}, \quad T = 50\,\text{ms}$$

Alarms use $N = 11$ (0.5 s), display, history and MQTT use $N = 21$ (1 s). A phase that turns by 3.6° per second
corresponds to 10 mHz.

**4. Rate of change.** RoCoF is the least-squares slope of the last 11 frequency values:

$$\text{RoCoF} = \frac{1}{T} \cdot \frac{\sum_i t_i \, f_i}{\sum_i t_i^2}$$

**5. Clock.** $f_s$ is measured continuously against the crystal of the ESP32, because every error of $f_s$ appears
in the result in the same proportion: 20 ppm correspond to 1 mHz. It can be corrected in the settings.

**6. Validity.** Lost samples and phase steps are detected and marked instead of being shown as a frequency jump.

Version 1.x was compared with a reference meter at ±0.002 Hz. Version 2 has not been compared yet.

## Background: grid frequency

The frequency reflects the balance between generation and consumption in the whole Continental European grid.
It falls when demand exceeds generation and rises in the opposite case. Slow drifts point to a lasting
imbalance, fast changes to sudden events such as the loss of a power plant.

| Threshold | Value |
| --- | --- |
| Standard frequency range | 49.95 to 50.05 Hz |
| Alert range | 49.8 to 50.2 Hz |
| Emergency level 1 | 49.2 to 50.8 Hz |
| Emergency level 2 | 47.5 to 51.5 Hz |
| Rate of change (RoCoF) | more than ±0.5 Hz/s |

Source: ENTSO-E Operation Handbook, Policy 1, Section A-S1. Historical grid data:
[Energy-Charts](https://www.energy-charts.info/index.html?l=de&c=DE) by Fraunhofer ISE.

## Development

```bash
pio test -e native                          # host tests of the logic in lib/
python3 web/mock_server.py --port 8088      # web interface with simulated data
```

| Folder | Content |
| --- | --- |
| `lib/` | hardware-independent logic: measurement, alarms, history, menu, protocols |
| `src/` | tasks and drivers of the ESP32 |
| `web/` | web interface (a single file) and mock server |
| `tools/` | command line tool, certificate bundle |

Pull requests are welcome. Please open an issue first for larger changes.

## Safety

- The device is connected to lethal mains voltage. Only qualified personnel may build and install it.
- Operate it only in a closed, insulated case with proper isolation between mains and low voltage.
- Improper use can cause electric shock, death, fire and property damage.

This project is for education and research and comes without any warranty. It is not a certified measuring
device. The authors are not liable for damage or injury; use it at your own risk.

## License

MIT
