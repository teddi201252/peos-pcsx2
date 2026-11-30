// PCSX2's unit tests on PeOS (docs/pcsx2-port-plan.md, phase 3): runs every
// program in /pcsx2tests (common_test, core_test: GoogleTest), one after
// another, and prints PCSX2TESTS lines. A program passes with 0 and fails
// with anything else (a failed gtest case exits 1, a crash with the fault's
// code). Ends with PCSX2TESTS DONE PASS or FAIL. The gtest lines themselves
// ("[  PASSED  ] N tests", "[  FAILED  ] ...") are in the same log, and
// make test-pcsx2-unit checks them too. /tmp is made first (PeOS has none
// of its own).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <peos/peos.h>

#define DIR "/pcsx2tests"
#define MAX_TESTS 16

static int by_name(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

int main(void) {
    static char buf[PEOS_READDIR_MAX];
    static char *names[MAX_TESTS];
    peos_dir_iter_t it;
    int count = 0;
    if (peos_readdir_begin(DIR, strlen(DIR), buf, sizeof(buf), &it) < 0) {
        printf("PCSX2TESTS DONE FAIL (no %s)\n", DIR);
        return 1;
    }
    char name[256];
    while (count < MAX_TESTS && peos_readdir_next(&it, name, sizeof(name)) > 0) {
        size_t len = strlen(name);
        if (len == 0 || name[len - 1] == '/') continue;
        names[count++] = strdup(name);
    }
    qsort(names, (size_t)count, sizeof(names[0]), by_name);
    (void)peos_mkdir_p("/tmp", 4);

    printf("PCSX2TESTS START %d programs\n", count);
    int passed = 0, failed = 0;
    double all0 = now_s();
    for (int i = 0; i < count; i++) {
        char path[300];
        snprintf(path, sizeof(path), DIR "/%s", names[i]);
        printf("PCSX2TESTS run %s\n", names[i]);
        double t0 = now_s();
        int64_t pid = peos_spawnv(path, strlen(path), "", -1, -1, -1);
        int status = -1;
        if (pid > 0) (void)peos_waitpid((uint64_t)pid, &status);
        double secs = now_s() - t0;
        if (pid > 0 && status == 0) {
            passed++;
            printf("PCSX2TESTS ok %s (%.1f s)\n", names[i], secs);
        } else {
            failed++;
            if (pid <= 0) printf("PCSX2TESTS FAIL %s (not started)\n", names[i]);
            else printf("PCSX2TESTS FAIL %s (%.1f s, exit %d)\n", names[i], secs, status);
        }
    }
    printf("PCSX2TESTS DONE %s (%d passed, %d failed, %.0f s)\n", failed || count == 0 ? "FAIL" : "PASS", passed,
           failed, now_s() - all0);
    return failed || count == 0 ? 1 : 0;
}
