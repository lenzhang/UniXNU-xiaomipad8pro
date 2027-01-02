/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_PCI_IDENTITY_H
#define NATIVE_ADRENO_PCI_IDENTITY_H
#include <stdint.h>

/* UniXNU-piano (2026-11-24, BR1, private host-checks/20261124-browser-gpu/ANALYSIS.md): the GPU identity browsers read from the
 * IORegistry. Chrome's GPU info (ANGLE SystemInfo_macos.mm GetIORegistryDevices) matches IOServiceMatching("AGXAccelerator") and
 * searches the entry and its parents for "vendor-id"; without one it lists no GPU at all. Dawn's Metal adapter (PhysicalDeviceMTL.mm
 * GetDeviceIORegistryPCIInfo) reads "vendor-id" and "device-id" from the accelerator's parent and its ancestors, and with no vendor
 * there falls back to the MTLDevice name, which must contain AMD, Apple, Radeon, Intel, Geforce or Quadro: "Adreno (TM) 830" has
 * none, so the adapter fails to initialise and navigator.gpu.requestAdapter() has nothing to give. Both read the values as 4-byte
 * little-endian OSData, the PCI layout. They go on NativeAdrenoGpuPublished, the AGXAccelerator's provider, so both searches find
 * them. The values are Qualcomm's Vulkan/PCI vendor 0x5143 and the Adreno chip id as device, as Turnip's VkPhysicalDeviceProperties
 * and Dawn's gpu_info.json ("QualcommPCI", mask 0xFF000000, 0x44 = Adreno 8xx) name them. No Apple identity is claimed. */
inline constexpr uint32_t NativeAdrenoPciVendorQualcomm = 0x5143;
inline constexpr char NativeAdrenoPciVendorKey[] = "vendor-id";
inline constexpr char NativeAdrenoPciDeviceKey[] = "device-id";

/* W-648: how Unreal Engine (4.27 to 5.8, FMacPlatformGPUManager) lists the GPUs of an Apple silicon Mac. It matches
 * IOServiceMatching("AppleARMIODevice"), keeps a service whose own "device_type" is data that begins with "sgx", and takes the child
 * whose own IOMatchCategory is "IOAccelerator". Of that child's own properties it reads MetalPluginName (without it the GPU is left
 * out), "vendor-id" (data), "model" (a string), IOGLBundleName and CFBundleIdentifier, and keeps its registry entry ID. Its Metal setup
 * then takes the first entry without asking whether there is one: with an empty list every such game ends there, reading address 0x28.
 * So NativeAdrenoGpuPublished is an AppleARMIODevice with that type, and AGXAccelerator carries the vendor and the model itself, as
 * Apple's does; before this it had them only from its parents. */
inline constexpr char NativeAdrenoGpuDeviceTypeKey[] = "device_type";
inline constexpr char NativeAdrenoGpuDeviceType[] = "sgx";   /* as in Apple's device trees, with its zero byte */
/* On a Mac "model" is MTLDevice.name, and programs look for the one in the other: this is the Direct plugin's name. */
inline constexpr char NativeAdrenoGpuModelKey[] = "model";
inline constexpr char NativeAdrenoGpuModel[] = "Piano A830 Direct (Apple Metal)";

struct NativeAdrenoPciBytes {
    uint8_t b[4];
};

/* The 4-byte little-endian property value (IOPCIDevice's layout) of v. */
constexpr NativeAdrenoPciBytes NativeAdrenoPciLe32(uint32_t v)
{
    return NativeAdrenoPciBytes{{uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)}};
}

/* The device id published for a chip id: the chip id itself (0x44050001 for the A830), 0 when the chip is unknown (no device-id is
 * then published, only the vendor, as on an Apple AGXAccelerator). */
constexpr uint32_t NativeAdrenoPciDeviceId(uint32_t chip_id)
{
    return chip_id;
}

#endif
