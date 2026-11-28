// SPDX-License-Identifier: GPL-2.0-or-later
//
// acttest -- prove that schinit's socket activation works.
//
//     acttest serve        the job: started by schinitd on a connection
//     acttest PORT         the client: connect twice, check both answers
//
// As the job, it checks what docs/architecture/init.md promises a
// socket-activated job: LISTEN_FDS=1, LISTEN_PID naming this process, the
// socket's name in LISTEN_FDNAMES, and a listening socket at fd 3. It accepts
// one connection, writes "activated NAME PID", and exits -- so the second
// connection the client makes can only be answered if schinitd took the
// socket back when the job exited and started it again.
//
// musl rather than lib/: the native startup gives a program no environment,
// and the environment is the whole of the interface being tested.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int
serve(void)
{
    const char *fds = getenv("LISTEN_FDS");
    const char *pid = getenv("LISTEN_PID");
    const char *name = getenv("LISTEN_FDNAMES");
    char line[160];
    int c, n;

    if (!fds || strcmp(fds, "1") != 0 || !pid || atoi(pid) != getpid() || !name)
        return 1;
    c = accept(3, 0, 0);
    if (c < 0)
        return 1;
    n = snprintf(line, sizeof line, "activated %s %d\n", name, (int)getpid());
    if (write(c, line, n) != n)
        return 1;
    close(c);
    return 0;
}

// One connection; returns the pid the job reported, or -1.
static int
ask(int port, char *name, int cap)
{
    struct sockaddr_in a;
    char buf[160];
    int fd, n = 0, r, pid = -1;

    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        perror("acttest: connect");
        return -1;
    }
    while (n < (int)sizeof buf - 1 && (r = read(fd, buf + n, sizeof buf - 1 - n)) > 0)
        n += r;
    close(fd);
    buf[n] = 0;
    char fmt[32];
    snprintf(fmt, sizeof fmt, "activated %%%ds %%d", cap - 1);
    if (sscanf(buf, fmt, name, &pid) != 2) {
        fprintf(stderr, "acttest: unexpected answer: %s\n", buf);
        return -1;
    }
    return pid;
}

int
main(int argc, char **argv)
{
    char n1[64], n2[64];
    int port, p1, p2;

    if (argc == 2 && strcmp(argv[1], "serve") == 0)
        return serve();
    if (argc != 2 || (port = atoi(argv[1])) <= 0) {
        fprintf(stderr, "usage: acttest serve | acttest PORT\n");
        return 2;
    }
    p1 = ask(port, n1, sizeof n1);
    if (p1 < 0)
        return 1;
    printf("acttest: first connection answered by %s, pid %d\n", n1, p1);
    p2 = ask(port, n2, sizeof n2);
    if (p2 < 0)
        return 1;
    printf("acttest: second connection answered by %s, pid %d\n", n2, p2);
    if (p1 == p2 || strcmp(n1, n2) != 0) {
        printf("acttest: FAIL, the job was not started again\n");
        return 1;
    }
    printf("acttest: PASS\n");
    return 0;
}
