// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Stands in for piano-facecam in face_host_test: the file "scene" beside it says what is in front of the camera; it notes each start in "runs".
#include <fcntl.h>
#include <stdio.h>
#include <sys/event.h>
#include <unistd.h>
#include <fstream>
#include "../FaceCore.h"
using namespace piano_face;

extern char **environ;

static void put(uint32_t kind, const void *body, size_t size, const void *more = nullptr, size_t moreSize = 0, uint32_t magic = kPacketMagic) {
    const PacketHead h = {magic, kind, uint32_t(size + moreSize)};
    if (write(0, &h, sizeof(h)) < 0 || (size && write(0, body, size) < 0) || (moreSize && write(0, more, moreSize) < 0)) _exit(0);
}

static void look(int who, Look what = Look::Good) {   // who: 0 the owner, others strangers
    LookPacket p = {uint32_t(what), 2, {}};
    static int n = 0;
    p.embedding[size_t(who)] = 5, p.embedding[100 + size_t(n++ % 7)] = 1;   // not normalised, and never twice the same
    put(kPacketLook, &p, sizeof(p));
}

static void preview() {
    const PreviewPacket p = {4, 2, uint32_t(Look::Good), 0.25f, 0.25f, 0.5f, 0.5f};
    uint8_t rgb[24];
    for (size_t i = 0; i < sizeof(rgb); ++i) rgb[i] = uint8_t(i == 3 ? '\n' : i);
    put(kPacketPreview, &p, sizeof(p), rgb, sizeof(rgb));
}

// One picture's time, 30 a second. usleep() takes 150 ms instead of 33 on a Mac that saves power on background work; a critical timer does not.
static void picture() {
    static const int queue = kqueue();
    struct kevent64_s timer, fired;
    EV_SET64(&timer, 1, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_USECONDS | NOTE_CRITICAL, 33000, 0, 0, 0);
    (void)kevent64(queue, &timer, 1, &fired, 1, 0, nullptr);
}

int main(int, char **argv) {
    const std::string dir = std::string(argv[0]).substr(0, std::string(argv[0]).rfind('/') + 1);
    std::string scene;
    std::ifstream(dir + "scene") >> scene;
    int open = 0;
    for (int fd = 3; fd < 256; ++fd) open += fcntl(fd, F_GETFD) >= 0;
    std::ofstream(dir + "runs", std::ios::app) << argv[1] << ' ' << argv[2] << ' ' << getpid() << ' ' << open << ' ' << (*environ ? 1 : 0) << '\n';
    if (scene == "dead") return 1;
    if (scene == "never") pause();
    if (scene == "broken") {
        const uint32_t why = 2;
        put(kPacketError, &why, sizeof(why));
        return 1;
    }
    if (scene == "early") look(0), look(0), look(0);   // before the camera is said to run
    put(kPacketStarted, nullptr, 0);
    if (scene == "hang") pause();
    if (scene == "garbage") put(kPacketLook, "12345678", 8, nullptr, 0, 0x12345678), pause();
    if (scene == "huge") {
        const PacketHead h = {kPacketMagic, kPacketPreview, 0x7fffffff};
        (void)!write(0, &h, sizeof(h));
        pause();
    }
    for (int i = 0;; ++i) {
        if (scene == "me") look(0);
        else if (scene == "stranger") look(1);
        else if (scene == "nobody") look(0, Look::None);
        else if (scene == "away") look(0, Look::Turned);
        else if (scene == "slow") { if (i > 20) look(0); }
        else if (scene == "two") look(i > 5), preview();   // somebody else takes over
        else if (scene == "enroll") look(0), preview();
        picture();
    }
}
