# EQM: firmware framework and server for a low-cost environmental quality monitor

This repository accompanies the paper *Developing, Calibrating, and Deploying a Low-Cost Environmental
Quality Monitor Built from Off-the-Shelf Components: Lessons from Iterative Design and Field Operation*
(P. Vats and S. Patel). It contains:

- **`firmware/`**: the ESP32 firmware framework for data acquisition, local storage, and retransmission;
- **`server/`**: a server that receives the records and stores them in InfluxDB.

Not included: sensor-specific code (the firmware has placeholder functions for it), the PCB design, and the
web dashboard. These are available from the authors on reasonable request.

## How it works

The firmware runs two FreeRTOS tasks on the two cores of the ESP32:

1. **Measurement task (core 1).** At a fixed interval (3 s by default) it reads the sensors, timestamps the
   record with a DS3231 real-time clock that is set from an NTP server at start-up, appends the record to a
   daily file on the SD card, and sends it to the server over HTTPS (`POST /upload`). A record that cannot
   be sent is added to a queue file on the SD card.
2. **Retransmission task (core 0).** Whenever the network is available, it sends the queued records one by
   one (`POST /sync`), without interrupting measurements. Its progress is stored as a byte-offset pointer on
   the SD card, so records already sent are not sent again after a restart. The queue is compacted once
   1 MB of it has been resent, and it is cleared if more than 100 MB is waiting (about a month of complete
   outage at a 3 s interval); those records then remain only in the daily files.

Access to the SD card is shared between the two tasks with a mutex. A 120 s watchdog restarts the device if
a task stops responding, the device restarts every hour after releasing the SD card, and a local event log
on the SD card is rotated at 512 KB.

## Record format

One line of text per record, sent as the body of the HTTP request and also stored on the SD card:

```
STATION_ID,YYYY-MM-DD HH:MM:SS,value1,value2,...
```

The values follow the field list `FIELD_NAMES` in the firmware (default:
`pm1,pm2_5,pm10,co2,co,voc,temperature,humidity,wind_speed,noise`). A value that could not be read is
written as `NaN`. The server must use the same field list (`FIELDS`).

## Firmware

1. Install the Arduino IDE with the ESP32 boards package, and the libraries **RTClib** (Adafruit) and
   **NTPClient**.
2. Copy `firmware/EQM_firmware/config.example.h` to `config.h` in the same folder and enter your station
   name, Wi-Fi, server address, station key, time offset, and SD-card pin.
3. Fill in the functions in the section **SENSOR PLACEHOLDERS** of `EQM_firmware.ino` for your sensors, and
   adjust `FIELD_NAMES` if you measure different quantities.
4. Build and upload to an ESP32 board with a DS3231 RTC (I2C) and an SD-card module (SPI) connected.

## Server

Requires Python 3.10+ and an InfluxDB 2.x bucket.

```
cd server
pip install -r requirements.txt
cp .env.example .env      # then edit .env
python server.py
```

For use with stations, run it behind an HTTPS reverse proxy (or a WSGI server such as gunicorn behind one).
Each record is stored as one point of the measurement `readings` with the tags `station` and `source`
(`upload` or `sync`), one field per measured value, and the record's timestamp.

## Security notes

- Set the same long random `STATION_KEY` in the firmware and on the server: records without the right key
  are refused (HTTP 403).
- The firmware encrypts its connection but does not verify the server's certificate
  (`client.setInsecure()`). To verify it as well, add your server's CA certificate with `setCACert()`.
- `config.h` and `.env` hold your settings and are excluded by `.gitignore`.

## License

MIT; see `LICENSE`. If you use this code, please cite the paper (see `CITATION.cff`).
