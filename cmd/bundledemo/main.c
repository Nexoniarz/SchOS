// SPDX-License-Identifier: GPL-2.0-or-later
//
// BundleDemo -- checks the bundle API (<schos/bundle.h>) and a bundle's private
// libraries on SchOS. Installed as /usr/lib/schos/tests/BundleDemo.app; run it
// with `open -W /usr/lib/schos/tests/BundleDemo.app` or straight from its
// Contents/MacOS. It finds its own bundle, one of its resources and its name,
// and calls into Contents/Frameworks/libgreet.so, which it can only find through
// its rpath of $ORIGIN/../Frameworks. Prints what it found, exits 0 if all of
// it worked.
#include <stdio.h>
#include <string.h>
#include <schos/bundle.h>

const char *greet(void);   // Contents/Frameworks/libgreet.so

int
main(void)
{
    char dir[4096], res[4200], name[256];
    int bad = 0;

    if (schos_bundle_path(dir, sizeof dir) == 0)
        printf("bundle    %s\n", dir);
    else { printf("bundle    NOT FOUND\n"); bad++; }
    if (schos_bundle_resource("hello.txt", res, sizeof res) == 0)
        printf("resource  %s\n", res);
    else { printf("resource  NOT FOUND\n"); bad++; }
    if (schos_bundle_info("CFBundleName", name, sizeof name) == 0)
        printf("name      %s\n", name);
    else { printf("name      NOT FOUND\n"); bad++; }
    if (schos_bundle_info("NoSuchKey", name, sizeof name) == 0) {
        printf("a missing key was found\n");
        bad++;
    }
    printf("framework %s\n", greet());
    printf("%s\n", bad ? "FAILED" : "ok");
    return bad ? 1 : 0;
}
