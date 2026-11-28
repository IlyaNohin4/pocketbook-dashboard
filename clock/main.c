#include "inkview.h"
#include <time.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <unistd.h>

/* ---- debug logging ----
   Writes to a plain text file on the device so we can see what happened
   even when the app was launched by tapping the icon in Explorer (where
   there is no terminal to watch stdout). Every call opens+closes+flushes
   immediately so the last line written survives even a hard crash. */
#define LOG_FILE CONFIGPATH "/clock.log"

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

/* ---- layout ---- */
#define TAB_COUNT 5
#define TAB_ALARM     0
#define TAB_WORLD     1
#define TAB_STOPWATCH 2
#define TAB_TIMER     3
#define TAB_NIGHTSTAND 4

static const char *tab_names[TAB_COUNT] = {
    "Alarm", "World Clock", "Stopwatch", "Timer", "Night Stand"
};

/* fonts, sized proportionally to the real screen in EVT_INIT (not fixed
   pixel constants - those assumed a screen several times smaller than
   this device's actual 1072x1448) */
static ifont *font_xl;      /* hero numbers: clock face, stopwatch, timer */
static ifont *font_lg;      /* list rows, big buttons */
static ifont *font_md;      /* secondary text, smaller buttons */
static ifont *font_tab;     /* tab bar labels, unselected */
static ifont *font_tab_sel; /* tab bar labels, selected (bold) */

static int current_tab = TAB_ALARM;
static int tab_bar_h;    /* set from ScreenHeight() in EVT_INIT */
static int screen_w, screen_h;

static int updates_since_full = 0;

/* ---- user-configurable settings ---- */
static int use_24h = 1;              /* 1 = 24h format, 0 = 12h with AM/PM */
static int update_interval_sec = 60; /* how often passive tabs redraw */
static int full_refresh_every = 10;  /* partial updates between full e-ink refreshes */

/* ---- alarms (multiple, Samsung-Clock-style) ---- */
#define MAX_ALARMS 8
typedef struct {
    int hour, min;
    int enabled;
    int fired_this_minute;
    int fired_today;
} alarm_t;
static alarm_t alarms[MAX_ALARMS];
static int alarm_count = 0;
static int alarm_last_check_yday = -1;
static irect alarm_row_toggle[MAX_ALARMS];
static irect alarm_row_edit[MAX_ALARMS];
static irect alarm_row_delete[MAX_ALARMS];
static irect alarm_add_rect;
static int editing_alarm_index = -1; /* which alarm the keyboard callback should update, or -1 for "new" */

/* ---- world clock state ---- */
#define MAX_WORLD 8
typedef struct { char name[24]; int offset_hours; } worldclock_t;
static worldclock_t world[MAX_WORLD];
static int world_count = 0;

/* ---- stopwatch state ---- */
static int sw_running = 0;
static long sw_elapsed = 0;   /* seconds */
static time_t sw_started_at = 0;

/* ---- timer state ---- */
static int timer_running = 0;
static long timer_total = 0;     /* seconds */
static long timer_remaining = 0; /* seconds */

/* ---- config persistence ---- */
#define CFG_FILE CONFIGPATH "/clock.cfg"

static void load_config() {
    FILE *f = fopen(CFG_FILE, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "use_24h=%d", &use_24h) == 1) continue;
        if (sscanf(line, "update_interval_sec=%d", &update_interval_sec) == 1) continue;
        if (sscanf(line, "full_refresh_every=%d", &full_refresh_every) == 1) continue;
        int h, m, en;
        if (sscanf(line, "alarm=%d:%d:%d", &h, &m, &en) == 3 && alarm_count < MAX_ALARMS) {
            alarms[alarm_count].hour = h;
            alarms[alarm_count].min = m;
            alarms[alarm_count].enabled = en;
            alarm_count++;
            continue;
        }
        char name[24]; int off;
        if (sscanf(line, "world=%23[^;];%d", name, &off) == 2 && world_count < MAX_WORLD) {
            strncpy(world[world_count].name, name, sizeof(world[world_count].name) - 1);
            world[world_count].offset_hours = off;
            world_count++;
        }
    }
    fclose(f);
}

