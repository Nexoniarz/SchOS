// SPDX-License-Identifier: GPL-2.0-or-later

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

extern char **environ;

enum atom {
    WM_STATE, WM_PROTOCOLS, WM_DELETE_WINDOW, WM_TAKE_FOCUS, MANAGER,
    UTF8_STRING, NET_SUPPORTED, NET_SUPPORTING_WM_CHECK, NET_WM_NAME,
    NET_CLIENT_LIST, NET_ACTIVE_WINDOW, NET_CLOSE_WINDOW, NET_WM_STATE,
    NET_WM_STATE_FULLSCREEN, NET_WM_STATE_MAXIMIZED_HORZ, NET_WM_STATE_MAXIMIZED_VERT,
    NET_NUMBER_OF_DESKTOPS, NET_CURRENT_DESKTOP, NET_WM_DESKTOP,
    NET_DESKTOP_GEOMETRY, NET_DESKTOP_VIEWPORT, NET_WORKAREA,
    ATOM_COUNT
};

enum { WORKSPACE_COUNT = 4 };

enum window_state {
    FULLSCREEN = 1u << 0,
    MAXIMIZED_HORZ = 1u << 1,
    MAXIMIZED_VERT = 1u << 2,
    MAXIMIZED = MAXIMIZED_HORZ | MAXIMIZED_VERT,
};

static const struct {
    enum atom atom;
    unsigned int bit;
} window_states[] = {
    {NET_WM_STATE_FULLSCREEN, FULLSCREEN},
    {NET_WM_STATE_MAXIMIZED_HORZ, MAXIMIZED_HORZ},
    {NET_WM_STATE_MAXIMIZED_VERT, MAXIMIZED_VERT},
};

struct client {
    Window window;
    uint32_t workspace;
    bool mapped;
    unsigned int state;
    XWindowChanges normal;
};

struct drag {
    Window window;
    unsigned int button;
    int root_x, root_y;
    int x, y, width, height;
    XSizeHints hints;
};

struct wm {
    Display *display;
    Window root, check, active;
    Window workspace_focus[WORKSPACE_COUNT];
    Atom atoms[ATOM_COUNT], selection;
    struct client *clients;
    size_t count;
    uint32_t workspace;
    int screen, width, height;
    struct drag drag;
};

static int startup_error;

static int
xerror(Display *display, XErrorEvent *event)
{
    if (event->error_code == BadWindow || event->error_code == BadDrawable ||
        event->error_code == BadMatch)
        return 0;

    char reason[128];
    XGetErrorText(display, event->error_code, reason, sizeof(reason));
    fprintf(stderr, "schwm: %s (request %u)\n", reason, event->request_code);
    if (event->error_code == BadAccess)
        startup_error = 1;
    return 0;
}

static void
property(struct wm *wm, Window window, enum atom name, Atom type,
         const unsigned long *values, int count)
{
    XChangeProperty(wm->display, window, wm->atoms[name], type, 32,
                    PropModeReplace, (const unsigned char *)values, count);
}

static size_t
client_index(const struct wm *wm, Window window)
{
    for (size_t i = 0; i < wm->count; i++)
        if (wm->clients[i].window == window)
            return i;
    return wm->count;
}

static bool
read_value(struct wm *wm, Window window, enum atom name, Atom type, uint32_t *value)
{
    Atom actual;
    int format;
    unsigned long count, remaining;
    unsigned char *data = NULL;
    bool found = XGetWindowProperty(wm->display, window, wm->atoms[name], 0, 1,
                                    False, type, &actual, &format, &count, &remaining,
                                    &data) == Success && actual == type && format == 32 && count == 1;
    if (found)
        *value = (uint32_t)*(unsigned long *)data;
    if (data)
        XFree(data);
    return found;
}

static bool
visible(const struct wm *wm, const struct client *client)
{
    return client->workspace == wm->workspace || client->workspace == UINT32_MAX;
}

static void
publish_workspace_geometry(struct wm *wm)
{
    unsigned long size[] = {(unsigned long)wm->width, (unsigned long)wm->height};
    unsigned long workarea[WORKSPACE_COUNT][4];
    for (size_t i = 0; i < WORKSPACE_COUNT; i++) {
        workarea[i][0] = workarea[i][1] = 0;
        workarea[i][2] = size[0];
        workarea[i][3] = size[1];
    }
    property(wm, wm->root, NET_DESKTOP_GEOMETRY, XA_CARDINAL, size, 2);
    property(wm, wm->root, NET_WORKAREA, XA_CARDINAL, workarea[0], 4 * WORKSPACE_COUNT);
}

