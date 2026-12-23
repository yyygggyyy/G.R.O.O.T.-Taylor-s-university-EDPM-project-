# EDPM_GROOT Perfboard Circuit Diagram

Built from `src/config.h`, `src/main.cpp` and `src/motor.cpp`.
Items marked **TBD** are not in the firmware. Confirm them before soldering.

---

## 1. ESP32-S3 hub (gen4-ESP32-S3 R8N16)

```
                        ESP32-S3 (gen4)
  GPIO2   ----  Endstop TOP  (switch to GND)     GPIO12 ----  A4988 STEP
  GPIO11  ----  Endstop BOTTOM (switch to GND)   GPIO13 ----  A4988 DIR
  GPIO16  ----  E-stop NC (to GND, disabled)     GPIO14 ----  A4988 ENABLE
                                                 
  GPIO4   ----  DS18B20 DATA  (4.7k to 3V3)      GPIO5  ----  DHT22 DATA
  GPIO6   ----  TDS module AO                    GPIO7  ----  Water level module S
  GPIO8   ----  I2C SDA (BH1750, INA219)        GPIO9  ----  I2C SCL (BH1750, INA219)
  GPIO10  ----  Battery divider midpoint (ADC1)

  3V3 ----> sensor VCC, A4988 VDD          GND ----> every module GND (common ground)
  5V  ----> A4988 / camera supply (TBD)
```

---

## 2. Pin-by-pin connections

| GPIO | Function | Connect to | Notes |
|---|---|---|---|
| 2 | Endstop TOP | Switch between GPIO2 and GND | Internal pull-up. No external resistor. Pressed = LOW. |
| 4 | DS18B20 DATA | DATA | 4.7 kΩ from DATA to 3V3. VDD to 3V3, GND to GND. |
| 5 | DHT22 DATA | DATA (module pin 2) | VCC to 3V3, GND to GND. Use a 10 kΩ pull-up if the module has none. |
| 6 | TDS meter | AO (analog out) | Module VCC to 3V3, GND to GND. Use ADC1 pins only. |
| 7 | Red water level | S (signal) | Module VCC to 3V3, GND to GND. |
| 8 | I2C SDA | BH1750 SDA, INA219 SDA | 4.7 kΩ pull-up to 3V3 if the breakouts don't have one. |
| 9 | I2C SCL | BH1750 SCL, INA219 SCL | Same pull-up as SDA. |
| 10 | Battery sense | Divider midpoint | Pack+ → 100 kΩ → GPIO10 → 100 kΩ → GND. 100 nF from GPIO10 to GND. |
| 11 | Endstop BOTTOM | Switch between GPIO11 and GND | Internal pull-up. Pressed = LOW. |
| 12 | A4988 STEP | STEP | |
| 13 | A4988 DIR | DIR | |
| 14 | A4988 ENABLE | ENA (active LOW) | LOW = driver on. |
| 16 | E-stop | NC mushroom button to GND | Internal pull-up. Leave `ESTOP_ENABLED 0` until installed. |

---

## 3. Power and ground

| Net | From | To | Notes |
|---|---|---|---|
| BATT+ | 1S Li-ion pack + | BMS B+ | |
| PACK+ | BMS P+ | Battery divider (GPIO10), loads (TBD) | Output of the protected pack. |
| PACK− / GND | BMS B− | **Common GND** | All modules, the ESP32 GND and the A4988 GND must share this node. |
| Solar + | Solar panel + | MPPT input (TBD) | |
| Solar − | Solar panel − | MPPT input − (TBD) | |
| Solar sense | INA219 VIN+ / VIN− | Series in the solar line (TBD) | Put the INA219 shunt between the panel and the MPPT. |
| Booster 2 | TBD | TBD | Not in firmware. Confirm its input, output and load. |
| VMOT | Motor supply + (TBD) | A4988 VMOT | 8–35 V. Place a 100 µF electrolytic across VMOT and GND. |
| Motor GND | Motor supply − | A4988 GND | Must also join the common GND. |
| Camera 5V | 5V rail (TBD) | ESP32-CAM 5V / GND | The camera has no GPIO link to the S3. It sends photos over WiFi. |

---

## 4. A4988 stepper driver

| A4988 pin | Connect to | Notes |
|---|---|---|
| VDD | 3V3 | Logic supply. |
| GND (logic) | Common GND | |
| VMOT | Motor supply + | 100 µF across VMOT–GND. |
| GND (power) | Motor supply − | |
| 1A, 1B, 2A, 2B | NEMA 17 coils | Find the coil pairs with a multimeter. Swap one pair if the motor runs erratically. |
| STEP | GPIO12 | |
| DIR | GPIO13 | Direction; the firmware's `MOTOR_UP_DIR` is LOW. |
| ENABLE | GPIO14 | Active LOW. |
| MS1, MS2, MS3 | VDD (all HIGH) | 1/16 microstep (3200 steps/rev). |
| RESET | SLEEP (tied together), then to VDD | Keeps the driver awake. |

---

## 5. Sensor modules

| Module | Signal | Supply | Pull-ups / caps |
|---|---|---|---|
| DHT22 | GPIO5 | 3V3 | 10 kΩ DATA–VCC if not on the module |
| DS18B20 | GPIO4 | 3V3 | 4.7 kΩ DATA–3V3 |
| BH1750 | SDA GPIO8, SCL GPIO9 | 3V3 | ADDR to GND |
| INA219 | SDA GPIO8, SCL GPIO9 | 3V3 | Address 0x40 |
| TDS meter | AO → GPIO6 | 3V3 | |
| Water level | S → GPIO7 | 3V3 | |
| Endstop TOP | GPIO2 ↔ GND | none | Internal pull-up |
| Endstop BOTTOM | GPIO11 ↔ GND | none | Internal pull-up |

---

## 6. Perfboard tips

- Put all GND connections on one bus strip, and run the power GND and signal GND to a single star point.
- Keep the battery divider and its 100 nF capacitor close to GPIO10.
- Keep the A4988 and motor wiring away from the analog lines (GPIO6, GPIO7, GPIO10).
- Use a fuse on BATT+ and on VMOT.
- Check the gen4-ESP32-S3 board silkscreen for the real header pin names. This file uses GPIO numbers only.

---

## 7. Open items (TBD)

1. **Booster 2**: input, output, and what it powers.
2. **MPPT**: which pins connect to the panel, battery and load.
3. **Motor supply**: voltage and current, and the source.
4. **5V source** for the camera and A4988 logic (USB, booster, or board regulator).
5. **Battery capacity and BMS model.**
