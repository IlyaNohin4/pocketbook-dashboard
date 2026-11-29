#include "inkview.h"
#include <time.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <unistd.h>
#include <sys/stat.h>

#ifndef APP_VERSION
#define APP_VERSION 0 /* injected by the build: make VERSION=<run number> */
#endif

/* ---- debug logging ---- */
#define LOG_FILE CONFIGPATH "/dashboard.log"
#define LOG_MAX_BYTES (64 * 1024) /* truncate the log on startup if bigger */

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

static void trim_log() {
    struct stat st;
    if (stat(LOG_FILE, &st) == 0 && st.st_size > LOG_MAX_BYTES) {
        FILE *f = fopen(LOG_FILE, "w"); /* start over */
        if (f) fclose(f);
    }
}

/* ---- weather: Open-Meteo, no API key. Location comes from the IP
   (ipwho.is, HTTPS, no key); Kyiv is the fallback if it can't be determined ---- */
#define DEFAULT_CITY "Kyiv"
#define DEFAULT_LAT 50.4501
#define DEFAULT_LON 30.5234
#define GEO_URL "https://ipwho.is/"
#define GEO_CACHE CONFIGPATH "/dashboard_location.cache"
#define GEO_REFRESH_SEC (24 * 3600) /* re-detect the location once a day */
#define WEATHER_URL_FMT \
    "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f" \
    "&current_weather=true&hourly=temperature_2m,weathercode,is_day" \
    "&daily=temperature_2m_max,temperature_2m_min,weathercode" \
    "&timezone=auto&forecast_days=2"

static double loc_lat = DEFAULT_LAT, loc_lon = DEFAULT_LON;
static char loc_city[48] = DEFAULT_CITY;
static time_t loc_fetched_at = 0;

#define WEATHER_CACHE CONFIGPATH "/dashboard_weather.cache"
#define KEEP_AWAKE 1 /* 1 = forbid sleep / auto power-off while the dashboard runs (more battery use) */
#define START_REFRESH_SEC (3 * 60) /* on app start refresh weather if the cache is older than this */
#define START_GEO_SEC (6 * 3600)
#define RETRY_SEC (5 * 60) /* after a failed/attempted fetch, wait this long before trying again */
#define WEATHER_REFRESH_SEC (65 * 60) /* safety net; normally the weather refreshes when a new clock hour starts */
#define ICON_DIR "/mnt/ext1/applications/dashboard_icons/"
#define HOURLY_MAX 48
#define HOURS_SHOWN 8
#define FULL_REFRESH_MIN 30 /* full e-ink refresh every N minutes: here at :00 and :30 (weather still refreshes only at :00) */

static double weather_temp = 0;
static int weather_code = -1; /* -1 = no data yet */
static time_t weather_fetched_at = 0;
static double today_max, today_min, tomorrow_max, tomorrow_min;
static int have_daily = 0;
static time_t hourly_base = 0; /* local midnight of the day hourly[0] belongs to */
static int weather_is_day = 1;
static int hourly_count = 0;
static double hourly_temp[HOURLY_MAX];
static int hourly_code[HOURLY_MAX];
static int hourly_day[HOURLY_MAX];
static time_t loc_attempt_at = 0, weather_attempt_at = 0;
/* self-update: the build publishes dashboard.app + version.txt on the "release" branch */
#define UPDATE_BASE "https://raw.githubusercontent.com/IlyaNohin4/pocketbook-dashboard/release/"
#define UPDATE_MAX_BYTES (2 * 1024 * 1024)
static char self_path[256] = "";
static long update_checked_hour = -1;
static int update_ready = 0; /* a newer build was installed; takes effect after reopening the app */

static int weather_last_ok = 1; /* did the last weather attempt succeed? */
static int net_by_us = 0; /* we brought Wi-Fi up, so we shut it down again */

/* ---- screen / fonts / icons ---- */
static int screen_w, screen_h, panel_h;
static int fonts_open = 0;
static ifont *font_time, *font_place, *font_tabs, *font_temp_big;
static ifont *font_label, *font_value, *font_small;

#define ICON_COUNT 10
static const char *icon_names[ICON_COUNT] = {
    "sun", "partly", "partly-night", "moon", "cloud",
    "fog", "drizzle", "rain", "snow", "storm"
};
static ibitmap *icon_big[ICON_COUNT];
static ibitmap *icon_small[ICON_COUNT];
static int icons_loaded = 0;

