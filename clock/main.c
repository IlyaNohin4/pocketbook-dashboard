#include "inkview.h"
#include <time.h>
#include <stdio.h>

static ifont *big_font;
static ifont *small_font;

static void draw_clock() {
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    char timebuf[32];
    char datebuf[64];
    strftime(timebuf, sizeof(timebuf), "%H:%M:%S", t);
    strftime(datebuf, sizeof(datebuf), "%A, %d %B %Y", t);

    int w = ScreenWidth();
    int h = ScreenHeight();

    FillArea(0, 0, w, h, WHITE);

    SetFont(big_font, BLACK);
    int tw = StringWidth(timebuf);
    DrawString((w - tw) / 2, h / 2 - 60, timebuf);

    SetFont(small_font, BLACK);
    int dw = StringWidth(datebuf);
    DrawString((w - dw) / 2, h / 2 + 40, datebuf);

    PartialUpdate(0, 0, w, h);
}

static void tick() {
    draw_clock();
}

static int main_handler(int type, int par1, int par2) {
    switch (type) {
        case EVT_INIT:
            big_font = OpenFont("LiberationMono", 72, 1);
            small_font = OpenFont("LiberationMono", 24, 1);
            draw_clock();
            SetHardTimer("clock_tick", tick, 1000);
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
