// SPDX-License-Identifier: GPL-2.0-or-later
//
// Files -- the file viewer that knows bundles (docs/architecture/bundles.md),
// laid out as NeXT's File Viewer was (docs/architecture/bundles.md, Files).
//
// The browser is the main view: folders run left to right, and selecting a
// folder in one column opens its contents in the next, so the path is the
// columns themselves. A file or an application selected at the end gets a
// preview column. Icons is the other view, of the deepest folder. An
// application bundle is one item with its own icon in both, never the folder
// it is. The Unix half of / is hidden (/System/Library/CoreServices/hidden),
// and so are dotfiles, until Ctrl+H.
//
//     Files [folder | file]        $HOME when none is given; a file is shown selected
//
// What it does to files -- every one undoable by hand, and nothing overwritten:
//
//     Ctrl+Shift+N  new folder          F2            rename
//     Ctrl+C / X / V  copy, cut, paste  Ctrl+D        duplicate
//     Delete        move to the Trash   Ctrl+I        the inspector
//     Ctrl+Shift+H  home                Ctrl+1 / 2    columns, icons
//     Menu, Shift+F10  the menu for what is selected
//     drag          move (copy with Ctrl, or onto another disk) -- into
//                   another window too, and from one (XDND)
//
// The shelf across the top keeps places and things at hand, as NeXT's did:
// drop onto it to keep, onto a folder on it to move there.
//
// The Trash is the freedesktop.org one every Linux desktop keeps: the home
// trash in ~/.local/share/Trash, and each disk's own (.Trash-<uid>) for what
// was on it, all shown together. Each item remembers where it came from, so
// Put Back returns it. Copying between
// windows goes through the X clipboard as text/uri-list and GNOME's
// copied-files, which other file managers read too.
//
// The inspector is one panel that follows the selection, as NeXT's did: what
// it is, its size (a folder's counted in the background), where it is, when it
// changed, who owns it, its permissions as checkboxes, and what opens it.
//
// Drawn entirely by IcyusKit (lib/IcyusKit), the system's look in one
// library, onto Xlib and nothing else.

#include <IcyusKit.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <schos/bundle.h>

#define BAR_H       48
#define BUTTON_PAD  20
#define PATH_H      42
#define SHELF_Y     (BAR_H + PATH_H)
#define SHELF_H     64
#define TOP         (SHELF_Y + SHELF_H)
#define SHELF_W     84                 // one item on it
#define MAXSHELF    24
#define STATUS_H    26
#define HEADER_H    30
#define SCROLL_W    12
#define COL_W       224
#define ROW_H       24
#define SMALL       18
#define CELL_W      112
#define CELL_H      100
#define ICON        48
#define PREVIEW_W   260
#define PAD         14
#define MAXCOL      64
#define ROOT_LABEL  "SchOS"

// --- what is on screen -------------------------------------------------------------

struct entry {
    char name[NAME_MAX + 1];
    char label[NAME_MAX + 1];       // what a person sees: a bundle's display name
    int dir, bundle, link, marked;
    int vt;                         // in the Trash view: which trash (trashes[]); 0 the column's own folder
    off_t size;
    time_t mtime;
    mode_t mode;
    char icon[PATH_MAX];            // the PNG it is drawn with
};

struct column {
    char path[PATH_MAX];
    struct entry *e;
    int n, cursor, anchor, scroll;
};

static Display *dpy;
static ik_window *W;                // the viewer
static ik_canvas *cv;
static struct column col[MAXCOL];
static int ncol, active, hscroll, iscroll, show_hidden;
static int view_icons;              // 0: the browser, 1: icons
static char res_dir[PATH_MAX];
static char history[32][PATH_MAX];
static int nhistory;
static Time now;                    // the last event's time, for the selection

static char message[256];           // the status line's news, for a few seconds
static int message_bad;
static struct timeval message_at;

// Rename in place.
static int editing = -1, edit_col;
// The location bar being typed in (Ctrl+L, or a click on it): the path is in
// edit_buf, with the same caret and selection a rename uses.
static int loc_editing;
static struct rect r_location;
static char edit_buf[NAME_MAX * 4 + 1];
static size_t edit_caret, edit_sel;   // the selection is [edit_sel, edit_caret)

// Dragging.
static int drag_armed, dragging, drag_col, drag_x0, drag_y0, drag_x, drag_y;

// Hit areas, filled in by draw().
struct rect { int x, y, w, h; };
static struct rect r_back, r_up, r_home, r_trash, r_info, r_putback;   // the last two: the preview's
static int seg_x[3];
static struct rect crumb[MAXCOL], r_ancestors;
static int crumb_start;
static int pressed_btn = -1;
// Hold and select: a press on empty space and a drag draws a band, and what it
// touches is selected as it moves -- a desktop's rubber band. With Ctrl or
// Shift it adds to what was selected (Ctrl toggles).
static int band_active, band_ci, band_x0, band_y0, band_x1, band_y1, band_add, band_toggle;
static unsigned char *band_base;      // each entry's mark when the band began
static void band_draw(void);

// Motion (IcyusKit): the toolbar's buttons, the view switch's marker, and the
// view itself changing.
static ik_control btn_ctl[6];
static ik_anim seg_marker;
static ik_anim view_fade;              // 1 when the view has just changed, to 0
static uint32_t *view_snap;            // the old view's pixels, to fade out
static int view_snap_w, view_snap_h, view_snap_y, view_dir;

static void draw(void);
static void insp_refresh(void);
static void insp_draw(void);
static void set_title(void);

// --- small things ---------------------------------------------------------------------

static void
join(const char *dir, const char *name, char *out, size_t cap)
{
    snprintf(out, cap, "%s/%s", strcmp(dir, "/") ? dir : "", name);
}

static const char *
base_name(const char *p)
{
    const char *s = strrchr(p, '/');
    return s && s[1] ? s + 1 : p;
}

static void
parent_of(const char *p, char *out, size_t cap)
{
    snprintf(out, cap, "%s", p);
    char *s = strrchr(out, '/');
    if (!s || s == out)
        snprintf(out, cap, "/");
    else
        *s = 0;
}

static void
say(int bad, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(message, sizeof message, fmt, ap);
    va_end(ap);
    message_bad = bad;
    gettimeofday(&message_at, 0);
}

static const char *
home_dir(void)
{
    const char *h = getenv("HOME");
    return h && *h ? h : "/";
}

static void trash_dir(char *out, size_t cap);
static int in_trash(const char *path);
static const char *column_name(int i);
static void find_trashes(void);
#define MAXTRASH 16
static char trashes[MAXTRASH][PATH_MAX];  // the trash roots found, the home one first
static int ntrash;
static int trash_items;                   // in all of them, for the icon
static void button_at(struct rect *r, int x, int y, const char *label, int id, int disabled);
static void places_load(void);
static int trash_info(const char *path, char *orig, size_t ocap, time_t *when);
static int in_trash_item(const char *path);

static void
human(off_t n, char *out, size_t cap)
{
    // Powers of 1000, as a disk's label counts them.
    const char *u[] = { "bytes", "KB", "MB", "GB", "TB" };
    double v = (double)n;
    int k = 0;
    while (v >= 1000 && k < 4) {
        v /= 1000;
        k++;
    }
    if (k == 0)
        snprintf(out, cap, "%lld %s", (long long)n, n == 1 ? "byte" : "bytes");
    else
        snprintf(out, cap, v < 10 ? "%.1f %s" : "%.0f %s", v, u[k]);
}

static void
when(time_t t, char *out, size_t cap)
{
    // Spelled out rather than through strftime's %e, whose padding musl
    // renders so that "17 November" came out as "17November".
    static const char *const months[] = { "January", "February", "March", "April", "May", "June",
        "July", "August", "September", "October", "November", "December" };
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(out, cap, "%d %s %d, %02d:%02d", tm.tm_mday, months[tm.tm_mon % 12],
             tm.tm_year + 1900, tm.tm_hour, tm.tm_min);
}

// The output of a program, its first line, without a shell in between.
static int capture_all(char *const argv[], char *out, size_t cap);

static int
capture(char *const argv[], char *out, size_t cap)
{
    int r = capture_all(argv, out, cap);
    char *nl = strchr(out, '\n');
    if (nl)
        *nl = 0;
    return r;
}

// The whole of a program's output, without a shell in between.
static int
capture_all(char *const argv[], char *out, size_t cap)
{
    int p[2];
    out[0] = 0;
    if (pipe(p) != 0)
        return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(p[1], 1);
        close(p[0]);
        close(p[1]);
        int nul = open("/dev/null", O_WRONLY);
        if (nul >= 0)
            dup2(nul, 2);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(p[1]);
    size_t n = 0;
    ssize_t r;
    while (n + 1 < cap && (r = read(p[0], out + n, cap - 1 - n)) > 0)
        n += (size_t)r;
    out[n] = 0;
    close(p[0]);
    if (pid > 0)
        waitpid(pid, 0, 0);
    return pid > 0 ? 0 : -1;
}

// --- bundles and kinds -----------------------------------------------------------------

static int
is_bundle(const char *path)
{
    char p[PATH_MAX + 64];
    size_t n = strlen(path);
    if (n < 5 || strcmp(path + n - 4, ".app") != 0)
        return 0;
    snprintf(p, sizeof p, "%s/Contents/Info.plist", path);
    if (schos__isfile(p))
        return 1;
    snprintf(p, sizeof p, "%s/Resources/Info-gnustep.plist", path);
    return schos__isfile(p);
}

static int
hidden_at_root(const char *name)
{
    static char list[4096];
    static int loaded;
    if (!loaded) {
        loaded = 1;
        FILE *f = fopen("/System/Library/CoreServices/hidden", "r");
        if (f) {
            size_t n = fread(list, 1, sizeof list - 1, f);
            list[n] = 0;
            fclose(f);
        }
    }
    size_t len = strlen(name);
    for (char *l = list; *l; ) {
        char *e = strchr(l, '\n');
        size_t ll = e ? (size_t)(e - l) : strlen(l);
        if (*l != '#' && ll == len && strncmp(l, name, len) == 0)
            return 1;
        if (!e)
            break;
        l = e + 1;
    }
    return 0;
}

static const char *
extension(const char *name)
{
    const char *d = strrchr(name, '.');
    return d && d != name ? d + 1 : "";
}

static void
kind_of(const struct entry *e, const char *path, char *out, size_t cap)
{
    if (e->link) {
        char t[PATH_MAX];
        ssize_t n = readlink(path, t, sizeof t - 1);
        t[n > 0 ? n : 0] = 0;
        snprintf(out, cap, "Link to %s", t);
        return;
    }
    if (e->bundle) { snprintf(out, cap, "Application"); return; }
    if (e->dir) { snprintf(out, cap, "Folder"); return; }
    static const char *const kinds[][2] = {
        { "png", "PNG image" }, { "jpg", "JPEG image" }, { "jpeg", "JPEG image" },
        { "svg", "SVG image" }, { "gif", "GIF image" }, { "txt", "Plain text" },
        { "md", "Markdown text" }, { "sh", "Shell script" }, { "command", "Terminal command" },
        { "c", "C source" }, { "h", "C header" }, { "fch", "Finch source" },
        { "plist", "Property list" }, { "pdf", "PDF document" }, { "html", "Web page" },
        { "json", "JSON" }, { "tar", "Archive" }, { "gz", "Compressed file" },
        { "zip", "Zip archive" }, { "iso", "Disk image" }, { "img", "Disk image" },
        { "so", "Library" }, { "conf", "Settings" }, { "log", "Log" },
    };
    const char *x = extension(e->name);
    for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++)
        if (strcasecmp(x, kinds[k][0]) == 0) {
            snprintf(out, cap, "%s", kinds[k][1]);
            return;
        }
    if (e->mode & 0111)
        snprintf(out, cap, "Program");
    else if (*x) {
        snprintf(out, cap, "%s document", x);
        for (char *p = out; *p && *p != ' '; p++)
            if (*p >= 'a' && *p <= 'z') *p -= 32;
    } else
        snprintf(out, cap, "Document");
}

// A disk mounted under /Volumes: the folder is the top of another filesystem.
static int
is_volume(const char *path)
{
    char parent[PATH_MAX];
    parent_of(path, parent, sizeof parent);
    if (strcmp(parent, "/Volumes") != 0)
        return 0;
    struct stat a, b;
    return stat(path, &a) == 0 && stat(parent, &b) == 0 && a.st_dev != b.st_dev;
}

static void
entry_icon(struct entry *e, const char *path)
{
    e->icon[0] = 0;
    if (e->bundle) {
        char name[256], res[PATH_MAX + 300];
        if (schos_bundle_info_at(path, "CFBundleIconFile", name, sizeof name) == 0) {
            const char *ext[] = { "", ".png" };
            for (int k = 0; k < 2 && !e->icon[0]; k++) {
                snprintf(res, sizeof res, "%s/Contents/Resources/%s%s", path, name, ext[k]);
                size_t n = strlen(res);
                if (n > 4 && strcmp(res + n - 4, ".png") == 0 && schos__isfile(res))
                    snprintf(e->icon, sizeof e->icon, "%s", res);
            }
        }
        if (!e->icon[0])
            snprintf(e->icon, sizeof e->icon, "%s/app.png", res_dir);
    } else if (e->dir && in_trash(path)) {
        snprintf(e->icon, sizeof e->icon, "%s/%s", res_dir, trash_items ? "trash-full.png" : "trash.png");
    } else if (e->dir && is_volume(path)) {
        snprintf(e->icon, sizeof e->icon, "%s/volume.png", res_dir);
    } else {
        snprintf(e->icon, sizeof e->icon, "%s/%s", res_dir, e->dir ? "folder.png" : "document.png");
    }
}

// --- columns -----------------------------------------------------------------------------

static int
by_kind_then_name(const void *a, const void *b)
{
    const struct entry *x = a, *y = b;
    int fx = x->dir && !x->bundle, fy = y->dir && !y->bundle;
    if (fx != fy)
        return fy - fx;
    return strcasecmp(x->label, y->label);
}

static int
find(struct column *c, const char *name)
{
    for (int i = 0; i < c->n; i++)
        if (strcmp(c->e[i].name, name) == 0)
            return i;
    return -1;
}

// Where entry e of column c is: in the column's folder, or in the Trash view
// in whichever trash it is kept.
static void
entry_path(const struct column *c, const struct entry *e, char *out, size_t cap)
{
    if (e->vt > 0) {
        char fl[PATH_MAX + 8];
        snprintf(fl, sizeof fl, "%s/files", trashes[e->vt]);
        join(fl, e->name, out, cap);
    } else
        join(c->path, e->name, out, cap);
}

// Read c->path. `must` is shown even when it would be hidden: the next folder
// on the way to a hidden one (/usr on the way to /usr/bin). keep: the cursor
// and the marks survive, by name, as when a folder is reread after a change.
static void
load_column(struct column *c, const char *must, int keep)
{
    char cur[NAME_MAX + 1] = "";
    char **marks = 0;
    int nmarks = 0;
    if (keep) {
        if (c->cursor >= 0 && c->cursor < c->n)
            snprintf(cur, sizeof cur, "%s", c->e[c->cursor].name);
        for (int i = 0; i < c->n; i++)
            if (c->e[i].marked) {
                marks = realloc(marks, sizeof *marks * (nmarks + 1));
                marks[nmarks++] = strdup(c->e[i].name);
            }
    }
    free(c->e);
    c->e = 0;
    c->n = 0;
    c->cursor = -1;
    c->anchor = -1;
    if (!keep)
        c->scroll = 0;
    // The Trash view is every trash at once: the home one this column shows,
    // then the files/ of each mounted disk's (find_trashes).
    int trash = in_trash(c->path), cap = 0;
    if (trash)
        find_trashes();
    for (int t = 0; t == 0 || (trash && t < ntrash); t++) {
    char here[PATH_MAX + 8];
    if (t == 0)
        snprintf(here, sizeof here, "%s", c->path);
    else {
        snprintf(here, sizeof here, "%s/files", trashes[t]);
        if (strcmp(here, c->path) == 0)
            continue;
    }
    DIR *d = opendir(here);
    if (d) {
        struct dirent *de;
        int root = strcmp(c->path, "/") == 0;
        while ((de = readdir(d))) {
            const char *nm = de->d_name;
            if (strcmp(nm, ".") == 0 || strcmp(nm, "..") == 0)
                continue;
            int wanted = must && strcmp(nm, must) == 0;
            if (!show_hidden && !wanted && !trash && (nm[0] == '.' || (root && hidden_at_root(nm))))
                continue;
            if (c->n == cap) {
                cap = cap ? cap * 2 : 64;
                c->e = realloc(c->e, sizeof *c->e * cap);
            }
            struct entry *e = &c->e[c->n++];
            memset(e, 0, sizeof *e);
            snprintf(e->name, sizeof e->name, "%s", nm);
            e->vt = t;
            char p[PATH_MAX * 2];
            join(here, nm, p, sizeof p);
            struct stat st, lst = { 0 };
            int ok = stat(p, &st) == 0;
            e->link = lstat(p, &lst) == 0 && S_ISLNK(lst.st_mode);
            if (!ok)
                st = lst;
            e->dir = S_ISDIR(st.st_mode);
            e->size = st.st_size;
            e->mtime = st.st_mtime;
            e->mode = st.st_mode;
            e->bundle = e->dir && is_bundle(p);
            // A bundle is shown by its name, as macOS shows it: without .app.
            snprintf(e->label, sizeof e->label, "%s", nm);
            if (e->bundle) {
                char dn[256];
                if (schos_bundle_info_at(p, "CFBundleDisplayName", dn, sizeof dn) == 0 ||
                    schos_bundle_info_at(p, "CFBundleName", dn, sizeof dn) == 0)
                    snprintf(e->label, sizeof e->label, "%s", dn);
                else
                    e->label[strlen(e->label) - 4] = 0;
            }
            entry_icon(e, p);
            // In the Trash, the name it had, not the one it is kept under.
            char orig[PATH_MAX];
            if (trash && trash_info(p, orig, sizeof orig, 0) == 0)
                snprintf(e->label, sizeof e->label, "%s", base_name(orig));
        }
        closedir(d);
    }
    }
    qsort(c->e, c->n, sizeof *c->e, by_kind_then_name);
    if (keep) {
        c->cursor = cur[0] ? find(c, cur) : -1;
        for (int k = 0; k < nmarks; k++) {
            int i = find(c, marks[k]);
            if (i >= 0)
                c->e[i].marked = 1;
            free(marks[k]);
        }
        free(marks);
    }
}

static int debug;                   // FILES_DEBUG=1: what it does, on stderr

static struct column *
last(void)
{
    return &col[ncol - 1];
}

static int
nmarked(struct column *c)
{
    int n = 0;
    for (int i = 0; i < c->n; i++)
        n += c->e[i].marked;
    return n;
}

static struct entry *
single(struct column *c)
{
    if (nmarked(c) != 1 || c->cursor < 0 || c->cursor >= c->n || !c->e[c->cursor].marked)
        return 0;
    return &c->e[c->cursor];
}

static int
opens_as_folder(const struct entry *e)
{
    return e->dir && !e->bundle;
}

// --- watching the folders shown -------------------------------------------------------------

static int ino = -1;

static void
watch(void)
{
    static int wds[MAXCOL + 2], nwds;
    if (ino < 0)
        return;
    for (int i = 0; i < nwds; i++)
        inotify_rm_watch(ino, wds[i]);
    nwds = 0;
    // The columns, and /Volumes and the Trash for the shelf: a disk plugged
    // in, or something thrown away from another window.
    char t[PATH_MAX];
    trash_dir(t, sizeof t);
    for (int i = -2; i < ncol && nwds < MAXCOL + 2; i++) {
        const char *p = i == -2 ? "/Volumes" : i == -1 ? t : col[i].path;
        int wd = inotify_add_watch(ino, p, IN_CREATE | IN_DELETE | IN_MOVED_FROM |
                                   IN_MOVED_TO | IN_ATTRIB | IN_CLOSE_WRITE | IN_ONLYDIR);
        if (wd >= 0)
            wds[nwds++] = wd;
    }
}

static void reveal_columns(void);
static void reveal_icon(void);

static void
trim_columns(int count)
{
    for (int i = count; i < ncol; i++) {
        free(col[i].e);
        memset(&col[i], 0, sizeof col[i]);
    }
    ncol = count;
}

// Everything reread, nothing lost: what is selected stays selected where it
// still exists, and a column whose folder went away goes with it.
static void
reload(void)
{
    for (int i = 0; i < ncol; i++) {
        struct stat st;
        if (stat(col[i].path, &st) != 0 || !S_ISDIR(st.st_mode)) {
            trim_columns(i > 0 ? i : 1);
            if (i == 0) {
                snprintf(col[0].path, sizeof col[0].path, "/");
                load_column(&col[0], 0, 0);
            }
            break;
        }
        load_column(&col[i], i + 1 < ncol ? base_name(col[i + 1].path) : 0, 1);
    }
    // A column follows only from a single folder selected in the one before.
    for (int i = 0; i + 1 < ncol; i++) {
        struct entry *s = single(&col[i]);
        // (Any folder, a bundle included: Show Contents walks into one.)
        if (!s || !s->dir || strcmp(s->name, base_name(col[i + 1].path)) != 0) {
            trim_columns(i + 1);
            break;
        }
    }
    if (active >= ncol)
        active = ncol - 1;
    find_trashes();
    places_load();
    watch();
    set_title();
    // What went away may have taken the preview with it: the view must not
    // stay scrolled past the end of what is left.
    reveal_columns();
}

// --- moving about ----------------------------------------------------------------------------

static void
set_title(void)
{
    ik_window_title(W, column_name(ncol - 1));
}

static int
preview_width(void)
{
    int available = cv->w - COL_W;
    if (available < 1)
        return 1;
    return available < PREVIEW_W ? available : PREVIEW_W;
}

static int
total_w(void)
{
    struct column *c = &col[active];
    struct entry *s = single(c);
    int preview = s && !opens_as_folder(s) && active == ncol - 1;
    return ncol * COL_W + (preview ? preview_width() : 0);
}

// While the button is held, the view stays where it is: a press that selects
// a file brings in its preview, and scrolling to show it under the pointer
// would move the file away from it mid-drag. It catches up on release.
static int pointer_held;
static int reveal_pending;

static void
reveal_columns(void)
{
    if (pointer_held) {
        reveal_pending = 1;
        return;
    }
    reveal_pending = 0;
    hscroll = total_w() - cv->w;
    if (active * COL_W < hscroll)
        hscroll = active * COL_W;
    if (hscroll < 0)
        hscroll = 0;
}

static int
rows_y(void)
{
    return TOP + (view_icons ? 0 : HEADER_H);
}

static int
rows_end(void)
{
    return cv->h - STATUS_H - (view_icons ? 0 : SCROLL_W);
}

static int
content_h(void)
{
    int h = rows_end() - rows_y();
    return h > 0 ? h : 0;
}

static int
scroll_clamp(int offset, int total, int visible)
{
    if (offset > total - visible) offset = total - visible;
    return offset < 0 ? 0 : offset;
}

