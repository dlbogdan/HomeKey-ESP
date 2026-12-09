---
title: "Setup"
weight: 2
---

# HomeKey-ESP setup

Set up the magnetic-latch firmware on your ESP32.

## 1. Download the Firmware

Use [HomeKey-ESP release assets](https://github.com/dlbogdan/HomeKey-ESP/releases)
for your target, if available. Otherwise, [build from source and flash with
`idf.py`](https://github.com/dlbogdan/HomeKey-ESP#building-from-source). Upstream
HomeKey-ESP32 and EQ3 binaries are different firmware.

* **`*.firmware.factory.bin`** is a merged image for first flash at `0x0`.
* **`*.firmware.ota.bin`** and **`littlefs.bin`** are the application and web
  filesystem images for [OTA updates](../updates).

## 2. Connect Your Hardware

Before flashing, you need to connect your NFC module (PN532, PN7161 or ST25R3916) to your ESP32 development board.

* **Using Jumper Wires:** If you're connecting the modules manually, refer to the [NFC Module Wiring](#21-nfc-module-wiring) section below. Ensure you connect the correct interface pins (SPI for PN532, SPI + IRQ/VEN for PN7161 or I2C for ST25R3916) and power (VCC/3V3, GND).
* **Using an Integrated PCB Board:** If you have an [Integrated PCB Board](../prerequisites#22-option-b---integrated-pcb-boards), connections are pre-wired. Simply select the corresponding hardware preset in the WebUI or Captive Portal.

### 2.1. NFC Module Wiring

> [!IMPORTANT]
> Both the ESP32 and the NFC module must share a common power supply and ground.

> [!NOTE]
> The default GPIO Pinout scheme can be seen in the WebUI [System section](../configuration#52-hardware-tab) where you can also assign other pins to be used instead.

#### 2.1.1. PN532 Module Wiring (SPI Mode)

> [!CAUTION]
> The PN532 must be configured for SPI mode.
> On standard red boards, ensure the DIP switch is set to `0` and `1` (left switch down towards 1, right switch up away from 2).
> ![PN532 SPI Mode](/images/IMG_4025.jpeg)

Default pinout table for ESP32 with PN532 over SPI:

| ESP32 Pin | PN532 Pin |
| :-------- | :-------- |
| VCC/3V3   | VCC       |
| GND       | GND       |
| GPIO18    | SCK       |
| GPIO19    | MISO      |
| GPIO23    | MOSI      |
| GPIO5     | SS        |

#### 2.1.2. PN7161 Module Wiring (SPI Mode)

PN7161 NFC controller communicate over SPI and require two additional control pins: **IRQ** (Interrupt Request) and **VEN** (Enable/Reset).

| ESP32 Pin | PN7161 Pin |
| :-------- | :---------------- |
| VCC/3V3   | VCC               |
| GND       | GND               |
| GPIO18    | SCK               |
| GPIO19    | MISO              |
| GPIO23    | MOSI              |
| GPIO5     | SS                |
| Configurable (e.g. GPIO4) | IRQ |
| Configurable (e.g. GPIO16)| VEN |


#### 2.1.3. ST25R3916 Wiring (I2C)

Default pinout table for ESP32 with ST25R3916 over I2C:

| ESP32 Pin | ST25R3916 Pin |
| :-------- | :---------------- |
| VCC/3V3   | VCC               |
| GND       | GND               |
| GPIO5     | SDA               |
| GPIO18    | SCL               |


#### 2.1.4. Integrated PCB Board Presets

When using an Integrated PCB or predefined layout, select the hardware preset in the Captive Portal or WebUI:

1. **@lollokara's board (ESP32-C3)** (SPI)
2. **CASmo-NFC** (SPI)
3. **CASmo-NFC-MB-ETH** (SPI)

## 3. Flash the Firmware

You can flash the firmware using command-line `esptool.py` or browser-based `esptool-js`.

{{< tabs items="esptool.py,esptool-js" >}}
{{< tab >}}

1. **Install esptool.py:**

    ```bash
    pip install esptool
    ```

2. **Connect ESP32:** Connect your ESP32 board to your computer via USB.
3. **Identify Serial Port:** Locate `/dev/ttyUSB0` or `/dev/ttyACM0` (Linux), `/dev/cu.usbserial-XXXX` (macOS), or `COMx` (Windows).
4. **Run Flash Command:**

    ```bash
    esptool.py --port YOUR_PORT write_flash 0x0 *.firmware.factory.bin
    ```

{{< /tab >}}
{{< tab >}}

1. Connect your ESP32 to your computer using USB.
2. Open [https://espressif.github.io/esptool-js/](https://espressif.github.io/esptool-js/) in any Chromium-based browser (e.g. Chrome/Brave/Edge).
3. Select your `*.firmware.factory.bin` file, set Flash Address to `0x0`, click **Connect**, then click **Program**.

> [!NOTE]
> If any issues, you can use the console section to retrieve the logs and reach out to help debug the issue and fix it.

{{< /tab >}}
{{< /tabs >}}

## 4. Wi-Fi Configuration & Initial Setup

After flashing, your HomeKey-ESP device is ready for initial configuration.

1. **Connect to Wi-Fi Access Point:** On first boot (or when no Wi-Fi credentials are saved), the device hosts an access point:
    * **SSID:** `HK_{XXXXXX}`
    * **Password:** `HomeKey$123$` (this can be changed from the configuration page)
2. **Access the Captive Portal:** If the operating system doesn't automatically open the captive portal, navigate to `http://192.168.4.1` in your web browser.
    * The pop-up only appears when the phone's connectivity probe (`captive.apple.com` on iOS, `connectivitycheck.gstatic.com` on Android) reaches the device. A phone with mobile data active may keep using the cellular route and say nothing at all; switching mobile data off for a moment, or **Forget This Network** and rejoining, brings the pop-up back.
    * Access point mode serves plain HTTP only. An `https://` address fails outright, so use the address above rather than any link that starts with `https://`.
3. **Configure Options:**
    * **Wi-Fi & HomeKit:** Scan and select Wi-Fi network, enter password, set 8-digit HomeKit pairing code, select HomeKey pass color (Tan, Gold, Silver, Black), and configure AP Access Point Password (`accessPointPassword`).
    * **Hardware Tab:** Select NFC reader type (PN532, PN7161 or ST25R3916) and presets, assign custom NFC GPIO pins (including IRQ and VEN for PN7161), configure Ethernet settings, and see strapping pin restrictions on conflicting assignments. Override strapping pin restrictions if required by custom hardware (`overrideStrappingRestriction`).
4. **Save & Connect:** Upon clicking "Save", the captive portal submits configuration diffs and connects to your Wi-Fi network. On successful connection, the interface displays the assigned network IP address before closing.

## 5. HomeKit Pairing

The default HomeKit pairing code is `466-37-726`. Once connected to your Wi-Fi network, open the Apple Home app, tap **Add Accessory**, and enter or scan the setup code.

## 6. Troubleshooting Common Setup Issues

* **Failed to connect during flashing:** Put board into bootloader mode manually (hold BOOT, tap RESET, release BOOT).
* **NFC Reader Not Detected:** Verify power connections and ensure DIP switch is set to SPI mode for PN532, or IRQ/VEN pins are correctly mapped for PN7161.
* **Strapping Pin Errors:** Assigning a strapping pin in the WebUI (chip-specific; e.g., GPIO 0 and 2 on standard ESP32) is rejected with an error unless `overrideStrappingRestriction` is enabled — use it only if your custom hardware requires it.

