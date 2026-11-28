#include "AudioPlayer.h"
#include "UsbDrive.h"
#include "Config.h"
#include "Diagnostics.h"
#include "UnilinkProtocol.h"
#include "Audio.h"     // ESP32-audioI2S by schreibfaul1
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>
#include <strings.h>
#include <LittleFS.h>
#include <esp_heap_caps.h>
#include "ff.h"

// --- Obiekt audio (globalny singleton z biblioteki ESP32-audioI2S) ---
Audio audio;

// --- Stan wewnętrzny ---
// Przechowujemy posortowane nazwy plików dla każdego dysku w stalych buforach
// (bez Arduino String — zero alokacji na stercie podczas skanowania).
// Podwojne buforowanie: Core 0 skanuje do nieaktywnego slotu, a po zakonczeniu
// calego skanu atomowo podmienia indeks pod krotkim spinlockiem s_indexMux.
#define MAX_TRACKS_STORED  MAX_TRACKS   // max 99 tracków na dysk
static constexpr size_t MAX_DISC_DIR_LEN   = 48;
static constexpr size_t MAX_DISC_LABEL_LEN = 48;
static constexpr size_t MAX_TRACK_NAME_LEN = 128;

struct DiscIndex {
    char    dirName[MAX_DISC_DIR_LEN];    // np. "CD01.ABBA"
    char    label[MAX_DISC_LABEL_LEN];    // np. "ABBA"
    uint8_t trackCount;
    char    tracks[MAX_TRACKS_STORED][MAX_TRACK_NAME_LEN];
};

struct MediaIndex {
    DiscIndex discs[MAX_DISCS + 1]; // indeks 1..14, [0] nieużywany
};

static MediaIndex* s_indexBuf[2] = { nullptr, nullptr };
static volatile uint8_t s_activeSlot = 0;
static portMUX_TYPE s_indexMux = portMUX_INITIALIZER_UNLOCKED;

static volatile bool s_indexReady = false;
static volatile bool scanRequestPending = false;
static volatile bool songFinishedFlag = false;
static volatile bool isPlaying = false;
static bool wasUsbMounted = false;   // do wykrywania hot-plug/unplug

// Flaga "trwa zmiana utworu" — chroni przed FALSZYWYM wykryciem konca utworu.
// Gdy zmieniamy track/plyte, audio.stopSong() na chwile ustawia isRunning()=false,
// a getAudioCurrentTime() zwraca jeszcze stary czas (>0). Bez tej flagi
// awaryjny detektor konca utworu odpalal AUTO-NEXT i przeskakiwal na TR2.
static volatile bool trackChanging = false;

// Flaga "utwor faktycznie ruszyl" — ustawiana gdy biblioteka zacznie dekodowac
// (audio.isRunning()==true). Kasowana przy zadaniu nowego utworu. Dzieki niej
// wykrywamy KONIEC utworu nawet gdy biblioteka zeruje getAudioCurrentTime() do 0
// (tak dzieje sie przy naturalnym EOF). Wczesniej detektor zapasowy wymagal
// getAudioCurrentTime() > 0, przez co po skonczeniu utworu (czas=0, isRunning=0)
// nigdy nie odpalal AUTO-NEXT i zegar tykal w nieskonczonosc.
static volatile bool songStarted = false;

// --- Synchronizacja audio (osobny task FreeRTOS) ---
static SemaphoreHandle_t audioMutex = NULL;
static TaskHandle_t audioTaskHandle = NULL;

// --- Żądania asynchroniczne ---
static volatile bool playRequestPending = false;
static char playRequestPath[192];
static volatile uint32_t playRequestStartSec = 0;

// Sterowanie audio z GLOWNEJ petli (Core 1) NIGDY nie moze blokowac sie na
// audioMutex — w przeciwnym razie nacisniecie klawisza czeka, az task audio
// zwolni mutex (np. po connecttoFS/decode), co zamraza odpowiedzi na radio,
// licznik czasu i gubi powtorzone komendy FF/REW. Dlatego seek/stop/volume
// przekazujemy jako ZADANIA, ktore realizuje task audio (Core 0).
static volatile bool     seekRequestPending = false;
static volatile int      seekRequestDelta   = 0;   // akumulowany skok (+/- s)
static volatile bool     seekTargetPending  = false;
static volatile uint32_t seekTargetSec      = 0;   // docelowa sekunda od poczatku utworu
static volatile bool     stopRequestPending = false;
static volatile bool     volRequestPending  = false;
static volatile uint8_t  volRequestValue    = AUDIO_VOLUME;
// Gdy true — audio_info pomija wysokoczęstotliwosciowe komunikaty dekodera.
// Ustawiane z CdChanger na czas skanowania FF/REW (patrz audioSetInfoSquelch).
static volatile bool infoSquelch = false;


// ============================================================
// Pomocnicza: czy plik ma obsługiwane rozszerzenie audio?
// ============================================================
static bool isAudioFile(const char *name) {
    if (!name) return false;
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name) return false;
    return (strcasecmp(dot, ".mp3") == 0 ||
            strcasecmp(dot, ".wav") == 0 ||
            strcasecmp(dot, ".flac") == 0 ||
            strcasecmp(dot, ".aac") == 0);
}

// ============================================================
// Pomocnicza: wyciągnij basename ze ścieżki (wskaźnik w buforze)
// ESP32 VFS: File::name() zwraca pełną ścieżkę (np. "/usb/CD01/plik.mp3")
// ============================================================
static const char* getBasenamePtr(const char *path) {
    if (!path) return "";
    const char *lastSlash = strrchr(path, '/');
    return lastSlash ? (lastSlash + 1) : path;
}

// ============================================================
// Proste sortowanie alfabetyczne bez rozróżniania wielkości liter
// (na stałych buforach char — zero alokacji String)
// ============================================================
static void sortTracks(char arr[][MAX_TRACK_NAME_LEN], int count) {
    char key[MAX_TRACK_NAME_LEN];
    for (int i = 1; i < count; i++) {
        strlcpy(key, arr[i], sizeof(key));
        int j = i - 1;
        while (j >= 0 && strcasecmp(arr[j], key) > 0) {
            strlcpy(arr[j + 1], arr[j], MAX_TRACK_NAME_LEN);
            j--;
        }
        strlcpy(arr[j + 1], key, MAX_TRACK_NAME_LEN);
    }
}

