#include <Arduino.h>
#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <PNGdec.h>
#include <time.h>
#include <math.h>
#include <ctype.h>
#include <atomic>
#include "secrets.h"

// Panel dimensions (64x32 single module)
#define PANEL_RES_X 64
#define PANEL_RES_Y 32
#define PANEL_CHAIN 1

// Waveshare ESP32-S3-RGB-Matrix HUB75 Pinout
#define R1_PIN  4
#define G1_PIN  5
#define B1_PIN  6
#define R2_PIN  7
#define G2_PIN  15
#define B2_PIN  16
#define A_PIN   18
#define B_PIN   8
#define C_PIN   3
#define D_PIN   42
#define E_PIN   9
#define LAT_PIN 40
#define OE_PIN  2
#define CLK_PIN 41

MatrixPanel_I2S_DMA *dma_display = nullptr;
static const int MAX_UPPER_GAMES = 80;

enum UpperSportType {
    SPORT_UPPER_NHL = 0,
    SPORT_UPPER_NFL = 1,
    SPORT_UPPER_NBA = 2,
    SPORT_UPPER_MLB = 3,
    SPORT_UPPER_F1 = 4
};

struct UpperGameItem {
    UpperSportType sport;
    bool isLive;
    bool isFinal;
    char gameId[24];
    char awayAbbr[6];
    char homeAbbr[6];
    int awayScore;
    int homeScore;
    char periodStr[8];
    char clockOrStartStr[10];
    char detailStr[20];
    bool awayPossession;
    bool homePossession;
    uint8_t occupiedBases;
    uint8_t outs;
    bool topInning;
    char awayLogoUrl[180];
    char homeLogoUrl[180];
    char startDayStr[4];
};

static const char* leagueName(UpperSportType sport) {
    switch (sport) {
        case SPORT_UPPER_NHL: return "NHL";
        case SPORT_UPPER_NFL: return "NFL";
        case SPORT_UPPER_NBA: return "NBA";
        case SPORT_UPPER_MLB: return "MLB";
        default: return "F1";
    }
}

struct FinalGameRecord {
    UpperSportType sport;
    char gameId[24];
    time_t firstFinalSeenAt;
    time_t removeFromTickerAt;  // next 9:00 AM local after the game went final
    UpperGameItem game;
};

// Everything the screens draw from. The fetch task (core 0) fills fetchedData in the
// background; loop() (core 1) copies it into shownData between frames and only draws
// from shownData, so the display never waits on the network.
struct ScreenData {
    UpperGameItem upperGames[MAX_UPPER_GAMES];
    int upperGameCount = 0;
    bool weatherAvailable = false;
    int currentTempC = 0;
    int currentWeatherCode = 0;
    bool currentIsNight = false;
    char currentCondition[32] = "";  // e.g. "PARTLY CLOUDY"
    int currentHumidity = 0;
    int currentWind = 0;
    int forecastCodes[4] = {};
    bool forecastIsNight[4] = {};
    int forecastHighs[4] = {};
    int forecastLows[4] = {};
    char forecastDays[4][4] = {"TOD", "MON", "TUE", "WED"};
    int forecastDayCount = 0;
    char f1Rows[3][24] = {"F1 DATA UNAVAILABLE", "", ""};
    int f1RowCount = 0;
    char sportsTicker[2000] = "";
};
static ScreenData fetchedData;  // written only by the fetch task
static ScreenData shownData;    // read only by loop()
// Set by the fetch task when fetchedData is complete; cleared by loop() after copying it.
// The fetch task does not touch fetchedData again until it is cleared.
static std::atomic<bool> fetchedDataReady(false);
int upperGameIndex = 0;

// Team logo support: downloads ESPN/NHL PNG logos, scales them to 20x16 and caches the
// current away/home pair. Not drawn on the single 64x32 panel yet; kept for the 2x2 matrix.
static const int TEAM_LOGO_W = 20;
static const int TEAM_LOGO_H = 16;
static PNG teamLogoPng;
static uint16_t teamLogoLineBuffer[512];
static int teamLogoSourceWidth = 0;
static int teamLogoSourceHeight = 0;
static bool teamLogoDecodeOk = false;
static char cachedAwayLogoUrl[180] = "";
static char cachedHomeLogoUrl[180] = "";
static uint16_t cachedAwayLogo[TEAM_LOGO_W * TEAM_LOGO_H] = {};
static uint16_t cachedHomeLogo[TEAM_LOGO_W * TEAM_LOGO_H] = {};
static bool cachedAwayLogoLoaded = false;
static bool cachedHomeLogoLoaded = false;


const unsigned long DATA_FETCH_INTERVAL_MS = 60000;
const unsigned long SCREEN_ROTATE_INTERVAL_MS = 10000;
// The two weather pages show at boot, then once every 15 minutes between sports screens.
const unsigned long WEATHER_PAGES_INTERVAL_MS = 900000UL;

enum DisplayPage { PAGE_CURRENT_WEATHER, PAGE_FORECAST, PAGE_SPORTS };
DisplayPage displayPage = PAGE_CURRENT_WEATHER;
unsigned long lastPageChangeMs = 0;
unsigned long lastWeatherPagesMs = 0;  // when the weather pages last started
int sportsTickerPixelWidth = 0;
int sportsTickerX = PANEL_RES_X;
float tickerSubpixel = 0.0f;
unsigned long lastTickerMotionMs = 0;
const float TICKER_SPEED_PIXELS_PER_SECOND = 28.0f;
static FinalGameRecord finalGameRecords[MAX_UPPER_GAMES] = {};
static int finalGameRecordCount = 0;
static double suncorPrice = 0.0;
static double mtyPrice = 0.0;
static bool suncorPriceValid = false;
static bool mtyPriceValid = false;
static unsigned long lastStockFetchMs = 0;
static const unsigned long STOCK_FETCH_INTERVAL_MS = 900000UL;
static const time_t FINAL_SCREEN_DURATION_SECONDS = 300;  // 5 minutes on a full screen, then the ticker
// Final scores leave the ticker at the next 9:00 AM local time after the game ends:
// an evening game clears the next morning, a game ending after midnight clears that morning.
static const int FINAL_TICKER_CLEAR_HOUR = 9;

static time_t nextTickerClearTime(time_t finalSeenAt) {
    struct tm localTm;
    localtime_r(&finalSeenAt, &localTm);
    localTm.tm_hour = FINAL_TICKER_CLEAR_HOUR;
    localTm.tm_min = 0;
    localTm.tm_sec = 0;
    time_t clearAt = mktime(&localTm);
    if (clearAt <= finalSeenAt) {
        localTm.tm_mday += 1;  // mktime normalizes month and year rollover
        clearAt = mktime(&localTm);
    }
    return clearAt;
}

// Alberta stopped changing clocks in 2026 and stays on UTC-6 all year.
// POSIX TZ strings use the opposite sign, so UTC-6 is written as 6.
static const char* CALGARY_TZ = "<-06>6";

