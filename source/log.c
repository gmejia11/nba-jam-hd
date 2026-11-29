/**
 * @file log.c
 * @brief Thread-safe logging subsystem implementation.
 */
#include <psp2/kernel/processmgr.h>
#include <psp2/rtc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "log.h"

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <pthread.h>

// Two modes, chosen at start-up:
//  - normal: the log file stays open, INFO/WARN/ERROR only, nothing mirrored to stdout;
//  - debug (DATA_PATH "debug.txt" exists, or -DDEBUG_LOADER): everything incl. l_debug, and each line is
//    appended with open/write/close so it reaches the disk even if the process dies right after.
static char log_path[128];
static int log_ok, log_fd = -1;
int log_debug_mode;
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;

void log_open(const char *path) {
    snprintf(log_path, sizeof(log_path), "%s", path);
#ifdef DEBUG_LOADER
    log_debug_mode = 1;
#else
    log_debug_mode = sceIoGetstat(DATA_PATH "debug.txt", &(SceIoStat){0}) >= 0;
#endif
    SceUID fd = sceIoOpen(log_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    log_ok = fd >= 0;
    if (fd < 0)
        printf("[-] Failed to open log file at %s\n", path);
    else if (log_debug_mode)
        sceIoClose(fd);
    else
        log_fd = fd;
}

static void log_write(const char *line, int len) {
    if (!log_ok)
        return;
    if (log_fd >= 0) {
        sceIoWrite(log_fd, line, len);
        return;
    }
    SceUID fd = sceIoOpen(log_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, line, len);
        sceIoClose(fd);
    }
}

static void log_v(const char *level, const char *fmt, va_list ap) {
    char buf[1024];
    vsnprintf(buf, sizeof(buf), fmt, ap);

    SceDateTime t;
    sceRtcGetCurrentClockLocalTime(&t);
    char time_str[32];
    snprintf(time_str, sizeof(time_str), "%02d:%02d:%02d.%03d",
             t.hour, t.minute, t.second, t.microsecond / 1000);

    char line[1200];
    int len = snprintf(line, sizeof(line), "[%s] [%s] %s\n", time_str, level, buf);
    if (len > (int)sizeof(line) - 1)
        len = sizeof(line) - 1;
    pthread_mutex_lock(&log_lock);
    if (log_debug_mode)
        printf("%s", line);
    log_write(line, len);
    pthread_mutex_unlock(&log_lock);
}

void l_info(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_v("INFO", fmt, ap);
    va_end(ap);
}

void l_warn(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_v("WARN", fmt, ap);
    va_end(ap);
}

void l_error(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_v("ERROR", fmt, ap);
    va_end(ap);
}

void fatal_error(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_v("FATAL", fmt, ap);
    va_end(ap);
    sceKernelExitProcess(1);
    while (1) {}
}

void l_debug(const char *fmt, ...) {
    if (!log_debug_mode)
        return;
    va_list ap;
    va_start(ap, fmt);
    log_v("DEBUG", fmt, ap);
    va_end(ap);
}
