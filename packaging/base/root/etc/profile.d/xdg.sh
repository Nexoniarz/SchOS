# The XDG Base Directory Specification and XDG user directories, for every
# login shell: sourced by /etc/profile (sh, ksh) and /etc/zsh/zshenv (zsh).
# POSIX sh only.
#
#   XDG_CONFIG_HOME ~/.config     XDG_CONFIG_DIRS /etc/xdg/schos:/etc/xdg
#   XDG_DATA_HOME   ~/.local/share XDG_DATA_DIRS  /usr/local/share:/usr/share
#   XDG_STATE_HOME  ~/.local/state XDG_CACHE_HOME ~/.cache
#   XDG_RUNTIME_DIR /run/user/UID -- made at boot by /etc/xdg-runtime, owned by
#                   the user, mode 0700; a private one in /tmp otherwise
#
# The user directories (Desktop, Documents, Downloads, ...) are
# ~/.config/user-dirs.dirs, as xdg-user-dirs writes it: made on the first
# login from /etc/xdg/user-dirs.defaults, and the folders it names are made
# when they are missing. Files' shelf shows them; any program that follows the
# specification finds them.

: "${XDG_CONFIG_DIRS:=/etc/xdg/schos:/etc/xdg}"
: "${XDG_DATA_DIRS:=/usr/local/share:/usr/share}"
: "${XDG_CONFIG_HOME:=$HOME/.config}"
: "${XDG_DATA_HOME:=$HOME/.local/share}"
: "${XDG_STATE_HOME:=$HOME/.local/state}"
: "${XDG_CACHE_HOME:=$HOME/.cache}"
export XDG_CONFIG_DIRS XDG_DATA_DIRS XDG_CONFIG_HOME XDG_DATA_HOME XDG_STATE_HOME XDG_CACHE_HOME

if [ -z "$XDG_RUNTIME_DIR" ]; then
    _xdg_uid=$(id -u)
    _xdg_rt=/run/user/$_xdg_uid
    if [ ! -d "$_xdg_rt" ] || [ ! -O "$_xdg_rt" ]; then
        _xdg_rt=/tmp/runtime-$_xdg_uid
        mkdir -p -m 0700 "$_xdg_rt" 2>/dev/null
        [ -O "$_xdg_rt" ] || _xdg_rt=
    fi
    [ -n "$_xdg_rt" ] && export XDG_RUNTIME_DIR="$_xdg_rt"
    unset _xdg_uid _xdg_rt
fi

if [ -n "$HOME" ] && [ "$HOME" != / ] && [ -w "$HOME" ]; then
    _xdg_dirs=$XDG_CONFIG_HOME/user-dirs.dirs
    if [ ! -f "$_xdg_dirs" ] && [ -f /etc/xdg/user-dirs.defaults ]; then
        mkdir -p "$XDG_CONFIG_HOME" 2>/dev/null
        {
            echo '# The XDG user directories (xdg-user-dirs). Change a path here to move one.'
            while IFS='=' read -r _xdg_k _xdg_v; do
                case "$_xdg_k" in ''|\#*) continue ;; esac
                echo "XDG_${_xdg_k}_DIR=\"\$HOME/$_xdg_v\""
            done < /etc/xdg/user-dirs.defaults
        } > "$_xdg_dirs" 2>/dev/null
    fi
    if [ -f "$_xdg_dirs" ]; then
        . "$_xdg_dirs"
        for _xdg_d in "$XDG_DESKTOP_DIR" "$XDG_DOCUMENTS_DIR" "$XDG_DOWNLOAD_DIR" "$XDG_MUSIC_DIR" \
                      "$XDG_PICTURES_DIR" "$XDG_VIDEOS_DIR" "$XDG_TEMPLATES_DIR" "$XDG_PUBLICSHARE_DIR"; do
            [ -n "$_xdg_d" ] && [ "$_xdg_d" != "$HOME" ] && [ ! -d "$_xdg_d" ] && mkdir -p "$_xdg_d" 2>/dev/null
        done
        export XDG_DESKTOP_DIR XDG_DOCUMENTS_DIR XDG_DOWNLOAD_DIR XDG_MUSIC_DIR \
               XDG_PICTURES_DIR XDG_VIDEOS_DIR XDG_TEMPLATES_DIR XDG_PUBLICSHARE_DIR
    fi
    unset _xdg_dirs _xdg_d _xdg_k _xdg_v
fi