// ============================================================
// Rozpoznanie katalogu płyty: "CDnn" albo "CDnn.Nazwa"
// Zwraca numer płyty 1..MAX_DISCS, albo 0 gdy nazwa nie pasuje.
// ============================================================
static uint8_t parseDiscDir(const char *dirName, char *labelOut, size_t labelMax) {
    if (!dirName || !labelOut || labelMax == 0) return 0;
    const size_t len = strlen(dirName);
    if (len < 4) return 0;

    const char c0 = dirName[0];
    const char c1 = dirName[1];
    if ((c0 != 'C' && c0 != 'c') || (c1 != 'D' && c1 != 'd')) return 0;
    if (dirName[2] < '0' || dirName[2] > '9') return 0;
    if (dirName[3] < '0' || dirName[3] > '9') return 0;

    const int num = (dirName[2] - '0') * 10 + (dirName[3] - '0');
    if (num < 1 || num > MAX_DISCS) return 0;

    if (len == 4) {
        strlcpy(labelOut, dirName, labelMax);
        return (uint8_t)num;
    }

    // Po numerze dopuszczamy WYŁĄCZNIE kropkę, żeby np. "CD01backup" nie
    // przechwycił slotu 1 przypadkiem.
    if (dirName[4] != '.') return 0;

    const char *rest = dirName + 5;
    while (*rest == ' ' || *rest == '\t') rest++;
    size_t restLen = strlen(rest);
    while (restLen > 0 && (rest[restLen - 1] == ' ' || rest[restLen - 1] == '\t')) {
        restLen--;
    }

    if (restLen > 0) {
        size_t n = (restLen < labelMax - 1) ? restLen : (labelMax - 1);
        memcpy(labelOut, rest, n);
        labelOut[n] = '\0';
    } else {
        size_t n = (4 < labelMax - 1) ? 4 : (labelMax - 1);
        memcpy(labelOut, dirName, n);
        labelOut[n] = '\0';
    }
    return (uint8_t)num;
}

static void publishStagingIndex(uint8_t stagingSlot) {
    portENTER_CRITICAL(&s_indexMux);
    s_activeSlot = stagingSlot;
    s_indexReady = true;
    portEXIT_CRITICAL(&s_indexMux);
}

// ============================================================
// Skanowanie folderów płyt na pendrivie (uruchamiane na Core 0!)
// Zbiera pliki do nieaktywnego bufora i publikuje wynik dopiero
// po przeskanowaniu WSZYSTKICH płyt (CD01..CD14).
// ============================================================
static void performDeepScan() {
    if (!usbDriveIsMounted() || !s_indexBuf[0] || !s_indexBuf[1]) {
        Serial.println("[Audio] Pendrive nie zamontowany — nie mogę skanować.");
        return;
    }

    const uint8_t stagingSlot = (uint8_t)(1 - s_activeSlot);
    MediaIndex *staging = s_indexBuf[stagingSlot];
    memset(staging, 0, sizeof(MediaIndex));

    fs::FS &fs = usbDriveGetFS();

    // --- Krok 1: przypisz katalogi z nośnika do slotów płyt ---
    File root = fs.open("/");
    if (root && root.isDirectory()) {
        File entry;
        while (usbDriveIsMounted() && (entry = root.openNextFile())) {
            if (entry.isDirectory()) {
                const char *name = getBasenamePtr(entry.name());
                char label[MAX_DISC_LABEL_LEN];
                const uint8_t d = parseDiscDir(name, label, sizeof(label));
                if (d != 0 && staging->discs[d].dirName[0] == '\0') {
                    strlcpy(staging->discs[d].dirName, name, MAX_DISC_DIR_LEN);
                    strlcpy(staging->discs[d].label, label, MAX_DISC_LABEL_LEN);
                }
            }
            entry.close();
        }
    }
    if (root) root.close();

    if (!usbDriveIsMounted()) return;

    // --- Krok 2: zbierz pliki audio z każdego znalezionego katalogu ---
    for (int d = 1; d <= MAX_DISCS; d++) {
        if (!usbDriveIsMounted()) return;

        DiscIndex &disc = staging->discs[d];
        if (disc.dirName[0] == '\0') {
            disc.trackCount = 0;
            continue;
        }

        char dirPath[MAX_DISC_DIR_LEN + 2];
        snprintf(dirPath, sizeof(dirPath), "/%s", disc.dirName);

        File dir = fs.open(dirPath);
        if (!dir || !dir.isDirectory()) {
            if (dir) dir.close();
            disc.trackCount = 0;
            continue;
        }

        int count = 0;
        File entry;
        while (usbDriveIsMounted() && count < MAX_TRACKS_STORED && (entry = dir.openNextFile())) {
            if (entry.isDirectory()) {
                entry.close();
                continue;
            }
            const char *name = getBasenamePtr(entry.name());
            if (isAudioFile(name)) {
                strlcpy(disc.tracks[count], name, MAX_TRACK_NAME_LEN);
                count++;
            }
            entry.close();
        }
        dir.close();

        if (!usbDriveIsMounted()) return;

        if (count == 0) {
            disc.trackCount = 0;
            continue;
        }

        sortTracks(disc.tracks, count);
        disc.trackCount = (uint8_t)count;

        Serial.printf("[Audio] CD%02d [%s] nazwa=\"%s\": %d track(ów)\n",
                      d, disc.dirName, disc.label, count);
    }

    if (!usbDriveIsMounted()) return;
    publishStagingIndex(stagingSlot);
}

// ============================================================
// Zapisywanie i odczytywanie indeksu z/do pliku
// Format tekstowy:
// Wersja|Darmowe_Klastry
// Dysk|Katalog|Etykieta|LiczbaTrackow
// Dysk|NazwaPliku (powtarzane 'LiczbaTrackow' razy)
// ============================================================
static bool readLineFromFile(File &file, char *out, size_t maxLen) {
    if (!out || maxLen == 0) return false;
    size_t pos = 0;
    bool gotAny = false;
    while (file.available()) {
        int c = file.read();
        if (c < 0) break;
        gotAny = true;
        if (c == '\n') break;
        if (c == '\r') continue;
        if (pos < maxLen - 1) {
            out[pos++] = (char)c;
        }
    }
    while (pos > 0 && (out[pos - 1] == ' ' || out[pos - 1] == '\t')) {
        pos--;
    }
    out[pos] = '\0';
    return gotAny;
}

