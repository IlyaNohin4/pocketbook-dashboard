#include "inkview.h"
#include <time.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

/* ---- debug logging (same approach as the clock app: plain text file,
   opened/closed/flushed on every call so the last line survives even a
   hard crash, since an Explorer-tap launch gives us no visible stdout) */
#define LOG_FILE CONFIGPATH "/notes.log"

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

/* ---- storage: one .txt file per note in a dedicated folder ---- */
#define NOTES_DIR CONFIGPATH "/notesdata"
#define MAX_NOTES 200
#define MAX_CONTENT 4000
#define TITLE_LEN 64

typedef struct {
    char path[300];
    char title[TITLE_LEN];
    time_t mtime;
} note_entry_t;

static note_entry_t notes[MAX_NOTES];
static int notes_count = 0;

static int screen_w, screen_h;
static ifont *font_title;   /* header, "Notes" */
static ifont *font_row;     /* list row titles */
static ifont *font_small;   /* dates, buttons */

#define ROWS_PER_PAGE 10
static int page = 0;

static irect new_rect;
static irect row_rect[ROWS_PER_PAGE];
static irect delete_rect[ROWS_PER_PAGE];
static irect prev_rect, next_rect;

static int editing_index = -1; /* index into notes[], or -1 for "new note" */
static char edit_buf[MAX_CONTENT];

/* ---- screen update strategy ----
   FullUpdate() does a full grayscale flashing refresh - correct but slow,
   and calling it twice back-to-back (as the original version did: once
   from the keyboard-close callback, once again from EVT_SHOW right after)
   can cause the second one to be dropped by the e-ink controller, which
   looked like "notes only save every other time". System apps use the
   fast black/white update for routine redraws (DynamicUpdateBW) and only
   do an occasional full refresh to clear ghosting - same pattern as the
   clock app's full_refresh_every. */
static int updates_since_full = 0;
#define FULL_REFRESH_EVERY 8

static void smart_update() {
    if (updates_since_full >= FULL_REFRESH_EVERY) {
        FullUpdate();
        updates_since_full = 0;
    } else {
        DynamicUpdateBW(0, 0, screen_w, screen_h);
        updates_since_full++;
    }
}

/* ---- helpers ---- */
static int note_cmp(const void *a, const void *b) {
    const note_entry_t *na = (const note_entry_t *)a;
    const note_entry_t *nb = (const note_entry_t *)b;
    if (na->mtime == nb->mtime) return 0;
    return na->mtime > nb->mtime ? -1 : 1; /* newest first */
}

static void first_line_title(const char *path, char *out, size_t out_sz) {
    FILE *f = fopen(path, "r");
    out[0] = 0;
    if (!f) return;
    if (fgets(out, (int)out_sz, f)) {
        size_t len = strlen(out);
        while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r')) {
            out[--len] = 0;
        }
    }
    fclose(f);
    if (out[0] == 0) strncpy(out, "(empty note)", out_sz - 1);
}

static void load_notes_list() {
    notes_count = 0;
    DIR *d = opendir(NOTES_DIR);
    if (!d) {
        logmsg("load_notes_list: opendir failed on %s", NOTES_DIR);
        return;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL && notes_count < MAX_NOTES) {
        size_t len = strlen(de->d_name);
        if (len < 5 || strcmp(de->d_name + len - 4, ".txt") != 0) continue;

        char full[300];
        snprintf(full, sizeof(full), "%s/%s", NOTES_DIR, de->d_name);

        struct stat st;
        if (stat(full, &st) != 0) continue;

        strncpy(notes[notes_count].path, full, sizeof(notes[notes_count].path) - 1);
        first_line_title(full, notes[notes_count].title, sizeof(notes[notes_count].title));
        notes[notes_count].mtime = st.st_mtime;
        notes_count++;
    }
    closedir(d);
    qsort(notes, notes_count, sizeof(note_entry_t), note_cmp);
    logmsg("load_notes_list: found %d notes", notes_count);
}

static void load_note_content(const char *path, char *buf, size_t buf_sz) {
    buf[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f) return;
    size_t n = fread(buf, 1, buf_sz - 1, f);
    buf[n] = 0;
    fclose(f);
}

static void save_note_content(const char *path, const char *content) {
    FILE *f = fopen(path, "w");
    if (!f) {
        logmsg("save_note_content: fopen failed on %s", path);
        return;
    }
    fputs(content, f);
    fclose(f);
}

