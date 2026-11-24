#!/bin/sh
# Window Maker Preferences: Window Maker's own WPrefs, which Alpine installs as
# a plain program. This bundle is how SchOS's domains know it is there.
if [ -z "$DISPLAY" ] && [ -z "$WAYLAND_DISPLAY" ]; then
    echo "Window Maker Preferences opens a window, and this session has no graphical desktop." >&2
    exit 1
fi
exec /usr/bin/WPrefs "$@"
