# ⚡ OpenFrequencySensor - Open Source Power Grid Frequency Monitor

A low-cost, high-precision power grid frequency monitoring solution for the European power grid. Monitor grid stability with ±0.002Hz precision and get instant alerts for frequency deviations.

#### Features

- 📊 Real-time frequency and RoCoF measurement (DMA sampling, phase regression)
- 🔔 Local alerts via LCD display and buzzer, independent of any network
- 🌐 Built-in web interface (German): live view, history analysis, messages, settings, system log
- 📶 Own password-protected access point if WiFi is missing or not reachable
- 📡 MQTT data transmission (optional TLS)
- 🛰️ Alarm messages through a nearby MeshCore node (Bluetooth LE)
- 📱 20x4 LCD menu with three buttons
- ⬆️ Over-the-air updates with automatic rollback
- 🔋 Offline operation capability
- 📦 3D-printable case included

![Schematic](schematic.png)

## Why Monitor Grid Frequency?

Frequency is the heartbeat of the electrical grid - it reflects the instantaneous balance between electricity generation and consumption across the entire Continental European network. When this balance shifts, frequency changes reveal:

- **Supply-Demand Imbalances**: Frequency drops when demand exceeds generation, rises when generation exceeds demand

Every frequency change tells a story about grid operations:

- **Slow Drifts (minutes)**: Indicate systematic generation-load imbalances, economic dispatch changes
- **Fast Changes (seconds)**: Reveal sudden events like generator trips, large load connections/disconnections
- **Oscillations**: Show control system interactions, potential stability issues
- **Rate of Change**: Indicates how rapidly the system is losing or gaining energy

By monitoring frequency, you gain insight into:

- **Early Warning System**: Detect grid disturbances before they escalate to blackouts
- **Load-Generation Balance**: Understand real-time supply and demand dynamics

Critical Thresholds (ENTSO-E Standards)

| Threshold                | Value            | Description                   |
| ------------------------ | ---------------- | ----------------------------- |
| Standard Frequency Range | 49.95 - 50.05 Hz | Normal operating range        |
| Alert Range              | 49.8 - 50.2 Hz   | Deviation monitoring required |
| Level 1 Emergency        | 49.2 - 50.8 Hz   | Emergency state               |
| Level 2 Emergency        | 47.5 - 51.5 Hz   | Blackout risk                 |
| Rate of Change (RoCoF)   | > ±0.5 Hz/s      | Dynamic stability threshold   |

Source: ENTSO-E Operation Handbook, Policy 1: Load-Frequency Control and Performance, Section A-S1: Standard Frequency Range Parameters. These are the official thresholds for the Continental Europe Synchronous Area.

## Live Demo and Data Analysis