static void
publish_clients(struct wm *wm)
{
    Window *windows = wm->count ? malloc(wm->count * sizeof(*windows)) : NULL;
    if (wm->count && !windows) {
        fputs("schwm: cannot allocate window list\n", stderr);
        exit(1);
    }
    for (size_t i = 0; i < wm->count; i++)
        windows[i] = wm->clients[i].window;
    property(wm, wm->root, NET_CLIENT_LIST, XA_WINDOW, windows, (int)wm->count);
    free(windows);
}

static Bool
clock_event(Display *display, XEvent *event, XPointer data)
{
    (void)display;
    const struct wm *wm = (const struct wm *)data;
    return event->type == PropertyNotify && event->xproperty.window == wm->check &&
           event->xproperty.atom == wm->atoms[NET_WM_NAME] &&
           event->xproperty.state == PropertyNewValue;
}

static Time
server_time(struct wm *wm)
{
    XChangeProperty(wm->display, wm->check, wm->atoms[NET_WM_NAME], wm->atoms[UTF8_STRING],
                    8, PropModeReplace, (const unsigned char *)"SchWM", 5);
    XEvent event;
    XIfEvent(wm->display, &event, clock_event, (XPointer)wm);
    return event.xproperty.time;
}

static int
send_protocol(struct wm *wm, Window window, Atom protocol, Time time)
{
    Atom *protocols;
    int count;
    if (!XGetWMProtocols(wm->display, window, &protocols, &count))
        return 0;

    int found = 0;
    for (int i = 0; i < count; i++)
        if (protocols[i] == protocol)
            found = 1;
    XFree(protocols);
    if (!found)
        return 0;
    if (time == CurrentTime)
        time = server_time(wm);

    XEvent event = {0};
    event.xclient.type = ClientMessage;
    event.xclient.window = window;
    event.xclient.message_type = wm->atoms[WM_PROTOCOLS];
    event.xclient.format = 32;
    event.xclient.data.l[0] = (long)protocol;
    event.xclient.data.l[1] = (long)time;
    XSendEvent(wm->display, window, False, NoEventMask, &event);
    return 1;
}

static void
focus(struct wm *wm, Window window, Time time)
{
    if (window == None) {
        XSetInputFocus(wm->display, PointerRoot, RevertToPointerRoot, time);
    } else {
        size_t index = client_index(wm, window);
        if (index == wm->count || !wm->clients[index].mapped || !visible(wm, &wm->clients[index]))
            return;
        XWMHints *hints = XGetWMHints(wm->display, window);
        int accepts_input = !hints || !(hints->flags & InputHint) || hints->input;
        if (hints)
            XFree(hints);

        int takes_focus = send_protocol(wm, window, wm->atoms[WM_TAKE_FOCUS], time);
        if (!accepts_input && !takes_focus)
            return;
        if (accepts_input)
            XSetInputFocus(wm->display, window, RevertToPointerRoot, time);
        XRaiseWindow(wm->display, window);
        wm->workspace_focus[wm->workspace] = window;
    }
    wm->active = window;
    property(wm, wm->root, NET_ACTIVE_WINDOW, XA_WINDOW, &window, 1);
}

static void
focus_workspace(struct wm *wm, Time time)
{
    focus(wm, None, time);
    if (wm->workspace_focus[wm->workspace] != None)
        focus(wm, wm->workspace_focus[wm->workspace], time);
    for (size_t i = wm->count; i > 0 && wm->active == None; i--)
        focus(wm, wm->clients[i - 1].window, time);
}

struct unmap_request {
    Window window;
    unsigned long serial;
};

static Bool
workspace_unmap(Display *display, XEvent *event, XPointer data)
{
    (void)display;
    const struct unmap_request *request = (const struct unmap_request *)data;
    return event->type == UnmapNotify && !event->xunmap.send_event &&
           event->xunmap.window == request->window && event->xunmap.serial == request->serial;
}

