// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
//
// piano-facecam: the eyes of piano-unlockd's face unlock, alive only while one check or one enrolment runs. The service starts it, reads
// its packets (FaceCore.h) from the socket at descriptor 0 and kills it; the camera is off when this process is gone. It opens the
// front camera at the driver (PianoCamera's user client, root only), so no application is between the sensor and the comparison and no
// camera permission is involved; then it gives up root. It knows no template and no password, and writes no file.
//
//   piano-facecam check|enroll QUARTERS     (QUARTERS: how often the picture is first turned by 90 degrees; it tries the others itself)
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <thread>

#include "../../../../package/PianoCamera/CameraIsp.h"
#include "FaceFrame.h"

using namespace piano_face;

#ifndef PIANO_FACE_MODEL
#define PIANO_FACE_MODEL "/usr/local/libexec/piano-unlock/face.model"
#endif

enum : uint32_t { kNoModel = 1, kNoCamera, kCameraStopped };

static bool put(const void *data, size_t size) {
    for (const char *p = static_cast<const char *>(data); size;) {
        const ssize_t n = write(0, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n, size -= size_t(n);
    }
    return true;
}

static bool packet(uint32_t kind, const void *a, size_t an, const void *b = nullptr, size_t bn = 0) {
    const PacketHead head = {kPacketMagic, kind, uint32_t(an + bn)};
    return put(&head, sizeof(head)) && put(a, an) && put(b, bn);
}

static int fail(uint32_t what) {
    (void)packet(kPacketError, &what, sizeof(what));
    return 1;
}

static bool loadModel(FaceNets &nets) {
    const int fd = open(PIANO_FACE_MODEL, O_RDONLY | O_CLOEXEC);
    struct stat st = {};
    if (fd < 0 || fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 64 << 20) return false;
    const size_t size = size_t(st.st_size);
    void *p = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return false;
    const bool ok = nets.load(static_cast<const uint8_t *>(p), size);
    munmap(p, size);
    return ok;
}

struct Camera {
    io_connect_t connection = 0;
    mach_vm_address_t ring = 0;
    mach_vm_size_t bytes = 0;

    bool start() {
        const io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoCamera"));
        if (!service) return false;
        const kern_return_t opened = IOServiceOpen(service, mach_task_self(), 0, &connection);
        IOObjectRelease(service);
        const PianoCameraLiveStartArgs args = {kPianoCameraLiveVersion, kPianoCameraFront};
        return opened == KERN_SUCCESS && IOConnectCallStructMethod(connection, kPianoCameraLiveStart, &args, sizeof(args), nullptr, nullptr) == KERN_SUCCESS &&
               IOConnectMapMemory64(connection, kPianoCameraMemoryRing, mach_task_self(), &ring, &bytes, kIOMapAnywhere | kIOMapReadOnly) == KERN_SUCCESS &&
               bytes == kPianoCameraSlots * uint64_t(kPianoCameraSlotBytes);
    }
    kern_return_t wait(PianoCameraLiveFrame &f) {
        size_t size = sizeof(f);
        const kern_return_t r = IOConnectCallStructMethod(connection, kPianoCameraLiveWait, nullptr, 0, &f, &size);
        return r == KERN_SUCCESS && (size != sizeof(f) || f.slot >= kPianoCameraSlots) ? kIOReturnBadMessageID : r;
    }
    bool giveBack(const PianoCameraLiveFrame &f) {
        const PianoCameraLiveReleaseArgs args = {kPianoCameraLiveVersion, f.slot, f.sequence};
        return IOConnectCallStructMethod(connection, kPianoCameraLiveRelease, &args, sizeof(args), nullptr, nullptr) == KERN_SUCCESS;
    }
    const uint8_t *slot(const PianoCameraLiveFrame &f) const { return reinterpret_cast<const uint8_t *>(ring) + size_t(f.slot) * kPianoCameraSlotBytes; }
};

// A sideways face is found now and then, with points that are not where they belong.
static bool level(const FaceObservation &f) {
    const float ex = f.points[2] - f.points[0], ey = f.points[3] - f.points[1];
    return ex > 0 && fabsf(ey) < ex;
}

static bool preview(const Picture &p, const FaceObservation &f, Look look) {
    PreviewPacket head = {};
    const int side = std::max(p.width, p.height);
    head.width = uint32_t(p.width * int(kPreviewSide) / side), head.height = uint32_t(p.height * int(kPreviewSide) / side), head.look = uint32_t(look);
    if (look != Look::None) head.x = f.x / p.width, head.y = f.y / p.height, head.w = f.width / p.width, head.h = f.height / p.height;
    std::vector<uint8_t> small(size_t(head.width) * head.height * 3);
    pianoThumb(p.rgb.data(), uint32_t(p.width), uint32_t(p.height), head.width, head.height, small.data());
    return packet(kPacketPreview, &head, sizeof(head), small.data(), small.size());
}

int main(int argc, char **argv) {
    const bool enroll = argc == 3 && !strcmp(argv[1], "enroll");
    struct stat st = {};
    if (argc != 3 || (!enroll && strcmp(argv[1], "check") != 0) || fstat(0, &st) != 0 || !S_ISSOCK(st.st_mode)) {
        fprintf(stderr, "piano-facecam: piano-unlockd starts it for one look with the front camera; it does nothing by itself\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    // The service kills this process at its own, shorter limit. This one holds if the service is gone.
    alarm((kStartMs + (enroll ? kEnrollMs : kCheckMs)) / 1000 + 2);

    // The camera needs about 0.3 s for its first picture; the model is read in that time.
    FaceNets nets;
    bool model = false;
    std::thread loading([&] { model = loadModel(nets); });
    Camera camera;
    const bool started = camera.start();
    loading.join();
    if (!started) return fail(kNoCamera);
    if (!model) return fail(kNoModel);
    constexpr uid_t kNobody = uid_t(-2);
    const gid_t group = gid_t(-2);
    if (geteuid() == 0 && (setgroups(1, &group) != 0 || setgid(group) != 0 || setuid(kNobody) != 0 || setuid(0) == 0)) return fail(kNoCamera);
    if (!packet(kPacketStarted, nullptr, 0)) return 0;

    FrameReader reader;
    Picture seen;
    int quarters = atoi(argv[2]) & 3;
    const uint32_t most = enroll ? kEnrollFrames : kCheckFrames;
    for (uint32_t frames = 0; frames < most;) {
        PianoCameraLiveFrame f = {};
        const kern_return_t r = camera.wait(f);
        if (r == kIOReturnTimeout) continue;
        if (r != KERN_SUCCESS) return fail(kCameraStopped);   // another application took the camera, or the system sleeps
        const bool good = reader.read(f, camera.slot(f), kPianoCameraSlotBytes, seen);
        if (!camera.giveBack(f)) return fail(kCameraStopped);
        ++frames;
        if (!good) continue;
        const Picture upright = turned(seen, quarters);
        FaceObservation face;
        const bool found = nets.detect(upright, face) && level(face);
        LookPacket look = {uint32_t(Look::None), uint32_t(quarters), {}};
        if (found && nets.describe(upright, face)) {
            look.look = uint32_t(judge(face, true, uint32_t(std::max(upright.width, upright.height))));
            look.embedding = face.embedding;
        }
        if (!packet(kPacketLook, &look, sizeof(look))) return 0;
        if (enroll && !preview(upright, face, Look(look.look))) return 0;
        // The other way up first, then the two sides.
        if (!found) quarters = (quarters + ((frames & 1) ? 2 : 1)) & 3;
    }
    return 0;
}