static void save_config() {
    FILE *f = fopen(CFG_FILE, "w");
    if (!f) return;
    fprintf(f, "use_24h=%d\n", use_24h);
    fprintf(f, "update_interval_sec=%d\n", update_interval_sec);
    fprintf(f, "full_refresh_every=%d\n", full_refresh_every);
    for (int i = 0; i < alarm_count; i++) {
        fprintf(f, "alarm=%d:%d:%d\n", alarms[i].hour, alarms[i].min, alarms[i].enabled);
    }
    for (int i = 0; i < world_count; i++) {
        fprintf(f, "world=%s;%d\n", world[i].name, world[i].offset_hours);
    }
    fclose(f);
}

/* ---- geometry helpers ---- */
static int content_h() { return screen_h - tab_bar_h; }

static irect world_add_rect, world_del_rect;
static irect sw_startpause_rect, sw_reset_rect;
static irect timer_set_rect, timer_startpause_rect, timer_reset_rect;

static void center_text(ifont *f, int color, int y, const char *s) {
    SetFont(f, color);
    int w = StringWidth(s);
    DrawString((screen_w - w) / 2, y, s);
}

/* center text within an arbitrary rect, rather than the full screen width */
static void center_text_in_rect(ifont *f, int color, irect r, const char *s) {
    SetFont(f, color);
    int w = StringWidth(s);
    DrawString(r.x + (r.w - w) / 2, r.y + (r.h - 36) / 2, s);
}

/* format HH:MM respecting the use_24h setting; storage is always 24h internally */
static void format_hm(char *buf, size_t sz, int hour, int min) {
    if (use_24h) {
        snprintf(buf, sz, "%02d:%02d", hour, min);
    } else {
        int h12 = hour % 12;
        if (h12 == 0) h12 = 12;
        snprintf(buf, sz, "%d:%02d %s", h12, min, hour < 12 ? "AM" : "PM");
    }
}

/* ---- tab bar ----
   Drawn at the TOP (y=0..tab_bar_h). Earlier this was at the bottom, but
   on-device testing showed the touchscreen's y coordinates and the visible
   panel are offset from each other for this unit/firmware: touches logged
   near the bottom of the coordinate space land where the user visually
   sees the top of the screen. Simplest fix without guessing at a 180-degree
   transform for every draw call: put the bar at the coordinate range that
   corresponds to the visible top. */
static void draw_tab_bar() {
    int seg = screen_w / TAB_COUNT;
    int y0 = 0;

    FillArea(0, y0, screen_w, tab_bar_h, WHITE);
    DrawLine(0, tab_bar_h, screen_w, tab_bar_h, BLACK);

    int text_y = y0 + (tab_bar_h - 36) / 2;

    for (int i = 0; i < TAB_COUNT; i++) {
        int x0 = i * seg;
        int selected = (i == current_tab);
        SetFont(selected ? font_tab_sel : font_tab, BLACK);
        int tw = StringWidth(tab_names[i]);
        int tx = x0 + (seg - tw) / 2;
        if (tx < x0 + 2) tx = x0 + 2;
        DrawString(tx, text_y, tab_names[i]);
        if (selected) {
            int underline_y = text_y + 40;
            DrawLine(tx, underline_y, tx + tw, underline_y, BLACK);
            DrawLine(tx, underline_y + 1, tx + tw, underline_y + 1, BLACK);
        }
    }
}

