#include "inkview.h"
#include <time.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <unistd.h>
#include <sys/stat.h>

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
    "&current_weather=true&hourly=temperature_2m,weathercode" \
    "&daily=temperature_2m_max,temperature_2m_min,weathercode" \
    "&timezone=auto&forecast_days=2"

static double loc_lat = DEFAULT_LAT, loc_lon = DEFAULT_LON;
static char loc_city[48] = DEFAULT_CITY;
static time_t loc_fetched_at = 0;

#define WEATHER_CACHE CONFIGPATH "/dashboard_weather.cache"
#define WEATHER_REFRESH_SEC (55 * 60) /* ~hourly; 55 min so the :00 tick always sees it as stale */
#define ICON_DIR "/mnt/ext1/applications/dashboard_icons/"
#define HOURLY_MAX 48
#define HOURS_SHOWN 6
#define FULL_REFRESH_MIN 15 /* full e-ink refresh every N minutes (:00, :15, :30, :45) to clear ghosting */

static double weather_temp = 0;
static int weather_code = -1; /* -1 = no data yet */
static time_t weather_fetched_at = 0;
static double today_max, today_min, tomorrow_max, tomorrow_min;
static int have_daily = 0;
static int hourly_start_hour = 0;
static int hourly_count = 0;
static double hourly_temp[HOURLY_MAX];
static int hourly_code[HOURLY_MAX];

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

/* WMO code -> icon index (night variants for clear / partly cloudy) */
static int icon_for(int code, int hour) {
    int night = (hour < 6 || hour >= 21);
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
    fprintf(f, "hourly_start_hour=%d\nhourly_count=%d\n", hourly_start_hour, hourly_count);
    for (int i = 0; i < hourly_count; i++) fprintf(f, "h%d=%.1f,%d\n", i, hourly_temp[i], hourly_code[i]);
    fclose(f);
}

