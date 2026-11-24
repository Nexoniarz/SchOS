// SPDX-License-Identifier: GPL-2.0-or-later
#include <IcyusKit.h>

#include <X11/keysym.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define LIST_TOP 83
#define ROW_H 42
#define DETAIL_H 126

struct volume {
    char path[PATH_MAX], source[PATH_MAX], type[32];
    double used, available, capacity;
    int read_only, have_space;
};

struct volumes {
    struct volume *items;
    int count, selection, first, unavailable;
    // Motion (IcyusKit): the selection travelling to its row, the meter
    // settling, and the two buttons under the pointer.
    ik_anim sel_y, used, lift[2], sink[2];
    int hover;
};

static void
unescape(char *path)
{
    char *write = path;
    for (const char *p = path; *p; p++) {
        if (*p == '\\' && p[1] >= '0' && p[1] <= '3' &&
            p[2] >= '0' && p[2] <= '7' && p[3] >= '0' && p[3] <= '7') {
            int code = (p[1] - '0') * 64 + (p[2] - '0') * 8 + p[3] - '0';
            if (code == ' ' || code == '\t' || code == '\n' || code == '\\') {
                *write++ = (char)code;
                p += 3;
                continue;
            }
        }
        *write++ = *p;
    }
    *write = 0;
}

static int
listed(const char *path, const char *source, const char *type)
{
    static const char *const folders[] = { "/Volumes", "/media", "/mnt" };
    if (strcmp(path, "/") == 0 || source[0] == '@' || strcmp(type, "schfs") == 0)
        return 1;
    if (strncmp(source, "/dev/", 5) == 0 && strcmp(type, "devtmpfs") != 0 && strncmp(path, "/dev", 4) != 0)
        return 1;
    for (unsigned i = 0; i < sizeof folders / sizeof folders[0]; i++) {
        size_t n = strlen(folders[i]);
        if (strncmp(path, folders[i], n) == 0 && (path[n] == '/' || path[n] == 0))
            return 1;
    }
    return 0;
}

// Peel off the four trailing fields so SchOS mount points with literal spaces
// work as well as paths with the usual /proc/mounts octal escaping.
static int
parse_mount(char *line, struct volume *v)
{
    char *fields[4];
    char *end = line + strlen(line);
    for (int i = 3; i >= 0; i--) {
        while (end > line && strchr(" \t\n\r", end[-1]))
            end--;
        *end = 0;
        while (end > line && end[-1] != ' ' && end[-1] != '\t')
            end--;
        if (end == line || !*end)
            return 0;
        fields[i] = end;
    }
    while (end > line && (end[-1] == ' ' || end[-1] == '\t'))
        end--;
    *end = 0;
    char *path = strpbrk(line, " \t");
    if (!path)
        return 0;
    *path++ = 0;
    path += strspn(path, " \t");
    unescape(line);
    unescape(path);
    if (path[0] != '/' || !listed(path, line, fields[0]) ||
        strlen(path) >= sizeof v->path || strlen(line) >= sizeof v->source)
        return 0;

    strcpy(v->path, path);
    strcpy(v->source, line);
    snprintf(v->type, sizeof v->type, "%s", fields[0]);
    v->read_only = strncmp(fields[1], "ro", 2) == 0 && (fields[1][2] == ',' || !fields[1][2]);
    struct statvfs fs;
    if (statvfs(path, &fs) == 0) {
        double unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
        v->capacity = (double)fs.f_blocks * unit;
        v->used = (double)(fs.f_blocks - (fs.f_bfree > fs.f_blocks ? fs.f_blocks : fs.f_bfree)) * unit;
        v->available = (double)fs.f_bavail * unit;
        v->have_space = unit > 0 && fs.f_blocks > 0;
        v->read_only |= (fs.f_flag & ST_RDONLY) != 0;
    }
    return 1;
}

static int
by_path(const void *a, const void *b)
{
    const struct volume *x = a, *y = b;
    return strcmp(x->path, y->path);
}

