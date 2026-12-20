# Bambuddy desk display

This is a small touch screen for your desk. It shows the status of your Bambu Lab printer.
It gets the data from [Bambuddy](https://github.com/maziggy/bambuddy), a self-hosted print manager.

The screen is a 2.8" SPI module (TPM40-2.8, ILI9341 display, XPT2046 touch).
The controller is an ESP32-S3-N16R8 board.

This project is a fork of
[bambuddy-esp32s3-es3c28p-display](https://github.com/BenjaminCs/bambuddy-esp32s3-es3c28p-display)
by BenjaminCs. The original firmware is for the LCDWIKI ES3C28P board.
This fork adds the TPM40-2.8 module on jumper wires, touch calibration and plain HTTP.

| Printing | Queue | Start a job |
|---|---|---|
| ![Printing](docs/screenshots/en_status.png) | ![Queue](docs/screenshots/en_queue.png) | ![Start a queued job](docs/screenshots/en_queue_item.png) |

The screenshots come from the real UI code (`tools/sim/render.sh`).

## What the display does

- It shows each active printer in Bambuddy as a tab in the header (a maximum of 4).
- The **Status** tab shows the state, the job name, the progress, the time left and the temperatures.
- The **Queue** tab shows the jobs that wait. Tap a job to start it.
- The **Filament** tab shows each AMS slot: the color, the material, a bar and the grams left. It also shows the AMS humidity.
- The Filament tab marks the slot that prints now. The bar is orange below 250 g and red below 100 g.
- The Filament tab checks the next job. It shows if the AMS has enough filament for each color of the job.
- During a print, the **Status** tab shows if the print will finish. If a spool is too short, it shows the progress (%) where the spool becomes empty.
- The header icon shows the connection. Green is OK. Orange means that Bambuddy does not answer. Red means no Wi-Fi.
- The screen dims after 1 minute. The backlight goes off after 2 minutes. A tap turns it on again.
- The tap that turns the screen on does not push a button.

### Filament checks need the print file

The filament checks use the sliced file of the print. Bambuddy has this file only in these conditions:

- You send the print to a Bambuddy **virtual printer** in Bambu Studio or OrcaSlicer, then you start it in Bambuddy.
- You export the sliced file (**Export plate sliced file**), upload it in Bambuddy, and print it from there.

Notes for the virtual printer:

- Set the printer to **LAN Only** with **Developer Mode** on. Without Developer Mode, Bambuddy cannot start prints.
- Use **queue** mode. The slicer then sends the file to the Bambuddy queue, and the job waits for **Start**.
- The access code of the virtual printer is the access code of the real printer. Bambuddy sets it.
- Bambu Studio and OrcaSlicer connect only to printers with a known certificate. Run the certificate script from Bambuddy (Virtual Printer settings) one time. Run it again after a slicer update.

If you use **Print** in Bambu Studio, the printer keeps the file in its internal memory, and Bambuddy cannot read it.
The display then shows only the grams of the slot that prints now.

Bambuddy subtracts the used grams when a print ends. During a print, the grams on the display are the grams at the start of the print.

| Filament tab | Next job is too short | Print will not finish |
|---|---|---|
| ![Filament](docs/screenshots/en_filament.png) | ![Next job short](docs/screenshots/en_filament_multi.png) | ![Runs out](docs/screenshots/en_print_short.png) |

## Parts

| Part | Notes |
|---|---|
| ESP32-S3-N16R8 board (DevKitC type) | 16 MB flash, 8 MB PSRAM |
| 2.8" TFT SPI 240x320 V1.2 module (TPM40-2.8) | ILI9341 display, XPT2046 touch |
| 14 jumper wires (female to female) | Use short wires |
| USB cable (data, not only power) | |
| A computer that runs Bambuddy on your network | Tested with Bambuddy on Unraid |
| 2.4 GHz Wi-Fi | The ESP32-S3 has no 5 GHz radio |

## Wiring

```
  Display module        ESP32-S3
  --------------        --------
  VCC          ------>  3V3
  GND          ------>  GND
  CS           ------>  GPIO 10
  RESET        ------>  GPIO 8
  DC           ------>  GPIO 9
  SDI (MOSI)   ------>  GPIO 11
  SCK          ------>  GPIO 12
  LED          ------>  GPIO 7
  SDO (MISO)            (do not connect)

  T_CLK        ------>  GPIO 4
  T_CS         ------>  GPIO 14
  T_DIN        ------>  GPIO 5
  T_DO         ------>  GPIO 6
  T_IRQ        ------>  GPIO 21
```

> **CAUTION: Do not connect SDO.**
> The SDO pin of this module disturbs the data line. The screen then shows color lines or stays white.

The touch chip has its own 5 wires. The firmware reads it with software SPI (bit-bang).
On the shared hardware SPI bus, the touch values were bad.

## Setup

### 1. Make a Bambuddy API key

1. Open Bambuddy and go to **Settings > API keys**.
2. Make a new key.
3. Give the key these permissions: **read status**, **queue** and **control printer**.
4. Turn off all other permissions.
5. Copy the key. You will use it in step 2.

[docs/BAMBUDDY_API.md](docs/BAMBUDDY_API.md) shows the API calls that the firmware uses.

### 2. Write your settings

1. Copy the example file:
   ```bash
   cp include/secrets.example.h include/secrets.h
   ```
2. Open `include/secrets.h`.
3. Write your Wi-Fi name and password. Upper case and lower case letters in the Wi-Fi name are different.
4. Write the IP address of Bambuddy in `BAMBUDDY_HOST`, for example `192.168.1.141`.
5. Write the API key and an OTA password.
6. If Bambuddy uses plain HTTP on your home network, remove the `//` before `#define BAMBUDDY_HTTP_PORT 8000`.

Git does not keep `include/secrets.h`. Your passwords stay on your computer.

> **WARNING: Use plain HTTP only on your home network.**
> HTTP does not encrypt the API key.

### 3. Build and flash

The firmware uses [PlatformIO](https://platformio.org/). These build environments are for the TPM40-2.8 module:

| Environment | Use |
|---|---|
| `tpm40` | The normal firmware, flashed over USB |
| `tpm40-cal` | A color test, then the touch calibration at each start |
| `tpm40-ota` | The normal firmware, flashed over Wi-Fi |

Do not use the environments `usb` and `ota` for this module. They are for the original ES3C28P board.

1. Connect the USB cable to the **UART** port of the board (the port with the USB-serial chip).
2. Flash the calibration firmware:
   ```bash
   pio run -e tpm40-cal -t upload
   ```

You can also use Docker. Then you do not install PlatformIO:

```bash
docker run --rm --device /dev/ttyACM0 \
  -v "$HOME/.cache/pio-docker":/root/.platformio -v "$PWD":/proj -w /proj \
  python:3.12-slim sh -c 'pip install -q platformio==6.1.18 && pio run -e tpm40-cal -t upload'
```

> **WARNING: Do not give the file `firmware-merged.bin` to other persons.**
> It contains your Wi-Fi password and API key.

### 4. Calibrate the touch

1. Start the board with the `tpm40-cal` firmware.
   The screen shows red, green and blue, and then "TEST".
2. Wait until the screen shows "Touch calibration" and a yellow cross.
3. Push the center of the cross with a fingernail or the back of a pen.
4. Hold it until the next cross comes.
5. Do steps 3 and 4 for all 4 crosses.
   The screen shows "Calibration saved".
6. Flash the normal firmware:
   ```bash
   pio run -e tpm40 -t upload
   ```

The board keeps the calibration in its flash memory (NVS). You do the calibration one time only.
If the taps go to the wrong place, do the calibration again.

### 5. Updates over Wi-Fi

```bash
OTA_PASSWORD=<from secrets.h> pio run -e tpm40-ota -t upload --upload-port <display IP>
```

## Troubleshooting

| Problem | Cause and repair |
|---|---|
| The screen stays white | The SPI clock is too fast for jumper wires. Keep `freq_write` at 10 MHz in `src/board_tpm40.h`. Also make sure that all wires are tight. |
| The screen shows color lines | SDO is connected. Remove the SDO wire. |
| The screen became white during a test | A wire became loose. Push all wires in at the two ends. |
| The Wi-Fi icon stays red | The Wi-Fi name or password is wrong, or the network is 5 GHz only. Examine the upper case letters in the name. |
| The touch does not react | Make sure that T_CLK, T_DIN, T_DO, T_CS and T_IRQ go to GPIO 4, 5, 6, 14 and 21. |
| The taps go to the wrong place | Do the calibration again with `tpm40-cal`. The firmware finds swapped axes automatically. |
| There is no serial log | The TPM40 builds write the log to the UART port at 115200 baud. Connect the cable to that port. |

To see each touch in the log, add `-DTOUCH_DEBUG` to `build_flags` of `[env:tpm40]`.

## Project files

```
platformio.ini         build environments (tpm40, tpm40-cal, tpm40-ota, usb, ota)
include/
  secrets.example.h    settings template; copy it to secrets.h (git does not keep it)
  lv_conf.h            LVGL 9 settings
src/
  main.cpp             display, touch, LVGL, OTA, dimming, touch calibration
  board.h              pins and driver settings for the ES3C28P board
  board_tpm40.h        pins, driver settings and touch reading for the TPM40-2.8 module
  net.cpp / net.h      Wi-Fi and the Bambuddy API client
  ui.cpp / ui.h        LVGL screens and actions
  ui_strings.h         all UI text (English; a Hungarian option comes from the original project)
  certs.h              root certificates for HTTPS
tools/sim/             a simulator that makes UI screenshots without hardware
docs/HARDWARE.md       notes about the original ES3C28P board
docs/BAMBUDDY_API.md   the Bambuddy API calls that the firmware uses
```

## Status

The TPM40 build works on an ESP32-S3-N16R8 with a TPM40-2.8 module on jumper wires.
It shows a Bambu Lab P2S with an AMS 2 Pro.
The display, the touch and the Wi-Fi were tested on this hardware.
The `tpm40-ota` update was not tested on hardware yet.

## License

[AGPL-3.0-or-later](LICENSE), the same license as the original project and Bambuddy.
If you give a changed version to other persons, you must also give them the source code.
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) shows the licenses of the fonts and libraries.

## Credits

- [BenjaminCs](https://github.com/BenjaminCs/bambuddy-esp32s3-es3c28p-display): the original firmware
- [Bambuddy](https://github.com/maziggy/bambuddy)
- [LVGL](https://lvgl.io), [LovyanGFX](https://github.com/lovyan03/LovyanGFX), [ArduinoJson](https://arduinojson.org)