static void load_weather_cache() {
    FILE *f = fopen(WEATHER_CACHE, "r");
    if (!f) return;
    char line[96];
    while (fgets(line, sizeof(line), f)) {
        double d, d2;
        long l, l2;
        int idx;
        if (sscanf(line, "temp=%lf", &d) == 1) weather_temp = d;
        else if (sscanf(line, "code=%ld", &l) == 1) weather_code = (int)l;
        else if (sscanf(line, "fetched_at=%ld", &l) == 1) weather_fetched_at = (time_t)l;
        else if (sscanf(line, "today_max=%lf", &d) == 1) today_max = d;
        else if (sscanf(line, "today_min=%lf", &d) == 1) today_min = d;
        else if (sscanf(line, "tomorrow_max=%lf", &d) == 1) tomorrow_max = d;
        else if (sscanf(line, "tomorrow_min=%lf", &d) == 1) tomorrow_min = d;
        else if (sscanf(line, "have_daily=%ld", &l) == 1) have_daily = (int)l;
        else if (sscanf(line, "hourly_start_hour=%ld", &l) == 1) hourly_start_hour = (int)l;
        else if (sscanf(line, "hourly_count=%ld", &l) == 1) hourly_count = (l > HOURLY_MAX) ? HOURLY_MAX : (int)l;
        else if (sscanf(line, "h%d=%lf,%ld", &idx, &d2, &l2) == 3) {
            if (idx >= 0 && idx < HOURLY_MAX) { hourly_temp[idx] = d2; hourly_code[idx] = (int)l2; }
        }
    }
    fclose(f);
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
            weather_fetched_at = time(NULL);
            logmsg("fetch_weather: parsed current temp=%.1f code=%d", weather_temp, weather_code);

            /* hourly: data starts at 00:00 local today (timezone=auto) */
            const char *hr = strstr(json, "\"hourly\":");
            if (hr) {
                double t48[HOURLY_MAX], c48[HOURLY_MAX];
                int nt = extract_array(hr, "\"temperature_2m\"", t48, HOURLY_MAX);
                int nc = extract_array(hr, "\"weathercode\"", c48, HOURLY_MAX);
                int n = nt < nc ? nt : nc;
                for (int i = 0; i < n; i++) { hourly_temp[i] = t48[i]; hourly_code[i] = (int)c48[i]; }
                hourly_count = n;
                hourly_start_hour = 0;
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
    int base = screen_w < screen_h ? screen_w : screen_h; /* keep sizes sane in landscape */
    font_time     = OpenFont("LiberationSans-Bold", base / 5, 1);
    font_place    = OpenFont("LiberationSans-Bold", base / 18, 1);
    font_tabs     = OpenFont("LiberationSans", base / 24, 1);
    font_temp_big = OpenFont("LiberationSans-Bold", base / 8, 1);
    font_label    = OpenFont("LiberationSans", base / 22, 1);
    font_value    = OpenFont("LiberationSans-Bold", base / 24, 1);
    font_small    = OpenFont("LiberationSans", base / 32, 1);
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

static void draw_dashboard(int full) {
    time_t now = time(NULL);
    struct tm tmnow = *localtime(&now); /* copy: localtime() reuses its buffer */
    struct tm *t = &tmnow;

    int top = panel_h;
    int h = screen_h - top;
    int cx = screen_w / 2;
    FillArea(0, top, screen_w, h, WHITE);

    /* place + date */
    int y = top + h / 30;
    center_text(font_place, BLACK, cx, y, loc_city);
    y += font_place->height + 4;
    char datebuf[64];
    snprintf(datebuf, sizeof(datebuf), "%s, %d %s", weekday_names[t->tm_wday], t->tm_mday, month_names[t->tm_mon]);
    center_text(font_tabs, DGRAY, cx, y, datebuf);

    /* time */
    y += font_tabs->height + h / 40;
    char timebuf[16];
    snprintf(timebuf, sizeof(timebuf), "%02d:%02d", t->tm_hour, t->tm_min);
    center_text(font_time, BLACK, cx, y, timebuf);
    y += font_time->height + h / 40;

    DrawLine(screen_w / 8, y, screen_w - screen_w / 8, y, BLACK);
    y += h / 40;

    /* current weather: icon + big temperature */
    if (weather_code == -1) {
        center_text(font_label, BLACK, cx, y + h / 20, "Weather unavailable");
        y += h / 8;
    } else {
        int idx = icon_for(weather_code, t->tm_hour);
        int isz = 120;
        int tw;
        char tbuf[16];
        snprintf(tbuf, sizeof(tbuf), "%.0f", weather_temp);
        SetFont(font_temp_big, BLACK);
        tw = StringWidth(tbuf);
        int gap = 20;
        int total = isz + gap + tw;
        int x0 = cx - total / 2;
        draw_icon(icon_big[idx], x0, y, isz);
        DrawString(x0 + isz + gap, y + (isz - font_temp_big->height) / 2, tbuf);
        y += isz + 6;
        center_text(font_label, BLACK, cx, y, weather_code_text(weather_code));
        y += font_label->height + h / 40;

        if (have_daily) {
            char buf[48];
            snprintf(buf, sizeof(buf), "Today  %.0f / %.0f", today_max, today_min);
            center_text(font_value, BLACK, cx, y, buf);
            y += font_value->height + 4;
            snprintf(buf, sizeof(buf), "Tomorrow  %.0f / %.0f", tomorrow_max, tomorrow_min);
            center_text(font_value, DGRAY, cx, y, buf);
            y += font_value->height + h / 40;
        }

        /* hourly strip: next HOURS_SHOWN hours */
        if (hourly_count > 0) {
            DrawLine(screen_w / 8, y, screen_w - screen_w / 8, y, LGRAY);
            y += h / 60;
            int col_w = screen_w / HOURS_SHOWN;
            for (int i = 0; i < HOURS_SHOWN; i++) {
                int hi = t->tm_hour + 1 + i - hourly_start_hour;
                if (hi < 0 || hi >= hourly_count) continue;
                int ccx = col_w * i + col_w / 2;
                char hb[16];
                snprintf(hb, sizeof(hb), "%02d:00", (t->tm_hour + 1 + i) % 24);
                center_text(font_small, DGRAY, ccx, y, hb);
                int ii = icon_for(hourly_code[hi], (t->tm_hour + 1 + i) % 24);
                draw_icon(icon_small[ii], ccx - 24, y + font_small->height + 2, 48);
                char tb[16];
                snprintf(tb, sizeof(tb), "%.0f", hourly_temp[hi]);
                center_text(font_value, BLACK, ccx, y + font_small->height + 54, tb);
            }
        }
    }

    /* footer */
    if (weather_fetched_at > 0) {
        struct tm ft = *localtime(&weather_fetched_at);
        char agobuf[48];
        snprintf(agobuf, sizeof(agobuf), "Updated %02d:%02d", ft.tm_hour, ft.tm_min);
        center_text(font_small, DGRAY, cx, screen_h - font_small->height - 6, agobuf);
    } else {
        center_text(font_small, DGRAY, cx, screen_h - font_small->height - 6, "Connecting...");
    }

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
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    int ms = (60 - t->tm_sec) * 1000 + 300;
    ClearTimer(tick);
    SetHardTimer("dashboard_tick", tick, ms);
}

/* location (daily) + weather (every 30 min); blocking, so call after drawing */
static int refresh_data() {
    int did = 0;
    time_t now = time(NULL);
    if (loc_fetched_at == 0 || now - loc_fetched_at >= GEO_REFRESH_SEC) {
        locate();
        did = 1;
    }
    now = time(NULL);
    if (weather_fetched_at == 0 || now - weather_fetched_at >= WEATHER_REFRESH_SEC) {
        fetch_weather();
        did = 1;
    }
    return did;
}

static void tick() {
    time_t now = time(NULL);
    struct tm tmnow = *localtime(&now);

    /* full e-ink refresh on the first tick of every FULL_REFRESH_MIN slot
       (:00, :15, :30, :45); partial refresh for the other minutes */
    int new_slot = (hour_key(&tmnow) != last_full_key);
    draw_dashboard(new_slot);

    /* refresh weather AFTER drawing so the clock never waits for the network */
    if (refresh_data()) draw_dashboard(0);

    schedule_next_tick();
}

static int main_handler(int type, int par1, int par2) {
    switch (type) {
        case EVT_INIT:
            logmsg("EVT_INIT: start");
            trim_log();
            SetGSensor(); /* enable rotation events */
            screen_w = ScreenWidth();
            screen_h = ScreenHeight();
            open_fonts();
            load_icons();
            SetPanelType(PANEL_ENABLED);
            panel_h = PanelHeight();

            load_location_cache();
            load_weather_cache();
            draw_dashboard(1); /* time + cached weather immediately */

            if (refresh_data()) draw_dashboard(0);

            schedule_next_tick();
            logmsg("EVT_INIT: done");
            break;
        case EVT_ORIENTATION:
            logmsg("EVT_ORIENTATION: par1=%d", par1);
            SetGlobalOrientation(par1);
            screen_w = ScreenWidth();
            screen_h = ScreenHeight();
            open_fonts();
            panel_h = PanelHeight();
            draw_dashboard(1);
            break;
        case EVT_SHOW:
            draw_dashboard(1); /* returning to the app: clean full refresh */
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

int main() {
    logmsg("==== main() starting, pid=%d ====", (int)getpid());
    InkViewMain(main_handler);
    logmsg("==== InkViewMain returned ====");
    return 0;
}
