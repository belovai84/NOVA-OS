# NOVA OS · Community

**An open-source ESP32-C6 voice assistant firmware with an animated face, touch interface and optional Gemini Live integration.**

[🇸🇪 Svenska – installation och bruksanvisning](README_SV.md) · [🇬🇧 English – installation and user guide](README_EN.md)

**Alpha · ESP-IDF 5.5.1 · Apache 2.0**

NOVA OS Community targets the Waveshare ESP32-C6-Touch-LCD-1.54 (16 MB flash). Its Swedish interface and local wake-phrase training can be used without a Google account or Cloudflare. Network features require internet access; optional cloud voice replies require the user's own Gemini access.

## Features / Funktioner

| English | Svenska |
|---|---|
| Animated face and touch menus | Animerat ansikte och pekmenyer |
| Local “Hej Nova” phrase training | Lokal träning av väckningsfrasen ”Hej Nova” |
| Wi-Fi setup via QR code and local page | Wi-Fi-installation via QR-kod och lokal sida |
| Brightness and audio controls | Ljus- och ljudinställningar |
| Weather via Open-Meteo | Väder via Open-Meteo |
| Optional Gemini Live voice experiment | Frivilligt rösttest med Gemini Live |

## Installation / Install

Read the guide for your language and confirm the exact board model. Install ESP-IDF 5.5.1, then build from source. Back up existing firmware and settings before flashing.

- [Svenska](README_SV.md)
- [English](README_EN.md)

## Status and limitations / Status och begränsningar

This is alpha firmware, not a general desktop operating system or a production-ready voice assistant. Only the specified board is targeted. The firmware interface is Swedish; the documentation is bilingual. No newly verified prebuilt binary is included in this documentation update. Cloud model availability and quotas can change.

Detta är alpha-firmware, inte ett allmänt operativsystem för datorer. Endast specificerat kort avses. Gränssnittet är svenskt; dokumentationen finns på svenska och engelska. Ingen nyverifierad binärfil ingår i denna dokumentationsuppdatering.

[Release notes and verification checklist](RELEASE_NOTES.md)

## Privacy and licence / Integritet och licens

Active voice mode sends audio to Google. Flash settings are not encrypted by default. Never share credentials or flash backups.

Project code: [Apache 2.0](LICENSE). Adapted Waveshare code and Montserrat attribution are documented in the language guides; external dependencies retain their respective licences.
