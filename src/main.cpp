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
static const int MAX_DAILY_EVENTS = 80;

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
    char homeCity[32];
};

struct SportsFeedEntry {
    char league[8];
    bool isLive;
    char gameId[24];
    char awayAbbr[6];
    char homeAbbr[6];
    int awayScore;
    int homeScore;
    char periodStr[8];
    char clockOrStartStr[10];
    uint8_t occupiedBases;
    uint8_t outs;
    bool topInning;
    char awayLogoUrl[180];
    char homeLogoUrl[180];
    char homeCity[32];
};

struct FinalGameRecord {
    UpperSportType sport;
    char gameId[24];
    time_t firstFinalSeenAt;
    UpperGameItem game;
};

struct HomeWeatherCacheEntry {
    char city[32];
    double latitude;
    double longitude;
    int temperatureC;
    bool coordinatesValid;
    bool weatherValid;
    unsigned long lastAttemptMs;
};

UpperGameItem upperGames[MAX_UPPER_GAMES];
int upperGameCount = 0;
int upperGameIndex = 0;
static HomeWeatherCacheEntry homeWeatherCache[MAX_DAILY_EVENTS] = {};
static int homeWeatherCacheCount = 0;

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

enum DisplayPage { PAGE_CURRENT_WEATHER, PAGE_FORECAST, PAGE_SPORTS };
DisplayPage displayPage = PAGE_CURRENT_WEATHER;
unsigned long lastDataFetchMs = 0;
unsigned long lastPageChangeMs = 0;
int currentTempC = 0;
int currentWeatherCode = 0;
bool weatherAvailable = false;
int currentHumidity = 0;
int currentWind = 0;
int forecastCodes[4] = {};
int forecastHighs[4] = {};
int forecastLows[4] = {};
char forecastDays[4][4] = {"TOD", "MON", "TUE", "WED"};
int forecastDayCount = 0;
char f1Leader[24] = "F1 LEADERBOARD";
char f1Rows[3][24] = {"F1 DATA UNAVAILABLE", "", ""};
int f1RowCount = 0;
char sportsTicker[1400] = "NO SPORTS SCORES   ";
char defaultTicker[700] = "SU -- CAD | MTY -- CAD | CALGARY FORECAST   ";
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
static const time_t FINAL_SCREEN_DURATION_SECONDS = 600;
static const time_t FINAL_TICKER_RETENTION_SECONDS = 86400;

bool isCalgaryDstUtc(int year, int month, int day, int utcHour) {
    // DST in Alberta: 2nd Sunday of March (09:00 UTC = 2:00 AM MST)
    // to 1st Sunday of November (08:00 UTC = 2:00 AM MDT)
    if (month < 3 || month > 11) return false;
    if (month > 3 && month < 11) return true;

    // Zeller / Sakamoto weekday (0 = Sunday .. 6 = Saturday) for day 1 of month
    static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    int y = year - (month < 3 ? 1 : 0);
    int dowFirst = (y + y / 4 - y / 100 + y / 400 + t[month - 1] + 1) % 7;
    int firstSunday = 1 + ((7 - dowFirst) % 7);

    if (month == 3) {
        int secondSunday = firstSunday + 7;
        if (day < secondSunday) return false;
        if (day > secondSunday) return true;
        return utcHour >= 9;
    } else { // month == 11
        if (day < firstSunday) return true;
        if (day > firstSunday) return false;
        return utcHour < 8;
    }
}

void formatLocalStartFromIsoUtc(const char* isoUtc, char* outBuf, size_t outLen) {
    if (!isoUtc || strlen(isoUtc) < 16) {
        strlcpy(outBuf, "TBD", outLen);
        return;
    }

    int y  = atoi(isoUtc);
    int m  = atoi(isoUtc + 5);
    int d  = atoi(isoUtc + 8);
    int hr = atoi(isoUtc + 11);
    int mn = atoi(isoUtc + 14);

    int offsetHours = isCalgaryDstUtc(y, m, d, hr) ? -6 : -7;
    // Sports feeds are consistently displaying one hour earlier than local game time.
    int localHour = hr + offsetHours + 1;
    while (localHour < 0) localHour += 24;
    while (localHour >= 24) localHour -= 24;

    int hour12 = localHour % 12;
    if (hour12 == 0) hour12 = 12;
    char ampm = (localHour >= 12) ? 'P' : 'A';
    snprintf(outBuf, outLen, "%d:%02d%c", hour12, mn, ampm);
}

void formatCalgaryCurrentTime(char* outBuf, size_t outLen) {
    time_t utcNow = time(nullptr);
    if (utcNow < 1700000000) { strlcpy(outBuf, "--:--", outLen); return; }
    struct tm utcTime;
    if (!gmtime_r(&utcNow, &utcTime)) { strlcpy(outBuf, "--:--", outLen); return; }
    int year = utcTime.tm_year + 1900;
    int month = utcTime.tm_mon + 1;
    int day = utcTime.tm_mday;
    int localHour = utcTime.tm_hour + (isCalgaryDstUtc(year, month, day, utcTime.tm_hour) ? -6 : -7) + 1;
    while (localHour < 0) localHour += 24;
    while (localHour >= 24) localHour -= 24;
    int hour12 = localHour % 12;
    if (hour12 == 0) hour12 = 12;
    char ampm = localHour >= 12 ? 'P' : 'A';
    snprintf(outBuf, outLen, "%d:%02d%c", hour12, utcTime.tm_min, ampm);
}

void formatLocalDayFromIsoUtc(const char* isoUtc, char* outBuf, size_t outLen) {
    static const char* days[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
    if (!isoUtc || strlen(isoUtc) < 16) { strlcpy(outBuf, "DAY", outLen); return; }
    int y = atoi(isoUtc), m = atoi(isoUtc + 5), d = atoi(isoUtc + 8), hr = atoi(isoUtc + 11);
    int localHour = hr + (isCalgaryDstUtc(y, m, d, hr) ? -6 : -7) + 1;
    if (localHour < 0) {
        d--;
        if (d < 1) {
            if (--m < 1) { m = 12; y--; }
            static const int monthDays[] = {31,28,31,30,31,30,31,31,30,31,30,31};
            d = monthDays[m - 1] + ((m == 2 && (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0))) ? 1 : 0);
        }
    } else if (localHour >= 24) {
        d++;
        static const int monthDays[] = {31,28,31,30,31,30,31,31,30,31,30,31};
        int maxDay = monthDays[m - 1] + ((m == 2 && (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0))) ? 1 : 0);
        if (d > maxDay) { d = 1; if (++m > 12) { m = 1; y++; } }
    }
    static const int offsets[] = {0,3,2,5,0,3,5,1,4,6,2,4};
    int yy = y - (m < 3 ? 1 : 0);
    int dow = (yy + yy / 4 - yy / 100 + yy / 400 + offsets[m - 1] + d) % 7;
    strlcpy(outBuf, days[dow], outLen);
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

