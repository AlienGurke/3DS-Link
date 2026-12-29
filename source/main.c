/*
    3DS Link (formerly melonDS Link) - 3DS side

    Turns the 3DS into a controller (buttons + touch) for melonDS on the PC,
    shows the DS bottom screen streamed from the PC, and gives melonDS
    access to files on the SD card (saves, ROMs).

    C-Stick up: switch between original size (1:1) and zoom (full screen).
    HOME: the 3DS Link menu (HOME again: the HOME Menu).
*/

#include <3ds.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "LinkProto.h"
#include "lz4.h"

#define SOC_ALIGN       0x1000
#define SOC_BUFFERSIZE  0x100000

static bool readRawRtc(u64* ms);

/* ------------------------------------------------------------------ */
/* shared state between main thread and server thread                  */

static LightLock g_lock;
/* The system services, opened ONCE before the threads start and closed after they ended:
   opening and closing them on every question (several threads, every half second) raced
   libctru's counters - a handle closed under another thread, a handle number then used for a
   different service - and while ptm was busy writing its log, the closed sessions piled up
   in the service manager. The 3DS crashed after the app ended (in sm, or the HOME Menu). */
static bool g_svcAm = false, g_svcCfg = false, g_svcPtmSysm = false, g_svcMcu = false, g_svcPtmu = false, g_svcAc = false;
/* gsp::Lcd (screen lights): opened and closed with the others, but used only by the main
   thread (the APT hook runs there too) - so used without g_svcLock, which a background
   question can hold for seconds */
static volatile bool g_svcLcd = false;
/* While the HOME Menu is in front (or the 3DS sleeps) the app holds none of these sessions:
   the HOME Menu needs the same services, and their number of sessions is small. g_svcLock
   (recursive) around every use; suspending waits until a question in progress is answered. */
static RecursiveLock g_svcLock;
#define SVC_BEGIN() RecursiveLock_Lock(&g_svcLock)
#define SVC_END() RecursiveLock_Unlock(&g_svcLock)
/* set (by the APT hook) before it waits for the lock to let the services go: work that asks
   many questions in a row (steps, Activity Log pieces) stops asking, so the HOME Menu or the
   sleep waits for one question at most */
static volatile bool g_svcClosing = false;

static void svcOpenAll(void)
{
    SVC_BEGIN();
    if (!g_svcAm) g_svcAm = R_SUCCEEDED(amInit());
    if (!g_svcCfg) g_svcCfg = R_SUCCEEDED(cfguInit());
    if (!g_svcPtmSysm) g_svcPtmSysm = R_SUCCEEDED(ptmSysmInit());
    if (!g_svcMcu) g_svcMcu = R_SUCCEEDED(mcuHwcInit());
    if (!g_svcPtmu) g_svcPtmu = R_SUCCEEDED(ptmuInit());
    if (!g_svcAc) g_svcAc = R_SUCCEEDED(acInit());
    if (!g_svcLcd) g_svcLcd = R_SUCCEEDED(gspLcdInit());
    g_svcClosing = false;
    SVC_END();
}

static void svcCloseAll(void)
{
    g_svcClosing = true;
    SVC_BEGIN();
    if (g_svcLcd) gspLcdExit();
    g_svcLcd = false;
    if (g_svcAc) acExit();
    if (g_svcPtmu) ptmuExit();
    if (g_svcMcu) mcuHwcExit();
    if (g_svcPtmSysm) ptmSysmExit();
    if (g_svcCfg) cfguExit();
    if (g_svcAm) amExit();
    g_svcAc = g_svcPtmu = g_svcMcu = g_svcPtmSysm = g_svcCfg = g_svcAm = false;
    SVC_END();
}
static volatile bool g_suspended = false;   /* in the HOME Menu or asleep: background work waits */
/* HOME Menu visits: when the app went there and came back (osGetTime) - the HOME press that
   brings it back is not taken as a new one, and the time there is not played time */
static volatile u64 g_homeAt = 0, g_homeBackAt = 0;
/* Back from the HOME Menu by pressing HOME there: that press reaches the app as well, after
   it is back - up to ~1-2 s later (the HOME Menu's closing animation). It is not taken: once,
   within 2 s of coming back (13.12.: 0.8 s was too short - HOME in the HOME Menu then
   seemed not to work: the press opened the 3DS Link menu or went straight back). */
#define HOME_SWALLOW_MS 2000
static volatile bool g_homeSwallow = false;
static volatile bool g_homeNote = false;   /* a visit for the Activity Log thread to note */
static u64 g_appStart = 0;   /* when the app started (osGetTime) */
static volatile bool g_arcHurry = false;    /* the app ends: no waiting, no system data */
static volatile int g_lockWaitLine = 0, g_lockWaitHeldAt = 0;
static volatile u64 g_lockWaitMs = 0;
/* g_lock with a note of where it was taken: if the main loop waits long for it, the check
   log says who held it (the main loop stood still for seconds) */
static volatile int g_lockLine = 0;
static volatile u64 g_lockSince = 0;
static void glock(int line)
{
    u64 t0 = osGetTime();
    int holder = g_lockLine;   /* who has it now (0: nobody, as far as it shows) */
    LightLock_Lock(&g_lock);
    u64 waited = osGetTime() - t0;
    if (waited > 300 && g_lockWaitLine == 0) { g_lockWaitMs = waited; g_lockWaitHeldAt = holder; g_lockWaitLine = line; }
    g_lockLine = line;
    g_lockSince = osGetTime();
}
#define GLOCK() glock(__LINE__)
#define GUNLOCK() (g_lockLine = 0, LightLock_Unlock(&g_lock))
static volatile bool g_running = true;
static volatile bool g_tcpConnected = false;
static char g_statusText[128] = "";
static char g_peerName[32] = "";

/* ------------------------------------------------------------------ */
/* text: the console font is code page 437 (has ä ö ü ß é ...), our    */
/* strings and file names are UTF-8                                     */

static void utf8ToCp437(char* out, size_t outSize, const char* in)
{
    static const struct { u32 cp; u8 c; } map[] = {
        {0xE4,0x84},{0xF6,0x94},{0xFC,0x81},{0xC4,0x8E},{0xD6,0x99},{0xDC,0x9A},{0xDF,0xE1},
        {0xE9,0x82},{0xE8,0x8A},{0xEA,0x88},{0xEB,0x89},{0xE0,0x85},{0xE1,0xA0},{0xE2,0x83},
        {0xE7,0x87},{0xC7,0x80},{0xC9,0x90},{0xED,0xA1},{0xEC,0x8D},{0xEE,0x8C},{0xEF,0x8B},
        {0xF3,0xA2},{0xF2,0x95},{0xF4,0x93},{0xFA,0xA3},{0xF9,0x97},{0xFB,0x96},{0xF1,0xA4},
        {0xD1,0xA5},{0xE5,0x86},{0xC5,0x8F},{0xE6,0x91},{0xC6,0x92},{0xFF,0x98},{0xBF,0xA8},
        {0xA1,0xAD},{0xB0,0xF8},{0x2013,'-'},{0x2014,'-'},{0x2026,'.'},{0x2019,'\''},{0x201E,'"'},
        {0x201C,'"'},{0x201D,'"'},{0xE9,0x82},
    };
    size_t o = 0;
    const u8* p = (const u8*)in;
    while (*p && o + 1 < outSize)
    {
        u32 cp;
        if (*p < 0x80) cp = *p++;
        else if ((*p & 0xE0) == 0xC0 && p[1]) { cp = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F); p += 2; }
        else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) { cp = ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); p += 3; }
        else { p++; while ((*p & 0xC0) == 0x80) p++; cp = '?'; }
        u8 c = '?';
        if (cp < 0x80) c = (u8)cp;
        else for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) if (map[i].cp == cp) { c = map[i].c; break; }
        out[o++] = (char)c;
    }
    out[o] = 0;
}

/* languages (English is the default) */
enum { LANG_EN, LANG_DE, LANG_COUNT };
static int g_lang = LANG_EN;
static const char* const g_langCodes[LANG_COUNT] = { "en", "de" };
static volatile u8 g_haveLangEvent = 0;   /* tell the emulators about a new language (bits: CI) */

/* the emulator on the PC (LINK_CLIENT_*, from its HELLO; remembered in the
   settings). Azahar runs 3DS games: their bottom screen is shown 1:1, the
   C-stick belongs to the game and there is no game list. */
static volatile u32 g_client = LINK_CLIENT_MELONDS;
static volatile bool g_clientChanged = false;   /* server thread -> main loop */
#define NATIVE() (g_client == LINK_CLIENT_AZAHAR)

/* All emulators may be connected at once. One is the active one (g_client): it gets the
   buttons and sends the picture; the others only get status packets (LINK_INPUT_IDLE).
   Index (CI): 0 melonDS, 1 Azahar, 2 mGBA - the same as the tabs of the game list. Events
   for an emulator are bit masks of these (1 << CI). */
#define NCLIENTS 3
#define CI(c) ((c) == LINK_CLIENT_AZAHAR ? 1 : (c) == LINK_CLIENT_MGBA ? 2 : 0)
#define CLIENT_OF(i) ((i) == 1 ? LINK_CLIENT_AZAHAR : (i) == 2 ? LINK_CLIENT_MGBA : LINK_CLIENT_MELONDS)
#define ACTIVE_BIT ((u8)(1u << CI(g_client)))
static volatile bool g_connected[NCLIENTS] = { false, false, false };
static volatile u16 g_activeUdpPort = 0;   /* UDP port the active emulator sends from (net order) */
static const char* clientName(int ci) { return ci == 1 ? "Azahar" : ci == 2 ? "mGBA" : "melonDS"; }
static const char* emulatorName(void) { return clientName(CI(g_client)); }
/* another connected emulator than ci (the first one), -1: none */
static int otherConnected(int ci)
{
    for (int c = 0; c < NCLIENTS; c++)
        if (c != ci && g_connected[c]) return c;
    return -1;
}
static bool anyConnected(void) { return otherConnected(-1) >= 0; }

enum StrId
{
    S_TITLE, S_IP, S_CONNECTED, S_WAITING, S_CONTROLS, S_ACTIVE, S_PICTURE, S_DISPLAY,
    S_ENLARGED, S_ORIGINAL, S_PICK_GAME, S_NO_GAMES, S_LIST_HINT, S_LIST_HINT_BACK, S_RUNNING,
    S_HINT_MENU, S_HINT_CSTICK, S_HINT_CONNECT, S_MENU_TITLE, S_M_GAMES, S_M_DISPLAY,
    S_M_SHOT, S_M_LANG, S_M_BACK, S_M_QUIT, S_MENU_HINT, S_STARTING, S_SHOT_REQ, S_NOT_CONNECTED,
    S_WIFI_FAIL, S_WIFI_FAIL2, S_ASK_HINT, S_PC_COPIED, S_XFER_WIFI, S_XFER_DATA, S_XFER_WAIT,
    S_LANGNAME,
    S_M_BOTTOM, S_ON, S_OFF, S_M_STOP, S_D_RESUME_T, S_D_CONTINUE, S_D_LIST, S_D_LOST, S_D_START,
    S_D_BACK, S_D_STOP_T, S_D_STOP_A, S_D_QUIT_T, S_D_QUIT_1, S_D_SAVING, S_D_QUIT_A, S_STOPPING,
    S_D_SWITCH_T,
    S_M_BACKUPS, S_B_LOADING, S_B_NONE, S_B_HINT, S_D_RESTORE_T, S_D_RESTORE_1, S_D_RESTORE_2,
    S_D_RESTORE_A, S_RESTORING, S_CONFIRM_HINT,
    S_M_SHOTMODE, S_SHOT_BOTH, S_SHOT_TOP, S_SHOT_BOTTOM, S_SHOT_SEPARATE,
    S_M_STATUSBAR, S_BAT, S_WIFI,
    S_TAB_DS, S_TAB_3DS, S_NO_LIB, S_NEED_MELONDS, S_NEED_AZAHAR, S_ON3DS,
    S_M_GLITCH, S_GLITCH_ALLOW, S_GLITCH_NEVER,
    S_M_PACE, S_PACE_EVEN, S_PACE_FAST,
    S_M_CLOCK, S_C_NONE, S_C_INFO, S_C_DAY, S_C_DAYS, S_C_FWD, S_C_BACK, S_C_REAL, S_C_PEN1,
    S_C_PEN2, S_C_PENHINT, S_C_PC, S_C_SHIFT, S_C_HINT, S_C_SHIFTHINT, S_C_JUMPLINE, S_C_BLOCK,
    S_C_NOCHANGE, S_C_FAIL,
    S_PL_FAIL, S_PL_OK,
    S_ARC_OK, S_ARC_FAIL, S_C_HJUMP, S_C_HSET, S_ARC_BUSY, S_ARC_SAME,
    S_M_PLAYTIME, S_T_COPYPC, S_T_PCS, S_T_MINE, S_T_FOREIGN, S_T_NOPCS, S_T_HINT,
    S_D_NEWPC_T, S_D_NEWPC_1, S_D_NEWPC_A, S_D_NEWPC_B, S_D_NEWPC_X,
    S_D_PCDEL_T, S_D_PCDEL_1, S_D_PCDEL_A, S_X_HINT,
    S_M_TOPVIDEO, S_M_TOPSIZE, S_FULLSCREEN, S_M_FFSOUND, S_M_FFTAP, S_PACE_SMOOTH, S_M_MENUPAUSE, S_OFF_TOUCH, S_OFF_DARK, S_T_PLAYLOG,
    S_ONLY_3DS,
    S_TAB_GBA, S_NEED_MGBA, S_NO_GBA,
    S_M_GBASIZE, S_HINT_CSTICK_GBA,
    S_M_NAMES, S_NAMES_FULL, S_NAMES_SHORT,
    S_NET_STUCK,
    S_COUNT
};

static const char* const g_strs[LANG_COUNT][S_COUNT] = {
    {   /* English */
        "3DS Link", "IP address:", "connected", "waiting...", "Controls:", "active", "Picture:",
        "DS size:", "Enlarged", "Original (1:1)", "Pick a game", "No .nds files found.",
        "A start  X fav  Y reload  L/R tab", "A start  X fav  Y reload  L/R tab  B back", "Running:",
        "HOME: 3DS Link menu (HOME again: HOME Menu)", "C-stick: down = games, up = DS size",
        "In melonDS: 3DS Link > Connect to 3DS", "3DS Link menu", "Game list", "Bottom DS size",
        "Take screenshot (saved on the PC)", "Language", "Back to the game", "Quit the app",
        "A select   B close   HOME: HOME Menu", "Starting game - waiting for melonDS...", "Screenshot requested",
        "melonDS is not connected", "WiFi could not be started.", "Is WiFi on? START to quit.",
        "A / B to choose", "PC = already on the PC", "WiFi", "data", "Waiting:", "English",
        "Bottom screen picture", "on", "off", "End the game on the PC",
        "Still running in melonDS:", "Continue playing", "Game list",
        "Progress since the last save will be lost.", "Start", "Back",
        "End the game in melonDS?", "End the game", "Quit 3DS Link?",
        "melonDS pauses the game until you connect again.", "A save is being written right now!",
        "Quit", "Ending the game...", "Start another game?",
        "Save backups", "Getting the list from the PC...", "No backups of this game on the PC.",
        "A load   B back", "Load this backup onto the 3DS?", "The current save is kept as a backup.",
        "The game in melonDS is ended for this.", "Load backup", "Loading the backup...",
        "L+R+A confirm   B back",
        "Screenshot", "both screens", "top screen", "bottom screen", "both, separate files",
        "Battery/WiFi at the top", "Battery", "WiFi",
        "DS - melonDS", "3DS - Azahar", "No games in Azahar's game list.",
        "To start a DS game: connect melonDS", "To start a 3DS game: connect Azahar",
        "PC = in Azahar   grey = only on this 3DS",
        "Picture glitches", "allow (smoother)", "never (pauses briefly)",
        "Picture timing", "even (default)", "fast",
        "Clock", "Time jump: none (real time)", "Time jump: %s", "%+d day", "%+d days",
        "1 day forward", "1 day back", "Back to the real time", "Remove the lock - step 1: %d days back",
        "Remove the lock - step 2: real time", "Now start the game until it shows the lock",
        "Clock from the PC", "Own shift: %+d h", "L+R+A: do it (the 3DS restarts)  B back",
        "A +1 h   Y -1 h   B back", "Time jump %s", "Time jump on: the PC cannot connect",
        "The clock is already right", "The clock could not be set",
        "Activity Log: check failed - switched off",
        "Activity Log: entry checked",
        "Activity Log: %d new entries archived", "Activity Log archive: could not be written",
        "Time jump (for games, not counted in the stats)", "Set the clock (correction)",
        "Activity Log: archiving...", "Activity Log: archive up to date",
        "Play time", "Copy all data to my PCs", "PCs:", "exchanges", "exchanges nothing",
        "No PC yet - it is asked when one connects", "A change  X delete its play time  B back",
        "New PC: %s", "Exchange play time with this PC?", "Yes, my PC (take play time along)",
        "No, someone else's PC (only play)", "Ask later",
        "Delete the play time of this PC?", "From the SD card, then it exchanges nothing",
        "Delete", "A / B / X: choose",
        "Top screen picture", "Top DS size", "Full screen (stretched)", "Sound while fast forwarding", "Fast forward by double tap",
        "smooth", "Pause the game in this menu", "off (touch still works)", "off (dark)", "Play time into the 3DS Activity Log",
        "Only on this 3DS - not in Azahar's game list",
        "GBA - mGBA", "To start a GBA game: connect mGBA", "No .gba files found (/roms/gba).",
        "GBA size", "C-stick: down = games, up = GBA size",
        "3DS game names", "full", "short",
        "Network hangs: wait, else restart the 3DS",
    },
    {   /* Deutsch */
        "3DS Link", "IP-Adresse:", "verbunden", "wartet...", "Steuerung:", "aktiv", "Bild:",
        "DS-Größe:", "Vergrößert", "Original (1:1)", "Spiel wählen", "Keine .nds-Dateien gefunden.",
        "A Start  X Favorit  Y neu  L/R Tab", "A Start  X Favorit  Y neu  L/R Tab  B zurück", "Läuft:",
        "HOME: 3DS-Link-Menü (noch mal HOME: HOME-Menü)", "C-Stick: runter = Spiele, hoch = DS-Größe",
        "In melonDS: 3DS Link > Mit 3DS verbinden", "3DS-Link-Menü", "Spieleliste", "DS-Größe unten",
        "Screenshot machen (wird am PC gespeichert)", "Sprache",
        "Zurück zum Spiel", "App beenden", "A auswählen   B schließen   HOME: HOME-Menü",
        "Starte Spiel - warte auf melonDS...", "Screenshot angefordert", "melonDS ist nicht verbunden",
        "WLAN konnte nicht gestartet werden.", "Ist WLAN an? START zum Beenden.", "Mit A / B wählen",
        "PC = schon auf dem PC", "WLAN", "Daten", "Wartet:", "Deutsch",
        "Bild unten", "an", "aus", "Spiel am PC beenden",
        "In melonDS läuft noch:", "Weiterspielen", "Spieleliste",
        "Nicht Gespeichertes im Spiel geht verloren.", "Starten", "Zurück",
        "Spiel in melonDS beenden?", "Spiel beenden", "3DS Link beenden?",
        "melonDS pausiert, bis du wieder verbindest.", "Gerade wird ein Spielstand geschrieben!",
        "Beenden", "Spiel wird beendet...", "Ein anderes Spiel starten?",
        "Spielstand-Backups", "Hole die Liste vom PC...", "Keine Backups von diesem Spiel am PC.",
        "A laden   B zurück", "Dieses Backup auf den 3DS laden?", "Der jetzige Spielstand bleibt als Backup.",
        "Das Spiel in melonDS wird dafür beendet.", "Backup laden", "Backup wird geladen...",
        "L+R+A bestätigen   B zurück",
        "Screenshot", "beide Bildschirme", "oberer Bildschirm", "unterer Bildschirm", "beide, eigene Dateien",
        "Akku/WLAN oben anzeigen", "Akku", "WLAN",
        "DS - melonDS", "3DS - Azahar", "Keine Spiele in Azahars Spieleliste.",
        "Für DS-Spiele: melonDS verbinden", "Für 3DS-Spiele: Azahar verbinden",
        "PC = in Azahar   grau = nur auf diesem 3DS",
        "Bildfehler", "erlauben (flüssiger)", "nie (hält kurz an)",
        "Bild-Takt", "gleichmäßig (Standard)", "schnell",
        "Uhrzeit", "Zeitsprung: keiner (echte Zeit)", "Zeitsprung: %s", "%+d Tag", "%+d Tage",
        "1 Tag vor", "1 Tag zurück", "Zurück auf echte Zeit", "Sperre entfernen – Schritt 1: %d Tage zurück",
        "Sperre entfernen – Schritt 2: echte Zeit", "Jetzt das Spiel starten, bis die Sperre erscheint",
        "Uhr vom PC übernehmen", "Eigene Verschiebung: %+d h", "L+R+A: ausführen (3DS startet neu)  B zurück",
        "A +1 h   Y -1 h   B zurück", "Zeitsprung %s", "Zeitsprung aktiv: PC kann nicht verbinden",
        "Die Uhr stimmt schon", "Uhr konnte nicht gestellt werden",
        "Aktivitätslog: Prüfung fehlgeschlagen – aus",
        "Aktivitätslog: Eintrag geprüft",
        "Aktivitätslog: %d neue Einträge archiviert", "Aktivitätslog-Archiv: Schreiben fehlgeschlagen",
        "Zeitsprung (für Spiele, nicht in der Statistik)", "Uhr stellen (Korrektur)",
        "Aktivitätslog wird archiviert...", "Aktivitätslog: Archiv aktuell",
        "Spielzeit", "Alle Daten auf meine PCs kopieren", "PCs:", "tauscht aus", "tauscht nichts aus",
        "Noch kein PC – gefragt wird beim Verbinden", "A ändern  X Spielzeit löschen  B zurück",
        "Neuer PC: %s", "Spielzeit mit diesem PC austauschen?", "Ja, mein PC (Spielzeit mitnehmen)",
        "Nein, fremder PC (nur spielen)", "Später fragen",
        "Spielzeit dieses PCs löschen?", "Von der SD-Karte, danach tauscht er nichts aus",
        "Löschen", "A / B / X: wählen",
        "Bild oben", "DS-Größe oben", "Ganzer Bildschirm (gestreckt)", "Ton beim Vorspulen", "Vorspulen mit Doppeltipp",
        "ruhig", "Spiel im Menü pausieren", "aus (Touch geht weiter)", "aus (dunkel)", "Spielzeit ins Aktivitätslog des 3DS",
        "Nur auf diesem 3DS – nicht in Azahars Spieleliste",
        "GBA - mGBA", "Für GBA-Spiele: mGBA verbinden", "Keine .gba-Dateien gefunden (/roms/gba).",
        "GBA-Größe", "C-Stick: runter = Spiele, hoch = GBA-Größe",
        "Namen der 3DS-Spiele", "vollständig", "kurz",
        "Netzwerk hängt: warten, sonst 3DS neu starten",
    },
};
static char g_tr[S_COUNT][80];   /* current language, already in code page 437 */

/* the texts can be changed in sdmc:/3ds/3DS-Link/Language/<code>.txt
   (key=text, UTF-8); the files are written with all keys when missing */
static const char* const g_strKeys[] = {
    "title", "ip", "connected", "waiting", "controls", "active", "picture", "display",
    "enlarged", "original", "pick_game", "no_games", "list_hint", "list_hint_back", "running",
    "hint_menu", "hint_cstick", "hint_connect", "menu_title", "menu_games", "menu_display",
    "menu_shot", "menu_lang", "menu_back", "menu_quit", "menu_hint", "starting", "shot_requested", "not_connected",
    "wifi_fail", "wifi_fail2", "ask_hint", "pc_copied", "xfer_wifi", "xfer_data", "xfer_wait",
    "language_name",
    "menu_bottom", "on", "off", "menu_stop", "resume_title", "continue", "game_list", "progress_lost", "start",
    "back", "stop_title", "stop_confirm", "quit_title", "quit_note", "saving_now", "quit_confirm", "stopping",
    "switch_title",
    "menu_backups", "backups_loading", "backups_none", "backups_hint", "restore_title", "restore_note",
    "restore_note_running", "restore_confirm", "restoring", "confirm_hint",
    "menu_shotmode", "shot_both", "shot_top", "shot_bottom", "shot_separate",
    "menu_statusbar", "battery", "wifi",
    "tab_ds", "tab_3ds", "no_library", "need_melonds", "need_azahar", "on_3ds",
    "menu_glitch", "glitch_allow", "glitch_never",
    "menu_pace", "pace_even", "pace_fast",
    "menu_clock", "clock_none", "clock_info", "clock_day", "clock_days", "clock_fwd", "clock_back",
    "clock_real", "clock_penalty1", "clock_penalty2", "clock_penalty_hint", "clock_pc", "clock_shift",
    "clock_hint", "clock_shift_hint", "clock_jump_line", "clock_block", "clock_nochange", "clock_fail",
    "playlog_fail", "playlog_ok",
    "archive_ok", "archive_fail", "clock_head_jump", "clock_head_set", "archive_busy", "archive_same",
    "menu_playtime", "playtime_copy_pc", "playtime_pcs", "playtime_mine", "playtime_foreign",
    "playtime_no_pcs", "playtime_hint", "newpc_title", "newpc_question", "newpc_mine", "newpc_foreign",
    "newpc_later", "pcdel_title", "pcdel_note", "pcdel_confirm", "abx_hint",
    "menu_top_picture", "menu_top_size", "full_screen", "menu_ff_sound", "menu_ff_tap", "pace_smooth", "menu_pause", "off_touch", "off_dark", "time_playlog",
    "only_3ds",
    "tab_gba", "need_mgba", "no_gba",
    "menu_gba_size", "hint_cstick_gba",
    "m_names", "names_full", "names_short",
    "network_stuck",
};
/* a key per text (the build stops if one is missing - a missing one crashed the app at start) */
_Static_assert(sizeof(g_strKeys) / sizeof(g_strKeys[0]) == S_COUNT, "a text without a key");
/* the files carry a fingerprint of the built-in texts: when an app update
   changes a text, they are written anew (so the change shows up) */
static u32 langFileVersion(void)
{
    u32 h = 2166136261u;
    for (int l = 0; l < LANG_COUNT; l++)
        for (int i = 0; i < S_COUNT; i++)
            for (const char* c = g_strs[l][i]; *c; c++) h = (h ^ (u8)*c) * 16777619u;
    return h;
}
static char g_custom[LANG_COUNT][S_COUNT][80];   /* from the files ("" = built-in) */
#define LANG_DIR "sdmc:/3ds/3DS-Link/Language"

/* a changed text is only taken with the same %d, %s ... as the built-in one: some are used as a
   format, and one that does not fit would crash the app */
static bool sameFormat(const char* a, const char* b)
{
    for (;;)
    {
        a = strchr(a, '%');
        b = strchr(b, '%');
        if (!a || !b) return a == b;
        const size_t n = strspn(b + 1, "+-.0123456789") + 2;
        if (strncmp(a, b, n) != 0) return false;
        a += n;
        b += n;
    }
}

static void loadLanguageFiles(void)
{
    mkdir("sdmc:/3ds", 0777);
    mkdir("sdmc:/3ds/3DS-Link", 0777);
    mkdir(LANG_DIR, 0777);
    for (int l = 0; l < LANG_COUNT; l++)
    {
        char path[96];
        snprintf(path, sizeof(path), LANG_DIR "/%s.txt", g_langCodes[l]);
        int found = 0;
        u32 version = 0;
        FILE* f = fopen(path, "r");
        if (f)
        {
            char line[256];
            while (fgets(line, sizeof(line), f))
            {
                line[strcspn(line, "\r\n")] = 0;
                char* eq = strchr(line, '=');
                if (line[0] == '#' || !eq) continue;
                *eq = 0;
                if (strcmp(line, "version") == 0) { version = (u32)strtoul(eq + 1, NULL, 16); continue; }
                for (int i = 0; i < S_COUNT; i++)
                    if (g_strKeys[i] && strcmp(line, g_strKeys[i]) == 0)
                    {
                        if (!sameFormat(eq + 1, g_strs[l][i])) break;   /* (written anew below) */
                        snprintf(g_custom[l][i], sizeof(g_custom[l][i]), "%s", eq + 1);
                        found++;
                        break;
                    }
            }
            fclose(f);
        }
        if (version != langFileVersion())
        {
            /* texts of an older app version: start from the current ones */
            memset(g_custom[l], 0, sizeof(g_custom[l]));
            found = 0;
        }
        if (found >= S_COUNT) continue;
        /* new or incomplete (a newer app version): write all keys, keep the user's texts */
        f = fopen(path, "w");
        if (!f) continue;
        fprintf(f, "# 3DS Link - key=text, UTF-8. Restart the app after editing.\n");
        fprintf(f, "version=%lx\n", (unsigned long)langFileVersion());
        for (int i = 0; i < S_COUNT; i++)
            fprintf(f, "%s=%s\n", g_strKeys[i], g_custom[l][i][0] ? g_custom[l][i] : g_strs[l][i]);
        fclose(f);
    }
}

/* the texts say "melonDS"; with another emulator its name is put in */
static void putEmulatorNameAs(char* s, size_t size, const char* name)
{
    if (strcmp(name, "melonDS") == 0) return;
    char out[160];
    size_t o = 0;
    for (const char* p = s; *p && o + 1 < sizeof(out);)
    {
        if (strncmp(p, "melonDS", 7) == 0)
        {
            for (const char* n = name; *n && o + 1 < sizeof(out); n++) out[o++] = *n;
            p += 7;
        }
        else out[o++] = *p++;
    }
    out[o] = 0;
    snprintf(s, size, "%s", out);
}
static void putEmulatorName(char* s, size_t size) { putEmulatorNameAs(s, size, emulatorName()); }
static bool gbaActive(void) { return g_client == LINK_CLIENT_MGBA; }

static void applyLanguage(void)
{
    if (g_lang < 0 || g_lang >= LANG_COUNT) g_lang = LANG_EN;
    for (int i = 0; i < S_COUNT; i++)
    {
        utf8ToCp437(g_tr[i], sizeof(g_tr[i]), g_custom[g_lang][i][0] ? g_custom[g_lang][i] : g_strs[g_lang][i]);
        /* texts that name a particular emulator keep their name */
        if (i != S_TAB_DS && i != S_TAB_3DS && i != S_TAB_GBA && i != S_NEED_MELONDS && i != S_NEED_AZAHAR &&
            i != S_NEED_MGBA && i != S_STARTING && i != S_D_RESTORE_2)
            putEmulatorName(g_tr[i], sizeof(g_tr[i]));
    }
}
#define T(id) (g_tr[id])

/* "Starting game - waiting for ...": the emulator that starts it (DS game melonDS, 3DS game
   Azahar) - not the one that happens to be active (it said "Azahar" for a DS game) */
static const char* startingTextOf(int ci)
{
    static char buf[NCLIENTS][96];
    snprintf(buf[ci], sizeof(buf[0]), "%s", T(S_STARTING));
    putEmulatorNameAs(buf[ci], sizeof(buf[ci]), clientName(ci));
    return buf[ci];
}
static const char* startingText(bool azahar) { return startingTextOf(azahar ? 1 : 0); }

/* text from melonDS arrives as UTF-8 */
/* the status line; s is UTF-8 (from the PC) */
static void setStatusText(const char* s)
{
    char c[128];
    utf8ToCp437(c, sizeof(c), s);
    GLOCK();
    snprintf(g_statusText, sizeof(g_statusText), "%s", c);
    GUNLOCK();
}
/* the same for a text of this app (T(...): already converted - converting it again made the
   umlauts "?") */
static void setStatusTextLocal(const char* s)
{
    GLOCK();
    snprintf(g_statusText, sizeof(g_statusText), "%s", s);
    GUNLOCK();
}

/* user interface state (main thread draws, input thread routes keys) */
static volatile bool g_linkMenuOpen = false;   /* the 3DS Link menu (HOME) */
static volatile bool g_menuToggle = false;     /* HOME pressed (open the 3DS Link menu) */
static volatile bool g_topOff = false;         /* top screen backlight off */

/* a question from melonDS (LINK_CMD_ASK), answered with A or B */
static volatile bool g_askActive = false;
static u32 g_askId = 0;
#define ASK_LINES 12
static char g_askLines[ASK_LINES][52];
static int g_askLineCount = 0;
static char g_askA[48], g_askB[48];
/* events for melonDS besides the launch (guarded by g_lock) */
static u8 g_haveAnswer = 0;            /* bit of the emulator that asked */
static int g_askClient = 0;            /* CI of the emulator that asked */
static u32 g_answerId = 0, g_answerChoice = 0;
static u8 g_haveShot = 0;

/* ------------------------------------------------------------------ */
/* socket helpers                                                      */

/* IMPORTANT: all threads share ONE session with the 3DS socket service, and it
   handles requests one after another. A blocking call (poll/recv/send with a
   timeout) therefore stalls every other thread's socket calls - the video
   receiver and the input sender included. So we never block inside the socket
   service: we try, and if it would block, we sleep in our own thread. */
/* set while a big transfer (ROM stream, speed test) runs: the video and
   input threads then leave the shared socket service alone */
static volatile bool g_bulkActive = false;

/* measurements for the transfer statistics (see streamFile) */
static volatile u64 g_statSendSleeps;   /* 0.5 ms sleeps because the WiFi send buffer was full */
static volatile u64 g_statReadTicks, g_statReadBytes;   /* SD card */
static volatile u64 g_statPackTicks, g_statPackBytes;   /* LZ4 */

/* send settings, adjustable from melonDS (LINK_CMD_SETTUNING / speed test) */
/* upload statistics (files written by melonDS, i.e. saves) */
static u64 g_upBytes = 0, g_upRecvTicks = 0, g_upSdTicks = 0;
static volatile u32 g_sendPiece = 0x40000;     /* bytes per send() call */
static volatile u32 g_sendSleepUs = 500;       /* pause when the send buffer is full */
static volatile u32 g_sendBuf = 0x40000;       /* SO_SNDBUF of the data connection */
static volatile bool g_sendBlocking = true;    /* blocking sends during big transfers (best on average) */
static volatile bool g_quitting = false;       /* the app ends: no more blocking sends */

/* During a big transfer nobody else uses the socket service (g_bulkActive),
   so the sender may wait inside it like ftpd does: the system wakes it as soon
   as there is room, instead of us sleeping and asking again. */
static bool connEnter(int fd, const char* what);
static void connLeave(int fd);
static void setBlocking(int fd, bool on)
{
    if (!connEnter(fd, "blocking mode")) return;   /* (gone: nothing to set) */
    fcntl(fd, F_SETFL, on ? 0 : O_NONBLOCK);
    connLeave(fd);
}
/* (server threads) an option of the connection, with a pass */
static void connSetInt(int fd, int level, int opt, int v)
{
    if (!connEnter(fd, "socket option")) return;
    setsockopt(fd, level, opt, &v, sizeof(v));
    connLeave(fd);
}

static volatile bool g_netPause;   /* (defined below) */
static volatile u32 g_sockGen;
static volatile bool g_socUp;      /* (defined below) */

/* The socket service may only be stopped (wake-up restart, quitting) while no thread is in
   the middle of using it: a thread inside a socket call - or between looking at g_netPause and
   making the call - while socExit closed the session and the shared memory went to a new
   socInit could leave the socket service (and the kernel objects behind it) in a bad state.
   Each thread that uses sockets holds a pass for each stretch of socket work (socEnter ..
   socLeave); the main thread sets g_netPause and then waits until no pass is out before it
   touches the service. Counted first, then g_netPause looked at (both sequentially
   consistent): either the thread sees the pause, or the main thread sees the pass. */
static volatile int g_socIn = 0;
/* From waking up until the main loop restarts the socket service (once the WiFi is back):
   no thread starts socket work. The service after a sleep is about to be restarted anyway, and
   a call into it then (sockets made anew while the WiFi was still away) held a pass for
   seconds: the restart was put off 10 times in 6 s (12.12. log), and each put-off paused all
   socket work for up to 0.4 s - connections being made were dropped. */
static volatile bool g_wakeHold = false;
/* Who holds a pass, since when and for what (the check log names it when a restart is put
   off): the three server threads, the input thread, the picture receiver */
enum { SOCW_SERVER0, SOCW_SERVER1, SOCW_SERVER2, SOCW_SERVER3, SOCW_INPUT, SOCW_VIDEO, SOCW_COUNT };
static volatile int g_socDepth[SOCW_COUNT];
static volatile u64 g_socSince[SOCW_COUNT];
static const char* volatile g_socWhat[SOCW_COUNT];
static volatile u32 g_socDone[SOCW_COUNT];   /* passes given back (stands still: that thread hangs) */
static bool socEnter(int who, const char* what)
{
    __atomic_add_fetch(&g_socIn, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_netPause, __ATOMIC_SEQ_CST) || g_wakeHold || !g_socUp)
    {
        __atomic_sub_fetch(&g_socIn, 1, __ATOMIC_SEQ_CST);
        return false;
    }
    if (who >= 0 && who < SOCW_COUNT)
    {
        if (g_socDepth[who]++ == 0) g_socSince[who] = osGetTime();
        g_socWhat[who] = what;
    }
    return true;
}
/* (check log) the longest pass of the buttons' thread and the weakest WiFi of the last
   minute: a gap in the packets with short passes is the WiFi, with a long one the 3DS */
static volatile u32 g_socInputMax = 0;
static volatile u8 g_wifiMin = 255;
static void socLeave(int who)
{
    if (who == SOCW_INPUT && g_socDepth[who] == 1 && g_socSince[who])
    {
        u64 took = osGetTime() - g_socSince[who];
        if (took < 600000 && took > g_socInputMax) g_socInputMax = (u32)took;
    }
    if (who >= 0 && who < SOCW_COUNT && g_socDepth[who] > 0 && --g_socDepth[who] == 0) { g_socSince[who] = 0; g_socDone[who]++; }
    __atomic_sub_fetch(&g_socIn, 1, __ATOMIC_SEQ_CST);
}
/* (check log) the passes out now: "server 1 (receiving) 2300 ms, ..." */
static void socHolders(char* out, size_t size)
{
    static const char* const names[SOCW_COUNT] = { "server 0", "server 1", "server 2", "server 3", "input", "picture" };
    size_t len = 0;
    out[0] = 0;
    u64 now = osGetTime();
    for (int i = 0; i < SOCW_COUNT && len < size; i++)
    {
        u64 since = g_socSince[i];
        if (!since) continue;
        const char* what = g_socWhat[i];
        int n = snprintf(out + len, size - len, "%s%s (%s) %lu ms", len ? ", " : "", names[i], what ? what : "?",
                         (unsigned long)(now - since));
        if (n < 0) break;
        len += (size_t)n;
    }
    if (!out[0]) snprintf(out, size, "none known");
}
/* The socket service does not answer: a thread waits in one call into it for seconds, and with
   it every other thread that needs the network (they share one session). 22.12., 22:01: after
   35 minutes with all three emulators connected nothing went out for 6 s, then for good. The
   buttons are read in a thread that sends them too, so the menus were dead as well, and quitting
   waited for that service for ever. Now the main loop reads the buttons meanwhile, the check log
   says who waits where, and quitting no longer asks the service anything. */
#define NET_STUCK_MS 3000
static volatile bool g_netStuck = false;     /* now */
static volatile u32 g_hostIp = 0;            /* the 3DS's address, asked for until g_hostIpUntil */
static volatile u64 g_hostIpUntil = 0;
static volatile bool g_netHeal = false;      /* it answers again after that: sockets made anew */
static u32 socLongestPass(void)
{
    u32 longest = 0;
    const u64 now = osGetTime();
    for (int i = 0; i < SOCW_COUNT; i++)
    {
        /* (written by the other threads in two halves: read until it is the same twice) */
        u64 since = g_socSince[i];
        for (u64 again; (again = g_socSince[i]) != since;) since = again;
        const s64 d = since ? (s64)(now - since) : 0;
        if (d > (s64)longest) longest = d > 0x7FFFFFFF ? 0x7FFFFFFF : (u32)d;
    }
    return longest;
}
/* (main thread) every pass back within `ms`? g_netPause must be set already */
static bool socDrain(u32 ms)
{
    for (u32 t = 0; t < ms; t += 10)
    {
        if (__atomic_load_n(&g_socIn, __ATOMIC_SEQ_CST) == 0) return true;
        svcSleepThread(10000000LL);
    }
    return __atomic_load_n(&g_socIn, __ATOMIC_SEQ_CST) == 0;
}

/* The server threads' connections: which socket service generation each was accepted in
   (g_slotFd, g_slotGen are defined further down) */
#define SERVER_SLOTS 4   /* one per emulator + one for a reconnect */
static volatile int g_slotCi[SERVER_SLOTS] = { -1, -1, -1, -1 };   /* the emulator (CI) on each connection */
static LightLock g_slotLock;                                       /* the connections' table (see slotClose) */
static volatile int g_slotFd[SERVER_SLOTS];
static volatile u32 g_slotGen[SERVER_SLOTS];
static volatile u32 g_slotId[SERVER_SLOTS];   /* which emulator window that is (LINK_CMD_HELLO; 0: not told) */

/* (server threads) a pass for one call on the connection `fd` - not for a whole command or
   connection any more: a command reading the SD card or waiting for the command lock held
   its pass all the while, and a restart of the socket service after waking waited for it.
   A short pause (a restart put off, the drain before sleeping) is waited out instead of
   ending the connection; false once the connection is gone (the main thread closed it, the
   service restarted, the app ends). */
/* (each server thread) its own slot: a connection is known by its slot, not by searching the
   socket number - a number closed by the main thread (before sleeping) can come back for
   another slot's new connection, and this thread would then have used that one */
static __thread int t_connSlot = -1;
static bool connEnter(int fd, const char* what)
{
    const int slot = t_connSlot;
    for (;;)
    {
        if (!g_running || fd < 0 || slot < 0 || slot >= SERVER_SLOTS || g_slotFd[slot] != fd ||
            g_slotGen[slot] != g_sockGen)
            return false;
        if (socEnter(SOCW_SERVER0 + slot, what))
        {
            /* (under the pass nobody closes it: the main thread only does while none is out) */
            if (g_slotFd[slot] == fd && g_slotGen[slot] == g_sockGen) return true;
            socLeave(SOCW_SERVER0 + slot);
            return false;
        }
        if (!g_socUp) return false;
        svcSleepThread(2000000);
    }
}
static void connLeave(int fd)
{
    (void)fd;
    const int slot = t_connSlot;
    socLeave(slot >= 0 && slot < SERVER_SLOTS ? SOCW_SERVER0 + slot : -1);
}

static bool sendAll(int fd, const void* buf, size_t len)
{
    const uint8_t* p = (const uint8_t*)buf;
    while (len > 0)
    {
        size_t piece = len > g_sendPiece ? g_sendPiece : len;
        if (!connEnter(fd, "sending")) return false;
        ssize_t n = send(fd, p, piece, 0);
        connLeave(fd);
        if (n < 0)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                if (!g_running) return false;
                g_statSendSleeps++;
                svcSleepThread((s64)g_sendSleepUs * 1000);   /* outside the socket service */
                continue;
            }
            return false;
        }
        if (n == 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

/* Reads exactly len bytes. Stops (false) when the app ends or the socket service is being
   restarted (g_netPause, or g_sockGen moved on from `gen`): the socket is not ours to use then.
   idleMs != 0: waiting for a new command. Each question to the socket service costs all the
   other threads time (one shared session), so while nothing comes the pause grows 1, 2, 5,
   10 ms (back to 1 ms as soon as data comes); and after idleMs without a byte the PC counts
   as gone (*idle = true) - the emulators ask for events 4 times a second. In the middle of a
   payload it stays 1 ms (uploads of saves); 30 s without a byte there end it too (the PC went
   away in the middle - counted in looks, so a pause of the 3DS does not count). */
static bool recvAll(int fd, void* buf, size_t len, u32 gen, u32 idleMs, bool* idle)
{
    static const u32 pauseUs[4] = { 1000, 2000, 5000, 10000 };
    uint8_t* p = (uint8_t*)buf;
    int step = 0, looks = 0;
    u64 since = idleMs ? osGetTime() : 0;
    while (len > 0)
    {
        if (!g_running || gen != g_sockGen) return false;
        if (!connEnter(fd, "receiving")) return false;
        ssize_t n = recv(fd, p, len, 0);
        connLeave(fd);
        if (n < 0)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                if (!idleMs || p != (uint8_t*)buf)
                {
                    if (++looks > 30000) return false;
                    svcSleepThread(1000000);
                    continue;
                }
                if (osGetTime() - since >= idleMs)
                {
                    if (idle) *idle = true;
                    return false;
                }
                svcSleepThread((s64)pauseUs[step] * 1000);
                if (step < 3) step++;
                continue;
            }
            return false;
        }
        if (n == 0) return false;
        p += n;
        len -= (size_t)n;
        step = looks = 0;
    }
    return true;
}

static bool sendResponse(int fd, const LinkHeader* req, uint16_t status, const void* payload, uint32_t len)
{
    LinkHeader h;
    h.magic = LINK_MAGIC;
    h.cmd = (uint16_t)(req->cmd | LINK_RESP);
    h.status = status;
    h.seq = req->seq;
    h.len = len;
    if (!sendAll(fd, &h, sizeof(h))) return false;
    if (len && !sendAll(fd, payload, len)) return false;
    return true;
}

/* ------------------------------------------------------------------ */
/* path handling: everything is relative to the SD card root           */

static bool makeSdPath(char* out, size_t outSize, const char* in, size_t inLen)
{
    if (inLen == 0 || inLen >= LINK_MAX_PATH) return false;
    char tmp[LINK_MAX_PATH + 1];
    memcpy(tmp, in, inLen);
    tmp[inLen] = '\0';
    if (strlen(tmp) != inLen) return false;       /* embedded NUL */
    if (tmp[0] != '/') return false;
    /* no way up - but names like "New Super Mario Bros..nds" are fine */
    for (const char* p = tmp; (p = strstr(p, "/..")) != NULL; p += 3)
        if (p[3] == 0 || p[3] == '/') return false;
    int n = snprintf(out, outSize, "sdmc:%s", tmp);
    return n > 0 && (size_t)n < outSize;
}

/* never written to from the PC: what starts the 3DS, Luma, GodMode9 and the encrypted folder of
   the installed titles (none of the emulators does) */
static bool recoverOld(const char* path);
static bool sdWriteProtected(const char* full)
{
    const char* p = strchr(full, '/');
    if (!p) return true;
    while (p[0] == '/' || (p[0] == '.' && p[1] == '/')) p++;
    static const char* const no[] = { "boot", "luma/", "gm9/", "Nintendo 3DS/", "Nintendo DSiWare/" };
    for (size_t i = 0; i < sizeof(no) / sizeof(no[0]); i++)
        if (strncasecmp(p, no[i], strlen(no[i])) == 0) return true;
    return false;
}

static void mkdirParents(const char* path)
{
    char tmp[LINK_MAX_PATH + 8];
    snprintf(tmp, sizeof(tmp), "%s", path);
    /* skip "sdmc:/" */
    for (char* p = tmp + 6; *p; p++)
    {
        if (*p == '/')
        {
            *p = '\0';
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
}

/* ------------------------------------------------------------------ */
/* game list and launch requests                                       */

#define MAX_GAMES 512
static char g_romDir[128] = "/roms/nds";
/* the file lists: DS games (.nds in g_romDir) and GBA games (.gba in GBA_DIR, as Advance Menu
   on this 3DS has them; their saves are where open_agb_firm keeps them). The list code works
   on the one shown (g_fl, main thread only). */
#define GBA_DIR "/roms/gba"
#define GBA_SAVE_DIR "/3ds/open_agb_firm/saves"
typedef struct { char* games[MAX_GAMES]; int count; char last[256]; } FileList;
static FileList g_dsList, g_gbaList;
static FileList* g_fl = &g_dsList;
#define g_games (g_fl->games)
#define g_gameCount (g_fl->count)
#define g_lastGame (g_fl->last)   /* file name of the game launched last from that list */
static bool listIsGba(void) { return g_fl == &g_gbaList; }
static const char* listDir(void) { return listIsGba() ? GBA_DIR : g_romDir; }
static volatile bool g_menuOpen = true;      /* game list shown, input not sent to the game */
static volatile bool g_gameStarted = false;
static char g_currentGame[128] = "";
/* dialogs of the 3DS app itself (A / B), shown like the questions from melonDS */
enum { LA_NONE, LA_RESUME, LA_SWITCH, LA_STOP, LA_QUIT, LA_RESTORE, LA_NEWPC, LA_PCDEL };
static volatile int g_localAsk = LA_NONE;
static char g_switchKey[LINK_MAX_PATH] = "";     /* LA_SWITCH: the game to start (path in Azahar's list,
                                                    else file name - the lists may change meanwhile) */
static int g_switchTab = 0;                      /* ... in this tab */
static volatile bool g_launchPending = false;    /* picked a game, melonDS has not answered yet */
static volatile u64 g_launchAt = 0;              /* when (osGetTime) */
static volatile bool g_sessionNew = false;       /* melonDS runs a game we did not know about */
static volatile bool g_sessionSame = false;      /* melonDS confirmed the game we play */
static volatile bool g_sessionEnded = false;     /* melonDS runs no game any more */
/* the game state of the emulator that is not active (g_lock) */
typedef struct { bool started, pending; char game[128]; } SavedGame;
static SavedGame g_saved[NCLIENTS];
static volatile bool g_videoOff = false;         /* bottom screen picture off (setting) */
static bool g_topVideo;
static bool g_mvdReady;
/* the PC sends a picture: for the bottom screen, or for the top one (bottom off) */
/* a GBA game (mGBA) shows on the top screen, the bottom one stays dark - the GBA has one
   screen. The top picture has its own setting for GBA games: on (default), off, off (dark) */
static bool gbaActive(void);
enum { GBATOP_ON, GBATOP_OFF, GBATOP_DARK, GBATOP_COUNT };
static volatile int g_gbaTop = GBATOP_ON;
static bool topVideoOn(void) { return gbaActive() ? g_gbaTop == GBATOP_ON : g_topVideo; }
static bool bottomOff(void) { return g_videoOff || gbaActive(); }
static bool videoWanted(void) { return !bottomOff() || topVideoOn(); }
/* ... for one emulator (0 melonDS, 1 Azahar, 2 mGBA), active or not: told to each by its own
   settings (told by the active one's, "off" for GBA games would switch off the others too) */
static bool videoWantedBy(int ci) { return ci == 2 ? g_gbaTop == GBATOP_ON : !g_videoOff || g_topVideo; }
static volatile u8 g_haveStopEv = 0, g_haveResumeEv = 0, g_haveVideoEv = 0;
static volatile bool g_saveWriting = false;      /* a save is between WRITE and REPLACE */
static volatile u64 g_saveWriteTime = 0;
static volatile bool g_confirmPress = false;     /* L + R + A pressed (input -> main) */
static int g_shotMode = LINK_SHOT_BOTH;          /* what the screenshot shows (setting) */
static bool g_statusBar = true;                  /* battery/WiFi top right (setting) */
/* state of the console, sent to melonDS with every input packet */
static volatile u8 g_battery = 255, g_wifi = 255;
static volatile bool g_charging = false, g_lidClosed = false;
static volatile bool g_keepAwake = false;        /* closing the 3DS keeps the game running (the active emulator's setting) */
static volatile bool g_keepAwakeOf[NCLIENTS] = { false, false, false };   /* each emulator's setting */

/* the clock (link menu > Clock): a time jump made here moves the raw RTC (like RTChanger,
   the 3DS restarts); remembered so it can be undone. While one is on, no PC may connect
   (it would get saves of another day). */
static s64 g_ownJump = 0;                 /* seconds the RTC is ahead of the real time */
static int g_penaltyStep = 0;             /* "remove the lock": 1 = step 1 done */
static int g_penaltyDays = 3;
static int g_clockShiftH = 0;             /* own shift for "clock from the PC", hours */
static volatile s64 g_emuJump[NCLIENTS] = { 0, 0, 0 };   /* the time jump of each emulator (shown) */
static volatile s64 g_pcLocalMs = 0;      /* the PC's local time (LinkOptionsExt) ... */
static volatile u64 g_pcLocalAt = 0;      /* ... and our osGetTime when it came (0 = none) */
static volatile bool g_jumpRefused = false;    /* a PC was turned away (time jump on) */
static volatile bool g_clockOpen = false;
static volatile bool g_timeOpen = false;   /* link menu > Play time */
static int g_pcDelIdx = -1;               /* the PC whose play time is to be deleted */
/* play time in the Activity Log (setting, off by default): a game played on the PC is
   noted as played on this 3DS (see playLogTick) */
/* a game played over the link (Azahar: 3DS games, melonDS: DS games) is noted in this 3DS's
   Activity Log: played with the 3DS is the 3DS's play time, the PC then notes nothing. Always
   on; a kind of game whose note did not check out (bit 1 3DS, 2 DS) is left to the PC. */
static bool g_playLog = true;
static volatile u8 g_playLogFailed = 0;
static volatile u64 g_playingTid[NCLIENTS] = { 0, 0, 0 };   /* LINK_CMD_PLAYING of each emulator */
/* GBA games (mGBA): the title IDs Advance Menu gives them - "GBA\0" + game code, or "GBA-" +
   crc32 of the file name. They are no titles of this 3DS and never go into its Activity Log
   (only into our own logs: gba.bin by Advance Menu, mgba.bin on the PC). */
static bool isGbaTid(u64 tid) { u32 hi = (u32)(tid >> 32); return hi == 0x47424100u || hi == 0x4742412Du; }
/* the kind of game, for g_playLogFailed: 1 3DS, 2 DS, 4 GBA (never noted) */
static u8 playKind(u64 tid) { return isGbaTid(tid) ? 4 : (tid >> 32) == 0x00048004ull ? 2 : 1; }
/* this 3DS notes the game in its Activity Log itself (else the PC counts it) */
static bool playLogged(u64 tid) { return tid != 0 && g_playLog && playKind(tid) != 4 && !(g_playLogFailed & playKind(tid)); }
/* play time exchange with the PCs (docs/pc-activity.md): which PCs are "mine" (their play
   time comes along, and with g_copyToPc everything goes to them) or someone else's (nothing
   is exchanged). Kept in sdmc:/3ds/3DS-Link/pcs.txt (outside "activity": not copied). */
#define PCS_FILE "sdmc:/3ds/3DS-Link/pcs.txt"
#define MAX_PCS 32
enum { PC_MINE = 1, PC_FOREIGN = 2 };
typedef struct { char id[17]; char name[40]; u8 state; } KnownPc;
static KnownPc g_pcs[MAX_PCS];
static int g_pcCount = 0;
static bool g_copyToPc = false;               /* "Copy all data to my PCs" (off by default) */
static char g_arcName[24] = "";               /* this console's folder: "3ds-<id>" */
static volatile bool g_arcBusy;               /* the archive is being brought up to date */
static volatile bool g_arcWanted = false;     /* a PC wants the newest: archive again */
static volatile u64 g_arcLast = 0;            /* when the archive was last brought up to date */
/* a new PC waits for the question (A mine, B someone else's, X later) */
static volatile bool g_pcAskPending = false;
static char g_pcAskId[17], g_pcAskName[40];
static char g_pcLater[8][17];                 /* "ask later": not asked again in this run */
static int g_pcLaterCount = 0;

static void loadPcs(void)
{
    g_pcCount = 0;
    FILE* f = fopen(PCS_FILE, "r");
    if (!f) f = fopen(PCS_FILE ".tmp", "r");   /* (the app ended right before the swap) */
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f) && g_pcCount < MAX_PCS)
    {
        line[strcspn(line, "\r\n")] = 0;
        char* t1 = strchr(line, '\t');
        if (!t1 || t1 - line != 16) continue;
        char* t2 = strchr(t1 + 1, '\t');
        KnownPc* p = &g_pcs[g_pcCount];
        memcpy(p->id, line, 16);
        p->id[16] = 0;
        p->state = (u8)atoi(t1 + 1);
        if (p->state != PC_MINE && p->state != PC_FOREIGN) continue;
        snprintf(p->name, sizeof(p->name), "%s", t2 ? t2 + 1 : "PC");
        g_pcCount++;
    }
    fclose(f);
}

static void savePcs(void)
{
    FILE* f = fopen(PCS_FILE ".tmp", "w");
    if (!f) return;
    fprintf(f, "# 3DS Link: PCs for the play time exchange - id, 1 = mine / 2 = someone else's, name\n");
    for (int i = 0; i < g_pcCount; i++) fprintf(f, "%s\t%d\t%s\n", g_pcs[i].id, g_pcs[i].state, g_pcs[i].name);
    if (fclose(f) != 0) { remove(PCS_FILE ".tmp"); return; }
    remove(PCS_FILE);
    rename(PCS_FILE ".tmp", PCS_FILE);
}

static int findPc(const char* id)
{
    for (int i = 0; i < g_pcCount; i++)
        if (!strcmp(g_pcs[i].id, id)) return i;
    return -1;
}

/* the answer to the question (A/B); a new PC is added */
static void setPcState(const char* id, const char* name, u8 state)
{
    int i = findPc(id);
    if (i < 0)
    {
        if (g_pcCount >= MAX_PCS) return;
        i = g_pcCount++;
        snprintf(g_pcs[i].id, sizeof(g_pcs[i].id), "%s", id);
    }
    if (name && *name) snprintf(g_pcs[i].name, sizeof(g_pcs[i].name), "%s", name);
    g_pcs[i].state = state;
    savePcs();
}

/* a folder with everything in it, gone (only the play time folders use this) */
static void removeTree(const char* path)
{
    DIR* d = opendir(path);
    if (d)
    {
        struct dirent* e;
        char sub[256];
        while ((e = readdir(d)) != NULL)
        {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
            struct stat st;
            if (stat(sub, &st) == 0 && S_ISDIR(st.st_mode)) removeTree(sub);
            else remove(sub);
        }
        closedir(d);
    }
    rmdir(path);
}

/* "Delete its play time": the PC's folder goes, and it stops exchanging (else another of
   my PCs would bring its copy back) */
static void deletePcData(int i)
{
    char path[96];
    snprintf(path, sizeof(path), "sdmc:/3ds/3DS-Link/activity/pc-%s", g_pcs[i].id);
    removeTree(path);
    g_pcs[i].state = PC_FOREIGN;
    savePcs();
}

/* leftovers of uploads ("*.part": the PC writes a file there, then swaps it in) */
static void removeParts(const char* path, int depth)
{
    DIR* d = opendir(path);
    if (!d) return;
    struct dirent* e;
    char sub[256];
    while ((e = readdir(d)) != NULL)
    {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
        size_t l = strlen(e->d_name);
        if (e->d_type == DT_DIR) { if (depth < 2) removeParts(sub, depth + 1); }
        else if (l > 5 && !strcmp(e->d_name + l - 5, ".part")) remove(sub);
    }
    closedir(d);
}
static u64 g_playLogOpen = 0;             /* the game noted as started, not yet as ended */   /* the clock screen (link menu > Clock) */
static volatile bool g_ndmWant = true;           /* config: the network for this app alone (ndmThread) */
static volatile u32 g_sockGen = 0;               /* bumped after waking up: sockets are made anew */
static volatile bool g_netPause = false;
static volatile bool g_socUp = false;   /* the socket service is started (set by the main thread only) */         /* the socket service is being restarted: hands off */
/* Lid closed while playing: both emulators lose their connection at once. Before, the one
   that dropped first handed "active" to the other (still counted as connected for a moment),
   and after waking whichever greeted first stayed active - with two emulators open one came
   back in the other emulator, its game list open and the old picture still there. Now the
   emulator active at closing stays the one, and it is taken back as soon as it greets again;
   the menus are as they were at closing. Only if it does not come back within 60 s after
   waking does the other one take over, as before. */
static volatile bool g_sleepKeep = false;
static volatile u32 g_sleepClient = 0;
static volatile bool g_sleepMenuOpen = false, g_sleepLinkMenu = false;
static volatile bool g_sleepRestore = false;   /* it greeted again: the menus as at closing */
static volatile bool g_wokeUp = false;           /* woke up, not yet connected to melonDS again */
static volatile u32 g_netHeard = 0;   /* counts up when a PC got through (a connection taken, a datagram) */
static volatile u32 g_connectGen = 0;            /* counts every connection an emulator made */
static volatile u32 g_wakeConnectGen = 0;        /* ... at the last wake up */
static volatile u32 g_wakeCount = 0;             /* counts the wake ups (the restart tries start over at each) */
/* where the time goes after a wake up (check log, one line per wake): when it woke (the
   hook), and the first of each step after it - 0: not yet. Set by the thread that sees it */
static volatile u64 g_wakeAt = 0;
static volatile u64 g_wakeListenAt = 0;   /* listening anew after the first restart */
static volatile u64 g_wakeUdpAt = 0;      /* the first datagram from a PC */
static volatile u64 g_wakeTcpAt = 0;      /* the first connection taken */
static volatile u64 g_wakeGreetAt = 0;    /* the first greeting (HELLO) */
static volatile int g_wakeGreetCi = -1;
static void wakeStamp(volatile u64* at)
{
    if (g_wakeAt && !*at) *at = osGetTime();
}
/* save backups on the PC, listed on the 3DS (guarded by g_lock) */
#define BAK_MAX 14
static volatile bool g_bakOpen = false, g_bakWaiting = false;
static char g_bakRom[LINK_MAX_PATH];             /* ROM path the list is for */
static char g_bakLines[BAK_MAX][48];
static int g_bakCount = 0, g_bakCursor = 0, g_restoreIdx = 0;
static u32 g_bakToken = 0;
static u8 g_haveBakReqEv = 0, g_haveRestoreEv = 0;
static int g_bakClient = 0;            /* CI of the emulator whose backups are shown */

/* pending launch for melonDS (guarded by g_lock) */
/* the picture: DS 256x192 (melonDS) or 3DS 320x240 (Azahar), RGB565, row-major */
static u16 g_dsImage[240 * 320];          /* what is shown (row length g_vidW) */
static u16 g_dsBack[240 * 320];           /* tiles are decoded here first */
static volatile int g_vidW = 256, g_vidH = 192;

/* H.264 picture (New 3DS hardware decoder, Azahar): already laid out like the bottom
   framebuffer, two buffers so the screen never gets a half written one */
/* decoded H.264 pictures wait here until they are due: shown at the same steady pace the
   PC made them, not whenever the WiFi happened to bring them (that looked like micro lags) */
#define ROT_SLOTS 12   /* (12: room for the "smooth" picture timing, 150 ms at 60 a second plus decoding) */
static u16 g_rotImage[ROT_SLOTS][LINK_H264_WIDTH * LINK_H264_HEIGHT];
/* the slot whose g_rotImage holds this picture's bottom screen: itself, or - a picture without
   one (LINK_FRAME_NOBOTTOM) - the slot of the last bottom screen (instead of copying 150 KB);
   g_rotImage of a slot without a bottom screen is left as it was */
static volatile u8 g_rotBottomOf[ROT_SLOTS];
#define ROT_BOTTOM(slot) g_rotImage[g_rotBottomOf[slot]]
/* the top screen (LINK_FRAME_TOP), turned like its framebuffer; g_topHas: that picture had it */
static u16 g_topImage[ROT_SLOTS][LINK_H264_WIDTH * 400];
static u16 g_topRight[ROT_SLOTS][LINK_H264_WIDTH * 400];   /* the right eye (3D) */
static volatile bool g_topHas[ROT_SLOTS], g_topStereo[ROT_SLOTS];
static bool g_topVideo = false;            /* setting: "Top screen picture" */
static bool g_topDark = false;             /* ... off, and the top screen dark while playing */
static volatile bool g_topWant = false;    /* asked for now (LINK_INPUT_TOP) */
/* tiles: what the picture being received holds - LINK_FRAME_TOP / STEREO / NOBOTTOM (META 1) -
   and whether type HALF is BC1 there (LINK_FRAME_BC1) */
static u32 g_tileLayout = 0;
static volatile bool g_tileBc1 = false;
static bool g_topActive = false;
static volatile bool g_topRefresh = false;   /* after HOME Menu / sleep: the top text anew (it stayed on "waiting" once) */           /* the top screen shows the game (not the text) */
static volatile u16 g_h264Layout = 0;     /* LINK_FRAME_TOP / STEREO / NOBOTTOM of the frame */
static bool g_rotH264[ROT_SLOTS];          /* the slot holds an H.264 picture (else tiles) */
static volatile int g_rotIdx = 0;          /* the slot on the screen */
static volatile u32 g_rotWritten = 0;      /* pictures decoded; picture n is in slot n % ROT_SLOTS */
/* the number of the picture on the screen (main loop). The decoder never writes picture
   g_rotShownNo + ROT_SLOTS or later: its slot is the one on the screen (and the pictures
   in between are still waiting). Such a picture is dropped instead (g_rotDropped) - with
   "smooth" up to 9 pictures wait, and a burst of decoded pictures during one long round of
   the main loop would else be written over the picture being copied to the screen */
static volatile u32 g_rotShownNo = 0;
static volatile u32 g_rotDropped = 0;
#define ROT_FULL(no) ((u32)(no) - g_rotShownNo >= ROT_SLOTS)
static volatile u64 g_rotDue[ROT_SLOTS];   /* when to show it (osGetTime) */
/* The video session: counts up when the pictures in the ring stop belonging to what comes
   now - a game started from here, a game started or ended in the emulator, a new connection,
   the other emulator. Each slot keeps the session it was decoded in; the main loop shows
   only pictures of the current one, and the 3DS Link screen until there is one (after a
   game start the last picture of the game before stood on both screens - the ring slot on
   the screen and its top picture were still those of the old session) */
static volatile u32 g_vidEpoch = 1;
static volatile u32 g_rotEpoch[ROT_SLOTS];
/* H.264: a key frame is asked for (LINK_INPUT_NEEDKEY) until one of this session is decoded
   - a picture that does not change goes out only once, and one decoded just before the
   session changed here is not shown */
/* (the session of the last key frame decoded - not a flag cleared by the decoder: a session
   started between reading g_vidEpoch and clearing the flag lost its request, and a picture
   that does not change then never came) */
static volatile u32 g_vidKeyEpoch = 1;
#define VID_KEY_WANTED() (g_vidKeyEpoch != g_vidEpoch)
/* another emulator is the active one: the decoder starts anew with its first key frame */
static volatile bool g_mvdOtherClient = false;
/* main loop: the session whose pictures it shows, and whether one of it is on the screen */
static u32 g_picEpoch = 0;
static bool g_picValid = false;
static void videoNewEpoch(void)
{
    __sync_fetch_and_add(&g_vidEpoch, 1);   /* (a key frame is wanted until one of it: VID_KEY_WANTED) */
}
static volatile u64 g_rotMade[ROT_SLOTS];  /* when it was decoded */
static volatile u32 g_rotSrc[ROT_SLOTS];   /* the PC's time of it (0 = unknown) */
static volatile u32 g_h264Glitched = 0;   /* frames decoded although one before got lost */
static volatile u32 g_loopSlow = 0;
static volatile int g_tosResult = -1;   /* input packets' WiFi priority: 0 = set, else the error; -1 = not tried */
static volatile u32 g_tileRebuilt = 0;
static volatile u32 g_tileStale = 0;   /* tile packets of an older frame, dropped */
/* input round trip (3DS -> PC -> 3DS): when each input packet went out, and the results */
static volatile u64 g_inSentTick[256];
static volatile u32 g_rttCount = 0, g_rttSumUs = 0, g_rttMaxUs = 0;
/* picture delay: PC clock - 3DS clock (best sample: shortest round trip), PC clock - picture
   time stamps, and the results (from the PC having a picture to it being on the screen) */
static volatile u32 g_clockOff = 0, g_emuOff = 0;
static volatile bool g_clockKnown = false;
static u32 g_clockBestRtt = 0xFFFFFFFF;
static u64 g_clockBestAt = 0;
static volatile u32 g_lagCount = 0, g_lagSum = 0, g_lagMax = 0;
/* the input round trip, smoothed (us; 0 = none measured yet): how long a frame with a gap
   waits for packets asked for again (LINK_VIDCAP_NACK) */
static volatile u32 g_rttAvgUs = 0;
/* H.264 packets asked for again: the emulator (CI) sends them again (it said so with
   LINK_CMD_VIDEOCAPS). Asked by the receiver and the decoder, sent by the input thread
   right after its own packet - the buttons always go first */
static volatile bool g_nackPeer[NCLIENTS] = { false, false, false };
#define NACK_QUEUE 8
static LightLock g_nackLock;
static LinkVideoNack g_nackQueue[NACK_QUEUE];
static volatile int g_nackQueued = 0;
/* for the check log: requests sent, packets asked for, frames complete only by a packet that
   came again, frames given up after waiting for one */
static volatile u32 g_nackSent = 0, g_nackSeqs = 0, g_nackSaved = 0, g_nackGaveUp = 0;
static inline u32 tickMs(void) { return (u32)(svcGetSystemTick() / (SYSCLOCK_ARM11 / 1000)); }   /* tile packets rebuilt from parity */
static volatile u32 g_tileShown = 0, g_tileForced = 0;   /* tiles: pictures shown, by the 250 ms safety net */
static u64 g_vblankTime = 0;   /* when the last screen refresh began (main loop) */
static u32 g_vblankTickMs = 0; /* the same, in tickMs() */
static u64 g_vblankTick = 0;   /* the same, in svcGetSystemTick() */
/* decoder -> main loop: a picture was put into the ring (the main loop waits for it late in
   the refresh, see there) */
static LightEvent g_picEvent;
/* while it moves: how many screen refreshes each picture stood (1, 2, 3, 4+) */
static volatile u32 g_dispGaps[4];
static volatile u32 g_rotLate = 0, g_rotStutter = 0, g_rotWaitSum = 0, g_rotWaitN = 0;
static volatile u32 g_rotRebase = 0;   /* the timing started over (time stamps jumped) */
static volatile u32 g_rotAdvances = 0;   /* the lock moved a refresh earlier (check log) */
static volatile u32 g_rotQueueFull = 0;  /* a picture shown early: the ring was full (check log) */
static volatile bool g_rotMode = false;   /* the picture comes as H.264 */
static bool g_mvdReady = false;
static u8* g_mvdIn = NULL;                /* linear memory: one NAL unit */
static u8* g_mvdOut = NULL;               /* linear memory: the decoded picture */
static MVDSTD_Config g_mvdConfig;
static volatile bool g_h264Reset = false;   /* server thread -> video thread */
static volatile bool g_tpRestart = false;   /* server thread -> video thread: another stream of tiles */
static volatile bool g_rxNewest = false;    /* server thread -> receiver: the same */
static volatile bool g_rxReset = false;     /* server thread -> receiver: another stream (rxH264) */
static volatile u32 g_vidOverruns = 0, g_vidRcvBuf = 0;
/* freezes: from a lost frame until the next key frame was shown */
static volatile u32 g_stallCount = 0, g_stallTotalMs = 0, g_stallMaxMs = 0;
static u64 g_stallSince = 0;   /* picture packets dropped: decoder behind */
static volatile u32 g_h264Shown = 0, g_h264Dropped = 0, g_h264Errors = 0, g_h264Repaired = 0;

/* the hardware decoder (New 3DS only); set up once, when the PC asks */
static bool g_mvdDown;
static int g_mvdHeight;
static bool mvdSetup(void)
{
    if (g_mvdReady) return true;
    if (g_mvdDown) return false;   /* (see mvdRestartOnSession: nothing more is sent to it) */
    bool isNew = false;
    APT_CheckNew3DS(&isNew);
    if (!isNew) return false;
    if (!g_mvdIn) g_mvdIn = (u8*)linearMemAlign(0x40000, 0x40);
    if (!g_mvdOut) g_mvdOut = (u8*)linearMemAlign(LINK_H264_WIDTH * LINK_H264_MAX_TALL * 2, 0x40);
    if (!g_mvdIn || !g_mvdOut) return false;
    if (R_FAILED(mvdstdInit(MVDMODE_VIDEOPROCESSING, MVD_INPUT_H264, MVD_OUTPUT_BGR565,
                            MVD_DEFAULT_WORKBUF_SIZE, NULL)))
        return false;
    mvdstdGenerateDefaultConfig(&g_mvdConfig, LINK_H264_WIDTH, LINK_H264_HEIGHT, LINK_H264_WIDTH,
                                LINK_H264_HEIGHT, NULL, (u32*)g_mvdOut, (u32*)g_mvdOut);
    /* the colour conversion stays libctru's default: BT.601 TV range, 1.164 (Y - 16) +
       1.596 (V - 128) ... - the PC encodes for exactly that (measured, see VIDEOPROBE) */
    g_mvdHeight = LINK_H264_HEIGHT;
    g_mvdReady = true;
    return true;
}

/* the picture size changes (top screen on/off, 3D, bottom off - LINK_FRAME_TOP and the
   like): the decoder anew for it */
static int g_mvdHeight = LINK_H264_HEIGHT;
/* after the decoder started anew its first picture is not shown: the hardware leaves the
   output as it was (the old picture in the old layout - with 3D the bottom screen appeared
   in the right eye for a moment). The PC sends a second key frame right after the first. */
static bool g_mvdSkipOut = false;
/* The decoder service (mvd:STD) takes one session at a time. Closing the session and opening a
   new one right away (mvdstdExit + mvdstdInit) can find the service still "full" for a moment.
   Measured on 13.12. (kernel memory snapshots): after such runs one of the kernel's port objects
   of the decoder service stayed behind when mvd ended - it never comes free until the 3DS is
   switched off. The kernel has 153 of them, 150 are in use right after switching on; when the
   last one is gone, the next service that is set up stops the kernel (the crash at quitting).
   So the session stays open from the first set up until quitting, and for a new picture size
   the decoder is only stopped and started again on it (the same steps mvdstdExit/mvdstdInit
   send, without closing the session and without a new work buffer). */
static void playCheckLog(const char* fmt, ...);
extern Handle mvdstdHandle;   /* (libctru's session to mvd:STD) */
static Result mvdCmd(u32 header, u32 a1, u32 a2, u32 a3, u32 a4)
{
    u32* cmdbuf = getThreadCommandBuffer();
    cmdbuf[0] = header;
    cmdbuf[1] = a1; cmdbuf[2] = a2; cmdbuf[3] = a3; cmdbuf[4] = a4;
    Result r = svcSendSyncRequest(mvdstdHandle);
    return R_FAILED(r) ? r : (Result)cmdbuf[1];
}
static Result mvdFrameRendering(s8 type)
{
    u32* cmdbuf = getThreadCommandBuffer();
    cmdbuf[0] = IPC_MakeHeader(0x9, 1, 2);
    cmdbuf[1] = type;
    cmdbuf[2] = IPC_Desc_SharedHandles(1);
    cmdbuf[3] = CUR_PROCESS_HANDLE;
    Result r = svcSendSyncRequest(mvdstdHandle);
    return R_FAILED(r) ? r : (Result)cmdbuf[1];
}
static u32 g_mvdRestarts = 0, g_mvdReopens = 0;
/* Restarts without Shutdown/Initialize crashed the decoder service after 10-12 of them in one
   run (3D on/off, crash dumps 4-6 of 15.12.: mvd data abort at 0x4 - with 1 s between the
   restarts too). So a restart is the full one: Shutdown and Initialize on the same session,
   as mvdstdExit/mvdstdInit do. Initialize needs a work buffer; libctru's own one is not
   reachable, so ours (the same size) - libctru frees its own at quitting. */
static u32* g_mvdWork = NULL;
static bool g_mvdDown = false;   /* shut down and not taken up again: no more commands to it */
#define MVD_WORK_SIZE (MVD_DEFAULT_WORKBUF_SIZE + 4096)
static bool mvdRestartOnSession(Result* why)
{
    Result r = MVD_STATUS_BUSY;
    for (int i = 0; i < 2000 && r == MVD_STATUS_BUSY; i++) r = mvdFrameRendering(1);
    mvdCmd(IPC_MakeHeader(0x1C, 0, 0), 0, 0, 0, 0);   /* (as mvdstdExit) */
    mvdCmd(IPC_MakeHeader(0x19, 0, 0), 0, 0, 0, 0);
    mvdCmd(IPC_MakeHeader(0x7, 0, 0), 0, 0, 0, 0);
    if (!g_mvdWork && linearSpaceFree() > MVD_WORK_SIZE + 4u * 1024u * 1024u)
        g_mvdWork = (u32*)linearAlloc(MVD_WORK_SIZE);
    if (g_mvdWork)
    {
        mvdCmd(IPC_MakeHeader(0x2, 0, 0), 0, 0, 0, 0);   /* Shutdown */
        /* a fresh work buffer as libctru's own (it clears it before Initialize too) */
        memset(g_mvdWork, 0, MVD_WORK_SIZE);
        GSPGPU_FlushDataCache(g_mvdWork, MVD_WORK_SIZE);
        for (int attempt = 0; attempt < 2; attempt++)
        {
            if (attempt) svcSleepThread(50000000LL);
            r = mvdCmd(IPC_MakeHeader(0x1, 2, 2), (u32)osConvertOldLINEARMemToNew(g_mvdWork),
                       MVD_WORK_SIZE, IPC_Desc_SharedHandles(1), CUR_PROCESS_HANDLE);   /* Initialize */
            if (R_SUCCEEDED(r)) break;
        }
        if (R_FAILED(r))
        {
            /* shut down and not up again: nothing more is sent to it (commands to a decoder that
               is not set up are what crashed the service before); no H.264 picture until the app
               is started again */
            playCheckLog("video: decoder Initialize refused twice (%08lX) - no H.264 until the app is started again\n",
                         (unsigned long)r);
            g_mvdDown = true;
            *why = r;
            return false;
        }
    }
    else
        playCheckLog("video: no linear memory for a decoder work buffer (%lu free) - restart without Shutdown\n",
                     (unsigned long)linearSpaceFree());
    r = mvdCmd(IPC_MakeHeader(0x5, 4, 0), 0, 0, 0, 0); /* (as mvdstdInit) */
    if (r == MVD_STATUS_OK) r = mvdCmd(IPC_MakeHeader(0x18, 0, 0), 0, 0, 0, 0);
    if (r == MVD_STATUS_OK) r = mvdCmd(IPC_MakeHeader(0x1B, 1, 0), 1, 0, 0, 0);
    *why = r;
    return r == MVD_STATUS_OK;
}

/* A little time between two decoder restarts (3D switched on and off quickly). The crash of
   15.12. came from restarts without Shutdown (see mvdRestartOnSession), not from their pace:
   78 full restarts in one run went fine - so 200 ms is enough. */
static u64 g_mvdLastRestart = 0;
#define MVD_RESTART_GAP_MS 200

static bool mvdResize(int h, bool otherStream)
{
    if (!g_mvdReady || (h == g_mvdHeight && !otherStream)) return g_mvdReady;
    u64 since = osGetTime() - g_mvdLastRestart;
    if (g_mvdLastRestart && since < MVD_RESTART_GAP_MS)
    {
        playCheckLog("video: decoder restart waits %llu ms (the last one was just now)\n",
                     (unsigned long long)(MVD_RESTART_GAP_MS - since));
        svcSleepThread((s64)(MVD_RESTART_GAP_MS - since) * 1000000LL);
    }
    g_mvdLastRestart = osGetTime();
    Result why = 0;
    if (mvdRestartOnSession(&why))
    {
        g_mvdRestarts++;
        playCheckLog("video: decoder restarted on its session for %d lines%s (%lu. time)\n", h,
                     h == g_mvdHeight ? " (another stream)" : "", (unsigned long)g_mvdRestarts);
    }
    else if (g_mvdDown)
    {
        g_mvdReady = false;   /* (and at quitting nothing is sent to it either) */
        return false;
    }
    else
    {
        /* (only if the decoder did not take the restart: the old way, logged) */
        playCheckLog("video: decoder restart on its session refused (%08lX) - session opened anew\n",
                     (unsigned long)why);
        g_mvdReopens++;
        mvdstdExit();
        if (R_FAILED(mvdstdInit(MVDMODE_VIDEOPROCESSING, MVD_INPUT_H264, MVD_OUTPUT_BGR565,
                                MVD_DEFAULT_WORKBUF_SIZE, NULL)))
        {
            g_mvdReady = false;
            return false;
        }
    }
    mvdstdGenerateDefaultConfig(&g_mvdConfig, LINK_H264_WIDTH, h, LINK_H264_WIDTH, h, NULL,
                                (u32*)g_mvdOut, (u32*)g_mvdOut);
    g_mvdHeight = h;
    g_mvdSkipOut = true;
    /* the picture after this one is the first one shown: a key frame is asked for until one is in
       the ring (the PC's second one may be this one already, if its first was lost) */
    g_vidKeyEpoch = 0;
    return true;
}

/* picture size for the emulator on the PC; the old picture is dropped */
static void setVideoGeometry(u32 client)
{
    int w = client == LINK_CLIENT_AZAHAR ? 320 : 256;
    int h = client == LINK_CLIENT_AZAHAR ? 240 : 192;
    if (w == g_vidW && h == g_vidH) return;
    g_vidW = w;
    g_vidH = h;
    memset(g_dsBack, 0, sizeof(g_dsBack));
    memset(g_dsImage, 0, sizeof(g_dsImage));
}
static volatile u64 g_lastVideoTime = 0;

/* another emulator becomes the active one: its game state, its picture size (g_lock not held) */
static void switchActive(u32 client)
{
    if (client == g_client) return;
    GLOCK();
    int o = CI(g_client), n = CI(client);
    g_saved[o].started = g_gameStarted;
    g_saved[o].pending = g_launchPending;
    snprintf(g_saved[o].game, sizeof(g_saved[o].game), "%s", g_currentGame);
    g_gameStarted = g_saved[n].started;
    g_launchPending = g_saved[n].pending;
    snprintf(g_currentGame, sizeof(g_currentGame), "%s", g_saved[n].game);
    g_statusText[0] = 0;
    g_client = client;
    g_tcpConnected = g_connected[n];
    g_keepAwake = g_keepAwakeOf[n];
    GUNLOCK();
    setVideoGeometry(client);
    g_mvdOtherClient = true;
    g_h264Reset = true;
    g_rxReset = g_tpRestart = g_rxNewest = true;
    g_lastVideoTime = 0;
    videoNewEpoch();
    g_clientChanged = true;
}

static u8 g_haveEvent = 0;             /* a game to start: bit of the emulator */
static LinkEvent g_event;
static char g_eventRom[LINK_MAX_PATH];
static char g_eventSave[LINK_MAX_PATH];

/* favourites: one file name per line in FAVS_PATH */
#define FAVS_PATH "sdmc:/3ds/3DS-Link/favourites.txt"   /* (until 15.12.: 3ds/3DS-Link-favoriten.txt) */
#define MAX_FAVS 128
static char* g_favs[MAX_FAVS];
static int g_favCount = 0;
static int g_resortLists = 0;  /* (main thread) a game was started: 1 the DS list, 2 the 3DS list sorted again */

/* games that are completely on the PC already (sent by melonDS, guarded by g_lock) */
#define MAX_ONPC 512
static char* g_onPcBuf[2] = { NULL, NULL };   /* [0] melonDS, [1] mGBA */
static char* g_onPc[2][MAX_ONPC];
static int g_onPcCount[2] = { 0, 0 };
static volatile u32 g_onPcVersion = 0;   /* changes whenever the set changes */

/* 3DS games: Azahar's game list (LINK_CMD_LIBRARY). The server thread only hands the
   text over (g_libPending); the main loop parses, marks and sorts it. */
#define MAX_LIB 512
/* the 3DS tab: Azahar's game list and the games installed on this 3DS, in one list - like
   the DS tab, "PC" marks what the PC has (here: what is in Azahar's game list). A game only
   on this 3DS has no path: it cannot be started in Azahar (13.12.) */
typedef struct { const char* path; const char* name; u64 tid; bool on3ds; bool onPc; } LibGame;
#define MAX_INSTGAMES 384
typedef struct { u64 tid; u8 media; char name[96]; } InstGame;
static InstGame g_instGames[MAX_INSTGAMES];   /* games installed here, with their names (g_lock) */
static int g_instGameCount = 0;
static volatile bool g_fullNames = true;   /* setting: "Pokemon Blaue Edition" instead of "Pokemon Blaue" */
static volatile bool g_instWanted = true;
static LightLock g_instLock;   /* one reading of the installed titles at a time (state and server threads) */   /* the state thread reads the installed titles (at the start, Y) */
static LibGame g_libAz[MAX_LIB];   /* Azahar's list as it came (main thread) */
static int g_libAzCount = 0;
static char* g_libPending = NULL;    /* new list from Azahar (g_lock) */
static char* g_libBuf = NULL;        /* the text g_lib points into (main thread) */
static LibGame g_lib[MAX_LIB];
static int g_libCount = 0;
static int g_tab = 0;                /* game list tab: 0 DS (melonDS), 1 3DS (Azahar) */
static u8 g_haveLibReqEv = 0;  /* Y on the 3DS tab: Azahar sends its list anew */

static bool isOnPcLocked(const char* name)
{
    for (int k = 0; k < 2; k++)
        for (int i = 0; i < g_onPcCount[k]; i++)
            if (strcasecmp(g_onPc[k][i], name) == 0) return true;
    return false;
}

static bool isFav(const char* name)
{
    for (int i = 0; i < g_favCount; i++)
        if (strcasecmp(g_favs[i], name) == 0) return true;
    return false;
}

static void loadFavs(void)
{
    FILE* f = fopen(FAVS_PATH, "r");
    if (!f) f = fopen(FAVS_PATH ".new", "r");   /* the app stopped between the two steps below */
    if (!f) return;
    char line[300];
    while (g_favCount < MAX_FAVS && fgets(line, sizeof(line), f))
    {
        line[strcspn(line, "\r\n")] = '\0';
        if (line[0] && !isFav(line)) g_favs[g_favCount++] = strdup(line);
    }
    fclose(f);
}

/* the favourites file is written by the background thread (see playLogThread), like the
   settings: the main loop never waits for the SD card (seconds while the system writes its
   Activity Log). The main loop hands over the finished text (g_favsLock). */
static LightLock g_favsLock;
static char* g_favsPending = NULL;
static bool playLogSignalCfg(void);

static void saveFavsPending(void)
{
    LightLock_Lock(&g_favsLock);
    char* text = g_favsPending;
    g_favsPending = NULL;
    LightLock_Unlock(&g_favsLock);
    if (!text) return;
    /* written next to it and swapped only when complete, like the settings: a power-off while
       writing never leaves the list half written */
    struct stat fst;
    if (stat(FAVS_PATH, &fst) != 0 && stat(FAVS_PATH ".new", &fst) == 0)
        rename(FAVS_PATH ".new", FAVS_PATH);   /* the last swap did not finish: that copy first */
    FILE* f = fopen(FAVS_PATH ".new", "w");
    if (f)
    {
        bool ok = fputs(text, f) >= 0;
        ok = fflush(f) == 0 && !ferror(f) && ok;
        ok = fclose(f) == 0 && ok;
        if (ok)
        {
            remove(FAVS_PATH);   /* (rename does not replace a file on the SD card) */
            rename(FAVS_PATH ".new", FAVS_PATH);
        }
        else remove(FAVS_PATH ".new");
    }
    free(text);
}

static void saveFavs(void)
{
    size_t len = 1;
    for (int i = 0; i < g_favCount; i++) len += strlen(g_favs[i]) + 1;
    char* text = (char*)malloc(len);
    if (!text) return;
    size_t used = 0;
    for (int i = 0; i < g_favCount; i++)
    {
        size_t n = strlen(g_favs[i]);
        memcpy(text + used, g_favs[i], n);
        used += n;
        text[used++] = '\n';
    }
    text[used] = '\0';
    LightLock_Lock(&g_favsLock);
    free(g_favsPending);   /* (an older text not written yet: this one replaces it) */
    g_favsPending = text;
    LightLock_Unlock(&g_favsLock);
    if (!playLogSignalCfg()) saveFavsPending();   /* no background thread: now */
}

static void toggleFav(const char* name)
{
    for (int i = 0; i < g_favCount; i++)
    {
        if (strcasecmp(g_favs[i], name) == 0)
        {
            free(g_favs[i]);
            g_favs[i] = g_favs[--g_favCount];
            saveFavs();
            return;
        }
    }
    if (g_favCount < MAX_FAVS) g_favs[g_favCount++] = strdup(name);
    saveFavs();
}

/* the game played last at the very top ("continue", marked with a triangle), then favourites,
   and within favourites and the rest: what is on the PC already first, then alphabetical
   (13.12./15.12., the same as the 3DS tab) */
typedef struct { char* name; bool last, fav, pc; } GameSort;
static int cmpGameSort(const void* a, const void* b)
{
    const GameSort* x = (const GameSort*)a;
    const GameSort* y = (const GameSort*)b;
    if (x->last != y->last) return x->last ? -1 : 1;
    if (x->fav != y->fav) return x->fav ? -1 : 1;
    if (x->pc != y->pc) return x->pc ? -1 : 1;
    return strcasecmp(x->name, y->name);
}
static bool isOnPcLocked(const char* name);
static void sortGames(void)
{
    if (g_gameCount <= 0) return;
    GameSort* t = (GameSort*)malloc(sizeof(GameSort) * (size_t)g_gameCount);
    if (!t) return;
    for (int i = 0; i < g_gameCount; i++)
    {
        t[i].name = g_games[i];
        t[i].fav = isFav(g_games[i]);
        t[i].last = g_lastGame[0] && strcasecmp(g_games[i], g_lastGame) == 0;
    }
    GLOCK();
    for (int i = 0; i < g_gameCount; i++) t[i].pc = isOnPcLocked(t[i].name);
    GUNLOCK();
    qsort(t, (size_t)g_gameCount, sizeof(GameSort), cmpGameSort);
    for (int i = 0; i < g_gameCount; i++) g_games[i] = t[i].name;
    free(t);
}

static int findGame(const char* name)
{
    for (int i = 0; i < g_gameCount; i++)
        if (strcasecmp(g_games[i], name) == 0) return i;
    return -1;
}

static bool hasNdsExt(const char* name)
{
    size_t n = strlen(name);
    return n > 4 && strcasecmp(name + n - 4, ".nds") == 0;
}
static bool hasGbaExt(const char* name)
{
    size_t n = strlen(name);
    return n > 4 && strcasecmp(name + n - 4, ".gba") == 0;
}

static void scanGames(void)
{
    for (int i = 0; i < g_gameCount; i++) free(g_games[i]);
    g_gameCount = 0;
    char dir[160];
    snprintf(dir, sizeof(dir), "sdmc:%s", listDir());
    DIR* d = opendir(dir);
    if (!d) return;
    struct dirent* e;
    const bool gba = listIsGba();
    while ((e = readdir(d)) != NULL && g_gameCount < MAX_GAMES)
    {
        if (e->d_type == DT_DIR || !(gba ? hasGbaExt(e->d_name) : hasNdsExt(e->d_name))) continue;
        g_games[g_gameCount++] = strdup(e->d_name);
    }
    closedir(d);
    sortGames();
}

static bool sdExists(const char* sdPath)
{
    char full[LINK_MAX_PATH + 8];
    snprintf(full, sizeof(full), "sdmc:%s", sdPath);
    struct stat st;
    return stat(full, &st) == 0;
}

/* the user picked a game of the list shown: prepare the event melonDS (DS) or mGBA (GBA) will fetch */
static LightLock g_cmdLock;   /* (below, with the connections) */
static void requestLaunch(int idx)
{
    if (idx < 0 || idx >= g_gameCount) return;
    const char* name = g_games[idx];
    const bool gba = listIsGba();

    char rom[LINK_MAX_PATH], base[LINK_MAX_PATH], save[LINK_MAX_PATH], alt[LINK_MAX_PATH];
    snprintf(rom, sizeof(rom), "%.100s/%.150s", listDir(), name);
    snprintf(base, sizeof(base), "%s", name);
    base[strlen(base) - 4] = '\0';                          /* drop ".nds" / ".gba" */
    if (gba)
    {
        /* where open_agb_firm (Advance Menu) keeps the save of this ROM */
        snprintf(save, sizeof(save), "%s/%.150s.sav", GBA_SAVE_DIR, base);
    }
    else
    {
        /* TWiLight Menu++ keeps saves in "saves/" next to the ROMs (default)
           or right next to the ROM */
        snprintf(save, sizeof(save), "%.100s/saves/%.140s.sav", g_romDir, base);
        snprintf(alt, sizeof(alt), "%.100s/%.140s.sav", g_romDir, base);
        if (!sdExists(save))
        {
            char old[LINK_MAX_PATH + 8];
            snprintf(old, sizeof(old), "%s.old", save);
            if (sdExists(old))
            {
                /* power gone while a new save was swapped in: the old one waits as .old. Or that
                   is happening right now (LINK_CMD_REPLACE): then it must not be put back over the
                   new one (a rename replaces files here) - so only while no command runs. Busy:
                   the path stays, the PC's LINK_CMD_STAT puts it back after that */
                if (LightLock_TryLock(&g_cmdLock) == 0)
                {
                    char fs[LINK_MAX_PATH + 8];
                    snprintf(fs, sizeof(fs), "sdmc:%s", save);
                    if (!sdExists(save)) recoverOld(fs);
                    LightLock_Unlock(&g_cmdLock);
                }
            }
            else if (!sdExists(save) && sdExists(alt)) snprintf(save, sizeof(save), "%s", alt);
        }
    }

    char full[LINK_MAX_PATH + 8];
    snprintf(full, sizeof(full), "sdmc:%s", rom);
    struct stat st;
    u64 size = (stat(full, &st) == 0) ? (u64)st.st_size : 0;

    const int ci = gba ? 2 : 0;
    if (g_connected[ci]) switchActive(CLIENT_OF(ci));   /* DS games run in melonDS, GBA games in mGBA */
    GLOCK();
    memset(&g_event, 0, sizeof(g_event));
    g_event.type = LINK_EVENT_LAUNCH;
    g_event.romSize = size;
    snprintf(g_eventRom, sizeof(g_eventRom), "%s", rom);
    snprintf(g_eventSave, sizeof(g_eventSave), "%s", save);
    g_event.romPathLen = (uint16_t)strlen(g_eventRom);
    g_event.savePathLen = (uint16_t)strlen(g_eventSave);
    g_haveEvent = (u8)(1u << ci);
    snprintf(g_currentGame, sizeof(g_currentGame), "%.120s", base);
    snprintf(g_lastGame, sizeof(g_lastGame), "%s", name);
    g_resortLists |= gba ? 4 : 1;   /* the game played last goes to the top (main loop) */
    snprintf(g_statusText, sizeof(g_statusText), "%s", startingTextOf(ci));
    GUNLOCK();

    g_gameStarted = true;
    g_launchPending = true;
    g_launchAt = osGetTime();
    g_menuOpen = false;
    videoNewEpoch();   /* no picture of the game before (the text until the new one's first) */
}

/* the favourites key of a 3DS game */
static void libFavKey(const LibGame* g, char* out, size_t size)
{
    if (g->tid) snprintf(out, size, "3DS:%016llX", (unsigned long long)g->tid);
    else snprintf(out, size, "3DS:%.200s", g->name);
}

/* the 3DS game started last (its key as for the favourites; saved as "last3ds=") */
static char g_lastLib[220] = "";
static bool libIsLast(const LibGame* g)
{
    if (!g_lastLib[0]) return false;
    char k[220];
    libFavKey(g, k, sizeof(k));
    return strcmp(k, g_lastLib) == 0;
}

static bool libIsFav(const LibGame* g)
{
    char k[220];
    libFavKey(g, k, sizeof(k));
    return isFav(k);
}

/* favourites first, and within favourites and the rest: what the PC has first (13.12.) */
static int cmpLib(const void* a, const void* b)
{
    const LibGame* x = (const LibGame*)a;
    const LibGame* y = (const LibGame*)b;
    bool lx = libIsLast(x), ly = libIsLast(y);
    if (lx != ly) return lx ? -1 : 1;
    bool fx = libIsFav(x), fy = libIsFav(y);
    if (fx != fy) return fx ? -1 : 1;
    if (x->onPc != y->onPc) return x->onPc ? -1 : 1;
    return strcasecmp(x->name, y->name);
}

/* found again after the list changed: by the same key as the favourites (title id) */
static int findLibKey(const char* key)
{
    char k[220];
    for (int i = 0; i < g_libCount; i++)
    {
        libFavKey(&g_lib[i], k, sizeof(k));
        if (strcmp(k, key) == 0) return i;
    }
    return -1;
}

static int findLib(const char* path)
{
    for (int i = 0; i < g_libCount; i++)
        if (g_lib[i].path && strcmp(g_lib[i].path, path) == 0) return i;   /* (none: only on this 3DS) */
    return -1;
}

/* a new list from Azahar: lines "title id (hex) TAB path TAB name" */
/* the titles installed here (SD card, game card), asked for by the server thread when a list
   comes: the title service can take seconds while the system is busy, and in the main loop
   the app stood still meanwhile */
static u64 g_instIds[1024];
static int g_instCount = -1;   /* -1: not known (yet) */
static volatile u32 g_instGen = 0;   /* counts the answers: the main loop marks the list anew */

/* a game (not a system title, not homebrew): applications with a unique id below the
   homebrew range; mods with an own title id (3DS-Retitle: 0E......) count as games */
static bool isGameTitle(u64 tid)
{
    if ((u32)(tid >> 32) != 0x00040000u) return false;
    u32 unique = ((u32)tid >> 8) & 0xFFFFFu;
    return unique < 0xF0000u;
}

/* a word of a title, ready for comparing */
typedef struct
{
    u16 t[0x80];       /* small letters (A-Z), without TM/(R) and the marks at its end */
    int len;
    bool caps;         /* only A-Z ("SMD") */
    bool dash;         /* a dash on its own */
    bool dots, colon;  /* ended with dots ("Paper...") / with a colon */
    bool small;        /* begins with a-z */
} TitleWord;

/* a title in words; returns their number, *chars its length on one line */
static int titleWords(const u16* t, int max, TitleWord* w, int maxWords, int* chars)
{
    int n = 0;
    *chars = 0;
    for (int i = 0; i < max && t[i] && n < maxWords; )
    {
        if (t[i] == ' ' || t[i] == '\n' || t[i] == '\r' || t[i] == '\t') { i++; continue; }
        TitleWord* o = &w[n++];
        memset(o, 0, sizeof(*o));
        if (*chars) (*chars)++;
        o->caps = true;
        o->small = t[i] >= 'a' && t[i] <= 'z';
        for (; i < max && t[i] && t[i] != ' ' && t[i] != '\n' && t[i] != '\r' && t[i] != '\t'; i++)
        {
            (*chars)++;
            if (t[i] == 0x2122 || t[i] == 0xAE) continue;
            o->t[o->len++] = t[i];
        }
        o->dash = o->len == 1 && (o->t[0] == '-' || o->t[0] == 0x2013);
        while (o->len)
        {
            u16 e = o->t[o->len - 1];
            if (e == '.' || e == 0x2026) o->dots = true;
            else if (e == ':') o->colon = true;
            else if (e != ',') break;
            o->len--;
        }
        for (int k = 0; k < o->len; k++)
        {
            if (o->t[k] >= 'A' && o->t[k] <= 'Z') o->t[k] += 32;
            else o->caps = false;
        }
    }
    return n;
}

static bool titleAnd(const TitleWord* w)   /* "&", "and", "und"... */
{
    static const char* const ands[] = { "&", "and", "und", "et", "e", "y" };
    for (size_t i = 0; i < sizeof(ands) / sizeof(ands[0]); i++)
    {
        int k = 0;
        while (k < w->len && ands[i][k] && w->t[k] == (u16)ands[i][k]) k++;
        if (k == w->len && !ands[i][k]) return true;
    }
    return false;
}

/* is the long title the short one in full? The short one is often cut down: "Pokemon Blaue" -
   "Pokemon\nBlaue Edition", "Mario & Luigi: Paper..." - "Mario & Luigi: Paper Jam Bros.",
   "Pokemon SMD" - "Pokemon\nSuper Mystery Dungeon". Every word of the short one has to be in the
   long one, in order - whole, its beginning, or the first letters of several. Not a description
   ("FBI - Open source title manager"), at most 60 characters. The same rule as in Azahar-Link
   (SMDH::GetDisplayTitle) and Dashboard-Link (fullName). */
static bool longTitleIsName(const u16* shortT, const u16* longT)
{
    enum { WORDS = 24 };
    TitleWord* w = (TitleWord*)malloc(sizeof(TitleWord) * WORDS * 2);
    if (!w) return false;
    TitleWord* a = w;
    TitleWord* b = w + WORDS;
    int chars, shortChars, dashes = 0, j = 0;
    int na = titleWords(shortT, 0x40, a, WORDS, &shortChars), nb = titleWords(longT, 0x80, b, WORDS, &chars);
    for (int i = 0; i < na; i++) dashes -= a[i].dash;
    for (int i = 0; i < nb; i++) dashes += b[i].dash;
    bool ok = na > 0 && nb > 0 && dashes <= 0 && chars <= 60, cut = false;
    for (int i = 0; i < na && ok; i++)
    {
        const TitleWord* x = &a[i];
        if (x->dash) continue;
        if (!x->len) { cut = true; continue; }
        int hit = 0;
        for (; j < nb && !hit; j += hit ? hit : 1)
        {
            const TitleWord* y = &b[j];
            const bool begins = y->len >= x->len && memcmp(y->t, x->t, sizeof(u16) * (size_t)x->len) == 0;
            if ((begins && y->len == x->len) || (titleAnd(x) && titleAnd(y))) hit = 1;
            else if (begins && (x->dots || (x->caps && x->len >= 3))) { hit = 1; cut = true; }
            else if (x->caps && x->len >= 2 && x->len <= 5 && j + x->len <= nb)
            {
                int k = 0;
                while (k < x->len && b[j + k].len && b[j + k].t[0] == x->t[k]) k++;
                if (k == x->len) { hit = k; cut = true; }
            }
            /* ("Checkpoint: save manager": a description) */
            if (hit == 1 && y->colon && !x->colon && j + 1 < nb && b[j + 1].small) { ok = false; break; }
        }
        if (!hit) ok = false;
    }
    free(w);
    return ok && (nb > na || cut);
}

/* the name of an installed title from its icon data (SMDH in the ExeFS), in the app's
   language (English if empty). The title's content archive gives the ExeFS as the system
   reads it. */
static bool readTitleName(u64 tid, FS_MediaType media, char* out, size_t size)
{
    u32 archPath[4] = { (u32)tid, (u32)(tid >> 32), (u32)media, 0 };
    static const u32 filePath[5] = { 0, 0, 2, 0x6E6F6369u /* "icon" */, 0 };
    FS_Path ap = { PATH_BINARY, sizeof(archPath), archPath };
    FS_Path fp = { PATH_BINARY, sizeof(filePath), filePath };
    Handle h;
    if (R_FAILED(FSUSER_OpenFileDirectly(&h, ARCHIVE_SAVEDATA_AND_CONTENT, ap, fp, FS_OPEN_READ, 0))) return false;
    /* (an ExeFS file can only be read whole, from 0 - 13.12.: reading only the titles part
       failed, so no installed game showed) */
    u8* buf = (u8*)malloc(0x36C0);
    u32 rd = 0;
    bool ok = buf && R_SUCCEEDED(FSFILE_Read(h, &rd, 0, buf, 0x36C0)) && rd >= 0x2008 && memcmp(buf, "SMDH", 4) == 0;
    FSFILE_Close(h);
    if (ok)
    {
        const int langs[3] = { g_lang == LANG_DE ? 3 : 1, 1, 0 };   /* (SMDH: 0 ja, 1 en, 3 de) */
        ok = false;
        for (int l = 0; l < 3 && !ok; l++)
        {
            const u16* t = (const u16*)(buf + 8 + langs[l] * 0x200);
            int max = 0x40;
            if (g_fullNames && longTitleIsName(t, t + 0x40)) { t += 0x40; max = 0x80; }
            size_t o = 0;
            for (int i = 0; i < max && t[i] && o + 4 < size; i++)
            {
                u16 c = t[i];
                if (c == '\n' || c == '\r' || c == '\t') c = ' ';
                if (c == ' ' && max == 0x80 && (!o || out[o - 1] == ' ')) continue;
                if (c < 0x80) out[o++] = (char)c;
                else if (c < 0x800) { out[o++] = (char)(0xC0 | (c >> 6)); out[o++] = (char)(0x80 | (c & 0x3F)); }
                else { out[o++] = (char)(0xE0 | (c >> 12)); out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F)); }
            }
            out[o] = 0;
            ok = o > 0;
        }
    }
    free(buf);
    return ok;
}

static void readInstalled(void)
{
    /* its own buffer: two emulators' server threads can ask at the same time */
    u64* ids = (u64*)malloc(sizeof(u64) * 1024);
    u8* med = (u8*)malloc(1024);
    if (!ids || !med) { free(ids); free(med); return; }
    int n = 0;
    bool ok = false;
    SVC_BEGIN();
    if (g_svcAm)
    {
        const FS_MediaType media[2] = { MEDIATYPE_SD, MEDIATYPE_GAME_CARD };
        for (int m = 0; m < 2; m++)
        {
            u32 count = 0, read = 0;
            if (R_FAILED(AM_GetTitleCount(media[m], &count))) continue;
            ok = true;
            if (count > (u32)(1024 - n)) count = (u32)(1024 - n);
            if (count && R_FAILED(AM_GetTitleList(&read, media[m], count, ids + n))) read = 0;
            for (u32 k = 0; k < read; k++) med[n + (int)k] = (u8)media[m];
            n += (int)read;
        }
    }
    SVC_END();
    if (!ok && g_instCount >= 0)
    {
        /* no answer now (the HOME Menu has the service): the list stays as it was */
        free(ids);
        free(med);
        g_instWanted = true;   /* (the state thread waits while the HOME Menu is there) */
        return;
    }
    /* the games among them, with names: known ones from before, new ones read (once each) */
    static InstGame games[MAX_INSTGAMES];   /* (only this function, under g_instLock) */
    LightLock_Lock(&g_instLock);
    /* names known from before (sdmc:/3ds/3DS-Link/titles.txt): the list is there at once,
       only new games are read (13.12.: ~150 games took a moment at every start) */
    static bool cacheRead = false;
    bool cacheNew = false;
    /* how the names are made (full or short, the language): the first line of titles.txt. Names
       made another way are read once more - after a change of the setting or the language, and
       with a file from before the full names */
    static char namesHow[32] = "";   /* of the names in g_instGames (under g_instLock) */
    char how[32];
    snprintf(how, sizeof(how), "names 3 %s %s", g_fullNames ? "full" : "short", g_lang == LANG_DE ? "de" : "en");
    bool cut = false;                /* stopped in between (HOME Menu, sleep): again later */
    if (!cacheRead)
    {
        cacheRead = true;
        /* read first, then taken in under the lock (the SD may be slow - the main loop waits
           for the lock) */
        FILE* f = fopen("sdmc:/3ds/3DS-Link/titles.txt", "rb");
        char* text = NULL;
        if (f)
        {
            fseek(f, 0, SEEK_END);
            long len = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (len > 0 && len < 512 * 1024 && (text = (char*)malloc((size_t)len + 1)) != NULL)
                text[fread(text, 1, (size_t)len, f)] = 0;
            fclose(f);
        }
        if (text)
        {
            GLOCK();
            char* line = text;
            {
                size_t l = strcspn(text, "\r\n");
                if (l < sizeof(namesHow)) { memcpy(namesHow, text, l); namesHow[l] = 0; }
            }
            while (line && *line && g_instGameCount < MAX_INSTGAMES)
            {
                char* next = strchr(line, '\n');
                if (next) *next++ = 0;
                char* t = strchr(line, '\t');
                if (t)
                {
                    *t++ = 0;
                    t[strcspn(t, "\r\n")] = 0;
                    if (*t)
                    {
                        InstGame* g = &g_instGames[g_instGameCount++];
                        g->tid = strtoull(line, NULL, 16);
                        g->media = MEDIATYPE_SD;
                        snprintf(g->name, sizeof(g->name), "%s", t);
                    }
                }
                line = next;
            }
            GUNLOCK();
            free(text);
        }
    }
    const bool anew = strcmp(namesHow, how) != 0;
    int ng = 0;
    for (int i = 0; i < n && ng < MAX_INSTGAMES; i++)
    {
        if (!isGameTitle(ids[i])) continue;
        bool known = false;
        GLOCK();
        for (int k = 0; k < g_instGameCount; k++)
            if (g_instGames[k].tid == ids[i]) { games[ng] = g_instGames[k]; known = true; break; }
        GUNLOCK();
        if (!known || anew)
        {
            if (g_svcClosing || g_suspended)   /* (HOME Menu / sleep: next time) */
            {
                cut = true;
                if (!known) continue;
                games[ng].media = med[i];   /* (the name as it was, until then) */
                ng++;
                continue;
            }
            games[ng].tid = ids[i];
            if (!readTitleName(ids[i], (FS_MediaType)med[i], games[ng].name, sizeof(games[ng].name)))
                continue;   /* no icon data: not shown (no name to show) */
            cacheNew = true;
        }
        games[ng].media = med[i];
        ng++;
    }
    {
        static int lastNg = -1;
        if (ng != lastNg)
        {
            lastNg = ng;
            int cand = 0;
            for (int i = 0; i < n; i++) if (isGameTitle(ids[i])) cand++;
            playCheckLog("installed: %d titles, %d of them games, %d with a name\n", n, cand, ng);
        }
    }
    GLOCK();
    memcpy(g_instIds, ids, sizeof(u64) * (size_t)n);
    g_instCount = ok ? n : -1;
    memcpy(g_instGames, games, sizeof(InstGame) * (size_t)ng);
    g_instGameCount = ng;
    g_instGen++;
    GUNLOCK();
    if (ok && !cut) snprintf(namesHow, sizeof(namesHow), "%s", how);
    if (cut) g_instWanted = true;
    if (cacheNew && ok && !(anew && cut))
    {
        /* (written as .new and swapped, like the settings) */
        mkdir("sdmc:/3ds/3DS-Link", 0777);
        FILE* f = fopen("sdmc:/3ds/3DS-Link/titles.txt.new", "w");
        if (f)
        {
            fprintf(f, "%s\n", how);
            for (int k = 0; k < ng; k++)
                if (games[k].media == MEDIATYPE_SD)
                    fprintf(f, "%016llX\t%s\n", (unsigned long long)games[k].tid, games[k].name);
            bool good = fclose(f) == 0;
            if (good)
            {
                remove("sdmc:/3ds/3DS-Link/titles.txt");
                rename("sdmc:/3ds/3DS-Link/titles.txt.new", "sdmc:/3ds/3DS-Link/titles.txt");
            }
        }
    }
    LightLock_Unlock(&g_instLock);
    free(ids);
    free(med);
}

/* the list of the 3DS tab anew: Azahar's games (marked when installed here too) and the
   games installed here that Azahar does not have */
static void markInstalled(void)
{
    /* g_lib is the main thread's own; the installed ids and games are shared (g_lock): copied
       out, the comparing outside the lock - the input thread takes it every ms */
    static u64 ids[1024];                    /* (main thread only) */
    static InstGame games[MAX_INSTGAMES];    /* (main thread only - g_lib points into it) */
    GLOCK();
    int n = g_instCount;
    if (n > 0) memcpy(ids, g_instIds, sizeof(u64) * (size_t)n);
    int ng = g_instGameCount;
    memcpy(games, g_instGames, sizeof(InstGame) * (size_t)ng);
    GUNLOCK();
    g_libCount = 0;
    for (int i = 0; i < g_libAzCount && g_libCount < MAX_LIB; i++)
    {
        LibGame* g = &g_lib[g_libCount++];
        *g = g_libAz[i];
        g->onPc = true;
        g->on3ds = false;
        for (int j = 0; j < n; j++)
            if (g->tid == ids[j]) { g->on3ds = true; break; }
        /* installed here too: the name as the HOME Menu shows it (the 3DS's language) */
        for (int k = 0; k < ng; k++)
            if (games[k].tid == g->tid && games[k].name[0]) { g->name = games[k].name; break; }
    }
    for (int k = 0; k < ng && g_libCount < MAX_LIB; k++)
    {
        bool inAz = false;
        for (int i = 0; i < g_libAzCount; i++)
            if (g_libAz[i].tid == games[k].tid) { inAz = true; break; }
        if (inAz) continue;
        LibGame* g = &g_lib[g_libCount++];
        g->path = NULL;
        g->name = games[k].name;
        g->tid = games[k].tid;
        g->on3ds = true;
        g->onPc = false;
    }
    qsort(g_lib, g_libCount, sizeof(LibGame), cmpLib);
}

static void takeLibrary(char* text)
{
    free(g_libBuf);
    g_libBuf = text;
    g_libAzCount = 0;
    for (char* p = text; p && *p && g_libAzCount < MAX_LIB; )
    {
        char* nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        char* t1 = strchr(p, '\t');
        char* t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (t1 && t2)
        {
            *t1 = *t2 = '\0';
            LibGame* g = &g_libAz[g_libAzCount++];
            g->tid = strtoull(p, NULL, 16);
            g->path = t1 + 1;
            g->name = t2[1] ? t2 + 1 : t1 + 1;
            g->on3ds = false;
            g->onPc = true;
        }
        p = nl ? nl + 1 : NULL;
    }
    /* with the games installed here (known from the server thread, readInstalled) */
    markInstalled();
}

/* where the game of the question "start another game?" is in its list now (-1: gone) */
static int switchIdx(void)
{
    if (g_switchTab == 1) return findLib(g_switchKey);
    const FileList* l = g_switchTab == 2 ? &g_gbaList : &g_dsList;
    for (int i = 0; i < l->count; i++)
        if (strcmp(l->games[i], g_switchKey) == 0) return i;
    return -1;
}

/* the user picked a 3DS game: Azahar starts it (path from its own game list) */
static void requestLaunchLib(int idx)
{
    if (idx < 0 || idx >= g_libCount || !g_lib[idx].path) return;
    const LibGame* g = &g_lib[idx];
    if (g_connected[1]) switchActive(LINK_CLIENT_AZAHAR);   /* 3DS games run in Azahar */
    GLOCK();
    memset(&g_event, 0, sizeof(g_event));
    g_event.type = LINK_EVENT_LAUNCH;
    g_event.romSize = g->tid;
    snprintf(g_eventRom, sizeof(g_eventRom), "%s", g->path);
    g_eventSave[0] = 0;
    g_event.romPathLen = (uint16_t)strlen(g_eventRom);
    g_event.savePathLen = 0;
    g_haveEvent = 1u << 1;
    snprintf(g_currentGame, sizeof(g_currentGame), "%.120s", g->name);
    libFavKey(g, g_lastLib, sizeof(g_lastLib));
    g_resortLists |= 2;
    snprintf(g_statusText, sizeof(g_statusText), "%s", startingText(true));
    GUNLOCK();
    g_gameStarted = true;
    g_launchPending = true;
    g_launchAt = osGetTime();
    g_menuOpen = false;
    videoNewEpoch();   /* no picture of the game before (the text until the new one's first) */
}

/* ------------------------------------------------------------------ */
/* command handlers                                                    */

static uint8_t* g_payload;   /* LINK_MAX_PAYLOAD + header space */
static uint8_t* g_outbuf;    /* LINK_MAX_PAYLOAD */

/* ------------------------------------------------------------------ */
/* streaming big files: a reader thread fills buffers from the SD card  */
/* while the server thread sends the previous one                       */

#define STREAM_BUFS 3
#define STREAM_CHUNK LINK_STREAM_BLOCK_SIZE
/* both buffers keep STREAM_HDR bytes free in front of the data, so the
   block header and the data go out in a single send */
#define STREAM_HDR 16
static u8* g_streamBuf[STREAM_BUFS];               /* raw data from the SD card */
static u8* g_streamEnc[STREAM_BUFS];               /* LZ4 output */
static LinkStreamBlock g_streamHdr[STREAM_BUFS];   /* how block i is sent (compressed mode) */
static volatile u32 g_streamLen[STREAM_BUFS];
static volatile int g_streamState[STREAM_BUFS];    /* 0 empty, 1 full, 2 end/error */
static FILE* g_streamFile;
static volatile u64 g_streamLeft;
static volatile bool g_streamStop;
static volatile bool g_streamCompress;   /* LZ4 on (switched off if it can't keep up) */
static volatile bool g_streamPack;       /* compressed protocol (fill blocks etc.) */
static u64 g_streamPos;                  /* file offset of the next block */
static u64 g_skipFrom = ~0ull;           /* blocks from here on: only spot-checked */
static int g_skipFill = -1;              /* the padding byte (-1 = not seen yet) */
static volatile u64 g_statSkipped;       /* bytes not read thanks to that */
static u8 g_sample[2][0x1000] __attribute__((aligned(0x40)));
static volatile u32 g_senderStarved;     /* sender had to wait for the reader */
static LZ4_stream_t g_lz4State;          /* ~16 KB: must not live on a thread stack */

/* transfer info for the top screen (guarded by g_lock) */
static char g_xferInfo[64] = "";
static char g_xferInfo2[64] = "";

/* one value repeated over the whole block (cartridge padding)? */
static bool isUniform(const u8* p, u32 n)
{
    const u32* w = (const u32*)p;
    u32 first = w[0];
    if ((first & 0xFF) * 0x01010101u != first) return false;
    for (u32 i = 1; i < n / 4; i++) if (w[i] != first) return false;
    for (u32 i = n & ~3u; i < n; i++) if (p[i] != p[0]) return false;
    return true;
}

static void streamReader(void* arg)
{
    (void)arg;
    int i = 0;
    while (!g_streamStop)
    {
        if (g_streamState[i] != 0) { svcSleepThread(200000); continue; }   /* wait for the sender */
        if (g_streamLeft == 0) { g_streamState[i] = 2; break; }
        u32 want = g_streamLeft > STREAM_CHUNK ? STREAM_CHUNK : (u32)g_streamLeft;

        /* behind the game data: look at the first and last 4 KB only */
        if (g_streamPack && g_streamPos >= g_skipFrom && want >= 0x2000)
        {
            u64 r0 = svcGetSystemTick();
            bool pad = fseeko(g_streamFile, (off_t)g_streamPos, SEEK_SET) == 0 &&
                       fread(g_sample[0], 1, 0x1000, g_streamFile) == 0x1000 &&
                       fseeko(g_streamFile, (off_t)(g_streamPos + want - 0x1000), SEEK_SET) == 0 &&
                       fread(g_sample[1], 1, 0x1000, g_streamFile) == 0x1000 &&
                       isUniform(g_sample[0], 0x1000) && isUniform(g_sample[1], 0x1000) &&
                       g_sample[0][0] == g_sample[1][0] &&
                       (g_skipFill < 0 || g_skipFill == g_sample[0][0]);
            g_statReadTicks += svcGetSystemTick() - r0;
            if (pad)
            {
                g_skipFill = g_sample[0][0];
                LinkStreamBlock* b = &g_streamHdr[i];
                memset(b, 0, sizeof(*b));
                b->rawLen = want;
                b->mode = LINK_BLOCK_FILL;
                b->fill = (u8)g_skipFill;
                g_streamLen[i] = want;
                g_statSkipped += want;
                g_streamPos += want;
                g_streamLeft -= want;
                if (fseeko(g_streamFile, (off_t)g_streamPos, SEEK_SET) != 0) { g_streamState[i] = 2; g_streamLen[i] = 0; break; }
                g_streamState[i] = 1;
                i = (i + 1) % STREAM_BUFS;
                continue;
            }
            /* something else is there: read everything from now on */
            g_skipFrom = ~0ull;
            if (fseeko(g_streamFile, (off_t)g_streamPos, SEEK_SET) != 0) { g_streamState[i] = 2; g_streamLen[i] = 0; break; }
        }

        u64 r0 = svcGetSystemTick();
        size_t got = fread(g_streamBuf[i], 1, want, g_streamFile);
        g_statReadTicks += svcGetSystemTick() - r0;
        g_statReadBytes += got;
        if (got != want) { g_streamState[i] = 2; g_streamLen[i] = 0; break; }
        g_streamLen[i] = want;
        g_streamPos += want;

        if (g_streamPack)
        {
            LinkStreamBlock* b = &g_streamHdr[i];
            memset(b, 0, sizeof(*b));
            b->rawLen = want;
            if (isUniform(g_streamBuf[i], want))
            {
                b->mode = LINK_BLOCK_FILL;
                b->fill = g_streamBuf[i][0];
            }
            else if (g_streamCompress)
            {
                u64 p0 = svcGetSystemTick();
                int enc = LZ4_compress_fast_extState(&g_lz4State, (const char*)g_streamBuf[i], (char*)g_streamEnc[i],
                                                     (int)want, LZ4_compressBound(STREAM_CHUNK), 1);
                g_statPackTicks += svcGetSystemTick() - p0;
                g_statPackBytes += want;
                if (enc > 0 && (u32)enc < want - want / 32)
                {
                    b->mode = LINK_BLOCK_LZ4;
                    b->encLen = (u32)enc;
                }
                else
                {
                    b->mode = LINK_BLOCK_RAW;   /* already compressed data: send as is */
                    b->encLen = want;
                }
            }
            else
            {
                b->mode = LINK_BLOCK_RAW;       /* LZ4 switched off: the CPU was the bottleneck */
                b->encLen = want;
            }
        }

        g_streamLeft -= want;
        g_streamState[i] = 1;
        i = (i + 1) % STREAM_BUFS;
    }
}

/* end of the real data of a DS ROM according to its header (0 = unknown) */
static u64 ndsDataEnd(FILE* f, u64 size)
{
    u8 hdr[0x220];
    if (fseeko(f, 0, SEEK_SET) != 0 || fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) return 0;
    u32 ntr, dsi = 0;
    memcpy(&ntr, hdr + 0x80, 4);           /* used ROM size (DS part) */
    if (hdr[0x12] & 0x02) memcpy(&dsi, hdr + 0x210, 4);   /* DSi-enhanced: total size */
    u64 end = (u64)ntr + 0x88;             /* + the signature that may follow */
    if ((u64)dsi > end) end = dsi;
    if (ntr < 0x4000 || end > size) return 0;   /* not a sensible header */
    return end + 0x10000;                  /* a little margin */
}

static bool streamFile(int fd, const LinkHeader* h, const char* path, u64 offset, u64 length, bool compress, bool skipPadding)
{
    FILE* f = fopen(path, "rb");
    if (!f) return sendResponse(fd, h, LINK_ERR_NOTFOUND, NULL, 0);
    struct stat st;
    u64 size = (fstat(fileno(f), &st) == 0) ? (u64)st.st_size : 0;
    if (offset > size) offset = size;
    if (length > size - offset) length = size - offset;
    g_skipFrom = ~0ull;
    g_skipFill = -1;
    if (compress && skipPadding)
    {
        u64 end = ndsDataEnd(f, size);
        if (end) g_skipFrom = end;
    }
    g_streamPos = offset;
    if (fseeko(f, (off_t)offset, SEEK_SET) != 0) { fclose(f); return sendResponse(fd, h, LINK_ERR_IO, NULL, 0); }
    setvbuf(f, NULL, _IONBF, 0);   /* we read big blocks ourselves */

    if (!g_streamBuf[0])
        for (int i = 0; i < STREAM_BUFS; i++)
        {
            u8* m = (u8*)memalign(0x1000, STREAM_CHUNK + 0x1000);
            g_streamBuf[i] = m ? m + 0x1000 : NULL;   /* room for the header in front */
        }
    if (compress && !g_streamEnc[0])
        for (int i = 0; i < STREAM_BUFS; i++)
        {
            u8* m = (u8*)memalign(0x1000, LZ4_compressBound(STREAM_CHUNK) + 0x1000);
            g_streamEnc[i] = m ? m + 0x1000 : NULL;
        }
    if (!g_streamBuf[STREAM_BUFS - 1] || (compress && !g_streamEnc[STREAM_BUFS - 1]))
    {
        fclose(f);
        return sendResponse(fd, h, LINK_ERR_IO, NULL, 0);
    }
    for (int i = 0; i < STREAM_BUFS; i++) { g_streamState[i] = 0; g_streamLen[i] = 0; }
    g_streamFile = f;
    g_streamLeft = length;
    g_streamStop = false;
    g_streamPack = compress;
    g_streamCompress = compress;
    g_senderStarved = 0;
    g_statSendSleeps = 0;
    g_statReadTicks = g_statReadBytes = 0;
    g_statPackTicks = g_statPackBytes = 0;
    g_statSkipped = 0;

    u64 len64 = length;
    if (!sendResponse(fd, h, LINK_OK, &len64, sizeof(len64))) { fclose(f); return false; }
    g_bulkActive = true;
    bool blocking = g_sendBlocking;
    if (blocking) setBlocking(fd, true);

    /* on a New 3DS the reading/compressing runs on its own CPU core */
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    bool isNew = false;
    APT_CheckNew3DS(&isNew);
    Thread rd = NULL;
    if (isNew) rd = threadCreate(streamReader, NULL, 0x10000, prio, 2, false);
    if (!rd) rd = threadCreate(streamReader, NULL, 0x10000, prio, -2, false);
    if (!rd)
    {
        /* no reader (no memory for its stack): the stream would wait forever - the PC tries again */
        if (blocking) setBlocking(fd, false);
        g_bulkActive = false;
        fclose(f);
        return false;
    }

    bool ok = true;
    u64 sent = 0, wire = 0;
    int i = 0;
    u64 t0 = osGetTime();
    u64 blocks = 0, waitTotal = 0, tick0 = svcGetSystemTick();
    while (sent < length && ok && g_running)
    {
        if (blocking && g_quitting) { setBlocking(fd, false); blocking = false; }
        if (g_streamState[i] == 0)
        {
            u64 w0 = svcGetSystemTick();
            svcSleepThread(200000);
            waitTotal += svcGetSystemTick() - w0;
            continue;
        }
        if (g_streamState[i] == 2) { ok = false; break; }           /* SD read error */
        if (compress)
        {
            LinkStreamBlock* b = &g_streamHdr[i];
            u8* data = b->mode == LINK_BLOCK_LZ4 ? g_streamEnc[i] : g_streamBuf[i];
            u32 dataLen = b->mode == LINK_BLOCK_FILL ? 0 : b->encLen;
            memcpy(data - sizeof(*b), b, sizeof(*b));      /* header right before the data */
            ok = sendAll(fd, data - sizeof(*b), sizeof(*b) + dataLen);
        }
        else ok = sendAll(fd, g_streamBuf[i], g_streamLen[i]);
        sent += g_streamLen[i];
        wire += compress ? sizeof(LinkStreamBlock) + (g_streamHdr[i].mode == LINK_BLOCK_FILL ? 0 : g_streamHdr[i].encLen)
                         : g_streamLen[i];
        g_streamState[i] = 0;
        i = (i + 1) % STREAM_BUFS;
        blocks++;

        /* every 8 blocks: switch LZ4 off only if packing itself is too slow,
           i.e. LZ4 runs at less than 3x the WiFi rate. (Waiting for the reader
           alone is no reason: in padding areas the SD card is the limit, and
           LZ4 does not run there at all.) */
        if (compress && g_streamCompress && blocks % 8 == 0)
        {
            u64 now = osGetTime();
            u64 ms = now - t0;
            double wifiBps = ms ? wire * 1000.0 / ms : 0;
            double lz4Bps = g_statPackTicks ? g_statPackBytes / (g_statPackTicks / (double)SYSCLOCK_ARM11) : 1e12;
            if (wifiBps > 0 && g_statPackBytes > 4 * STREAM_CHUNK && lz4Bps < 3 * wifiBps) g_streamCompress = false;
        }
        u64 secs1000 = osGetTime() - t0;
        if (secs1000 > 0 && blocks % 4 == 0)
        {
            GLOCK();
            const bool de = g_lang == LANG_DE;
            snprintf(g_xferInfo, sizeof(g_xferInfo), "%s %lu KB/s, %s %lu KB/s, LZ4 %s", T(S_XFER_WIFI),
                     (unsigned long)(wire / secs1000), T(S_XFER_DATA), (unsigned long)(sent / secs1000),
                     !compress ? "-" : g_streamCompress ? (de ? "an" : "on") : (de ? "aus" : "off"));
            /* where the time goes: waiting for the reader / for the WiFi buffer,
               and how fast the SD card and LZ4 are on their own (MB/s) */
            u64 el = svcGetSystemTick() - tick0;
            unsigned wPct = el ? (unsigned)(waitTotal * 100 / el) : 0;
            unsigned fPct = secs1000 ? (unsigned)(g_statSendSleeps * g_sendSleepUs / 10 / secs1000) : 0;
            double sd = g_statReadTicks ? g_statReadBytes / (g_statReadTicks / (double)SYSCLOCK_ARM11) / 1048576.0 : 0;
            double lz = g_statPackTicks ? g_statPackBytes / (g_statPackTicks / (double)SYSCLOCK_ARM11) / 1048576.0 : 0;
            snprintf(g_xferInfo2, sizeof(g_xferInfo2), "%s %s %u%% %s %u%%  SD %.1f LZ4 %.1f", T(S_XFER_WAIT),
                     de ? "Leser" : "reader", wPct > 100 ? 100 : wPct, T(S_XFER_WIFI), fPct > 100 ? 100 : fPct, sd, lz);
            GUNLOCK();
        }
    }
    g_streamStop = true;
    if (blocking) setBlocking(fd, false);
    g_bulkActive = false;
    threadJoin(rd, U64_MAX);
    threadFree(rd);
    fclose(f);
    GLOCK();
    g_xferInfo[0] = g_xferInfo2[0] = 0;   /* (its figures are of no use any more) */
    GUNLOCK();
    /* on an error mid-stream the framing is broken: closing the connection
       (returning false) makes the PC retry from where it got to */
    return ok && sent == length;
}

/* system archives (LINK_CMD_ARC*): the path inside the archive, as UTF-16 */
static u16 g_arcPath[LINK_MAX_PATH + 2];

static bool arcPath(const uint8_t* in, size_t len)
{
    if (len >= LINK_MAX_PATH) return false;
    u8 tmp[LINK_MAX_PATH + 2];
    size_t o = 0;
    if (len == 0 || in[0] != '/') tmp[o++] = '/';
    memcpy(tmp + o, in, len);
    tmp[o + len] = 0;
    memset(g_arcPath, 0, sizeof(g_arcPath));
    ssize_t n = utf8_to_utf16(g_arcPath, tmp, LINK_MAX_PATH);
    return n > 0;
}

static Result g_arcResult;   /* why the last archive call failed (sent with the error) */
static u8* g_arcRaw;          /* LINK_ARCZ_MAX_CHUNK bytes for reading archive files */

static u8* arcRawBuffer(void)
{
    if (!g_arcRaw) g_arcRaw = (u8*)memalign(0x40, LINK_ARCZ_MAX_CHUNK);
    return g_arcRaw;
}

/* A read from an archive file. Should one big read fail, the same range is read again in
   4 KB pieces. Extdata only: a 4 KB piece the 3DS refuses with 0xD900458B (its check of the
   data fails) reads as zeros. That is a part of a file the game created with a fixed size but
   never wrote: Omega Ruby's extdata/filelist.txt is 236 KB, only its first 4 KB were ever
   written (measured 15.12.; Checkpoint's copy of it has zeros there too). The game never reads
   those parts. In a save (never zeros) such an error stays an error. */
#define FS_UNWRITTEN_BLOCK ((Result)0xD900458B)
static Result arcReadAll(Handle file, u64 pos, u8* buf, u32 want, bool extdata)
{
    u32 got = 0;
    Result r = FSFILE_Read(file, &got, pos, buf, want);
    if (R_SUCCEEDED(r) && got == want) return 0;
    u32 zeroed = 0;
    for (u32 off = 0; off < want;)
    {
        /* the 3DS's own 4 KB blocks: a piece never spans two of them */
        u32 n = 0x1000 - (u32)((pos + off) & 0xFFF);
        if (n > want - off) n = want - off;
        got = 0;
        r = FSFILE_Read(file, &got, pos + off, buf + off, n);
        if (extdata && r == FS_UNWRITTEN_BLOCK)
        {
            memset(buf + off, 0, n);
            zeroed++;
        }
        else if (R_FAILED(r) || got != n)
        {
            playCheckLog("archive read: 0x%08lX at offset %llu (%lu bytes)\n", (unsigned long)r,
                         (unsigned long long)(pos + off), (unsigned long)n);
            return R_FAILED(r) ? r : (Result)0xFFFFFFFE;
        }
        off += n;
    }
    if (zeroed)
        playCheckLog("archive read: %lu bytes at %llu - %lu never written 4 KB blocks read as zeros\n",
                     (unsigned long)want, (unsigned long long)pos, (unsigned long)zeroed);
    return 0;
}

/* size and FNV-1a 64 of the file `name` in the folder g_arcPath */
static bool hashArcFile(FS_Archive arch, const u8* name, u64* outSize, u64* outHash, bool extdata)
{
    u8* raw = arcRawBuffer();
    if (!raw) return false;
    static u16 path[LINK_MAX_PATH + 300];
    size_t n = 0;
    while (g_arcPath[n] && n < LINK_MAX_PATH) { path[n] = g_arcPath[n]; n++; }
    if (n == 0 || path[n - 1] != '/') path[n++] = '/';
    ssize_t m = utf8_to_utf16(path + n, name, 290);
    if (m <= 0) return false;
    path[n + (size_t)m] = 0;
    Handle file;
    if (R_FAILED(g_arcResult = FSUSER_OpenFile(&file, arch, fsMakePath(PATH_UTF16, path), FS_OPEN_READ, 0))) return false;
    u64 size = 0, hash = LINK_FNV64_INIT;
    bool ok = R_SUCCEEDED(g_arcResult = FSFILE_GetSize(file, &size));
    for (u64 pos = 0; ok && pos < size;)
    {
        u32 want = size - pos > LINK_ARCZ_MAX_CHUNK ? LINK_ARCZ_MAX_CHUNK : (u32)(size - pos);
        u32 got = want;
        if (R_FAILED(g_arcResult = arcReadAll(file, pos, raw, want, extdata))) { ok = false; break; }
        for (u32 i = 0; i < got; i++) hash = (hash ^ raw[i]) * LINK_FNV64_PRIME;
        pos += got;
    }
    FSFILE_Close(file);
    *outSize = size;
    *outHash = hash;
    return ok;
}

/* The archive stays open between requests: opening a save archive takes the 3DS
   a while, and copying a save asks for every file twice (hash, data). */
static bool g_arcOpen = false;
static FS_Archive g_arcHandle;
static LinkArchiveReq g_arcKey;

/* LINK_CMD_SYSROMFS: the RomFS being read stays open until it is done */
static Handle g_romfsFile;
static bool g_romfsOpen = false;
static u64 g_romfsTid = 0;

static int g_cmdSlot = 0;    /* the server slot whose command runs (under g_cmdLock) */
static int g_arcUser = -1;   /* the slot that opened the save archive */

static bool g_arcDirty = false;   /* written to since it was opened, not committed yet */
static void closeLinkArchive(void)
{
    if (g_arcDirty) g_saveWriting = false;
    g_arcDirty = false;
    if (g_arcOpen) FSUSER_CloseArchive(g_arcHandle);
    g_arcOpen = false;
    if (g_romfsOpen) FSFILE_Close(g_romfsFile);
    g_romfsOpen = false;
}

static bool openLinkArchive(const LinkArchiveReq* req, FS_Archive* arch)
{
    if (g_arcOpen && g_arcKey.archive == req->archive && g_arcKey.mediaType == req->mediaType &&
        g_arcKey.lowId == req->lowId && g_arcKey.highId == req->highId &&
        (g_arcUser == g_cmdSlot || !g_arcDirty))
    {
        /* (the emulator may have connected again: its new slot owns it. Not with an unfinished
           write of the old connection in it - the PC never goes on with one, and would read the
           mix as the save: dropped below, opened anew) */
        *arch = g_arcHandle;
        g_arcUser = g_cmdSlot;
        return true;
    }
    closeLinkArchive();
    u32 lowpath[3] = { req->mediaType, req->lowId, req->highId };
    if (req->mediaType == LINK_MEDIA_NOPATH)   /* e.g. CTR-NAND: the archive has no path */
        g_arcResult = FSUSER_OpenArchive(arch, (FS_ArchiveID)req->archive, (FS_Path){ PATH_EMPTY, 1, "" });
    else
        g_arcResult = FSUSER_OpenArchive(arch, (FS_ArchiveID)req->archive,
                                         (FS_Path){ PATH_BINARY, sizeof(lowpath), lowpath });
    if (R_FAILED(g_arcResult)) return false;
    g_arcOpen = true;
    g_arcUser = g_cmdSlot;
    g_arcHandle = *arch;
    g_arcKey = *req;
    return true;
}

/* the app ended (battery, crash) between the two steps of LINK_CMD_REPLACE: the file is only
   there as "<name>.old" - back to its name. True: it is there again */
static bool recoverOld(const char* path)
{
    char old[LINK_MAX_PATH + 16];
    struct stat st;
    snprintf(old, sizeof(old), "%s.old", path);
    if (stat(old, &st) != 0 || S_ISDIR(st.st_mode) || rename(old, path) != 0) return false;
    playCheckLog("save: %s was cut off while it was replaced - the old one is back\n", path);
    return true;
}

/* ci: which emulator this connection is (CI), -1 until its HELLO */
static bool handleCommand(int fd, const LinkHeader* h, uint8_t* payload, int* ci)
{
    char path[LINK_MAX_PATH + 8];

    switch (h->cmd)
    {
    case LINK_CMD_HELLO:
    {
        LinkHelloResp r;
        memset(&r, 0, sizeof(r));
        r.version = LINK_VERSION;
        r.udpPort = LINK_UDP_PORT;
        bool isNew = false;
        APT_CheckNew3DS(&isNew);
        r.isNew3DS = isNew ? 1 : 0;
        snprintf(r.name, sizeof(r.name), "%s", isNew ? "New 3DS" : "3DS");
        snprintf(r.lang, sizeof(r.lang), "%s", g_langCodes[g_lang]);
        r.flags = LINK_HELLO_MGBA | LINK_HELLO_GBATIME;   /* (the picture: below, once it is known who asks) */
        uint32_t ver = (h->len >= 4) ? *(uint32_t*)payload : 0;
        if (ver == LINK_VERSION && g_ownJump != 0)
        {
            /* a time jump is on here: undo it first (the PC would get saves of another day) */
            g_jumpRefused = true;
            return sendResponse(fd, h, LINK_ERR_TIMEJUMP, &r, sizeof(r));
        }
        if (ver == LINK_VERSION)
        {
            uint32_t client = (h->len >= 8) ? ((uint32_t*)payload)[1] : LINK_CLIENT_MELONDS;
            if (client != LINK_CLIENT_AZAHAR && client != LINK_CLIENT_MGBA) client = LINK_CLIENT_MELONDS;
            /* the same emulator is connected from another window or PC, and this one only comes
               back by itself: it waits (each used to replace the other, 20 times a second,
               25.12.). One that was just started still takes over */
            const uint32_t id = (h->len >= 16) ? ((uint32_t*)payload)[2] : 0;
            const bool polite = h->len >= 16 && (((uint32_t*)payload)[3] & LINK_HELLOREQ_POLITE);
            bool busy = false;
            LightLock_Lock(&g_slotLock);
            for (int o = 0; o < SERVER_SLOTS && polite && id; o++)
                busy |= o != t_connSlot && g_slotCi[o] == CI(client) && g_slotFd[o] >= 0 &&
                        g_slotGen[o] == g_sockGen && g_slotId[o] != id;   /* (0: an older version) */
            if (!busy)
            {
                /* (with the slot, under the lock: the end of its old connection looks whether it
                   is here again, and two that ask at once do not both get in) */
                if (t_connSlot >= 0)
                {
                    g_slotId[t_connSlot] = id;
                    g_slotCi[t_connSlot] = CI(client);
                }
                g_connected[CI(client)] = true;
            }
            LightLock_Unlock(&g_slotLock);
            if (busy) return sendResponse(fd, h, LINK_ERR_BUSY, &r, sizeof(r));
            *ci = CI(client);
            if (!videoWantedBy(*ci)) r.flags |= LINK_HELLO_VIDEO_OFF;
            /* a game picked here that this emulator had fetched long ago: it knows nothing of it
               any more (started anew) - no waiting for it. (Within the first 30 s it may just
               have connected again while it gets the game: that one still starts) */
            GLOCK();
            if (!(g_haveEvent & (1u << *ci)) && osGetTime() - g_launchAt > 30000)
            {
                if (client == g_client) g_launchPending = false;
                else g_saved[*ci].pending = false;
            }
            GUNLOCK();
            if (g_wakeAt && !g_wakeGreetAt) g_wakeGreetCi = *ci;
            wakeStamp(&g_wakeGreetAt);   /* (before g_connectGen: the main loop reports on it) */
            g_connectGen++;
            g_playingTid[*ci] = 0;   /* told anew by this connection */
            /* it becomes the active one if that one is not connected (or it is it anyway),
               or if a game picked for it waits */
            bool backFromSleep = g_sleepKeep && client == g_sleepClient;
            if (backFromSleep)
            {
                g_sleepKeep = false;
                g_sleepRestore = true;
            }
            if (client == g_client || backFromSleep || !g_connected[CI(g_client)] || (g_haveEvent & (1u << *ci)))
            {
                if (client == g_client)
                {
                    g_h264Reset = true;   /* a new emulator session: its frame numbers start anew */
                    g_rxReset = g_tpRestart = g_rxNewest = true;
                    setVideoGeometry(client);
                    g_lastVideoTime = 0;
                    videoNewEpoch();
                    g_tcpConnected = true;
                }
                else switchActive(client);
            }
        }
        return sendResponse(fd, h, ver == LINK_VERSION ? LINK_OK : LINK_ERR_VERSION, &r, sizeof(r));
    }

    case LINK_CMD_PING:
        return sendResponse(fd, h, LINK_OK, NULL, 0);

    case LINK_CMD_STATUSTEXT:
    {
        char txt[128];
        size_t n = h->len < sizeof(txt) - 1 ? h->len : sizeof(txt) - 1;
        memcpy(txt, payload, n);
        txt[n] = '\0';
        if (*ci == CI(g_client)) setStatusText(txt);   /* the line belongs to the active one */
        return sendResponse(fd, h, LINK_OK, NULL, 0);
    }

    case LINK_CMD_STAT:
    {
        if (!makeSdPath(path, sizeof(path), (const char*)payload, h->len))
            return sendResponse(fd, h, LINK_ERR_DENIED, NULL, 0);
        struct stat st;
        if (stat(path, &st) != 0 &&
            !((errno == ENOENT) && recoverOld(path) && stat(path, &st) == 0))   /* only "not there" counts as absent: an SD error must not look like "no save" */
            return sendResponse(fd, h, (errno == ENOENT || errno == ENOTDIR) ? LINK_ERR_NOTFOUND : LINK_ERR_IO, NULL, 0);
        LinkStatResp r;
        memset(&r, 0, sizeof(r));
        r.size = (uint64_t)st.st_size;
        r.isDir = S_ISDIR(st.st_mode) ? 1 : 0;
        return sendResponse(fd, h, LINK_OK, &r, sizeof(r));
    }

    case LINK_CMD_READ:
    {
        if (h->len <= sizeof(LinkReadReq))
            return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        LinkReadReq req;
        memcpy(&req, payload, sizeof(req));
        if (req.length > LINK_MAX_PAYLOAD)
            return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        if (!makeSdPath(path, sizeof(path), (const char*)payload + sizeof(req), h->len - sizeof(req)))
            return sendResponse(fd, h, LINK_ERR_DENIED, NULL, 0);
        FILE* f = fopen(path, "rb");
        if (!f) return sendResponse(fd, h, LINK_ERR_NOTFOUND, NULL, 0);
        size_t got = 0;
        if (fseeko(f, (off_t)req.offset, SEEK_SET) == 0)
            got = fread(g_outbuf, 1, req.length, f);
        fclose(f);
        return sendResponse(fd, h, LINK_OK, g_outbuf, (uint32_t)got);
    }

    case LINK_CMD_WRITE:
    {
        if (h->len < sizeof(LinkWriteReq))
            return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        LinkWriteReq req;
        memcpy(&req, payload, sizeof(req));
        if (sizeof(req) + req.pathLen > h->len)
            return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        if (!makeSdPath(path, sizeof(path), (const char*)payload + sizeof(req), req.pathLen))
            return sendResponse(fd, h, LINK_ERR_DENIED, NULL, 0);
        if (sdWriteProtected(path)) return sendResponse(fd, h, LINK_ERR_DENIED, NULL, 0);
        const uint8_t* data = payload + sizeof(req) + req.pathLen;
        size_t dataLen = h->len - sizeof(req) - req.pathLen;
        {
            /* melonDS writes saves into "<save>.tmp" and then swaps it in */
            size_t pl = strlen(path);
            if (pl > 4 && strcmp(path + pl - 4, ".tmp") == 0) { g_saveWriting = true; g_saveWriteTime = osGetTime(); }
        }
        /* the data sits right behind the path, at an odd address: the 3DS file
           system writes such buffers very slowly (512 KB took 10-18 s, the same
           from an aligned buffer ~0.2 s). Copy it to an aligned buffer first. */
        static u8* aligned = NULL;
        if (!aligned) aligned = (u8*)memalign(0x1000, LINK_MAX_PAYLOAD + LINK_MAX_PATH + 64);
        if (aligned && dataLen <= LINK_MAX_PAYLOAD + LINK_MAX_PATH + 64)
        {
            memcpy(aligned, data, dataLen);
            data = aligned;
        }

        u64 w0 = svcGetSystemTick();
        FILE* f = fopen(path, "r+b");
        /* (only its first part makes a file: a later one alone would leave a hole before it) */
        if (!f && (req.flags & LINK_WRITE_CREATE) && req.offset == 0)
        {
            mkdirParents(path);
            f = fopen(path, "w+b");
        }
        if (!f) return sendResponse(fd, h, LINK_ERR_NOTFOUND, NULL, 0);
        /* no stdio buffer: otherwise the data goes to the SD card in ~1 KB
           pieces, each committed on its own (512 KB took ~10 s) */
        setvbuf(f, NULL, _IONBF, 0);
        bool ok = fseeko(f, (off_t)req.offset, SEEK_SET) == 0 &&
                  fwrite(data, 1, dataLen, f) == dataLen;
        ok = (fflush(f) == 0) && ok;
        ok = (fclose(f) == 0) && ok;
        g_upSdTicks += svcGetSystemTick() - w0;
        return sendResponse(fd, h, ok ? LINK_OK : LINK_ERR_IO, NULL, 0);
    }

    case LINK_CMD_SETSIZE:
    {
        if (h->len <= sizeof(LinkSetSizeReq))
            return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        LinkSetSizeReq req;
        memcpy(&req, payload, sizeof(req));
        if (!makeSdPath(path, sizeof(path), (const char*)payload + sizeof(req), h->len - sizeof(req)) ||
            sdWriteProtected(path))
            return sendResponse(fd, h, LINK_ERR_DENIED, NULL, 0);
        bool ok = truncate(path, (off_t)req.size) == 0;
        return sendResponse(fd, h, ok ? LINK_OK : LINK_ERR_IO, NULL, 0);
    }

    case LINK_CMD_LISTDIR:
    {
        if (!makeSdPath(path, sizeof(path), (const char*)payload, h->len))
            return sendResponse(fd, h, LINK_ERR_DENIED, NULL, 0);
        DIR* d = opendir(path);
        if (!d) return sendResponse(fd, h, LINK_ERR_NOTFOUND, NULL, 0);
        uint32_t used = 0;
        struct dirent* e;
        while ((e = readdir(d)) != NULL)
        {
            size_t nameLen = strlen(e->d_name);
            if (nameLen == 0 || nameLen > 255) continue;
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            if (used + sizeof(LinkDirEntry) + nameLen > LINK_MAX_PAYLOAD) break;

            LinkDirEntry de;
            memset(&de, 0, sizeof(de));
            de.isDir = (e->d_type == DT_DIR) ? 1 : 0;
            de.nameLen = (uint8_t)nameLen;
            if (!de.isDir)
            {
                char full[LINK_MAX_PATH * 2 + 16];
                snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
                struct stat st;
                if (stat(full, &st) == 0) de.size = (uint64_t)st.st_size;
            }
            memcpy(g_outbuf + used, &de, sizeof(de));
            memcpy(g_outbuf + used + sizeof(de), e->d_name, nameLen);
            used += sizeof(de) + nameLen;
        }
        closedir(d);
        return sendResponse(fd, h, LINK_OK, g_outbuf, used);
    }

    case LINK_CMD_POLLEVENT:
    {
        /* runs without the command lock (see serverThread): its own buffer */
        static u8 evbuf[NCLIENTS][sizeof(LinkEvent) + 2 * LINK_MAX_PATH];
        if (*ci < 0) return sendResponse(fd, h, LINK_ERR_NOTFOUND, NULL, 0);
        u8* out = evbuf[*ci];
        const u8 me = (u8)(1u << *ci);
        GLOCK();
        bool have = (g_haveEvent & me) != 0;
        uint32_t used = 0;
        if (have)
        {
            memcpy(out, &g_event, sizeof(g_event));
            used = sizeof(g_event);
            memcpy(out + used, g_eventRom, g_event.romPathLen);
            used += g_event.romPathLen;
            memcpy(out + used, g_eventSave, g_event.savePathLen);
            used += g_event.savePathLen;
            g_haveEvent = 0;
        }
        else if ((g_haveAnswer | g_haveShot | g_haveLangEvent | g_haveStopEv | g_haveResumeEv | g_haveVideoEv |
                  g_haveBakReqEv | g_haveRestoreEv | g_haveLibReqEv) & me)
        {
            LinkEvent ev;
            memset(&ev, 0, sizeof(ev));
            const char* text = NULL;
            if (g_haveAnswer & me)
            {
                ev.type = LINK_EVENT_ANSWER;
                ev.romSize = g_answerId;
                ev.reserved = g_answerChoice;
                g_haveAnswer &= ~me;
            }
            else if (g_haveStopEv & me) { ev.type = LINK_EVENT_STOPGAME; g_haveStopEv &= ~me; }
            else if (g_haveShot & me) { ev.type = LINK_EVENT_SCREENSHOT; ev.reserved = (u32)g_shotMode; g_haveShot &= ~me; }
            else if (g_haveVideoEv & me)
            {
                ev.type = LINK_EVENT_VIDEO;
                ev.reserved = videoWantedBy(*ci) ? 1 : 0;
                g_haveVideoEv &= ~me;
            }
            else if (g_haveResumeEv & me) { ev.type = LINK_EVENT_RESUME; g_haveResumeEv &= ~me; }
            else if (g_haveLibReqEv & me) { ev.type = LINK_EVENT_LIBRARY; g_haveLibReqEv &= ~me; }
            else if ((g_haveBakReqEv | g_haveRestoreEv) & me)
            {
                if (g_haveRestoreEv & me)
                {
                    ev.type = LINK_EVENT_RESTORE;
                    ev.reserved = (u32)g_restoreIdx;
                    ev.romSize = g_bakToken;
                    g_haveRestoreEv &= ~me;
                }
                else { ev.type = LINK_EVENT_BACKUPS; g_haveBakReqEv &= ~me; }
                text = g_bakRom;
                ev.romPathLen = (uint16_t)strlen(text);
            }
            else
            {
                ev.type = LINK_EVENT_LANGUAGE;
                text = g_langCodes[g_lang];
                ev.romPathLen = (uint16_t)strlen(text);
                g_haveLangEvent &= ~me;
            }
            memcpy(out, &ev, sizeof(ev));
            used = sizeof(ev);
            if (text)
            {
                memcpy(out + used, text, ev.romPathLen);
                used += ev.romPathLen;
            }
            have = true;
        }
        GUNLOCK();
        if (!have) return sendResponse(fd, h, LINK_ERR_NOTFOUND, NULL, 0);
        return sendResponse(fd, h, LINK_OK, out, used);
    }

    case LINK_CMD_ASK:
    {
        if (h->len < 4) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        u32 id;
        memcpy(&id, payload, 4);
        if (h->len == 4)
        {
            /* take it away (melonDS decided otherwise / gave up) */
            if (g_askActive && g_askId == id) g_askActive = false;
            return sendResponse(fd, h, LINK_OK, NULL, 0);
        }
        /* split into lines; the last two are the labels for A and B */
        static char text[1024];
        size_t n = h->len - 4 < sizeof(text) - 1 ? h->len - 4 : sizeof(text) - 1;
        memcpy(text, payload + 4, n);
        text[n] = 0;
        char* lines[ASK_LINES + 2];
        int count = 0;
        for (char* q = text; count < ASK_LINES + 2; )
        {
            lines[count++] = q;
            char* nl = strchr(q, '\n');
            if (!nl) break;
            *nl = 0;
            q = nl + 1;
        }
        if (count < 3) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        GLOCK();
        g_askLineCount = 0;
        for (int i = 0; i < count - 2 && g_askLineCount < ASK_LINES; i++)
        {
            /* wrap at 48 columns */
            char conv[256];
            utf8ToCp437(conv, sizeof(conv), lines[i]);
            size_t len = strlen(conv), pos = 0;
            do
            {
                size_t take = len - pos > 48 ? 48 : len - pos;
                if (take == 48)
                    for (size_t b = 48; b > 20; b--) if (conv[pos + b] == ' ') { take = b; break; }
                snprintf(g_askLines[g_askLineCount++], sizeof(g_askLines[0]), "%.*s", (int)take, conv + pos);
                pos += take;
                while (conv[pos] == ' ') pos++;
            } while (pos < len && g_askLineCount < ASK_LINES);
        }
        utf8ToCp437(g_askA, sizeof(g_askA), lines[count - 2]);
        utf8ToCp437(g_askB, sizeof(g_askB), lines[count - 1]);
        g_askId = id;
        g_askClient = *ci < 0 ? CI(g_client) : *ci;
        g_askActive = true;
        GUNLOCK();
        return sendResponse(fd, h, LINK_OK, NULL, 0);
    }

    case LINK_CMD_OPTIONS:
    {
        if (h->len < 4) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        u32 opts;
        memcpy(&opts, payload, 4);
        /* each emulator says its own; the active one counts (the main thread applies it) */
        int c = *ci < 0 ? CI(g_client) : *ci;
        g_keepAwakeOf[c] = (opts & LINK_OPT_KEEP_AWAKE) != 0;
        if (CLIENT_OF(c) == g_client) g_keepAwake = g_keepAwakeOf[c];
        if (h->len >= 4 + sizeof(LinkOptionsExt))
        {
            /* newer emulators: their time jump (shown) and the PC's local time */
            LinkOptionsExt ext;
            memcpy(&ext, payload + 4, sizeof(ext));
            g_emuJump[c] = ext.timeJump;
            g_pcLocalMs = ext.pcLocalMs;
            g_pcLocalAt = osGetTime();
        }
        return sendResponse(fd, h, LINK_OK, NULL, 0);
    }

    case LINK_CMD_BACKUPLIST:
    {
        if (h->len < 4) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        static char text[4096];
        u32 token;
        memcpy(&token, payload, 4);
        size_t n = h->len - 4 < sizeof(text) - 1 ? h->len - 4 : sizeof(text) - 1;
        memcpy(text, payload + 4, n);
        text[n] = 0;
        char* nl = strchr(text, '\n');
        if (nl) *nl = 0;
        GLOCK();
        if (g_bakWaiting && strcmp(text, g_bakRom) == 0)
        {
            g_bakToken = token;
            g_bakCount = 0;
            for (char* q = nl ? nl + 1 : NULL; q && *q && g_bakCount < BAK_MAX; )
            {
                char* e = strchr(q, '\n');
                if (e) *e = 0;
                utf8ToCp437(g_bakLines[g_bakCount], sizeof(g_bakLines[0]), q);
                g_bakCount++;
                q = e ? e + 1 : NULL;
            }
            g_bakCursor = 0;
            g_bakWaiting = false;
        }
        GUNLOCK();
        return sendResponse(fd, h, LINK_OK, NULL, 0);
    }

    case LINK_CMD_SESSION:
    {
        if (h->len < 1) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        u8 flags = payload[0];
        char name[128];
        size_t n = h->len - 1 < sizeof(name) - 1 ? h->len - 1 : sizeof(name) - 1;
        memcpy(name, payload + 1, n);
        name[n] = 0;
        if (*ci >= 0 && *ci != CI(g_client))
        {
            /* the other emulator: a game started there while the active one runs none (or is
               not connected) - it becomes the active one; otherwise only noted */
            bool take = name[0] && (!g_gameStarted || !g_tcpConnected);
            if (!take)
            {
                GLOCK();
                SavedGame* sg = &g_saved[*ci];
                if (flags & LINK_SESSION_LAUNCH_DONE) sg->pending = false;
                sg->started = name[0] != 0;
                if (name[0]) sg->pending = false;
                snprintf(sg->game, sizeof(sg->game), "%s", name);
                GUNLOCK();
                return sendResponse(fd, h, LINK_OK, NULL, 0);
            }
            switchActive(CLIENT_OF(*ci));
        }
        GLOCK();
        const bool wasPending = g_launchPending;
        /* the game picked here runs (or did not start): what comes from now on is its
           picture - until here it was the game before, still running in the emulator. The new
           session first, then the wait ends: the main loop, seeing it ended, sees the new
           session too (else the old game's picture for a moment) */
        if (wasPending && ((flags & LINK_SESSION_LAUNCH_DONE) || name[0]))
        {
            videoNewEpoch();
            __sync_synchronize();
        }
        if (flags & LINK_SESSION_LAUNCH_DONE) g_launchPending = false;
        if (name[0])
        {
            /* the game runs: "Starting game - waiting..." is over */
            if (strcmp(g_statusText, startingText(false)) == 0 || strcmp(g_statusText, startingText(true)) == 0 ||
                strcmp(g_statusText, startingTextOf(2)) == 0)
                g_statusText[0] = 0;
            bool same = g_gameStarted && strcmp(g_currentGame, name) == 0;
            g_launchPending = false;
            snprintf(g_currentGame, sizeof(g_currentGame), "%s", name);
            if (same) g_sessionSame = true;
            else { g_gameStarted = true; g_sessionNew = true; videoNewEpoch(); }   /* another game */
        }
        else if (g_gameStarted && !g_launchPending)
        {
            /* the game in melonDS (or Azahar) was ended */
            g_gameStarted = false;
            g_currentGame[0] = 0;
            g_sessionEnded = true;
            g_lastVideoTime = 0;   /* its last picture is not shown again */
            videoNewEpoch();       /* (neither when the next game starts) */
        }
        GUNLOCK();
        return sendResponse(fd, h, LINK_OK, NULL, 0);
    }

    case LINK_CMD_READSTREAM:
    case LINK_CMD_READSTREAMZ:
    case LINK_CMD_READSTREAMZS:
    {
        if (h->len <= sizeof(LinkStreamReq)) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        LinkStreamReq req;
        memcpy(&req, payload, sizeof(req));
        if (!makeSdPath(path, sizeof(path), (const char*)payload + sizeof(req), h->len - sizeof(req)))
            return sendResponse(fd, h, LINK_ERR_DENIED, NULL, 0);
        return streamFile(fd, h, path, req.offset, req.length, h->cmd != LINK_CMD_READSTREAM,
                          h->cmd == LINK_CMD_READSTREAMZS);
    }

    case LINK_CMD_SPEEDTEST:
    {
        /* pure network test: data straight from RAM, with the given settings */
        LinkTuning t;
        memset(&t, 0, sizeof(t));
        memcpy(&t, payload, h->len < sizeof(t) ? h->len : sizeof(t));
        u32 mb = t.megabytes;
        if (mb == 0 || mb > 256) mb = 16;
        static u8* junk = NULL;
        if (!junk)
        {
            junk = (u8*)memalign(0x1000, 0x40000);
            if (!junk) return sendResponse(fd, h, LINK_ERR_IO, NULL, 0);
            u32 x = 0x12345678;
            for (int k = 0; k < 0x40000; k++) { x = x * 1664525u + 1013904223u; junk[k] = (u8)(x >> 24); }
        }
        u32 oldPiece = g_sendPiece, oldSleep = g_sendSleepUs, oldBuf = g_sendBuf;
        if (t.piece) g_sendPiece = t.piece > 0x40000 ? 0x40000 : t.piece;
        if (t.sleepUs) g_sendSleepUs = t.sleepUs;
        if (t.sndbuf) connSetInt(fd, SOL_SOCKET, SO_SNDBUF, (int)t.sndbuf);
        bool blocking = (t.flags & LINK_TUNE_SET) ? (t.flags & LINK_TUNE_BLOCKING) != 0 : g_sendBlocking;

        u64 total = (u64)mb * 1024 * 1024;
        bool okSend = sendResponse(fd, h, LINK_OK, &total, sizeof(total));
        g_statSendSleeps = 0;
        g_bulkActive = true;
        if (blocking) setBlocking(fd, true);
        u64 t0 = osGetTime();
        for (u64 sent = 0; sent < total && okSend && g_running; sent += 0x40000)
        {
            if (blocking && g_quitting) { setBlocking(fd, false); blocking = false; }
            okSend = sendAll(fd, junk, 0x40000);
        }
        u64 ms = osGetTime() - t0;
        if (blocking) setBlocking(fd, false);
        g_bulkActive = false;

        g_sendPiece = oldPiece;
        g_sendSleepUs = oldSleep;
        if (t.sndbuf) connSetInt(fd, SOL_SOCKET, SO_SNDBUF, (int)oldBuf);
        if (!okSend) return false;

        GLOCK();
        snprintf(g_xferInfo, sizeof(g_xferInfo), "Speedtest: %lu KB/s (%luK/%luK%s)",
                 ms ? (unsigned long)(total / ms) : 0, (unsigned long)((t.sndbuf ? t.sndbuf : oldBuf) / 1024),
                 (unsigned long)((t.piece ? t.piece : oldPiece) / 1024), blocking ? g_lang == LANG_DE ? ", blockierend" : ", blocking" : "");
        snprintf(g_xferInfo2, sizeof(g_xferInfo2), g_lang == LANG_DE ? "Wartet: WLAN-Puffer voll %lu%%" : "Waiting: WiFi buffer full %lu%%",
                 ms ? (unsigned long)(g_statSendSleeps * g_sendSleepUs / 10 / ms) : 0);
        GUNLOCK();
        return true;
    }

    case LINK_CMD_GETTIME:
    {
        /* the clock the games see, so the emulator can run on the same time */
        /* plus the user time offset (config block 0x30001: shown time minus the RTC).
           Games keep the raw RTC (shown time minus this offset) in their saves to spot a
           changed clock, so the emulator needs the same offset or the save "jumps". */
        /* then, for finding out what the clock values mean (LINK_TIME_UNKNOWN where not
           readable): the raw RTC from the MCU registers, the RTC as the system (PTM)
           reads it, and config block 0x30002 */
        u64 t[6] = { osGetTime(), LINK_TIME_UNKNOWN, LINK_TIME_UNKNOWN, LINK_TIME_UNKNOWN, LINK_TIME_UNKNOWN,
                     (u64)g_ownJump };
        SVC_BEGIN();
        if (g_svcCfg)
        {
            u64 v = 0;
            if (R_SUCCEEDED(CFGU_GetConfigInfoBlk2(8, 0x00030001, &v))) t[1] = v;
            if (R_SUCCEEDED(CFG_GetConfigInfoBlk8(8, 0x00030002, &v))) t[4] = v;
        }
        SVC_END();
        if (!readRawRtc(&t[2])) t[2] = LINK_TIME_UNKNOWN;
        SVC_BEGIN();
        if (g_svcPtmSysm)
        {
            s64 y2k = 0;
            if (R_SUCCEEDED(PTMSYSM_GetRtcTime(&y2k))) t[3] = (u64)(y2k + 3155673600000LL);   /* 1900 -> 2000 */
        }
        SVC_END();
        size_t n = sizeof(t);
        return sendResponse(fd, h, LINK_OK, t, n);
    }

    case LINK_CMD_CFGBLOCK:
    {
        /* a block of the system settings, for the emulator's own settings (13.12.: "take
           from the 3DS > system data"): only user name, birthday, language, country */
        if (h->len < 8) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        u32 blk = ((u32*)payload)[0], size = ((u32*)payload)[1];
        bool allowed = (blk == 0x000A0000u && size == 0x1C) || (blk == 0x000A0001u && size == 2) ||
                       (blk == 0x000A0002u && size == 1) || (blk == 0x000B0000u && size == 4);
        if (!allowed) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        u8 data[0x1C];
        Result r = -1;
        SVC_BEGIN();
        if (g_svcCfg)
        {
            r = CFG_GetConfigInfoBlk8(size, blk, data);
            if (R_FAILED(r)) r = CFGU_GetConfigInfoBlk2(size, blk, data);
        }
        SVC_END();
        if (R_FAILED(r))
        {
            playCheckLog("settings: block %08lX not readable (%08lX)\n", (unsigned long)blk, (unsigned long)r);
            return sendResponse(fd, h, LINK_ERR_IO, NULL, 0);
        }
        return sendResponse(fd, h, LINK_OK, data, size);
    }

    case LINK_CMD_TITLEVER:
    {
        /* the installed version of a title (the PC compares a game's update with its own) */
        if (h->len < 8) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        u64 tid;
        memcpy(&tid, payload, 8);
        AM_TitleEntry e;
        memset(&e, 0, sizeof(e));
        Result r = -1;
        SVC_BEGIN();
        if (g_svcAm) r = AM_GetTitleInfo(MEDIATYPE_SD, 1, &tid, &e);
        SVC_END();
        if (R_FAILED(r)) return sendResponse(fd, h, LINK_ERR_NOTFOUND, NULL, 0);
        u16 ver = e.version;
        return sendResponse(fd, h, LINK_OK, &ver, 2);
    }

    case LINK_CMD_ARCREAD:
    {
        /* a part of a file in a system archive (Mii database, saves, extdata) */
        LinkArchiveReq req;
        FS_Archive arch;
        if (h->len <= sizeof(req) || !arcPath(payload + sizeof(req), h->len - sizeof(req)))
            return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        memcpy(&req, payload, sizeof(req));
        if (!openLinkArchive(&req, &arch))   /* archive not accessible */
            return sendResponse(fd, h, LINK_ERR_DENIED, &g_arcResult, sizeof(g_arcResult));
        Handle file;
        uint16_t st = LINK_OK;
        u32 got = 0;
        if (R_FAILED(g_arcResult = FSUSER_OpenFile(&file, arch, fsMakePath(PATH_UTF16, g_arcPath), FS_OPEN_READ, 0)))
            st = LINK_ERR_NOTFOUND;
        else
        {
            /* answer: u32 size of the whole file, then the part asked for */
            u64 size = 0;
            u32 want = req.length < LINK_MAX_PAYLOAD - 4 ? req.length : LINK_MAX_PAYLOAD - 4;
            if (R_FAILED(FSFILE_GetSize(file, &size)) || size > 0xFFFFFFFFull)
                st = LINK_ERR_IO;
            else
            {
                if ((u64)req.offset >= size) want = 0;
                else if (req.offset + (u64)want > size) want = (u32)(size - req.offset);
                u32 total = (u32)size;
                memcpy(g_outbuf, &total, 4);
                if (want && (R_FAILED(FSFILE_Read(file, &got, req.offset, g_outbuf + 4, want)) || got != want))
                    st = LINK_ERR_IO;
            }
            FSFILE_Close(file);
        }
        (void)arch;   /* stays open for the next request */
        if (st == LINK_ERR_NOTFOUND) return sendResponse(fd, h, st, &g_arcResult, sizeof(g_arcResult));
        return sendResponse(fd, h, st, g_outbuf, st == LINK_OK ? got + 4 : 0);
    }

    case LINK_CMD_ARCREADZ:
    case LINK_CMD_ARCHASH:
    {
        /* a part of a file, compressed (saves are often mostly empty), or its hash */
        u8* raw = arcRawBuffer();
        LinkArchiveReq req;
        FS_Archive arch;
        if (!raw) return sendResponse(fd, h, LINK_ERR_IO, NULL, 0);
        if (h->len <= sizeof(req) || !arcPath(payload + sizeof(req), h->len - sizeof(req)))
            return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        memcpy(&req, payload, sizeof(req));
        if (!openLinkArchive(&req, &arch))
            return sendResponse(fd, h, LINK_ERR_DENIED, &g_arcResult, sizeof(g_arcResult));
        Handle file;
        if (R_FAILED(g_arcResult = FSUSER_OpenFile(&file, arch, fsMakePath(PATH_UTF16, g_arcPath), FS_OPEN_READ, 0)))
        {
            (void)arch;   /* stays open for the next request */
            return sendResponse(fd, h, LINK_ERR_NOTFOUND, &g_arcResult, sizeof(g_arcResult));
        }
        uint16_t st = LINK_OK;
        u32 outLen = 0;
        u64 size = 0;
        if (R_FAILED(FSFILE_GetSize(file, &size)) || size > 0xFFFFFFFFull) st = LINK_ERR_IO;
        else if (h->cmd == LINK_CMD_ARCHASH)
        {
            u64 hash = LINK_FNV64_INIT;
            for (u64 pos = 0; pos < size && st == LINK_OK;)
            {
                u32 want = size - pos > LINK_ARCZ_MAX_CHUNK ? LINK_ARCZ_MAX_CHUNK : (u32)(size - pos);
                u32 got = want;
                if (R_FAILED(g_arcResult = arcReadAll(file, pos, raw, want, req.archive == LINK_ARCHIVE_EXTDATA))) { st = LINK_ERR_IO; break; }
                for (u32 i = 0; i < got; i++) hash = (hash ^ raw[i]) * LINK_FNV64_PRIME;
                pos += got;
            }
            memcpy(g_outbuf, &size, 8);
            memcpy(g_outbuf + 8, &hash, 8);
            outLen = 16;
        }
        else
        {
            u32 want = req.length < LINK_ARCZ_MAX_CHUNK ? req.length : LINK_ARCZ_MAX_CHUNK;
            if ((u64)req.offset >= size) want = 0;
            else if (req.offset + (u64)want > size) want = (u32)(size - req.offset);
            if (want && R_FAILED(g_arcResult = arcReadAll(file, req.offset, raw, want, req.archive == LINK_ARCHIVE_EXTDATA))) st = LINK_ERR_IO;
            else
            {
                LinkArcChunk c;
                memset(&c, 0, sizeof(c));
                c.totalSize = (u32)size;
                c.rawLen = want;
                c.mode = LINK_BLOCK_RAW;
                int enc = want ? LZ4_compress_fast_extState(&g_lz4State, (const char*)raw,
                                                            (char*)g_outbuf + sizeof(c), (int)want,
                                                            (int)(LINK_MAX_PAYLOAD - sizeof(c)), 1) : 0;
                if (enc > 0 && (u32)enc < want) { c.mode = LINK_BLOCK_LZ4; outLen = sizeof(c) + (u32)enc; }
                else { memcpy(g_outbuf + sizeof(c), raw, want); outLen = sizeof(c) + want; }
                memcpy(g_outbuf, &c, sizeof(c));
            }
        }
        FSFILE_Close(file);
        (void)arch;   /* stays open for the next request */
        return sendResponse(fd, h, st, g_outbuf, st == LINK_OK ? outLen : 0);
    }

    case LINK_CMD_ARCWRITE:
    {
        /* a part of a file in a save / extdata (the emulator writes a save back) */
        LinkArcWriteReq req;
        FS_Archive arch;
        if (h->len < sizeof(req)) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        memcpy(&req, payload, sizeof(req));
        if (req.archive.archive != LINK_ARCHIVE_USER_SAVEDATA && req.archive.archive != LINK_ARCHIVE_EXTDATA)
            return sendResponse(fd, h, LINK_ERR_DENIED, NULL, 0);   /* saves only */
        if (req.archive.length > LINK_MAX_PAYLOAD ||
            (u64)h->len != (u64)sizeof(req) + req.pathLen + req.archive.length ||
            (u64)req.archive.offset + req.archive.length > req.fileSize ||
            !arcPath(payload + sizeof(req), req.pathLen))
            return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        if (!openLinkArchive(&req.archive, &arch))
            return sendResponse(fd, h, LINK_ERR_DENIED, &g_arcResult, sizeof(g_arcResult));
        g_saveWriting = true;   /* (quitting and moving the clock wait for the commit) */
        g_saveWriteTime = osGetTime();
        FS_Path fp = fsMakePath(PATH_UTF16, g_arcPath);
        if (req.flags & LINK_AW_CREATE)
        {
            FSUSER_DeleteFile(arch, fp);   /* not there is fine */
            if (R_FAILED(g_arcResult = FSUSER_CreateFile(arch, fp, 0, req.fileSize)))
                return sendResponse(fd, h, LINK_ERR_IO, &g_arcResult, sizeof(g_arcResult));
        }
        Handle file;
        if (R_FAILED(g_arcResult = FSUSER_OpenFile(&file, arch, fp, FS_OPEN_WRITE, 0)))
            return sendResponse(fd, h, LINK_ERR_NOTFOUND, &g_arcResult, sizeof(g_arcResult));
        u32 written = 0;
        uint16_t st = LINK_OK;
        if (req.archive.length &&
            (R_FAILED(g_arcResult = FSFILE_Write(file, &written, req.archive.offset,
                                                 payload + sizeof(req) + req.pathLen,
                                                 req.archive.length, 0)) ||
             written != req.archive.length))
            st = LINK_ERR_IO;
        FSFILE_Close(file);
        g_arcDirty = true;
        return sendResponse(fd, h, st, st == LINK_OK ? NULL : &g_arcResult, st == LINK_OK ? 0 : sizeof(g_arcResult));
    }

    case LINK_CMD_ARCDELETE:
    case LINK_CMD_ARCMKDIR:
    case LINK_CMD_ARCCOMMIT:
    {
        LinkArchiveReq req;
        FS_Archive arch;
        if (h->len < sizeof(req)) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        memcpy(&req, payload, sizeof(req));
        if (req.archive != LINK_ARCHIVE_USER_SAVEDATA && req.archive != LINK_ARCHIVE_EXTDATA)
            return sendResponse(fd, h, LINK_ERR_DENIED, NULL, 0);   /* saves only */
        if (h->cmd != LINK_CMD_ARCCOMMIT && !arcPath(payload + sizeof(req), h->len - sizeof(req)))
            return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        if (!openLinkArchive(&req, &arch))
            return sendResponse(fd, h, LINK_ERR_DENIED, &g_arcResult, sizeof(g_arcResult));
        FS_Path fp = fsMakePath(PATH_UTF16, g_arcPath);
        if (h->cmd != LINK_CMD_ARCCOMMIT) { g_arcDirty = true; g_saveWriting = true; g_saveWriteTime = osGetTime(); }
        else if (req.archive == LINK_ARCHIVE_USER_SAVEDATA && req.offset == 0 && !g_arcDirty)
        {
            /* the save was let go of in between (another archive, a new connection): what was
               written is gone - said so, not "saved" */
            closeLinkArchive();
            g_arcResult = -1;
            return sendResponse(fd, h, LINK_ERR_IO, &g_arcResult, sizeof(g_arcResult));
        }
        if (h->cmd == LINK_CMD_ARCDELETE)
            g_arcResult = req.offset ? FSUSER_DeleteDirectoryRecursively(arch, fp) : FSUSER_DeleteFile(arch, fp);
        else if (h->cmd == LINK_CMD_ARCMKDIR)
        {
            Handle d;
            if (R_SUCCEEDED(FSUSER_OpenDirectory(&d, arch, fp))) { FSDIR_Close(d); g_arcResult = 0; }
            else g_arcResult = FSUSER_CreateDirectory(arch, fp, 0);
        }
        else
        {
            /* offset 1: throw the changes away (closing without commit) */
            bool commit = req.archive == LINK_ARCHIVE_USER_SAVEDATA && req.offset == 0;
            g_arcResult = commit
                ? FSUSER_ControlArchive(arch, ARCHIVE_ACTION_COMMIT_SAVE_DATA, NULL, 0, NULL, 0) : 0;
            closeLinkArchive();   /* done with this save */
            if (commit && R_SUCCEEDED(g_arcResult) && req.mediaType == LINK_MEDIA_SD)
            {
                /* Games on the SD card keep a "secure value" of their save in the system;
                   a save written from outside does not match it, and the game calls the
                   save damaged. Deleting it (as save managers like Checkpoint do after a
                   restore) makes the game take the save as it is. */
                u8 out = 0;
                u64 secureValue = ((u64)SECUREVALUE_SLOT_SD << 32) | ((u64)((req.lowId >> 8) & 0xFFFFF) << 8);
                FSUSER_ControlSecureSave(SECURESAVE_ACTION_DELETE, &secureValue, 8, &out, 1);
            }
        }
        if (R_FAILED(g_arcResult))
            return sendResponse(fd, h, h->cmd == LINK_CMD_ARCDELETE ? LINK_ERR_NOTFOUND : LINK_ERR_IO,
                                &g_arcResult, sizeof(g_arcResult));
        return sendResponse(fd, h, LINK_OK, NULL, 0);
    }

    case LINK_CMD_SECUREDEL:
    {
        LinkArchiveReq req;
        if (h->len < sizeof(req)) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        memcpy(&req, payload, sizeof(req));
        if (req.archive != LINK_ARCHIVE_USER_SAVEDATA || req.mediaType != LINK_MEDIA_SD)
            return sendResponse(fd, h, LINK_ERR_DENIED, NULL, 0);
        u8 out = 0;
        u64 secureValue = ((u64)SECUREVALUE_SLOT_SD << 32) | ((u64)((req.lowId >> 8) & 0xFFFFF) << 8);
        g_arcResult = FSUSER_ControlSecureSave(SECURESAVE_ACTION_DELETE, &secureValue, 8, &out, 1);
        if (R_FAILED(g_arcResult)) return sendResponse(fd, h, LINK_ERR_IO, &g_arcResult, sizeof(g_arcResult));
        return sendResponse(fd, h, LINK_OK, NULL, 0);
    }

    case LINK_CMD_SYSROMFS:
    {
        /* the RomFS of a system data archive, read through the 3DS's own file system */
        u8* raw = arcRawBuffer();
        LinkRomfsReq req;
        if (!raw) return sendResponse(fd, h, LINK_ERR_IO, NULL, 0);
        if (h->len < sizeof(req)) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        memcpy(&req, payload, sizeof(req));
        /* only system data archives (shared / system data): never games or other titles */
        u32 category = (u32)(req.titleId >> 32);
        if (category != 0x0004009Bu && category != 0x000400DBu)
            return sendResponse(fd, h, LINK_ERR_DENIED, NULL, 0);
        if (g_romfsOpen && g_romfsTid != req.titleId) { FSFILE_Close(g_romfsFile); g_romfsOpen = false; }
        if (!g_romfsOpen)
        {
            u32 archPath[4] = { (u32)req.titleId, (u32)(req.titleId >> 32), req.mediaType, 0 };
            u32 filePath[5] = { 0, 0, 0, 0, 0 };   /* type 0: RomFS */
            g_arcResult = FSUSER_OpenFileDirectly(&g_romfsFile, (FS_ArchiveID)0x2345678A,
                                                  (FS_Path){ PATH_BINARY, sizeof(archPath), archPath },
                                                  (FS_Path){ PATH_BINARY, sizeof(filePath), filePath },
                                                  FS_OPEN_READ, 0);
            if (R_FAILED(g_arcResult))
                return sendResponse(fd, h, LINK_ERR_NOTFOUND, &g_arcResult, sizeof(g_arcResult));
            g_romfsOpen = true;
            g_romfsTid = req.titleId;
        }
        u64 size = 0;
        if (R_FAILED(FSFILE_GetSize(g_romfsFile, &size)) || size > 0xFFFFFFFFull)
            return sendResponse(fd, h, LINK_ERR_IO, NULL, 0);
        u32 want = req.length < LINK_ARCZ_MAX_CHUNK ? req.length : LINK_ARCZ_MAX_CHUNK;
        if ((u64)req.offset >= size) want = 0;
        else if (req.offset + (u64)want > size) want = (u32)(size - req.offset);
        u32 got = 0;
        if (want && (R_FAILED(FSFILE_Read(g_romfsFile, &got, req.offset, raw, want)) || got != want))
            return sendResponse(fd, h, LINK_ERR_IO, NULL, 0);
        LinkArcChunk c;
        memset(&c, 0, sizeof(c));
        c.totalSize = (u32)size;
        c.rawLen = want;
        c.mode = LINK_BLOCK_RAW;
        u32 outLen;
        int enc = want ? LZ4_compress_fast_extState(&g_lz4State, (const char*)raw, (char*)g_outbuf + sizeof(c),
                                                    (int)want, (int)(LINK_MAX_PAYLOAD - sizeof(c)), 1) : 0;
        if (enc > 0 && (u32)enc < want) { c.mode = LINK_BLOCK_LZ4; outLen = sizeof(c) + (u32)enc; }
        else { memcpy(g_outbuf + sizeof(c), raw, want); outLen = sizeof(c) + want; }
        memcpy(g_outbuf, &c, sizeof(c));
        if (want == 0 || req.offset + want >= size) { FSFILE_Close(g_romfsFile); g_romfsOpen = false; }
        return sendResponse(fd, h, LINK_OK, g_outbuf, outLen);
    }

    case LINK_CMD_ARCLIST:
    case LINK_CMD_ARCLISTHASH:
    {
        /* the entries of a folder in a system archive */
        LinkArchiveReq req;
        FS_Archive arch;
        if (h->len < sizeof(req) || !arcPath(payload + sizeof(req), h->len - sizeof(req)))
            return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        memcpy(&req, payload, sizeof(req));
        if (!openLinkArchive(&req, &arch))
            return sendResponse(fd, h, LINK_ERR_DENIED, &g_arcResult, sizeof(g_arcResult));
        Handle dir;
        if (R_FAILED(g_arcResult = FSUSER_OpenDirectory(&dir, arch, fsMakePath(PATH_UTF16, g_arcPath))))
        {
            (void)arch;   /* stays open for the next request */
            return sendResponse(fd, h, LINK_ERR_NOTFOUND, &g_arcResult, sizeof(g_arcResult));
        }
        static FS_DirectoryEntry entries[8];   /* big (0x228 each): not on the thread stack */
        static u8 failName[256];
        failName[0] = 0;
        size_t used = 0;
        uint16_t st = LINK_OK;
        for (;;)
        {
            u32 n = 0;
            if (R_FAILED(g_arcResult = FSDIR_Read(dir, &n, 8, entries))) { st = LINK_ERR_IO; break; }
            if (n == 0) break;
            for (u32 i = 0; i < n; i++)
            {
                u8 name[256];
                memset(name, 0, sizeof(name));
                utf16_to_utf8(name, entries[i].name, sizeof(name) - 1);
                size_t nameLen = strlen((const char*)name);
                LinkDirEntry de;
                de.size = entries[i].fileSize;
                de.isDir = (entries[i].attributes & FS_ATTRIBUTE_DIRECTORY) ? 1 : 0;
                de.nameLen = (u8)nameLen;
                u64 hash = 0;
                u64 hsize = de.size;   /* (not the packed member itself: it may be unaligned) */
                if (h->cmd == LINK_CMD_ARCLISTHASH && !de.isDir && !hashArcFile(arch, name, &hsize, &hash, req.archive == LINK_ARCHIVE_EXTDATA))
                { st = LINK_ERR_IO; memcpy(failName, name, nameLen + 1); break; }
                de.size = hsize;
                size_t extra = h->cmd == LINK_CMD_ARCLISTHASH ? 8 : 0;
                if (used + sizeof(de) + nameLen + extra > LINK_MAX_PAYLOAD)
                { st = LINK_ERR_IO; g_arcResult = (Result)0xFFFFFFFD; break; }
                memcpy(g_outbuf + used, &de, sizeof(de));
                memcpy(g_outbuf + used + sizeof(de), name, nameLen);
                if (extra) memcpy(g_outbuf + used + sizeof(de) + nameLen, &hash, 8);
                used += sizeof(de) + nameLen + extra;
            }
            if (st != LINK_OK) break;
        }
        FSDIR_Close(dir);
        (void)arch;   /* stays open for the next request */
        if (st != LINK_OK)
        {
            /* why, for the PC's message: the result code and the file it failed on */
            size_t fl = strlen((const char*)failName);
            memcpy(g_outbuf, &g_arcResult, 4);
            memcpy(g_outbuf + 4, failName, fl);
            playCheckLog("arclist: %s failed 0x%08lX at '%s'\n", h->cmd == LINK_CMD_ARCLISTHASH ? "hash" : "list",
                 (unsigned long)g_arcResult, (const char*)failName);
            return sendResponse(fd, h, st, g_outbuf, (uint32_t)(4 + fl));
        }
        return sendResponse(fd, h, st, g_outbuf, (uint32_t)used);
    }

    case LINK_CMD_TITLES:
    {
        /* installed titles (SD card) and the game card, e.g. to find a game's save */
        size_t used = 0;
        SVC_BEGIN();
        if (g_svcAm)
        {
            const FS_MediaType media[2] = { MEDIATYPE_SD, MEDIATYPE_GAME_CARD };
            for (int m = 0; m < 2; m++)
            {
                u32 count = 0, read = 0;
                u32 maxIds = (u32)((LINK_MAX_PAYLOAD / 2 - 4) / 8);
                if (R_FAILED(AM_GetTitleCount(media[m], &count))) count = 0;
                if (count > maxIds) count = maxIds;
                if (count && R_FAILED(AM_GetTitleList(&read, media[m], count, (u64*)(g_outbuf + used + 4)))) read = 0;
                memcpy(g_outbuf + used, &read, 4);
                used += 4 + (size_t)read * 8;
            }
        }
        SVC_END();
        return sendResponse(fd, h, used ? LINK_OK : LINK_ERR_IO, g_outbuf, (uint32_t)used);
    }

    case LINK_CMD_ARCINFO:
    {
        /* how the archive was formatted (the emulator needs it for a new save) */
        LinkArchiveReq req;
        if (h->len < sizeof(req)) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        memcpy(&req, payload, sizeof(req));
        u32 lowpath[3] = { req.mediaType, req.lowId, req.highId };
        LinkFormatInfo fi;
        memset(&fi, 0, sizeof(fi));
        bool dup = false;
        u32 fTotal = 0, fDirs = 0, fFiles = 0;   /* (packed members may be unaligned) */
        if (R_FAILED(FSUSER_GetFormatInfo(&fTotal, &fDirs, &fFiles, &dup,
                                          (FS_ArchiveID)req.archive,
                                          (FS_Path){ PATH_BINARY, sizeof(lowpath), lowpath })))
            return sendResponse(fd, h, LINK_ERR_NOTFOUND, NULL, 0);
        fi.totalSize = fTotal; fi.directories = fDirs; fi.files = fFiles;
        fi.duplicateData = dup ? 1 : 0;
        return sendResponse(fd, h, LINK_OK, &fi, sizeof(fi));
    }

    case LINK_CMD_GETSTATS:
    {
        char txt[384];
        GLOCK();
        snprintf(txt, sizeof(txt), "%s | %s | Puffer %luK, Stueck %luK, Pause %luus%s | Fuellbereich nicht gelesen: %lu MB"
                 " | Upload: %lu KB, Empfang %lu ms, SD %lu ms",
                 g_xferInfo, g_xferInfo2, (unsigned long)(g_sendBuf / 1024),
                 (unsigned long)(g_sendPiece / 1024), (unsigned long)g_sendSleepUs,
                 g_sendBlocking ? ", blockierend" : "", (unsigned long)(g_statSkipped >> 20),
                 (unsigned long)(g_upBytes / 1024), (unsigned long)(g_upRecvTicks * 1000 / SYSCLOCK_ARM11),
                 (unsigned long)(g_upSdTicks * 1000 / SYSCLOCK_ARM11));
        g_upBytes = g_upRecvTicks = g_upSdTicks = 0;
        GUNLOCK();
        return sendResponse(fd, h, LINK_OK, txt, (uint32_t)strlen(txt));
    }

    case LINK_CMD_SETTUNING:
    {
        LinkTuning t;
        memset(&t, 0, sizeof(t));
        memcpy(&t, payload, h->len < sizeof(t) ? h->len : sizeof(t));
        if (t.piece) g_sendPiece = t.piece > 0x40000 ? 0x40000 : t.piece;
        if (t.sleepUs) g_sendSleepUs = t.sleepUs;
        if (t.flags & LINK_TUNE_SET) g_sendBlocking = (t.flags & LINK_TUNE_BLOCKING) != 0;
        if (t.sndbuf)
        {
            g_sendBuf = t.sndbuf;
            connSetInt(fd, SOL_SOCKET, SO_SNDBUF, (int)t.sndbuf);
        }
        return sendResponse(fd, h, LINK_OK, NULL, 0);
    }

    case LINK_CMD_VIDEOSTATS:
    {
        /* the statistics belong to the picture of the active emulator */
        if (*ci != CI(g_client)) return sendResponse(fd, h, LINK_ERR_NOTFOUND, NULL, 0);
        /* H.264 on the 3DS since the last time asked: shown, dropped while waiting for a
           key frame, rebuilt from parity, decoder errors */
        static u32 last[25];
        u32 now[25] = { g_h264Shown, g_h264Dropped, g_h264Repaired, g_h264Errors, g_vidOverruns,
                        g_stallCount, g_stallTotalMs, g_h264Glitched, g_rotLate, g_rotStutter, g_rotWaitN,
                        g_loopSlow, g_dispGaps[0], g_dispGaps[1], g_dispGaps[2], g_dispGaps[3],
                        g_tileShown, g_tileForced, g_tileRebuilt, g_rttCount, g_rttSumUs,
                        g_lagCount, g_lagSum, g_tileStale, g_vidOverruns };
        u32 d[29];
        for (int i = 0; i < 5; i++) { d[i] = now[i] - last[i]; last[i] = now[i]; }
        d[5] = g_vidRcvBuf;
        d[6] = now[5] - last[5]; last[5] = now[5];
        d[7] = now[6] - last[6]; last[6] = now[6];
        d[8] = g_stallMaxMs;
        g_stallMaxMs = 0;
        /* glitched (decoded after a loss), shown late, uneven, average wait in the buffer (ms) */
        for (int i = 7; i < 10; i++) { d[i + 2] = now[i] - last[i]; last[i] = now[i]; }
        u32 waitN = now[10] - last[10];
        last[10] = now[10];
        static u32 lastWait = 0;
        u32 waitSum = g_rotWaitSum;
        d[12] = waitN ? (waitSum - lastWait) / waitN : 0;
        lastWait = waitSum;
        d[13] = now[11] - last[11];   /* screen refreshes the main loop missed */
        last[11] = now[11];
        for (int i = 12; i < 19; i++) { d[i + 2] = now[i] - last[i]; last[i] = now[i]; }
        /* input round trip: count, average and longest in microseconds */
        d[21] = now[19] - last[19];
        d[22] = d[21] ? (now[20] - last[20]) / d[21] : 0;
        last[19] = now[19];
        last[20] = now[20];
        d[23] = g_rttMaxUs;
        g_rttMaxUs = 0;
        /* picture delay PC -> 3DS screen: count, average and longest in ms */
        d[24] = now[21] - last[21];
        d[25] = d[24] ? (now[22] - last[22]) / d[24] : 0;
        last[21] = now[21];
        last[22] = now[22];
        d[26] = g_lagMax;
        g_lagMax = 0;
        /* tile packets dropped as outdated, packets dropped because the decoder was behind */
        for (int i = 23; i < 25; i++) { d[i + 4] = now[i] - last[i]; last[i] = now[i]; }
        return sendResponse(fd, h, LINK_OK, d, sizeof(d));
    }

    case LINK_CMD_VIDEOPROBE:
    {
        static u8 probe[4 + sizeof(g_rotImage[0])];
        if (!g_rotMode) return sendResponse(fd, h, LINK_ERR_NOTFOUND, NULL, 0);
        int idx = g_rotIdx;
        u32 ts = g_rotSrc[idx];
        memcpy(probe, &ts, 4);
        memcpy(probe + 4, ROT_BOTTOM(idx), sizeof(g_rotImage[0]));
        return sendResponse(fd, h, LINK_OK, probe, sizeof(probe));
    }

    case LINK_CMD_VIDEOCAPS:
    {
        linkGfInit();
        /* a new connection: what the tiles mean comes anew with its pictures */
        g_tileBc1 = false;
        g_tileLayout = 0;
        /* newer PCs say whether they send H.264 packets again when asked (older ones send
           nothing: never asked then - a frame with a gap would only wait for nothing) */
        {
            u32 pcCaps = 0;
            if (h->len >= 4) memcpy(&pcCaps, payload, 4);
            if (*ci >= 0) g_nackPeer[*ci] = (pcCaps & LINK_VIDCAP_NACK) != 0;
        }
        /* then (newer apps) whether the input packets got the WiFi priority (0 = yes) */
        u32 caps[2] = { (mvdSetup() ? (LINK_VIDCAP_H264 | LINK_VIDCAP_H264_RS | LINK_VIDCAP_TOP | LINK_VIDCAP_NACK) : 0) |
                            LINK_VIDCAP_TILE_RS | LINK_VIDCAP_TILE_TS | LINK_VIDCAP_ECHO | LINK_VIDCAP_TILE_LZ4 | LINK_VIDCAP_TILE_LZ4X |
                            LINK_VIDCAP_TILE_TOP | LINK_VIDCAP_TILE_BC1,
                        (u32)g_tosResult };
        return sendResponse(fd, h, LINK_OK, caps, sizeof(caps));
    }

    case LINK_CMD_LIBRARY:
    {
        /* Azahar's game list for the 3DS tab */
        char* buf = (char*)malloc(h->len + 1);
        if (!buf) return sendResponse(fd, h, LINK_ERR_IO, NULL, 0);
        memcpy(buf, payload, h->len);
        buf[h->len] = '\0';
        GLOCK();
        free(g_libPending);
        g_libPending = buf;
        GUNLOCK();
        bool ok = sendResponse(fd, h, LINK_OK, NULL, 0);
        g_instWanted = true;   /* by the state thread; the list shows meanwhile */
        return ok;
    }

    case LINK_CMD_GAMELIST:
    {
        /* the folder the list on the 3DS shows, and its .nds files with sizes (mGBA: the GBA
           folder and its .gba files) */
        char dir[128];
        const bool gbaList = *ci == 2;
        GLOCK();
        snprintf(dir, sizeof(dir), "%s", gbaList ? GBA_DIR : g_romDir);
        GUNLOCK();
        uint16_t dirLen = (uint16_t)strlen(dir);
        memcpy(g_outbuf, &dirLen, 2);
        memcpy(g_outbuf + 2, dir, dirLen);
        uint32_t used = 2 + dirLen;

        snprintf(path, sizeof(path), "sdmc:%s", dir);
        DIR* d = opendir(path);
        if (d)
        {
            struct dirent* e;
            while ((e = readdir(d)) != NULL)
            {
                size_t nameLen = strlen(e->d_name);
                if (e->d_type == DT_DIR || nameLen == 0 || nameLen > 255 ||
                    !(gbaList ? hasGbaExt(e->d_name) : hasNdsExt(e->d_name))) continue;
                if (used + sizeof(LinkDirEntry) + nameLen > LINK_MAX_PAYLOAD) break;
                LinkDirEntry de;
                memset(&de, 0, sizeof(de));
                de.nameLen = (uint8_t)nameLen;
                char full[LINK_MAX_PATH * 2 + 16];
                snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
                struct stat st;
                if (stat(full, &st) == 0) de.size = (uint64_t)st.st_size;
                memcpy(g_outbuf + used, &de, sizeof(de));
                memcpy(g_outbuf + used + sizeof(de), e->d_name, nameLen);
                used += sizeof(de) + nameLen;
            }
            closedir(d);
        }
        return sendResponse(fd, h, LINK_OK, g_outbuf, used);
    }

    case LINK_CMD_SETONPC:
    {
        char* buf = (char*)malloc(h->len + 1);
        if (!buf) return sendResponse(fd, h, LINK_ERR_IO, NULL, 0);
        memcpy(buf, payload, h->len);
        buf[h->len] = '\0';
        const int k = *ci == 2 ? 1 : 0;
        GLOCK();
        free(g_onPcBuf[k]);
        g_onPcBuf[k] = buf;
        g_onPcCount[k] = 0;
        for (char* p = buf; *p && g_onPcCount[k] < MAX_ONPC; )
        {
            char* nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            if (*p) g_onPc[k][g_onPcCount[k]++] = p;
            if (!nl) break;
            p = nl + 1;
        }
        g_onPcVersion++;
        GUNLOCK();
        return sendResponse(fd, h, LINK_OK, NULL, 0);
    }

    case LINK_CMD_SDTEST:
    {
        /* write the same 128 KB in different ways and time each (diagnostics) */
        char dir[LINK_MAX_PATH + 8];
        if (h->len == 0 || !makeSdPath(dir, sizeof(dir), (const char*)payload, h->len))
        {
            GLOCK();
            snprintf(dir, sizeof(dir), "sdmc:%.100s/saves", g_romDir);
            GUNLOCK();
        }
        char tpath[LINK_MAX_PATH + 40];
        snprintf(tpath, sizeof(tpath), "%s/3DS-Link-sdtest.bin", dir);
        const u32 N = 128 * 1024;
        u8* heap = (u8*)malloc(N);
        if (!heap) return sendResponse(fd, h, LINK_ERR_IO, NULL, 0);
        for (u32 k = 0; k < N; k++) heap[k] = (u8)(k * 7 + 3);
        char txt[512];
        int tl = snprintf(txt, sizeof(txt), "128 KB in %.60s:", dir);
#define SDT(label, code) do { u64 t0_ = svcGetSystemTick(); code; \
            tl += snprintf(txt + tl, sizeof(txt) - tl, " %s %lu ms,", label, \
                (unsigned long)((svcGetSystemTick() - t0_) * 1000 / SYSCLOCK_ARM11)); } while (0)
        FILE* f;
        remove(tpath);
        SDT("neue Datei", { f = fopen(tpath, "wb"); if (f) { fwrite(heap, 1, N, f); fclose(f); } });
        SDT("ueberschreiben", { f = fopen(tpath, "r+b"); if (f) { setvbuf(f, NULL, _IONBF, 0); fwrite(heap, 1, N, f); fclose(f); } });
        SDT("ueberschreiben 32K-Stuecke", { f = fopen(tpath, "r+b"); if (f) { setvbuf(f, NULL, _IONBF, 0);
            for (u32 o = 0; o < N; o += 0x8000) fwrite(heap + o, 1, 0x8000, f); fclose(f); } });
#ifdef __3DS__
        {
            static u16 w[LINK_MAX_PATH + 48];
            memset(w, 0, sizeof(w));
            ssize_t wl = utf8_to_utf16(w, (const uint8_t*)tpath + 5, LINK_MAX_PATH + 32);   /* without "sdmc:" */
            if (wl > 0) w[wl] = 0;
            FS_Archive ar;
            Handle fh;
            u32 wr;
            bool arOk = R_SUCCEEDED(FSUSER_OpenArchive(&ar, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")));
            if (arOk)
            {
                SDT("FS direkt", { if (R_SUCCEEDED(FSUSER_OpenFile(&fh, ar, fsMakePath(PATH_UTF16, w), FS_OPEN_WRITE, 0)))
                    { FSFILE_Write(fh, &wr, 0, heap, N, 0); FSFILE_Close(fh); } });
                u8* lin = (u8*)linearAlloc(N);
                if (lin)
                {
                    memcpy(lin, heap, N);
                    SDT("FS linear", { if (R_SUCCEEDED(FSUSER_OpenFile(&fh, ar, fsMakePath(PATH_UTF16, w), FS_OPEN_WRITE, 0)))
                        { FSFILE_Write(fh, &wr, 0, lin, N, 0); FSFILE_Close(fh); } });
                    linearFree(lin);
                }
                SDT("FS unausgerichtet", { if (R_SUCCEEDED(FSUSER_OpenFile(&fh, ar, fsMakePath(PATH_UTF16, w), FS_OPEN_WRITE, 0)))
                    { FSFILE_Write(fh, &wr, 0, heap + 97, N - 128, 0); FSFILE_Close(fh); } });
                g_bulkActive = true;
                svcSleepThread(50000000);   /* let the other threads notice */
                SDT("FS ohne Netz", { if (R_SUCCEEDED(FSUSER_OpenFile(&fh, ar, fsMakePath(PATH_UTF16, w), FS_OPEN_WRITE, 0)))
                    { FSFILE_Write(fh, &wr, 0, heap, N, 0); FSFILE_Close(fh); } });
                g_bulkActive = false;
                FSUSER_CloseArchive(ar);
            }
        }
#endif
        SDT("lesen", { f = fopen(tpath, "rb"); if (f) { setvbuf(f, NULL, _IONBF, 0); fread(heap, 1, N, f); fclose(f); } });
#undef SDT
        remove(tpath);
        free(heap);
        if (tl > 0 && txt[tl - 1] == ',') txt[--tl] = 0;
        return sendResponse(fd, h, LINK_OK, txt, (uint32_t)strlen(txt));
    }

    case LINK_CMD_REPLACE:
    {
        /* replace `to` with `from`, keeping the old file until the new one is in place */
        if (h->len < 2) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        uint16_t fromLen;
        memcpy(&fromLen, payload, 2);
        if (2u + fromLen >= h->len) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        char from[LINK_MAX_PATH + 8], to[LINK_MAX_PATH + 8], bak[LINK_MAX_PATH + 16];
        if (!makeSdPath(from, sizeof(from), (const char*)payload + 2, fromLen) ||
            !makeSdPath(to, sizeof(to), (const char*)payload + 2 + fromLen, h->len - 2 - fromLen))
            return sendResponse(fd, h, LINK_ERR_DENIED, NULL, 0);
        if (sdWriteProtected(from) || sdWriteProtected(to)) return sendResponse(fd, h, LINK_ERR_DENIED, NULL, 0);
        struct stat st;
        if (stat(from, &st) != 0) return sendResponse(fd, h, LINK_ERR_NOTFOUND, NULL, 0);
        snprintf(bak, sizeof(bak), "%s.old", to);
        bool hadOld = stat(to, &st) == 0;
        if (!hadOld && errno == ENOENT) hadOld = recoverOld(to);
        if (hadOld)
        {
            remove(bak);
            if (rename(to, bak) != 0) return sendResponse(fd, h, LINK_ERR_IO, NULL, 0);
        }
        else mkdirParents(to);
        /* (only a save: the play time files come the same way, from another emulator perhaps) */
        if (fromLen > 4 && strcmp(from + strlen(from) - 4, ".tmp") == 0) g_saveWriting = false;
        if (rename(from, to) != 0)
        {
            if (hadOld) rename(bak, to);   /* put the old one back */
            return sendResponse(fd, h, LINK_ERR_IO, NULL, 0);
        }
        /* the old file becomes the next `from`: it already has its space on
           the SD card, so the next upload only overwrites (finding free space
           for a new file is very slow on big, full SD cards: ~17 s for 512 KB) */
        if (hadOld && rename(bak, from) != 0) remove(bak);
        return sendResponse(fd, h, LINK_OK, NULL, 0);
    }

    case LINK_CMD_PLAYING:
    {
        /* the game the emulator runs now: noted here; the answer says whether this 3DS notes
           it in its Activity Log (then the PC does not count it) */
        if (h->len < 8 || *ci < 0) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        u64 tid;
        memcpy(&tid, payload, 8);
        g_playingTid[*ci] = tid;
        /* GBA: 0, the PC records it; so does the PC of an emulator that is not the active one here */
        u32 logs = playLogged(tid) && *ci == CI(g_client) ? 1 : 0;
        return sendResponse(fd, h, LINK_OK, &logs, 4);
    }

    case LINK_CMD_ACTIVITY:
    {
        if (h->len < 1) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        if (payload[0] == LINK_ACT_DONE)
        {
            removeParts("sdmc:/3ds/3DS-Link/activity", 0);
            return sendResponse(fd, h, LINK_OK, NULL, 0);
        }
        if (payload[0] != LINK_ACT_HELLO || h->len < 18 || 18u + payload[17] > h->len)
            return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
        char id[17], name[40];
        for (int i = 0; i < 16; i++)
        {
            char c = (char)payload[1 + i];
            if (c >= 'a' && c <= 'f') c -= 32;
            if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return sendResponse(fd, h, LINK_ERR_BADARGS, NULL, 0);
            id[i] = c;
        }
        id[16] = 0;
        int nl = payload[17] < sizeof(name) - 1 ? payload[17] : (int)sizeof(name) - 1;
        memcpy(name, payload + 18, nl);
        name[nl] = 0;
        for (char* c = name; *c; c++) if (*c == '\t' || *c == '\n' || *c == '\r') *c = ' ';

        GLOCK();
        u32 state = LINK_ACT_ASKING;
        int i = findPc(id);
        if (i >= 0)
        {
            state = g_pcs[i].state == PC_MINE ? LINK_ACT_MINE : LINK_ACT_FOREIGN;
            if (name[0] && strcmp(g_pcs[i].name, name) != 0) setPcState(id, name, g_pcs[i].state);
        }
        else
        {
            for (int k = 0; k < g_pcLaterCount; k++)
                if (!strcmp(g_pcLater[k], id)) state = LINK_ACT_LATER;
            if (state == LINK_ACT_ASKING && !g_pcAskPending)
            {
                snprintf(g_pcAskId, sizeof(g_pcAskId), "%s", id);
                snprintf(g_pcAskName, sizeof(g_pcAskName), "%s", name[0] ? name : "PC");
                g_pcAskPending = true;
            }
        }
        /* everything goes to this PC: first the newest of this console (what was played since
           the app started) - not while a game runs, and at most every 2 minutes */
        if (state == LINK_ACT_MINE && g_copyToPc && !g_gameStarted && !g_arcBusy &&
            g_playingTid[0] == 0 && g_playingTid[1] == 0 && g_playingTid[2] == 0 &&
            osGetTime() - g_arcLast > 120000)
            g_arcWanted = true;
        u32 flags = (g_copyToPc ? LINK_ACT_COPYALL : 0) | ((g_arcBusy || g_arcWanted) ? LINK_ACT_BUSY : 0);
        u8* o = g_outbuf;
        memcpy(o, &state, 4);
        memcpy(o + 4, &flags, 4);
        u8 an = (u8)strlen(g_arcName);
        o[8] = an;
        memcpy(o + 9, g_arcName, an);
        u32 used = 9u + an;
        u16 count = 0;
        u32 countAt = used;
        used += 2;
        for (int k = 0; k < g_pcCount; k++)
            if (g_pcs[k].state == PC_FOREIGN) { memcpy(o + used, g_pcs[k].id, 16); used += 16; count++; }
        memcpy(o + countAt, &count, 2);
        GUNLOCK();
        return sendResponse(fd, h, LINK_OK, o, used);
    }

    default:
        return sendResponse(fd, h, LINK_ERR_BADCMD, NULL, 0);
    }
}

/* ------------------------------------------------------------------ */
/* TCP server thread                                                   */

static int g_listenFd = -1;

/* sockets (also made anew after the 3DS woke up: sleep can break them) */
static void playCheckLog(const char* fmt, ...);
static int g_listenPort = 0;   /* which of the LINK_TCP_PORTS it got */

/* the last failure (check log): 1-999 errno of bind (no port free), 1000 + errno of listen,
   2000 + errno of socket, 3000 + errno of making it non-blocking. (A value that is no errno
   - "1885" in the logs - is what libctru passes on from the socket service as it is: an
   error code of the service it has no errno for, or a Result of the request itself) */
static int g_listenErr = 0;
/* the PC last connected (network order; 0: none yet) and a request to make the listening
   socket anew (main loop -> server thread 0) */
static volatile u32 g_lastPeerIp = 0;
static volatile bool g_relisten = false;
static volatile u32 g_lastAcceptAt = 0;   /* the last connection taken (low 32 bits of osGetTime; 32 bits: read whole by other threads) */

/* After waking: one small datagram to the PC that was connected last (its discard port). The
   3DS's network stack then looks up where that PC is right away - its answers to the PC's
   knocks (TCP) need that, the PC's datagrams coming in do not. */
static void primePeer(void)
{
    u32 ipn = g_lastPeerIp;
    if (!ipn) return;
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (s < 0) return;
    if (fcntl(s, F_SETFL, O_NONBLOCK) < 0) { close(s); return; }
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(9);
    a.sin_addr.s_addr = ipn;
    const u8 b = 0;
    sendto(s, &b, 1, 0, (struct sockaddr*)&a, sizeof(a));
    close(s);
}

static int openListenSocket(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (fd < 0) { g_listenErr = 2000 + errno; return fd; }   /* (2000+: no socket at all) */
    int one = 1;   /* allow restarting right away (port may still be in TIME_WAIT) */
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    /* the port may still be held by the app's last run for about a minute (its connections
       wait out their end there, whatever SO_REUSEADDR says): then the next of
       LINK_TCP_PORTS, which the PC tries in turn; none free: -1, the server thread tries again */
    int i;
    for (i = 0; i < LINK_TCP_PORTS; i++)
    {
        addr.sin_port = htons(LINK_TCP_PORT + i);
        if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0) break;
        g_listenErr = errno;
    }
    /* Room for a few connections waiting to be taken (was 1): after waking up the PCs knock
       every 0.65 s and give each knock 450 ms - a knock answered too late or given up by the
       PC can sit in the queue, and with room for one the next knocks found it full */
    if (i == LINK_TCP_PORTS || listen(fd, 4) != 0)
    {
        if (i < LINK_TCP_PORTS) g_listenErr = 1000 + errno;   /* (listen failed) */
        close(fd);
        return -1;
    }
    /* non-blocking, checked: a listening socket left blocking would make accept() wait
       inside the socket service until a PC knocks - holding up everything else there */
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl == -1 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0 || !(fcntl(fd, F_GETFL, 0) & O_NONBLOCK))
    {
        g_listenErr = 3000 + errno;
        close(fd);
        return -1;
    }
    g_listenPort = LINK_TCP_PORT + i;
    return fd;
}

/* The input packets as the WiFi's top priority class (DSCP CS6 -> WMM "voice"): with
   many picture packets in the air the 3DS then gets to send sooner. Whether the 3DS's WiFi
   honours it is not known; the PC logs the round trip (LINK_VIDCAP_ECHO) to see. */
static void markInputPriority(int fd)
{
    if (fd < 0) return;
    int tos = 0xC0;
    g_tosResult = setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos)) == 0 ? 0 : (errno ? errno : 1);
}

static int openUdpSocket(u16 port, int rcvbuf)
{
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (fd < 0) return fd;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    /* Not bound, the socket still sends but never receives the PC's hello: after a socket
       restart the port was sometimes not free yet for a few seconds, and the buttons went
       nowhere (12.12.). Then no socket - the thread tries again shortly. */
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0)
    {
        static u32 fails = 0;
        if (++fails <= 20) playCheckLog("udp: port %u not free (error %d) - again shortly\n", (unsigned)port, errno);
        close(fd);
        return -1;
    }
    /* (the only flag there is, so set as it is: asking for the old ones first, a failed answer
       made the setting fail too, and the socket would block the service for all threads) */
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0) { close(fd); return -1; }
    if (rcvbuf)
    {
        /* The logs said "socket buffer 4 KB" although 128 KB were asked for: the socket
           service may refuse a size that big, or take it and keep its own. Then the biggest
           it does take (128, 64, 32, 16 KB); if it reads back none of them, the biggest it
           said yes to (the reading may be what is wrong). What it answered goes into the
           check log once, to see what really happens. */
        char note[160];
        int len = 0, keep = 0, got = 0, gr = -1;
        note[0] = '\0';
        for (int want = rcvbuf; want >= 16 * 1024; want /= 2)
        {
            int set = setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &want, sizeof(want));
            int err = set == 0 ? 0 : errno;
            got = 0;
            socklen_t gl = sizeof(got);
            gr = getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &got, &gl);
            if (len < (int)sizeof(note) && set == 0)
                len += snprintf(note + len, sizeof(note) - (size_t)len, "%s%d KB taken, reads %d", len ? ", " : "",
                                want / 1024, gr == 0 ? got : -1);
            else if (len < (int)sizeof(note))
                len += snprintf(note + len, sizeof(note) - (size_t)len, "%s%d KB refused (%d)", len ? ", " : "",
                                want / 1024, err);
            if (set == 0 && !keep) keep = want;
            if (set == 0 && gr == 0 && got >= want / 2) { keep = 0; break; }
        }
        if (keep)
        {
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &keep, sizeof(keep));
            socklen_t gl = sizeof(got);
            gr = getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &got, &gl);
        }
        if (port == LINK_VIDEO_PORT && gr == 0) g_vidRcvBuf = (u32)got;
        static bool logged = false;
        if (!logged)
        {
            logged = true;
            playCheckLog("socket buffer: port %u: %s; %s%d bytes now\n", (unsigned)port, note,
                         keep ? "none reads back, kept the biggest taken - " : "", gr == 0 ? got : -1);
        }
    }
    return fd;
}

/* Both emulators can be connected at once (melonDS and Azahar), plus one more slot for an
   emulator that reconnects while its old connection is not noticed as dead yet (the new
   one then replaces it). Commands run one at a time (g_cmdLock: shared buffers, the SD
   card, the save archive), except the quick ones that only touch g_lock-guarded state -
   so asking for events never waits behind the other emulator's long transfer. */
static LightLock g_cmdLock;
static LightLock g_acceptLock;
static volatile int g_slotFd[SERVER_SLOTS] = { -1, -1, -1, -1 };
/* who closes a connection: g_slotLock guards g_slotFd. Whoever takes the fd out (sets -1)
   closes it - the server thread when the connection ends, or the main thread before the socket
   service restarts (a socket closed after the restart could hit a new socket with the same
   number). Nothing else is done under this lock. */

/* takes the connection of `slot` out and closes it (if it is still `fd`; -1: whatever is there) */
static void slotClose(int slot, int fd)
{
    LightLock_Lock(&g_slotLock);
    int cur = g_slotFd[slot];
    if (cur >= 0 && (fd < 0 || cur == fd))
    {
        g_slotFd[slot] = -1;
        close(cur);
    }
    LightLock_Unlock(&g_slotLock);
}

static bool quickCommand(u16 cmd)
{
    return cmd == LINK_CMD_POLLEVENT || cmd == LINK_CMD_PING || cmd == LINK_CMD_HELLO ||
           cmd == LINK_CMD_STATUSTEXT || cmd == LINK_CMD_SESSION || cmd == LINK_CMD_LIBRARY ||
           cmd == LINK_CMD_OPTIONS;
}

/* one round of a server thread: accept, then the connection until it ends. The socket
   pass (socEnter) is held only for each stretch of socket work - the accept, each call on the
   connection (connEnter) - never across a command's other work (the SD card, the command
   lock), so a restart of the socket service never waits long for a server thread */
static bool serverRound(const int slot, u8* payload, u32* genp)
{
    const int who = SOCW_SERVER0 + slot;
    u32 gen = *genp;
    static u64 reopenAt = 0;   /* (slot 0) the listening socket was last made anew */
    static u64 failSince = 0;  /* (slot 0) since when no listening socket could be made (0: there is one) */
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    int fd = -1;
    /* (the accept lock first, then the pass: a thread waiting for the lock holds no pass) */
    /* (never waiting for the lock: the one that holds it may be stuck in the service, and the
       others must still end when the app does) */
    for (int i = 0; LightLock_TryLock(&g_acceptLock) != 0; i++)
    {
        if (slot != 0 || i >= 5) return false;
        svcSleepThread(2000000);   /* (slot 0 makes the listening socket: again at once) */
    }
    if (!socEnter(who, "accept"))
    {
        LightLock_Unlock(&g_acceptLock);
        return false;   /* paused (restart, wake-up): again shortly */
    }
    if (slot == 0 && g_relisten && gen == g_sockGen && g_listenFd >= 0)
    {
        /* Datagrams from a PC came after waking, but no connection: its knocks wait in the
           listening socket's queue, half made - the 3DS's answers did not reach the PC yet, and
           the queue stays full until they time out (10-20 s, 12.12.). A new listening socket
           has an empty queue; the socket service itself stays. */
        g_relisten = false;
        g_socWhat[who] = "listening socket (anew)";
        close(g_listenFd);
        g_listenFd = openListenSocket();
        reopenAt = osGetTime();
        if (g_listenFd >= 0) failSince = 0;
        else failSince = reopenAt;
        primePeer();
    }
    if (gen != g_sockGen)
    {
        gen = *genp = g_sockGen;
        if (slot == 0)   /* one of them opens the listening socket anew */
        {
            g_relisten = false;   /* (a request from before: this socket is new anyway) */
            u64 now = osGetTime();
            reopenAt = now;
            g_socWhat[who] = "listening socket";
            if (g_listenFd >= 0) close(g_listenFd);
            g_listenFd = openListenSocket();
            if (g_listenFd >= 0) { wakeStamp(&g_wakeListenAt); failSince = 0; if (g_wokeUp) primePeer(); }
            else
            {
                failSince = now;
                u32 hip = (u32)gethostid();
                if (hip == 0 || hip == 0xFFFFFFFFu)
                    playCheckLog("listen: no IP address yet - again in 50 ms\n");
                else
                    playCheckLog("listen: no port free after the socket restart (error %d) - again in 50 ms\n", g_listenErr);
            }
        }
    }
    if (slot == 0 && g_listenFd < 0 && g_running)
    {
        /* not made yet: in the first 5 s after a socket restart every 50 ms (a PC knocks right
           then; the service refused it for ~1 s after the restart in the logs), else every
           half second */
        static u64 lastTry = 0;
        u64 now = osGetTime();
        if (!failSince) failSince = now;
        if (now - lastTry >= (reopenAt && now - reopenAt < 5000 ? 50u : 500u))
        {
            lastTry = now;
            g_socWhat[who] = "listening socket";
            /* only once the 3DS has its address (up to ~8.5 s after waking): before, every
               try made and closed a socket in vain - over 100 per wake */
            u32 hip = (u32)gethostid();
            if (hip != 0 && hip != 0xFFFFFFFFu) g_listenFd = openListenSocket();
            if (g_listenFd >= 0)
            {
                wakeStamp(&g_wakeListenAt);
                if (g_wokeUp) primePeer();
                playCheckLog("listen: ready on port %d after %lu ms\n", g_listenPort, (unsigned long)(now - failSince));
                failSince = 0;
            }
        }
    }
    if (slot == 0 && gen == g_sockGen && g_hostIp == 0 && g_hostIpUntil)
    {
        static u64 askedAt = 0;
        const u64 now = osGetTime();
        if (now > g_hostIpUntil) g_hostIpUntil = 0;
        else if (now - askedAt >= 250)
        {
            askedAt = now;
            g_socWhat[who] = "own address";
            const u32 hip = (u32)gethostid();
            if (hip != 0xFFFFFFFFu) g_hostIp = hip;
        }
    }
    if (g_listenFd >= 0 && g_running && gen == g_sockGen)
    {
        g_socWhat[who] = "accept";
        fd = accept(g_listenFd, (struct sockaddr*)&peer, &plen);
    }
    if (fd >= 0)
    {
        /* non-blocking: never block inside the shared socket service (see sendAll) */
        if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0)
        {
            playCheckLog("connection: the socket would block (error %d) - closed\n", errno);
            close(fd);
            fd = -1;
        }
    }
    if (fd >= 0)
    {
        int buf = (int)g_sendBuf;   /* 32 KB like ftpd unless melonDS tuned it */
        const int sbErr = setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf)) == 0 ? 0 : errno;
        int rbuf = 128 * 1024;   /* saves arrive in 256 KB pieces */
        const int rbErr = setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rbuf, sizeof(rbuf)) == 0 ? 0 : errno;
        if (sbErr || rbErr)
        {
            static u32 told = 0;
            if (told++ < 8) playCheckLog("connection: slot %d buffer sizes refused (send %d, receive %d)\n", slot, sbErr, rbErr);
        }
        /* closing ends the connection with a reset at once: the usual goodbye kept the port
           taken for about a minute after the app ended (an app started again could not be
           reached). Set here, so it holds however the connection ends. */
        struct linger lg = { 1, 0 };
        int lr = setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
        static bool lingerLogged = false;
        if (!lingerLogged)
        {
            lingerLogged = true;
            playCheckLog("connection: reset on close %s (%d)\n", lr == 0 ? "ok" : "failed", lr == 0 ? 0 : errno);
        }
        /* (still under the pass: the main thread closes it from here on before a restart) */
        LightLock_Lock(&g_slotLock);
        g_slotGen[slot] = gen;
        g_slotFd[slot] = fd;
        LightLock_Unlock(&g_slotLock);
    }
    socLeave(who);
    LightLock_Unlock(&g_acceptLock);
    if (fd < 0) return false;   /* nothing came: the caller sleeps 50 ms */

    GLOCK();
    snprintf(g_peerName, sizeof(g_peerName), "%s", inet_ntoa(peer.sin_addr));
    GUNLOCK();
    g_lastPeerIp = peer.sin_addr.s_addr;
    g_lastAcceptAt = (u32)osGetTime() | 1;   /* (never 0: 0 means none yet) */
    int ci = -1, greeted = -1;
    g_netHeard++;
    wakeStamp(&g_wakeTcpAt);
    u64 connStart = osGetTime();
    playCheckLog("connection: slot %d accepted %s (%lu ms after the start)\n", slot, inet_ntoa(peer.sin_addr),
                 (unsigned long)(connStart - g_appStart));

    /* (a pause - a restart put off - no longer ends it: recvAll / sendAll wait it out) */
    while (g_running && gen == g_sockGen)
    {
        LinkHeader h;
        bool idle = false;
        if (!recvAll(fd, &h, sizeof(h), gen, 20000, &idle))
        {
            /* 20 s without a word (the emulators ask 4 times a second): the PC is gone
               (WiFi lost, PC asleep) - the slot is free again for its next connection */
            if (idle) playCheckLog("connection: slot %d silent for 20 s - closed\n", slot);
            break;
        }
        if (h.magic != LINK_MAGIC || h.len > LINK_MAX_PAYLOAD + LINK_MAX_PATH + 64) break;
        u64 r0 = svcGetSystemTick();
        if (h.len && !recvAll(fd, payload, h.len, gen, 0, NULL)) break;
        if (h.cmd == LINK_CMD_WRITE)
        {
            g_upBytes += h.len;
            g_upRecvTicks += svcGetSystemTick() - r0;
        }
        bool ok;
        if (quickCommand(h.cmd)) ok = handleCommand(fd, &h, payload, &ci);
        else
        {
            LightLock_Lock(&g_cmdLock);
            g_cmdSlot = slot;
            ok = handleCommand(fd, &h, payload, &ci);
            LightLock_Unlock(&g_cmdLock);
        }
        if (!ok) break;
        if (h.cmd == LINK_CMD_HELLO && ci >= 0 && greeted != ci)
        {
            greeted = ci;   /* (g_slotCi: set with the HELLO) */
            playCheckLog("connection: slot %d greeted by %s\n", slot, clientName(ci));
            /* the same emulator on another connection: that one is dead (it reconnected) */
            if (connEnter(fd, "ending an old connection"))
            {
                LightLock_Lock(&g_slotLock);
                for (int o = 0; o < SERVER_SLOTS; o++)
                    if (o != slot && g_slotCi[o] == ci && g_slotFd[o] >= 0 && g_slotGen[o] == gen)
                        shutdown(g_slotFd[o], SHUT_RDWR);
                LightLock_Unlock(&g_slotLock);
                connLeave(fd);
            }
        }
    }

    playCheckLog("connection: slot %d (%s) ended after %lu ms\n", slot,
                 ci < 0 ? "no hello" : clientName(ci), (unsigned long)(osGetTime() - connStart));
    LightLock_Lock(&g_cmdLock);
    if (g_arcUser == slot) closeLinkArchive();   /* the emulator is gone: let go of the save */
    LightLock_Unlock(&g_cmdLock);
    /* closed here (with a pass), unless the main thread took it already (see g_slotLock) */
    while (g_slotFd[slot] == fd)
    {
        if (socEnter(who, "closing"))
        {
            slotClose(slot, fd);
            socLeave(who);
            break;
        }
        if (!g_socUp)
        {
            /* (no service to close it in: only forgotten) */
            LightLock_Lock(&g_slotLock);
            if (g_slotFd[slot] == fd) g_slotFd[slot] = -1;
            LightLock_Unlock(&g_slotLock);
            break;
        }
        if (!g_running) break;   /* (quitting: the main thread closes it before the service goes) */
        svcSleepThread(2000000);
    }
    bool still = false;   /* (it reconnected on another slot already) */
    LightLock_Lock(&g_slotLock);
    g_slotCi[slot] = -1;
    g_slotId[slot] = 0;
    if (ci >= 0)
    {
        for (int o = 0; o < SERVER_SLOTS; o++) still |= g_slotCi[o] == ci;
        if (!still)
        {
            g_connected[ci] = false;
            if (ci == CI(g_client)) g_tcpConnected = false;
        }
    }
    LightLock_Unlock(&g_slotLock);
    if (ci >= 0)
    {
        if (!still)
        {
            g_playingTid[ci] = 0;   /* (else a crashed one would hold up the play time exchange) */
            /* its question: nobody is there for the answer (it asks again when it is back) */
            GLOCK();
            if (g_askActive && g_askClient == ci) g_askActive = false;
            GUNLOCK();
            if (ci == CI(g_client) && !g_connected[ci])
            {
                setStatusText("");
                /* another one is there: it becomes the active one */
                const int other = otherConnected(ci);
                if (other >= 0 && !(g_sleepKeep && CLIENT_OF(ci) == g_sleepClient))
                    switchActive(CLIENT_OF(other));
            }
        }
    }
    return true;
}

static void serverThread(void* arg)
{
    const int slot = (int)(intptr_t)arg;
    t_connSlot = slot;
    u8* payload = slot == 0 ? g_payload : (u8*)malloc(LINK_MAX_PAYLOAD + LINK_MAX_PATH + 64);
    if (!payload) return;
    u32 gen = g_sockGen;
    while (g_running)
    {
        bool worked = serverRound(slot, payload, &gen);
        if (!worked) svcSleepThread(50 * 1000000LL);
    }
}

/* ------------------------------------------------------------------ */
/* DS bottom screen image (filled by the video thread)                 */

static volatile u32 g_videoFrames = 0;    /* bumps on every received packet */
static volatile bool g_zoom = true;   /* enlarged is the default */
/* the top DS screen (melonDS, with the top screen picture): 0 1:1, 1 enlarged, 2 full screen */
static volatile int g_topZoom = 1;
/* the GBA picture on the top screen (mGBA): 0 1:1 (240x160), 1 enlarged 1.5x (360x240),
   2 full screen (400x240, stretched) - its own setting, sent in the same bits */
static volatile int g_gbaZoom = 1;
/* sound while the PC fast forwards (ZL+ZR, melonDS also ZR); off: muted meanwhile */
static volatile bool g_ffSound = true;
/* the fast forward keys tapped twice: it stays on until the next tap */
static volatile bool g_ffTap = true;
static volatile bool g_menuPause = true;   /* the game pauses on the PC while the menu is open */
/* without a picture the bottom screen is dark; it shows the DS size only while the menu's
   cursor is on that setting */
static volatile bool g_sizeShow = false;
static u32 g_menuKeys = 0;            /* key presses for the game list (g_lock) */
static int g_videoFd = -1;

/* receipt of video packets, reported back to the PC in every input packet */
static LightLock g_ackLock;
static u32 g_ackSeq = 0;
static u64 g_ackMask = 0;
static bool g_ackValid = false;

static void noteVideoSeq(u32 seq)
{
    LightLock_Lock(&g_ackLock);
    /* a big jump backwards means melonDS was restarted: start over. And should the
       receipts ever stick far ahead (packets keep coming from far behind), start over too -
       else the PC takes every packet for lost and sends everything again and again */
    static u32 behind = 0;
    s32 diff = (s32)(seq - g_ackSeq);
    if (diff < -64) behind++;
    else behind = 0;
    if (!g_ackValid || diff < -4096 || diff > 4096 || behind > 256)
    {
        g_ackSeq = seq;
        g_ackMask = 1;
        g_ackValid = true;
        behind = 0;
    }
    else if ((s32)(seq - g_ackSeq) > 0)
    {
        u32 d = seq - g_ackSeq;
        g_ackMask = (d >= 64) ? 0 : (g_ackMask << d);
        g_ackMask |= 1;
        g_ackSeq = seq;
    }
    else
    {
        u32 d = g_ackSeq - seq;
        if (d < 64) g_ackMask |= (1ULL << d);
    }
    LightLock_Unlock(&g_ackLock);
}

/* ---- H.264 packets asked for again (LINK_VIDCAP_NACK) ---- */

/* the active emulator sends packets again when asked */
static inline bool nackOn(void)
{
    return g_nackPeer[CI(g_client)];
}

/* hand a request to the input thread (it sends it right after its own packet). Never waits:
   the lock is only held to copy 20 bytes, and a full queue drops the request (the decoder
   asks once more while it waits, and parity or a key frame still come after that) */
static void nackPush(u32 seq, u32 mask, u32 frameId, u32 flags)
{
    if (!nackOn() || (!mask && !(flags & LINK_NACK_TAIL))) return;
    LightLock_Lock(&g_nackLock);
    if (g_nackQueued < NACK_QUEUE)
    {
        LinkVideoNack* n = &g_nackQueue[g_nackQueued++];
        n->magic = LINK_NACK_MAGIC;
        n->seq = seq;
        n->mask = mask;
        n->frameId = frameId;
        n->flags = flags;
    }
    LightLock_Unlock(&g_nackLock);
}

/* What the receiver has seen of the H.264 stream (only the receiver thread uses it): the
   newest seq, and of the frame coming in which packets are there - so a gap is asked for
   the moment the packet behind it arrives, not only once the decoder gets to it */
#define RX_BITS 192   /* data + parity packets of one frame, at most 160 + 15 */
static struct
{
    bool valid;          /* top is set */
    u32 top;             /* the newest seq seen */
    bool open;           /* a frame is being followed */
    u32 frame, base;     /* its id, the seq of its packet 0 */
    int k, m;            /* its data / parity packets (-1: not known yet) */
    u32 have[RX_BITS / 32];
    int dataN, parN;
    u32 last;            /* the newest seq of it */
    u64 lastAt;          /* when a packet of it last came (ms) */
    bool endSeen;        /* its last parity packet came */
    int tailAsks;        /* the rest of it asked for (rxTailCheck) */
    u32 tailLast;        /* ... when `last` was this */
    /* the frame before: up to which seq it went, and whether it could be completed */
    bool prevKnown, prevFixable;
    u32 prevEnd;
} g_rx;

/* enough packets of the frame for the parity to rebuild the rest (or none missing) */
static inline bool rxFixable(void)
{
    return g_rx.k > 0 && g_rx.dataN + g_rx.parN >= g_rx.k;
}

/* the receiver got an H.264 packet: note it; ask for the packets of a gap at once */
static void rxH264(const LinkFramePacket* fp)
{
    /* another emulator's stream (switched, or a new session): its seqs and frames are its
       own - judged against the old one's, a gap could go unnoticed for thousands of packets */
    if (g_rxReset)
    {
        g_rxReset = false;
        memset(&g_rx, 0, sizeof(g_rx));
    }
    const u32 s = fp->seq;
    const bool parity = (fp->baseSeq & LINK_H264_PARITY) != 0;
    const u32 idx = (fp->flags & 0x0FFF) >> LINK_FRAME_INDEX_SHIFT;
    int k = -1, m = -1, j = 0;
    if (parity)
    {
        k = (int)((fp->baseSeq >> 8) & 0xFFFF);
        m = (int)((fp->baseSeq >> 4) & 0xF);
        j = (int)(fp->baseSeq & 0xF);
        if (k <= 0 || m <= 0 || j >= m) return;
    }
    const u32 base = parity ? s - (u32)(k + j) : s - idx;
    const u64 now = osGetTime();

    /* the frame */
    s32 df = (s32)(fp->frameId - g_rx.frame);
    if (!g_rx.open || df > 0 || df < -1000)
    {
        g_rx.prevKnown = g_rx.open && g_rx.k > 0 && g_rx.m >= 0;
        g_rx.prevFixable = g_rx.open && rxFixable();
        g_rx.prevEnd = g_rx.base + (u32)(g_rx.k + (g_rx.m > 0 ? g_rx.m : 0)) - 1;
        g_rx.open = true;
        g_rx.frame = fp->frameId;
        g_rx.base = base;
        g_rx.k = g_rx.m = -1;
        memset(g_rx.have, 0, sizeof(g_rx.have));
        g_rx.dataN = g_rx.parN = 0;
        g_rx.last = s;
        g_rx.endSeen = false;
        g_rx.tailAsks = 0;
        df = 0;
    }
    if (df == 0)
    {
        u32 off = s - g_rx.base;
        if (off < RX_BITS && !(g_rx.have[off / 32] & (1u << (off % 32))))
        {
            g_rx.have[off / 32] |= 1u << (off % 32);
            if (parity) g_rx.parN++;
            else g_rx.dataN++;
        }
        if (parity)
        {
            g_rx.k = k;
            g_rx.m = m;
            if (j == m - 1) g_rx.endSeen = true;
        }
        else if (fp->flags & LINK_FRAME_LAST) g_rx.k = (int)idx + 1;
        if ((s32)(s - g_rx.last) > 0) g_rx.last = s;
        g_rx.lastAt = now;
    }

    /* the stream */
    if (!g_rx.valid) { g_rx.valid = true; g_rx.top = s; return; }
    s32 d = (s32)(s - g_rx.top);
    if (d < -4096) { g_rx.top = s; return; }   /* far back: the emulator started over */
    if (d <= 0) return;   /* came again, or late */
    const u32 from = g_rx.top + 1;
    g_rx.top = s;
    /* far ahead (the emulator started over) or a long dropout: nothing to ask for - a key
       frame helps more there than 32 packets */
    if (d == 1 || d > 33) return;
    u32 mask = 0;
    for (u32 q = from; q != s; q++)
    {
        /* a packet the parity of its frame replaces anyway: not asked for (a lost parity
           packet of a frame that has all its data, mostly) */
        bool skip = false;
        if (df == 0 && (s32)(q - g_rx.base) >= 0) skip = rxFixable();
        else if (g_rx.prevKnown && (s32)(q - g_rx.prevEnd) <= 0) skip = g_rx.prevFixable;
        if (!skip) mask |= 1u << (q - from);
    }
    if (!mask) return;
    /* from the first one asked for */
    u32 first = from;
    while (!(mask & 1)) { mask >>= 1; first++; }
    nackPush(first, mask, 0, 0);
}

/* The end of the frame coming in is missing (no gap shows it: nothing came behind it). The
   PC sends a frame's packets ~0.5 ms apart - quiet for 8 ms with packets still missing that
   the parity cannot replace: ask for the rest of it. Only for the newest frame (a packet of
   the next one starts that, and its gap asks for what this one lacks), and not if its last
   parity packet came (then nothing is missing at its end) or it can be completed already.
   4 ms was too short: the check log showed 250-700 such requests a minute with nothing lost
   - a frame's packets do stop for a few ms now and then (the PC's sender held up, then
   catching up; the WiFi handing them over in bursts) - and the PC sent ~10 packets again
   for each, all of them there already. Asked once more (at most) if packets of it came
   after that and it is still short again: the PC sends only the ones it thinks the 3DS
   should have had by then */
/* (8 ms still asked ~200 times a minute for nothing, 11.12. 14:50: a frame's packets pause
   for longer while the PC paces them - now the round trip + 6 ms, 12 at least, 20 at most) */
static u32 rxTailQuietMs(void)
{
    u32 q = g_rttAvgUs / 1000 + 6;
    return q < 12 ? 12 : q > 20 ? 20 : q;
}
static void rxTailCheck(void)
{
    if (g_rxReset || !g_rx.open || g_rx.endSeen || rxFixable()) return;   /* (the old stream's frame) */
    if (g_rx.tailAsks >= 2 || (g_rx.tailAsks && (s32)(g_rx.last - g_rx.tailLast) <= 0)) return;
    if (osGetTime() - g_rx.lastAt < rxTailQuietMs()) return;
    g_rx.tailAsks++;
    g_rx.tailLast = g_rx.last;
    nackPush(g_rx.last + 1, 0, g_rx.frame, LINK_NACK_TAIL);
}


/* (2a + b) / 3 per channel (5/6/5 bits), as the PC does it (LINK_VIDCAP_TILE_BC1) */
static inline u16 bc1Mix(u16 a, u16 b)
{
    u32 r = (2 * (a >> 11) + (b >> 11)) / 3;
    u32 g = (2 * ((a >> 5) & 63) + ((b >> 5) & 63)) / 3;
    u32 bl = (2 * (a & 31) + (b & 31)) / 3;
    return (u16)((r << 11) | (g << 5) | bl);
}

static void decodeTileTo(int type, const u8* p, u16* dst, int W)
{
    if (type == LINK_TILE_HALF && g_tileBc1)
    {
        for (int blk = 0; blk < 4; blk++)
        {
            const u8* q = p + blk * 8;
            u16 pal[4];
            memcpy(&pal[0], q, 2);
            memcpy(&pal[1], q + 2, 2);
            u32 idx; memcpy(&idx, q + 4, 4);
            pal[2] = bc1Mix(pal[0], pal[1]);
            pal[3] = bc1Mix(pal[1], pal[0]);
            u16* d = dst + (blk >> 1) * 4 * W + (blk & 1) * 4;
            for (int y = 0; y < 4; y++, idx >>= 8)
            {
                d[y * W + 0] = pal[idx & 3];
                d[y * W + 1] = pal[(idx >> 2) & 3];
                d[y * W + 2] = pal[(idx >> 4) & 3];
                d[y * W + 3] = pal[(idx >> 6) & 3];
            }
        }
        return;
    }
    switch (type)
    {
    case LINK_TILE_RAW:
        for (int y = 0; y < 8; y++) memcpy(dst + y * W, p + y * 16, 16);
        break;
    case LINK_TILE_SOLID_T:
    {
        u16 c; memcpy(&c, p, 2);
        for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++) dst[y * W + x] = c;
        break;
    }
    case LINK_TILE_PAL2:
    {
        u16 pal[2]; memcpy(pal, p, 4);
        const u8* bits = p + 4;
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 8; x++) dst[y * W + x] = pal[(bits[y] >> x) & 1];
        break;
    }
    case LINK_TILE_PAL4:
    {
        u16 pal[4]; memcpy(pal, p, 8);
        for (int y = 0; y < 8; y++)
        {
            u16 row; memcpy(&row, p + 8 + y * 2, 2);
            for (int x = 0; x < 8; x++) dst[y * W + x] = pal[(row >> (x * 2)) & 3];
        }
        break;
    }
    case LINK_TILE_QUARTER:
    {
        u16 px[4]; memcpy(px, p, 8);
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 8; x++) dst[y * W + x] = px[(y >> 2) * 2 + (x >> 2)];
        break;
    }
    case LINK_TILE_HALF:
    {
        u16 px[16]; memcpy(px, p, 32);
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 8; x++) dst[y * W + x] = px[(y >> 1) * 4 + (x >> 1)];
        break;
    }
    case LINK_TILE_PAL16:
    {
        u16 pal[16]; memcpy(pal, p, 32);
        for (int y = 0; y < 8; y++)
        {
            u32 row; memcpy(&row, p + 32 + y * 4, 4);
            for (int x = 0; x < 8; x++) dst[y * W + x] = pal[(row >> (x * 4)) & 15];
        }
        break;
    }
    }
}

static void decodeTile(int type, const u8* p, int tx, int ty, int W)
{
    decodeTileTo(type, p, &g_dsBack[ty * W + tx], W);
}

/* the top screen as tiles (see LINK_TILE_SCREEN_SHIFT): decoded straight into the turned
   layout of its framebuffer, like the H.264 pictures - pixel (x, y) at x * 240 + 239 - y */
static u16 g_topBack[2][LINK_H264_WIDTH * 400];   /* left eye, right eye */
static void decodeTopTile(int type, const u8* p, int idx, int eye)
{
    u16 t[64];
    decodeTileTo(type, p, t, 8);
    const int tx = (idx % LINK_TOP_TILES_X) * 8, ty = (idx / LINK_TOP_TILES_X) * 8;
    u16* base = g_topBack[eye] + tx * 240 + (239 - ty);
    for (int x = 0; x < 8; x++)
    {
        u16* col = base + x * 240;
        const u16* src = t + x;
        col[0] = src[0];   col[-1] = src[8];  col[-2] = src[16]; col[-3] = src[24];
        col[-4] = src[32]; col[-5] = src[40]; col[-6] = src[48]; col[-7] = src[56];
    }
}

static int tilePayloadSize(int type)
{
    switch (type)
    {
    case LINK_TILE_RAW: return 128;
    case LINK_TILE_SOLID_T: return 2;
    case LINK_TILE_PAL2: return 12;
    case LINK_TILE_PAL4: return 24;
    case LINK_TILE_PAL16: return 64;
    case LINK_TILE_HALF: return 32;
    case LINK_TILE_QUARTER: return 8;
    case LINK_TILE_META: return 4;
    default: return -1;
    }
}

/* show the decoded image; called when a frame is complete */
#ifdef LINK_HOST_TEST
void link_test_on_present(const u16* img);   /* only for the PC simulation */
#endif

static u32 g_tileTs = 0;   /* the PC's time of the tile picture being received (0 = none) */
static u64 rotDue(u32 ts, u64 now, bool odd);
static u32 g_tpRepaired = 0;   /* the tile frame that needed packets rebuilt from parity (0 = none) */
static u32 g_tfCur = 0;        /* the tile frame being put together */
static void presentFrame(void)
{
    /* into the same ring as the H.264 pictures: the main loop shows it when due */
    u32 no = g_rotWritten + 1;
    if (ROT_FULL(no)) { g_rotDropped++; return; }   /* (the ring is full: see g_rotShownNo) */
    int slot = (int)(no % ROT_SLOTS);
    u64 now = osGetTime();
    memcpy(g_rotImage[slot], g_dsBack, sizeof(g_dsBack));
    g_rotH264[slot] = false;
    g_rotBottomOf[slot] = (u8)slot;
    g_rotEpoch[slot] = g_vidEpoch;
    /* the top screen (tiles): already turned like its framebuffer */
    const u32 layout = g_tileLayout;
    const bool top = (layout & LINK_FRAME_TOP) != 0, stereo = top && (layout & LINK_FRAME_STEREO);
    if (top) memcpy(g_topImage[slot], g_topBack[0], sizeof(g_topImage[0]));
    if (stereo) memcpy(g_topRight[slot], g_topBack[1], sizeof(g_topRight[0]));
    g_topHas[slot] = top;
    g_topStereo[slot] = stereo;
    g_rotMade[slot] = now;
    /* the same picture again (refined, refreshed): at once, and it must not count as a
       delay of the WiFi in rotDue */
    static u32 lastTs = 0;
    g_rotDue[slot] = g_tileTs && g_tileTs == lastTs ? now : rotDue(g_tileTs, now, g_tpRepaired && g_tpRepaired == g_tfCur);
    lastTs = g_tileTs;
    g_rotSrc[slot] = g_tileTs;
    __sync_synchronize();
    g_rotWritten = no;
    LightEvent_Signal(&g_picEvent);
    g_tileShown++;
#ifdef LINK_HOST_TEST
    link_test_on_present(g_dsBack);
#endif
}

/* which packet seqs have arrived (ring, slot holds the seq that filled it) */
#define SEQ_RING 4096
static u32 g_seqRing[SEQ_RING];
static bool g_seqRingInit = false;

static void markReceived(u32 seq)
{
    if (!g_seqRingInit)
    {
        /* slot i can only ever hold seqs with (seq & mask) == i, so i + 1 means "empty" */
        for (int i = 0; i < SEQ_RING; i++) g_seqRing[i] = (u32)i + 1;
        g_seqRingInit = true;
    }
    g_seqRing[seq & (SEQ_RING - 1)] = seq;
}

static bool haveAll(u32 from, u32 to)
{
    if ((s32)(to - from) < 0 || to - from >= SEQ_RING) return false;
    for (u32 s = from; s != to + 1; s++)
        if (g_seqRing[s & (SEQ_RING - 1)] != s) return false;
    return true;
}

/* ---- H.264: put the packets of a frame together, decode it in hardware ---- */
#define H264_MAX_PARTS 160
static u8 g_h264Buf[H264_MAX_PARTS * LINK_H264_PART];
static u8 g_h264Have[H264_MAX_PARTS];
static u32 g_h264Frame = 0;
static bool g_h264Open = false, g_h264Key = false;
static bool g_h264FrameRepaired = false;   /* this frame needed packets rebuilt from parity */
/* for the check log (every minute): how long the hardware decoder takes per frame, and
   how many frames were given up because the next one's first packet came first */
static u64 g_mvdTicks = 0;   /* this frame, in the decoder's calls */
static u64 g_decInRing = 0;  /* when its picture was in the ring (the main loop runs at once after) */
static u32 g_decN = 0, g_superseded = 0;
static u64 g_decSum = 0, g_decMax = 0, g_decAllSum = 0, g_decAllMax = 0;
static volatile bool g_h264Broken = true;   /* waits for a key frame (asked for in the input packets) */
static bool g_h264Clean = false;   /* a key frame was decoded since the decoder started */
/* option: decode on after a lost frame (smoother; where it moved, the picture is slightly
   wrong until the key frame the 3DS asks for at once arrives) */
static volatile bool g_allowGlitch = true;
/* option: a smaller wait for late pictures (less delay; a late picture then stands one
   refresh longer more often) */
static volatile bool g_fastPic = false;
/* option "smooth": a buffer against the WiFi's short pauses (100-250 ms seen in the logs:
   everything stops, then comes at once) - pictures wait up to 150 ms, so they still come out
   evenly; the picture is that much later */
static volatile bool g_smoothPic = false;
static volatile u32 g_paceGen = 0;   /* counts up when the picture timing is switched */
static u32 g_h264Ts = 0;           /* the PC's time of the frame being received (0 = none) */
static int g_h264Got = 0, g_h264Total = -1;
/* packets asked for again (LINK_VIDCAP_NACK): a frame with a gap waits a little for them
   (g_holdOn, until g_holdUntil) while the next frames' packets wait aside, in order */
static bool g_holdOn = false;
static u64 g_holdUntil = 0;
static u32 g_holdFrame = 0;        /* the frame that waits, or waited (it never waits twice) */
/* (the frame that waits never came at all - its packets asked for are the ones between the
   frame before it and the one after it: g_holdMissFrom, g_holdMissN of them) */
static bool g_holdMissing = false;
static u32 g_holdMissFrom = 0;
static int g_holdMissN = 0;
static bool g_h264Late = false;      /* this frame comes later than it was made to: it waited
                                        for a packet asked for again, or behind one that did */
static bool g_h264Refilled = false;  /* a packet of it came after newer ones (asked for again) */
static bool g_h264FromStash = false; /* the packet handed over waited aside */
static u32 g_h264TopSeq = 0;         /* the newest seq of this frame */
static u32 g_h264Size = 0;

/* the picture timing now (check log): the wait rotDue uses and the time between the PC's
   pictures it sees */
static volatile s32 g_rotWaitNow = 0;
static volatile u32 g_rotIvl = 0;
static const char* paceName(void)
{
    return g_smoothPic ? "smooth" : g_fastPic ? "fast" : "even";
}

/* When to show a picture the PC made at `ts` (its clock, ms) and that is decoded now. The
   delay from the PC to here varies (WiFi, decoding): each picture waits until the delay that
   97 of 100 recent pictures had - then they come out as evenly as they were made.
   `odd`: a key frame or a frame that needed packets rebuilt - always slower (a key frame is
   several times bigger, about one every 2 s). Counted in, one of them in 64 pictures made
   the 97 % mark, and every picture waited for it (15-25 ms). They are left out: such a
   frame is simply shown when it is there, up to a refresh late. ("smooth" counts them: it
   is there to wait out whatever comes late.) */
static u64 rotDue(u32 ts, u64 now, bool odd)
{
    static bool have = false;
    static u32 base;
    static s32 win[64], tmp[64];
    static int n = 0, pos = 0;
    if (!ts) return now;
    u32 d = (u32)now - ts;
    s32 rel = (s32)(d - base);
    /* the time between the PC's pictures (16.7 ms at 60 a second, 33 at 30), slowly
       followed: the ring holds only so many pictures, so the longest wait depends on it */
    {
        static u32 lastTs = 0, ivl16 = 0;   /* ivl16: ms x 16 */
        s32 gap = (s32)(ts - lastTs);
        if (lastTs && gap >= 5 && gap <= 100)
            ivl16 = ivl16 ? ivl16 - ivl16 / 8 + (u32)gap * 2 : (u32)gap * 16;
        lastTs = ts;
        g_rotIvl = (ivl16 + 8) / 16;
    }
    /* the picture timing switched: start over with it (else the wait only moved 1-2 ms per
       picture to the new one - switching took many seconds to show) */
    static u32 gen = 0;
    bool restart = gen != g_paceGen;
    gen = g_paceGen;
    if (restart || !have) playCheckLog("video: picture timing %s\n", paceName());
    /* a new video session (g_vidEpoch): its pictures are measured on their own */
    static u32 epoch = 0;
    bool newEpoch = epoch != g_vidEpoch;
    epoch = g_vidEpoch;
    if (!have || restart || newEpoch || rel < -5000 || rel > 5000) { have = true; base = d; rel = 0; n = 0; pos = 0; }
    /* 97 of 100 recent pictures were here by then (tiles vary more in size than H.264);
       fast: 75 of 100. At most 50 ms extra (fast 20, smooth 150 - it waits out the WiFi's
       pauses on purpose). (A cap of one refresh was tried 11.12.: pictures later than that
       stood 3 refreshes, the next 1 - the user felt it: even 30 fps matter more than a few ms.
       Key frames and repaired frames stay out of the count, so the wait stays small.) */
    const int pct = g_smoothPic ? 99 : g_fastPic ? 75 : 97;
    s32 cap = g_smoothPic ? 150 : g_fastPic ? 20 : 50;
    if (g_smoothPic)
    {
        /* Smooth: no longer than the ring can hold. Pictures that wait stay in the ring, and
           the main loop gives up waiting once ROT_SLOTS - 3 of them are there (see there):
           at 60 a second 150 ms is 9 pictures. Half a picture's time of room for the
           decoding. (Unknown time between pictures: taken as 60 a second.) */
        s32 ivl = g_rotIvl ? (s32)g_rotIvl : 17;
        s32 room = (ROT_SLOTS - 4) * ivl - ivl / 2;
        if (cap > room) cap = room;
    }
    static s32 cur;
    /* (if nearly every frame is "odd" - lossy WiFi, every frame repaired - they are counted
       after all: else the wait would stand still at whatever it was) */
    static int oddRun = 0;
    if (g_smoothPic) odd = false;
    if (odd && ++oddRun >= 8) odd = false;
    if (!odd) oddRun = 0;
    if (!odd || n == 0)
    {
        win[pos] = rel;
        pos = (pos + 1) % 64;
        if (n < 64) n++;
        for (int i = 0; i < n; i++)   /* insertion sort, 64 values */
        {
            s32 v = win[i];
            int j = i;
            while (j > 0 && tmp[j - 1] > v) { tmp[j] = tmp[j - 1]; j--; }
            tmp[j] = v;
        }
        s32 lo = tmp[0], hi = tmp[(n * pct) / 100 < n ? (n * pct) / 100 : n - 1];
        if (hi - lo > cap) hi = lo + cap;
        /* the wait itself only moves slowly: else its own wobble makes the pictures uneven */
        static int fall = 0;
        if (n == 1) cur = hi;
        else if (g_smoothPic)
        {
            /* smooth: up at once (the pause that just came is waited out from now on), down
               slowly (1 ms every 4 pictures) */
            if (hi > cur) cur = hi;
            else if (hi < cur && ++fall >= 4) { cur -= 1; fall = 0; }
        }
        else if (hi > cur) cur += hi - cur > 2 ? 2 : hi - cur;
        else if (hi < cur)
        {
            /* down a little faster the further off it is (an eighth of the difference, 1-4 ms a
               picture): after a still picture (few, big pictures - the wait went up to 50 ms)
               it took 0.7 s of movement at 60 a second to be quick again (log 20.12.) */
            s32 dn = (cur - hi) / 8;
            if (dn < 1) dn = 1;
            if (dn > 4) dn = 4;
            cur -= dn;
        }
        /* (a lower cap than the wait had - smooth after the pictures came twice as often;
           only smooth: its cap follows the picture interval, the others' cap is fixed and
           their wait moves as on 06.12.) */
        if (g_smoothPic && cur > lo + cap) cur = lo + cap;
    }
    g_rotWaitNow = cur > rel ? cur - rel : 0;
    /* A picture far "earlier" than all before it: the emulator's time jumped ahead of the
       clock (fast forward, catching up after a slowdown) - not the WiFi. Waiting for it held
       pictures back by up to a second, and the wait only shrank 1 ms per picture (the log:
       "waited 250 ms" at 10 pictures a second). Start the timing over from this one. (By the
       caps the wait had before: the smaller cap must not start it over more often.) */
    const s32 jump = g_smoothPic ? 150 : g_fastPic ? 20 : 50;
    if (cur - rel > jump + 10)
    {
        base = d;
        n = 0;
        pos = 0;
        win[pos] = 0;
        pos = 1;
        n = 1;
        cur = 0;
        g_rotRebase++;
        g_rotWaitNow = 0;
        return now;
    }
    return cur > rel ? now + (u64)(cur - rel) : now;
}

/* The stream's own parameters (SPS) the decoder works with. Another emulator, another rate or
   another OpenH264 make another one. Crash dump 7 of 22.12. (Azahar, then melonDS with the same
   picture size in one run): the decoder (mvd) took what it had read of the NAL unit before
   (3709 bytes) for the 17 bytes of the next one - an SPS -, was left with -3692 bytes and read
   on to the end of its memory. So with another SPS or another emulator it is restarted, as for
   another picture size. */
static u8 g_mvdSps[64];
static u32 g_mvdSpsLen = 0;
/* the SPS of the frame in g_h264Buf (NULL: none) */
static const u8* h264Sps(u32 size, u32* len)
{
    const u8* p = g_h264Buf;
    for (u32 i = 0; i + 4 <= size && i < 64; i++)   /* (it is the first NAL unit) */
    {
        if (p[i] != 0 || p[i + 1] != 0 || p[i + 2] != 1) continue;
        if ((p[i + 3] & 0x1F) != 7) return NULL;
        u32 from = i + 3, to = from;
        while (to < size && !(to + 3 <= size && p[to] == 0 && p[to + 1] == 0 && p[to + 2] <= 1)) to++;
        *len = to - from;
        return p + from;
    }
    return NULL;
}
static bool h264Decode(u32 size)
{
    const u16 layout = g_h264Layout;
    const bool top = (layout & LINK_FRAME_TOP) != 0;
    const bool stereo = top && (layout & LINK_FRAME_STEREO);
    const bool bottom = !top || !(layout & LINK_FRAME_NOBOTTOM);
    const int height = (top ? (stereo ? 800 : 400) : 0) + (bottom ? LINK_H264_HEIGHT : 0);
    u32 spsLen = 0;
    const u8* sps = g_h264Key ? h264Sps(size, &spsLen) : NULL;
    if (sps && spsLen > sizeof(g_mvdSps)) spsLen = sizeof(g_mvdSps);
    const bool otherStream = sps && g_mvdSpsLen != 0 &&
                             (g_mvdOtherClient || spsLen != g_mvdSpsLen || memcmp(sps, g_mvdSps, spsLen) != 0);
    if (height != g_mvdHeight || otherStream)
    {
        /* another size: only from a key frame on (the PC starts with one) */
        if (!g_h264Key || !mvdResize(height, otherStream)) { g_h264Errors++; return false; }
    }
    if (sps)
    {
        g_mvdOtherClient = false;
        memcpy(g_mvdSps, sps, spsLen);
        g_mvdSpsLen = spsLen;
    }
    const u8* p = g_h264Buf;
    const u8* end = g_h264Buf + size;
    /* the NAL units, each after a start code 00 00 01 (or 00 00 00 01) */
    const u8* nal = NULL;
    for (const u8* q = p; ; q++)
    {
        bool startCode = q + 3 <= end && q[0] == 0 && q[1] == 0 && q[2] == 1;
        if (startCode || q >= end)
        {
            if (nal)
            {
                const u8* nalEnd = q;
                if (startCode && nalEnd > nal && nalEnd[-1] == 0) nalEnd--;   /* 4-byte code */
                size_t len = (size_t)(nalEnd - nal);
                if (len > 0 && len <= 0x40000)
                {
                    memcpy(g_mvdIn, nal, len);
                    GSPGPU_FlushDataCache(g_mvdIn, len);
                    MVDSTD_ProcessNALUnitOut out;
                    u64 t0 = svcGetSystemTick();
                    Result ret = mvdstdProcessVideoFrame(g_mvdIn, len, 0, &out);
                    g_mvdTicks += svcGetSystemTick() - t0;
                    if (!MVD_CHECKNALUPROC_SUCCESS(ret)) { g_h264Errors++; return false; }
                    if (ret == MVD_STATUS_INCOMPLETEPROCESSING)
                    {
                        static u32 told = 0;   /* (seldom or never: worth knowing, see g_mvdSps) */
                        if (told < 5)
                        {
                            told++;
                            playCheckLog("video: NAL unit %u of %lu bytes not finished, %lu left\n", nal[0] & 0x1F,
                                         (unsigned long)len, (unsigned long)out.remaining_size);
                        }
                    }
                    if (ret != MVD_STATUS_PARAMSET && ret != MVD_STATUS_INCOMPLETEPROCESSING)
                    {
                        g_mvdConfig.physaddr_outdata0 = osConvertVirtToPhys(g_mvdOut);
                        t0 = svcGetSystemTick();
                        /* (libctru's own waiting asks without a pause and without an end) */
                        Result rr = mvdstdRenderVideoFrame(&g_mvdConfig, false);
                        for (int i = 0; rr == MVD_STATUS_BUSY && i < 5000; i++)
                        {
                            svcSleepThread(50000);
                            rr = mvdFrameRendering(0);
                        }
                        g_mvdTicks += svcGetSystemTick() - t0;
                        if (rr != MVD_STATUS_OK) { g_h264Errors++; return false; }
                        GSPGPU_InvalidateDataCache(g_mvdOut, LINK_H264_WIDTH * height * 2);
                        if (g_mvdSkipOut) { g_mvdSkipOut = false; goto nextNal; }
                        u32 no = g_rotWritten + 1;
                        if (ROT_FULL(no)) { g_rotDropped++; goto nextNal; }   /* (see g_rotShownNo) */
                        int slot = (int)(no % ROT_SLOTS);
                        u64 now = osGetTime();
                        /* the parts one after the other: top (left eye, right eye), bottom */
                        const u8* part = g_mvdOut;
                        if (top)
                        {
                            memcpy(g_topImage[slot], part, sizeof(g_topImage[0]));
                            part += sizeof(g_topImage[0]);
                            if (stereo)
                            {
                                memcpy(g_topRight[slot], part, sizeof(g_topRight[0]));
                                part += sizeof(g_topRight[0]);
                            }
                        }
                        const u32 epoch = g_vidEpoch;
                        const int prevSlot = (slot + ROT_SLOTS - 1) % ROT_SLOTS;
                        if (bottom)
                        {
                            memcpy(g_rotImage[slot], part, sizeof(g_rotImage[0]));
                            g_rotBottomOf[slot] = (u8)slot;
                        }
                        else if (g_rotEpoch[prevSlot] == epoch && g_rotWritten != 0)
                            g_rotBottomOf[slot] = g_rotBottomOf[prevSlot];
                        else
                        {
                            /* no bottom screen of this session yet: black, not the last one
                               of the session before */
                            memset(g_rotImage[slot], 0, sizeof(g_rotImage[0]));
                            g_rotBottomOf[slot] = (u8)slot;
                        }
                        g_rotEpoch[slot] = epoch;
                        g_rotH264[slot] = true;
                        if (g_h264Key) g_vidKeyEpoch = epoch;
                        g_topHas[slot] = top;
                        g_topStereo[slot] = stereo;
                        g_rotMade[slot] = now;
                        static u32 lastTs = 0;   /* the same picture again: at once */
                        g_rotDue[slot] = g_h264Ts && g_h264Ts == lastTs ? now
                                       : rotDue(g_h264Ts, now, g_h264Key || g_h264FrameRepaired || g_h264Late);
                        lastTs = g_h264Ts;
                        g_rotSrc[slot] = g_h264Ts;
                        __sync_synchronize();
                        g_rotWritten = no;
                        g_rotMode = true;
                        g_h264Shown++;
                        /* last: the main loop is above this thread and runs at once - it
                           must see g_rotMode already set (else the first H.264 picture after
                           tiles is drawn as a tile picture) */
                        __sync_synchronize();
                        g_decInRing = svcGetSystemTick();
                        LightEvent_Signal(&g_picEvent);
                    }
                }
            }
        nextNal:
            if (q >= end) break;
            nal = q + 3;
            q += 2;
        }
    }
    return true;
}

#define H264_MAX_GROUPS LINK_H264_MAX_PARITY
static u8 g_h264Par[H264_MAX_GROUPS][LINK_H264_PART];
static bool g_h264ParHave[H264_MAX_GROUPS];
static int g_h264Groups = 0;          /* parity packets of this frame (0 = none seen) */
static u32 g_h264LastLen = 0, g_h264SeqBase = 0;
static bool g_h264SeqKnown = false;

/* Reed-Solomon: rebuild up to m missing data packets from the parity packets */
/* Reed-Solomon (see LinkProto.h): rebuilds missing data packets 0..k-1 (`part` bytes each,
   in buf, have[i] = 0 if missing) from the parity rows that arrived. Returns how many it
   rebuilt (their indices in `rebuilt`), 0 if there is not enough parity yet. */
#define RS_MAX_ROWS 15
static int rsRebuild(u8* buf, int part, u8* have, int k, const u8* par, const bool* parHave, int m,
                     int* rebuilt)
{
    if (m <= 0 || m > RS_MAX_ROWS || k <= 0) return 0;
    int miss[RS_MAX_ROWS], rows[RS_MAX_ROWS], e = 0, r = 0;
    for (int i = 0; i < k; i++)
        if (!have[i]) { if (e == RS_MAX_ROWS) return 0; miss[e++] = i; }
    for (int j = 0; j < m && r < e; j++)
        if (parHave[j]) rows[r++] = j;
    if (e == 0 || r < e) return 0;   /* not enough parity yet */

    /* A[r][c] = coefficient of missing packet c in parity row r; invert it */
    u8 A[RS_MAX_ROWS][2 * RS_MAX_ROWS];
    for (int i = 0; i < e; i++)
        for (int c = 0; c < 2 * e; c++)
            A[i][c] = c < e ? linkCauchy(rows[i], miss[c], m) : (c - e == i);
    for (int c = 0; c < e; c++)
    {
        int p = c;
        while (p < e && !A[p][c]) p++;
        if (p == e) return 0;   /* cannot happen with a Cauchy matrix */
        if (p != c)
            for (int x = 0; x < 2 * e; x++) { u8 t = A[p][x]; A[p][x] = A[c][x]; A[c][x] = t; }
        u8 inv = linkGfInv(A[c][c]);
        for (int x = 0; x < 2 * e; x++) A[c][x] = linkGfMul(A[c][x], inv);
        for (int i = 0; i < e; i++)
        {
            if (i == c || !A[i][c]) continue;
            u8 f = A[i][c];
            for (int x = 0; x < 2 * e; x++) A[i][x] ^= linkGfMul(f, A[c][x]);
        }
    }
    /* syndromes: parity minus what the packets that arrived contribute */
    static u8 syn[RS_MAX_ROWS][LINK_FRAME_MAX_BYTES];
    u8 tab[256];
    for (int i = 0; i < e; i++)
    {
        memcpy(syn[i], par + (size_t)rows[i] * part, (size_t)part);
        for (int d = 0; d < k; d++)
        {
            if (!have[d]) continue;
            u8 c = linkCauchy(rows[i], d, m);
            for (int x = 0; x < 256; x++) tab[x] = linkGfMul(c, (u8)x);
            const u8* src = buf + (size_t)d * part;
            for (int b = 0; b < part; b++) syn[i][b] ^= tab[src[b]];
        }
    }
    /* missing packet c = sum over r of inverse[c][r] * syndrome r */
    for (int c = 0; c < e; c++)
    {
        u8* dst = buf + (size_t)miss[c] * part;
        memset(dst, 0, (size_t)part);
        for (int i = 0; i < e; i++)
        {
            u8 f = A[c][e + i];
            if (!f) continue;
            for (int x = 0; x < 256; x++) tab[x] = linkGfMul(f, (u8)x);
            for (int b = 0; b < part; b++) dst[b] ^= tab[syn[i][b]];
        }
        have[miss[c]] = 1;
        rebuilt[c] = miss[c];
    }
    return e;
}

static void h264Repair(void)
{
    int k = g_h264Total, m = g_h264Groups;
    if (m <= 0 || k <= 0 || k > H264_MAX_PARTS) return;
    int rebuilt[RS_MAX_ROWS];
    int e = rsRebuild(g_h264Buf, LINK_H264_PART, g_h264Have, k, &g_h264Par[0][0], g_h264ParHave, m, rebuilt);
    if (e > 0) g_h264FrameRepaired = true;
    for (int c = 0; c < e; c++)
    {
        g_h264Got++;
        g_h264Repaired++;
        if (rebuilt[c] == k - 1) g_h264Size = (u32)rebuilt[c] * LINK_H264_PART + g_h264LastLen;
        if (g_h264SeqKnown) noteVideoSeq(g_h264SeqBase + (u32)rebuilt[c]);   /* as if it arrived */
    }
}

/* The packets between the frame done last (g_h264Frame, closed) and the frame of `fp`: how
   many (0: none - no frame in between was sent, its number was only skipped), from *from on.
   (The last frame's parity may be counted in if none of it came: more, never fewer) */
static s32 h264GapSeqs(const LinkFramePacket* fp, u32* from)
{
    const bool par = (fp->baseSeq & LINK_H264_PARITY) != 0;
    u32 base = par ? fp->seq - (u32)(((fp->baseSeq >> 8) & 0xFFFF) + (fp->baseSeq & 0xF))
                   : fp->seq - ((fp->flags & 0x0FFF) >> LINK_FRAME_INDEX_SHIFT);
    *from = g_h264SeqKnown && g_h264Total > 0 ? g_h264SeqBase + (u32)(g_h264Total + g_h264Groups) : base;
    s32 n = (s32)(base - *from);
    return n > 0 ? n : 0;
}

static void h264Packet(const LinkFramePacket* fp, const u8* data, size_t avail)
{
    if (g_h264Reset)
    {
        g_h264Reset = false;
        g_h264Frame = 0;
        g_h264Open = false;
        g_h264Broken = true;   /* the decoder needs a key frame first */
        g_h264Clean = false;
        g_holdOn = false;
    }
    if (g_h264Open || g_h264Frame != 0)
    {
        s32 d = (s32)(fp->frameId - g_h264Frame);
        /* far back: Azahar was restarted and counts from 1 again */
        if (d < -1000) { g_h264Frame = 0; g_h264Open = false; g_h264Broken = true; g_h264Clean = false; g_holdOn = false; d = 1; }
        if (d < 0) return;   /* a late packet of an older frame */
        /* (the frame that never came, waited for: it is here now, the wait goes on until
           it is complete) */
        const bool awaited = g_holdOn && g_holdMissing && fp->frameId == g_holdFrame;
        u32 gapFrom;
        if (d > 0)
        {
            if (g_h264Open)
            {
                /* never complete: the picture stands until the next key frame */
                if (!g_h264Broken) g_stallSince = osGetTime();
                g_h264Broken = true;
                g_h264Dropped++;
                g_superseded++;
            }
            else if (d > 1 && !(fp->flags & LINK_FRAME_KEY) && !g_h264Broken && h264GapSeqs(fp, &gapFrom) > 0)
            {
                /* a whole frame before this one never came (every packet of it lost, or
                   given up while waiting for it - the PC counts its frames one by one): the
                   ones after it build on it, so as above. (Before, the next one was decoded
                   on a picture that was not the one it was made from.) */
                g_stallSince = osGetTime();
                g_h264Broken = true;
                g_h264Dropped++;
                g_superseded++;
            }
            g_h264Open = false;
            if (!awaited) g_holdOn = false;
        }
    }
    if (!g_h264Open && fp->frameId != g_h264Frame)
    {
        g_h264Frame = fp->frameId;
        g_h264Open = true;
        memset(g_h264Have, 0, sizeof(g_h264Have));
        memset(g_h264ParHave, 0, sizeof(g_h264ParHave));
        g_h264Groups = 0;
        g_h264Got = 0;
        g_h264Total = -1;
        g_h264Size = 0;
        g_h264SeqKnown = false;
        g_h264FrameRepaired = false;
        /* (a frame that waited aside behind one that waited for a packet comes late too) */
        g_h264Late = g_h264FromStash || g_holdOn;
        g_h264Refilled = false;
        g_h264TopSeq = fp->seq;
        g_h264Key = (fp->flags & LINK_FRAME_KEY) != 0;
        g_h264Layout = fp->flags & (LINK_FRAME_TOP | LINK_FRAME_STEREO | LINK_FRAME_NOBOTTOM);
    }
    if (!g_h264Open)
    {
        /* this frame is done already. A parity packet of it still tells how many it had:
           where it ended, for a frame after it that never came (h264Wait) */
        if ((fp->baseSeq & LINK_H264_PARITY) && fp->frameId == g_h264Frame && g_h264Groups == 0 &&
            (int)((fp->baseSeq >> 8) & 0xFFFF) == g_h264Total)
        {
            int groups = (int)((fp->baseSeq >> 4) & 0xF);
            if (groups >= 1 && groups <= H264_MAX_GROUPS) g_h264Groups = groups;
        }
        return;
    }
    u32 idx = (fp->flags & 0x0FFF) >> LINK_FRAME_INDEX_SHIFT;
    u32 len = fp->entryCount;
    if (fp->baseSeq & LINK_H264_PARITY)
    {
        /* a parity packet */
        int parts = (int)((fp->baseSeq >> 8) & 0xFFFF);
        int groups = (int)((fp->baseSeq >> 4) & 0xF);
        int g = (int)(fp->baseSeq & 0xF);   /* parity row j */
        if (parts <= 0 || parts > H264_MAX_PARTS || groups < 1 || groups > H264_MAX_GROUPS || g >= groups ||
            avail < LINK_H264_PART || len > LINK_H264_PART) return;
        memcpy(g_h264Par[g], data, LINK_H264_PART);
        g_h264ParHave[g] = true;
        g_h264Groups = groups;
        g_h264Total = parts;
        g_h264LastLen = len;
        if (!g_h264SeqKnown) { g_h264SeqBase = fp->seq - (u32)(parts + g); g_h264SeqKnown = true; }
    }
    else
    {
        if (idx >= H264_MAX_PARTS || len > avail || len > LINK_H264_PART) return;
        if (!g_h264Have[idx])
        {
            /* it fills a gap behind newer packets of the frame: asked for again (or the WiFi
               swapped two) - the frame comes later than usual */
            if ((s32)(fp->seq - g_h264TopSeq) < 0) { g_h264Refilled = true; g_h264Late = true; }
            u8* dst = g_h264Buf + idx * LINK_H264_PART;
            memcpy(dst, data, len);
            if (len < LINK_H264_PART) memset(dst + len, 0, LINK_H264_PART - len);   /* for the parity */
            g_h264Have[idx] = 1;
            g_h264Got++;
        }
        if (!g_h264SeqKnown) { g_h264SeqBase = fp->seq - idx; g_h264SeqKnown = true; }
        g_h264Ts = fp->baseSeq;   /* data packets: the PC's time of the frame (LinkProto.h) */
        if (fp->flags & LINK_FRAME_LAST)
        {
            g_h264Total = (int)idx + 1;
            g_h264Size = idx * LINK_H264_PART + len;
            g_h264LastLen = len;
        }
    }
    if ((s32)(fp->seq - g_h264TopSeq) > 0) g_h264TopSeq = fp->seq;
    if (g_h264Total > 0 && g_h264Got < g_h264Total) h264Repair();
    if (g_h264Total > 0 && g_h264Got >= g_h264Total && g_h264Size > 0)
    {
        g_h264Open = false;
        /* complete after a packet asked for again came (instead of being given up) */
        const bool saved = (g_holdOn || g_h264Refilled) && nackOn();
        g_holdOn = false;
        /* a frame got lost: wait for a key frame - or, if glitches are allowed, decode on
           (the picture is slightly wrong where it moved until the key frame arrives) */
        if (g_h264Broken && !g_h264Key && !(g_allowGlitch && g_h264Clean)) { g_h264Dropped++; return; }
        if (saved) g_nackSaved++;
        if (g_h264Broken && !g_h264Key) g_h264Glitched++;
        g_mvdTicks = 0;
        g_decInRing = 0;
        u64 t0 = svcGetSystemTick();
        bool ok = h264Decode(g_h264Size);
        if (ok)
        {
            /* with putting it into the ring - up to the signal: the main loop, above this
               thread, draws right after it, and that is not the decoder's time */
            u64 all = (g_decInRing > t0 ? g_decInRing : svcGetSystemTick()) - t0;
            g_decN++;
            g_decSum += g_mvdTicks;
            g_decAllSum += all;
            if (g_mvdTicks > g_decMax) g_decMax = g_mvdTicks;
            if (all > g_decAllMax) g_decAllMax = all;
        }
        /* once a minute into the check log (the statistics the PC asks for have a fixed
           layout: these would change it). Only the log's buffer - no SD card here. */
        static u64 lastLog = 0;
        u64 tl = osGetTime();
        if (!lastLog) lastLog = tl;
        else if (tl - lastLog >= 60000 && (g_decN || g_superseded))
        {
            const u64 perUs = SYSCLOCK_ARM11 / 1000000;
            u32 n = g_decN ? g_decN : 1;
            playCheckLog("video: %lu frames decoded, decoder %lu us on average (longest %lu us), with the copy %lu us "
                         "(longest %lu us); %lu frames given up as the next one began; packets asked for again: "
                         "%s%lu requests (%lu packets), frames complete by a packet that came again %lu, given up "
                         "after waiting %lu, round trip %lu us\n",
                         (unsigned long)g_decN, (unsigned long)(g_decSum / perUs / n), (unsigned long)(g_decMax / perUs),
                         (unsigned long)(g_decAllSum / perUs / n), (unsigned long)(g_decAllMax / perUs),
                         (unsigned long)g_superseded, nackOn() ? "" : "(not by this PC) ",
                         (unsigned long)g_nackSent, (unsigned long)g_nackSeqs, (unsigned long)g_nackSaved,
                         (unsigned long)g_nackGaveUp, (unsigned long)g_rttAvgUs);
            /* the picture timing (which setting, the wait it uses now, the PC's picture
               interval; how often the ring was full, the lock moved earlier, the timing
               started over) - to tell the settings apart in later logs */
            playCheckLog("network: longest pass of the buttons' thread %lu ms, WiFi strength at least %d of 3\n",
                         (unsigned long)g_socInputMax, g_wifiMin <= 3 ? (int)g_wifiMin : -1);
            g_socInputMax = 0;
            g_wifiMin = 255;
            playCheckLog("video: picture timing %s, wait %ld ms, pictures %lu ms apart; ring full %lu, moved earlier %lu, "
                         "started over %lu, dropped (ring) %lu\n", g_smoothPic ? "smooth" : g_fastPic ? "fast" : "even",
                         (long)g_rotWaitNow, (unsigned long)g_rotIvl, (unsigned long)g_rotQueueFull,
                         (unsigned long)g_rotAdvances, (unsigned long)g_rotRebase, (unsigned long)g_rotDropped);
            g_rotQueueFull = g_rotAdvances = g_rotDropped = 0;
            lastLog = tl;
            g_decN = g_superseded = 0;
            g_nackSent = g_nackSeqs = g_nackSaved = g_nackGaveUp = 0;
            g_decSum = g_decMax = g_decAllSum = g_decAllMax = 0;
        }
        if (!ok)
        {
            if (!g_h264Broken) g_stallSince = osGetTime();
            g_h264Broken = true;
        }
        else if (g_h264Key)
        {
            if (g_h264Broken && g_stallSince)
            {
                u32 ms = (u32)(osGetTime() - g_stallSince);
                g_stallCount++;
                g_stallTotalMs += ms;
                if (ms > g_stallMaxMs) g_stallMaxMs = ms;
            }
            g_stallSince = 0;
            g_h264Broken = false;
            g_h264Clean = true;
        }
    }
}

/* ---- the picture packets: one thread only takes them from the socket (quickly, at
   a high priority, so the small socket buffer never runs over while a frame is
   decoded), the other decodes them ---- */
#define VRING 384
#define VSLOT 1424
static u8 g_vring[VRING][VSLOT];
static u16 g_vringLen[VRING];
static volatile u32 g_vringHead = 0, g_vringTail = 0;   /* written by receiver / decoder */
/* receiver -> decoder: packets are in the ring. The decoder used to look every 1 ms - up to
   1 ms more delay per picture, and 1000 wake-ups a second even with nothing coming */
static LightEvent g_vringEvent;

static void videoRecvThread(void* arg)
{
    (void)arg;
    u32 gen = g_sockGen;   /* (the buffer size is read in openUdpSocket, also after a restart) */
    while (g_running)
    {
        /* the socket work of this round holds a pass (see socEnter): a restart of the socket
           service waits for it, and none starts while one is in progress */
        if (!socEnter(SOCW_VIDEO, "picture packets")) { svcSleepThread(20000000); continue; }
        static u64 vidRetryAt = 0;
        if (gen != g_sockGen || (g_videoFd < 0 && osGetTime() - vidRetryAt >= 100))
        {
            vidRetryAt = osGetTime();
            gen = g_sockGen;
            if (g_videoFd >= 0) close(g_videoFd);
            g_videoFd = openUdpSocket(LINK_VIDEO_PORT, 128 * 1024);
        }
        /* big transfer or SD card write: leave the socket service alone, even
           if packets keep coming (they wait in the buffer or get resent) */
        if (g_bulkActive) { socLeave(SOCW_VIDEO); svcSleepThread(20000000); continue; }
        int got = 0;
        bool pushed = false;
        while (got < 64 && !g_netPause)
        {
            u32 head = g_vringHead;
            u32 next = (head + 1) % VRING;
            static u8 spill[VSLOT];
            bool full = next == __atomic_load_n(&g_vringTail, __ATOMIC_ACQUIRE);
            u8* dst = full ? spill : g_vring[head];
            struct sockaddr_in vfrom;
            socklen_t vflen = sizeof(vfrom);
            ssize_t n = recvfrom(g_videoFd, dst, VSLOT, 0, (struct sockaddr*)&vfrom, &vflen);
            if (n <= 0) break;
            got++;
            if (n == 8 || n == 16)
            {
                /* the PC's echo of an input packet: how long the round trip took */
                u32 msg[4];
                memcpy(msg, dst, (size_t)n);
                if (msg[0] == LINK_ECHO_MAGIC)
                {
                    u64 sent = g_inSentTick[msg[1] & 255];
                    u64 nowT = svcGetSystemTick();
                    u64 us = sent ? (nowT - sent) * 1000000ULL / SYSCLOCK_ARM11 : 0;
                    if (sent && us < 2000000)
                    {
                        g_rttCount++;
                        g_rttSumUs += (u32)us;
                        if (us > g_rttMaxUs) g_rttMaxUs = (u32)us;
                        /* smoothed, for how long a frame waits for packets asked for again
                           (one held-up echo must not stretch it much: capped at 50 ms) */
                        {
                            u32 u = us > 50000 ? 50000 : (u32)us;
                            u32 a = g_rttAvgUs;
                            g_rttAvgUs = a ? (a * 7 + u) / 8 : u;
                        }
                        if (n == 16)
                        {
                            /* the PC's clock at about half the round trip: their offset. The
                               quickest round trip of the last seconds is the most exact */
                            u32 rtt = (u32)(us / 1000);
                            u64 nowMs = nowT / (SYSCLOCK_ARM11 / 1000);
                            if (rtt <= g_clockBestRtt || nowMs - g_clockBestAt > 5000)
                            {
                                g_clockBestRtt = rtt;
                                g_clockBestAt = nowMs;
                                u32 sentMs = (u32)(sent / (SYSCLOCK_ARM11 / 1000));
                                g_clockOff = msg[2] - (sentMs + rtt / 2);
                                g_clockKnown = true;
                            }
                            g_emuOff = msg[3];
                        }
                    }
                    continue;
                }
            }
            /* a picture from the emulator that is not the active one (both connected, just
               switched): not ours to show */
            {
                u16 ap = g_activeUdpPort;
                if (ap && vfrom.sin_port != ap) continue;
            }
            if ((size_t)n >= sizeof(LinkFramePacket))
            {
                /* receipts at once, not only after decoding - but only for packets that will
                   be used: one dropped here and confirmed anyway would stay wrong on the
                   screen (the PC thinks the 3DS has it) */
                LinkFramePacket fp;
                memcpy(&fp, dst, sizeof(fp));
                g_lastVideoTime = osGetTime();
                bool tiles = fp.magic == LINK_FRAME_MAGIC || fp.magic == LINK_FRAMEZ_MAGIC || fp.magic == LINK_FRAMEZX_MAGIC;
                if (tiles)
                {
                    /* tiles of an older frame than one already here (held up on the way): their
                       content is outdated - drawing them would bring back bits of an earlier
                       picture. Not confirmed, so the PC sends what is current there again. */
                    static u32 newest = 0;
                    static bool haveNewest = false;
                    if (g_rxNewest) { g_rxNewest = false; haveNewest = false; }
                    if (haveNewest && (s32)(fp.frameId - newest) < 0 && (s32)(fp.frameId - newest) > -50)   /* (far back: Azahar started over) */
                    {
                        g_tileStale++;
                        continue;
                    }
                    newest = fp.frameId;
                    haveNewest = true;
                }
                /* a gap in the H.264 packets: asked for again at once (also when this one
                   is dropped below - asking for more would not help there) */
                if (fp.magic == LINK_H264_MAGIC) rxH264(&fp);
                if (full) { g_vidOverruns++; continue; }   /* the decoder is far behind */
                if (fp.magic == LINK_H264_MAGIC || tiles) noteVideoSeq(fp.seq);
            }
            if (full) { g_vidOverruns++; continue; }   /* the decoder is far behind */
            g_vringLen[head] = (u16)n;
            __atomic_store_n(&g_vringHead, next, __ATOMIC_RELEASE);
            pushed = true;
        }
        socLeave(SOCW_VIDEO);   /* (no socket call below) */
        if (pushed) LightEvent_Signal(&g_vringEvent);   /* the decoder at once, not at its next look */
        rxTailCheck();
        /* nothing (more) there: sleep in our own thread (never block inside the
           shared socket service, see sendAll). 0.5 ms while pictures come (within the last
           second), else 5 ms: each look is a question to the socket service, which all the
           threads share - 2000 a second for nothing slowed the others (input, commands) */
        if (got == 0)
        {
            u64 lv = g_lastVideoTime;
            /* (0.5 ms only within a picture; between two of them 1 ms) */
            const u64 age = lv ? osGetTime() - lv : 1000000;
            svcSleepThread(age < 4 ? 500000 : age < 1000 ? 1000000 : 5000000);
        }
    }
}

/* ---- tiles: a frame's packets, kept for the Reed-Solomon repair ---- */
static u8 g_tpBuf[LINK_TILE_MAX_PACKETS_TOP * LINK_FRAME_MAX_BYTES];
static u8 g_tpHave[LINK_TILE_MAX_PACKETS_TOP];
static u8 g_tpPar[LINK_TILE_MAX_PARITY * LINK_FRAME_MAX_BYTES];
static bool g_tpParHave[LINK_TILE_MAX_PARITY];
static u32 g_tpFrame = 0;
static int g_tpK = -1, g_tpM = 0;
/* the frame being put together (and g_tfCur, above) */
static bool g_tfOpen = false, g_tfHaveLast = false;
static u32 g_tfLastSeq = 0, g_tfBaseSeq = 0;
static u64 g_tfLastPresent = 0;

static void tpReset(u32 frameId)
{
    g_tpFrame = frameId;
    g_tpK = -1;
    g_tpM = 0;
    memset(g_tpHave, 0, sizeof(g_tpHave));
    memset(g_tpParHave, 0, sizeof(g_tpParHave));
}

/* one packet of tiles (arrived, or rebuilt): draw it, and show the frame once consistent */
static void tileData(const u8* buf, size_t n)
{
    LinkFramePacket fp;
    memcpy(&fp, buf, sizeof(fp));
    if (fp.frameId != g_tfCur)
    {
        /* a frame that never became consistent is simply not shown;
           its lost parts are repeated in a later frame */
        g_tfCur = fp.frameId;
        g_tfHaveLast = false;
    }
    if (g_tfLastPresent == 0) g_tfLastPresent = osGetTime();
    g_tfOpen = true;

    const u8* p = buf + sizeof(fp);
    const u8* end = buf + n;
    /* read the size once: it may change (other emulator) while we decode */
    const int vw = g_vidW, vh = g_vidH;
    const int tilesX = vw / 8, tilesY = vh / 8;
    for (u32 e = 0; e < fp.entryCount; e++)
    {
        if (p + 2 > end) break;
        u16 head;
        memcpy(&head, p, 2);
        p += 2;
        int idx = head & LINK_TILE_INDEX_MASK;
        int type = head >> LINK_TILE_TYPE_SHIFT;
        int screen = (head >> LINK_TILE_SCREEN_SHIFT) & LINK_TILE_SCREEN_MASK;
        int size = tilePayloadSize(type);
        if (size < 0 || p + size > end) break;
        if (type == LINK_TILE_META)
        {
            if (idx == LINK_TILE_META_TIME) memcpy(&g_tileTs, p, 4);   /* when the PC made the picture */
            else if (idx == LINK_TILE_META_LAYOUT)
            {
                memcpy(&g_tileLayout, p, 4);
                g_tileBc1 = (g_tileLayout & LINK_FRAME_BC1) != 0;
            }
            p += size;
            continue;
        }
        if (screen != LINK_TILE_SCREEN_BOTTOM)
        {
            /* the top screen (its left or right eye) */
            if (screen > LINK_TILE_SCREEN_RIGHT || idx >= LINK_TOP_TILES) break;
            decodeTopTile(type, p, idx, screen == LINK_TILE_SCREEN_RIGHT ? 1 : 0);
            p += size;
            continue;
        }
        if (idx >= tilesX * tilesY) break;
        decodeTile(type, p, (idx % tilesX) * 8, (idx / tilesX) * 8, vw);
        p += size;
    }
    markReceived(fp.seq);

    if (fp.flags & LINK_FRAME_LAST)
    {
        g_tfHaveLast = true;
        g_tfLastSeq = fp.seq;
        g_tfBaseSeq = fp.baseSeq;
    }
    if (g_tfHaveLast && haveAll(g_tfBaseSeq, g_tfLastSeq))
    {
        presentFrame();
        g_tfOpen = false;
        g_tfHaveLast = false;
        g_tfLastPresent = osGetTime();
    }
}

/* a packet of tiles, packed (LINK_FRAMEZ_MAGIC) or not */
static void tileDataAny(const u8* buf, size_t n)
{
    LinkFramePacket fp;
    memcpy(&fp, buf, sizeof(fp));
    if (fp.magic != LINK_FRAMEZ_MAGIC && fp.magic != LINK_FRAMEZX_MAGIC)
    {
        tileData(buf, n);
        return;
    }
    static u8 un[sizeof(LinkFramePacket) + 4096];
    /* MDFX: also the packed size (a rebuilt packet is zero-padded, LZ4 needs the exact size) */
    const bool x = fp.magic == LINK_FRAMEZX_MAGIC;
    const size_t head = sizeof(fp) + (x ? 4 : 2);
    if (n < head) return;
    u16 rawLen, packed = (u16)(n - head);
    memcpy(&rawLen, buf + sizeof(fp), 2);
    if (x) memcpy(&packed, buf + sizeof(fp) + 2, 2);
    if (rawLen > 4096 || head + packed > n) return;
    int got = LZ4_decompress_safe((const char*)buf + head, (char*)un + sizeof(fp), (int)packed, 4096);
    if (got != (int)rawLen) return;
    fp.magic = LINK_FRAME_MAGIC;
    memcpy(un, &fp, sizeof(fp));
    tileData(un, sizeof(fp) + (size_t)got);
}

/* packets of the current frame got lost: rebuild them from the parity if it suffices */
static void tileRepair(u32 seqBase)
{
    if (g_tpK <= 0 || g_tpM <= 0) return;
    int rebuilt[RS_MAX_ROWS];
    int e = rsRebuild(g_tpBuf, LINK_FRAME_MAX_BYTES, g_tpHave, g_tpK, g_tpPar, g_tpParHave, g_tpM, rebuilt);
    for (int c = 0; c < e; c++)
    {
        const u8* pk = g_tpBuf + (size_t)rebuilt[c] * LINK_FRAME_MAX_BYTES;
        LinkFramePacket fp;
        memcpy(&fp, pk, sizeof(fp));
        /* a sane packet of this frame (else the parity was not for these packets) */
        if ((fp.magic != LINK_FRAME_MAGIC && fp.magic != LINK_FRAMEZ_MAGIC && fp.magic != LINK_FRAMEZX_MAGIC) ||
            fp.frameId != g_tpFrame ||
            fp.seq != seqBase + (u32)rebuilt[c])
            continue;
        g_tileRebuilt++;
        g_tpRepaired = fp.frameId;   /* its picture is not counted for the wait (rotDue) */
        noteVideoSeq(fp.seq);   /* confirmed as if it had arrived */
        tileDataAny(pk, LINK_FRAME_MAX_BYTES);
    }
}

/* ---- H.264: a frame with a gap waits for the packets asked for again ----
   Before, a frame was given up the moment the next frame's first packet came, and the
   picture stood until a key frame (40-160 ms, every ~30 s in 60 fps games). Now, if the PC
   sends packets again (LINK_VIDCAP_NACK), it waits a little longer: the packets of the next
   frames wait aside meanwhile (in order - frames are decoded one after the other), the ones
   of the waiting frame itself go in at once. */
#define STASH 192   /* packets that can wait aside (more: the waiting frame is given up) */
static u8 g_stash[STASH][VSLOT];
static u16 g_stashLen[STASH];      /* 0: taken already */
static int g_stashN = 0;           /* entries, in the order they came */
static int g_stashFirst = 0;       /* the ones before it are all taken */
static bool g_holdDone = false;
static u64 g_holdAskAt = 0;        /* when to ask once more (the request or the answer got lost) */
static bool g_holdAsked = false;
static bool g_holdScan = false;    /* packets of the waiting frame among the ones aside: take them */

/* how long a frame waits: about three round trips (the request, the PC's answer, room for a
   late one), 15 to 30 ms - well inside the display's own wait for late pictures (rotDue: at
   most 50 ms), so the pacing is not thrown off */
static u32 holdMs(void)
{
    u32 r = (g_rttAvgUs + 999) / 1000;
    u32 ms = g_rttAvgUs ? 3 * r + 5 : 25;
    return ms < 15 ? 15 : ms > 30 ? 30 : ms;
}

static void stashClear(void)
{
    g_stashN = g_stashFirst = 0;
}

static inline int stashFree(void)
{
    return STASH - (g_stashN - g_stashFirst);
}

static bool stashAdd(const u8* p, size_t n)
{
    if (g_stashN == STASH && g_stashFirst > 0)
    {
        /* (rare: only while one waits behind another) */
        int keep = g_stashN - g_stashFirst;
        memmove(g_stash[0], g_stash[g_stashFirst], (size_t)keep * VSLOT);
        memmove(g_stashLen, g_stashLen + g_stashFirst, (size_t)keep * sizeof(g_stashLen[0]));
        g_stashN = keep;
        g_stashFirst = 0;
    }
    if (g_stashN >= STASH) return false;
    memcpy(g_stash[g_stashN], p, n);
    g_stashLen[g_stashN] = (u16)n;
    g_stashN++;
    return true;
}

static void stashTake(int i)
{
    g_stashLen[i] = 0;
    while (g_stashFirst < g_stashN && !g_stashLen[g_stashFirst]) g_stashFirst++;
    if (g_stashFirst == g_stashN) stashClear();
}

/* A packet of a newer frame came while the current one still misses packets - or a frame
   came after one that never came at all (all of its packets lost: the receiver asked for
   them when it saw the gap). True: it waits aside (the frame before it waits for packets
   asked for again); false: on as before (the frame is given up by h264Packet) */
static bool h264Wait(const LinkFramePacket* fp)
{
    if (g_h264Reset) { stashClear(); g_holdOn = false; return false; }   /* (h264Packet starts anew) */
    if (!nackOn()) return false;
    if (g_holdOn)
    {
        /* the frame that waits goes in, the newer ones aside */
        s32 dh = (s32)(fp->frameId - g_holdFrame);
        return dh > 0 && dh <= 1000;
    }
    if (!g_h264Open && g_h264Frame == 0) return false;
    s32 d = (s32)(fp->frameId - g_h264Frame);
    if (d <= 0 || d > 1000) return false;
    u32 want = g_h264Frame;
    bool missing = false;
    if (!g_h264Open)
    {
        /* the frame before it is complete: waits only if one in between is missing as a
           whole (not for a key frame - it needs nothing before it - nor while the picture
           waits for one anyway) */
        if (d < 2 || (fp->flags & LINK_FRAME_KEY) || g_h264Broken) return false;
        want = g_h264Frame + 1;
        missing = true;
    }
    {
        if (g_holdDone && g_holdFrame == want) return false;   /* it waited already */
        if (missing)
        {
            /* its packets: between the last one of the frame before (as far as known) and
               the first one of this frame - the last 32 of them at most */
            u32 from;
            s32 n = h264GapSeqs(fp, &from);
            /* no packet between them: nothing was sent of a frame in between (its number
               was skipped on the PC) - nothing to wait for */
            if (n <= 0) return false;
            const u32 base = from + (u32)n;
            if (n > 32) { from = base - 32; n = 32; }
            g_holdMissFrom = from;
            g_holdMissN = n > 0 ? (int)n : 0;
        }
        g_holdMissing = missing;
        u64 now = osGetTime();
        u32 hold = holdMs();
        u32 r = (g_rttAvgUs + 999) / 1000;
        u32 ask = g_rttAvgUs ? 2 * r + 2 : 12;
        if (ask < 8) ask = 8;
        g_holdOn = true;
        g_holdDone = true;
        g_holdFrame = want;
        g_holdUntil = now + hold;
        g_holdAskAt = now + ask;
        /* (asking again only makes sense if the answer can still come in time) */
        g_holdAsked = ask + (r ? r : 8) + 2 > hold;
        g_holdScan = true;
        g_h264Late = true;   /* not counted for the display's wait (rotDue) */
    }
    return true;
}

/* the second (and last) round: ask for what the waiting frame still misses. The receiver
   asked the first time, the moment it saw the gap */
static void h264AskAgain(void)
{
    g_holdAsked = true;
    if (g_holdMissing)
    {
        /* the frame that never came: still nothing of it - all of it again; part of it
           came: on as below */
        if (!(g_h264Open && g_h264Frame == g_holdFrame))
        {
            if (g_holdMissN > 0)
                nackPush(g_holdMissFrom, g_holdMissN >= 32 ? 0xFFFFFFFFu : (1u << g_holdMissN) - 1, 0, 0);
            return;
        }
    }
    if (!g_h264SeqKnown) return;
    int hi = -1;   /* the last data packet there */
    for (int i = 0; i < H264_MAX_PARTS; i++)
        if (g_h264Have[i]) hi = i;
    int k = g_h264Total > 0 ? g_h264Total : hi + 1;
    u32 first = 0, mask = 0;
    bool any = false;
    for (int i = 0; i < k; i++)
    {
        if (g_h264Have[i]) continue;
        if (!any) { first = (u32)i; any = true; }
        if ((u32)i - first < 32) mask |= 1u << ((u32)i - first);
    }
    if (any) nackPush(g_h264SeqBase + first, mask, 0, 0);
    /* how many packets it has is not known: the rest of it too */
    if (g_h264Total <= 0) nackPush(g_h264SeqBase + (u32)(hi + 1), 0, g_h264Frame, LINK_NACK_TAIL);
}

static void videoThread(void* arg)
{
    (void)arg;
    static u8 buf[VSLOT];

    while (g_running)
    {
        ssize_t n = 0;
        int fromStash = -1;
        if (g_holdOn)
        {
            u64 now = osGetTime();
            /* the time is over, or no room for what comes meanwhile: the frame is given up
               (as before, only later) - the ones aside follow */
            if (now >= g_holdUntil || stashFree() == 0) { g_holdOn = false; g_nackGaveUp++; }
            else if (!g_holdAsked && now >= g_holdAskAt) h264AskAgain();
        }
        if (g_holdOn && g_holdScan)
        {
            /* packets of the waiting frame that came in among the ones aside (it waited
               before: a packet asked for again came behind the next frame's): in at once */
            g_holdScan = false;
            for (int i = g_stashFirst; i < g_stashN && g_holdOn && !g_h264Reset; i++)
            {
                if (!g_stashLen[i]) continue;
                LinkFramePacket sp;
                memcpy(&sp, g_stash[i], sizeof(sp));
                if ((s32)(sp.frameId - g_holdFrame) > 0) continue;
                int len = g_stashLen[i];
                stashTake(i);
                h264Packet(&sp, g_stash[i] + sizeof(sp), (size_t)len - sizeof(sp));
            }
            continue;
        }
        if (!g_holdOn && g_stashN > g_stashFirst)
        {
            /* the ones that waited aside first, in the order they came */
            fromStash = g_stashFirst;
            n = g_stashLen[fromStash];
            memcpy(buf, g_stash[fromStash], (size_t)n);
        }
        else
        {
            u32 tail = g_vringTail;
            if (tail != __atomic_load_n(&g_vringHead, __ATOMIC_ACQUIRE))
            {
                n = g_vringLen[tail];
                memcpy(buf, g_vring[tail], (size_t)n);
                __atomic_store_n(&g_vringTail, (tail + 1) % VRING, __ATOMIC_RELEASE);
            }
        }
        if (n <= 0)
        {
            /* safety net: never freeze, even if consistency cannot be reached */
            if (g_tfOpen && osGetTime() - g_tfLastPresent > 250)
            {
                g_tileForced++;
                presentFrame();
                g_tfOpen = false;
                g_tfLastPresent = osGetTime();
            }
            /* woken by the receiver as soon as packets are there; the 5 ms only for the
               safety net above (big transfer: the receiver stands still anyway) - and while a
               frame waits for packets asked for again, until its time is over */
            s64 waitNs = 5000000;
            if (g_holdOn)
            {
                u64 now = osGetTime();
                u64 until = !g_holdAsked && g_holdAskAt < g_holdUntil ? g_holdAskAt : g_holdUntil;
                s64 left = until > now ? (s64)(until - now) * 1000000 : 0;
                if (left < waitNs) waitNs = left > 500000 ? left : 500000;
            }
            if (g_bulkActive) svcSleepThread(20000000);
            else LightEvent_WaitTimeout(&g_vringEvent, waitNs);
            continue;
        }
        if ((size_t)n < sizeof(LinkFramePacket)) continue;
        LinkFramePacket fp;
        memcpy(&fp, buf, sizeof(fp));
        if (fp.magic == LINK_H264_MAGIC)
        {
            if (g_mvdReady && h264Wait(&fp))
            {
                /* it waits aside (one taken from there stays where it is, first in line) */
                if (fromStash < 0 && !stashAdd(buf, (size_t)n)) g_vidOverruns++;   /* (cannot happen: room is checked above) */
                continue;
            }
            if (fromStash >= 0) stashTake(fromStash);
            g_h264FromStash = fromStash >= 0;
            if (g_mvdReady) h264Packet(&fp, buf + sizeof(fp), (size_t)n - sizeof(fp));
            g_h264FromStash = false;
            continue;
        }
        /* no H.264 any more (tiles): whatever waited aside belongs to a picture gone by */
        if (g_stashN) stashClear();
        g_holdOn = false;
        /* a new emulator session: its frame numbers start anew (else nothing would be repaired
           until they pass the old ones) */
        if (g_tpRestart) { g_tpRestart = false; tpReset(0); }
        if (fp.magic == LINK_TILEPAR_MAGIC)
        {
            /* parity for the tiles of frame fp.frameId */
            int k = (int)((fp.baseSeq >> 8) & 0xFFFF), m = (int)((fp.baseSeq >> 4) & 0xF), j = (int)(fp.baseSeq & 0xF);
            if (k <= 0 || k > LINK_TILE_MAX_PACKETS_TOP || m <= 0 || m > LINK_TILE_MAX_PARITY || j >= m ||
                (size_t)n < sizeof(fp) + LINK_FRAME_MAX_BYTES)
                continue;
            if (fp.frameId != g_tpFrame)
            {
                if ((s32)(fp.frameId - g_tpFrame) < 0 && g_tpFrame != 0) continue;   /* an older frame */
                tpReset(fp.frameId);
            }
            g_tpK = k;
            g_tpM = m;
            memcpy(g_tpPar + (size_t)j * LINK_FRAME_MAX_BYTES, buf + sizeof(fp), LINK_FRAME_MAX_BYTES);
            g_tpParHave[j] = true;
            tileRepair(fp.seq);
            continue;
        }
        if (fp.magic != LINK_FRAME_MAGIC && fp.magic != LINK_FRAMEZ_MAGIC && fp.magic != LINK_FRAMEZX_MAGIC) continue;
        g_rotMode = false;   /* tiles again */

        /* keep it for a repair of the frame */
        u32 idx = (fp.flags & 0x7FFF) >> LINK_FRAME_INDEX_SHIFT;
        if (fp.frameId != g_tpFrame && (s32)(fp.frameId - g_tpFrame) > 0) tpReset(fp.frameId);
        else if (fp.frameId != g_tpFrame && g_tpFrame == 0) tpReset(fp.frameId);
        if (fp.frameId == g_tpFrame && idx < LINK_TILE_MAX_PACKETS_TOP && (size_t)n <= LINK_FRAME_MAX_BYTES)
        {
            u8* dst = g_tpBuf + (size_t)idx * LINK_FRAME_MAX_BYTES;
            memcpy(dst, buf, (size_t)n);
            memset(dst + n, 0, LINK_FRAME_MAX_BYTES - (size_t)n);
            g_tpHave[idx] = 1;
        }
        tileDataAny(buf, (size_t)n);
        if (fp.frameId == g_tpFrame) tileRepair(fp.seq - idx);
    }
}

/* ------------------------------------------------------------------ */
/* input thread: samples HID every 1 ms and sends it straight away     */

typedef struct
{
    u32 keys;
    touchPosition touch;
    bool dsTouch;
    u16 dsX, dsY;
    bool haveUdpPeer;
} InputState;

static InputState g_input;    /* snapshot for the UI, guarded by g_lock */
static int g_udpFd = -1;

static bool mapTouch(u16 px, u16 py, bool zoom, u16* dx, u16* dy)
{
    if (zoom)
    {
        /* 320x240 -> 256x192 (factor 0.8) */
        int x = px * 4 / 5, y = py * 4 / 5;
        if (x > 255) x = 255;
        if (y > 191) y = 191;
        *dx = (u16)x;
        *dy = (u16)y;
        return true;
    }
    int x = (int)px - LINK_DS_OFFSET_X, y = (int)py - LINK_DS_OFFSET_Y;
    if (x < 0 || x >= 256 || y < 0 || y >= 192) return false;
    *dx = (u16)x;
    *dy = (u16)y;
    return true;
}

/* the main loop standing still: it says where it is (g_mainStage) and when it last went
   round (g_mainBeat); the input thread notes a stand still, the main loop writes it to
   activity-check.txt afterwards */
static volatile u64 g_mainBeat = 0;
static volatile u64 g_inputBeat = 0;            /* the input thread, watched by the state thread */
static const char* volatile g_inputStage = "start";
static const char* volatile g_inStallStage = NULL;
static volatile u64 g_inStallFrom = 0;
static volatile bool g_arcHistBusy = false;    /* the Activity Log entries are being read */
static const char* volatile g_mainStage = "start";
static const char* volatile g_stallStage = NULL;
static volatile u64 g_stallFrom = 0;
#define STAGE(s) (g_mainStage = (s))

/* Fast forward: held as ever (ZL + ZR; in DS and GBA games ZR alone too), or tapped twice - then
   it stays on until the next tap, the end of the game, another emulator or the lid. Takes the
   keys out of `keys` that the PC must not see. (the input thread, every round) */
static bool fastForwardKeys(bool both, u32 held, u32* keys)
{
    static bool was = false, latched = false, ignore = false, shortTap = false;
    static u64 pressedAt = 0, releasedAt = 0, lastRound = 0;
    static u32 client = 0;
    const u64 now = osGetTime();
    const bool azahar = g_client == LINK_CLIENT_AZAHAR;
    const bool down = both || (!azahar && (held & KEY_ZR));
    if (client != g_client || now - lastRound > 1000)
    {
        /* another emulator, or no connection meanwhile */
        client = g_client;
        latched = shortTap = false;
    }
    lastRound = now;
    if (!g_ffTap || !g_gameStarted || g_lidClosed) latched = shortTap = false;
    if (down && !was)
    {
        pressedAt = now;
        if (latched) { latched = false; ignore = true; }   /* this tap only ends it */
        else if (g_ffTap && shortTap && now - releasedAt <= 350) latched = true;
    }
    else if (!down && was)
    {
        shortTap = !ignore && !latched && now - pressedAt <= 300;
        ignore = false;
        releasedAt = now;
    }
    was = down;
    if (ignore) *keys &= ~(u32)KEY_ZR;   /* (melonDS and mGBA take ZR themselves) */
    /* DS games: ZL alone swaps the screens - a moment later, in case ZR follows (nobody hits
       both in the same millisecond) */
    static u64 zlAt = 0;
    if (!(held & KEY_ZL)) zlAt = 0;
    else if (!zlAt) zlAt = now;
    if (!azahar && zlAt && now - zlAt < 50) *keys &= ~(u32)KEY_ZL;
    return latched || (down && !ignore);
}

static void inputThread(void* arg)
{
    (void)arg;
    /* the UDP address of each emulator (CI); the active one gets the buttons */
    struct sockaddr_in peers[NCLIENTS];
    bool havePeers[NCLIENTS] = { false, false, false };
    u64 lastHellos[NCLIENTS] = { 0, 0, 0 };
    u32 idleId = 0;
    u64 lastIdleSend = 0;
    struct sockaddr_in peer;
    bool havePeer = false;
    u32 packetId = 0;
    bool cstickUpWas = false;
    u32 prevHeld = 0;
    int heloCheck = 0;
    u64 upSince[32];          /* per key: since when it is released */
    for (int i = 0; i < 32; i++) upSince[i] = 0;
    u32 gen = g_sockGen;
    LinkInputPacket lastSent;
    memset(&lastSent, 0, sizeof(lastSent));
    u64 lastSendTime = 0;
    int repeatSends = 0;

    while (g_running)
    {
        u64 start = osGetTime();
        /* this round's socket calls hold a pass (see socEnter); given back before the sleep.
           Without one (the socket service being restarted, or waiting for it after waking)
           the buttons are still read - the menus here answer - only nothing goes out */
        const bool pass = socEnter(SOCW_INPUT, "buttons");
        /* Connected, but no datagram from any PC for 3 s (they say hello once a second): the
           socket is dead - made anew. After waking up without a socket restart (an emulator
           got back in on the old connection first) the buttons once never reached either PC
           again until the app was restarted (12.12.). */
        static u64 lastUdpIn = 0;
        static u32 udpRenewed = 0;
        bool udpDead = false;
        {
            u64 tn = osGetTime();
            bool anyConn = anyConnected();
            if (!anyConn || g_bulkActive || !lastUdpIn) lastUdpIn = tn;
            else if (tn - lastUdpIn > 3000) { udpDead = true; lastUdpIn = tn; }
        }
        static u64 udpRetryAt = 0;
        bool udpRetry = g_udpFd < 0 && osGetTime() - udpRetryAt >= 100;
        if (pass && (gen != g_sockGen || udpDead || udpRetry))
        {
            udpRetryAt = osGetTime();
            /* woke up: new socket, melonDS says hello again */
            if (udpDead) playCheckLog("input: no datagram from the PC for 3 s while connected - socket made anew (%lu)\n",
                                      (unsigned long)++udpRenewed);
            gen = g_sockGen;
            g_socWhat[SOCW_INPUT] = "socket for the buttons anew";
            if (g_udpFd >= 0) close(g_udpFd);
            g_udpFd = openUdpSocket(LINK_UDP_PORT, 0);
            markInputPriority(g_udpFd);
            havePeer = false;
        }

        g_inputBeat = osGetTime();
        g_inputStage = "keys";
        hidScanInput();
        u32 held = hidKeysHeld();
        {
            /* it stood still: the main loop read the buttons meanwhile - none of them twice */
            static u64 lastRound = 0;
            const u64 tr = osGetTime();
            if (lastRound && (s64)(tr - lastRound) > 500) prevHeld = held;
            lastRound = tr;
        }
        {
            u64 beat = g_mainBeat;
            if (beat && !g_stallStage && (s64)(osGetTime() - beat) > 500) { g_stallFrom = beat; g_stallStage = g_mainStage; }
        }

        /* the 3DS Link menu opens with HOME (main loop): no button of the game is needed */

        /* C-stick up toggles zoom */
        (void)cstickUpWas;

        /* presses for the menus: a key only counts as pressed again after it was
           really released (>= 60 ms). Reading the buttons can now and then give
           one stale sample, which would otherwise count as a second press. */
        u32 down = 0;
        {
            u64 now = osGetTime();
            u32 rawDown = held & ~prevHeld, rawUp = prevHeld & ~held;
            for (int b = 0; b < 32; b++)
            {
                u32 bit = 1u << b;
                if (rawUp & bit) upSince[b] = now;
                if ((rawDown & bit) && now - upSince[b] >= 60) down |= bit;
            }
        }
        prevHeld = held;
        /* up/down held in a list or menu: repeats after 0.4 s, then every 70 ms */
        {
            static u64 repAt[32];
            const u32 rep = KEY_DUP | KEY_DDOWN | KEY_CPAD_UP | KEY_CPAD_DOWN;
            u64 now = osGetTime();
            for (int b = 0; b < 32; b++)
            {
                u32 bit = 1u << b;
                if (!(rep & bit)) continue;
                if (down & bit) repAt[b] = now + 400;
                else if ((held & bit) && repAt[b] && now >= repAt[b]) { down |= bit; repAt[b] = now + 70; }
                else if (!(held & bit)) repAt[b] = 0;
            }
        }
        /* (in the HOME Menu the buttons are for it: a list open here must not follow them) */
        if (g_suspended) down = 0;
        /* L + R + A: confirmation for things that cannot be undone */
        if ((down & KEY_A) && (held & KEY_L) && (held & KEY_R)) g_confirmPress = true;

        /* C-stick down opens/closes the game list */
        bool dialog = g_askActive || g_localAsk != LA_NONE;
        bool capture = g_menuOpen || g_linkMenuOpen || g_bakOpen || g_clockOpen || g_timeOpen || dialog;
        /* with a 3DS game (Azahar) the C-stick belongs to the game */
        bool native = NATIVE();
        if ((down & KEY_CSTICK_UP) && !dialog && !native)
        {
            /* (with a GBA game: its size on the top screen - the bottom screen is dark) */
            if (gbaActive()) g_gbaZoom = (g_gbaZoom + 1) % 3;   /* (saved by the main loop) */
            else g_zoom = !g_zoom;
        }
        if ((down & KEY_CSTICK_DOWN) && !dialog && !native)
        {
            if (!g_menuOpen) { g_menuOpen = true; g_linkMenuOpen = false; g_bakOpen = false; g_clockOpen = false; g_timeOpen = false; }
            else if (g_gameStarted) g_menuOpen = false;
        }
        else if (capture)
        {
            g_inputStage = "status lock";
            GLOCK();
            g_menuKeys |= down;
            GUNLOCK();
        }
        /* while a list, the menu or a question is shown, the game gets no input */
        u32 gameKeys = capture || g_suspended ? 0 : held;   /* (the HOME Menu's buttons are not the game's) */
        /* a button still held from the menu (A on "Take screenshot", B to close) does not go to
           the game - only once it is let go and pressed anew (it opened the manual in Rumble
           World, where Azahar then hung) */
        {
            static u32 swallow = 0;
            static bool wasCapture = false;
            if (wasCapture && !capture) swallow = held;
            wasCapture = capture;
            swallow &= held;
            gameKeys &= ~swallow;
        }

        /* HELO from the PC (keep-alive, once a second): checking every 50 ms
           is plenty and keeps the socket service free for the transfers */
        if (pass && !g_bulkActive && ++heloCheck >= 48)   /* every ~48 ms (loop: 1 ms) */
        for (int drained = heloCheck = 0; drained < 32; drained++)   /* (at most 32 a round) */
        {
            uint32_t msg[2] = { 0, 0 };
            struct sockaddr_in from;
            socklen_t flen = sizeof(from);
            g_socWhat[SOCW_INPUT] = "looking for hellos";
            ssize_t n = recvfrom(g_udpFd, msg, sizeof(msg), 0, (struct sockaddr*)&from, &flen);
            if (n <= 0) break;
            /* (no g_netHeard here: the PCs' knock datagram came through while TCP connections
               did not - the 3DS then waited 20 s before restarting again, 12.12. - only a taken
               connection counts) */
            lastUdpIn = osGetTime();
            wakeStamp(&g_wakeUdpAt);
            static u64 lastHere = 0;
            if (n == 8 && msg[0] == LINK_UDP_FIND && (s64)(osGetTime() - lastHere) < 100) continue;   /* (one answer per 100 ms) */
            if (n == 8 && msg[0] == LINK_UDP_FIND)
            {
                lastHere = osGetTime();
                /* a PC looking for this 3DS (its saved address did not answer): say where */
                LinkFindReply r;
                memset(&r, 0, sizeof(r));
                r.magic = LINK_UDP_HERE;
                r.nonce = msg[1];
                r.version = LINK_VERSION;
                bool isNew = false;
                APT_CheckNew3DS(&isNew);
                snprintf(r.name, sizeof(r.name), "%s", isNew ? "New 3DS" : "3DS");
                snprintf(r.console, sizeof(r.console), "%s", g_arcName);
                sendto(g_udpFd, &r, sizeof(r), 0, (struct sockaddr*)&from, sizeof(from));
                /* a PC looks for the 3DS because its connection does not get through: with nothing
                   connected, the listening socket is made anew (15.12.: both PCs could not connect
                   any more until the app was restarted, while datagrams still came in) */
                static u64 lastRelisten = 0;
                const u64 tf = osGetTime();
                /* (none accepted yet in this run: 0 - the difference to it would be meaningless) */
                const u32 acceptedAt = g_lastAcceptAt;
                const bool longAgo = acceptedAt == 0 || (s32)((u32)tf - acceptedAt) > 20000;
                if (!anyConnected() && longAgo && (s64)(tf - lastRelisten) > 10000)
                {
                    lastRelisten = tf;
                    g_relisten = true;
                    playCheckLog("listen: a PC looks for the 3DS and nothing is connected - listening socket anew\n");
                }
                continue;
            }
                        if ((n == 4 || n == 8) && msg[0] == LINK_UDP_HELLO)
            {
                /* + which emulator it is (older ones: the active one) */
                int c = n == 8 ? CI(msg[1]) : CI(g_client);
                peers[c] = from;
                havePeers[c] = true;
                lastHellos[c] = osGetTime();
            }
        }
        for (int c = 0; c < NCLIENTS; c++)
        {
            if (g_bulkActive) lastHellos[c] = osGetTime();   /* we were not looking */
            if (havePeers[c] && osGetTime() - lastHellos[c] > 5000) havePeers[c] = false;
        }
        const int act = CI(g_client);
        peer = peers[act];
        havePeer = havePeers[act];
        g_activeUdpPort = havePeer ? peer.sin_port : 0;
        /* the other emulators: only the state of the console, every 50 ms, no buttons */
        /* (they only carry battery, WiFi and lid; every 50 ms was up to half of all packets) */
        static bool idleLid = false;
        bool idlePeer = false;
        for (int c = 0; c < NCLIENTS; c++) idlePeer |= c != act && havePeers[c];
        if (pass && idlePeer && !g_bulkActive && (osGetTime() - lastIdleSend >= 200 || idleLid != g_lidClosed))
        {
            idleLid = g_lidClosed;   /* (closing goes out at once: 60 ms are left for it) */
            LinkInputPacket ip;
            memset(&ip, 0, sizeof(ip));
            ip.magic = LINK_MAGIC;
            ip.id = idleId++;
            ip.flags = LINK_INPUT_IDLE;
            ip.status = (u32)g_battery | ((u32)g_wifi << 8) | (g_charging ? LINK_STATUS_CHARGING : 0) |
                        (g_lidClosed ? LINK_STATUS_LIDCLOSED : 0) |
                       LINK_STATUS_SLIDER | ((u32)(osGet3DSliderState() * 255.0f + 0.5f) << 24);
            g_inputStage = "sending to the other emulators";
            g_socWhat[SOCW_INPUT] = g_inputStage;
            for (int c = 0; c < NCLIENTS; c++)
                if (c != act && havePeers[c])
                    sendto(g_udpFd, &ip, sizeof(ip), 0, (struct sockaddr*)&peers[c], sizeof(peers[c]));
            lastIdleSend = osGetTime();
        }

        touchPosition touch;
        circlePosition cpad, cstick;
        hidTouchRead(&touch);
        hidCircleRead(&cpad);
        g_inputStage = "C-stick";
        irrstCstickRead(&cstick);
        if (capture || g_suspended)
        {
            /* the sticks do not move anything in the game either (Circle Pad: the lists) */
            cpad.dx = cpad.dy = 0;
            cstick.dx = cstick.dy = 0;
        }

        u16 dsX = 0, dsY = 0;
        bool dsTouch = !native && (gameKeys & KEY_TOUCH) && mapTouch(touch.px, touch.py, g_zoom, &dsX, &dsY);

        if (havePeer && !g_bulkActive)
        {
            LinkInputPacket p;
            memset(&p, 0, sizeof(p));
            p.magic = LINK_MAGIC;
            p.keys = gameKeys;
            /* ZL + ZR together: the PC fast forwards (Azahar's turbo, melonDS's fast forward)
               while they are held - the game gets neither of them meanwhile */
            const bool ffBoth = (gameKeys & KEY_ZL) && (gameKeys & KEY_ZR);
            /* until both are let go: letting go of one first does not hand the other to the
               game (melonDS: ZL alone swaps the screens) */
            static bool ffHeld = false;
            if (ffBoth) ffHeld = true;
            else if (!(gameKeys & (KEY_ZL | KEY_ZR))) ffHeld = false;
            if (ffHeld) p.keys &= ~(u32)(KEY_ZL | KEY_ZR);
            const bool fastFwd = fastForwardKeys(ffBoth, gameKeys, &p.keys);
            p.cpadX = cpad.dx;
            p.cpadY = cpad.dy;
            p.touchX = touch.px;
            p.touchY = touch.py;
            p.cstickX = cstick.dx;
            p.cstickY = cstick.dy;
            p.dsTouchX = dsX;
            p.dsTouchY = dsY;
            p.flags = (dsTouch ? LINK_INPUT_DSTOUCH : 0) | (g_zoom ? LINK_INPUT_ZOOM : 0) |
                      (g_topWant ? LINK_INPUT_TOP : 0) | (bottomOff() ? LINK_INPUT_NOBOTTOM : 0) |
                      ((u32)(gbaActive() ? g_gbaZoom : g_topZoom) << LINK_INPUT_TOPSIZE_SHIFT) |
                      (fastFwd ? LINK_INPUT_FASTFWD : 0) | (g_ffSound ? 0 : LINK_INPUT_FFMUTE) |
                      (capture && g_menuPause && g_gameStarted ? LINK_INPUT_MENU : 0);
            p.status = (u32)g_battery | ((u32)g_wifi << 8) | (g_charging ? LINK_STATUS_CHARGING : 0) |
                       (g_lidClosed ? LINK_STATUS_LIDCLOSED : 0) |
                       LINK_STATUS_SLIDER | ((u32)(osGet3DSliderState() * 255.0f + 0.5f) << 24);
            g_inputStage = "ack lock";
            LightLock_Lock(&g_ackLock);
            if (g_ackValid)
            {
                p.flags |= LINK_INPUT_VIDEOACK;
                p.videoAckSeq = g_ackSeq;
                p.videoAckMask = g_ackMask;
            }
            LightLock_Unlock(&g_ackLock);
            /* a frame could not be rebuilt: ask for a key frame right away (a changed flag
               goes out at once) instead of letting the PC work it out from the receipts */
            if (g_rotMode && (g_h264Broken || VID_KEY_WANTED()) && g_tcpConnected) p.flags |= LINK_INPUT_NEEDKEY;

            /* Only send what is new: a change of the input goes out at once (and
               twice more, in case one gets lost on the WiFi); receipts for the
               picture at most every 12 ms; otherwise a sign of life every 50 ms.
               Saves most of the 1000 packets a second (WiFi time and battery). */
            u64 now = osGetTime();
            #define NEAR(a, b) ((a) - (b) <= 2 && (b) - (a) <= 2)
            bool inputChanged = p.keys != lastSent.keys || p.status != lastSent.status ||
                (p.flags & ~LINK_INPUT_VIDEOACK) != (lastSent.flags & ~LINK_INPUT_VIDEOACK) ||
                p.touchX != lastSent.touchX || p.touchY != lastSent.touchY ||
                p.dsTouchX != lastSent.dsTouchX || p.dsTouchY != lastSent.dsTouchY;
            /* the sticks move all the time while held: at most every 4 ms (each packet takes
               WiFi time), buttons and touch at once */
            bool stickChanged = !NEAR(p.cpadX, lastSent.cpadX) || !NEAR(p.cpadY, lastSent.cpadY) ||
                !NEAR(p.cstickX, lastSent.cstickX) || !NEAR(p.cstickY, lastSent.cstickY);
            if (stickChanged && now - lastSendTime >= 4) inputChanged = true;
            #undef NEAR
            bool ackChanged = p.videoAckSeq != lastSent.videoAckSeq || p.videoAckMask != lastSent.videoAckMask ||
                (p.flags & LINK_INPUT_VIDEOACK) != (lastSent.flags & LINK_INPUT_VIDEOACK);
            /* a change goes out the same millisecond, then twice more 4 ms apart (in case
               the WiFi loses one) */
            bool repeatDue = repeatSends > 0 && now - lastSendTime >= 4;
            if (inputChanged) repeatSends = 2;
            if (pass && (inputChanged || repeatDue || (ackChanged && now - lastSendTime >= 12) || now - lastSendTime >= 50))
            {
                if (repeatDue && !inputChanged) repeatSends--;
                p.id = packetId++;
                g_inSentTick[p.id & 255] = svcGetSystemTick();
                g_inputStage = "sending to the PC";
                g_socWhat[SOCW_INPUT] = g_inputStage;
                sendto(g_udpFd, &p, sizeof(p), 0, (struct sockaddr*)&peer, sizeof(peer));
                lastSent = p;
                lastSendTime = now;
            }
        }
        /* H.264 packets the picture asks for again: right after the buttons (never before
           them, never instead of them), at most 1 ms after they were asked for */
        /* (only if the lock is free: the decoder, below the main thread, may hold it for a
           moment - then the next round, 1 ms later) */
        if (pass && g_nackQueued && LightLock_TryLock(&g_nackLock) == 0)
        {
            LinkVideoNack q[NACK_QUEUE];
            int nq;
            nq = g_nackQueued;
            memcpy(q, g_nackQueue, sizeof(q[0]) * (size_t)nq);
            g_nackQueued = 0;
            LightLock_Unlock(&g_nackLock);
            if (havePeer && !g_bulkActive)
            {
                g_inputStage = "asking for picture packets";
                g_socWhat[SOCW_INPUT] = g_inputStage;
                for (int i = 0; i < nq; i++)
                {
                    sendto(g_udpFd, &q[i], sizeof(q[i]), 0, (struct sockaddr*)&peer, sizeof(peer));
                    g_nackSent++;
                    g_nackSeqs += (u32)__builtin_popcount(q[i].mask);
                }
            }
        }

        if (pass) socLeave(SOCW_INPUT);   /* (no socket call below) */
        g_inputStage = "menu keys lock";
        GLOCK();
        g_input.keys = held;
        g_input.touch = touch;
        g_input.dsTouch = dsTouch;
        g_input.dsX = dsX;
        g_input.dsY = dsY;
        g_input.haveUdpPeer = havePeer;
        GUNLOCK();

        /* every millisecond: a press goes out at most 1 ms after the 3DS saw it */
        u64 el = osGetTime() - start;
        if (el < 1) svcSleepThread(1000000LL);
    }
}

/* ------------------------------------------------------------------ */
/* bottom screen drawing (framebuffer is 240x320, rotated, RGB565)     */

#define LINK_RGB565(r, g, b) (u16)((((r) >> 3) << 11) | (((g) >> 2) << 5) | ((b) >> 3))

static inline void putPx(u16* fb, int x, int y, u16 c)
{
    fb[x * 240 + (239 - y)] = c;
}

static void fillRect(u16* fb, int x0, int y0, int w, int h, u16 c)
{
    for (int x = x0; x < x0 + w; x++)
    {
        if (x < 0 || x >= 320) continue;
        for (int y = y0; y < y0 + h; y++)
        {
            if (y < 0 || y >= 240) continue;
            putPx(fb, x, y, c);
        }
    }
}

static void drawBottom(bool haveVideo, bool zoom, bool sizeShow)
{
    u16* fb = (u16*)gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, NULL, NULL);
    const u16 bg = LINK_RGB565(0x10, 0x10, 0x14);
    const u16 frame = LINK_RGB565(0x50, 0x50, 0x60);
    const u16 empty = 0;   /* no picture: black, like a 3DS whose game draws nothing yet */

    /* No picture: the screen is dark then, and black (the HOME menu turns its light on for a
       moment). Only while the DS size is chosen: the area a DS picture fills, with a frame
       (not all black: with the 3DS's power saving on, that made the backlight flicker) */
    if (!haveVideo && !sizeShow)
    {
        fillRect(fb, 0, 0, 320, 240, 0);
        return;
    }
    if (!haveVideo)
    {
        const u16 area = LINK_RGB565(0x30, 0x30, 0x38);
        if (zoom)
        {
            fillRect(fb, 0, 0, 320, 240, frame);
            fillRect(fb, 2, 2, 316, 236, area);
        }
        else
        {
            fillRect(fb, 0, 0, 320, 240, bg);
            fillRect(fb, LINK_DS_OFFSET_X - 2, LINK_DS_OFFSET_Y - 2, 260, 196, frame);
            fillRect(fb, LINK_DS_OFFSET_X, LINK_DS_OFFSET_Y, 256, 192, area);
        }
        return;
    }

    if (g_vidW == 320)
    {
        /* 3DS bottom screen (Azahar): exactly the size of ours */
        if (!haveVideo)
            for (int i = 0; i < 320 * 240; i++) fb[i] = empty;
        else if (g_rotH264[g_rotIdx])
            memcpy(fb, ROT_BOTTOM(g_rotIdx), sizeof(g_rotImage[0]));   /* H.264: same layout */
        else
            for (int x = 0; x < 320; x++)
            {
                const u16* src = g_dsImage + x;
                u16* col = fb + x * 240 + 239;
                for (int y = 0; y < 240; y++) col[-y] = src[y * 320];
            }
    }
    else if (zoom)
    {
        /* 256x192 -> 320x240, nearest neighbour, with precomputed source rows/columns */
        static u16 srcRow[240];   /* framebuffer y (rotated) -> DS image row offset */
        static u8 srcCol[320];
        static bool init = false;
        if (!init)
        {
            for (int y = 0; y < 240; y++) srcRow[239 - y] = (u16)((y * 4 / 5) * 256);
            for (int x = 0; x < 320; x++) srcCol[x] = (u8)(x * 4 / 5);
            init = true;
        }
        if (!haveVideo)
        {
            for (int i = 0; i < 320 * 240; i++) fb[i] = empty;
        }
        else
        {
            for (int x = 0; x < 320; x++)
            {
                const u16* src = g_dsImage + srcCol[x];
                u16* col = fb + x * 240;
                for (int j = 0; j < 240; j++) col[j] = src[srcRow[j]];
            }
        }
    }
    else
    {
        fillRect(fb, 0, 0, 320, 240, bg);
        fillRect(fb, LINK_DS_OFFSET_X - 2, LINK_DS_OFFSET_Y - 2, 260, 196, frame);
        for (int x = 0; x < 256; x++)
        {
            u16* col = fb + (x + LINK_DS_OFFSET_X) * 240 + (239 - LINK_DS_OFFSET_Y);
            const u16* src = g_dsImage + x;
            for (int y = 0; y < 192; y++)
                col[-y] = haveVideo ? src[y * 256] : empty;
        }
    }

}

/* ------------------------------------------------------------------ */
/* top screen text: only redraw lines that changed (the console draws  */
/* in software; redrawing everything 60x a second starved the network)  */

#define CON_ROWS 31
static char g_conCache[CON_ROWS][160];

static void setLine(int row, const char* fmt, ...)
{
    if (row < 1 || row >= CON_ROWS) return;
    if (g_topActive) return;   /* the game is on the top screen (the text comes back after) */
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (strcmp(buf, g_conCache[row]) == 0) return;
    snprintf(g_conCache[row], sizeof(g_conCache[row]), "%s", buf);
    printf("\x1b[%d;1H%s\x1b[0m\x1b[K", row, buf);
}

/* ------------------------------------------------------------------ */
/* settings on the SD card                                             */

#define CONFIG_PATH "sdmc:/3ds/3DS-Link.cfg"

/* the app was called "melonDS Link": its files on the SD card get the new name once
   (renamed - nothing copied or deleted; already there under the new name: left alone) */
static void moveOldFiles(void)
{
    static const char* const from[] = { "sdmc:/3ds/melonDS-Link.cfg", "sdmc:/3ds/3DS-Link-favoriten.txt",
                                         "sdmc:/3ds/melonDS-Link-favoriten.txt",
                                         "sdmc:/3ds/melonDS-Link/Language" };
    static const char* const to[] = { "sdmc:/3ds/3DS-Link.cfg", FAVS_PATH, FAVS_PATH,
                                      "sdmc:/3ds/3DS-Link/Language" };
    mkdir("sdmc:/3ds/3DS-Link", 0777);
    for (int i = 0; i < 4; i++)
    {
        struct stat st;
        if (stat(from[i], &st) == 0 && stat(to[i], &st) != 0) rename(from[i], to[i]);
    }
}

/* Screen backlights. The gsp::Lcd service is opened only for the moment of
   switching: keeping a session open all the time left the HOME menu without
   one - the 3DS froze when HOME was pressed. */
static void lcdBacklight(u32 screen, bool on)
{
    /* the session opened once (svcOpenAll); only if it is not open (it should be whenever the
       main thread runs) one just for this */
    const bool own = !g_svcLcd;
    if (own && R_FAILED(gspLcdInit())) return;
    if (on) GSPLCD_PowerOnBacklight(screen);
    else GSPLCD_PowerOffBacklight(screen);
    if (own) gspLcdExit();
}

static bool g_bottomDark = false;
static void setBottomBacklight(bool on)
{
    if (on == !g_bottomDark) return;
    lcdBacklight(GSPLCD_SCREEN_BOTTOM, on);
    g_bottomDark = !on;
}

static void setTopBacklight(bool on)
{
    if (on == !g_topOff) return;
    lcdBacklight(GSPLCD_SCREEN_TOP, on);
    g_topOff = !on;
}

/* the check log's line for one wake up: ms from the wake (the hook) to each step - "-" for a
   step that did not come. greeted: written at the greeting, else 30 s after the wake */
/* What this app holds of the kernel's objects (its resource limit): if one count climbs with
   each lid closing, that is a leak of the app's own. Flat counts while the 3DS still runs out of
   kernel entries point at a system service instead. */
static void objectsLine(char* buf, size_t size)
{
    Handle rl = 0;
    static const ResourceLimitType kinds[] = { RESLIMIT_THREAD, RESLIMIT_EVENT, RESLIMIT_MUTEX,
        RESLIMIT_SEMAPHORE, RESLIMIT_TIMER, RESLIMIT_SHAREDMEMORY, RESLIMIT_ADDRESSARBITER };
    s64 v[7] = { 0 };
    if (R_FAILED(svcGetResourceLimit(&rl, CUR_PROCESS_HANDLE)) ||
        R_FAILED(svcGetResourceLimitCurrentValues(v, rl, (ResourceLimitType*)kinds, 7)))
    {
        snprintf(buf, size, "objects: (not readable)");
        if (rl) svcCloseHandle(rl);
        return;
    }
    svcCloseHandle(rl);
    snprintf(buf, size, "objects: threads %lld, events %lld, mutexes %lld, semaphores %lld, timers %lld, "
             "shared memory %lld, arbiters %lld", (long long)v[0], (long long)v[1], (long long)v[2],
             (long long)v[3], (long long)v[4], (long long)v[5], (long long)v[6]);
}

/* Handles held by every process (Luma3DS: svcControlProcess, PROCESSOP_GET_ALL_HANDLES). Every
   crash at quitting (dumps 4-22) was the kernel out of its list entries while the service
   manager made a port - something holds more and more kernel objects. A process whose handle
   count climbs with the lid closings is the one. The first call notes the counts; later calls
   name only the processes whose count changed since then. */
/* The diagnosis below uses Luma3DS's own system calls (0xB3, 0x80). Without Luma they do
   not exist and would end the app - so first asked whether Luma runs (its version info). */
static bool lumaRuns(void)
{
    static int known = -1;
    if (known < 0)
    {
        s64 v = 0;
        known = R_SUCCEEDED(svcGetSystemInfo(&v, 0x10000, 0)) ? 1 : 0;
    }
    return known == 1;
}
static Result svcControlProcessLuma(Handle process, u32 op, u32 a, u32 b)
{
    register u32 r0 __asm__("r0") = process;
    register u32 r1 __asm__("r1") = op;
    register u32 r2 __asm__("r2") = a;
    register u32 r3 __asm__("r3") = b;
    __asm__ volatile("svc 0xB3" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3) : "r12", "memory");
    return (Result)r0;
}

static volatile u32 g_kmemWant = 0;   /* 1: a kernel memory snapshot is wanted (see kmemSnapshot) */
static char g_kmemTag[16] = "start";
#define HANDLE_PROCS 64
static u32 g_hPid[HANDLE_PROCS];
static s32 g_hBase[HANDLE_PROCS];
static char g_hName[HANDLE_PROCS][9];
static int g_hCount = -1;   /* -1: not noted yet */

static void kobjLine(const char* when);
static void kobjStartStep(int step);
static void handlesSurvey(const char* when)
{
    if (!lumaRuns()) return;
    static u32* buf = NULL;
    if (!buf) buf = (u32*)malloc(32768 * sizeof(u32));   /* (a table holds at most 32767) */
    if (!buf) return;
    static u32 g_myPid = 0xFFFFFFFFu;
    if (g_myPid == 0xFFFFFFFFu) svcGetProcessId(&g_myPid, CUR_PROCESS_HANDLE);
    u32 pids[HANDLE_PROCS];
    s32 n = 0;
    if (R_FAILED(svcGetProcessList(&n, pids, HANDLE_PROCS))) { playCheckLog("handles: process list not readable\n"); return; }
    if (n > HANDLE_PROCS) n = HANDLE_PROCS;
    char line[1400];
    int len = snprintf(line, sizeof(line), "handles %s:", when);
    s32 total = 0, totalBase = 0;
    bool first = g_hCount < 0;
    for (s32 i = 0; i < n; i++)
    {
        Handle h = 0;
        if (R_FAILED(svcOpenProcess(&h, pids[i]))) continue;
        s32 c = (s32)svcControlProcessLuma(h, 0 /* PROCESSOP_GET_ALL_HANDLES */, (u32)buf, 0);
        char name[9] = { 0 };
        s64 nm = 0;
        if (R_SUCCEEDED(svcGetProcessInfo(&nm, h, 0x10000))) memcpy(name, &nm, 8);
        svcCloseHandle(h);
        if (c < 0) continue;
        if (pids[i] == g_myPid) c--;   /* (the handle opened here for asking) */
        total += c;
        if (first)
        {
            if (g_hCount < 0) g_hCount = 0;
            if (g_hCount < HANDLE_PROCS)
            {
                g_hPid[g_hCount] = pids[i];
                g_hBase[g_hCount] = c;
                memcpy(g_hName[g_hCount], name, 9);
                g_hCount++;
            }
            if (len < (int)sizeof(line) - 32) len += snprintf(line + len, sizeof(line) - len, " %s:%lu %ld", name, (unsigned long)pids[i], (long)c);
            continue;
        }
        int k = -1;
        for (int j = 0; j < g_hCount; j++) if (g_hPid[j] == pids[i]) { k = j; break; }
        if (k < 0)
        {
            if (len < (int)sizeof(line) - 36) len += snprintf(line + len, sizeof(line) - len, " %s:%lu %ld (new)", name, (unsigned long)pids[i], (long)c);
        }
        else
        {
            totalBase += g_hBase[k];
            if (c != g_hBase[k] && len < (int)sizeof(line) - 30)
                len += snprintf(line + len, sizeof(line) - len, " %s %+ld", name, (long)(c - g_hBase[k]));
        }
    }
    if (first) snprintf(line + len, sizeof(line) - len, " - %ld in all\n", (long)total);
    else snprintf(line + len, sizeof(line) - len, " - %ld in all (%+ld since the start)\n", (long)total, (long)(total - totalBase));
    /* (in pieces: one check log line holds at most ~300 characters) */
    int total_len = (int)strlen(line);
    for (int at = 0; at < total_len; at += 280)
        playCheckLog("%.*s%s", 280, line + at, at + 280 < total_len ? "\n  " : "");
}

static void wakeReport(int tries, u64 wifiAt, u64 restartAt, u64 restartMs, u32 wake, bool greeted)
{
    {
        char w[24];
        snprintf(w, sizeof(w), "wake %lu", (unsigned long)wake);
        handlesSurvey(w);
        kobjLine(w);
    }
    {
        char o[200];
        objectsLine(o, sizeof(o));
        playCheckLog("wake %lu %s\n", (unsigned long)wake, o);
    }
    const u64 w = g_wakeAt;
    if (!w) return;
    char part[6][16];
    const u64 at[6] = { wifiAt, restartAt, g_wakeListenAt, g_wakeUdpAt, g_wakeTcpAt, g_wakeGreetAt };
    for (int i = 0; i < 6; i++)
    {
        if (at[i] >= w) snprintf(part[i], sizeof(part[i]), "+%lu", (unsigned long)(at[i] - w));
        else snprintf(part[i], sizeof(part[i]), "-");
    }
    const int ci = g_wakeGreetCi;
    playCheckLog("wake %lu timing (ms after waking): wifi %s, socket restart %s (took %lu, %d tries), listening %s "
                 "(port %d), first datagram %s, first connection %s, greeting %s%s\n",
                 (unsigned long)wake, part[0], part[1], (unsigned long)restartMs, tries, part[2], g_listenPort,
                 part[3], part[4], part[5],
                 greeted ? (ci == 2 ? " (mGBA)" : ci == 1 ? " (Azahar)" : ci == 0 ? " (melonDS)" : "") : " (none within 30 s)");
}

/* going to the HOME menu (or closing): both screens on, the main loop
   switches them off again afterwards if the settings say so */
static Thread g_playThread;      /* (the Activity Log thread, below) */
static LightEvent g_playEvent;
static void aptHookFunc(APT_HookType hook, void* param)
{
    (void)param;
    if (hook == APTHOOK_ONSUSPEND || hook == APTHOOK_ONEXIT)
    {
        g_suspended = true;   /* the HOME Menu has the system now: background work waits */
        setTopBacklight(true);
        setBottomBacklight(true);
        if (hook == APTHOOK_ONSUSPEND)
        {
            g_homeAt = osGetTime();
            if (g_homeBackAt && g_homeAt - g_homeBackAt < 5000)
                playCheckLog("home: to the HOME Menu again %lu ms after coming back\n", (unsigned long)(g_homeAt - g_homeBackAt));
            svcCloseAll();   /* its sessions free for the HOME Menu */
        }
    }
    else if (hook == APTHOOK_ONRESTORE)
    {
        /* Back from the HOME Menu - by "Resume" or by pressing HOME there. That HOME press came
           to the app too, and with HOME let through to the system (the 3DS Link menu was open
           when it left) it went straight back to the HOME Menu: HOME seemed not to bring the
           app back (12.12.). For a moment no HOME press counts. */
        aptSetHomeAllowed(false);
        g_homeBackAt = osGetTime();
        g_homeSwallow = true;
        if (g_homeAt) g_homeNote = true;
        g_topRefresh = true;
        svcOpenAll();
        g_suspended = false;
        if (g_homeNote && g_playThread) LightEvent_Signal(&g_playEvent);
    }
    else if (hook == APTHOOK_ONSLEEP)
    {
        /* asleep the sessions are kept (nothing else needs them meanwhile - unlike the HOME
           Menu): closing and opening all seven at every lid closing and opening was the same
           pile of sessions through the service manager that crashed the 3DS before, and it came
           in the middle of the system's own sleep and wake work. Background work only waits
           (g_suspended), after the question in progress, if any, is answered. */
        g_svcClosing = true;   /* (steps / Activity Log pieces: no next question) */
        SVC_BEGIN();
        g_suspended = true;
        SVC_END();
        g_svcClosing = false;
        /* the emulator in front and the menus now: kept through the sleep (see g_sleepKeep) */
        if (g_connected[CI(g_client)] || g_sleepKeep)
        {
            if (!g_sleepKeep)
            {
                g_sleepClient = g_client;
                g_sleepMenuOpen = g_menuOpen;
                g_sleepLinkMenu = g_linkMenuOpen;
            }
            g_sleepKeep = true;
        }
        /* closed: tell melonDS right away (it pauses), before the WiFi goes */
        g_lidClosed = true;
        svcSleepThread(60000000LL);
        /* End the connections and the listening socket now, while the WiFi still works (the
           reset goes out). Left to the restart after waking, the socket service held the
           port for up to 8 s with two emulators connected ("no port free"), and they could
           not get back in until then (12.12.). The threads make them anew as usual. */
        __atomic_store_n(&g_netPause, true, __ATOMIC_SEQ_CST);
        bool drained = g_socUp && socDrain(300);
        if (g_socUp && !drained)
        {
            /* a call that takes long. Nothing is asked of the service here: every call would wait
               behind that one, and the 3DS never got to sleep (it waits for this) */
            char who[200];
            socHolders(who, sizeof(who));
            playCheckLog("sleep: a thread is still in the socket service (%s)\n", who);
            drained = socDrain(1000);
        }
        if (drained)
        {
            for (int i = 0; i < SERVER_SLOTS; i++) slotClose(i, -1);
            LightLock_Lock(&g_acceptLock);
            if (g_listenFd >= 0) close(g_listenFd);
            g_listenFd = -1;
            LightLock_Unlock(&g_acceptLock);
        }
        __atomic_store_n(&g_netPause, false, __ATOMIC_SEQ_CST);
    }
    else if (hook == APTHOOK_ONWAKEUP)
    {
        /* the WiFi needs a few seconds to come back; the main loop then restarts the socket
           service and makes the sockets anew - only there (sockets made here, before the WiFi
           is back, went with that restart a moment later anyway) */
        g_lidClosed = false;
        g_topRefresh = true;
        svcOpenAll();   /* (all still open after a sleep: only one that failed is tried again) */
        g_suspended = false;
        g_wakeConnectGen = g_connectGen;
        g_wakeListenAt = g_wakeUdpAt = g_wakeTcpAt = g_wakeGreetAt = 0;
        g_wakeGreetCi = -1;
        g_wakeAt = osGetTime();
        g_wakeHold = true;   /* no socket work until the main loop restarts the service */
        g_wakeCount++;
        g_wokeUp = true;
    }
}

static void loadConfig(void)
{
    FILE* f = fopen(CONFIG_PATH, "r");
    if (!f) f = fopen(CONFIG_PATH ".new", "r");   /* the app stopped between the two steps below */
    if (!f) return;
    char line[320];
    while (fgets(line, sizeof(line), f))
    {
        int v;
        long long ll;
        char dir[128];
        if (sscanf(line, "zoom=%d", &v) == 1) g_zoom = v != 0;
        if (sscanf(line, "ffsound=%d", &v) == 1) g_ffSound = v != 0;
        if (sscanf(line, "fftap=%d", &v) == 1) g_ffTap = v != 0;
        else if (sscanf(line, "menupause=%d", &v) == 1) g_menuPause = v != 0;
        if (sscanf(line, "topzoom=%d", &v) == 1) g_topZoom = v < 0 ? 0 : v > 2 ? 2 : v;
        if (sscanf(line, "fullnames=%d", &v) == 1) g_fullNames = v != 0;
        if (sscanf(line, "gbazoom=%d", &v) == 1) g_gbaZoom = v < 0 ? 0 : v > 2 ? 2 : v;
        else if (sscanf(line, "videooff=%d", &v) == 1) g_videoOff = v != 0;
        else if (sscanf(line, "shotmode=%d", &v) == 1) g_shotMode = v >= 0 && v < LINK_SHOT_MODES ? v : 0;
        else if (sscanf(line, "statusbar=%d", &v) == 1) g_statusBar = v != 0;
        else if (sscanf(line, "glitch=%d", &v) == 1) g_allowGlitch = v != 0;
        else if (sscanf(line, "fastpic=%d", &v) == 1) g_fastPic = v != 0;
        else if (sscanf(line, "smoothpic=%d", &v) == 1) g_smoothPic = v != 0;
        else if (sscanf(line, "timejump=%lld", &ll) == 1) g_ownJump = (s64)ll;
        else if (sscanf(line, "penaltystep=%d", &v) == 1) g_penaltyStep = v;
        else if (sscanf(line, "penaltydays=%d", &v) == 1) g_penaltyDays = v >= 1 && v <= 30 ? v : 3;
        else if (sscanf(line, "clockshift=%d", &v) == 1) g_clockShiftH = v >= -12 && v <= 14 ? v : 0;
        else if (sscanf(line, "playlog=%d", &v) == 1) g_playLog = v != 0;
        else if (sscanf(line, "copytopc=%d", &v) == 1) g_copyToPc = v != 0;
        else if (sscanf(line, "topvideo=%d", &v) == 1) g_topVideo = v != 0;
        else if (sscanf(line, "topdark=%d", &v) == 1) g_topDark = v != 0;
        else if (sscanf(line, "ndm=%d", &v) == 1) g_ndmWant = v != 0;
        else if (sscanf(line, "gbatop=%d", &v) == 1) g_gbaTop = v >= 0 && v < GBATOP_COUNT ? v : GBATOP_ON;
        else if (sscanf(line, "playlogopen=%llx", &ll) == 1) g_playLogOpen = (u64)ll;
        else if (sscanf(line, "lang=%d", &v) == 1) g_lang = v;
        else if (sscanf(line, "client=%d", &v) == 1) g_client = v == (int)LINK_CLIENT_AZAHAR ? LINK_CLIENT_AZAHAR :
                                                               v == (int)LINK_CLIENT_MGBA ? LINK_CLIENT_MGBA : LINK_CLIENT_MELONDS;
        else if (strncmp(line, "last3ds=", 8) == 0)
        {
            snprintf(g_lastLib, sizeof(g_lastLib), "%s", line + 8);
            g_lastLib[strcspn(g_lastLib, "\r\n")] = '\0';
        }
        else if (strncmp(line, "last=", 5) == 0)
        {
            snprintf(g_dsList.last, sizeof(g_dsList.last), "%s", line + 5);
            g_dsList.last[strcspn(g_dsList.last, "\r\n")] = '\0';
        }
        else if (strncmp(line, "lastgba=", 8) == 0)
        {
            snprintf(g_gbaList.last, sizeof(g_gbaList.last), "%s", line + 8);
            g_gbaList.last[strcspn(g_gbaList.last, "\r\n")] = '\0';
        }
        else if (sscanf(line, "romdir=%127[^\r\n]", dir) == 1 && dir[0] == '/')
        {
            size_t n = strlen(dir);
            while (n > 1 && dir[n - 1] == '/') dir[--n] = '\0';
            snprintf(g_romDir, sizeof(g_romDir), "%s", dir);
        }
    }
    fclose(f);
}

static bool saveConfigLocked(void);
static bool saveConfigNow(void);   /* false: not written (card full) */
/* the settings file is written by a background thread (see playLogThread): writing it in the
   main loop made every switch in the menu wait for the SD card */
static volatile bool g_cfgDirty = false;
static bool playLogSignalCfg(void);
static void saveConfig(void)
{
    g_cfgDirty = true;
    if (!playLogSignalCfg()) { g_cfgDirty = false; saveConfigNow(); }
}

/* (from the main loop or the background thread: one at a time) */
static bool saveConfigNow(void)
{
    static LightLock lock;
    static bool init = false;
    if (!init) { LightLock_Init(&lock); init = true; }   /* (first called from the main thread) */
    LightLock_Lock(&lock);
    const bool ok = saveConfigLocked();
    LightLock_Unlock(&lock);
    return ok;
}

/* written as a new file first: if the app stops while writing, the old settings (and the
   time jump in them) are still there */
static bool saveConfigLocked(void)
{
    /* (the last games: copied under the lock - the main thread sets them) */
    static char lastGame[sizeof(g_dsList.last)], lastGba[sizeof(g_gbaList.last)], lastLib[sizeof(g_lastLib)];
    GLOCK();
    memcpy(lastGame, g_dsList.last, sizeof(lastGame));
    memcpy(lastGba, g_gbaList.last, sizeof(lastGba));
    memcpy(lastLib, g_lastLib, sizeof(lastLib));
    GUNLOCK();
    /* (stopped between the two steps below last time: the .new is the only copy - kept) */
    if (access(CONFIG_PATH, F_OK) != 0 && access(CONFIG_PATH ".new", F_OK) == 0) rename(CONFIG_PATH ".new", CONFIG_PATH);
    FILE* f = fopen(CONFIG_PATH ".new", "w");
    if (!f) return false;
    fprintf(f, "zoom=%d\n", g_zoom ? 1 : 0);
    fprintf(f, "topzoom=%d\n", g_topZoom);
    fprintf(f, "gbazoom=%d\n", g_gbaZoom);
    fprintf(f, "fullnames=%d\n", g_fullNames ? 1 : 0);
    fprintf(f, "ffsound=%d\n", g_ffSound ? 1 : 0);
    fprintf(f, "fftap=%d\n", g_ffTap ? 1 : 0);
    fprintf(f, "menupause=%d\n", g_menuPause ? 1 : 0);
    fprintf(f, "videooff=%d\n", g_videoOff ? 1 : 0);
    fprintf(f, "shotmode=%d\n", g_shotMode);
    fprintf(f, "statusbar=%d\n", g_statusBar ? 1 : 0);
    fprintf(f, "glitch=%d\n", g_allowGlitch ? 1 : 0);
    fprintf(f, "fastpic=%d\n", g_fastPic ? 1 : 0);
    fprintf(f, "smoothpic=%d\n", g_smoothPic ? 1 : 0);
    fprintf(f, "timejump=%lld\n", (long long)g_ownJump);
    fprintf(f, "penaltystep=%d\n", g_penaltyStep);
    fprintf(f, "penaltydays=%d\n", g_penaltyDays);
    fprintf(f, "clockshift=%d\n", g_clockShiftH);
    fprintf(f, "playlog=%d\n", g_playLog ? 1 : 0);
    fprintf(f, "copytopc=%d\n", g_copyToPc ? 1 : 0);
    fprintf(f, "topvideo=%d\n", g_topVideo ? 1 : 0);
    fprintf(f, "topdark=%d\n", g_topDark ? 1 : 0);
    fprintf(f, "gbatop=%d\n", g_gbaTop);
    fprintf(f, "ndm=%d\n", g_ndmWant ? 1 : 0);
    fprintf(f, "playlogopen=%llx\n", (unsigned long long)g_playLogOpen);
    fprintf(f, "lang=%d\n", g_lang);
    fprintf(f, "client=%d\n", (int)g_client);
    fprintf(f, "romdir=%s\n", g_romDir);
    if (lastGame[0]) fprintf(f, "last=%s\n", lastGame);
    if (lastGba[0]) fprintf(f, "lastgba=%s\n", lastGba);
    if (lastLib[0]) fprintf(f, "last3ds=%s\n", lastLib);
    bool ok = fflush(f) == 0 && !ferror(f);
    ok = fclose(f) == 0 && ok;
    if (!ok) { remove(CONFIG_PATH ".new"); return false; }
    remove(CONFIG_PATH);   /* (rename does not replace a file on the SD card) */
    rename(CONFIG_PATH ".new", CONFIG_PATH);
    return true;
}

/* ------------------------------------------------------------------ */

/* days from 1900-01-01 to a date (proleptic Gregorian) */
static s64 daysSince1900(int y, int m, int d)
{
    y -= m <= 2;
    const s64 era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (s64)doe - 719468 + 25567;   /* 1970 -> 1900 */
}

/* the raw hardware clock (MCU registers 0x30..0x36, BCD: s, min, h, weekday, day,
   month, year since 2000) in milliseconds since 1900, like osGetTime */
static bool readRawRtc(u64* ms)
{
    u8 r[7];
    bool ok = false;
    SVC_BEGIN();
    if (g_svcMcu)
    {
        ok = R_SUCCEEDED(MCUHWC_ReadRegister(0x30, r, sizeof(r)));
    }
    SVC_END();
    if (!ok) return false;
#define BCD(x) (((x) >> 4) * 10 + ((x) & 15))
    const int sec = BCD(r[0] & 0x7F), min = BCD(r[1] & 0x7F), hour = BCD(r[2] & 0x3F);
    const int day = BCD(r[4] & 0x3F), mon = BCD(r[5] & 0x1F), year = 2000 + BCD(r[6]);
#undef BCD
    if (mon < 1 || mon > 12 || day < 1 || day > 31 || hour > 23 || min > 59 || sec > 59)
        return false;
    *ms = (u64)(((daysSince1900(year, mon, day) * 24 + hour) * 60 + min) * 60 + sec) * 1000;
    return true;
}

/* a day number since 1900-01-01 back to a date */
static void dateFromDays1900(s64 z, int* y, int* m, int* d)
{
    z += 719468 - 25567;   /* days since 0000-03-01 */
    const s64 era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yoe + era * 400) + (*m <= 2);
}

/* moves the raw RTC (MCU registers 0x30..0x36) by `seconds`, like RTChanger. The system
   reads it at start, so the 3DS has to restart afterwards. */
static bool shiftRawRtc(s64 seconds)
{
    u64 ms;
    if (!readRawRtc(&ms)) return false;
    s64 t = (s64)(ms / 1000) + seconds;
    if (t < 0) return false;
    int y, mo, d;
    dateFromDays1900(t / 86400, &y, &mo, &d);
    if (y < 2000 || y > 2099) return false;   /* what the RTC can hold */
    const int rest = (int)(t % 86400);
    u8 r[7];
    bool ok = false;
    SVC_BEGIN();
    if (g_svcMcu)
    {
        if (R_SUCCEEDED(MCUHWC_ReadRegister(0x30, r, sizeof(r))))   /* keeps byte 3 */
        {
#define TOBCD(x) (u8)((((x) / 10) << 4) | ((x) % 10))
            r[0] = TOBCD(rest % 60);
            r[1] = TOBCD(rest / 60 % 60);
            r[2] = TOBCD(rest / 3600);
            r[4] = TOBCD(d);
            r[5] = TOBCD(mo);
            r[6] = TOBCD(y - 2000);
#undef TOBCD
            ok = R_SUCCEEDED(MCUHWC_WriteRegister(0x30, r, sizeof(r)));
        }
    }
    SVC_END();
    return ok;
}

/* "+1 day", "-3 days" */
static void jumpText(char* out, size_t n, s64 seconds)
{
    int days = (int)(seconds / 86400);
    int hours = (int)(seconds % 86400 / 3600);
    if (hours != 0 && days == 0) { snprintf(out, n, "%+d h", hours); return; }
    snprintf(out, n, T(days == 1 || days == -1 ? S_C_DAY : S_C_DAYS), days);
    const size_t len = strlen(out);
    if (hours != 0 && len < n) snprintf(out + len, n - len, " %d h", hours < 0 ? -hours : hours);
}

static int archiveSync(void);
static const char* volatile g_arcFail = "";   /* why archiveSync gave -1 */
static void archiveWait(void);
static void archiveClockNote(const char* fmt, ...);
static s64 g_arcCount;

/* the clock menu */
enum { CL_FWD, CL_BACK, CL_REAL, CL_PENALTY, CL_PC, CL_SHIFT };
static int clockItems(int* items)
{
    int n = 0;
    items[n++] = CL_FWD;
    items[n++] = CL_BACK;
    if (g_ownJump != 0) items[n++] = CL_REAL;
    items[n++] = CL_PENALTY;
    /* the PC's time: only without a time jump (and once a PC told it) */
    if (g_ownJump == 0 && g_pcLocalAt != 0) { items[n++] = CL_PC; items[n++] = CL_SHIFT; }
    return n;
}

/* does it (L + R + A): moves the RTC and restarts the 3DS. false: nothing to do / failed */
static bool g_clockFailed = false;   /* clockAction: false because it did not work */
static bool clockAction(int item)
{
    g_clockFailed = false;
    s64 move = 0, jump = g_ownJump;
    int step = g_penaltyStep;
    switch (item)
    {
    case CL_FWD: move = 86400; break;
    case CL_BACK: move = -86400; break;
    case CL_REAL: move = -g_ownJump; step = 0; break;
    case CL_PENALTY:
        if (g_penaltyStep == 0) { move = -(s64)g_penaltyDays * 86400 - g_ownJump; step = 1; }
        else { move = -g_ownJump; step = 0; }
        break;
    case CL_PC:
    {
        /* the clock the games see (RTC + the user's offset) = the PC's local time (+ own shift) */
        u64 now = osGetTime();
        s64 want = g_pcLocalMs + (s64)(now - g_pcLocalAt) + (s64)g_clockShiftH * 3600000;
        s64 d = want - (s64)now;
        move = (d >= 0 ? d + 500 : d - 500) / 1000;
        if (move > -2 && move < 2) return false;   /* right already */
        break;
    }
    default: return false;
    }
    if (item != CL_PC) jump += move;
    if (move == 0) return false;
    /* the archive first: what was noted so far has the clock as it was; from the next entry
       on it is the new one. clock.txt says from which entry (see the doc). */
    archiveWait();
    bool anchored = archiveSync() >= 0;
    u64 before = osGetTime();
    /* the settings before the clock: with the clock moved and the jump not in them (card full),
       the app would let the PCs save on the wrong day and offer no way back */
    const s64 oldJump = g_ownJump;
    const int oldStep = g_penaltyStep;
    g_ownJump = jump;
    g_penaltyStep = step;
    g_cfgDirty = false;
    if (!saveConfigNow() || !shiftRawRtc(move))
    {
        g_ownJump = oldJump;
        g_penaltyStep = oldStep;
        saveConfigNow();
        g_clockFailed = true;
        return false;
    }
    if (anchored)
    {
        if (item == CL_PC)
            archiveClockNote("set %lld %lu %lu", (long long)g_arcCount,
                             (unsigned long)((before - 3155673600000ULL) / 60000),
                             (unsigned long)((before + move * 1000 - 3155673600000ULL) / 60000));
        else
        {
            if (oldJump != 0) archiveClockNote("end %lld", (long long)g_arcCount);
            if (jump != 0) archiveClockNote("jump %lld %+lld", (long long)g_arcCount, (long long)(jump / 60));
        }
    }
    else
        archiveClockNote("unsure %s %+lld", item == CL_PC ? "set" : "jump", (long long)(jump / 60));
    APT_HardwareResetAsync();   /* the system reads the RTC when it starts */
    return true;
}

/* ------------------------------------------------------------------ */
/* Activity Log. PTM keeps it (PlayHistory.dat, a ring of 12-byte entries: title id, then
   4 bits event type and 28 bits minutes since 2000). Reading goes through ptm:play;
   adding goes through ptm:sysm NotifyPlayEvent (0x080E0140: type, program id, time) - the
   way the system notes every start and end of a program. Its arguments are not documented:
   the types are taken to be those of the stored entries, the time ms since 2000. So every
   entry written is read back and checked; if it does not match, the setting turns off. */
#define PLAY_RING 0x11D28
typedef struct { u32 tidHigh, tidLow, info; } PlayEntry;

/* reading: "ptm:play" (or ptm:sysm, which has the same reading commands) */
static Result playService(Handle* h)
{
    /* ptm:sysm has the same reading commands: no session of its own (see g_svcLock) */
    if (!g_svcPtmSysm) return -1;
    *h = *ptmSysmGetSessionHandle();
    return 0;
}

static Result playHistoryRead(s32 start, s32 count, PlayEntry* out)
{
    Handle h;
    if (g_svcClosing) return -1;   /* the services are being let go: the next piece not asked */
    SVC_BEGIN();
    Result r = playService(&h);
    if (R_FAILED(r)) { SVC_END(); return r; }
    u32* cmd = getThreadCommandBuffer();
    cmd[0] = IPC_MakeHeader(0x807, 2, 2);
    cmd[1] = (u32)start;
    cmd[2] = (u32)count;
    cmd[3] = IPC_Desc_Buffer(sizeof(PlayEntry) * count, IPC_BUFFER_W);
    cmd[4] = (u32)(uintptr_t)out;
#ifdef LINK_HOST_TEST
    shim_out_ptr = out;   /* (the PC simulation has 64-bit pointers) */
#endif
    r = svcSendSyncRequest(h);
    if (R_SUCCEEDED(r)) r = (Result)cmd[1];
    SVC_END();
    return r;
}

static Result playHistoryWord(u32 header, s32* out)
{
    Handle h;
    SVC_BEGIN();
    Result r = playService(&h);
    if (R_FAILED(r)) { SVC_END(); return r; }
    u32* cmd = getThreadCommandBuffer();
    cmd[0] = header;
    r = svcSendSyncRequest(h);
    if (R_SUCCEEDED(r)) r = (Result)cmd[1];
    if (R_SUCCEEDED(r)) *out = (s32)cmd[2];
    SVC_END();
    return r;
}

static u32 nowMinutes2000(void) { return (u32)((osGetTime() - 3155673600000ULL) / 60000); }

static Result playNotify(u32 type, u64 tid, u64 msSince2000)
{
    SVC_BEGIN();
    if (!g_svcPtmSysm) { SVC_END(); return -1; }
    Handle h = *ptmSysmGetSessionHandle();
    Result r;
    u32* cmd = getThreadCommandBuffer();
    cmd[0] = IPC_MakeHeader(0x80E, 5, 0);   /* NotifyPlayEvent */
    cmd[1] = type;
    cmd[2] = (u32)tid;
    cmd[3] = (u32)(tid >> 32);
    cmd[4] = (u32)msSince2000;
    cmd[5] = (u32)(msSince2000 >> 32);
    r = svcSendSyncRequest(h);
    if (R_SUCCEEDED(r)) r = (Result)cmd[1];
    SVC_END();
    return r;
}

/* type 0 launch, 1 end, 4 back into a program, 5 out of a program (as stored) */
#define PLAY_LAUNCH 0u
#define PLAY_EXIT 1u
#define PLAY_JUMP_TO 4u
#define PLAY_LEAVE 5u

/* what each check saw, for finding out why one failed: sdmc:/3ds/3DS-Link/activity-check.txt */
/* the check log: lines are only collected here and written by the state thread - the SD card
   can be held for seconds while the system writes its Activity Log, and the main loop must
   never wait for it */
static LightLock g_checkLock;
static char g_checkBuf[8192];
static size_t g_checkLen = 0;
static bool g_checkInit = false;

static void playCheckLog(const char* fmt, ...)
{
    if (!g_checkInit) { LightLock_Init(&g_checkLock); g_checkInit = true; }
    char line[320];
    va_list a;
    va_start(a, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, a);
    va_end(a);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(line)) n = sizeof(line) - 1;
    LightLock_Lock(&g_checkLock);
    if (g_checkLen + (size_t)n < sizeof(g_checkBuf))
    {
        memcpy(g_checkBuf + g_checkLen, line, (size_t)n);
        g_checkLen += (size_t)n;
    }
    LightLock_Unlock(&g_checkLock);
}

static void checkLogFlush(void)
{
    static bool fresh = true;   /* a new file each time the app starts */
    static char out[sizeof(g_checkBuf)];
    if (!g_checkInit) return;
    LightLock_Lock(&g_checkLock);
    size_t n = g_checkLen;
    memcpy(out, g_checkBuf, n);
    g_checkLen = 0;
    LightLock_Unlock(&g_checkLock);
    if (!n && !fresh) return;
    /* One file for all runs (appended, each start with a line naming its time - one file to
       send instead of one per run, 12.12.); past 1 MB it starts over, the old one kept once as
       activity-check-old.txt */
    if (fresh)
    {
        struct stat st;
        if (stat("sdmc:/3ds/3DS-Link/activity-check.txt", &st) == 0 && st.st_size > 1024 * 1024)
        {
            remove("sdmc:/3ds/3DS-Link/activity-check-old.txt");
            rename("sdmc:/3ds/3DS-Link/activity-check.txt", "sdmc:/3ds/3DS-Link/activity-check-old.txt");
        }
    }
    FILE* f = fopen("sdmc:/3ds/3DS-Link/activity-check.txt", "a");
    if (!f) return;
    if (fresh)
    {
        time_t t = time(NULL);
        struct tm* tm = gmtime(&t);   /* (the 3DS clock: local time, no time zone) */
        if (tm)
            fprintf(f, "\n===== 3DS Link started %04d-%02d-%02d %02d:%02d:%02d =====\n", tm->tm_year + 1900,
                    tm->tm_mon + 1, tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec);
    }
    fresh = false;
    fwrite(out, 1, n, f);
    fclose(f);
}

/* one entry, read back: is the newest entry this one, at this minute? *landed: did the log grow */
static volatile bool g_playQuit = false;
static volatile u64 g_playEndAt = 0;   /* (osGetTime) set: the running game ended then, not now */
static u64 g_noteAt = 0;   /* (osGetTime) set: the notes are for that moment, not for now */
static bool playNote(u32 type, u64 tid, bool* landed)
{
    u64 at = g_noteAt ? g_noteAt : osGetTime();
    /* (in the HOME Menu or asleep the service is not ours: noted afterwards, with this time -
       a refused note would switch the Activity Log off) */
    while (g_suspended && g_running && !g_playQuit) svcSleepThread(50000000LL);
    u32 want = (u32)((at - 3155673600000ULL) / 60000);
    Result r = playNotify(type, tid, at - 3155673600000ULL);
    playCheckLog("note type %lu tid %016llX at minute %lu: result %08lX\n", (unsigned long)type,
                 (unsigned long long)tid, (unsigned long)want, (unsigned long)r);
    if (landed) *landed = R_SUCCEEDED(r);
    /* (no reading back any more: the system shows the old entries for seconds while it writes,
       and the many questions to the same busy service were part of what made the 3DS crash
       after the app ended) */
    return R_SUCCEEDED(r);
}

static u64 ownProgramId(void)
{
    u64 id = 0;
    APT_GetProgramID(&id);
    return id;
}

/* called by the main loop: a 3DS game played in Azahar is noted as started on this 3DS (and
   this app as left), and as ended when it ends (this app back) - the Activity Log counts it */
static void playLogTick(bool on, u64 gameTid)
{
    u64 want = on ? gameTid : 0;
    if (want == g_playLogOpen) return;
    u64 was = g_playLogOpen;
    u64 self = ownProgramId();
    bool ok = true;
    if (g_playLogOpen)
    {
        if (g_playEndAt) g_noteAt = g_playEndAt;   /* (the connection went and did not come back: then) */
        ok = playNote(PLAY_EXIT, g_playLogOpen, NULL);
        if (self) playNote(PLAY_JUMP_TO, self, NULL);
        g_noteAt = 0;
        g_playLogOpen = 0;
    }
    if (want && ok)
    {
        bool landed = false;
        if (self) playNote(PLAY_LEAVE, self, NULL);
        ok = playNote(PLAY_LAUNCH, want, &landed);
        if (ok) g_playLogOpen = want;
        else
        {
            /* not as expected: only if something landed, close it again; stop for good */
            if (landed) playNotify(PLAY_EXIT, want, osGetTime() - 3155673600000ULL);
            if (self) playNotify(PLAY_JUMP_TO, self, osGetTime() - 3155673600000ULL);
        }
    }
    if (!ok) g_playLogFailed |= playKind(want ? want : was);
    GLOCK();
    snprintf(g_statusText, sizeof(g_statusText), "%s", T(ok ? S_PL_OK : S_PL_FAIL));
    GUNLOCK();
    saveConfig();
    /* (no dump of the whole log here any more: reading 200 entries waited for the system's
       own writing, up to 11 s, and held the Activity Log service meanwhile) */
}

/* The notes go to the Activity Log in a thread of their own: each one makes the system write
   its log (with reading it back, 4 notes when a game ends took ~5 s), and in the main loop
   3DS Link took no buttons meanwhile. The main loop only says what is running now. */
static Thread g_playThread;
static LightEvent g_playEvent;
static volatile u64 g_playWant = 0;

static void playLogThread(void* arg)
{
    (void)arg;
    for (;;)
    {
        LightEvent_Wait(&g_playEvent);
        if (g_playQuit) return;
        if (g_homeNote)
        {
            /* Back from the HOME Menu: as on the 3DS, the game was paused meanwhile - noted
               with the times it went and came back (only if they fall in different minutes:
               the Activity Log counts minutes, and each note is the system writing its log) */
            g_homeNote = false;
            u64 at = g_homeAt, back = g_homeBackAt;
            g_homeAt = 0;
            /* (not while the connection is gone: the game may have ended before - see g_playEndAt) */
            if (g_playLog && g_playLogOpen && !g_playEndAt && back > at)
            {
                /* (the return always: the system notes this app as in front again, and without
                   the game's own note the rest of the game counted for this app) */
                if (back / 60000 != at / 60000)
                {
                    g_noteAt = at;
                    playNote(PLAY_LEAVE, g_playLogOpen, NULL);
                }
                g_noteAt = back;
                playNote(PLAY_JUMP_TO, g_playLogOpen, NULL);
                g_noteAt = 0;
            }
        }
        if (g_cfgDirty) { g_cfgDirty = false; saveConfigNow(); }
        saveFavsPending();
        if (g_playWant == g_playLogOpen) continue;
        u64 want;
        do
        {
            want = g_playWant;
            playLogTick(want != 0, want);
        } while (want != g_playWant && !g_playQuit);
    }
}

static void playLogStartThread(void)
{
    LightEvent_Init(&g_playEvent, RESET_ONESHOT);
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    g_playThread = threadCreate(playLogThread, NULL, 0x8000, prio + 1, -2, false);
}

/* the settings changed: the background thread writes them (false: no thread, write now) */
static bool playLogSignalCfg(void)
{
    if (!g_playThread) return false;
    LightEvent_Signal(&g_playEvent);
    return true;
}

/* from the main loop: what runs now (0: nothing) */
static void playLogWant(u64 tid)
{
    if (!g_playThread) { playLogTick(tid != 0, tid); return; }
    if (tid == g_playWant) return;
    g_playWant = tid;
    LightEvent_Signal(&g_playEvent);
}

/* before the app ends: the thread done (the last note then in the main thread) */
static void playLogStopThread(void)
{
    g_playQuit = true;   /* (playNote never waits any more) */
    if (!g_playThread) return;
    LightEvent_Signal(&g_playEvent);
    threadJoin(g_playThread, U64_MAX);
    threadFree(g_playThread);
    g_playThread = NULL;
    if (g_cfgDirty) { g_cfgDirty = false; saveConfigNow(); }   /* nothing of it lost */
    saveFavsPending();   /* a favourite set just before quitting either (the thread may have
                            seen the quit first) */
}

/* ------------------------------------------------------------------ */
/* Activity Log archive (docs/activity-log-archive.md): the 3DS's entries copied, unchanged,
   into a file that only grows - the 3DS overwrites its oldest ones once 73000 are full.
   clock.txt notes the time jumps made here (an evaluation takes them out), titles.txt the
   names of the titles. Only reading from the 3DS. */
/* activity/3ds-<console id>/ holds this console's files, activity/pc-<id>/ and other
   3ds-<id>/ folders are copies from PCs (docs/pc-activity.md) */
#define ARC_ROOT "sdmc:/3ds/3DS-Link/activity"
static char g_arcDir[96] = ARC_ROOT;   /* set by archiveInit */
static const char* arcJoin(char* buf, const char* name)
{
    snprintf(buf, 160, "%s/%s", g_arcDir, name);
    return buf;
}
/* a path in this console's folder (the buffer lives until the end of the block) */
#define ARC(name) arcJoin((char[160]){0}, name)
#define ARC_OVERLAP 32
static const u8 ARC_MAGIC[8] = { '3', 'D', 'S', 'P', 'L', 'A', 'Y', 0 };
static s64 g_arcCount = -1;   /* entries in the archive after the last sync, -1: unknown */

/* a second copy next to it (new file, then renamed over the old copy) */
static void archiveCopy(void)
{
    FILE* in = fopen(ARC("playhistory.bin"), "rb");
    if (!in) return;
    FILE* out = fopen(ARC("playhistory-copy.bin.tmp"), "wb");
    bool ok = out != NULL;
    static u8 buf[16384];
    size_t n;
    while (ok && (n = fread(buf, 1, sizeof(buf), in)) > 0) ok = fwrite(buf, 1, n, out) == n;
    fclose(in);
    if (out && fclose(out) != 0) ok = false;
    if (ok)
    {
        remove(ARC("playhistory-copy.bin"));
        rename(ARC("playhistory-copy.bin.tmp"), ARC("playhistory-copy.bin"));
    }
    else remove(ARC("playhistory-copy.bin.tmp"));
}

/* the copy gets what was just appended to the archive (`n` entries after its first `before`).
   Only if it does not hold exactly the archive's entries before that is it copied whole: the
   whole copy of ~1 MB took 7-70 s on the SD card each time - and meanwhile the SD card was
   slow for everything else (connecting, writing a save: 22 s for 512 KB) */
static void archiveCopyAppend(s64 before, const PlayEntry* entries, s32 n)
{
    FILE* f = fopen(ARC("playhistory-copy.bin"), "r+b");
    bool ok = f != NULL;
    if (ok)
    {
        fseek(f, 0, SEEK_END);
        ok = ftell(f) == 16 + (long)before * 12;
        ok = ok && fwrite(entries, sizeof(PlayEntry), n, f) == (size_t)n;
        if (fclose(f) != 0) ok = false;
    }
    if (!ok) archiveCopy();
}

/* appends what the 3DS has that the archive has not yet: finds the archive's last 32
   entries in the 3DS's log and takes everything after them. Not found (the 3DS overwrote
   them already): a gap entry, then all. Returns how many were added, -1 on failure. */
static int archiveSync(void)
{
    mkdir("sdmc:/3ds/3DS-Link", 0777);
    mkdir(ARC_ROOT, 0777);
    mkdir(g_arcDir, 0777);
    s32 size = -1;
    if (R_FAILED(playHistoryWord(IPC_MakeHeader(0x809, 0, 0), &size)) || size < 0 || size > PLAY_RING)
    {
        g_arcFail = "the 3DS's Activity Log (size)";
        return -1;
    }
    PlayEntry* ring = (PlayEntry*)malloc(sizeof(PlayEntry) * (size ? size : 1));
    if (!ring) { g_arcFail = "memory"; return -1; }
    s64 count = 0;
    FILE* f = fopen(ARC("playhistory.bin"), "r+b");
    if (!f && errno != ENOENT)
    {
        /* there, but the SD card did not let us: never made anew (all of it would be gone) */
        free(ring);
        g_arcFail = "opening playhistory.bin";
        return -1;
    }
    if (f)
    {
        fseek(f, 0, SEEK_END);
        const long fileLen = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (fileLen >= 0 && fileLen < 16)
        {
            /* only a cut-off header (power gone right after it was made): made anew */
            fclose(f);
            f = NULL;
        }
    }
    if (!f)
    {
        /* gone, but its copy is there: that one goes on (a new one would hold only the 3DS's
           last 73000 entries, and then replace the copy) */
        struct stat c;
        if (stat(ARC("playhistory-copy.bin"), &c) == 0 && c.st_size > 16)
        {
            remove(ARC("playhistory.bin"));
            if (rename(ARC("playhistory-copy.bin"), ARC("playhistory.bin")) == 0) f = fopen(ARC("playhistory.bin"), "r+b");
            if (!f) { free(ring); g_arcFail = "bringing back playhistory-copy.bin"; return -1; }
            playCheckLog("archive: playhistory.bin was gone - its copy taken\n");
        }
    }
    if (f)
    {
        u8 h[16];
        if (fread(h, 1, 16, f) != 16 || memcmp(h, ARC_MAGIC, 8) != 0 || h[12] != 12)
        {
            fclose(f);   /* not an archive of ours: never touched */
            free(ring);
            g_arcFail = "playhistory.bin is no archive of ours";
            return -1;
        }
        fseek(f, 0, SEEK_END);
        count = (ftell(f) - 16) / 12;   /* a cut-off last entry does not count */
    }
    else
    {
        f = fopen(ARC("playhistory.bin"), "w+b");
        u32 head[2] = { 1, 12 };   /* version, entry size */
        if (!f || fwrite(ARC_MAGIC, 1, 8, f) != 8 || fwrite(head, 4, 2, f) != 2)
        {
            if (f) fclose(f);
            free(ring);
            g_arcFail = "playhistory.bin could not be made";
            return -1;
        }
    }
    int k = count < ARC_OVERLAP ? (int)count : ARC_OVERLAP;
    PlayEntry tail[ARC_OVERLAP];
    s32 from = 0;
    bool gap = false;
    if (k > 0)
    {
        fseek(f, 16 + (long)(count - k) * 12, SEEK_SET);
        if (fread(tail, sizeof(PlayEntry), k, f) != (size_t)k) { fclose(f); free(ring); g_arcFail = "reading playhistory.bin"; return -1; }
    }
    /* the 3DS's log is read from its newest end backwards, 2048 entries at a time, only until
       the archive's last entries turn up - usually in the first piece */
    s32 lo = size, searched = size + 1;
    from = -1;
    while (from < 0)
    {
        s32 n = lo > 2048 ? 2048 : lo;
        if (n > 0)
        {
            lo -= n;
            if (R_FAILED(playHistoryRead(lo, n, ring + lo))) { fclose(f); free(ring); g_arcFail = "the 3DS's Activity Log (entries)"; return -1; }
        }
        if (k == 0) { if (lo == 0) from = 0; continue; }   /* a new archive takes everything */
        for (s32 p = searched - 1; p >= lo + k; p--)   /* the newest place first */
            if (memcmp(ring + p - k, tail, sizeof(PlayEntry) * k) == 0) { from = p; break; }
        searched = lo + k;
        if (from < 0 && lo == 0) { from = 0; gap = true; }
    }
    s32 add = size - from;
    bool ok = true;
    const s64 before = count;
    PlayEntry gapEntry = { 0xFFFFFFFF, 0xFFFFFFFE, (ring[0].info & ~15u) | 15 };
    if (add > 0)
    {
        fseek(f, 16 + (long)count * 12, SEEK_SET);   /* over a cut-off entry, if any */
        if (gap)
        {
            ok = fwrite(&gapEntry, sizeof(gapEntry), 1, f) == 1;
            count++;
        }
        ok = ok && fwrite(ring + from, sizeof(PlayEntry), add, f) == (size_t)add;
    }
    if (fclose(f) != 0) ok = false;
    if (ok && add > 0)
    {
        if (gap) archiveCopyAppend(before, &gapEntry, 1);
        archiveCopyAppend(before + (gap ? 1 : 0), ring + from, add);
    }
    free(ring);
    if (!ok) { g_arcFail = "writing playhistory.bin"; return -1; }
    g_arcCount = count + add;
    return add;
}

/* a line in clock.txt: "<kind> <entry number> ..." (see the doc) */
static void archiveClockNote(const char* fmt, ...)
{
    FILE* f = fopen(ARC("clock.txt"), "a");
    if (!f) return;
    va_list a;
    va_start(a, fmt);
    vfprintf(f, fmt, a);
    va_end(a);
    fputc('\n', f);
    fclose(f);
}

/* a file from a system save (only read): the Activity Log app's own data (pld.dat: play time
   per title and hour since the 3DS was first used, and the per-title totals of its software
   library) and the step counter (Pedometer.dat in PTM's save). */
static Result sysSaveRead(u32 saveId, const char* name, u8** out, u32* size)
{
    /* save ids F00000xx: NAND shared extdata (the HOME Menu's own data), others: system saves */
    u32 low[3] = { MEDIATYPE_NAND, saveId, 0x00048000 };
    bool ext = (saveId & 0xFFFFFF00) == 0xF0000000;
    FS_Archive a;
    Result r = FSUSER_OpenArchive(&a, ext ? ARCHIVE_SHARED_EXTDATA : ARCHIVE_SYSTEM_SAVEDATA,
                                  (FS_Path){ PATH_BINARY, ext ? 12 : 8, low });
    if (R_FAILED(r)) return r;
    Handle f;
    r = FSUSER_OpenFile(&f, a, fsMakePath(PATH_ASCII, name), FS_OPEN_READ, 0);
    if (R_SUCCEEDED(r))
    {
        u64 sz = 0;
        r = FSFILE_GetSize(f, &sz);
        if (R_SUCCEEDED(r) && (sz == 0 || sz > 8 * 1024 * 1024)) r = (Result)0xE0000001;
        u8* buf = R_SUCCEEDED(r) ? (u8*)malloc((size_t)sz) : NULL;
        if (R_SUCCEEDED(r) && !buf) r = (Result)0xE0000002;
        /* in pieces with a short pause between: one read of the whole 800 KB held up every
           other file access of the app (game list, saves, settings) until it was done */
        u32 got = 0;
        for (u64 pos = 0; R_SUCCEEDED(r) && pos < sz; pos += got)
        {
            u32 want = sz - pos > 0x10000 ? 0x10000 : (u32)(sz - pos);
            got = 0;
            r = FSFILE_Read(f, &got, pos, buf + pos, want);
            if (R_SUCCEEDED(r) && got != want) r = (Result)0xE0000003;
            svcSleepThread(2000000LL);
            /* the HOME Menu (or the end of the app) came: let go of the system's data at once -
               it may want to write it */
            if (g_suspended || g_arcHurry || !g_running) { r = (Result)0xE0000004; break; }
        }
        FSFILE_Close(f);
        if (R_SUCCEEDED(r)) { *out = buf; *size = (u32)sz; }
        else free(buf);
    }
    FSUSER_CloseArchive(a);
    return r;
}

/* writes a file only if it is new or different (new file, then renamed over the old one) */
/* a save on its way from a PC goes first: the SD card does one thing at a time */
static void arcYield(void)
{
    while (g_saveWriting && !g_arcHurry && g_running) svcSleepThread(20000000LL);
}

static bool writeIfChanged(const char* path, const u8* data, u32 size)
{
    FILE* f = fopen(path, "rb");
    if (f)
    {
        bool same = true;
        static u8 buf[16384];
        u32 pos = 0;
        size_t n;
        while (same && (n = fread(buf, 1, sizeof(buf), f)) > 0)
        {
            same = pos + n <= size && memcmp(buf, data + pos, n) == 0;
            pos += (u32)n;
        }
        fclose(f);
        if (same && pos == size) return false;
    }
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "wb");
    if (!f) return false;
    setvbuf(f, NULL, _IONBF, 0);
    bool ok = true;
    for (u32 pos = 0; ok && pos < size; pos += 0x10000)
    {
        const u32 n = size - pos > 0x10000 ? 0x10000 : size - pos;
        arcYield();
        ok = fwrite(data + pos, 1, n, f) == n;
    }
    if (fclose(f) != 0) ok = false;
    if (ok) { remove(path); rename(tmp, path); }
    else remove(tmp);
    return ok;
}

/* <name>.dat (newest) and <name>-initial.dat (the first one ever taken, never replaced) */
static int archiveSysFile(const u32* saves, int nsaves, const char* file, const char* base)
{
    u8* data = NULL;
    u32 size = 0;
    Result r = -1;
    int i;
    for (i = 0; i < nsaves && R_FAILED(r); i++) r = sysSaveRead(saves[i], file, &data, &size);
    if (R_FAILED(r)) { playCheckLog("%s: not readable (%08lX)\n", file, (unsigned long)r); return -1; }
    char path[128];
    snprintf(path, sizeof(path), "%s/%s-initial.dat", g_arcDir, base);
    FILE* f = fopen(path, "rb");
    if (f) fclose(f);
    else if (errno == ENOENT) writeIfChanged(path, data, size);
    snprintf(path, sizeof(path), "%s/%s.dat", g_arcDir, base);
    bool changed = writeIfChanged(path, data, size);
    playCheckLog("%s (save %08lX): %lu bytes, %s\n", file, (unsigned long)saves[i - 1], (unsigned long)size,
                 changed ? "saved" : "unchanged");
    free(data);
    return changed ? 1 : 0;
}

static void archiveSysFiles(void)
{
    /* the Activity Log app's save: 0002xxyy from its title 000400100002xx00 (EUR, USA,
       JPN, CHN, KOR, TWN) */
    static const u32 pld[6] = { 0x00020222, 0x00020212, 0x00020202, 0x00020262, 0x00020272, 0x00020282 };
    /* the HOME Menu's icon cache (names and pictures of titles it has shown, also ones that
       are deleted by now): NAND shared extdata F000000B */
    static const u32 home[1] = { 0xF000000B };
    archiveSysFile(pld, 6, "/pld.dat", "pld");
    /* idb.dat is 7 MB: read again only if a slot of its index got another title (the index
       also notes when each title was last shown, which changes with every start) */
    u8 before[8200];
    bool had = false, haveIdb = false;
    FILE* f = fopen(ARC("idbt.dat"), "rb");
    if (f) { had = fread(before, 1, sizeof(before), f) == sizeof(before); fclose(f); }
    f = fopen(ARC("idb.dat"), "rb");
    if (f) { haveIdb = true; fclose(f); }
    archiveSysFile(home, 1, "/idbt.dat", "idbt");
    bool newTitle = !had || !haveIdb;
    if (!newTitle)
    {
        u8 now[8200];
        f = fopen(ARC("idbt.dat"), "rb");
        if (f && fread(now, 1, sizeof(now), f) == sizeof(now))
            for (int i = 0; i < 512 && !newTitle; i++)
                newTitle = memcmp(before + 8 + i * 16, now + 8 + i * 16, 8) != 0;   /* the title id */
        else newTitle = true;
        if (f) fclose(f);
    }
    if (newTitle) archiveSysFile(home, 1, "/idb.dat", "idb");
}

/* names and pictures of titles the HOME Menu's icon cache does not have (homebrew started
   from another program, e.g. Checkpoint from the Homebrew Launcher, never shows up in it):
   the title's own icon (SMDH, ExeFS "icon"), stored raw as icons/<title id>.smdh. Looked at:
   every title in the Activity Log app's library and every title in the archive's entries
   that are new since the last time (icons/scanned.txt). Titles that are not installed
   (any more) have none; they are tried again at the next start - a failed open is quick. */
static bool iconRead(u64 tid, u8* smdh)
{
    static const FS_MediaType media[3] = { MEDIATYPE_SD, MEDIATYPE_NAND, MEDIATYPE_GAME_CARD };
    static const u32 file[5] = { 0, 0, 2, 0x6E6F6369, 0 };   /* ExeFS "icon" */
    Result last = 0;
    for (int m = 0; m < 3; m++)
    {
        u32 arch[4] = { (u32)tid, (u32)(tid >> 32), media[m], 0 };
        FS_Path ap = { PATH_BINARY, sizeof(arch), arch };
        FS_Path fp = { PATH_BINARY, sizeof(file), file };
        Handle h;
        Result r = FSUSER_OpenFileDirectly(&h, ARCHIVE_SAVEDATA_AND_CONTENT, ap, fp, FS_OPEN_READ, 0);
        if (R_FAILED(r)) { last = r; continue; }
        u32 got = 0;
        r = FSFILE_Read(h, &got, 0, smdh, 0x36C0);
        FSFILE_Close(h);
        if (R_SUCCEEDED(r) && got == 0x36C0 && memcmp(smdh, "SMDH", 4) == 0) return true;
        last = R_FAILED(r) ? r : (Result)(0xE0000000 | got);
    }
    playCheckLog("icon %016llX: none (%08lX)\n", (unsigned long long)tid, (unsigned long)last);
    return false;
}

static void archiveIcons(void)
{
    static u64 want[1024];
    int nw = 0;
#define ICON_WANT(t) do { u64 t_ = (t); u32 hi_ = (u32)(t_ >> 32); \
        if (hi_ != 0x00040000 && hi_ != 0x00040002) break;   /* games, demos (applets are in the cache) */ \
        bool have_ = false; \
        for (int i_ = 0; i_ < nw && !have_; i_++) have_ = want[i_] == t_; \
        if (!have_ && nw < 1024) want[nw++] = t_; } while (0)
    /* the Activity Log app's library: 256 x 24 bytes from 0xC3510, title id first */
    FILE* f = fopen(ARC("pld.dat"), "rb");
    if (f)
    {
        static u8 lib[256 * 24];
        if (fseek(f, 0xC3510, SEEK_SET) == 0 && fread(lib, 1, sizeof(lib), f) == sizeof(lib))
            for (int i = 0; i < 256; i++)
            {
                u64 t;
                memcpy(&t, lib + i * 24, 8);
                ICON_WANT(t);
            }
        fclose(f);
    }
    /* entries of the archive not looked at yet */
    mkdir(ARC("icons"), 0777);
    unsigned long long scanned = 0;
    f = fopen(ARC("icons/scanned.txt"), "r");
    if (f) { if (fscanf(f, "%llu", &scanned) != 1) scanned = 0; fclose(f); }
    unsigned long long total = scanned;
    f = fopen(ARC("playhistory.bin"), "rb");
    if (f)
    {
        fseek(f, 0, SEEK_END);
        total = (unsigned long long)(ftell(f) - 16) / 12;
        if (scanned > total) scanned = 0;   /* another archive: all again */
        fseek(f, 16 + (long)scanned * 12, SEEK_SET);
        static PlayEntry e[512];
        size_t n;
        while ((n = fread(e, sizeof(PlayEntry), 512, f)) > 0)
            for (size_t i = 0; i < n; i++) ICON_WANT(((u64)e[i].tidHigh << 32) | e[i].tidLow);
        fclose(f);
    }
#undef ICON_WANT
    /* without the ones in the HOME Menu's icon cache and the ones done before */
    static u8 idx[8 + 512 * 16];
    bool haveIdx = false;
    f = fopen(ARC("idbt.dat"), "rb");
    if (f) { haveIdx = fread(idx, 1, sizeof(idx), f) == sizeof(idx); fclose(f); }
    static u8 smdh[0x36C0];
    int added = 0, missing = 0;
    for (int i = 0; i < nw; i++)
    {
        bool known = false;
        for (int s = 0; haveIdx && s < 512 && !known; s++) known = memcmp(idx + 8 + s * 16, &want[i], 8) == 0;
        if (known) continue;
        char path[128];
        snprintf(path, sizeof(path), "%s/icons/%016llX.smdh", g_arcDir, (unsigned long long)want[i]);
        struct stat st;
        if (stat(path, &st) == 0) continue;
        if (!iconRead(want[i], smdh)) { missing++; continue; }
        if (writeIfChanged(path, smdh, sizeof(smdh))) added++;
    }
    f = fopen(ARC("icons/scanned.txt"), "w");
    if (f) { fprintf(f, "%llu\n", total); fclose(f); }
    playCheckLog("icons: %d titles looked at, %d new, %d not installed\n", nw, added, missing);
}

/* the step counter, hour by hour, as PTM gives it (PTM:GetStepHistory: n hours from a time
   in ms since 2000 on, oldest first - checked on a real 3DS). Its own file (Pedometer.dat)
   is kept open by PTM, so this asks PTM. Stored day by day since 2011 (steps.bin). */
static Result stepsAsk(Handle h, u64 from, u32 hours, u16* out)
{
    u32* cmd = getThreadCommandBuffer();
    cmd[0] = IPC_MakeHeader(0xB, 3, 2);
    cmd[1] = hours;
    cmd[2] = (u32)from;
    cmd[3] = (u32)(from >> 32);
    cmd[4] = IPC_Desc_Buffer(hours * 2, IPC_BUFFER_W);
    cmd[5] = (u32)(uintptr_t)out;
#ifdef LINK_HOST_TEST
    shim_out_ptr = out;
#endif
    Result r = svcSendSyncRequest(h);
    if (R_SUCCEEDED(r)) r = (Result)cmd[1];
    return r;
}

/* only what is new: the days already in steps.bin stay, the last 3 (today is still running)
   are asked again. The first time everything since 2011, 30 days per request (one request
   per day kept PTM - and with it the HOME button - busy for over a minute; 30 days at once
   give exactly the same, checked on a real 3DS). */
static int archiveSteps(void)
{
    const u64 day = 86400000ULL;
    const size_t recSize = 8 + 4 + 48;
    const u64 first = (u64)(daysSince1900(2011, 1, 1) - daysSince1900(2000, 1, 1)) * day;
    const u64 now = osGetTime() - 3155673600000ULL;
    if (now < first) { playCheckLog("steps: the clock is before 2011\n"); return -1; }
    const u32 days = (u32)((now - first) / day) + 1;
    u8* out = (u8*)malloc(16 + (size_t)days * recSize);
    if (!out) { playCheckLog("steps: no memory\n"); return -1; }
    memcpy(out, "3DSSTEPS", 8);
    u32 head[2] = { 1, (u32)recSize };
    memcpy(out + 8, head, 8);
    /* what is there already (day d at 16 + d * recSize) */
    u32 have = 0;
    FILE* f = fopen(ARC("steps.bin"), "rb");
    if (f)
    {
        u8 h[16];
        if (fread(h, 1, 16, f) == 16 && memcmp(h, out, 16) == 0)
        {
            fseek(f, 0, SEEK_END);
            long all = (ftell(f) - 16) / (long)recSize;
            if (all > (long)days)
            {
                /* the clock is behind what is stored (moved back, or reset): nothing changes */
                fclose(f);
                free(out);
                playCheckLog("steps: the clock is before the stored days - left as they are\n");
                return 0;
            }
            fseek(f, 16, SEEK_SET);
            have = (u32)(fread(out + 16, recSize, days, f));
        }
        fclose(f);
    }
    if (have > days)
    {
        /* the clock is behind what is stored (moved back, or reset): nothing is changed */
        free(out);
        playCheckLog("steps: the clock is before the stored days - left as they are\n");
        return 0;
    }
    u32 from = have > 3 ? have - 3 : 0;
    static u16 v[24 * 30];
    u32 chunk = 30, asked = 0;
    Result r = 0;
    u32 d = from;
    while (d < days)
    {
        /* the services only for one question at a time (going to the HOME Menu or to sleep
           waits for the question in progress - not for all of them); stopped when the HOME
           Menu comes, the 3DS sleeps or the app ends: nothing written, next time again */
        if (g_suspended || g_arcHurry || !g_running || g_svcClosing)
        {
            free(out);
            playCheckLog("steps: stopped (HOME Menu, sleep or quitting)\n");
            return -1;
        }
        u32 n = days - d < chunk ? days - d : chunk;
        memset(v, 0, sizeof(v));
        SVC_BEGIN();
        if (!g_svcPtmu) { SVC_END(); free(out); playCheckLog("steps: no ptm:u\n"); return -1; }
        r = stepsAsk(*ptmuGetSessionHandle(), first + (u64)d * day, n * 24, v);
        SVC_END();
        asked++;
        if (R_FAILED(r) && chunk > 1) { chunk = 1; continue; }   /* if PTM wants smaller requests */
        if (R_FAILED(r)) break;
        for (u32 k = 0; k < n; k++)
        {
            u8* rec = out + 16 + (size_t)(d + k) * recSize;
            u64 t = first + (u64)(d + k) * day;
            u32 hours = 24;
            memcpy(rec, &t, 8);
            memcpy(rec + 8, &hours, 4);
            memcpy(rec + 12, v + k * 24, 48);
        }
        d += n;
    }
    if (R_FAILED(r)) playCheckLog("steps: PTM said %08lX\n", (unsigned long)r);
    u32 total = d;   /* days now known */
    int ret = -1;
    if (total > 0)
    {
        size_t len = 16 + (size_t)total * recSize;
        FILE* fi = fopen(ARC("steps-initial.bin"), "rb");
        if (fi) fclose(fi);
        else writeIfChanged(ARC("steps-initial.bin"), out, (u32)len);
        bool changed = writeIfChanged(ARC("steps.bin"), out, (u32)len);
        playCheckLog("steps: %lu days (from day %lu asked again, %lu requests of %lu days), %s\n",
                     (unsigned long)total, (unsigned long)from, (unsigned long)asked, (unsigned long)chunk,
                     changed ? "saved" : "unchanged");
        ret = (int)(total - from);
    }
    free(out);
    return ret;
}

/* console.txt: which console this archive is from, so archives of several consoles (an
   old 3DS, a New 3DS XL, ...) can be shown side by side. Written once; "name" can be
   changed by hand. */
static void archiveConsole(void)
{
    FILE* f = fopen(ARC("console.txt"), "r");
    if (f) { fclose(f); return; }
    static const char* const models[] = { "3DS", "3DS XL", "New 3DS", "2DS", "New 3DS XL", "New 2DS XL" };
    u8 model = 0xFF;
    u64 hash = 0;
    SVC_BEGIN();
    if (g_svcCfg)
    {
        CFGU_GetSystemModel(&model);
        CFGU_GenHashConsoleUnique(0x3D5A, &hash);   /* differs per console, says nothing else */
    }
    SVC_END();
    f = fopen(ARC("console.txt"), "w");
    if (!f) return;
    const char* m = model < 6 ? models[model] : "?";
    fprintf(f, "model=%s\nid=%016llX\nname=%s\n", m, (unsigned long long)hash, m);
    fclose(f);
}

/* this console's folder: activity/3ds-<id>. The id is the one in console.txt (as written
   by earlier versions), else made from the console like there. The first versions wrote
   straight into activity/: those files are moved (only renamed) - the other folders
   (pc-..., 3ds-... of other consoles) stay. */
static void archiveInit(void)
{
    mkdir("sdmc:/3ds", 0777);
    mkdir("sdmc:/3ds/3DS-Link", 0777);
    mkdir(ARC_ROOT, 0777);
    unsigned long long id = 0;
    FILE* f = fopen(ARC_ROOT "/console.txt", "r");
    if (f)
    {
        char line[96];
        while (fgets(line, sizeof(line), f))
            if (sscanf(line, "id=%llx", &id) == 1) break;
        fclose(f);
    }
    SVC_BEGIN();
    if (id == 0 && g_svcCfg)
    {
        u64 hash = 0;
        CFGU_GenHashConsoleUnique(0x3D5A, &hash);
        id = hash;
    }
    SVC_END();
    snprintf(g_arcName, sizeof(g_arcName), "3ds-%016llX", id);
    snprintf(g_arcDir, sizeof(g_arcDir), ARC_ROOT "/%s", g_arcName);
    mkdir(g_arcDir, 0777);
    DIR* d = opendir(ARC_ROOT);
    if (!d) return;
    struct dirent* e;
    char names[48][64];
    int n = 0;
    while ((e = readdir(d)) != NULL && n < 48)
    {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (!strncmp(e->d_name, "pc-", 3) || !strncmp(e->d_name, "3ds-", 4)) continue;
        if (strlen(e->d_name) >= sizeof(names[0])) continue;
        snprintf(names[n++], sizeof(names[0]), "%s", e->d_name);
    }
    closedir(d);
    for (int i = 0; i < n; i++)
    {
        char from[160], to[160];
        snprintf(from, sizeof(from), ARC_ROOT "/%s", names[i]);
        snprintf(to, sizeof(to), "%s/%s", g_arcDir, names[i]);
        struct stat st;
        if (stat(to, &st) != 0) rename(from, to);
    }
}

/* the archive is brought up to date beside the app (it can take a few seconds the first
   time): the screen stays usable, a line says what is going on */
static Thread g_arcThread;
static volatile bool g_arcBusy;

/* arg != NULL: only the play history (a PC asks for the newest after a game): the system data,
   icons and steps once at the start are enough - each time they took 1-13 s, and meanwhile
   3DS Link was slow to use after every game */

/* the system data, icons and steps (8-18 s, a lot of reading on the SD card and NAND): at
   most every 6 hours, and only once an emulator has had its list (they slowed down the start
   up to the game list) */
static bool archiveFullDue(void)
{
    FILE* f = fopen(ARC("full-scan.txt"), "r");
    if (!f) return true;
    unsigned long long last = 0;
    bool ok = fscanf(f, "%llu", &last) == 1;
    fclose(f);
    u64 now = osGetTime();
    return !ok || now < last || now - last > 6ULL * 3600 * 1000;
}

static void archiveFullDone(void)
{
    FILE* f = fopen(ARC("full-scan.txt"), "w");
    if (!f) return;
    fprintf(f, "%llu\n", (unsigned long long)osGetTime());
    fclose(f);
}

static void archiveThread(void* arg)
{
    const bool onlyHistory = arg != NULL;
    g_arcBusy = true;
    g_arcHistBusy = true;
    /* (at the start: what the Activity Log holds, for checking - here, not in the main loop:
       reading it took a while and 3DS Link waited) */
    u64 t0 = osGetTime();
    int added = archiveSync();
    /* (once seen right after the start, 16.12.: the Activity Log not readable for a moment -
       tried again twice, 3 s apart; nothing is lost otherwise, the next run takes it all) */
    for (int again = 0; added < 0 && again < 2 && g_running; again++)
    {
        playCheckLog("archive: not read (%s) - again in 3 s\n", g_arcFail);
        svcSleepThread(3000000000LL);
        added = archiveSync();
    }
    if (!onlyHistory) archiveConsole();
    u64 t1 = osGetTime();
    /* the entries are what counts: said now, the system data goes on quietly */
    g_arcHistBusy = false;
    GLOCK();
    if (added > 0) snprintf(g_statusText, sizeof(g_statusText), T(S_ARC_OK), added);
    else if (added < 0) snprintf(g_statusText, sizeof(g_statusText), "%s", T(S_ARC_FAIL));
    else snprintf(g_statusText, sizeof(g_statusText), "%s", T(S_ARC_SAME));
    GUNLOCK();
    if (!onlyHistory && archiveFullDue())
    {
        /* first the start: an emulator connected for 3 s (it has sent its list), at most 15 s */
        u64 since = 0;
        for (int i = 0; i < 150 && !g_arcHurry && g_running; i++)
        {
            if (anyConnected()) { if (!since) since = osGetTime(); }
            else since = 0;
            if (since && osGetTime() - since > 3000) break;
            svcSleepThread(100000000LL);
        }
        t1 = osGetTime();
        if (!g_arcHurry && g_running && !g_suspended)
        {
            u64 a = osGetTime();
            archiveSysFiles();
            u64 b = osGetTime();
            archiveIcons();
            u64 c = osGetTime();
            archiveSteps();
            archiveFullDone();
            playCheckLog("archive: system data %lu ms, icons %lu ms, steps %lu ms\n", (unsigned long)(b - a),
                         (unsigned long)(c - b), (unsigned long)(osGetTime() - c));
        }
    }
    playCheckLog("archive: %d new entries, now %lld, %lu ms; system data and steps %lu ms\n", added,
                 (long long)g_arcCount, (unsigned long)(t1 - t0), (unsigned long)(osGetTime() - t1));
    g_arcLast = osGetTime();
    g_arcBusy = false;
}

static void archiveStart(bool onlyHistory)
{
    g_arcBusy = true;   /* already now: a PC asking in between waits */
    snprintf(g_statusText, sizeof(g_statusText), "%s", T(S_ARC_BUSY));
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    void* arg = onlyHistory ? (void*)1 : NULL;
    g_arcThread = threadCreate(archiveThread, arg, 0x8000, prio + 2, -2, false);
    if (!g_arcThread) archiveThread(arg);
}

/* waits until it is done (before the clock is moved, and before the app ends) */
static void archiveWait(void)
{
    if (!g_arcThread) return;
    g_arcHurry = true;   /* (only the system data is skipped: the entries are always written) */
    threadJoin(g_arcThread, U64_MAX);
    g_arcHurry = false;
    threadFree(g_arcThread);
    g_arcThread = NULL;
}

/* battery, charging, WiFi and the lid. The services are only opened for the
   moment of asking (see lcdBacklight). */
static void readConsoleState(bool battery)
{
    if (battery)
    {
        u8 pct = 255;
        SVC_BEGIN();
        if (g_svcMcu)
        {
            if (R_FAILED(MCUHWC_GetBatteryLevel(&pct)) || pct > 100) pct = 255;
        }
        SVC_END();
        SVC_BEGIN();
        if (g_svcPtmu)
        {
            u8 charging = 0, level = 0;
            if (R_SUCCEEDED(PTMU_GetBatteryChargeState(&charging))) g_charging = charging != 0;
            if (pct == 255 && R_SUCCEEDED(PTMU_GetBatteryLevel(&level)) && level <= 5) pct = level * 20;
        }
        SVC_END();
        g_battery = pct;
    }
    u8 w = osGetWifiStrength();
    g_wifi = w <= 3 ? w : 255;
    if (g_wifi < g_wifiMin) g_wifiMin = g_wifi;
}

/* connected to the WiFi access point (ac service, opened only for asking) */
static bool wifiConnected(void)
{
    u32 st = 0;
    SVC_BEGIN();
    if (g_svcAc)
    {
        Result r = ACU_GetWifiStatus(&st);
        if (R_SUCCEEDED(r)) { SVC_END(); return st != 0; }
    }
    SVC_END();
    return osGetWifiStrength() > 0;
}

static bool readLidClosed(void)
{
    u8 open = 1;
    SVC_BEGIN();
    if (g_svcPtmu)
    {
        PTMU_GetShellState(&open);
    }
    SVC_END();
    return open == 0;
}

/* battery, WiFi and the lid in a thread of their own: the power service (ptm) also keeps the
   Activity Log, and while the archive or a play note had it busy, asking for the battery in
   the main loop froze the app for seconds (the top screen stood still at the start) */
/* ------------------------------------------------------------------ */
/* Kernel memory snapshots (diagnosis of the crash at quitting, 13.12.)
   Every crash (dumps 4-24) is the kernel stopping itself because an allocation failed while the
   service manager made a port: one of the kernel's fixed object pools ran out over a session of
   ~30-45 minutes. The handle counts of all processes stay flat, so the counts cannot say which
   pool. Here the kernel's own memory (its objects live in it) is copied to the SD card: at each
   start of the app and every 10th wake. Compared offline, the snapshots show which kind of
   kernel object piles up. Only read - nothing in the kernel is changed. Reading goes through
   Luma3DS's svcCustomBackdoor; each page is first translated by the MMU and only read if it is
   ordinary memory (FCRAM or AXI WRAM) - never a hardware register, never an unmapped page. */
#define KMEM_BASE 0xFFF00000u
#define KMEM_PAGES 256u           /* 0xFFF00000..0xFFFFFFFF, 1 MB */
typedef struct { u32* out; u32* pa; } KmemArgs;

static Result svcCustomBackdoorLuma(void* func, void* arg)
{
    register u32 r0 __asm__("r0") = (u32)func;
    register u32 r1 __asm__("r1") = (u32)arg;
    __asm__ volatile("svc 0x80" : "+r"(r0), "+r"(r1) : : "r2", "r3", "r12", "lr", "memory");
    return (Result)r0;
}

/* runs in kernel mode (called by Luma's backdoor): plain code, no library calls */
static void __attribute__((noinline)) kmemCopyKernel(KmemArgs* a)
{
    for (u32 p = 0; p < KMEM_PAGES; p++)
    {
        u32 va = KMEM_BASE + p * 0x1000u;
        u32 par;
        __asm__ volatile("mcr p15, 0, %0, c7, c8, 0" : : "r"(va));          /* VA -> PA, privileged read */
        __asm__ volatile("mcr p15, 0, %0, c7, c5, 4" : : "r"(0));           /* flush prefetch (ISB) */
        __asm__ volatile("mrc p15, 0, %0, c7, c4, 0" : "=r"(par));
        u32* dst = a->out + p * 1024u;
        if (par & 1) { a->pa[p] = 0xFFFFFFFFu; continue; }                  /* not mapped */
        u32 pa = par & 0xFFFFF000u;
        a->pa[p] = pa;
        bool ram = (pa >= 0x1FF80000u && pa < 0x20000000u) || (pa >= 0x20000000u && pa < 0x30000000u);
        if (!ram) { a->pa[p] = pa | 1u; continue; }                          /* device: not read */
        const volatile u32* src = (const volatile u32*)va;
        for (u32 i = 0; i < 1024u; i++) dst[i] = src[i];
    }
}


/* Counts of the two kernel object kinds that the snapshots showed running out (13.12.):
   ports (153 in all on this firmware - the crash comes when none is left) and threads (300 in
   all; the socket service keeps one ended thread per run). Read in kernel mode like the
   snapshots, page by page through the MMU; the object kinds are told apart by their vtable
   addresses, which belong to this kernel version - if they don't match, the counts are 0. */
#define KOBJ_FIRST 0xFFF70000u
#define KOBJ_PAGES 61u            /* 0xFFF70000..0xFFFAD000: the kernel's object memory */
#define KOBJ_OWNERS 64   /* (16 was too few for the live threads: ~45 processes - 13.12.) */
typedef struct { u32 ports, threads, ended, pages, live; u32 nOwn; char own[KOBJ_OWNERS][8]; u32 ownCnt[KOBJ_OWNERS]; u32 ownTid[KOBJ_OWNERS]; } KobjCount;
static void __attribute__((noinline)) kobjCountKernel(KobjCount* c)
{
    c->ports = c->threads = c->ended = c->pages = c->nOwn = 0;
    /* An object may run on into the next page (13.12.: threads near a page end were not
       counted) - so first every page is checked; if any is not ordinary memory, nothing is
       read at all */
    for (u32 p = 0; p < KOBJ_PAGES; p++)
    {
        u32 va = KOBJ_FIRST + p * 0x1000u, par;
        __asm__ volatile("mcr p15, 0, %0, c7, c8, 0" : : "r"(va));
        __asm__ volatile("mcr p15, 0, %0, c7, c5, 4" : : "r"(0));
        __asm__ volatile("mrc p15, 0, %0, c7, c4, 0" : "=r"(par));
        u32 pa = par & 0xFFFFF000u;
        if ((par & 1) || !(pa >= 0x1FF80000u && pa < 0x20000000u)) { c->pages = p; return; }
    }
    for (u32 p = 0; p < KOBJ_PAGES; p++)
    {
        u32 va = KOBJ_FIRST + p * 0x1000u, par;
        __asm__ volatile("mcr p15, 0, %0, c7, c8, 0" : : "r"(va));
        __asm__ volatile("mcr p15, 0, %0, c7, c5, 4" : : "r"(0));
        __asm__ volatile("mrc p15, 0, %0, c7, c4, 0" : "=r"(par));
        if (par & 1) continue;
        u32 pa = par & 0xFFFFF000u;
        if (!(pa >= 0x1FF80000u && pa < 0x20000000u)) continue;
        c->pages++;
        const volatile u32* w = (const volatile u32*)va;
        for (u32 i = 0; i < 1024u; i++)
        {
            u32 x = w[i];
            if (x == 0xFFF2E664u) c->ports++;
            else if (x == 0xFFF2E7FCu && va + i * 4u + 0xB0u <= KOBJ_FIRST + KOBJ_PAGES * 0x1000u && w[i + 11] == 0xFFF2E868u)
            {
                c->threads++;
                bool isEnded = ((const volatile u8*)&w[i])[0x7D] != 0;
                if (isEnded) c->ended++;
                if (c->live ? !isEnded : isEnded)
                {
                    /* whose: thread +0x80 owner process, process +0xB8 code set, code set +0x50
                       name (8 bytes) - read only if each pointer lies in the object memory */
                    u32 own = w[i + 0x20], tid = w[i + 0x21];
                    char nm[8] = { '?', 0, 0, 0, 0, 0, 0, 0 };
                    if (own >= KOBJ_FIRST && own < KOBJ_FIRST + KOBJ_PAGES * 0x1000u - 0x100u)
                    {
                        u32 cs = *(const volatile u32*)(own + 0xB8u);
                        if (cs >= KOBJ_FIRST && cs < KOBJ_FIRST + KOBJ_PAGES * 0x1000u - 0x60u)
                            for (int k = 0; k < 8; k++) nm[k] = *(const volatile char*)(cs + 0x50u + k);
                    }
                    u32 j;
                    for (j = 0; j < c->nOwn; j++)
                    {
                        int same = 1;
                        for (int k = 0; k < 8; k++) if (c->own[j][k] != nm[k]) { same = 0; break; }
                        if (same) break;
                    }
                    if (j == c->nOwn && c->nOwn < KOBJ_OWNERS)
                    {
                        for (int k = 0; k < 8; k++) c->own[j][k] = nm[k];
                        c->ownCnt[j] = 0; c->ownTid[j] = 0; c->nOwn++;
                    }
                    if (j < c->nOwn) { c->ownCnt[j]++; if (tid > c->ownTid[j]) c->ownTid[j] = tid; }
                }
            }
        }
    }
}
/* live threads of the ac and socket services, at three steps of the start: which step of
   the app makes the thread that each of them keeps after the app has ended (13.12.: one per
   run each, ac's always 3 ids before socket's) */
static u32 g_startThr[3][2];
/* These counts read the kernel's memory (Luma's backdoor) - a tool for looking into problems,
   not for every start: only while the file sd:/3ds/3DS-Link/kernel-check exists (15.12.) */
static bool kobjWanted(void)
{
    static int wanted = -1;
    if (wanted < 0)
    {
        struct stat st;
        wanted = lumaRuns() && stat("sdmc:/3ds/3DS-Link/kernel-check", &st) == 0 ? 1 : 0;
    }
    return wanted == 1;
}
static void kobjStartStep(int step)
{
    if (!kobjWanted()) return;
    static KobjCount c;
    c.live = 1;
    svcCustomBackdoorLuma((void*)kobjCountKernel, &c);
    c.live = 0;
    g_startThr[step][0] = g_startThr[step][1] = 0xFFFF;
    for (u32 j = 0; j < c.nOwn; j++)
    {
        if (!memcmp(c.own[j], "ac\0", 3)) g_startThr[step][0] = c.ownCnt[j];
        if (!memcmp(c.own[j], "socket\0", 7)) g_startThr[step][1] = c.ownCnt[j];
    }
}
static void kobjLine(const char* when)
{
    if (!kobjWanted()) return;
    static KobjCount c;
    static bool startShown = false;
    if (!startShown)
    {
        startShown = true;
        playCheckLog("start: live threads of ac/socket - before the services %lu/%lu, after the system services %lu/%lu, after socInit %lu/%lu\n",
                     (unsigned long)g_startThr[0][0], (unsigned long)g_startThr[0][1],
                     (unsigned long)g_startThr[1][0], (unsigned long)g_startThr[1][1],
                     (unsigned long)g_startThr[2][0], (unsigned long)g_startThr[2][1]);
    }
    c.live = 0;
    svcCustomBackdoorLuma((void*)kobjCountKernel, &c);
    if (!c.ports && !c.threads)
    {
        playCheckLog("kernel objects %s: not counted (other kernel version, %lu pages)\n", when, (unsigned long)c.pages);
        return;
    }
    /* the ended threads by process: name count (newest thread id) - which service keeps them */
    char by[200];
    int n = 0;
    by[0] = 0;
    for (u32 j = 0; j < c.nOwn && n < (int)sizeof(by) - 24; j++)
    {
        char nm[9];
        memcpy(nm, c.own[j], 8);
        nm[8] = 0;
        for (int k = 0; k < 8; k++) if (nm[k] && (nm[k] < 32 || nm[k] > 126)) nm[k] = '?';
        n += snprintf(by + n, sizeof(by) - n, " %s:%lu(%lu)", nm, (unsigned long)c.ownCnt[j], (unsigned long)c.ownTid[j]);
    }
    playCheckLog("kernel objects %s: ports %lu of 153, threads %lu of 300 (%lu of them ended:%s)\n", when,
                 (unsigned long)c.ports, (unsigned long)c.threads, (unsigned long)c.ended, by);
}

static void __attribute__((unused)) kmemSnapshot(void)
{
    if (!lumaRuns()) return;
    static u32* buf = NULL;
    static u32 pa[KMEM_PAGES];
    if (!buf) buf = (u32*)malloc(KMEM_PAGES * 0x1000u);
    if (!buf) { playCheckLog("kmem: no memory for the snapshot\n"); return; }
    memset(buf, 0, KMEM_PAGES * 0x1000u);   /* (every page touched in user mode first) */
    memset(pa, 0, sizeof(pa));
    KmemArgs args = { buf, pa };
    u64 t0 = osGetTime();
    Result r = svcCustomBackdoorLuma((void*)kmemCopyKernel, &args);
    u32 readPages = 0;
    for (u32 p = 0; p < KMEM_PAGES; p++) if (pa[p] != 0xFFFFFFFFu && !(pa[p] & 1)) readPages++;
    /* number: one more than the last one (kept: the last 40) */
    mkdir("sdmc:/3ds/3DS-Link/kmem", 0777);
    u32 seq = 0;
    FILE* f = fopen("sdmc:/3ds/3DS-Link/kmem/seq.txt", "r");
    if (f) { if (fscanf(f, "%lu", (unsigned long*)&seq) != 1) seq = 0; fclose(f); }
    seq++;
    f = fopen("sdmc:/3ds/3DS-Link/kmem/seq.txt", "w");
    if (f) { fprintf(f, "%lu\n", (unsigned long)seq); fclose(f); }
    char path[96];
    if (seq > 40) { snprintf(path, sizeof(path), "sdmc:/3ds/3DS-Link/kmem/kmem-%04lu.bin", (unsigned long)(seq - 40)); remove(path); }
    snprintf(path, sizeof(path), "sdmc:/3ds/3DS-Link/kmem/kmem-%04lu.bin", (unsigned long)seq);
    f = fopen(path, "wb");
    if (!f) { playCheckLog("kmem: %s not written\n", path); return; }
    u32 hdr[8] = { 0x4D454D4Bu /* "KMEM" */, 1, KMEM_BASE, KMEM_PAGES,
                   (u32)(svcGetSystemTick() / SYSCLOCK_ARM11), (u32)osGetTime(), (u32)(osGetTime() >> 32), 0 };
    char tag[16] = { 0 };
    snprintf(tag, sizeof(tag), "%s", g_kmemTag);
    fwrite(hdr, 1, sizeof(hdr), f);
    fwrite(tag, 1, sizeof(tag), f);
    fwrite(pa, 1, sizeof(pa), f);
    fwrite(buf, 1, KMEM_PAGES * 0x1000u, f);
    fclose(f);
    playCheckLog("kmem: snapshot %lu (%s) - result %08lX, %lu pages read, %lu ms\n", (unsigned long)seq, tag,
                 (unsigned long)r, (unsigned long)readPages, (unsigned long)(osGetTime() - t0));
}

/* The 3DS's network daemon (ndm) runs StreetPass, SpotPass and friends on the same WiFi in the
   background. An app that needs the network for itself says so, as online games do; the daemons
   then leave the radio alone. In a thread of its own: ndm may first finish what runs. Config
   "ndm=0" leaves it as it was (to compare). */
static volatile bool g_ndmHeld = false;
static void ndmThread(void* arg)
{
    (void)arg;
    const u64 t0 = osGetTime();
    Result r = ndmuInit();
    if (R_SUCCEEDED(r))
    {
        r = NDMU_EnterExclusiveState(NDM_EXCLUSIVE_STATE_INFRASTRUCTURE);
        if (R_SUCCEEDED(r)) g_ndmHeld = true;
        else ndmuExit();
    }
    playCheckLog("network: for this app alone (ndm): result %08lX after %lu ms\n", (unsigned long)r, (unsigned long)(osGetTime() - t0));
}

static void stateThread(void* arg)
{
    (void)arg;
    u64 lastBattery = 0;
    while (g_running)
    {
        u64 now = osGetTime();
        if (g_suspended) { svcSleepThread(200000000LL); continue; }   /* (HOME Menu, asleep) */
        if (g_kmemWant) { g_kmemWant = 0; kmemSnapshot(); }
        if (g_instWanted) { g_instWanted = false; readInstalled(); }
        bool bat = lastBattery == 0 || now - lastBattery >= 30000;
        if (bat) lastBattery = now;
        {
            u64 beat = g_inputBeat;
            if (beat && !g_inStallStage && (s64)(osGetTime() - beat) > 300) { g_inStallFrom = beat; g_inStallStage = g_inputStage; }
        }
        {
            /* (a big transfer may wait inside the service for the PC to take more) */
            static u64 stuckFrom = 0, toldAt = 0;
            static int told = 0;
            const u32 waits = socLongestPass();
            if (waits >= (g_bulkActive ? 30000u : (u32)NET_STUCK_MS))
            {
                if (!g_netStuck) { stuckFrom = now - waits; told = 0; }
                if (told < 6 && (told == 0 || now - toldAt >= 5000))
                {
                    /* (a few times: whether single calls still come through in between) */
                    char who[200], done[80];
                    socHolders(who, sizeof(who));
                    size_t dl = 0;
                    for (int i = 0; i < SOCW_COUNT && dl < sizeof(done); i++)
                        dl += (size_t)snprintf(done + dl, sizeof(done) - dl, "%s%lu", i ? "/" : "", (unsigned long)g_socDone[i]);
                    playCheckLog("network: the socket service does not answer - waiting in it: %s (WiFi %d, calls done %s)\n",
                                 who, (int)g_wifi, done);
                    told++;
                    toldAt = now;
                }
                g_netStuck = true;
            }
            else if (g_netStuck)
            {
                playCheckLog("network: the socket service answers again after %lu ms\n", (unsigned long)(now - stuckFrom));
                g_netStuck = false;
                g_netHeal = true;
            }
        }
        checkLogFlush();   /* (before the services below: they may hang as well) */
        readConsoleState(bat);
        if (g_keepAwake) g_lidClosed = readLidClosed();   /* else the sleep hooks tell */
        for (int i = 0; i < 5 && g_running; i++) svcSleepThread(100000000LL);
    }
}

/* each step of quitting, written out at once: if the 3DS crashes on the way, the last line
   says where (sdmc:/3ds/3DS-Link/exit-log.txt, anew each time) */
static char g_exitBuf[1024];
static size_t g_exitLen = 0;
static bool g_exitUnclean = false;
static bool g_exitStuck = false;   /* the socket service does not answer: each step written at once */
static void exitStep(const char* what)
{
    if (g_exitStuck)
    {
        FILE* f = fopen("sdmc:/3ds/3DS-Link/activity-check.txt", "a");
        if (f) { fprintf(f, "quit: %s\n", what); fclose(f); }
        return;
    }
    /* Collected, and written to the check log only if quitting did not go cleanly (a thread
       still inside a service, the sockets or services left to the system): a clean quit
       writes nothing - while quitting the system writes its Activity Log and a file access
       could wait ~5.5 s (the HOME Menu waited as long). 12.12.: the socket service still
       kept 1 handle more after each run of the app, the ac service too - this says whether
       the app left them to the system. */
    if (strstr(what, "still") || strstr(what, "left to")) g_exitUnclean = true;
    int n = snprintf(g_exitBuf + g_exitLen, sizeof(g_exitBuf) - g_exitLen, "quit: %s\n", what);
    if (n > 0 && g_exitLen + (size_t)n < sizeof(g_exitBuf)) g_exitLen += (size_t)n;
}

/* (main thread, quitting) the process ends with a thread still waiting in a service: nothing is
   asked of that service any more, the system is told that the app ends, and the system closes
   the rest. As libctru's own way out, only without giving the heap back first (threads still
   use it) */
static void endHard(aptHookCookie* hook, bool vidEnded)
{
    if (!g_exitStuck)
    {
        g_exitStuck = true;
        FILE* f = fopen("sdmc:/3ds/3DS-Link/activity-check.txt", "a");
        if (f) { fwrite(g_exitBuf, 1, g_exitLen, f); fclose(f); }
    }
    char who[200];
    socHolders(who, sizeof(who));
    exitStep(who);
    if (vidEnded && g_mvdReady) mvdstdExit();
    setTopBacklight(true);
    setBottomBacklight(true);
    aptUnhook(hook);
    gfxExit();
    extern void __appExit(void);
    extern void (*__system_retAddr)(void);
    const bool loader = __system_retAddr != NULL;   /* (started by a homebrew loader) */
    __appExit();
    if (!loader && __system_retAddr) __system_retAddr();   /* (tells the system: closed) */
    svcExitProcess();
}
/* (quitting, every other thread has ended) all sockets closed, the service let go */
static void socTeardown(void* arg)
{
    (void)arg;
    for (int i = 0; i < SERVER_SLOTS; i++) slotClose(i, -1);   /* (none should be left) */
    LightLock_Lock(&g_acceptLock);
    if (g_listenFd >= 0) close(g_listenFd);
    g_listenFd = -1;
    LightLock_Unlock(&g_acceptLock);
    if (g_udpFd >= 0) close(g_udpFd);
    g_udpFd = -1;
    if (g_videoFd >= 0) close(g_videoFd);
    g_videoFd = -1;
    /* and every socket of this app the service still has (12.12.: the socket service
       kept 4 more handles after each run of the app - one per socket left open; they
       stayed until the 3DS was switched off) */
    if (g_socUp) SOCU_CloseSockets();
    if (g_socUp) { g_socUp = false; socExit(); }
}

/* the GBA settings in the menu: with a GBA game, or without a game in the GBA tab */
static bool gbaHere(void) { return g_gameStarted ? gbaActive() : g_tab == 2; }

int main(int argc, char** argv)
{
    g_appStart = osGetTime();
    LightLock_Init(&g_checkLock);
    g_checkInit = true;
    (void)argc; (void)argv;

    gfxInitDefault();
    gfxSetScreenFormat(GFX_BOTTOM, GSP_RGB565_OES);
    gfxSetDoubleBuffering(GFX_BOTTOM, true);
    PrintConsole top;
    consoleInit(GFX_TOP, &top);
    osSetSpeedupEnable(true);
    irrstInit();   /* C-stick / ZL / ZR on New 3DS */
    /* the system services, held while the app is in front (see g_svcLock) */
    RecursiveLock_Init(&g_svcLock);
    kobjStartStep(0);
    svcOpenAll();
    kobjStartStep(1);
    LightLock_Init(&g_lock);
    LightLock_Init(&g_ackLock);
    LightLock_Init(&g_nackLock);
    LightLock_Init(&g_cmdLock);
    LightLock_Init(&g_acceptLock);
    LightLock_Init(&g_slotLock);
    LightLock_Init(&g_favsLock);
    LightLock_Init(&g_instLock);
    static aptHookCookie hookCookie;
    aptHook(&hookCookie, aptHookFunc, NULL);
    /* HOME opens the 3DS Link menu (games never see it); HOME in the menu: the HOME Menu */
    aptSetHomeAllowed(false);
    moveOldFiles();
    loadConfig();
    setVideoGeometry(g_client);
    loadLanguageFiles();
    applyLanguage();
    /* the Activity Log: what it holds (only read, for checking), and a game noted as started
       before the app ended unexpectedly gets its end now */
    archiveInit();
    loadPcs();
    if (g_playLogOpen) playLogTick(false, 0);
    playLogStartThread();
    loadFavs();
    g_fl = &g_gbaList;
    scanGames();
    g_fl = &g_dsList;
    scanGames();

    u32* socBuf = (u32*)memalign(SOC_ALIGN, SOC_BUFFERSIZE);
    g_payload = (uint8_t*)malloc(LINK_MAX_PAYLOAD + LINK_MAX_PATH + 64);
    g_outbuf = (uint8_t*)malloc(LINK_MAX_PAYLOAD);
    if (socBuf && g_payload && g_outbuf) g_socUp = R_SUCCEEDED(socInit(socBuf, SOC_BUFFERSIZE));
    kobjStartStep(2);
    if (!g_socUp)
    {
        printf("\x1b[1;1H\x1b[36m%s\x1b[0m\n\n", T(S_TITLE));
        printf("\x1b[31m%s\x1b[0m\n", T(S_WIFI_FAIL));
        printf("%s\n", T(S_WIFI_FAIL2));
        while (aptMainLoop())
        {
            hidScanInput();
            if (hidKeysDown() & KEY_START) break;
            gspWaitForVBlank();
        }
        /* the same order as at the normal end: the background thread (it may be in the middle
           of a question to ptm) done before the services it uses go */
        aptSetHomeAllowed(true);
        playLogStopThread();
        archiveWait();
        irrstExit();
        svcCloseAll();
        aptUnhook(&hookCookie);
        gfxExit();
        return 0;
    }

    struct in_addr ip;
    ip.s_addr = gethostid();

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    g_listenFd = openListenSocket();
    if (g_listenFd >= 0) playCheckLog("listen: ready on port %d\n", g_listenPort);
    else playCheckLog("listen: all ports still taken - trying again\n");
    g_udpFd = openUdpSocket(LINK_UDP_PORT, 0);
    markInputPriority(g_udpFd);
    g_videoFd = openUdpSocket(LINK_VIDEO_PORT, 128 * 1024);   /* room for bursts of tile packets */
    LightEvent_Init(&g_vringEvent, RESET_ONESHOT);
    LightEvent_Init(&g_picEvent, RESET_ONESHOT);

    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    /* lower number = higher priority. The input thread is tiny and sleeps 4 ms
       per round: it goes first. The video and server threads come AFTER the main
       thread: with a lot of picture data they can keep the CPU busy all the time,
       and above the main thread they starved it - the app froze and not even the
       HOME button worked any more. The main thread sleeps most of each frame
       (waiting for the screen), so they still get plenty of time. */
    Thread inp = threadCreate(inputThread, NULL, 0x4000, prio - 2, -2, false);
    Thread vid = threadCreate(videoThread, NULL, 0x4000, prio + 1, -2, false);
    /* taking packets from the socket is tiny work: above the main thread, so the
       socket buffer is emptied even while the main thread or the decoder is busy */
    Thread vrx = threadCreate(videoRecvThread, NULL, 0x4000, prio - 1, -2, false);
    Thread srvs[SERVER_SLOTS];
    for (int i = 0; i < SERVER_SLOTS; i++)
        srvs[i] = threadCreate(serverThread, (void*)(intptr_t)i, 0x4000, prio + 1, -2, false);
    Thread stateThr = threadCreate(stateThread, NULL, 0x2000, prio + 2, -2, false);
    Thread ndmThr = g_ndmWant ? threadCreate(ndmThread, NULL, 0x2000, prio + 2, -2, false) : NULL;
    /* the archive once the app listens: the SD card free for the game list until then */
    archiveStart(false);

    u32 lastVideoFrames = (u32)-1;
    bool lastZoom = !g_zoom, lastHaveVideo = true;
    bool savedZoom = g_zoom;
    int menuCursor = 0, menuTop = 0, linkCursor = 0, clockCursor = 0, timeCursor = 0;
    u64 lastStateRead = 0, lastBatteryRead = 0, lastWakeTry = 0, lastWakeCheck = 0, wifiSince = 0;
    u32 heardAtTry = 0;   /* g_netHeard at the last socket restart */
    bool noIpWait = false; u64 ipSeenAt = 0, lastIpCheck = 0;   /* a restart that came before the IP address */
    bool serviceBroken = false;   /* listening fails with the address there: restart */
    int wakeTries = 0, wakePutOffs = 0;
    u32 wakeSeen = 0;
    /* this wake's timing (main thread's part; the rest in g_wake*At): WiFi back, the first
       socket restart done and how long it took; reported: the line was written */
    u64 wakeWifiAt = 0, wakeRestartAt = 0, wakeRestartMs = 0;
    bool wakeReported = true;
    bool sleepApplied = false, keepAwakeApplied = false, wasLidDark = false;
    bool isNew3DS = false;
    APT_CheckNew3DS(&isNew3DS);
    /* the tab of the emulator used last; each file list starts on its game played last */
    int tabCursor[3] = { 0, 0, 0 }, tabTop[3] = { 0, 0, 0 };
    for (int k = 0; k < 3; k += 2)
    {
        g_fl = k == 2 ? &g_gbaList : &g_dsList;
        if (g_lastGame[0]) { int i = findGame(g_lastGame); if (i >= 0) tabCursor[k] = i; }
    }
    g_tab = CI(g_client);
    g_fl = g_tab == 2 ? &g_gbaList : &g_dsList;
    menuCursor = tabCursor[g_tab];
    const int LIST_ROWS = 14;
    int redrawBoth = 2;

    u32 rotLooked = 0;          /* g_rotWritten when the main loop last looked at the ring */
    u64 bodyTick = 0;           /* when this round's work began (after the wait below) */
    u32 bodyPeakUs = 0;         /* how long that work took lately (slowly falling peak) */
    bool lagPending = false;    /* a picture was drawn: its delay is taken at the refresh */
    u32 lagPcHad = 0;
    while ((STAGE("aptMainLoop (HOME, sleep)"), aptMainLoop()) && g_running)
    {
        g_mainBeat = osGetTime();
        /* While pictures come: the round's work late in the refresh, not right after it. A
           picture decoded just after the refresh began waited for the next round and showed
           a whole refresh later (~17 ms of the ~80 ms delay). Now the loop waits until about
           11.5 ms into the refresh - or less, by how long its work took lately, so it is
           always done before the next refresh - or until the decoder puts a new picture into
           the ring, and draws then: shown at the very next refresh. The input is read after
           the wait (only fresher), and the screen changes at the same refresh as before, so
           the menus answer as quickly. Without pictures nothing changes. */
        {
            u64 lv = g_lastVideoTime;
            if (lv && g_gameStarted && g_vblankTick && osGetTime() - lv < 1000)
            {
                STAGE("waiting for a picture");
                s32 budgetUs = 16715 - 2500 - (s32)bodyPeakUs;
                if (budgetUs > 11500) budgetUs = 11500;
                const u64 perUs = SYSCLOCK_ARM11 / 1000000;
                u64 deadline = g_vblankTick + (budgetUs > 0 ? (u64)budgetUs * perUs : 0);
                while (g_rotWritten == rotLooked)
                {
                    u64 t = svcGetSystemTick();
                    if (t >= deadline) break;
                    LightEvent_WaitTimeout(&g_picEvent, (s64)((deadline - t) * 1000 / perUs));
                }
            }
        }
        bodyTick = svcGetSystemTick();
        STAGE("loop");
        if (g_stallStage)
        {
            playCheckLog("main loop stood still %lu ms at: %s\n", (unsigned long)(osGetTime() - g_stallFrom), g_stallStage);
            g_stallStage = NULL;
        }
        if (g_lockWaitLine)
        {
            playCheckLog("waited %lu ms for the lock at line %d (held from line %d)\n", (unsigned long)g_lockWaitMs,
                         g_lockWaitLine, g_lockWaitHeldAt);
            g_lockWaitLine = 0;
        }
        if (g_inStallStage && osGetTime() - g_inputBeat < 100)
        {
            playCheckLog("input thread stood still %lu ms at: %s\n", (unsigned long)(g_inputBeat - g_inStallFrom), g_inStallStage);
            g_inStallStage = NULL;
        }
        {
            static bool firstRound = true;
            if (firstRound)
            {
                firstRound = false;
                playCheckLog("start: app built " __DATE__ " " __TIME__ " (UTC)\n");
                playCheckLog("start: main loop %lu ms after the app started\n", (unsigned long)(osGetTime() - g_appStart));
                /* (the system's leaks add up until the 3DS is switched off: how long it runs) */
                char o[200];
                objectsLine(o, sizeof(o));
                playCheckLog("start: 3DS on for %lu min (without sleep); %s\n",
                             (unsigned long)(svcGetSystemTick() / SYSCLOCK_ARM11 / 60), o);
                handlesSurvey("at the start");
                kobjLine("at the start");
            }
        }
        if ((s64)(osGetTime() - g_inputBeat) > 500 && g_inputBeat)
        {
            /* the input thread waits in the socket service (see g_netStuck): the buttons for the
               menus are read here */
            static u32 was = 0;
            static u64 lastHere = 0;
            hidScanInput();
            const u32 held = hidKeysHeld();
            if (osGetTime() - lastHere > 500) was = held;   /* (just begun: what is held is not new) */
            lastHere = osGetTime();
            const u32 down = held & ~was;
            was = held;
            if ((down & KEY_A) && (held & KEY_L) && (held & KEY_R)) g_confirmPress = true;
            GLOCK();
            g_menuKeys |= down;
            g_input.keys = held;
            hidTouchRead(&g_input.touch);
            GUNLOCK();
        }
        static u64 healSince = 0;
        if (g_netStuck) healSince = 0;   /* (hangs again: the 30 s below start anew) */
        else if (g_netHeal)
        {
            /* All sockets anew, unless an emulator is back already. Each thread makes its own,
               under a pass - nothing here asks the socket service: it answered again just now,
               and may stop again (this loop would then hang, and with it the HOME button) */
            static u32 healGen = 0;
            if (!healSince) { healSince = osGetTime(); healGen = g_connectGen; }
            /* (a dead connection may count as there for a while: at most 30 s) */
            const bool back = g_connectGen != healGen || osGetTime() - healSince > 30000;
            const bool none = !anyConnected();
            if (back || none) { g_netHeal = false; healSince = 0; }
            if (!back && none)
            {
                playCheckLog("network: nothing connected any more - sockets made anew\n");
                g_hostIp = 0;
                g_hostIpUntil = osGetTime() + 60000;
                g_sockGen++;
            }
        }
        InputState in;
        GLOCK();
        in = g_input;
        GUNLOCK();

        if (g_clientChanged)
        {
            /* another emulator connected: its name in the texts, its picture size */
            g_clientChanged = false;
            applyLanguage();
            saveConfig();
            redrawBoth = 2;
            /* the list shows the games of the emulator that is connected */
            int want = CI(g_client);
            if (want != g_tab)
            {
                tabCursor[g_tab] = menuCursor; tabTop[g_tab] = menuTop;
                g_tab = want;
                g_fl = g_tab == 2 ? &g_gbaList : &g_dsList;
                menuCursor = tabCursor[g_tab]; menuTop = tabTop[g_tab];
            }
            if (!g_gameStarted && !g_linkMenuOpen) g_menuOpen = true;
        }
        if (g_sleepRestore && g_client == g_sleepClient)
        {
            /* back after the lid was closed: where it was - in the game if it was in the game */
            g_sleepRestore = false;
            if (g_gameStarted)
            {
                g_menuOpen = g_sleepMenuOpen;
                g_linkMenuOpen = g_sleepLinkMenu;
            }
            playCheckLog("wake: %s active again, %s\n", emulatorName(),
                         !g_gameStarted ? "no game running" : g_menuOpen ? "game list as before" :
                         g_linkMenuOpen ? "3DS Link menu as before" : "in the game");
            redrawBoth = 2;
        }
        else if (g_sleepRestore) g_sleepRestore = false;
        if (g_sleepKeep && g_wakeAt && !g_lidClosed && !g_suspended && osGetTime() - g_wakeAt > 60000)
        {
            /* it did not come back: the other one, if it is there */
            g_sleepKeep = false;
            const int other = otherConnected(CI(g_client));
            if (!g_connected[CI(g_client)] && other >= 0)
            {
                playCheckLog("wake: %s not back within 60 s - %s takes over\n", emulatorName(), clientName(other));
                switchActive(CLIENT_OF(other));
            }
        }
        bool native = NATIVE();

        /* a new game list from Azahar; the titles installed here known anew */
        {
            static u32 instSeen = 0;
            GLOCK();
            char* lib = g_libPending;
            g_libPending = NULL;
            GUNLOCK();
            bool instNew = instSeen != g_instGen;
            if (lib || instNew)
            {
                /* the cursor stays on the same game */
                char keep[220] = "";
                int cur = g_tab == 1 ? menuCursor : tabCursor[1];
                if (cur >= 0 && cur < g_libCount) libFavKey(&g_lib[cur], keep, sizeof(keep));
                instSeen = g_instGen;
                if (lib) { STAGE("game list from Azahar"); takeLibrary(lib); }
                else markInstalled();
                int i = keep[0] ? findLibKey(keep) : -1;
                int c = i >= 0 ? i : (cur < g_libCount ? cur : 0);
                if (c < 0) c = 0;
                if (g_tab == 1) menuCursor = c;
                else tabCursor[1] = c;
            }
        }
        /* the file lists (DS, GBA): what is on the PC changed - sorted anew (on the PC first),
           the cursor stays on the same game */
        {
            static u32 pcSeen = 0;
            if (pcSeen != g_onPcVersion)
            {
                pcSeen = g_onPcVersion;
                FileList* shown = g_fl;
                for (int k = 0; k < 3; k += 2)
                {
                    g_fl = k == 2 ? &g_gbaList : &g_dsList;
                    if (g_gameCount <= 0) continue;
                    int cur = g_tab == k ? menuCursor : tabCursor[k];
                    char keep[256] = "";
                    if (cur >= 0 && cur < g_gameCount) snprintf(keep, sizeof(keep), "%s", g_games[cur]);
                    sortGames();
                    int i = keep[0] ? findGame(keep) : -1;
                    if (i >= 0) { if (g_tab == k) menuCursor = i; else tabCursor[k] = i; }
                }
                g_fl = shown;
            }
        }
        /* a game was started: the one played last goes to the top of its list, the cursor
           with it (the list shows it first next time) */
        if (g_resortLists)
        {
            const int which = g_resortLists;
            g_resortLists = 0;
            FileList* shown = g_fl;
            for (int k = 0; k < 3; k += 2)
            {
                if (!(which & (k == 2 ? 4 : 1))) continue;
                g_fl = k == 2 ? &g_gbaList : &g_dsList;
                if (g_gameCount > 0) { sortGames(); if (g_tab == k) menuCursor = 0; else tabCursor[k] = 0; }
            }
            g_fl = shown;
            if ((which & 2) && g_libCount > 0) { qsort(g_lib, g_libCount, sizeof(LibGame), cmpLib); if (g_tab == 1) menuCursor = 0; else tabCursor[1] = 0; }
        }
        int listCount = g_tab == 1 ? g_libCount : g_gameCount;

        /* H.264 sends nothing while the picture stands still: keep showing it - but only while
           a game runs: once it ended, the 3DS Link screen as after starting (the last picture
           stayed on the bottom screen) */
        /* (read once, before the time: a packet in between would make it look like an age) */
        const u64 lastVideo = g_lastVideoTime;
        bool haveVideo = lastVideo != 0 && g_gameStarted &&
                         ((s64)(osGetTime() - lastVideo) < 3000 || (g_rotMode && g_tcpConnected));
        bool zoom = g_zoom;

        /* H.264: the newest decoded picture that is due (a backlog is shown at once) */
        bool newPicture = false;
        /* both H.264 and tiles: decoded pictures wait in the ring until they are due */
        {
            static u32 shownNo = 0, prevSrc = 0;
            static u64 prevShown = 0;
            /* if every picture lately waited clearly beyond its due time, the lock to the
               refreshes sits a refresh too late: move it one earlier (less delay) */
            static s32 heldMin = 0x7FFFFFFF;
            static int heldN = 0;
            static bool advance = false;
            u32 w = g_rotWritten;
            __sync_synchronize();
            rotLooked = w;
            /* the time of the refresh this round began with, not of this line: how long the
               loop took to get here varies, and would shift pictures near the edge to the next
               refresh. What is drawn now appears one refresh later (~17 ms) - all the margins
               below are counted from here, as they always were. (For one build on 11.12. this
               was the refresh it appears at, the margins unchanged: pictures were shown up to
               25 ms before they were due instead of 8, caught up 17 ms sooner - the wait for
               late pictures was used up, and 30 fps stood 3, then 1 refresh 2-3 times as often
               as on 06.12. (log: 1-refresh stands 5 -> 20 a minute, 3+ 11 -> 30) for ~3 ms
               less delay. The picture drawn late in the refresh stays: a picture decoded just
               after the refresh began is still shown at the next one.) */
            u64 now = g_vblankTime ? g_vblankTime : osGetTime();
            /* the picture timing's own margins (ms; from `now`, see above):
               even and smooth - shown at its place in the lock if due by 25 ms after the
               refresh (8 before it appears), caught up a refresh early only 25 ms behind, the
               newest of a backlog at once 50 ms behind. Fast: those of the 11.12. build (42,
               8, 33 - less delay, a stand of 3 and 1 refreshes now and then is its price).
               queueMax: this many pictures waiting in the ring and the newest is shown at
               once. It was 3, always - smooth waits up to 150 ms (9 pictures at 60 a
               second, 5 at 30) and could never keep them: past 2 pictures' time every
               picture jumped to the newest, ~10 pictures a second (log 11.12. 14:55: "waited
               122 ms", 7 of 297 pictures in steps of 2 refreshes); even at 60 a second did
               the same past 33 ms. Now the ring's room (two slots kept free: the one being
               decoded into and the one on the screen); a backlog from a WiFi pause still
               goes by the "behind" margin. Fast keeps 3: little delay first */
            const bool paceFast = g_fastPic, paceSmooth = g_smoothPic;
            const u64 mEarly = paceFast ? 42 : 25, mBehind = paceFast ? 8 : 25;
            const u64 mOverdue = paceFast ? 33 : 50, mNoLock = paceFast ? 25 : 8;
            const u32 queueMax = paceFast ? 3 : ROT_SLOTS - 3;
            if (w - shownNo > 1000) g_rotShownNo = shownNo = w - 1;   /* restarted */
            /* a new video session (see g_vidEpoch): nothing of the one before is shown, and
               its timing is not the measure for the new pictures (the picture lock to the
               last one shown, the PC's time stamps - a new game's start from 0) */
            const u32 epoch = g_vidEpoch;
            if (epoch != g_picEpoch)
            {
                g_picEpoch = epoch;
                g_picValid = false;
                prevSrc = 0;
                prevShown = 0;
                heldMin = 0x7FFFFFFF;
                heldN = 0;
                advance = false;
            }
            u32 staleTo = 0;
            bool stale = false;
            u32 first = shownNo + 1;
            if (w >= ROT_SLOTS - 1 && first < w - (ROT_SLOTS - 2)) first = w - (ROT_SLOTS - 2);
            int pick = -1;
            u32 pickNo = 0;
            bool pickForced = false;   /* (shown only because the ring was full) */
            for (u32 no = first; no != w + 1 && (s32)(w - no) >= 0; no++)
            {
                int slot = (int)(no % ROT_SLOTS);
                /* (decoded before the session changed: passed over; the ones after it are
                   newer - the ring is filled in order) */
                if (g_rotEpoch[slot] != epoch) { staleTo = no; stale = true; continue; }
                u64 due = g_rotDue[slot];
                u32 src = g_rotSrc[slot];
                s32 gap = (s32)(src - prevSrc);
                bool ok;
                if (src && src == prevSrc) ok = true;   /* the same picture, only refined: at once */
                else if (src && prevSrc && gap > 0 && gap <= 100 && prevShown)
                {
                    /* Locked to the refreshes: made 2 refreshes after the picture on the screen,
                       it is shown exactly 2 refreshes after it - a due time a few ms early or
                       late (the wait adapting, clocks drifting) does not make it 1 or 3.
                       Only when clearly off by more does it move by a refresh. */
                    u32 k = ((u32)gap * 1000 + 8355) / 16711;   /* refreshes (59.83 a second) */
                    if (k < 1) k = 1;
                    u64 slotTime = prevShown + ((u64)k * 16711 + 500) / 1000;
                    if (advance && k >= 2) slotTime -= 17;
                    ok = (now + 4 >= slotTime && due <= now + mEarly) ||
                         (now + 4 + 17 >= slotTime && due + mBehind < now);   /* far behind: catch up */
                }
                else ok = due <= now + mNoLock;   /* shown at the next refresh: within half a refresh */
                /* Clearly overdue (after a WiFi pause several pictures came at once): the
                   newest of them at once, not one per refresh - that looked like a short fast
                   forward after each pause */
                if (due + mOverdue < now) ok = true;
                /* the ring full: even and fast show the newest at once (as always); smooth the
                   oldest waiting one - the newest jumped over up to 8 pictures and then stood
                   for the whole wait (~130 ms) until the next was due; the oldest keeps every
                   picture, one per refresh, until the wait has come down (later pictures that
                   are due still take its place) */
                if (ok) { pick = slot; pickNo = no; pickForced = false; }
                else if (w - shownNo >= queueMax && (!paceSmooth || pick < 0)) { pick = slot; pickNo = no; pickForced = true; }
            }
            if (pick < 0 && stale)
            {
                /* only pictures of the session before: their room is free again (the slot on
                   the screen is not shown meanwhile - g_picValid) */
                shownNo = staleTo;
                __sync_synchronize();
                g_rotShownNo = staleTo;
            }
            if (pick >= 0 && pickForced) g_rotQueueFull++;   /* (check log) */
            if (pick >= 0)
            {
                u32 pickSrc = g_rotSrc[pick];
                bool refine = pickSrc && pickSrc == prevSrc;   /* not a new picture: no pacing, no statistics */
                if (!refine && now > g_rotDue[pick] + 17) g_rotLate++;
                if (!refine)
                {
                    g_rotWaitSum += (u32)(g_rotDue[pick] > g_rotMade[pick] ? g_rotDue[pick] - g_rotMade[pick] : 0);
                    g_rotWaitN++;
                }
                /* a picture shown clearly later after the one before than the PC made it */
                u32 src = g_rotSrc[pick];
                s32 srcGap = (s32)(src - prevSrc);
                if (src && prevSrc && srcGap > 0 && srcGap <= 40 && now - prevShown > (u64)srcGap + 12) g_rotStutter++;
                if (src && prevSrc && srcGap > 0 && srcGap <= 60)
                {
                    u32 v = (u32)((now - prevShown + 8) / 17);   /* screen refreshes */
                    g_dispGaps[v < 1 ? 0 : v > 4 ? 3 : v - 1]++;
                }
                if (!refine)
                {
                    if (src && prevSrc)
                    {
                        /* All of the last 120 pictures (4 s at 30 fps) shown more than 14 ms
                           after the refresh they were due at (31 ms after their due time on
                           the screen): the next one a refresh earlier (one shorter gap) - each
                           move is a 1-refresh gap of its own, so only when the extra wait
                           clearly persists. (As up to 10.12. The 11.12. builds moved after 3
                           pictures, then after 60 more than 3 ms late in these terms: a move
                           every few seconds, each next to a 3-refresh stand - uneven 30 fps the
                           user felt.) Smooth: after 240 pictures more than 33 ms late (it is
                           there for an even picture, not for a few ms less delay); fast: 60
                           pictures more than 3 ms late (the 11.12. rule). */
                        const int advN = paceSmooth ? 240 : paceFast ? 60 : 120;
                        const s32 advMs = paceSmooth ? 33 : paceFast ? 3 : 14;
                        s32 held = (s32)(now - g_rotDue[pick]);
                        if (held < heldMin) heldMin = held;
                        if (++heldN >= advN)
                        {
                            advance = heldMin > advMs;
                            if (advance) g_rotAdvances++;
                            heldMin = 0x7FFFFFFF;
                            heldN = 0;
                        }
                        else advance = false;
                    }
                    prevSrc = src;
                    prevShown = now;
                    /* how long after the PC had this picture it shows: it is drawn now and
                       appears with the refresh after the swap - taken there (if the round
                       ran past the refresh, it shows one later, and that counts too) */
                    lagPending = src && g_clockKnown;
                    lagPcHad = src + g_emuOff;                            /* PC clock */
                }
                g_rotIdx = pick;
                shownNo = pickNo;
                __sync_synchronize();
                g_rotShownNo = pickNo;   /* (after g_rotIdx: the decoder may now fill the slot before) */
                newPicture = true;
                g_picValid = true;
                if (!g_rotH264[pick]) memcpy(g_dsImage, g_rotImage[pick], sizeof(g_dsImage));   /* tiles */
                else if (g_vidW != 320)
                {
                    /* H.264 from melonDS: the DS picture sits in the middle of the coded
                       3DS screen (turned like the framebuffer) - out into the DS image, so
                       the zoom and the frame work as with tiles */
                    const u16* rot = ROT_BOTTOM(pick);
                    for (int x = 0; x < 256; x++)
                    {
                        const u16* col = rot + (x + LINK_DS_OFFSET_X) * 240 + (239 - LINK_DS_OFFSET_Y);
                        u16* dst = g_dsImage + x;
                        for (int y = 0; y < 192; y++) dst[y * 256] = col[-y];
                    }
                }
            }
        }

        /* nothing of this video session on the screen yet: the 3DS Link screen (not the slot
           of the session before) */
        /* a game picked here and the emulator has not said it runs yet: what comes is the
           picture of the game before (it still runs there until the new one starts) - the
           text "Starting game - waiting ..." (at most 30 s, should the answer never come).
           (Read before the session below: the server thread starts the new session before it
           ends the wait - a session started since the ring was looked at shows nothing more
           of the old one) */
        const bool launchWait = g_launchPending && osGetTime() - g_launchAt < 30000;
        __sync_synchronize();
        if (!g_picValid || g_picEpoch != g_vidEpoch || launchWait) haveVideo = false;

        /* redraw when something changed; both buffers need it (double buffering) */
        static bool lastSizeShow = false;
        bool sizeShow = !haveVideo && g_sizeShow && g_linkMenuOpen;
        if (newPicture || g_videoFrames != lastVideoFrames || zoom != lastZoom || haveVideo != lastHaveVideo ||
            sizeShow != lastSizeShow)
            redrawBoth = 2;
        if (zoom != savedZoom) { saveConfig(); savedZoom = zoom; }
        {
            static int savedGbaZoom = -1;
            if (savedGbaZoom < 0) savedGbaZoom = g_gbaZoom;
            if (g_gbaZoom != savedGbaZoom) { saveConfig(); savedGbaZoom = g_gbaZoom; }
        }
        lastVideoFrames = g_videoFrames;
        lastZoom = zoom;
        lastSizeShow = sizeShow;
        lastHaveVideo = haveVideo;
        if (bottomOff()) redrawBoth = 2;   /* screen is dark; draw again once it is back on */
        else if (redrawBoth > 0)
        {
            STAGE("bottom screen");
            drawBottom(haveVideo, zoom, sizeShow);
            redrawBoth--;
        }

        /* the game on the top screen too (setting; 3DS games over H.264): asked for while no
           text covers it - a menu, a question or the game list bring the text back */
        {
            static int topRedraw = 0;
            static bool topStereo = false;
            bool covered = g_askActive || g_localAsk != LA_NONE || g_menuOpen || g_linkMenuOpen ||
                           g_bakOpen || g_clockOpen || g_timeOpen || g_pcAskPending;
            /* asked for while the game runs, also while text covers it: the PC keeps sending
               the same picture, so it is back at once after a menu (the test with melonDS:
               each menu made the PC and the decoder start anew, and took a while) */
            g_topWant = topVideoOn() && g_tcpConnected &&
                        g_gameStarted;
            /* on once a picture with the top screen is there; stays on in between */
            bool active = g_topWant && !covered && haveVideo && (g_topActive || g_topHas[g_rotIdx]);
            bool refresh = g_topRefresh;
            g_topRefresh = false;
            if (refresh && !active && !g_topActive)
            {
                /* Back from the HOME Menu (or sleep) with the text on top: the screen kept it
                   (the app's own memory) - only all of it written again. consoleInit here
                   cleared the shown screen while it was being sent to the display: a black
                   wedge on its left for one frame (12.12.). */
                memset(g_conCache, 0, sizeof(g_conCache));
                refresh = false;
            }
            if (active != g_topActive || (refresh && !active))
            {
                if (active)
                {
                    gfxSetScreenFormat(GFX_TOP, GSP_RGB565_OES);
                    gfxSetDoubleBuffering(GFX_TOP, true);
                }
                else
                {
                    gfxSetScreenFormat(GFX_TOP, GSP_BGR8_OES);
                    gfxSetDoubleBuffering(GFX_TOP, false);
                    gfxSet3D(false);
                    topStereo = false;
                    consoleInit(GFX_TOP, &top);
                    memset(g_conCache, 0, sizeof(g_conCache));   /* all text again */
                }
                g_topActive = active;
                topRedraw = 2;
                /* consoleInit swaps the buffers of both screens: the bottom one moved on by one
                   without being drawn, and its other buffer kept the last game picture - shown
                   every second frame from then on (the flicker after a game ended, the game
                   picture faint behind the 3DS Link screen). Both bottom buffers anew. */
                redrawBoth = 2;
            }
            if (g_topActive && newPicture) topRedraw = 2;   /* both buffers */
            if (g_topActive && topRedraw > 0)
            {
                int slot = g_rotIdx;
                /* 3D: the PC sends both eyes while the slider is up */
                bool stereo = g_topHas[slot] && g_topStereo[slot];
                if (stereo != topStereo)
                {
                    gfxSet3D(stereo);
                    topStereo = stereo;
                    topRedraw = 2;
                }
                u16* fb = (u16*)gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
                if (g_topHas[slot]) memcpy(fb, g_topImage[slot], sizeof(g_topImage[0]));
                if (stereo)
                {
                    u16* fr = (u16*)gfxGetFramebuffer(GFX_TOP, GFX_RIGHT, NULL, NULL);
                    memcpy(fr, g_topRight[slot], sizeof(g_topRight[0]));
                }
                topRedraw--;
            }
        }

        /* the Activity Log (setting): the 3DS game that runs in Azahar counts as played here */
        {
            static u64 lastCheck = 0;
            u64 tnow = osGetTime();
            if (tnow - lastCheck >= 1000 || (!g_playLog && g_playLogOpen))
            {
                lastCheck = tnow;
                u64 tid = 0;
                GLOCK();
                if (g_playLog && g_connected[CI(g_client)] && g_gameStarted && !g_launchPending)
                {
                    /* the game the emulator says it runs; older Azahar-Links: by its name */
                    tid = g_playingTid[CI(g_client)];
                    if (!tid && g_client == LINK_CLIENT_AZAHAR)
                        for (int i = 0; i < g_libCount; i++)
                            if (g_lib[i].tid && strcmp(g_lib[i].name, g_currentGame) == 0) { tid = g_lib[i].tid; break; }
                    if (tid && !playLogged(tid)) tid = 0;   /* (GBA games never) */
                }
                /* The connection gone (the lid closed, the WiFi away): the game is not over -
                   it stays noted as running for up to 5 minutes, and nothing is noted if the
                   same game comes back. Each lid closing in a game made 4 Activity Log notes
                   before ("50 new entries" after one run, 12.12.), each one the system writing
                   its log for a second or more - not wanted in the Activity Log, and a likely
                   part of what made the 3DS crash when the app ended. */
                static u64 heldTid = 0, lostAt = 0, backAt = 0;
                bool conn = g_connected[CI(g_client)];
                if (tid) { heldTid = tid; lostAt = backAt = 0; g_playEndAt = 0; }
                else if (heldTid && !conn && g_playLog)
                {
                    if (!lostAt) lostAt = g_playEndAt = tnow;
                    backAt = 0;
                    if (tnow - lostAt < 300000) tid = heldTid;
                    else heldTid = 0;
                }
                else if (heldTid && conn && lostAt && g_playLog)
                {
                    /* back: the emulator says again what runs within a few seconds */
                    if (!backAt) backAt = tnow;
                    if (tnow - backAt < 10000) tid = heldTid;
                    else heldTid = lostAt = backAt = 0;
                }
                else heldTid = 0;
                GUNLOCK();
                playLogWant(tid);
            }
        }

        /* ---------------- user interface ---------------- */
        u32 mk;
        GLOCK();
        mk = g_menuKeys;
        g_menuKeys = 0;
        bool confirm = g_confirmPress;
        g_confirmPress = false;
        GUNLOCK();

        /* news from melonDS about the running game */
        if (g_sessionNew)
        {
            /* e.g. the app was restarted while melonDS kept the game */
            g_sessionNew = false;
            if (g_menuOpen && !g_askActive) { g_localAsk = LA_RESUME; }
        }
        if (g_sessionSame)
        {
            /* reconnected while playing: melonDS may continue (it pauses when the 3DS goes away) */
            g_sessionSame = false;
            if (!g_menuOpen && !g_linkMenuOpen && g_localAsk == LA_NONE) g_haveResumeEv |= ACTIVE_BIT;
        }
        {
            /* out of the menus and back in the game, whichever way (B, HOME, C-stick): the PC may
               continue. It paused while the 3DS was closed with the menu open, and stayed so when
               the menu was closed after waking ("connected", but the game stood still: 24.12.) */
            static bool wasInMenu = false;
            const bool inMenu = g_menuOpen || g_linkMenuOpen || g_bakOpen || g_clockOpen || g_timeOpen ||
                                g_askActive || g_localAsk != LA_NONE;
            if (wasInMenu && !inMenu && g_gameStarted) g_haveResumeEv |= ACTIVE_BIT;
            wasInMenu = inMenu;
        }
        if (g_sessionEnded)
        {
            g_sessionEnded = false;
            if (g_localAsk == LA_RESUME || g_localAsk == LA_STOP || g_localAsk == LA_SWITCH) g_localAsk = LA_NONE;
            if (!g_linkMenuOpen) g_menuOpen = true;
        }
        /* a save that never got swapped in (connection lost) does not block quitting forever */
        if (g_saveWriting && osGetTime() - g_saveWriteTime > 60000) g_saveWriting = false;


        /* a PC wants this console's newest play time: the archive once more (not while a game
           runs - the PC asks again later) */
        if (g_arcWanted && !g_arcBusy)
        {
            g_arcWanted = false;
            if (!g_gameStarted) { archiveWait(); archiveStart(true); }
        }
        /* a new PC wants to exchange play time: asked as soon as nothing else is asked */
        if (g_pcAskPending && !g_askActive && g_localAsk == LA_NONE) g_localAsk = LA_NEWPC;
        bool askActive = g_askActive;
        int localAsk = askActive ? LA_NONE : g_localAsk;
        STAGE("menus");
        bool homeRejected = aptCheckHomePressRejected();
        if (g_homeSwallow && g_homeBackAt && osGetTime() - g_homeBackAt >= HOME_SWALLOW_MS) g_homeSwallow = false;
        if (homeRejected && g_homeSwallow)
        {
            g_homeSwallow = false;
            playCheckLog("home: HOME press %lu ms after coming back from the HOME Menu - the one that brought it back, not taken\n",
                         (unsigned long)(osGetTime() - g_homeBackAt));
        }
        else if (homeRejected)
        {
            /* HOME outside the menu: the 3DS Link menu (in it HOME goes to the system) */
            g_menuToggle = true;
        }
        if (g_menuToggle)
        {
            /* HOME pressed: open the 3DS Link menu */
            g_menuToggle = false;
            if (!askActive && localAsk == LA_NONE)
            {
                if (g_linkMenuOpen || g_clockOpen || g_timeOpen)
                {
                    g_linkMenuOpen = false;
                    g_clockOpen = false;
                    g_timeOpen = false;
                    if (!g_gameStarted) g_menuOpen = true;
                }
                else
                {
                    g_linkMenuOpen = true;
                    g_menuOpen = false;
                    g_bakOpen = false;
                    linkCursor = 0;
                }
            }
            mk = 0;
        }
        /* whenever something is shown, the top screen has to be on */
        /* after waking up: as soon as the WiFi is connected again, restart the
           socket service and make the sockets anew (the sleep breaks them).
           If melonDS still does not get through, again every 4 seconds. */
        if (g_wokeUp)
        {
            u64 now = osGetTime();
            /* a new wake up: its own restarts (the count of a wake without an emulator coming
               back stayed at the limit, and the next wakes got no restart at all) */
            if (wakeSeen != g_wakeCount)
            {
                wakeSeen = g_wakeCount; wakeTries = 0; wakePutOffs = 0; wifiSince = 0; noIpWait = false;
                serviceBroken = false;
                g_relisten = false;
                wakeWifiAt = wakeRestartAt = wakeRestartMs = 0;
                wakeReported = false;
            }
            /* done once an emulator connected anew after the wake up - not when one still
               counts as connected from before the sleep (that connection is dead; the test:
               "waiting" for both after closing and opening, until 3DS Link restarted) */
            if (g_connectGen != g_wakeConnectGen)
            {
                g_wokeUp = false;
                g_wakeHold = false;
                if (!wakeReported)
                {
                    wakeReport(wakeTries, wakeWifiAt, wakeRestartAt, wakeRestartMs, g_wakeCount, true);
                    wakeReported = true;
                }
                wakeTries = 0; wakePutOffs = 0; wifiSince = 0;
            }
            else if (!wakeReported && g_wakeAt && now - g_wakeAt >= 30000)
            {
                /* no greeting within 30 s: the line with what came so far (the restarts go on) */
                wakeReport(wakeTries, wakeWifiAt, wakeRestartAt, wakeRestartMs, g_wakeCount, false);
                wakeReported = true;
            }
            /* (every 100 ms: the WiFi's return is seen sooner - the status question is quick) */
            if (g_wokeUp && now - lastWakeCheck >= 100)
            {
                lastWakeCheck = now;
                if (!wifiConnected()) wifiSince = 0;
                else
                {
                    if (!wifiSince) wifiSince = now;
                    if (!wakeWifiAt) wakeWifiAt = now;
                    /* (at most 3 restarts per wake: each one is a new session to the socket
                       service and a new shared memory block for it - with no emulator coming
                       back it went on every 4 s for 160 s, and the restarts piled up over
                       several lid closings in the run that crashed the 3DS after quitting) */
                    /* (with the socket service down after a failed start, starting it is tried
                       on - a failed socInit leaves nothing behind - or the app would stay without
                       network until the next lid closing) */
                    /* Again only if nothing got through since the last restart: a PC that got a
                       connection or sent a datagram shows the service works - it only takes a
                       while to greet (it notices the old connection is dead, then knocks on the
                       ports). A restart then closed exactly the connection it was making:
                       10-20 s until "connected" after opening the lid (12.12.). Only after 20 s
                       without a greeting once more. */
                    bool heard = wakeTries > 0 && g_netHeard != heardAtTry;
                    u32 again = heard ? 20000 : 4000;
                    /* After a restart without an IP address: look every 250 ms whether it came.
                       Mostly the listening socket then works on the same service within 0.2 s;
                       when it still does not 0.5 s after the address came, that service stays
                       broken - restart now, not 8 s on (~10 s until connected, 12.12.). */
                    if (noIpWait && g_socUp && now - lastIpCheck >= 250)
                    {
                        lastIpCheck = now;
                        if (!ipSeenAt)
                        {
                            /* (asked by server thread 0: a hanging service must not stop this loop) */
                            u32 hip = g_hostIp;
                            if (hip != 0 && hip != 0xFFFFFFFFu) { ip.s_addr = hip; ipSeenAt = now; }
                        }
                        if (ipSeenAt && g_listenFd >= 0) noIpWait = false;   /* fine */
                        /* (still no address: wait - restarting after 1 s did not help on 12.12.:
                           three restarts, each without an address, and the address came ~6 s on
                           anyway; the same service gets it then. Fewer restarts also because
                           the 3DS crashed at quitting again after a run with ~27 of them.) */
                        else if (ipSeenAt && now - ipSeenAt >= 500)
                        {
                            noIpWait = false;
                            playCheckLog("wake: IP address there, listening still failing - restart\n");
                            lastWakeTry = now - again;   /* (now) */
                            serviceBroken = true;
                        }
                    }
                    /* A restart only when the service shows it does not work: listening fails
                       with the address there, or a PC's datagrams come but no connection for 20 s,
                       or the service is down. Not because no PC greeted within 4 s - the PCs only
                       take a while (or are asleep themselves), and each restart leaves the system
                       a little poorer: the crash at quitting (dump 21, the kernel short of its
                       internal list entries) came after 57 lid closings since the 3DS was started,
                       2 of them with restarts "because nothing came" - before with ~20 restarts
                       after ~16. */
                    /* A PC knocks (its datagrams come), but no connection for 3 s: the socket
                       service is restarted. Seen 12.12.: when the WiFi came back slowly (~2.8 s
                       instead of ~0.7 s), the PCs' datagrams arrived but no connection was made -
                       making the listening socket anew did not help (6 times in 15 s), only the
                       restart at 20 s did, at once (or the service by itself after 10-20 s). The
                       restart closes all the app's sockets first (SOCU_CloseSockets) and left
                       the system's handle counts unchanged in the same log - the leak behind the
                       crashes at quitting came from sockets left open, not from the restart. */
                    /* (signed: the other threads stamp their times after "now" was taken here -
                       13.12.: unsigned, a stamp a few ms newer than "now" counted as ages old, and
                       the restart came right when listening worked, 3 times; each time the
                       connection then took 16-17 s instead of ~0.5 s) */
                    u64 udpAt = g_wakeUdpAt, lisAt = g_wakeListenAt;
                    bool tcpDead = g_wakeAt && udpAt >= g_wakeAt && g_wakeTcpAt < g_wakeAt &&
                                   (s64)(now - udpAt) >= 3000 && lisAt >= g_wakeAt &&
                                   (s64)(now - lisAt) >= 3000;
                    bool wanted = wakeTries == 0 || !g_socUp || serviceBroken || (tcpDead && wakeTries < 2);
                    /* (the datagram case needs no further wait: the 15 s set after a restart
                       without an address held it back - 12.12.: datagrams at +1.8 s, the
                       connection only at +12 s) */
                    if (wanted && now - wifiSince >= 300 &&
                        (wakeTries == 0 || (s64)(now - lastWakeTry) >= (s64)again || (tcpDead && wakeTries < 2)) &&
                        (wakeTries < 3 || (!g_socUp && wakeTries < 40)))
                    {
                        if (tcpDead && wakeTries > 0)
                            playCheckLog("wake: datagrams from a PC for 3 s but no connection - restart\n");
                        serviceBroken = false;
                        lastWakeTry = now;
                        wakeTries++;
                        u64 restartFrom = osGetTime();
                        STAGE("socket service restart");
                        __atomic_store_n(&g_netPause, true, __ATOMIC_SEQ_CST);
                        /* every thread out of the socket service before it is touched (a
                           command in progress: up to 3 s); if one is not, no restart now -
                           closing the service under a thread inside it is far worse than a
                           restart put off */
                        if (!socDrain(400))
                        {
                            char who[160];
                            socHolders(who, sizeof(who));
                            playCheckLog("wake: socket restart put off - a thread is still in the socket service: %s\n", who);
                            __atomic_store_n(&g_netPause, false, __ATOMIC_SEQ_CST);
                            /* nothing restarted: not counted as one of the 3 (a few times at most) */
                            /* (again in 0.3 s - a 3 s wait froze the menu: 12.12.) */
                            if (++wakePutOffs <= 20) { wakeTries--; lastWakeTry = now - again + 300; }
                        }
                        else
                        {
                            /* close ALL the old sockets here (not in the threads): after the
                               restart a new socket may get the same number again */
                            for (int i = 0; i < SERVER_SLOTS; i++) slotClose(i, -1);
                            LightLock_Lock(&g_acceptLock);
                            if (g_listenFd >= 0) close(g_listenFd);
                            g_listenFd = -1;
                            LightLock_Unlock(&g_acceptLock);
                            if (g_udpFd >= 0) close(g_udpFd);
                            g_udpFd = -1;
                            if (g_videoFd >= 0) close(g_videoFd);
                            g_videoFd = -1;
                            Result xr = 0;
                            /* (any socket of the app the service still has goes too) */
                            if (g_socUp) SOCU_CloseSockets();
                            /* The first try after a wake leaves the socket service running: only
                               the sockets are made anew on it. Every crash at quitting (in the
                               service manager, the same place each time: dumps 4, 6, 10, 11, 18,
                               19, 20) came after runs with lid closings, and they came sooner the
                               more restarts there were (~65, ~27, ~20 in the runs before) -
                               without closing the lid none. Each restart is a new session through
                               the service manager and a new shared memory block for the service.
                               Only if that service then does not work (listening fails with the
                               IP address there, or no PC gets through) is it restarted. */
                            bool soft = wakeTries == 1 && g_socUp;
                            if (g_socUp && !soft)
                            {
                                g_socUp = false;
                                xr = socExit();
                            }
                            if (R_FAILED(xr))
                            {
                                /* the service did not confirm it let go of the shared memory: it may
                                   still be mapped there. Never handed to the next socInit again (a
                                   second block over the same memory) and never freed - a new one */
                                static int retired = 0;   /* (1 MB each: a few at most) */
                                playCheckLog("wake: socket service exit failed (%08lX) - its memory is left to it\n", (unsigned long)xr);
                                socBuf = ++retired <= 4 ? (u32*)memalign(SOC_ALIGN, SOC_BUFFERSIZE) : NULL;
                            }
                            Result ir = 0;
                            for (int t = 0; t < 5 && !g_socUp && socBuf; t++)
                            {
                                if (t) svcSleepThread(100000000LL);
                                /* (a failed socInit undoes itself: no session or block is left) */
                                ir = socInit(socBuf, SOC_BUFFERSIZE);
                                g_socUp = R_SUCCEEDED(ir);
                            }
                            if (soft) playCheckLog("wake: sockets made anew on the running socket service (try 1, no restart)\n");
                            else playCheckLog("wake: socket service restarted%s (try %d)\n", g_socUp ? "" : " - FAILED", wakeTries);
                            if (!g_socUp) playCheckLog("wake: socInit %08lX%s\n", (unsigned long)ir, socBuf ? "" : " (no memory)");
                            if (g_socUp)
                            {
                                u32 newIp = (u32)gethostid();   /* (before the threads go on) */
                                if (newIp != 0 && newIp != 0xFFFFFFFFu) ip.s_addr = newIp;
                                else
                                {
                                    /* No IP address yet: the listening socket fails (error 1885) until
                                       the address comes - mostly a moment later, on this same
                                       service. Restarting it again every 0.5 s (tried 12.12.) made
                                       ~65 restarts in one session, and the 3DS crashed when the app
                                       ended (the same crash in the service manager as the session
                                       pile-up before): no quick restart - the listening socket is
                                       tried every 50 ms meanwhile, a restart only 8 s on. */
                                    playCheckLog("wake: no IP address yet right after the %s\n", soft ? "new sockets" : "restart");
                                    lastWakeTry = osGetTime() + 11000;   /* (+ the 4 s below: 15 s) */
                                }
                                /* (with or without an address: watched every 250 ms - listening
                                   still failing 0.5 s after the address is there is the one sign
                                   that this service does not work) */
                                noIpWait = true; ipSeenAt = 0; lastIpCheck = 0;
                                g_hostIp = 0; g_hostIpUntil = osGetTime() + 60000;
                                g_sockGen++;   /* the threads make their sockets anew */
                                heardAtTry = g_netHeard;
                                if (!wakeRestartAt)
                                {
                                    wakeRestartAt = osGetTime();
                                    wakeRestartMs = wakeRestartAt - restartFrom;
                                }
                            }
                            g_wakeHold = false;   /* (the threads make their sockets now) */
                            __atomic_store_n(&g_netPause, false, __ATOMIC_SEQ_CST);
                        }
                    }
                }
            }
            /* (the WiFi not back after 20 s: the threads may try on their own) */
            if (g_wakeHold && g_wakeAt && now - g_wakeAt >= 20000) g_wakeHold = false;
        }
        else g_wakeHold = false;

        /* battery, WiFi, lid: twice a second (the battery every 30 s) */
        {
            u64 now = osGetTime();
            if (now - lastStateRead >= 500)
            {
                lastStateRead = now;
                if (!stateThr) readConsoleState(now - lastBatteryRead >= 30000 && (lastBatteryRead = now));
                if (!sleepApplied || keepAwakeApplied != g_keepAwake)
                {
                    /* melonDS setting: closed = sleep (it pauses the game) or stay awake */
                    aptSetSleepAllowed(!g_keepAwake);
                    keepAwakeApplied = g_keepAwake;
                    sleepApplied = true;
                }
                if (!stateThr && g_keepAwake) g_lidClosed = readLidClosed();   /* else the sleep hooks tell */
            }
        }
        STAGE("screen lights");
        bool lidDark = g_keepAwake && g_lidClosed;   /* closed, game runs on: screens off */
        if (lidDark) setTopBacklight(false);
        else if (wasLidDark) setTopBacklight(true);
        wasLidDark = lidDark;
        {
            /* "Top screen picture: off (dark)": dark while the game runs, lit for any menu,
               list or question and when no game runs, starts, or its emulator is gone */
            bool shown = g_menuOpen || g_linkMenuOpen || g_bakOpen || g_clockOpen || g_timeOpen ||
                         askActive || localAsk != LA_NONE || g_pcAskPending;
            if (!lidDark)
            {
                if (shown || !g_gameStarted || g_launchPending || !g_tcpConnected || g_netStuck) setTopBacklight(true);
                else if (gbaActive() ? g_gbaTop == GBATOP_DARK : g_topDark && !g_topVideo) setTopBacklight(false);
                else setTopBacklight(true);
            }
        }
        /* no picture (no game, or it ended): the bottom screen dark - except for a moment when
           the DS size is chosen. Its light comes back with the next picture. */
        {
            bool idleDark = !haveVideo && !sizeShow;
            setBottomBacklight(!bottomOff() && !lidDark && !idleDark);
        }

        /* the menu: only what makes sense right now */
        enum { MI_BACK, MI_GAMES, MI_SHOT, MI_SHOTMODE, MI_BACKUPS, MI_DISPLAY, MI_TOPSIZE, MI_BOTTOM, MI_TOPVIDEO, MI_STATUSBAR, MI_GLITCH, MI_PACE, MI_FFSOUND, MI_FFTAP, MI_MENUPAUSE, MI_CLOCK, MI_PLAYLOG, MI_NAMES, MI_LANG, MI_STOP, MI_QUIT };
        int items[32], itemCount = 0;   /* (every MI_* at most once) */
        bool playing = g_gameStarted && !g_launchPending;
        /* game */
        if (g_gameStarted) items[itemCount++] = MI_BACK;
        items[itemCount++] = MI_GAMES;
        if (playing && g_tcpConnected) items[itemCount++] = MI_STOP;
        /* backups: of the running game, else of the game selected in the list */
        /* (DS games: melonDS keeps their backups, GBA games: mGBA - each in its own list) */
        int bakGame = -1;
        const FileList* bakList = NULL;
        if (g_gameStarted && (g_client == LINK_CLIENT_MELONDS || g_client == LINK_CLIENT_MGBA))
        {
            bakList = g_client == LINK_CLIENT_MGBA ? &g_gbaList : &g_dsList;
            for (int i = 0; i < bakList->count && bakGame < 0; i++)
            {
                size_t l = strlen(bakList->games[i]);
                if (l > 4 && strlen(g_currentGame) == l - 4 && strncmp(bakList->games[i], g_currentGame, l - 4) == 0) bakGame = i;
            }
        }
        else if ((g_tab == 0 || g_tab == 2) && (g_client != CLIENT_OF(g_tab) || !g_gameStarted) && menuCursor >= 0 && menuCursor < g_gameCount)
        {
            bakList = g_fl;
            bakGame = menuCursor;
        }
        const int bakCi = bakList == &g_gbaList ? 2 : 0;
        /* Azahar: the game selected in the 3DS tab, while none runs (its save is in use then) */
        int bakLib = -1;
        bool azRuns = native ? g_gameStarted : g_saved[1].started;
        if (!azRuns && g_tab == 1 && menuCursor >= 0 && menuCursor < g_libCount && g_lib[menuCursor].path) bakLib = menuCursor;
        if (bakGame >= 0) bakLib = -1;   /* (the running game's come first, whichever list is open) */
        if (bakGame >= 0 && g_connected[bakCi] && !g_launchPending) items[itemCount++] = MI_BACKUPS;
        else if (bakLib >= 0 && g_connected[1] && !g_launchPending) items[itemCount++] = MI_BACKUPS;
        /* screenshot: melonDS and Azahar (both save it on the PC) */
        if (playing && g_tcpConnected) items[itemCount++] = MI_SHOT;
        if (!gbaHere()) items[itemCount++] = MI_SHOTMODE;   /* (GBA: one screen only) */
        /* picture: both screens (3DS games from Azahar, DS games from melonDS); the DS sizes
           only where DS games are - melonDS runs one, or the DS list is open */
        if (!gbaHere()) items[itemCount++] = MI_BOTTOM;   /* (a GBA game: only on the top screen) */
        items[itemCount++] = MI_TOPVIDEO;
        bool dsHere = g_connected[0] && (g_gameStarted ? g_client == LINK_CLIENT_MELONDS : g_tab == 0);
        if (dsHere) items[itemCount++] = MI_DISPLAY;
        if (dsHere || gbaHere()) items[itemCount++] = MI_TOPSIZE;
        if (videoWanted()) items[itemCount++] = MI_PACE;
        if (g_mvdReady && videoWanted()) items[itemCount++] = MI_GLITCH;
        /* this 3DS */
        items[itemCount++] = MI_STATUSBAR;
        items[itemCount++] = MI_FFTAP;
        items[itemCount++] = MI_FFSOUND;
        items[itemCount++] = MI_MENUPAUSE;
        /* the rest */
        if (!g_gameStarted) items[itemCount++] = MI_CLOCK;   /* restarts the 3DS: not while playing */
        items[itemCount++] = MI_PLAYLOG;
        if (!g_gameStarted) items[itemCount++] = MI_NAMES;   /* (for the list) */
        items[itemCount++] = MI_LANG;
        items[itemCount++] = MI_QUIT;
        if (linkCursor >= itemCount) linkCursor = itemCount - 1;
        if (linkCursor < 0) linkCursor = 0;

        /* back to the game if there is one, else to the game list */
        #define CLOSE_MENU() do { g_linkMenuOpen = false; if (!g_gameStarted) g_menuOpen = true; } while (0)

        if (askActive && mk)
        {
            if (mk & (KEY_A | KEY_B))
            {
                GLOCK();
                g_answerId = g_askId;
                g_answerChoice = (mk & KEY_A) ? 0 : 1;
                g_haveAnswer = (u8)(1u << g_askClient);
                g_askActive = false;
                GUNLOCK();
            }
        }
        else if (localAsk == LA_NEWPC && (mk & (KEY_A | KEY_B | KEY_X)))
        {
            /* a new PC: A mine, B someone else's, X ask later (not again in this run) */
            GLOCK();
            if (mk & KEY_A) setPcState(g_pcAskId, g_pcAskName, PC_MINE);
            else if (mk & KEY_B) setPcState(g_pcAskId, g_pcAskName, PC_FOREIGN);
            else if (g_pcLaterCount < 8) snprintf(g_pcLater[g_pcLaterCount++], 17, "%s", g_pcAskId);
            g_pcAskPending = false;
            GUNLOCK();
            g_localAsk = LA_NONE;
        }
        else if (localAsk != LA_NONE && localAsk != LA_NEWPC && (mk || confirm))
        {
            /* things that cannot be undone need L + R + A, the rest plain A */
            bool strong = localAsk != LA_RESUME;
            bool yes = strong ? confirm : (mk & KEY_A) != 0, no = (mk & KEY_B) != 0;
            if (yes || no)
            {
                g_localAsk = LA_NONE;
                switch (localAsk)
                {
                case LA_PCDEL:
                    if (yes && g_pcDelIdx >= 0 && g_pcDelIdx < g_pcCount)
                    {
                        GLOCK();
                        deletePcData(g_pcDelIdx);
                        GUNLOCK();
                    }
                    g_pcDelIdx = -1;
                    break;
                case LA_RESUME:
                    if (yes) { g_menuOpen = false; g_haveResumeEv |= ACTIVE_BIT; }
                    else g_menuOpen = true;
                    break;
                case LA_SWITCH:
                    if (yes && switchIdx() < 0) break;   /* (gone from the list) */
                    if (yes && g_switchTab == 1) { requestLaunchLib(switchIdx()); saveConfig(); }
                    else if (yes)
                    {
                        FileList* shown = g_fl;
                        g_fl = g_switchTab == 2 ? &g_gbaList : &g_dsList;   /* (the list it was asked in) */
                        requestLaunch(switchIdx());
                        g_fl = shown;
                        saveConfig();
                    }
                    break;
                case LA_STOP:
                    if (yes)
                    {
                        GLOCK();
                        g_haveStopEv |= ACTIVE_BIT;
                        snprintf(g_statusText, sizeof(g_statusText), "%s", T(S_STOPPING));
                        GUNLOCK();
                        g_linkMenuOpen = false;
                    }
                    break;
                case LA_QUIT:
                    if (yes) g_running = false;
                    break;
                case LA_RESTORE:
                    if (yes)
                    {
                        GLOCK();
                        g_haveRestoreEv |= (u8)(1u << g_bakClient);
                        snprintf(g_statusText, sizeof(g_statusText), "%s", T(S_RESTORING));
                        GUNLOCK();
                        g_bakOpen = false;
                        if (!g_gameStarted) g_menuOpen = true;
                    }
                    break;
                }
            }
        }
        else if (g_linkMenuOpen && mk)
        {
            if (mk & (KEY_DUP | KEY_CPAD_UP)) linkCursor = (linkCursor + itemCount - 1) % itemCount;
            if (mk & (KEY_DDOWN | KEY_CPAD_DOWN)) linkCursor = (linkCursor + 1) % itemCount;
            if (mk & KEY_B) CLOSE_MENU();
            else if (mk & KEY_A)
            {
                switch (items[linkCursor])
                {
                case MI_BACK:
                    g_linkMenuOpen = false;
                    g_menuOpen = false;
                    g_haveResumeEv |= ACTIVE_BIT;
                    break;
                case MI_GAMES: g_linkMenuOpen = false; g_menuOpen = true; break;
                case MI_DISPLAY: g_zoom = !g_zoom; break;
                case MI_TOPSIZE:
                    if (gbaHere()) g_gbaZoom = (g_gbaZoom + 1) % 3;
                    else g_topZoom = (g_topZoom + 1) % 3;
                    saveConfig();
                    break;
                case MI_FFSOUND: g_ffSound = !g_ffSound; saveConfig(); break;
                case MI_FFTAP: g_ffTap = !g_ffTap; saveConfig(); break;
                case MI_MENUPAUSE: g_menuPause = !g_menuPause; saveConfig(); break;
                case MI_SHOTMODE:
                    g_shotMode = (g_shotMode + 1) % LINK_SHOT_MODES;
                    saveConfig();
                    break;
                case MI_STATUSBAR:
                    g_statusBar = !g_statusBar;
                    saveConfig();
                    break;
                case MI_GLITCH:
                    g_allowGlitch = !g_allowGlitch;
                    saveConfig();
                    break;
                case MI_PACE:
                    /* even -> fast -> smooth -> even */
                    if (g_smoothPic) { g_smoothPic = false; g_fastPic = false; }
                    else if (g_fastPic) { g_fastPic = false; g_smoothPic = true; }
                    else g_fastPic = true;
                    g_paceGen++;
                    saveConfig();
                    break;
                case MI_TOPVIDEO:
                    /* on -> off -> off (dark) -> on */
                    if (gbaHere()) g_gbaTop = (g_gbaTop + 1) % GBATOP_COUNT;
                    else if (g_topVideo) { g_topVideo = false; g_topDark = false; }
                    else if (!g_topDark) g_topDark = true;
                    else { g_topVideo = true; g_topDark = false; }
                    g_haveVideoEv |= (u8)((1u << NCLIENTS) - 1);   /* with the bottom off, the picture only goes for the top */
                    saveConfig();
                    break;
                case MI_BOTTOM:
                    g_videoOff = !g_videoOff;
                    g_haveVideoEv |= (u8)((1u << NCLIENTS) - 1);
                    saveConfig();
                    break;
                case MI_SHOT:
                    GLOCK();
                    g_haveShot |= ACTIVE_BIT;
                    snprintf(g_statusText, sizeof(g_statusText), "%s", T(S_SHOT_REQ));
                    GUNLOCK();
                    CLOSE_MENU();
                    break;
                case MI_NAMES:
                    g_fullNames = !g_fullNames;
                    g_instWanted = true;
                    saveConfig();
                    break;
                case MI_LANG:
                    g_lang = (g_lang + 1) % LANG_COUNT;
                    applyLanguage();
                    g_instWanted = true;   /* (the names of the installed games in it) */
                    g_haveLangEvent |= (u8)((1u << NCLIENTS) - 1);
                    saveConfig();
                    break;
                case MI_STOP: g_localAsk = LA_STOP; break;
                case MI_CLOCK: g_linkMenuOpen = false; g_clockOpen = true; clockCursor = 0; break;
                case MI_PLAYLOG: g_linkMenuOpen = false; g_timeOpen = true; timeCursor = 0; break;
                case MI_BACKUPS:
                    GLOCK();
                    if (bakLib >= 0) snprintf(g_bakRom, sizeof(g_bakRom), "%s", g_lib[bakLib].path);
                    else snprintf(g_bakRom, sizeof(g_bakRom), "%.100s/%.150s", bakList == &g_gbaList ? GBA_DIR : g_romDir,
                                  bakList->games[bakGame]);
                    g_bakCount = 0;
                    g_bakCursor = 0;
                    g_bakWaiting = true;
                    g_bakClient = bakLib >= 0 ? 1 : bakCi;   /* 3DS tab: Azahar, GBA: mGBA, else melonDS */
                    g_haveBakReqEv = (u8)(1u << g_bakClient);
                    GUNLOCK();
                    g_linkMenuOpen = false;
                    g_bakOpen = true;
                    break;
                case MI_QUIT:
                    /* with a game running (or a save on its way) ask first */
                    if (g_gameStarted || g_saveWriting) g_localAsk = LA_QUIT;
                    else g_running = false;
                    break;
                }
            }
        }
        else if (g_clockOpen && (mk || confirm))
        {
            int cl[8];
            int cn = clockItems(cl);
            if (clockCursor >= cn) clockCursor = cn - 1;
            if (mk & (KEY_DUP | KEY_CPAD_UP)) clockCursor = (clockCursor + cn - 1) % cn;
            if (mk & (KEY_DDOWN | KEY_CPAD_DOWN)) clockCursor = (clockCursor + 1) % cn;
            if (mk & KEY_B) { g_clockOpen = false; g_linkMenuOpen = true; }
            else if (cl[clockCursor] == CL_SHIFT && (mk & (KEY_A | KEY_Y)))
            {
                g_clockShiftH += (mk & KEY_A) ? 1 : -1;
                if (g_clockShiftH > 14) g_clockShiftH = 14;
                if (g_clockShiftH < -12) g_clockShiftH = -12;
                saveConfig();
            }
            else if (confirm)
            {
                if (g_saveWriting)
                {
                    GLOCK();
                    snprintf(g_statusText, sizeof(g_statusText), "%s", T(S_D_SAVING));
                    GUNLOCK();
                }
                else if (!clockAction(cl[clockCursor]))
                {
                    GLOCK();
                    snprintf(g_statusText, sizeof(g_statusText), "%s", T(g_clockFailed ? S_C_FAIL : S_C_NOCHANGE));
                    GUNLOCK();
                }
            }
        }
        else if (g_timeOpen && mk)
        {
            /* 0: into the Activity Log, 1: copy all to my PCs, then the PCs */
            int tn = 2 + g_pcCount;
            if (timeCursor >= tn) timeCursor = tn - 1;
            if (mk & (KEY_DUP | KEY_CPAD_UP)) timeCursor = (timeCursor + tn - 1) % tn;
            if (mk & (KEY_DDOWN | KEY_CPAD_DOWN)) timeCursor = (timeCursor + 1) % tn;
            if (mk & KEY_B) { g_timeOpen = false; g_linkMenuOpen = true; }
            else if (mk & KEY_A)
            {
                if (timeCursor == 0) { g_playLog = !g_playLog; saveConfig(); }
                else if (timeCursor == 1) { g_copyToPc = !g_copyToPc; saveConfig(); }
                else
                {
                    GLOCK();
                    KnownPc* p = &g_pcs[timeCursor - 2];
                    setPcState(p->id, NULL, p->state == PC_MINE ? PC_FOREIGN : PC_MINE);
                    GUNLOCK();
                }
            }
            else if ((mk & KEY_X) && timeCursor >= 2)
            {
                g_pcDelIdx = timeCursor - 2;
                g_localAsk = LA_PCDEL;
            }
        }
        else if (g_bakOpen && mk)
        {
            GLOCK();
            if (g_bakCount > 0)
            {
                if (mk & (KEY_DUP | KEY_CPAD_UP)) g_bakCursor = (g_bakCursor + g_bakCount - 1) % g_bakCount;
                if (mk & (KEY_DDOWN | KEY_CPAD_DOWN)) g_bakCursor = (g_bakCursor + 1) % g_bakCount;
            }
            bool pick = (mk & KEY_A) && g_bakCount > 0 && !g_bakWaiting;
            if (pick) g_restoreIdx = g_bakCursor;
            GUNLOCK();
            if (pick) g_localAsk = LA_RESTORE;
            else if (mk & KEY_B) { g_bakOpen = false; g_bakWaiting = false; g_linkMenuOpen = true; }
        }
        else if (g_menuOpen && mk)
        {
            if (mk & (KEY_L | KEY_R))
            {
                /* the next tab (R) / the one before (L): DS, 3DS, GBA */
                tabCursor[g_tab] = menuCursor; tabTop[g_tab] = menuTop;
                g_tab = (g_tab + ((mk & KEY_R) ? 1 : 2)) % 3;
                g_fl = g_tab == 2 ? &g_gbaList : &g_dsList;
                menuCursor = tabCursor[g_tab]; menuTop = tabTop[g_tab];
                listCount = g_tab == 1 ? g_libCount : g_gameCount;
                mk &= ~(KEY_A | KEY_X | KEY_Y);
            }
            if (mk & (KEY_DUP | KEY_CPAD_UP)) menuCursor--;
            if (mk & (KEY_DDOWN | KEY_CPAD_DOWN)) menuCursor++;
            if (mk & KEY_DLEFT) menuCursor -= LIST_ROWS;
            if (mk & KEY_DRIGHT) menuCursor += LIST_ROWS;
            if (menuCursor >= listCount) menuCursor = listCount - 1;
            if (menuCursor < 0) menuCursor = 0;
            if (g_tab != 1 && (mk & (KEY_X | KEY_Y)) && g_gameCount > 0)
            {
                char keep[256];
                snprintf(keep, sizeof(keep), "%s", g_games[menuCursor]);
                if (mk & KEY_X) { toggleFav(keep); sortGames(); }
                if (mk & KEY_Y) scanGames();
                int i = findGame(keep);
                if (i >= 0) menuCursor = i;
            }
            if (g_tab == 1 && (mk & KEY_X) && g_libCount > 0)
            {
                char key[220];
                libFavKey(&g_lib[menuCursor], key, sizeof(key));
                toggleFav(key);
                qsort(g_lib, g_libCount, sizeof(LibGame), cmpLib);
                int i = findLibKey(key);
                if (i >= 0) menuCursor = i;
            }
            if (g_tab == 1 && (mk & KEY_Y))
            {
                if (g_connected[1])
                {
                    GLOCK();
                    g_haveLibReqEv |= (1u << 1);   /* Azahar sends its list again (and the installed games are read with it) */
                    GUNLOCK();
                }
                else g_instWanted = true;          /* the installed games anew */
            }
            if ((mk & KEY_A) && listCount > 0 && !g_connected[g_tab])
            {
                /* the emulator for this tab is not connected: that is the reason (whether the PC
                   has the game cannot be known then) */
                setStatusTextLocal(T(g_tab == 1 ? S_NEED_AZAHAR : g_tab == 2 ? S_NEED_MGBA : S_NEED_MELONDS));
                mk &= ~KEY_A;
            }
            if ((mk & KEY_A) && listCount > 0 && g_tab == 1 && !g_lib[menuCursor].path)
            {
                /* only on this 3DS: Azahar does not have it */
                setStatusTextLocal(T(S_ONLY_3DS));
                mk &= ~KEY_A;
            }
            if ((mk & KEY_A) && listCount > 0)
            {
                char base[256];
                if (g_tab == 1) snprintf(base, sizeof(base), "%s", g_lib[menuCursor].name);
                else
                {
                    snprintf(base, sizeof(base), "%s", g_games[menuCursor]);
                    size_t bl = strlen(base);
                    if (bl > 4) base[bl - 4] = 0;
                }
                bool otherRuns = false;   /* the game runs in the emulator of this tab (not active) */
                const bool tabNotActive = CLIENT_OF(g_tab) != g_client;
                if (tabNotActive)
                {
                    GLOCK();
                    otherRuns = g_saved[g_tab].started && strcmp(base, g_saved[g_tab].game) == 0;
                    GUNLOCK();
                }
                if (!g_connected[g_tab])
                {
                    /* the emulator for this tab is not connected (the line under the list
                       says which one is needed) */
                }
                else if (otherRuns)
                {
                    /* it runs in the other emulator: switch over and go back to it */
                    switchActive(CLIENT_OF(g_tab));
                    g_menuOpen = false;
                    g_haveResumeEv |= (u8)(1u << g_tab);
                }
                else if (tabNotActive) { if (g_tab == 1) { requestLaunchLib(menuCursor); saveConfig(); } else { requestLaunch(menuCursor); saveConfig(); } }
                else if (g_gameStarted && strcmp(base, g_currentGame) == 0 &&
                         !(g_launchPending && osGetTime() - g_launchAt > 30000))
                {
                    /* the game that runs anyway: just go back to it, never restart it */
                    g_menuOpen = false;
                    g_haveResumeEv |= ACTIVE_BIT;
                }
                else if (g_gameStarted)
                {
                    /* another game while one runs: unsaved progress would be lost */
                    g_switchTab = g_tab;
                    snprintf(g_switchKey, sizeof(g_switchKey), "%s",
                             g_tab == 1 ? g_lib[menuCursor].path : g_fl->games[menuCursor]);
                    g_localAsk = LA_SWITCH;
                }
                else if (g_tab == 1) { requestLaunchLib(menuCursor); saveConfig(); }
                else
                {
                    requestLaunch(menuCursor);
                    saveConfig();      /* remembers the last game */
                }
            }
            else if ((mk & KEY_B) && g_gameStarted) { g_menuOpen = false; g_haveResumeEv |= ACTIVE_BIT; }
        }

        /* opened again, the emulator not back yet: a menu opened or closed meanwhile stays so
           when it is (see g_sleepRestore) */
        if (g_sleepKeep && !g_lidClosed && !g_suspended && g_gameStarted && g_client == g_sleepClient)
        {
            g_sleepMenuOpen = g_menuOpen;
            g_sleepLinkMenu = g_linkMenuOpen;
        }

        STAGE("top screen text");
        /* ---------------- top screen ---------------- */
        char status[128], game[128], xi[64], xi2[64];
        GLOCK();
        /* while the Activity Log is being archived, the line says so (unless something
           more important is shown) */
        snprintf(status, sizeof(status), "%s", g_statusText[0] || !g_arcBusy ? g_statusText : T(S_ARC_BUSY));
        /* something is still going on: a small turning line behind it, so it is plain when
           it is done (archiving, a game starting) */
        const char spin = "|/-\\"[(osGetTime() / 150) % 4];
        if (g_arcHistBusy && !g_launchPending)
            snprintf(status, sizeof(status), "%s", T(S_ARC_BUSY));   /* (over other news) */
        if ((!g_statusText[0] && g_arcBusy) || g_arcHistBusy || g_launchPending)
        {
            size_t sl = strlen(status);
            if (sl + 2 < sizeof(status)) { status[sl] = ' '; status[sl + 1] = spin; status[sl + 2] = 0; }
        }
        snprintf(game, sizeof(game), "%s", g_currentGame);
        snprintf(xi, sizeof(xi), "%s", g_xferInfo);
        snprintf(xi2, sizeof(xi2), "%s", g_xferInfo2);
        GUNLOCK();

        {
            /* battery and WiFi top right (setting) */
            char st[100] = "";
            if (g_statusBar)
            {
                char bat[12] = "?", wifi[8] = "?";
                if (g_battery <= 100) snprintf(bat, sizeof(bat), "%u%%%s", (unsigned)g_battery, g_charging ? "+" : "");
                if (g_wifi <= 3)
                    for (int i = 0; i < 3; i++) wifi[i] = i < g_wifi ? (char)0xDB : (char)0xFA;   /* bars (code page 437) */
                if (g_wifi <= 3) wifi[3] = 0;
                const char* batColor = g_charging ? "\x1b[32m" : g_battery <= 20 ? "\x1b[31m" : g_battery <= 30 ? "\x1b[33m" : "\x1b[37m";
                int visible = (int)(strlen(T(S_BAT)) + 1 + strlen(bat) + 2 + strlen(T(S_WIFI)) + 1 + 3);
                /* (first the rest of the line cleared: a longer text of another language) */
                snprintf(st, sizeof(st), "\x1b[K\x1b[1;%dH\x1b[90m%s %s%s \x1b[90m %s \x1b[37m%s", 51 - visible,
                         T(S_BAT), batColor, bat, T(S_WIFI), wifi);
            }
            setLine(1, "\x1b[36m%s\x1b[0m  \x1b[90mv%u%s", T(S_TITLE), (unsigned)LINK_VERSION, st);
        }
        {
            /* time jumps: ours and those of the emulators connected (none: empty) */
            char l2[120] = "", jt[24];
            if (g_ownJump != 0)
            {
                jumpText(jt, sizeof(jt), g_ownJump);
                char who[40];
                snprintf(who, sizeof(who), "3DS %s", jt);
                snprintf(l2, sizeof(l2), T(S_C_JUMPLINE), who);
                if (g_jumpRefused) snprintf(l2, sizeof(l2), "%s", T(S_C_BLOCK));
            }
            else
                for (int i = 0; i < NCLIENTS; i++)
                    if (g_connected[i] && g_emuJump[i] != 0)
                    {
                        jumpText(jt, sizeof(jt), g_emuJump[i]);
                        char who[40];
                        snprintf(who, sizeof(who), "%s %s", clientName(i), jt);
                        size_t len = strlen(l2);
                        if (len == 0) snprintf(l2, sizeof(l2), T(S_C_JUMPLINE), who);
                        else snprintf(l2 + len, sizeof(l2) - len, ", %s", who);
                    }
            setLine(2, "\x1b[35m%.49s", l2);
        }
        setLine(3, "%-12s \x1b[33m%s", T(S_IP), inet_ntoa(ip));
        /* the emulators: connected or not; the active one (buttons, picture) marked when
           another one is connected too */
        char st[NCLIENTS][40];
        const char* stCol[NCLIENTS];
        for (int i = 0; i < NCLIENTS; i++)
        {
            snprintf(st[i], sizeof(st[i]), "%s%s", g_connected[i] ? T(S_CONNECTED) : T(S_WAITING),
                     g_connected[i] && CI(g_client) == i && otherConnected(i) >= 0 ? "*" : "");
            stCol[i] = g_connected[i] ? "\x1b[32m" : "\x1b[90m";
        }
        /* two columns: melonDS and Azahar, then mGBA below melonDS; then buttons and picture of
           the active one */
        setLine(4, "%-12s %s%-12.12s\x1b[0m %-8s %s%s", "melonDS:", stCol[0], st[0], "Azahar:", stCol[1], st[1]);
        setLine(5, "%-12s %s%-12.12s\x1b[0m", "mGBA:", stCol[2], st[2]);
        setLine(6, "%-12s %s%-12.12s\x1b[0m %-8s %s%s", T(S_CONTROLS), in.haveUdpPeer ? "\x1b[32m" : "\x1b[90m",
                in.haveUdpPeer ? T(S_ACTIVE) : "-", T(S_PICTURE), haveVideo ? "\x1b[32m" : "\x1b[90m", haveVideo ? "ok" : "-");
        setLine(7, "\x1b[90m%.49s", xi);
        /* (a long message from the PC goes on in the next line) */
        size_t cut = strlen(status);
        if (cut > 49)
        {
            cut = 49;
            while (cut > 20 && status[cut] != ' ') cut--;
            if (status[cut] != ' ') cut = 49;
        }
        setLine(8, "\x1b[33m%.*s", (int)cut, status);
        if (status[cut]) setLine(9, "\x1b[33m%.49s", status + cut + (status[cut] == ' '));
        else setLine(9, "\x1b[90m%.49s", xi2);

        if (askActive || localAsk != LA_NONE)
        {
            bool strongAsk = !askActive && localAsk != LA_RESUME && localAsk != LA_NEWPC;
            char lines[ASK_LINES][52], a[48], b[48];
            int count = 0;
            if (askActive)
            {
                /* a question from melonDS */
                GLOCK();
                count = g_askLineCount;
                memcpy(lines, g_askLines, sizeof(lines));
                snprintf(a, sizeof(a), "%s", g_askA);
                snprintf(b, sizeof(b), "%s", g_askB);
                GUNLOCK();
            }
            else
            {
                char g[130], other[300];
                utf8ToCp437(g, sizeof(g), game);
                switch (localAsk)
                {
                case LA_RESUME:
                    snprintf(lines[count++], 52, "%s", T(S_D_RESUME_T));
                    snprintf(lines[count++], 52, "%.49s", g);
                    snprintf(a, sizeof(a), "%s", T(S_D_CONTINUE));
                    snprintf(b, sizeof(b), "%s", T(S_D_LIST));
                    break;
                case LA_SWITCH:
                    if (g_switchTab == 1)
                        utf8ToCp437(other, sizeof(other), switchIdx() >= 0 ? g_lib[switchIdx()].name : "");
                    else
                    {
                        utf8ToCp437(other, sizeof(other), g_switchKey);
                        if (strlen(other) > 4) other[strlen(other) - 4] = 0;
                    }
                    snprintf(lines[count++], 52, "%s", T(S_D_SWITCH_T));
                    snprintf(lines[count++], 52, "%s %.40s", T(S_RUNNING), g);
                    snprintf(lines[count++], 52, "%.49s", T(S_D_LOST));
                    snprintf(a, sizeof(a), "%s: %.30s", T(S_D_START), other);
                    snprintf(b, sizeof(b), "%s", T(S_D_BACK));
                    break;
                case LA_STOP:
                    snprintf(lines[count++], 52, "%s", T(S_D_STOP_T));
                    snprintf(lines[count++], 52, "%.49s", g);
                    snprintf(lines[count++], 52, "%.49s", T(S_D_LOST));
                    snprintf(a, sizeof(a), "%s", T(S_D_STOP_A));
                    snprintf(b, sizeof(b), "%s", T(S_D_BACK));
                    break;
                case LA_RESTORE:
                    GLOCK();
                    snprintf(lines[count++], 52, "%s", T(S_D_RESTORE_T));
                    snprintf(lines[count++], 52, "%.49s", g_restoreIdx < g_bakCount ? g_bakLines[g_restoreIdx] : "");
                    GUNLOCK();
                    snprintf(lines[count++], 52, "%.49s", T(S_D_RESTORE_1));
                    {
                        /* the PC ends a game only if the backup is its own: that emulator, that game */
                        GLOCK();
                        const int bc = g_bakClient;
                        const char* run = bc == CI(g_client) ? (g_gameStarted ? g_currentGame : "")
                                                             : g_saved[bc].started ? g_saved[bc].game : "";
                        const char* bf = strrchr(g_bakRom, '/');
                        bf = bf ? bf + 1 : g_bakRom;
                        const size_t bl = strlen(bf);
                        const bool ends = bl > 4 && strlen(run) == bl - 4 && strncmp(bf, run, bl - 4) == 0;
                        GUNLOCK();
                        if (ends)
                        {
                            char l[160];
                            snprintf(l, sizeof(l), "%s", T(S_D_RESTORE_2));
                            putEmulatorNameAs(l, sizeof(l), clientName(bc));
                            snprintf(lines[count++], 52, "%.49s", l);
                        }
                    }
                    snprintf(a, sizeof(a), "%s", T(S_D_RESTORE_A));
                    snprintf(b, sizeof(b), "%s", T(S_D_BACK));
                    break;
                case LA_NEWPC:
                {
                    char nm[60];
                    GLOCK();
                    utf8ToCp437(nm, sizeof(nm), g_pcAskName);
                    GUNLOCK();
                    snprintf(lines[count++], 52, T(S_D_NEWPC_T), nm);
                    snprintf(lines[count++], 52, "%.49s", T(S_D_NEWPC_1));
                    snprintf(a, sizeof(a), "%s", T(S_D_NEWPC_A));
                    snprintf(b, sizeof(b), "%s", T(S_D_NEWPC_B));
                    break;
                }
                case LA_PCDEL:
                {
                    char nm[60];
                    GLOCK();
                    utf8ToCp437(nm, sizeof(nm), g_pcDelIdx >= 0 && g_pcDelIdx < g_pcCount ? g_pcs[g_pcDelIdx].name : "");
                    GUNLOCK();
                    snprintf(lines[count++], 52, "%s", T(S_D_PCDEL_T));
                    snprintf(lines[count++], 52, "%.49s", nm);
                    snprintf(lines[count++], 52, "%.49s", T(S_D_PCDEL_1));
                    snprintf(a, sizeof(a), "%s", T(S_D_PCDEL_A));
                    snprintf(b, sizeof(b), "%s", T(S_D_BACK));
                    break;
                }
                default:
                    snprintf(lines[count++], 52, "%s", T(S_D_QUIT_T));
                    if (g_saveWriting) snprintf(lines[count++], 52, "\x1b[31m%.44s\x1b[0m", T(S_D_SAVING));
                    if (g_gameStarted) snprintf(lines[count++], 52, "%.49s", T(S_D_QUIT_1));
                    snprintf(a, sizeof(a), "%s", T(S_D_QUIT_A));
                    snprintf(b, sizeof(b), "%s", T(S_D_BACK));
                    break;
                }
            }
            for (int r = 0; r < 16; r++)
            {
                int row = 10 + r;
                if (r < count) setLine(row, r == 0 ? "\x1b[36m%.49s" : "%.49s", lines[r]);
                else if (r == count + 1 && strongAsk) setLine(row, "\x1b[47;30m L+R+A \x1b[0m %.40s", a);
                else if (r == count + 1) setLine(row, "\x1b[47;30m A \x1b[0m %.44s", a);
                else if (r == count + 2 && strongAsk) setLine(row, "\x1b[47;30m   B   \x1b[0m %.40s", b);
                else if (r == count + 2) setLine(row, "\x1b[47;30m B \x1b[0m %.44s", b);
                else if (r == count + 3 && localAsk == LA_NEWPC) setLine(row, "\x1b[47;30m X \x1b[0m %.44s", T(S_D_NEWPC_X));
                else setLine(row, "");
            }
            setLine(26, "\x1b[90m%s", strongAsk ? T(S_CONFIRM_HINT) : localAsk == LA_NEWPC ? T(S_X_HINT) : T(S_ASK_HINT));
        }
        else if (g_linkMenuOpen)
        {
            /* rows 12-25: 14 items at most; a longer menu scrolls with the cursor (the test
               with melonDS in a game: 16 items, the last ones were drawn over the hint row
               and the two took turns - flickering) */
            enum { MENU_ROWS = 14 };
            static int linkScroll = 0;
            if (linkCursor < linkScroll) linkScroll = linkCursor;
            if (linkCursor >= linkScroll + MENU_ROWS) linkScroll = linkCursor - MENU_ROWS + 1;
            if (linkScroll > itemCount - MENU_ROWS) linkScroll = itemCount - MENU_ROWS;
            if (linkScroll < 0) linkScroll = 0;
            const int shown = itemCount - linkScroll < MENU_ROWS ? itemCount - linkScroll : MENU_ROWS;
            setLine(10, "\x1b[36m%s", T(S_MENU_TITLE));
            setLine(11, linkScroll > 0 ? "\x1b[90m  \x1e" : "");
            for (int i = linkScroll; i < linkScroll + shown; i++)
            {
                char label[64];
                switch (items[i])
                {
                case MI_BACK: snprintf(label, sizeof(label), "%s", T(S_M_BACK)); break;
                case MI_GAMES: snprintf(label, sizeof(label), "%s", T(S_M_GAMES)); break;
                case MI_SHOT: snprintf(label, sizeof(label), "%s", T(S_M_SHOT)); break;
                case MI_SHOTMODE:
                    snprintf(label, sizeof(label), "%s: %s", T(S_M_SHOTMODE),
                             T(g_shotMode == LINK_SHOT_TOP ? S_SHOT_TOP : g_shotMode == LINK_SHOT_BOTTOM ? S_SHOT_BOTTOM :
                               g_shotMode == LINK_SHOT_SEPARATE ? S_SHOT_SEPARATE : S_SHOT_BOTH));
                    break;
                case MI_DISPLAY: snprintf(label, sizeof(label), "%s: %s", T(S_M_DISPLAY), zoom ? T(S_ENLARGED) : T(S_ORIGINAL)); break;
                case MI_BOTTOM: snprintf(label, sizeof(label), "%s: %s", T(S_M_BOTTOM), g_videoOff ? T(S_OFF_TOUCH) : T(S_ON)); break;
                case MI_TOPVIDEO: snprintf(label, sizeof(label), "%s: %s", T(S_M_TOPVIDEO),
                                           (gbaHere() ? g_gbaTop == GBATOP_ON : g_topVideo) ? T(S_ON) :
                                           (gbaHere() ? g_gbaTop == GBATOP_DARK : g_topDark) ? T(S_OFF_DARK) : T(S_OFF)); break;
                case MI_TOPSIZE:
                {
                    const int z = gbaHere() ? g_gbaZoom : g_topZoom;
                    snprintf(label, sizeof(label), "%s: %s", gbaHere() ? T(S_M_GBASIZE) : T(S_M_TOPSIZE),
                             z == 2 ? T(S_FULLSCREEN) : z ? T(S_ENLARGED) : T(S_ORIGINAL));
                    break;
                }
                case MI_FFSOUND: snprintf(label, sizeof(label), "%s: %s", T(S_M_FFSOUND), g_ffSound ? T(S_ON) : T(S_OFF)); break;
                case MI_FFTAP: snprintf(label, sizeof(label), "%s: %s", T(S_M_FFTAP), g_ffTap ? T(S_ON) : T(S_OFF)); break;
                case MI_MENUPAUSE: snprintf(label, sizeof(label), "%s: %s", T(S_M_MENUPAUSE), g_menuPause ? T(S_ON) : T(S_OFF)); break;
                case MI_STATUSBAR: snprintf(label, sizeof(label), "%s: %s", T(S_M_STATUSBAR), g_statusBar ? T(S_ON) : T(S_OFF)); break;
                case MI_GLITCH: snprintf(label, sizeof(label), "%s: %s", T(S_M_GLITCH), g_allowGlitch ? T(S_GLITCH_ALLOW) : T(S_GLITCH_NEVER)); break;
                case MI_PACE: snprintf(label, sizeof(label), "%s: %s", T(S_M_PACE), g_smoothPic ? T(S_PACE_SMOOTH) : g_fastPic ? T(S_PACE_FAST) : T(S_PACE_EVEN)); break;
                case MI_NAMES: snprintf(label, sizeof(label), "%s: %s", T(S_M_NAMES), g_fullNames ? T(S_NAMES_FULL) : T(S_NAMES_SHORT)); break;
                case MI_LANG: snprintf(label, sizeof(label), "%s: %s", T(S_M_LANG), T(S_LANGNAME)); break;
                case MI_STOP: snprintf(label, sizeof(label), "%s", T(S_M_STOP)); break;
                case MI_CLOCK: snprintf(label, sizeof(label), "%s", T(S_M_CLOCK)); break;
                case MI_PLAYLOG: snprintf(label, sizeof(label), "%s", T(S_M_PLAYTIME)); break;
                case MI_BACKUPS:
                {
                    char nm[300];
                    if (bakLib >= 0) utf8ToCp437(nm, sizeof(nm), g_lib[bakLib].name);
                    else
                    {
                        utf8ToCp437(nm, sizeof(nm), bakGame >= 0 && bakList ? bakList->games[bakGame] : "");
                        if (strlen(nm) > 4) nm[strlen(nm) - 4] = 0;
                    }
                    snprintf(label, sizeof(label), "%s: %.26s", T(S_M_BACKUPS), nm);
                    break;
                }
                default: snprintf(label, sizeof(label), "%s", T(S_M_QUIT)); break;
                }
                if (i == linkCursor) g_sizeShow = items[i] == MI_DISPLAY;
                if (i == linkCursor) setLine(12 + i - linkScroll, "\x1b[47;30m> %-46.46s", label);
                else setLine(12 + i - linkScroll, "  %-46.46s", label);
            }
            for (int r = 12 + shown; r < 26; r++) setLine(r, "");
            if (linkScroll + shown < itemCount) setLine(26, "\x1b[90m\x1f %s", T(S_MENU_HINT));
            else setLine(26, "\x1b[90m%s", T(S_MENU_HINT));
        }
        else if (g_clockOpen)
        {
            char jt[24], line[80];
            if (g_ownJump == 0) snprintf(line, sizeof(line), "%s", T(S_C_NONE));
            else { jumpText(jt, sizeof(jt), g_ownJump); snprintf(line, sizeof(line), T(S_C_INFO), jt); }
            setLine(10, "\x1b[36m%s\x1b[0m", T(S_M_CLOCK));
            setLine(11, "%s%.49s", g_ownJump ? "\x1b[35m" : "\x1b[90m", line);
            int cl[8];
            int cn = clockItems(cl);
            if (clockCursor >= cn) clockCursor = cn - 1;
            /* two groups, kept apart: time jumps (taken out of the statistics) and setting
               the clock (a correction) */
            int row = 12;
            for (int r = 0; r < cn && row < 25; r++)
            {
                if (cl[r] == CL_FWD || cl[r] == CL_PC)
                    setLine(row++, "\x1b[36m%.49s", T(cl[r] == CL_FWD ? S_C_HJUMP : S_C_HSET));
                char label[80];
                switch (cl[r])
                {
                case CL_FWD: snprintf(label, sizeof(label), "%s", T(S_C_FWD)); break;
                case CL_BACK: snprintf(label, sizeof(label), "%s", T(S_C_BACK)); break;
                case CL_REAL: snprintf(label, sizeof(label), "%s", T(S_C_REAL)); break;
                case CL_PENALTY:
                    if (g_penaltyStep == 0) snprintf(label, sizeof(label), T(S_C_PEN1), g_penaltyDays);
                    else snprintf(label, sizeof(label), "%s", T(S_C_PEN2));
                    break;
                case CL_PC: snprintf(label, sizeof(label), "%s", T(S_C_PC)); break;
                case CL_SHIFT: snprintf(label, sizeof(label), T(S_C_SHIFT), g_clockShiftH); break;
                default: label[0] = 0;
                }
                if (r == clockCursor) setLine(row++, "\x1b[47;30m> %-46.46s", label);
                else setLine(row++, "  %-46.46s", label);
            }
            while (row < 25) setLine(row++, "");
            setLine(25, g_penaltyStep ? "\x1b[33m%.49s" : "", T(S_C_PENHINT));
            setLine(26, "\x1b[90m%s", T(cl[clockCursor] == CL_SHIFT ? S_C_SHIFTHINT : S_C_HINT));
        }
        else if (g_timeOpen)
        {
            setLine(10, "\x1b[36m%s\x1b[0m", T(S_M_PLAYTIME));
            int tn = 2 + g_pcCount;
            if (timeCursor >= tn) timeCursor = tn - 1;
            int row = 11;
            for (int r = 0; r < tn && row < 25; r++)
            {
                char label[80];
                if (r == 0) snprintf(label, sizeof(label), "%s: %s", T(S_T_PLAYLOG), g_playLog ? T(S_ON) : T(S_OFF));
                else if (r == 1) snprintf(label, sizeof(label), "%s: %s", T(S_T_COPYPC), g_copyToPc ? T(S_ON) : T(S_OFF));
                else
                {
                    char nm[60];
                    GLOCK();
                    utf8ToCp437(nm, sizeof(nm), g_pcs[r - 2].name);
                    bool mine = g_pcs[r - 2].state == PC_MINE;
                    GUNLOCK();
                    snprintf(label, sizeof(label), "%.26s: %s", nm, T(mine ? S_T_MINE : S_T_FOREIGN));
                }
                if (r == 2) { setLine(row++, ""); setLine(row++, "\x1b[36m%s", T(S_T_PCS)); }
                if (r == timeCursor) setLine(row++, "\x1b[47;30m> %-46.46s", label);
                else setLine(row++, "  %-46.46s", label);
            }
            if (g_pcCount == 0) { setLine(row++, ""); setLine(row++, "\x1b[90m%.49s", T(S_T_NOPCS)); }
            while (row < 26) setLine(row++, "");
            setLine(26, "\x1b[90m%s", T(S_T_HINT));
        }
        else if (g_bakOpen)
        {
            char nm[300];
            GLOCK();
            const char* file = strrchr(g_bakRom, '/');
            utf8ToCp437(nm, sizeof(nm), file ? file + 1 : g_bakRom);
            if (strlen(nm) > 4) nm[strlen(nm) - 4] = 0;
            setLine(10, "\x1b[36m%s\x1b[0m %.30s", T(S_M_BACKUPS), nm);
            for (int r = 0; r < 14; r++)
            {
                int row = 11 + r;
                if (g_bakWaiting) setLine(row, r == 0 ? "\x1b[90m  %s" : "", T(S_B_LOADING));
                else if (g_bakCount == 0) setLine(row, r == 0 ? "\x1b[33m  %s" : "", T(S_B_NONE));
                else if (r < g_bakCount && r == g_bakCursor) setLine(row, "\x1b[47;30m> %-46.46s", g_bakLines[r]);
                else if (r < g_bakCount) setLine(row, "  %-46.46s", g_bakLines[r]);
                else setLine(row, "");
            }
            GUNLOCK();
            setLine(25, "");
            setLine(26, "\x1b[90m%s", T(S_B_HINT));
        }
        else if (g_menuOpen)
        {
            /* the tabs: DS games (melonDS), 3DS games (Azahar), GBA games (mGBA) */
            {
                const int ids[3] = { S_TAB_DS, S_TAB_3DS, S_TAB_GBA };
                char tabs[160];
                size_t tl = 0;
                for (int k = 0; k < 3 && tl < sizeof(tabs); k++)
                    tl += (size_t)snprintf(tabs + tl, sizeof(tabs) - tl, k == g_tab ? "\x1b[46;30m %s \x1b[0m" : " \x1b[90m%s\x1b[0m ", T(ids[k]));
                setLine(10, "%s %d", tabs, g_tab == 1 ? g_libCount : g_gameCount);
            }
            if (menuCursor < menuTop) menuTop = menuCursor;
            if (menuCursor >= menuTop + LIST_ROWS) menuTop = menuCursor - LIST_ROWS + 1;
            if (menuTop < 0) menuTop = 0;
            for (int r = 0; r < LIST_ROWS; r++)
            {
                int i = menuTop + r;
                if (i < listCount)
                {
                    char name[300];
                    bool fav, mark, grey = false, last;
                    const char* markText;
                    if (g_tab == 1)
                    {
                        utf8ToCp437(name, sizeof(name), g_lib[i].name);
                        fav = libIsFav(&g_lib[i]);
                        last = libIsLast(&g_lib[i]);
                        mark = g_lib[i].onPc;
                        markText = " PC";
                        grey = !g_lib[i].onPc;
                    }
                    else
                    {
                        utf8ToCp437(name, sizeof(name), g_games[i]);
                        size_t n0 = strlen(name);
                        if (n0 > 4 && (strcasecmp(name + n0 - 4, ".nds") == 0 || strcasecmp(name + n0 - 4, ".gba") == 0)) name[n0 - 4] = '\0';
                        fav = isFav(g_games[i]);
                        last = g_lastGame[0] && strcasecmp(g_games[i], g_lastGame) == 0;
                        GLOCK();
                        mark = isOnPcLocked(g_games[i]);
                        GUNLOCK();
                        markText = " PC";
                    }
                    /* fixed columns for every row: cursor or the triangle of the game played last
                       (code page 437; the selected row is white anyway), star, a space, the name -
                       all names start in the same column and the triangle stays when a long name
                       scrolls */
                    size_t n = strlen(name);
                    const char* shown = name;
                    if (i == menuCursor && n > 42)
                    {
                        /* too long: the selected name scrolls (pauses at both ends) */
                        int steps = (int)(n - 42);
                        int t = (int)((osGetTime() / 200) % (u64)(steps + 12));
                        int off = t < 6 ? 0 : t < 6 + steps ? t - 6 : steps;
                        shown = name + off;
                    }
                    const char star = fav ? '*' : ' ';
                    const char lead = last ? (char)0x10 : i == menuCursor ? '>' : ' ';
                    if (i == menuCursor) setLine(11 + r, "\x1b[47;30m%c%c %-42.42s%-4s", lead, star, shown, mark ? markText : "");
                    else setLine(11 + r, "%c\x1b[33m%c\x1b[0m %s%-42.42s\x1b[32m%s", lead, star, grey ? "\x1b[90m" : "", shown, mark ? markText : "");
                }
                else if (r == 0 && listCount == 0)
                    setLine(11 + r, "\x1b[31m  %s", T(g_tab == 1 ? S_NO_LIB : g_tab == 2 ? S_NO_GBA : S_NO_GAMES));
                else setLine(11 + r, "");
            }
            if (!g_connected[g_tab])
                setLine(25, "\x1b[33m%s", T(g_tab == 1 ? S_NEED_AZAHAR : g_tab == 2 ? S_NEED_MGBA : S_NEED_MELONDS));
            else setLine(25, "\x1b[32m%s", T(g_tab == 1 ? S_ON3DS : S_PC_COPIED));
            setLine(26, "\x1b[90m%s", g_gameStarted ? T(S_LIST_HINT_BACK) : T(S_LIST_HINT));
        }
        else
        {
            char g[130];
            utf8ToCp437(g, sizeof(g), game);
            setLine(10, "\x1b[36m%s\x1b[0m %.40s", T(S_RUNNING), g);
            for (int r = 11; r <= 26; r++) setLine(r, "");
        }

        setLine(28, "\x1b[90m%s", T(S_HINT_MENU));
        setLine(29, "\x1b[90m%s", isNew3DS && !native ? T(gbaActive() ? S_HINT_CSTICK_GBA : S_HINT_CSTICK) : "");
        if (g_netStuck) setLine(30, "\x1b[31m%.49s", T(S_NET_STUCK));
        else setLine(30, "\x1b[90m%s", anyConnected() ? "" : T(S_HINT_CONNECT));

        /* HOME: in the 3DS Link menu (its pages, a question) the system's own way to the HOME
           Menu, elsewhere the app's menu (refused by the system, seen with
           aptCheckHomePressRejected). The jump itself was done by the app before - the HOME
           Menu crashed after it (always at the same place) */
        {
            bool homeToSystem = (g_linkMenuOpen || g_clockOpen || g_timeOpen || g_bakOpen ||
                                 g_askActive || g_localAsk != LA_NONE) &&
                                !g_homeSwallow;
            if (homeToSystem != aptIsHomeAllowed()) aptSetHomeAllowed(homeToSystem);
        }
        STAGE("swap, vblank");
        gfxFlushBuffers();
        {
            /* how long the round's work took, for the wait at the top (one-off long rounds
               are capped: they miss a refresh anyway); the peak falls 1.2 ms a second */
            u32 us = (u32)((svcGetSystemTick() - bodyTick) / (SYSCLOCK_ARM11 / 1000000));
            if (us > 14000) us = 14000;
            bodyPeakUs = bodyPeakUs > 20 ? bodyPeakUs - 20 : 0;
            if (us > bodyPeakUs) bodyPeakUs = us;
        }
        gfxSwapBuffers();
        gspWaitForVBlank();
        g_vblankTime = osGetTime();
        g_vblankTickMs = tickMs();
        g_vblankTick = svcGetSystemTick();
        {
            /* screen refreshes the main loop missed (from refresh to refresh: the wait at the
               top makes the rounds themselves uneven) */
            static u64 lastVblank = 0;
            if (lastVblank && g_vblankTime - lastVblank > 25) g_loopSlow++;
            lastVblank = g_vblankTime;
        }
        if (lagPending)
        {
            /* the picture drawn this round is on the screen from this refresh on */
            lagPending = false;
            u32 shown = g_vblankTickMs + g_clockOff;     /* PC clock */
            s32 lag = (s32)(shown - lagPcHad);
            if (lag > 0 && lag < 2000)
            {
                g_lagCount++;
                g_lagSum += (u32)lag;
                if ((u32)lag > g_lagMax) g_lagMax = (u32)lag;
            }
        }
    }

    g_exitStuck = g_netStuck || socLongestPass() >= (g_bulkActive ? 30000u : 1500u);
    exitStep("quit: main loop left");
    if (g_exitStuck)
    {
        char who[200];
        socHolders(who, sizeof(who));
        exitStep(who);
    }
    {
        char o[200];
        objectsLine(o, sizeof(o));
        exitStep(o);
    }
    aptSetHomeAllowed(true);   /* the system as usual again */
    exitStep(g_cfgDirty ? "settings still to write" : "settings written");
    playLogStopThread();
    exitStep("play log thread ended");
    if (g_playLogOpen && g_homeAt && g_homeAt > g_homeBackAt)
    {
        /* closed in the HOME Menu: the game ended when the app went there (as on the 3DS) -
           and the services, let go for the HOME Menu, are needed for that note */
        svcOpenAll();
        g_noteAt = g_homeAt;
    }
    if (g_playLogOpen) playLogTick(false, 0);   /* the game counts as ended with the app */
    g_noteAt = 0;
    {
        /* and the system done writing its log before the app is gone: a question to the same
           service waits for that (twice the 3DS crashed right after quitting, each time while
           this service was busy for seconds) */
        s32 size = 0;
        playHistoryWord(IPC_MakeHeader(0x809, 0, 0), &size);
        svcSleepThread(300000000LL);
    }
    exitStep("activity log noted");
    archiveWait();   /* the archive is never left half-written */
    exitStep("archive done");
    /* a big transfer still running (ROM stream, speed test) stops first, and no longer waits
       inside the socket service for room (with the PC gone that could last for ever and
       every other socket call - closing included - would wait behind it): at most 1 s */
    g_quitting = true;
    g_sendBlocking = false;
    g_running = false;
    /* no new socket work from here on (socEnter refuses); what is in progress ends by itself */
    __atomic_store_n(&g_netPause, true, __ATOMIC_SEQ_CST);
    for (int t = 0; t < 50 && g_bulkActive; t++) svcSleepThread(20000000LL);
    const bool bulkStuck = g_bulkActive;
    if (bulkStuck) playCheckLog("quit: a transfer still hangs in the socket service\n");
    /* the input thread and the picture receiver only make quick socket calls - but one queued
       behind a transfer stuck in the socket service would wait as long as it: bounded, like the
       server threads (not ended: what they use is left to the system below) */
    const s64 netJoinNs = bulkStuck || g_exitStuck ? 1000000000LL : 5000000000LL;
    const bool inpEnded = threadJoin(inp, netJoinNs) == 0;   /* (R_FAILED says no for "timed out") */
    const bool vidEnded = threadJoin(vid, 10000000000LL) == 0;
    const bool vrxEnded = threadJoin(vrx, netJoinNs) == 0;
    bool stateEnded = true;
    if (stateThr)
    {
        /* (it asks the WiFi service: that one may hang with the socket service) */
        stateEnded = threadJoin(stateThr, g_exitStuck ? 2000000000LL : 20000000000LL) == 0;
        if (stateEnded) threadFree(stateThr);
    }
    exitStep(inpEnded && vrxEnded ? "input and video threads ended" : "input or picture thread still in the socket service");
    /* the server threads end (they see g_running) before the socket service goes; each one
       closes its own connection (reset: SO_LINGER set when it was accepted) */
    bool srvEnded = true;
    for (int i = 0; i < SERVER_SLOTS; i++)
        /* (short only for one that waits in the hanging service: another may be writing a file) */
        if (threadJoin(srvs[i], g_exitStuck && g_socSince[i] ? 300000000LL : bulkStuck ? 2000000000LL : 10000000000LL) != 0) srvEnded = false;
    exitStep(srvEnded ? "server threads ended" : "server threads: one still running after 10 s");
    if (!vidEnded || !stateEnded || !srvEnded || !inpEnded || !vrxEnded)
    {
        /* A thread waits in a service that does not answer. Any further question to it - closing
           its sockets too - would wait as well, for ever (22.12.: the 3DS stood still in the HOME
           Menu for 5 minutes) */
        exitStep("a thread still waits in a service - ending without it");
        endHard(&hookCookie, vidEnded);
    }
    threadFree(inp);
    threadFree(vid);
    threadFree(vrx);
    for (int i = 0; i < SERVER_SLOTS; i++) threadFree(srvs[i]);   /* (does nothing for one still running) */
    const bool allEnded = srvEnded && inpEnded && vrxEnded;
    /* The socket service and the system services are let go only if no thread can still be
       inside them. A server thread that did not end (stuck in a call to the socket service or
       the SD card) keeps them: closing a session under a thread inside it, or a handle it is
       about to use, is what can leave the service manager or the kernel in a bad state - the
       system closes whatever the app still holds when the process ends. */
    {
        /* in a thread of its own: should the service hang just now, the app still ends */
        Thread down = threadCreate(socTeardown, NULL, 0x4000, prio, -2, false);
        if (!down) socTeardown(NULL);
        else if (threadJoin(down, 8000000000LL) != 0)
        {
            exitStep("the socket service still does not answer - ending without it");
            endHard(&hookCookie, true);
        }
        else threadFree(down);
        exitStep("sockets closed");
    }
    if (ndmThr)
    {
        if (threadJoin(ndmThr, 5000000000LL) != 0)
        {
            /* (never past a thread that still runs: its stack goes with the heap) */
            exitStep("ndm still busy - ending without it");
            endHard(&hookCookie, true);
        }
        threadFree(ndmThr);
        if (g_ndmHeld) { NDMU_LeaveExclusiveState(); ndmuExit(); }
        exitStep("ndm let go");
    }
    if (g_mvdReady) mvdstdExit();   /* (the video thread has ended) */
    if (g_mvdWork) { linearFree(g_mvdWork); g_mvdWork = NULL; }   /* (after Shutdown) */
    if (inpEnded) irrstExit();      /* (the input thread has ended) */
    setTopBacklight(true);   /* (before the screen light service goes with the others) */
    setBottomBacklight(true);
    /* the system services last, after every thread that uses them has ended */
    if (allEnded)
    {
        svcCloseAll();
        exitStep("services closed");
    }
    else
        exitStep("services left to the system (a thread is still running)");
    aptUnhook(&hookCookie);
    gfxExit();
    exitStep("done - back to the system");
    if (g_exitUnclean)
    {
        FILE* f = fopen("sdmc:/3ds/3DS-Link/activity-check.txt", "a");
        if (f) { fwrite(g_exitBuf, 1, g_exitLen, f); fclose(f); }
    }
    return 0;
}