static bool saveIndexToFile() {
    if (!usbDriveIsMounted() || !s_indexReady) return false;
    if (!s_indexBuf[0] || !s_indexBuf[1]) return false;

    DWORD fre_clust = 0;
    FATFS *fs_ptr;
    if (f_getfree("1:", &fre_clust, &fs_ptr) != FR_OK) {
        Serial.println("[Audio] Błąd pobierania wolnych klastrów.");
        return false;
    }

    Diagnostics::recordNote("FLASH");
    File file = LittleFS.open(INDEX_FILE_PATH, FILE_WRITE);
    if (!file) {
        Diagnostics::recordNote("FLEND");
        Serial.println("[Audio] Błąd otwarcia pliku indeksu do zapisu w LittleFS.");
        return false;
    }

    file.printf("UNILINK_INDEX_V3|%lu\n", (unsigned long)fre_clust);
    for (int d = 1; d <= MAX_DISCS; d++) {
        char dirName[MAX_DISC_DIR_LEN];
        char label[MAX_DISC_LABEL_LEN];
        uint8_t cnt = 0;

        portENTER_CRITICAL(&s_indexMux);
        const DiscIndex &srcDisc = s_indexBuf[s_activeSlot]->discs[d];
        cnt = srcDisc.trackCount;
        if (cnt > 0) {
            strlcpy(dirName, srcDisc.dirName, sizeof(dirName));
            strlcpy(label, srcDisc.label, sizeof(label));
        }
        portEXIT_CRITICAL(&s_indexMux);

        if (cnt == 0) continue;
        file.printf("%d|%s|%s|%d\n", d, dirName, label, cnt);

        for (int t = 0; t < cnt; t++) {
            char trackName[MAX_TRACK_NAME_LEN];
            portENTER_CRITICAL(&s_indexMux);
            strlcpy(trackName, s_indexBuf[s_activeSlot]->discs[d].tracks[t], sizeof(trackName));
            portEXIT_CRITICAL(&s_indexMux);
            file.printf("%d|%s\n", d, trackName);
        }
    }
    file.close();
    Diagnostics::recordNote("FLEND");
    Serial.printf("[Audio] Zapisano indeks do pliku (free_clusters=%lu).\n", (unsigned long)fre_clust);
    return true;
}

static bool loadIndexFromFile() {
    if (!usbDriveIsMounted() || !s_indexBuf[0] || !s_indexBuf[1]) return false;

    if (!LittleFS.exists(INDEX_FILE_PATH)) {
        return false;
    }

    DWORD fre_clust = 0;
    FATFS *fs_ptr;
    if (f_getfree("1:", &fre_clust, &fs_ptr) != FR_OK) {
        Serial.println("[Audio] Błąd pobierania wolnych klastrów dla sprawdzenia.");
        return false;
    }
    unsigned long current_free_clusters = (unsigned long)fre_clust;

    File file = LittleFS.open(INDEX_FILE_PATH, FILE_READ);
    if (!file) {
        Serial.println("[Audio] Błąd otwarcia pliku indeksu do odczytu w LittleFS.");
        return false;
    }

    char line[256];
    if (!readLineFromFile(file, line, sizeof(line))) {
        file.close();
        return false;
    }
    char *pipe = strchr(line, '|');
    if (!pipe) {
        file.close();
        return false;
    }
    *pipe = '\0';
    if (strcmp(line, "UNILINK_INDEX_V3") != 0) {
        Serial.println("[Audio] Zła wersja pliku indeksu lub uszkodzony nagłówek.");
        file.close();
        return false;
    }

    unsigned long saved_free_clusters = strtoul(pipe + 1, NULL, 10);
    if (saved_free_clusters != current_free_clusters) {
        Serial.printf("[Audio] Zmiana na pendrive! Oczekiwano %lu wolnych klastrów, jest %lu.\n",
                      saved_free_clusters, current_free_clusters);
        file.close();
        return false;
    }

    const uint8_t stagingSlot = (uint8_t)(1 - s_activeSlot);
    MediaIndex *staging = s_indexBuf[stagingSlot];
    memset(staging, 0, sizeof(MediaIndex));

    int currentDisc = 0;
    int expectedTracks = 0;
    int loadedTracks = 0;

    while (readLineFromFile(file, line, sizeof(line))) {
        if (line[0] == '\0') continue;

        char *p1 = strchr(line, '|');
        if (!p1) continue;
        *p1 = '\0';
        int disc = atoi(line);
        if (disc < 1 || disc > MAX_DISCS) continue;

        char *rest1 = p1 + 1;
        char *p2 = strchr(rest1, '|');
        if (p2) {
            *p2 = '\0';
            char *rest2 = p2 + 1;
            char *p3 = strchr(rest2, '|');
            if (p3) {
                *p3 = '\0';
                currentDisc = disc;
                strlcpy(staging->discs[currentDisc].dirName, rest1, MAX_DISC_DIR_LEN);
                strlcpy(staging->discs[currentDisc].label, rest2, MAX_DISC_LABEL_LEN);
                expectedTracks = atoi(p3 + 1);
                loadedTracks = 0;
            }
        } else {
            if (disc == currentDisc && loadedTracks < expectedTracks && loadedTracks < MAX_TRACKS_STORED) {
                strlcpy(staging->discs[currentDisc].tracks[loadedTracks], rest1, MAX_TRACK_NAME_LEN);
                loadedTracks++;
                staging->discs[currentDisc].trackCount = (uint8_t)loadedTracks;
            }
        }
    }

    file.close();
    if (!usbDriveIsMounted()) return false;

    publishStagingIndex(stagingSlot);
    Serial.println("[Audio] Pomyślnie wczytano indeks z wbudowanej pamięci.");

    for (int d = 1; d <= MAX_DISCS; d++) {
        if (staging->discs[d].trackCount > 0) {
            Serial.printf("[Audio-Index] CD%02d [%s] nazwa=\"%s\": %d track(ów)\n",
                          d, staging->discs[d].dirName, staging->discs[d].label,
                          staging->discs[d].trackCount);
        }
    }
    return true;
}

// Zapis indeksu do LittleFS odkladamy az radio trwale zgasnie (BUS_ON=0 poza
// oknem discovery / przed powerOff), zeby nie blokowac magistrali zapisem flash.
static volatile bool s_indexSavePending = false;

void audioRefreshIndexFreeClusters() {
    if (s_indexReady) {
        s_indexSavePending = true;
    }
}

void audioSaveIndexIfPending() {
    if (!s_indexSavePending || !s_indexReady || !usbDriveIsMounted()) return;
    if (UnilinkProtocol::busActive()) return;
    s_indexSavePending = false;
    if (!saveIndexToFile()) {
        // Jesli nie udalo sie teraz, nie powtarzamy w nieskonczonosc podczas
        // ewentualnego powrotu radia — kolejna szansa przy nastepnym zamknieciu.
    }
}

bool audioIsBusyChangingTrack() {
    return playRequestPending || trackChanging;
}