static int
column_height(const struct column *c)
{
    return c->n * ROW_H + 12;
}

static void
reveal_row(struct column *c)
{
    if (c->cursor < 0)
        return;
    int y = 6 + c->cursor * ROW_H;
    int h = cv->h - STATUS_H - SCROLL_W - TOP - HEADER_H;
    if (y - 6 < c->scroll)
        c->scroll = y - 6;
    if (y + ROW_H + 6 > c->scroll + h)
        c->scroll = y + ROW_H - h + 6;
    c->scroll = scroll_clamp(c->scroll, column_height(c), h);
}

static void
remember_path(const char *path)
{
    if (nhistory == 32) {
        memmove(history[0], history[1], sizeof history[0] * 31);
        nhistory--;
    }
    snprintf(history[nhistory++], PATH_MAX, "%s", path);
}

// Show Contents: a bundle opened as the folder it is, as macOS's Show Package
// Contents. Set only around one go().
static int go_inside;

// Show `path`: the browser from / down to it, each folder selected in the
// column before, and nothing selected inside it. A file is shown selected in
// its folder.
static void
go(const char *path, int remember)
{
    char real[PATH_MAX];
    if (!realpath(path, real)) {
        say(1, "%s is not there.", path);
        return;
    }
    struct stat st;
    if (stat(real, &st) != 0)
        return;
    char folder[PATH_MAX], pick[NAME_MAX + 1] = "";
    if (S_ISDIR(st.st_mode) && (!is_bundle(real) || go_inside))
        snprintf(folder, sizeof folder, "%s", real);
    else {
        parent_of(real, folder, sizeof folder);
        snprintf(pick, sizeof pick, "%s", base_name(real));
    }
    // The chain: "/", then each component.
    char comp[MAXCOL][NAME_MAX + 1];
    int ncomp = 0;
    for (char *s = folder + 1, *e; *s && ncomp < MAXCOL - 1; s = e + 1) {
        e = strchr(s, '/');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        snprintf(comp[ncomp++], NAME_MAX + 1, "%.*s", (int)len, s);
        if (!e)
            break;
    }
    if (ncomp == MAXCOL - 1) {
        int slashes = 0;
        for (const char *s = folder; *s; s++)
            slashes += *s == '/';
        if (slashes >= MAXCOL) {
            say(1, "This folder is too deeply nested.");
            return;
        }
    }
    if (remember && ncol > 0 && strcmp(folder, last()->path) != 0)
        remember_path(last()->path);
    if (ncomp + 1 < ncol)
        trim_columns(ncomp + 1);
    ncol = ncomp + 1;
    snprintf(col[0].path, sizeof col[0].path, "/");
    for (int i = 0; i < ncol; i++) {
        if (i > 0)
            join(col[i - 1].path, comp[i - 1], col[i].path, sizeof col[i].path);
        load_column(&col[i], i < ncomp ? comp[i] : pick[0] ? pick : 0, 0);
        if (i < ncomp) {
            int k = find(&col[i], comp[i]);
            col[i].cursor = k;
            if (k >= 0)
                col[i].e[k].marked = 1;
            reveal_row(&col[i]);
        }
    }
    active = ncol - 1;
    iscroll = 0;
    if (pick[0]) {
        int k = find(last(), pick);
        if (k >= 0) {
            last()->cursor = k;
            last()->e[k].marked = 1;
            reveal_row(last());
        }
    }
    watch();
    reveal_columns();
    if (view_icons)
        reveal_icon();
    set_title();
    insp_refresh();
}

// Select in column ci: one item, toggle one (Ctrl), or a range (Shift). The
// columns after it follow from what is selected.
enum { PICK_ONE, PICK_TOGGLE, PICK_RANGE };

static void
pick(int ci, int i, int how)
{
    char previous[PATH_MAX];
    snprintf(previous, sizeof previous, "%s", last()->path);
    struct column *c = &col[ci];
    if (how == PICK_RANGE && c->anchor >= 0 && i >= 0) {
        int a = c->anchor < i ? c->anchor : i, b = c->anchor < i ? i : c->anchor;
        for (int k = 0; k < c->n; k++)
            c->e[k].marked = k >= a && k <= b;
    } else if (how == PICK_TOGGLE && i >= 0) {
        c->e[i].marked = !c->e[i].marked;
        c->anchor = i;
        if (!c->e[i].marked && nmarked(c) == 1) {
            for (int k = 0; k < c->n; k++)
                if (c->e[k].marked) {
                    i = k;
                    break;
                }
        }
    } else {
        for (int k = 0; k < c->n; k++)
            c->e[k].marked = k == i;
        c->anchor = i;
    }
    c->cursor = i;
    active = ci;
    struct entry *s = single(c);
    if (!view_icons && s && opens_as_folder(s) && ci + 1 < MAXCOL) {
        char next[PATH_MAX];
        entry_path(c, s, next, sizeof next);
        if (ci + 1 < ncol && strcmp(col[ci + 1].path, next) == 0) {
            trim_columns(ci + 2);
            for (int k = 0; k < last()->n; k++)
                last()->e[k].marked = 0;
            last()->cursor = last()->anchor = -1;
        } else {
            trim_columns(ci + 1);
            struct column *n = &col[ncol++];
            snprintf(n->path, sizeof n->path, "%s", next);
            load_column(n, 0, 0);
        }
    } else {
        trim_columns(ci + 1);
    }
    if (strcmp(previous, last()->path) != 0)
        remember_path(previous);
    reveal_row(c);
    watch();
    reveal_columns();
    set_title();
    insp_refresh();
}

static void
up(void)
{
    if (ncol <= 1)
        return;
    char p[PATH_MAX];
    parent_of(last()->path, p, sizeof p);
    go(p, 1);
}

static void
back(void)
{
    if (nhistory == 0)
        return;
    char p[PATH_MAX];
    snprintf(p, sizeof p, "%s", history[--nhistory]);
    go(p, 0);
}

static void
launch(const char *path)
{
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        execlp("open", "open", path, (char *)0);
        _exit(127);
    }
}

// Open what is selected in column ci: a folder becomes the deepest column,
// anything else goes through open -- a bundle starts, a document goes to the
// application that claims it.
static void
open_selected(int ci)
{
    struct column *c = &col[ci];
    struct entry *s = single(c);
    if (s && opens_as_folder(s)) {
        if (view_icons || ci + 1 >= ncol) {
            char p[PATH_MAX];
            entry_path(c, s, p, sizeof p);
            go(p, 1);
        } else {
            active = ci + 1;
            reveal_columns();
            insp_refresh();
        }
        return;
    }
    for (int i = 0; i < c->n; i++)
        if (c->e[i].marked) {
            char p[PATH_MAX * 2];
            entry_path(c, &c->e[i], p, sizeof p);
            launch(p);
        }
}

// --- what is done to files --------------------------------------------------------------------

// A name in dir that is free: as given, then "name 2", "name 3"... With
// `copy`, "name copy", "name copy 2"..., the extension kept at the end.
static void
free_name(const char *dir, const char *name, int copy, int is_dir, char *out, size_t cap)
{
    char stem[NAME_MAX + 1], ext[NAME_MAX + 1] = "";
    snprintf(stem, sizeof stem, "%s", name);
    const char *x = extension(name);
    size_t n = strlen(name);
    int app = n > 4 && strcmp(name + n - 4, ".app") == 0;
    if (*x && (!is_dir || app)) {
        snprintf(ext, sizeof ext, ".%s", x);
        stem[strlen(stem) - strlen(ext)] = 0;
    }
    for (int k = 1; k < 10000; k++) {
        char cand[NAME_MAX * 2 + 32], p[PATH_MAX * 2];
        if (copy && k > 1)
            snprintf(cand, sizeof cand, "%s copy %d%s", stem, k, ext);
        else if (copy)
            snprintf(cand, sizeof cand, "%s copy%s", stem, ext);
        else if (k == 1)
            snprintf(cand, sizeof cand, "%s", name);
        else
            snprintf(cand, sizeof cand, "%s %d%s", stem, k, ext);
        join(dir, cand, p, sizeof p);
        struct stat st;
        if (lstat(p, &st) != 0) {
            snprintf(out, cap, "%s", p);
            return;
        }
    }
    join(dir, name, out, cap);
}

static int
copy_tree(const char *src, const char *dst)
{
    struct stat st;
    if (lstat(src, &st) != 0)
        return -1;
    struct timespec ts[2] = { st.st_atim, st.st_mtim };
    if (S_ISLNK(st.st_mode)) {
        char t[PATH_MAX];
        ssize_t n = readlink(src, t, sizeof t - 1);
        if (n < 0)
            return -1;
        t[n] = 0;
        return symlink(t, dst);
    }
    if (S_ISDIR(st.st_mode)) {
        if (mkdir(dst, (st.st_mode & 07777) | 0700) != 0)
            return -1;
        DIR *d = opendir(src);
        if (!d)
            return -1;
        int rc = 0;
        struct dirent *de;
        while ((de = readdir(d))) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                continue;
            char a[PATH_MAX], b[PATH_MAX];
            join(src, de->d_name, a, sizeof a);
            join(dst, de->d_name, b, sizeof b);
            if (copy_tree(a, b) != 0) {
                rc = -1;
                break;
            }
        }
        closedir(d);
        chmod(dst, st.st_mode & 07777);
        utimensat(AT_FDCWD, dst, ts, 0);
        return rc;
    }
    if (!S_ISREG(st.st_mode)) {
        errno = ENOTSUP;                 // a device or a pipe is not a file to copy
        return -1;
    }
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0)
        return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, st.st_mode & 07777);
    if (out < 0) {
        close(in);
        return -1;
    }
    static char buf[1 << 16];
    ssize_t r;
    int rc = 0;
    while ((r = read(in, buf, sizeof buf)) > 0) {
        for (ssize_t done = 0; done < r; ) {
            ssize_t w = write(out, buf + done, (size_t)(r - done));
            if (w <= 0) {
                rc = -1;
                break;
            }
            done += w;
        }
        if (rc)
            break;
    }
    if (r < 0)
        rc = -1;
    int saved = errno;
    close(in);
    if (close(out) != 0)
        rc = -1;
    if (rc) {
        unlink(dst);
        errno = saved;
        return -1;
    }
    utimensat(AT_FDCWD, dst, ts, 0);
    return 0;
}

static int
remove_tree(const char *p)
{
    struct stat st;
    if (lstat(p, &st) != 0)
        return -1;
    if (!S_ISDIR(st.st_mode))
        return unlink(p);
    DIR *d = opendir(p);
    if (!d)
        return -1;
    int rc = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        char a[PATH_MAX];
        join(p, de->d_name, a, sizeof a);
        if (remove_tree(a) != 0)
            rc = -1;
    }
    closedir(d);
    return rmdir(p) != 0 ? -1 : rc;
}

// `inner` is `outer` or inside it: a folder cannot go into itself.
static int
within(const char *inner, const char *outer)
{
    size_t n = strlen(outer);
    return strncmp(inner, outer, n) == 0 && (inner[n] == 0 || inner[n] == '/');
}

static int
same_disk(const char *a, const char *b)
{
    struct stat x, y;
    return stat(a, &x) == 0 && stat(b, &y) == 0 && x.st_dev == y.st_dev;
}

// src into folder dst_dir, moved or copied, under a free name. The new path in
// `made` when given. Nothing that exists is ever replaced. 0 when done, 1 when
// there was nothing to do (moved to where it already is), -1 on failure.
static int
transfer(const char *src, const char *dst_dir, int copy, char *made, size_t cap)
{
    char from_dir[PATH_MAX], dst[PATH_MAX];
    parent_of(src, from_dir, sizeof from_dir);
    if (within(dst_dir, src)) {
        say(1, "%s cannot go inside itself.", base_name(src));
        return -1;
    }
    if (!copy && strcmp(from_dir, dst_dir) == 0)
        return 1;                        // already there: nothing done
    struct stat st;
    lstat(src, &st);
    free_name(dst_dir, base_name(src), 0, S_ISDIR(st.st_mode), dst, sizeof dst);
    int rc;
    if (copy)
        rc = copy_tree(src, dst);
    else {
        rc = rename(src, dst);
        if (rc != 0 && errno == EXDEV) {
            rc = copy_tree(src, dst);
            if (rc == 0)
                rc = remove_tree(src);
        }
    }
    if (rc != 0)
        say(1, "Could not %s %s: %s.", copy ? "copy" : "move", base_name(src), strerror(errno));
    else if (made)
        snprintf(made, cap, "%s", dst);
    return rc;
}

// The paths selected in column ci; the folder the column shows when nothing is.
static int
selected_paths(int ci, char ***out)
{
    struct column *c = &col[ci];
    char **v = 0;
    int n = 0;
    for (int i = 0; i < c->n; i++)
        if (c->e[i].marked) {
            char p[PATH_MAX];
            entry_path(c, &c->e[i], p, sizeof p);
            v = realloc(v, sizeof *v * (n + 1));
            v[n++] = strdup(p);
        }
    *out = v;
    return n;
}

static void
free_paths(char **v, int n)
{
    for (int i = 0; i < n; i++)
        free(v[i]);
    free(v);
}

static void
select_name(int ci, const char *name)
{
    reload();
    if (ci >= ncol)
        ci = ncol - 1;
    int k = find(&col[ci], name);
    if (k >= 0)
        pick(ci, k, PICK_ONE);
}

static void
begin_rename(int ci)
{
    struct entry *s = single(&col[ci]);
    if (debug)
        fprintf(stderr, "rename in column %d: %s\n", ci, s ? s->name : "(nothing single)");
    if (!s)
        return;
    editing = col[ci].cursor;
    edit_col = ci;
    snprintf(edit_buf, sizeof edit_buf, "%s", s->name);
    // The name selected without its extension, as there is rarely a reason to
    // change that: typing replaces the name and keeps the ".txt".
    const char *x = extension(s->name);
    edit_caret = *x && !opens_as_folder(s) ? strlen(s->name) - strlen(x) - 1 : strlen(s->name);
    edit_sel = 0;
}

static void
end_rename(int commit)
{
    if (editing < 0)
        return;
    int ci = edit_col, i = editing;
    editing = -1;
    if (!commit || i >= col[ci].n)
        return;
    struct entry *e = &col[ci].e[i];
    if (strcmp(edit_buf, e->name) == 0)
        return;
    if (!edit_buf[0] || strchr(edit_buf, '/') || strcmp(edit_buf, ".") == 0 || strcmp(edit_buf, "..") == 0) {
        say(1, "A name cannot be empty or contain \"/\".");
        return;
    }
    char from[PATH_MAX], to[PATH_MAX];
    join(col[ci].path, e->name, from, sizeof from);
    join(col[ci].path, edit_buf, to, sizeof to);
    struct stat st;
    if (lstat(to, &st) == 0) {
        say(1, "There is already something called %s here.", edit_buf);
        return;
    }
    if (rename(from, to) != 0) {
        say(1, "Could not rename %s: %s.", e->name, strerror(errno));
        return;
    }
    char nm[NAME_MAX * 4 + 1];
    snprintf(nm, sizeof nm, "%s", edit_buf);
    select_name(ci, nm);
}

static void
new_folder(void)
{
    char p[PATH_MAX];
    free_name(col[active].path, "New Folder", 0, 1, p, sizeof p);
    if (mkdir(p, 0755) != 0) {
        say(1, "Could not make a folder here: %s.", strerror(errno));
        return;
    }
    int ci = active;
    select_name(ci, base_name(p));
    if (debug)
        fprintf(stderr, "new folder %s: column %d of %d, %d selected, cursor %d\n", p, ci, ncol,
                nmarked(&col[ci]), col[ci].cursor);
    begin_rename(ci);
}

static void
duplicate(void)
{
    char **v;
    int n = selected_paths(active, &v), ci = active;
    char made[PATH_MAX] = "";
    for (int i = 0; i < n; i++) {
        char dir[PATH_MAX], dst[PATH_MAX];
        parent_of(v[i], dir, sizeof dir);
        struct stat st;
        lstat(v[i], &st);
        free_name(dir, base_name(v[i]), 1, S_ISDIR(st.st_mode), dst, sizeof dst);
        if (copy_tree(v[i], dst) != 0)
            say(1, "Could not duplicate %s: %s.", base_name(v[i]), strerror(errno));
        else
            snprintf(made, sizeof made, "%s", dst);
    }
    free_paths(v, n);
    if (made[0])
        select_name(ci, base_name(made));
}

// --- the Trash -----------------------------------------------------------------------------------
// The freedesktop.org Trash specification (1.0), as every Linux desktop keeps
// it, so a stick trashed on in KDE or GNOME shows its trash here and the other
// way round. Each trash is a folder with files/ (what was thrown away) and
// info/<name>.trashinfo (where it was, and when):
//
//     [Trash Info]
//     Path=/Users/me/Documents/old%20notes.txt
//     DeletionDate=2026-11-28T20:15:03
//
// The home trash is $XDG_DATA_HOME/Trash (~/.local/share/Trash). Something on
// another disk goes to that disk's own trash -- $top/.Trash/$uid when the
// administrator made a shared .Trash (sticky, not a link), else $top/.Trash-$uid
// -- with its Path relative to the disk's top, so it is moved, never copied,
// and leaves with the stick. The Trash shown is all of them together.


static void
mkdirs(const char *p, mode_t mode)
{
    char t[PATH_MAX];
    snprintf(t, sizeof t, "%s", p);
    for (char *q = t + 1; *q; q++)
        if (*q == '/') {
            *q = 0;
            mkdir(t, 0755);
            *q = '/';
        }
    mkdir(t, mode);
}

static void
home_trash(char *out, size_t cap)
{
    const char *x = getenv("XDG_DATA_HOME");
    if (x && x[0] == '/')
        snprintf(out, cap, "%s/Trash", x);
    else
        snprintf(out, cap, "%s/.local/share/Trash", strcmp(home_dir(), "/") ? home_dir() : "");
}

// What the Trash view shows: the home trash's files/.
static void
trash_dir(char *out, size_t cap)
{
    char h[PATH_MAX];
    home_trash(h, sizeof h);
    snprintf(out, cap, "%s/files", h);
}

// A trash root: a folder holding files/ and info/ that is a trash by name.
static int
is_trash_root(const char *root)
{
    char h[PATH_MAX], want[64];
    home_trash(h, sizeof h);
    if (strcmp(root, h) == 0)
        return 1;
    const char *b = base_name(root);
    snprintf(want, sizeof want, ".Trash-%u", (unsigned)getuid());
    if (strcmp(b, want) == 0)
        return 1;
    snprintf(want, sizeof want, "%u", (unsigned)getuid());
    char parent[PATH_MAX];
    parent_of(root, parent, sizeof parent);
    return strcmp(b, want) == 0 && strcmp(base_name(parent), ".Trash") == 0;
}

// The Trash view: the home trash's files/, or any trash's files/ walked into.
static int
in_trash(const char *path)
{
    char root[PATH_MAX];
    if (strcmp(base_name(path), "files") != 0)
        return 0;
    parent_of(path, root, sizeof root);
    return is_trash_root(root);
}

// The top of the filesystem p is on: the last folder up from it on its device.
static void
top_of(const char *p, char *out, size_t cap)
{
    struct stat st, up;
    char cur[PATH_MAX], par[PATH_MAX];
    snprintf(cur, sizeof cur, "%s", p);
    if (lstat(cur, &st) != 0) {
        snprintf(out, cap, "/");
        return;
    }
    if (!S_ISDIR(st.st_mode)) {
        parent_of(cur, par, sizeof par);
        snprintf(cur, sizeof cur, "%s", par);
        stat(cur, &st);
    }
    while (strcmp(cur, "/") != 0) {
        parent_of(cur, par, sizeof par);
        if (stat(par, &up) != 0 || up.st_dev != st.st_dev)
            break;
        snprintf(cur, sizeof cur, "%s", par);
    }
    snprintf(out, cap, "%s", cur);
}

// The trash roots that exist now: home, then every mounted disk's.
static void
find_trashes(void)
{
    char h[PATH_MAX];
    home_trash(h, sizeof h);
    ntrash = 0;
    snprintf(trashes[ntrash++], PATH_MAX, "%s", h);
    FILE *f = fopen("/proc/mounts", "r");
    char line[PATH_MAX * 2];
    while (f && fgets(line, sizeof line, f) && ntrash < MAXTRASH) {
        char src[PATH_MAX], dir[PATH_MAX], cand[2][PATH_MAX];
        if (sscanf(line, "%4095s %4095s", src, dir) != 2 || strcmp(dir, "/") == 0)
            continue;
        // /proc/mounts writes a space as \040.
        for (char *q = dir; (q = strstr(q, "\\040")); )
            *q = ' ', memmove(q + 1, q + 4, strlen(q + 4) + 1);
        snprintf(cand[0], PATH_MAX, "%s/.Trash-%u", dir, (unsigned)getuid());
        snprintf(cand[1], PATH_MAX, "%s/.Trash/%u", dir, (unsigned)getuid());
        for (int k = 0; k < 2 && ntrash < MAXTRASH; k++) {
            char fl[PATH_MAX + 8];
            struct stat st;
            snprintf(fl, sizeof fl, "%s/files", cand[k]);
            int dup = 0;
            for (int j = 0; j < ntrash; j++)
                dup |= strcmp(trashes[j], cand[k]) == 0;
            if (!dup && stat(fl, &st) == 0 && S_ISDIR(st.st_mode))
                snprintf(trashes[ntrash++], PATH_MAX, "%s", cand[k]);
        }
    }
    if (f)
        fclose(f);
    trash_items = 0;
    for (int i = 0; i < ntrash; i++) {
        char fl[PATH_MAX + 8];
        snprintf(fl, sizeof fl, "%s/files", trashes[i]);
        DIR *d = opendir(fl);
        struct dirent *de;
        while (d && (de = readdir(d)))
            if (strcmp(de->d_name, ".") && strcmp(de->d_name, ".."))
                trash_items++;
        if (d)
            closedir(d);
    }
}

// The trash something at p goes to, made if need be: its disk's own, or home.
static int
trash_for(const char *p, char *root, size_t cap)
{
    char h[PATH_MAX], top[PATH_MAX], pd[PATH_MAX];
    home_trash(h, sizeof h);
    mkdirs(h, 0700);
    parent_of(p, pd, sizeof pd);
    if (same_disk(pd, h)) {
        snprintf(root, cap, "%s", h);
        return 0;
    }
    top_of(pd, top, sizeof top);
    // A shared .Trash an administrator made: sticky, and not a link.
    char shared[PATH_MAX + 16];
    struct stat st;
    snprintf(shared, sizeof shared, "%s/.Trash", top);
    if (lstat(shared, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & S_ISVTX)) {
        snprintf(root, cap, "%s/%u", shared, (unsigned)getuid());
        mkdir(root, 0700);
        if (access(root, W_OK) == 0)
            return 1;
    }
    snprintf(root, cap, "%s/.Trash-%u", strcmp(top, "/") ? top : "", (unsigned)getuid());
    mkdir(root, 0700);
    if (lstat(root, &st) == 0 && S_ISDIR(st.st_mode) && access(root, W_OK) == 0)
        return 1;
    snprintf(root, cap, "%s", h);         // a read-only disk: home, copied
    return 0;
}