/* ---- alarm tab (list of alarms, Samsung-Clock style) ---- */
static void draw_alarm() {
    int margin = screen_w / 24;
    int row_h = screen_h / 11;
    int y = tab_bar_h + screen_h / 40;

    SetFont(font_lg, BLACK);
    DrawString(margin, y, "Alarms");

    int add_w = screen_w - margin * 2;
    alarm_add_rect = (irect){margin, y + row_h, add_w, row_h - 10};
    DrawRect(alarm_add_rect.x, alarm_add_rect.y, alarm_add_rect.w, alarm_add_rect.h, BLACK);
    center_text(font_md, BLACK, alarm_add_rect.y + (alarm_add_rect.h - 36) / 2, "+ Add Alarm");

    y += row_h * 2 + 10;

    if (alarm_count == 0) {
        SetFont(font_md, BLACK);
        DrawString(margin, y, "No alarms set");
    }

    for (int i = 0; i < alarm_count; i++) {
        int ry = y + i * row_h;
        char hm[32];
        format_hm(hm, sizeof(hm), alarms[i].hour, alarms[i].min);

        DrawLine(margin, ry, screen_w - margin, ry, BLACK);

        /* tap the time itself to edit */
        alarm_row_edit[i] = (irect){margin, ry + 4, screen_w / 2, row_h - 10};
        SetFont(font_lg, BLACK);
        DrawString(margin, ry + (row_h - 50) / 2, hm);

        /* toggle on/off */
        int toggle_w = screen_w / 5;
        int toggle_x = screen_w - margin - toggle_w * 2 - 20;
        alarm_row_toggle[i] = (irect){toggle_x, ry + 4, toggle_w, row_h - 10};
        DrawRect(alarm_row_toggle[i].x, alarm_row_toggle[i].y, alarm_row_toggle[i].w, alarm_row_toggle[i].h, BLACK);
        if (alarms[i].enabled) {
            FillArea(alarm_row_toggle[i].x, alarm_row_toggle[i].y, alarm_row_toggle[i].w, alarm_row_toggle[i].h, BLACK);
        }
        center_text_in_rect(font_md, alarms[i].enabled ? WHITE : BLACK, alarm_row_toggle[i],
                             alarms[i].enabled ? "On" : "Off");

        /* delete */
        int del_w = toggle_w;
        int del_x = screen_w - margin - del_w;
        alarm_row_delete[i] = (irect){del_x, ry + 4, del_w, row_h - 10};
        DrawRect(alarm_row_delete[i].x, alarm_row_delete[i].y, alarm_row_delete[i].w, alarm_row_delete[i].h, BLACK);
        SetFont(font_md, BLACK);
        int xw = StringWidth("X");
        DrawString(del_x + (del_w - xw) / 2, alarm_row_delete[i].y + (alarm_row_delete[i].h - 36) / 2, "X");
    }
}

static void alarm_time_entered(char *text) {
    int h, m;
    if (sscanf(text, "%d:%d", &h, &m) == 2 && h >= 0 && h <= 23 && m >= 0 && m <= 59) {
        if (editing_alarm_index >= 0 && editing_alarm_index < alarm_count) {
            alarms[editing_alarm_index].hour = h;
            alarms[editing_alarm_index].min = m;
            alarms[editing_alarm_index].fired_this_minute = 0;
            alarms[editing_alarm_index].fired_today = 0;
        } else if (alarm_count < MAX_ALARMS) {
            alarms[alarm_count].hour = h;
            alarms[alarm_count].min = m;
            alarms[alarm_count].enabled = 1;
            alarms[alarm_count].fired_this_minute = 0;
            alarms[alarm_count].fired_today = 0;
            alarm_count++;
        }
        save_config();
    }
    draw_alarm();
    draw_tab_bar();
    FullUpdate();
}

static void flash_alert() {
    for (int i = 0; i < 4; i++) {
        FillArea(0, 0, screen_w, screen_h, BLACK);
        FullUpdate();
        FillArea(0, 0, screen_w, screen_h, WHITE);
        FullUpdate();
    }
}

/* reset each alarm's "fired today" flag when the day changes */
static void reset_daily_flags_if_needed(struct tm *t) {
    if (alarm_last_check_yday != t->tm_yday) {
        alarm_last_check_yday = t->tm_yday;
        for (int i = 0; i < alarm_count; i++) alarms[i].fired_today = 0;
    }
}

static void check_alarms(struct tm *t) {
    reset_daily_flags_if_needed(t);
    for (int i = 0; i < alarm_count; i++) {
        if (!alarms[i].enabled) continue;
        if (t->tm_hour == alarms[i].hour && t->tm_min == alarms[i].min) {
            if (!alarms[i].fired_this_minute) {
                alarms[i].fired_this_minute = 1;
                alarms[i].fired_today = 1;
                flash_alert();
                char buf[32];
                format_hm(buf, sizeof(buf), alarms[i].hour, alarms[i].min);
                Message(ICON_INFORMATION, "Alarm", buf, 0);
            }
        } else {
            alarms[i].fired_this_minute = 0;
        }
    }
}

/* called when the app opens/resumes: catch any alarm whose time already
   passed today without having fired live (app closed / device asleep) */
static void check_missed_alarms() {
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    reset_daily_flags_if_needed(t);
    int now_minutes = t->tm_hour * 60 + t->tm_min;

    for (int i = 0; i < alarm_count; i++) {
        if (!alarms[i].enabled || alarms[i].fired_today) continue;
        int alarm_minutes = alarms[i].hour * 60 + alarms[i].min;
        if (now_minutes > alarm_minutes) {
            alarms[i].fired_today = 1;
            char hm[32];
            format_hm(hm, sizeof(hm), alarms[i].hour, alarms[i].min);
            char buf[48];
            snprintf(buf, sizeof(buf), "Missed at %s", hm);
            Message(ICON_WARNING, "Alarm", buf, 0);
        }
    }
}

