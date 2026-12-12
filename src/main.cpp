#include <Arduino.h>
#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <time.h>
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

enum FlagType {
    FLAG_GREEN = 0,
    FLAG_YELLOW,
    FLAG_RED,
    FLAG_BLUE,
    FLAG_CHECKERED,
    FLAG_COUNT
};

static uint8_t currentFlag = 0;
static unsigned long lastSwitchMs = 0;
static const unsigned long FLAG_INTERVAL_MS = 3000;

void drawCenteredLabel(const char *label, uint16_t textColor, uint16_t bgColor, int16_t y) {
    dma_display->setTextSize(1);
    dma_display->setTextWrap(false);
    dma_display->setTextColor(textColor, bgColor);

    // Default 6x8 Adafruit GFX font
    int16_t textWidth = static_cast<int16_t>(strlen(label)) * 6;
    int16_t x = (PANEL_RES_X - textWidth) / 2;
    if (x < 0) x = 0;

    dma_display->setCursor(x, y);
    dma_display->print(label);
}

void drawCheckeredPattern(int16_t x0, int16_t y0, int16_t w, int16_t h, int16_t cellSize) {
    uint16_t white = dma_display->color565(255, 255, 255);
    uint16_t black = dma_display->color565(0, 0, 0);

    for (int16_t y = 0; y < h; y += cellSize) {
        for (int16_t x = 0; x < w; x += cellSize) {
            bool isWhite = (((x / cellSize) + (y / cellSize)) % 2) == 0;
            uint16_t col = isWhite ? white : black;
            int16_t cw = min<int16_t>(cellSize, w - x);
            int16_t ch = min<int16_t>(cellSize, h - y);
            dma_display->fillRect(x0 + x, y0 + y, cw, ch, col);
        }
    }
}

void renderFlag(uint8_t flag) {
    uint16_t green     = dma_display->color565(0, 220, 60);
    uint16_t yellow    = dma_display->color565(255, 200, 0);
    uint16_t red       = dma_display->color565(235, 20, 20);
    uint16_t blue      = dma_display->color565(20, 90, 255);
    uint16_t white     = dma_display->color565(255, 255, 255);
    uint16_t black     = dma_display->color565(0, 0, 0);
    uint16_t darkBar   = dma_display->color565(15, 15, 15);

    switch (flag) {
        case FLAG_GREEN:
            dma_display->fillScreen(green);
            dma_display->fillRect(0, 11, PANEL_RES_X, 10, black);
            drawCenteredLabel("GREEN FLAG", green, black, 12);
            break;

        case FLAG_YELLOW:
            dma_display->fillScreen(yellow);
            dma_display->fillRect(0, 11, PANEL_RES_X, 10, black);
            drawCenteredLabel("YELLOW SC", yellow, black, 12);
            break;

        case FLAG_RED:
            dma_display->fillScreen(red);
            dma_display->fillRect(0, 11, PANEL_RES_X, 10, white);
            drawCenteredLabel("RED FLAG", red, white, 12);
            break;

        case FLAG_BLUE:
            dma_display->fillScreen(blue);
            dma_display->fillRect(0, 11, PANEL_RES_X, 10, yellow);
            drawCenteredLabel("BLUE FLAG", blue, yellow, 12);
            break;

        case FLAG_CHECKERED:
        default:
            drawCheckeredPattern(0, 0, PANEL_RES_X, PANEL_RES_Y, 4);
            dma_display->fillRect(8, 11, 48, 10, darkBar);
            drawCenteredLabel("FINISH", white, darkBar, 12);
            break;
    }
}
static const int MAX_UPPER_GAMES = 36;
static const int MAX_TICKER_GAMES = 80;

// Sample 8x8 monochrome team logos (1 byte per row, 8 rows)
const uint8_t PROGMEM logo_8x8_edm[] = {
    0b00111100,
    0b01111110,
    0b11011011,
    0b11111111,
    0b11011011,
    0b01111110,
    0b00111100,
    0b00000000
};

const uint8_t PROGMEM logo_8x8_cgy[] = {
    0b00111110,
    0b01100000,
    0b11011100,
    0b11000000,
    0b11011100,
    0b01100000,
    0b00111110,
    0b00000000
};

const uint8_t PROGMEM logo_8x8_nfl_star[] = {
    0b00011000,
    0b11111111,
    0b01111110,
    0b00111100,
    0b01100110,
    0b11000011,
    0b10000001,
    0b00000000
};