static void
set_visibility(struct wm *wm, struct client *client)
{
    bool show = visible(wm, client);
    unsigned long state[] = {show ? NormalState : IconicState, None};
    property(wm, client->window, WM_STATE, wm->atoms[WM_STATE], state, 2);
    if (client->mapped == show)
        return;
    client->mapped = show;
    if (show) {
        XMapWindow(wm->display, client->window);
        return;
    }
    if (wm->drag.window == client->window) {
        wm->drag.window = None;
        XUngrabPointer(wm->display, CurrentTime);
    }

    // Remove only the UnmapNotify caused by this request. A client can
    // independently withdraw its window even while its workspace is hidden.
    struct unmap_request request = {client->window, NextRequest(wm->display)};
    XUnmapWindow(wm->display, client->window);
    XSync(wm->display, False);
    XEvent event;
    XCheckIfEvent(wm->display, &event, workspace_unmap, (XPointer)&request);
}

static void
switch_workspace(struct wm *wm, uint32_t workspace, Time time)
{
    if (workspace >= WORKSPACE_COUNT || workspace == wm->workspace)
        return;
    wm->workspace = workspace;
    for (size_t i = 0; i < wm->count; i++) {
        struct client *client = &wm->clients[i];
        if (client->mapped != visible(wm, client))
            set_visibility(wm, client);
    }
    unsigned long current = workspace;
    property(wm, wm->root, NET_CURRENT_DESKTOP, XA_CARDINAL, &current, 1);
    focus_workspace(wm, time);
}

static void
move_to_workspace(struct wm *wm, struct client *client, uint32_t workspace, Time time)
{
    if ((workspace >= WORKSPACE_COUNT && workspace != UINT32_MAX) || workspace == client->workspace)
        return;
    client->workspace = workspace;
    unsigned long desktop = workspace;
    property(wm, client->window, NET_WM_DESKTOP, XA_CARDINAL, &desktop, 1);
    set_visibility(wm, client);
    if (!client->mapped && wm->active == client->window)
        focus_workspace(wm, time);
    else if (client->mapped && wm->active == None)
        focus_workspace(wm, time);
}

static void
close_window(struct wm *wm, Window window, Time time)
{
    if (!send_protocol(wm, window, wm->atoms[WM_DELETE_WINDOW], time))
        XKillClient(wm->display, window);
}

static unsigned int
state_bit(const struct wm *wm, Atom atom)
{
    for (size_t i = 0; i < sizeof(window_states) / sizeof(window_states[0]); i++)
        if (wm->atoms[window_states[i].atom] == atom)
            return window_states[i].bit;
    return 0;
}

static unsigned int
initial_state(struct wm *wm, Window window)
{
    Atom type;
    int format;
    unsigned long count, remaining;
    unsigned char *data = NULL;
    unsigned int state = 0;
    if (XGetWindowProperty(wm->display, window, wm->atoms[NET_WM_STATE], 0, 64,
                           False, XA_ATOM, &type, &format, &count, &remaining,
                           &data) == Success && type == XA_ATOM && format == 32) {
        const Atom *atoms = (const Atom *)data;
        for (unsigned long i = 0; i < count; i++)
            state |= state_bit(wm, atoms[i]);
    }
    if (data)
        XFree(data);
    return state;
}

static unsigned int
locked_geometry(unsigned int state)
{
    if (state & FULLSCREEN)
        return CWX | CWY | CWWidth | CWHeight | CWBorderWidth;
    unsigned int mask = state ? CWBorderWidth : 0;
    if (state & MAXIMIZED_HORZ)
        mask |= CWX | CWWidth;
    if (state & MAXIMIZED_VERT)
        mask |= CWY | CWHeight;
    return mask;
}

static int
save_floating_geometry(struct wm *wm, struct client *client)
{
    XWindowAttributes attrs;
    if (!XGetWindowAttributes(wm->display, client->window, &attrs))
        return 0;
    unsigned int locked = locked_geometry(client->state);
    if (!(locked & CWX)) {
        client->normal.x = attrs.x;
        client->normal.width = attrs.width;
    }
    if (!(locked & CWY)) {
        client->normal.y = attrs.y;
        client->normal.height = attrs.height;
    }
    if (!(locked & CWBorderWidth))
        client->normal.border_width = attrs.border_width;
    return 1;
}

