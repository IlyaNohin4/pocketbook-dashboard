#include "inkview.h"
#include <time.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <unistd.h>

/* ---- debug logging (same approach as clock/notes) ---- */
#define LOG_FILE CONFIGPATH "/dashboard.log"

static void logmsg(const char *fmt, ...) {
    FILE *f = fopen(LOG_FILE, "a");
    if (!f) return;
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    fprintf(f, "[%02d:%02d:%02d] ", t->tm_hour, t->tm_min, t->tm_sec);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fprintf(f, "\n");
    fclose(f);
}

/* ---- weather: Open-Meteo, no API key needed. Default location is Kyiv;
   edit KYIV_LAT/KYIV_LON below to change it. ---- */
#define WEATHER_LAT "50.4501"
#define WEATHER_LON "30.5234"
#define WEATHER_URL \
    "https://api.open-meteo.com/v1/forecast?latitude=" WEATHER_LAT \
    "&longitude=" WEATHER_LON "&current_weather=true"

#define WEATHER_CACHE CONFIGPATH "/dashboard_weather.cache"
#define WEATHER_REFRESH_SEC (30 * 60) /* refresh at most every 30 minutes */

static double weather_temp = 0;
static int weather_code = -1; /* -1 = no data yet */
static time_t weather_fetched_at = 0;

static int screen_w, screen_h;
static ifont *font_time;
static ifont *font_date;
static ifont *font_weather;
static ifont *font_small;
static int panel_h;

static int second_counter = 0;
static void tick(); /* forward declaration - defined below, used in EVT_INIT */

/* very small, purpose-built JSON scrape - good enough for Open-Meteo's
   flat "current_weather" object, not a general JSON parser */
static int extract_number(const char *json, const char *key, double *out) {
    const char *p = strstr(json, key);
    if (!p) return 0;
    p = strchr(p, ':');
    if (!p) return 0;
    p++;
    return sscanf(p, "%lf", out) == 1;
}

/* WMO weather codes (used by Open-Meteo) collapsed into short descriptions */
static const char *weather_code_text(int code) {
    if (code == 0) return "Clear sky";
    if (code >= 1 && code <= 3) return "Partly cloudy";
    if (code == 45 || code == 48) return "Fog";
    if (code >= 51 && code <= 57) return "Drizzle";
    if (code >= 61 && code <= 67) return "Rain";
    if (code >= 71 && code <= 77) return "Snow";
    if (code >= 80 && code <= 82) return "Rain showers";
    if (code >= 85 && code <= 86) return "Snow showers";
    if (code >= 95 && code <= 99) return "Thunderstorm";
    return "Unknown";
}

static void save_weather_cache() {
    FILE *f = fopen(WEATHER_CACHE, "w");
    if (!f) return;
    fprintf(f, "temp=%.1f\ncode=%d\nfetched_at=%ld\n", weather_temp, weather_code, (long)weather_fetched_at);
    fclose(f);
}

static void load_weather_cache() {
    FILE *f = fopen(WEATHER_CACHE, "r");
    if (!f) return;
    char line[64];
    while (fgets(line, sizeof(line), f)) {
        double d; long l;
        if (sscanf(line, "temp=%lf", &d) == 1) weather_temp = d;
        else if (sscanf(line, "code=%ld", &l) == 1) weather_code = (int)l;
        else if (sscanf(line, "fetched_at=%ld", &l) == 1) weather_fetched_at = (time_t)l;
    }
    fclose(f);
    logmsg("load_weather_cache: temp=%.1f code=%d fetched_at=%ld", weather_temp, weather_code, (long)weather_fetched_at);
}

/* blocking network fetch - inkview's event loop is single-threaded, so
   this freezes the UI for the duration of the connect+download. Only
   called on startup and at most every WEATHER_REFRESH_SEC seconds, and
   QuickDownload has its own timeout, so the worst case is a bounded
   pause rather than a hang. */
static void fetch_weather() {
    logmsg("fetch_weather: start");

    iv_netinfo *ni = NetInfo();
    if (!ni || !ni->connected) {
        logmsg("fetch_weather: not connected, calling NetConnect");
        int rc = NetConnect(NULL);
        logmsg("fetch_weather: NetConnect returned %d", rc);
    } else {
        logmsg("fetch_weather: already connected to %s", ni->name);
    }

    int size = 0;
    int err = 0;
    void *data = QuickDownloadExt2(WEATHER_URL, &size, 15, NULL, NULL, &err);
    logmsg("fetch_weather: QuickDownloadExt2 size=%d err=%d", size, err);

    if (data && size > 0) {
        char *json = (char *)malloc(size + 1);
        if (json) {
            memcpy(json, data, size);
            json[size] = 0;
            logmsg("fetch_weather: raw response: %s", json);

            /* The response also has a "temperature" key (as a string, e.g.
               "°C") inside "current_weather_units", before the real numeric
               one inside "current_weather". Jump past the units block so we
               only match the numbers. */
            const char *cw = strstr(json, "\"current_weather\":");
            if (!cw) cw = json;

            double temp;
            double code;
            int ok_temp = extract_number(cw, "\"temperature\"", &temp);
            int ok_code = extract_number(cw, "\"weathercode\"", &code);
            if (ok_temp && ok_code) {
                weather_temp = temp;
                weather_code = (int)code;
                weather_fetched_at = time(NULL);
                save_weather_cache();
                logmsg("fetch_weather: parsed temp=%.1f code=%d", weather_temp, weather_code);
            } else {
                logmsg("fetch_weather: failed to parse response (ok_temp=%d ok_code=%d)", ok_temp, ok_code);
            }
            free(json);
        }
        free(data);
    } else {
        logmsg("fetch_weather: no data (network/API issue)");
    }
}

