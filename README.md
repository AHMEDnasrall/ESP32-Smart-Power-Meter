<div align="center">
  <img src="images/resized-image.png" width="100%" alt="ESP32 Smart Power Meter">
</div>

---

# ESP32 Bench PSU Monitor

**Real-time DC voltage, current, and power monitoring using ESP32 and
INA219.**

A custom embedded monitoring system built with ESP32, C++, the INA219
current/voltage sensor, Wi-Fi, and a WebSocket-based telemetry
interface. The firmware measures electrical parameters, supports
current-zero and shunt calibration, stores calibration values in ESP32
non-volatile storage, and streams live measurements to a web dashboard.

> **Project status:** Hardware prototype and firmware project. Add your
> own project, schematic, and PCB photos to the `Images/` folder and
> update the image paths below.

------------------------------------------------------------------------

## Project Overview

The ESP32 Bench PSU Monitor is designed to monitor a DC power supply or
DC load path and report:

-   **Voltage (V)**
-   **Current (A)**
-   **Power (W)**

The ESP32 reads voltage and shunt measurements from an INA219 module,
processes the readings in firmware, and broadcasts telemetry over Wi-Fi
using WebSocket.

The project is built around a practical embedded workflow: sensor
interfacing, measurement processing, calibration, persistent
configuration, asynchronous networking, and a browser-based monitoring
interface.

## Main Features

-   Real-time DC voltage, current, and power measurement.
-   ESP32 firmware written in C++ using the Arduino framework.
-   INA219 sensor communication over I²C (`0x40`).
-   128-sample INA219 averaging configuration.
-   Exponential moving-average filtering for voltage and current.
-   Configurable shunt resistance.
-   Runtime shunt calibration using a known reference current.
-   Current zero-offset calibration.
-   Calibration values stored in ESP32 NVS using `Preferences`.
-   Automatic zero calibration at startup when the measured bus voltage
    is below the configured input threshold.
-   Wi-Fi setup using WiFiManager.
-   Asynchronous HTTP server and WebSocket telemetry.
-   JSON status endpoint and serial diagnostics.
-   Watchdog support.
-   GPIO status LED.

## Hardware

  Part                           Description
  ------------------------------ --------------------------------------
  Microcontroller                ESP32 development board (`esp32dev`)
  Measurement module             INA219 I²C voltage/current sensor
  INA219 I²C address             `0x40`
  Physical shunt marking         `R010`
  Shunt marking nominal value    `0.01 Ω`
  Firmware default shunt value   `0.04184 Ω` (`SHUNT_DEFAULT`)
  Input pull-down resistor       `100 kΩ` between VIN+ and GND
  Status LED                     ESP32 GPIO 2
  Zero-calibration button        ESP32 BOOT button, GPIO 0

### Shunt value and calibration

The INA219 module uses a replacement shunt marked **R010** (nominally
**0.01 Ω**).

The current firmware defines `SHUNT_DEFAULT` as **0.04184 Ω**. The
active shunt value is loaded from ESP32 NVS when a previously calibrated
value is available; otherwise, the firmware default is used. The
firmware also provides a runtime shunt-calibration routine that
calculates a value from a known reference current and saves the result
in NVS.

**Important:** The physical shunt marking, firmware default, and saved
runtime calibration value are separate pieces of information. Check the
active `shunt_ohms` value reported by the device before relying on
current readings. Calibration does not increase the safe current
capability of the INA219 module, shunt, PCB, connectors, or wiring.

### Input pull-down resistor

A **100 kΩ** resistor is connected between the measured positive input
(`VIN+`) and GND. It provides a discharge/pull-down path to help prevent
the input node from remaining electrically floating after the external
supply is disconnected.

The firmware uses a minimum input-voltage threshold of **0.5 V**. Below
this threshold, voltage, current, and power readings are treated as
zero.

## Wiring

### ESP32 to INA219

  INA219 pin   ESP32 / circuit connection
  ------------ --------------------------------------------------
  VCC          3.3 V logic supply
  GND          Common GND
  SDA          GPIO 21
  SCL          GPIO 22
  VIN+         Positive supply input, before the shunt
  VIN−         Positive output toward the load, after the shunt

The INA219 is placed in series with the positive side of the measured
circuit. The ESP32, INA219, and measured circuit must use the
appropriate common ground reference.