/* hour (local, year/yday/hour packed) of the last full e-ink refresh */
static long last_full_key = -1;

static void tick(); /* forward declaration */
static long hour_key(const struct tm *t);

/* ---- tiny JSON helpers (purpose-built for Open-Meteo, not general) ---- */
static int extract_number(const char *json, const char *key, double *out) {
    const char *p = strstr(json, key);
    if (!p) return 0;
    p = strchr(p, ':');
    if (!p) return 0;
    p++;
    return sscanf(p, "%lf", out) == 1;
}

/* parse "key":[1.0,2.0,...] starting the search at `from`; returns count */
static int extract_array(const char *from, const char *key, double *out, int max) {
    const char *p = strstr(from, key);
    if (!p) return 0;
    p = strchr(p, '[');
    if (!p) return 0;
    p++;
    int n = 0;
    while (n < max) {
        char *end;
        double v = strtod(p, &end);
        if (end == p) break;
        out[n++] = v;
        p = end;
        while (*p == ' ') p++;
        if (*p == ',') p++;
        else break;
    }
    return n;
}

/* round to nearest int without printing "-0" */
static int rnd(double x) {
    return (int)(x < 0 ? x - 0.5 : x + 0.5);
}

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

/* WMO code -> icon index (night variants for clear / partly cloudy);
   is_day comes from Open-Meteo, so it follows the real sunrise/sunset */
static int icon_for(int code, int is_day) {
    int night = !is_day;
    if (code == 0) return night ? 3 : 0;
    if (code == 1 || code == 2) return night ? 2 : 1;
    if (code == 3) return 4;
    if (code == 45 || code == 48) return 5;
    if (code >= 51 && code <= 57) return 6;
    if ((code >= 61 && code <= 67) || (code >= 80 && code <= 82)) return 7;
    if ((code >= 71 && code <= 77) || (code >= 85 && code <= 86)) return 8;
    if (code >= 95) return 9;
    return 4;
}

static void load_icons() {
    if (icons_loaded) return;
    icons_loaded = 1;
    for (int i = 0; i < ICON_COUNT; i++) {
        char path[160];
        snprintf(path, sizeof(path), "%s%s-120.png", ICON_DIR, icon_names[i]);
        icon_big[i] = LoadPNG(path, 0);
        snprintf(path, sizeof(path), "%s%s-48.png", ICON_DIR, icon_names[i]);
        icon_small[i] = LoadPNG(path, 0);
        if (!icon_big[i] || !icon_small[i])
            logmsg("icon '%s' failed to load (big=%p small=%p), will fall back", icon_names[i],
                   (void *)icon_big[i], (void *)icon_small[i]);
    }
}

/* ---- cache ---- */
static void save_weather_cache() {
    FILE *f = fopen(WEATHER_CACHE, "w");
    if (!f) return;
    fprintf(f, "temp=%.1f\ncode=%d\nfetched_at=%ld\n", weather_temp, weather_code, (long)weather_fetched_at);
    fprintf(f, "today_max=%.1f\ntoday_min=%.1f\ntomorrow_max=%.1f\ntomorrow_min=%.1f\nhave_daily=%d\n",
            today_max, today_min, tomorrow_max, tomorrow_min, have_daily);
    fprintf(f, "is_day=%d\nhourly_base=%ld\nhourly_count=%d\n", weather_is_day, (long)hourly_base, hourly_count);
    for (int i = 0; i < hourly_count; i++) fprintf(f, "h%d=%.1f,%d,%d\n", i, hourly_temp[i], hourly_code[i], hourly_day[i]);
    fclose(f);
}

