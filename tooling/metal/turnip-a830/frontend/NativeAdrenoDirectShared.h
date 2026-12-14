/* SPDX-License-Identifier: MIT */
#pragma once

#include <IOKit/IOKitLib.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A snapshot of the device owned by the ICD. The borrower never closes the
 * connection or releases the service. The ICD must outlive direct work. */
struct NativeAdrenoDirectSession {
    io_connect_t connection;
    io_service_t service;
    uint32_t open_type;
    uint64_t va_start;
    uint64_t va_size;
    uint64_t direct_base;
    uint64_t direct_bytes;
    uint32_t device_flags;
};

/* Gen8 image descriptors built from the ICD's actual layout and IOVA. */
enum { NativeAdrenoDirectDescriptorWords = 16 };
struct NativeAdrenoDirectImage {
    uint64_t address;
    uint64_t bytes;
    uint32_t width;
    uint32_t height;
    uint32_t row_bytes;
    uint32_t metal_format;
    bool writable;
    uint32_t sampled[NativeAdrenoDirectDescriptorWords];
    uint32_t storage[NativeAdrenoDirectDescriptorWords];
};

bool piano_gpu_direct_image(uint64_t image, struct NativeAdrenoDirectImage *out);
bool piano_gpu_direct_active(void);
bool piano_gpu_prepare_direct(io_service_t service);
void piano_gpu_cancel_direct_probe(void);
io_connect_t piano_gpu_connection(void);
bool piano_gpu_direct_session(struct NativeAdrenoDirectSession *out);
IOReturn darwin_direct_window_reserve(uint64_t base, uint64_t bytes);
io_connect_t piano_direct_connection(void);
bool native_bridge_metal_direct_session(struct NativeAdrenoDirectSession *out);

/* Leave the low end and replayable allocations to Turnip. Keeping the
 * reservation at the top makes there be one contiguous legacy range. */
static inline bool native_adreno_direct_partition(uint64_t start, uint64_t size,
                                                  uint64_t alignment,
                                                  uint64_t *base, uint64_t *bytes)
{
    const uint64_t gpu_page = 4096;
    if (!start || alignment < gpu_page || (alignment & (alignment - 1)) ||
        ((start | size) & (gpu_page - 1)) || size > UINT64_MAX - start)
        return false;

    const uint64_t cap = UINT64_C(8) << 30;
    uint64_t reserved = size / 8;
    if (reserved > cap)
        reserved = cap;
    if (reserved < alignment)
        reserved = alignment;
    if (reserved >= size)
        return false;

    const uint64_t end = start + size;
    const uint64_t boundary = (end - reserved) & ~(alignment - 1);
    if (boundary <= start || alignment > boundary - start)
        return false;
    *base = boundary;
    *bytes = end - boundary;
    return true;
}

#ifdef __cplusplus
}

#include <sys/sysctl.h>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

inline constexpr char native_adreno_direct_compute_knob[] = "PIANO_METAL_DIRECT_COMPUTE";

static inline bool native_adreno_direct_master_enabled()
{
    const char *value = std::getenv("PIANO_METAL_DIRECT");
    return !value || std::strcmp(value, "0") != 0;
}

// Shipped default for Direct compute when neither PIANO_METAL_DIRECT_COMPUTE
// nor the boot arg says anything (direct_defaults.h row 1). Measured: every
// lane GB Metal compute score ran with this on. It stays inside this header
// because the header is copied alone into the Mesa and stage trees. 1 = on.
#define PIANO_DIRECT_DEFAULT_COMPUTE 1
// The compositor keeps compute off by default: its own compute (vibrancy blur,
// CoreImage) moves only after its drag A/B. PIANO_METAL_DIRECT_COMPUTE=1 or
// the boot arg =1 still turns it on there. A scope limit, not a refusal.
inline constexpr char native_adreno_direct_compute_default_off_program[] = "WindowServer";

static inline std::string_view native_adreno_direct_program_name()
{
    const char *name = getprogname();
    return name ? std::string_view(name) : std::string_view();
}

static inline bool native_adreno_direct_compute_default(std::string_view program)
{
    return PIANO_DIRECT_DEFAULT_COMPUTE && program != native_adreno_direct_compute_default_off_program;
}

// A set environment value decides alone: "1" is on, anything else is off. Else
// the last boot-arg token PIANO_METAL_DIRECT_COMPUTE=value decides ("1" on,
// anything else off). Else the shipped default for this process applies.
static inline bool native_adreno_direct_compute_enabled(
    std::optional<std::string_view> environment, std::string_view boot_args,
    std::string_view program = native_adreno_direct_program_name())
{
    if (environment)
        return *environment == "1";
    constexpr std::string_view whitespace = " \t\n\r\v\f";
    constexpr std::string_view knob = native_adreno_direct_compute_knob;
    std::optional<bool> requested;
    while (true) {
        const auto start = boot_args.find_first_not_of(whitespace);
        if (start == std::string_view::npos)
            return requested.value_or(native_adreno_direct_compute_default(program));
        boot_args.remove_prefix(start);
        const auto token = boot_args.substr(0, boot_args.find_first_of(whitespace));
        if (token.size() > knob.size() && token.compare(0, knob.size(), knob) == 0 &&
            token[knob.size()] == '=')
            requested = token.substr(knob.size() + 1) == "1";
        boot_args.remove_prefix(token.size());
    }
}