### GPIO assignments

  Function             GPIO Behavior
  ------------------ ------ -----------------------------------
  I²C SDA                21 INA219 data
  I²C SCL                22 INA219 clock
  Zero calibration        0 Hold BOOT for at least 2 seconds
  Wi-Fi status LED        2 Indicates Wi-Fi connection status

There is no OLED display and no separate GPIO 23 Wi-Fi setup button in
the current firmware.

## Firmware Details

### Measurement processing

The firmware reads:

-   INA219 bus voltage.
-   INA219 shunt voltage.

It then calculates the input voltage and current using the active
shunt-resistance value. Power is calculated from the filtered voltage
and current.

The firmware applies exponential moving-average filtering with:

-   `V_ALPHA = 0.30`
-   `I_ALPHA = 0.30`

The minimum input-voltage threshold is:

-   `MIN_VOLTAGE_V = 0.5 V`

The firmware also defines software warning thresholds:

-   `MAX_VOLTAGE_V = 25.0 V`
-   `MAX_CURRENT_A = 8.0 A`

These thresholds set over-voltage and over-current status flags in
telemetry. **They are monitoring thresholds only; they do not disconnect
the load or provide hardware over-current/over-voltage protection.**

### INA219 configuration

The firmware configures the INA219 for:

-   32 V bus-voltage range.
-   ±320 mV shunt-voltage range.
-   128-sample bus and shunt averaging.
-   Continuous shunt and bus measurement.

The I²C clock is configured to 400 kHz in the current firmware.

### Calibration

**Current zero calibration**

-   Disconnect the load or ensure the measured current is zero before
    calibrating.
-   Hold the ESP32 BOOT button (GPIO 0) for at least 2 seconds, or use
    the `/zero` HTTP endpoint / WebSocket command.
-   The firmware averages 200 shunt readings.
-   The resulting zero offset is saved in NVS and retained across
    restarts.

**Shunt calibration**

-   Apply a known reference current through the measurement path.
-   Provide the reference current to the calibration routine.
-   The firmware averages 50 shunt-voltage readings, calculates the
    shunt resistance, and saves the result in NVS.
-   The reference current must be at least 0.010 A.
-   The accepted calculated resistance range in the firmware is 0.001 Ω
    to 1.0 Ω.

The stored shunt value and zero offset remain available after reboot.
Resetting calibration restores the firmware defaults.

### Startup behavior

At startup, the firmware loads the saved shunt resistance and zero
offset from NVS. It checks the INA219 bus voltage:

-   If the voltage is below `0.5 V`, it performs automatic zero
    calibration.
-   If a voltage is detected, it keeps the saved zero offset.

## Wi-Fi and Network Interface

WiFiManager is used for network setup. The configuration portal SSID is:

``` text
PSU-MONITOR-SETUP
```

After connecting to Wi-Fi, the ESP32 starts an asynchronous HTTP server
on port `80`.

### HTTP endpoints

  -----------------------------------------------------------------------
  Endpoint                            Purpose
  ----------------------------------- -----------------------------------
  `/`                                 Firmware identification

  `/status`                           Current readings and diagnostic
                                      values as JSON

  `/zero`                             Queue current zero calibration

  `/calibrate?ref=<amps>`             Queue shunt calibration using a
                                      reference current

  `/reset-cal`                        Restore calibration defaults

  `/resetwifi`                        Clear saved Wi-Fi settings and
                                      restart
  -----------------------------------------------------------------------

### WebSocket

The WebSocket endpoint is:

``` text
ws://<ESP32-IP>/ws
```

The firmware streams JSON telemetry containing fields such as:

  Field          Description
  -------------- ------------------------------------
  `v`            Filtered voltage in volts
  `i`            Filtered current in amperes
  `p`            Calculated power in watts
  `raw_i`        Raw calculated current
  `bus_v`        INA219 bus voltage
  `shunt_mv`     INA219 shunt voltage in millivolts
  `zero_a`       Active current zero offset
  `shunt_ohms`   Active shunt-resistance value
  `ov`           Voltage warning flag
  `oc`           Current warning flag
  `ts`           ESP32 uptime in milliseconds

Supported WebSocket commands include:

``` json
{"cmd":"zero"}
{"cmd":"reset_cal"}
{"cmd":"calibrate","ref_a":1.0}
{"cmd":"ping"}
```

Replace the example reference current with the known current actually
applied during calibration.

## Web Dashboard and OBS

