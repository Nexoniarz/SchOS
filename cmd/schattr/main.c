// schattr -- attach metadata to files, and ask the filesystem about it.
//
//   schattr set   <file> <name> <value>   attach a value
//   schattr get   <file> <name>           read it back
//   schattr rm    <file> <name>           remove it
//   schattr index <name>                  start indexing that attribute
//   schattr find  <name> <value>          every object carrying that value
//
// `find` is the point of the rest. Without an index it is refused rather than
// answered by walking every file, because a query that silently degrades into a
// full scan is worse than one that says it cannot help: the first teaches you to
// use it on a filesystem where it will not scale.
//
// Indexing covers values written *after* the index is declared. There is no
// reindexing pass, so declare the index first.
//
// Names are Linux's extended attribute names, so they live in a namespace. A
// name given without one -- `tag` -- is `user.tag`, the namespace for things
// people attach to their own files, and that is the name getfattr shows.

#include "core/types.h"
#include "uapi/user.h"

static void
puts_(const char *s)
{
    int n = 0;
    while (s[n]) n++;
    write(1, (void *)s, n);
}

static void
putn_(unsigned long long v)
{
    char buf[24];
    int i = 0;
    if (v == 0) { write(1, "0", 1); return; }
    while (v > 0 && i < (int)sizeof(buf)) { buf[i++] = '0' + (int)(v % 10); v /= 10; }
    while (i--) write(1, &buf[i], 1);
}

static int
streq(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

// `tag` -> `user.tag`; a name that already has a namespace is left alone.
static const char *
qualify(const char *name, char *buf, int cap)
{
    for (const char *p = name; *p; p++)
        if (*p == '.')
            return name;
    static const char ns[] = "user.";
    int i = 0;
    for (; ns[i]; i++) buf[i] = ns[i];
    for (int j = 0; name[j] && i < cap - 1; j++) buf[i++] = name[j];
    buf[i] = 0;
    return buf;
}

int
main(int argc, char *argv[])
{
    if (argc < 2) {
        puts_("usage: schattr set|get|rm <file> <name> [value]\n");
        puts_("       schattr index <name>\n");
        puts_("       schattr find <name> <value>\n");
        exit();
    }

    char qbuf[256];
    if ((streq(argv[1], "set") || streq(argv[1], "get") || streq(argv[1], "rm"))
        && argc >= 4)
        argv[3] = (char *)qualify(argv[3], qbuf, sizeof(qbuf));
    else if ((streq(argv[1], "index") || streq(argv[1], "find")) && argc >= 3)
        argv[2] = (char *)qualify(argv[2], qbuf, sizeof(qbuf));

    if (streq(argv[1], "set") && argc == 5) {
        int len = 0;
        while (argv[4][len]) len++;
        if (setxattr(argv[2], argv[3], argv[4], len, 0) < 0) {
            puts_("schattr: set failed\n");
            exit();
        }
        exit();
    }

    if (streq(argv[1], "get") && argc == 4) {
        // As large as a value can be (XATTR_SIZE_MAX), and static: it is
        // too big for a stack.
        static char val[65536 + 1];
        int n = getxattr(argv[2], argv[3], val, sizeof(val) - 1);
        if (n < 0) {
            puts_("schattr: no such attribute\n");
            exit();
        }
        val[n] = '\0';
        puts_(val);
        puts_("\n");
        exit();
    }

    if (streq(argv[1], "rm") && argc == 4) {
        if (removexattr(argv[2], argv[3]) < 0) {
            puts_("schattr: remove failed\n");
            exit();
        }
        exit();
    }

    if (streq(argv[1], "index") && argc == 3) {
        if (schfs_index(argv[2]) < 0) {
            puts_("schattr: could not create the index\n");
            exit();
        }
        puts_("schattr: indexing "); puts_(argv[2]);
        puts_(" from now on\n");
        exit();
    }

    if (streq(argv[1], "find") && argc == 4) {
        unsigned long long ids[64];
        int n = schfs_query(argv[2], argv[3], ids, 64);
        if (n < 0) {
            puts_("schattr: no index on "); puts_(argv[2]);
            puts_(" -- declare one with `schattr index` first\n");
            exit();
        }
        putn_((unsigned long long)n);
        puts_(n == 1 ? " object:\n" : " objects:\n");
        for (int i = 0; i < n; i++) {
            puts_("  #");
            putn_(ids[i]);
            puts_("\n");
        }
        exit();
    }

    puts_("schattr: bad usage\n");
    exit();
}
