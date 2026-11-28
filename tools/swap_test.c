// SPDX-License-Identifier: GPL-2.0-or-later
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdatomic.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif

enum { PAGE = 4096, TEST_PAGES = 128 };
static volatile uint64_t *pages;
static pthread_barrier_t start;
static atomic_int sibling_verified;

static void
check(int ok, const char *message)
{
    if (!ok) {
        fprintf(stderr, "swap-test: %s failed\n", message);
        exit(1);
    }
}

static unsigned long
counter(const char *path, const char *key)
{
    FILE *file = fopen(path, "r");
    check(file != NULL, path);
    char line[128], name[64];
    unsigned long value;
    while (fgets(line, sizeof(line), file)) {
        if (sscanf(line, "%63s %lu", name, &value) == 2 && strcmp(key, name) == 0) {
            fclose(file);
            return value;
        }
    }
    fclose(file);
    check(0, key);
    return 0;
}

static unsigned long
swapout_count(void)
{
    return counter("/proc/vmstat", "pswpout");
}

static uint64_t
pattern(size_t i)
{
    return ((uint64_t)i + 1) * UINT64_C(0x9832f331e2a9d25d);
}

static void
fill(size_t n)
{
    for (size_t i = 0; i < n; i++)
        pages[i * PAGE / sizeof(*pages)] = pattern(i);
}

static void
verify(size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (pages[i * PAGE / sizeof(*pages)] != pattern(i)) {
            fprintf(stderr, "swap-test: data mismatch on page %zu\n", i);
            exit(1);
        }
}

static void
map_pages(size_t n)
{
    pages = mmap(NULL, n * PAGE, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    check(pages != MAP_FAILED, "mmap");
}

static void
pageout(size_t first, size_t n)
{
    void *addr = (char *)pages + first * PAGE;
    unsigned long before = swapout_count();
    check(madvise(addr, n * PAGE, MADV_PAGEOUT) == 0, "MADV_PAGEOUT");
    check(swapout_count() >= before + n, "explicit pageout count");
}

static void *
verify_thread(void *arg)
{
    pthread_barrier_wait(&start);
    verify(TEST_PAGES);
    if (arg)
        atomic_store(&sibling_verified, 1);
    return NULL;
}

static void
explicit_checks(void)
{
    size_t len = TEST_PAGES * PAGE;
    map_pages(TEST_PAGES);
    fill(TEST_PAGES);
    pageout(0, TEST_PAGES);
    puts("swap-test: checking protection and fork");
    check(mprotect((void *)pages, PAGE, PROT_NONE) == 0, "mprotect PROT_NONE");
    check(mprotect((void *)pages, PAGE, PROT_READ) == 0, "mprotect PROT_READ");

    pid_t child = fork();
    check(child >= 0, "fork");
    if (child == 0) {
        verify(TEST_PAGES);
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && status == 0, "fork data");

    unsigned long before = counter("/proc/vmstat", "pswpin");
    puts("swap-test: checking concurrent faults");
    pthread_t reader;
    check(pthread_barrier_init(&start, NULL, 2) == 0, "barrier init");
    check(pthread_create(&reader, NULL, verify_thread, &reader) == 0, "pthread_create");
    verify_thread(NULL);
    while (!atomic_load(&sibling_verified))
        sched_yield();
    pthread_barrier_destroy(&start);
    check(counter("/proc/vmstat", "pswpin") == before + TEST_PAGES, "concurrent fault count");

    puts("swap-test: checking kernel copies and discarded slots");
    int fd[2];
    uint64_t word;
    check(pipe(fd) == 0, "pipe");
    pageout(0, 1);
    check(write(fd[1], (void *)pages, sizeof(word)) == sizeof(word), "swapped pipe write");
    check(read(fd[0], &word, sizeof(word)) == sizeof(word) && word == pattern(0), "pipe data");
    pageout(1, 1);
    void *dst = (char *)pages + PAGE;
    check(write(fd[1], &word, sizeof(word)) == sizeof(word), "pipe refill");
    check(read(fd[0], dst, sizeof(word)) == sizeof(word), "swapped pipe read");
    check(*(volatile uint64_t *)dst == word, "pipe destination");
    close(fd[0]);
    close(fd[1]);

    pageout(2, 1);
    dst = (char *)pages + 2 * PAGE;
    unsigned long free_before = counter("/proc/meminfo", "SwapFree:");
    check(madvise(dst, PAGE, MADV_DONTNEED) == 0, "swapped MADV_DONTNEED");
    check(counter("/proc/meminfo", "SwapFree:") == free_before + PAGE / 1024, "discard slot");
    check(*(volatile uint64_t *)dst == 0, "discarded page contents");

    pageout(3, 1);
    free_before = counter("/proc/meminfo", "SwapFree:");
    check(munmap((char *)pages + 3 * PAGE, PAGE) == 0, "swapped munmap");
    check(counter("/proc/meminfo", "SwapFree:") == free_before + PAGE / 1024, "unmap slot");
    check(munmap((void *)pages, len) == 0, "munmap");
}

static void
pressure_check(const char *device)
{
    size_t n = counter("/proc/meminfo", "MemFree:") / (PAGE / 1024) + 8192;
    unsigned long before = swapout_count();
    printf("swap-test: touching %zu pages under pressure\n", n);
    map_pages(n);
    fill(n);
    unsigned long written = swapout_count() - before;
    check(written >= 4096, "background reclaim under pressure");
    verify(n);
    printf("swap-test: verified %zu pages under pressure (%lu writes during fill)\n", n, written);
    check(munmap((void *)pages, n * PAGE) == 0, "pressure munmap");

    map_pages(TEST_PAGES);
    fill(TEST_PAGES);
    pageout(0, TEST_PAGES);
    check(swapoff(device) == 0, "swapoff with live entries");
    verify(TEST_PAGES);
}

static void
hibernate_check(void)
{
    map_pages(TEST_PAGES);
    fill(TEST_PAGES);
    pageout(0, TEST_PAGES);
    puts("swap-test: pages on disk, hibernating");
    fflush(stdout);
    int fd = open("/sys/power/state", O_WRONLY);
    check(fd >= 0 && write(fd, "disk\n", 5) == 5, "hibernate");
    close(fd);
    verify(TEST_PAGES);
}

int
main(int argc, char **argv)
{
    check(argc == 2, "argument");
    if (strcmp(argv[1], "hibernate") == 0) {
        hibernate_check();
    } else {
        explicit_checks();
        pressure_check(argv[1]);
    }
    puts("swap-test: PASS");
    return 0;
}
