// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// piano-unlockd's real face service on a socket of the test, with the fake camera (piano-unlock/Face/tests) and one account "owner".
//   face_server SOCKET DIRECTORY   (the directory has fake_facecam, its scene and "password")
#include <stdio.h>
#include <sys/un.h>
#include <fstream>
#include <iterator>

#include "../../../piano-unlock/Face/FaceService.h"

using namespace piano_face;

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    const std::string dir = argv[2], store = dir + "/face.json";
    signal(SIGPIPE, SIG_IGN);
    Hooks h;
    h.helper = dir + "/fake_facecam";
    h.load = [=](std::string &j) { std::ifstream in(store); j.assign(std::istreambuf_iterator<char>(in), {}); return !j.empty(); };
    h.save = [=](const std::string &j) { return bool(std::ofstream(store) << j << std::flush); };
    h.remove = [=] { (void)unlink(store.c_str()); };
    h.verify = [=](const std::string &, const std::string &p) {
        std::ifstream in(dir + "/password");
        return p == std::string(std::istreambuf_iterator<char>(in), {}) ? PasswordIs::Right : PasswordIs::Wrong;
    };
    h.lockedOut = [] { return false; };
    h.vault = [=](VaultState &now) { now = {"owner", ""}; return access((dir + "/pin").c_str(), F_OK) == 0; };
    h.consoleUser = [] { return std::string("owner"); };
    h.changed = [] {};
    FaceService service(h);
    const Caller monitor = {piano_unlock::peerRights(501, "/Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor"), true, "owner"};

    const int s = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = {};
    a.sun_family = AF_UNIX;
    strlcpy(a.sun_path, argv[1], sizeof(a.sun_path));
    if (bind(s, reinterpret_cast<struct sockaddr *>(&a), sizeof(a)) != 0 || listen(s, 8) != 0) return perror("bind"), 1;
    puts("listening");
    fflush(stdout);
    for (int c; (c = accept(s, nullptr, nullptr)) >= 0;) {
        std::thread([&, c] {
            std::string request;
            char b[4096];
            for (ssize_t n; request.find('\n') == std::string::npos && (n = read(c, b, sizeof(b))) > 0;) request.append(b, size_t(n));
            if (!service.serve(c, request, monitor)) {
                VaultState now;
                const std::string status = std::string("{\"ok\":true,\"pinEnabled\":") + (h.vault(now) ? "true" : "false") + service.statusJson() + "}\n";
                (void)!write(c, status.data(), status.size());
            }
            close(c);
        }).detach();
    }
}