/* ---- world clock tab ---- */
static void draw_world() {
    time_t now = time(NULL);
    struct tm *lt = localtime(&now);
    int local_off_min = lt->tm_gmtoff / 60;

    int margin = screen_w / 24;
    int row_h = screen_h / 14;
    int y = tab_bar_h + screen_h / 40;

    SetFont(font_lg, BLACK);
    char local_hm[32];
    format_hm(local_hm, sizeof(local_hm), lt->tm_hour, lt->tm_min);
    char hdr[48];
    snprintf(hdr, sizeof(hdr), "Local: %s", local_hm);
    DrawString(margin, y, hdr);
    y += row_h;
    DrawLine(0, y, screen_w, y, BLACK);
    y += row_h / 2;

    SetFont(font_md, BLACK);
    for (int i = 0; i < world_count; i++) {
        time_t utc = now + local_off_min * 60; /* back to UTC */
        time_t city_time = utc + world[i].offset_hours * 3600;
        struct tm *ct = gmtime(&city_time);
        char city_hm[32];
        format_hm(city_hm, sizeof(city_hm), ct->tm_hour, ct->tm_min);
        char line[64];
        snprintf(line, sizeof(line), "%-16s %s (UTC%+d)", world[i].name, city_hm, world[i].offset_hours);
        DrawString(margin, y, line);
        y += row_h;
    }

    int bw = (screen_w - margin * 3) / 2;
    int by = screen_h - row_h * 2;
    world_add_rect = (irect){margin, by, bw, row_h};
    world_del_rect = (irect){margin * 2 + bw, by, bw, row_h};
    DrawRect(world_add_rect.x, world_add_rect.y, world_add_rect.w, world_add_rect.h, BLACK);
    center_text(font_md, BLACK, by + (row_h - 36) / 2, "+ Add");
    DrawRect(world_del_rect.x, world_del_rect.y, world_del_rect.w, world_del_rect.h, BLACK);
    center_text(font_md, BLACK, by + (row_h - 36) / 2, "Remove Last");
}

static void world_entered(char *text) {
    char name[24]; int off;
    if (sscanf(text, "%23[^;];%d", name, &off) == 2 && world_count < MAX_WORLD) {
        strncpy(world[world_count].name, name, sizeof(world[world_count].name) - 1);
        world[world_count].offset_hours = off;
        world_count++;
        save_config();
    }
    draw_world();
    draw_tab_bar();
    FullUpdate();
}

/* ---- stopwatch tab ---- */
static void draw_stopwatch() {
    long total = sw_elapsed;
    if (sw_running) total += (long)(time(NULL) - sw_started_at);
    char buf[32];
    snprintf(buf, sizeof(buf), "%02ld:%02ld:%02ld", total / 3600, (total / 60) % 60, total % 60);
    center_text(font_xl, BLACK, tab_bar_h + content_h() / 3, buf);

    int margin = screen_w / 24;
    int bw = (screen_w - margin * 3) / 2;
    int by = tab_bar_h + content_h() / 2 + screen_h / 10;
    int bh = screen_h / 11;
    sw_startpause_rect = (irect){margin, by, bw, bh};
    sw_reset_rect = (irect){margin * 2 + bw, by, bw, bh};
    DrawRect(sw_startpause_rect.x, sw_startpause_rect.y, sw_startpause_rect.w, sw_startpause_rect.h, BLACK);
    center_text(font_lg, BLACK, by + (bh - 50) / 2, sw_running ? "Pause" : "Start");
    DrawRect(sw_reset_rect.x, sw_reset_rect.y, sw_reset_rect.w, sw_reset_rect.h, BLACK);
    center_text(font_lg, BLACK, by + (bh - 50) / 2, "Reset");
}

