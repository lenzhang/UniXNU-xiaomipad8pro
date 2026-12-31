// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The log of piano-pen-pair: every line to stdout and to a file that outlives the run. Callers give no address, no name of another device,
// no value read from a characteristic and of an error only its domain and code. A run without an "exit:" line was killed or crashed.
#pragma once
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

enum { kPenLogBytes = 512 * 1024 };     // then the file becomes PianoPenPair.old.log

static NSString *penLogPath;
static int penLogFile = -1;
static bool penLeaving;

static void say(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);
static void say(NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    NSString *text = [[NSString alloc] initWithFormat:format arguments:arguments];
    va_end(arguments);
    struct timeval now;
    struct tm local;
    char stamp[32], zone[8];
    gettimeofday(&now, NULL);
    localtime_r(&now.tv_sec, &local);
    strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%S", &local);
    strftime(zone, sizeof zone, "%z", &local);
    NSString *line = [NSString stringWithFormat:@"%s.%03d%s [%d] %@\n", stamp, (int)(now.tv_usec / 1000), zone, getpid(), text];
    fputs(line.UTF8String, stdout);
    if (penLogFile >= 0 && write(penLogFile, line.UTF8String, strlen(line.UTF8String)) < 0) penLogFile = -1;
}

static void penLogAtExit(void) {
    if (!penLeaving) say(@"exit: reason=unexpected, not through this program's own way out");
}

static void penLogOpen(NSString *directory) {
    [NSFileManager.defaultManager createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil error:NULL];
    penLogPath = [directory stringByAppendingPathComponent:@"PianoPenPair.log"];
    const char *path = penLogPath.fileSystemRepresentation;
    struct stat file;
    if (!lstat(path, &file) && file.st_size > kPenLogBytes)
        rename(path, [directory stringByAppendingPathComponent:@"PianoPenPair.old.log"].fileSystemRepresentation);
    penLogFile = open(path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
    atexit(penLogAtExit);
}

// The only way out of a run.
static void penLeave(int code, NSString *reason) {
    say(@"exit: code=%d reason=%@", code, reason);
    penLeaving = true;
    exit(code);
}