static void load_weather_cache() {
    FILE *f = fopen(WEATHER_CACHE, "r");
    if (!f) return;
    char line[96];
    while (fgets(line, sizeof(line), f)) {
        double d, d2;
        long l, l2, l3;
        int idx;
        if (sscanf(line, "temp=%lf", &d) == 1) weather_temp = d;
        else if (sscanf(line, "code=%ld", &l) == 1) weather_code = (int)l;
        else if (sscanf(line, "fetched_at=%ld", &l) == 1) weather_fetched_at = (time_t)l;
        else if (sscanf(line, "today_max=%lf", &d) == 1) today_max = d;
        else if (sscanf(line, "today_min=%lf", &d) == 1) today_min = d;
        else if (sscanf(line, "tomorrow_max=%lf", &d) == 1) tomorrow_max = d;
        else if (sscanf(line, "tomorrow_min=%lf", &d) == 1) tomorrow_min = d;
        else if (sscanf(line, "have_daily=%ld", &l) == 1) have_daily = (int)l;
        else if (sscanf(line, "is_day=%ld", &l) == 1) weather_is_day = (int)l;
        else if (sscanf(line, "hourly_base=%ld", &l) == 1) hourly_base = (time_t)l;
        else if (sscanf(line, "hourly_count=%ld", &l) == 1) hourly_count = (l > HOURLY_MAX) ? HOURLY_MAX : (int)l;
        else if (sscanf(line, "h%d=%lf,%ld,%ld", &idx, &d2, &l2, &l3) == 4) {
            if (idx >= 0 && idx < HOURLY_MAX) { hourly_temp[idx] = d2; hourly_code[idx] = (int)l2; hourly_day[idx] = (int)l3; }
        }
    }
    fclose(f);
    if (hourly_base == 0) weather_fetched_at = 0; /* old cache format: re-fetch */
    logmsg("load_weather_cache: temp=%.1f code=%d hourly_count=%d", weather_temp, weather_code, hourly_count);
}

/* ---- location cache ---- */
static void save_location_cache() {
    FILE *f = fopen(GEO_CACHE, "w");
    if (!f) return;
    fprintf(f, "lat=%.4f\nlon=%.4f\nfetched_at=%ld\ncity=%s\n", loc_lat, loc_lon, (long)loc_fetched_at, loc_city);
    fclose(f);
}

static void load_location_cache() {
    FILE *f = fopen(GEO_CACHE, "r");
    if (!f) return;
    char line[96];
    while (fgets(line, sizeof(line), f)) {
        double d;
        long l;
        if (sscanf(line, "lat=%lf", &d) == 1) loc_lat = d;
        else if (sscanf(line, "lon=%lf", &d) == 1) loc_lon = d;
        else if (sscanf(line, "fetched_at=%ld", &l) == 1) loc_fetched_at = (time_t)l;
        else if (strncmp(line, "city=", 5) == 0) {
            snprintf(loc_city, sizeof(loc_city), "%s", line + 5);
            size_t n = strlen(loc_city);
            while (n > 0 && (loc_city[n - 1] == '\n' || loc_city[n - 1] == '\r')) loc_city[--n] = 0;
            if (n == 0) snprintf(loc_city, sizeof(loc_city), "%s", DEFAULT_CITY);
        }
    }
    fclose(f);
    logmsg("load_location_cache: %s %.4f,%.4f", loc_city, loc_lat, loc_lon);
}

static void ensure_network() {
    iv_netinfo *ni = NetInfo();
    if (!ni || !ni->connected) {
        logmsg("not connected, calling NetConnect");
        int rc = NetConnect(NULL);
        logmsg("NetConnect returned %d", rc);
        if (rc == 0) net_by_us = 1;
    } else {
        logmsg("already connected to %s", ni->name);
    }
}

/* copy the string value of "key":"value" into out (no escape handling; ASCII city names) */
static int extract_string(const char *json, const char *key, char *out, size_t outsz) {
    const char *p = strstr(json, key);
    if (!p) return 0;
    p = strchr(p, ':');
    if (!p) return 0;
    p++;
    while (*p == ' ') p++;
    if (*p != '"') return 0;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < outsz) out[i++] = *p++;
    out[i] = 0;
    return i > 0;
}

/* IP geolocation: city-level accuracy, can be wrong on mobile/VPN connections.
   On any failure we keep the last known location (or the Kyiv default). */
static void locate() {
    logmsg("locate: start");
    ensure_network();

    int size = 0, err = 0;
    void *data = QuickDownloadExt2(GEO_URL, &size, 15, NULL, NULL, &err);
    logmsg("locate: QuickDownloadExt2 size=%d err=%d", size, err);
    if (!data || size <= 0) {
        if (data) free(data);
        logmsg("locate: no data, keeping %s", loc_city);
        return;
    }

    char *json = (char *)malloc(size + 1);
    if (json) {
        memcpy(json, data, size);
        json[size] = 0;
        double lat, lon;
        char city[48];
        const char *sp = strstr(json, "\"success\"");
        int success = 0;
        if (sp && (sp = strchr(sp, ':')) != NULL) {
            sp++;
            while (*sp == ' ') sp++;
            success = (strncmp(sp, "true", 4) == 0);
        }
        if (success &&
            extract_number(json, "\"latitude\"", &lat) && extract_number(json, "\"longitude\"", &lon) &&
            lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180) {
            if (!extract_string(json, "\"city\"", city, sizeof(city)))
                snprintf(city, sizeof(city), "%s", "Unknown");
            /* new place (> ~0.05 deg) -> throw away the old weather so it is re-fetched */
            double dl = lat - loc_lat, dn = lon - loc_lon;
            if (dl * dl + dn * dn > 0.0025) weather_fetched_at = 0;
            loc_lat = lat;
            loc_lon = lon;
            snprintf(loc_city, sizeof(loc_city), "%s", city);
            loc_fetched_at = time(NULL);
            save_location_cache();
            logmsg("locate: %s %.4f,%.4f", loc_city, loc_lat, loc_lon);
        } else {
            logmsg("locate: failed to parse response, keeping %s", loc_city);
        }
        free(json);
    }
    free(data);
}

