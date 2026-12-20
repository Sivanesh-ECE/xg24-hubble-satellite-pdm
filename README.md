# Direct-to-Satellite Multimodal Edge AI Predictive Maintenance System

### Silicon Labs EFR32MG24 + Hubble Network

![Platform](https://img.shields.io/badge/MCU-EFR32MG24-red)
![Edge AI](https://img.shields.io/badge/Edge%20AI-TFLM%20%2B%20MVP-blue)
![RTOS](https://img.shields.io/badge/Gateway-Zephyr%20RTOS-purple)
![Connectivity](https://img.shields.io/badge/Backhaul-LEO%20Satellite-orange)
![License](https://img.shields.io/badge/License-MIT%20(project%20code)-green)

> Infrastructure-free condition monitoring for remote, off-grid rotating machinery: sense, infer, and alert at the edge, then reach the cloud directly through low-Earth-orbit satellites using a **9-byte** alert frame.

---

## Table of Contents

1. [Executive Overview](#1-executive-overview)
2. [System Architecture & Data Flow](#2-system-architecture--data-flow)
3. [Hardware & Software Stack](#3-hardware--software-stack)
4. [Edge AI & Firmware Pipeline](#4-edge-ai--firmware-pipeline)
5. [Repository Layout](#5-repository-layout)
6. [Build, Flash, Wire, and Run](#6-build-flash-wire-and-run)
7. [Security & Key Rotation](#7-security--key-rotation)
8. [Troubleshooting](#8-troubleshooting)
9. [License](#9-license)

---

## 1. Executive Overview

### The problem

Pumps, fans, compressors, and motors in remote locations (agriculture, mining, pipelines, off-grid energy, maritime) fail unexpectedly, and unplanned downtime is expensive. These sites typically have **no cellular coverage, no Wi-Fi, and no wired backhaul**. Conventional vibration and acoustic monitoring needs high-rate raw data (hundreds of Hz of IMU data plus 16 kHz audio), which is impractical to send over any satellite link.

### The solution

This project moves the intelligence to the sensor. A Silicon Labs **EFR32MG24** node:

1. Samples a 6-axis IMU (**500 Hz**), a MEMS microphone over I2S (**16 kHz**), and temperature.
2. Extracts **14 statistical and acoustic features** per window.
3. Runs a **TensorFlow Lite for Microcontrollers autoencoder** accelerated by the MG24's **Matrix Vector Processor (MVP)**.
4. Applies a calibrated, guarded, persistence-filtered decision pipeline.
5. Forwards only a **compact 9-byte alert (`pdm_alert_9b_t`)** over UART to a second xG24 acting as a satellite gateway.
6. The gateway uses the **Hubble Network Device SDK** to transmit the frame **directly to LEO satellites**, with no gateway infrastructure on the ground.

A cloud poller and web dashboard then decode the frames and present machine health, anomaly score, vibration and temperature trends, and satellite pass activity.

### Value proposition for Silicon Labs reviewers

| Theme | What this project demonstrates |
|---|---|
| **EFR32MG24 AI/ML acceleration** | A multimodal autoencoder running on-device via TFLM with MVP offload, using the `aiml` extension. |
| **Sensor fusion at the edge** | Concurrent IMU, I2S audio, and temperature acquisition with real-time feature extraction on a single MG24. |
| **Bandwidth efficiency** | Raw sensor streams (tens of kB/s) are reduced to a 9-byte event frame, which is what makes satellite backhaul viable. |
| **Dual-xG24 architecture** | Two Silicon Labs boards serve distinct roles (Edge AI sensor and Zephyr satellite transmitter), and the second also shows the xG24 + `BRD4187C` (+20 dBm) combination. |
| **Practical robustness** | Startup ambient calibration, motor idle and spin-up guards, thermal fault ceilings, and multi-window persistence filtering reduce false alarms. |
| **Verified serial bridge** | A 12-byte sync-and-XOR-verified UART link with cycle-accurate DWT timing, validated at **0 CRC errors**. |
| **End-to-end solution** | Firmware, gateway, cloud ingestion, and a live dashboard are all included in one repository. |

---

## 2. System Architecture & Data Flow

### Complete System Architecture

![Direct-to-Satellite Edge AI Predictive Maintenance Architecture](assets/direct-to-satellite-architecture.webp)

### Architecture Overview

The system consists of five interconnected layers:

1. **Multimodal Sensing:** Collects vibration, acoustic and temperature data from rotating machinery.
2. **Edge AI Node:** Performs feature extraction, TinyML inference and fault classification on the Silicon Labs EFR32MG24.
3. **Satellite Gateway:** Receives compact alert frames through UART and manages satellite transmission using Zephyr RTOS and the Hubble SDK.
4. **LEO Satellite & Cloud:** Enables direct-to-satellite communication and cloud-side packet processing.
5. **Mission Control & Alerts:** Provides real-time telemetry, machine health monitoring, anomaly classification and satellite pass tracking.

### Data Flow

```text
┌────────────────────────────────────────────────────────────────────────────────┐
│                       REMOTE / OFF-GRID SITE (no cellular / Wi-Fi)             │
│                                                                                │
│   ┌──────────────┐                                                             │
│   │ Rotating     │   vibration    ┌─────────────────────────────────────────┐  │
│   │ machinery    │ ─────────────► │  BOARD 1: Edge AI Sensor Node           │  │
│   │ (motor/pump/ │   acoustics    │  xG24 Dev Kit (BRD2601B, EFR32MG24)     │  │
│   │  fan)        │   temperature  │                                         │  │
│   └──────────────┘                │  6-axis IMU ──(500 Hz)──┐               │  │
│                                   │  I2S MEMS mic ─(16 kHz)─┼─► 14-feature  │  │
│                                   │  Temperature ───────────┘   extraction  │  │
│                                   │                                │        │  │
│                                   │   5 s ambient calibration      ▼        │  │
│                                   │   idle / spin-up guards   TFLM autoenc. │  │
│                                   │   thermal ceilings        (MVP-accel.)  │  │
│                                   │   persistence filter           │        │  │
│                                   │                                ▼        │  │
│                                   │                   pdm_alert_9b_t (9 B)  │  │
│                                   └───────────────────────────────┬─────────┘  │
│                                                                   │            │
│                         12-byte framed UART (115200 8N1)          │            │
│                         sync header + XOR checksum, DWT timing    ▼            │
│                                   ┌─────────────────────────────────────────┐  │
│                                   │  BOARD 2: Satellite Transmitter Gateway │  │
│                                   │  Wireless Pro Kit (BRD4002A) +          │  │
│                                   │  BRD4187C radio board (+20 dBm)         │  │
│                                   │                                         │  │
│                                   │  Zephyr RTOS + Hubble Network Device SDK│  │
│                                   │  IRQ-driven UART RX                     │  │
│                                   │  256-bit encryption (Device Uptime mode)│  │
│                                   │  Adaptive interval: 20 s nominal /      │  │
│                                   │                     10 s on active fault│  │
│                                   └───────────────────────────┬─────────────┘  │
└───────────────────────────────────────────────────────────────┼────────────────┘
                                                                │ BLE-band RF uplink
                                                                ▼
                                                     ┌──────────────────────────┐
                                                     │   LEO satellite network  │
                                                     │   (Hubble Network)       │
                                                     └────────────┬─────────────┘
                                                                  │ downlink
                                                                  ▼
                                                     ┌──────────────────────────┐
                                                     │    Hubble Cloud / API    │
                                                     └────────────┬─────────────┘
                                                                  │ HTTPS (REST)
                                                                  ▼
                  ┌──────────────────────────────────────────────────────────────┐
                  │  cloud_dashboard/                                            │
                  │   poll_hubble_9b.py    → polls API, decodes 9-byte frames    │
                  │   hubble_dashboard.py  → web UI @ http://localhost:8050      │
                  │     • machine health state   • anomaly score                 │
                  │     • vibration / temp trends • LEO satellite pass tracking  │
                  └──────────────────────────────────────────────────────────────┘
```

### Data reduction at a glance

```text
Raw IMU (500 Hz × 6 axes) + Audio (16 kHz mono)        ~ tens of kB/s
        │  14-feature extraction per window
        ▼
Feature vector → autoencoder → reconstruction error     on-device
        │  calibration + guards + persistence filter
        ▼
pdm_alert_9b_t                                          9 bytes per transmission
```

---

## 3. Hardware & Software Stack

### Hardware

| Role | Board | Silicon / Radio | Notes |
|---|---|---|---|
| **Edge AI Sensor Node** | Silicon Labs **xG24 Dev Kit** `BRD2601B` | EFR32MG24 | On-board IMU, I2S MEMS microphone, and temperature sensing. 500 Hz 6-axis vibration, 16 kHz audio. |
| **Satellite Transmitter Gateway** | Silicon Labs **Wireless Pro Kit** `BRD4002A` mainboard | Radio board `BRD4187C` (EFR32MG24, **+20 dBm**) | Transmits Hubble satellite frames. |
| Interconnect | 3 jumper wires | n/a | UART TX → RX, RX → TX (optional), common GND. |
| Host PC | Windows (repo at `C:\hubble_pdm_repo`) | n/a | Debug, flashing, serial console, and dashboard. |

### Software

| Layer | Component | Version / Detail |
|---|---|---|
| Sensor-node IDE | **Simplicity Studio 5** | n/a |
| Sensor-node SDK | **Simplicity SDK** | `simplicity_sdk_2025.6.3` |
| AI/ML extension | **aiml** | `aiml_2.1.3` |
| Inference runtime | **TensorFlow Lite for Microcontrollers** | MVP-accelerated kernels on EFR32MG24 |
| Gateway RTOS | **Zephyr RTOS** | Board target `xg24_rb4187c` |
| Satellite stack | **Hubble Network Device SDK** | Based on the `sat-continuous` sample |
| Cloud tooling | **Python 3** | Hubble Cloud API poller + web dashboard |

---

## 4. Edge AI & Firmware Pipeline

### 4.1 Sensor node (`board1_xg24_sensor_node/`)

- **Sensing:** 500 Hz 6-axis IMU, 16 kHz I2S MEMS audio, and temperature.
- **Features:** 14 statistical and acoustic features per analysis window.
- **Model:** Autoencoder in TFLM, with the reconstruction error acting as the anomaly score. Inference runs on the **MVP** (`pdm_tflm_mvp.cc` / `.h`).
- **Decision logic** (designed to suppress false positives in real installations):
  - **5-second startup ambient calibration** establishes the site's baseline.
  - **Motor idle guard and spin-up guard** prevent normal start/stop transients from being flagged.
  - **Thermal fault ceilings** trigger a thermal state independently of the neural score.
  - **Multi-window persistence filtering** requires an anomaly to persist across consecutive windows before alerting.
- **Reported states:** `normal`, `idle`, `acoustic/vibration anomaly`, and `thermal`.
- **Alert frame:** `pdm_alert_9b_t`, defined in `pdm_alert.h`. This header is the authoritative definition of the 9-byte layout, shared in spirit with the Python decoder in `cloud_dashboard/`.
- **Crypto/auth helpers:** `crypto_auth.c` / `crypto_auth.h`.

### 4.2 Serial bridge (sensor node → gateway)

| Parameter | Value |
|---|---|
| Physical | UART, **115200 baud, 8N1** |
| Frame size | **12 bytes** |
| Integrity | Sync header + **XOR checksum** verification |
| Timing | Cycle-accurate **DWT** cycle counter |
| Validation result | **0 CRC errors** observed |

The 12-byte frame carries the 9-byte alert payload plus framing and verification bytes.

### 4.3 Satellite gateway (`board2_xg24_sat_gateway/sat-continuous/`)

- Zephyr application derived from the Hubble Network SDK `sat-continuous` sample.
- Board overlay: `boards/xg24_rb4187c.overlay`.
- **Interrupt-driven UART RX** with sync and checksum validation.
- **256-bit encryption** with Hubble **Device Uptime** mode.
- **Adaptive LEO transmission interval:** **20 s** nominal, **10 s** while a fault is active, which raises the chance of a successful satellite pass during a developing failure.

### 4.4 Cloud and dashboard (`cloud_dashboard/`)

- `poll_hubble_9b.py` polls the Hubble Cloud API and decodes 9-byte binary frames.
- `hubble_dashboard.py` serves an interactive dashboard on **http://localhost:8050** showing machine health, anomaly score, vibration and temperature trends, and LEO satellite passes.

---

## 5. Repository Layout

```text
xg24-hubble-satellite-pdm/
├── README.md
├── .gitignore
│
├── board1_xg24_sensor_node/              # Simplicity Studio 5 project (BRD2601B)
│   ├── app.c / app.h                     # Application logic, calibration, guards, state machine
│   ├── main.c                            # Entry point
│   ├── pdm_alert.h                       # pdm_alert_9b_t (9-byte alert) definition
│   ├── pdm_tflm_mvp.cc / pdm_tflm_mvp.h  # TFLM autoencoder + MVP acceleration
│   ├── crypto_auth.c / crypto_auth.h     # Crypto / authentication helpers
│   ├── *.slcp                            # Simplicity Studio project configuration
│   ├── *.pintool                         # Pin configuration
│   ├── config/                           # Component configuration headers
│   ├── autogen/                          # Generated sources (Simplicity Studio)
│   └── ...
│
├── board2_xg24_sat_gateway/
│   └── sat-continuous/                   # Zephyr + Hubble Network SDK application
│       ├── src/main.c                    # UART RX, framing, Hubble transmission logic
│       ├── boards/xg24_rb4187c.overlay   # Board overlay (UART pins etc.)
│       ├── prj.conf                      # Zephyr / Hubble configuration
│       ├── CMakeLists.txt
│       ├── Kconfig
│       ├── sample.yaml
│       └── ...
│
└── cloud_dashboard/
    ├── poll_hubble_9b.py                 # Hubble Cloud API poller / 9-byte decoder
    └── hubble_dashboard.py               # Web dashboard (http://localhost:8050)
```

`.gitignore` excludes build outputs and secrets, including `build/`, `GNU ARM*/`, `Debug/`, `Release/`, `.config`, `local-device.conf`, `.hubble_poller_state.json`, and `.env`.

---

## 6. Build, Flash, Wire, and Run

> **Never commit credentials.** All keys, IDs, and tokens below are **placeholders**. Replace them locally only.

### 6.0 Prerequisites

- Simplicity Studio 5 with **Simplicity SDK `2025.6.3`** and **`aiml_2.1.3`** installed
- Zephyr development environment (`west`, Zephyr SDK / toolchain) with the **Hubble Network Device SDK** available as a west module
- Python 3.9+ and `pip`
- A Hubble Network account with an organization, API key, and a registered device
- USB cables for both boards (J-Link debug and serial)

### 6.1 Clone

```powershell
git clone https://github.com/Sivanesh-ECE/xg24-hubble-satellite-pdm.git C:\hubble_pdm_repo
cd C:\hubble_pdm_repo
```

### 6.2 Build and flash the Sensor Node (Board 1: `BRD2601B`)

1. Open **Simplicity Studio 5** and connect the xG24 Dev Kit over USB.
2. Confirm the SDK is `simplicity_sdk_2025.6.3` and the AI/ML extension is `aiml_2.1.3`.
3. Import the project: **File → Import**, select `board1_xg24_sensor_node/`.
4. Open the `.slcp` and confirm the required components are installed (TFLM, MVP, I2S microphone, IMU, UART).
5. Click **Generate** if prompted, then **Build** (Debug or Release).
6. Flash with **Run → Debug** (or **Flash Programmer**).
7. Keep the machine **idle and the environment quiet during the first 5 seconds after power-up**, since this window is the ambient calibration.

### 6.3 Create the Hubble device configuration (Board 2)

Create `board2_xg24_sat_gateway/sat-continuous/local-device.conf` (git-ignored). Use the template below and **fill in your own values locally**:

```ini
# local-device.conf  --  DO NOT COMMIT
# Obtain these values from your Hubble Network dashboard / provisioning flow.
# Symbol names depend on your Hubble SDK version; confirm them against the
# SDK's Kconfig and the sample's prj.conf.

# Device identity / key material (placeholders)
# CONFIG_<HUBBLE_DEVICE_ID_SYMBOL>="<YOUR_DEVICE_ID>"
# CONFIG_<HUBBLE_KEY_SYMBOL>="<YOUR_256_BIT_KEY_BASE64_OR_HEX>"

# Encryption / mode (this project: 256-bit key, Device Uptime mode)
# CONFIG_<HUBBLE_KEY_256_SYMBOL>=y
# CONFIG_<HUBBLE_DEVICE_UPTIME_SYMBOL>=y
```

Refer to the Hubble Network SDK documentation for the exact Kconfig symbols and how your device key is provisioned.

### 6.4 Build and flash the Satellite Gateway (Board 2: `BRD4002A` + `BRD4187C`)

From a Zephyr-enabled shell (workspace with the Hubble SDK module present):

```powershell
cd C:\hubble_pdm_repo\board2_xg24_sat_gateway\sat-continuous

# Pristine build for the xG24 + BRD4187C target, overlaying the local device config
west build -p always -b xg24_rb4187c . -- -DOVERLAY_CONFIG=local-device.conf

# Flash over the Wireless Pro Kit's on-board J-Link
west flash
```

The board overlay `boards/xg24_rb4187c.overlay` is applied automatically for this board target.

### 6.5 UART connection between the boards

Connect the sensor node's UART TX to the gateway's UART RX, and tie the grounds together.

| Sensor Node (BRD2601B) | Gateway (BRD4002A + BRD4187C) | Notes |
|---|---|---|
| UART **TX** | UART **RX** | Carries the 12-byte frames |
| GND | GND | **Common ground is required** |
| UART RX *(optional)* | UART TX *(optional)* | Not needed for one-way alert flow |

- Settings: **115200 baud, 8 data bits, no parity, 1 stop bit (8N1)**.
- Both boards use **3.3 V logic**. Do not connect 5 V signals.
- Verify the exact pins in `board1_xg24_sensor_node/*.pintool` (sensor node) and `board2_xg24_sat_gateway/sat-continuous/boards/xg24_rb4187c.overlay` (gateway) against the headers on your boards.

### 6.6 Run and observe

1. Power the gateway first, then the sensor node (or both together).
2. Open a serial terminal on the gateway's console to watch received frames and transmission events.
3. Verify the interval: **~20 s nominal**, **~10 s** when a fault is active.
4. Allow time for LEO satellite passes. Delivery to the cloud depends on satellite visibility, so it is not instantaneous.

### 6.7 Launch the cloud poller and dashboard

```powershell
cd C:\hubble_pdm_repo\cloud_dashboard

# (Recommended) virtual environment
python -m venv .venv
.\.venv\Scripts\Activate.ps1

# Install the dependencies imported by the scripts
# (e.g. requests, dash/plotly or the web framework used in hubble_dashboard.py)
pip install requests dash plotly pandas

# Placeholders only. Substitute your real values locally and never commit them.
$env:HUBBLE_ORG_ID    = "<YOUR_ORG_ID>"
$env:HUBBLE_API_KEY   = "<YOUR_API_KEY>"
$env:HUBBLE_DEVICE_ID = "<YOUR_DEVICE_ID>"

# Option A: run the poller on its own (decodes 9-byte frames)
python poll_hubble_9b.py

# Option B: run the interactive dashboard
python hubble_dashboard.py
```

Then open **http://localhost:8050**.

For Linux/macOS, replace the `$env:` lines with:

```bash
export HUBBLE_ORG_ID="<YOUR_ORG_ID>"
export HUBBLE_API_KEY="<YOUR_API_KEY>"
export HUBBLE_DEVICE_ID="<YOUR_DEVICE_ID>"
```

The poller stores incremental state in `.hubble_poller_state.json`, which is git-ignored.

---

## 7. Security & Key Rotation

### Secret handling

- **Never commit** device keys, API keys, org IDs, or tokens. The `.gitignore` already excludes `local-device.conf`, `.env`, `.config`, and `.hubble_poller_state.json`.
- Provide credentials only via **environment variables** (`HUBBLE_ORG_ID`, `HUBBLE_API_KEY`, `HUBBLE_DEVICE_ID`) or git-ignored local files.
- Before every push, check that nothing sensitive is staged:
  ```powershell
  git status
  git diff --staged
  ```
- Consider a pre-commit secret scanner (for example `gitleaks` or `detect-secrets`).

### If a secret was ever committed

1. **Treat it as compromised and rotate it immediately** (see below).
2. Removing it in a later commit is **not enough**, because it remains in Git history. Purge history with `git filter-repo` or BFG Repo-Cleaner, then force-push.
3. Invalidate any forks or clones that may hold the old value.

### Key rotation best practices

- **Rotate Hubble API keys** on a regular schedule and immediately after any suspected exposure. Use separate keys per environment (development / demo / production).
- **Rotate device keys** by re-provisioning the device per Hubble Network's documented procedure, then update your local `local-device.conf` and reflash the gateway.
- **Use least privilege:** scope API keys to the minimum permissions required (read-only for the dashboard where possible).
- **Keep keys out of firmware images** you distribute. Build per-device images locally, and never publish binaries that embed key material.
- **Document ownership:** record who can issue and revoke keys, and the rotation cadence.
- The UART bridge is a short, local, wired link. It is integrity-checked (sync + XOR) but **not encrypted or authenticated**, so physically secure the wiring in deployment. Over-the-air traffic uses 256-bit encryption on the gateway.

---

## 8. Troubleshooting

| Symptom | Things to check |
|---|---|
| No frames on gateway console | Common GND, TX→RX orientation, 115200 8N1, and pins match the `.pintool` and overlay. |
| Frequent false alarms | Keep the machine idle and quiet during the 5 s startup calibration; check the spin-up guard behavior. |
| Gateway build fails to find Hubble SDK | Confirm the Hubble Network Device SDK is part of your west workspace/module path. |
| Dashboard empty | Verify the three env vars, the device is registered, and a satellite pass has occurred. Delivery is not instantaneous. |
| `local-device.conf` ignored | Confirm the `-DOVERLAY_CONFIG=local-device.conf` argument and run `west build -p always`. |

---

## 9. License

- **Original project code in this repository** (application logic, gateway application changes, Python poller and dashboard, and documentation) is released under the **MIT License**.
- **Third-party components remain under their own licenses** and are **not** relicensed by this project:
  - **Silicon Labs Simplicity SDK** (including `autogen/` and `config/` content generated from it) and the **aiml** extension are subject to the Silicon Labs license terms that accompany the SDK.
  - **Zephyr RTOS** is licensed under the **Apache License 2.0**.
  - **Hubble Network Device SDK** is subject to the license distributed with that SDK.
  - **TensorFlow Lite for Microcontrollers** is licensed under the **Apache License 2.0**.

Consult each upstream license before redistributing derived binaries or SDK-derived sources. A copy of the MIT license text should be added as a `LICENSE` file at the repository root.

```text
MIT License

Copyright (c) 2026 Sivanesh

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

---

## Acknowledgments

- **Silicon Labs** for the EFR32MG24 platform, Simplicity Studio/SDK, MVP, and AI/ML tooling
- **Hubble Network** for the direct-to-satellite connectivity SDK and cloud API
- The **Zephyr Project** and **TensorFlow Lite for Microcontrollers** communities