// The top a trash root's relative Paths start from.
static void
trash_top(const char *root, char *out, size_t cap)
{
    char a[PATH_MAX];
    parent_of(root, a, sizeof a);
    if (strcmp(base_name(a), ".Trash") == 0) {
        char b[PATH_MAX];
        parent_of(a, b, sizeof b);
        snprintf(out, cap, "%s", b);
    } else
        snprintf(out, cap, "%s", a);
}

static void
uri_escape(const char *s, char *out, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t n = 0;
    for (; *s && n + 4 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            strchr("/-_.~", c))
            out[n++] = (char)c;
        else {
            out[n++] = '%';
            out[n++] = hex[c >> 4];
            out[n++] = hex[c & 15];
        }
    }
    out[n] = 0;
}

static int hexval(int c);

static void
uri_unescape(char *s)
{
    char *w = s;
    for (char *r = s; *r; r++) {
        if (*r == '%' && hexval(r[1]) >= 0 && hexval(r[2]) >= 0) {
            *w++ = (char)(hexval(r[1]) * 16 + hexval(r[2]));
            r += 2;
        } else
            *w++ = *r;
    }
    *w = 0;
}

// For the trashed item at `path` (inside some trash's files/): where it came
// from, made absolute, and when it was thrown away. 0 when the info is there.
static int
trash_info(const char *path, char *orig, size_t ocap, time_t *when)
{
    char fdir[PATH_MAX], root[PATH_MAX], info[PATH_MAX * 2];
    parent_of(path, fdir, sizeof fdir);
    parent_of(fdir, root, sizeof root);
    snprintf(info, sizeof info, "%s/info/%s.trashinfo", root, base_name(path));
    FILE *f = fopen(info, "r");
    if (!f)
        return -1;
    char line[PATH_MAX * 3], p[PATH_MAX * 3] = "";
    if (when)
        *when = 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (strncmp(line, "Path=", 5) == 0)
            snprintf(p, sizeof p, "%s", line + 5);
        else if (when && strncmp(line, "DeletionDate=", 13) == 0) {
            struct tm tm = { 0 };
            if (strptime(line + 13, "%Y-%m-%dT%H:%M:%S", &tm)) {
                tm.tm_isdst = -1;
                *when = mktime(&tm);
            }
        }
    }
    fclose(f);
    if (!p[0])
        return -1;
    uri_unescape(p);
    if (p[0] == '/')
        snprintf(orig, ocap, "%s", p);
    else {
        char top[PATH_MAX];
        trash_top(root, top, sizeof top);
        snprintf(orig, ocap, "%s/%s", strcmp(top, "/") ? top : "", p);
    }
    return 0;
}

static int
in_trash_item(const char *path)
{
    char d[PATH_MAX];
    parent_of(path, d, sizeof d);
    return in_trash(d);
}

// Forget the info of something leaving a trash by other means (dragged out).
static void
trash_forget(const char *path)
{
    char fdir[PATH_MAX], root[PATH_MAX], info[PATH_MAX * 2];
    parent_of(path, fdir, sizeof fdir);
    if (!in_trash(fdir))
        return;
    parent_of(fdir, root, sizeof root);
    snprintf(info, sizeof info, "%s/info/%s.trashinfo", root, base_name(path));
    unlink(info);
}

// p into the trash. The info is written first, under a name taken with
// O_EXCL, so two programs trashing at once never share one (the spec's rule).
static int
trash_one(const char *p, const char *orig_override)
{
    char root[PATH_MAX], files[PATH_MAX + 8], infod[PATH_MAX + 8];
    int on_disk = trash_for(p, root, sizeof root);
    snprintf(files, sizeof files, "%s/files", root);
    snprintf(infod, sizeof infod, "%s/info", root);
    mkdir(files, 0700);
    mkdir(infod, 0700);

    const char *orig = orig_override ? orig_override : p;
    char rel[PATH_MAX], esc[PATH_MAX * 3];
    if (on_disk) {
        char top[PATH_MAX];
        trash_top(root, top, sizeof top);
        size_t n = strcmp(top, "/") ? strlen(top) : 0;
        snprintf(rel, sizeof rel, "%s", strncmp(orig, top, n) == 0 && orig[n] == '/' ? orig + n + 1 : orig);
    } else
        snprintf(rel, sizeof rel, "%s", orig);
    uri_escape(rel, esc, sizeof esc);

    char name[NAME_MAX + 1], info[PATH_MAX * 2], dst[PATH_MAX * 2];
    int fd = -1;
    for (int k = 1; k < 10000 && fd < 0; k++) {
        char stem[NAME_MAX + 1];
        snprintf(stem, sizeof stem, "%s", base_name(p));
        if (k == 1)
            snprintf(name, sizeof name, "%s", stem);
        else
            snprintf(name, sizeof name, "%.*s.%d", NAME_MAX - 12, stem, k);
        snprintf(info, sizeof info, "%s/%s.trashinfo", infod, name);
        snprintf(dst, sizeof dst, "%s/%s", files, name);
        struct stat st;
        if (lstat(dst, &st) == 0)
            continue;
        fd = open(info, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0 && errno != EEXIST)
            break;
    }
    if (fd < 0) {
        say(1, "Could not move %s to the Trash: %s.", base_name(p), strerror(errno));
        return -1;
    }
    char when[32], text[PATH_MAX * 3 + 96];
    time_t t = time(0);
    struct tm tm;
    strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%S", localtime_r(&t, &tm));
    int len = snprintf(text, sizeof text, "[Trash Info]\nPath=%s\nDeletionDate=%s\n", esc, when);
    int ok = write(fd, text, (size_t)len) == len;
    close(fd);
    int rc = ok ? rename(p, dst) : -1;
    if (rc != 0 && ok && errno == EXDEV && (rc = copy_tree(p, dst)) == 0)
        rc = remove_tree(p);
    if (rc != 0) {
        int saved = errno;
        unlink(info);
        say(1, "Could not move %s to the Trash: %s.", base_name(p), strerror(saved));
        return -1;
    }
    return 0;
}

static void
to_trash(void)
{
    if (in_trash(col[active].path))
        return;
    char **v;
    int n = selected_paths(active, &v), moved = 0;
    if (n == 0)
        return;
    char h[PATH_MAX];
    home_trash(h, sizeof h);
    for (int i = 0; i < n; i++) {
        if (within(h, v[i])) {
            say(1, "%s holds the Trash, and stays.", base_name(v[i]));
            continue;
        }
        if (trash_one(v[i], 0) == 0)
            moved++;
    }
    free_paths(v, n);
    if (moved)
        say(0, moved == 1 ? "Moved 1 item to the Trash." : "Moved %d items to the Trash.", moved);
    reload();
}

static void
put_back(void)
{
    char **v;
    int n = selected_paths(active, &v), back_n = 0;
    for (int i = 0; i < n; i++) {
        char orig[PATH_MAX];
        if (trash_info(v[i], orig, sizeof orig, 0) != 0) {
            say(1, "Where %s came from is not known; drag it out instead.", base_name(v[i]));
            continue;
        }
        char dir[PATH_MAX], dst[PATH_MAX];
        parent_of(orig, dir, sizeof dir);
        struct stat st;
        if (stat(dir, &st) != 0)
            mkdirs(dir, 0755);
        if (stat(dir, &st) != 0) {
            say(1, "%s's folder is gone.", base_name(orig));
            continue;
        }
        lstat(v[i], &st);
        free_name(dir, base_name(orig), 0, S_ISDIR(st.st_mode), dst, sizeof dst);
        int rc = rename(v[i], dst);
        if (rc != 0 && errno == EXDEV && (rc = copy_tree(v[i], dst)) == 0)
            rc = remove_tree(v[i]);
        if (rc != 0) {
            say(1, "Could not put back %s: %s.", base_name(orig), strerror(errno));
            continue;
        }
        trash_forget(v[i]);
        back_n++;
    }
    free_paths(v, n);
    if (back_n)
        say(0, back_n == 1 ? "Put back 1 item." : "Put back %d items.", back_n);
    reload();
}

// Asked twice: these are the things here that cannot be undone.
static struct timeval empty_asked, delete_asked;

static int
asked_twice(struct timeval *asked, const char *what, int n)
{
    struct timeval tv;
    gettimeofday(&tv, 0);
    if (tv.tv_sec - asked->tv_sec > 5) {
        *asked = tv;
        say(1, "%s again to delete %d item%s for good.", what, n, n == 1 ? "" : "s");
        return 0;
    }
    asked->tv_sec = 0;
    return 1;
}

static void
empty_trash(void)
{
    find_trashes();
    if (trash_items == 0) {
        say(0, "The Trash is empty.");
        return;
    }
    if (!asked_twice(&empty_asked, "Empty Trash", trash_items))
        return;
    int gone = 0;
    for (int i = 0; i < ntrash; i++) {
        static const char *const sub[] = { "files", "info" };
        for (int k = 0; k < 2; k++) {
            char dir[PATH_MAX + 8];
            snprintf(dir, sizeof dir, "%s/%s", trashes[i], sub[k]);
            DIR *d = opendir(dir);
            struct dirent *de;
            while (d && (de = readdir(d))) {
                if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                    continue;
                char p[PATH_MAX];
                join(dir, de->d_name, p, sizeof p);
                if (remove_tree(p) == 0 && k == 0)
                    gone++;
            }
            if (d)
                closedir(d);
        }
        char ds[PATH_MAX + 16];
        snprintf(ds, sizeof ds, "%s/directorysizes", trashes[i]);
        unlink(ds);
    }
    say(0, gone == 1 ? "Deleted 1 item." : "Deleted %d items.", gone);
    reload();
}

static void
delete_now(void)
{
    char **v;
    int n = selected_paths(active, &v), gone = 0;
    if (n && asked_twice(&delete_asked, "Delete Immediately", n))
        for (int i = 0; i < n; i++)
            if (remove_tree(v[i]) == 0) {
                trash_forget(v[i]);
                gone++;
            }
    free_paths(v, n);
    if (gone) {
        say(0, gone == 1 ? "Deleted 1 item." : "Deleted %d items.", gone);
        reload();
    }
}

// The old ~/.Trash, with its .putback notes, into the home trash, once.
static void
migrate_old_trash(void)
{
    char old[PATH_MAX], pb[PATH_MAX + 16];
    if (!strcmp(home_dir(), "/"))
        return;
    snprintf(old, sizeof old, "%s/.Trash", home_dir());
    snprintf(pb, sizeof pb, "%s/.putback", old);
    struct stat st;
    if (stat(pb, &st) != 0)
        return;                           // not ours: macOS's, or nothing
    DIR *d = opendir(old);
    struct dirent *de;
    while (d && (de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") || !strcmp(de->d_name, ".putback"))
            continue;
        char p[PATH_MAX], note[PATH_MAX * 2], orig[PATH_MAX] = "";
        join(old, de->d_name, p, sizeof p);
        snprintf(note, sizeof note, "%s/%s", pb, de->d_name);
        FILE *f = fopen(note, "r");
        if (f) {
            if (fgets(orig, sizeof orig, f))
                orig[strcspn(orig, "\n")] = 0;
            fclose(f);
        }
        if (!orig[0])
            join(home_dir(), de->d_name, orig, sizeof orig);
        if (trash_one(p, orig) == 0)
            unlink(note);
    }
    if (d)
        closedir(d);
    rmdir(pb);
    rmdir(old);
}

// --- the clipboard -------------------------------------------------------------------------
// Ours while we own CLIPBOARD; read from whoever owns it otherwise.

static Atom A_CLIPBOARD, A_TARGETS, A_URILIST, A_GNOME, A_UTF8, A_PROP;
static char **clip;
static int nclip, clip_cut, clip_owned;

static void
uri_append(char **s, size_t *len, const char *path)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t need = *len + 8 + strlen(path) * 3 + 2;
    *s = realloc(*s, need);
    *len += (size_t)sprintf(*s + *len, "file://");
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
            strchr("/-_.~", *p))
            (*s)[(*len)++] = (char)*p;
        else {
            (*s)[(*len)++] = '%';
            (*s)[(*len)++] = hex[*p >> 4];
            (*s)[(*len)++] = hex[*p & 15];
        }
    }
    (*s)[*len] = 0;
}

// v as the selection's `target` type: GNOME's copied-files ("copy" or "cut",
// then a URI a line), a URI list, or plain paths.
static char *
paths_text(char **v, int n, int cut, Atom target, size_t *len)
{
    char *s = malloc(16);
    *len = 0;
    s[0] = 0;
    if (target == A_GNOME)
        *len = (size_t)sprintf(s, "%s", cut ? "cut" : "copy");
    for (int i = 0; i < n; i++) {
        if (target == A_UTF8) {
            s = realloc(s, *len + strlen(v[i]) + 2);
            *len += (size_t)sprintf(s + *len, "%s%s", i ? "\n" : "", v[i]);
            continue;
        }
        if (target == A_GNOME || i) {
            s = realloc(s, *len + 3);
            s[(*len)++] = target == A_URILIST ? '\r' : '\n';
            if (target == A_URILIST) s[(*len)++] = '\n';
            s[*len] = 0;
        }
        uri_append(&s, len, v[i]);
    }
    if (target == A_URILIST) {
        s = realloc(s, *len + 3);
        *len += (size_t)sprintf(s + *len, "\r\n");
    }
    return s;
}

// What is being dragged to another window: XdndSelection's contents.
static char **xdnd_paths;
static int nxdnd_paths;
static Atom A_XDNDSEL;

static void
answer(XSelectionRequestEvent *r)
{
    XSelectionEvent ev = { .type = SelectionNotify, .display = r->display, .requestor = r->requestor,
                           .selection = r->selection, .target = r->target, .property = None,
                           .time = r->time };
    Atom prop = r->property != None ? r->property : r->target;
    char **v = r->selection == A_XDNDSEL ? xdnd_paths : clip;
    int n = r->selection == A_XDNDSEL ? nxdnd_paths : nclip;
    int owned = r->selection == A_XDNDSEL ? nxdnd_paths > 0 : r->selection == A_CLIPBOARD && clip_owned;
    if (owned) {
        if (r->target == A_TARGETS) {
            Atom t[] = { A_TARGETS, A_GNOME, A_URILIST, A_UTF8 };
            XChangeProperty(dpy, r->requestor, prop, XA_ATOM, 32, PropModeReplace,
                            (unsigned char *)t, 4);
            ev.property = prop;
        } else if (r->target == A_URILIST || r->target == A_GNOME || r->target == A_UTF8) {
            size_t len;
            char *s = paths_text(v, n, r->selection == A_CLIPBOARD && clip_cut, r->target, &len);
            XChangeProperty(dpy, r->requestor, prop, r->target, 8, PropModeReplace,
                            (unsigned char *)s, (int)len);
            free(s);
            ev.property = prop;
        }
    }
    XSendEvent(dpy, r->requestor, False, 0, (XEvent *)&ev);
    XFlush(dpy);
}

static void
copy_or_cut(int cut)
{
    char **v;
    int n = selected_paths(active, &v);
    if (n == 0)
        return;
    free_paths(clip, nclip);
    clip = v;
    nclip = n;
    clip_cut = cut;
    XSetSelectionOwner(dpy, A_CLIPBOARD, W->win, now);
    clip_owned = XGetSelectionOwner(dpy, A_CLIPBOARD) == W->win;
    say(0, "%s %d item%s.", cut ? "Cut" : "Copied", n, n == 1 ? "" : "s");
}

static int
hexval(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
           c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

// The local paths in a URI list (file:// lines; anything else is skipped),
// appended to *v.
static void
parse_uris(char *s, char ***v, int *n)
{
    for (char *line = strtok(s, "\r\n"); line; line = strtok(0, "\r\n")) {
        if (strncmp(line, "file://", 7) != 0)
            continue;
        char *p = line + 7, path[PATH_MAX];
        size_t k = 0;
        while (*p && *p != '/') p++;          // file://host/path
        for (; *p && k + 1 < sizeof path; p++) {
            if (*p == '%' && hexval(p[1]) >= 0 && hexval(p[2]) >= 0) {
                path[k++] = (char)(hexval(p[1]) * 16 + hexval(p[2]));
                p += 2;
            } else
                path[k++] = *p;
        }
        path[k] = 0;
        *v = realloc(*v, sizeof **v * (*n + 1));
        (*v)[(*n)++] = strdup(path);
    }
}

// A selection converted to `target` into our window: its bytes (XFree them),
// or 0 if the owner did not answer within a second.
static unsigned char *
convert(Atom selection, Atom target, Time t)
{
    XDeleteProperty(dpy, W->win, A_PROP);
    XConvertSelection(dpy, selection, target, A_PROP, W->win, t);
    XFlush(dpy);
    XEvent e;
    int got = 0;
    for (int tries = 0; tries < 100 && !got; tries++) {
        if (XCheckTypedWindowEvent(dpy, W->win, SelectionNotify, &e))
            got = 1;
        else
            usleep(10000);
    }
    if (!got || e.xselection.property == None)
        return 0;
    Atom type;
    int fmt;
    unsigned long n, after;
    unsigned char *data = 0;
    if (XGetWindowProperty(dpy, W->win, A_PROP, 0, 1 << 20, True, AnyPropertyType, &type,
                           &fmt, &n, &after, &data) != Success)
        return 0;
    return data;
}

// Another window's clipboard, as GNOME's copied-files or a plain URI list.
static int
fetch_clipboard(void)
{
    Atom wants[] = { A_GNOME, A_URILIST };
    for (int w = 0; w < 2; w++) {
        unsigned char *data = convert(A_CLIPBOARD, wants[w], now);
        if (!data)
            continue;
        free_paths(clip, nclip);
        clip = 0;
        nclip = 0;
        clip_cut = wants[w] == A_GNOME && strncmp((char *)data, "cut", 3) == 0;
        parse_uris((char *)data, &clip, &nclip);
        XFree(data);
        return nclip > 0;
    }
    return 0;
}

static void
paste(void)
{
    if (!clip_owned && !fetch_clipboard()) {
        say(1, "There is nothing to paste.");
        return;
    }
    int ci = active, done = 0;
    char made[PATH_MAX] = "";
    for (int i = 0; i < nclip; i++)
        if (transfer(clip[i], col[ci].path, !clip_cut, made, sizeof made) == 0)
            done++;
    if (clip_cut) {
        // Moved once; the clipboard no longer names anything.
        free_paths(clip, nclip);
        clip = 0;
        nclip = 0;
        if (clip_owned)
            XSetSelectionOwner(dpy, A_CLIPBOARD, None, now);
        clip_owned = 0;
    }
    if (made[0])
        select_name(ci, base_name(made));
    else
        reload();
    if (done)
        say(0, done == 1 ? "Pasted 1 item." : "Pasted %d items.", done);
}

// --- the inspector -------------------------------------------------------------------------

static ik_window *insp;
static char insp_path[PATH_MAX];
static int insp_count;              // items selected
static struct entry insp_e;
static char insp_size[128], insp_openwith[256];
static char insp_id[256], insp_version[64], insp_opens[512];
static pid_t size_pid;
static int size_fd = -1;
static struct rect perm_box[9];
static int perm_ok;

static void
count_tree(const char *p, long long *items, long long *bytes)
{
    struct stat st;
    if (lstat(p, &st) != 0)
        return;
    (*items)++;
    *bytes += st.st_size;
    if (!S_ISDIR(st.st_mode))
        return;
    DIR *d = opendir(p);
    if (!d)
        return;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        char a[PATH_MAX];
        join(p, de->d_name, a, sizeof a);
        count_tree(a, items, bytes);
    }
    closedir(d);
}

static void
stop_counting(void)
{
    if (size_pid > 0)
        kill(size_pid, SIGKILL);
    size_pid = 0;
    if (size_fd >= 0)
        close(size_fd);
    size_fd = -1;
}

// A folder's size, or several items', counted by a child so the window stays live.
static void
start_counting(char **paths, int n)
{
    stop_counting();
    int p[2];
    if (pipe(p) != 0)
        return;
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        long long items = 0, bytes = 0;
        for (int i = 0; i < n; i++)
            count_tree(paths[i], &items, &bytes);
        char out[64];
        int len = snprintf(out, sizeof out, "%lld %lld\n", items, bytes);
        if (write(p[1], out, (size_t)len) < 0) {}
        _exit(0);
    }
    close(p[1]);
    if (pid < 0) {
        close(p[0]);
        return;
    }
    size_pid = pid;
    size_fd = p[0];
    snprintf(insp_size, sizeof insp_size, "Counting...");
}

static void
finish_counting(void)
{
    char buf[64] = "";
    ssize_t r = read(size_fd, buf, sizeof buf - 1);
    buf[r > 0 ? r : 0] = 0;
    long long items = 0, bytes = 0;
    stop_counting();
    if (sscanf(buf, "%lld %lld", &items, &bytes) != 2)
        return;
    char h[32];
    human((off_t)bytes, h, sizeof h);
    if (insp_count == 1 && opens_as_folder(&insp_e))
        items--;                         // the folder itself is not one of its items
    snprintf(insp_size, sizeof insp_size, "%s, %lld item%s", h, items, items == 1 ? "" : "s");
    insp_draw();
}

// What a bundle says about itself: the extensions in CFBundleDocumentTypes,
// read straight from the XML -- the inspector needs a list, not a parser.
static void
bundle_opens(const char *bundle, char *out, size_t cap)
{
    out[0] = 0;
    char p[PATH_MAX + 32];
    snprintf(p, sizeof p, "%s/Contents/Info.plist", bundle);
    FILE *f = fopen(p, "r");
    if (!f)
        return;
    static char xml[65536];
    size_t n = fread(xml, 1, sizeof xml - 1, f);
    fclose(f);
    xml[n] = 0;
    for (char *k = strstr(xml, "<key>CFBundleTypeExtensions</key>"); k;
         k = strstr(k + 1, "<key>CFBundleTypeExtensions</key>")) {
        char *end = strstr(k, "</array>");
        for (char *s = strstr(k, "<string>"); s && (!end || s < end); s = strstr(s + 1, "<string>")) {
            char *e = strstr(s, "</string>");
            if (!e)
                break;
            size_t len = (size_t)(e - s - 8), used = strlen(out);
            if (used + len + 4 < cap)
                snprintf(out + used, cap - used, "%s%s%.*s", used ? ", " : "",
                         strncmp(s + 8, "*", 1) ? "." : "", (int)len, s + 8);
        }
    }
    if (strstr(xml, "<string>fold</string>"))
        snprintf(out + strlen(out), cap - strlen(out), "%sfolders", out[0] ? ", " : "");
}

static int insp_scroll, insp_height;

