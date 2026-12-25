# NOVA OS · Community – svensk installations- och bruksanvisning

[Startsida](README.md) · [English guide](README_EN.md)

Svensk firmware för **Waveshare ESP32-C6-Touch-LCD-1.54** med 16 MB flash. Ansiktet, pekmenyerna och träningen av ”Hej Nova” körs på kortet. Du kan bygga och använda gränssnittet utan Google-konto eller Cloudflare. Röstsvar och webbsökning kräver separat åtkomst till Gemini Live.

**Alpha.** Avsett för just detta kort. Kontrollera modellen och säkerhetskopiera befintlig firmware och inställningar före installation. En annan ESP32-C6 kan ha helt andra anslutningar.

## Bygg och installera

Installera [ESP-IDF 5.5.1](https://docs.espressif.com/projects/esp-idf/en/v5.5.1/esp32c6/get-started/) med verktygen för ESP32-C6. Öppna en aktiverad ESP-IDF-terminal. Första bygget hämtar biblioteken i `dependencies.lock`.

```sh
git clone https://github.com/belovai84/NOVA-OS.git
cd NOVA-OS
idf.py set-target esp32c6
idf.py build
python -m serial.tools.list_ports
```

På ett nytt kort, byt ut PORT mot rätt USB-port och kör följande.

```sh
idf.py -p PORT flash
```

**Begagnat kort?** Vanlig flashning kan behålla gamla Wi-Fi-uppgifter och inställningar. Om du vill börja helt från noll, säkerhetskopiera först och kör `idf.py -p PORT erase-flash` före flashning. Det raderar hela kortet, inklusive eventuell fabriksregistrering.

## Första starten

1. Skanna QR-koden med mobilkameran och anslut till NOVA-Setup. Stanna kvar även om mobilen varnar för att nätet saknar internet.
2. Öppna [installationssidan](http://192.168.4.1) i det tillfälliga nätet. Ange ditt eget 2,4 GHz-nät och lösenord. Välj Stäng för att prova gränssnittet offline.
3. Följ mikrofonens instruktioner och säg ”Hej Nova” tre gånger. Du kan träna om frasen under Mikrofon.
4. Från ansiktet, svep upp för appar eller ned för ljus och ljud. Svep åt motsatt håll för att stänga panelen.

Kontrollera att ansiktet visas och att båda panelerna fungerar. Starta om och kontrollera att kortet återansluter. Testa vädret genom att välja en ort. Väderdata kommer från [Open-Meteo](https://open-meteo.com/).

## Frivilligt rösttest via USB

Med egen Gemini API-nyckel och tillgång till modellen i `main/gemini.c` kan du testa ett samtal. Stäng seriemonitorn först. Kör i ESP-IDF-miljön med pyserial.

```sh
python tools/voice.py PORT
```

Ange nyckeln i den dolda terminalfrågan. Verktyget ber Google om en engångstoken och skickar den via USB till enheten. Säg ”Hej Nova” när terminalen visar Ready. Tryck Enter efter samtalet för en ny token eller q för att avsluta. Sökning som startar en extra session kan kräva en egen tokentjänst. Tillgång, kvoter och avgifter beror på ditt Google-projekt. Ingen delad AI-tjänst ingår.

## Integritet och bidrag

Aktivt röstläge skickar ljud till Google. Felaktig väckning kan förekomma. Använd ett betrott nät och skydda kortet fysiskt. Inställningar i flash är inte krypterade som standard. Den här versionen läser bara användarens egen molnkonfiguration. Fabriksuppgifter används inte.

Skicka gärna felrapporter med kortmodell, ESP-IDF-version och steg för att återskapa felet. Ta bort lösenord, token, nätverksnamn och privata länkar. Dela aldrig en flashkopia.

## Licenser

Projektkoden använder [Apache 2.0](LICENSE). I `main/audio.c` har vi anpassat I2S- och ljudkretskonfigurationen från Waveshares fabriksexempel under samma licens. Montserrat i `main/nova_font.c` omfattas av [SIL Open Font License](OFL-Montserrat.txt). Externa komponenter behåller sina respektive licenser.
