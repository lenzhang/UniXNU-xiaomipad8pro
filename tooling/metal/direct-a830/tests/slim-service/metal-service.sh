# shellcheck shell=bash
# SPDX-License-Identifier: MIT
# Sourced by the host scripts that load the plugin bundle: metal_service ARCH OUTPUT builds the stand-in for Metal's
# compiler service (metal-service.mm). In DYLD_INSERT_LIBRARIES it keeps every compile in the host process.
metal_service() {
    xcrun clang++ -target "$1-apple-macos14.0" -O2 -std=c++20 -fobjc-arc -Wall -Wextra -Werror -dynamiclib \
        "$(dirname "${BASH_SOURCE[0]}")/metal-service.mm" -framework Foundation -framework Metal -o "$2" &&
    codesign --force --sign - --timestamp=none "$2" 2>/dev/null
}
