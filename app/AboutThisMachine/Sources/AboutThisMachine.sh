#!/bin/sh
# About This Machine: which SchOS this is and what it is running on -- the
# mark, the release, the processor, memory, disks and displays. In a window on
# the desktop, or on the terminal it was started from when there is none.
show() {
    fastfetch
    echo
    if [ -r /etc/os-release ]; then
        . /etc/os-release
        echo "  ${PRETTY_NAME:-SchOS} (build ${BUILD_ID:-?})"
    fi
    echo "  Kernel $(uname -r) on $(uname -m)"
    echo
}
if [ -n "$DISPLAY" ] && command -v xterm >/dev/null 2>&1; then
    # The window runs this same script without a display, and waits for a key.
    exec xterm -name AboutThisMachine -title "About This Machine" -geometry 92x28 \
        -bg '#18181B' -fg '#ECEAE5' -cr '#A893FF' -fa JetBrainsMono:pixelsize=13 -b 8 +sb -e env -u DISPLAY sh -c \
        '"$0" ; printf "  Press Return to close. "; read _' "$0"
fi
show