/* ---- timer tab ---- */
static void draw_timer() {
    long rem = timer_remaining;
    char buf[32];
    snprintf(buf, sizeof(buf), "%02ld:%02ld:%02ld", rem / 3600, (rem / 60) % 60, rem % 60);
    center_text(font_xl, BLACK, tab_bar_h + content_h() / 3, buf);

    int margin = screen_w / 24;
    int bw = (screen_w - margin * 4) / 3;
    int by = tab_bar_h + content_h() / 2 + screen_h / 10;
    int bh = screen_h / 11;
    timer_set_rect = (irect){margin, by, bw, bh};
    timer_startpause_rect = (irect){margin * 2 + bw, by, bw, bh};
    timer_reset_rect = (irect){margin * 3 + bw * 2, by, bw, bh};
    DrawRect(timer_set_rect.x, timer_set_rect.y, timer_set_rect.w, timer_set_rect.h, BLACK);
    center_text(font_md, BLACK, by + (bh - 36) / 2, "Set");
    DrawRect(timer_startpause_rect.x, timer_startpause_rect.y, timer_startpause_rect.w, timer_startpause_rect.h, BLACK);
    center_text(font_md, BLACK, by + (bh - 36) / 2, timer_running ? "Pause" : "Start");
    DrawRect(timer_reset_rect.x, timer_reset_rect.y, timer_reset_rect.w, timer_reset_rect.h, BLACK);
    center_text(font_md, BLACK, by + (bh - 36) / 2, "Reset");
}

static void timer_minutes_entered(char *text) {
    int minutes = atoi(text);
    if (minutes > 0) {
        timer_total = (long)minutes * 60;
        timer_remaining = timer_total;
        timer_running = 0;
    }
    draw_timer();
    draw_tab_bar();
    FullUpdate();
}

static void timer_fire() {
    timer_running = 0;
    flash_alert();
    Message(ICON_INFORMATION, "Timer", "Time's up", 0);
}

/* Fixed English names - strftime's %A/%B depend on the device's locale,
   which may not be English even though our own UI text is. */
static const char *weekday_names[7] = {
    "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"
};
static const char *month_names[12] = {
    "January", "February", "March", "April", "May", "June",
    "July", "August", "September", "October", "November", "December"
};

/* ---- night stand tab ---- */
static void draw_nightstand() {
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    char timebuf[32], datebuf[64];
    format_hm(timebuf, sizeof(timebuf), t->tm_hour, t->tm_min);
    snprintf(datebuf, sizeof(datebuf), "%s, %d %s %d",
             weekday_names[t->tm_wday], t->tm_mday, month_names[t->tm_mon], t->tm_year + 1900);

    int h = content_h();
    center_text(font_xl, BLACK, tab_bar_h + h / 2 - 100, timebuf);
    center_text(font_md, BLACK, tab_bar_h + h / 2 + 60, datebuf);
}

/* ---- master redraw ---- */
static void redraw(int full) {
    FillArea(0, tab_bar_h, screen_w, content_h(), WHITE);

    switch (current_tab) {
        case TAB_ALARM: draw_alarm(); break;
        case TAB_WORLD: draw_world(); break;
        case TAB_STOPWATCH: draw_stopwatch(); break;
        case TAB_TIMER: draw_timer(); break;
        case TAB_NIGHTSTAND: draw_nightstand(); break;
    }
    draw_tab_bar();

    if (full || updates_since_full >= full_refresh_every) {
        FullUpdate();
        updates_since_full = 0;
    } else {
        PartialUpdate(0, 0, screen_w, screen_h);
        updates_since_full++;
    }
}

/* ---- timer tick (every second) ---- */
static int second_counter = 0;

static void tick() {
    second_counter++;
    time_t now = time(NULL);
    struct tm *t = localtime(&now);

    if (t->tm_sec == 0 || second_counter == 1) {
        check_alarms(t);
    }

    if (timer_running) {
        if (timer_remaining > 0) {
            timer_remaining--;
            if (timer_remaining == 0) {
                redraw(1);
                timer_fire();
                return;
            }
        }
    }

    int live_tab = (current_tab == TAB_STOPWATCH && sw_running) ||
                   (current_tab == TAB_TIMER && timer_running);

    if (live_tab || (second_counter % update_interval_sec == 0)) {
        redraw(0);
    }
}

