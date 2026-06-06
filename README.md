# bike-hud

A tiny cycling head unit for the **M5StickC Plus** (ESP32). It acts as a BLE
central, subscribes to a cycling power meter and a heart-rate strap, and shows
live **power** and **heart rate** on the screen.

It connects to standard Bluetooth GATT sensors:

| Sensor       | Service              | Characteristic (notify)        |
| ------------ | -------------------- | ------------------------------ |
| Power meter  | Cycling Power `0x1818` | Cycling Power Measurement `0x2A63` |
| Heart rate   | Heart Rate `0x180D`    | Heart Rate Measurement `0x2A37`    |

Any standard power meter and HR strap (e.g. Polar) that advertises its service
UUID will work.

## Screens & buttons

**HUD** (default) — `PWR` / `HR` status + battery up top, big POWER (W) and
HEART (BPM) below.

- **A** — force reconnect
- **B** — open Settings

**Settings** — adjustable backlight brightness (5 steps, saved to flash),
which sensors are connected (name or BLE address), and battery level.

- **A** — cycle brightness
- **B** — back to HUD

## Architecture

- **NimBLE-Arduino** for the BLE central role (handles both sensor connections).
- BLE scan/connect runs on its **own FreeRTOS task pinned to core 0** — the
  blocking `connect()` never stalls the UI. `loop()` (core 1) only reads buttons
  and draws.
- Tuned for low power: 80 MHz CPU, passive scan, 0 dBm TX, relaxed connection
  intervals. The ~120 mAh internal battery is small — for real rides, run it
  off USB.

## Build & flash

[PlatformIO](https://platformio.org/) targets the M5StickC Plus out of the box:

```bash
pio run -t upload
```

## Notes / limitations

- It connects to the **first** device advertising each service — fine solo, but
  in a crowd it could grab someone else's sensor. Pinning to specific device
  addresses is a planned improvement.
- With passive scanning, a sensor's name may show as its Bluetooth address (the
  name is sometimes only sent in a scan response).
