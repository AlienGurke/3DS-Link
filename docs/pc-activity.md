# Spielzeit am PC (Azahar-Link, melonDS-Link, mGBA-Link)

Alle drei Emulatoren schreiben die Spielzeit auf dem PC nach **`%APPDATA%\3DS-Link\`**
(Linux/macOS: der allgemeine Datenordner, z. B. `~/.local/share/3DS-Link/`).
Einstellung: Menü 3DS Link > Spielzeit > „Spielzeit auf diesem PC erfassen“ (Standard an).

```
3DS-Link\
  pc-id.txt              ← Kennung dieses PCs (16 Hex-Ziffern), einmal erzeugt
  dashboard.html         ← von „Dashboard öffnen“ geschrieben (Dashboard mit allen Daten)
  activity\
    pc-<id>\             ← ein Ordner je PC; nur dieser PC schreibt hinein
      pc.txt, titles.txt, azahar.bin, melonds.bin, mgba.bin
    3ds-<Konsolen-ID>\   ← ein Ordner je 3DS (Kopie vom 3DS)
```

Jeder Ordner gehört genau einem Gerät; alle anderen haben nur Kopien. Zusammenführen heißt:
Ordner zusammenkopieren (z. B. `pc-…` eines zweiten PCs in `activity\`). Doppeltes zählt
das Dashboard einmal. Die erste Version schrieb direkt in `activity\`; diese Dateien werden
beim ersten Start in `pc-<id>\` verschoben (nur umbenannt).

3DS Link > Spielzeit > **Dashboard öffnen** schreibt `dashboard.html` (Dashboard-Link mit allen
Dateien aus `activity\` darin) und öffnet es im Browser – ohne Ordnerauswahl, auch offline.
Ordner öffnen > Spielzeit öffnet `activity\`.

| Datei | Inhalt |
|---|---|
| `pc.txt` | `id=` Kennung des PCs, `name=` Anzeigename (darf man ändern) |
| `titles.txt` | `Title-ID<TAB>Name` jedes dort gespielten Spiels (Namen ohne 3DS) |
| `azahar.bin` | Sitzungen in Azahar-Link |
| `melonds.bin` | Sitzungen in melonDS-Link |
| `mgba.bin` | Sitzungen in mGBA-Link (GBA-Spiele) |
| `icons\<Title-ID>.smdh` | Icon eines in Azahar gespielten Spiels (aus dem Spiel, einmal je Titel) |
| `icons\<Title-ID>.bnr` | Banner eines in melonDS gespielten DS-Spiels (Icon + Namen, die ersten 0x840 Bytes) |

Die Icons bleiben auf deinen Geräten (PC, 3DS, Browser) – sie werden nirgends hochgeladen.

## `azahar.bin` / `melonds.bin` / `mgba.bin`

Alles Little Endian. Kopf 16 Bytes: `"3DSLPCPL"`, u32 Version (2), u32 Eintragsgröße (32;
Version 1 hatte 24 Bytes ohne Konsole – solche Dateien werden beim nächsten Spielstart
umgewandelt). Danach Einträge, ältester zuerst, nur angehängt:

| Offset | Typ | Inhalt |
|---|---|---|
| 0x00 | u64 | Title-ID. DS-Spiele (melonDS): `00048004` + Spielcode als ASCII, erster Buchstabe oben (z. B. `ADAE` → `0004800441444145`) – so trägt sie auch der 3DS ein. GBA-Spiele (mGBA): wie Advance Menu sie vergibt – `47424100` + Spielcode aus dem ROM-Kopf (0xAC, z. B. `BPEE` → `4742410042504545`), ohne gültigen Code (A–Z, 0–9) `4742412D` + CRC32 des kleingeschriebenen Dateinamens (`<name>.gba`) |
| 0x08 | u32 | Start, Ortszeit des PCs in Sekunden seit 1.1.2000 (wie der 3DS zählt) |
| 0x0C | u32 | gespielte Sekunden, ohne Pausen |
| 0x10 | u32 | Spielcode (DS und GBA, sonst 0; Advance Menus `gba.bin`: 0) |
| 0x14 | u16 | Flags: 1 = mit dem 3DS gespielt (die ganze Sitzung verbunden), 2 = normal beendet (fehlt nach einem Absturz) |
| 0x16 | u16 | reserviert (0) |
| 0x18 | u64 | mit Flag 1: Konsolen-ID dieses 3DS (0 = unbekannt) |

**Spielzeit wird genau einmal festgehalten:** Ist der 3DS verbunden, spielt man auf dem 3DS
(nur mit größerem Bild) – der Emulator sagt dem 3DS, welches Spiel läuft (`LINK_CMD_PLAYING`),
und der 3DS trägt es in sein eigenes Aktivitätslog ein (3DS- und DS-Spiele). Der PC hält dann
nichts fest. Ohne 3DS hält der PC die Zeit fest. Kommt der 3DS während des Spielens dazu oder
geht weg, endet die Sitzung dort und eine neue beginnt.

**GBA-Spiele kommen nie ins Aktivitätslog des 3DS** (es sind keine Titel des 3DS): Für ihre
Title-IDs antwortet der 3DS auf `LINK_CMD_PLAYING` immer 0, mGBA-Link behält die Sitzung (mit
dem 3DS: Flag 1 und Konsolen-ID). Auf der GBA-Hardware des 3DS gespielt schreibt Advance Menu
`3ds-<Konsolen-ID>/gba.bin` (gleiches Format) – das Dashboard führt beides als ein Spiel zusammen.

Nur wenn der 3DS es nicht selbst eintragen kann (ältere 3DS-App, ein Eintrag, der die Prüfung
nicht bestanden hat), behält der PC die Sitzung mit Flag 1 und der Konsolen-ID – das Dashboard
zählt sie bei diesem 3DS (ohne ID bei dem einzigen vorhandenen).

Der Eintrag entsteht beim Start und wird alle 30 Sekunden, beim Pausieren und beim Beenden
aktualisiert – nach einem Absturz fehlen also höchstens 30 Sekunden. Ein abgeschnittener
letzter Eintrag wird beim nächsten Start überschrieben. Eine Datei, die nicht mit dem Kopf
beginnt, wird nie angefasst.

## Im Dashboard

- Jeder Emulator auf jedem PC ist eine eigene Quelle („Name · Azahar“), wählbar im Kopf.
- Mit dem 3DS gespielt (Flag 1, nur als Ersatz) zählt beim 3DS; hat er dasselbe Spiel innerhalb
  von ±3 Minuten selbst eingetragen, zählt nur sein Eintrag.
- Derselbe Ordner doppelt (z. B. eine Kopie) zählt einmal: Quelle + Title-ID + Start.

## Austausch mit dem 3DS

Auf der SD-Karte gilt dieselbe Struktur: `sdmc:/3ds/3DS-Link/activity/3ds-<Konsolen-ID>/`
(die eigenen Dateien des 3DS – frühere Versionen schrieben direkt nach `activity/`, sie werden
einmal verschoben) und `activity/pc-<id>/` (Kopien der PCs).

Beim Verbinden meldet sich der Emulator mit `LINK_CMD_ACTIVITY` (Kennung + Name des PCs):

- **Neuer PC:** Der 3DS fragt einmal: A – Ja, mein PC / B – Nein, fremder PC / X – Später
  fragen. Die Antwort steht in `sdmc:/3ds/3DS-Link/pcs.txt`; ändern unter 3DS Link-Menü >
  Spielzeit (A ändern, X Spielzeit des PCs löschen – danach tauscht er nichts aus).
- **Mein PC:** Sein Ordner geht auf den 3DS (Emulator: „Spielzeit an den 3DS senden“, Standard
  an). Mit „Alle Daten auf meine PCs kopieren“ am 3DS (Standard aus) kommen alle Ordner des 3DS
  auf den PC. Kopien anderer Geräte werden weitergegeben, die weiter fortgeschrittene ersetzt
  die andere (Dateien wachsen nur).
- **Fremder PC:** nichts wird ausgetauscht; seine Kopien werden auf meinen PCs entfernt.

Jeder Ordner gehört genau einem Gerät; in den eigenen Ordner des 3DS schreibt kein PC, in den
eigenen Ordner eines PCs kein anderes Gerät. Hochgeladen wird als `<Datei>.part`, dann
getauscht; Reste räumt der 3DS danach weg. Sicherheitskopien (`-initial`, `-copy`) bleiben auf
der SD-Karte.