/* ---- touch handling ---- */
static int point_in(irect r, int x, int y) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static void handle_tap(int x, int y) {
    logmsg("handle_tap: x=%d y=%d current_tab=%d", x, y, current_tab);
    if (y < tab_bar_h) {
        int seg = screen_w / TAB_COUNT;
        int tab = x / seg;
        if (tab >= 0 && tab < TAB_COUNT && tab != current_tab) {
            current_tab = tab;
            redraw(1);
        }
        return;
    }

    char buf[32];
    switch (current_tab) {
        case TAB_ALARM:
            if (point_in(alarm_add_rect, x, y)) {
                editing_alarm_index = -1;
                buf[0] = 0;
                OpenKeyboard("New alarm time (HH:MM)", buf, sizeof(buf), KBD_NORMAL, alarm_time_entered);
                return;
            }
            for (int i = 0; i < alarm_count; i++) {
                if (point_in(alarm_row_toggle[i], x, y)) {
                    alarms[i].enabled = !alarms[i].enabled;
                    alarms[i].fired_this_minute = 0;
                    save_config();
                    redraw(0);
                    return;
                }
                if (point_in(alarm_row_delete[i], x, y)) {
                    for (int j = i; j < alarm_count - 1; j++) alarms[j] = alarms[j + 1];
                    alarm_count--;
                    save_config();
                    redraw(1);
                    return;
                }
                if (point_in(alarm_row_edit[i], x, y)) {
                    editing_alarm_index = i;
                    format_hm(buf, sizeof(buf), alarms[i].hour, alarms[i].min);
                    /* editing always shown/parsed as 24h HH:MM regardless of
                       the 12h display setting, to keep parsing simple */
                    snprintf(buf, sizeof(buf), "%02d:%02d", alarms[i].hour, alarms[i].min);
                    OpenKeyboard("Alarm time (HH:MM)", buf, sizeof(buf), KBD_NORMAL, alarm_time_entered);
                    return;
                }
            }
            break;
        case TAB_WORLD:
            if (point_in(world_add_rect, x, y)) {
                buf[0] = 0;
                OpenKeyboard("City;offset (e.g. Tokyo;9)", buf, sizeof(buf), KBD_NORMAL, world_entered);
            } else if (point_in(world_del_rect, x, y)) {
                if (world_count > 0) { world_count--; save_config(); }
                redraw(0);
            }
            break;
        case TAB_STOPWATCH:
            if (point_in(sw_startpause_rect, x, y)) {
                if (sw_running) {
                    sw_elapsed += (long)(time(NULL) - sw_started_at);
                    sw_running = 0;
                } else {
                    sw_started_at = time(NULL);
                    sw_running = 1;
                }
                redraw(0);
            } else if (point_in(sw_reset_rect, x, y)) {
                sw_running = 0;
                sw_elapsed = 0;
                redraw(0);
            }
            break;
        case TAB_TIMER:
            if (point_in(timer_set_rect, x, y)) {
                buf[0] = 0;
                OpenKeyboard("Minutes", buf, sizeof(buf), KBD_NUMERIC, timer_minutes_entered);
            } else if (point_in(timer_startpause_rect, x, y)) {
                if (timer_remaining > 0) timer_running = !timer_running;
                redraw(0);
            } else if (point_in(timer_reset_rect, x, y)) {
                timer_running = 0;
                timer_remaining = timer_total;
                redraw(0);
            }
            break;
    }
}

/* ---- settings menu ---- */
static imenu settings_items[5];
static char settings_fmt_text[48];
static char settings_interval_text[48];
static char settings_refresh_text[48];

static void settings_menu_handler(int index) {
    switch (index) {
        case 1: /* toggle 12/24h */
            use_24h = !use_24h;
            save_config();
            break;
        case 2: /* cycle update interval: 1 -> 5 -> 15 -> 1 min */
            if (update_interval_sec == 60) update_interval_sec = 300;
            else if (update_interval_sec == 300) update_interval_sec = 900;
            else update_interval_sec = 60;
            save_config();
            break;
        case 3: /* cycle full-refresh-every: 5 -> 10 -> 20 -> 5 */
            if (full_refresh_every == 5) full_refresh_every = 10;
            else if (full_refresh_every == 10) full_refresh_every = 20;
            else full_refresh_every = 5;
            save_config();
            break;
        default:
            break;
    }
    redraw(1);
}

