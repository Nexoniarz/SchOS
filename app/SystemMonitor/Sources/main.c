// SPDX-License-Identifier: GPL-2.0-or-later
#include <IcyusKit.h>

#include <X11/keysym.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define SAMPLES 60

struct monitor {
    unsigned long long prev_total, prev_idle, mem_total, mem_available, uptime;
    double cpu[SAMPLES], memory[SAMPLES];
    int next, count, have_cpu, have_memory, have_uptime, paused;
    char hostname[256];
    // Motion (IcyusKit): the figures settling, the graph gliding a column
    // left each second, the newest bar growing in, the button under the pointer.
    ik_anim cpu_shown, ram_shown, glide, hover, sink;
    int over_button;
};

static double
cpu_usage(struct monitor *s)
{
    FILE *f = fopen("/proc/stat", "r");
    char line[512];
    unsigned long long ticks[8] = { 0 };
    int n = f && fgets(line, sizeof line, f) ?
        sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
               &ticks[0], &ticks[1], &ticks[2], &ticks[3], &ticks[4], &ticks[5], &ticks[6], &ticks[7]) : 0;
    if (f)
        fclose(f);
    if (n < 4) {
        s->have_cpu = 0;
        return -1;
    }
    unsigned long long total = 0, idle = ticks[3] + ticks[4];
    for (int i = 0; i < n; i++)
        total += ticks[i];
    double usage = -1;
    if (s->have_cpu && total > s->prev_total && idle >= s->prev_idle) {
        unsigned long long elapsed = total - s->prev_total, quiet = idle - s->prev_idle;
        usage = quiet < elapsed ? (double)(elapsed - quiet) / elapsed : 0;
    }
    s->have_cpu = 1;
    s->prev_total = total;
    s->prev_idle = idle;
    return usage;
}

static double
memory_usage(struct monitor *s)
{
    FILE *f = fopen("/proc/meminfo", "r");
    unsigned long long total = 0, available = 0, free_kib = 0;
    int have_available = 0, have_free = 0;
    char line[256];
    if (f) {
        while (fgets(line, sizeof line, f)) {
            if (sscanf(line, "MemTotal: %llu", &total) == 1)
                continue;
            if (sscanf(line, "MemAvailable: %llu", &available) == 1)
                have_available = 1;
            if (sscanf(line, "MemFree: %llu", &free_kib) == 1)
                have_free = 1;
        }
        fclose(f);
    }
    s->have_memory = total && (have_available || have_free);
    if (!s->have_memory)
        return -1;
    s->mem_total = total;
    s->mem_available = have_available ? available : free_kib;
    if (s->mem_available > total)
        s->mem_available = total;
    return (double)(total - s->mem_available) / total;
}

static void
sample(void *state)
{
    struct monitor *s = state;
    if (s->paused)
        return;
    s->cpu[s->next] = cpu_usage(s);
    s->memory[s->next] = memory_usage(s);

    FILE *f = fopen("/proc/uptime", "r");
    s->have_uptime = f && fscanf(f, "%llu", &s->uptime) == 1;
    if (f)
        fclose(f);
    s->next = (s->next + 1) % SAMPLES;
    if (s->count < SAMPLES)
        s->count++;
    int last = (s->next + SAMPLES - 1) % SAMPLES;
    if (s->cpu[last] >= 0)
        ik_anim_to(&s->cpu_shown, s->cpu[last], IK_DURATION_SLOW, IK_EASE_STANDARD);
    ik_anim_to(&s->ram_shown, s->memory[last], IK_DURATION_SLOW, IK_EASE_STANDARD);
    ik_anim_set(&s->glide, 1);
    ik_anim_to(&s->glide, 0, IK_DURATION_TRAVEL, IK_EASE_EMPHASIZED);
}

