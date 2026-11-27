#include "inkview.h"
#include <time.h>
#include <stdio.h>

static ifont *big_font;
static ifont *small_font;
static int updates_since_full = 0;

/* Full e-ink refresh every N partial updates, to clear ghosting that
   partial updates leave behind. The reader's own "refresh after N pages"
   setting only applies to the built-in book viewer's page turns, not to
   updates our app triggers itself, so we track this ourselves. */
#define FULL_REFRESH_EVERY 10

static void draw_clock() {
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    char timebuf[32];
    char datebuf[64];
    strftime(timebuf, sizeof(timebuf), "%H:%M", t);
    strftime(datebuf, sizeof(datebuf), "%A, %d %B %Y", t);

    int w = ScreenWidth();
    int h = ScreenHeight();

    FillArea(0, 0, w, h, WHITE);

    /* System-style top panel with title, same as other built-in apps use */
    int top = DrawPanel(NULL, "", "Часы", -1);

    SetFont(big_font, BLACK);
    int tw = StringWidth(timebuf);
    DrawString((w - tw) / 2, top + (h - top) / 2 - 60, timebuf);

    SetFont(small_font, BLACK);
    int dw = StringWidth(datebuf);
    DrawString((w - dw) / 2, top + (h - top) / 2 + 40, datebuf);

    if (updates_since_full >= FULL_REFRESH_EVERY) {
        FullUpdate();
        updates_since_full = 0;
    } else {
        PartialUpdate(0, 0, w, h);
        updates_since_full++;
    }
}

static void tick() {
    draw_clock();
}

static int main_handler(int type, int par1, int par2) {
    switch (type) {
        case EVT_INIT:
            big_font = OpenFont(DEFAULTFONTB, 72, 1);
            small_font = OpenFont(DEFAULTFONT, 24, 1);
            draw_clock();
            SetHardTimer("clock_tick", tick, 60000);
            break;
        case EVT_SHOW:
            draw_clock();
            break;
        case EVT_KEYPRESS:
            if (par1 == KEY_BACK || par1 == KEY_HOME) {
                CloseApp();
            }
            break;
        case EVT_EXIT:
            ClearTimer(tick);
            break;
    }
    return 0;
}

int main() {
    InkViewMain(main_handler);
    return 0;
}
