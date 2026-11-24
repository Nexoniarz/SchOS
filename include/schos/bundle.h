// SPDX-License-Identifier: GPL-2.0-or-later
//
// <schos/bundle.h> -- the bundle API for C: a program finding the application
// bundle it lives in, its resources and its Info.plist. macOS's
// NSBundle.mainBundle, small. Header-only: include it and call it, there is
// nothing to link. The Finch side is lib/finch/bundle.fch.
//
//     char dir[PATH_MAX], icon[PATH_MAX], name[256];
//     if (schos_bundle_path(dir, sizeof dir) == 0) ...         /X/Y.app
//     schos_bundle_resource("Files.png", icon, sizeof icon);    .../Contents/Resources/Files.png
//     schos_bundle_info("CFBundleName", name, sizeof name);     a <string> value
//     schos_bundle_info_at("/System/Applications/Terminal.app", "CFBundleIconFile", ...)
//
// Each returns 0, or -1 when there is no bundle, no such resource or no such
// key. The bundle is found by walking up from /proc/self/exe to the first
// folder ending in .app that has Contents/Info.plist; failing that, from
// SCHOS_BUNDLE, which `open` sets.
//
// schos_bundle_info reads XML property lists -- what SchOS's bundles carry --
// and string values only. For anything else (OpenStep or binary plists,
// arrays, numbers), the Finch module reads all three forms.
//
// A bundle's private libraries go in Contents/Frameworks/, found by linking
// with  -Wl,-rpath,'$ORIGIN/../Frameworks'  (musl's loader honours $ORIGIN).
// See docs/architecture/bundles.md.

#ifndef SCHOS_BUNDLE_H
#define SCHOS_BUNDLE_H

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/stat.h>

static int
schos__isfile(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0;
}

static int
schos__join(char *out, size_t cap, const char *a, const char *b)
{
    int n = snprintf(out, cap, "%s/%s", a, b);
    return n < 0 || (size_t)n >= cap ? -1 : 0;
}

// The bundle this program is in: its folder, without a trailing slash.
static int
schos_bundle_path(char *out, size_t cap)
{
    char p[4096], probe[4200];
    ssize_t n = readlink("/proc/self/exe", p, sizeof p - 1);

    if (n > 0) {
        p[n] = 0;
        for (char *s = strrchr(p, '/'); s && s != p; s = strrchr(p, '/')) {
            *s = 0;
            size_t len = strlen(p);
            if (len > 4 && strcmp(p + len - 4, ".app") == 0 &&
                schos__join(probe, sizeof probe, p, "Contents/Info.plist") == 0 &&
                schos__isfile(probe)) {
                if (len + 1 > cap)
                    return -1;
                memcpy(out, p, len + 1);
                return 0;
            }
        }
    }
    const char *env = getenv("SCHOS_BUNDLE");
    if (env && *env && strlen(env) + 1 <= cap) {
        strcpy(out, env);
        return 0;
    }
    return -1;
}

// A file in the bundle's Contents/Resources, if it is there.
static int
schos_bundle_resource(const char *name, char *out, size_t cap)
{
    char dir[4096], res[4200];
    if (schos_bundle_path(dir, sizeof dir) < 0 ||
        schos__join(res, sizeof res, dir, "Contents/Resources") < 0 ||
        schos__join(out, cap, res, name) < 0)
        return -1;
    return schos__isfile(out) ? 0 : -1;
}

// The <string> value of `key` in the Info.plist of the bundle at `dir` -- any
// bundle, not only this program's (Files reads other applications' icons with
// it). Entities decoded.
static int
schos_bundle_info_at(const char *dir, const char *key, char *out, size_t cap)
{
    char plist[4200], want[300];
    if (schos__join(plist, sizeof plist, dir, "Contents/Info.plist") < 0)
        return -1;
    FILE *f = fopen(plist, "r");
    if (!f)
        return -1;
    char *text = 0;
    size_t len = 0, got;
    char chunk[4096];
    while ((got = fread(chunk, 1, sizeof chunk, f)) > 0) {
        char *t = realloc(text, len + got + 1);
        if (!t) { free(text); fclose(f); return -1; }
        text = t;
        memcpy(text + len, chunk, got);
        len += got;
    }
    fclose(f);
    if (!text)
        return -1;
    text[len] = 0;

    int r = -1;
    snprintf(want, sizeof want, "<key>%s</key>", key);
    char *k = strstr(text, want);
    if (k) {
        char *v = k + strlen(want);
        while (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\r')
            v++;
        if (strncmp(v, "<string>", 8) == 0) {
            v += 8;
            char *end = strstr(v, "</string>");
            if (end) {
                size_t o = 0;
                for (char *c = v; c < end && o + 1 < cap; c++) {
                    if (*c == '&') {
                        static const struct { const char *e; char ch; } ents[] = {
                            { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' },
                            { "&quot;", '"' }, { "&apos;", '\'' } };
                        size_t i;
                        for (i = 0; i < sizeof ents / sizeof ents[0]; i++)
                            if (strncmp(c, ents[i].e, strlen(ents[i].e)) == 0) {
                                out[o++] = ents[i].ch;
                                c += strlen(ents[i].e) - 1;
                                break;
                            }
                        if (i < sizeof ents / sizeof ents[0])
                            continue;
                    }
                    out[o++] = *c;
                }
                out[o] = 0;
                r = 0;
            }
        }
    }
    free(text);
    return r;
}

// The same, in this program's own bundle.
static int
schos_bundle_info(const char *key, char *out, size_t cap)
{
    char dir[4096];
    if (schos_bundle_path(dir, sizeof dir) < 0)
        return -1;
    return schos_bundle_info_at(dir, key, out, cap);
}

#endif