The firmware provides WebSocket telemetry for a browser-based dashboard.
Place the dashboard HTML file in the repository's `Web/` directory.

If the dashboard connects directly to the ESP32, configure its WebSocket
host to match the ESP32's current IP address:

``` text
ws://<ESP32-IP>/ws
```

For OBS Studio, the dashboard can be added as a Browser Source. Use the
dashboard's own instructions for its required dimensions and
local-file/network settings.

> The dashboard HTML file is maintained separately from the firmware
> source. Add the final tested HTML file to `Web/` before publishing the
> complete repository.

## Software Requirements

The project uses PlatformIO with the ESP32 Arduino framework.

### PlatformIO configuration

  Setting          Value
  ---------------- ---------------
  Environment      `esp32dev`
  Platform         `espressif32`
  Board            `esp32dev`
  Framework        `arduino`
  Serial monitor   `115200` baud
  Upload speed     `921600`

### Dependencies

The dependencies are declared in `platformio.ini`:

-   Adafruit INA219
-   WiFiManager
-   AsyncTCP (ESP32Async)
-   ESPAsyncWebServer (ESP32Async)
-   ArduinoJson

## Build and Upload

1.  Install Visual Studio Code and PlatformIO.
2.  Open the project folder in VS Code.
3.  Connect the ESP32 development board over USB.
4.  Confirm the correct serial port is selected.
5.  Build the project.
6.  Upload the firmware.
7.  Open the Serial Monitor at `115200` baud.
8.  Connect the ESP32 to Wi-Fi using the WiFiManager portal if required.
9.  Open the device IP address or `/status` endpoint to verify
    operation.

## Repository Structure

The following is a suggested layout. Keep the folder names consistent
with the files you actually upload.

``` text
ESP32-Bench-PSU-Monitor/
├── src/
│   └── main.cpp
├── Web/
│   └── dashboard.html
├── Images/
│   ├── project-overview.jpg
│   ├── schematic.png
│   ├── pcb-layout.png
│   └── pcb-3d-view.png
├── platformio.ini
├── README.md
└── .gitignore
```

## Project Images

Add your own real project images to `Images/`, then uncomment or update
the paths below.

```{=html}
<!--
### Completed hardware
![Project hardware](Images/project-overview.jpg)

### Schematic
![Circuit schematic](Images/schematic.png)

### PCB layout
![PCB layout](Images/pcb-layout.png)

### PCB 3D view
![PCB 3D view](Images/pcb-3d-view.png)
-->
```
## Safety Notes

-   This project is intended for low-voltage DC measurement only.
-   The `25 V` and `8 A` firmware values are software warning
    thresholds, not certified operating ratings or protection limits.
-   The INA219 module, shunt resistor, PCB copper, connectors, wires,
    and solder joints each have their own electrical and thermal limits.
-   Do not assume that the R010 shunt modification makes the complete
    module safe for 8 A continuous operation.
-   Verify the actual shunt resistance and its power rating before
    high-current testing.
-   Use suitable external fuses and protection circuitry for the power
    source and load.
-   Disconnect power before changing wiring or hardware.
-   Never connect the measured supply voltage directly to ESP32 GPIO
    pins.

## Author

**Ahmed Nasrallah**\
Embedded Systems & Electronics

This project demonstrates practical work with ESP32 firmware, C++,
sensor interfacing, I²C communication, calibration routines,
non-volatile storage, asynchronous networking, and PCB development.

------------------------------------------------------------------------

# النسخة العربية

## نبذة عن المشروع

**ESP32 Bench PSU Monitor** هو نظام مدمج لمراقبة دوائر ومصادر تغذية
التيار المستمر DC باستخدام ESP32 وحساس INA219.

يقيس المشروع:

-   الجهد بالفولت (V).
-   التيار بالأمبير (A).
-   القدرة بالوات (W).

يقرأ ESP32 بيانات الجهد وفرق الجهد على الشنت من INA219، ثم يعالج
القراءات ويرسلها لحظيًا عبر Wi-Fi باستخدام WebSocket إلى واجهة Dashboard.

## المميزات

-   قياس الجهد والتيار والقدرة لحظيًا.
-   برمجة ESP32 باستخدام C++ وArduino Framework.
-   الاتصال بحساس INA219 عبر I²C على العنوان `0x40`.
-   متوسط قياسات داخلي 128 عينة.
-   فلترة القراءات لتقليل التذبذب.
-   معايرة مقاومة الشنت باستخدام تيار مرجعي معلوم.
-   معايرة صفر التيار.
-   حفظ قيم المعايرة في ذاكرة NVS داخل ESP32، بحيث تظل موجودة بعد إعادة
    التشغيل.
