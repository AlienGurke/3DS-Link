# 3DS Link – 3DS-App

Macht deinen 3DS zum Bildschirm und Controller für einen Emulator am PC:

- **[melonDS-Link](https://github.com/AlienGurke/melonDS-Link)** – DS-Spiele
- **[Azahar-Link](https://github.com/AlienGurke/Azahar-Link)** – 3DS-Spiele
- **[mGBA-Link](https://github.com/AlienGurke/mGBA-Link)** – GBA-Spiele (Bild oben)

Das Spiel läuft am PC. Der 3DS zeigt das Bild, schickt Tasten, Circle Pad, C-Stick
und Touchscreen, hält die Spielstände und trägt die Spielzeit in sein Aktivitätslog ein.
Alle drei Emulatoren können gleichzeitig verbunden sein.

**Getestet mit:** New 3DS XL mit Luma3DS v13.4 und einem Windows-PC. Andere Geräte und
Einstellungen sind nicht getestet.

Für die Spiele brauchst du deine eigenen Kopien. Diese App hilft nicht dabei, welche zu
bekommen.

## Installieren und verbinden

1. `3DS-Link.cia` mit FBI installieren (Symbol im HOME-Menü). Die `.cia` erzeugt der
   Workflow „3DS-Link“ unter GitHub Actions, oder du baust sie selbst (siehe unten).
2. App starten. Oben steht die IP-Adresse des 3DS.
3. Am PC in melonDS-Link, Azahar-Link oder mGBA-Link: **3DS Link → Mit 3DS verbinden…** und die IP
   eingeben (oder „Beim Start automatisch verbinden“).
4. Auf dem 3DS ein Spiel aus der Spieleliste wählen (A).

## Bedienung

| 3DS | Wirkung |
|---|---|
| HOME | 3DS-Link-Menü (das Spiel bekommt die Taste nie) |
| HOME im Menü | HOME-Menü des 3DS; dort bringt HOME die App wieder zurück |
| L + R + A | bestätigt alles, was sich nicht rückgängig machen lässt (anderes Spiel, Spiel beenden, Backup laden, App beenden) – B geht zurück |
| ZL + ZR zusammen | Vorspulen, solange gehalten (das Spiel bekommt dann keine der beiden Tasten); zweimal kurz getippt bleibt es an, bis du noch einmal tippst |
| Steuerkreuz hoch/runter halten | läuft schnell durch Listen und Menüs |
| in DS- und GBA-Spielen | ZR allein Vorspulen, C-Stick runter Spieleliste, C-Stick hoch DS-Größe unten bzw. GBA-Größe; nur DS: ZL Bildschirme tauschen |

**3DS-Link-Menü** (zeigt nur, was gerade passt):
- Spiel: Zurück zum Spiel · Spieleliste · Spiel am PC beenden · Spielstand-Backups
- Screenshot: Screenshot machen · was er zeigt (beide Bildschirme, nur oben, nur unten, getrennt)
- Bild: Bild unten an/aus (Touch geht weiter) · Bild oben an / aus / aus (dunkel) ·
  DS-Größe unten/oben · Bild-Takt (gleichmäßig, schnell, ruhig) · Bildfehler
- 3DS: Akku/WLAN oben · Vorspulen mit Doppeltipp an/aus · Ton beim Vorspulen · Spiel im Menü pausieren
- Uhrzeit · Spielzeit · Sprache · App beenden

**Spieleliste:** L/R wechselt zwischen „DS – melonDS“, „3DS – Azahar“ und „GBA – mGBA“. A startet,
X markiert als Favorit, Y lädt neu.
- DS: alle `.nds` aus `/roms/nds` auf der SD-Karte (änderbar mit `romdir=` in
  `sd:/3ds/3DS-Link.cfg`). „PC“ heißt: die ROM liegt schon am PC. melonDS kopiert sie beim
  ersten Start vom 3DS.
- GBA: alle `.gba` aus `/roms/gba`; mGBA kopiert sie beim ersten Start vom 3DS.
- 3DS: die auf diesem 3DS installierten Spiele und die aus Azahars Spieleliste. „PC“ heißt: in
  Azahars Spieleliste, also startbar; grau: nur auf diesem 3DS.
- Das zuletzt gespielte Spiel steht ganz oben (mit einem Dreieck vor dem Namen; der Favoriten-Stern bleibt), danach die Favoriten; bei den Favoriten und beim Rest jeweils zuerst, was am PC ist.
- Das laufende Spiel auswählen führt nur zurück ins Spiel – es wird nie neu gestartet.

**Zuklappen:** Das Spiel pausiert (Einstellung am PC). Nach dem Aufklappen verbindet sich der
3DS von selbst neu, und du bist wieder dort, wo du warst – im selben Emulator, im Spiel oder im
Menü. Meist ist die Verbindung nach 1–2 Sekunden da. Braucht der Router länger für die
IP-Adresse des 3DS, dauert es entsprechend länger.

## Bild

Beide Bildschirme kommen vom PC, in Azahar oben auch in 3D (3D-Regler).
- **Video (H.264):** über den Hardware-Decoder des New 3DS, flüssiger.
- **Kacheln:** ohne Hardware-Decoder; am Ende verlustfrei, bei viel Bewegung kurz gröber.

Qualität und WLAN-Priorität stellst du am PC ein (**3DS Link → Bild auf dem 3DS**).

## Spielstände

- **melonDS:** Gespeichert wird auf dem 3DS (`<ROM-Ordner>/saves/<Spiel>.sav`). Jedes Speichern
  im Spiel geht sofort an den 3DS – erst in eine Zwischendatei, dann ausgetauscht, damit ein
  WLAN-Abbruch nichts beschädigt. Wurde der Spielstand am PC geändert (ohne 3DS gespielt),
  fragt der 3DS, welcher gilt: A = PC, B = 3DS.
- **mGBA:** genauso, in `/3ds/open_agb_firm/saves/` – derselbe Spielstand wie in Advance Menu.
- **Azahar:** Beim Spielstart kommt der Spielstand vom 3DS (Einstellung). Jedes Speichern geht
  an den 3DS zurück, und noch einmal beim Beenden. Vorher wird geprüft, und der vorherige
  Spielstand des 3DS bleibt am PC als Backup.
- Die letzten Versionen liegen am PC als Backup. Zurückspielen: 3DS-Menü
  **Spielstand-Backups** (mit L + R + A bestätigen).

## Spielzeit

Mit **Spielzeit → Spielzeit ins Aktivitätslog des 3DS** trägt der 3DS die Spiele, die du über
ihn spielst, in sein eigenes Aktivitätslog ein – 3DS- und DS-Spiele (GBA-Spiele nie, die hält der PC fest), mit Pausen im HOME-Menü
und beim Zuklappen wie bei einem Spiel auf dem 3DS. Ist es aus, hält der PC die Zeit fest
(„mit dem 3DS gespielt“). Doppelt gezählt wird nichts. Das Dashboard am PC
(**3DS Link → Spielzeit → Dashboard öffnen**) zeigt alles zusammen. Details:
[`docs/pc-activity.md`](docs/pc-activity.md), [`docs/activity-log-archive.md`](docs/activity-log-archive.md).

## Dateien auf der SD-Karte

| Datei | Inhalt |
|---|---|
| `sd:/3ds/3DS-Link.cfg` | Einstellungen |
| `sd:/3ds/3DS-Link/favourites.txt` | Favoriten |
| `sd:/3ds/3DS-Link/titles.txt` | Namen der installierten Spiele (damit die 3DS-Liste sofort da ist) |
| `sd:/3ds/3DS-Link/Language/*.txt` | Texte zum Anpassen (`de.txt`, `en.txt`; ändert ein Update die Texte, werden sie neu geschrieben) |
| `sd:/3ds/3DS-Link/activity/` | Spielzeit-Archiv (eigene Daten und Kopien der PCs) |
| `sd:/3ds/3DS-Link/activity-check.txt` | Prüf-Log (Verbindung, Aufwachen, Beenden; ab 1 MB als `activity-check-old.txt` aufgehoben) |
| `sd:/3ds/3DS-Link/kernel-check` | (leere Datei, nur zur Fehlersuche) solange sie da ist, zählt das Prüf-Log die Kernel-Objekte (Ports, Threads); braucht Luma3DS |

## Sicherheit

Solange die App läuft, kann jedes Gerät im selben Netzwerk über sie auf die SD-Karte zugreifen.
Benutze sie nur in deinem eigenen Netz. Dateien, mit denen der 3DS startet (`boot.firm`, `/luma`,
`/gm9`), und `Nintendo 3DS` kann vom PC aus niemand ändern.

## Bauen

Mit devkitPro/devkitARM: `make` im Hauptordner erzeugt die `.3dsx`; die `.cia` baut
`cia/build-cia.sh` (makerom). GitHub Actions baut beides automatisch (Workflow „3DS-Link“).

Protokoll: `include/LinkProto.h` (TCP 6543–6545, UDP 6544 Eingaben, UDP 6545 Bild). Dieselbe
Datei liegt in melonDS-Link, Azahar-Link und mGBA-Link; alle vier müssen dieselbe Protokollversion haben.

ROMs werden komprimiert übertragen (LZ4 © Yann Collet, BSD-2-Lizenz, `lz4/LICENSE`).

## Lizenz

GPL-3.0-or-later (`LICENSE`).

## Herkunft

Die App ist im Fork [melonDS-Link](https://github.com/AlienGurke/melonDS-Link) entstanden
und wurde mit ihrem Verlauf in dieses Repo verschoben, damit sie auch andere Emulatoren
ansteuern kann.
