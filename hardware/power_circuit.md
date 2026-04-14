# Layer 1 – Power Circuit Design

## Overview

The Phantom Core power subsystem provides completely autonomous operation for
72 hours after the host smartphone's main battery is removed.  The design uses
a 2 F supercapacitor as the primary energy reservoir, a dedicated LDO for
isolation from the 4.2 V smartphone rail, a MCP73831 for trickle-charge
management, and a piezoelectric energy-harvesting bridge for supplemental input.

---

## 1. Energy Budget & Supercapacitor Sizing

| Mode             | Current draw | Duty cycle | Avg contribution |
|------------------|-------------|------------|-----------------|
| ESP32-C6 deep-sleep | 5 µA     | 100 %      | 5.0 µA          |
| ATECC608B standby   | 0.6 µA   | 100 %      | 0.6 µA          |
| LSM6DSO low-power   | 3.0 µA   | 100 %      | 3.0 µA          |
| LPS22HH 1 Hz mode   | 3.0 µA   | 100 %      | 3.0 µA          |
| LIS3MDL LP mode     | 2.0 µA   | 100 %      | 2.0 µA          |
| AT25SF321 power-down| 1.0 µA   | 100 %      | 1.0 µA          |
| Radio burst (15 mA, 50 ms per 90 s) | 15 mA | 0.056 % | 8.3 µA |
| **Total average**   |             |            | **~22.9 µA**    |

Target average: **15 µA** (conservative budget, radio off during Faraday-cage
scenario).  Use **15 µA** for supercapacitor sizing.

### Supercapacitor calculation

```
Required charge Q = I_avg × t
  = 15 µA × 72 h × 3600 s/h
  = 15×10⁻⁶ × 259 200
  = 3.888 C

Usable voltage swing: V_max = 3.3 V (LDO input headroom); V_min = 1.8 V (LDO dropout)
ΔV = 3.3 − 1.8 = 1.5 V

C_required = Q / ΔV = 3.888 / 1.5 ≈ 2.6 F
```

**Chosen component:** AVX SCCS20B205PRB (2 F, 3.6 V, coin cell form factor).
A 2 F unit covers 72 h at 13.9 µA average (safety margin ≈ 10 % below target).
Two capacitors in parallel (4 F total) give comfortable 72 h at the full 22.9 µA
with radio bursts and a ≈ 40 % safety margin.

---

## 2. Charging Circuit – MCP73831 Trickle-Charge Stage

The MCP73831T-OTG/MC (SOT-23-5) is used in Iset = 100 mA mode purely as
a charge management controller.  During normal phone operation the 4.2 V rail
charges the supercapacitor through a current-sense resistor.

```
Schematic description (text netlist)

VBAT (4.2 V from phone battery connector, P-channel FET switched)
  └─► [F1: 500 mA polyfuse] ──► VDD_CHARGE
        │
        ├─► MCP73831 (U1)
        │     VBAT  pin 1  ─── VDD_CHARGE
        │     VSS   pin 2  ─── GND
        │     STAT  pin 3  ─── [R3: 1 kΩ] ─► LED_STATUS (optional)
        │     PROG  pin 4  ─── [R_PROG: 10 kΩ] ─► GND  (I_charge = 1000/10k = 100 mA)
        │     VBAT  pin 5  ─── [R_sense: 1 Ω, 0.5 W] ─► SCAP+
        │
        └─► [C_decoupling: 10 µF / 10 V ceramic] to GND on VDD_CHARGE

SCAP+  ──►  [2 F || 2 F supercapacitors in parallel, max 3.6 V] ──► SCAP_NEG ─── GND
```

---

## 3. LDO Isolation Stage – MIC5365-3.3YC5-TR (primary) / TLV755P (alt)

**Primary recommendation:** Microchip MIC5365-3.3YC5-TR (SOT-23-5).
- Iq = 2 µA (fits within the 15 µA power budget)
- Dropout = 110 mV @ 150 mA full load; < 5 mV @ 15 µA load
- Reverse-current protection

**The TLV755P must NOT be used in production for this design.**  Its 55 µA
quiescent current alone exceeds the entire 15 µA average budget, reducing
autonomous life to ≈ 5 h.  The energy-budget table in §1 uses the MIC5365.