/* ---- network fetch (blocking; QuickDownload has a 15 s timeout) ---- */
static void fetch_weather() {
    logmsg("fetch_weather: start");
    weather_last_ok = 0;
    ensure_network();

    char url[400];
    snprintf(url, sizeof(url), WEATHER_URL_FMT, loc_lat, loc_lon);

    int size = 0, err = 0;
    void *data = QuickDownloadExt2(url, &size, 15, NULL, NULL, &err);
    logmsg("fetch_weather: QuickDownloadExt2 size=%d err=%d", size, err);

    if (!data || size <= 0) {
        logmsg("fetch_weather: no data (network/API issue)");
        if (data) free(data);
        return;
    }

    char *json = (char *)malloc(size + 1);
    if (json) {
        memcpy(json, data, size);
        json[size] = 0;

        /* skip "current_weather_units" which also has a string "temperature" */
        const char *cw = strstr(json, "\"current_weather\":");
        if (!cw) cw = json;
        double temp, code;
        if (extract_number(cw, "\"temperature\"", &temp) && extract_number(cw, "\"weathercode\"", &code)) {
            weather_temp = temp;
            weather_code = (int)code;
            double isd;
            weather_is_day = extract_number(cw, "\"is_day\"", &isd) ? (int)isd : 1;
            weather_fetched_at = time(NULL);
            logmsg("fetch_weather: parsed current temp=%.1f code=%d", weather_temp, weather_code);

                        const char *hr = strstr(json, "\"hourly\":");
            if (hr) {
                double t48[HOURLY_MAX], c48[HOURLY_MAX], d48[HOURLY_MAX];
                int nt = extract_array(hr, "\"temperature_2m\"", t48, HOURLY_MAX);
                int nc = extract_array(hr, "\"weathercode\"", c48, HOURLY_MAX);
                int nd = extract_array(hr, "\"is_day\"", d48, HOURLY_MAX);
                int n = nt < nc ? nt : nc;
                for (int i = 0; i < n; i++) {
                    hourly_temp[i] = t48[i];
                    hourly_code[i] = (int)c48[i];
                    hourly_day[i] = (i < nd) ? (int)d48[i] : 1;
                }
                hourly_count = n;
                /* data starts at 00:00 local of the day we fetched it (timezone=auto) */
                struct tm mid = *localtime(&weather_fetched_at);
                mid.tm_hour = mid.tm_min = mid.tm_sec = 0;
                mid.tm_isdst = -1;
                hourly_base = mktime(&mid);
                logmsg("fetch_weather: parsed %d hourly entries", n);
            }

            const char *dl = strstr(json, "\"daily\":");
            if (dl) {
                double mx[2], mn[2];
                if (extract_array(dl, "\"temperature_2m_max\"", mx, 2) == 2 &&
                    extract_array(dl, "\"temperature_2m_min\"", mn, 2) == 2) {
                    today_max = mx[0]; today_min = mn[0];
                    tomorrow_max = mx[1]; tomorrow_min = mn[1];
                    have_daily = 1;
                    logmsg("fetch_weather: today %.0f/%.0f tomorrow %.0f/%.0f",
                           today_max, today_min, tomorrow_max, tomorrow_min);
                }
            }
            weather_last_ok = 1;
            save_weather_cache();
        } else {
            logmsg("fetch_weather: failed to parse current conditions");
        }
        free(json);
    }
    free(data);
}

/* ---- drawing ---- */
static const char *weekday_names[7] = {
    "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"
};
static const char *month_names[12] = {
    "January", "February", "March", "April", "May", "June",
    "July", "August", "September", "October", "November", "December"
};