static void scanDiscs() {
    if (!loadIndexFromFile()) {
        Serial.println("[Audio] Indeks nieaktualny lub brak. Wykonuję głębokie skanowanie...");
        performDeepScan();
        if (s_indexReady) {
            s_indexSavePending = true;
        }
    }
    if (usbDriveIsMounted() && s_indexReady) {
        if (audioGetTotalTrackCount() == 0) {
            Diagnostics::setError(Diagnostics::SystemError::NoTracks);
        } else {
            Diagnostics::SystemError err = Diagnostics::getError();
            if (err == Diagnostics::SystemError::NoUsb ||
                err == Diagnostics::SystemError::UsbFsErr ||
                err == Diagnostics::SystemError::NoTracks ||
                err == Diagnostics::SystemError::EmptyDisc ||
                err == Diagnostics::SystemError::FileErr) {
                Diagnostics::clearError(err);
            }
        }
    }
}

// ============================================================
// Szukanie pliku: mapuje (disc, track) na ścieżkę
// track jest 1-based (jak na radiu)
// ============================================================
static bool findTrackPath(uint8_t disc, uint8_t track, char* outPath, size_t pathLen) {
    if (!usbDriveIsMounted() || !s_indexReady) return false;
    if (disc < 1 || disc > MAX_DISCS || track < 1) return false;

    char dirName[MAX_DISC_DIR_LEN];
    char filename[MAX_TRACK_NAME_LEN];
    bool ok = false;

    portENTER_CRITICAL(&s_indexMux);
    if (s_indexReady && s_indexBuf[s_activeSlot] != nullptr) {
        const DiscIndex &d = s_indexBuf[s_activeSlot]->discs[disc];
        if (track <= d.trackCount && d.dirName[0] != '\0' && d.tracks[track - 1][0] != '\0') {
            strlcpy(dirName, d.dirName, sizeof(dirName));
            strlcpy(filename, d.tracks[track - 1], sizeof(filename));
            ok = true;
        }
    }
    portEXIT_CRITICAL(&s_indexMux);

    if (!ok) return false;
    snprintf(outPath, pathLen, "/%s/%s", dirName, filename);
    return true;
}

static volatile bool s_seekMuted = false;
static volatile bool s_seekCue   = false;   // FF/REW: slyszalne fragmenty, ciszej

void audioSetSeekCue(bool on) {
    s_seekCue = on;
}

void audioSetMute(bool mute) {
    digitalWrite(I2S_XSMT_PIN, mute ? LOW : HIGH);
}

void audioSetSeekMute(bool mute) {
    s_seekMuted = mute;
    audioSetMute(mute);
}

// ============================================================
// Task dekodowania audio (FreeRTOS)
// ============================================================
// Docelowa sekunda wznowienia, dopoki dekoder do niej nie doskoczy. Do tego czasu
// dekoder gra (wyciszony) od poczatku pliku i jego czas nie moze trafic na ekran
// ani do NVS (nadpisalby zapamietana pozycje).
static volatile uint32_t s_resumeTargetSec = 0;