static void
refresh(void *state)
{
    struct volumes *s = state;
    char selected[PATH_MAX] = "";
    if (s->count && s->selection < s->count)
        strcpy(selected, s->items[s->selection].path);
    FILE *f = fopen("/proc/mounts", "r");
    struct volume *items = NULL, v;
    int count = 0, capacity = 0, failed = !f;
    if (f) {
        char *line = NULL;
        size_t cap = 0;
        while (getline(&line, &cap, f) >= 0) {
            v = (struct volume){ 0 };
            if (!parse_mount(line, &v))
                continue;
            int i = 0;
            for (; i < count; i++)
                if (strcmp(items[i].path, v.path) == 0)
                    break;
            if (i < count) {
                items[i] = v;
                continue;
            }
            if (count == capacity) {
                int next = capacity ? capacity * 2 : 8;
                struct volume *larger = realloc(items, (size_t)next * sizeof *items);
                if (!larger) {
                    failed = 1;
                    break;
                }
                items = larger;
                capacity = next;
            }
            items[count++] = v;
        }
        failed |= ferror(f);
        free(line);
        fclose(f);
    }
    free(s->items);
    if (count > 1)
        qsort(items, count, sizeof *items, by_path);
    s->items = items;
    s->count = count;
    s->selection = 0;
    s->unavailable = failed;
    for (int i = 0; i < count; i++)
        if (strcmp(items[i].path, selected) == 0)
            s->selection = i;
    if (!ik_anim_running(&s->sel_y))
        ik_anim_set(&s->sel_y, s->selection);
}

static void
size_text(char *out, size_t cap, double bytes)
{
    static const char *const units[] = { "B", "KiB", "MiB", "GiB", "TiB", "PiB" };
    unsigned i = 0;
    while (bytes >= 1024 && i + 1 < sizeof units / sizeof units[0]) {
        bytes /= 1024;
        i++;
    }
    snprintf(out, cap, i ? "%.1f %s" : "%.0f %s", bytes, units[i]);
}

static int
visible_rows(const ik_canvas *c)
{
    int rows = (c->h - DETAIL_H - LIST_TOP - 8) / ROW_H;
    return rows > 0 ? rows : 1;
}

static void
keep_visible(struct volumes *s, int visible)
{
    if (s->first > s->selection)
        s->first = s->selection;
    if (s->selection >= s->first + visible)
        s->first = s->selection - visible + 1;
    if (s->first + visible > s->count)
        s->first = s->count > visible ? s->count - visible : 0;
}

static void
fit_text(ik_canvas *c, const ik_font *f, int x, int y, int width, const char *value, ik_rgb ink)
{
    char shown[PATH_MAX];
    ik_fit(f, value, width, shown, sizeof shown);
    ik_text(c, f, x, y, shown, ink);
}