static void open_settings_menu() {
    snprintf(settings_fmt_text, sizeof(settings_fmt_text), "Time format: %s", use_24h ? "24h" : "12h (AM/PM)");
    snprintf(settings_interval_text, sizeof(settings_interval_text), "Screen update: every %d min",
             update_interval_sec / 60);
    snprintf(settings_refresh_text, sizeof(settings_refresh_text), "Full refresh: every %d updates",
             full_refresh_every);

    settings_items[0] = (imenu){ITEM_HEADER, 0, "Clock Settings", NULL};
    settings_items[1] = (imenu){ITEM_ACTIVE, 1, settings_fmt_text, NULL};
    settings_items[2] = (imenu){ITEM_ACTIVE, 2, settings_interval_text, NULL};
    settings_items[3] = (imenu){ITEM_ACTIVE, 3, settings_refresh_text, NULL};
    settings_items[4] = (imenu){0, 0, NULL, NULL};

    /* -1,-1 centers the menu; 0,0 (the previous value) anchored it to the
       top-left corner of the screen, which made it easy to miss entirely */
    OpenMenu(settings_items, 0, -1, -1, settings_menu_handler);
}

/* ---- main event handler ---- */
static int main_handler(int type, int par1, int par2) {
    logmsg("handler: type=%d par1=%d par2=%d", type, par1, par2);
    switch (type) {
        case EVT_INIT:
            logmsg("EVT_INIT: start");
            screen_w = ScreenWidth();
            screen_h = ScreenHeight();
            tab_bar_h = screen_h / 9;
            logmsg("EVT_INIT: screen_w=%d screen_h=%d tab_bar_h=%d", screen_w, screen_h, tab_bar_h);

            /* Literal font names, not the DEFAULTFONT/iv_get_default_font()
               macros: that function may not exist on older firmware, and an
               unresolved symbol means the whole binary fails to launch
               silently (no error dialog at all). These plain family names
               have been valid since the earliest SDK versions. Sizes are
               proportional to the real screen width/height, not fixed
               pixel constants assumed for a much smaller screen. */
            font_xl = OpenFont("LiberationSans-Bold", screen_w / 7, 1);
            logmsg("EVT_INIT: font_xl=%p", (void*)font_xl);
            font_lg = OpenFont("LiberationSans-Bold", screen_w / 16, 1);
            logmsg("EVT_INIT: font_lg=%p", (void*)font_lg);
            font_md = OpenFont("LiberationSans", screen_w / 22, 1);
            logmsg("EVT_INIT: font_md=%p", (void*)font_md);
            font_tab = OpenFont("LiberationSans", screen_w / 30, 1);
            logmsg("EVT_INIT: font_tab=%p", (void*)font_tab);
            font_tab_sel = OpenFont("LiberationSans-Bold", screen_w / 30, 1);
            logmsg("EVT_INIT: font_tab_sel=%p", (void*)font_tab_sel);

            logmsg("EVT_INIT: loading config from %s", LOG_FILE);
            load_config();
            logmsg("EVT_INIT: config loaded, alarm_count=%d world_count=%d", alarm_count, world_count);
            timer_remaining = timer_total;
            logmsg("EVT_INIT: calling redraw(1)");
            redraw(1);
            logmsg("EVT_INIT: redraw done, calling check_missed_alarms");
            check_missed_alarms();
            logmsg("EVT_INIT: calling SetHardTimer");
            SetHardTimer("clock_tick", tick, 1000);
            logmsg("EVT_INIT: done");
            break;
        case EVT_SHOW:
            logmsg("EVT_SHOW: start");
            redraw(1);
            check_missed_alarms();
            logmsg("EVT_SHOW: done");
            break;
        case EVT_POINTERUP:
            handle_tap(par1, par2);
            break;
        case EVT_KEYPRESS:
            if (par1 == KEY_BACK || par1 == KEY_HOME) {
                logmsg("EVT_KEYPRESS: BACK/HOME -> CloseApp");
                CloseApp();
            } else if (par1 == KEY_LEFT) {
                current_tab = (current_tab + TAB_COUNT - 1) % TAB_COUNT;
                redraw(1);
            } else if (par1 == KEY_RIGHT) {
                current_tab = (current_tab + 1) % TAB_COUNT;
                redraw(1);
            } else if (par1 == KEY_MENU) {
                open_settings_menu();
            }
            break;
        case EVT_EXIT:
            logmsg("EVT_EXIT: start");
            ClearTimer(tick);
            save_config();
            logmsg("EVT_EXIT: done");
            break;
    }
    return 0;
}

int main() {
    logmsg("==== main() starting, pid=%d ====", (int)getpid());
    InkViewMain(main_handler);
    logmsg("==== InkViewMain returned, exiting main() ====");
    return 0;
}
