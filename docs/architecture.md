# Phantom Core – System Architecture

## Overview

Phantom Core is a **seven-layer hardware anti-theft tracking module** embedded
inside an Android smartphone.  It operates on a dedicated MCU (ESP32-C6) that
is electrically isolated from the main application processor, powered by its
own supercapacitor, and survives all common defeat attempts:

| Attack vector                      | Defence mechanism                        |
|------------------------------------|------------------------------------------|
| Battery removal                    | 2 F supercapacitor (72 h @ 15 µA avg)   |
| SIM destruction / carrier block    | LoRa 865 MHz + UWB (no SIM required)    |
| Factory reset / OS reflash         | Isolated ESP32-C6 MCU + OTP eFuse       |
| Faraday cage                       | IMU dead-reckoning + flash log          |
| Physical tamper                    | Epoxy-encased fine-wire mesh interrupt  |
| Firmware update                    | OTP eFuse burns debug UART permanently  |

---

## Hardware Block Diagram (text)

```
┌────────────────────────────────────────────────────────────────────────┐
│                         Phantom Core Module                            │
│                                                                        │
│  ┌──────────┐    ┌──────────────────────────────────────────────────┐  │
│  │ VBAT 4.2V│───►│  L1: Power – MCP73831 → 2F SCAP → TLV755P 3.3V │  │
│  │  (phone) │    │             Piezo bridge rectifier               │  │
│  └──────────┘    └──────────────────┬───────────────────────────────┘  │
│                                     │ VCC_3V3                          │
│                     ┌───────────────┼────────────────────────────┐     │
│                     ▼               ▼               ▼            ▼     │
│              ┌────────────┐  ┌──────────┐  ┌──────────┐  ┌──────────┐ │
│              │ ESP32-C6   │  │ ATECC608B│  │AT25SF321 │  │ LSM6DSO  │ │
│              │ (BLE5.3 +  │  │ SE P-256 │  │ 4MB Flash│  │ LPS22HH  │ │
│              │ 802.15.4)  │  │ slot 0:  │  │ Circular │  │ LIS3MDL  │ │
│              │            │  │ PrivKey  │  │  Buffer  │  │ (sensors)│ │
│              └──┬──┬──┬───┘  └──────────┘  └──────────┘  └──────────┘ │
│                 │  │  │                                                 │
│          SPI bus│  │I2C│                                               │
│          ┌──────┘  └──┐                                                │
│          ▼            ▼                                                │
│   ┌────────────┐ ┌───────┐  ┌──────────────────┐                      │
│   │  SX1276    │ │DW3000 │  │   Tamper Mesh     │                      │
│   │ LoRa 865MHz│ │  UWB  │  │ GPIO13 active-low │                      │
│   └────────────┘ └───────┘  └──────────────────┘                      │
│                                                                        │
│  ┌─────────────────────────────────────────────────────────────────┐   │
│  │  L6: Isolation – one-way UART RX ← Android AP (NMEA GPS only)  │   │
│  │      Optocoupler TLP2361 prevents any back-channel from AP      │   │
│  └─────────────────────────────────────────────────────────────────┘   │
└────────────────────────────────────────────────────────────────────────┘
```

---

## Seven Layers Summary

### Layer 1 – Power
- **Supercapacitor**: 2 × 2 F in parallel, 3.6 V max → 4 F total.
  Provides 72 h @ 15 µA average (see `hardware/power_circuit.md` for full
  sizing calculation).
- **Charger**: MCP73831T charging at ≤ 100 mA from the phone's 4.2 V rail.
- **LDO**: TLV755P (or MIC5365-3.3 for lower Iq) 3.3 V fixed output.
- **Harvest**: Piezoelectric bridge rectifier + 47 µF smoothing + 3.6 V zener
  clamp feeds into supercapacitor.

### Layer 2 – Radio
- **BLE 5.3**: Non-connectable advertisement with rotating pseudonymous UUID
  (UUID = SHA256(serial || counter)[0:16]).  20-byte signed payload.
- **LoRa SX1276**: 865 MHz, SF9, 125 kHz BW, +20 dBm.  TX every 90 s.
  Payload = 20-byte beacon + 64-byte ECDSA signature.
- **UWB DW3000**: Continuous TWR responder, channel 5.  Enables sub-10 cm
  ranging for physical search-and-rescue.

### Layer 3 – Sensors
- **LSM6DSO**: Accel + gyro at 10 Hz → dead-reckoning position integrator.
- **LPS22HH**: Barometer at 1 Hz → altitude estimate.
- **LIS3MDL**: Magnetometer at 1 Hz → magnetic heading correction.
- **Flash circular buffer**: Up to 48 h of 1 Hz sensor records in 4 MB flash.
- **Dead-reckoning**: Complementary filter (gyro + mag) for heading; double
  integration of accel for position delta.

### Layer 4 – Crypto
- **ATECC608B slot 0**: P-256 private key (GenKey, non-exportable, locked).
- **Slot 1**: Device serial + owner P-256 public key (written once, locked).
- **sign()**: atcab_sign → ECDSA-P256 of SHA256(payload).
- **verify()**: atcab_verify_extern → owner command authentication.

### Layer 5 – Tamper
- 10 ms debounced falling-edge interrupt on PIN_TAMPER_MESH.
- On breach: emergency beacon on all three radios at max power,
  tamper event logged to flash, system enters LOCKED state.

### Layer 6 – Isolation
- UART1 RX-only at 9600 baud.  AP sends NMEA $GPRMC sentences only.
- No TX from MCU to AP; optocoupler (TLP2361) enforces one-way direction.
- OTP eFuse burns DIS_DOWNLOAD_ICACHE + HARD_DIS_JTAG at manufacturing.

### Layer 7 – Cloud
- `POST /beacon` → verify ECDSA sig, store with server timestamp.
- `GET /location/{id}` → ECIES-encrypted records (owner-key-only decrypt).
- `POST /forensic_log` → SHA-256 verified, RFC 3161 timestamped.
- `GET /tamper_events/{id}` → append-only tamper ledger.
- Full spec: `docs/cloud_api.md`.

---

## Firmware State Machine

```
          ┌───────────────┐
     boot │               │
    ─────►│  STATE_NORMAL  │◄──── owner recovery
          │               │
          └───────┬───────┘
                  │ mesh breach / SW trigger
                  ▼
          ┌───────────────┐
          │ STATE_TAMPER  │ (emergency broadcast, 30 s)
          └───────┬───────┘
                  │ broadcast complete
                  ▼
          ┌───────────────┐
          │ STATE_LOCKED  │ (BLE only, owner auth required)
          └───────────────┘
```

---

## File Structure

```
firmware/
├── CMakeLists.txt
├── sdkconfig.defaults
├── main/
│   ├── CMakeLists.txt
│   ├── phantom_core.h          # global types, pins, constants
│   └── main.c                  # app_main(), boot sequence, main loop
└── components/
    ├── layer1_power/           # supercap ADC, LDO latch, piezo gate
    ├── layer2_radio/           # BLE beacon, SX1276 LoRa, DW3000 UWB
    ├── layer3_sensors/         # IMU/baro/mag tasks, flash buffer, DR
    ├── layer4_crypto/          # ATECC608B provisioning, sign, verify
    ├── layer5_tamper/          # GPIO ISR, debounce, emergency broadcast
    ├── layer6_isolation/       # one-way UART, NMEA parser, OTP fuse
    └── layer7_cloud/           # payload formatter, outbox queue

hardware/
└── power_circuit.md            # schematic description, sizing calcs, BOM

docs/
├── architecture.md             # this document
└── cloud_api.md                # REST API specification
```