static void
history(ik_canvas *c, int x, int y, int w, int h, const struct monitor *s, const double *data)
{
    ik_well(c, x, y, w, h);
    int width = w - 12, height = h - 12;
    if (width <= 0 || height <= 0)
        return;
    x += 6;
    y += 6;
    for (int i = 1; i < 4; i++)
        ik_fill(c, x, y + height * i / 4, width, 1, IK_BORDER_SUBTLE);
    // The columns slide a column's width to the left as a sample arrives, and
    // the new one grows up out of the floor.
    double glide = ik_anim_value((ik_anim *)&s->glide);
    int col = width / SAMPLES;
    ik_clip(c, x, y, width, height);
    for (int i = SAMPLES - s->count; i < SAMPLES; i++) {
        double v = data[(s->next + i) % SAMPLES];
        if (v < 0)
            continue;
        int start = width * i / SAMPLES + (int)(glide * col);
        int end = width * (i + 1) / SAMPLES + (int)(glide * col);
        if (i == SAMPLES - 1)
            v *= 1 - glide;
        int bar = 1 + (int)(v * (height - 1));
        ik_gradient(c, x + start, y + height - bar, end - start - 1, bar,
                    ik_mix(IK_ACCENT, 0xFFFFFFu, 22, 100), ik_mix(IK_ACCENT, IK_INSET, 35, 100));
        ik_fill(c, x + start, y + height - bar, end - start - 1, 1, IK_ACCENT_ACTIVE);
    }
    ik_unclip(c);
}

static void
memory_size(char *out, size_t cap, unsigned long long kib)
{
    double mib = kib / 1024.0;
    if (mib >= 1024)
        snprintf(out, cap, "%.1f GiB", mib / 1024.0);
    else
        snprintf(out, cap, "%.0f MiB", mib);
}

static void
card(ik_canvas *c, int x, int w, const char *title, const char *value,
     const char *detail, const struct monitor *s, const double *data)
{
    int h = c->h - 108;
    ik_card(c, x, 64, w, h, 0);
    ik_text(c, IK_FONT_BOLD, x + 14, 88, title, IK_TEXT);
    ik_text(c, IK_FONT_BOLD, x + w - 14 - ik_text_w(IK_FONT_BOLD, value), 88, value, IK_ACCENT_TEXT);
    ik_text(c, IK_FONT_SMALL, x + 14, 111, detail, IK_TEXT_2);
    history(c, x + 14, 127, w - 28, h - 101, s, data);
    ik_text(c, IK_FONT_SMALL, x + 14, 64 + h - 16, "60 samples", IK_TEXT_2);
    ik_text(c, IK_FONT_SMALL, x + w - 14 - ik_text_w(IK_FONT_SMALL, "Now"), 64 + h - 16, "Now", IK_TEXT_2);
}

