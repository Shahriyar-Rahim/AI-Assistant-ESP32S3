# Hardware wiring and validation

Target board: ESP32-S3 N16R8 (16 MB flash, 8 MB OPI PSRAM). Firmware pin assignments are centralized in [`../firmware/include/hardware_config.h`](../firmware/include/hardware_config.h). Confirm the exact board/module schematic before connecting power; this document is a wiring contract, not evidence that physical hardware was tested.

## INMP441 input — I2S0

| INMP441 | Connection |
|---|---|
| VDD | 3.3 V, with 1 µF decoupling capacitor to GND |
| GND | Common ground |
| L/R | GND (left channel) |
| WS/LRC | GPIO 17 |
| SCK/BCLK | GPIO 18 |
| SD | GPIO 15 |

Firmware uses I2S0 as an independent 16 kHz microphone receiver. The microphone supplies signed 24-bit samples left-aligned in 32-bit I2S slots; firmware converts them to signed 16-bit mono PCM. ESP-SR applies WebRTC noise suppression and voice activity detection before local command recognition; short environmental transients are gated, and VAD-cached samples preserve the beginning of speech. Noise rejection depends on microphone placement and room acoustics, so validate the threshold with the assembled device.

## MAX98357A output — I2S1

| MAX98357A | Connection |
|---|---|
| VIN | VBUS/5 V supply, within the module rating |
| GND | Common ground |
| BCLK | GPIO 4 |
| LRC | GPIO 8 |
| DIN | GPIO 16 |
| GAIN | GND |
| SD/EN | GPIO 5, with a 10 kΩ pull-down to common GND |

Connect the 4 Ω/8 Ω speaker across the amplifier's speaker output terminals, not to ground. Respect module, speaker, and power-supply current/thermal ratings. The amplifier has an independent I2S1 clock and DMA path. Add a 10 kΩ pull-down from SD/EN to common GND so the amplifier stays shut down while the ESP32 is resetting or its GPIO is not configured. Firmware configures GPIO5 low at the beginning of audio initialization, enables the amplifier only for sound playback, and mutes it after 600 ms without queued audio. On boot it initializes networking first, pauses microphone capture while attempting Wi-Fi for up to 10 seconds, then plays a two-second 660 Hz sine tone on I2S1 and writes a short silent tail. Capture resumes after local voice services initialize; if Wi-Fi is not configured or times out, startup continues offline. The speaker check itself does not depend on backend connectivity.

## SSD1306 OLED display — I2C0