static void
insp_refresh(void)
{
    if (!insp)
        return;
    struct column *c = &col[active];
    char **v;
    int n = selected_paths(active, &v);
    if (n == 0) {
        // Nothing selected: the folder the column shows.
        v = malloc(sizeof *v);
        v[0] = strdup(c->path);
        n = 1;
    }
    if (n != insp_count || strcmp(insp_path, v[0]) != 0)
        insp_scroll = 0;
    insp_count = n;
    snprintf(insp_path, sizeof insp_path, "%s", v[0]);
    memset(&insp_e, 0, sizeof insp_e);
    snprintf(insp_e.name, sizeof insp_e.name, "%s", strcmp(v[0], "/") ? base_name(v[0]) : ROOT_LABEL);
    snprintf(insp_e.label, sizeof insp_e.label, "%s", insp_e.name);
    struct stat st, lst = { 0 };
    int ok = stat(v[0], &st) == 0;
    insp_e.link = lstat(v[0], &lst) == 0 && S_ISLNK(lst.st_mode);
    if (!ok)
        st = lst;
    insp_e.dir = S_ISDIR(st.st_mode);
    insp_e.bundle = insp_e.dir && is_bundle(v[0]);
    insp_e.size = st.st_size;
    insp_e.mtime = st.st_mtime;
    insp_e.mode = st.st_mode;
    entry_icon(&insp_e, v[0]);
    if (insp_e.bundle) {
        char dn[256];
        if (schos_bundle_info_at(v[0], "CFBundleDisplayName", dn, sizeof dn) == 0 ||
            schos_bundle_info_at(v[0], "CFBundleName", dn, sizeof dn) == 0)
            snprintf(insp_e.label, sizeof insp_e.label, "%s", dn);
    }
    insp_id[0] = insp_version[0] = insp_opens[0] = insp_openwith[0] = 0;
    stop_counting();
    if (n > 1 || insp_e.dir)
        start_counting(v, n);
    else
        human(insp_e.size, insp_size, sizeof insp_size);
    if (n == 1 && insp_e.bundle) {
        schos_bundle_info_at(v[0], "CFBundleIdentifier", insp_id, sizeof insp_id);
        if (schos_bundle_info_at(v[0], "CFBundleShortVersionString", insp_version, sizeof insp_version) != 0)
            schos_bundle_info_at(v[0], "CFBundleVersion", insp_version, sizeof insp_version);
        bundle_opens(v[0], insp_opens, sizeof insp_opens);
    } else if (n == 1 && !insp_e.dir) {
        // Asked of open itself, so it is the answer open would act on.
        char line[PATH_MAX + 300];
        char *argv[] = { "open", "--which", v[0], 0 };
        if (capture(argv, line, sizeof line) == 0) {
            char *tab = strchr(line, '\t');
            if (tab)
                *tab = 0;
            snprintf(insp_openwith, sizeof insp_openwith, "%s", line[0] ? line : "Nothing claims it");
        }
    }
    perm_ok = n == 1 && st.st_mode && (getuid() == 0 || getuid() == st.st_uid);
    free_paths(v, n);
    char title[NAME_MAX + 16];
    snprintf(title, sizeof title, "%s Info", insp_e.label);
    ik_window_title(insp, n > 1 ? "Info" : title);
    insp_draw();
}

static void
row(int y, const char *label, const char *value)
{
    int lw = ik_text_w(IK_FONT_LABEL, label);
    ik_text(&insp->canvas, IK_FONT_LABEL, 100 - lw, y, label, IK_TEXT_3);
    char shown[PATH_MAX];
    ik_fit(IK_FONT_LABEL, value, insp->canvas.w - 112 - 22, shown, sizeof shown);
    ik_text(&insp->canvas, IK_FONT_LABEL, 112, y, shown, IK_TEXT);
}

static void
insp_draw(void)
{
    if (!insp)
        return;
    ik_canvas *c = &insp->canvas;
    ik_fill(c, 0, 0, c->w, c->h, IK_BODY);
    ik_toolbar(c, 0, 0, c->w, 96);

    ik_image *im = ik_image_load(insp_e.icon, 64);
    ik_image_draw(c, im, 18, 16, 255);
    char shown[NAME_MAX + 8], kind[PATH_MAX];
    if (insp_count > 1)
        snprintf(shown, sizeof shown, "%d items", insp_count);
    else
        ik_fit(IK_FONT_BOLD, insp_e.label, c->w - 110, shown, sizeof shown);
    ik_text(c, IK_FONT_BOLD, 96, 44, shown, IK_TEXT);
    if (insp_count > 1)
        snprintf(kind, sizeof kind, "Selected together");
    else
        kind_of(&insp_e, insp_path, kind, sizeof kind);
    char k2[PATH_MAX];
    ik_fit(IK_FONT_LABEL, kind, c->w - 110, k2, sizeof k2);
    ik_text(c, IK_FONT_LABEL, 96, 64, k2, IK_TEXT_2);

    insp_scroll = scroll_clamp(insp_scroll, insp_height, c->h - 96);
    ik_clip(c, 0, 96, c->w - SCROLL_W, c->h - 96);
    int y = 126 - insp_scroll;
    row(y, "Size", insp_size); y += 24;
    char where[PATH_MAX];
    parent_of(insp_path, where, sizeof where);
    row(y, "Where", strcmp(insp_path, "/") ? where : "the top of the disk"); y += 24;
    if (insp_count == 1) {
        char t[64];
        when(insp_e.mtime, t, sizeof t);
        row(y, "Modified", t); y += 24;
        struct stat st;
        if (stat(insp_path, &st) == 0) {
            when(st.st_atime, t, sizeof t);
            row(y, "Last opened", t); y += 24;
            struct passwd *pw = getpwuid(st.st_uid);
            struct group *gr = getgrgid(st.st_gid);
            char o[64], g[64];
            snprintf(o, sizeof o, "%s", pw ? pw->pw_name : "");
            if (!pw) snprintf(o, sizeof o, "%u", (unsigned)st.st_uid);
            snprintf(g, sizeof g, "%s", gr ? gr->gr_name : "");
            if (!gr) snprintf(g, sizeof g, "%u", (unsigned)st.st_gid);
            row(y, "Owner", o); y += 24;
            row(y, "Group", g); y += 24;
        }
        if (insp_e.bundle) {
            if (insp_id[0]) { row(y, "Identifier", insp_id); y += 24; }
            if (insp_version[0]) { row(y, "Version", insp_version); y += 24; }
            if (insp_opens[0]) { row(y, "Opens", insp_opens); y += 24; }
        } else if (insp_openwith[0]) {
            row(y, "Opens with", insp_openwith); y += 24;
        }

        // Permissions, as checkboxes: who may read, change and run it.
        y += 8;
        ik_separator(c, 16, y, c->w - 32, 0);
        y += 22;
        ik_text(c, IK_FONT_BOLD, 16, y, "Permissions", IK_TEXT);
        y += 26;
        const char *heads[] = { "Read", "Write", insp_e.dir ? "Enter" : "Run" };
        for (int k = 0; k < 3; k++)
            ik_text(c, IK_FONT_SMALL, 112 + k * 64, y, heads[k], IK_TEXT_3);
        y += 10;
        const char *who[] = { "Owner", "Group", "Everyone" };
        for (int r = 0; r < 3; r++) {
            int lw = ik_text_w(IK_FONT_LABEL, who[r]);
            ik_text(c, IK_FONT_LABEL, 100 - lw, y + 13, who[r], IK_TEXT_3);
            for (int k = 0; k < 3; k++) {
                int bit = 0400 >> (r * 3 + k);
                int bx = 116 + k * 64, by = y;
                ik_checkbox(c, bx, by, (insp_e.mode & bit) != 0, perm_ok);
                perm_box[r * 3 + k] = (struct rect){ bx - 4, by - 4, 24, 24 };
            }
            y += 26;
        }
        if (!perm_ok) {
            y += 6;
            ik_text(c, IK_FONT_SMALL, 16, y, "Only its owner can change these.", IK_TEXT_3);
        }
    } else {
        memset(perm_box, 0, sizeof perm_box);
    }
    ik_unclip(c);
    insp_height = y + insp_scroll + 18 - 96;
    ik_scrollbar(c, c->w - SCROLL_W + 3, 96, c->h - 96, 1, insp_height, c->h - 96, insp_scroll);
    ik_window_present(insp);
}

static void
insp_open(void)
{
    if (insp) {
        XRaiseWindow(dpy, insp->win);
        insp_refresh();
        return;
    }
    insp = ik_window_new(dpy, "Info", "FilesInfo", 372, 486);
    ik_window_min_size(insp, 312, 260);
    insp_scroll = 0;
    XSelectInput(dpy, insp->win, ExposureMask | StructureNotifyMask | ButtonPressMask | KeyPressMask);
    XMapWindow(dpy, insp->win);
    insp_refresh();
}

static void
insp_close(void)
{
    stop_counting();
    ik_window_free(insp);
    insp = 0;
}

static void
insp_click(int x, int y)
{
    if (!perm_ok || insp_count != 1 || y < 96 || y >= insp->canvas.h)
        return;
    for (int k = 0; k < 9; k++) {
        struct rect *r = &perm_box[k];
        if (r->w && x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h) {
            mode_t m = (insp_e.mode & 07777) ^ (0400 >> k);
            if (chmod(insp_path, m) != 0)
                say(1, "Could not change the permissions: %s.", strerror(errno));
            insp_refresh();
            reload();
            draw();
            return;
        }
    }
}

// --- the menu ---------------------------------------------------------------------------------

struct mitem { const char *label, *keys; int action, enabled; };
enum {
    M_SEP, M_OPEN, M_INFO, M_RENAME, M_DUP, M_COPY, M_CUT, M_PASTE, M_NEWFOLDER,
    M_TRASH, M_PUTBACK, M_DELNOW, M_EMPTY, M_HIDDEN, M_SHOWTRASH, M_OPENWITH, M_KEEP,
    M_CONTENTS, M_NEWWIN, M_TERMINAL,
};

// How far open a menu is, 0..1: it unfolds along its block axis as Icyus's
// menus do (icyus/continuity.css), on the entrance curve.
static double menu_open = 1;

static void
menu_draw(ik_window *m, struct mitem *it, int n, int hover, int scroll, int total)
{
    ik_canvas *c = &m->canvas;
    // Frost Ice: the menu material -- a cool tint lit at the top, a hairline
    // border, the contact line round it.
    int shown_h = (int)(c->h * menu_open + 0.5);
    if (shown_h < 6) shown_h = 6;
    ik_fill(c, 0, 0, c->w, c->h, IK_CANVAS);
    ik_fill(c, 0, 0, c->w, shown_h, IK_OUTLINE);
    ik_fill(c, 1, 1, c->w - 2, shown_h - 2, IK_BORDER);
    ik_gradient(c, 2, 2, c->w - 4, shown_h - 4, IK_BAR_TOP, IK_BODY);
    ik_fill(c, 2, 2, c->w - 4, 1, ik_mix(IK_BAR_TOP, 0xFFFFFFu, 14, 100));
    int y = 5 - scroll - (int)((1 - menu_open) * 10);
    ik_clip(c, 0, 5, c->w - (total > c->h ? SCROLL_W : 0), shown_h - 10);
    for (int i = 0; i < n; i++) {
        if (it[i].action == M_SEP) {
            ik_separator(c, 8, y + 4, c->w - 16, 0);
            y += 9;
            continue;
        }
        if (i == hover && it[i].enabled) {
            ik_rrect(c, 5, y, c->w - 10, 24, IK_RADIUS_MD,
                     ik_mix(IK_ACCENT, 0xFFFFFFu, 18, 100), ik_mix(IK_ACCENT, 0x000000u, 10, 100), 255);
            ik_fill(c, 6, y, c->w - 12, 1, ik_mix(IK_ACCENT, 0xFFFFFFu, 45, 100));
        }
        ik_rgb ink = !it[i].enabled ? IK_TEXT_3 : i == hover ? IK_ON_ACCENT : IK_TEXT;
        int kw = it[i].keys ? ik_text_w(IK_FONT_SMALL, it[i].keys) : 0;
        int right = c->clip_x1 - 16;
        char shown[NAME_MAX + 8];
        ik_fit(IK_FONT_LABEL, it[i].label, right - 16 - (kw ? kw + 16 : 0), shown, sizeof shown);
        ik_text(c, IK_FONT_LABEL, 16, y + 17, shown, ink);
        if (it[i].keys) {
            ik_text(c, IK_FONT_SMALL, right - kw, y + 16, it[i].keys,
                    i == hover && it[i].enabled ? IK_ON_ACCENT : IK_TEXT_3);
        }
        y += 26;
    }
    ik_unclip(c);
    ik_scrollbar(c, c->w - SCROLL_W + 3, 5, c->h - 10, 1, total - 10, c->h - 10, scroll);
    ik_window_present(m);
}

static int
menu_at(struct mitem *it, int n, int y)
{
    int yy = 5;
    for (int i = 0; i < n; i++) {
        int h = it[i].action == M_SEP ? 9 : 26;
        if (y >= yy && y < yy + h)
            return it[i].action == M_SEP ? -1 : i;
        yy += h;
    }
    return -1;
}

// A menu at x, y on the screen, run until something is chosen or it is
// dismissed. Returns the action, or -1. The viewer keeps drawing meanwhile,
// and keeps answering for the clipboard.
static int
menu_run(struct mitem *it, int n, int x, int y)
{
    int w = 0, h = 10;
    for (int i = 0; i < n; i++) {
        if (it[i].action == M_SEP) { h += 9; continue; }
        int lw = ik_text_w(IK_FONT_LABEL, it[i].label) + (it[i].keys ? ik_text_w(IK_FONT_SMALL, it[i].keys) + 40 : 0);
        if (lw > w) w = lw;
        h += 26;
    }
    w += 34;
    if (w < 180) w = 180;
    int total = h, scroll = 0;
    int screen = DefaultScreen(dpy);
    int screen_w = DisplayWidth(dpy, screen), screen_h = DisplayHeight(dpy, screen);
    if (h > screen_h - 16) {
        h = screen_h - 16;
        w += SCROLL_W;
    }
    if (w > screen_w - 16)
        w = screen_w - 16;
    ik_window *m = ik_popup_new(dpy, x, y, w, h);
    XSelectInput(dpy, m->win, ExposureMask | PointerMotionMask | ButtonPressMask | ButtonReleaseMask | KeyPressMask);
    XMapRaised(dpy, m->win);
    // A grab needs a window on the screen: wait for it to be shown.
    XEvent shown;
    XWindowEvent(dpy, m->win, ExposureMask, &shown);
    int hover = -1, chosen = -1, done = 0;
    // Unfold, then take the pointer.
    {
        ik_anim open = { 0 };
        ik_anim_set(&open, 0);
        ik_anim_to(&open, 1, IK_DURATION_NORMAL, IK_EASE_ENTRANCE);
        while (ik_anim_running(&open)) {
            menu_open = ik_anim_value(&open);
            menu_draw(m, it, n, hover, scroll, total);
            XFlush(dpy);
            usleep(16000);
        }
        menu_open = 1;
    }
    menu_draw(m, it, n, hover, scroll, total);
    XGrabPointer(dpy, m->win, False, PointerMotionMask | ButtonPressMask | ButtonReleaseMask,
                 GrabModeAsync, GrabModeAsync, None, None, CurrentTime);
    XGrabKeyboard(dpy, m->win, False, GrabModeAsync, GrabModeAsync, CurrentTime);
    struct timeval opened;
    gettimeofday(&opened, 0);
    while (!done) {
        XEvent e;
        XNextEvent(dpy, &e);
        if (e.type == SelectionRequest) { answer(&e.xselectionrequest); continue; }
        if (e.xany.window != m->win) {
            if (e.type == Expose && e.xexpose.count == 0) {
                if (e.xany.window == W->win) draw();
                else if (insp && e.xany.window == insp->win) insp_draw();
            }
            continue;
        }
        switch (e.type) {
        case Expose:
            menu_draw(m, it, n, hover, scroll, total);
            break;
        case MotionNotify: {
            int in = e.xmotion.x >= 0 && e.xmotion.x < w && e.xmotion.y >= 5 && e.xmotion.y < h - 5;
            int h2 = in ? menu_at(it, n, e.xmotion.y + scroll) : -1;
            if (h2 != hover) {
                hover = h2;
                menu_draw(m, it, n, hover, scroll, total);
            }
            break;
        }
        case ButtonPress:
            if (e.xbutton.button == 4 || e.xbutton.button == 5) {
                scroll = scroll_clamp(scroll + (e.xbutton.button == 4 ? -52 : 52), total, h);
                hover = -1;
                menu_draw(m, it, n, hover, scroll, total);
            } else if (e.xbutton.x < 0 || e.xbutton.y < 0 || e.xbutton.x >= w || e.xbutton.y >= h)
                done = 1;
            break;
        case ButtonRelease: {
            if (e.xbutton.button >= 4)
                break;
            struct timeval tv;
            gettimeofday(&tv, 0);
            long ms = (tv.tv_sec - opened.tv_sec) * 1000 + (tv.tv_usec - opened.tv_usec) / 1000;
            int in = e.xbutton.x >= 0 && e.xbutton.x < w && e.xbutton.y >= 5 && e.xbutton.y < h - 5;
            int i = in ? menu_at(it, n, e.xbutton.y + scroll) : -1;
            // Not the release of the press that opened it, landing on an item.
            if (i >= 0 && it[i].enabled && ms > 200) {
                chosen = it[i].action;
                done = 1;
            } else if (ms > 350 && (e.xbutton.x < 0 || e.xbutton.y < 0 || e.xbutton.x >= w || e.xbutton.y >= h))
                done = 1;
            break;
        }
        case KeyPress: {
            KeySym ks = XLookupKeysym(&e.xkey, 0);
            if (ks == XK_Escape)
                done = 1;
            else if (ks == XK_Down || ks == XK_Up) {
                if (hover < 0 && ks == XK_Up)
                    hover = 0;
                for (int s = 0; s < n; s++) {
                    hover = ks == XK_Down ? (hover + 1) % n : (hover - 1 + n) % n;
                    if (it[hover].action != M_SEP && it[hover].enabled)
                        break;
                }
                int top = 0;
                for (int i = 0; i < hover; i++)
                    top += it[i].action == M_SEP ? 9 : 26;
                if (top < scroll)
                    scroll = top;
                if (top + 26 > scroll + h - 10)
                    scroll = scroll_clamp(top + 26 - (h - 10), total, h);
                menu_draw(m, it, n, hover, scroll, total);
            } else if ((ks == XK_Return || ks == XK_KP_Enter) && hover >= 0 && it[hover].enabled) {
                chosen = it[hover].action;
                done = 1;
            }
            break;
        }
        }
    }
    XUngrabPointer(dpy, CurrentTime);
    XUngrabKeyboard(dpy, CurrentTime);
    ik_window_free(m);
    XFlush(dpy);
    return chosen;
}

static int menu_x, menu_y;              // where the last menu opened, on the screen
static int shelf_add(const char *path);
static void shelf_save(void);

// Open With: every application, those that claim the file first, as open
// --candidates orders them; the one chosen gets it through open -a.
static void
open_with(void)
{
    struct column *c = &col[active];
    struct entry *s = single(c);
    if (!s)
        return;
    char p[PATH_MAX];
    entry_path(c, s, p, sizeof p);
    static char out[16384];
    char *argv[] = { "open", "--candidates", p, 0 };
    if (capture_all(argv, out, sizeof out) != 0)
        return;
    static char names[40][128], dirs[40][PATH_MAX];
    struct mitem it[42];
    int n = 0, napps = 0, seen_rest = 0, claimed = 0;
    for (char *line = strtok(out, "\n"); line && napps < 40; line = strtok(0, "\n")) {
        char *t1 = strchr(line, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : 0;
        if (!t2)
            continue;
        *t1 = *t2 = 0;
        int score = atoi(line);
        if (score > 0)
            claimed = 1;
        // A line between what claims the file and everything else -- only
        // when something does.
        if (score == 0 && !seen_rest && claimed) {
            it[n++] = (struct mitem){ "", 0, M_SEP, 0 };
            seen_rest = 1;
        }
        snprintf(names[napps], sizeof names[0], "%s", t1 + 1);
        snprintf(dirs[napps], sizeof dirs[0], "%s", t2 + 1);
        it[n++] = (struct mitem){ names[napps], score > 0 && napps == 0 ? "default" : 0, 100 + napps, 1 };
        napps++;
    }
    if (napps == 0) {
        say(1, "There are no applications.");
        return;
    }
    int a = menu_run(it, n, menu_x, menu_y);
    if (a < 100)
        return;
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        execlp("open", "open", "-a", dirs[a - 100], p, (char *)0);
        _exit(127);
    }
}

static void
act(int a)
{
    switch (a) {
    case M_OPEN: open_selected(active); break;
    case M_INFO: insp_open(); break;
    case M_RENAME: begin_rename(active); break;
    case M_DUP: duplicate(); break;
    case M_COPY: copy_or_cut(0); break;
    case M_CUT: copy_or_cut(1); break;
    case M_PASTE: paste(); break;
    case M_NEWFOLDER: new_folder(); break;
    case M_TRASH: to_trash(); break;
    case M_PUTBACK: put_back(); break;
    case M_EMPTY: empty_trash(); break;
    case M_DELNOW: delete_now(); break;
    case M_HIDDEN:
        show_hidden = !show_hidden;
        reload();
        say(0, show_hidden ? "Hidden files are shown." : "Hidden files are hidden.");
        break;
    case M_OPENWITH: open_with(); break;
    case M_TERMINAL: {
        // A shell in the selected folder, or in the folder the column shows.
        struct entry *e = single(&col[active]);
        char p[PATH_MAX];
        if (e && opens_as_folder(e))
            entry_path(&col[active], e, p, sizeof p);
        else
            snprintf(p, sizeof p, "%s", col[active].path);
        pid_t pid = fork();
        if (pid == 0) {
            setsid();
            execlp("open", "open", "-a", "Terminal", p, (char *)0);
            _exit(127);
        }
        break;
    }
    case M_CONTENTS: {
        struct entry *e = single(&col[active]);
        if (e && e->dir) {
            char p[PATH_MAX];
            entry_path(&col[active], e, p, sizeof p);
            go_inside = 1;
            go(p, 1);
            go_inside = 0;
        }
        break;
    }
    case M_NEWWIN: {
        struct entry *e = single(&col[active]);
        char p[PATH_MAX], self[PATH_MAX];
        if (e)
            entry_path(&col[active], e, p, sizeof p);
        else
            snprintf(p, sizeof p, "%s", col[active].path);
        ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
        if (n > 0) {
            self[n] = 0;
            pid_t pid = fork();
            if (pid == 0) {
                setsid();
                execl(self, "Files", p, (char *)0);
                _exit(127);
            }
        }
        break;
    }
    case M_KEEP: {
        char **v;
        int n = selected_paths(active, &v), added = 0;
        for (int i = 0; i < n; i++)
            added += shelf_add(v[i]);
        free_paths(v, n);
        if (added)
            shelf_save();
        break;
    }
    case M_SHOWTRASH: {
        char t[PATH_MAX];
        trash_dir(t, sizeof t);
        mkdirs(t, 0700);
        go(t, 1);
        break;
    }
    }
}