static void close_fonts() {
    if (!fonts_open) return;
    ifont **all[] = { &font_time, &font_place, &font_tabs, &font_temp_big,
                      &font_label, &font_value, &font_small };
    for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (*all[i]) { CloseFont(*all[i]); *all[i] = NULL; }
    }
    fonts_open = 0;
}

static void open_fonts() {
    close_fonts();
    int w = screen_w;
    font_time     = OpenFont("LiberationSans-Bold", w / 6, 1);
    font_place    = OpenFont("LiberationSans-Bold", w / 22, 1); /* date line */
    font_tabs     = OpenFont("LiberationSans", w / 24, 1);      /* calendar days */
    font_temp_big = OpenFont("LiberationSans-Bold", w / 7, 1);
    font_label    = OpenFont("LiberationSans", w / 26, 1);
    font_value    = OpenFont("LiberationSans-Bold", w / 26, 1);
    font_small    = OpenFont("LiberationSans", w / 34, 1);
    fonts_open = 1;
}

static void center_text(ifont *f, int color, int cx, int y, const char *s) {
    SetFont(f, color);
    DrawString(cx - StringWidth(s) / 2, y, s);
}

static void draw_icon(ibitmap *bmp, int x, int y, int size) {
    if (bmp) {
        DrawBitmap(x, y, bmp);
    } else { /* fallback: empty box */
        DrawRect(x, y, size, size, DGRAY);
    }
}

static void right_text(ifont *f, int color, int rx, int y, const char *s) {
    SetFont(f, color);
    DrawString(rx - StringWidth(s), y, s);
}

static int isqrt_i(int n) {
    int r = 0;
    while ((r + 1) * (r + 1) <= n) r++;
    return r;
}

static void fill_circle(int cx, int cy, int r, int color) {
    for (int dy = -r; dy <= r; dy++) {
        int half = isqrt_i(r * r - dy * dy);
        FillArea(cx - half, cy + dy, 2 * half + 1, 1, color);
    }
}