static void center_text_in_rect(ifont *f, int color, irect r, const char *s) {
    SetFont(f, color);
    int w = StringWidth(s);
    DrawString(r.x + (r.w - w) / 2, r.y + (r.h - 36) / 2, s);
}

/* truncate a string to fit within max_w pixels in the given font, appending
   "..." if it had to cut anything */
static void truncate_to_width(ifont *f, const char *in, char *out, size_t out_sz, int max_w) {
    SetFont(f, BLACK);
    strncpy(out, in, out_sz - 1);
    out[out_sz - 1] = 0;
    if (StringWidth(out) <= max_w) return;

    size_t len = strlen(out);
    while (len > 0) {
        len--;
        out[len] = 0;
        char tmp[300];
        snprintf(tmp, sizeof(tmp), "%s...", out);
        if (StringWidth(tmp) <= max_w) {
            strncpy(out, tmp, out_sz - 1);
            out[out_sz - 1] = 0;
            return;
        }
    }
}

/* ---- drawing ---- */
static void draw_list() {
    int margin = screen_w / 24;
    int header_h = screen_h / 12;
    int row_h = screen_h / 13;

    FillArea(0, 0, screen_w, screen_h, WHITE);

    SetFont(font_title, BLACK);
    DrawString(margin, (header_h - 50) / 2, "Notes");

    int new_w = screen_w / 4;
    new_rect = (irect){screen_w - margin - new_w, (header_h - row_h + 10) / 2 + 10, new_w, row_h - 10};
    DrawRect(new_rect.x, new_rect.y, new_rect.w, new_rect.h, BLACK);
    center_text_in_rect(font_small, BLACK, new_rect, "+ New");

    int list_top = header_h + 10;
    DrawLine(0, list_top, screen_w, list_top, BLACK);

    int total_pages = (notes_count + ROWS_PER_PAGE - 1) / ROWS_PER_PAGE;
    if (total_pages == 0) total_pages = 1;
    if (page >= total_pages) page = total_pages - 1;
    if (page < 0) page = 0;

    int start = page * ROWS_PER_PAGE;
    int shown = notes_count - start;
    if (shown > ROWS_PER_PAGE) shown = ROWS_PER_PAGE;
    if (shown < 0) shown = 0;

    if (notes_count == 0) {
        SetFont(font_row, BLACK);
        DrawString(margin, list_top + row_h, "No notes yet - tap + New to add one");
    }

    int del_w = screen_w / 10;

    for (int i = 0; i < shown; i++) {
        int idx = start + i;
        int ry = list_top + i * row_h;

        row_rect[i] = (irect){0, ry, screen_w - del_w - margin, row_h};
        delete_rect[i] = (irect){screen_w - margin - del_w, ry + 8, del_w, row_h - 16};

        char line[300];
        truncate_to_width(font_row, notes[idx].title, line, sizeof(line), row_rect[i].w - margin * 2);
        SetFont(font_row, BLACK);
        DrawString(margin, ry + (row_h - 40) / 2, line);

        DrawRect(delete_rect[i].x, delete_rect[i].y, delete_rect[i].w, delete_rect[i].h, BLACK);
        SetFont(font_small, BLACK);
        int xw = StringWidth("X");
        DrawString(delete_rect[i].x + (delete_rect[i].w - xw) / 2,
                   delete_rect[i].y + (delete_rect[i].h - 36) / 2, "X");

        DrawLine(0, ry + row_h, screen_w, ry + row_h, BLACK);
    }

    if (total_pages > 1) {
        int bw = screen_w / 5;
        int by = screen_h - row_h - margin;
        prev_rect = (irect){margin, by, bw, row_h};
        next_rect = (irect){screen_w - margin - bw, by, bw, row_h};
        DrawRect(prev_rect.x, prev_rect.y, prev_rect.w, prev_rect.h, BLACK);
        center_text_in_rect(font_small, BLACK, prev_rect, "< Prev");
        DrawRect(next_rect.x, next_rect.y, next_rect.w, next_rect.h, BLACK);
        center_text_in_rect(font_small, BLACK, next_rect, "Next >");

        char pg[32];
        snprintf(pg, sizeof(pg), "Page %d/%d", page + 1, total_pages);
        SetFont(font_small, BLACK);
        int pw = StringWidth(pg);
        DrawString((screen_w - pw) / 2, by + (row_h - 36) / 2, pg);
    } else {
        prev_rect = (irect){0, 0, 0, 0};
        next_rect = (irect){0, 0, 0, 0};
    }

    smart_update();
}