static void
context_menu(int rx, int ry, int on_item)
{
    menu_x = rx;
    menu_y = ry;
    int trash = in_trash(col[active].path);
    int sel = nmarked(&col[active]);
    int one = single(&col[active]) != 0;
    struct mitem it[20];
    int n = 0;
#define ADD(l, k, a, e) it[n++] = (struct mitem){ l, k, a, e }
    if (on_item) {
        ADD("Open", "Return", M_OPEN, sel > 0);
        struct entry *s1 = single(&col[active]);
        ADD("Open With...", 0, M_OPENWITH, one && s1 && !s1->dir);
        if (s1 && s1->bundle)
            ADD("Show Contents", 0, M_CONTENTS, 1);
        else if (s1 && opens_as_folder(s1)) {
            ADD("Open in New Window", 0, M_NEWWIN, 1);
            ADD("Open in Terminal", 0, M_TERMINAL, 1);
        }
        ADD("Get Info", "Ctrl+I", M_INFO, 1);
        ADD("Keep on Shelf", 0, M_KEEP, sel > 0);
        ADD("", 0, M_SEP, 0);
        ADD("Rename", "F2", M_RENAME, one && !trash);
        ADD("Duplicate", "Ctrl+D", M_DUP, sel > 0 && !trash);
        ADD("Copy", "Ctrl+C", M_COPY, sel > 0);
        ADD("Cut", "Ctrl+X", M_CUT, sel > 0 && !trash);
        ADD("", 0, M_SEP, 0);
        if (trash) {
            ADD("Put Back", 0, M_PUTBACK, sel > 0);
            ADD("Delete Immediately", 0, M_DELNOW, sel > 0);
        } else
            ADD("Move to Trash", "Delete", M_TRASH, sel > 0);
    } else {
        ADD("New Folder", "Ctrl+Shift+N", M_NEWFOLDER, !trash && access(col[active].path, W_OK) == 0);
        ADD("Paste", "Ctrl+V", M_PASTE, !trash);
        ADD("Open in Terminal", 0, M_TERMINAL, 1);
        ADD("Get Info", "Ctrl+I", M_INFO, 1);
        ADD("", 0, M_SEP, 0);
        ADD(show_hidden ? "Hide Hidden Files" : "Show Hidden Files", "Ctrl+H", M_HIDDEN, 1);
        ADD(trash ? "Empty Trash" : "Show Trash", 0, trash ? M_EMPTY : M_SHOWTRASH, 1);
    }
#undef ADD
    int a = menu_run(it, n, rx, ry);
    if (a >= 0)
        act(a);
}

// --- drawing ------------------------------------------------------------------------------------

static int
cols(void)
{
    int c = (cv->w - SCROLL_W - 2 * PAD) / CELL_W;
    return c < 1 ? 1 : c;
}

static int
icons_left(void)
{
    return (cv->w - SCROLL_W - cols() * CELL_W) / 2;
}

static int
icons_height(void)
{
    int nc = cols();
    return ((last()->n + nc - 1) / nc) * CELL_H + PAD * 2;
}

static void
reveal_icon(void)
{
    if (last()->cursor >= 0) {
        int y = PAD + last()->cursor / cols() * CELL_H;
        if (y - PAD < iscroll)
            iscroll = y - PAD;
        if (y + CELL_H + PAD > iscroll + content_h())
            iscroll = y + CELL_H + PAD - content_h();
    }
    iscroll = scroll_clamp(iscroll, icons_height(), content_h());
}

static void
set_view(int icons)
{
    if (view_icons == icons)
        return;
    // Keep what the old view looks like, to fade it out over the new one.
    int y0 = rows_y(), h = content_h();
    if (h > 0 && cv->w > 0) {
        free(view_snap);
        view_snap = malloc((size_t)cv->w * h * sizeof *view_snap);
        if (view_snap) {
            for (int y = 0; y < h; y++)
                memcpy(view_snap + (size_t)y * cv->w, cv->px + (size_t)(y0 + y) * cv->w,
                       (size_t)cv->w * sizeof *view_snap);
            view_snap_w = cv->w;
            view_snap_h = h;
            view_snap_y = y0;
            view_dir = icons ? 1 : -1;
            ik_anim_set(&view_fade, 1);
            ik_anim_to(&view_fade, 0, IK_DURATION_TRAVEL, IK_EASE_ENTRANCE);
        }
    }
    view_icons = icons;
    if (icons) {
        active = ncol - 1;
        reveal_icon();
    } else {
        reveal_columns();
        reveal_row(&col[active]);
    }
    insp_refresh();
}

static void
draw_edit(int x, int y, int w, int h)
{
    ik_well(cv, x, y, w, h);
    char before[sizeof edit_buf];
    snprintf(before, sizeof before, "%.*s", (int)edit_caret, edit_buf);
    int shift = 0, cx = ik_text_w(IK_FONT_LABEL, before);
    if (cx > w - 16)
        shift = cx - (w - 16);
    ik_canvas field = *cv;
    ik_clip(&field, x + 2, y + 1, w - 4, h - 2);
    if (field.clip_x0 < cv->clip_x0) field.clip_x0 = cv->clip_x0;
    if (field.clip_y0 < cv->clip_y0) field.clip_y0 = cv->clip_y0;
    if (field.clip_x1 > cv->clip_x1) field.clip_x1 = cv->clip_x1;
    if (field.clip_y1 > cv->clip_y1) field.clip_y1 = cv->clip_y1;
    if (edit_sel < edit_caret) {
        char upto[sizeof edit_buf];
        snprintf(upto, sizeof upto, "%.*s", (int)edit_sel, edit_buf);
        int sx = ik_text_w(IK_FONT_LABEL, upto);
        ik_rrect(&field, x + 7 - shift + sx, y + 4, cx - sx, h - 8, 3, IK_ACCENT, IK_ACCENT, 150);
    }
    ik_text(&field, IK_FONT_LABEL, x + 7 - shift, y + h / 2 + 5, edit_buf, IK_TEXT);
    ik_fill(&field, x + 7 - shift + cx, y + 4, 1, h - 8, IK_ACCENT_TEXT);
}

static void
draw_header(int x, int w, const char *title, int selected)
{
    ik_clip(cv, x, TOP, w, HEADER_H);
    ik_gradient(cv, x, TOP, w, HEADER_H, IK_KEY_TOP, IK_KEY_BOTTOM);
    ik_fill(cv, x, TOP + HEADER_H - 1, w, 1, IK_EDGE);
    if (selected)
        ik_fill(cv, x + 10, TOP + 7, 2, HEADER_H - 14, IK_ACCENT);
    char label[NAME_MAX + 8];
    ik_fit(IK_FONT_LABEL, title, w - 36, label, sizeof label);
    ik_text(cv, IK_FONT_LABEL, x + 20, TOP + 20, label, selected ? IK_TEXT : IK_TEXT_2);
    ik_unclip(cv);
}

static void
draw_preview(int x)
{
    struct column *c = &col[active];
    struct entry *e = single(c);
    if (!e)
        return;
    int w = preview_width();
    draw_header(x, w, "Preview", 0);
    int y0 = rows_y(), h = content_h();
    ik_clip(cv, x, y0, w, h);
    ik_fill(cv, x, y0, w, h, IK_BODY);
    int compact = h < 148;
    int size = compact ? 28 : h >= 220 ? 80 : 48;
    int text_x = compact ? x + 52 : x;
    int label_w = compact ? w - 64 : w - 24;
    ik_image *im = ik_image_load(e->icon, size);
    if (im)
        ik_image_draw(cv, im, compact ? x + 14 : x + (w - im->w) / 2, y0 + 10, 255);
    char shown[NAME_MAX + 8], p[PATH_MAX], kind[PATH_MAX], sz[32], t[64] = "Unknown";
    ik_fit(IK_FONT_BOLD, e->label, label_w, shown, sizeof shown);
    int tw = ik_text_w(IK_FONT_BOLD, shown);
    int y = y0 + (compact ? 22 : size + 28);
    ik_text(cv, IK_FONT_BOLD, compact ? text_x : x + (w - tw) / 2, y, shown, IK_TEXT);
    entry_path(c, e, p, sizeof p);
    kind_of(e, p, kind, sizeof kind);
    ik_fit(IK_FONT_LABEL, kind, label_w, shown, sizeof shown);
    tw = ik_text_w(IK_FONT_LABEL, shown);
    ik_text(cv, IK_FONT_LABEL, compact ? text_x : x + (w - tw) / 2, y + 17, shown, IK_TEXT_2);
    y += 28;
    ik_separator(cv, x + 14, y, w - 28, 0);
    y += 17;
    if (!e->bundle) {
        human(e->size, sz, sizeof sz);
        ik_text(cv, IK_FONT_SMALL, x + 14, y, "Size", IK_TEXT_2);
        ik_text(cv, IK_FONT_LABEL, x + 76, y, sz, IK_TEXT);
        y += 17;
    }
    struct tm tm;
    if (localtime_r(&e->mtime, &tm))
        strftime(t, sizeof t, "%Y-%m-%d %H:%M", &tm);
    ik_text(cv, IK_FONT_SMALL, x + 14, y, "Modified", IK_TEXT_2);
    ik_fit(IK_FONT_LABEL, t, w - 90, shown, sizeof shown);
    ik_text(cv, IK_FONT_LABEL, x + 76, y, shown, IK_TEXT);

    // Thrown away: from where, and when.
    char orig[PATH_MAX];
    time_t gone = 0;
    int trashed = in_trash_item(p) && trash_info(p, orig, sizeof orig, &gone) == 0;
    if (trashed) {
        char from[PATH_MAX];
        parent_of(orig, from, sizeof from);
        y += 17;
        ik_text(cv, IK_FONT_SMALL, x + 14, y, "From", IK_TEXT_2);
        ik_fit(IK_FONT_LABEL, from, w - 90, shown, sizeof shown);
        ik_text(cv, IK_FONT_LABEL, x + 76, y, shown, IK_TEXT);
        if (gone && localtime_r(&gone, &tm)) {
            strftime(t, sizeof t, "%Y-%m-%d %H:%M", &tm);
            y += 17;
            ik_text(cv, IK_FONT_SMALL, x + 14, y, "Deleted", IK_TEXT_2);
            ik_text(cv, IK_FONT_LABEL, x + 76, y, t, IK_TEXT);
        }
    }

    // Under what it shows: the inspector for more, and Put Back in the Trash.
    y += 16;
    button_at(&r_info, x + 14, y, "Get Info", 3, 0);
    if (trashed)
        button_at(&r_putback, r_info.x + r_info.w + 6, y, "Put Back", 5, 0);
    ik_unclip(cv);
}

// The newest column glides in from the direction of travel (Icyus's
// continuity): set when a folder opens, read as it is drawn.
static ik_anim col_reveal;

static void
draw_columns(void)
{
    int y0 = rows_y(), h = content_h();
    static int last_ncol;
    if (ncol > last_ncol) {
        ik_anim_set(&col_reveal, 1);
        ik_anim_to(&col_reveal, 0, IK_DURATION_TRAVEL, IK_EASE_ENTRANCE);
    }
    last_ncol = ncol;
    double reveal = ik_anim_value(&col_reveal);
    for (int ci = 0; ci < ncol; ci++) {
        struct column *c = &col[ci];
        int x = ci * COL_W - hscroll + (ci == ncol - 1 ? (int)(reveal * 18) : 0);
        if (x + COL_W <= 0 || x >= cv->w)
            continue;
        draw_header(x, COL_W, column_name(ci), ci == active);
        c->scroll = scroll_clamp(c->scroll, column_height(c), h);
        ik_clip(cv, x, y0, COL_W, h);
        ik_fill(cv, x, y0, COL_W, h, IK_SURFACE);
        if (c->n == 0) {
            const char *t = "Empty";
            int tw = ik_text_w(IK_FONT_LABEL, t);
            ik_text(cv, IK_FONT_LABEL, x + (COL_W - tw) / 2, y0 + 40, t, IK_TEXT_3);
        }
        int first = c->scroll > 6 ? (c->scroll - 6) / ROW_H : 0;
        for (int i = first; i < c->n; i++) {
            int y = y0 + 6 + i * ROW_H - c->scroll;
            if (y >= y0 + h)
                break;
            struct entry *e = &c->e[i];
            int target = dragging && opens_as_folder(e) && !e->marked && drag_x >= x && drag_x < x + COL_W &&
                         drag_y >= y && drag_y < y + ROW_H;
            if (e->marked)
                ik_selection(cv, x + 5, y, COL_W - SCROLL_W - 6, ROW_H - 2, 6, ci == active);
            if (target)
                ik_rrect(cv, x + 5, y, COL_W - SCROLL_W - 6, ROW_H - 2, IK_RADIUS_MD, IK_ACCENT, IK_ACCENT, 90);
            ik_image *im = ik_image_load(e->icon, SMALL);
            if (im)
                ik_image_draw(cv, im, x + 12 + (SMALL - im->w) / 2, y + (ROW_H - 2 - im->h) / 2,
                              e->name[0] == '.' ? 140 : 255);
            ik_rgb ink = e->marked && ci == active ? IK_TEXT : e->name[0] == '.' ? IK_TEXT_3 : IK_TEXT;
            if (editing == i && edit_col == ci) {
                draw_edit(x + 34, y - 1, COL_W - SCROLL_W - 37, ROW_H);
            } else {
                char lab[NAME_MAX + 8];
                ik_fit(IK_FONT_LABEL, e->label,
                       COL_W - SCROLL_W - 36 - (opens_as_folder(e) ? 21 : 5), lab, sizeof lab);
                ik_text(cv, IK_FONT_LABEL, x + 36, y + 16, lab, ink);
            }
            if (opens_as_folder(e))
                ik_chevron(cv, x + COL_W - 22, y + 7, e->marked && ci == active ? IK_ACCENT_TEXT : IK_TEXT_3);
        }
        // Highlight the column background when it is a drop target.
        if (dragging && drag_x >= x && drag_x < x + COL_W && drag_y >= y0 &&
            drag_y < y0 + h && drag_y >= y0 + 6 + c->n * ROW_H - c->scroll && ci != drag_col)
            ik_rrect(cv, x + 2, y0 + 2, COL_W - SCROLL_W - 2, h - 4, IK_RADIUS_MD, IK_ACCENT, IK_ACCENT, 40);
        ik_scrollbar(cv, x + COL_W - SCROLL_W + 2, y0, h, 1, column_height(c), h, c->scroll);
        ik_unclip(cv);
        ik_separator(cv, x + COL_W - 2, TOP, HEADER_H + h, 1);
    }
    int px = ncol * COL_W - hscroll;
    if (total_w() > ncol * COL_W)
        draw_preview(px);
    ik_fill(cv, 0, rows_end(), cv->w, SCROLL_W, IK_WELL_BOTTOM);
    ik_fill(cv, 0, rows_end(), cv->w, 1, IK_EDGE);
    ik_scrollbar(cv, 0, rows_end() + 3, cv->w, 0, total_w(), cv->w, hscroll);
}

static void
draw_icons(void)
{
    struct column *c = last();
    int y0 = rows_y(), h = content_h();
    iscroll = scroll_clamp(iscroll, icons_height(), h);
    ik_clip(cv, 0, y0, cv->w - SCROLL_W, h);
    int nc = cols(), x0 = icons_left();
    if (c->n == 0) {
        const char *t = "This folder is empty.";
        int tw = ik_text_w(IK_FONT_LABEL, t);
        ik_text(cv, IK_FONT_LABEL, (cv->w - tw) / 2, y0 + 60, t, IK_TEXT_3);
    }
    int first = iscroll > PAD ? (iscroll - PAD) / CELL_H * nc : 0;
    for (int i = first; i < c->n; i++) {
        int cx = x0 + (i % nc) * CELL_W, cy = y0 + PAD + (i / nc) * CELL_H - iscroll;
        if (cy >= y0 + h)
            break;
        struct entry *e = &c->e[i];
        char lab[NAME_MAX + 8];
        ik_fit(IK_FONT_LABEL, e->label, CELL_W - 12, lab, sizeof lab);
        int lw = ik_text_w(IK_FONT_LABEL, lab);
        int target = dragging && opens_as_folder(e) && !e->marked && drag_x >= cx && drag_x < cx + CELL_W &&
                     drag_y >= cy && drag_y < cy + CELL_H;
        if (e->marked || target)
            ik_rrect(cv, cx + (CELL_W - ICON) / 2 - 8, cy - 4, ICON + 16, ICON + 10, IK_RADIUS_LG,
                     target ? IK_ACCENT : 0xFFFFFFu, target ? IK_ACCENT : 0xFFFFFFu, target ? 90 : 28);
        if (e->marked)
            ik_selection(cv, cx + (CELL_W - lw) / 2 - 7, cy + ICON + 10, lw + 14, 20, 10, 1);
        ik_image *im = ik_image_load(e->icon, ICON);
        if (im)
            ik_image_draw(cv, im, cx + (CELL_W - im->w) / 2, cy + (ICON - im->h),
                          e->name[0] == '.' ? 140 : 255);
        if (editing == i && edit_col == ncol - 1)
            draw_edit(cx + 4, cy + ICON + 8, CELL_W - 8, 24);
        else
            ik_text(cv, IK_FONT_LABEL, cx + (CELL_W - lw) / 2, cy + ICON + 24, lab,
                    e->marked ? IK_ACCENT_TEXT : IK_TEXT);
    }
    ik_unclip(cv);
    ik_scrollbar(cv, cv->w - SCROLL_W + 3, y0, h, 1, icons_height(), h, iscroll);
}

static int
in_rect(struct rect *r, int x, int y)
{
    return r->w && x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h;
}

static void
button_at(struct rect *r, int x, int y, const char *label, int id, int disabled)
{
    r->x = x;
    r->y = y;
    r->h = 28;
    r->w = ik_text_w(IK_FONT_LABEL, label) + BUTTON_PAD;
    ik_control_press(&btn_ctl[id], pressed_btn == id);
    ik_control_key(cv, &btn_ctl[id], r->x, r->y, r->w, r->h, label, disabled, 0);
}

static void
button(struct rect *r, int x, const char *label, int id, int disabled)
{
    button_at(r, x, 10, label, id, disabled);
}

// A key with an icon before its label: the key drawn blank, the two on it.
#define BTN_ICON 18
static int
icon_button_w(const char *label)
{
    return BTN_ICON + 6 + ik_text_w(IK_FONT_LABEL, label) + BUTTON_PAD;
}

static void
icon_button(struct rect *r, int x, const char *label, const char *icon, int id)
{
    r->x = x;
    r->y = 10;
    r->h = 28;
    r->w = icon_button_w(label);
    ik_control_press(&btn_ctl[id], pressed_btn == id);
    ik_control_key(cv, &btn_ctl[id], r->x, r->y, r->w, r->h, "", 0, 0);
    int sunk = pressed_btn == id;
    ik_image *im = ik_image_load(icon, BTN_ICON);
    int ix = r->x + BUTTON_PAD / 2;
    if (im)
        ik_image_draw(cv, im, ix, r->y + (r->h - im->h) / 2 + sunk, 255);
    ik_text(cv, IK_FONT_LABEL, ix + BTN_ICON + 6, r->y + r->h / 2 + 5 + sunk, label, IK_TEXT);
}

static const char *
column_name(int i)
{
    if (in_trash(col[i].path))
        return "Trash";
    return i ? base_name(col[i].path) : ROOT_LABEL;
}

// The path has its own row so the current folder stays readable as the window narrows.
static void
draw_crumbs(void)
{
    int x = 72, y = BAR_H + 6, w = cv->w - x - 12, h = 30;
    ik_fill(cv, 0, BAR_H, cv->w, PATH_H, IK_BODY);
    ik_text(cv, IK_FONT_SMALL, 16, y + 19, "Location", IK_TEXT_3);
    r_location = (struct rect){ x, y, w, h };
    if (loc_editing) {
        // A field being typed in: Icyus's focused input -- the well with the
        // accent's ring round it.
        memset(crumb, 0, sizeof crumb);
        r_ancestors = (struct rect){ 0 };
        ik_focus_ring(cv, x, y, w, h, IK_RADIUS_MD);
        draw_edit(x, y, w, h);
        return;
    }
    ik_well(cv, x, y, w, h);
    memset(crumb, 0, sizeof crumb);
    r_ancestors = (struct rect){ 0 };
    crumb_start = ncol - 1;
    int room = w - 16;
    int right = x + w - 8;
    int widths[MAXCOL];
    for (int i = ncol - 1; i >= 0; i--) {
        int full = ik_text_w(IK_FONT_LABEL, column_name(i)) + 14;
        widths[i] = i == ncol - 1 ? full : full > 132 ? 132 : full;
    }
    int reserve = ncol > 1 ? 37 : 0;
    if (widths[ncol - 1] > room - reserve)
        widths[ncol - 1] = room - reserve;
    int used = widths[ncol - 1];
    for (int i = ncol - 2; i >= 0; i--) {
        if (used + widths[i] + 13 + (i ? reserve : 0) > room)
            break;
        used += widths[i] + 13;
        crumb_start = i;
    }
    if (w < 60)
        return;
    int cx = x + 8;
    if (crumb_start) {
        r_ancestors = (struct rect){ cx, y + 3, 26, h - 6 };
        ik_key(cv, cx, y + 3, 26, h - 6, IK_RAISED);
        ik_text(cv, IK_FONT_LABEL, cx + 8, y + 17, "...", IK_TEXT);
        ik_chevron(cv, cx + 29, y + 11, IK_TEXT_3);
        cx += reserve;
    }
    for (int i = crumb_start; i < ncol; i++) {
        int bw = widths[i];
        if (cx + bw > right)
            bw = right - cx;
        if (bw < 14)
            break;
        char label[NAME_MAX + 8];
        ik_fit(IK_FONT_LABEL, column_name(i), bw - 14, label, sizeof label);
        crumb[i] = (struct rect){ cx, y + 3, bw, h - 6 };
        int target = dragging && in_rect(&crumb[i], drag_x, drag_y);
        if (i == ncol - 1 || target)
            ik_rrect(cv, cx, y + 3, bw, h - 6, IK_RADIUS_MD,
                     IK_ACCENT, IK_ACCENT, target ? 110 : 34);
        ik_text(cv, IK_FONT_LABEL, cx + 7, y + 19, label,
                i == ncol - 1 ? IK_ACCENT_TEXT : IK_TEXT_2);
        cx += bw;
        if (i + 1 < ncol) {
            ik_chevron(cv, cx + 3, y + 11, IK_TEXT_3);
            cx += 13;
        }
    }
}

static void
ancestors_menu(int x, int y)
{
    struct mitem items[MAXCOL];
    for (int i = 0; i < crumb_start; i++)
        items[i] = (struct mitem){ column_name(i), 0, i + 1, 1 };
    int choice = menu_run(items, crumb_start, x, y);
    if (choice > 0) {
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s", col[choice - 1].path);
        go(path, 1);
    }
}

static long
ms_since(struct timeval *t0)
{
    struct timeval t;
    gettimeofday(&t, 0);
    return (t.tv_sec - t0->tv_sec) * 1000 + (t.tv_usec - t0->tv_usec) / 1000;
}

