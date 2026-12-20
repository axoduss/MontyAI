# MontyAI — ESP32-S3 Robot with Local AI Voice Assistant

A conversational, open source robot built on the **ESP32-S3** with a full **voice assistant** stack running locally: **Ollama** for the LLM, **faster-whisper** for speech-to-text, and **Piper TTS** for speech synthesis — no cloud services required.

---

## Overview

Monty is a small autonomous robot that listens, thinks, and talks — entirely offline on your local network. The ESP32-S3 firmware handles audio capture, motor control, sensors, and an animated OLED eye display, while a Python server on your PC runs the AI pipeline (Whisper STT → Ollama LLM → Piper TTS) and communicates with the robot over WebSocket. A web dashboard lets you monitor the robot, control it manually, and launch autonomous exploration missions.

## Features

- **Voice Control** — speech-to-text via faster-whisper
- **Local AI** — integration with Ollama (Gemma4)
- **Speech Synthesis** — TTS with Piper
- **Eye Display** — OLED animations to express emotions
- **Skill System** — modular architecture to extend functionality
- **Persistent Persona and Memory** — `soul.md` and `memory.md` personalize the assistant across conversations
- **Bidirectional Audio** — I2S microphone (INMP441) + I2S speaker (MAX98357A)
- **Sensors** — BMP280 (pressure/temperature), MPU6500 (accelerometer/gyroscope), HC-SR04 (ultrasonic), bumper switch
- **OTA Updates** — over-the-air updates for the ESP32 firmware

## Architecture

```
┌─────────────┐  WebSocket  ┌──────────────────────────────┐
│  ESP32-S3   │◄───────────►│  Python Server (FastAPI)     │
│  firmware   │             │  ├─ faster-whisper (STT)     │
│  • audio    │             │  ├─ Ollama (LLM, Gemma4)     │
│  • motors   │             │  ├─ Piper (TTS)              │
│  • sensors  │             │  └─ skills/ (modular)        │
│  • eyes     │             └──────────────┬───────────────┘
└─────────────┘                            │
                                   ┌───────▼────────┐
                                   │ dashboard.html │
                                   │ (web monitor)  │
                                   └────────────────┘
```

The ESP32-S3 firmware streams audio and telemetry to the server and receives commands and synthesized speech in return. The server hosts the local AI stack and the skill modules; `dashboard.html` provides real-time monitoring and control.

## Hardware Bill of Materials

| Component | Model | Notes |
|---|---|---|
| Microcontroller | ESP32-S3 N16R8 | Main board |
| Microphone | INMP441 | I2S digital MEMS mic |
| Speaker amp | MAX98357A | I2S Class-D amplifier |
| LEDs | 20× NeoPixel WS2812 | Chain: 4 status + 2 front groups of 8 |
| Display | SSD1306 128×64 OLED | Animated eye display |
| Pressure sensor | BMP280 | Pressure / temperature |
| IMU | MPU6500 | Accelerometer / gyroscope |
| Distance sensor | HC-SR04 | Ultrasonic, front |
| Motor drivers | 2× DRV8871 | PWM control |
| Bumper | 2× microswitch | ON/OFF contact sensors |

## Repository Structure

```
├── Monty.ino               # Arduino firmware for ESP32-S3
├── server.py               # Python server (FastAPI + WebSocket)
├── dashboard.html          # Web interface for monitoring
├── display_eyes.h          # Eye animation library
├── credentials.h.example   # Template for WiFi credentials
├── skills/                 # Skill modules (weather, news, timer, etc.)
├── start.sh                # Server startup script
└── README.md               # This documentation
```

## Getting Started

### Prerequisites

**For the server (Python 3.8+):** a local install of **Ollama**, **faster-whisper**, and **Piper TTS** is required.

**For the ESP32 (Arduino IDE 2.x)**, install the following libraries:

- WebSockets by Markus Sattler (2.x)
- Adafruit NeoPixel
- ArduinoJson (7.x)
- Adafruit_BMP280
- MPU6500_WE
- ESP32 core 3.x (with `driver/i2s.h`, `WiFi.h`, `ArduinoOTA.h`)

### 1. Install server dependencies

```bash
pip install fastapi uvicorn websockets numpy faster-whisper ollama
```

### 2. Configure WiFi credentials

Copy the example file and enter your credentials:

```bash
cp credentials.h.example credentials.h
```

Edit `credentials.h` with your SSID and password:

```c
#define WIFI_SSID     "your_network"
#define WIFI_PASSWORD "your_password"
```

### 3. Configure the server

Modify the server settings in `server.py` if needed:

```python
OLLAMA_MODEL = "gemma4:e4b"
WHISPER_MODEL = "base"
```

Make sure Ollama is running, then start the server:

```bash
./start.sh
# or
uvicorn server:app --host 0.0.0.0 --port 8765 --reload
```

### 4. Upload firmware to the ESP32

1. Open `Monty.ino` with Arduino IDE
2. Select the ESP32-S3 board
3. Change the server IP in `Monty.ino`:

```c
const char* SERVER_HOST = "192.168.1.8"; // IP of your PC
```

4. Upload the firmware to the board

## Dashboard

Open `dashboard.html` in your browser to monitor the robot's status and view real-time logs.

## Autonomous Exploration

The **Exploration** tab lets you start, pause, resume, or stop a mission. During a mission the firmware performs 360° scans, selects the passage with the most measured free space, and advances in short bursts, re-evaluating its direction each time. The mission automatically ends 3 minutes after it starts, pause time included. The log in the tab shows the decisions made and the reasons for every stop during the dashboard session.

For a single scan, stop the mission and use the **Scan 360°** button. While a mission is running, manual movement commands and Follow mode are reserved for the autonomy layer; the general stop button always remains available.

The firmware aborts the mission in case of tilt, fall, contact (bumper), loss of connection to the server, or stale IMU data. While moving forward it also monitors frontal distance. Be aware that the frontal sensor does **not** detect all lateral obstacles or height differences (steps, drops). Test initially on a floor free of stairs, with the robot supervised.

During the scan, the firmware detects the sign of the yaw rate to determine right-hand rotation.

> **Note:** to use the exploration feature, update the ESP32-S3 firmware, the server, and the dashboard **together**.

## Skills

The system supports a modular skill architecture:

- **DateTime** — current time and date
- **News** — latest news
- **Weather** — weather forecast
- **Timer** — timer and alarm management
- **Sensor** — sensor readings (temperature, pressure, motion)
- **Web Search** — web searches
- **YouTube** — video search and playback

## Eye Display Emotions

The robot can express different emotions through the eye display:

`neutral` · `happy` · `sad` · `angry` · `surprised` · `sleepy` · `thinking` · `love` · `wink` · `skeptical` · `excited` · `confused`

## Persona & Persistent Memory

`soul.md` describes Monty's initial personality. The model may propose updates to it only for significant changes or stable preferences; the server accepts structured proposals, saves them, and announces every change by voice.

`memory.md` collects durable facts and preferences — with dates — that emerge from conversations and from significant events of the robot or of the skills. The server creates either file automatically if missing; you can view or edit them manually at any time.

`memory.md` stays local and is excluded from Git, so personal memories are never shared with the repository.

When the ESP32 finishes booting and audio and commands are connected, Monty invents and speaks a personalized greeting — once per power-on — drawing on its character and any persistent memories.

## Extending Monty with New Skills

1. Create a new file in `skills/` (e.g. `skills/my_skill.py`), following the `base.py` template
2. Implement the required methods by inheriting from `BaseSkill`
3. Register the skill in `skills/__init__.py`

## Firmware Compilation

Make sure you have installed:

- Arduino IDE 2.3.8 or higher
- ESP32 core 3.x
- All the libraries listed in the prerequisites

## Notes

**Note:** this project requires a local setup of **Ollama**, **faster-whisper**, and **Piper TTS** for full functionality.

## Contributing

Contributions are welcome! Open an issue or submit a pull request to improve the project. For issues or questions, please open an issue on GitHub.

## License

This project is open source. Feel free to modify and distribute it.

## Hardware References

- [ESP32-S3 Technical Reference Manual](https://www.espressif.com/en/products/socs/esp32-s3)
- [INMP441 datasheet](https://invensense.tdk.com/products/inmp441/)
- [MAX98357A datasheet](https://www.analog.com/en/products/max98357a.html)
- [BMP280 datasheet](https://www.bosch-sensortec.com/products/environmental-sensors/pressure-sensors/bmp280/)
- [MPU-6500 product page](https://invensense.tdk.com/products/mpu-6500/)
- [HC-SR04 ultrasonic sensor](https://www.sparkfun.com/datasheets/Sensors/Proximity/HCSR04.pdf)
- [DRV8871 motor driver](https://www.ti.com/product/DRV8871)
- [SSD1306 OLED controller](https://cdn-shop.adafruit.com/datasheets/SSD1306.pdf)
- [Ollama](https://ollama.com/) · [faster-whisper](https://github.com/SYSTRAN/faster-whisper) · [Piper TTS](https://github.com/rhasspy/piper)
