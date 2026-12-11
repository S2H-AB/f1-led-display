#include <Arduino.h>
#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>
#include <WiFi.h>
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

    mxconfig.clkphase = false;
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

    renderFlag(currentFlag);
    lastSwitchMs = millis();
    Serial.println("HUB75 DMA initialized. Cycling 5 flags...");
}

void loop() {
    unsigned long now = millis();
    if (now - lastSwitchMs >= FLAG_INTERVAL_MS) {
        lastSwitchMs = now;
        currentFlag = (currentFlag + 1) % FLAG_COUNT;
        renderFlag(currentFlag);
        Serial.printf("Active Flag Index: %u\n", currentFlag);
    if (WiFi.status() == WL_CONNECTED) {
    Serial.print("Wi-Fi IP: ");
    Serial.println(WiFi.localIP());
} else {
    Serial.print("Wi-Fi status code: ");
    Serial.println(WiFi.status());
} 
    }
}