static int days_in_month(int year, int mon) { /* mon 0..11 */
    static const int dm[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int d = dm[mon];
    if (mon == 1 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) d = 29;
    return d;
}

static const char *wd_short[7] = {"Mo", "Tu", "We", "Th", "Fr", "Sa", "Su"};

static void draw_calendar(const struct tm *t, int y0) {
    int M = screen_w / 24;
    int gw = screen_w - 2 * M;
    int col_w = gw / 7;
    char title[48];
    snprintf(title, sizeof(title), "%s %d", month_names[t->tm_mon], t->tm_year + 1900);
    center_text(font_value, BLACK, screen_w / 2, y0, title);

    int hy = y0 + font_value->height + screen_h / 60;
    for (int c = 0; c < 7; c++)
        center_text(font_label, DGRAY, M + col_w * c + col_w / 2, hy, wd_short[c]);

    /* Monday-first offset of the 1st of this month */
    int wd_sun0 = (((t->tm_wday - (t->tm_mday - 1)) % 7) + 7) % 7;
    int offset = (wd_sun0 + 6) % 7;
    int ndays = days_in_month(t->tm_year + 1900, t->tm_mon);
    int rows = (offset + ndays + 6) / 7;

    int gy = hy + font_label->height + screen_h / 60;
    int avail = screen_h - gy - screen_h / 40;
    int row_h = avail / rows;
    int max_row = col_w; /* don't let rows get taller than they are wide */
    if (row_h > max_row) row_h = max_row;

    for (int d = 1; d <= ndays; d++) {
        int idx = offset + d - 1;
        int r = idx / 7, c = idx % 7;
        int ccx = M + col_w * c + col_w / 2;
        int ccy = gy + row_h * r + row_h / 2;
        char nb[8];
        snprintf(nb, sizeof(nb), "%d", d);
        if (d == t->tm_mday) {
            int rad = row_h / 2 - 4;
            if (rad > col_w / 2 - 4) rad = col_w / 2 - 4;
            fill_circle(ccx, ccy, rad, BLACK);
            center_text(font_tabs, WHITE, ccx, ccy - font_tabs->height / 2, nb);
        } else {
            center_text(font_tabs, BLACK, ccx, ccy - font_tabs->height / 2, nb);
        }
    }
}

static void draw_dashboard(int full) {
    time_t now = time(NULL);
    logmsg("draw: full=%d fetched_at=%ld ok=%d", full, (long)weather_fetched_at, weather_last_ok);
    struct tm tmnow = *localtime(&now); /* copy: localtime() reuses its buffer */
    struct tm *t = &tmnow;

    int M = screen_w / 24;
    int R = screen_w - M;
    int h = screen_h;
    FillArea(0, 0, screen_w, screen_h, WHITE);

    /* header: date (left) | place + "Updated" (right) */
    int y = h / 30;
    char datebuf[64];
    snprintf(datebuf, sizeof(datebuf), "%s, %d %s", weekday_names[t->tm_wday], t->tm_mday, month_names[t->tm_mon]);
    SetFont(font_place, BLACK);
    DrawString(M, y, datebuf);
    char upd[96];
    if (weather_fetched_at > 0) {
        struct tm ft = *localtime(&weather_fetched_at);
        snprintf(upd, sizeof(upd), "%s  Updated %02d:%02d%s", loc_city, ft.tm_hour, ft.tm_min,
                 weather_last_ok ? "" : " (no connection)");
    } else {
        snprintf(upd, sizeof(upd), "%s  Connecting...", loc_city);
    }
    right_text(font_small, DGRAY, R, y + (font_place->height - font_small->height), upd);
    if (update_ready) { /* second line, right under the status text */
        right_text(font_small, BLACK, R, y + (font_place->height - font_small->height) + font_small->height + 2,
                   "New version installed - reopen the app");
    }
    y += font_place->height + h / 100;
    DrawLine(M, y, R, y, BLACK);
    y += h / 60;

    /* current weather (icon + temp, left) and time (right) */
    char timebuf[16];
    snprintf(timebuf, sizeof(timebuf), "%02d:%02d", t->tm_hour, t->tm_min);
    right_text(font_time, BLACK, R, y, timebuf);

    int row_top = y;
    if (weather_code == -1) {
        SetFont(font_label, BLACK);
        DrawString(M, row_top + h / 30, "Weather unavailable");
        y = row_top + font_time->height;
    } else {
        int isz = 120;
        int idx = icon_for(weather_code, weather_is_day);
        draw_icon(icon_big[idx], M, row_top + (font_temp_big->height - isz) / 2 + 6, isz);
        char tbuf[16];
        snprintf(tbuf, sizeof(tbuf), "%d", rnd(weather_temp));
        SetFont(font_temp_big, BLACK);
        DrawString(M + isz + 10, row_top, tbuf);
        int ly = row_top + (font_time->height > font_temp_big->height ? font_time->height : font_temp_big->height) + 4;
        SetFont(font_label, DGRAY);
        DrawString(M + isz + 10, ly, weather_code_text(weather_code));
        y = ly + font_label->height + h / 60;

        /* the daily data was fetched on some day; after midnight "today" has moved on */
        int day_off = (hourly_base > 0) ? (int)((now - hourly_base) / 86400) : 99;
        if (have_daily && day_off <= 1) {
            char buf[48];
            double tmx = day_off == 0 ? today_max : tomorrow_max;
            double tmn = day_off == 0 ? today_min : tomorrow_min;
            snprintf(buf, sizeof(buf), "Today  %d / %d", rnd(tmx), rnd(tmn));
            SetFont(font_label, BLACK);
            DrawString(M, y, buf);
            if (day_off == 0) {
                snprintf(buf, sizeof(buf), "Tomorrow  %d / %d", rnd(tomorrow_max), rnd(tomorrow_min));
                right_text(font_label, BLACK, R, y, buf);
            }
            y += font_label->height + h / 80;
        }
    }
    DrawLine(M, y, R, y, BLACK);
    y += h / 80;

    /* hourly strip: next HOURS_SHOWN hours (icon, time, temp) */
    if (weather_code != -1 && hourly_count > 0 && hourly_base > 0) {
        int col_w = (R - M) / HOURS_SHOWN;
        for (int i = 0; i < HOURS_SHOWN; i++) {
            int hr = (t->tm_hour + 1 + i) % 24;
            int hi = (int)((now - hourly_base) / 3600) + 1 + i; /* index of that hour in the forecast */
            if (now < hourly_base || hi < 0 || hi >= hourly_count) continue;
            int ccx = M + col_w * i + col_w / 2;
            draw_icon(icon_small[icon_for(hourly_code[hi], hourly_day[hi])], ccx - 24, y, 48);
            char hb[16];
            snprintf(hb, sizeof(hb), "%02d:00", hr);
            center_text(font_small, DGRAY, ccx, y + 52, hb);
            char tb[16];
            snprintf(tb, sizeof(tb), "%d", rnd(hourly_temp[hi]));
            center_text(font_label, BLACK, ccx, y + 52 + font_small->height + 4, tb);
        }
        y += 52 + font_small->height + 4 + font_label->height + h / 80;
        DrawLine(M, y, R, y, BLACK);
        y += h / 40;
    }

    draw_calendar(t, y);

    if (full) {
        FullUpdate();
        last_full_key = hour_key(t);
    } else {
        SoftUpdate();
    }
}

/* ---- timing ---- */
/* identifies the current FULL_REFRESH_MIN-minute slot, e.g. 14:15-14:29 */
static long hour_key(const struct tm *t) {
    return ((long)t->tm_year * 10000L + t->tm_yday * 24L + t->tm_hour) * 60 + (t->tm_min / FULL_REFRESH_MIN) * FULL_REFRESH_MIN;
}

/* InkView hard timers fire ONCE, so tick() has to re-arm itself every time.
   We aim at the start of the next minute (+0.3 s margin so tm_min has
   rolled over), which also makes the hourly refresh land on hh:00. */
static void schedule_next_tick() {
#if KEEP_AWAKE
    BanSleep(150); /* no sleep for the next 2.5 min; renewed on every tick */
#endif
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    int ms = (60 - t->tm_sec) * 1000 + 300;
    ClearTimer(tick);
    SetHardTimer("dashboard_tick", tick, ms);
}

/* ---- self-update (checked once per hour; any failure leaves the current app untouched) ---- */
static int write_file(const char *path, const void *data, int size) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    int ok = (fwrite(data, 1, size, f) == (size_t)size);
    if (fclose(f) != 0) ok = 0;
    return ok;
}

