# NOVA OS Community — proposed v0.1.0-alpha source release

## English

First proposed versioned source release for Waveshare ESP32-C6-Touch-LCD-1.54 (16 MB). Includes Swedish-language face and touch menus, local wake phrase training, Wi-Fi setup, Open-Meteo weather and optional Gemini Live voice testing with the user's own access.

- [English installation and user guide](README_EN.md)
- [Swedish installation and user guide](README_SV.md)
- [Apache 2.0 licence](LICENSE)

## Svenska

Första föreslagna versionsreleasen av källkoden för Waveshare ESP32-C6-Touch-LCD-1.54 (16 MB). Innehåller svenskt ansikte och pekmenyer, lokal träning av väckningsfras, Wi-Fi-installation, Open-Meteo-väder och frivilligt rösttest med egen Gemini-åtkomst.

- [Svensk installations- och bruksanvisning](README_SV.md)
- [Engelsk installations- och bruksanvisning](README_EN.md)

## Verification checklist / Checklista

A newly built firmware image must not be presented as verified until the following are completed. A source-only alpha can be published with these limitations explicitly stated.

- [ ] Clean ESP-IDF 5.5.1 build.
- [ ] Confirm board model and flash layout.
- [ ] Verify first boot, touch navigation and offline UI.
- [ ] Verify Wi-Fi setup and reconnect after restart.
- [ ] Verify microphone training and optional voice test with user credentials.
- [ ] Confirm binary image provenance, flash addresses and checksums before distributing a prebuilt image.

No newly verified binary or hardware test is claimed for this documentation update. Do not distribute device flash dumps containing credentials.

## Suggested repository topics / Föreslagna söktaggar

esp32, esp32-c6, voice-assistant, ai-assistant, gemini, esp-idf, iot, embedded, wake-word, waveshare, firmware, open-source, lvgl.