static void
apply_geometry(struct wm *wm, const struct client *client)
{
    XWindowChanges geometry = client->normal;
    if (client->state & FULLSCREEN)
        geometry.border_width = 0;
    int border = 2 * geometry.border_width;
    if (client->state & (FULLSCREEN | MAXIMIZED_HORZ)) {
        geometry.x = 0;
        geometry.width = wm->width > border ? wm->width - border : 1;
    }
    if (client->state & (FULLSCREEN | MAXIMIZED_VERT)) {
        geometry.y = 0;
        geometry.height = wm->height > border ? wm->height - border : 1;
    }
    XConfigureWindow(wm->display, client->window, CWX | CWY | CWWidth | CWHeight | CWBorderWidth,
                     &geometry);
}

static void
set_state(struct wm *wm, struct client *client, unsigned int state)
{
    if (client->state == state || !save_floating_geometry(wm, client))
        return;
    if (wm->drag.window == client->window) {
        wm->drag.window = None;
        XUngrabPointer(wm->display, CurrentTime);
    }
    client->state = state;
    apply_geometry(wm, client);

    Atom atoms[sizeof(window_states) / sizeof(window_states[0])];
    int count = 0;
    for (size_t i = 0; i < sizeof(window_states) / sizeof(window_states[0]); i++)
        if (state & window_states[i].bit)
            atoms[count++] = wm->atoms[window_states[i].atom];
    property(wm, client->window, NET_WM_STATE, XA_ATOM, atoms, count);
}

static void
request_state(struct wm *wm, struct client *client, const XClientMessageEvent *event)
{
    unsigned int requested = state_bit(wm, (Atom)event->data.l[1]) |
                             state_bit(wm, (Atom)event->data.l[2]);
    switch (event->data.l[0]) {
    case 0: set_state(wm, client, client->state & ~requested); break;
    case 1: set_state(wm, client, client->state | requested); break;
    case 2: set_state(wm, client, client->state ^ requested); break;
    }
}

static uint32_t
initial_workspace(struct wm *wm, Window window)
{
    uint32_t workspace;
    if (read_value(wm, window, NET_WM_DESKTOP, XA_CARDINAL, &workspace) &&
        (workspace < WORKSPACE_COUNT || workspace == UINT32_MAX))
        return workspace;
    Window owner;
    if (XGetTransientForHint(wm->display, window, &owner)) {
        size_t index = client_index(wm, owner);
        if (index != wm->count)
            return wm->clients[index].workspace;
    }
    return wm->workspace;
}

static void
manage(struct wm *wm, Window window, int map)
{
    XWindowAttributes attrs;
    if (client_index(wm, window) != wm->count ||
        !XGetWindowAttributes(wm->display, window, &attrs))
        return;
    if (attrs.override_redirect || attrs.class == InputOnly) {
        if (map)
            XMapWindow(wm->display, window);
        return;
    }

    struct client *clients = realloc(wm->clients, (wm->count + 1) * sizeof(*clients));
    if (!clients) {
        fputs("schwm: cannot allocate window list\n", stderr);
        exit(1);
    }
    wm->clients = clients;

    if (map) {
        long supplied;
        XSizeHints hints = {0};
        XGetWMNormalHints(wm->display, window, &hints, &supplied);
        if (!(hints.flags & (USPosition | PPosition))) {
            int inset = 24 + (int)(wm->count % 10) * 24;
            int x = wm->width - attrs.width;
            int y = wm->height - attrs.height;
            XMoveWindow(wm->display, window, x < inset ? (x > 0 ? x : 0) : inset,
                        y < inset ? (y > 0 ? y : 0) : inset);
        }
    }
    unsigned long workspace = initial_workspace(wm, window);
    struct client *client = &wm->clients[wm->count++];
    *client = (struct client){
        .window = window, .workspace = (uint32_t)workspace, .mapped = attrs.map_state == IsViewable,
    };
    set_state(wm, client, initial_state(wm, window));
    if (!client->state)
        property(wm, window, NET_WM_STATE, XA_ATOM, NULL, 0);
    property(wm, window, NET_WM_DESKTOP, XA_CARDINAL, &workspace, 1);
    set_visibility(wm, client);
    XGrabButton(wm->display, AnyButton, AnyModifier, window, False,
                ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                GrabModeSync, GrabModeAsync, None, None);
    publish_clients(wm);
    if (client->mapped && (map || wm->active == None))
        focus(wm, window, CurrentTime);
}