static void
paint(ik_canvas *c, void *state)
{
    const struct monitor *s = state;
    ik_fill(c, 0, 0, c->w, c->h, IK_BODY);
    ik_toolbar(c, 0, 0, c->w, 48);
    char host[256];
    ik_fit(IK_FONT_BOLD, s->hostname, c->w - 130, host, sizeof host);
    ik_text(c, IK_FONT_BOLD, 16, 29, host, IK_TEXT);
    {
        struct monitor *m = (struct monitor *)s;
        int sink = (int)(ik_anim_value(&m->sink) * 1000);
        int lift = (int)(ik_anim_value(&m->hover) * 1000);
        const char *label = s->paused ? "Resume" : "Pause";
        if (sink > 0)
            ik_label_key_between(c, c->w - 94, 10, 78, 28, label, IK_HOVERED, IK_PRESSED, sink);
        else
            ik_label_key_between(c, c->w - 94, 10, 78, 28, label, IK_RAISED, IK_HOVERED, lift);
    }

    int last = (s->next + SAMPLES - 1) % SAMPLES;
    double cpu = s->cpu[last] >= 0 ? ik_anim_value((ik_anim *)&s->cpu_shown) : -1;
    double ram = ik_anim_value((ik_anim *)&s->ram_shown);
    char cpu_value[24] = "--", ram_value[24] = "--", detail[80] = "Memory data unavailable";
    if (cpu >= 0)
        snprintf(cpu_value, sizeof cpu_value, "%.0f%%", cpu * 100);
    if (s->have_memory) {
        char used[24], total[24];
        snprintf(ram_value, sizeof ram_value, "%.0f%%", ram * 100);
        memory_size(used, sizeof used, s->mem_total - s->mem_available);
        memory_size(total, sizeof total, s->mem_total);
        snprintf(detail, sizeof detail, "%s used of %s", used, total);
    }
    int half = (c->w - 44) / 2;
    card(c, 16, half, "CPU", cpu_value,
         cpu >= 0 ? "Across all processors" : s->have_cpu ? "Waiting for next sample" : "CPU data unavailable", s, s->cpu);
    card(c, 28 + half, c->w - 44 - half, "Memory", ram_value, detail, s, s->memory);

    ik_statusbar(c, 0, c->h - 28, c->w, 28);
    char uptime[96] = "Uptime unavailable";
    if (s->have_uptime) {
        unsigned long long min = s->uptime / 60;
        if (min >= 1440)
            snprintf(uptime, sizeof uptime, "Up %llud %lluh %llum", min / 1440, min / 60 % 24, min % 60);
        else if (min >= 60)
            snprintf(uptime, sizeof uptime, "Up %lluh %llum", min / 60, min % 60);
        else
            snprintf(uptime, sizeof uptime, "Up %llum %llus", min, s->uptime % 60);
    }
    ik_text(c, IK_FONT_SMALL, 16, c->h - 9, uptime, IK_TEXT_2);
    const char *status = s->paused ? "Paused" : "1 s interval";
    ik_text(c, IK_FONT_SMALL, c->w - 16 - ik_text_w(IK_FONT_SMALL, status), c->h - 9, status, IK_TEXT_2);
}

static int
input(ik_window *w, XEvent *event, void *state)
{
    struct monitor *s = state;
    if (event->type == MotionNotify || event->type == LeaveNotify) {
        int x = event->xmotion.x, y = event->xmotion.y;
        int over = event->type == MotionNotify &&
                   x >= w->canvas.w - 94 && x < w->canvas.w - 16 && y >= 10 && y < 38;
        if (over != s->over_button) {
            s->over_button = over;
            ik_anim_to(&s->hover, over, IK_DURATION_FAST, IK_EASE_STANDARD);
            return 1;
        }
        return 0;
    }
    if (event->type == ButtonPress && event->xbutton.button == 1 && s->over_button) {
        ik_anim_to(&s->sink, 1, IK_DURATION_FAST / 2, IK_EASE_STANDARD);
        return 1;
    }
    int toggle = event->type == KeyPress && XLookupKeysym(&event->xkey, 0) == XK_space;
    if (event->type == ButtonRelease && event->xbutton.button == 1) {
        int x = event->xbutton.x, y = event->xbutton.y;
        toggle = x >= w->canvas.w - 94 && x < w->canvas.w - 16 && y >= 10 && y < 38;
        ik_anim_to(&s->sink, 0, IK_DURATION_QUICK, IK_EASE_STANDARD);
    }
    if (!toggle)
        return event->type == ButtonRelease;
    s->paused = !s->paused;
    s->have_cpu = 0;
    return 1;
}

int
main(void)
{
    Display *dpy = ik_open_display("System Monitor");
    if (!dpy)
        return 1;
    ik_window *w = ik_window_new(dpy, "System Monitor", "SystemMonitor", 650, 392);
    ik_window_min_size(w, 460, 310);
    struct monitor s = { 0 };
    if (gethostname(s.hostname, sizeof s.hostname - 1) != 0 || !s.hostname[0])
        strcpy(s.hostname, "System Monitor");
    ik_window_run(w, &s, paint, input, 1000, sample);
    ik_window_free(w);
    XCloseDisplay(dpy);
    return 0;
}
