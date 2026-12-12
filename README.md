# Waveshare ESP32-S3 64×32 Multi-League Sports Scoreboard & Ticker

Live sports scoreboard and horizontal multi-league ticker running on a **Waveshare ESP32-S3-RGB-Matrix (`SKU: 34422`)** driving a single **64×32 HUB75 RGB LED matrix panel**.

## Hardware & HUB75 Configuration
- **Board:** Waveshare ESP32-S3-RGB-Matrix (`esp32-s3-devkitc-1`, 8 MB Flash)
- **Display:** Single `64×32` HUB75 RGB LED Matrix (`PANEL_RES_X = 64`, `PANEL_RES_Y = 32`, `PANEL_CHAIN = 1`)
- **Pinout:** `R1=4, G1=5, B1=6, R2=7, G2=15, B2=16, A=18, B=8, C=3, D=42, E=9, LAT=40, OE=2, CLK=41`
- **Signal Timing & Brightness:**
  - `mxconfig.clkphase = true`
  - `mxconfig.i2sspeed = HUB75_I2S_CFG::HZ_10M` (eliminates vertical scanline ghosting)
  - `mxconfig.double_buff = false`
  - Bench brightness capped at `50 / 255` (`dma_display->setBrightness8(50)`)
- **Serial Monitor:** `COM3` at `115200` baud (`--raw`)

## Display Layout & Features (MVP v1)
- **Upper Scoreboard (`y = 0..23`):**
  - Rotates active and pregame **NHL** and **NFL** matchups every **15 seconds** (`UPPER_ROTATE_INTERVAL_MS = 15000`), refreshing live data every **30 seconds**.
  - Renders `8×8` two-color rounded team crests (`drawTeamCrest8x8`) with crisp `5×7` team initials alongside matching primary-colored 3-letter team abbreviations (`drawTeamAbbrBadge`, transparent background).
  - Full 32-team NHL and 32-team NFL color lookup tables tuned for LED contrast (including custom high-contrast tuning for `OTT`, `CHI`, and `ANA`).
  - Displays live scores, period/quarter, game clock or intermission status (`INT`), shots on goal (`SOG`), NFL possession football indicator, and NFL down-and-distance.
  - Converts UTC game start times to local **Calgary Mountain Time** (`MST`/`MDT` with automatic Alberta DST rules and `+1` hour clock alignment).
- **Bottom Multi-League Ticker (`y = 24..31`):**
  - Smooth horizontal scroll (`40 ms` per pixel step) across **NHL, AJHL, NBA, NFL, and NCAAF** (`MAX_TICKER_GAMES = 80`, `3072`-byte static buffer), refreshing every **40 seconds**.
  - Uses static ticker entry allocation, ArduinoJson `NestingLimit(25)` filters, and empty `competitions` array guards for heap/stack stability.

## Data Feeds (No API Keys Required for Core Leagues)
- **NHL:** `https://api-web.nhle.com/v1/score/now`
- **AJHL:** `https://lscluster.hockeytech.com/feed/index.php?feed=modulekit&view=scorebar&client_code=ajhl&fmt=json&lang=en` (optional `AJHL_HT_KEY` in `include/secrets.h`)
- **NBA:** `https://site.api.espn.com/apis/site/v2/sports/basketball/nba/scoreboard`
- **NFL:** `https://site.api.espn.com/apis/site/v2/sports/football/nfl/scoreboard`
- **NCAAF:** `https://site.api.espn.com/apis/site/v2/sports/football/college-football/scoreboard?limit=50`

## Build, Upload & Monitor (PlatformIO)
1. Configure Wi-Fi credentials in `include/secrets.h` (`WIFI_SSID`, `WIFI_PASSWORD`, `AJHL_HT_KEY`).
2. Build and flash over USB:
   ```powershell
   pio run -t upload