/* ---- editing ---- */
static void note_saved(char *text) {
    if (editing_index == -1) {
        /* new note: only create a file if the user actually typed something */
        if (text[0] != 0) {
            char path[300];
            time_t now = time(NULL);
            int suffix = 0;
            do {
                if (suffix == 0) {
                    snprintf(path, sizeof(path), "%s/note_%ld.txt", NOTES_DIR, (long)now);
                } else {
                    snprintf(path, sizeof(path), "%s/note_%ld_%d.txt", NOTES_DIR, (long)now, suffix);
                }
                suffix++;
            } while (access(path, F_OK) == 0 && suffix < 100);
            save_note_content(path, text);
            logmsg("note_saved: created %s", path);
        }
    } else if (editing_index >= 0 && editing_index < notes_count) {
        save_note_content(notes[editing_index].path, text);
        logmsg("note_saved: updated %s", notes[editing_index].path);
    }
    editing_index = -1;
    load_notes_list();
    draw_list();
    logmsg("note_saved: redraw done");
}

static void open_note_editor(int index) {
    editing_index = index;
    if (index == -1) {
        edit_buf[0] = 0;
    } else {
        load_note_content(notes[index].path, edit_buf, sizeof(edit_buf));
    }
    OpenKeyboard(index == -1 ? "New note" : "Edit note", edit_buf, sizeof(edit_buf), KBD_NORMAL, note_saved);
}

/* ---- touch handling ---- */
static int point_in(irect r, int x, int y) {
    return r.w > 0 && r.h > 0 && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static void handle_tap(int x, int y) {
    logmsg("handle_tap: x=%d y=%d page=%d notes_count=%d", x, y, page, notes_count);

    if (point_in(new_rect, x, y)) {
        open_note_editor(-1);
        return;
    }
    if (point_in(prev_rect, x, y)) {
        if (page > 0) { page--; draw_list(); }
        return;
    }
    if (point_in(next_rect, x, y)) {
        page++;
        draw_list();
        return;
    }

    int start = page * ROWS_PER_PAGE;
    int shown = notes_count - start;
    if (shown > ROWS_PER_PAGE) shown = ROWS_PER_PAGE;
    if (shown < 0) shown = 0;

    for (int i = 0; i < shown; i++) {
        if (point_in(delete_rect[i], x, y)) {
            remove(notes[start + i].path);
            logmsg("handle_tap: deleted %s", notes[start + i].path);
            load_notes_list();
            draw_list();
            return;
        }
        if (point_in(row_rect[i], x, y)) {
            open_note_editor(start + i);
            return;
        }
    }
}

/* ---- main event handler ---- */
static int main_handler(int type, int par1, int par2) {
    logmsg("handler: type=%d par1=%d par2=%d", type, par1, par2);
    switch (type) {
        case EVT_INIT:
            logmsg("EVT_INIT: start");
            screen_w = ScreenWidth();
            screen_h = ScreenHeight();
            logmsg("EVT_INIT: screen_w=%d screen_h=%d", screen_w, screen_h);

            font_title = OpenFont("LiberationSans-Bold", screen_w / 14, 1);
            font_row = OpenFont("LiberationSans", screen_w / 22, 1);
            font_small = OpenFont("LiberationSans", screen_w / 28, 1);
            logmsg("EVT_INIT: fonts loaded");

            mkdir(NOTES_DIR, 0777);
            load_notes_list();
            draw_list();
            logmsg("EVT_INIT: done");
            break;
        case EVT_SHOW:
            /* EVT_INIT already draws the first frame, and every action that
               changes the list (save/delete/page) redraws itself. Drawing
               again here too caused a second full-screen update right after
               the first on every launch and after every keyboard close -
               two e-ink refreshes back to back, with the second sometimes
               silently dropped by the controller (looked like notes only
               saving "every other time"). Single source of truth instead. */
            logmsg("EVT_SHOW: no-op (drawing is driven by the actions themselves)");
            break;
        case EVT_POINTERUP:
            handle_tap(par1, par2);
            break;
        case EVT_KEYPRESS:
            if (par1 == KEY_BACK || par1 == KEY_HOME) {
                logmsg("EVT_KEYPRESS: BACK/HOME -> CloseApp");
                CloseApp();
            }
            break;
        case EVT_EXIT:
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