View real-time frequency data from this sensor: [Live Dashboard](https://grafana.fastalert.nrw/public-dashboards/0828674a5dd54280aab2e0723ffaba71?orgId=3&refresh=1s)

For comprehensive grid analysis and historical data, visit [Energy-Charts](https://www.energy-charts.info/index.html?l=de&c=DE), maintained by Fraunhofer ISE.

## Getting Started

#### Hardware Requirements

- ESP32 development board [Link](https://www.az-delivery.de/en/products/esp32-developmentboard)
- 20x4 LCD display (I2C) [Link](https://www.az-delivery.de/en/products/hd44780-2004-lcd-display-bundle-4x20-zeichen-mit-i2c-schnittstelle)
- Push buttons (3x) [Link](https://www.amazon.de/-/en/pieces-momentary-pressure-lockless-dashboard/dp/B0DJNWWRSL)
- Buzzer [Link](https://www.az-delivery.de/products/buzzer-modul-passiv)
- ZMPT101B Active Single Phase Voltage Transformer [LINK](https://www.amazon.de/ANGEEK-ZMPT101B-Voltage-Transformer-Arduino/dp/B07ZDJS7CD)
- 5V USV Module [LINK](https://de.aliexpress.com/item/1005009864874228.html)
- HDR-15 Power Supply [LINK](https://www.amazon.de/-/en/Amazon-Parent-MeanWell-Series-HDR-15/dp/B06XWQSJGW)

##### 3D Printable Case

The device housing consists of three parts that can be 3D printed:

- [Part 1 (Base)](Part1.stl)
- [Part 2 (Display Frame)](Part2.stl)
- [Part 3 (Cover)](Part3.stl)

Print Settings:

- Material: PETG or ABS recommended (better heat resistance than PLA)
- Layer Height: 0.2mm
- Infill: 25%

#### Software

1. **Hardware Setup**

   - Follow the provided schematic
   - Print the case using provided STL file
   - Connect components according to pin configuration:
     ```
     ADC Input: GPIO34
     LCD: SDA -> GPIO21, SCL -> GPIO22
     Buttons: Up -> GPIO23, Down -> GPIO19, Mute -> GPIO18
     Buzzer: GPIO25
     ```

2. **Software Setup**

   ```bash
   git clone https://github.com/calkoe/OpenFreqSensor
   cd OpenFreqSensor
   pio run -t upload        # first installation and upgrade from 1.x: USB required
   ```

   Never connect USB while the device is connected to mains. Version 2 uses a different
   partition table, so the upgrade from 1.x needs USB once. Later updates work over the air.

3. **First start**

   - The sensor opens the access point `FreqSensor-XXXX`.
   - LCD: MUTE opens the menu, *WLAN / AP → Zugangsdaten* shows name, password and address.
   - Connect a phone, open `http://192.168.4.1`, log in with the access point password,
     choose your own password and enter your WiFi.
   - `include/config.h` is optional, see `include/config.template.h`.

## Operation

#### Buttons

| Button | Main screen | Menu |
| --- | --- | --- |
| UP / DOWN | open messages | move, hold to repeat |
| MUTE short | open menu | OK |
| MUTE long | | back |
| MUTE during an alarm | silence and acknowledge (long: all); messages are kept | same |

#### WiFi and access point

- Without WiFi settings the access point is always on.
- If a configured WiFi is lost, the sensor keeps reconnecting. After 2 minutes (adjustable) it also
  opens the access point and closes it when the WiFi is back.
- Measurement, alarms and display never depend on the network, and a missing WiFi never restarts the device.

#### Alarms

| Alarm | Raised | Cleared |
| --- | --- | --- |
| Deviation (alert / level 1 / level 2) | limit exceeded for 1 s | 20 mHz inside the limit for 5 s |
| RoCoF | ≥ 0.5 Hz/s for 250 ms | < 0.3 Hz/s for 2 s |
| No signal | 500 ms without signal | valid signal for 1 s |

#### History

Kept in RAM only, to protect the flash; it is lost on restart: 1 s values for 30 minutes, 10 s values
for 3 hours, 2 min values for about 51 hours (each with minimum, average and maximum), plus 64 messages.

#### MeshCore

Set a **fixed PIN** on the companion node, then enable MeshCore under *Einstellungen* and restart.
The sensor connects only while it sends, because a node accepts one Bluetooth connection at a time:
a phone that stays connected to the node blocks the alarm messages. Messages to a contact are
confirmed, messages to a channel are not.

#### Updates and diagnosis

```bash
export OFS_HOST=192.168.1.50
python3 tools/ofs.py ota .pio/build/esp32dev/firmware.bin   # asks for the web password
python3 tools/ofs.py log -f                                 # needs a read-only token
python3 tools/ofs.py system
```

Create the read-only token under *Einstellungen → Gerät & Sicherheit* and store it in `~/.config/ofs/token`.
A new firmware must run healthy for 60 s, otherwise the previous one is restored. The system log survives
crashes and restarts, but not a power loss. The web interface uses plain HTTP: do not expose it to the internet.

#### MQTT Data Format

Telemetry on the configured topic, up to 4 messages per second:

```json
{
  "sensorId": "freqsensor/koecher1",
  "time": 1761407894423, // UNIX timestamp in milliseconds
  "freq": 49.964, // Hz, regression over 1 s
  "amp": 84456.0, // Signal amplitude (ADC counts x 138, comparable with 1.x)
  "quality": 0.001, // Phase residual in rad (lower is better; other scale than 1.x)
  "alert": false,
  "alertType": "none", // none, AMPL, ROCOF, ALERT_RANGE_THRESHOLD, LEVEL1_/LEVEL2_EMERGENCY_THRESHOLD
  "deviation": 0.036, // Absolute deviation from 50 Hz
  "ramp": 0.002990723, // Absolute rate of change in Hz/s (1.x reported about 4 times too much)
  "analyzingDelay": 250,
  "freeHeap": 111228,
  "heapUsage": 65.4,
  "cpuFreq": 240,
  "wifiRSSI": -60,
  "rocof": -0.002991, // Signed rate of change in Hz/s
  "valid": true // false: no usable signal, ignore freq
}
```

`<topic>/alarm` carries alarm transitions (`raised`, `escalated`, `cleared`), `<topic>/status` is a retained `online`/`offline`.
The HTTP API is described in [docs/API.md](docs/API.md).

#### Technical Details

- ADC1 sampled continuously by DMA, so WiFi and flash activity cannot disturb the timing
- Mixing with 50 Hz, 200 ms Hann window, one phase value every 50 ms
- Frequency: least-squares slope over 0.5 s (alarms) and 1 s (display, MQTT)
- Lost samples and phase steps are detected and never shown as a frequency jump
- Pure logic lives in `lib/` and is tested on the host: `pio test -e native`

## Example Build

#### Completed Device

- Assembled with ESP32 and components
- 3D printed case
- LCD display showing real-time frequency readings

#### Testing Results (version 1.x)

- Frequency accuracy: ±0.002Hz verified against reference meter
- Response time: <250ms for frequency changes
- MQTT connectivity: Stable data transmission
- Battery backup: 4+ hours operation during power outages

![Schematic](build.jpeg)

## Contributing

Pull requests are welcome. For major changes, please open an issue first to discuss what you would like to change.

## License

[MIT](LICENSE)

## Disclaimer and Safety Warning ⚠️

#### Legal Disclaimer

This project is provided "AS IS", without warranty of any kind, express or implied. By using this project, you agree that:

- The authors and contributors are NOT LIABLE for any damages or injuries arising from the use of this project
- This project is for EDUCATIONAL AND RESEARCH PURPOSES ONLY
- Any use of this project is AT YOUR OWN RISK
- The accuracy and reliability of measurements cannot be guaranteed
- This is NOT a certified measurement device

#### Safety Warning ⚡

This device:

- Connects to LETHAL MAINS VOLTAGE (230V AC)
- Should ONLY be built and installed by QUALIFIED PERSONNEL
- Requires proper electrical isolation and safety measures
- Must be properly enclosed in an insulated case
- Should never be operated without proper safety barriers

DO NOT attempt to build or use this device unless you:

- Are a qualified electrician or electrical engineer
- Fully understand the risks of working with mains voltage
- Know how to properly isolate high-voltage circuits
- Can implement proper safety measures

IMPROPER USE CAN RESULT IN:

- Electric shock
- Death
- Fire
- Property damage