static void
unmanage(struct wm *wm, Window window, int withdrawn)
{
    size_t index = client_index(wm, window);
    if (index == wm->count)
        return;
    if (withdrawn) {
        set_state(wm, &wm->clients[index], 0);
        XUngrabButton(wm->display, AnyButton, AnyModifier, window);
        XDeleteProperty(wm->display, window, wm->atoms[WM_STATE]);
        XDeleteProperty(wm->display, window, wm->atoms[NET_WM_STATE]);
        XDeleteProperty(wm->display, window, wm->atoms[NET_WM_DESKTOP]);
    }
    wm->count--;
    memmove(wm->clients + index, wm->clients + index + 1,
            (wm->count - index) * sizeof(*wm->clients));
    if (wm->drag.window == window)
        wm->drag.window = None;
    for (size_t i = 0; i < WORKSPACE_COUNT; i++)
        if (wm->workspace_focus[i] == window)
            wm->workspace_focus[i] = None;
    publish_clients(wm);
    if (wm->active == window)
        focus_workspace(wm, CurrentTime);
}

static void
report_geometry(struct wm *wm, Window window)
{
    XWindowAttributes attrs;
    if (!XGetWindowAttributes(wm->display, window, &attrs))
        return;
    XEvent event = {0};
    event.xconfigure = (XConfigureEvent){
        .type = ConfigureNotify, .event = window, .window = window,
        .x = attrs.x, .y = attrs.y, .width = attrs.width, .height = attrs.height,
        .border_width = attrs.border_width, .above = None,
    };
    XSendEvent(wm->display, window, False, StructureNotifyMask, &event);
}

static void
configure(struct wm *wm, const XConfigureRequestEvent *event)
{
    XWindowChanges changes = {
        .x = event->x, .y = event->y, .width = event->width,
        .height = event->height, .border_width = event->border_width,
        .sibling = event->above, .stack_mode = event->detail,
    };
    unsigned int requested = (unsigned int)event->value_mask;
    unsigned int allowed = requested;
    size_t index = client_index(wm, event->window);
    if (index != wm->count)
        allowed &= ~locked_geometry(wm->clients[index].state);
    if (allowed)
        XConfigureWindow(wm->display, event->window, allowed, &changes);
    if (allowed != requested)
        report_geometry(wm, event->window);
}

static void
configure_root(struct wm *wm, const XConfigureEvent *event)
{
    if (event->window != wm->root || event->send_event ||
        (wm->width == event->width && wm->height == event->height))
        return;
    wm->width = event->width;
    wm->height = event->height;
    publish_workspace_geometry(wm);
    for (size_t i = 0; i < wm->count; i++) {
        struct client *client = &wm->clients[i];
        if (client->state && save_floating_geometry(wm, client))
            apply_geometry(wm, client);
    }
}

static void
button_press(struct wm *wm, const XButtonEvent *event)
{
    if (wm->drag.window != None)
        return;
    focus(wm, event->window, event->time);
    size_t index = client_index(wm, event->window);
    if (index != wm->count && wm->clients[index].mapped && !wm->clients[index].state &&
        (event->state & Mod1Mask) && (event->button == Button1 || event->button == Button3)) {
        XWindowAttributes attrs;
        if (XGetWindowAttributes(wm->display, event->window, &attrs)) {
            wm->drag = (struct drag){
                .window = event->window, .button = event->button,
                .root_x = event->x_root, .root_y = event->y_root,
                .x = attrs.x, .y = attrs.y, .width = attrs.width, .height = attrs.height,
            };
            long supplied;
            XGetWMNormalHints(wm->display, event->window, &wm->drag.hints, &supplied);
            XAllowEvents(wm->display, AsyncPointer, event->time);
            return;
        }
    }
    XAllowEvents(wm->display, ReplayPointer, event->time);
}

static int
size_hint(int value, int min, int max, int base, int increment)
{
    if (min < 1 || min > 65535)
        min = 1;
    if (max < min || max > 65535)
        max = 65535;
    if (value < min)
        value = min;
    if (value > max)
        value = max;
    if (increment > 1 && base >= 0 && value >= base) {
        int rounded = value - (value - base) % increment;
        if (rounded >= min)
            value = rounded;
    }
    return value;
}