static void check_update() {
    if (!self_path[0]) { logmsg("update: own path unknown, skipping"); return; }
    ensure_network();

    int size = 0, err = 0;
    char *vdata = (char *)QuickDownloadExt2(UPDATE_BASE "version.txt", &size, 15, NULL, NULL, &err);
    if (!vdata || size <= 0 || size > 16) {
        logmsg("update: no version info (size=%d err=%d)", size, err);
        if (vdata) free(vdata);
        return;
    }
    char vbuf[24];
    memcpy(vbuf, vdata, size);
    vbuf[size] = 0;
    free(vdata);
    long remote = atol(vbuf);
    logmsg("update: remote version %ld, local %d", remote, APP_VERSION);
    if (remote <= APP_VERSION || update_ready) return;

    size = 0; err = 0;
    unsigned char *bin = (unsigned char *)QuickDownloadExt2(UPDATE_BASE "dashboard.app", &size, 60, NULL, NULL, &err);
    /* sanity: plausible size, ELF magic, ARM machine type (0x28 at offset 18) */
    if (!bin || size < 10000 || size > UPDATE_MAX_BYTES || memcmp(bin, "\x7f" "ELF", 4) != 0 || bin[18] != 0x28) {
        logmsg("update: bad download (size=%d err=%d), keeping current version", size, err);
        if (bin) free(bin);
        return;
    }

    /* temp / backup names must NOT end in .app, or the launcher lists them as apps */
    char tmp[300], prev[300];
    snprintf(tmp, sizeof(tmp), "%s.new", self_path);
    snprintf(prev, sizeof(prev), "%s.prev", self_path);
    int ok = write_file(tmp, bin, size);
    free(bin);
    if (!ok) { logmsg("update: cannot write %s", tmp); remove(tmp); return; }

    remove(prev);
    if (rename(self_path, prev) != 0) { logmsg("update: cannot move current app aside"); remove(tmp); return; }
    if (rename(tmp, self_path) != 0) {
        logmsg("update: cannot install new app, restoring old one");
        rename(prev, self_path);
        remove(tmp);
        return;
    }
    update_ready = 1;
    logmsg("update: installed version %ld (old one kept as %s)", remote, prev);
}

/* local calendar hour a timestamp falls into */
static long hour_id(time_t ts) {
    struct tm tm = *localtime(&ts);
    return ((long)tm.tm_year * 10000L + tm.tm_yday * 24L + tm.tm_hour);
}

/* location (daily) + weather (~hourly); blocking, so call after drawing.
   Failed attempts are retried only every RETRY_SEC, not every minute. */