static void audioTaskFunc(void *param) {
    Serial.printf("[Audio] Task dekodowania uruchomiony na rdzeniu %d\n", xPortGetCoreID());
    uint32_t loopCounter = 0;
    unsigned long lastDebugTime = 0;
    unsigned long playStartedMs = 0;
    bool dacUnmuted = false;
    uint32_t pendingResumeSec = 0;
    unsigned long resumeIssuedMs = 0;
    bool cueApplied = false;
    constexpr unsigned long RESUME_GIVE_UP_MS = 5000;
    
    for (;;) {
        // --- Skanowanie / wczytanie indeksu pendrive'a na Core 0 (z dala od Unilink na Core 1) ---
        if (scanRequestPending) {
            scanRequestPending = false;
            if (usbDriveIsMounted()) {
                scanDiscs();
            }
        }

        // --- Obsługa żądania nowej piosenki (ma pierwszenstwo przed zaleglym stop/seek) ---
        if (playRequestPending) {
            playRequestPending = false;
            stopRequestPending = false;
            seekRequestPending = false;
            seekRequestDelta   = 0;
            seekTargetPending  = false;
            pendingResumeSec   = playRequestStartSec;
            playRequestStartSec = 0;
            audioSetMute(true);
            dacUnmuted = false;
            playStartedMs = 0;
            
            if (audioMutex) xSemaphoreTake(audioMutex, portMAX_DELAY);
            audio.stopSong();
            bool result = audio.connecttoFS(usbDriveGetFS(), playRequestPath);
            if (audioMutex) xSemaphoreGive(audioMutex);
            
            Serial.printf("[Audio] Async connecttoFS(\"%s\") = %s\n", playRequestPath, result ? "OK" : "FAIL");
            
            if (!result) {
                isPlaying = false;
                songStarted = false;
                pendingResumeSec = 0;
                s_resumeTargetSec = 0;
                songFinishedFlag = true; // Pomiń do następnego utworu
                Diagnostics::setError(Diagnostics::SystemError::FileErr);
            } else {
                isPlaying = true;
                if (Diagnostics::getError() == Diagnostics::SystemError::FileErr) {
                    Diagnostics::clearError(Diagnostics::SystemError::FileErr);
                }
                Serial.printf("[Audio] ▶ Odtwarzam: %s (rozpoczęto dekodowanie)\n", playRequestPath);
            }
            // Zmiana utworu zakonczona — mozna znow wykrywac koniec utworu.
            trackChanging = false;
        }

        // --- Żądania sterujace z Core 1 (nieblokujace dla glownej petli) ---
        if (stopRequestPending) {
            stopRequestPending = false;
            seekRequestPending = false;
            seekRequestDelta   = 0;
            seekTargetPending  = false;
            audioSetMute(true);
            dacUnmuted = false;
            playStartedMs = 0;
            if (audioMutex) xSemaphoreTake(audioMutex, portMAX_DELAY);
            audio.stopSong();
            if (audioMutex) xSemaphoreGive(audioMutex);
            isPlaying = false;
            songStarted = false;
            pendingResumeSec = 0;
            s_resumeTargetSec = 0;
        }
        const bool cue = s_seekCue;
        if (volRequestPending || cue != cueApplied) {
            volRequestPending = false;
            cueApplied = cue;
            const uint8_t v = volRequestValue;
            const uint8_t applied = (cue && v > SEEK_CUE_VOLUME_DROP) ? (uint8_t)(v - SEEK_CUE_VOLUME_DROP)
                                  : (cue ? 1 : v);
            if (audioMutex) xSemaphoreTake(audioMutex, portMAX_DELAY);
            audio.setVolume(applied);
            if (audioMutex) xSemaphoreGive(audioMutex);
        }
        if (seekTargetPending) {
            seekTargetPending = false;
            seekRequestPending = false;
            seekRequestDelta = 0;
            uint32_t target = seekTargetSec;
            if (audio.isRunning()) {
                if (audioMutex) xSemaphoreTake(audioMutex, portMAX_DELAY);
                uint32_t dur = audio.getAudioFileDuration();
                if (dur > 1 && target >= dur) target = dur - 1;
                // Bezwzglednie: setTimeOffset liczy od pozycji odczytu pliku, ktora
                // przez bufor wyprzedza odtwarzanie, i laduje za daleko.
                audio.setAudioPlayPosition((uint16_t)target);
                if (audioMutex) xSemaphoreGive(audioMutex);
            }
        } else if (seekRequestPending) {
            seekRequestPending = false;
            int d = seekRequestDelta;
            seekRequestDelta = 0;
            if (d != 0 && audio.isRunning()) {
                if (audioMutex) xSemaphoreTake(audioMutex, portMAX_DELAY);
                audio.setTimeOffset(d);
                if (audioMutex) xSemaphoreGive(audioMutex);
            }
        }

        if (audioMutex && xSemaphoreTake(audioMutex, pdMS_TO_TICKS(5)) == pdTRUE) {
            audio.loop();
            
            // Diagnostyka co 1 sekundę
            if (isPlaying && millis() - lastDebugTime > 1000) {
                if (DEBUG_VERBOSE) {
                    uint32_t size = audio.getFileSize();
                    uint32_t time = audio.getAudioCurrentTime();
                    bool running = audio.isRunning();
                    Serial.printf("[Audio-Diag] FileSize: %lu bytes | Czas: %lu s | isRunning: %d\n", 
                                  (unsigned long)size, (unsigned long)time, running);
                }
                lastDebugTime = millis();
            }
            
            xSemaphoreGive(audioMutex);
        }

        // --- Sterowanie wyciszeniem sprzętowym DAC (XSMT na GPIO 16) ---
        // Odciszamy dopiero po 100ms stabilnego działania dekodera (audio.isRunning()),
        // gdy bufor I2S DMA jest już stabilnie wypełniony próbkami i zegary są zsynchronizowane.
        if (isPlaying && audio.isRunning()) {
            songStarted = true;
            if (playStartedMs == 0) {
                playStartedMs = millis();
            }
            // Skok do zapamietanej sekundy jest mozliwy dopiero, gdy biblioteka zna
            // bitrate (po naglowku i pierwszych ramkach; duze tagi ID3 z okladka
            // czytaja sie z pendrive'a dluzej). Wczesniej setTimeOffset() po cichu
            // nic nie robi i utwor gra od poczatku. Skok bezwzgledny: wzgledny liczy
            // od pozycji odczytu pliku, ktora przez bufor wyprzedza odtwarzanie.
            if (pendingResumeSec > 0) {
                if (audioMutex) xSemaphoreTake(audioMutex, portMAX_DELAY);
                const uint32_t dur = audio.getAudioFileDuration();
                if (dur > 0) {
                    if (dur > 2 && pendingResumeSec >= dur - 1) {
                        Serial.printf("[Audio] Zapamietana pozycja %lu s poza utworem (%lu s) — gram od poczatku\n",
                                      (unsigned long)pendingResumeSec, (unsigned long)dur);
                        pendingResumeSec  = 0;
                        s_resumeTargetSec = 0;
                    } else if (audio.setAudioPlayPosition((uint16_t)pendingResumeSec)) {
                        Serial.printf("[Audio] Wznowiono pozycję odtwarzania od: %lu s (po %lu ms)\n",
                                      (unsigned long)pendingResumeSec, millis() - playStartedMs);
                        pendingResumeSec = 0;
                        resumeIssuedMs   = millis();
                        playStartedMs    = millis();   // odcisz ~100 ms po skoku
                    }
                } else if (millis() - playStartedMs > RESUME_GIVE_UP_MS) {
                    Serial.printf("[Audio] Nie udalo sie wznowic od %lu s (brak bitrate) — gram od poczatku\n",
                                  (unsigned long)pendingResumeSec);
                    pendingResumeSec  = 0;
                    s_resumeTargetSec = 0;
                }
                if (audioMutex) xSemaphoreGive(audioMutex);
            } else if (s_resumeTargetSec != 0) {
                // Skok wykonuje sie w kolejnym audio.loop(); dopiero potem czas dekodera
                // jest wiarygodny.
                if (audio.getAudioCurrentTime() + 2 >= s_resumeTargetSec ||
                    millis() - resumeIssuedMs > 2000) {
                    s_resumeTargetSec = 0;
                }
            }
            if (!s_seekMuted && !dacUnmuted && pendingResumeSec == 0 && (millis() - playStartedMs >= 100)) {
                audioSetMute(false);
                dacUnmuted = true;
                Serial.println("[Audio] DAC XSMT (GPIO 16) -> HIGH (Odciszono)");
            } else if (s_seekMuted && dacUnmuted) {
                audioSetMute(true);
                dacUnmuted = false;
            }
        } else {
            if (dacUnmuted) {
                audioSetMute(true);
                dacUnmuted = false;
                Serial.println("[Audio] DAC XSMT (GPIO 16) -> LOW (Wyciszono)");
            }
            playStartedMs = 0;
        }
        
        loopCounter++;

        if (isPlaying) {
            // Kiedy gra, oddaj czas procesora innym taskom o tym samym priorytecie
            // ale nie opóźniaj na sztywno o 1ms, bo dekoder może potrzebować
            // więcej cykli do napełnienia bufora.
            vTaskDelay(1); // Zostawiamy 1ms na USB task
        } else {
            vTaskDelay(10); // Gdy nie gra, oszczędzaj CPU
        }
    }
}

// ============================================================
// Publiczne API
// ============================================================

