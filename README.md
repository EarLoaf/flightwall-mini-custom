# flightwall-mini-custom

Custom Arduino dashboards (**Live Stock Chart**, **NFL Scoreboard**, and **Autonomous AI Snake**) plus a complete no-solder USB-C flashing guide for the retail **FlightWall Mini** (`ESP32-S3` + `128×64` HUB75 RGB LED matrix). This is reversible. 

> **Disclaimer:** This is an independent community project and is not affiliated with TheFlightWall. Flashing custom firmware may void your warranty—always back up your factory firmware first so you can restore it anytime.

---

## Showcase

| Live Stock Chart | NFL Scoreboard | Autonomous AI Snake |
| :---: | :---: | :---: |
| ![Live Stock Chart](./images/stock_ticker.jpeg) | ![NFL Scoreboard](./images/nfl_tracker.jpeg) | ![Autonomous AI Snake](./images/snake.jpeg) |

---

## Included Sketches

| Folder | Description | Data Source |
| :--- | :--- | :--- |
| [`snake/`](./snake/snake.ino) | Autonomous BFS-pathfinding Snake bot playing on a `63×31` (`2×2` px cell) double-buffered grid with a color-gradient body and auto-reset. | None (Offline) |
| [`stock-ticker/`](./stock-ticker/stock-ticker.ino) | Full-width shaded intraday stock chart (`128×44` px) with live price, `$` and `%` change, and automatic retry on boot. | [Finnhub](https://finnhub.io) + Yahoo Finance |
| [`nfl-scoreboard/`](./nfl-scoreboard/nfl-scoreboard.ino) | Live NFL scorebug with team-colored badges, away/home scores, quarter, clock, possession football icon, timeouts, and down & distance. | ESPN Public Scoreboard API |

---

## Hardware & Pinout Reference

Newer retail **FlightWall Mini** units with detachable USB-C ports use an **ESP32-S3** wired to two chained `64×64` HUB75 panels (`128×64` pixels total) matching the **Huidu HD-WF2 (Port X1)** pinout:

| HUB75 Signal | ESP32-S3 GPIO | HUB75 Signal | ESP32-S3 GPIO |
| :--- | :--- | :--- | :--- |
| **R1** | `GPIO 2` | **A** | `GPIO 39` |
| **G1** | `GPIO 6` | **B** | `GPIO 38` |
| **B1** | `GPIO 10` | **C** | `GPIO 37` |
| **R2** | `GPIO 3` | **D** | `GPIO 36` |
| **G2** | `GPIO 7` | **E** | `GPIO 21` |
| **B2** | `GPIO 11` | **LAT** | `GPIO 33` |
| **CLK** | `GPIO 34` | **OE** | `GPIO 35` |

### Required Display Calibration
To prevent left-border clipping and random pixel twinkling on the FlightWall Mini panel, include these three timing settings before `dma_display->begin()`:

```cpp
mxconfig.clkphase = false;
mxconfig.i2sspeed = HUB75_I2S_CFG::HZ_8M;
mxconfig.latch_blanking = 2;
```

---

## Step-by-Step Setup Guide

### 1. Verify Your USB-C Data Port
1. Open **Device Manager** (Windows) under **Ports (COM & LPT)**, or run `ls /dev/cu.*` in Terminal (Mac).
2. Connect a **verified USB data cable** (not a power-only charging cord) between your computer and the FlightWall Mini. *(Test the back USB-C port if your unit has two, as usually that one carries USB data.)*
3. Confirm **`USB Serial Device (COMx)`** appears.

### 2. Back Up Your Factory Firmware (Do Not Skip!)
Install Python and `esptool`, check your flash size, and save a complete backup before uploading custom code:

```bash
pip install esptool
esptool --port COM4 flash_id
esptool --port COM4 --baud 921600 read_flash 0x0 0x800000 flightwall_backup.bin
```
*(Replace `COM4` with your port, use `0x1000000` if `flash_id` reports a `16MB` chip, and put `python -m` in front if it does not work.  **Never share `flightwall_backup.bin` publicly**—it contains your saved Wi-Fi credentials and device keys.)*

#### Restoring Stock Firmware Anytime
Close Arduino IDE so the serial port is free, then run:
```bash
esptool --port COM4 --baud 921600 write_flash 0x0 flightwall_backup.bin
```

### 3. Configure Arduino IDE
1. **Board Package:** Open **Tools → Board → Boards Manager**, search for **`esp32`** (by Espressif Systems), and install it.
2. **Board Settings:**
   * **Board:** `ESP32S3 Dev Module`
   * **Port:** Your `COMx` port
   * **USB CDC On Boot:** `Enabled` *(keeps USB-C serial active for future uploads without opening the case)*
3. **Libraries** (**Sketch → Include Library → Manage Libraries**):
   * `ESP32 HUB75 LED MATRIX PANEL DMA Display` (by mrcodetastic)
   * `Adafruit GFX Library` (by Adafruit)
   * `ArduinoJson` (by Benoit Blanchon, **v7+**)

### 4. Customize & Upload
1. Open any `.ino` file from this repo in Arduino IDE (`snake/snake.ino` works immediately offline with no API keys required).
2. For `stock-ticker/stock-ticker.ino` and `nfl-scoreboard/nfl-scoreboard.ino`, enter your **Wi-Fi SSID/password** (and free [Finnhub API key](https://finnhub.io) for stocks, or your favorite NFL team abbreviations for the scoreboard).
3. Click **Upload**. Once flashed, unplug the data cable and power your FlightWall Mini from any standard **5V / 2A** wall adapter.

---

## Thanks & Credits

* **[pbarcio/flightwall-mini](https://github.com/pbarcio/flightwall-mini)** — For documenting the retail FlightWall Mini's internal Huidu HD-WF2 (`ESP32-S3`) controller and `128×64` panel layout.
* **[mattackerman808/flightwall](https://github.com/mattackerman808/flightwall)** — For demonstrating that retail FlightWall Mini firmware can be safely backed up, replaced with custom firmware, and restored anytime.
* **[mrcodetastic/ESP32-HUB75-MatrixPanel-DMA](https://github.com/mrcodetastic/ESP32-HUB75-MatrixPanel-DMA)** & **[HD-WF1-WF2-LED-MatrixPanel-DMA](https://github.com/mrcodetastic/HD-WF1-WF2-LED-MatrixPanel-DMA)** — For the ESP32-S3 HUB75 DMA driver library and HD-WF2 GPIO pin mapping.

