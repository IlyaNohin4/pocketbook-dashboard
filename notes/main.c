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

/* System status bar (time/wifi/battery) at the top, like every other
   PocketBook app shows - SetPanelType(PANEL_ENABLED) turns it on, and
   our own content is drawn below it, offset by panel_h. */
static int panel_h;

#define ROWS_PER_PAGE 10
static int page = 0;

static irect new_rect;
static irect row_rect[ROWS_PER_PAGE];
static irect delete_rect[ROWS_PER_PAGE];
static irect prev_rect, next_rect;

static int editing_index = -1; /* index into notes[], or -1 for "new note" */
static char edit_title[TITLE_LEN];
static char edit_body[MAX_CONTENT];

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

/* list-row label: the note's title line, or - if the user left the title
   blank but did write body text - the first line of the body instead.
   Empty notes (no title, no body) are deleted on save, so this should
   rarely need the fallback, but a file created outside the app could
   still be title-less. */
static void first_line_title(const char *path, char *out, size_t out_sz) {
    FILE *f = fopen(path, "r");
    out[0] = 0;
    if (!f) return;
    char line[300];
    while (fgets(line, (int)sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = 0;
        }
        if (line[0] != 0) {
            strncpy(out, line, out_sz - 1);
            out[out_sz - 1] = 0;
            break;
        }
    }
    fclose(f);
    if (out[0] == 0) strncpy(out, "(untitled)", out_sz - 1);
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

/* splits a note file's stored "title\nbody..." format into separate
   title/body buffers, for the two-step title+text editor */
static void load_note_title_body(const char *path, char *title, size_t title_sz,
                                  char *body, size_t body_sz) {
    title[0] = 0;
    body[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(title, (int)title_sz, f)) {
        size_t len = strlen(title);
        while (len > 0 && (title[len - 1] == '\n' || title[len - 1] == '\r')) {
            title[--len] = 0;
        }
    }
    size_t n = fread(body, 1, body_sz - 1, f);
    body[n] = 0;
    /* the stored format is "title\nbody", so body here starts with the
       newline that followed the title line - drop it */
    if (body[0] == '\n') memmove(body, body + 1, n);
    else if (body[0] == '\r' && body[1] == '\n') memmove(body, body + 2, n - 1);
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

/* ---- drawing ----
   Styled after the device's own apps (Calendar & Clock, Settings): plain
   centered caps title in a thin header bar, a full-width hairline under
   it, borderless list rows separated by hairlines instead of boxed
   buttons, a small "..." accessory on the right of each row (opens a
   native OpenMenu, like Settings rows do) instead of a drawn "X", and a
   bottom nav bar in the "< TODAY >" pattern instead of boxed Prev/Next
   buttons. */
static void draw_list() {
    int margin = screen_w / 24;
    int header_h = screen_h / 18;
    int row_h = screen_h / 13;
    int top = panel_h; /* everything of ours sits below the system status bar */

    FillArea(0, top, screen_w, screen_h - top, WHITE);

    SetFont(font_title, BLACK);
    const char *title = "NOTES";
    int tw = StringWidth(title);
    DrawString((screen_w - tw) / 2, top + (header_h - font_title->height) / 2, title);

    /* "+" accessory, top-right of the header - no box, matches the plain
       icon-only corners of the reference screens */
    int plus_w = screen_w / 10;
    new_rect = (irect){screen_w - plus_w, top, plus_w, header_h};
    SetFont(font_title, BLACK);
    int pw = StringWidth("+");
    DrawString(new_rect.x + (new_rect.w - pw) / 2, top + (header_h - font_title->height) / 2, "+");

    DrawLine(0, top + header_h, screen_w, top + header_h, BLACK);

    int list_top = top + header_h;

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
        DrawString(margin, list_top + row_h / 2, "No notes yet - tap + to add one");
    }

    int accessory_w = screen_w / 10;

    for (int i = 0; i < shown; i++) {
        int idx = start + i;
        int ry = list_top + i * row_h;

        row_rect[i] = (irect){0, ry, screen_w - accessory_w, row_h};
        delete_rect[i] = (irect){screen_w - accessory_w, ry, accessory_w, row_h};

        char line[300];
        truncate_to_width(font_row, notes[idx].title, line, sizeof(line), row_rect[i].w - margin * 2);
        SetFont(font_row, BLACK);
        DrawString(margin, ry + (row_h - font_row->height) / 2, line);

        SetFont(font_small, DGRAY);
        int xw = StringWidth("...");
        DrawString(delete_rect[i].x + (delete_rect[i].w - xw) / 2,
                   ry + (row_h - font_small->height) / 2, "...");

        DrawLine(0, ry + row_h, screen_w, ry + row_h, BLACK);
    }

    /* bottom nav bar, "< Page X/Y >" in place of the reference's "< TODAY >" */
    int by = screen_h - row_h;
    DrawLine(0, by, screen_w, by, BLACK);

    int arrow_w = screen_w / 8;
    prev_rect = (irect){0, by, arrow_w, row_h};
    next_rect = (irect){screen_w - arrow_w, by, arrow_w, row_h};

    if (total_pages > 1) {
        SetFont(font_row, BLACK);
        DrawString(prev_rect.x + margin, by + (row_h - font_row->height) / 2, "<");
        DrawString(next_rect.x + next_rect.w - margin - StringWidth(">"), by + (row_h - font_row->height) / 2, ">");
    }

    char pg[32];
    if (total_pages > 1) {
        snprintf(pg, sizeof(pg), "PAGE %d/%d", page + 1, total_pages);
    } else {
        snprintf(pg, sizeof(pg), "%d NOTE%s", notes_count, notes_count == 1 ? "" : "S");
    }
    SetFont(font_small, BLACK);
    int pgw = StringWidth(pg);
    DrawString((screen_w - pgw) / 2, by + (row_h - font_small->height) / 2, pg);

    smart_update();
}

/* ---- editing: two steps, Title then Text ----
   A note with no title AND no body is pointless clutter, so it's deleted
   (or, for a brand-new note, simply never created) rather than left
   behind as "(empty note)". */
static void body_entered(char *text) {
    (void)text; /* text == edit_body, already updated in place */

    int is_empty = (edit_title[0] == 0 && edit_body[0] == 0);

    if (editing_index == -1) {
        if (!is_empty) {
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

            char content[TITLE_LEN + MAX_CONTENT + 2];
            snprintf(content, sizeof(content), "%s\n%s", edit_title, edit_body);
            save_note_content(path, content);
            logmsg("body_entered: created %s", path);
        }
    } else if (editing_index >= 0 && editing_index < notes_count) {
        if (is_empty) {
            remove(notes[editing_index].path);
            logmsg("body_entered: deleted now-empty %s", notes[editing_index].path);
        } else {
            char content[TITLE_LEN + MAX_CONTENT + 2];
            snprintf(content, sizeof(content), "%s\n%s", edit_title, edit_body);
            save_note_content(notes[editing_index].path, content);
            logmsg("body_entered: updated %s", notes[editing_index].path);
        }
    }

    editing_index = -1;
    load_notes_list();
    draw_list();
    logmsg("body_entered: redraw done");
}

static void title_entered(char *text) {
    (void)text; /* text == edit_title, already updated in place */
    OpenKeyboard("Note text", edit_body, sizeof(edit_body), KBD_NORMAL, body_entered);
}

static void open_note_editor(int index) {
    editing_index = index;
    if (index == -1) {
        edit_title[0] = 0;
        edit_body[0] = 0;
    } else {
        load_note_title_body(notes[index].path, edit_title, sizeof(edit_title), edit_body, sizeof(edit_body));
    }
    OpenKeyboard("Title", edit_title, sizeof(edit_title), KBD_NORMAL, title_entered);
}

/* ---- per-row "..." menu (Edit / Delete), native OpenMenu like the
   device's own Settings rows use for their "..." accessory ---- */
static int menu_target_index = -1;
static imenu row_menu_items[4];

static void row_menu_handler(int index) {
    if (menu_target_index < 0 || menu_target_index >= notes_count) return;
    if (index == 1) {
        open_note_editor(menu_target_index);
    } else if (index == 2) {
        remove(notes[menu_target_index].path);
        logmsg("row_menu_handler: deleted %s", notes[menu_target_index].path);
        load_notes_list();
        draw_list();
    }
}

static void open_row_menu(int idx, int x, int y) {
    menu_target_index = idx;
    row_menu_items[0] = (imenu){ITEM_HEADER, 0, "Note", NULL};
    row_menu_items[1] = (imenu){ITEM_ACTIVE, 1, "Edit", NULL};
    row_menu_items[2] = (imenu){ITEM_ACTIVE, 2, "Delete", NULL};
    row_menu_items[3] = (imenu){0, 0, NULL, NULL};
    OpenMenu(row_menu_items, 0, x, y, row_menu_handler);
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
            open_row_menu(start + i, x, y);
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

            font_title = OpenFont("LiberationSans-Bold", screen_w / 20, 1);
            font_row = OpenFont("LiberationSans", screen_w / 22, 1);
            font_small = OpenFont("LiberationSans", screen_w / 28, 1);
            /* Log what actually got loaded - if "LiberationSans" isn't an
               installed font file on this unit, OpenFont may silently fall
               back to some built-in default instead of failing, which would
               explain a font that doesn't match the system apps. */
            logmsg("EVT_INIT: font_title name=%s family=%s height=%d",
                   font_title ? font_title->name : "(null)",
                   font_title ? font_title->family : "(null)",
                   font_title ? font_title->height : -1);
            logmsg("EVT_INIT: font_row name=%s family=%s height=%d",
                   font_row ? font_row->name : "(null)",
                   font_row ? font_row->family : "(null)",
                   font_row ? font_row->height : -1);
            {
                char **fl = EnumFonts();
                int fi = 0;
                while (fl && fl[fi] && fi < 60) {
                    logmsg("EVT_INIT: installed font[%d]=%s", fi, fl[fi]);
                    fi++;
                }
            }
            logmsg("EVT_INIT: fonts loaded");

            SetPanelType(PANEL_ENABLED);
            panel_h = PanelHeight();
            logmsg("EVT_INIT: panel enabled, panel_h=%d", panel_h);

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
