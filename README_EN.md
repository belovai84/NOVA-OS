# NOVA OS · Community — English installation and user guide

[Home](README.md) · [Svensk guide](README_SV.md)

Swedish-language firmware for the **Waveshare ESP32-C6-Touch-LCD-1.54** with 16 MB flash. The animated face, touch menus and “Hej Nova” wake phrase training run on the device. You can build and use the interface without a Google account or Cloudflare. Voice replies and web search require separate access to Gemini Live.

**Alpha.** This firmware targets this exact board. Check your board model and back up existing firmware and settings before installing. Other ESP32-C6 boards may have different pin assignments. This English guide does not imply that the device interface has been translated.

## Build and install

Install [ESP-IDF 5.5.1](https://docs.espressif.com/projects/esp-idf/en/v5.5.1/esp32c6/get-started/) with the ESP32-C6 tools. Open an activated ESP-IDF terminal. The first build downloads the dependencies listed in `dependencies.lock`.

```sh
git clone https://github.com/belovai84/NOVA-OS.git
cd NOVA-OS
idf.py set-target esp32c6
idf.py build
python -m serial.tools.list_ports
```

Connect the board using a USB data cable. Identify its serial port; replace PORT with that port. For a new board, run:

```sh
idf.py -p PORT flash
```

Existing boards may retain Wi-Fi credentials and settings after ordinary flashing. If you explicitly want a clean start, first back up the device, then run `idf.py -p PORT erase-flash` before flashing. This erases the entire flash, including any factory registration. Do not erase unless you accept that loss.

## First launch

1. Scan the QR code using your phone and join NOVA-Setup. Stay connected even if your phone warns that the network has no internet access.
2. Open the [setup page](http://192.168.4.1) while connected to this temporary network. Enter your own 2.4 GHz Wi-Fi network and password, or choose **Stäng** (Close) to try the interface offline.
3. Follow the microphone instructions and say “Hej Nova” three times. Retrain the phrase under **Mikrofon** (Microphone).
4. Swipe up from the face to open apps or down to open brightness and sound controls. Swipe the opposite way to close the panel.

Check that the face and both panels appear. Restart and check Wi-Fi reconnection. Test weather by selecting a location. Weather data is provided by [Open-Meteo](https://open-meteo.com/).

## Optional voice test over USB

Use your own Gemini API key and access to the model configured in `main/gemini.c`. Close the serial monitor first. Run this from the ESP-IDF environment with pyserial:

```sh
python tools/voice.py PORT
```

Enter your key at the hidden terminal prompt. The helper requests a short-lived token from Google and passes it to the device over USB. Say “Hej Nova” when the terminal displays Ready. Press Enter after the conversation for a new token, or q to quit. Search requiring a separate session may need your own token service. Model access, quotas and costs depend on your Google project. No shared AI service is included.

## Troubleshooting

- Build fails: check the ESP-IDF version, selected target and dependency installation.
- Board is not detected: try a USB data cable, identify the port again and close any application using it.
- Screen or touch does not work: confirm the exact hardware model before modifying firmware.
- Setup page is unavailable: confirm that the phone is still connected to NOVA-Setup.
- Voice does not respond: check the serial helper, model access, token and network connectivity. Do not post API keys or raw credentials.

## Privacy and contributing

Active voice mode sends audio to Google. False wake-ups can occur. Use a trusted network and protect the device physically. Flash settings are not encrypted by default. This version uses only the user's own cloud configuration, not factory credentials.

When reporting issues, include the board model, ESP-IDF version and steps to reproduce. Remove passwords, tokens, network names and private links. Never share a flash backup.

## Licences

Project code uses [Apache 2.0](LICENSE). The I2S and audio codec configuration in `main/audio.c` adapts Waveshare's factory example under the same licence. Montserrat in `main/nova_font.c` is covered by the [SIL Open Font License](OFL-Montserrat.txt). External components retain their own licences.