static void
paint(ik_canvas *c, void *state)
{
    struct volumes *s = state;
    int visible = visible_rows(c);
    keep_visible(s, visible);
    ik_fill(c, 0, 0, c->w, c->h, IK_BODY);
    ik_toolbar(c, 0, 0, c->w, 48);
    char count[48];
    snprintf(count, sizeof count, "%d mounted volume%s", s->count, s->count == 1 ? "" : "s");
    ik_text(c, IK_FONT_BOLD, 16, 29, count, IK_TEXT);
    {
        static const char *const names[2] = { "Refresh", "Open in Files" };
        int bx[2] = { c->w - 207, c->w - 127 }, bw[2] = { 72, 111 };
        for (int b = 0; b < 2; b++) {
            if (b == 1 && !s->count) {
                ik_label_key(c, bx[b], 10, bw[b], 28, names[b], IK_DISABLED);
                continue;
            }
            int sink = (int)(ik_anim_value(&s->sink[b]) * 1000);
            int lift = (int)(ik_anim_value(&s->lift[b]) * 1000);
            if (sink > 0)
                ik_label_key_between(c, bx[b], 10, bw[b], 28, names[b], IK_HOVERED, IK_PRESSED, sink);
            else
                ik_label_key_between(c, bx[b], 10, bw[b], 28, names[b], IK_RAISED, IK_HOVERED, lift);
        }
    }

    int usage_x = c->w - 132, fs_x = c->w - 220, end = c->h - DETAIL_H;
    ik_text(c, IK_FONT_SMALL, 23, 71, "Mount point", IK_TEXT_2);
    ik_text(c, IK_FONT_SMALL, fs_x, 71, "Filesystem", IK_TEXT_2);
    ik_text(c, IK_FONT_SMALL, usage_x, 71, "Available", IK_TEXT_2);
    ik_well(c, 16, LIST_TOP, c->w - 32, end - LIST_TOP);
    // The selection is drawn where it is on its way to, not where it ends up:
    // it travels between rows (Icyus's marker travel).
    if (s->count) {
        double at = ik_anim_value(&s->sel_y) - s->first;
        int sy = LIST_TOP + 4 + (int)(at * ROW_H + 0.5);
        ik_clip(c, 18, LIST_TOP + 2, c->w - 36, visible * ROW_H + 4);
        ik_selection(c, 21, sy, c->w - 53, ROW_H - 2, 6, 1);
        ik_unclip(c);
    }
    for (int i = s->first; i < s->count && i < s->first + visible; i++) {
        const struct volume *v = &s->items[i];
        int y = LIST_TOP + 4 + (i - s->first) * ROW_H, selected = i == s->selection;
        ik_rgb ink = selected ? IK_ACCENT_TEXT : IK_TEXT;
        char free_space[32] = "--";
        if (v->have_space)
            size_text(free_space, sizeof free_space, v->available);
        fit_text(c, IK_FONT_LABEL, 29, y + 24, fs_x - 44, v->path, ink);
        fit_text(c, IK_FONT_SMALL, fs_x, y + 24, usage_x - fs_x - 8, v->type, ink);
        ik_text(c, IK_FONT_LABEL, usage_x, y + 24, free_space, ink);
    }
    ik_scrollbar(c, c->w - 26, LIST_TOP + 4, visible * ROW_H, 1, s->count, visible, s->first);

    if (s->count) {
        const struct volume *v = &s->items[s->selection];
        const char *mode = v->read_only ? "Read only" : "Read and write";
        int mode_w = ik_text_w(IK_FONT_LABEL, mode);
        fit_text(c, IK_FONT_BOLD, 16, end + 25, c->w - mode_w - 46,
                 strcmp(v->path, "/") == 0 ? "System volume" : v->path, IK_TEXT);
        ik_text(c, IK_FONT_LABEL, c->w - mode_w - 16, end + 25, mode, IK_TEXT_2);
        fit_text(c, IK_FONT_SMALL, 16, end + 45, c->w - 32, v->source, IK_TEXT_2);
        char summary[128] = "Capacity unavailable";
        if (v->have_space) {
            char used[24], capacity[24], available[24];
            size_text(used, sizeof used, v->used);
            size_text(capacity, sizeof capacity, v->capacity);
            size_text(available, sizeof available, v->available);
            ik_anim_to(&s->used, v->used / v->capacity, IK_DURATION_SLOW, IK_EASE_EMPHASIZED);
            ik_meter(c, 16, end + 56, c->w - 32, 15, ik_anim_value(&s->used));
            snprintf(summary, sizeof summary, "%s used of %s  |  %s available", used, capacity, available);
        }
        ik_text(c, IK_FONT_SMALL, 16, end + 91, summary, IK_TEXT_2);
    } else {
        ik_text(c, IK_FONT_LABEL, 29, LIST_TOP + 30,
                s->unavailable ? "Mount information unavailable" : "No mounted volumes", IK_TEXT_2);
    }

    ik_statusbar(c, 0, c->h - 26, c->w, 26);
    ik_text(c, IK_FONT_SMALL, 16, c->h - 8, s->unavailable ? "Mount list could not be read completely" :
            "Mounted filesystems update automatically", IK_TEXT_2);
}

