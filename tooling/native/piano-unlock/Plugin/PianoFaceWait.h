// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
//
// Face unlock as the login window sees it: one connection to piano-unlockd (Face/FaceService.h has the protocol), open while the PIN or
// pattern is on the screen. It carries no picture and decides nothing. If there is no service, or an older one, nothing happens.

#pragma once

#import <Foundation/Foundation.h>

#include <sys/socket.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>

#include "PianoUnlockClient.h"

// PianoFaceHud.swift's states
enum : int32_t { kPianoFaceOff = 0, kPianoFaceReady = 1, kPianoFaceLooking = 2, kPianoFaceMatched = 3 };

class PianoFaceWait : public std::enable_shared_from_this<PianoFaceWait> {
public:
    using OnState = void (^)(int32_t state);
    using OnMatch = void (^)(const std::string &username, std::string &password);   // it wipes the password

    // Both blocks are called on the main queue, and not after stop().
    static std::shared_ptr<PianoFaceWait> start(OnState onState, OnMatch onMatch) {
        auto wait = std::make_shared<PianoFaceWait>();
        wait->onState_ = onState, wait->onMatch_ = onMatch;
        try {
            std::thread([wait] { wait->run(); }).detach();
        } catch (const std::system_error &) {
            return nullptr;
        }
        return wait;
    }

    void look() {   // the user asks for another look
        std::lock_guard<std::mutex> lock(mutex_);
        if (fd_ >= 0) (void)write(fd_, "look\n", 5);
    }

    // The service turns the camera off when the connection ends.
    void stop() {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
        if (fd_ >= 0) (void)shutdown(fd_, SHUT_RDWR);
    }

private:
    void tell(int32_t state) {
        auto self = shared_from_this();
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!self->stopped_) self->onState_(state);
        });
    }

    void run() {
        using namespace piano_unlock;
        const int fd = piano_unlock_client::connectDaemon(5);
        if (fd < 0) return release();
        struct timeval never = {0, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &never, sizeof(never));
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!stopped_) fd_ = fd;
        }
        const char ask[] = "{\"cmd\":\"face_wait\"}\n";
        bool open = fd_ == fd && write(fd, ask, sizeof(ask) - 1) == ssize_t(sizeof(ask) - 1);
        std::string text;
        text.reserve(piano_unlock_client::kMaxReply);   // it never grows past this, so no copy of a password stays behind
        char buf[2048];
        while (open) {
            const ssize_t n = read(fd, buf, sizeof(buf));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0 || text.size() + size_t(n) > piano_unlock_client::kMaxReply) break;
            text.append(buf, size_t(n));
            for (size_t end; open && (end = text.find('\n')) != std::string::npos;) {
                std::string line = text.substr(0, end);
                secureZero(&text[0], end);
                text.erase(0, end + 1);
                open = take(line);
                secureZeroString(line);
            }
        }
        secureZero(buf, sizeof(buf));
        secureZeroString(text);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            fd_ = -1;
        }
        close(fd);
        if (!matched_) tell(kPianoFaceOff);
        release();
    }

    void release() {   // the blocks hold views, which are freed on the main thread
        auto self = shared_from_this();
        dispatch_async(dispatch_get_main_queue(), ^{ self->onState_ = nil, self->onMatch_ = nil; });
    }

    // False: the conversation is over.
    bool take(const std::string &line) {
        using namespace piano_unlock;
        std::string event;
        if (!json_detail::findJsonString(line, "event", event)) return false;   // an older service: "unknown_cmd"
        if (event == "ready" || event == "looking" || event == "off") {
            tell(event == "ready" ? kPianoFaceReady : event == "looking" ? kPianoFaceLooking : kPianoFaceOff);
            return true;
        }
        if (event != "match") return false;
        bool ok = false;
        std::string user;
        std::shared_ptr<std::string> password(new std::string, [](std::string *s) { secureZeroString(*s); delete s; });
        if (!json_detail::findJsonBool(line, "ok", ok) || !ok || !json_detail::findJsonString(line, "username", user) || user.empty() ||
            !json_detail::findJsonString(line, "password", *password) || password->empty()) return false;
        matched_ = true;
        tell(kPianoFaceMatched);
        auto self = shared_from_this();
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!self->stopped_) self->onMatch_(user, *password);
        });
        return false;
    }

    std::mutex mutex_;
    int fd_ = -1;
    std::atomic<bool> stopped_{false};
    bool matched_ = false;   // the thread's own
    OnState onState_ = nil;
    OnMatch onMatch_ = nil;
};
