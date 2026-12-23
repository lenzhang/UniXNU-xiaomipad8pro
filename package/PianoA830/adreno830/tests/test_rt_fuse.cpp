/* SPDX-License-Identifier: MIT */
/* S2 saves CX_MISC_SW_FUSE_VALUE and S9 publishes NativeAdrenoDeviceRaytracing iff its RAYTRACING bit is set. A failed read is
 * indistinguishable from a zero fuse to userspace: both fail closed. The full S0-S10 doubles of test_start provide the real
 * register read and DeviceInfo publication path.
 * host-test: Adreno830Start.cpp Adreno830Status.cpp NativeAdrenoFirmware.cpp NativeAdrenoSha256.cpp A830Perfctr.cpp */
#define main test_start_main
#include "test_start.cpp"
#undef main

extern "C" int boot_progress_trace_enabled(void) {return 0;}
extern "C" void boot_progress_trace(const char *) {}

static uint32_t rtFuseValue;
static bool rtFuseReadFails;
static unsigned rtFuseArm;
static volatile uint8_t *rtFuseBase;

/* S2's DDR vote is immediately before the fuse read, after S1 mapped CX_MISC. */
static void rtInstallFuse(const Sm8750RpmhIo *,uint32_t)
{
    if(!rtFuseArm)return;
    rtFuseArm=0;
    Adreno830Mmio *window=const_cast<Adreno830Mmio *>(adreno830_window(A830WinCxMisc));
    CHECK(window && window->base);
    if(rtFuseReadFails) {
        rtFuseBase=window->base;
        window->base=nullptr;   /* dwordOr's unmapped-window path: the saved fuse must be zero */
        return;
    }
    const uint32_t offset=4u*A8XX_CX_MISC_SW_FUSE_VALUE-A830_CX_MISC_WIN_DELTA;
    CHECK(offset+sizeof(uint32_t)<=window->bytes);
    *reinterpret_cast<volatile uint32_t *>(window->base+offset)=rtFuseValue;
}

/* The failed-read case removes the window for S2 only; later stages still need their ordinary host mapping. */
static void rtRestoreFuseWindow(const ArmSmmu4KIo *,const char *,unsigned)
{
    if(!rtFuseBase)return;
    Adreno830Mmio *window=const_cast<Adreno830Mmio *>(adreno830_window(A830WinCxMisc));
    CHECK(window && !window->base);
    window->base=rtFuseBase;
    rtFuseBase=nullptr;
}

int main()
{
    const size_t sizes[4]={88896,111892,25340,12088};
    for(unsigned i=0;i<4;++i) {
        images[i].resize(sizes[i]);
        for(size_t b=0;b<sizes[i];++b)images[i][b]=uint8_t(b*(i+3)+i);
    }
    static_assert(NativeAdrenoDeviceRaytracing==4);
    static_assert(A8XX_CX_MISC_SW_FUSE_RAYTRACING==4);
    const struct {const char *name;uint32_t fuse;bool read_fails;bool raytracing;} cases[]={
        {"zero",0x00000000,false,false},
        {"raytracing",0x00000004,false,true},
        {"all-other-bits",0xfffffffb,false,false},
        {"read-failed",0xffffffff,true,false},
    };
    for(const auto &c:cases) {
        rtFuseValue=c.fuse;rtFuseReadFails=c.read_fails;rtFuseArm=1;rtFuseBase=nullptr;
        ioScript={};ioScript.ddr=rtInstallFuse;ioScript.smmu=rtRestoreFuseWindow;
        Adreno830Board board=board13t();
        CHECK(run(&board)==kIOReturnSuccess);
        ioScript={};
        CHECK(!rtFuseArm && !rtFuseBase && publishedInfo.reserved==0);
        const uint32_t expected=NativeAdrenoDeviceClientIova|NativeAdrenoDeviceCachedCoherent|(c.raytracing?NativeAdrenoDeviceRaytracing:0u);
        CHECK(publishedInfo.flags==expected);
        CHECK(!(publishedInfo.flags&NativeAdrenoDeviceRaytracing) || (c.fuse&A8XX_CX_MISC_SW_FUSE_RAYTRACING));
    }
    std::printf("PASS: A830 SW fuse: 4 DeviceInfo cases (zero, bit 2, every other bit, failed read); raytracing fails closed\n");
    return 0;
}