void drawTeamAbbrBadge(int x0, int y0, UpperSportType sport, const char* abbr) {
    TeamVisualStyle st = getTeamVisualStyle(sport, abbr);
    uint16_t primaryCol = dma_display->color565(st.r1, st.g1, st.b1);

    dma_display->setTextSize(1);
    dma_display->setTextWrap(false);
    dma_display->setTextColor(primaryCol);
    dma_display->setCursor(x0 + 1, y0 + 1);
    dma_display->print(abbr);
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
    Serial.printf("%s logos for %s vs %s: %s | %s\n", game.sport == SPORT_UPPER_NFL ? "NFL" : game.sport == SPORT_UPPER_NHL ? "NHL" : game.sport == SPORT_UPPER_NBA ? "NBA" : "MLB", game.awayAbbr, game.homeAbbr,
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

void fetchUpperNhlAndNflGames() {
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("Upper fetch skipped: WiFi not connected");
        return;
    }

    upperGameCount = 0;

    // 1. Fetch NHL games (live + pregame/not active)
    {
        WiFiClientSecure client;
        client.setInsecure();
        HTTPClient http;
        http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
        if (http.begin(client, "https://api-web.nhle.com/v1/score/now")) {
            http.addHeader("User-Agent", "ESP32S3");
            http.addHeader("Accept-Encoding", "identity");
            int code = http.GET();
            Serial.printf("NHL HTTP code: %d\n", code);
            if (code == HTTP_CODE_OK) {
                String payload = http.getString();
                Serial.printf("NHL payload bytes: %d\n", payload.length());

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
                filter["games"][0]["homeTeam"]["placeName"]["default"] = true;
                filter["games"][0]["homeTeam"]["logo"] = true;
                filter["games"][0]["homeTeam"]["score"] = true;
                filter["games"][0]["homeTeam"]["sog"] = true;

                JsonDocument doc;
                DeserializationError err = deserializeJson(doc, payload, DeserializationOption::Filter(filter),DeserializationOption::NestingLimit(25) );
                if (err) {
                    Serial.printf("NHL JSON error: %s\n", err.c_str());
                } else {
                    JsonArray gamesArr = doc["games"].as<JsonArray>();
                    Serial.printf("NHL raw games in JSON: %d\n", (int)gamesArr.size());
                    for (JsonObject g : gamesArr) {
                        if (upperGameCount >= MAX_UPPER_GAMES) break;
                        const char* st = g["gameState"] | "";
        bool live = (strcmp(st, "LIVE") == 0 || strcmp(st, "CRIT") == 0);
                        bool pre  = (strcmp(st, "FUT") == 0 || strcmp(st, "PRE") == 0);
        bool final = (strcmp(st, "OFF") == 0 || strcmp(st, "FINAL") == 0);
        if (!live && !pre && !final) continue;

                        UpperGameItem item = {};
                        item.sport = SPORT_UPPER_NHL;
                        item.isLive = live;
                        item.isFinal = final;
                        snprintf(item.gameId, sizeof(item.gameId), "%u", (unsigned)(g["id"] | 0));
                        strlcpy(item.awayAbbr, g["awayTeam"]["abbrev"] | "AWY", sizeof(item.awayAbbr));
                        strlcpy(item.homeAbbr, g["homeTeam"]["abbrev"] | "HME", sizeof(item.homeAbbr));
                        strlcpy(item.homeCity, g["homeTeam"]["placeName"]["default"] | "", sizeof(item.homeCity));
                        strlcpy(item.awayLogoUrl, g["awayTeam"]["logo"] | "", sizeof(item.awayLogoUrl));
                        strlcpy(item.homeLogoUrl, g["homeTeam"]["logo"] | "", sizeof(item.homeLogoUrl));
                        item.awayScore = g["awayTeam"]["score"] | 0;
                        item.homeScore = g["homeTeam"]["score"] | 0;

                        if (final) {
                            int finalPeriod = g["period"] | 3;
                            const char* finalPeriodType = g["periodDescriptor"]["periodType"] | "";
                            strlcpy(item.periodStr, (finalPeriod >= 4 || strcmp(finalPeriodType, "SO") == 0) ? "OT" : "FINAL", sizeof(item.periodStr));
                            strlcpy(item.clockOrStartStr, "FINAL", sizeof(item.clockOrStartStr));
                            strlcpy(item.detailStr, "NHL FINAL", sizeof(item.detailStr));
                        } else if (live) {
                            int per = g["period"] | 1;
                            const char* pt = g["periodDescriptor"]["periodType"] | "";
                            if (strcmp(pt, "SO") == 0 || per >= 5) strlcpy(item.periodStr, "SO", sizeof(item.periodStr));
                            else if (per == 4) strlcpy(item.periodStr, "OT", sizeof(item.periodStr));
                            else snprintf(item.periodStr, sizeof(item.periodStr), "P%d", per);

                            if (g["clock"]["inIntermission"] | false) {
                                strlcpy(item.clockOrStartStr, "INT", sizeof(item.clockOrStartStr));
                            } else {
                                strlcpy(item.clockOrStartStr, g["clock"]["timeRemaining"] | "00:00", sizeof(item.clockOrStartStr));
                            }
                            int aSog = g["awayTeam"]["sog"] | 0;
                            int hSog = g["homeTeam"]["sog"] | 0;
                            snprintf(item.detailStr, sizeof(item.detailStr), "SOG %d-%d", aSog, hSog);
                        } else {
                            strlcpy(item.periodStr, "PRE", sizeof(item.periodStr));
                            formatLocalStartFromIsoUtc(g["startTimeUTC"] | "", item.clockOrStartStr, sizeof(item.clockOrStartStr));
                            strlcpy(item.detailStr, "NHL PREGAME", sizeof(item.detailStr));
                        }

                        upperGames[upperGameCount++] = item;
                    }
                }
            }
            http.end();
        } else {
            Serial.println("NHL http.begin() failed");
        }
    }

    // 2. Fetch NFL games (live + pregame/not active)
    {
        WiFiClientSecure client;
        client.setInsecure();
        HTTPClient http;
        http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
        String nflUrl = "https://site.api.espn.com/apis/site/v2/sports/football/nfl/scoreboard";
        struct tm nflLocalDate;
        if (getLocalTime(&nflLocalDate, 10)) {
            char dateParam[16];
            if (strftime(dateParam, sizeof(dateParam), "?dates=%Y%m%d", &nflLocalDate) > 0) nflUrl += dateParam;
        } else {
            Serial.println("NFL date unavailable; ESPN scoreboard may include other days");
        }
        int nflCountBeforeFetch = upperGameCount;
        if (http.begin(client, nflUrl)) {
            http.addHeader("User-Agent", "ESP32S3");
            http.addHeader("Accept-Encoding", "identity");
            int code = http.GET();
            Serial.printf("NFL HTTP code: %d\n", code);
            if (code == HTTP_CODE_OK) {
                String payload = http.getString();
                Serial.printf("NFL payload bytes: %d\n", payload.length());

                JsonDocument filter;
                filter["events"][0]["date"] = true;
                filter["events"][0]["id"] = true;
                filter["events"][0]["status"]["type"]["state"] = true;
                filter["events"][0]["status"]["period"] = true;
                filter["events"][0]["status"]["displayClock"] = true;
                filter["events"][0]["status"]["type"]["shortDetail"] = true;
                filter["events"][0]["status"]["type"]["detail"] = true;
                filter["events"][0]["competitions"][0]["competitors"][0]["homeAway"] = true;
                filter["events"][0]["competitions"][0]["competitors"][0]["score"] = true;
                filter["events"][0]["competitions"][0]["competitors"][0]["team"]["id"] = true;
                filter["events"][0]["competitions"][0]["competitors"][0]["team"]["abbreviation"] = true;
                filter["events"][0]["competitions"][0]["competitors"][0]["team"]["location"] = true;
                filter["events"][0]["competitions"][0]["competitors"][0]["team"]["logo"] = true;
                filter["events"][0]["competitions"][0]["competitors"][0]["team"]["logos"][0]["href"] = true;
                filter["events"][0]["competitions"][0]["situation"]["possession"] = true;
                filter["events"][0]["competitions"][0]["situation"]["downDistanceText"] = true;
                filter["events"][0]["competitions"][0]["situation"]["down"] = true;
                filter["events"][0]["competitions"][0]["situation"]["yardsToGo"] = true;
                filter["events"][0]["competitions"][0]["venue"]["address"]["city"] = true;

                JsonDocument doc;
                DeserializationError err = deserializeJson(doc, payload, DeserializationOption::Filter(filter), DeserializationOption::NestingLimit(25));
                if (err) {
                    Serial.printf("NFL JSON error: %s\n", err.c_str());
                } else {
                    JsonArray evArr = doc["events"].as<JsonArray>();
                    Serial.printf("NFL raw events in JSON: %d\n", (int)evArr.size());
                    for (JsonObject ev : evArr) {
                        if (upperGameCount >= MAX_UPPER_GAMES) break;
                        const char* st = ev["status"]["type"]["state"] | "";
                        bool live = (strcmp(st, "in") == 0);
                        bool pre  = (strcmp(st, "pre") == 0);
                        bool final = (strcmp(st, "post") == 0);
                        if (!live && !pre && !final) continue;

                        UpperGameItem item = {};
                        item.sport = SPORT_UPPER_NFL;
                        item.isLive = live;
                        item.isFinal = final;
                        strlcpy(item.gameId, ev["id"] | "", sizeof(item.gameId));

                        JsonArray cArr = ev["competitions"].as<JsonArray>();
                        if (cArr.size() == 0) continue;
                        JsonObject comp = cArr[0];
                        const char* venueCity = comp["venue"]["address"]["city"] | "";

                        
                        JsonObject sit  = comp["situation"];
                        const char* possId = sit["possession"] | "";

                        JsonArray compArr = comp["competitors"].as<JsonArray>();
                        for (JsonObject c : compArr) {
                            const char* side = c["homeAway"] | "";
                            const char* abbr = c["team"]["abbreviation"] | "NFL";
                            const char* teamCity = c["team"]["location"] | "";
                            const char* logo = c["team"]["logo"] | "";
                            if (!logo[0]) logo = c["team"]["logos"][0]["href"] | "";
                            char fallbackLogoUrl[180];
                            if (!logo[0]) {
                                makeTeamLogoUrl(SPORT_UPPER_NFL, abbr, fallbackLogoUrl, sizeof(fallbackLogoUrl));
                                logo = fallbackLogoUrl;
                            }
                            const char* tid  = c["team"]["id"] | "";
                            int scr = atoi(c["score"] | "0");
                            bool hasBall = (live && strlen(possId) > 0 && strcmp(possId, tid) == 0);

                            if (strcmp(side, "away") == 0) {
                                strlcpy(item.awayAbbr, abbr, sizeof(item.awayAbbr));
                                strlcpy(item.awayLogoUrl, logo, sizeof(item.awayLogoUrl));
                                item.awayScore = scr;
                                item.awayPossession = hasBall;
                            } else if (strcmp(side, "home") == 0) {
                                strlcpy(item.homeAbbr, abbr, sizeof(item.homeAbbr));
                                strlcpy(item.homeCity, venueCity[0] ? venueCity : teamCity, sizeof(item.homeCity));
                                strlcpy(item.homeLogoUrl, logo, sizeof(item.homeLogoUrl));
                                item.homeScore = scr;
                                item.homePossession = hasBall;
                            }
                        }

                        if (final) {
                            int finalPeriod = ev["status"]["period"] | 4;
                            strlcpy(item.periodStr, finalPeriod > 4 ? "OT" : "FINAL", sizeof(item.periodStr));
                            strlcpy(item.clockOrStartStr, "FINAL", sizeof(item.clockOrStartStr));
                            strlcpy(item.detailStr, "NFL FINAL", sizeof(item.detailStr));
                        } else if (live) {
                            int per = ev["status"]["period"] | 1;
                            if (per > 4) strlcpy(item.periodStr, "OT", sizeof(item.periodStr));
                            else snprintf(item.periodStr, sizeof(item.periodStr), "Q%d", per);

                            const char* statusShort = ev["status"]["type"]["shortDetail"] | "";
                            const char* statusDetail = ev["status"]["type"]["detail"] | "";
                            if (containsIgnoreCase(statusShort, "half") || containsIgnoreCase(statusDetail, "half"))
                                strlcpy(item.clockOrStartStr, "HALF", sizeof(item.clockOrStartStr));
                            else
                                strlcpy(item.clockOrStartStr, ev["status"]["displayClock"] | "0:00", sizeof(item.clockOrStartStr));
                            int down = sit["down"] | 0;
                            int yardsToGo = sit["yardsToGo"] | -1;
                            if (down > 0 && yardsToGo >= 0) {
                                const char* ordinal = down == 1 ? "ST" : down == 2 ? "ND" : down == 3 ? "RD" : "TH";
                                snprintf(item.detailStr, sizeof(item.detailStr), "%d%s & %d", down, ordinal, yardsToGo);
                            } else {
                                char compactDownDistance[24];
                                strlcpy(compactDownDistance, sit["downDistanceText"] | "NFL LIVE", sizeof(compactDownDistance));
                                char* fieldPosition = strstr(compactDownDistance, " at ");
                                if (!fieldPosition) fieldPosition = strstr(compactDownDistance, " AT ");
                                if (fieldPosition) *fieldPosition = '\0';
                                strlcpy(item.detailStr, compactDownDistance, sizeof(item.detailStr));
                            }
                        } else {
                            strlcpy(item.periodStr, "PRE", sizeof(item.periodStr));
                            const char* startIso = ev["date"] | "";
                            formatLocalStartFromIsoUtc(startIso, item.clockOrStartStr, sizeof(item.clockOrStartStr));
                            formatLocalDayFromIsoUtc(startIso, item.startDayStr, sizeof(item.startDayStr));
                            strlcpy(item.detailStr, "NFL PREGAME", sizeof(item.detailStr));
                        }

                        upperGames[upperGameCount++] = item;
                    }
                }
            }
            http.end();
        } else {
            Serial.println("NFL http.begin() failed");
        }
        Serial.printf("NFL games added for local date: %d\n", upperGameCount - nflCountBeforeFetch);
    }

    if (upperGameCount > 0) {
        upperGameIndex %= upperGameCount;
    } else {
        upperGameIndex = 0;
    }
    Serial.printf("Upper slate -> %d active/pregame NHL+NFL games\n", upperGameCount);

}

void addSportsFeedEntry(SportsFeedEntry* arr, int* cnt, const char* league, bool live,
                    const char* away, const char* home, int aScr, int hScr,
                    const char* per, const char* clkOrStart,
                    const char* awayLogo = "", const char* homeLogo = "",
                    const char* homeCity = "", const char* gameId = "") {
    if (*cnt >= MAX_DAILY_EVENTS) return;
    SportsFeedEntry& e = arr[*cnt];
    strlcpy(e.league, league, sizeof(e.league));
    e.isLive = live;
    strlcpy(e.gameId, gameId, sizeof(e.gameId));
    strlcpy(e.awayAbbr, away, sizeof(e.awayAbbr));
    strlcpy(e.homeAbbr, home, sizeof(e.homeAbbr));
    e.awayScore = aScr;
    e.homeScore = hScr;
    e.occupiedBases = 0;
    e.outs = 0;
    e.topInning = false;
    strlcpy(e.periodStr, per, sizeof(e.periodStr));
    strlcpy(e.clockOrStartStr, clkOrStart, sizeof(e.clockOrStartStr));
    strlcpy(e.awayLogoUrl, awayLogo, sizeof(e.awayLogoUrl));
    strlcpy(e.homeLogoUrl, homeLogo, sizeof(e.homeLogoUrl));
    strlcpy(e.homeCity, homeCity, sizeof(e.homeCity));
    (*cnt)++;
}

void collectEspnLeagueEvents(const char* league, const char* url, SportsFeedEntry* arr, int* cnt) {
    if (WiFi.status() != WL_CONNECTED || *cnt >= MAX_DAILY_EVENTS) return;
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

    String requestUrl(url);
    struct tm localNow;
    if (getLocalTime(&localNow, 10)) {
        char dateParam[20];
        snprintf(dateParam, sizeof(dateParam), "%sdates=%04d%02d%02d", strchr(url, '?') ? "&" : "?",
                 localNow.tm_year + 1900, localNow.tm_mon + 1, localNow.tm_mday);
        requestUrl += dateParam;
    }
    if (!http.begin(client, requestUrl)) return;
    http.addHeader("User-Agent", "ESP32S3");
    http.addHeader("Accept-Encoding", "identity");
    int code = http.GET();
    if (code != HTTP_CODE_OK) {
        Serial.printf("%s HTTP code: %d\n", league, code);
        http.end();
        return;
    }
    String payload = http.getString();
    http.end();

    JsonDocument filter;
    filter["events"][0]["date"] = true;
    filter["events"][0]["id"] = true;
    filter["events"][0]["status"]["type"]["state"] = true;
    filter["events"][0]["status"]["period"] = true;
    filter["events"][0]["status"]["displayClock"] = true;
    filter["events"][0]["status"]["type"]["shortDetail"] = true;
    filter["events"][0]["status"]["type"]["detail"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["homeAway"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["score"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["team"]["abbreviation"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["team"]["location"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["team"]["logo"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["team"]["logos"][0]["href"] = true;
    filter["events"][0]["competitions"][0]["venue"]["address"]["city"] = true;
    filter["events"][0]["competitions"][0]["situation"]["outs"] = true;
    filter["events"][0]["competitions"][0]["situation"]["onFirst"] = true;
    filter["events"][0]["competitions"][0]["situation"]["onSecond"] = true;
    filter["events"][0]["competitions"][0]["situation"]["onThird"] = true;

    JsonDocument doc;
    if (deserializeJson(doc, payload, DeserializationOption::Filter(filter), DeserializationOption::NestingLimit(25))) return;

    JsonArray evArr = doc["events"].as<JsonArray>();
    for (JsonObject ev : evArr) {
        if (*cnt >= MAX_DAILY_EVENTS) break;
        const char* st = ev["status"]["type"]["state"] | "";
        bool live = (strcmp(st, "in") == 0);
        bool pre  = (strcmp(st, "pre") == 0);
        bool final = (strcmp(st, "post") == 0);
        if (!live && !pre && !final) continue;

        char awy[6] = "AWY";
        char hme[6] = "HME";
        int aScr = 0;
        int hScr = 0;
        char awayLogo[180] = "";
        char homeLogo[180] = "";
        char homeCity[32] = "";

        JsonArray cArr = ev["competitions"].as<JsonArray>();
        if (cArr.size() == 0) continue;
        const char* venueCity = cArr[0]["venue"]["address"]["city"] | "";
        JsonArray compArr = cArr[0]["competitors"].as<JsonArray>();

        for (JsonObject c : compArr) {
            const char* side = c["homeAway"] | "";
            const char* ab   = c["team"]["abbreviation"] | "";
            const char* logo = c["team"]["logo"] | "";
            if (!logo[0]) logo = c["team"]["logos"][0]["href"] | "";
            int sc = atoi(c["score"] | "0");
            if (strcmp(side, "away") == 0) {
                strlcpy(awy, ab, sizeof(awy));
                strlcpy(awayLogo, logo, sizeof(awayLogo));
                aScr = sc;
            } else if (strcmp(side, "home") == 0) {
                strlcpy(hme, ab, sizeof(hme));
                strlcpy(homeLogo, logo, sizeof(homeLogo));
                strlcpy(homeCity, venueCity[0] ? venueCity : (c["team"]["location"] | ""), sizeof(homeCity));
                hScr = sc;
            }
        }

        if (final) {
            char perBuf[8];
            int finalPeriod = ev["status"]["period"] | 4;
            strlcpy(perBuf, (strcmp(league, "NBA") == 0 && finalPeriod > 4) ? "OT" : "FINAL", sizeof(perBuf));
            addSportsFeedEntry(arr, cnt, league, false, awy, hme, aScr, hScr, perBuf, "FINAL", awayLogo, homeLogo, homeCity, ev["id"] | "");
        } else if (live) {
            int p = ev["status"]["period"] | 1;
            char perBuf[8];
            if (strcmp(league, "MLB") == 0) snprintf(perBuf, sizeof(perBuf), "I%d", p);
            else if (p > 4) strlcpy(perBuf, "OT", sizeof(perBuf));
            else snprintf(perBuf, sizeof(perBuf), "Q%d", p);
            const char* clockText = ev["status"]["displayClock"] | "0:00";
            if (strcmp(league, "NBA") == 0) {
                const char* statusShort = ev["status"]["type"]["shortDetail"] | "";
                const char* statusDetail = ev["status"]["type"]["detail"] | "";
                if (containsIgnoreCase(statusShort, "half") || containsIgnoreCase(statusDetail, "half"))
                    clockText = "HALF";
            }
            if (strcmp(league, "MLB") == 0) {
                clockText = ev["status"]["type"]["shortDetail"] | "";
                if (!clockText[0]) clockText = ev["status"]["type"]["detail"] | "LIVE";
            }
            addSportsFeedEntry(arr, cnt, league, true, awy, hme, aScr, hScr, perBuf, clockText, awayLogo, homeLogo, homeCity, ev["id"] | "");
            if (strcmp(league, "MLB") == 0) {
                JsonObject situation = cArr[0]["situation"];
                SportsFeedEntry& entry = arr[*cnt - 1];
                entry.outs = situation["outs"] | 0;
                entry.topInning = strncmp(clockText, "Top", 3) == 0;
                if (!(situation["onFirst"].isNull())) entry.occupiedBases |= 0x01;
                if (!(situation["onSecond"].isNull())) entry.occupiedBases |= 0x02;
                if (!(situation["onThird"].isNull())) entry.occupiedBases |= 0x04;
            }
        } else {
            char startBuf[10];
            formatLocalStartFromIsoUtc(ev["date"] | "", startBuf, sizeof(startBuf));
            addSportsFeedEntry(arr, cnt, league, false, awy, hme, 0, 0, "PRE", startBuf, awayLogo, homeLogo, homeCity, ev["id"] | "");
        }
    }
}

void fetchAdditionalSports() {
    static SportsFeedEntry entries[MAX_DAILY_EVENTS];
    int count = 0;

    // Include NHL & NFL already parsed for upper screen
    for (int i = 0; i < upperGameCount && count < MAX_DAILY_EVENTS; i++) {
        const UpperGameItem& u = upperGames[i];
        const char* lg = (u.sport == SPORT_UPPER_NHL) ? "NHL" : "NFL";
        addSportsFeedEntry(entries, &count, lg, u.isLive, u.awayAbbr, u.homeAbbr,
                       u.awayScore, u.homeScore, u.periodStr, u.clockOrStartStr, u.awayLogoUrl, u.homeLogoUrl, u.homeCity, u.gameId);
    }

    const int additionalStart = count;
    collectEspnLeagueEvents("NBA", "https://site.api.espn.com/apis/site/v2/sports/basketball/nba/scoreboard", entries, &count);
    collectEspnLeagueEvents("MLB", "https://site.api.espn.com/apis/site/v2/sports/baseball/mlb/scoreboard", entries, &count);

    for (int i = additionalStart; i < count && upperGameCount < MAX_UPPER_GAMES; i++) {
        UpperGameItem item = {};
        item.sport = strcmp(entries[i].league, "NBA") == 0 ? SPORT_UPPER_NBA : SPORT_UPPER_MLB;
        item.isLive = entries[i].isLive;
        item.isFinal = strcmp(entries[i].periodStr, "FINAL") == 0 || strcmp(entries[i].periodStr, "OT") == 0;
        strlcpy(item.gameId, entries[i].gameId, sizeof(item.gameId));
        strlcpy(item.awayAbbr, entries[i].awayAbbr, sizeof(item.awayAbbr));
        strlcpy(item.homeAbbr, entries[i].homeAbbr, sizeof(item.homeAbbr));
        item.awayScore = entries[i].awayScore;
        item.homeScore = entries[i].homeScore;
        strlcpy(item.periodStr, entries[i].periodStr, sizeof(item.periodStr));
        strlcpy(item.clockOrStartStr, entries[i].clockOrStartStr, sizeof(item.clockOrStartStr));
        strlcpy(item.awayLogoUrl, entries[i].awayLogoUrl, sizeof(item.awayLogoUrl));
        strlcpy(item.homeLogoUrl, entries[i].homeLogoUrl, sizeof(item.homeLogoUrl));
        strlcpy(item.homeCity, entries[i].homeCity, sizeof(item.homeCity));
        item.occupiedBases = entries[i].occupiedBases;
        item.outs = entries[i].outs;
        item.topInning = entries[i].topInning;
        snprintf(item.detailStr, sizeof(item.detailStr), "%s %s", entries[i].league,
                 item.isFinal ? "FINAL" : item.isLive ? "LIVE" : "PREGAME");
        upperGames[upperGameCount++] = item;
    }
    Serial.printf("Today's sports screens -> %d events\n", upperGameCount);
}

void fetchF1Leaderboard() {
    if (WiFi.status() != WL_CONNECTED) return;
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    String url = "https://site.api.espn.com/apis/site/v2/sports/racing/f1/scoreboard";
    struct tm now;
    if (getLocalTime(&now, 10)) {
        char dateParam[24];
        snprintf(dateParam, sizeof(dateParam), "?dates=%04d%02d%02d", now.tm_year + 1900, now.tm_mon + 1, now.tm_mday);
        url += dateParam;
    }
    if (!http.begin(client, url)) return;
    http.addHeader("User-Agent", "ESP32S3");
    int code = http.GET();
    if (code != HTTP_CODE_OK) { http.end(); return; }
    JsonDocument filter;
    filter["events"][0]["name"] = true;
    filter["events"][0]["status"]["type"]["state"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["athlete"]["displayName"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["team"]["displayName"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["score"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["status"]["position"]["displayName"] = true;
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, http.getString(), DeserializationOption::Filter(filter), DeserializationOption::NestingLimit(25));
    http.end();
    if (err) return;
    JsonArray events = doc["events"].as<JsonArray>();
    f1RowCount = 0;
    if (events.size() == 0) return;
    JsonObject selectedEvent = events[0];
    for (JsonObject event : events) {
        const char* state = event["status"]["type"]["state"] | "";
        if (strcmp(state, "in") == 0) { selectedEvent = event; break; }
    }
    JsonArray competitors = selectedEvent["competitions"][0]["competitors"].as<JsonArray>();
    for (JsonObject c : competitors) {
        if (f1RowCount >= 3) break;
        const char* name = c["athlete"]["displayName"] | nullptr;
        if (!name || !name[0]) name = c["team"]["displayName"] | "DRIVER";
        const char* score = c["score"] | "-";
        const char* position = c["status"]["position"]["displayName"] | "";
        snprintf(f1Rows[f1RowCount], sizeof(f1Rows[f1RowCount]), "%s %.10s %s", position, name, score);
        f1RowCount++;
    }
    if (f1RowCount > 0 && upperGameCount < MAX_UPPER_GAMES) {
        UpperGameItem item = {};
        item.sport = SPORT_UPPER_F1;
        strlcpy(item.awayAbbr, "F1", sizeof(item.awayAbbr));
        strlcpy(item.homeAbbr, "RACE", sizeof(item.homeAbbr));
        upperGames[upperGameCount++] = item;
    }
}

void drawBaseDiamond(uint8_t occupiedBases) {
    uint16_t baseOff = dma_display->color565(100, 100, 100);
    uint16_t baseOn = dma_display->color565(255, 215, 0);
    const int cx = 56, cy = 22, half = 4;
    dma_display->drawLine(cx, cy - half, cx + half, cy, baseOff);
    dma_display->drawLine(cx + half, cy, cx, cy + half, baseOff);
    dma_display->drawLine(cx, cy + half, cx - half, cy, baseOff);
    dma_display->drawLine(cx - half, cy, cx, cy - half, baseOff);
    const int bx[3] = {cx + half, cx, cx - half};
    const int by[3] = {cy, cy - half, cy};
    const uint8_t mask[3] = {0x01, 0x02, 0x04};
    for (int i = 0; i < 3; i++) {
        uint16_t color = (occupiedBases & mask[i]) ? baseOn : baseOff;
        dma_display->fillRect(bx[i] - 1, by[i] - 1, 3, 3, color);
    }
}

void drawBasketballGameScreen(const UpperGameItem& g) {
    uint16_t white = dma_display->color565(240, 240, 240);
    uint16_t gold = dma_display->color565(255, 205, 25);
    uint16_t border = dma_display->color565(120, 135, 155);
    dma_display->drawRect(0, 0, 64, 32, border);
    dma_display->drawFastHLine(1, 10, 62, border);
    dma_display->drawFastHLine(1, 20, 62, border);

    drawGameTeamMark(2, 1, g, true);
    drawTeamAbbrBadge(12, 1, g.sport, g.awayAbbr);
    drawGameTeamMark(2, 11, g, false);
    drawTeamAbbrBadge(12, 11, g.sport, g.homeAbbr);

    if (g.isLive || g.isFinal) {
        char away[6], home[6];
        snprintf(away, sizeof(away), "%d", g.awayScore);
        snprintf(home, sizeof(home), "%d", g.homeScore);
        dma_display->setTextColor(gold);
        dma_display->setCursor(45, 1);
        dma_display->print(away);
        dma_display->setCursor(45, 11);
        dma_display->print(home);
    }

    dma_display->setTextColor(white);
    dma_display->setCursor(3, 22);
    if (g.isFinal) dma_display->print("FINAL");
    else if (g.isLive) {
        dma_display->print(g.periodStr);
        dma_display->print(" ");
        dma_display->print(g.clockOrStartStr);
    } else {
        dma_display->print("VS ");
        dma_display->print(g.clockOrStartStr);
    }
}

void drawBaseballGameScreen(const UpperGameItem& g) {
    uint16_t white = dma_display->color565(240, 240, 240);
    uint16_t gold = dma_display->color565(255, 205, 25);
    uint16_t border = dma_display->color565(90, 100, 115);
    dma_display->drawFastHLine(0, 10, 64, border);
    dma_display->drawFastHLine(0, 20, 64, border);

    drawGameTeamMark(1, 1, g, true);
    drawTeamAbbrBadge(10, 1, g.sport, g.awayAbbr);
    drawGameTeamMark(1, 11, g, false);
    drawTeamAbbrBadge(10, 11, g.sport, g.homeAbbr);

    if (g.isLive || g.isFinal) {
        char away[6], home[6];
        snprintf(away, sizeof(away), "%d", g.awayScore);
        snprintf(home, sizeof(home), "%d", g.homeScore);
        dma_display->setTextColor(gold);
        dma_display->setCursor(31, 1);
        dma_display->print(away);
        dma_display->setCursor(31, 11);
        dma_display->print(home);
    } else {
        dma_display->setTextColor(white);
        dma_display->setCursor(31, 1);
        dma_display->print("VS");
    }

    dma_display->setTextColor(g.isLive ? gold : white);
    dma_display->setCursor(0, 22);
    if (g.isFinal) dma_display->print("FINAL");
    else if (g.isLive) {
        dma_display->print(g.topInning ? "TOP " : "BOT ");
        dma_display->print(g.periodStr[1] ? g.periodStr + 1 : "1");
        dma_display->setCursor(34, 22);
        dma_display->printf("%dO", g.outs);
        drawBaseDiamond(g.occupiedBases);
    } else {
        dma_display->print("PRE ");
        dma_display->print(g.clockOrStartStr);
    }
}

void drawNflGameScreen(const UpperGameItem& g) {
    uint16_t white = dma_display->color565(245, 245, 245);
    uint16_t awayColor = dma_display->color565(getTeamVisualStyle(SPORT_UPPER_NFL, g.awayAbbr).r1,
                                                getTeamVisualStyle(SPORT_UPPER_NFL, g.awayAbbr).g1,
                                                getTeamVisualStyle(SPORT_UPPER_NFL, g.awayAbbr).b1);
    uint16_t homeColor = dma_display->color565(getTeamVisualStyle(SPORT_UPPER_NFL, g.homeAbbr).r1,
                                                getTeamVisualStyle(SPORT_UPPER_NFL, g.homeAbbr).g1,
                                                getTeamVisualStyle(SPORT_UPPER_NFL, g.homeAbbr).b1);
    bool awayLoaded = cachedTeamLogoMatches(g, true);
    bool homeLoaded = cachedTeamLogoMatches(g, false);
    if (awayLoaded) drawCachedTeamLogo(3, 0, cachedAwayLogo);
    else drawTeamCrest8x8(9, 4, g.sport, g.awayAbbr);
    if (homeLoaded) drawCachedTeamLogo(41, 0, cachedHomeLogo);
    else drawTeamCrest8x8(47, 4, g.sport, g.homeAbbr);

    dma_display->setTextSize(1);
    char footer[20];
    if (g.isLive || g.isFinal) {
        char awayLine[12], homeLine[12];
        snprintf(awayLine, sizeof(awayLine), "%s %d", g.awayAbbr, g.awayScore);
        snprintf(homeLine, sizeof(homeLine), "%s %d", g.homeAbbr, g.homeScore);
        dma_display->setTextColor(awayColor);
        dma_display->setCursor(1, 18);
        dma_display->print(awayLine);
        dma_display->setTextColor(homeColor);
        dma_display->setCursor(max(0, 64 - (int)strlen(homeLine) * 6), 18);
        dma_display->print(homeLine);
        if (g.isFinal) strlcpy(footer, "FINAL", sizeof(footer));
        else snprintf(footer, sizeof(footer), "%s %s", g.periodStr, g.clockOrStartStr);
    } else {
        dma_display->setTextColor(awayColor);
        dma_display->setCursor(7, 18);
        dma_display->print(g.awayAbbr);
        dma_display->setTextColor(white);
        dma_display->setCursor(28, 18);
        dma_display->print("VS");
        dma_display->setTextColor(homeColor);
        dma_display->setCursor(42, 18);
        dma_display->print(g.homeAbbr);
        snprintf(footer, sizeof(footer), "%s %s", g.startDayStr[0] ? g.startDayStr : "NFL", g.clockOrStartStr);
    }
    int textWidth = strlen(footer) * 6;
    dma_display->setTextColor(white);
    dma_display->setCursor(max(0, (64 - textWidth) / 2), 26);
    dma_display->print(footer);
}

void drawCenteredGameLine(const char* text, int y, uint16_t color) {
    int width = (int)strlen(text) * 6;
    dma_display->setTextColor(color);
    dma_display->setCursor(max(0, (64 - width) / 2), y);
    dma_display->print(text);
}

const char* weatherLabel(int code);
bool getHomeTeamTemperature(const char* city, int& temperatureC);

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
        drawCenteredGameLine(g.clockOrStartStr, 8, white);
        const char* eventText = g.sport == SPORT_UPPER_NFL ? "KICK OFF" :
                                g.sport == SPORT_UPPER_NHL ? "PUCK DROP" :
                                g.sport == SPORT_UPPER_NBA ? "TIP OFF" : "1ST PITCH";
        drawCenteredGameLine(eventText, 16, white);
    } else {
        char scoreLine[16];
        snprintf(scoreLine, sizeof(scoreLine), "%d - %d", g.awayScore, g.homeScore);
        drawCenteredGameLine(scoreLine, 8, gold);
        if (g.isLive && g.sport == SPORT_UPPER_NFL) {
            if (g.awayPossession) drawFootballPossessionIcon(4, 10);
            else if (g.homePossession) drawFootballPossessionIcon(57, 10);
        }
        if (g.isFinal) {
            drawCenteredGameLine(strcmp(g.periodStr, "OT") == 0 ? "FINAL -OT" : "FINAL", 16, white);
        } else if (g.sport == SPORT_UPPER_MLB) {
            char inningLine[16];
            snprintf(inningLine, sizeof(inningLine), "%s %s", g.topInning ? "TOP" : "BOT",
                     g.periodStr[1] ? g.periodStr + 1 : "1");
            drawCenteredGameLine(inningLine, 16, gold);
        } else {
            if (strcmp(g.clockOrStartStr, "HALF") == 0 || strcmp(g.clockOrStartStr, "INT") == 0) {
                drawCenteredGameLine(g.clockOrStartStr, 16, gold);
            } else {
                char timerLine[20];
                snprintf(timerLine, sizeof(timerLine), "%s %s", g.periodStr, g.clockOrStartStr);
                drawCenteredGameLine(timerLine, 16, gold);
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
    for (int i = 0; i < upperGameCount; ++i) {
        UpperGameItem game = upperGames[i];
        if (game.isFinal && hasSportsTicker(game.sport)) {
            FinalGameRecord* record = findFinalGameRecord(game);
            if (!record && finalGameRecordCount < MAX_UPPER_GAMES) {
                record = &finalGameRecords[finalGameRecordCount++];
                memset(record, 0, sizeof(*record));
                record->sport = game.sport;
                makeFinalGameKey(game, record->gameId, sizeof(record->gameId));
                record->firstFinalSeenAt = now;
            }
            if (record) {
                record->game = game;
                if (now - record->firstFinalSeenAt < FINAL_SCREEN_DURATION_SECONDS)
                    upperGames[writeIndex++] = game;
            }
        } else {
            upperGames[writeIndex++] = game;
        }
    }
    upperGameCount = writeIndex;
    if (upperGameCount > 0) upperGameIndex %= upperGameCount;
    else upperGameIndex = 0;

    for (int i = 0; i < finalGameRecordCount;) {
        if (now - finalGameRecords[i].firstFinalSeenAt >= FINAL_TICKER_RETENTION_SECONDS) {
            for (int j = i + 1; j < finalGameRecordCount; ++j) finalGameRecords[j - 1] = finalGameRecords[j];
            --finalGameRecordCount;
        } else {
            ++i;
        }
    }
}

static bool fetchStockQuote(const char* symbol, double& price) {
    if (WiFi.status() != WL_CONNECTED) return false;
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.setTimeout(5000);
    char url[180];
    snprintf(url, sizeof(url), "https://query1.finance.yahoo.com/v8/finance/chart/%s?range=1d&interval=1d", symbol);
    if (!http.begin(client, url)) return false;
    http.addHeader("User-Agent", "Mozilla/5.0 (ESP32-S3; sports-weather-display)");
    int code = http.GET();
    if (code != HTTP_CODE_OK) {
        Serial.printf("%s quote HTTP code: %d\n", symbol, code);
        http.end();
        return false;
    }

    JsonDocument filter;
    filter["chart"]["result"][0]["meta"]["regularMarketPrice"] = true;
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
    http.end();
    if (err) {
        Serial.printf("%s quote JSON error: %s\n", symbol, err.c_str());
        return false;
    }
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

void buildSportsTicker() {
    size_t used = 0;
    if (suncorPriceValid) used = snprintf(defaultTicker, sizeof(defaultTicker), "SU %.2f CAD", suncorPrice);
    else used = snprintf(defaultTicker, sizeof(defaultTicker), "SU -- CAD");
    if (mtyPriceValid && used < sizeof(defaultTicker))
        used += snprintf(defaultTicker + used, sizeof(defaultTicker) - used, " | MTY %.2f CAD", mtyPrice);
    else if (used < sizeof(defaultTicker))
        used += snprintf(defaultTicker + used, sizeof(defaultTicker) - used, " | MTY -- CAD");
    if (used < sizeof(defaultTicker))
        used += snprintf(defaultTicker + used, sizeof(defaultTicker) - used, " | CALGARY");
    for (int i = 0; i < forecastDayCount && used < sizeof(defaultTicker); ++i) {
        used += snprintf(defaultTicker + used, sizeof(defaultTicker) - used, " %s %d/%d",
                         forecastDays[i], forecastHighs[i], forecastLows[i]);
    }

    strlcpy(sportsTicker, defaultTicker, sizeof(sportsTicker));
    used = strlen(sportsTicker);
    const time_t now = time(nullptr);
    for (int i = 0; i < finalGameRecordCount && used < sizeof(sportsTicker); ++i) {
        const FinalGameRecord& record = finalGameRecords[i];
        if (now < record.firstFinalSeenAt || now - record.firstFinalSeenAt < FINAL_SCREEN_DURATION_SECONDS ||
            !hasSportsTicker(record.sport)) continue;
        const char* league = record.sport == SPORT_UPPER_NFL ? "NFL" :
                             record.sport == SPORT_UPPER_NHL ? "NHL" :
                             record.sport == SPORT_UPPER_NBA ? "NBA" : "MLB";
        char event[96];
        snprintf(event, sizeof(event), " | %s %s %d vs %s %d %s", league,
                 record.game.awayAbbr, record.game.awayScore,
                 record.game.homeAbbr, record.game.homeScore,
                 strcmp(record.game.periodStr, "OT") == 0 ? "F-OT" : "F");
        size_t eventLen = strlen(event);
        if (used + eventLen >= sizeof(sportsTicker) - 1) break;
        memcpy(sportsTicker + used, event, eventLen);
        used += eventLen;
        sportsTicker[used] = '\0';
    }
    sportsTickerPixelWidth = (int)strlen(sportsTicker) * 6;
}

void drawSportsTicker() {
    dma_display->fillRect(0, 24, PANEL_RES_X, 8, 0);
    dma_display->setTextSize(1);
    dma_display->setTextWrap(false);
    dma_display->setTextColor(dma_display->color565(255, 210, 20));
    dma_display->setCursor(sportsTickerX, 24);
    dma_display->print(sportsTicker);
}

void drawUpperSportsScreen() {
    if (upperGameCount <= 0) {
        dma_display->fillScreen(0);
        dma_display->setTextSize(1);
        dma_display->setTextWrap(false);
        dma_display->setTextColor(dma_display->color565(255, 180, 0));
        dma_display->setCursor(1, 13);
        dma_display->print("NO GAMES TODAY");
        drawSportsTicker();
        return;
    }

    const UpperGameItem& g = upperGames[upperGameIndex % upperGameCount];
    dma_display->fillScreen(0);
    dma_display->setTextSize(1);
    dma_display->setTextWrap(false);
    if (g.sport == SPORT_UPPER_NFL || g.sport == SPORT_UPPER_NHL ||
        g.sport == SPORT_UPPER_NBA || g.sport == SPORT_UPPER_MLB) {
        drawTeamGameScreen(g);
        drawSportsTicker();
        return;
    }
    if (g.sport == SPORT_UPPER_F1) {
        dma_display->setTextColor(dma_display->color565(255, 60, 40));
        dma_display->setCursor(0, 0);
        dma_display->print("F1 RACE LEADERS");
        dma_display->setTextColor(dma_display->color565(255, 255, 255));
        for (int i = 0; i < f1RowCount && i < 2; i++) {
            dma_display->setCursor(0, 8 + i * 8);
            dma_display->print(f1Rows[i]);
        }
        drawSportsTicker();
        return;
    }
    uint16_t scoreYellow = dma_display->color565(255, 215, 0);
    uint16_t white = dma_display->color565(255, 255, 255);
    uint16_t cyan = dma_display->color565(0, 210, 255);
    uint16_t rowRule = dma_display->color565(35, 50, 65);
    dma_display->drawFastHLine(0, 8, 64, rowRule);
    dma_display->drawFastHLine(0, 16, 64, rowRule);
    dma_display->drawFastHLine(0, 24, 64, rowRule);

    // Away 8x8 crest + primary-colored abbreviation pill
    drawGameTeamMark(0, 0, g, true);
    drawTeamAbbrBadge(9, 0, g.sport, g.awayAbbr);

    // Home 8x8 crest + primary-colored abbreviation pill
    drawGameTeamMark(0, 8, g, false);
    drawTeamAbbrBadge(9, 8, g.sport, g.homeAbbr);

    if (g.isLive || g.isFinal) {
        // Live scores + period/quarter + time remaining
        char aBuf[6];
        char hBuf[6];
        snprintf(aBuf, sizeof(aBuf), "%d", g.awayScore);
        snprintf(hBuf, sizeof(hBuf), "%d", g.homeScore);

        dma_display->setTextColor(scoreYellow);
        dma_display->setCursor(28, 1);
        dma_display->print(aBuf);
        dma_display->setCursor(28, 9);
        dma_display->print(hBuf);

        // NFL possession ball indicator
        if (g.sport == SPORT_UPPER_NFL) {
            if (g.awayPossession) {
                drawFootballPossessionIcon(24, 1);
            } else if (g.homePossession) {
                drawFootballPossessionIcon(24, 9);
            }
        }

        dma_display->setTextColor(cyan);
        dma_display->setCursor(46, 1);
        dma_display->print(g.isFinal ? "FIN" : g.periodStr);

    } else {
        // Not active / pregame: show matchup + game start time
        dma_display->setTextColor(white);
        dma_display->setCursor(28, 1);
        dma_display->print("VS");

        dma_display->setTextColor(cyan);
        dma_display->setCursor(34, 9);
        dma_display->print(g.clockOrStartStr);
    }

    const char* league = g.sport == SPORT_UPPER_NHL ? "NHL" :
                         g.sport == SPORT_UPPER_NFL ? "NFL" :
                         g.sport == SPORT_UPPER_NBA ? "NBA" :
                         g.sport == SPORT_UPPER_MLB ? "MLB" : "F1";
    const char* state = g.isFinal ? "FINAL" : g.isLive ? "LIVE" : "PRE";
    char statusLine[16];
    snprintf(statusLine, sizeof(statusLine), "%s %s", league, state);
    dma_display->setTextColor(dma_display->color565(255, 100, 30));
    dma_display->setCursor(1, 17);
    dma_display->print(statusLine);

    dma_display->setCursor(1, 25);
    dma_display->setTextColor(cyan);
    if (g.isLive && g.sport == SPORT_UPPER_NFL) {
        char gameLine[20];
        snprintf(gameLine, sizeof(gameLine), "%s %s", g.clockOrStartStr, g.detailStr);
        dma_display->print(gameLine);
    } else if (g.isLive && g.sport == SPORT_UPPER_NHL) {
        dma_display->print(g.clockOrStartStr);
        dma_display->print(" SOG");
    } else if (g.isLive) {
        dma_display->print(g.clockOrStartStr);
    } else if (g.isFinal) {
        dma_display->print("POST GAME");
    } else {
        dma_display->print(g.clockOrStartStr);
    }
}

void fetchWeather() {
    if (WiFi.status() != WL_CONNECTED) return;
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    const char* url = "https://api.open-meteo.com/v1/forecast?latitude=51.0447&longitude=-114.0719&current=temperature_2m,relative_humidity_2m,weather_code,wind_speed_10m&daily=weather_code,temperature_2m_max,temperature_2m_min&forecast_days=4&timezone=America%2FEdmonton";
    if (!http.begin(client, url)) return;
    int code = http.GET();
    if (code != HTTP_CODE_OK) { http.end(); return; }
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, http.getString(), DeserializationOption::NestingLimit(15));
    http.end();
    if (err) return;
    weatherAvailable = true;
    int wc = doc["current"]["weather_code"] | 0;
    currentWeatherCode = wc;
    currentTempC = (int)round((float)(doc["current"]["temperature_2m"] | 0.0));
    currentHumidity = doc["current"]["relative_humidity_2m"] | 0;
    currentWind = (int)round((float)(doc["current"]["wind_speed_10m"] | 0.0));
    const char* dayNames[] = {"SU", "MO", "TU", "WE", "TH", "FR", "SA"};
    auto weekdayFromIso = [](const char* isoDate) -> int {
        if (!isoDate || strlen(isoDate) < 10) return 0;
        int y = atoi(isoDate), m = atoi(isoDate + 5), d = atoi(isoDate + 8);
        static const int offsets[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
        if (m < 3) y--;
        return (y + y / 4 - y / 100 + y / 400 + offsets[m - 1] + d) % 7;
    };
    JsonArray codes = doc["daily"]["weather_code"].as<JsonArray>();
    JsonArray highs = doc["daily"]["temperature_2m_max"].as<JsonArray>();
    JsonArray lows = doc["daily"]["temperature_2m_min"].as<JsonArray>();
    JsonArray dates = doc["daily"]["time"].as<JsonArray>();
    forecastDayCount = min(4, (int)codes.size());
    for (int i = 0; i < forecastDayCount; i++) {
        forecastCodes[i] = codes[i] | 0;
        forecastHighs[i] = (int)round((float)(highs[i] | 0.0));
        forecastLows[i] = (int)round((float)(lows[i] | 0.0));
        const char* date = dates[i] | "";
        if (i == 0) strlcpy(forecastDays[i], "TD", sizeof(forecastDays[i]));
        else strlcpy(forecastDays[i], dayNames[weekdayFromIso(date)], sizeof(forecastDays[i]));
    }
}

static String encodeUrlComponent(const char* input) {
    static const char hex[] = "0123456789ABCDEF";
    String encoded;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(input); *p; ++p) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            encoded += (char)c;
        } else {
            encoded += '%';
            encoded += hex[c >> 4];
            encoded += hex[c & 0x0F];
        }
    }
    return encoded;
}

bool getHomeTeamTemperature(const char* city, int& temperatureC) {
    if (!city || !city[0] || WiFi.status() != WL_CONNECTED) {
        Serial.printf("Home WX unavailable: city='%s' wifi=%d\n", city ? city : "<null>", WiFi.status());
        return false;
    }
    unsigned long now = millis();
    HomeWeatherCacheEntry* entry = nullptr;
    for (int i = 0; i < homeWeatherCacheCount; i++) {
        if (strcmp(homeWeatherCache[i].city, city) == 0) { entry = &homeWeatherCache[i]; break; }
    }
    if (!entry) {
        if (homeWeatherCacheCount < MAX_DAILY_EVENTS) entry = &homeWeatherCache[homeWeatherCacheCount++];
        else entry = &homeWeatherCache[0];
        memset(entry, 0, sizeof(*entry));
        strlcpy(entry->city, city, sizeof(entry->city));
    }
    if (entry->weatherValid && now - entry->lastAttemptMs < 900000UL) {
        temperatureC = entry->temperatureC;
        Serial.printf("Home WX cache: %s %dC\n", city, temperatureC);
        return true;
    }
    if (entry->lastAttemptMs && now - entry->lastAttemptMs < (entry->weatherValid ? 900000UL : 300000UL))
        return false;
    entry->lastAttemptMs = now;

    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.setTimeout(4000);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

    if (!entry->coordinatesValid) {
        String geocodeUrl = "https://geocoding-api.open-meteo.com/v1/search?name=";
        geocodeUrl += encodeUrlComponent(city);
        geocodeUrl += "&count=1&language=en&format=json";
        if (!http.begin(client, geocodeUrl)) return false;
        http.addHeader("User-Agent", "ESP32S3");
        int geoCode = http.GET();
        if (geoCode != HTTP_CODE_OK) { Serial.printf("Home WX geocode HTTP %d for %s\n", geoCode, city); http.end(); return false; }
        String geoPayload = http.getString();
        http.end();
        JsonDocument geoDoc;
        DeserializationError geoErr = deserializeJson(geoDoc, geoPayload);
        if (geoErr) { Serial.printf("Home WX geocode JSON error for %s: %s\n", city, geoErr.c_str()); return false; }
        JsonArray results = geoDoc["results"].as<JsonArray>();
        if (results.size() == 0) { Serial.printf("Home WX city not found: %s\n", city); return false; }
        entry->latitude = results[0]["latitude"] | 0.0;
        entry->longitude = results[0]["longitude"] | 0.0;
        entry->coordinatesValid = true;
        Serial.printf("Home WX geocoded %s: %.4f, %.4f\n", city, entry->latitude, entry->longitude);
    }

    char weatherUrl[220];
    snprintf(weatherUrl, sizeof(weatherUrl),
             "https://api.open-meteo.com/v1/forecast?latitude=%.5f&longitude=%.5f&current=temperature_2m&timezone=auto",
             entry->latitude, entry->longitude);
    if (!http.begin(client, weatherUrl)) return false;
    http.addHeader("User-Agent", "ESP32S3");
    int weatherCode = http.GET();
    if (weatherCode != HTTP_CODE_OK) { Serial.printf("Home WX forecast HTTP %d for %s\n", weatherCode, city); http.end(); return false; }
    String weatherPayload = http.getString();
    http.end();
    JsonDocument weatherDoc;
    DeserializationError weatherErr = deserializeJson(weatherDoc, weatherPayload);
    if (weatherErr) { Serial.printf("Home WX forecast JSON error for %s: %s\n", city, weatherErr.c_str()); return false; }
    JsonVariantConst temperature = weatherDoc["current"]["temperature_2m"];
    if (temperature.isNull()) { Serial.printf("Home WX temp missing for %s\n", city); return false; }
    entry->temperatureC = (int)round((float)(temperature | 0.0));
    entry->weatherValid = true;
    temperatureC = entry->temperatureC;
    Serial.printf("Home WX result: %s %dC\n", city, temperatureC);
    return true;
}

void drawCenteredText(const char* text, uint16_t color, int16_t y) {
    int16_t width = (int16_t)strlen(text) * 6;
    int16_t x = (PANEL_RES_X - width) / 2;
    dma_display->setTextColor(color);
    dma_display->setCursor(max<int16_t>(0, x), y);
    dma_display->print(text);
}

const char* weatherLabel(int code) {
    if (code == 0) return "CLEAR";
    if (code <= 2) return "PART";
    if (code == 3) return "CLOUD";
    if (code <= 48) return "FOG";
    if (code <= 67) return "RAIN";
    if (code <= 77) return "SNOW";
    if (code <= 82) return "SHOWR";
    if (code <= 86) return "SNOW";
    return "STORM";
}

void drawWeatherIcon(int cx, int cy, int code, int scale) {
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
        int sr = scale;
        dma_display->fillCircle(cx - (cloudy ? 2 * scale : 0), cy - scale, sr, sun);
        int sx = cx - (cloudy ? 2 * scale : 0);
        for (int d = -2; d <= 2; d += 4) {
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
        if (forecastDayCount == 0) {
            drawCenteredText("NO DATA", white, 12);
            return;
        }
        for (int x = 16; x < 64; x += 16) {
            dma_display->drawFastVLine(x, 0, 32, dma_display->color565(30, 45, 60));
        }
        for (int i = 0; i < forecastDayCount; i++) {
            int cx = 8 + i * 16;
            dma_display->setTextColor(white);
            dma_display->setCursor(cx - 6, 0);
            dma_display->print(forecastDays[i]);
            drawWeatherIcon(cx, 13, forecastCodes[i], 1);
            char high[5], low[5];
            snprintf(high, sizeof(high), "%d", forecastHighs[i]);
            snprintf(low, sizeof(low), "%d", forecastLows[i]);
            drawTinyText(high, cx - ((int)strlen(high) * 4 - 1) / 2, 20, gold);
            drawTinyText(low, cx - ((int)strlen(low) * 4 - 1) / 2, 26, cyan);
        }
        return;
    }

    dma_display->fillRect(0, 0, 64, 7, dma_display->color565(10, 25, 40));
    drawCenteredText("CALGARY", white, 0);
    char timeText[12] = "--:--";
    formatCalgaryCurrentTime(timeText, sizeof(timeText));
    drawCenteredText(timeText, white, 8);

    if (!weatherAvailable) {
        drawCenteredText("NO DATA", white, 19);
        return;
    }

    drawLargeTemperature(currentTempC, 1, 16, white);
    drawWeatherIcon(53, 21, currentWeatherCode, 1);

    char infoLine[20];
    snprintf(infoLine, sizeof(infoLine), "H%d%% W%d", currentHumidity, currentWind);
    int infoWidth = (int)strlen(infoLine) * 4 - 1;
    drawTinyText(infoLine, max(0, (64 - infoWidth) / 2), 27, cyan);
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
   configTzTime("MST7MDT,M3.2.0,M11.1.0", "pool.ntp.org", "time.nist.gov");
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

    HUB75_I2S_CFG::i2s_pins _pins = {
        R1_PIN, G1_PIN, B1_PIN,
        R2_PIN, G2_PIN, B2_PIN,
        A_PIN,  B_PIN,  C_PIN,  D_PIN, E_PIN,
        LAT_PIN, OE_PIN, CLK_PIN
    };

    HUB75_I2S_CFG mxconfig(
        PANEL_RES_X,
        PANEL_RES_Y,
        PANEL_CHAIN,
        _pins
    );

    mxconfig.clkphase = true;
    mxconfig.i2sspeed = HUB75_I2S_CFG::HZ_10M;
    mxconfig.double_buff = false;

    dma_display = new MatrixPanel_I2S_DMA(mxconfig);
    if (!dma_display->begin()) {
        Serial.println("ERROR: HUB75 DMA allocation failed!");
        while (true) {
            delay(1000);
        }
    }

    // Cap brightness at 50/255 during USB bench testing
    dma_display->setBrightness8(50);
    dma_display->clearScreen();
fetchUpperNhlAndNflGames();
fetchWeather();
fetchAdditionalSports();
fetchF1Leaderboard();
fetchStockQuotes();
updateFinalGameLifecycle();
buildSportsTicker();
lastStockFetchMs = millis();
lastDataFetchMs = millis();
lastPageChangeMs = millis();

drawWeatherPage(false);

}

void loop() {
    unsigned long nowMs = millis();

if (nowMs - lastDataFetchMs >= DATA_FETCH_INTERVAL_MS) {
    UpperGameItem previousGame = {};
    bool hadPreviousGame = upperGameCount > 0;
    if (hadPreviousGame) previousGame = upperGames[upperGameIndex % upperGameCount];
    lastDataFetchMs = nowMs;
    fetchWeather();
    fetchUpperNhlAndNflGames();
    fetchAdditionalSports();
    fetchF1Leaderboard();
    if (nowMs - lastStockFetchMs >= STOCK_FETCH_INTERVAL_MS) fetchStockQuotes();
    updateFinalGameLifecycle();
    buildSportsTicker();
    bool restoredGame = false;
    if (hadPreviousGame) {
        for (int i = 0; i < upperGameCount; i++) {
            if (upperGames[i].sport == previousGame.sport &&
                strcmp(upperGames[i].awayAbbr, previousGame.awayAbbr) == 0 &&
                strcmp(upperGames[i].homeAbbr, previousGame.homeAbbr) == 0) {
                upperGameIndex = i;
                restoredGame = true;
                break;
            }
        }
    }
    if (!restoredGame) upperGameIndex = upperGameCount > 0 ? upperGameIndex % upperGameCount : 0;
    if (displayPage == PAGE_CURRENT_WEATHER) drawWeatherPage(false);
    else if (displayPage == PAGE_FORECAST) drawWeatherPage(true);
    else drawUpperSportsScreen();
}

if (nowMs - lastPageChangeMs >= SCREEN_ROTATE_INTERVAL_MS) {
    lastPageChangeMs = nowMs;
    if (displayPage == PAGE_CURRENT_WEATHER) {
        displayPage = PAGE_FORECAST;
        drawWeatherPage(true);
    } else if (displayPage == PAGE_FORECAST) {
        displayPage = PAGE_SPORTS;
        drawUpperSportsScreen();
    } else if (upperGameCount > 0 && upperGameIndex + 1 < upperGameCount) {
        upperGameIndex++;
        drawUpperSportsScreen();
    } else {
        upperGameIndex = 0;
        displayPage = PAGE_CURRENT_WEATHER;
        drawWeatherPage(false);
    }
}

if (displayPage == PAGE_SPORTS) {
    if (lastTickerMotionMs == 0) lastTickerMotionMs = nowMs;
    unsigned long elapsedMs = nowMs - lastTickerMotionMs;
    lastTickerMotionMs = nowMs;
    tickerSubpixel += (elapsedMs * TICKER_SPEED_PIXELS_PER_SECOND) / 1000.0f;
    int pixelsToMove = (int)tickerSubpixel;
    if (pixelsToMove > 0) {
        tickerSubpixel -= pixelsToMove;
        sportsTickerX -= pixelsToMove;
        if (sportsTickerX < -sportsTickerPixelWidth) {
            int cycleWidth = PANEL_RES_X + sportsTickerPixelWidth;
            int overshoot = -sportsTickerPixelWidth - sportsTickerX;
            sportsTickerX += ((overshoot / cycleWidth) + 1) * cycleWidth;
        }
        drawSportsTicker();
    }
} else {
    lastTickerMotionMs = nowMs;
}
}
