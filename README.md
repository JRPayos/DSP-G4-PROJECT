# Project DSP-DFT

3-node ESP32 + DHT11 indoor Temperature (°C) and Relative Humidity (% RH) monitoring system with Discrete Fourier Transform (DFT) frequency-domain analysis.

## Overview

- **Sampling Spec:** 7 consecutive days at 15-minute intervals ($T_s = 900\text{ s}$, 96 samples/day, $N = 672$ samples/node, `Asia/Manila` UTC+8)
- **Cloud Pipeline:** ESP32 + DHT11 nodes $\rightarrow$ Firebase Realtime Database (`/room_1`, `/room_2`, `/room_3`) $\rightarrow$ Google Sheets (Apps Script) $\rightarrow$ CSV $\rightarrow$ Python (`pandas`, `numpy`, `scipy`, `matplotlib`)

## Repository Structure

```text
├── firmware/
│   ├── esp32_dht11_node/          # ESP32-C3 SuperMini + DHT11 sketch & secrets.example.h
│   └── esp32_dev38_dht11_node/    # 38-pin ESP32 Dev Module + DHT11 sketch & secrets.example.h
├── apps_script/
│   └── firebase_to_sheets.gs      # Syncs Firebase RTDB -> Google Sheets tabs (Room1..Room3)
├── data/
│   ├── raw/                       # Exported CSVs from Google Sheets (read-only)
│   ├── synthetic/                 # Synthetic 1-week test datasets
│   └── processed/                 # Cleaned & filtered CSV outputs
├── outputs/
│   ├── plots/                     # 300-DPI paper figures
│   └── tables/                    # Cleaning & spectral summary tables
└── requirements.txt               # Python dependencies
```

## Quick Setup

### 1. ESP32 Firmware (`firmware/`)
1. Install **DHT sensor library** and **Adafruit Unified Sensor** via the Arduino IDE Library Manager.
2. Open the sketch matching your board (`esp32_dht11_node` for ESP32-C3 SuperMini, or `esp32_dev38_dht11_node` for the 38-pin ESP32 Dev Module).
3. Copy `secrets.example.h` to `secrets.h` in the same folder (`secrets.h` is gitignored) and fill in your 2.4 GHz Wi-Fi credentials, Firebase RTDB URL, and `ROOM_ID` (`room_1`, `room_2`, or `room_3`).
4. Compile and flash via Arduino IDE (`115200` baud Serial Monitor; enable **USB CDC On Boot** for ESP32-C3 SuperMini).

### 2. Google Sheets Sync (`apps_script/firebase_to_sheets.gs`)
1. Open your Google Sheet $\rightarrow$ **Extensions $\rightarrow$ Apps Script** and paste `firebase_to_sheets.gs`.
2. Set `FIREBASE_URL` (and `FIREBASE_AUTH` if not using Test Mode).
3. Add a time-driven trigger running `syncFirebaseToSheets` every 15 minutes.
4. Export `Room1`, `Room2`, and `Room3` tabs as CSV into `data/raw/room1.csv`, `room2.csv`, and `room3.csv`.

### 3. Python Environment
```powershell
python -m venv .venv
.venv\Scripts\python.exe -m pip install -r requirements.txt
```