static void
drag_window(struct wm *wm, const XMotionEvent *event)
{
    struct drag *drag = &wm->drag;
    if (drag->window == None)
        return;
    int dx = event->x_root - drag->root_x;
    int dy = event->y_root - drag->root_y;
    if (drag->button == Button1) {
        XMoveWindow(wm->display, drag->window, drag->x + dx, drag->y + dy);
        return;
    }

    XSizeHints *h = &drag->hints;
    long flags = h->flags;
    int min_w = flags & PMinSize ? h->min_width : 1;
    int min_h = flags & PMinSize ? h->min_height : 1;
    int width = size_hint(drag->width + dx, min_w, flags & PMaxSize ? h->max_width : 65535,
                          flags & PBaseSize ? h->base_width : min_w, flags & PResizeInc ? h->width_inc : 1);
    int height = size_hint(drag->height + dy, min_h, flags & PMaxSize ? h->max_height : 65535,
                           flags & PBaseSize ? h->base_height : min_h, flags & PResizeInc ? h->height_inc : 1);
    XResizeWindow(wm->display, drag->window, (unsigned int)width, (unsigned int)height);
}

static void
grab_keys(struct wm *wm)
{
    XUngrabKey(wm->display, AnyKey, AnyModifier, wm->root);
    XModifierKeymap *modmap = XGetModifierMapping(wm->display);
    KeyCode num = XKeysymToKeycode(wm->display, XK_Num_Lock);
    unsigned int num_mask = 0;
    if (modmap && num) {
        for (int i = 0; i < 8 * modmap->max_keypermod; i++)
            if (modmap->modifiermap[i] == num)
                num_mask |= 1u << (i / modmap->max_keypermod);
    }
    if (modmap)
        XFreeModifiermap(modmap);

    const struct {
        KeySym key;
        unsigned int modifiers;
    } keys[] = {
        {XK_Return, 0}, {XK_F4, 0}, {XK_F10, 0}, {XK_F11, 0},
        {XK_1, 0}, {XK_2, 0}, {XK_3, 0}, {XK_4, 0},
        {XK_1, ShiftMask}, {XK_2, ShiftMask}, {XK_3, ShiftMask}, {XK_4, ShiftMask},
    };
    if (num_mask & (Mod1Mask | ShiftMask | LockMask))
        num_mask = 0;
    const unsigned int locks[] = {0, LockMask, num_mask, LockMask | num_mask};
    size_t lock_count = num_mask ? 4 : 2;
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        KeyCode code = XKeysymToKeycode(wm->display, keys[i].key);
        if (!code)
            continue;
        for (size_t j = 0; j < lock_count; j++)
            XGrabKey(wm->display, code, Mod1Mask | keys[i].modifiers | locks[j], wm->root,
                     True, GrabModeAsync, GrabModeAsync);
    }
}

static void
key_press(struct wm *wm, XKeyEvent *event)
{
    KeySym key = XLookupKeysym(event, 0);
    if (key == XK_Return) {
        pid_t child;
        char *args[] = {"xterm", NULL};
        int error = posix_spawnp(&child, args[0], NULL, NULL, args, environ);
        if (error)
            fprintf(stderr, "schwm: xterm: %s\n", strerror(error));
        return;
    }
    size_t index = client_index(wm, wm->active);
    if (key >= XK_1 && key <= XK_4) {
        uint32_t workspace = (uint32_t)(key - XK_1);
        if (!(event->state & ShiftMask))
            switch_workspace(wm, workspace, event->time);
        else if (index != wm->count)
            move_to_workspace(wm, &wm->clients[index], workspace, event->time);
        return;
    }
    if (index == wm->count)
        return;
    struct client *client = &wm->clients[index];
    if (key == XK_F4)
        close_window(wm, client->window, event->time);
    else if (key == XK_F10)
        set_state(wm, client, (client->state & MAXIMIZED) == MAXIMIZED ?
                  client->state & ~MAXIMIZED : client->state | MAXIMIZED);
    else if (key == XK_F11)
        set_state(wm, client, client->state ^ FULLSCREEN);
}