// --- the shelf ------------------------------------------------------------------------------
// NeXT's: the places and things kept at hand, across the top of every window.
// Drop something on it to keep it there; drop onto a folder on it to move into
// that folder. Kept in ~/Library/Preferences/org.schos.Files.plist, as a
// property list a person can read, under the key Shelf.

static char shelf[MAXSHELF][PATH_MAX];
static int nshelf;

// Places: the XDG user directories (~/.config/user-dirs.dirs, as
// /etc/profile.d/xdg.sh and xdg-user-dirs make it), ahead of what a person
// keeps -- Home, Desktop, Documents, Downloads, Pictures, Music, Videos, the
// ones that exist. Not removable; moving one is done in user-dirs.dirs.
#define MAXPLACE 24
static char places[MAXPLACE][PATH_MAX];
static int nplaces;
static struct rect shelf_r[MAXSHELF + MAXPLACE];
static ik_anim shelf_lift[MAXSHELF + MAXPLACE];
static int shelf_over = -1;

static void
places_load(void)
{
    static const char *const keys[] = { "DESKTOP", "DOCUMENTS", "DOWNLOAD", "PICTURES", "MUSIC", "VIDEOS" };
    char dirs[MAXPLACE][PATH_MAX] = { { 0 } };
    const char *home = home_dir();
    char conf[PATH_MAX];
    const char *ch = getenv("XDG_CONFIG_HOME");
    if (ch && *ch)
        snprintf(conf, sizeof conf, "%s/user-dirs.dirs", ch);
    else
        snprintf(conf, sizeof conf, "%s/.config/user-dirs.dirs", strcmp(home, "/") ? home : "");
    FILE *f = fopen(conf, "r");
    char line[PATH_MAX + 64];
    while (f && fgets(line, sizeof line, f)) {
        for (int k = 0; k < 6; k++) {
            char key[32];
            snprintf(key, sizeof key, "XDG_%s_DIR=\"", keys[k]);
            if (strncmp(line, key, strlen(key)))
                continue;
            char *v = line + strlen(key), *q = strchr(v, '"');
            if (q) *q = 0;
            if (strncmp(v, "$HOME", 5) == 0)
                snprintf(dirs[k], PATH_MAX, "%s%s", strcmp(home, "/") ? home : "", v + 5);
            else
                snprintf(dirs[k], PATH_MAX, "%s", v);
        }
    }
    if (f)
        fclose(f);
    nplaces = 0;
    snprintf(places[nplaces++], PATH_MAX, "%s", home);
    for (int k = 0; k < 6; k++) {
        struct stat st;
        if (dirs[k][0] && strcmp(dirs[k], home) && stat(dirs[k], &st) == 0 && S_ISDIR(st.st_mode))
            snprintf(places[nplaces++], PATH_MAX, "%s", dirs[k]);
    }
    // The disks plugged in (the automounter puts them in /Volumes), then the Trash.
    DIR *d = opendir("/Volumes");
    struct dirent *de;
    while (d && (de = readdir(d)) && nplaces < MAXPLACE - 1) {
        char p[PATH_MAX];
        if (de->d_name[0] == '.')
            continue;
        join("/Volumes", de->d_name, p, sizeof p);
        if (is_volume(p))
            snprintf(places[nplaces++], PATH_MAX, "%s", p);
    }
    if (d)
        closedir(d);
    trash_dir(places[nplaces++], PATH_MAX);
}

// The shelf as it is shown: places, then what is kept.
static int
slots_total(void)
{
    return nplaces + nshelf;
}

static const char *
slot_path(int k)
{
    return k < nplaces ? places[k] : shelf[k - nplaces];
}

static void
shelf_file(char *out, size_t cap)
{
    snprintf(out, cap, "%s/Library/Preferences/org.schos.Files.plist",
             strcmp(home_dir(), "/") ? home_dir() : "");
}

static void
xml_unescape(char *s)
{
    static const char *const from[] = { "&amp;", "&lt;", "&gt;", "&quot;", "&apos;" };
    static const char to[] = { '&', '<', '>', '"', '\'' };
    char *w = s;
    for (char *r = s; *r; ) {
        int hit = 0;
        for (int k = 0; k < 5 && !hit; k++)
            if (strncmp(r, from[k], strlen(from[k])) == 0) {
                *w++ = to[k];
                r += strlen(from[k]);
                hit = 1;
            }
        if (!hit)
            *w++ = *r++;
    }
    *w = 0;
}

static void
shelf_load(void)
{
    char p[PATH_MAX];
    shelf_file(p, sizeof p);
    nshelf = 0;
    FILE *f = fopen(p, "r");
    if (!f) {
        // Nothing kept yet: the applications. Home and the XDG folders
        // are the places ahead of it.
        snprintf(shelf[nshelf++], PATH_MAX, "/Applications");
        return;
    }
    static char xml[65536];
    size_t n = fread(xml, 1, sizeof xml - 1, f);
    fclose(f);
    xml[n] = 0;
    char *k = strstr(xml, "<key>Shelf</key>");
    char *end = k ? strstr(k, "</array>") : 0;
    for (char *t = k ? strstr(k, "<string>") : 0; t && (!end || t < end) && nshelf < MAXSHELF;
         t = strstr(t + 1, "<string>")) {
        char *e = strstr(t, "</string>");
        if (!e)
            break;
        snprintf(shelf[nshelf], PATH_MAX, "%.*s", (int)(e - t - 8), t + 8);
        xml_unescape(shelf[nshelf++]);
    }
}

static void
shelf_save(void)
{
    char p[PATH_MAX], dir[PATH_MAX];
    shelf_file(p, sizeof p);
    // ~/Library and its Preferences are made when first needed, like every
    // folder in Library.
    parent_of(p, dir, sizeof dir);
    char lib[PATH_MAX];
    parent_of(dir, lib, sizeof lib);
    mkdir(lib, 0755);
    mkdir(dir, 0755);
    char tmp[PATH_MAX + 8];
    snprintf(tmp, sizeof tmp, "%s.new", p);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        say(1, "Could not keep the shelf: %s.", strerror(errno));
        return;
    }
    fprintf(f, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
               "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
               "<plist version=\"1.0\">\n<dict>\n\t<key>Shelf</key>\n\t<array>\n");
    for (int i = 0; i < nshelf; i++) {
        fputs("\t\t<string>", f);
        for (const char *c = shelf[i]; *c; c++) {
            if (*c == '&') fputs("&amp;", f);
            else if (*c == '<') fputs("&lt;", f);
            else if (*c == '>') fputs("&gt;", f);
            else fputc(*c, f);
        }
        fputs("</string>\n", f);
    }
    fputs("\t</array>\n</dict>\n</plist>\n", f);
    if (fclose(f) == 0)
        rename(tmp, p);                  // all of it or none of it
}

static int
shelf_add(const char *path)
{
    for (int i = 0; i < nshelf; i++)
        if (strcmp(shelf[i], path) == 0)
            return 0;
    if (nshelf == MAXSHELF) {
        say(1, "The shelf is full.");
        return 0;
    }
    snprintf(shelf[nshelf++], PATH_MAX, "%s", path);
    return 1;
}

static void
shelf_remove(int i)
{
    if (i < 0 || i >= nshelf)
        return;
    memmove(shelf[i], shelf[i + 1], sizeof shelf[0] * (size_t)(nshelf - i - 1));
    nshelf--;
    shelf_save();
}

// What a path on the shelf is, as an entry: its icon, its label, a folder or not.
static int
shelf_entry(int i, struct entry *e)
{
    memset(e, 0, sizeof *e);
    struct stat st;
    int ok = stat(slot_path(i), &st) == 0;
    snprintf(e->name, sizeof e->name, "%s", strcmp(slot_path(i), "/") ? base_name(slot_path(i)) : ROOT_LABEL);
    snprintf(e->label, sizeof e->label, "%s", e->name);
    if (strcmp(slot_path(i), home_dir()) == 0)
        snprintf(e->label, sizeof e->label, "Home");
    if (in_trash(slot_path(i)))
        snprintf(e->label, sizeof e->label, "Trash");
    if (ok) {
        e->dir = S_ISDIR(st.st_mode);
        e->mode = st.st_mode;
        e->bundle = e->dir && is_bundle(slot_path(i));
        if (e->bundle) {
            char dn[256];
            if (schos_bundle_info_at(slot_path(i), "CFBundleDisplayName", dn, sizeof dn) == 0 ||
                schos_bundle_info_at(slot_path(i), "CFBundleName", dn, sizeof dn) == 0)
                snprintf(e->label, sizeof e->label, "%s", dn);
        }
    }
    entry_icon(e, slot_path(i));
    return ok;
}

static int shelf_first;
static struct rect r_shelf_prev, r_shelf_next;

#define SHELF_X 16                    // the shelf's tiles start here

static int
shelf_slots(void)
{
    int slots = (cv->w - SHELF_X - 76) / SHELF_W;
    return slots > 0 ? slots : 1;
}

static int
shelf_hit(int x, int y)
{
    if (x < 0 || x >= cv->w || y < SHELF_Y || y >= TOP ||
        in_rect(&r_shelf_prev, x, y) || in_rect(&r_shelf_next, x, y))
        return -2;
    for (int i = 0; i < slots_total(); i++)
        if (in_rect(&shelf_r[i], x, y))
            return i;
    return -1;
}

// Where the browser is now, so its place on the shelf can be lit.
static const char *
current_path(void)
{
    return ncol > 0 ? col[ncol - 1].path : 0;
}

// Icyus's navigation strip: tiles flush with the bar until the pointer is
// over one -- then it rises into a key -- and the one for where the window is
// lit in the accent, with a lit top edge. Places first, a divider, then what
// is kept.
static void
draw_shelf(void)
{
    ik_fill(cv, 0, SHELF_Y, cv->w, SHELF_H, IK_SURFACE);
    ik_fill(cv, 0, SHELF_Y, cv->w, 1, IK_BORDER_SUBTLE);
    ik_fill(cv, 0, TOP - 1, cv->w, 1, IK_BORDER_SUBTLE);

    int total = slots_total(), slots = shelf_slots();
    shelf_first = scroll_clamp(shelf_first, total, slots);
    int end = shelf_first + slots < total ? shelf_first + slots : total;
    memset(shelf_r, 0, sizeof shelf_r);
    r_shelf_prev = r_shelf_next = (struct rect){ 0 };
    if (total > slots) {
        r_shelf_prev = (struct rect){ cv->w - 64, SHELF_Y + 19, 24, 26 };
        r_shelf_next = (struct rect){ cv->w - 36, SHELF_Y + 19, 24, 26 };
    }
    int x = SHELF_X;
    for (int i = shelf_first; i < end; i++) {
        if (i == nplaces && i != shelf_first) {
            ik_fill(cv, x + 4, SHELF_Y + 12, 1, SHELF_H - 24, IK_BORDER);
            x += 10;
        }
        shelf_r[i] = (struct rect){ x, SHELF_Y + 5, SHELF_W - 6, SHELF_H - 10 };
        x += SHELF_W;
    }
    int over = dragging ? shelf_hit(drag_x, drag_y) : -2;
    const char *here = current_path();
    for (int i = shelf_first; i < end; i++) {
        struct rect r = shelf_r[i];
        struct entry e;
        int there = shelf_entry(i, &e);
        int lift = (int)(ik_anim_value(&shelf_lift[i]) * 1000);
        int lit = here && strcmp(slot_path(i), here) == 0;
        if (over == i && opens_as_folder(&e)) {
            ik_rrect(cv, r.x, r.y, r.w, r.h, IK_RADIUS_MD, IK_ACCENT, IK_ACCENT, 110);
        } else if (lit) {
            ik_rrect(cv, r.x, r.y, r.w, r.h, IK_RADIUS_MD, IK_ACCENT_SUBTLE, IK_ACCENT_SUBTLE, 255);
            ik_fill(cv, r.x + 1, r.y, r.w - 2, 1, IK_ACCENT);
            for (int g = 1; g <= 5; g++)
                ik_fill(cv, r.x + 1, r.y + g, r.w - 2, 1,
                        ik_mix(IK_ACCENT_SUBTLE, IK_ACCENT, 24 / g, 100));
        } else if (lift > 0) {
            // Rising out of the strip: the key's face, fading in with a lift.
            int dy = lift > 500 ? -1 : 0;
            ik_elevation(cv, r.x, r.y + dy, r.w, r.h, IK_RADIUS_MD, lift > 600 ? 2 : 1);
            ik_rrect(cv, r.x, r.y + dy, r.w, r.h, IK_RADIUS_MD, IK_BORDER, IK_BORDER, lift * 255 / 1000);
            ik_rrect(cv, r.x + 1, r.y + 1 + dy, r.w - 2, r.h - 2, IK_RADIUS_SM,
                     ik_mix(IK_HOVER, 0xFFFFFFu, 5, 100), IK_ELEVATED, lift * 255 / 1000);
        }
        ik_image *im = ik_image_load(e.icon, 30);
        if (im)
            ik_image_draw(cv, im, r.x + (r.w - im->w) / 2, r.y + 4, there ? 255 : 90);
        char lab[NAME_MAX + 8];
        ik_fit(IK_FONT_SMALL, e.label, r.w - 8, lab, sizeof lab);
        int lw = ik_text_w(IK_FONT_SMALL, lab);
        ik_text(cv, IK_FONT_SMALL, r.x + (r.w - lw) / 2, r.y + 46, lab,
                !there ? IK_TEXT_3 : lit ? IK_ACCENT_TEXT : IK_TEXT_2);
    }
    if (over == -1)
        ik_rrect(cv, SHELF_X - 4, SHELF_Y + 3, cv->w - SHELF_X - 72, SHELF_H - 6, IK_RADIUS_MD,
                 IK_ACCENT, IK_ACCENT, 40);
    if (total > slots) {
        struct rect l = r_shelf_prev, r = r_shelf_next;
        ik_key(cv, l.x, l.y, l.w, l.h, shelf_first ? IK_RAISED : IK_DISABLED);
        ik_key(cv, r.x, r.y, r.w, r.h, end < total ? IK_RAISED : IK_DISABLED);
        // "<": the chevron, mirrored.
        for (int k = 0; k < 4; k++) {
            ik_fill(cv, l.x + 13 - k, l.y + 9 + k, 2, 1, shelf_first ? IK_TEXT : IK_TEXT_3);
            ik_fill(cv, l.x + 13 - k, l.y + 16 - k, 2, 1, shelf_first ? IK_TEXT : IK_TEXT_3);
        }
        ik_chevron(cv, r.x + 8, r.y + 9, end < total ? IK_TEXT : IK_TEXT_3);
    }
    if (nshelf == 0 && x < cv->w - 200) {
        char hint[128];
        ik_fit(IK_FONT_SMALL, "Drag folders and files here to keep them at hand.", cv->w - x - 90, hint, sizeof hint);
        ik_text(cv, IK_FONT_SMALL, x + 14, SHELF_Y + 36, hint, IK_TEXT_3);
    }
}

static void
draw(void)
{
    struct timeval t0;
    gettimeofday(&t0, 0);
    ik_frame_begin();
    ik_fill(cv, 0, 0, cv->w, cv->h, IK_BODY);
    r_info = r_putback = (struct rect){ 0 };   // drawn again with the preview, if it is
    if (view_icons)
        draw_icons();
    else
        draw_columns();

    // The view just changed: the old one slides away in the direction of
    // travel and fades, over the new one (Icyus's continuity).
    double fade = ik_anim_value(&view_fade);
    if (fade > 0.001 && view_snap && view_snap_w == cv->w) {
        int a = (int)(fade * 255), off = (int)((1 - fade) * 28) * view_dir;
        for (int y = 0; y < view_snap_h && view_snap_y + y < cv->h; y++) {
            uint32_t *dst = cv->px + (size_t)(view_snap_y + y) * cv->w;
            const uint32_t *src = view_snap + (size_t)y * view_snap_w;
            for (int x = 0; x < cv->w; x++) {
                int sx = x + off;
                if (sx < 0 || sx >= view_snap_w)
                    continue;
                dst[x] = ik_mix(dst[x], src[sx], a, 255);
            }
        }
    } else if (view_snap && fade <= 0.001) {
        free(view_snap);
        view_snap = 0;
    }
    band_draw();

    draw_shelf();
    draw_crumbs();
    ik_toolbar(cv, 0, 0, cv->w, BAR_H);
    int bx = 12;
    button(&r_back, bx, "Back", 0, nhistory == 0);
    bx += r_back.w + 6;
    button(&r_up, bx, "Up", 1, ncol <= 1);
    bx += r_up.w + 6;
    button(&r_home, bx, "Home", 2, 0);
    bx += r_home.w + 12;
    static const char *const views[] = { "Columns", "Icons" };
    ik_segments_moving(cv, bx, 10, 28, views, 2, view_icons, &seg_marker, seg_x);
    // The Trash, at the right as a Dock keeps it: full or empty at a glance,
    // and in it, the one thing to do there.
    const char *tl = in_trash(col[active].path) ? "Empty Trash" : "Trash";
    char ticon[PATH_MAX + 32];
    snprintf(ticon, sizeof ticon, "%s/%s", res_dir, trash_items ? "trash-full.png" : "trash.png");
    icon_button(&r_trash, cv->w - 12 - icon_button_w(tl), tl, ticon, 4);

    ik_statusbar(cv, 0, cv->h - STATUS_H, cv->w, STATUS_H);
    char st[512], shown[512];
    struct timeval tv;
    gettimeofday(&tv, 0);
    if (message[0] && tv.tv_sec - message_at.tv_sec < 5) {
        ik_fit(IK_FONT_SMALL, message, cv->w - 28, shown, sizeof shown);
        ik_text(cv, IK_FONT_SMALL, 14, cv->h - 8, shown, message_bad ? IK_DANGER : IK_ACCENT_TEXT);
    } else {
        message[0] = 0;
        struct column *c = &col[active];
        int m = nmarked(c);
        int n = snprintf(st, sizeof st, c->n == 1 ? "1 item" : "%d items", c->n);
        if (m)
            n += snprintf(st + n, sizeof st - n, ", %d selected", m);
        struct statvfs vf;
        if (statvfs(c->path, &vf) == 0) {
            char fr[32];
            human((off_t)vf.f_bavail * (off_t)vf.f_frsize, fr, sizeof fr);
            n += snprintf(st + n, sizeof st - n, ", %s available", fr);
        }
        if (show_hidden)
            snprintf(st + n, sizeof st - n, ", hidden files shown");
        ik_fit(IK_FONT_SMALL, st, cv->w - 28, shown, sizeof shown);
        ik_text(cv, IK_FONT_SMALL, 14, cv->h - 8, shown, IK_TEXT_2);
    }

    // What is being dragged, under the pointer.
    if (dragging && drag_col >= 0 && drag_x >= 0 && drag_y >= 0 && drag_x < cv->w && drag_y < cv->h) {
        struct column *c = &col[drag_col];
        int n = nmarked(c);
        struct entry *e = c->cursor >= 0 && c->cursor < c->n ? &c->e[c->cursor] : 0;
        if (e) {
            ik_image *im = ik_image_load(e->icon, ICON);
            ik_image_draw(cv, im, drag_x - ICON / 2, drag_y - ICON / 2, 170);
        }
        if (n > 1) {
            char b[16];
            snprintf(b, sizeof b, "%d", n);
            int bw = ik_text_w(IK_FONT_SMALL, b) + 12;
            ik_rrect(cv, drag_x + 12, drag_y - 26, bw, 18, IK_RADIUS_LG, IK_ACCENT, IK_ACCENT, 255);
            ik_text(cv, IK_FONT_SMALL, drag_x + 18, drag_y - 13, b, IK_ON_ACCENT);
        }
    }
    long drawn = debug ? ms_since(&t0) : 0;
    ik_window_present(W);
    if (debug) {
        XSync(dpy, False);
        fprintf(stderr, "draw %ld ms, shown %ld ms\n", drawn, ms_since(&t0));
    }
}

// --- pointer ------------------------------------------------------------------------------------

static struct {
    int *offset;
    int vertical, origin, length, total, grab;
} scroll_drag;

static void
scrollbar_move(int position)
{
    int start;
    int length = scroll_drag.length;
    int thumb = ik_scrollbar_thumb(length, scroll_drag.total, length, *scroll_drag.offset, &start);
    int travel = length - thumb;
    if (travel <= 0)
        return;
    int where = position - scroll_drag.origin - scroll_drag.grab;
    if (where < 0) where = 0;
    if (where > travel) where = travel;
    *scroll_drag.offset = (int)((int64_t)where * (scroll_drag.total - length) / travel);
}

static void
scrollbar_grab(int *offset, int vertical, int start, int length, int total, int position)
{
    int thumb_start;
    int thumb = ik_scrollbar_thumb(length, total, length, *offset, &thumb_start);
    if (!thumb)
        return;
    int relative = position - start - thumb_start;
    if (relative < 0 || relative >= thumb) {
        *offset = scroll_clamp(*offset + (relative < 0 ? -length : length), total, length);
        return;
    }
    scroll_drag.offset = offset;
    scroll_drag.vertical = vertical;
    scroll_drag.origin = start;
    scroll_drag.length = length;
    scroll_drag.total = total;
    scroll_drag.grab = relative;
}

static int
scrollbar_press(int x, int y)
{
    if (!view_icons && y >= rows_end() && y < cv->h - STATUS_H) {
        scrollbar_grab(&hscroll, 0, 0, cv->w, total_w(), x);
        return 1;
    }
    if (y < rows_y() || y >= rows_end())
        return 0;
    if (view_icons && x >= cv->w - SCROLL_W) {
        scrollbar_grab(&iscroll, 1, rows_y(), content_h(), icons_height(), y);
        return 1;
    }
    if (!view_icons) {
        int pos = x + hscroll, ci = pos / COL_W;
        if (ci < ncol && pos % COL_W >= COL_W - SCROLL_W) {
            scrollbar_grab(&col[ci].scroll, 1, rows_y(), content_h(), column_height(&col[ci]), y);
            return 1;
        }
    }
    return 0;
}

// What is under x, y: the column and the row (-1 for its background), or the
// preview (column ncol). Returns 0 outside the content.
static int
hit(int x, int y, int *ci, int *ri)
{
    if (x < 0 || x >= cv->w || y < rows_y() || y >= rows_end())
        return 0;
    if (view_icons) {
        struct column *c = last();
        if (x >= cv->w - SCROLL_W)
            return 0;
        int nc = cols(), x0 = icons_left();
        *ci = ncol - 1;
        *ri = -1;
        int colx = (x - x0) / CELL_W, rowy = (y - TOP - PAD + iscroll) / CELL_H;
        if (x >= x0 && colx < nc && y - TOP - PAD + iscroll >= 0) {
            int i = rowy * nc + colx;
            if (i < c->n)
                *ri = i;
        }
        return 1;
    }
    int cx = x + hscroll;
    *ci = cx / COL_W;
    if (*ci >= ncol) {
        *ci = ncol;
        *ri = -1;
        return 1;
    }
    if (cx % COL_W >= COL_W - SCROLL_W)
        return 0;
    struct column *c = &col[*ci];
    int yy = y - rows_y() - 6 + c->scroll;
    int r = yy / ROW_H;
    *ri = yy >= 0 && r < c->n ? r : -1;
    return 1;
}