// Converts an ISO-8601 UTC time ("YYYY-MM-DDTHH:MM...") to Calgary local time.
static bool isoUtcToLocal(const char* isoUtc, struct tm& localTm) {
    if (!isoUtc || strlen(isoUtc) < 16) return false;
    int y = atoi(isoUtc), m = atoi(isoUtc + 5), d = atoi(isoUtc + 8);
    int hr = atoi(isoUtc + 11), mn = atoi(isoUtc + 14);
    if (y < 1970 || m < 1 || m > 12 || d < 1 || d > 31) return false;
    // Days since 1970-01-01 (civil-from-days inverse, valid for any Gregorian date).
    y -= m <= 2;
    long era = y / 400;
    long yearOfEra = y - era * 400;
    long dayOfYear = (153L * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    long dayOfEra = yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;
    time_t utc = (time_t)(era * 146097L + dayOfEra - 719468L) * 86400 + hr * 3600 + mn * 60;
    return localtime_r(&utc, &localTm) != nullptr;
}

static void formatTime12(const struct tm& t, char* outBuf, size_t outLen) {
    int hour12 = t.tm_hour % 12;
    if (hour12 == 0) hour12 = 12;
    snprintf(outBuf, outLen, "%d:%02d%c", hour12, t.tm_min, t.tm_hour >= 12 ? 'P' : 'A');
}

void formatLocalStartFromIsoUtc(const char* isoUtc, char* outBuf, size_t outLen) {
    struct tm localTm;
    if (isoUtcToLocal(isoUtc, localTm)) formatTime12(localTm, outBuf, outLen);
    else strlcpy(outBuf, "TBD", outLen);
}

void formatCalgaryCurrentTime(char* outBuf, size_t outLen) {
    time_t now = time(nullptr);
    struct tm localTm;
    if (now < 1700000000 || !localtime_r(&now, &localTm)) { strlcpy(outBuf, "--:--", outLen); return; }
    formatTime12(localTm, outBuf, outLen);
}

void formatLocalDayFromIsoUtc(const char* isoUtc, char* outBuf, size_t outLen) {
    static const char* days[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
    struct tm localTm;
    if (isoUtcToLocal(isoUtc, localTm)) strlcpy(outBuf, days[localTm.tm_wday], outLen);
    else strlcpy(outBuf, "DAY", outLen);
}

static bool containsIgnoreCase(const char* text, const char* word) {
    if (!text || !word || !word[0]) return false;
    for (const char* start = text; *start; ++start) {
        const char* a = start;
        const char* b = word;
        while (*a && *b && toupper((unsigned char)*a) == toupper((unsigned char)*b)) { ++a; ++b; }
        if (!*b) return true;
    }
    return false;
}

struct TeamVisualStyle {
    const char* abbr;
    uint8_t r1, g1, b1; // Primary color (crest fill & abbreviation pill)
    uint8_t r2, g2, b2; // Secondary/accent color (crest glyph & abbreviation text)
};

static const TeamVisualStyle NHL_STYLES[] = {
    {"ANA", 245,  70,   0,  15,  15,  15}, {"BOS", 255, 195,  20,  20,  20,  20},
    {"BUF",   0,  80, 220, 255, 200,  30}, {"CGY", 235,  20,  55, 255, 190,  25},
    {"CAR", 230,  20,  40, 255, 255, 255}, {"CHI", 215,  15,  20, 255, 255, 255},
    {"COL", 165,  35,  75,  60, 165, 235}, {"CBJ",   0,  65, 165, 240,  45,  65},
    {"DAL",   0, 155,  95, 235, 240, 235}, {"DET", 230,  20,  40, 255, 255, 255},
    {"EDM",  15,  75, 195, 255,  90,   0}, {"FLA", 225,  20,  50, 225, 185, 100},
    {"LAK", 180, 188, 192,  20,  20,  20}, {"MIN",  25, 125,  80, 235, 190,  35},
    {"MTL", 205,  30,  50,  65, 125, 235}, {"NSH", 255, 200,  25,  15,  65, 155},
    {"NJD", 230,  20,  40, 255, 255, 255}, {"NYI",   0, 115, 215, 255, 135,  45},
    {"NYR",   0,  85, 225, 240,  35,  55}, {"OTT", 215,  15,  35, 255, 255, 255},
    {"PHI", 255,  80,   0, 255, 255, 255}, {"PIT", 255, 195,  20,  20,  20,  20},
    {"SJS",   0, 155, 165, 255, 135,   0}, {"SEA",   0, 110, 145, 155, 235, 235},
    {"STL",   0,  75, 215, 255, 195,  20}, {"TBL",   0,  85, 220, 255, 255, 255},
    {"TOR",   0,  75, 210, 255, 255, 255}, {"UTA", 125, 195, 250,  20,  20,  20},
    {"VAN",   0, 175,  80,  55, 125, 225}, {"VGK", 210, 170, 100,  35,  40,  45},
    {"WSH", 225,  20,  50,  55, 115, 225}, {"WPG",  15,  70, 155, 225,  45,  70}
};

static const TeamVisualStyle NFL_STYLES[] = {
    {"ARI", 185,  40,  75, 255, 195,  20}, {"ATL", 205,  30,  55, 255, 255, 255},
    {"BAL",  75,  45, 195, 235, 185,  25}, {"BUF",   0,  80, 225, 235,  35,  65},
    {"CAR",   0, 165, 240,  20,  20,  20}, {"CHI",  15,  55, 160, 255, 165,  30},
    {"CIN", 255,  85,  15,  20,  20,  20}, {"CLE", 255,  70,   0,  85,  50,  10},
    {"DAL",   0,  85, 215, 230, 238, 242}, {"DEN", 255,  85,  15,  15,  75, 165},
    {"DET",   0, 150, 230, 225, 232, 238}, {"GB",    0, 210,  70, 255, 195,  25},
    {"HOU",  15,  85, 135, 230,  35,  60}, {"IND",   0,  75, 165, 255, 255, 255},
    {"JAX",   0, 145, 165, 235, 180,  45}, {"KC",  240,  25,  55, 255, 195,  25},
    {"LV",  175, 182, 186,  20,  20,  20}, {"LAC",   0, 155, 235, 255, 205,  15},
    {"LAR",   0,  85, 215, 255, 220,   0}, {"MIA",   0, 175, 185, 255,  85,   0},
    {"MIN", 115,  55, 195, 255, 210,  45}, {"NE",    0,  75, 155, 235,  35,  65},
    {"NO",  215, 185, 125,  20,  20,  20}, {"NYG",   0,  80, 195, 235,  35,  60},
    {"NYJ",  25, 130,  95, 255, 255, 255}, {"PHI",   0, 120, 130, 215, 222, 225},
    {"PIT", 255, 195,  20,  20,  20,  20}, {"SF",  215,  15,  20, 225, 195, 115},
    {"SEA",   0,  85, 155, 135, 225,  45}, {"TB",  235,  20,  20, 255, 135,   0},
    {"TEN",  85, 165, 240,  25,  75, 145}, {"WAS", 135,  25,  30, 255, 195,  20}
};

static const TeamVisualStyle NBA_STYLES[] = {
    {"ATL", 200,  20,  50, 255, 255, 255}, {"BOS",   0, 125,  70, 255, 255, 255},
    {"BKN", 235, 235, 235,  15,  15,  20}, {"CHA",   0, 120, 140, 160, 110, 190},
    {"CHI", 200,  15,  45, 255, 255, 255}, {"CLE", 120,  20,  35, 255, 190,  25},
    {"DAL",   0,  75, 155, 190, 205, 220}, {"DEN",  20,  55, 125, 255, 180,  20},
    {"DET", 200,  20,  45,  25,  95, 175}, {"GSW",   0,  80, 180, 255, 195,  20},
    {"HOU", 190,  25,  45,  20,  20,  20}, {"IND",   0,  55, 125, 255, 190,  25},
    {"LAC",   0, 100, 175, 210,  35,  55}, {"LAL",  85,  37, 130, 255, 190,   0},
    {"MEM",  75, 115, 165, 220, 225, 230}, {"MIA", 150,  20,  45, 255, 255, 255},
    {"MIL",   0, 100,  65, 240, 235, 220}, {"MIN",   0,  90, 155,  20,  40, 100},
    {"NOP",   0,  40, 100, 190, 160,  75}, {"NYK",  20,  80, 170, 255, 120,  20},
    {"OKC",   0,  95, 170, 255, 130,  20}, {"ORL",   0, 100, 180, 210, 215, 225},
    {"PHI",   0,  75, 155, 210,  30,  50}, {"PHX",  80,  35, 130, 255, 120,  20},
    {"POR", 200,  20,  45,  20,  20,  20}, {"SAC",  90,  55, 140, 205, 205, 210},
    {"SAS",  65,  70,  75, 220, 220, 220}, {"TOR", 190,  20,  45,  20,  20,  20},
    {"UTA",  20,  45,  85, 245, 190,  35}, {"WSH", 200,  25,  45,  20,  50, 100}
};

static const TeamVisualStyle MLB_STYLES[] = {
    {"ARI", 155,  20,  50, 220, 190, 145}, {"ATH",  25, 115,  65, 255, 190,  20},
    {"ATL", 175,  20,  45,  20,  45, 100}, {"BAL", 230,  75,  15,  20,  20,  20},
    {"BOS", 190,  15,  45,  20,  40, 100}, {"CHC",   0,  75, 155, 210,  30,  50},
    {"CWS",  25,  25,  30, 200,  20,  40}, {"CIN", 195,  20,  45,  20,  20,  20},
    {"CLE", 195,  20,  45,  20,  40, 100}, {"COL",  70,  50, 100, 210, 210, 215},
    {"DET",  15,  55, 125, 230,  40,  50}, {"HOU", 230,  75,  15,  20,  45, 100},
    {"KC",    0,  75, 165, 200, 210, 220}, {"LAA", 190,  25,  45,  20,  40, 100},
    {"LAD",   0,  75, 180, 255, 255, 255}, {"MIA",   0, 105, 145, 230,  50,  80},
    {"MIL",   0,  55, 110, 245, 185,  30}, {"MIN",   0,  70,  45, 200,  25,  45},
    {"NYM",   0,  85, 160, 245, 100,  25}, {"NYY",  20,  35,  80, 255, 255, 255},
    {"OAK",  25, 115,  65, 255, 190,  20}, {"PHI", 190,  20,  45,  20,  20,  20},
    {"PIT",  25,  25,  30, 245, 185,  25}, {"SD",  110,  70,  40, 220, 190, 135},
    {"SF",  230,  80,  15,  20,  20,  20}, {"SEA",   0,  95,  85,  20,  45, 100},
    {"STL", 190,  20,  45,  20,  50, 100}, {"TB",   20,  45,  95,  20, 145, 190},
    {"TEX",  15,  70, 145, 200,  30,  45}, {"TOR",   0,  75, 180, 255, 255, 255},
    {"WSH", 190,  20,  45,  20,  50, 100}
};

TeamVisualStyle getTeamVisualStyle(UpperSportType sport, const char* abbr) {
    if (sport == SPORT_UPPER_NHL) {
        for (size_t i = 0; i < sizeof(NHL_STYLES) / sizeof(NHL_STYLES[0]); i++) {
            if (strcmp(abbr, NHL_STYLES[i].abbr) == 0) return NHL_STYLES[i];
        }
    } else if (sport == SPORT_UPPER_NFL) {
        for (size_t i = 0; i < sizeof(NFL_STYLES) / sizeof(NFL_STYLES[0]); i++) {
            if (strcmp(abbr, NFL_STYLES[i].abbr) == 0) return NFL_STYLES[i];
        }
    } else if (sport == SPORT_UPPER_NBA) {
        for (size_t i = 0; i < sizeof(NBA_STYLES) / sizeof(NBA_STYLES[0]); i++) {
            if (strcmp(abbr, NBA_STYLES[i].abbr) == 0) return NBA_STYLES[i];
        }
    } else if (sport == SPORT_UPPER_MLB) {
        for (size_t i = 0; i < sizeof(MLB_STYLES) / sizeof(MLB_STYLES[0]); i++) {
            if (strcmp(abbr, MLB_STYLES[i].abbr) == 0) return MLB_STYLES[i];
        }
    }
    return {abbr, 30, 110, 210, 255, 255, 255};
}

// 5x7 glyphs are reduced to two-letter pixel monograms for the 8x8 team marks.
const uint8_t PROGMEM glyph5x7_AZ[26][7] = {
    {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, // A
    {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}, // B
    {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, // C
    {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}, // D
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, // E
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}, // F
    {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}, // G
    {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}, // H
    {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, // I
    {0x07,0x02,0x02,0x02,0x02,0x12,0x0C}, // J
    {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, // K
    {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}, // L
    {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, // M
    {0x11,0x19,0x15,0x13,0x11,0x11,0x11}, // N
    {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, // O
    {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}, // P
    {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, // Q
    {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}, // R
    {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, // S
    {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}, // T
    {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, // U
    {0x11,0x11,0x11,0x11,0x11,0x0A,0x04}, // V
    {0x11,0x11,0x11,0x15,0x15,0x1B,0x11}, // W
    {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}, // X
    {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}, // Y
    {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}  // Z
};

void drawTeamCrest8x8(int x0, int y0, UpperSportType sport, const char* abbr) {
    TeamVisualStyle st = getTeamVisualStyle(sport, abbr);
    uint16_t bg = dma_display->color565(st.r1, st.g1, st.b1);
    uint16_t fg = dma_display->color565(st.r2, st.g2, st.b2);

    // Rounded-corner 8x8 crest tile in primary team color
    dma_display->fillRect(x0 + 1, y0, 6, 8, bg);
    dma_display->fillRect(x0, y0 + 1, 8, 6, bg);

    // Two-letter team monogram gives each colored crest a compact team mark.
    const char* mark = (abbr && abbr[0]) ? abbr : "TM";
    const int sourceRows[5] = {0, 1, 3, 5, 6};
    for (int letter = 0; letter < 2; letter++) {
        char ch = mark[letter] >= 'A' && mark[letter] <= 'Z' ? mark[letter] : mark[0];
        if (ch < 'A' || ch > 'Z') ch = 'T';
        int idx = ch - 'A';
        for (int row = 0; row < 5; row++) {
            uint8_t bits = pgm_read_byte(&glyph5x7_AZ[idx][sourceRows[row]]);
            for (int col = 0; col < 3; col++) {
                if (bits & (1 << (4 - col * 2))) dma_display->drawPixel(x0 + 1 + letter * 3 + col, y0 + 1 + row, fg);
            }
        }
    }
}

void drawFootballPossessionIcon(int x, int y) {
    uint16_t brown = dma_display->color565(185, 100, 35);
    uint16_t white = dma_display->color565(255, 255, 255);
    dma_display->drawPixel(x + 1, y, brown);
    dma_display->drawPixel(x, y + 1, brown);
    dma_display->drawPixel(x + 1, y + 1, white);
    dma_display->drawPixel(x + 2, y + 1, brown);
    dma_display->drawPixel(x + 1, y + 2, brown);
}

static int drawTeamLogoPng(PNGDRAW* line) {
    uint16_t* target = static_cast<uint16_t*>(line->pUser);
    if (!target || line->iWidth > 512 || teamLogoSourceWidth <= 0 || teamLogoSourceHeight <= 0) return 1;
    teamLogoPng.getLineAsRGB565(line, teamLogoLineBuffer, PNG_RGB565_LITTLE_ENDIAN, 0);
    int dy = (line->y * TEAM_LOGO_H) / teamLogoSourceHeight;
    if (dy >= TEAM_LOGO_H) dy = TEAM_LOGO_H - 1;
    for (int x = 0; x < TEAM_LOGO_W; x++) {
        int sx = (x * teamLogoSourceWidth) / TEAM_LOGO_W;
        if (sx >= line->iWidth) sx = line->iWidth - 1;
        target[dy * TEAM_LOGO_W + x] = teamLogoLineBuffer[sx];
    }
    return 1;
}

static bool downloadTeamLogo(const char* url, uint16_t* pixels) {
    memset(pixels, 0, TEAM_LOGO_W * TEAM_LOGO_H * sizeof(uint16_t));
    if (!url || !url[0] || WiFi.status() != WL_CONNECTED) {
        Serial.printf("Team logo skipped: URL %s, WiFi %d\n", (url && url[0]) ? "present" : "missing", WiFi.status());
        return false;
    }
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.setTimeout(4000);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    if (!http.begin(client, url)) { Serial.println("Team logo HTTP begin failed"); return false; }
    http.addHeader("User-Agent", "ESP32S3");
    int code = http.GET();
    if (code != HTTP_CODE_OK) { Serial.printf("Team logo HTTP status %d\n", code); http.end(); return false; }
    String bytes = http.getString();
    http.end();
    if (bytes.length() < 32 || bytes.length() > 120000) { Serial.printf("Team logo size rejected: %u\n", (unsigned)bytes.length()); return false; }
    teamLogoSourceWidth = 0;
    teamLogoSourceHeight = 0;
    teamLogoDecodeOk = false;
    int rc = teamLogoPng.openRAM(reinterpret_cast<uint8_t*>(const_cast<char*>(bytes.c_str())), bytes.length(), drawTeamLogoPng);
    Serial.printf("Team logo PNG open=%d size=%u\n", rc, (unsigned)bytes.length());
    if (rc == PNG_SUCCESS) {
        teamLogoSourceWidth = teamLogoPng.getWidth();
        teamLogoSourceHeight = teamLogoPng.getHeight();
        Serial.printf("Team logo dimensions %dx%d\n", teamLogoSourceWidth, teamLogoSourceHeight);
        if (teamLogoSourceWidth > 0 && teamLogoSourceWidth <= 512 && teamLogoSourceHeight > 0 && teamLogoSourceHeight <= 512) {
            memset(pixels, 0, TEAM_LOGO_W * TEAM_LOGO_H * sizeof(uint16_t));
            int decodeStatus = teamLogoPng.decode(pixels, PNG_FAST_PALETTE);
            teamLogoDecodeOk = decodeStatus == PNG_SUCCESS;
            Serial.printf("Team logo decode status=%d success=%d\n", decodeStatus, teamLogoDecodeOk);
        }
        teamLogoPng.close();
    }
    return teamLogoDecodeOk;
}

static void makeTeamLogoUrl(UpperSportType sport, const char* abbreviation, char* out, size_t outSize);

static void prepareTeamLogoCache(const UpperGameItem& game) {
    char awayCanonicalUrl[180], homeCanonicalUrl[180];
    makeTeamLogoUrl(game.sport, game.awayAbbr, awayCanonicalUrl, sizeof(awayCanonicalUrl));
    makeTeamLogoUrl(game.sport, game.homeAbbr, homeCanonicalUrl, sizeof(homeCanonicalUrl));
    Serial.printf("%s logos for %s vs %s: %s | %s\n", leagueName(game.sport), game.awayAbbr, game.homeAbbr,
                  awayCanonicalUrl, homeCanonicalUrl);
    if (strcmp(cachedAwayLogoUrl, awayCanonicalUrl) != 0) {
        strlcpy(cachedAwayLogoUrl, awayCanonicalUrl, sizeof(cachedAwayLogoUrl));
        cachedAwayLogoLoaded = downloadTeamLogo(cachedAwayLogoUrl, cachedAwayLogo);
        if (!cachedAwayLogoLoaded && game.awayLogoUrl[0] && strcmp(game.awayLogoUrl, cachedAwayLogoUrl) != 0)
            cachedAwayLogoLoaded = downloadTeamLogo(game.awayLogoUrl, cachedAwayLogo);
    }
    if (strcmp(cachedHomeLogoUrl, homeCanonicalUrl) != 0) {
        strlcpy(cachedHomeLogoUrl, homeCanonicalUrl, sizeof(cachedHomeLogoUrl));
        cachedHomeLogoLoaded = downloadTeamLogo(cachedHomeLogoUrl, cachedHomeLogo);
        if (!cachedHomeLogoLoaded && game.homeLogoUrl[0] && strcmp(game.homeLogoUrl, cachedHomeLogoUrl) != 0)
            cachedHomeLogoLoaded = downloadTeamLogo(game.homeLogoUrl, cachedHomeLogo);
    }
}

static void drawCachedTeamLogo(int x, int y, const uint16_t* pixels) {
    for (int py = 0; py < TEAM_LOGO_H; py++) {
        for (int px = 0; px < TEAM_LOGO_W; px++) {
            uint16_t color = pixels[py * TEAM_LOGO_W + px];
            if (color) dma_display->drawPixel(x + px, y + py, color);
        }
    }
}

static void drawCachedTeamLogo8x8(int x, int y, const uint16_t* pixels) {
    for (int py = 0; py < 8; py++) {
        for (int px = 0; px < 8; px++) {
            uint16_t color = pixels[(py * TEAM_LOGO_H / 8) * TEAM_LOGO_W + (px * TEAM_LOGO_W / 8)];
            if (color) dma_display->drawPixel(x + px, y + py, color);
        }
    }
}

static void drawCachedTeamLogo7x7(int x, int y, const uint16_t* pixels) {
    for (int py = 0; py < 7; py++) {
        for (int px = 0; px < 7; px++) {
            uint16_t color = pixels[(py * TEAM_LOGO_H / 7) * TEAM_LOGO_W + (px * TEAM_LOGO_W / 7)];
            if (color) dma_display->drawPixel(x + px, y + py, color);
        }
    }
}

static bool cachedTeamLogoMatches(const UpperGameItem& game, bool away) {
    char url[180];
    makeTeamLogoUrl(game.sport, away ? game.awayAbbr : game.homeAbbr, url, sizeof(url));
    return away ? cachedAwayLogoLoaded && strcmp(cachedAwayLogoUrl, url) == 0
                : cachedHomeLogoLoaded && strcmp(cachedHomeLogoUrl, url) == 0;
}

static void drawGameTeamMark(int x, int y, const UpperGameItem& game, bool away) {
    if (cachedTeamLogoMatches(game, away)) drawCachedTeamLogo8x8(x, y, away ? cachedAwayLogo : cachedHomeLogo);
    else drawTeamCrest8x8(x, y, game.sport, away ? game.awayAbbr : game.homeAbbr);
}

static void makeTeamLogoUrl(UpperSportType sport, const char* abbreviation, char* out, size_t outSize) {
    const char* league = sport == SPORT_UPPER_NFL ? "nfl" :
                         sport == SPORT_UPPER_NHL ? "nhl" :
                         sport == SPORT_UPPER_NBA ? "nba" : "mlb";
    char slug[8] = {};
    strlcpy(slug, abbreviation ? abbreviation : "", sizeof(slug));
    for (char* p = slug; *p; ++p) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p + ('a' - 'A'));
    if (sport == SPORT_UPPER_NBA) {
        if (strcmp(slug, "gsw") == 0) strlcpy(slug, "gs", sizeof(slug));
        else if (strcmp(slug, "nop") == 0) strlcpy(slug, "no", sizeof(slug));
        else if (strcmp(slug, "nyk") == 0) strlcpy(slug, "ny", sizeof(slug));
        else if (strcmp(slug, "sas") == 0) strlcpy(slug, "sa", sizeof(slug));
        else if (strcmp(slug, "uta") == 0) strlcpy(slug, "utah", sizeof(slug));
        else if (strcmp(slug, "was") == 0) strlcpy(slug, "wsh", sizeof(slug));
    }
    snprintf(out, outSize, "https://a.espncdn.com/i/teamlogos/%s/500/%s.png", league, slug);
}

static const char* DEFAULT_USER_AGENT = "ESP32S3";
static const unsigned long HTTP_READ_TIMEOUT_MS = 8000;

// Reads the whole response body. Unlike HTTPClient::getString(), which busy-polls while
// waiting for data, this sleeps 1 ms between polls. The fetch task runs on core 0, and
// a busy loop there starves the idle task until the task watchdog resets the board.
static bool readBody(HTTPClient& http, String& body, const char* label) {
    int expected = http.getSize();  // -1 when the server sends no Content-Length
    if (expected > 0) body.reserve(expected);
    NetworkClient* stream = http.getStreamPtr();
    uint8_t buf[1024];
    unsigned long lastDataMs = millis();
    while (expected < 0 || (int)body.length() < expected) {
        int available = stream->available();
        if (available > 0) {
            int n = stream->read(buf, min(available, (int)sizeof(buf)));
            if (n > 0) {
                body.concat((const char*)buf, n);
                lastDataMs = millis();
            }
        } else if (!stream->connected()) {
            break;
        } else if (millis() - lastDataMs > HTTP_READ_TIMEOUT_MS) {
            Serial.printf("%s read timeout after %u bytes\n", label, (unsigned)body.length());
            return false;
        } else {
            delay(1);
        }
    }
    return expected < 0 || (int)body.length() == expected;
}

// GETs a URL and returns the whole response body.
static bool fetchText(const String& url, String& body, const char* label,
                      const char* userAgent = DEFAULT_USER_AGENT) {
    if (WiFi.status() != WL_CONNECTED) return false;
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    http.useHTTP10(true);  // no chunked transfer encoding, so the body can be read as-is
    if (!http.begin(client, url)) {
        Serial.printf("%s http.begin() failed\n", label);
        return false;
    }
    http.addHeader("User-Agent", userAgent);
    http.addHeader("Accept-Encoding", "identity");
    int code = http.GET();
    if (code != HTTP_CODE_OK) {
        Serial.printf("%s HTTP code: %d\n", label, code);
        http.end();
        return false;
    }
    bool complete = readBody(http, body, label);
    http.end();
    return complete;
}

// GETs a URL and parses the JSON body. When a filter is given, only those fields are kept.
static bool fetchJson(const String& url, JsonDocument& doc, const JsonDocument* filter,
                      const char* label, const char* userAgent = DEFAULT_USER_AGENT) {
    String payload;
    if (!fetchText(url, payload, label, userAgent)) return false;
    DeserializationError err = filter
        ? deserializeJson(doc, payload, DeserializationOption::Filter(filter->as<JsonVariantConst>()),
                          DeserializationOption::NestingLimit(25))
        : deserializeJson(doc, payload, DeserializationOption::NestingLimit(25));
    if (err) {
        Serial.printf("%s JSON error: %s\n", label, err.c_str());
        return false;
    }
    return true;
}

// The panel's built-in font only has ASCII, so curly quotes, dashes and accented letters
// in feed text are replaced with their plain equivalents.
static const char* asciiForCodepoint(uint32_t cp) {
    static char single[2] = "";
    switch (cp) {
        case 0x2018: case 0x2019: case 0x201A: case 0x201B: case 0x2032: return "'";
        case 0x201C: case 0x201D: case 0x201E: case 0x2033:              return "\"";
        case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2212: return "-";
        case 0x2026: return "...";
        case 0x00A0: case 0x2009: case 0x202F: return " ";
        case 0x00B0: return " ";  // degree sign
    }
    if (cp >= 0xC0 && cp <= 0xFF) {  // Latin-1 accented letters -> base letter
        static const char base[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
        single[0] = base[cp - 0xC0];
        return single;
    }
    return "";
}

// Converts UTF-8 text with HTML entities into plain ASCII for the ticker.
static void toTickerText(const char* in, char* out, size_t outSize) {
    static const struct { const char* name; const char* text; } entities[] = {
        {"&amp;", "&"}, {"&quot;", "\""}, {"&apos;", "'"},
        {"&lt;", "<"}, {"&gt;", ">"}, {"&nbsp;", " "}};
    size_t o = 0;
    auto put = [&](const char* s) { while (*s && o + 1 < outSize) out[o++] = *s++; };
    const unsigned char* p = reinterpret_cast<const unsigned char*>(in);
    while (*p && o + 1 < outSize) {
        if (*p == '&' && p[1] == '#') {  // numeric entity: &#8216; or &#x2018;
            const char* s = reinterpret_cast<const char*>(p) + 2;
            bool hex = (*s == 'x' || *s == 'X');
            char* endPtr = nullptr;
            unsigned long cp = strtoul(hex ? s + 1 : s, &endPtr, hex ? 16 : 10);
            if (endPtr && *endPtr == ';' && endPtr != (hex ? s + 1 : s)) {
                if (cp < 0x80) { if (cp >= 0x20) out[o++] = (char)cp; }
                else put(asciiForCodepoint(cp));
                p = reinterpret_cast<const unsigned char*>(endPtr + 1);
            } else {
                out[o++] = (char)*p++;
            }
        } else if (*p == '&') {
            bool matched = false;
            for (const auto& e : entities) {
                size_t n = strlen(e.name);
                if (strncmp(reinterpret_cast<const char*>(p), e.name, n) == 0) {
                    put(e.text);
                    p += n;
                    matched = true;
                    break;
                }
            }
            if (!matched) out[o++] = (char)*p++;
        } else if (*p < 0x80) {
            out[o++] = (*p == '\n' || *p == '\r' || *p == '\t') ? ' ' : (char)*p;
            p++;
        } else {
            uint32_t cp;
            int extra;
            if ((*p & 0xE0) == 0xC0)      { cp = *p & 0x1F; extra = 1; }
            else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; extra = 2; }
            else if ((*p & 0xF8) == 0xF0) { cp = *p & 0x07; extra = 3; }
            else { p++; continue; }  // stray continuation byte
            p++;
            for (int i = 0; i < extra && (*p & 0xC0) == 0x80; i++) cp = (cp << 6) | (*p++ & 0x3F);
            put(asciiForCodepoint(cp));
        }
    }
    out[o] = '\0';
}

// News headlines for the ticker, from an RSS feed: Google News top stories for Canada.
// (CBC's own feeds time out from the ESP32.) For local news, Global News Calgary is an
// alternative (not yet tested on the board):
// https://globalnews.ca/calgary/feed/
static const char* NEWS_FEED_URL = "https://news.google.com/rss?hl=en-CA&gl=CA&ceid=CA:en";
static const unsigned long NEWS_INTERVAL_MS = 900000UL;  // 15 minutes
static const int MAX_HEADLINES = 5;
static char headlines[MAX_HEADLINES][160];
static int headlineCount = 0;
static unsigned long lastNewsFetchMs = 0;
static bool newsFetchedOnce = false;

static void fetchHeadlines() {
    if (newsFetchedOnce && millis() - lastNewsFetchMs < NEWS_INTERVAL_MS) return;
    lastNewsFetchMs = millis();
    String body;
    if (!fetchText(NEWS_FEED_URL, body, "News")) return;

    // Each story is an <item> whose <title> is usually wrapped in CDATA.
    int count = 0;
    int pos = 0;
    while (count < MAX_HEADLINES) {
        int item = body.indexOf("<item>", pos);
        if (item < 0) break;
        int start = body.indexOf("<title>", item);
        int end = start < 0 ? -1 : body.indexOf("</title>", start);
        if (end < 0) break;
        String title = body.substring(start + 7, end);
        title.trim();
        if (title.startsWith("<![CDATA[")) {
            title.remove(0, 9);
            if (title.endsWith("]]>")) title.remove(title.length() - 3);
        }
        toTickerText(title.c_str(), headlines[count], sizeof(headlines[count]));
        if (headlines[count][0]) count++;
        pos = end;
    }
    if (count > 0) {
        headlineCount = count;
        newsFetchedOnce = true;
    }
    Serial.printf("News: %d headlines\n", count);
}

// Appends ?dates=YYYYMMDD (or &dates=...) for today's local date.
static bool appendTodayDateParam(String& url) {
    struct tm localNow;
    if (!getLocalTime(&localNow, 10)) return false;
    char param[20];
    snprintf(param, sizeof(param), "%cdates=%04d%02d%02d", url.indexOf('?') >= 0 ? '&' : '?',
             localNow.tm_year + 1900, localNow.tm_mon + 1, localNow.tm_mday);
    url += param;
    return true;
}

static void fetchNhlGames() {
    JsonDocument filter;
    filter["games"][0]["gameState"] = true;
    filter["games"][0]["id"] = true;
    filter["games"][0]["period"] = true;
    filter["games"][0]["periodDescriptor"]["periodType"] = true;
    filter["games"][0]["clock"]["timeRemaining"] = true;
    filter["games"][0]["clock"]["inIntermission"] = true;
    filter["games"][0]["startTimeUTC"] = true;
    filter["games"][0]["awayTeam"]["abbrev"] = true;
    filter["games"][0]["awayTeam"]["logo"] = true;
    filter["games"][0]["awayTeam"]["score"] = true;
    filter["games"][0]["awayTeam"]["sog"] = true;
    filter["games"][0]["homeTeam"]["abbrev"] = true;
    filter["games"][0]["homeTeam"]["logo"] = true;
    filter["games"][0]["homeTeam"]["score"] = true;
    filter["games"][0]["homeTeam"]["sog"] = true;

    // Ask for Calgary's date explicitly: score/now rolls to the next day on the NHL's
    // schedule, not at local midnight.
    String url = "https://api-web.nhle.com/v1/score/now";
    struct tm localNow;
    if (getLocalTime(&localNow, 10)) {
        char dated[48];
        strftime(dated, sizeof(dated), "https://api-web.nhle.com/v1/score/%Y-%m-%d", &localNow);
        url = dated;
    } else {
        Serial.println("NHL date unavailable; using score/now");
    }

    JsonDocument doc;
    if (!fetchJson(url, doc, &filter, "NHL")) return;

    int countBefore = fetchedData.upperGameCount;
    for (JsonObject g : doc["games"].as<JsonArray>()) {
        if (fetchedData.upperGameCount >= MAX_UPPER_GAMES) break;
        const char* st = g["gameState"] | "";
        bool live = strcmp(st, "LIVE") == 0 || strcmp(st, "CRIT") == 0;
        bool pre = strcmp(st, "FUT") == 0 || strcmp(st, "PRE") == 0;
        bool final = strcmp(st, "OFF") == 0 || strcmp(st, "FINAL") == 0;
        if (!live && !pre && !final) continue;

        UpperGameItem item = {};
        item.sport = SPORT_UPPER_NHL;
        item.isLive = live;
        item.isFinal = final;
        snprintf(item.gameId, sizeof(item.gameId), "%u", (unsigned)(g["id"] | 0));
        strlcpy(item.awayAbbr, g["awayTeam"]["abbrev"] | "AWY", sizeof(item.awayAbbr));
        strlcpy(item.homeAbbr, g["homeTeam"]["abbrev"] | "HME", sizeof(item.homeAbbr));
        strlcpy(item.awayLogoUrl, g["awayTeam"]["logo"] | "", sizeof(item.awayLogoUrl));
        strlcpy(item.homeLogoUrl, g["homeTeam"]["logo"] | "", sizeof(item.homeLogoUrl));
        item.awayScore = g["awayTeam"]["score"] | 0;
        item.homeScore = g["homeTeam"]["score"] | 0;

        int period = g["period"] | 1;
        const char* periodType = g["periodDescriptor"]["periodType"] | "";
        if (final) {
            bool overtime = period >= 4 || strcmp(periodType, "SO") == 0;
            strlcpy(item.periodStr, overtime ? "OT" : "FINAL", sizeof(item.periodStr));
            strlcpy(item.clockOrStartStr, "FINAL", sizeof(item.clockOrStartStr));
            strlcpy(item.detailStr, "NHL FINAL", sizeof(item.detailStr));
        } else if (live) {
            if (strcmp(periodType, "SO") == 0 || period >= 5) strlcpy(item.periodStr, "SO", sizeof(item.periodStr));
            else if (period == 4) strlcpy(item.periodStr, "OT", sizeof(item.periodStr));
            else snprintf(item.periodStr, sizeof(item.periodStr), "P%d", period);

            if (g["clock"]["inIntermission"] | false) {
                // During a break the feed's period is the one that just ended:
                // period 1 -> "1ST INT", 2 -> "2ND INT", 3 -> "3RD INT", 4 -> "OT INT",
                // 5+ (playoff overtimes) -> "2OT INT", "3OT INT", ...
                if (period <= 3) {
                    static const char* ordinals[] = {"1ST", "2ND", "3RD"};
                    snprintf(item.clockOrStartStr, sizeof(item.clockOrStartStr), "%s INT",
                             ordinals[max(period, 1) - 1]);
                } else if (period == 4) {
                    strlcpy(item.clockOrStartStr, "OT INT", sizeof(item.clockOrStartStr));
                } else {
                    snprintf(item.clockOrStartStr, sizeof(item.clockOrStartStr), "%dOT INT", period - 3);
                }
                Serial.printf("NHL %s@%s intermission: period=%d -> %s\n", item.awayAbbr, item.homeAbbr,
                              period, item.clockOrStartStr);
            } else
                strlcpy(item.clockOrStartStr, g["clock"]["timeRemaining"] | "00:00", sizeof(item.clockOrStartStr));
            snprintf(item.detailStr, sizeof(item.detailStr), "SOG %d-%d",
                     (int)(g["awayTeam"]["sog"] | 0), (int)(g["homeTeam"]["sog"] | 0));
        } else {
            strlcpy(item.periodStr, "PRE", sizeof(item.periodStr));
            formatLocalStartFromIsoUtc(g["startTimeUTC"] | "", item.clockOrStartStr, sizeof(item.clockOrStartStr));
            strlcpy(item.detailStr, "NHL PREGAME", sizeof(item.detailStr));
        }
        fetchedData.upperGames[fetchedData.upperGameCount++] = item;
    }
    Serial.printf("NHL games added: %d\n", fetchedData.upperGameCount - countBefore);
}

// Parses one ESPN scoreboard (NFL, NBA or MLB) for today's local date into fetchedData.upperGames.
static void fetchEspnLeague(UpperSportType sport, const char* sportPath) {
    if (fetchedData.upperGameCount >= MAX_UPPER_GAMES) return;
    const char* league = leagueName(sport);
    String url = String("https://site.api.espn.com/apis/site/v2/sports/") + sportPath + "/scoreboard";
    if (!appendTodayDateParam(url))
        Serial.printf("%s date unavailable; scoreboard may include other days\n", league);

    JsonDocument filter;
    filter["events"][0]["date"] = true;
    filter["events"][0]["id"] = true;
    filter["events"][0]["status"]["type"]["state"] = true;
    filter["events"][0]["status"]["type"]["shortDetail"] = true;
    filter["events"][0]["status"]["type"]["detail"] = true;
    filter["events"][0]["status"]["period"] = true;
    filter["events"][0]["status"]["displayClock"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["homeAway"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["score"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["team"]["id"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["team"]["abbreviation"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["team"]["logo"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["team"]["logos"][0]["href"] = true;
    filter["events"][0]["competitions"][0]["situation"]["possession"] = true;
    filter["events"][0]["competitions"][0]["situation"]["downDistanceText"] = true;
    filter["events"][0]["competitions"][0]["situation"]["down"] = true;
    filter["events"][0]["competitions"][0]["situation"]["yardsToGo"] = true;
    filter["events"][0]["competitions"][0]["situation"]["outs"] = true;
    filter["events"][0]["competitions"][0]["situation"]["onFirst"] = true;
    filter["events"][0]["competitions"][0]["situation"]["onSecond"] = true;
    filter["events"][0]["competitions"][0]["situation"]["onThird"] = true;

    JsonDocument doc;
    if (!fetchJson(url, doc, &filter, league)) return;

    int countBefore = fetchedData.upperGameCount;
    for (JsonObject ev : doc["events"].as<JsonArray>()) {
        if (fetchedData.upperGameCount >= MAX_UPPER_GAMES) break;
        const char* st = ev["status"]["type"]["state"] | "";
        bool live = strcmp(st, "in") == 0;
        bool pre = strcmp(st, "pre") == 0;
        bool final = strcmp(st, "post") == 0;
        if (!live && !pre && !final) continue;

        JsonObject comp = ev["competitions"][0];
        if (comp.isNull()) continue;
        JsonObject sit = comp["situation"];
        const char* possessionTeamId = sit["possession"] | "";

        UpperGameItem item = {};
        item.sport = sport;
        item.isLive = live;
        item.isFinal = final;
        strlcpy(item.gameId, ev["id"] | "", sizeof(item.gameId));
        strlcpy(item.awayAbbr, "AWY", sizeof(item.awayAbbr));
        strlcpy(item.homeAbbr, "HME", sizeof(item.homeAbbr));

        JsonArray competitors = comp["competitors"];
        for (JsonObject c : competitors) {
            const char* side = c["homeAway"] | "";
            bool away = strcmp(side, "away") == 0;
            if (!away && strcmp(side, "home") != 0) continue;
            const char* abbr = c["team"]["abbreviation"] | "";
            const char* logo = c["team"]["logo"] | "";
            if (!logo[0]) logo = c["team"]["logos"][0]["href"] | "";
            char fallbackLogoUrl[180];
            if (!logo[0]) {
                makeTeamLogoUrl(sport, abbr, fallbackLogoUrl, sizeof(fallbackLogoUrl));
                logo = fallbackLogoUrl;
            }
            const char* teamId = c["team"]["id"] | "";
            bool hasBall = live && possessionTeamId[0] && strcmp(possessionTeamId, teamId) == 0;
            int score = atoi(c["score"] | "0");

            if (abbr[0]) strlcpy(away ? item.awayAbbr : item.homeAbbr, abbr, sizeof(item.awayAbbr));
            strlcpy(away ? item.awayLogoUrl : item.homeLogoUrl, logo, sizeof(item.awayLogoUrl));
            (away ? item.awayScore : item.homeScore) = score;
            (away ? item.awayPossession : item.homePossession) = hasBall;
        }

        int period = ev["status"]["period"] | (final ? 4 : 1);
        const char* statusShort = ev["status"]["type"]["shortDetail"] | "";
        const char* statusDetail = ev["status"]["type"]["detail"] | "";
        if (final) {
            bool overtime = sport != SPORT_UPPER_MLB && period > 4;
            strlcpy(item.periodStr, overtime ? "OT" : "FINAL", sizeof(item.periodStr));
            strlcpy(item.clockOrStartStr, "FINAL", sizeof(item.clockOrStartStr));
            snprintf(item.detailStr, sizeof(item.detailStr), "%s FINAL", league);
        } else if (live && sport == SPORT_UPPER_MLB) {
            snprintf(item.periodStr, sizeof(item.periodStr), "I%d", period);
            const char* inningText = statusShort[0] ? statusShort : (statusDetail[0] ? statusDetail : "LIVE");
            strlcpy(item.clockOrStartStr, inningText, sizeof(item.clockOrStartStr));
            item.topInning = strncmp(inningText, "Top", 3) == 0;
            item.outs = sit["outs"] | 0;
            if (!sit["onFirst"].isNull()) item.occupiedBases |= 0x01;
            if (!sit["onSecond"].isNull()) item.occupiedBases |= 0x02;
            if (!sit["onThird"].isNull()) item.occupiedBases |= 0x04;
            strlcpy(item.detailStr, "MLB LIVE", sizeof(item.detailStr));
        } else if (live) {
            if (period > 4) strlcpy(item.periodStr, "OT", sizeof(item.periodStr));
            else snprintf(item.periodStr, sizeof(item.periodStr), "Q%d", period);
            if (containsIgnoreCase(statusShort, "half") || containsIgnoreCase(statusDetail, "half"))
                strlcpy(item.clockOrStartStr, "HALF", sizeof(item.clockOrStartStr));
            else
                strlcpy(item.clockOrStartStr, ev["status"]["displayClock"] | "0:00", sizeof(item.clockOrStartStr));

            int down = sit["down"] | 0;
            int yardsToGo = sit["yardsToGo"] | -1;
            if (sport != SPORT_UPPER_NFL) {
                snprintf(item.detailStr, sizeof(item.detailStr), "%s LIVE", league);
            } else if (down > 0 && yardsToGo >= 0) {
                const char* ordinal = down == 1 ? "ST" : down == 2 ? "ND" : down == 3 ? "RD" : "TH";
                snprintf(item.detailStr, sizeof(item.detailStr), "%d%s & %d", down, ordinal, yardsToGo);
            } else {
                char downDistance[24];
                strlcpy(downDistance, sit["downDistanceText"] | "NFL LIVE", sizeof(downDistance));
                char* fieldPosition = strstr(downDistance, " at ");
                if (!fieldPosition) fieldPosition = strstr(downDistance, " AT ");
                if (fieldPosition) *fieldPosition = '\0';
                strlcpy(item.detailStr, downDistance, sizeof(item.detailStr));
            }
        } else {
            const char* startIso = ev["date"] | "";
            strlcpy(item.periodStr, "PRE", sizeof(item.periodStr));
            formatLocalStartFromIsoUtc(startIso, item.clockOrStartStr, sizeof(item.clockOrStartStr));
            formatLocalDayFromIsoUtc(startIso, item.startDayStr, sizeof(item.startDayStr));
            snprintf(item.detailStr, sizeof(item.detailStr), "%s PREGAME", league);
        }
        fetchedData.upperGames[fetchedData.upperGameCount++] = item;
    }
    Serial.printf("%s games added: %d\n", league, fetchedData.upperGameCount - countBefore);
}

static void fetchF1Leaderboard() {
    String url = "https://site.api.espn.com/apis/site/v2/sports/racing/f1/scoreboard";
    appendTodayDateParam(url);

    JsonDocument filter;
    filter["events"][0]["name"] = true;
    filter["events"][0]["status"]["type"]["state"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["athlete"]["displayName"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["team"]["displayName"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["score"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["status"]["position"]["displayName"] = true;

    JsonDocument doc;
    if (!fetchJson(url, doc, &filter, "F1")) return;

    JsonArray events = doc["events"].as<JsonArray>();
    fetchedData.f1RowCount = 0;
    if (events.size() == 0) return;
    JsonObject selectedEvent = events[0];
    for (JsonObject event : events) {
        if (strcmp(event["status"]["type"]["state"] | "", "in") == 0) { selectedEvent = event; break; }
    }
    JsonArray competitors = selectedEvent["competitions"][0]["competitors"];
    for (JsonObject c : competitors) {
        if (fetchedData.f1RowCount >= 3) break;
        const char* name = c["athlete"]["displayName"] | "";
        if (!name[0]) name = c["team"]["displayName"] | "DRIVER";
        const char* score = c["score"] | "-";
        const char* position = c["status"]["position"]["displayName"] | "";
        snprintf(fetchedData.f1Rows[fetchedData.f1RowCount], sizeof(fetchedData.f1Rows[fetchedData.f1RowCount]), "%s %.10s %s", position, name, score);
        fetchedData.f1RowCount++;
    }
    if (fetchedData.f1RowCount > 0 && fetchedData.upperGameCount < MAX_UPPER_GAMES) {
        UpperGameItem item = {};
        item.sport = SPORT_UPPER_F1;
        strlcpy(item.awayAbbr, "F1", sizeof(item.awayAbbr));
        strlcpy(item.homeAbbr, "RACE", sizeof(item.homeAbbr));
        fetchedData.upperGames[fetchedData.upperGameCount++] = item;
    }
}

// Rebuilds the sports rotation in display order: NHL, NFL, NBA, MLB, F1.
// If Wi-Fi is down the previous games are kept.
void fetchSportsGames() {
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("Sports fetch skipped: WiFi not connected");
        return;
    }
    fetchedData.upperGameCount = 0;
    fetchNhlGames();
    fetchEspnLeague(SPORT_UPPER_NFL, "football/nfl");
    fetchEspnLeague(SPORT_UPPER_NBA, "basketball/nba");
    fetchEspnLeague(SPORT_UPPER_MLB, "baseball/mlb");
    fetchF1Leaderboard();
    Serial.printf("Today's sports screens -> %d events\n", fetchedData.upperGameCount);
}

void drawCenteredText(const char* text, int y, uint16_t color) {
    int width = (int)strlen(text) * 6;
    dma_display->setTextColor(color);
    dma_display->setCursor(max(0, (PANEL_RES_X - width) / 2), y);
    dma_display->print(text);
}

void drawTeamGameScreen(const UpperGameItem& g) {
    uint16_t white = dma_display->color565(245, 245, 245);
    uint16_t gold = dma_display->color565(255, 210, 25);
    TeamVisualStyle awayStyle = getTeamVisualStyle(g.sport, g.awayAbbr);
    TeamVisualStyle homeStyle = getTeamVisualStyle(g.sport, g.homeAbbr);
    uint16_t awayColor = dma_display->color565(awayStyle.r1, awayStyle.g1, awayStyle.b1);
    uint16_t homeColor = dma_display->color565(homeStyle.r1, homeStyle.g1, homeStyle.b1);

    // Four 8-pixel text bands fit the 32-pixel panel: teams, score/time,
    // game action/state, and the scrolling league ticker.
    dma_display->setTextColor(awayColor);
    dma_display->setCursor(1, 0);
    dma_display->print(g.awayAbbr);
    dma_display->setTextColor(white);
    dma_display->setCursor(26, 0);
    dma_display->print("VS");
    dma_display->setTextColor(homeColor);
    dma_display->setCursor(46, 0);
    dma_display->print(g.homeAbbr);

    if (!g.isLive && !g.isFinal) {
        drawCenteredText(g.clockOrStartStr, 8, white);
        const char* eventText = g.sport == SPORT_UPPER_NFL ? "KICK OFF" :
                                g.sport == SPORT_UPPER_NHL ? "PUCK DROP" :
                                g.sport == SPORT_UPPER_NBA ? "TIP OFF" : "1ST PITCH";
        drawCenteredText(eventText, 16, white);
    } else {
        char scoreLine[16];
        snprintf(scoreLine, sizeof(scoreLine), "%d - %d", g.awayScore, g.homeScore);
        drawCenteredText(scoreLine, 8, gold);
        if (g.isLive && g.sport == SPORT_UPPER_NFL) {
            if (g.awayPossession) drawFootballPossessionIcon(4, 10);
            else if (g.homePossession) drawFootballPossessionIcon(57, 10);
        }
        if (g.isFinal) {
            drawCenteredText(strcmp(g.periodStr, "OT") == 0 ? "FINAL -OT" : "FINAL", 16, white);
        } else if (g.sport == SPORT_UPPER_MLB) {
            char inningLine[16];
            snprintf(inningLine, sizeof(inningLine), "%s %s", g.topInning ? "TOP" : "BOT",
                     g.periodStr[1] ? g.periodStr + 1 : "1");
            drawCenteredText(inningLine, 16, gold);
        } else {
            if (strcmp(g.clockOrStartStr, "HALF") == 0 || strstr(g.clockOrStartStr, "INT")) {
                drawCenteredText(g.clockOrStartStr, 16, gold);
            } else {
                char timerLine[20];
                snprintf(timerLine, sizeof(timerLine), "%s %s", g.periodStr, g.clockOrStartStr);
                drawCenteredText(timerLine, 16, gold);
            }
        }
    }
}

static bool hasSportsTicker(UpperSportType sport) {
    return sport == SPORT_UPPER_NFL || sport == SPORT_UPPER_NHL ||
           sport == SPORT_UPPER_NBA || sport == SPORT_UPPER_MLB;
}

static void makeFinalGameKey(const UpperGameItem& game, char* out, size_t outSize) {
    if (game.gameId[0]) strlcpy(out, game.gameId, outSize);
    else snprintf(out, outSize, "%d_%s_%s", (int)game.sport, game.awayAbbr, game.homeAbbr);
}

static FinalGameRecord* findFinalGameRecord(const UpperGameItem& game) {
    char key[24];
    makeFinalGameKey(game, key, sizeof(key));
    for (int i = 0; i < finalGameRecordCount; ++i) {
        if (finalGameRecords[i].sport == game.sport && strcmp(finalGameRecords[i].gameId, key) == 0)
            return &finalGameRecords[i];
    }
    return nullptr;
}

void updateFinalGameLifecycle() {
    const time_t now = time(nullptr);
    if (now < 1700000000) return;

    int writeIndex = 0;
    for (int i = 0; i < fetchedData.upperGameCount; ++i) {
        UpperGameItem game = fetchedData.upperGames[i];
        if (game.isFinal && hasSportsTicker(game.sport)) {
            FinalGameRecord* record = findFinalGameRecord(game);
            if (!record && finalGameRecordCount < MAX_UPPER_GAMES) {
                record = &finalGameRecords[finalGameRecordCount++];
                memset(record, 0, sizeof(*record));
                record->sport = game.sport;
                makeFinalGameKey(game, record->gameId, sizeof(record->gameId));
                record->firstFinalSeenAt = now;
                record->removeFromTickerAt = nextTickerClearTime(now);
            }
            if (record) {
                record->game = game;
                if (now - record->firstFinalSeenAt < FINAL_SCREEN_DURATION_SECONDS)
                    fetchedData.upperGames[writeIndex++] = game;
            }
        } else {
            fetchedData.upperGames[writeIndex++] = game;
        }
    }
    fetchedData.upperGameCount = writeIndex;

    for (int i = 0; i < finalGameRecordCount;) {
        if (now >= finalGameRecords[i].removeFromTickerAt) {
            for (int j = i + 1; j < finalGameRecordCount; ++j) finalGameRecords[j - 1] = finalGameRecords[j];
            --finalGameRecordCount;
        } else {
            ++i;
        }
    }
}

static bool fetchStockQuote(const char* symbol, double& price) {
    char url[120];
    snprintf(url, sizeof(url), "https://query1.finance.yahoo.com/v8/finance/chart/%s?range=1d&interval=1d", symbol);
    JsonDocument filter;
    filter["chart"]["result"][0]["meta"]["regularMarketPrice"] = true;
    JsonDocument doc;
    if (!fetchJson(url, doc, &filter, symbol, "Mozilla/5.0 (ESP32-S3; sports-weather-display)")) return false;
    JsonVariantConst value = doc["chart"]["result"][0]["meta"]["regularMarketPrice"];
    if (value.isNull()) return false;
    price = value.as<double>();
    return isfinite(price) && price > 0.0;
}

void fetchStockQuotes() {
    double quote = 0.0;
    if (fetchStockQuote("SU.TO", quote)) { suncorPrice = quote; suncorPriceValid = true; }
    if (fetchStockQuote("MTY.TO", quote)) { mtyPrice = quote; mtyPriceValid = true; }
    lastStockFetchMs = millis();
}

// Adds " | text" to the ticker (no separator before the first segment) if it fits.
static void appendTickerSegment(size_t& used, const char* text) {
    char* ticker = fetchedData.sportsTicker;
    const size_t size = sizeof(fetchedData.sportsTicker);
    size_t separator = used ? 3 : 0;
    size_t len = strlen(text);
    if (!len || used + separator + len >= size) return;
    if (separator) memcpy(ticker + used, " | ", separator);
    memcpy(ticker + used + separator, text, len);
    used += separator + len;
    ticker[used] = '\0';
}

// Ticker order: stock prices, current conditions, recent final scores, news headlines.
void buildSportsTicker() {
    size_t used = 0;
    fetchedData.sportsTicker[0] = '\0';
    char segment[200];

    if (suncorPriceValid) snprintf(segment, sizeof(segment), "SU %.2f CAD", suncorPrice);
    else strlcpy(segment, "SU -- CAD", sizeof(segment));
    appendTickerSegment(used, segment);
    if (mtyPriceValid) snprintf(segment, sizeof(segment), "MTY %.2f CAD", mtyPrice);
    else strlcpy(segment, "MTY -- CAD", sizeof(segment));
    appendTickerSegment(used, segment);

    if (fetchedData.weatherAvailable) {
        snprintf(segment, sizeof(segment), "CALGARY %dC %s", fetchedData.currentTempC, fetchedData.currentCondition);
        appendTickerSegment(used, segment);
    }

    const time_t now = time(nullptr);
    for (int i = 0; i < finalGameRecordCount; ++i) {
        const FinalGameRecord& record = finalGameRecords[i];
        if (now < record.firstFinalSeenAt || now - record.firstFinalSeenAt < FINAL_SCREEN_DURATION_SECONDS ||
            !hasSportsTicker(record.sport)) continue;
        snprintf(segment, sizeof(segment), "%s %s %d vs %s %d %s", leagueName(record.sport),
                 record.game.awayAbbr, record.game.awayScore,
                 record.game.homeAbbr, record.game.homeScore,
                 strcmp(record.game.periodStr, "OT") == 0 ? "F-OT" : "F");
        appendTickerSegment(used, segment);
    }

    for (int i = 0; i < headlineCount; ++i) appendTickerSegment(used, headlines[i]);
}

void drawSportsTicker() {
    dma_display->fillRect(0, 24, PANEL_RES_X, 8, 0);
    dma_display->setTextSize(1);
    dma_display->setTextWrap(false);
    dma_display->setTextColor(dma_display->color565(255, 210, 20));
    dma_display->setCursor(sportsTickerX, 24);
    dma_display->print(shownData.sportsTicker);
}

static void drawF1Screen() {
    dma_display->setTextColor(dma_display->color565(255, 60, 40));
    dma_display->setCursor(0, 0);
    dma_display->print("F1 RACE LEADERS");
    dma_display->setTextColor(dma_display->color565(255, 255, 255));
    for (int i = 0; i < shownData.f1RowCount && i < 2; i++) {
        dma_display->setCursor(0, 8 + i * 8);
        dma_display->print(shownData.f1Rows[i]);
    }
}

void drawUpperSportsScreen() {
    dma_display->fillScreen(0);
    dma_display->setTextSize(1);
    dma_display->setTextWrap(false);
    if (shownData.upperGameCount <= 0) {
        dma_display->setTextColor(dma_display->color565(255, 180, 0));
        dma_display->setCursor(1, 13);
        dma_display->print("NO GAMES TODAY");
    } else {
        const UpperGameItem& g = shownData.upperGames[upperGameIndex % shownData.upperGameCount];
        if (g.sport == SPORT_UPPER_F1) drawF1Screen();
        else drawTeamGameScreen(g);
    }
    drawSportsTicker();
}

// Weather comes from Weather Underground: current conditions from the user's personal
// weather station, and the icon and daily forecast for the station's location.
// A PWS API key allows 1,500 calls a day, so the two are polled on their own timers
// (720 + 48 calls a day) rather than on every 60-second refresh.
static const unsigned long WU_STATION_INTERVAL_MS = 120000UL;    // 2 minutes
static const unsigned long WU_FORECAST_INTERVAL_MS = 1800000UL;  // 30 minutes
static unsigned long lastStationFetchMs = 0;
static unsigned long lastForecastFetchMs = 0;
static bool stationFetchedOnce = false;
static bool forecastFetchedOnce = false;
static double stationLat = 51.0447;    // Calgary until the station reports its position
static double stationLon = -114.0719;

// Maps a Weather Underground / weather.com icon code (0-47) to the WMO weather code
// that drawWeatherIcon() understands.
static int wmoFromWuIcon(int icon) {
    switch (icon) {
        case 31: case 32: case 36:                    return 0;   // clear, sunny, hot
        case 23: case 24: case 25: case 33: case 34:  return 1;   // fair, breezy, windy, frigid
        case 29: case 30:                             return 2;   // partly cloudy
        case 26: case 27: case 28: case 44:           return 3;   // cloudy, mostly cloudy, n/a
        case 19: case 20: case 21: case 22:           return 45;  // dust, fog, haze, smoke
        case 9:                                       return 51;  // drizzle
        case 8:                                       return 56;  // freezing drizzle
        case 12:                                      return 63;  // rain
        case 40:                                      return 65;  // heavy rain
        case 6: case 7: case 10:                      return 66;  // rain-sleet, wintry mix, freezing rain
        case 5: case 13:                              return 71;  // rain-snow, flurries
        case 16:                                      return 73;  // snow
        case 15: case 42: case 43:                    return 75;  // blowing snow, heavy snow, blizzard
        case 18:                                      return 77;  // sleet
        case 11: case 39: case 45:                    return 80;  // showers
        case 14: case 41: case 46:                    return 85;  // snow showers
        case 17: case 35:                             return 96;  // hail
        case 0: case 1: case 2: case 3: case 4:
        case 37: case 38: case 47:                    return 95;  // thunderstorms
        default:                                      return 3;
    }
}

// Night versions of clear, fair, partly/mostly cloudy and scattered-shower icons.
static bool isNightIcon(int icon) {
    return icon == 27 || icon == 29 || icon == 31 || icon == 33 || icon == 45 || icon == 46 || icon == 47;
}

static bool fetchStationConditions() {
    String url = String("https://api.weather.com/v2/pws/observations/current?stationId=") + WU_STATION_ID +
                 "&format=json&units=m&numericPrecision=decimal&apiKey=" + WU_API_KEY;
    JsonDocument filter;
    filter["observations"][0]["lat"] = true;
    filter["observations"][0]["lon"] = true;
    filter["observations"][0]["humidity"] = true;
    filter["observations"][0]["metric"]["temp"] = true;
    filter["observations"][0]["metric"]["windSpeed"] = true;
    JsonDocument doc;
    if (!fetchJson(url, doc, &filter, "WU station")) return false;

    JsonObject obs = doc["observations"][0];
    if (obs.isNull() || obs["metric"]["temp"].isNull()) {
        Serial.println("WU station: no current observation (station offline?)");
        return false;
    }
    fetchedData.currentTempC = (int)round(obs["metric"]["temp"].as<double>());
    fetchedData.currentHumidity = (int)round(obs["humidity"] | 0.0);
    fetchedData.currentWind = (int)round(obs["metric"]["windSpeed"] | 0.0);
    if (!obs["lat"].isNull() && !obs["lon"].isNull()) {
        stationLat = obs["lat"].as<double>();
        stationLon = obs["lon"].as<double>();
    }
    fetchedData.weatherAvailable = true;
    Serial.printf("WU station: %dC, %d%% humidity, wind %d km/h\n",
                  fetchedData.currentTempC, fetchedData.currentHumidity, fetchedData.currentWind);
    return true;
}

static bool fetchWuForecast() {
    char geocode[40];
    snprintf(geocode, sizeof(geocode), "%.4f,%.4f", stationLat, stationLon);
    String url = String("https://api.weather.com/v3/wx/forecast/daily/5day?geocode=") + geocode +
                 "&format=json&units=m&language=en-US&apiKey=" + WU_API_KEY;
    JsonDocument filter;
    filter["dayOfWeek"] = true;
    filter["calendarDayTemperatureMax"] = true;
    filter["calendarDayTemperatureMin"] = true;
    filter["temperatureMax"] = true;
    filter["temperatureMin"] = true;
    filter["daypart"][0]["iconCode"] = true;
    filter["daypart"][0]["wxPhraseLong"] = true;
    JsonDocument doc;
    if (!fetchJson(url, doc, &filter, "WU forecast")) return false;

    JsonArray days = doc["dayOfWeek"];
    JsonArray calMax = doc["calendarDayTemperatureMax"];
    JsonArray calMin = doc["calendarDayTemperatureMin"];
    JsonArray periodMax = doc["temperatureMax"];
    JsonArray periodMin = doc["temperatureMin"];
    // Two parts per day (day, night). Today's day part is null once it is evening.
    JsonArray icons = doc["daypart"][0]["iconCode"];
    JsonArray phrases = doc["daypart"][0]["wxPhraseLong"];
    if (days.size() == 0) return false;

    auto partForDay = [&](int i) -> int { return icons[i * 2].isNull() ? i * 2 + 1 : i * 2; };
    auto iconForDay = [&](int i) -> int { return icons[partForDay(i)] | 44; };

    // The current day part's phrase ("Partly Cloudy") becomes the ticker's condition text.
    toTickerText(phrases[partForDay(0)] | "", fetchedData.currentCondition, sizeof(fetchedData.currentCondition));
    for (char* c = fetchedData.currentCondition; *c; ++c) *c = (char)toupper((unsigned char)*c);
    fetchedData.currentIsNight = isNightIcon(iconForDay(0));
    auto tempOr = [](JsonVariant preferred, JsonVariant fallback) -> int {
        JsonVariant v = preferred.isNull() ? fallback : preferred;
        return (int)round(v | 0.0);
    };

    fetchedData.currentWeatherCode = wmoFromWuIcon(iconForDay(0));
    fetchedData.forecastDayCount = min(4, (int)days.size());
    for (int i = 0; i < fetchedData.forecastDayCount; i++) {
        fetchedData.forecastCodes[i] = wmoFromWuIcon(iconForDay(i));
        fetchedData.forecastIsNight[i] = isNightIcon(iconForDay(i));
        fetchedData.forecastHighs[i] = tempOr(calMax[i], periodMax[i]);
        fetchedData.forecastLows[i] = tempOr(calMin[i], periodMin[i]);
        char* label = fetchedData.forecastDays[i];
        if (i == 0) {
            strlcpy(label, "TD", sizeof(fetchedData.forecastDays[i]));
        } else {
            const char* name = days[i] | "--";  // "Monday" -> "MO"
            label[0] = (char)toupper((unsigned char)name[0]);
            label[1] = name[0] ? (char)toupper((unsigned char)name[1]) : '\0';
            label[2] = '\0';
        }
    }
    Serial.printf("WU forecast: %d days, today icon %d\n", fetchedData.forecastDayCount, iconForDay(0));
    return true;
}

void fetchWeather() {
    unsigned long now = millis();
    if (!stationFetchedOnce || now - lastStationFetchMs >= WU_STATION_INTERVAL_MS) {
        lastStationFetchMs = now;
        stationFetchedOnce = fetchStationConditions() || stationFetchedOnce;
    }
    // The forecast uses the station's coordinates, so it runs after the station fetch.
    if (!forecastFetchedOnce || now - lastForecastFetchMs >= WU_FORECAST_INTERVAL_MS) {
        lastForecastFetchMs = now;
        forecastFetchedOnce = fetchWuForecast() || forecastFetchedOnce;
    }
}

// Crescent moon (5x5 pixels at scale 1) centred on (x, y); clear nights get two stars.
static void drawMoon(int x, int y, int scale, bool stars) {
    static const uint8_t rows[5] = {0b01110, 0b11000, 0b11000, 0b11000, 0b01110};
    uint16_t moon = dma_display->color565(215, 220, 240);
    for (int row = 0; row < 5; row++) {
        for (int col = 0; col < 5; col++) {
            if (rows[row] & (1 << (4 - col)))
                dma_display->fillRect(x + (col - 2) * scale, y + (row - 2) * scale, scale, scale, moon);
        }
    }
    if (stars) {
        uint16_t star = dma_display->color565(150, 160, 200);
        dma_display->fillRect(x + 3 * scale, y - 2 * scale, scale, scale, star);
        dma_display->fillRect(x + 2 * scale, y + 1 * scale, scale, scale, star);
    }
}

void drawWeatherIcon(int cx, int cy, int code, int scale, bool night) {
    uint16_t sun = dma_display->color565(255, 225, 20);
    uint16_t cloud = dma_display->color565(220, 235, 245);
    uint16_t rain = dma_display->color565(40, 185, 255);
    uint16_t snow = dma_display->color565(210, 245, 255);
    uint16_t storm = dma_display->color565(255, 115, 25);
    bool cloudy = code >= 2;
    bool wet = (code >= 51 && code <= 67) || (code >= 80 && code <= 82);
    bool snowy = (code >= 71 && code <= 77) || (code >= 85 && code <= 86);
    bool thunder = code >= 95;

    if (!cloudy || code <= 2) {
        int sx = cx - (cloudy ? 2 * scale : 0);
        if (night) {
            drawMoon(sx, cy - scale, scale, !cloudy);
        } else {
            dma_display->fillCircle(sx, cy - scale, scale, sun);
        }
        for (int d = -2; d <= 2 && !night; d += 4) {
            dma_display->drawFastHLine(sx + d * scale, cy - scale, 2 * scale + 1, sun);
            dma_display->drawFastVLine(sx, cy - scale + d * scale, 2 * scale + 1, sun);
        }
    }

    if (cloudy) {
        int top = cy - scale;
        dma_display->fillCircle(cx - 2 * scale, cy, 2 * scale, cloud);
        dma_display->fillCircle(cx, top, 3 * scale, cloud);
        dma_display->fillCircle(cx + 3 * scale, cy, 2 * scale, cloud);
        dma_display->fillRect(cx - 3 * scale, cy, 7 * scale, 2 * scale, cloud);
    }

    if (wet || snowy) {
        uint16_t precip = snowy ? snow : rain;
        for (int i = -1; i <= 1; i++) {
            if (snowy) {
                dma_display->drawPixel(cx + i * 3 * scale, cy + 4 * scale, precip);
                dma_display->drawPixel(cx + i * 3 * scale - scale, cy + 4 * scale, precip);
            } else {
                dma_display->drawLine(cx + i * 3 * scale, cy + 3 * scale,
                                      cx + i * 3 * scale - scale, cy + 5 * scale, precip);
            }
        }
    }
    if (thunder) {
        dma_display->drawLine(cx + scale, cy + scale, cx - scale, cy + 4 * scale, storm);
        dma_display->drawLine(cx - scale, cy + 4 * scale, cx + scale, cy + 4 * scale, storm);
    }
    if (code >= 45 && code <= 48) {
        dma_display->drawFastHLine(cx - 4 * scale, cy + 3 * scale, 8 * scale, rain);
        dma_display->drawFastHLine(cx - 3 * scale, cy + 5 * scale, 7 * scale, rain);
    }
}

void drawLargeDigit(int digit, int x, int y, uint16_t color) {
    static const uint8_t rows[10][5] = {
        {7,5,5,5,7}, {2,6,2,2,7}, {7,1,7,4,7}, {7,1,7,1,7}, {5,5,7,1,1},
        {7,4,7,1,7}, {7,4,7,5,7}, {7,1,1,1,1}, {7,5,7,5,7}, {7,5,7,1,7}
    };
    if (digit < 0 || digit > 9) return;
    for (int row = 0; row < 5; row++) {
        for (int col = 0; col < 3; col++) {
            if (rows[digit][row] & (1 << (2 - col))) {
                dma_display->fillRect(x + col * 2, y + row * 2, 2, 2, color);
            }
        }
    }
}

void drawLargeTemperature(int value, int x, int y, uint16_t color) {
    if (value < 0) {
        dma_display->fillRect(x, y + 4, 4, 2, color);
        x += 6;
        value = -value;
    }
    char digits[4];
    snprintf(digits, sizeof(digits), "%d", min(value, 99));
    for (size_t i = 0; digits[i]; i++, x += 8) drawLargeDigit(digits[i] - '0', x, y, color);
    dma_display->drawCircle(x + 1, y + 2, 2, color);
    dma_display->setTextColor(color);
    dma_display->setCursor(x + 5, y + 1);
    dma_display->print("C");
}

const uint8_t* tinyGlyph(char ch) {
    static const uint8_t blank[5] = {0,0,0,0,0};
    static const uint8_t digits[10][5] = {
        {7,5,5,5,7}, {2,6,2,2,7}, {7,1,7,4,7}, {7,1,7,1,7}, {5,5,7,1,1},
        {7,4,7,1,7}, {7,4,7,5,7}, {7,1,1,1,1}, {7,5,7,5,7}, {7,5,7,1,7}
    };
    static const uint8_t h[5] = {5,5,7,5,5};
    static const uint8_t w[5] = {5,5,5,7,5};
    static const uint8_t percent[5] = {5,1,2,4,5};
    static const uint8_t minus[5] = {0,0,7,0,0};
    if (ch >= '0' && ch <= '9') return digits[ch - '0'];
    if (ch == 'H' || ch == 'h') return h;
    if (ch == 'W' || ch == 'w') return w;
    if (ch == '%') return percent;
    if (ch == '-') return minus;
    return blank;
}

void drawTinyText(const char* text, int x, int y, uint16_t color) {
    for (size_t i = 0; text[i]; i++, x += 4) {
        const uint8_t* glyph = tinyGlyph(text[i]);
        for (int row = 0; row < 5; row++) {
            for (int col = 0; col < 3; col++) {
                if (glyph[row] & (1 << (2 - col))) dma_display->drawPixel(x + col, y + row, color);
            }
        }
    }
}

void drawWeatherPage(bool forecast) {
    dma_display->fillScreen(0);
    dma_display->setTextSize(1);
    dma_display->setTextWrap(false);
    uint16_t white = dma_display->color565(245, 245, 245);
    uint16_t cyan = dma_display->color565(30, 205, 255);
    uint16_t gold = dma_display->color565(255, 210, 20);
    if (forecast) {
        if (shownData.forecastDayCount == 0) {
            drawCenteredText("NO DATA", 12, white);
            return;
        }
        for (int x = 16; x < 64; x += 16) {
            dma_display->drawFastVLine(x, 0, 32, dma_display->color565(30, 45, 60));
        }
        for (int i = 0; i < shownData.forecastDayCount; i++) {
            int cx = 8 + i * 16;
            dma_display->setTextColor(white);
            dma_display->setCursor(cx - 6, 0);
            dma_display->print(shownData.forecastDays[i]);
            drawWeatherIcon(cx, 13, shownData.forecastCodes[i], 1, shownData.forecastIsNight[i]);
            char high[5], low[5];
            snprintf(high, sizeof(high), "%d", shownData.forecastHighs[i]);
            snprintf(low, sizeof(low), "%d", shownData.forecastLows[i]);
            drawTinyText(high, cx - ((int)strlen(high) * 4 - 1) / 2, 20, gold);
            drawTinyText(low, cx - ((int)strlen(low) * 4 - 1) / 2, 26, cyan);
        }
        return;
    }

    dma_display->fillRect(0, 0, 64, 7, dma_display->color565(10, 25, 40));
    drawCenteredText("CALGARY", 0, white);
    char timeText[12] = "--:--";
    formatCalgaryCurrentTime(timeText, sizeof(timeText));
    drawCenteredText(timeText, 8, white);

    if (!shownData.weatherAvailable) {
        drawCenteredText("NO DATA", 19, white);
        return;
    }

    drawLargeTemperature(shownData.currentTempC, 1, 16, white);
    drawWeatherIcon(53, 21, shownData.currentWeatherCode, 1, shownData.currentIsNight);

    char infoLine[20];
    snprintf(infoLine, sizeof(infoLine), "H%d%% W%d", shownData.currentHumidity, shownData.currentWind);
    int infoWidth = (int)strlen(infoLine) * 4 - 1;
    drawTinyText(infoLine, max(0, (64 - infoWidth) / 2), 27, cyan);
}
static void refreshData(bool includeStocks) {
    fetchWeather();
    fetchSportsGames();
    if (includeStocks) fetchStockQuotes();
    fetchHeadlines();
    updateFinalGameLifecycle();
    buildSportsTicker();
}

// Runs on core 0. Every DATA_FETCH_INTERVAL_MS it refreshes fetchedData, then hands it to
// loop() and waits until loop() has copied it before fetching again.
static void fetchTask(void*) {
    TickType_t lastWake = xTaskGetTickCount();
    for (;;) {
        vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(DATA_FETCH_INTERVAL_MS));
        refreshData(millis() - lastStockFetchMs >= STOCK_FETCH_INTERVAL_MS);
        fetchedDataReady = true;
        while (fetchedDataReady) vTaskDelay(pdMS_TO_TICKS(20));
    }
}

// Matches by the feed's game ID, so two games between the same teams (a doubleheader, or
// yesterday's final next to today's game) are told apart. The F1 screen has no ID and
// falls back to the sport and team fields.
static bool isSameGame(const UpperGameItem& a, const UpperGameItem& b) {
    if (a.sport != b.sport) return false;
    if (a.gameId[0] || b.gameId[0]) return strcmp(a.gameId, b.gameId) == 0;
    return strcmp(a.awayAbbr, b.awayAbbr) == 0 && strcmp(a.homeAbbr, b.homeAbbr) == 0;
}

// Copies fetchedData into shownData. Only called while the fetch task is not writing to it.
static void applyFetchedData() {
    UpperGameItem previousGame = {};
    bool hadPreviousGame = shownData.upperGameCount > 0;
    if (hadPreviousGame) previousGame = shownData.upperGames[upperGameIndex % shownData.upperGameCount];

    shownData = fetchedData;
    sportsTickerPixelWidth = (int)strlen(shownData.sportsTicker) * 6;
    upperGameIndex = shownData.upperGameCount > 0 ? upperGameIndex % shownData.upperGameCount : 0;

    // Stay on the same game after a refresh if it is still in the rotation.
    for (int i = 0; hadPreviousGame && i < shownData.upperGameCount; i++) {
        if (isSameGame(shownData.upperGames[i], previousGame)) {
            upperGameIndex = i;
            break;
        }
    }
}

static void drawCurrentPage() {
    if (displayPage == PAGE_CURRENT_WEATHER) drawWeatherPage(false);
    else if (displayPage == PAGE_FORECAST) drawWeatherPage(true);
    else drawUpperSportsScreen();
}

// Current weather -> forecast -> each sports screen -> back to current weather.
static void startWeatherPages() {
    displayPage = PAGE_CURRENT_WEATHER;
    lastWeatherPagesMs = millis();
}

// Sports screens loop continuously. Once 15 minutes have passed since the weather pages
// last showed, current weather and forecast show once, then sports resume at the next
// game. With no games today the two weather pages simply alternate.
static void advancePage() {
    bool haveGames = shownData.upperGameCount > 0;
    bool weatherDue = millis() - lastWeatherPagesMs >= WEATHER_PAGES_INTERVAL_MS;
    if (displayPage == PAGE_CURRENT_WEATHER) {
        displayPage = PAGE_FORECAST;
    } else if (displayPage == PAGE_FORECAST) {
        if (haveGames) displayPage = PAGE_SPORTS;
        else startWeatherPages();
    } else {
        if (haveGames) upperGameIndex = (upperGameIndex + 1) % shownData.upperGameCount;
        if (weatherDue || !haveGames) startWeatherPages();
    }
    drawCurrentPage();
}

static void advanceTicker(unsigned long nowMs) {
    if (lastTickerMotionMs == 0) lastTickerMotionMs = nowMs;
    unsigned long elapsedMs = nowMs - lastTickerMotionMs;
    lastTickerMotionMs = nowMs;
    tickerSubpixel += (elapsedMs * TICKER_SPEED_PIXELS_PER_SECOND) / 1000.0f;
    int pixelsToMove = (int)tickerSubpixel;
    if (pixelsToMove <= 0) return;
    tickerSubpixel -= pixelsToMove;
    sportsTickerX -= pixelsToMove;
    if (sportsTickerX < -sportsTickerPixelWidth) {
        int cycleWidth = PANEL_RES_X + sportsTickerPixelWidth;
        int overshoot = -sportsTickerPixelWidth - sportsTickerX;
        sportsTickerX += ((overshoot / cycleWidth) + 1) * cycleWidth;
    }
    drawSportsTicker();
}

void setup() {
    Serial.begin(115200);
    delay(4000);

    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    Serial.print("Connecting to Wi-Fi");
    unsigned long wifiStart = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - wifiStart < 15000) {
        delay(500);
        Serial.print(".");
    }
    Serial.println();

    if (WiFi.status() == WL_CONNECTED) {
        Serial.print("Wi-Fi connected! IP: ");
        Serial.println(WiFi.localIP());
        configTzTime(CALGARY_TZ, "pool.ntp.org", "time.nist.gov");
        struct tm timeinfo;
        if (getLocalTime(&timeinfo, 10000)) {
            Serial.print("NTP synced: ");
            Serial.println(&timeinfo, "%Y-%m-%d %H:%M:%S");
        } else {
            Serial.println("NTP sync pending.");
        }
    } else {
        Serial.println("Wi-Fi timed out; continuing display.");
    }
    delay(300);
    Serial.println("Booting Waveshare ESP32-S3 sports and weather display...");
    Serial.flush();

    HUB75_I2S_CFG::i2s_pins pins = {
        R1_PIN, G1_PIN, B1_PIN,
        R2_PIN, G2_PIN, B2_PIN,
        A_PIN,  B_PIN,  C_PIN,  D_PIN, E_PIN,
        LAT_PIN, OE_PIN, CLK_PIN
    };
    HUB75_I2S_CFG mxconfig(PANEL_RES_X, PANEL_RES_Y, PANEL_CHAIN, pins);
    mxconfig.clkphase = true;
    mxconfig.i2sspeed = HUB75_I2S_CFG::HZ_10M;
    mxconfig.double_buff = false;

    dma_display = new MatrixPanel_I2S_DMA(mxconfig);
    if (!dma_display->begin()) {
        Serial.println("ERROR: HUB75 DMA allocation failed!");
        while (true) delay(1000);
    }

    // Cap brightness at 50/255 during USB bench testing
    dma_display->setBrightness8(50);
    dma_display->clearScreen();

    // First load runs here, before the rotation starts; later refreshes run in fetchTask.
    refreshData(true);
    applyFetchedData();
    lastPageChangeMs = millis();
    startWeatherPages();
    drawWeatherPage(false);

    // 16 KB stack covers TLS and JSON parsing. Core 0 is shared with the Wi-Fi stack;
    // loop() and all drawing stay on core 1.
    xTaskCreatePinnedToCore(fetchTask, "fetchTask", 16384, nullptr, 1, nullptr, 0);
}

void loop() {
    unsigned long nowMs = millis();

    if (fetchedDataReady) {
        applyFetchedData();
        fetchedDataReady = false;
        drawCurrentPage();
    }

    if (nowMs - lastPageChangeMs >= SCREEN_ROTATE_INTERVAL_MS) {
        lastPageChangeMs = nowMs;
        advancePage();
    }

    if (displayPage == PAGE_SPORTS) advanceTicker(nowMs);
    else lastTickerMotionMs = nowMs;
}