-   إعداد Wi-Fi باستخدام WiFiManager.
-   HTTP Server وWebSocket لإرسال البيانات.
-   عرض بيانات التشخيص على Serial Monitor.
-   Watchdog لمراقبة تنفيذ البرنامج.

## الهاردوير

  المكون                             التفاصيل
  ---------------------------------- -------------------------
  المتحكم                            ESP32 Development Board
  حساس القياس                        INA219
  عنوان I²C                          `0x40`
  علامة مقاومة الشنت                 `R010`
  القيمة الاسمية للشنت حسب العلامة   `0.01 Ω`
  القيمة الافتراضية في الفيرموير     `0.04184 Ω`
  مقاومة Pull-down                   `100 kΩ` بين VIN+ وGND
  لمبة الحالة                        GPIO 2
  زر Zero Calibration                زر BOOT على GPIO 0

**ملاحظة الشنت:** الكود الحالي يعرّف `SHUNT_DEFAULT` بقيمة `0.04184 Ω`.
إذا كانت هناك قيمة معايرة محفوظة في NVS، يستخدمها البرنامج بدلًا من
القيمة الافتراضية. لذلك يجب مراجعة قيمة `shunt_ohms` الفعلية قبل
الاعتماد على قراءة التيار.

## التوصيلات

  INA219   التوصيل
  -------- ----------------------------
  VCC      3.3V
  GND      GND مشترك
  SDA      GPIO 21
  SCL      GPIO 22
  VIN+     موجب مصدر الطاقة قبل الشنت
  VIN−     موجب الحمل بعد الشنت

مقاومة `100 kΩ` موصلة بين `VIN+` و`GND` لتوفير مسار Pull-down وتفريغ
للجهد بعد فصل مصدر الطاقة.

لا توجد شاشة OLED في النسخة الحالية، ولا يوجد زر منفصل لإعداد Wi-Fi على
GPIO 23.

## المعايرة

**Zero Calibration:** يتم فصل الحمل أو التأكد من عدم مرور تيار، ثم الضغط
على زر BOOT لمدة ثانيتين على الأقل. يأخذ البرنامج 200 قراءة، ويحسب
متوسطها، ثم يحفظ قيمة Zero Offset في NVS.

**Shunt Calibration:** يتم تمرير تيار مرجعي معلوم، ثم إرسال قيمته إلى
روتين المعايرة. يأخذ البرنامج 50 قراءة لجهد الشنت، ويحسب قيمة المقاومة،
ثم يحفظها في NVS. أقل تيار مرجعي مقبول هو `0.010 A`.

## حدود القياس والتنبيه

القيم المعرفة في الفيرموير:

-   الحد الأدنى لاكتشاف وجود دخل: `0.5 V`.
-   حد تنبيه الجهد: `25 V`.
-   حد تنبيه التيار: `8 A`.

حدود 25V و8A هي حدود تنبيه برمجية فقط، وليست دائرة فصل أو حماية فعلية.
يجب التأكد من تحمل الموديول والشنت ومسارات النحاس والأسلاك والكونكتورات
قبل التشغيل على تيارات مرتفعة.

## إعداد البرمجة

المشروع يستخدم PlatformIO:

-   Board: `esp32dev`
-   Framework: `arduino`
-   Serial Monitor: `115200`
-   Upload Speed: `921600`

المكتبات المطلوبة موجودة في `platformio.ini`:

-   Adafruit INA219
-   WiFiManager
-   AsyncTCP
-   ESPAsyncWebServer
-   ArduinoJson

## واجهة الويب

يتم إرسال البيانات من خلال WebSocket على المسار:

``` text
ws://<ESP32-IP>/ws
```

يمكن إضافة ملف Dashboard النهائي داخل مجلد `Web/`، واستخدامه كـ Browser
Source داخل OBS Studio بعد ضبط عنوان IP الخاص بالـ ESP32.

## المطور

**Ahmed Nasrallah**\
Embedded Systems & Electronics

المشروع يجمع بين Embedded C++، وESP32، وقراءة الحساسات عبر I²C، ومعايرة
القياسات، وحفظ الإعدادات، والاتصال اللاسلكي، وتصميم لوحات PCB.
