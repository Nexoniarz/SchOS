// SchOS: the Graphite wallpaper on every Plasma desktop. Plasma runs each update
// script once per user, so this sets the default and never fights a choice.
desktops().forEach(function (d) {
    d.wallpaperPlugin = "org.kde.image";
    d.currentConfigGroup = ["Wallpaper", "org.kde.image", "General"];
    d.writeConfig("Image", "file:///usr/share/backgrounds/schos/default.jpg");
});