static int
start(struct wm *wm)
{
    char *names[] = {
        "WM_STATE", "WM_PROTOCOLS", "WM_DELETE_WINDOW", "WM_TAKE_FOCUS", "MANAGER",
        "UTF8_STRING", "_NET_SUPPORTED", "_NET_SUPPORTING_WM_CHECK", "_NET_WM_NAME",
        "_NET_CLIENT_LIST", "_NET_ACTIVE_WINDOW", "_NET_CLOSE_WINDOW",
        "_NET_WM_STATE", "_NET_WM_STATE_FULLSCREEN", "_NET_WM_STATE_MAXIMIZED_HORZ",
        "_NET_WM_STATE_MAXIMIZED_VERT", "_NET_NUMBER_OF_DESKTOPS", "_NET_CURRENT_DESKTOP",
        "_NET_WM_DESKTOP", "_NET_DESKTOP_GEOMETRY", "_NET_DESKTOP_VIEWPORT", "_NET_WORKAREA",
    };
    XInternAtoms(wm->display, names, ATOM_COUNT, False, wm->atoms);
    char selection[32];
    snprintf(selection, sizeof(selection), "WM_S%d", wm->screen);
    wm->selection = XInternAtom(wm->display, selection, False);
    if (XGetSelectionOwner(wm->display, wm->selection) != None)
        return 0;
    XSelectInput(wm->display, wm->root,
                 SubstructureRedirectMask | SubstructureNotifyMask | StructureNotifyMask);
    XSync(wm->display, False);
    if (startup_error)
        return 0;

    wm->check = XCreateSimpleWindow(wm->display, wm->root, -1, -1, 1, 1, 0, 0, 0);
    XSelectInput(wm->display, wm->check, PropertyChangeMask);
    Time time = server_time(wm);
    XEvent event;
    XSetSelectionOwner(wm->display, wm->selection, wm->check, time);
    if (XGetSelectionOwner(wm->display, wm->selection) != wm->check)
        return 0;

    event = (XEvent){0};
    event.xclient.type = ClientMessage;
    event.xclient.window = wm->root;
    event.xclient.message_type = wm->atoms[MANAGER];
    event.xclient.format = 32;
    event.xclient.data.l[0] = (long)time;
    event.xclient.data.l[1] = (long)wm->selection;
    event.xclient.data.l[2] = (long)wm->check;
    XSendEvent(wm->display, wm->root, False, StructureNotifyMask, &event);

    unsigned long supported[] = {
        wm->atoms[NET_SUPPORTED], wm->atoms[NET_SUPPORTING_WM_CHECK], wm->atoms[NET_WM_NAME],
        wm->atoms[NET_CLIENT_LIST], wm->atoms[NET_ACTIVE_WINDOW], wm->atoms[NET_CLOSE_WINDOW],
        wm->atoms[NET_WM_STATE], wm->atoms[NET_WM_STATE_FULLSCREEN],
        wm->atoms[NET_WM_STATE_MAXIMIZED_HORZ], wm->atoms[NET_WM_STATE_MAXIMIZED_VERT],
        wm->atoms[NET_NUMBER_OF_DESKTOPS], wm->atoms[NET_CURRENT_DESKTOP], wm->atoms[NET_WM_DESKTOP],
        wm->atoms[NET_DESKTOP_GEOMETRY], wm->atoms[NET_DESKTOP_VIEWPORT], wm->atoms[NET_WORKAREA],
    };
    property(wm, wm->root, NET_SUPPORTED, XA_ATOM, supported, sizeof(supported) / sizeof(supported[0]));
    property(wm, wm->root, NET_SUPPORTING_WM_CHECK, XA_WINDOW, &wm->check, 1);
    property(wm, wm->check, NET_SUPPORTING_WM_CHECK, XA_WINDOW, &wm->check, 1);
    uint32_t previous;
    if (read_value(wm, wm->root, NET_CURRENT_DESKTOP, XA_CARDINAL, &previous) && previous < WORKSPACE_COUNT)
        wm->workspace = previous;
    unsigned long desktops = WORKSPACE_COUNT, current = wm->workspace;
    unsigned long viewport[2 * WORKSPACE_COUNT] = {0};
    property(wm, wm->root, NET_NUMBER_OF_DESKTOPS, XA_CARDINAL, &desktops, 1);
    property(wm, wm->root, NET_CURRENT_DESKTOP, XA_CARDINAL, &current, 1);
    property(wm, wm->root, NET_DESKTOP_VIEWPORT, XA_CARDINAL, viewport, 2 * WORKSPACE_COUNT);
    publish_workspace_geometry(wm);
    publish_clients(wm);
    focus(wm, None, time);
    grab_keys(wm);

    Window root, parent, *children;
    unsigned int count;
    if (XQueryTree(wm->display, wm->root, &root, &parent, &children, &count)) {
        for (unsigned int i = 0; i < count; i++) {
            XWindowAttributes attrs;
            Window window = children[i];
            if (!XGetWindowAttributes(wm->display, window, &attrs))
                continue;
            uint32_t workspace, state;
            if (attrs.map_state == IsViewable ||
                (read_value(wm, window, NET_WM_DESKTOP, XA_CARDINAL, &workspace) &&
                 workspace < WORKSPACE_COUNT && workspace != wm->workspace &&
                 read_value(wm, window, WM_STATE, wm->atoms[WM_STATE], &state) && state == IconicState))
                manage(wm, window, 0);
        }
        if (children)
            XFree(children);
    }
    return 1;
}

