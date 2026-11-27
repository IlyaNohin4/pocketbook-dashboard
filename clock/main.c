#include "inkview.h"
#include <time.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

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

static ifont *big_font;
static ifont *mid_font;
static ifont *small_font;

static int current_tab = TAB_NIGHTSTAND;
static int tab_bar_h = 70;

static int updates_since_full = 0;

/* ---- user-configurable settings ---- */
static int use_24h = 1;              /* 1 = 24h format, 0 = 12h with AM/PM */
static int update_interval_sec = 60; /* how often passive tabs redraw */
static int full_refresh_every = 10;  /* partial updates between full e-ink refreshes */

/* ---- alarm state ---- */
static int alarm_enabled = 0;
static int alarm_hour = 7;
static int alarm_min = 0;
static int alarm_fired_this_minute = 0;
static int alarm_fired_today = 0;
static int alarm_last_check_yday = -1; /* day-of-year the above flag applies to */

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
        if (sscanf(line, "alarm_enabled=%d", &alarm_enabled) == 1) continue;
        if (sscanf(line, "alarm_hour=%d", &alarm_hour) == 1) continue;
        if (sscanf(line, "alarm_min=%d", &alarm_min) == 1) continue;
        if (sscanf(line, "use_24h=%d", &use_24h) == 1) continue;
        if (sscanf(line, "update_interval_sec=%d", &update_interval_sec) == 1) continue;
        if (sscanf(line, "full_refresh_every=%d", &full_refresh_every) == 1) continue;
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
    fprintf(f, "alarm_enabled=%d\n", alarm_enabled);
    fprintf(f, "alarm_hour=%d\n", alarm_hour);
    fprintf(f, "alarm_min=%d\n", alarm_min);
    fprintf(f, "use_24h=%d\n", use_24h);
    fprintf(f, "update_interval_sec=%d\n", update_interval_sec);
    fprintf(f, "full_refresh_every=%d\n", full_refresh_every);
    for (int i = 0; i < world_count; i++) {
        fprintf(f, "world=%s;%d\n", world[i].name, world[i].offset_hours);
    }
    fclose(f);
}

/* ---- geometry helpers ---- */
static int content_h() { return ScreenHeight() - tab_bar_h; }

static irect alarm_toggle_rect, alarm_edit_rect;
static irect world_add_rect, world_del_rect;
static irect sw_startpause_rect, sw_reset_rect;
static irect timer_set_rect, timer_startpause_rect, timer_reset_rect;

