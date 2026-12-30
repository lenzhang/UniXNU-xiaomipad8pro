// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
//
// What the login plugin and piano-unlock-ctl share as clients of piano-unlockd: the socket round trip, and the account names
// the login screen can offer when the daemon cannot name one.

#pragma once

#import <Foundation/Foundation.h>

#include <pwd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <string>
#include <vector>

#include "PianoUnlockCore.h"

namespace piano_unlock_client {

#ifndef PIANO_UNLOCK_SOCKET_DIR   // the host test has its own daemon
#define PIANO_UNLOCK_SOCKET_DIR "/var/run"
#endif
static constexpr const char *kSocketPaths[] = {PIANO_UNLOCK_SOCKET_DIR "/piano-unlock.sock",
                                               PIANO_UNLOCK_SOCKET_DIR "/com.unixnu.piano-unlock.sock"};
static constexpr size_t kMaxReply = 16384u;

inline int connectDaemon(int timeoutSec) {
    for (const char *path : kSocketPaths) {
        const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        struct timeval tv = {timeoutSec, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        struct sockaddr_un addr = {};
        addr.sun_family = AF_UNIX;
        strlcpy(addr.sun_path, path, sizeof(addr.sun_path));
        if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0) return fd;
        close(fd);
    }
    return -1;
}

// One request, one line back. False unless the whole line came: a reply that was cut short answers nothing.
inline bool rpc(const std::string &request, std::string &reply, int timeoutSec) {
    piano_unlock::secureZeroString(reply);
    const int fd = connectDaemon(timeoutSec);
    if (fd < 0) return false;

    std::string line;
    line.reserve(request.size() + 1u);
    line.append(request).push_back('\n');
    size_t off = 0;
    while (off < line.size()) {
        const ssize_t w = write(fd, line.data() + off, line.size() - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        off += static_cast<size_t>(w);
    }
    const bool sent = off == line.size();
    piano_unlock::secureZeroString(line);

    char buf[2048];
    reply.reserve(kMaxReply + sizeof(buf));
    bool whole = false;
    while (sent && !whole && reply.size() < kMaxReply) {
        const ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        reply.append(buf, static_cast<size_t>(n));
        whole = std::memchr(buf, '\n', static_cast<size_t>(n)) != nullptr;
    }
    piano_unlock::secureZero(buf, sizeof(buf));
    close(fd);
    if (!whole) piano_unlock::secureZeroString(reply);
    return whole;
}

// The people's accounts of this Mac, lowest uid first.
inline std::vector<std::string> loginAccounts() {
    std::vector<std::pair<uid_t, std::string>> found;
    setpwent();
    while (const struct passwd *pw = getpwent()) {
        if (pw->pw_uid < 501u || pw->pw_uid >= 60000u || !pw->pw_name || !pw->pw_name[0] || pw->pw_name[0] == '_') continue;
        const std::string shell = pw->pw_shell ? pw->pw_shell : "";
        if (shell == "/usr/bin/false" || shell == "/sbin/nologin") continue;
        found.emplace_back(pw->pw_uid, pw->pw_name);
    }
    endpwent();
    std::sort(found.begin(), found.end());
    std::vector<std::string> names;
    for (const auto &f : found) {
        if (std::find(names.begin(), names.end(), f.second) == names.end()) names.push_back(f.second);
    }
    return names;
}

// Whose password to ask for: who is at the console, else who logged in last, else the first account.
inline std::string defaultLoginUser() {
    struct stat st = {};
    if (stat("/dev/console", &st) == 0 && st.st_uid >= 501u) {
        const struct passwd *pw = getpwuid(st.st_uid);
        if (pw && pw->pw_name && pw->pw_name[0]) return pw->pw_name;
    }
    @autoreleasepool {
        NSDictionary *d = [NSDictionary dictionaryWithContentsOfFile:@"/Library/Preferences/com.apple.loginwindow.plist"];
        NSString *last = d[@"lastUserName"];
        if ([last isKindOfClass:[NSString class]] && last.length > 0 && getpwnam(last.UTF8String)) return last.UTF8String;
    }
    const std::vector<std::string> names = loginAccounts();
    return names.empty() ? "macos" : names.front();
}

} // namespace piano_unlock_client