const uint8_t PROGMEM logo_8x8_default[] = {
    0b00111100,
    0b01111110,
    0b11100111,
    0b11011011,
    0b11011011,
    0b11100111,
    0b01111110,
    0b00111100
};

enum UpperSportType {
    SPORT_UPPER_NHL = 0,
    SPORT_UPPER_NFL = 1
};

struct UpperGameItem {
    UpperSportType sport;
    bool isLive;
    char awayAbbr[6];
    char homeAbbr[6];
    int awayScore;
    int homeScore;
    char periodStr[8];
    char clockOrStartStr[10];
    char detailStr[20];
    bool awayPossession;
    bool homePossession;
};

struct TickerEntry {
    char league[8];
    bool isLive;
    char awayAbbr[6];
    char homeAbbr[6];
    int awayScore;
    int homeScore;
    char periodStr[8];
    char clockOrStartStr[10];
};

UpperGameItem upperGames[MAX_UPPER_GAMES];
int upperGameCount = 0;
int upperGameIndex = 0;

unsigned long lastUpperFetchMs = 0;
unsigned long lastTickerFetchMs = 0;
unsigned long lastUpperRotateMs = 0;
unsigned long lastTickerScrollMs = 0;

const unsigned long UPPER_FETCH_INTERVAL_MS = 30000;   // 30s
const unsigned long TICKER_FETCH_INTERVAL_MS = 40000;  // 40s
const unsigned long UPPER_ROTATE_INTERVAL_MS = 15000;  // 15s per upper game
const unsigned long TICKER_SCROLL_INTERVAL_MS = 40;    // smooth horizontal scroll step

char tickerText[3072] = "LOADING SCORES...   ";
int tickerScrollX = 64;
int tickerPixelWidth = 120;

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
    int localHour = hr + offsetHours + 1;
    while (localHour < 0) localHour += 24;
    while (localHour >= 24) localHour -= 24;

    int hour12 = localHour % 12;
    if (hour12 == 0) hour12 = 12;
    char ampm = (localHour >= 12) ? 'P' : 'A';
    snprintf(outBuf, outLen, "%d:%02d%c", hour12, mn, ampm);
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
    {"DET",   0, 150, 230, 225, 232, 238}, {"GB",   30, 115,  85, 255, 195,  25},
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

TeamVisualStyle getTeamVisualStyle(UpperSportType sport, const char* abbr) {
    if (sport == SPORT_UPPER_NHL) {
        for (size_t i = 0; i < sizeof(NHL_STYLES) / sizeof(NHL_STYLES[0]); i++) {
            if (strcmp(abbr, NHL_STYLES[i].abbr) == 0) return NHL_STYLES[i];
        }
    } else {
        for (size_t i = 0; i < sizeof(NFL_STYLES) / sizeof(NFL_STYLES[0]); i++) {
            if (strcmp(abbr, NFL_STYLES[i].abbr) == 0) return NFL_STYLES[i];
        }
    }
    return {abbr, 30, 110, 210, 255, 255, 255};
}