static void
dispatch(struct wm *wm)
{
    for (;;) {
        XEvent event;
        XNextEvent(wm->display, &event);
        switch (event.type) {
        case MapRequest: manage(wm, event.xmaprequest.window, 1); break;
        case ConfigureRequest: configure(wm, &event.xconfigurerequest); break;
        case ConfigureNotify: configure_root(wm, &event.xconfigure); break;
        case DestroyNotify: unmanage(wm, event.xdestroywindow.window, 0); break;
        case UnmapNotify: unmanage(wm, event.xunmap.window, 1); break;
        case ButtonPress: button_press(wm, &event.xbutton); break;
        case ButtonRelease:
            if (event.xbutton.button == wm->drag.button)
                wm->drag.window = None;
            break;
        case MotionNotify: drag_window(wm, &event.xmotion); break;
        case KeyPress: key_press(wm, &event.xkey); break;
        case MappingNotify:
            XRefreshKeyboardMapping(&event.xmapping);
            grab_keys(wm);
            break;
        case SelectionClear:
            if (event.xselectionclear.selection == wm->selection)
                return;
            break;
        case ClientMessage: {
            XClientMessageEvent *message = &event.xclient;
            if (message->format != 32)
                break;
            if (message->window == wm->root && message->message_type == wm->atoms[NET_CURRENT_DESKTOP]) {
                switch_workspace(wm, (uint32_t)message->data.l[0], (Time)message->data.l[1]);
                break;
            }
            size_t index = client_index(wm, message->window);
            if (index == wm->count)
                break;
            struct client *client = &wm->clients[index];
            if (message->message_type == wm->atoms[NET_ACTIVE_WINDOW]) {
                Time time = (Time)message->data.l[1];
                if (!visible(wm, client) && message->data.l[0] == 2)
                    switch_workspace(wm, client->workspace, time);
                focus(wm, client->window, time);
            } else if (message->message_type == wm->atoms[NET_CLOSE_WINDOW]) {
                close_window(wm, client->window, (Time)message->data.l[0]);
            } else if (message->message_type == wm->atoms[NET_WM_STATE]) {
                request_state(wm, client, message);
            } else if (message->message_type == wm->atoms[NET_WM_DESKTOP]) {
                move_to_workspace(wm, client, (uint32_t)message->data.l[0], CurrentTime);
            }
            break;
        }
        }
    }
}

static void
reap_children(int signal_number)
{
    (void)signal_number;
    int saved_errno = errno;
    while (waitpid(-1, NULL, WNOHANG) > 0)
        ;
    errno = saved_errno;
}

int
main(void)
{
    Display *display = XOpenDisplay(NULL);
    if (!display) {
        fputs("schwm: cannot open the X11 display\n", stderr);
        return 1;
    }
    XSetErrorHandler(xerror);
    struct sigaction children = {.sa_handler = reap_children, .sa_flags = SA_NOCLDSTOP | SA_RESTART};
    sigemptyset(&children.sa_mask);
    sigaction(SIGCHLD, &children, NULL);
    struct wm wm = {.display = display, .screen = DefaultScreen(display)};
    wm.root = RootWindow(display, wm.screen);
    wm.width = DisplayWidth(display, wm.screen);
    wm.height = DisplayHeight(display, wm.screen);
    int ready = start(&wm);
    if (ready)
        dispatch(&wm);
    else
        fputs("schwm: cannot acquire the X11 screen\n", stderr);
    free(wm.clients);
    XCloseDisplay(display);
    return ready ? 0 : 1;
}