bool audioInit() {
    Serial.println("[Audio] Inicjalizacja...");

    // Alokacja buforow indeksu (preferujemy PSRAM na ESP32-S3 N16R8)
    for (int b = 0; b < 2; b++) {
        if (!s_indexBuf[b]) {
            if (psramFound()) {
                s_indexBuf[b] = (MediaIndex *)heap_caps_calloc(1, sizeof(MediaIndex),
                                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            }
            if (!s_indexBuf[b]) {
                s_indexBuf[b] = (MediaIndex *)calloc(1, sizeof(MediaIndex));
            }
            if (!s_indexBuf[b]) {
                Serial.println("[Audio] BŁĄD: Brak pamięci na bufor indeksu!");
                Diagnostics::setError(Diagnostics::SystemError::AudioTaskErr);
                return false;
            }
        }
    }
    
    // 0. Konfiguracja pinu wyciszenia sprzętowego DAC (XSMT na GPIO 16) — wycisz na starcie
    pinMode(I2S_XSMT_PIN, OUTPUT);
    audioSetMute(true);
    
    // 1. Sprawdzenie zwarcia linii I2S do 3.3V (VCC) przed konfiguracją I2S
    pinMode(I2S_BCK_PIN, INPUT_PULLDOWN);
    pinMode(I2S_LRCK_PIN, INPUT_PULLDOWN);
    pinMode(I2S_DIN_PIN, INPUT_PULLDOWN);
    delay(2);
    if (digitalRead(I2S_BCK_PIN) == HIGH) {
        Serial.printf("[Audio] BŁĄD: Pin BCK (GPIO %d) zwarty do 3.3V!\n", I2S_BCK_PIN);
        Diagnostics::setError(Diagnostics::SystemError::DacPinShort, I2S_BCK_PIN);
    } else if (digitalRead(I2S_LRCK_PIN) == HIGH) {
        Serial.printf("[Audio] BŁĄD: Pin LRCK (GPIO %d) zwarty do 3.3V!\n", I2S_LRCK_PIN);
        Diagnostics::setError(Diagnostics::SystemError::DacPinShort, I2S_LRCK_PIN);
    } else if (digitalRead(I2S_DIN_PIN) == HIGH) {
        Serial.printf("[Audio] BŁĄD: Pin DIN (GPIO %d) zwarty do 3.3V!\n", I2S_DIN_PIN);
        Diagnostics::setError(Diagnostics::SystemError::DacPinShort, I2S_DIN_PIN);
    }

    // 2. Inicjalizacja USB Host (pendrive)
    if (!usbDriveInit()) {
        Serial.println("[Audio] BŁĄD: USB Host nie uruchomiony!");
        Diagnostics::setError(Diagnostics::SystemError::UsbHostErr);
    }
    
    // 3. Konfiguracja I2S → PCM5102A
    bool pinoutOk = audio.setPinout(I2S_BCK_PIN, I2S_LRCK_PIN, I2S_DIN_PIN);
    Serial.printf("[Audio] setPinout(BCK=%d, LRCK=%d, DIN=%d) = %s\n", 
                  I2S_BCK_PIN, I2S_LRCK_PIN, I2S_DIN_PIN, pinoutOk ? "OK" : "FAIL");
    if (!pinoutOk) {
        Diagnostics::setError(Diagnostics::SystemError::DacInitErr);
    }
    audio.setVolume(AUDIO_VOLUME);
    
    // Mutex do synchronizacji dostępu do obiektu audio między taskami
    audioMutex = xSemaphoreCreateMutex();
    if (!audioMutex) {
        Serial.println("[Audio] BŁĄD: Nie mogę utworzyć mutexu audio!");
        Diagnostics::setError(Diagnostics::SystemError::AudioTaskErr);
        return false;
    }
    
    // Task dekodowania audio — Core 0 (razem z USB Host), priorytet 2.
    // KLUCZOWE: trzymamy dekoder z DALA od Core 1, na ktorym dziala petla
    // Arduino + przerwanie zegara magistrali Unilink.
    BaseType_t ret = xTaskCreatePinnedToCore(
        audioTaskFunc, "audio_dec", 8192, NULL, 2, &audioTaskHandle, 0);
    if (ret != pdPASS) {
        Serial.println("[Audio] BŁĄD: Nie mogę uruchomić tasku audio!");
        Diagnostics::setError(Diagnostics::SystemError::AudioTaskErr);
        return false;
    }
    
    // Jeśli pendrive jest już zamontowany — zlec skanowanie na Core 0 (nieblokujaco)
    if (usbDriveIsMounted()) {
        wasUsbMounted = true;
        scanRequestPending = true;
        Serial.println("[Audio] Inicjalizacja zakończona — skan pendrive'a zlecony na Core 0.");
    } else {
        // Nie zglaszamy bledu NoUsb od razu przy 0 ms uptime - audioLoop zglosi go dopiero
        // po uplywie pelnego czasu rozbiegowego USB_ERROR_GRACE_MS, jesli pendrive sie nie zglosi.
        Serial.println("[Audio] Inicjalizacja I2S zakończona — oczekuję na pendrive.");
    }
    
    return true;
}

bool audioPlayTrack(uint8_t disc, uint8_t track, uint32_t startSec) {
    if (!usbDriveIsMounted()) {
        Serial.println("[Audio] Pendrive nie zamontowany — nie mogę odtwarzać.");
        if (!usbDriveIsConnected()) {
            Diagnostics::setError(Diagnostics::SystemError::NoUsb);
        } else {
            Diagnostics::setError(Diagnostics::SystemError::UsbFsErr);
        }
        return false;
    }
    
    if (disc < 1 || disc > MAX_DISCS || track < 1 || track > MAX_TRACKS) {
        Serial.printf("[Audio] Nieprawidłowy disc=%d track=%d\n", disc, track);
        return false;
    }

    // Indeks w trakcie budowy — odtwarzanie wznowi CdChanger::serviceMediaMount.
    if (!s_indexReady) return false;
    
    if (audioGetTrackCount(disc) == 0) {
        Serial.printf("[Audio] Pusty dysk CD%02d\n", disc);
        Diagnostics::setError(Diagnostics::SystemError::EmptyDisc);
        isPlaying = false;
        return false;
    }
    
    char path[192];
    if (!findTrackPath(disc, track, path, sizeof(path))) {
        Serial.printf("[Audio] Brak pliku: CD%02d track %d (maks=%d)\n",
                      disc, track, audioGetTrackCount(disc));
        Diagnostics::setError(Diagnostics::SystemError::FileErr);
        isPlaying = false;
        return false;
    }
    
    // Jeśli wcześniej wisiał błąd pustej płyty lub pliku, czyścimy go
    if (Diagnostics::getError() == Diagnostics::SystemError::EmptyDisc ||
        Diagnostics::getError() == Diagnostics::SystemError::FileErr) {
        Diagnostics::clearError(Diagnostics::getError());
    }
    
    // Zapisz ścieżkę do zmiennej globalnej i podnieś flagę dla taska asynchronicznego.
    // Gasimy isPlaying od razu, zeby Core 1 nie czytal czasu poprzedniego utworu
    // zanim Core 0 wykona audio.stopSong().
    audioSetMute(true);       // Wycisz sprzętowo DAC na czas zmiany/ładowania utworu
    isPlaying = false;
    strlcpy(playRequestPath, path, sizeof(playRequestPath));
    playRequestStartSec = startSec;
    s_resumeTargetSec = startSec;
    songFinishedFlag = false;
    stopRequestPending = false;
    seekRequestPending = false;
    seekRequestDelta = 0;
    seekTargetPending = false;
    trackChanging = true;     // blokuj awaryjny detektor konca utworu
    songStarted = false;      // nowy utwor jeszcze nie ruszyl
    playRequestPending = true;
    
    return true; // Sukces logistyczny (fizyczne otwarcie w tle)
}

void audioStop() {
    // Nieblokujaco: zlec zatrzymanie taskowi audio. isPlaying gasimy od razu,
    // by reszta systemu natychmiast widziala "nie gram".
    audioSetMute(true);       // Wycisz sprzętowo DAC natychmiast
    isPlaying = false;
    playRequestPending = false;
    trackChanging = false;
    stopRequestPending = true;
    Serial.println("[Audio] ⏹ Zatrzymano (zlecone).");
}

bool audioIsPlaying() {
    return isPlaying && audio.isRunning();
}

uint32_t audioGetCurrentTimeSec() {
    if (!audioIsPlaying()) return 0;
    const uint32_t target = s_resumeTargetSec;
    if (target != 0) return target;
    return audio.getAudioCurrentTime();
}

uint32_t audioGetDurationSec() {
    return audio.getAudioFileDuration();
}

bool audioSeekRelative(int deltaSec) {
    if (!audioIsPlaying()) return false;
    seekRequestDelta += deltaSec;
    seekRequestPending = true;
    return true;
}

bool audioSeekToSec(uint32_t targetSec) {
    if (!audioIsPlaying()) return false;
    seekTargetSec = targetSec;
    seekTargetPending = true;
    return true;
}

void audioSetInfoSquelch(bool squelch) {
    infoSquelch = squelch;
}

uint8_t audioGetTrackCount(uint8_t disc) {
    if (!s_indexReady || disc < 1 || disc > MAX_DISCS) return 0;
    uint8_t cnt = 0;
    portENTER_CRITICAL(&s_indexMux);
    if (s_indexReady && s_indexBuf[s_activeSlot] != nullptr) {
        cnt = s_indexBuf[s_activeSlot]->discs[disc].trackCount;
    }
    portEXIT_CRITICAL(&s_indexMux);
    return cnt;
}

bool audioIndexReady() {
    return s_indexReady;
}

uint16_t audioGetTotalTrackCount() {
    if (!s_indexReady) return 0;
    uint16_t total = 0;
    portENTER_CRITICAL(&s_indexMux);
    if (s_indexReady && s_indexBuf[s_activeSlot] != nullptr) {
        const MediaIndex *idx = s_indexBuf[s_activeSlot];
        for (int i = 1; i <= MAX_DISCS; i++) {
            total += idx->discs[i].trackCount;
        }
    }
    portEXIT_CRITICAL(&s_indexMux);
    return total;
}

// ============================================================
// Interfejs nazw (źródło dla modułu CD-TEXT)
// ============================================================

static size_t copyBounded(const char* src, char* out, size_t maxLen) {
    if (!out || maxLen == 0) return 0;
    size_t n = 0;
    if (src) {
        while (src[n] != '\0' && n < maxLen - 1) {
            out[n] = src[n];
            n++;
        }
    }
    out[n] = '\0';
    return n;
}

size_t audioGetTrackName(uint8_t disc, uint8_t track, char* out, size_t maxLen) {
    if (out && maxLen > 0) out[0] = '\0';
    if (!s_indexReady || disc < 1 || disc > MAX_DISCS || track < 1) return 0;

    char buf[MAX_TRACK_NAME_LEN];
    buf[0] = '\0';
    bool ok = false;

    portENTER_CRITICAL(&s_indexMux);
    if (s_indexReady && s_indexBuf[s_activeSlot] != nullptr) {
        const DiscIndex &d = s_indexBuf[s_activeSlot]->discs[disc];
        if (track <= d.trackCount && d.tracks[track - 1][0] != '\0') {
            strlcpy(buf, d.tracks[track - 1], sizeof(buf));
            ok = true;
        }
    }
    portEXIT_CRITICAL(&s_indexMux);

    if (!ok) return 0;
    char *dot = strrchr(buf, '.');
    if (dot && dot != buf) *dot = '\0';
    return copyBounded(buf, out, maxLen);
}

size_t audioGetDiscName(uint8_t disc, char* out, size_t maxLen) {
    if (out && maxLen > 0) out[0] = '\0';
    if (disc < 1 || disc > MAX_DISCS) return 0;

    char buf[MAX_DISC_LABEL_LEN];
    buf[0] = '\0';
    bool hasLabel = false;

    if (s_indexReady) {
        portENTER_CRITICAL(&s_indexMux);
        if (s_indexReady && s_indexBuf[s_activeSlot] != nullptr) {
            const DiscIndex &d = s_indexBuf[s_activeSlot]->discs[disc];
            if (d.label[0] != '\0') {
                strlcpy(buf, d.label, sizeof(buf));
                hasLabel = true;
            }
        }
        portEXIT_CRITICAL(&s_indexMux);
    }

    if (hasLabel) {
        return copyBounded(buf, out, maxLen);
    }

    char fallback[8];
    snprintf(fallback, sizeof(fallback), "CD%02d", disc);
    return copyBounded(fallback, out, maxLen);
}

uint8_t audioFindNextNonEmptyDisc(uint8_t disc) {
    if (!s_indexReady) return 0;
    uint8_t res = 0;
    portENTER_CRITICAL(&s_indexMux);
    if (s_indexReady && s_indexBuf[s_activeSlot] != nullptr) {
        const MediaIndex *idx = s_indexBuf[s_activeSlot];
        for (int i = 1; i <= MAX_DISCS; i++) {
            uint8_t candidate = ((disc - 1 + i) % MAX_DISCS) + 1;
            if (idx->discs[candidate].trackCount > 0) {
                res = candidate;
                break;
            }
        }
    }
    portEXIT_CRITICAL(&s_indexMux);
    return res;
}

uint8_t audioFindPrevNonEmptyDisc(uint8_t disc) {
    if (!s_indexReady) return 0;
    uint8_t res = 0;
    portENTER_CRITICAL(&s_indexMux);
    if (s_indexReady && s_indexBuf[s_activeSlot] != nullptr) {
        const MediaIndex *idx = s_indexBuf[s_activeSlot];
        for (int i = 1; i <= MAX_DISCS; i++) {
            uint8_t candidate = ((disc - 1 - i + MAX_DISCS) % MAX_DISCS) + 1;
            if (idx->discs[candidate].trackCount > 0) {
                res = candidate;
                break;
            }
        }
    }
    portEXIT_CRITICAL(&s_indexMux);
    return res;
}

bool audioSongFinished() {
    if (songFinishedFlag) {
        songFinishedFlag = false;
        return true;
    }
    return false;
}

void audioLoop() {
    // --- Hot-plug/unplug pendrive'a ---
    bool isMounted = usbDriveIsMounted();
    
    if (isMounted && !wasUsbMounted) {
        // Pendrive właśnie podpięty → zlec skanowanie na Core 0 (bez blokowania Core 1)
        Serial.println("[Audio] Pendrive podpięty — zlecam skanowanie na Core 0...");
        portENTER_CRITICAL(&s_indexMux);
        s_indexReady = false;
        portEXIT_CRITICAL(&s_indexMux);
        if (Diagnostics::getError() == Diagnostics::SystemError::NoUsb ||
            Diagnostics::getError() == Diagnostics::SystemError::UsbFsErr) {
            Diagnostics::clearError(Diagnostics::getError());
        }
        scanRequestPending = true;
    }
    else if (!isMounted && wasUsbMounted) {
        // Pendrive odłączony → zatrzymaj audio, oznacz indeks jako niegotowy
        Serial.println("[Audio] Pendrive odłączony — zatrzymuję odtwarzanie.");
        audioSetMute(true);
        stopRequestPending = true;   // nieblokujaco (task audio wykona stopSong)
        scanRequestPending = false;
        s_indexSavePending = false;
        isPlaying = false;
        songFinishedFlag = false;
        portENTER_CRITICAL(&s_indexMux);
        s_indexReady = false;
        portEXIT_CRITICAL(&s_indexMux);
        if (!usbDriveIsConnected()) {
            Diagnostics::setError(Diagnostics::SystemError::NoUsb);
        } else {
            Diagnostics::setError(Diagnostics::SystemError::UsbFsErr);
        }
    }
    wasUsbMounted = isMounted;

    // Okresowe sprawdzanie stanu USB/plików (jeśli brak błędów sprzętowych DAC)
    Diagnostics::SystemError currErr = Diagnostics::getError();
    if (currErr != Diagnostics::SystemError::DacPinShort &&
        currErr != Diagnostics::SystemError::DacInitErr &&
        currErr != Diagnostics::SystemError::AudioTaskErr) {
        if (!usbDriveHostIsRunning()) {
            Diagnostics::setError(Diagnostics::SystemError::UsbHostErr);
        } else if (!isMounted) {
            if (millis() < USB_ERROR_GRACE_MS) {
                // czekamy
            } else if (usbDriveIsConnected()) {
                Diagnostics::setError(Diagnostics::SystemError::UsbFsErr);
            } else {
                Diagnostics::setError(Diagnostics::SystemError::NoUsb);
            }
        } else if (s_indexReady && audioGetTotalTrackCount() == 0) {
            Diagnostics::setError(Diagnostics::SystemError::NoTracks);
        }
    }
    
    // --- Wykryj koniec piosenki (zabezpieczenie) ---
    static unsigned long notRunningSince = 0;
    if (isPlaying && !trackChanging && !playRequestPending) {
        if (audio.isRunning()) {
            songStarted = true;
            notRunningSince = 0;
        } else {
            if (notRunningSince == 0) {
                notRunningSince = millis();
            } else if (millis() - notRunningSince > (songStarted ? 300UL : 800UL)) {
                Serial.println("[Audio] Wykryto koniec odtwarzania (isRunning()==false, debounce)");
                audioSetMute(true);
                isPlaying = false;
                songStarted = false;
                songFinishedFlag = true;
                notRunningSince = 0;
            }
        }
    } else {
        notRunningSince = 0;
    }
}

void audioRescan() {
    if (usbDriveIsMounted()) {
        Serial.println("[Audio] Ponowne skanowanie pendrive'a (zlecone na Core 0)...");
        scanRequestPending = true;
    }
}

void audioSetVolume(uint8_t vol) {
    if (vol > 21) vol = 21;
    volRequestValue = vol;
    volRequestPending = true;
    Serial.printf("[Audio] Głośność: %d/21 (zlecone)\n", vol);
}

// ============================================================
// Callbacki biblioteki ESP32-audioI2S
// ============================================================

void audio_info(const char *info) {
    if (!info) return;
    if (infoSquelch) return;
    if (strstr(info, "decode error") ||
        strstr(info, "INVALID_") ||
        strstr(info, "syncword") ||
        strstr(info, "stream ready") ||
        strstr(info, "buffers freed") ||
        strstr(info, "Reading file") ||
        strstr(info, "Content-Length") ||
        strstr(info, "ID3 ") ||
        strstr(info, "Audio-Length") ||
        strstr(info, "Channels:") ||
        strstr(info, "SampleRate") ||
        strstr(info, "BitsPerSample") ||
        strstr(info, "BitRate") ||
        strstr(info, "PSRAM") ||
        strstr(info, "MP3Decoder") ||
        strstr(info, "inputBufferSize") ||
        strstr(info, "free Heap")) {
        return;
    }
    Serial.printf("[Audio-info] %s\n", info);
}

void audio_id3data(const char *info) {
    (void)info;
}

void audio_eof_mp3(const char *info) {
    Serial.printf("[Audio-eof] Koniec utworu: %s\n", info);
    songFinishedFlag = true;
    isPlaying = false;
    songStarted = false;
}

void audio_showstation(const char *info) {
    Serial.printf("[Audio-station] %s\n", info);
}

void audio_showstreamtitle(const char *info) {
    Serial.printf("[Audio-title] %s\n", info);
}

void audio_bitrate(const char *info) {
    Serial.printf("[Audio-bitrate] %s\n", info);
}

void audio_commercial(const char *info) {
    Serial.printf("[Audio-commercial] %s\n", info);
}

void audio_icyurl(const char *info) {
    Serial.printf("[Audio-icyurl] %s\n", info);
}

void audio_lasthost(const char *info) {
    Serial.printf("[Audio-lasthost] %s\n", info);
}

void audio_eof_speech(const char *info) {
    Serial.printf("[Audio-eof-speech] %s\n", info);
}
