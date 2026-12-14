# Waveshare ESP32-S3 Sports and Weather Display

Firmware for a Waveshare ESP32-S3 driving one 64x32 HUB75 RGB LED matrix. It rotates through Calgary weather, a four-day forecast, and sports screens with a yellow scrolling ticker.

## Hardware

- Board: Waveshare ESP32-S3-RGB-Matrix (`esp32-s3-devkitc-1`, 8 MB flash)
- Display: one 64x32 HUB75 panel
- HUB75 pin map and display timing are configured in `src/main.cpp`.
- Bench brightness is set to 50/255.
- Serial monitor: 115200 baud.

## Screens and timing

The display changes pages every 10 seconds. At startup, and then once every 15 minutes, it shows the two weather pages; the rest of the time it loops through today's sports screens, resuming at the next game after the weather. On a day with no games the weather pages alternate.

1. Current conditions from your Weather Underground station, plus the local clock
2. Four-day forecast (today plus three days) for the station's location
3. Sports screens

Weather icons show a crescent moon instead of the sun at night (with two stars when clear).

Sports feeds refresh about once per minute. NFL, NHL, NBA, and MLB games use a compact screen with team abbreviations, start time or score, and game status. When an F1 event is on today's ESPN scoreboard, an F1 leaderboard screen shows the top two positions.

- Pregame screens show the scheduled local start time and `KICK OFF`, `PUCK DROP`, `TIP OFF`, or `1ST PITCH`.
- Live screens show the score and game clock. NFL screens show a football icon beside the score for the team with possession. NFL/NBA halftime displays `HALF`; NHL intermissions display which break it is: `1ST INT`, `2ND INT`, `3RD INT`, or `OT INT`.
- Final scores remain in the full-screen game rotation for 10 minutes after the firmware first sees a final status. They then leave the full-screen rotation and enter the ticker. Final scores leave the ticker at 9:00 AM local time the next morning (a game that ends after midnight clears at 9:00 AM that morning).
- The 10-minute final timer is held in memory. If the board restarts while a game is final, its timer starts again the first time the firmware sees that final status.
- Times use Calgary local time. Alberta stopped changing its clocks in 2026 and stays on UTC-6 all year; the firmware's time zone is set by `CALGARY_TZ` in `src/main.cpp`.

## Ticker

The yellow ticker scrolls along the bottom of the sports screens at approximately 28 pixels per second. In order, it contains:

- Suncor (`SU`) and MTY stock prices in CAD
- Current conditions, e.g. `CALGARY -4C PARTLY CLOUDY`
- Final scores (after their 10 minutes on a full screen), until 9:00 AM the next morning
- Five news headlines from Google News top stories for Canada

Pregame and live game updates are not included. Stock quotes and headlines refresh every 15 minutes, station readings every 2 minutes, and sports about every minute. Accented letters and curly quotes in headlines are shown as plain letters and straight quotes, because the panel's font is ASCII only.

Stock prices are requested from Yahoo Finance's chart endpoint without an API key. This endpoint is unofficial and may be unavailable; a missing quote is shown as `--` until a later refresh succeeds.

## Data sources

- NHL scores: `https://api-web.nhle.com/v1/score/YYYY-MM-DD` for Calgary's local date
- NFL scoreboard: `https://site.api.espn.com/apis/site/v2/sports/football/nfl/scoreboard`
- NBA scoreboard: `https://site.api.espn.com/apis/site/v2/sports/basketball/nba/scoreboard`
- MLB scoreboard: `https://site.api.espn.com/apis/site/v2/sports/baseball/mlb/scoreboard`
- F1 leaderboard: `https://site.api.espn.com/apis/site/v2/sports/racing/f1/scoreboard`
- Current conditions: your Weather Underground personal weather station (`api.weather.com/v2/pws/observations/current`), every 2 minutes
- Weather icon and forecast: Weather Underground 5-day forecast for the station's coordinates (`api.weather.com/v3/wx/forecast/daily/5day`), every 30 minutes
- News headlines: Google News RSS, top stories for Canada (`news.google.com/rss?hl=en-CA&gl=CA&ceid=CA:en`), every 15 minutes. CBC's own feeds time out from the ESP32. For local news, Global News Calgary (`globalnews.ca/calgary/feed/`) is an alternative (not yet tested on the board); change `NEWS_FEED_URL` in `src/main.cpp`.

A Weather Underground PWS API key allows 1,500 calls a day; these intervals use about 770.

## Configure, build, upload, and monitor

1. Set `WIFI_SSID`, `WIFI_PASSWORD`, `WU_STATION_ID` and `WU_API_KEY` in `include/secrets.h`. The API key is the 32-character key from wunderground.com → My Profile → API Keys, not the station upload key. That file is ignored by Git and should not be committed.
2. Build with PlatformIO:

   ```powershell
   pio run
   ```

3. Upload over USB (replace `COM3` if the board uses another port):

   ```powershell
   pio run --target upload --upload-port COM3
   ```

4. Open the serial monitor:

   ```powershell
   pio device monitor --port COM3 --baud 115200
   ```

PlatformIO configuration and library dependencies are in `platformio.ini`.
