// shmtest -- prove that shared memory is actually shared, and that a
// file-backed mmap returns the file.
//
// Both of these are things you cannot check by reading a return value. shmget
// and shmat returned -ENOSYS until now, and mmap of a file "succeeded" while
// handing back zeroed anonymous pages -- a lie that looks exactly like
// success. The only convincing test is for one process to write and a
// different one to read.
//
//   shmtest        run every check
//
// Also the page cache: a writable shared mapping of a file is the file.
//
// Prints one line per check, and a final verdict a script can grep for.

#include "core/types.h"
#include "uapi/user.h"
#include "uapi/fcntl.h"

#define PROT_READ  0x1
#define PROT_WRITE 0x2
#define MAP_PRIVATE 0x02
#define MAP_SHARED  0x01
#define IPC_PRIVATE 0
#define IPC_CREAT   01000

static int failures;

static void
puts_(const char *s)
{
    int n = 0;
    while (s[n]) n++;
    write(1, (void*)s, n);
}

static void
check(int ok, const char *what)
{
    puts_(ok ? "  [ok] " : "  FAIL: ");
    puts_(what);
    puts_("\n");
    if (!ok) failures++;
}

int
main(void)
{
    // --- shared memory ----------------------------------------------------
    int id = shmget(IPC_PRIVATE, 8192, IPC_CREAT | 0600);
    check(id >= 0, "shmget created a segment");
    if (id < 0) { puts_("shmtest: FAILED\n"); return 1; }

    char *p = shmat(id, 0, 0);
    check((long)p > 0, "shmat mapped it");
    if ((long)p <= 0) { puts_("shmtest: FAILED\n"); return 1; }

    // A fresh segment must be zeroed, or it leaks whatever the previous
    // tenant left in those pages to whoever gets them next.
    int zeroed = 1;
    for (int i = 0; i < 8192; i++)
        if (p[i] != 0) { zeroed = 0; break; }
    check(zeroed, "a new segment reads as zeros");

    p[0] = 'P';
    p[1] = 0;

    int pid = fork();
    if (pid == 0) {
        // The child inherited the attachment through fork. If the pages had
        // been copied instead of shared, the parent would never see this.
        p[0] = 'C';
        p[100] = 'X';
        exit();
    }
    wait();

    check(p[0] == 'C',   "a write by the child is visible in the parent");
    check(p[100] == 'X', "and so is one further into the segment");

    // --- file-backed mmap --------------------------------------------------
    // Written and compared through one constant, and never by hand-counted
    // offsets. Those offsets used to spell out SCHUNIX-MMAP-OK a character at a
    // time -- m[3]=='U' and m[14]=='K' -- with the length 15 written out
    // separately. Renaming the marker to SCHOS shortened it to 13 and left both
    // behind: the write ran two bytes off the end of the literal and the
    // compare read past the data, which failed a file-backed mmap that was
    // working correctly.
    static const char MARK[] = "SCHOS-MMAP-OK";
    const int MARKLEN = (int)(sizeof(MARK) - 1);

    int fd = open("/tmp/shmtest.dat", O_CREATE | O_RDWR);
    check(fd >= 0, "created a file to map");
    if (fd >= 0) {
        write(fd, MARK, MARKLEN);
        close(fd);
    }

    fd = open("/tmp/shmtest.dat", O_RDONLY);
    if (fd >= 0) {
        char *m = mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
        int ok = ((long)m > 0);
        for (int i = 0; ok && i < MARKLEN; i++)
            ok = (m[i] == MARK[i]);
        check(ok, "mmap of a file returns the file, not zeros");
        close(fd);
    } else {
        check(0, "mmap of a file returns the file, not zeros");
    }

    // --- the page cache ----------------------------------------------------
    // A writable MAP_SHARED mapping of a file is the file's own pages
    // (kernel/fs/pagecache.c): stores reach the file, another process mapping
    // it sees them at once, and write() shows through an existing mapping.
    fd = open("/tmp/shmtest.dat", O_RDWR);
    if (fd >= 0) {
        char *m = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        check((long)m > 0, "writable MAP_SHARED on a file is allowed");
        if ((long)m > 0) {
            m[0] = 'S'; m[1] = 'H';
            // A second process, its own mapping of the same file.
            int pid = fork();
            if (pid == 0) {
                int cfd = open("/tmp/shmtest.dat", O_RDWR);
                char *cm = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, cfd, 0);
                // Answers through the mapping: '!' only if it saw ours.
                if ((long)cm > 0 && cm[0] == 'S' && cm[1] == 'H')
                    cm[2] = '!';
                exit();
            }
            wait();
            check(m[2] == '!', "another process's mapping sees our stores, and we see its");

            // write() through the descriptor shows in the mapping.
            lseek(fd, 3, 0);
            write(fd, "W", 1);
            check(m[3] == 'W', "write() shows through an existing mapping");

            munmap(m, 4096);
            char buf[8] = {0};
            lseek(fd, 0, 0);
            read(fd, buf, 4);
            check(buf[0] == 'S' && buf[1] == 'H' && buf[2] == '!' && buf[3] == 'W',
                  "after munmap, read() returns what the mapping stored");
        }

        // A private mapping's stores are its own.
        char *pm = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
        if ((long)pm > 0) {
            pm[0] = 'p';
            munmap(pm, 4096);
        }
        char c = 0;
        lseek(fd, 0, 0);
        read(fd, &c, 1);
        check((long)pm > 0 && c == 'S', "a private mapping's stores stay private");
        close(fd);
    }

    // read() into a mapping the program made read-only is a bad address, as on
    // Linux -- it used to go through, into a private copy -- and the shared
    // page, the mapping and the file are all left as they were.
    fd = open("/tmp/shmtest.dat", O_RDONLY);
    int src = open("/tmp/shmtest.src", O_CREATE | O_RDWR);
    if (fd >= 0 && src >= 0) {
        write(src, "XXXX", 4);
        lseek(src, 0, 0);
        char *ro = mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
        char first = (long)ro > 0 ? ro[0] : 0;      // faulted in: the cached page
        int n = (long)ro > 0 ? read(src, ro, 4) : -1;
        check(first == 'S' && n == -14 && ro[0] == 'S',
              "read() into a read-only mapping is EFAULT, and writes nothing");
        char *again = mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
        check((long)again > 0 && again[0] == 'S',
              "and the page every process shares is untouched");
        char c = 0;
        lseek(fd, 0, 0);
        read(fd, &c, 1);
        check(c == 'S', "and not into the file");
        close(src);
        close(fd);
    }

    // And a structure a syscall fills -- fstat's -- in read-only memory: EFAULT
    // too, not a write the program forbade.
    {
        char *rop = mmap(0, 4096, PROT_READ, MAP_PRIVATE | 0x20 /* MAP_ANONYMOUS */, -1, 0);
        int sfd = open("/tmp/shmtest.dat", O_RDONLY);
        int r = ((long)rop > 0 && sfd >= 0) ? fstat(sfd, (void *)rop) : -1;
        check(r == -14, "fstat() into read-only memory is EFAULT");
        // And into memory that is writable, still fine.
        char *rwp = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | 0x20, -1, 0);
        int r2 = ((long)rwp > 0 && sfd >= 0) ? fstat(sfd, (void *)rwp) : -1;
        check(r2 == 0, "fstat() into writable memory still works");
        if (sfd >= 0)
            close(sfd);
    }

    // Read-only, the descriptor cannot be mapped for writing, shared.
    fd = open("/tmp/shmtest.dat", O_RDONLY);
    if (fd >= 0) {
        void *m = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        check((long)m < 0, "writable MAP_SHARED through a read-only descriptor is refused");
        close(fd);
    }

    check(shmdt(p) == 0, "shmdt released the attachment");

    puts_(failures ? "shmtest: FAILED\n" : "shmtest: all checks passed\n");
    return failures ? 1 : 0;
}