static void center_text(ifont *f, int color, int y, const char *s) {
    SetFont(f, color);
    int w = StringWidth(s);
    DrawString((ScreenWidth() - w) / 2, y, s);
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

/* ---- tab bar ---- */
static void draw_tab_bar() {
    int w = ScreenWidth();
    int h = ScreenHeight();
    int seg = w / TAB_COUNT;
    int y0 = h - tab_bar_h;

    FillArea(0, y0, w, tab_bar_h, WHITE);
    DrawLine(0, y0, w, y0, BLACK);

    for (int i = 0; i < TAB_COUNT; i++) {
        int x0 = i * seg;
        if (i == current_tab) {
            FillArea(x0, y0, seg, tab_bar_h, BLACK);
            SetFont(small_font, WHITE);
        } else {
            SetFont(small_font, BLACK);
        }
        int tw = StringWidth(tab_names[i]);
        int tx = x0 + (seg - tw) / 2;
        if (tx < x0 + 2) tx = x0 + 2;
        DrawString(tx, y0 + (tab_bar_h - 20) / 2, tab_names[i]);
    }
}

/* ---- alarm tab ---- */
static void draw_alarm() {
    char buf[32];
    format_hm(buf, sizeof(buf), alarm_hour, alarm_min);
    center_text(big_font, BLACK, 60, buf);

    int w = ScreenWidth();
    int by = 200;
    int bw = w - 80, bh = 60;

    alarm_toggle_rect = (irect){40, by, bw, bh};
    FillArea(alarm_toggle_rect.x, alarm_toggle_rect.y, alarm_toggle_rect.w, alarm_toggle_rect.h, alarm_enabled ? BLACK : WHITE);
    DrawRect(alarm_toggle_rect.x, alarm_toggle_rect.y, alarm_toggle_rect.w, alarm_toggle_rect.h, BLACK);
    center_text(mid_font, alarm_enabled ? WHITE : BLACK, by + 15, alarm_enabled ? "On" : "Off");

    alarm_edit_rect = (irect){40, by + bh + 30, bw, bh};
    DrawRect(alarm_edit_rect.x, alarm_edit_rect.y, alarm_edit_rect.w, alarm_edit_rect.h, BLACK);
    center_text(mid_font, BLACK, alarm_edit_rect.y + 15, "Set Time");
}

static void alarm_time_entered(char *text) {
    int h, m;
    if (sscanf(text, "%d:%d", &h, &m) == 2 && h >= 0 && h <= 23 && m >= 0 && m <= 59) {
        alarm_hour = h;
        alarm_min = m;
        alarm_fired_this_minute = 0;
        save_config();
    }
    draw_alarm();
    draw_tab_bar();
    FullUpdate();
}

static void flash_alert() {
    for (int i = 0; i < 4; i++) {
        FillArea(0, 0, ScreenWidth(), ScreenHeight(), BLACK);
        FullUpdate();
        FillArea(0, 0, ScreenWidth(), ScreenHeight(), WHITE);
        FullUpdate();
    }
}

/* reset the "fired today" flag when the day changes */
static void reset_daily_flag_if_needed(struct tm *t) {
    if (alarm_last_check_yday != t->tm_yday) {
        alarm_last_check_yday = t->tm_yday;
        alarm_fired_today = 0;
    }
}

static void check_alarm(struct tm *t) {
    if (!alarm_enabled) return;
    reset_daily_flag_if_needed(t);
    if (t->tm_hour == alarm_hour && t->tm_min == alarm_min) {
        if (!alarm_fired_this_minute) {
            alarm_fired_this_minute = 1;
            alarm_fired_today = 1;
            /* visual alert: no guaranteed speaker, so flash the screen */
            flash_alert();
            char buf[32];
            format_hm(buf, sizeof(buf), alarm_hour, alarm_min);
            Message(ICON_INFORMATION, "Alarm", buf, 0);
        }
    } else {
        alarm_fired_this_minute = 0;
    }
}

/* called when the app opens/resumes: if the alarm time already passed
   today and we never caught it live (app was closed or device asleep
   at that exact minute), tell the user instead of silently skipping it */
static void check_missed_alarm() {
    if (!alarm_enabled) return;
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    reset_daily_flag_if_needed(t);
    if (alarm_fired_today) return;

    int now_minutes = t->tm_hour * 60 + t->tm_min;
    int alarm_minutes = alarm_hour * 60 + alarm_min;
    if (now_minutes > alarm_minutes) {
        alarm_fired_today = 1;
        char hm[32];
        format_hm(hm, sizeof(hm), alarm_hour, alarm_min);
        char buf[48];
        snprintf(buf, sizeof(buf), "Missed at %s", hm);
        Message(ICON_WARNING, "Alarm", buf, 0);
    }
}

/* ---- world clock tab ---- */
static void draw_world() {
    time_t now = time(NULL);
    struct tm *lt = localtime(&now);
    int local_off_min = lt->tm_gmtoff / 60;

    int y = 20;
    SetFont(small_font, BLACK);
    char local_hm[32];
    format_hm(local_hm, sizeof(local_hm), lt->tm_hour, lt->tm_min);
    char hdr[48];
    snprintf(hdr, sizeof(hdr), "Local: %s", local_hm);
    DrawString(20, y, hdr);
    y += 40;
    DrawLine(0, y, ScreenWidth(), y, BLACK);
    y += 20;

    for (int i = 0; i < world_count; i++) {
        time_t utc = now + local_off_min * 60; /* back to UTC */
        time_t city_time = utc + world[i].offset_hours * 3600;
        struct tm *ct = gmtime(&city_time);
        char city_hm[32];
        format_hm(city_hm, sizeof(city_hm), ct->tm_hour, ct->tm_min);
        char line[64];
        snprintf(line, sizeof(line), "%-16s %s (UTC%+d)", world[i].name, city_hm, world[i].offset_hours);
        DrawString(20, y, line);
        y += 36;
    }

    int bw = (ScreenWidth() - 60) / 2;
    int by = content_h() - 80;
    world_add_rect = (irect){20, by, bw, 60};
    world_del_rect = (irect){40 + bw, by, bw, 60};
    DrawRect(world_add_rect.x, world_add_rect.y, world_add_rect.w, world_add_rect.h, BLACK);
    center_text(mid_font, BLACK, by + 15, "+ Add");
    DrawRect(world_del_rect.x, world_del_rect.y, world_del_rect.w, world_del_rect.h, BLACK);
    center_text(mid_font, BLACK, by + 15, "Remove Last");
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
    center_text(big_font, BLACK, 100, buf);

    int w = ScreenWidth();
    int bw = (w - 60) / 2;
    int by = 280;
    sw_startpause_rect = (irect){20, by, bw, 70};
    sw_reset_rect = (irect){40 + bw, by, bw, 70};
    DrawRect(sw_startpause_rect.x, sw_startpause_rect.y, sw_startpause_rect.w, sw_startpause_rect.h, BLACK);
    center_text(mid_font, BLACK, by + 20, sw_running ? "Pause" : "Start");
    DrawRect(sw_reset_rect.x, sw_reset_rect.y, sw_reset_rect.w, sw_reset_rect.h, BLACK);
    center_text(mid_font, BLACK, by + 20, "Reset");
}

/* ---- timer tab ---- */
static void draw_timer() {
    long rem = timer_remaining;
    char buf[32];
    snprintf(buf, sizeof(buf), "%02ld:%02ld:%02ld", rem / 3600, (rem / 60) % 60, rem % 60);
    center_text(big_font, BLACK, 100, buf);

    int w = ScreenWidth();
    int bw = (w - 80) / 3;
    int by = 280;
    timer_set_rect = (irect){20, by, bw, 70};
    timer_startpause_rect = (irect){40 + bw, by, bw, 70};
    timer_reset_rect = (irect){60 + bw * 2, by, bw, 70};
    DrawRect(timer_set_rect.x, timer_set_rect.y, timer_set_rect.w, timer_set_rect.h, BLACK);
    center_text(small_font, BLACK, by + 25, "Set");
    DrawRect(timer_startpause_rect.x, timer_startpause_rect.y, timer_startpause_rect.w, timer_startpause_rect.h, BLACK);
    center_text(small_font, BLACK, by + 25, timer_running ? "Pause" : "Start");
    DrawRect(timer_reset_rect.x, timer_reset_rect.y, timer_reset_rect.w, timer_reset_rect.h, BLACK);
    center_text(small_font, BLACK, by + 25, "Reset");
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
    for (int i = 0; i < 4; i++) {
        FillArea(0, 0, ScreenWidth(), ScreenHeight(), BLACK);
        FullUpdate();
        FillArea(0, 0, ScreenWidth(), ScreenHeight(), WHITE);
        FullUpdate();
    }
    Message(ICON_INFORMATION, "Timer", "Time's up", 0);
}

/* ---- night stand tab ---- */
static void draw_nightstand() {
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    char timebuf[32], datebuf[64];
    format_hm(timebuf, sizeof(timebuf), t->tm_hour, t->tm_min);
    strftime(datebuf, sizeof(datebuf), "%A, %d %B %Y", t);

    int h = content_h();
    center_text(big_font, BLACK, h / 2 - 60, timebuf);
    center_text(small_font, BLACK, h / 2 + 40, datebuf);
}

/* ---- master redraw ---- */
static void redraw(int full) {
    int w = ScreenWidth();
    int h = ScreenHeight();
    FillArea(0, 0, w, content_h(), WHITE);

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
        PartialUpdate(0, 0, w, h);
        updates_since_full++;
    }
}