static int refresh_data(int at_start) {
    int did = 0;
    time_t now = time(NULL);
    if ((loc_fetched_at == 0 || now - loc_fetched_at >= (at_start ? START_GEO_SEC : GEO_REFRESH_SEC)) &&
        (loc_attempt_at == 0 || now - loc_attempt_at >= RETRY_SEC || now < loc_attempt_at)) {
        loc_attempt_at = now;
        locate();
        did = 1;
    }
    now = time(NULL);
    /* weather is due when a new clock hour has started (so it refreshes right at hh:00),
       or, at app start, when the cache is older than START_REFRESH_SEC */
    int weather_due = (weather_fetched_at == 0 || now < weather_fetched_at ||
                       hour_id(now) != hour_id(weather_fetched_at) ||
                       now - weather_fetched_at >= WEATHER_REFRESH_SEC ||
                       (at_start && now - weather_fetched_at >= START_REFRESH_SEC));
    if (weather_due &&
        (weather_attempt_at == 0 || now - weather_attempt_at >= RETRY_SEC || now < weather_attempt_at)) {
        weather_attempt_at = now;
        fetch_weather();
        did = 1;
    }
    now = time(NULL);
    if ((at_start || update_checked_hour != hour_id(now)) && !update_ready) {
        update_checked_hour = hour_id(now);
        check_update();
        did = 1;
    }
    if (net_by_us) { /* save battery: shut Wi-Fi down again if we were the ones who started it */
        NetDisconnect();
        net_by_us = 0;
        logmsg("Wi-Fi disconnected");
    }
    return did;
}

static void tick() {
    time_t now = time(NULL);
    struct tm tmnow = *localtime(&now);

    /* New slot (with FULL_REFRESH_MIN=60: the first tick of a new hour, i.e. hh:00):
       fetch the fresh data FIRST, then do ONE full e-ink refresh that shows both the
       new time and the new data. Other minutes: quick partial refresh of the clock. */
    int new_slot = (hour_key(&tmnow) != last_full_key);
    if (new_slot) {
        refresh_data(0);
        draw_dashboard(1);
    } else {
        draw_dashboard(0);
        /* retry after a failed fetch, etc.; only repaint fully if new data actually arrived */
        time_t before = weather_fetched_at;
        int ok_before = weather_last_ok;
        if (refresh_data(0)) {
            if (weather_fetched_at != before) draw_dashboard(1);       /* new data arrived */
            else if (weather_last_ok != ok_before) draw_dashboard(0);  /* only the "(no connection)" note changed */
        }
    }

    schedule_next_tick();
}

static int main_handler(int type, int par1, int par2) {
    (void)par2;
    switch (type) {
        case EVT_INIT:
            logmsg("EVT_INIT: start");
            trim_log();
            SetOrientation(0); /* the layout is portrait-only */
#if KEEP_AWAKE
            SetAutoPowerOff(0);
#endif
            screen_w = ScreenWidth();
            screen_h = ScreenHeight();
            open_fonts();
            load_icons();
            SetPanelType(PANEL_DISABLED); /* hide the system top bar */
            panel_h = 0;

            load_location_cache();
            load_weather_cache();
            draw_dashboard(1); /* time + cached weather immediately */

            if (refresh_data(1)) draw_dashboard(1); /* app start: refresh even if the cache is < 55 min old */

            schedule_next_tick();
            logmsg("EVT_INIT: done");
            break;
        case EVT_SHOW:
            draw_dashboard(1); /* returning to the app / waking up: clean full refresh */
            if (refresh_data(0)) draw_dashboard(1); /* new data -> full refresh so every label repaints */
            schedule_next_tick(); /* the timer may not have survived sleep; re-arm (no duplicates) */
            break;
        case EVT_KEYPRESS:
            if (par1 == KEY_BACK || par1 == KEY_HOME) {
                logmsg("EVT_KEYPRESS: BACK/HOME -> CloseApp");
                CloseApp();
            }
            break;
        case EVT_EXIT:
            ClearTimer(tick);
#if KEEP_AWAKE
            SetAutoPowerOff(1); /* give the normal power settings back */
#endif
            logmsg("EVT_EXIT");
            break;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 0 && argv[0] && argv[0][0] == '/') snprintf(self_path, sizeof(self_path), "%s", argv[0]);
    logmsg("==== main() starting, pid=%d, version=%d, path=%s ====", (int)getpid(), APP_VERSION, self_path);
    InkViewMain(main_handler);
    logmsg("==== InkViewMain returned ====");
    return 0;
}