/* English weekday/month names - avoids strftime's locale dependence,
   same reasoning as the clock app */
static const char *weekday_names[7] = {
    "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"
};
static const char *month_names[12] = {
    "January", "February", "March", "April", "May", "June",
    "July", "August", "September", "October", "November", "December"
};

static void center_text(ifont *f, int color, int y, const char *s) {
    SetFont(f, color);
    int w = StringWidth(s);
    DrawString((screen_w - w) / 2, y, s);
}

static void draw_dashboard() {
    time_t now = time(NULL);
    struct tm *t = localtime(&now);

    int top = panel_h;
    FillArea(0, top, screen_w, screen_h - top, WHITE);

    char timebuf[16];
    snprintf(timebuf, sizeof(timebuf), "%02d:%02d", t->tm_hour, t->tm_min);
    char datebuf[64];
    snprintf(datebuf, sizeof(datebuf), "%s, %d %s %d",
             weekday_names[t->tm_wday], t->tm_mday, month_names[t->tm_mon], t->tm_year + 1900);

    int y = top + (screen_h - top) / 6;
    center_text(font_time, BLACK, y, timebuf);
    y += font_time->height + 10;
    center_text(font_date, BLACK, y, datebuf);

    y += font_date->height + (screen_h - top) / 10;
    DrawLine(screen_w / 6, y, screen_w - screen_w / 6, y, BLACK);
    y += (screen_h - top) / 14;

    char weatherbuf[64];
    if (weather_code == -1) {
        snprintf(weatherbuf, sizeof(weatherbuf), "Weather unavailable");
    } else {
        snprintf(weatherbuf, sizeof(weatherbuf), "%.0f C - %s", weather_temp, weather_code_text(weather_code));
    }
    center_text(font_weather, BLACK, y, weatherbuf);

    y += font_weather->height + 10;
    if (weather_fetched_at > 0) {
        struct tm *ft = localtime(&weather_fetched_at);
        char agobuf[48];
        snprintf(agobuf, sizeof(agobuf), "Updated %02d:%02d", ft->tm_hour, ft->tm_min);
        center_text(font_small, DGRAY, y, agobuf);
    } else {
        center_text(font_small, DGRAY, y, "Connecting...");
    }

    FullUpdate();
}

static int main_handler(int type, int par1, int par2) {
    logmsg("handler: type=%d par1=%d par2=%d", type, par1, par2);
    switch (type) {
        case EVT_INIT:
            logmsg("EVT_INIT: start");
            screen_w = ScreenWidth();
            screen_h = ScreenHeight();

            font_time = OpenFont("LiberationSans-Bold", screen_w / 6, 1);
            font_date = OpenFont("LiberationSans", screen_w / 20, 1);
            font_weather = OpenFont("LiberationSans-Bold", screen_w / 18, 1);
            font_small = OpenFont("LiberationSans", screen_w / 30, 1);

            SetPanelType(PANEL_ENABLED);
            panel_h = PanelHeight();

            load_weather_cache();
            draw_dashboard(); /* show time + cached weather immediately */

            fetch_weather(); /* blocking; first fetch happens right away */
            draw_dashboard();

            SetHardTimer("dashboard_tick", tick, 1000);
            logmsg("EVT_INIT: done");
            break;
        case EVT_SHOW:
            draw_dashboard();
            break;
        case EVT_KEYPRESS:
            if (par1 == KEY_BACK || par1 == KEY_HOME) {
                logmsg("EVT_KEYPRESS: BACK/HOME -> CloseApp");
                CloseApp();
            }
            break;
        case EVT_EXIT:
            ClearTimer(tick);
            logmsg("EVT_EXIT");
            break;
    }
    return 0;
}

static void tick() {
    second_counter++;
    /* redraw the clock every 20s (not every second - this is e-ink, not
       a real-time display, and frequent full redraws just waste battery
       and cause visible flashing) */
    if (second_counter % 20 == 0) {
        time_t now = time(NULL);
        if (weather_fetched_at == 0 || now - weather_fetched_at >= WEATHER_REFRESH_SEC) {
            fetch_weather();
        }
        draw_dashboard();
    }
}

int main() {
    logmsg("==== main() starting, pid=%d ====", (int)getpid());
    InkViewMain(main_handler);
    logmsg("==== InkViewMain returned ====");
    return 0;
}
