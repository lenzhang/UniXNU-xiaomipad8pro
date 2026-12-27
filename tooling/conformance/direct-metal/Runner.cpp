// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4 tests/metal/conformance/Runner.cpp
#include "Runner.h"

#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

namespace {

struct Stream {
    int descriptor;
    std::string text = {};
    bool drain() {                                         // false at its end
        char bytes[4096];
        ssize_t count = read(descriptor, bytes, sizeof bytes);
        if (count > 0) text.append(bytes, size_t(count));
        return count > 0;
    }
};

std::string lastLine(const std::string &text) {
    size_t end = text.find_last_not_of("\n ");
    if (end == std::string::npos) return "it says nothing";
    size_t start = text.find_last_of('\n', end);
    start = start == std::string::npos ? 0 : start + 1;
    return text.substr(start, end - start + 1);
}

time_t uptime() {                                          // which nobody sets while a case runs
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec;
}

bool closedPipe(int (&ends)[2]) {
    if (pipe(ends)) return false;
    for (int end : ends) fcntl(end, F_SETFD, FD_CLOEXEC);
    return true;
}

}  // namespace

Outcome judge(const std::string &reports, const std::string &output, int status, bool hung, int seconds) {
    std::string verdict, reason, support = "unqueried";
    auto note = [&](const std::string &text) {
        if (!reason.empty()) reason += "\n";
        reason += text;
    };
    int peers = 0;
    bool mismatch = false, malformed = false;
    for (size_t at = 0; at < reports.size();) {
        size_t end = reports.find('\0', at);
        if (end == std::string::npos || end == at) {
            malformed = true;
            break;
        }
        char kind = reports[at];
        std::string text = reports.substr(at + 1, end - at - 1);
        at = end + 1;
        if (!text.empty()) note(text);
        if (kind == AnswerYes) { support = "yes"; continue; }
        if (kind == AnswerNo) { support = "no"; continue; }
        if (kind == OptionalProbe) { support = "probe"; continue; }
        if (kind == Mismatched) { mismatch = true; continue; }
        if (kind == PeerStarted) { ++peers; continue; }
        if (kind == PeerFinished) { if (--peers < 0) malformed = true; continue; }
        if (!verdict.empty()) malformed = true;
        switch (kind) {
        case Passed: verdict = "ok"; break;
        case Unsupported:
            verdict = support == "no" || support == "probe" ? "unsupported" : "unexpected-refusal";
            malformed |= text.empty();
            break;
        case Refused: verdict = "unexpected-refusal"; break;
        case Failed: verdict = "fail"; break;
        case PeerCrashed: verdict = "crash"; break;
        case Unavailable: verdict = "unavailable"; break;
        default: malformed = true;
        }
    }
    if (hung) {
        note("no answer within " + std::to_string(seconds) + " s");
        verdict = "timeout";
    } else if (WIFSIGNALED(status)) {
        note(std::string("crashed: ") + strsignal(WTERMSIG(status)) + ": " + lastLine(output));
        verdict = "crash";
    } else if (malformed || verdict.empty()) {
        note(malformed ? "invalid or duplicate result" : "ended without a result: " + lastLine(output));
        verdict = "unavailable";
    } else if (verdict == "ok" || verdict == "unsupported") {
        if (peers || !WIFEXITED(status) || WEXITSTATUS(status)) {
            note(peers ? "missing partner result" : "unsuccessful child exit");
            verdict = "unavailable";
        } else if (mismatch) {
            verdict = "fail";
        }
    }
    return {verdict, reason, support};
}

void report(Report kind, const char *text) {
    std::string line = std::string(1, char(kind)) + text;
    if (write(reportDescriptor, line.c_str(), line.size() + 1) < 0) perror(line.c_str());
}

int spawn(const std::vector<std::string> &arguments, const std::vector<Descriptor> &descriptors, bool ownGroup, int *process) {
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    for (Descriptor one : descriptors) posix_spawn_file_actions_adddup2(&actions, one.given, one.as);
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    if (ownGroup) posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
    std::vector<char *> list;
    for (const std::string &argument : arguments) list.push_back(const_cast<char *>(argument.c_str()));
    list.push_back(nullptr);
    int error = posix_spawn(process, list[0], &actions, &attributes, list.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    return error;
}

Outcome runApart(const std::vector<std::string> &arguments, int seconds) {
    int reports[2], output[2], process, status = 0;
    if (!closedPipe(reports)) return {"unavailable", strerror(errno)};
    if (!closedPipe(output)) {
        int error = errno;
        close(reports[0]);
        close(reports[1]);
        return {"unavailable", strerror(error)};
    }
    int error = spawn(arguments, {{output[1], STDOUT_FILENO}, {output[1], STDERR_FILENO}, {reports[1], reportDescriptor}}, true, &process);
    close(reports[1]);
    close(output[1]);
    if (error) {
        close(reports[0]);
        close(output[0]);
        return {"unavailable", strerror(error)};
    }

    Stream streams[] = {{reports[0]}, {output[0]}};
    const time_t deadline = uptime() + seconds;
    bool ended = false;
    while (!ended && uptime() < deadline) {
        pollfd waits[] = {{streams[0].descriptor, POLLIN, 0}, {streams[1].descriptor, POLLIN, 0}};
        if (poll(waits, 2, 50) > 0)
            for (int i = 0; i < 2; i++)
                if (waits[i].revents && !streams[i].drain()) streams[i].descriptor = -1;   // which poll passes over
        ended = waitpid(process, &status, WNOHANG) == process;
    }
    const bool hung = !ended;
    // The isolated case owns its group, including any outstanding partner.
    if (hung || WIFSIGNALED(status) || WEXITSTATUS(status)) kill(-process, SIGKILL);
    for (int i = 0; !ended && i < 50; i++) {               // one stuck in the kernel may outlast this
        usleep(100000);
        ended = waitpid(process, &status, WNOHANG) == process;
    }
    for (Stream &stream : streams) {
        if (stream.descriptor < 0) continue;
        fcntl(stream.descriptor, F_SETFL, O_NONBLOCK);
        while (stream.drain()) {}
    }
    close(reports[0]);
    close(output[0]);
    return judge(streams[0].text, streams[1].text, status, hung, seconds);
}