| Display | Connection |
|---|---|
| VCC | 3.3 V (or the module's documented input voltage) |
| GND | Common ground |
| SDA | GPIO 1 |
| SCL | GPIO 2 |

The firmware probes the common SSD1306 I²C addresses 0x3C and 0x3D during startup and renders the live dashboard and animated face at 128×64. It configures I²C0 with internal pull-ups; use the module's pull-ups or add suitable external pull-ups if the bus is unreliable. If no OLED acknowledges either address, the firmware falls back to the ST7735 SPI display. When both are attached, the OLED is selected first. The SSD1306 panel is self-lit and does not use GPIO13.

## ST7735 1.8-inch 128×160 display — SPI2

| Display | Connection |
|---|---|
| VCC | 3.3 V |
| GND | Common ground |
| CS | GPIO 10 |
| DC/RS | GPIO 9 |
| RST | GPIO 14 |
| SDA/MOSI | GPIO 11 |
| SCK | GPIO 12 |
| LED (backlight positive) | GPIO 13 PWM, only if the TFT module's built-in current limiting and LED input current are GPIO-safe |

The firmware initializes the ST7735 controller and renders a live text dashboard with todo/reminder/note/notification/alarm counts, weather, calendar entries, and game state. With ESP-SR models installed on the microSD card, wake-word detection, a constrained English command grammar, and the game state machines run locally; supported games include Tic-Tac-Toe, Sudoku, Rock-Paper-Scissors, Number Guessing, Trivia, Hangman, and Word Association. Say “pass” or “skip” to pass where the game supports it; say “cancel,” “close the game,” “quit the game,” or “exit the game” to end a running game. The optional connected backend path remains available when local models are unavailable or the user explicitly says “ask online.” Simulated devices keep the backend-side game path (SIMULATED). Calendar notifications update the display and queue a generated alert tone. The face blinks while idle and animates its mouth, gaze, and slight head motion during listening/speech; mapped emoji icons and generated wake/game/notification tones are rendered/played through the existing display and I2S1 paths. General animation interpolation, physical tuning, and acoustic validation remain incomplete. Rendering uses the existing SPI2 driver and does not add a physical button. The TFT is selected only when no supported OLED responds at 0x3C/0x3D; the firmware cannot probe an SPI TFT's identity, so verify its wiring if neither display appears. It assumes the common 128×160 ST7735 panel mapping with zero row/column offset; some module revisions require a different tab/offset sequence or orientation. Confirm the exact board revision if the image is shifted, clipped, or color-inverted.

GPIO 13 LEDC brightness control is implemented for the TFT backlight pin. The reported module labels this pin `LED` and it has been confirmed to light when driven directly from GPIO13; use direct PWM only if the module's current limiting keeps the GPIO current within ESP32-S3 limits. Do not also connect that positive LED pin to 3.3 V when it is connected to GPIO13. If the module requires more current or lacks suitable current limiting, use an appropriate driver; the BC547 low-side circuit is not suitable for a positive-only LED input. Firmware build/source tests do not validate actual panel colors, offsets, OLED address, or backlight current.

There is no physical button. GPIO 5 is assigned to the amplifier shutdown/enable signal.

## microSD adapter — separate SPI3

The six-pin SPI microSD adapter uses a separate SPI3 bus at 1 MHz so it does not share the TFT's SPI2 pins:

| microSD adapter | Connection |
|---|---|
| VCC | 3.3 V |
| GND | Common ground |
| SCK / CLK | GPIO 38 |
| MOSI / DI | GPIO 39 |
| MISO / DO | GPIO 40 |
| CS / SS | GPIO 21 |

Use 3.3 V logic; ESP32-S3 GPIO pins are not 5 V tolerant. Only power an adapter from 5 V if its exact documentation confirms an onboard regulator and 3.3 V logic-level shifting. GPIO 39 and 40 also have JTAG functions; using them for SPI prevents using those pins for external JTAG. Confirm that GPIO 21 and 38–40 are exposed on the exact board. Format the card as FAT32. The adapter shown has no card-detect switch, so firmware polls card status and cannot guarantee detection of a card swap while files are open.

Ordinary local records and the compact backend memory snapshot use the ESP32's onboard flash filesystem (`littlefs` partition label, SPIFFS format); they do not require removable storage. A microSD card or USB flash drive can provide ESP-SR speech models and read-only audio/knowledge assets. If removable media or models are unavailable, built-in memory remains available, and Wi-Fi/backend voice operation can continue when configured. Backend-to-device memory sync is currently paused: the existing snapshot format is plaintext, and firmware flash/NVS encryption has not been provisioned. Do not enable sensitive-memory sync until encrypted transfer, protected device key provisioning, and encrypted flash storage are implemented and validated. Existing snapshots are not automatically erased. Device-to-backend synchronization of locally created records is not implemented.

After PlatformIO has downloaded ESP-SR (for example, after a firmware build), prepare the model folders on a mounted FAT32 microSD card or USB flash drive from the repository root. This copies model files only; it does not format or erase the destination:

```sh
bash scripts/prepare_sd_card.sh /path/to/mounted-storage
```

At the board, microSD is mounted at `/sd` and USB mass storage at `/usb`. Keep the same `/models`, `/audio`, `/kb`, and `kb_index.csv` layout on either medium. If both contain speech models, firmware prefers microSD, then USB. Audio prompts and knowledge assets are searched in onboard flash, microSD, then USB. Saved tasks, notes, schedules, and backend snapshots remain on onboard flash; serial uploads still target microSD only.

The device serves a local read-only storage dashboard at `http://<device-ip>/storage` on port 80; the assigned IP and dashboard URL are logged and shown on the page. If Wi-Fi is unavailable, join the `Buddy-Setup-<MAC suffix>` access point and use `http://192.168.4.1/storage`. The page reports USB, microSD, local-flash, model-file, offline-recognizer, Wi-Fi, and backend status. It can browse and download microSD/USB files and download the onboard `usage.csv` event log; it does not write or delete files through the dashboard. The browser is accessible to clients on the same local subnet, so use it only on a trusted network. Offline voice commands require the recognizer to finish loading; model files being detected alone does not mean offline voice is ready. Firmware starts local recognition before Wi-Fi initialization to preserve internal DMA memory. The setup AP fallback is skipped if internal heap headroom is below the safe threshold, preventing a Wi-Fi allocation panic; the serial log reports this condition. Voice commands include “check storage” and “list USB files”; “search for …” searches local knowledge assets on flash, SD, or USB.

USB flash support uses the ESP-IDF USB host and mass-storage drivers and can coexist with the USB camera driver; TinyUSB is not required. On the dual-Type-C ESP32-S3 N16R8 board with a `USB-OTG` jumper on the underside, bridge only the two pads marked `USB-OTG` to enable the board's OTG power path. Do this with the board unplugged, then power the board through `COM` and connect the peripheral to `USB`. Do not bridge the nearby `COM`/`USB` test pads or connect both Type-C ports to independent power sources after bridging, as that can back-feed VBUS. Firmware installs the ESP-IDF USB host before Wi-Fi with `root_port_unpowered=false` and does not turn the host port off during networking. This keeps the USB host port enabled, but does not generate or boost 5 V or compensate for supply-voltage sag. Never connect VBUS to an ESP32 GPIO. If the board revision lacks this jumper, the port loses VBUS under load, or the drive draws more current than the board supply can provide, use a separately powered OTG adapter/hub. A high-current drive, unsupported partition table, or non-FAT32 filesystem may prevent mounting. Firmware does not format the drive and does not write assistant data to it. On connection, serial logs should report `USB flash detected` and `USB flash mounted for assistant assets at /usb`; on an unsupported filesystem, the mount error is logged and the drive is left unchanged.

You can also transfer files over the board's USB-to-UART serial connection without removing the microSD card from its adapter. Flash firmware containing the uploader, insert a FAT32 card, close any serial monitor using the port, install `pyserial`, then run:

```sh
python -m pip install pyserial
bash scripts/prepare_sd_card.sh --serial /dev/ttyACM0
```

Replace `/dev/ttyACM0` with the board's actual serial port (for example, `COM5` on Windows). The uploader uses UART0 at 115200 baud. The host script waits for the firmware's ready message, sends files in acknowledged chunks, and the ESP32 checks each file's SHA-256 before replacing it on the card. Only files under `/models/`, `/audio/`, `/kb/`, and the root `kb_index.csv` can be uploaded. It does not format the card. Keep the ESP32 powered and connected until the script reports completion; if the card is absent or not FAT32, the upload will fail. To populate a USB flash drive, prepare it on the host computer using the mounted-storage command above; the firmware does not upload files to USB.

To copy the ESP32's mounted microSD `/models` directory back to the PC for diagnosis, flash firmware with serial read-back support, close other serial monitors, and run:

```sh
python scripts/download_sd_card.py --port /dev/ttyACM0 --destination ./sd-card-copy
```

The read-back command is read-only and restricted to `/sd/models`; it lists the mounted directory and transfers files in CRC-checked chunks. A successful transfer confirms the card is mounted and exposes the model names and sizes. It does not change or erase files on the card.

The script copies Espressif's English `wn10_en_heybuddy` WakeNet10 and `mn7_en` MultiNet7 data, including MultiNet's FST files, into `/models/`. It renames the ESP32-S3 WakeNet `p1` data to the runtime filenames and gives the FST directory the metadata marker expected by ESP-SR's model scanner. It does not format the destination or remove existing files. The firmware requires non-empty `/models/wn10_en_heybuddy/wn10_data`, `/models/mn7_en/mn7_data`, both models' `_MODEL_INFO_` markers, and the FST command file before attempting offline recognition. To use knowledge search, add `kb_index.csv` with rows in `keyword1;keyword2,kb/relative-file.txt,Title` format and put the matching text files under `/kb/` on the same storage device.

English text-to-speech is not embedded. Voice commands can use optional prerecorded WAV prompts from `/audio/` (`wake.wav`, `reply.wav`, and `sd_inserted.wav`); files must be RIFF/WAVE, 16 kHz, mono, signed 16-bit PCM. The display shows local text responses and generated tones provide feedback; without a compatible recorded prompt, dynamic text answers are not spoken. When local speech models are unavailable or the card is removed, the existing backend audio path remains available. With local recognition active, microphone audio stays on-device unless the user says “ask online.” In that mode the ESP keeps forwarding audio through backend replies, renews the window when the backend returns to listening, and closes it when the backend returns to idle. The user can also say “stop listening” to close the online window locally. Both local and backend listening sessions return to idle after 25 seconds without speech.

## Backend voice selection and personalization

When the device is connected to the backend, saying “hey buddy” or “buddy” gets one of several short acknowledgements that rotate between wake-ups, then the assistant listens for your request. Say “switch to male voice” or “switch to female voice” for an immediate explicit choice, or “change your voice” to toggle to the other voice. Cloud TTS selects the matching provider voice; local eSpeak NG supports both voices, and local Piper can use `PIPER_VOICE_MODEL_FEMALE` and `PIPER_VOICE_MODEL_MALE`. Voice choice changes do not bypass the backend's provider credentials or local speech-engine requirements. Conversation personalization is separate and opt-in in the dashboard. When enabled with `VOICE_ENCRYPTION_KEY`, voice interactions are encrypted and retained for the configured period to learn response-style preferences and provide more continuity over recurring days; the dashboard can disable personalization or clear its history.

## Wi-Fi setup and travel dashboard

On first boot, the firmware starts the visible WPA2 setup AP (`Buddy-Setup-<MAC suffix>`, password `BuddySetup-ESP32S3`). After Wi-Fi/backend configuration, a normal boot starts station mode only, avoiding the extra AP radio while connecting. If the saved Wi-Fi does not appear, authentication fails, or the station does not receive an IP address within 10 seconds, the firmware enables the setup AP and dashboard so credentials can be corrected. Connect to the AP and open `http://192.168.4.1/` directly. The portal accepts IPv4 clients on the setup AP subnet, including IPv4-mapped IPv6 sockets. For a deployed backend, enter its public DNS hostname, `https://` URL, or `wss://` URL (optionally with a port, and without an API path); the firmware uses secure `wss://`. For a trusted local network, enter `ws://192.168.10.163:8000` with your backend machine's private LAN IP and port; private RFC1918 IPv4 addresses are accepted and use unencrypted `ws://`. The device and backend must be on the same reachable LAN, and port 8000 must be accessible. Do not use the unencrypted option on public or untrusted Wi-Fi. Device ID and token can be left unchanged on reconfiguration. Captive DNS and Wi-Fi scanning are not implemented. The status page distinguishes router association from successful DHCP/IP connection and shows the station IP when assigned. Because the AP password is shared and compiled into firmware, anyone nearby who knows it can attempt to access the setup network; change the constant in `firmware/main/device_network.cpp` before deploying devices outside a trusted environment. NVS-at-rest encryption is not enabled; physical possession of the board can expose saved credentials.

To erase all flash contents, including saved Wi-Fi/backend configuration, then rebuild and flash firmware:

```sh
pio run -d firmware -t erase
pio run -d firmware -t upload
```

This erases the firmware as well as configuration. Connect the board over USB and run both commands from the repository root; the setup AP returns after the firmware is uploaded and boots.

## Before power-on

1. Verify board pin numbering, module logic voltage, common ground, and all connections with power disconnected.
2. Verify GPIO 5 strapping behavior on the specific board and amplifier module before relying on it as the shutdown/enable signal.
3. Check that the selected N16R8 board has OPI PSRAM and 16 MB flash; the PlatformIO board definition cannot validate the physical module.
4. Confirm speaker impedance, amplifier rating, USB/VBUS supply capacity, and backlight driver current.
5. Flash and test microphone capture, playback, display buses, simultaneous audio, and thermal behavior individually before end-to-end use.

No physical board, display, microphone, amplifier, speaker, or electrical measurement was available during software validation.