// 5x7 crisp pixel glyphs for A-Z so every 8x8 team badge shows its clean initial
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

    // Draw crisp 5x7 team initial in secondary team color
    char ch = (abbr && abbr[0] >= 'A' && abbr[0] <= 'Z') ? abbr[0] : 'T';
    int idx = ch - 'A';
    for (int row = 0; row < 7; row++) {
        uint8_t bits = pgm_read_byte(&glyph5x7_AZ[idx][row]);
        for (int col = 0; col < 5; col++) {
            if (bits & (1 << (4 - col))) {
                dma_display->drawPixel(x0 + 1 + col, y0 + row, fg);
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
                filter["games"][0]["period"] = true;
                filter["games"][0]["periodDescriptor"]["periodType"] = true;
                filter["games"][0]["clock"]["timeRemaining"] = true;
                filter["games"][0]["clock"]["inIntermission"] = true;
                filter["games"][0]["startTimeUTC"] = true;
                filter["games"][0]["awayTeam"]["abbrev"] = true;
                filter["games"][0]["awayTeam"]["score"] = true;
                filter["games"][0]["awayTeam"]["sog"] = true;
                filter["games"][0]["homeTeam"]["abbrev"] = true;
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
                        if (!live && !pre) continue;

                        UpperGameItem item = {};
                        item.sport = SPORT_UPPER_NHL;
                        item.isLive = live;
                        strlcpy(item.awayAbbr, g["awayTeam"]["abbrev"] | "AWY", sizeof(item.awayAbbr));
                        strlcpy(item.homeAbbr, g["homeTeam"]["abbrev"] | "HME", sizeof(item.homeAbbr));
                        item.awayScore = g["awayTeam"]["score"] | 0;
                        item.homeScore = g["homeTeam"]["score"] | 0;

                        if (live) {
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
        if (http.begin(client, "https://site.api.espn.com/apis/site/v2/sports/football/nfl/scoreboard")) {
            http.addHeader("User-Agent", "ESP32S3");
            http.addHeader("Accept-Encoding", "identity");
            int code = http.GET();
            Serial.printf("NFL HTTP code: %d\n", code);
            if (code == HTTP_CODE_OK) {
                String payload = http.getString();
                Serial.printf("NFL payload bytes: %d\n", payload.length());

                JsonDocument filter;
                filter["events"][0]["date"] = true;
                filter["events"][0]["status"]["type"]["state"] = true;
                filter["events"][0]["status"]["period"] = true;
                filter["events"][0]["status"]["displayClock"] = true;
                filter["events"][0]["competitions"][0]["competitors"][0]["homeAway"] = true;
                filter["events"][0]["competitions"][0]["competitors"][0]["score"] = true;
                filter["events"][0]["competitions"][0]["competitors"][0]["team"]["id"] = true;
                filter["events"][0]["competitions"][0]["competitors"][0]["team"]["abbreviation"] = true;
                filter["events"][0]["competitions"][0]["situation"]["possession"] = true;
                filter["events"][0]["competitions"][0]["situation"]["downDistanceText"] = true;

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
                        if (!live && !pre) continue;

                        UpperGameItem item = {};
                        item.sport = SPORT_UPPER_NFL;
                        item.isLive = live;

                        JsonArray cArr = ev["competitions"].as<JsonArray>();
                        if (cArr.size() == 0) continue;
                        JsonObject comp = cArr[0];

                        
                        JsonObject sit  = comp["situation"];
                        const char* possId = sit["possession"] | "";

                        JsonArray compArr = comp["competitors"].as<JsonArray>();
                        for (JsonObject c : compArr) {
                            const char* side = c["homeAway"] | "";
                            const char* abbr = c["team"]["abbreviation"] | "NFL";
                            const char* tid  = c["team"]["id"] | "";
                            int scr = atoi(c["score"] | "0");
                            bool hasBall = (live && strlen(possId) > 0 && strcmp(possId, tid) == 0);

                            if (strcmp(side, "away") == 0) {
                                strlcpy(item.awayAbbr, abbr, sizeof(item.awayAbbr));
                                item.awayScore = scr;
                                item.awayPossession = hasBall;
                            } else if (strcmp(side, "home") == 0) {
                                strlcpy(item.homeAbbr, abbr, sizeof(item.homeAbbr));
                                item.homeScore = scr;
                                item.homePossession = hasBall;
                            }
                        }

                        if (live) {
                            int per = ev["status"]["period"] | 1;
                            if (per > 4) strlcpy(item.periodStr, "OT", sizeof(item.periodStr));
                            else snprintf(item.periodStr, sizeof(item.periodStr), "Q%d", per);

                            strlcpy(item.clockOrStartStr, ev["status"]["displayClock"] | "0:00", sizeof(item.clockOrStartStr));
                            const char* dd = sit["downDistanceText"] | "NFL LIVE";
                            strlcpy(item.detailStr, dd, sizeof(item.detailStr));
                        } else {
                            strlcpy(item.periodStr, "PRE", sizeof(item.periodStr));
                            formatLocalStartFromIsoUtc(ev["date"] | "", item.clockOrStartStr, sizeof(item.clockOrStartStr));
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
    }

    if (upperGameCount > 0) {
        upperGameIndex %= upperGameCount;
    } else {
        upperGameIndex = 0;
    }
    Serial.printf("Upper slate -> %d active/pregame NHL+NFL games\n", upperGameCount);

}

void addTickerEntry(TickerEntry* arr, int* cnt, const char* league, bool live,
                    const char* away, const char* home, int aScr, int hScr,
                    const char* per, const char* clkOrStart) {
    if (*cnt >= MAX_TICKER_GAMES) return;
    TickerEntry& e = arr[*cnt];
    strlcpy(e.league, league, sizeof(e.league));
    e.isLive = live;
    strlcpy(e.awayAbbr, away, sizeof(e.awayAbbr));
    strlcpy(e.homeAbbr, home, sizeof(e.homeAbbr));
    e.awayScore = aScr;
    e.homeScore = hScr;
    strlcpy(e.periodStr, per, sizeof(e.periodStr));
    strlcpy(e.clockOrStartStr, clkOrStart, sizeof(e.clockOrStartStr));
    (*cnt)++;
}

void collectAjhlTicker(TickerEntry* arr, int* cnt) {
    if (WiFi.status() != WL_CONNECTED || *cnt >= MAX_TICKER_GAMES) return;
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;

    String url = "https://lscluster.hockeytech.com/feed/index.php?feed=modulekit&view=scorebar&client_code=ajhl&fmt=json&lang=en";
    if (strlen(AJHL_HT_KEY) > 0) {
        url += "&key=";
        url += AJHL_HT_KEY;
    }

    if (!http.begin(client, url)) return;
    int code = http.GET();
    if (code != HTTP_CODE_OK) {
        Serial.printf("AJHL HTTP status: %d\n", code);
        http.end();
        return;
    }
    String payload = http.getString();
    http.end();

    int b1 = payload.indexOf('{');
    int b2 = payload.lastIndexOf('}');
    if (b1 < 0 || b2 <= b1) return;
    String clean = payload.substring(b1, b2 + 1);

    JsonDocument filter;
    filter["SiteKit"]["Scorebar"][0]["GameStatus"] = true;
    filter["SiteKit"]["Scorebar"][0]["VisitorCode"] = true;
    filter["SiteKit"]["Scorebar"][0]["HomeCode"] = true;
    filter["SiteKit"]["Scorebar"][0]["VisitorGoals"] = true;
    filter["SiteKit"]["Scorebar"][0]["HomeGoals"] = true;
    filter["SiteKit"]["Scorebar"][0]["Period"] = true;
    filter["SiteKit"]["Scorebar"][0]["GameClock"] = true;
    filter["SiteKit"]["Scorebar"][0]["GameDate"] = true;

    JsonDocument doc;
    if (deserializeJson(doc, clean, DeserializationOption::Filter(filter), DeserializationOption::NestingLimit(25))) return;

    for (JsonObject g : doc["SiteKit"]["Scorebar"].as<JsonArray>()) {
        if (*cnt >= MAX_TICKER_GAMES) break;
        const char* status = g["GameStatus"] | "";
        bool live = (strcmp(status, "2") == 0);
        bool pre  = (strcmp(status, "1") == 0);
        if (!live && !pre) continue;

        const char* awy = g["VisitorCode"] | "AWY";
        const char* hme = g["HomeCode"] | "HME";
        int aScr = atoi(g["VisitorGoals"] | "0");
        int hScr = atoi(g["HomeGoals"] | "0");

        if (live) {
            int p = atoi(g["Period"] | "1");
            char perBuf[8];
            if (p == 4) strlcpy(perBuf, "OT", sizeof(perBuf));
            else if (p >= 5) strlcpy(perBuf, "SO", sizeof(perBuf));
            else snprintf(perBuf, sizeof(perBuf), "P%d", p);
            addTickerEntry(arr, cnt, "AJHL", true, awy, hme, aScr, hScr, perBuf, g["GameClock"] | "00:00");
        } else {
            addTickerEntry(arr, cnt, "AJHL", false, awy, hme, 0, 0, "PRE", g["GameDate"] | "SOON");
        }
    }
}

void collectEspnLeagueTicker(const char* league, const char* url, TickerEntry* arr, int* cnt) {
    if (WiFi.status() != WL_CONNECTED || *cnt >= MAX_TICKER_GAMES) return;
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

    if (!http.begin(client, url)) return;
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
    filter["events"][0]["status"]["type"]["state"] = true;
    filter["events"][0]["status"]["period"] = true;
    filter["events"][0]["status"]["displayClock"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["homeAway"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["score"] = true;
    filter["events"][0]["competitions"][0]["competitors"][0]["team"]["abbreviation"] = true;

    JsonDocument doc;
    if (deserializeJson(doc, payload, DeserializationOption::Filter(filter), DeserializationOption::NestingLimit(25))) return;

    JsonArray evArr = doc["events"].as<JsonArray>();
    for (JsonObject ev : evArr) {
        if (*cnt >= MAX_TICKER_GAMES) break;
        const char* st = ev["status"]["type"]["state"] | "";
        bool live = (strcmp(st, "in") == 0);
        bool pre  = (strcmp(st, "pre") == 0);
        if (!live && !pre) continue;

        char awy[6] = "AWY";
        char hme[6] = "HME";
        int aScr = 0;
        int hScr = 0;

        JsonArray cArr = ev["competitions"].as<JsonArray>();
        if (cArr.size() == 0) continue;
        JsonArray compArr = cArr[0]["competitors"].as<JsonArray>();

        for (JsonObject c : compArr) {
            const char* side = c["homeAway"] | "";
            const char* ab   = c["team"]["abbreviation"] | "";
            int sc = atoi(c["score"] | "0");
            if (strcmp(side, "away") == 0) {
                strlcpy(awy, ab, sizeof(awy));
                aScr = sc;
            } else if (strcmp(side, "home") == 0) {
                strlcpy(hme, ab, sizeof(hme));
                hScr = sc;
            }
        }

        if (live) {
            int p = ev["status"]["period"] | 1;
            char perBuf[8];
            if (p > 4) strlcpy(perBuf, "OT", sizeof(perBuf));
            else snprintf(perBuf, sizeof(perBuf), "Q%d", p);
            addTickerEntry(arr, cnt, league, true, awy, hme, aScr, hScr, perBuf, ev["status"]["displayClock"] | "0:00");
        } else {
            char startBuf[10];
            formatLocalStartFromIsoUtc(ev["date"] | "", startBuf, sizeof(startBuf));
            addTickerEntry(arr, cnt, league, false, awy, hme, 0, 0, "PRE", startBuf);
        }
    }
}

void rebuildMultiLeagueTicker() {
    static TickerEntry entries[MAX_TICKER_GAMES];
    int count = 0;

    // Include NHL & NFL already parsed for upper screen
    for (int i = 0; i < upperGameCount && count < MAX_TICKER_GAMES; i++) {
        const UpperGameItem& u = upperGames[i];
        const char* lg = (u.sport == SPORT_UPPER_NHL) ? "NHL" : "NFL";
        addTickerEntry(entries, &count, lg, u.isLive, u.awayAbbr, u.homeAbbr,
                       u.awayScore, u.homeScore, u.periodStr, u.clockOrStartStr);
    }

    // Add AJHL, NBA, and NCAAF
    collectAjhlTicker(entries, &count);
    collectEspnLeagueTicker("NBA", "https://site.api.espn.com/apis/site/v2/sports/basketball/nba/scoreboard", entries, &count);
    collectEspnLeagueTicker("NCAAF", "https://site.api.espn.com/apis/site/v2/sports/football/college-football/scoreboard?limit=50", entries, &count);

    if (count == 0) {
        strlcpy(tickerText, "NO NHL/AJHL/NBA/NFL/NCAAF GAMES   ", sizeof(tickerText));
    } else {
        tickerText[0] = '\0';
        for (int i = 0; i < count; i++) {
            char seg[72];
            if (entries[i].isLive) {
                snprintf(seg, sizeof(seg), "%s %s %d %s %d %s %s   ",
                         entries[i].league, entries[i].awayAbbr, entries[i].awayScore,
                         entries[i].homeAbbr, entries[i].homeScore, entries[i].periodStr,
                         entries[i].clockOrStartStr);
            } else {
                snprintf(seg, sizeof(seg), "%s %s@%s %s   ",
                         entries[i].league, entries[i].awayAbbr, entries[i].homeAbbr,
                         entries[i].clockOrStartStr);
            }
            strlcat(tickerText, seg, sizeof(tickerText));
        }
    }

    tickerPixelWidth = (int)strlen(tickerText) * 6;
    if (tickerScrollX < -tickerPixelWidth) {
        tickerScrollX = 64;
    }
    Serial.printf("Ticker built -> %d games\n", count);
}

void drawUpperSportsScreen() {
    dma_display->fillRect(0, 0, 64, 24, 0);
    dma_display->setTextSize(1);
    dma_display->setTextWrap(false);

    if (upperGameCount <= 0) {
        dma_display->setTextColor(dma_display->color565(255, 180, 0));
        dma_display->setCursor(3, 9);
        dma_display->print("NO NHL/NFL GAMES");
        return;
    }

    const UpperGameItem& g = upperGames[upperGameIndex % upperGameCount];
    uint16_t scoreYellow = dma_display->color565(255, 215, 0);
    uint16_t white = dma_display->color565(255, 255, 255);
    uint16_t cyan = dma_display->color565(0, 210, 255);

    // Away 8x8 crest + primary-colored abbreviation pill
    drawTeamCrest8x8(0, 0, g.sport, g.awayAbbr);
    drawTeamAbbrBadge(9, 0, g.sport, g.awayAbbr);

    // Home 8x8 crest + primary-colored abbreviation pill
    drawTeamCrest8x8(0, 8, g.sport, g.homeAbbr);
    drawTeamAbbrBadge(9, 8, g.sport, g.homeAbbr);

    if (g.isLive) {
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
        dma_display->print(g.periodStr);

        dma_display->setTextColor(white);
        dma_display->setCursor(34, 9);
        dma_display->print(g.clockOrStartStr);
    } else {
        // Not active / pregame: show matchup + game start time
        dma_display->setTextColor(white);
        dma_display->setCursor(28, 1);
        dma_display->print("VS");

        dma_display->setTextColor(cyan);
        dma_display->setCursor(34, 9);
        dma_display->print(g.clockOrStartStr);
    }

    // Row 3 (y = 17): Centered detail
    int w = (int)strlen(g.detailStr) * 6;
    int cx = (64 - w) / 2;
    if (cx < 0) cx = 0;
    dma_display->setTextColor(white);
    dma_display->setCursor(cx, 17);
    dma_display->print(g.detailStr);
}

void drawBottomTickerBand() {
    dma_display->fillRect(0, 24, 64, 8, 0);
    dma_display->drawFastHLine(0, 24, 64, dma_display->color565(70, 70, 90));

    dma_display->setTextSize(1);
    dma_display->setTextWrap(false);
    dma_display->setTextColor(dma_display->color565(255, 220, 80));
    dma_display->setCursor(tickerScrollX, 25);
    dma_display->print(tickerText);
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
Serial.println("Booting Waveshare ESP32-S3 64x32 F1 Flag Test...");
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
lastUpperFetchMs = millis();
rebuildMultiLeagueTicker();
lastTickerFetchMs = millis();
lastUpperRotateMs = millis();
lastTickerScrollMs = millis();

drawUpperSportsScreen();
drawBottomTickerBand();

    //renderFlag(currentFlag);
    //lastSwitchMs = millis();
    //Serial.println("HUB75 DMA initialized. Cycling 5 flags...");
}

void loop() {
   //unsigned long now = millis();
   
    unsigned long nowMs = millis();

// Rotate upper NHL + NFL game every 1 minute (60000 ms)
if (nowMs - lastUpperRotateMs >= UPPER_ROTATE_INTERVAL_MS) {
    lastUpperRotateMs = nowMs;
    if (upperGameCount > 1) {
        upperGameIndex = (upperGameIndex + 1) % upperGameCount;
    }
    drawUpperSportsScreen();
}

// Refresh upper NHL + NFL slate every 30s
if (nowMs - lastUpperFetchMs >= UPPER_FETCH_INTERVAL_MS) {
    lastUpperFetchMs = nowMs;
    fetchUpperNhlAndNflGames();
    drawUpperSportsScreen();
}

// Refresh multi-league bottom ticker every 40s
if (nowMs - lastTickerFetchMs >= TICKER_FETCH_INTERVAL_MS) {
    lastTickerFetchMs = nowMs;
    rebuildMultiLeagueTicker();
}

// Smooth non-blocking bottom ticker scroll (40 ms step)
if (nowMs - lastTickerScrollMs >= TICKER_SCROLL_INTERVAL_MS) {
    lastTickerScrollMs = nowMs;
    tickerScrollX -= 1;
    if (tickerScrollX < -tickerPixelWidth) {
        tickerScrollX = 64;
    }
    drawBottomTickerBand();
}
    
    //if (now - lastSwitchMs >= FLAG_INTERVAL_MS) {
        //lastSwitchMs = now;
        //currentFlag = (currentFlag + 1) % FLAG_COUNT;
      //  renderFlag(currentFlag);
       // Serial.printf("Active Flag Index: %u\n", currentFlag);
    //if (WiFi.status() == WL_CONNECTED) {
    //Serial.print("Wi-Fi IP: ");
    //Serial.println(WiFi.localIP());
//} else {
   // Serial.print("Wi-Fi status code: ");
   // Serial.println(WiFi.status());
}