// The boot arguments, or nothing when the sysctl cannot be read (an unreadable
// boot-arg sysctl says nothing: the shipped default applies).
static inline std::string native_adreno_direct_boot_args()
{
    std::string args;
    size_t bytes = 0;
    if (sysctlbyname("kern.bootargs", nullptr, &bytes, nullptr, 0) == 0 && bytes) {
        args.assign(bytes, '\0');
        if (sysctlbyname("kern.bootargs", args.data(), &bytes, nullptr, 0) == 0)
            args.resize(strnlen(args.data(), bytes));
        else
            args.clear();
    }
    return args;
}

static inline bool native_adreno_direct_compute_requested()
{
    if (!native_adreno_direct_master_enabled())
        return false;
    if (const char *value = std::getenv(native_adreno_direct_compute_knob))
        return native_adreno_direct_compute_enabled(std::string_view(value), {});
    return native_adreno_direct_compute_enabled(std::nullopt, native_adreno_direct_boot_args());
}

// Rows 2 and 3 (direct_defaults.h): the Direct device (render frontend) and RT
// ray queries ship ON for every process except WindowServer, which stays on the
// Vulkan path until Direct render covers the compositor (a scope limit, not a
// refusal). Measured: GB7.1 Metal 9249 on the Direct device vs 4712 for a plain
// launch on the hybrid Vulkan device with Direct compute (owner 12-15: Direct-first).
#define PIANO_DIRECT_DEFAULT_RENDER 1
#define PIANO_DIRECT_DEFAULT_RT 1
inline constexpr char native_adreno_direct_render_knob[] = "PIANO_METAL_DIRECT_RENDER";
inline constexpr char native_adreno_direct_rt_knob[] = "PIANO_METAL_DIRECT_RT";

// The same order as row 1: a set environment value decides alone ("1" on,
// anything else off); else the last boot-arg token KNOB=value ("1" on, anything
// else off); else the shipped default, which WindowServer does not get.
static inline bool native_adreno_direct_knob_enabled(
    std::string_view knob, bool shipped_default, std::optional<std::string_view> environment,
    std::string_view boot_args, std::string_view program)
{
    if (environment)
        return *environment == "1";
    constexpr std::string_view whitespace = " \t\n\r\v\f";
    std::optional<bool> requested;
    while (true) {
        const auto start = boot_args.find_first_not_of(whitespace);
        if (start == std::string_view::npos)
            return requested.value_or(shipped_default && program != native_adreno_direct_compute_default_off_program);
        boot_args.remove_prefix(start);
        const auto token = boot_args.substr(0, boot_args.find_first_of(whitespace));
        if (token.size() > knob.size() && token.compare(0, knob.size(), knob) == 0 && token[knob.size()] == '=')
            requested = token.substr(knob.size() + 1) == "1";
        boot_args.remove_prefix(token.size());
    }
}

static inline bool native_adreno_direct_rt_enabled(
    std::optional<std::string_view> environment, std::string_view boot_args,
    std::string_view program = native_adreno_direct_program_name())
{
    return native_adreno_direct_knob_enabled(native_adreno_direct_rt_knob, PIANO_DIRECT_DEFAULT_RT, environment,
                                             boot_args, program);
}

// PIANO_METAL_DIRECT=1 is an explicit request for the Direct device too (the
// lane runners' profile set it), so it turns render on before the boot arg and
// the default; PIANO_METAL_DIRECT=0 turns everything off.
static inline bool native_adreno_direct_render_enabled(
    std::optional<std::string_view> master, std::optional<std::string_view> environment, std::string_view boot_args,
    std::string_view program = native_adreno_direct_program_name())
{
    if (master && *master == "0")
        return false;
    if (environment)
        return *environment == "1";
    if (master && *master == "1")
        return true;
    return native_adreno_direct_knob_enabled(native_adreno_direct_render_knob, PIANO_DIRECT_DEFAULT_RENDER,
                                             std::nullopt, boot_args, program);
}

static inline std::optional<std::string_view> native_adreno_direct_env(const char *name)
{
    const char *value = std::getenv(name);
    return value ? std::optional<std::string_view>(value) : std::nullopt;
}

static inline bool native_adreno_direct_rt_requested()
{
    if (!native_adreno_direct_master_enabled())
        return false;
    if (auto value = native_adreno_direct_env(native_adreno_direct_rt_knob))
        return native_adreno_direct_rt_enabled(value, {});
    return native_adreno_direct_rt_enabled(std::nullopt, native_adreno_direct_boot_args());
}

static inline bool native_adreno_direct_render_requested()
{
    const auto master = native_adreno_direct_env("PIANO_METAL_DIRECT");
    if (master && *master == "0")
        return false;
    if (auto value = native_adreno_direct_env(native_adreno_direct_render_knob))
        return native_adreno_direct_render_enabled(master, value, {});
    if (master && *master == "1")
        return true;
    return native_adreno_direct_render_enabled(master, std::nullopt, native_adreno_direct_boot_args());
}

static inline bool native_adreno_direct_requested()
{
    return native_adreno_direct_rt_requested() || native_adreno_direct_compute_requested();
}
#endif