// Where a drop at x, y goes: a folder (into `dest`), the shelf (1, to keep
// what is dropped), or nowhere (0). A column's own background is a target only
// for what came from elsewhere.
static int
drop_target(int x, int y, char *dest, size_t cap)
{
    dest[0] = 0;
    int si = shelf_hit(x, y);
    if (si >= 0) {
        struct entry e;
        if (shelf_entry(si, &e) && opens_as_folder(&e)) {
            snprintf(dest, cap, "%s", slot_path(si));
            return 2;
        }
        return 1;
    }
    if (si == -1)
        return 1;
    for (int i = crumb_start; i < ncol; i++)
        if (in_rect(&crumb[i], x, y)) {
            snprintf(dest, cap, "%s", col[i].path);
            return 2;
        }
    int ci, ri;
    if (hit(x, y, &ci, &ri) && ci < ncol) {
        struct column *c = &col[ci];
        if (ri >= 0 && opens_as_folder(&c->e[ri]) && !(drag_col == ci && c->e[ri].marked))
            entry_path(c, &c->e[ri], dest, cap);
        else if (ri < 0 && ci != drag_col)
            snprintf(dest, cap, "%s", c->path);
    }
    return dest[0] ? 2 : 0;
}

// v dropped at x, y: kept on the shelf, or moved (copied with `copy`, or when
// the target is on another disk) into the folder there. How many were.
static int
drop_paths(int x, int y, char **v, int n, int copy)
{
    char dest[PATH_MAX];
    int kind = drop_target(x, y, dest, sizeof dest);
    if (debug)
        fprintf(stderr, "drop of %d at %d,%d: %s %s\n", n, x, y,
                kind == 1 ? "shelf" : kind == 2 ? "into" : "nowhere", dest);
    if (kind == 1) {
        int added = 0;
        for (int i = 0; i < n; i++)
            added += shelf_add(v[i]);
        if (added) {
            shelf_save();
            say(0, added == 1 ? "Kept on the shelf." : "Kept %d items on the shelf.", added);
        }
        return added;
    }
    if (kind != 2)
        return 0;
    if (in_trash(dest)) {
        int moved = 0;
        for (int i = 0; i < n; i++)
            if (!in_trash_item(v[i]) && trash_one(v[i], 0) == 0)
                moved++;
        if (moved)
            say(0, moved == 1 ? "Moved 1 item to the Trash." : "Moved %d items to the Trash.", moved);
        reload();
        return moved;
    }
    int done = 0, copied = 0;
    for (int i = 0; i < n; i++) {
        int c = copy || !same_disk(v[i], dest);
        if (transfer(v[i], dest, c, 0, 0) == 0) {
            done++;
            copied += c;
            if (!c)
                trash_forget(v[i]);      // dragged out of the Trash: its note goes too
        }
    }
    if (done)
        say(0, "%s %d item%s to %s.", copied == done ? "Copied" : "Moved", done, done == 1 ? "" : "s",
            strcmp(dest, "/") ? base_name(dest) : ROOT_LABEL);
    reload();
    return done;
}

static void
drop(int x, int y, int copy)
{
    char **v;
    int n = selected_paths(drag_col, &v);
    drop_paths(x, y, v, n, copy);
    free_paths(v, n);
}

// --- XDND: dragging between windows ------------------------------------------------------------
// freedesktop's drag-and-drop protocol, version 5, both ways: Files accepts
// file:// URIs dropped from any window, and a drag that leaves its window is
// offered to whatever window is under the pointer -- another Files, a terminal,
// anything that takes text/uri-list.

static Atom A_XDNDAWARE, A_XDNDENTER, A_XDNDPOSITION, A_XDNDSTATUS, A_XDNDLEAVE,
            A_XDNDDROP, A_XDNDFINISHED, A_XDNDCOPY, A_XDNDMOVE;
static Window xdnd_from;                // a drag coming in: its source
static Atom xdnd_action;
static Window xdnd_to;                  // a drag going out: the window under it
static int xdnd_accepted;

static void
xdnd_send(Window to, Atom type, long l1, long l2, long l3, long l4)
{
    XEvent e = { 0 };
    e.xclient.type = ClientMessage;
    e.xclient.display = dpy;
    e.xclient.window = to;
    e.xclient.message_type = type;
    e.xclient.format = 32;
    e.xclient.data.l[0] = (long)W->win;
    e.xclient.data.l[1] = l1;
    e.xclient.data.l[2] = l2;
    e.xclient.data.l[3] = l3;
    e.xclient.data.l[4] = l4;
    XSendEvent(dpy, to, False, NoEventMask, &e);
}

// The window under root x, y that speaks XDND, or None. Window managers put
// a frame around each window, so this walks down until it finds the property.
static Window
xdnd_window_at(int rx, int ry)
{
    Window root = DefaultRootWindow(dpy), w = root;
    for (int depth = 0; depth < 16; depth++) {
        Atom type;
        int fmt;
        unsigned long n, after;
        unsigned char *data = 0;
        if (w != root && XGetWindowProperty(dpy, w, A_XDNDAWARE, 0, 1, False, XA_ATOM, &type, &fmt,
                                            &n, &after, &data) == Success && data) {
            XFree(data);
            return w;
        }
        int x, y;
        Window child = None;
        if (!XTranslateCoordinates(dpy, root, w, rx, ry, &x, &y, &child) || child == None)
            return None;
        w = child;
    }
    return None;
}

// A drag of ours, at root x, y, outside our own window.
static void
xdnd_move(int rx, int ry, int copy)
{
    Window to = xdnd_window_at(rx, ry);
    if (to == W->win)
        to = None;                       // back over ourselves: the drag is ours again
    if (to != xdnd_to) {
        if (xdnd_to)
            xdnd_send(xdnd_to, A_XDNDLEAVE, 0, 0, 0, 0);
        xdnd_to = to;
        xdnd_accepted = 0;
        if (to) {
            if (nxdnd_paths == 0)
                nxdnd_paths = selected_paths(drag_col, &xdnd_paths);
            XSetSelectionOwner(dpy, A_XDNDSEL, W->win, now);
            xdnd_send(to, A_XDNDENTER, 5L << 24, (long)A_URILIST, 0, 0);
        }
    }
    if (to)
        xdnd_send(to, A_XDNDPOSITION, 0, ((long)rx << 16) | (ry & 0xFFFF), (long)now,
                  (long)(copy ? A_XDNDCOPY : A_XDNDMOVE));
    XFlush(dpy);
}

// The button came up: drop there, or tell it the drag went elsewhere.
static int
xdnd_release(void)
{
    if (!xdnd_to)
        return 0;
    if (xdnd_accepted)
        xdnd_send(xdnd_to, A_XDNDDROP, 0, (long)now, 0, 0);
    else
        xdnd_send(xdnd_to, A_XDNDLEAVE, 0, 0, 0, 0);
    XFlush(dpy);
    xdnd_to = None;
    return 1;
}

// The other side's messages, both directions.
static int
xdnd_message(XClientMessageEvent *m)
{
    Atom t = m->message_type;
    if (debug && (t == A_XDNDENTER || t == A_XDNDDROP || t == A_XDNDFINISHED || t == A_XDNDLEAVE))
        fprintf(stderr, "xdnd: %s\n", XGetAtomName(dpy, t));
    if (t == A_XDNDSTATUS) {
        xdnd_accepted = m->data.l[1] & 1;
        return 1;
    }
    if (t == A_XDNDFINISHED) {
        free_paths(xdnd_paths, nxdnd_paths);
        xdnd_paths = 0;
        nxdnd_paths = 0;
        reload();                        // what moved away is gone from here
        draw();
        return 1;
    }
    if (t == A_XDNDENTER) {
        xdnd_from = (Window)m->data.l[0];
        dragging = 1;
        drag_col = -1;
        return 1;
    }
    if (t == A_XDNDPOSITION && (Window)m->data.l[0] == xdnd_from) {
        int rx = (int)((unsigned long)m->data.l[2] >> 16), ry = (int)(m->data.l[2] & 0xFFFF);
        Window child;
        XTranslateCoordinates(dpy, DefaultRootWindow(dpy), W->win, rx, ry, &drag_x, &drag_y, &child);
        xdnd_action = (Atom)m->data.l[4] == A_XDNDCOPY ? A_XDNDCOPY : A_XDNDMOVE;
        char dest[PATH_MAX];
        int ok = drop_target(drag_x, drag_y, dest, sizeof dest) != 0;
        XEvent e = { 0 };
        e.xclient.type = ClientMessage;
        e.xclient.display = dpy;
        e.xclient.window = xdnd_from;
        e.xclient.message_type = A_XDNDSTATUS;
        e.xclient.format = 32;
        e.xclient.data.l[0] = (long)W->win;
        e.xclient.data.l[1] = ok ? 3 : 2;   // accept; and keep sending positions
        e.xclient.data.l[4] = ok ? (long)xdnd_action : 0;
        XSendEvent(dpy, xdnd_from, False, NoEventMask, &e);
        draw();
        return 1;
    }
    if (t == A_XDNDLEAVE) {
        xdnd_from = None;
        dragging = 0;
        draw();
        return 1;
    }
    if (t == A_XDNDDROP && (Window)m->data.l[0] == xdnd_from) {
        Window from = xdnd_from;
        unsigned char *data = convert(A_XDNDSEL, A_URILIST, (Time)m->data.l[2]);
        int done = 0;
        if (data) {
            char **v = 0;
            int n = 0;
            parse_uris((char *)data, &v, &n);
            XFree(data);
            done = drop_paths(drag_x, drag_y, v, n, xdnd_action == A_XDNDCOPY);
            free_paths(v, n);
        }
        XEvent e = { 0 };
        e.xclient.type = ClientMessage;
        e.xclient.display = dpy;
        e.xclient.window = from;
        e.xclient.message_type = A_XDNDFINISHED;
        e.xclient.format = 32;
        e.xclient.data.l[0] = (long)W->win;
        e.xclient.data.l[1] = done > 0;
        e.xclient.data.l[2] = done > 0 ? (long)xdnd_action : 0;
        XSendEvent(dpy, from, False, NoEventMask, &e);
        XFlush(dpy);
        xdnd_from = None;
        dragging = 0;
        draw();
        return 1;
    }
    return 0;
}

// --- keys ---------------------------------------------------------------------------------------

static XIC xic;
static char typed[64];
static struct timeval typed_at;

// --- the location bar, typed in ---------------------------------------------------------

static void
begin_location(void)
{
    if (editing >= 0)
        end_rename(1);
    loc_editing = 1;
    snprintf(edit_buf, sizeof edit_buf, "%s", current_path() ? current_path() : "/");
    // All of it selected: typing replaces it, an arrow key keeps it.
    edit_sel = 0;
    edit_caret = strlen(edit_buf);
}

// What was typed, as a path: "~" is the home folder, and anything not
// starting with "/" is relative to where the window is.
static void
location_path(const char *typed, char *out, size_t cap)
{
    while (*typed == ' ')
        typed++;
    if (typed[0] == '~' && (typed[1] == '/' || !typed[1]))
        snprintf(out, cap, "%s%s", home_dir(), typed + 1);
    else if (typed[0] == '/')
        snprintf(out, cap, "%s", typed);
    else
        join(current_path() ? current_path() : "/", typed, out, cap);
}

static void
end_location(int commit)
{
    if (!loc_editing)
        return;
    loc_editing = 0;
    if (!commit || !edit_buf[0])
        return;
    char p[PATH_MAX];
    location_path(edit_buf, p, sizeof p);
    go(p, 1);
}

// Tab: the last part of the path completed as far as the folder's names agree,
// with a "/" when it is one folder.
static void
loc_complete(void)
{
    size_t n = strlen(edit_buf);
    char *slash = strrchr(edit_buf, '/');
    const char *pre = slash ? slash + 1 : edit_buf;
    char dir[PATH_MAX], typed_dir[sizeof edit_buf];
    snprintf(typed_dir, sizeof typed_dir, "%.*s", slash ? (int)(slash - edit_buf + 1) : 0, edit_buf);
    location_path(typed_dir[0] ? typed_dir : ".", dir, sizeof dir);
    DIR *d = opendir(dir);
    if (!d)
        return;
    size_t pl = strlen(pre);
    char best[NAME_MAX + 1] = "";
    int matches = 0, best_dir = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        if (de->d_name[0] == '.' && pre[0] != '.')
            continue;
        if (strncmp(de->d_name, pre, pl))
            continue;
        if (!matches++) {
            snprintf(best, sizeof best, "%s", de->d_name);
            char full[PATH_MAX];
            struct stat st;
            join(dir, de->d_name, full, sizeof full);
            best_dir = stat(full, &st) == 0 && S_ISDIR(st.st_mode);
        } else {
            size_t k = 0;
            while (best[k] && best[k] == de->d_name[k])
                k++;
            best[k] = 0;
        }
    }
    closedir(d);
    if (!matches)
        return;
    size_t keep = (size_t)(pre - edit_buf);
    snprintf(edit_buf + keep, sizeof edit_buf - keep, "%s%s", best,
             matches == 1 && best_dir ? "/" : "");
    (void)n;
    edit_caret = edit_sel = strlen(edit_buf);
}

static void
edit_key(KeySym ks, const char *text, int len)
{
    size_t n = strlen(edit_buf);
    if (ks == XK_Return || ks == XK_KP_Enter) { loc_editing ? end_location(1) : end_rename(1); return; }
    if (ks == XK_Escape) { loc_editing ? end_location(0) : end_rename(0); return; }
    if (ks == XK_Tab && loc_editing) { loc_complete(); return; }
    int typing = len > 0 && (unsigned char)text[0] >= 0x20 && text[0] != 0x7F;
    if (edit_sel < edit_caret && (typing || ks == XK_BackSpace || ks == XK_Delete)) {
        // What is selected goes first; a deleting key does nothing more.
        memmove(edit_buf + edit_sel, edit_buf + edit_caret, n - edit_caret + 1);
        edit_caret = edit_sel;
        n = strlen(edit_buf);
        if (!typing)
            return;
    }
    if (ks == XK_Left && edit_caret > 0) {
        do edit_caret--; while (edit_caret > 0 && ((unsigned char)edit_buf[edit_caret] & 0xC0) == 0x80);
    } else if (ks == XK_Right && edit_caret < n) {
        do edit_caret++; while (edit_caret < n && ((unsigned char)edit_buf[edit_caret] & 0xC0) == 0x80);
    } else if (ks == XK_Home) {
        edit_caret = 0;
    } else if (ks == XK_End) {
        edit_caret = n;
    } else if (ks == XK_BackSpace && edit_caret > 0) {
        size_t e = edit_caret;
        do edit_caret--; while (edit_caret > 0 && ((unsigned char)edit_buf[edit_caret] & 0xC0) == 0x80);
        memmove(edit_buf + edit_caret, edit_buf + e, n - e + 1);
    } else if (ks == XK_Delete && edit_caret < n) {
        size_t e = edit_caret;
        do e++; while (e < n && ((unsigned char)edit_buf[e] & 0xC0) == 0x80);
        memmove(edit_buf + edit_caret, edit_buf + e, n - e + 1);
    } else if (len > 0 && (unsigned char)text[0] >= 0x20 && text[0] != 0x7F &&
               n + (size_t)len < (loc_editing ? sizeof edit_buf - 1 : NAME_MAX)) {
        memmove(edit_buf + edit_caret + len, edit_buf + edit_caret, n - edit_caret + 1);
        memcpy(edit_buf + edit_caret, text, (size_t)len);
        edit_caret += (size_t)len;
    }
    edit_sel = edit_caret;
}

// Typing a name jumps to it.
static void
type_select(const char *text, int len)
{
    struct timeval tv;
    gettimeofday(&tv, 0);
    long ms = (tv.tv_sec - typed_at.tv_sec) * 1000 + (tv.tv_usec - typed_at.tv_usec) / 1000;
    if (ms > 900)
        typed[0] = 0;
    typed_at = tv;
    size_t n = strlen(typed);
    if (n + (size_t)len + 1 >= sizeof typed)
        return;
    memcpy(typed + n, text, (size_t)len);
    typed[n + len] = 0;
    struct column *c = &col[active];
    for (int i = 0; i < c->n; i++)
        if (strncasecmp(c->e[i].label, typed, strlen(typed)) == 0) {
            pick(active, i, PICK_ONE);
            return;
        }
}

static void
key(XKeyEvent *ke)
{
    char text[32] = "";
    KeySym sym = NoSymbol;
    int len;
    if (xic) {
        Status s;
        len = Xutf8LookupString(xic, ke, text, sizeof text - 1, &sym, &s);
        if (s != XLookupChars && s != XLookupBoth)
            len = 0;
    } else {
        len = XLookupString(ke, text, sizeof text - 1, &sym, 0);
        // Latin-1, as XLookupString gives it, made UTF-8.
        if (len == 1 && (unsigned char)text[0] >= 0x80) {
            unsigned char ch = (unsigned char)text[0];
            text[0] = (char)(0xC0 | ch >> 6);
            text[1] = (char)(0x80 | (ch & 63));
            len = 2;
        }
    }
    text[len > 0 ? len : 0] = 0;
    KeySym ks = XLookupKeysym(ke, 0);
    int ctrl = ke->state & ControlMask, alt = ke->state & Mod1Mask, shift = ke->state & ShiftMask;

    if (editing >= 0 || loc_editing) {
        edit_key(ks, text, len);
        return;
    }
    struct column *c = &col[active];
    if (ctrl && ks == XK_l) { begin_location(); return; }
    if (ctrl && (ks == XK_q || ks == XK_w)) exit(0);
    if (ctrl && shift && ks == XK_n) { new_folder(); return; }
    if (ctrl && shift && ks == XK_h) { go(home_dir(), 1); return; }
    if (ctrl && ks == XK_h) { act(M_HIDDEN); return; }
    if (ctrl && ks == XK_i) { insp_open(); return; }
    if (ctrl && ks == XK_c) { copy_or_cut(0); return; }
    if (ctrl && ks == XK_x) { copy_or_cut(1); return; }
    if (ctrl && ks == XK_v) { paste(); return; }
    if (ctrl && ks == XK_d) { duplicate(); return; }
    if (ctrl && ks == XK_1) { set_view(0); return; }
    if (ctrl && ks == XK_2) { set_view(1); return; }
    if (ctrl && ks == XK_a) {
        if (c->n == 0) return;
        for (int i = 0; i < c->n; i++) c->e[i].marked = 1;
        if (c->cursor < 0) c->cursor = 0;
        trim_columns(active + 1);        // several selected: no column follows
        set_title();
        watch();
        reveal_columns();
        insp_refresh();
        return;
    }
    if (ks == XK_Menu || (shift && ks == XK_F10)) {
        // The menu from the keyboard, at the selected item.
        int x, y;
        if (view_icons) {
            int nc = cols(), x0 = icons_left(), i = c->cursor < 0 ? 0 : c->cursor;
            x = x0 + (i % nc) * CELL_W + CELL_W / 2;
            y = TOP + PAD + (i / nc) * CELL_H - iscroll + ICON;
        } else {
            x = active * COL_W - hscroll + 40;
            y = rows_y() + 6 + (c->cursor < 0 ? 0 : c->cursor) * ROW_H - c->scroll + ROW_H;
        }
        int rx, ry;
        Window child;
        XTranslateCoordinates(dpy, W->win, DefaultRootWindow(dpy), x, y, &rx, &ry, &child);
        draw();
        context_menu(rx, ry, nmarked(c) > 0);
        return;
    }
    if (ks == XK_F2) { begin_rename(active); return; }
    if (ks == XK_Delete || (ctrl && ks == XK_BackSpace)) { to_trash(); return; }
    if (ks == XK_BackSpace || (alt && ks == XK_Up)) { up(); return; }
    if (alt && ks == XK_Left) { back(); return; }
    if (ks == XK_Return || ks == XK_KP_Enter || (ctrl && ks == XK_Down) || (ctrl && ks == XK_o)) {
        open_selected(active);
        return;
    }
    int how = shift ? PICK_RANGE : PICK_ONE;
    if (view_icons) {
        int nc = cols(), s = c->cursor;
        if (len > 0 && !ctrl && (unsigned char)text[0] > 0x20) {
            type_select(text, len);
            reveal_icon();
            return;
        }
        if (c->n == 0) return;
        if (s < 0) s = 0;
        else if (ks == XK_Right && s + 1 < c->n) s++;
        else if (ks == XK_Left && s > 0) s--;
        else if (ks == XK_Down && s + nc < c->n) s += nc;
        else if (ks == XK_Up && s - nc >= 0) s -= nc;
        else if (ks == XK_Home) s = 0;
        else if (ks == XK_End) s = c->n - 1;
        else return;
        pick(active, s, how);
        reveal_icon();
        return;
    }
    if (ks == XK_Up || ks == XK_Down) {
        if (c->n == 0) return;
        int s = c->cursor < 0 ? 0 : c->cursor + (ks == XK_Down ? 1 : -1);
        if (s < 0) s = 0;
        if (s >= c->n) s = c->n - 1;
        pick(active, s, how);
    } else if (ks == XK_Home || ks == XK_End) {
        if (c->n) pick(active, ks == XK_Home ? 0 : c->n - 1, how);
    } else if (ks == XK_Right) {
        struct entry *s = single(c);
        if (s && opens_as_folder(s)) {
            if (active + 1 < ncol && col[active + 1].n > 0)
                pick(active + 1, 0, PICK_ONE);
            else
                open_selected(active);
        }
    } else if (ks == XK_Left) {
        if (active > 0) {
            for (int i = 0; i < c->n; i++) c->e[i].marked = 0;
            c->cursor = c->anchor = -1;
            active--;
            trim_columns(active + 2);
            watch();
            set_title();
            reveal_columns();
            insp_refresh();
        }
    } else if (len > 0 && !ctrl && (unsigned char)text[0] > 0x20) {
        type_select(text, len);
    }
}

// --- the loop -----------------------------------------------------------------------------------

// Where entry i of column ci is drawn, for the band.
static struct rect
entry_rect(int ci, int i)
{
    if (view_icons) {
        int nc = cols(), x0 = icons_left();
        return (struct rect){ x0 + (i % nc) * CELL_W + 8, rows_y() + PAD + (i / nc) * CELL_H - iscroll,
                              CELL_W - 16, CELL_H - 12 };
    }
    return (struct rect){ ci * COL_W - hscroll + 5, rows_y() + 6 + i * ROW_H - col[ci].scroll,
                          COL_W - SCROLL_W - 6, ROW_H - 2 };
}