```
SCAP+  ──►  [C_in: 1 µF ceramic] ──► MIC5365 IN (pin 1)
                                        EN  (pin 3) ──► MCU_ENABLE (or tie HIGH)
                                        GND (pin 2) ──► GND
                                        OUT (pin 5) ──► VCC_3V3
                                        [C_out: 1 µF ceramic] to GND on VCC_3V3
VCC_3V3 ──► [L1: 100 nH bead] ──► VCC_DIGITAL (ESP32-C6, sensors, SE, flash)
```

**MIC5365-3.3 key parameters:**

| Parameter           | Value          |
|---------------------|----------------|
| Input range         | 2.5–5.5 V      |
| Output              | 3.3 V fixed    |
| Dropout @ 15 µA     | < 5 mV         |
| Dropout @ 150 mA    | 110 mV         |
| Iq (no load)        | 2 µA typ       |
| Reverse current     | Blocked        |

**Alternate (evaluation/prototyping only):** TLV755P (Iq = 55 µA, dropout
200 mV @ 500 mA, < 10 mV @ 15 µA).  Suitable for bench evaluation only;
replace with MIC5365 before battery-survival testing.

---

## 4. Piezoelectric Energy-Harvesting Circuit

The piezo element (e.g., Murata PKGS-00H0-4A0-R0, 25×15 mm) generates an
AC voltage when the phone is carried or subjected to vibration.

### 4a. Full-Wave Bridge Rectifier

```
PIEZO+ ──►┬──►|── D1 (BAT54S Schottky) ──► RECTIFIED+
           │                                    │
           │  ◄──|── D2 ──────────────────────┘
           │
PIEZO− ──►┴──►|── D3 ──────────────────────►
           │                                    │
           │  ◄──|── D4 ──────────────────────┘
                                     │
                                    GND
```

Schottky diodes (BAT54S, Vf = 0.2 V at 1 mA) minimise losses on the typically
1–5 V open-circuit piezo output.

### 4b. Energy Accumulation & Clamping

```
RECTIFIED+
  ├─► [C_piezo: 47 µF / 6.3 V tantalum] ──► GND   (smoothing reservoir)
  └─► [D5: BZV55-C3V6 Zener 3.6 V, 0.5 W] ──► GND (clamp to 3.6 V max)
        │
        └─► SCAP+ (feeds into supercapacitor network in parallel with MCP73831)
```

A simple N-channel MOSFET (BSS138) driven by a comparator (LMV331) can gate
the piezo path OFF when SCAP voltage > 3.4 V to prevent overcharge.

---

## 5. Power-Domain Sequencing

```
VBAT present?
  YES → MCP73831 charges SCAP at ≤100 mA; TLV755P regulates VCC_3V3
  NO  → SCAP discharges through TLV755P; Piezo supplements if vibration
        → System operates for 72 h minimum

MCU_ENABLE signal:
  Driven HIGH by MCU itself (GPIO latch) once booted.
  Driven LOW only by firmware watchdog after tamper event (wipe cycle).
```

---

## 6. Component Bill of Materials (Power Layer)

| Ref  | Part                  | Package   | Qty |
|------|-----------------------|-----------|-----|
| U1   | MCP73831T-OTG/MC      | SOT-23-5  | 1   |
| U2   | MIC5365-3.3YC5-TR (primary LDO) | SOT-23-5  | 1   |
| C1,C2| 2 F 3.6 V supercap (AVX SCCS20B205PRB) | coin | 2 |
| D1-D4| BAT54S Schottky       | SOT-23    | 2   |
| D5   | BZV55-C3.6            | SOD-80    | 1   |
| F1   | 500 mA polyfuse (Bourns MF-MSMF050) | 1210 | 1 |
| R1   | 1 Ω / 0.5 W sense     | 2512      | 1   |
| R2   | 10 kΩ PROG            | 0402      | 1   |
| C3   | 10 µF / 10 V ceramic  | 0805      | 1   |
| C4,C5| 1 µF / 10 V ceramic   | 0402      | 2   |
| C6   | 47 µF / 6.3 V tantalum| 0805      | 1   |
| L1   | 100 nH ferrite bead   | 0402      | 1   |
| PZ1  | Murata PKGS-00H0-4A0  | through-hole | 1 |