/* ---- timer tick (every second) ---- */
static int second_counter = 0;

static void tick() {
    second_counter++;
    struct tm *t;
    time_t now = time(NULL);
    t = localtime(&now);

    if (t->tm_sec == 0 || second_counter == 1) {
        check_alarm(t);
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
    int h = ScreenHeight();
    if (y >= h - tab_bar_h) {
        int seg = ScreenWidth() / TAB_COUNT;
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
            if (point_in(alarm_toggle_rect, x, y)) {
                alarm_enabled = !alarm_enabled;
                alarm_fired_this_minute = 0;
                save_config();
                redraw(0);
            } else if (point_in(alarm_edit_rect, x, y)) {
                snprintf(buf, sizeof(buf), "%02d:%02d", alarm_hour, alarm_min);
                OpenKeyboard("Alarm time (HH:MM)", buf, sizeof(buf), KBD_NORMAL, alarm_time_entered);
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

    OpenMenu(settings_items, 0, 0, 0, settings_menu_handler);
}

/* ---- main event handler ---- */
static int main_handler(int type, int par1, int par2) {
    switch (type) {
        case EVT_INIT:
            /* Literal font names, not the DEFAULTFONT/iv_get_default_font()
               macros: that function may not exist on older firmware, and an
               unresolved symbol means the whole binary fails to launch
               silently (no error dialog at all). These plain family names
               have been valid since the earliest SDK versions. */
            big_font = OpenFont("LiberationSans-Bold", 64, 1);
            mid_font = OpenFont("LiberationSans", 28, 1);
            small_font = OpenFont("LiberationSans", 22, 1);
            load_config();
            timer_remaining = timer_total;
            redraw(1);
            check_missed_alarm();
            SetHardTimer("clock_tick", tick, 1000);
            break;
        case EVT_SHOW:
            redraw(1);
            check_missed_alarm();
            break;
        case EVT_POINTERUP:
            handle_tap(par1, par2);
            break;
        case EVT_KEYPRESS:
            if (par1 == KEY_BACK || par1 == KEY_HOME) {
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
            ClearTimer(tick);
            save_config();
            break;
    }
    return 0;
}

int main() {
    InkViewMain(main_handler);
    return 0;
}