static void
band_apply(void)
{
    struct column *c = &col[band_ci];
    int x0 = band_x0 < band_x1 ? band_x0 : band_x1, x1 = band_x0 < band_x1 ? band_x1 : band_x0;
    int y0 = band_y0 < band_y1 ? band_y0 : band_y1, y1 = band_y0 < band_y1 ? band_y1 : band_y0;
    int last_hit = -1;
    for (int i = 0; i < c->n; i++) {
        struct rect r = entry_rect(band_ci, i);
        int in = r.x < x1 && r.x + r.w > x0 && r.y < y1 && r.y + r.h > y0;
        int base = band_base && band_add ? band_base[i] : 0;
        c->e[i].marked = in ? (band_toggle ? !base : 1) : base;
        if (in)
            last_hit = i;
    }
    active = band_ci;
    if (last_hit >= 0)
        c->cursor = last_hit;
}

static void
band_draw(void)
{
    if (!band_active)
        return;
    int x0 = band_x0 < band_x1 ? band_x0 : band_x1, w = abs(band_x1 - band_x0);
    int y0 = band_y0 < band_y1 ? band_y0 : band_y1, h = abs(band_y1 - band_y0);
    if (w < 2 && h < 2)
        return;
    ik_clip(cv, 0, rows_y(), cv->w, content_h());
    ik_rrect(cv, x0, y0, w, h, IK_RADIUS_SM, IK_ACCENT, IK_ACCENT, 42);
    ik_rgb edge = IK_ACCENT;
    ik_fill(cv, x0, y0, w, 1, edge);
    ik_fill(cv, x0, y0 + h - 1, w, 1, edge);
    ik_fill(cv, x0, y0, 1, h, edge);
    ik_fill(cv, x0 + w - 1, y0, 1, h, edge);
    ik_unclip(cv);
}

// The pointer over the window with nothing held: the toolbar's buttons and the
// shelf's tiles rise under it. 1 when something changed and wants drawing.
static int
hover_at(int x, int y)
{
    static struct rect *const rs[6] = { &r_back, &r_up, &r_home, &r_info, &r_trash, &r_putback };
    int changed = 0;
    for (int i = 0; i < 6; i++) {
        int over = x >= 0 && in_rect(rs[i], x, y);
        if (over != btn_ctl[i].over) {
            ik_control_hover(&btn_ctl[i], over);
            changed = 1;
        }
    }
    int si = x >= 0 ? shelf_hit(x, y) : -2;
    if (si < 0)
        si = -1;
    if (si != shelf_over) {
        if (shelf_over >= 0)
            ik_anim_to(&shelf_lift[shelf_over], 0, IK_DURATION_FAST, IK_EASE_STANDARD);
        if (si >= 0)
            ik_anim_to(&shelf_lift[si], 1, IK_DURATION_FAST, IK_EASE_STANDARD);
        shelf_over = si;
        changed = 1;
    }
    return changed;
}

int
main(int argc, char **argv)
{
    signal(SIGCHLD, SIG_IGN);            // what open starts is not ours to wait for
    debug = getenv("FILES_DEBUG") != 0;
    if (!setlocale(LC_CTYPE, ""))
        setlocale(LC_CTYPE, "C.UTF-8");

    dpy = ik_open_display("Files");
    if (!dpy)
        return 1;

    // Our own icons, from our own bundle; the installed one when run from elsewhere.
    if (schos_bundle_path(res_dir, sizeof res_dir) == 0)
        strncat(res_dir, "/Contents/Resources", sizeof res_dir - strlen(res_dir) - 1);
    else
        snprintf(res_dir, sizeof res_dir, "/System/Applications/Files.app/Contents/Resources");

    W = ik_window_new(dpy, "Files", "Files", 960, 560);
    ik_window_min_size(W, 440, 324);
    cv = &W->canvas;
    XSelectInput(dpy, W->win, ExposureMask | StructureNotifyMask | ButtonPressMask |
                 ButtonReleaseMask | PointerMotionMask | KeyPressMask | FocusChangeMask |
                 LeaveWindowMask);
    A_CLIPBOARD = XInternAtom(dpy, "CLIPBOARD", False);
    A_TARGETS = XInternAtom(dpy, "TARGETS", False);
    A_URILIST = XInternAtom(dpy, "text/uri-list", False);
    A_GNOME = XInternAtom(dpy, "x-special/gnome-copied-files", False);
    A_UTF8 = XInternAtom(dpy, "UTF8_STRING", False);
    A_PROP = XInternAtom(dpy, "FILES_CLIPBOARD", False);
    A_XDNDSEL = XInternAtom(dpy, "XdndSelection", False);
    A_XDNDAWARE = XInternAtom(dpy, "XdndAware", False);
    A_XDNDENTER = XInternAtom(dpy, "XdndEnter", False);
    A_XDNDPOSITION = XInternAtom(dpy, "XdndPosition", False);
    A_XDNDSTATUS = XInternAtom(dpy, "XdndStatus", False);
    A_XDNDLEAVE = XInternAtom(dpy, "XdndLeave", False);
    A_XDNDDROP = XInternAtom(dpy, "XdndDrop", False);
    A_XDNDFINISHED = XInternAtom(dpy, "XdndFinished", False);
    A_XDNDCOPY = XInternAtom(dpy, "XdndActionCopy", False);
    A_XDNDMOVE = XInternAtom(dpy, "XdndActionMove", False);
    {
        Atom version = 5;                // speaks XDND version 5
        XChangeProperty(dpy, W->win, A_XDNDAWARE, XA_ATOM, 32, PropModeReplace,
                        (unsigned char *)&version, 1);
    }
    shelf_load();
    {
        char h[PATH_MAX], t[PATH_MAX + 8];
        home_trash(h, sizeof h);
        snprintf(t, sizeof t, "%s/files", h);
        mkdirs(t, 0700);
        snprintf(t, sizeof t, "%s/info", h);
        mkdirs(t, 0700);
    }
    migrate_old_trash();
    find_trashes();
    places_load();

    XSetLocaleModifiers("");
    XIM im = XOpenIM(dpy, 0, 0, 0);
    if (im)
        xic = XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                        XNClientWindow, W->win, XNFocusWindow, W->win, (char *)0);

    ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);

    ncol = 1;
    snprintf(col[0].path, sizeof col[0].path, "/");
    go(argc > 1 ? argv[1] : home_dir(), 0);
    if (ncol == 1 && col[0].n == 0)
        go("/", 0);
    XMapWindow(dpy, W->win);

    Time last_click = 0;
    int last_ci = -1, last_ri = -1;
    for (;;) {
        // The display, the folders shown, and a size being counted.
        if (!XPending(dpy)) {
            struct pollfd pf[3] = {
                { ConnectionNumber(dpy), POLLIN, 0 },
                { editing < 0 && !pointer_held && !xdnd_from && !scroll_drag.offset ? ino : -1, POLLIN, 0 },
                { size_fd, POLLIN, 0 },
            };
            int timeout = message[0] ? 1000 : -1;
            // Something is moving (IcyusKit's motion): the next frame soon.
            if (ik_wants_frame())
                timeout = 16;
            int r = poll(pf, 3, timeout);
            if (r == 0 && (message[0] || ik_wants_frame())) {
                draw();                  // a frame, or the message has had its time
                continue;
            }
            if (pf[1].revents & POLLIN) {
                // Only a change to a folder counts. IN_IGNORED is the kernel
                // confirming a watch this program removed itself, re-watching
                // the columns; taking it for a change made every reread cause
                // the next.
                char buf[4096] __attribute__((aligned(8)));
                ssize_t got;
                int changed = 0;
                for (int pass = 0; pass < 2; pass++) {
                    while ((got = read(ino, buf, sizeof buf)) > 0)
                        for (char *q = buf; q < buf + got; ) {
                            struct inotify_event *ev = (struct inotify_event *)q;
                            if (ev->mask & ~(IN_IGNORED | IN_ISDIR))
                                changed = 1;
                            if (debug)
                                fprintf(stderr, "inotify: mask %#x %s\n", ev->mask, ev->len ? ev->name : "");
                            q += sizeof *ev + ev->len;
                        }
                    // A burst of changes is one reread: let them settle first.
                    if (pass == 0 && changed)
                        usleep(30000);
                    else
                        break;
                }
                if (changed && editing < 0) {
                    reload();
                    insp_refresh();
                    draw();
                }
            }
            if (size_fd >= 0 && (pf[2].revents & (POLLIN | POLLHUP)))
                finish_counting();
            if (!XPending(dpy))
                continue;
        }
        XEvent e;
        XNextEvent(dpy, &e);
        if (XFilterEvent(&e, None))
            continue;
        switch (e.type) {
        case KeyPress: case KeyRelease: now = e.xkey.time; break;
        case ButtonPress: case ButtonRelease: now = e.xbutton.time; break;
        case MotionNotify: now = e.xmotion.time; break;
        }

        if (insp && e.xany.window == insp->win) {
            switch (e.type) {
            case Expose:
                if (e.xexpose.count == 0) insp_draw();
                break;
            case ConfigureNotify:
                ik_window_resize(insp, e.xconfigure.width, e.xconfigure.height);
                insp_draw();
                break;
            case ButtonPress:
                if (e.xbutton.button == 1) {
                    if (e.xbutton.x >= insp->canvas.w - SCROLL_W && e.xbutton.y >= 96) {
                        int start;
                        int visible = insp->canvas.h - 96;
                        int thumb = ik_scrollbar_thumb(visible, insp_height, visible, insp_scroll, &start);
                        if (thumb && e.xbutton.y - 96 < start) insp_scroll -= visible;
                        if (thumb && e.xbutton.y - 96 >= start + thumb) insp_scroll += visible;
                        insp_draw();
                    } else {
                        insp_click(e.xbutton.x, e.xbutton.y);
                    }
                } else if (e.xbutton.button == 4 || e.xbutton.button == 5) {
                    insp_scroll += e.xbutton.button == 4 ? -48 : 48;
                    insp_draw();
                }
                break;
            case KeyPress: {
                KeySym ks = XLookupKeysym(&e.xkey, 0);
                if (ks == XK_Escape || ((e.xkey.state & ControlMask) && (ks == XK_w || ks == XK_i)))
                    insp_close();
                else if (ks == XK_Down || ks == XK_Up || ks == XK_Page_Down || ks == XK_Page_Up) {
                    int step = (ks == XK_Down || ks == XK_Up) ? 24 : insp->canvas.h - 96;
                    insp_scroll += (ks == XK_Down || ks == XK_Page_Down) ? step : -step;
                    insp_draw();
                }
                break;
            }
            case ClientMessage:
                if ((Atom)e.xclient.data.l[0] == insp->wm_delete)
                    insp_close();
                break;
            }
            continue;
        }

        switch (e.type) {
        case Expose:
            if (e.xexpose.count == 0)
                draw();
            break;
        case ConfigureNotify:
            if (e.xconfigure.width != cv->w || e.xconfigure.height != cv->h) {
                ik_window_resize(W, e.xconfigure.width, e.xconfigure.height);
                cv = &W->canvas;
                scroll_drag.offset = 0;
                if (view_icons)
                    reveal_icon();
                else {
                    for (int i = 0; i < ncol; i++)
                        reveal_row(&col[i]);
                    reveal_columns();
                }
                draw();
            }
            break;
        case FocusIn:
            if (xic) XSetICFocus(xic);
            break;
        case FocusOut:
            if (xic) XUnsetICFocus(xic);
            break;
        case ClientMessage:
            if (xdnd_message(&e.xclient))
                break;
            if ((Atom)e.xclient.data.l[0] == W->wm_delete)
                return 0;
            break;
        case SelectionRequest:
            answer(&e.xselectionrequest);
            break;
        case SelectionClear:
            if (e.xselectionclear.selection == A_CLIPBOARD)
                clip_owned = 0;
            break;
        case ButtonPress: {
            int bx = e.xbutton.x, by = e.xbutton.y, ci, ri;
            unsigned b = e.xbutton.button;
            if (debug)
                fprintf(stderr, "press %u at %d,%d\n", b, bx, by);
            if (b >= 4 && b <= 7) {
                int d = b == 4 || b == 6 ? -48 : 48;
                if (by >= SHELF_Y && by < TOP)
                    shelf_first = scroll_clamp(shelf_first + d / 48, slots_total(), shelf_slots());
                else if (by >= TOP && by < cv->h - STATUS_H) {
                    if (!view_icons && (b >= 6 || (e.xbutton.state & ShiftMask)))
                        hscroll = scroll_clamp(hscroll + d, total_w(), cv->w);
                    else if (view_icons)
                        iscroll = scroll_clamp(iscroll + d, icons_height(), content_h());
                    else {
                        // The column under the pointer -- or, past the last
                        // one, the one being worked in, so the wheel always
                        // moves something.
                        if (!hit(bx, by, &ci, &ri) || ci < 0 || ci >= ncol)
                            ci = active;
                        if (ci >= 0 && ci < ncol)
                            col[ci].scroll = scroll_clamp(col[ci].scroll + d, column_height(&col[ci]), content_h());
                    }
                }
                draw();
                break;
            }
            if (editing >= 0)
                end_rename(1);
            if (b == 1 && scrollbar_press(bx, by)) {
                draw();
                break;
            }
            if (b == 1 || b == 3)
                pointer_held = 1;
            if (by >= SHELF_Y && by < TOP && (b == 1 || b == 3)) {
                if (b == 1 && in_rect(&r_shelf_prev, bx, by))
                    shelf_first -= shelf_slots();
                if (b == 1 && in_rect(&r_shelf_next, bx, by))
                    shelf_first += shelf_slots();
                int si = shelf_hit(bx, by);
                static Time shelf_click;
                static int shelf_last = -1;
                if (si >= 0 && b == 3) {
                    struct mitem it[] = { { "Open", 0, M_OPEN, 1 },
                                          { "Remove from Shelf", 0, M_KEEP, si >= nplaces } };
                    pointer_held = 0;
                    int a = menu_run(it, 2, e.xbutton.x_root, e.xbutton.y_root);
                    if (a == M_KEEP && si >= nplaces)
                        shelf_remove(si - nplaces);
                    else if (a == M_OPEN)
                        launch(slot_path(si));
                } else if (si >= 0) {
                    // One click shows it in the browser; two open it.
                    int dbl = si == shelf_last && e.xbutton.time - shelf_click < 400;
                    shelf_last = si;
                    shelf_click = e.xbutton.time;
                    char sp[PATH_MAX];
                    snprintf(sp, sizeof sp, "%s", slot_path(si));
                    struct entry se;
                    if (dbl && shelf_entry(si, &se) && !opens_as_folder(&se))
                        launch(sp);
                    else
                        go(sp, 1);
                }
                pointer_held = 0;
                if (reveal_pending) reveal_columns();
                draw();
                break;
            }
            if (b == 1 && by < BAR_H) {
                if (in_rect(&r_back, bx, by)) pressed_btn = 0;
                else if (in_rect(&r_up, bx, by)) pressed_btn = 1;
                else if (in_rect(&r_home, bx, by)) pressed_btn = 2;
                else if (in_rect(&r_trash, bx, by)) pressed_btn = 4;
                else if (by >= 10 && by < 38 && bx >= seg_x[0] && bx < seg_x[2])
                    set_view(bx >= seg_x[1]);
                draw();
                break;
            }
            if (b == 1 && (in_rect(&r_info, bx, by) || in_rect(&r_putback, bx, by))) {
                pressed_btn = in_rect(&r_info, bx, by) ? 3 : 5;
                draw();
                break;
            }
            // A click anywhere else ends typing in the location bar; one in
            // it while typing moves the caret.
            if (loc_editing) {
                if (b == 1 && in_rect(&r_location, bx, by)) {
                    edit_caret = edit_sel = ik_text_hit(IK_FONT_LABEL, edit_buf, bx - r_location.x - 7);
                    draw();
                    break;
                }
                end_location(0);
            }
            if (b == 1 && by >= BAR_H && by < SHELF_Y) {
                pointer_held = 0;
                int on_crumb = in_rect(&r_ancestors, bx, by);
                for (int i = crumb_start; i < ncol; i++)
                    on_crumb |= in_rect(&crumb[i], bx, by);
                // The bar's own space, not a folder in it: type a path.
                if (!on_crumb && in_rect(&r_location, bx, by)) {
                    begin_location();
                    draw();
                    break;
                }
                if (in_rect(&r_ancestors, bx, by))
                    ancestors_menu(e.xbutton.x_root, e.xbutton.y_root);
                else {
                    for (int i = crumb_start; i < ncol; i++) {
                        if (!in_rect(&crumb[i], bx, by))
                            continue;
                        char p[PATH_MAX];
                        snprintf(p, sizeof p, "%s", col[i].path);
                        go(p, 1);
                        break;
                    }
                }
                draw();
                break;
            }
            if (!hit(bx, by, &ci, &ri))
                break;
            if (ci >= ncol) {                // the preview
                draw();
                break;
            }
            int ctrl = e.xbutton.state & ControlMask, shift = e.xbutton.state & ShiftMask;
            if (b == 3) {
                // The menu acts on what is under the pointer: selected first, unless it already is.
                if (ri >= 0 && !col[ci].e[ri].marked)
                    pick(ci, ri, PICK_ONE);
                else if (ri < 0)
                    pick(ci, -1, PICK_ONE);
                else {
                    active = ci;
                    col[ci].cursor = ri;
                    insp_refresh();
                }
                draw();
                context_menu(e.xbutton.x_root, e.xbutton.y_root, ri >= 0);
                pointer_held = 0;        // the menu took the release
                reveal_columns();
                draw();
                break;
            }
            if (b != 1)
                break;
            int dbl = ri >= 0 && ci == last_ci && ri == last_ri && e.xbutton.time - last_click < 400;
            last_ci = ci;
            last_ri = ri;
            last_click = e.xbutton.time;
            if (ri < 0) {
                // Empty space: clear (unless adding), and start a band.
                if (!ctrl && !shift)
                    pick(ci, -1, PICK_ONE);
                band_active = 1;
                band_ci = ci;
                band_x0 = band_x1 = bx;
                band_y0 = band_y1 = by;
                band_add = ctrl || shift;
                band_toggle = ctrl != 0;
                free(band_base);
                band_base = malloc(col[ci].n ? (size_t)col[ci].n : 1);
                if (band_base)
                    for (int i = 0; i < col[ci].n; i++)
                        band_base[i] = (unsigned char)col[ci].e[i].marked;
                draw();
                break;
            }
            if (dbl && !ctrl && !shift) {
                last_ri = -1;
                if (!col[ci].e[ri].marked || col[ci].cursor != ri)
                    pick(ci, ri, PICK_ONE);
                open_selected(ci);
                draw();
                break;
            }
            // A press on something already selected may start a drag of all of it.
            if (!col[ci].e[ri].marked || ctrl || shift ||
                (!view_icons && ci + 1 == ncol && opens_as_folder(&col[ci].e[ri])))
                pick(ci, ri, ctrl ? PICK_TOGGLE : shift ? PICK_RANGE : PICK_ONE);
            else if (active != ci || col[ci].cursor != ri) {
                col[ci].cursor = ri;
                active = ci;
                insp_refresh();
            }
            if (col[ci].e[ri].marked) {
                drag_armed = 1;
                drag_col = ci;
                drag_x0 = bx;
                drag_y0 = by;
            }
            draw();
            break;
        }
        case LeaveNotify:
            if (hover_at(-1, -1))
                draw();
            break;
        case MotionNotify:
            if (!(e.xmotion.state & (Button1Mask | Button2Mask | Button3Mask)) &&
                hover_at(e.xmotion.x, e.xmotion.y))
                draw();
            if (scroll_drag.offset) {
                scrollbar_move(scroll_drag.vertical ? e.xmotion.y : e.xmotion.x);
                draw();
                break;
            }
            if (band_active && (e.xmotion.state & Button1Mask)) {
                band_x1 = e.xmotion.x;
                band_y1 = e.xmotion.y;
                // Past the top or bottom edge, the view scrolls to follow.
                int step = 0;
                if (band_y1 < rows_y() + 8) step = -ROW_H;
                if (band_y1 > rows_end() - 8) step = ROW_H;
                if (step) {
                    if (view_icons)
                        iscroll = scroll_clamp(iscroll + step, icons_height(), content_h());
                    else
                        col[band_ci].scroll = scroll_clamp(col[band_ci].scroll + step,
                                                           column_height(&col[band_ci]), content_h());
                }
                band_apply();
                draw();
                break;
            }
            if (drag_armed && (e.xmotion.state & Button1Mask)) {
                drag_x = e.xmotion.x;
                drag_y = e.xmotion.y;
                if (!dragging && (abs(drag_x - drag_x0) > 5 || abs(drag_y - drag_y0) > 5)) {
                    dragging = 1;
                    if (debug)
                        fprintf(stderr, "drag from column %d\n", drag_col);
                }
                int outside = drag_x < 0 || drag_y < 0 || drag_x >= cv->w || drag_y >= cv->h;
                if (dragging && (outside || xdnd_to))
                    xdnd_move(e.xmotion.x_root, e.xmotion.y_root, (e.xmotion.state & ControlMask) != 0);
                if (dragging)
                    draw();
            }
            break;
        case ButtonRelease:
            if (debug)
                fprintf(stderr, "release %u at %d,%d (armed %d, dragging %d, out to %lx)\n",
                        e.xbutton.button, e.xbutton.x, e.xbutton.y, drag_armed, dragging,
                        (unsigned long)xdnd_to);
            if (e.xbutton.button == 1 && band_active) {
                band_active = 0;
                free(band_base);
                band_base = 0;
                pointer_held = 0;
                insp_refresh();
                draw();
                break;
            }
            if (e.xbutton.button == 1 && scroll_drag.offset) {
                scroll_drag.offset = 0;
                break;
            }
            if (e.xbutton.button == 1 && pressed_btn >= 0) {
                int k = pressed_btn, bx = e.xbutton.x, by = e.xbutton.y;
                pressed_btn = -1;
                struct rect *rs[] = { &r_back, &r_up, &r_home, &r_info, &r_trash, &r_putback };
                if (in_rect(rs[k], bx, by)) {
                    if (k == 0) back();
                    else if (k == 1) up();
                    else if (k == 2) go(home_dir(), 1);
                    else if (k == 3) insp_open();
                    else if (k == 5) put_back();
                    else if (in_trash(col[active].path)) empty_trash();
                    else act(M_SHOWTRASH);
                }
            } else if (e.xbutton.button == 1) {
                if (dragging && !xdnd_release())
                    drop(e.xbutton.x, e.xbutton.y, (e.xbutton.state & ControlMask) != 0);
                else if (drag_armed && !(e.xbutton.state & (ControlMask | ShiftMask))) {
                    // A click on one of several selected: just that one, now.
                    struct column *c = &col[drag_col];
                    if (nmarked(c) > 1 && c->cursor >= 0)
                        pick(drag_col, c->cursor, PICK_ONE);
                }
                drag_armed = dragging = 0;
            }
            // Only now, with the drop placed where the pointer was: the view
            // catches up with what the press selected.
            if (e.xbutton.button == 1 || e.xbutton.button == 3) {
                pointer_held = 0;
                if (reveal_pending)
                    reveal_columns();
                draw();
            }
            break;
        case KeyPress:
            if (pointer_held || scroll_drag.offset)
                break;
            key(&e.xkey);
            draw();
            break;
        }
    }
}