static void
open_selected(const struct volumes *s)
{
    if (s->count && fork() == 0) {
        execlp("open", "open", "-b", "org.schos.Files", s->items[s->selection].path, (char *)0);
        perror("Volumes: open");
        _exit(127);
    }
}

static int
input(ik_window *w, XEvent *event, void *state)
{
    struct volumes *s = state;
    int next = s->selection, visible = visible_rows(&w->canvas);
    if (event->type == MotionNotify || event->type == LeaveNotify) {
        int x = event->xmotion.x, y = event->xmotion.y, width = w->canvas.w, over = -1;
        if (event->type == MotionNotify && y >= 10 && y < 38) {
            if (x >= width - 207 && x < width - 135) over = 0;
            if (x >= width - 127 && x < width - 16) over = 1;
        }
        if (over == s->hover)
            return 0;
        if (s->hover >= 0)
            ik_anim_to(&s->lift[s->hover], 0, IK_DURATION_FAST, IK_EASE_STANDARD);
        if (over >= 0)
            ik_anim_to(&s->lift[over], 1, IK_DURATION_FAST, IK_EASE_STANDARD);
        s->hover = over;
        return 1;
    }
    if (event->type == ButtonPress && event->xbutton.button == 1 && s->hover >= 0) {
        ik_anim_to(&s->sink[s->hover], 1, IK_DURATION_FAST / 2, IK_EASE_STANDARD);
        return 1;
    }
    if (event->type == ButtonRelease && event->xbutton.button == 1)
        for (int b = 0; b < 2; b++)
            ik_anim_to(&s->sink[b], 0, IK_DURATION_QUICK, IK_EASE_STANDARD);
    if (event->type == KeyPress) {
        switch (XLookupKeysym(&event->xkey, 0)) {
        case XK_Up: next--; break;
        case XK_Down: next++; break;
        case XK_Page_Up: next -= visible; break;
        case XK_Page_Down: next += visible; break;
        case XK_Home: next = 0; break;
        case XK_End: next = s->count - 1; break;
        case XK_r: case XK_F5: refresh(s); return 1;
        case XK_Return: case XK_KP_Enter: open_selected(s); return 0;
        default: return 0;
        }
    } else if (event->type == ButtonPress && (event->xbutton.button == 4 || event->xbutton.button == 5)) {
        next += event->xbutton.button == 4 ? -1 : 1;
    } else if (event->type == ButtonRelease && event->xbutton.button == 1) {
        int x = event->xbutton.x, y = event->xbutton.y, width = w->canvas.w;
        if (y >= 10 && y < 38 && x >= width - 207 && x < width - 135) {
            refresh(s);
            return 1;
        }
        if (y >= 10 && y < 38 && x >= width - 127 && x < width - 16) {
            open_selected(s);
            return 0;
        }
        if (x < 21 || x >= width - 32 || y < LIST_TOP + 4 || y >= LIST_TOP + 4 + visible * ROW_H)
            return 0;
        next = s->first + (y - LIST_TOP - 4) / ROW_H;
        if (next >= s->count)
            return 0;
    } else {
        return 0;
    }

    if (s->count) {
        if (next < 0) next = 0;
        if (next >= s->count) next = s->count - 1;
        if (next != s->selection)
            ik_anim_to(&s->sel_y, next, IK_DURATION_TRAVEL, IK_EASE_EMPHASIZED);
        s->selection = next;
    }
    return 1;
}

int
main(void)
{
    signal(SIGCHLD, SIG_IGN);
    Display *dpy = ik_open_display("Volumes");
    if (!dpy)
        return 1;
    ik_window *w = ik_window_new(dpy, "Volumes", "Volumes", 654, 440);
    ik_window_min_size(w, 460, 310);
    struct volumes s = { 0 };
    s.hover = -1;
    ik_window_run(w, &s, paint, input, 4000, refresh);
    free(s.items);
    ik_window_free(w);
    XCloseDisplay(dpy);
    return 0;
}
