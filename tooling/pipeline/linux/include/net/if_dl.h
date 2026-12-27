// SPDX-License-Identifier: GPL-2.0-or-later
// Darwin's link-level address, for the drivers' host tests: Linux has another one.
#pragma once
#define AF_LINK 18
struct sockaddr_dl {
    unsigned char sdl_len, sdl_family;
    unsigned short sdl_index;
    unsigned char sdl_type, sdl_nlen, sdl_alen, sdl_slen;
    char sdl_data[12];
};
#define LLADDR(address) ((address)->sdl_data + (address)->sdl_nlen)
