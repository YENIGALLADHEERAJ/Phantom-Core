# Phantom Core

A **seven-layer hardware anti-theft tracking system** for Android smartphones
that operates completely independently of the main battery, SIM card, OS, and
firmware.

## Survival matrix

| Attack vector         | Defence                                              |
|-----------------------|------------------------------------------------------|
| Battery removal       | 2 F supercapacitor (72 h @ 15 µA avg)               |
| SIM destruction       | LoRa 865 MHz + UWB (no carrier dependency)           |
| Factory reset         | Hardware-isolated MCU (ESP32-C6)                     |
| OS reflash            | Isolated MCU with OTP-fuse debug UART disable        |
| Faraday cage          | IMU dead-reckoning + flash sensor log                |
| Physical tamper       | Epoxy-encased fine-wire mesh GPIO interrupt          |

## Hardware target

| Component | Part                                |
|-----------|-------------------------------------|
| MCU       | ESP32-C6 (BLE 5.3 + 802.15.4)      |
| LoRa      | SX1276 (865 MHz, India ISM band)    |
| UWB       | Qorvo DW3000                        |
| SE        | Microchip ATECC608B                 |
| IMU       | STMicro LSM6DSO                     |
| Baro      | STMicro LPS22HH                     |
| Mag       | STMicro LIS3MDL                     |
| Power     | 2 F supercap + MCP73831 + piezo     |
| Flash     | AT25SF321 (4 MB SPI)                |
| Tamper    | Fine-wire mesh on GPIO interrupt    |

## Seven layers

| Layer | Name        | Key files                                                   |
|-------|-------------|-------------------------------------------------------------|
| L1    | Power       | `hardware/power_circuit.md`, `components/layer1_power/`    |
| L2    | Radio       | `components/layer2_radio/` (BLE + LoRa + UWB)              |
| L3    | Sensors     | `components/layer3_sensors/` (IMU/baro/mag + flash buffer) |
| L4    | Crypto      | `components/layer4_crypto/` (ATECC608B sign/verify)        |
| L5    | Tamper      | `components/layer5_tamper/` (mesh ISR + emergency TX)      |
| L6    | Isolation   | `components/layer6_isolation/` (one-way UART + OTP fuse)   |
| L7    | Cloud       | `components/layer7_cloud/` + `docs/cloud_api.md`           |

## Documentation

- [System Architecture](docs/architecture.md)
- [Power Circuit Design & Sizing](hardware/power_circuit.md)
- [Cloud Backend API Specification](docs/cloud_api.md)

## Build (ESP-IDF)

```bash
cd firmware
idf.py set-target esp32c6
idf.py build
idf.py flash monitor
```

Requires [ESP-IDF v5.2+](https://docs.espressif.com/projects/esp-idf/en/stable/esp32c6/)
and the [cryptoauthlib](https://github.com/MicrochipTech/cryptoauthlib) component.