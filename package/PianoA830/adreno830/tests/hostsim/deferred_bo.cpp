/* SPDX-License-Identifier: MIT */
/* Actual Vulkan/Turnip/KMD control flow over the software kernel peer. It runs no
 * shader: pending fences, retained native objects/views/IOVAs and error handling
 * are checked independently of rendering or hardware timing. */
#include <vulkan/vulkan.h>
#include "NativeAdrenoABI.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <thread>
#include <vector>

#define REQUIRE(x) do {if (!(x)) {std::fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#x);return 1;}} while(0)
#define OK(x) REQUIRE((x)==VK_SUCCESS)
#define LOAD(name) auto name=(PFN_##name)get(instance,#name);REQUIRE(name)

struct Peer {
    void (*hold)(int);
    std::atomic<bool> release{false},forced{false};
    std::thread worker;
    explicit Peer(void (*fn)(int)):hold(fn){hold(1);}
    void watchdog() {
        worker=std::thread([this]{
            auto end=std::chrono::steady_clock::now()+std::chrono::milliseconds(500);
            while(!release.load() && std::chrono::steady_clock::now()<end)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if(!release.load())forced=true;
            hold(0);
        });
    }
    void finish(){release=true;hold(0);if(worker.joinable())worker.join();}
    ~Peer(){finish();}
};

int main(int argc,char **argv) {
    if(argc!=3)return 2;
    const bool pressure=!std::strcmp(argv[2],"pressure"),busy=!std::strcmp(argv[2],"busy");
    const bool fenceError=!std::strcmp(argv[2],"fence-error"),freeError=!std::strcmp(argv[2],"free-error");
    const bool leaseError=!std::strcmp(argv[2],"lease-error"),viewError=!std::strcmp(argv[2],"view-error");
    const bool cleanupError=!std::strcmp(argv[2],"map-cleanup-error");
    const bool bounded=!std::strcmp(argv[2],"bounded"),boundedBytes=!std::strcmp(argv[2],"bounded-bytes");
    const bool sustainedReset=!std::strcmp(argv[2],"sustained-reset");
    const bool subStreamGrowth=!std::strcmp(argv[2],"sub-stream-growth");
    const bool residentCache=!std::strcmp(argv[2],"resident-cache");
    const bool busyEviction=!std::strcmp(argv[2],"busy-eviction");
    const bool shortView=!std::strcmp(argv[2],"short-view"),shortReply=!std::strcmp(argv[2],"short-reply");
    const bool fatal=fenceError||freeError||leaseError||viewError||cleanupError;
    void *library=dlopen(argv[1],RTLD_NOW|RTLD_LOCAL);REQUIRE(library);
    auto get=(PFN_vkGetInstanceProcAddr)dlsym(library,"vk_icdGetInstanceProcAddr");REQUIRE(get);
    auto live=(unsigned(*)())dlsym(RTLD_DEFAULT,"host_gpu_live_objects");
    auto submissions=(unsigned(*)())dlsym(RTLD_DEFAULT,"host_gpu_submissions");
    auto successes=(unsigned(*)(uint32_t))dlsym(RTLD_DEFAULT,"host_gpu_successes");
    auto calls=(unsigned(*)(uint32_t))dlsym(RTLD_DEFAULT,"host_gpu_calls");
    auto lastIova=(uint64_t(*)())dlsym(RTLD_DEFAULT,"host_gpu_last_map_iova");
    auto hold=(void(*)(int))dlsym(RTLD_DEFAULT,"host_gpu_hold_completion");
    auto inject=(void(*)(uint32_t,int,uint32_t))dlsym(RTLD_DEFAULT,"host_gpu_inject_failure");
    REQUIRE(live&&submissions&&successes&&calls&&lastIova&&hold&&inject);
    VkInstance instance=VK_NULL_HANDLE;
    LOAD(vkCreateInstance);
    VkApplicationInfo app={.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,.pApplicationName="deferred BO control",.apiVersion=VK_API_VERSION_1_1};
    VkInstanceCreateInfo ii={.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};
    OK(vkCreateInstance(&ii,nullptr,&instance));
    LOAD(vkEnumeratePhysicalDevices);LOAD(vkGetPhysicalDeviceMemoryProperties);LOAD(vkGetPhysicalDeviceQueueFamilyProperties);
    LOAD(vkCreateDevice);LOAD(vkAllocateMemory);LOAD(vkFreeMemory);LOAD(vkMapMemory);
    LOAD(vkCreateBuffer);LOAD(vkDestroyBuffer);LOAD(vkGetBufferMemoryRequirements);LOAD(vkBindBufferMemory);
    LOAD(vkGetDeviceQueue);LOAD(vkCreateCommandPool);LOAD(vkAllocateCommandBuffers);LOAD(vkBeginCommandBuffer);
    LOAD(vkCmdFillBuffer);LOAD(vkEndCommandBuffer);LOAD(vkQueueSubmit);LOAD(vkDeviceWaitIdle);
    LOAD(vkDestroyCommandPool);LOAD(vkDestroyDevice);LOAD(vkDestroyInstance);
    uint32_t count=1;VkPhysicalDevice physical;OK(vkEnumeratePhysicalDevices(instance,&count,&physical));REQUIRE(count==1);
    VkPhysicalDeviceMemoryProperties memory={};vkGetPhysicalDeviceMemoryProperties(physical,&memory);
    int type=-1;
    for(uint32_t i=0;i<memory.memoryTypeCount;i++)if((memory.memoryTypes[i].propertyFlags&(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))==(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)){type=(int)i;break;}
    REQUIRE(type>=0);
    VkQueueFamilyProperties families[8];count=8;vkGetPhysicalDeviceQueueFamilyProperties(physical,&count,families);
    int family=-1;for(uint32_t i=0;i<count;i++)if(families[i].queueFlags&VK_QUEUE_GRAPHICS_BIT){family=(int)i;break;}
    REQUIRE(family>=0);
    float priority=1;
    VkDeviceQueueCreateInfo qi={.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,.queueFamilyIndex=(uint32_t)family,.queueCount=1,.pQueuePriorities=&priority};
    VkDeviceCreateInfo di={.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,.queueCreateInfoCount=1,.pQueueCreateInfos=&qi};
    const char *pushDescriptor=VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
    if (subStreamGrowth) {
        di.enabledExtensionCount=1;
        di.ppEnabledExtensionNames=&pushDescriptor;
    }
    VkDevice device;OK(vkCreateDevice(physical,&di,nullptr,&device));
    VkQueue queue;vkGetDeviceQueue(device,(uint32_t)family,0,&queue);
    if (subStreamGrowth) {
        LOAD(vkCreateDescriptorSetLayout);LOAD(vkDestroyDescriptorSetLayout);
        LOAD(vkCreatePipelineLayout);LOAD(vkDestroyPipelineLayout);LOAD(vkGetDeviceProcAddr);
        auto push=reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(vkGetDeviceProcAddr(device,"vkCmdPushDescriptorSetKHR"));
        REQUIRE(push);
        VkBufferCreateInfo bi{.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=4096,
            .usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,.sharingMode=VK_SHARING_MODE_EXCLUSIVE};
        VkBuffer buffer;OK(vkCreateBuffer(device,&bi,nullptr,&buffer));
        VkMemoryRequirements req{};vkGetBufferMemoryRequirements(device,buffer,&req);
        VkMemoryAllocateInfo ai{.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=req.size,.memoryTypeIndex=uint32_t(type)};
        VkDeviceMemory storage;OK(vkAllocateMemory(device,&ai,nullptr,&storage));OK(vkBindBufferMemory(device,buffer,storage,0));
        VkDescriptorSetLayoutBinding binding{0,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr};
        VkDescriptorSetLayoutCreateInfo si{.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .flags=VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,.bindingCount=1,.pBindings=&binding};
        VkDescriptorSetLayout set;OK(vkCreateDescriptorSetLayout(device,&si,nullptr,&set));
        VkPipelineLayoutCreateInfo li{.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,.setLayoutCount=1,.pSetLayouts=&set};
        VkPipelineLayout layout;OK(vkCreatePipelineLayout(device,&li,nullptr,&layout));
        VkCommandPoolCreateInfo pi{.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,.queueFamilyIndex=uint32_t(family)};
        VkCommandPool pool;OK(vkCreateCommandPool(device,&pi,nullptr,&pool));
        VkCommandBufferAllocateInfo ci{.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,.commandPool=pool,
            .level=VK_COMMAND_BUFFER_LEVEL_PRIMARY,.commandBufferCount=1};
        VkCommandBuffer cmd;OK(vkAllocateCommandBuffers(device,&ci,&cmd));
        VkCommandBufferBeginInfo begin{.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        OK(vkBeginCommandBuffer(cmd,&begin));
        const VkDescriptorBufferInfo descriptor{buffer,0,4096};
        const VkWriteDescriptorSet write{.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.descriptorCount=1,
            .descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,.pBufferInfo=&descriptor};
        std::fputs("start sub-stream\n",stderr);
        for(unsigned i=0;i<6500;++i)push(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,layout,0,1,&write);
        std::fputs("end sub-stream\n",stderr);
        OK(vkEndCommandBuffer(cmd));
        vkDestroyCommandPool(device,pool,nullptr);
        vkDestroyPipelineLayout(device,layout,nullptr);
        vkDestroyDescriptorSetLayout(device,set,nullptr);
        vkDestroyBuffer(device,buffer,nullptr);
        vkFreeMemory(device,storage,nullptr);
        vkDestroyDevice(device,nullptr);
        vkDestroyInstance(instance,nullptr);
        REQUIRE(!live());
        std::puts("PASS: recorded 6500 push descriptor updates");
        return 0;
    }
    if (!std::strcmp(argv[2],"map-readiness")) {
        const VkMemoryAllocateInfo memoryInfo{.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize=5*1024*1024,.memoryTypeIndex=static_cast<uint32_t>(type)};
        const unsigned before=live(), allocated=successes(NativeAdrenoMethodBoAlloc);
        const unsigned freed=successes(NativeAdrenoMethodBoFree), mapped=successes(NativeAdrenoMethodBoMap);
        VkDeviceMemory allocation=VK_NULL_HANDLE;
        inject(NativeAdrenoMethodBoMap,6,1); // fixture kIOReturnNotReady
        OK(vkAllocateMemory(device,&memoryInfo,nullptr,&allocation));
        REQUIRE(live()==before+1 && successes(NativeAdrenoMethodBoAlloc)==allocated+1);
        REQUIRE(successes(NativeAdrenoMethodBoFree)==freed && successes(NativeAdrenoMethodBoMap)==mapped+1);
        vkFreeMemory(device,allocation,nullptr);
        REQUIRE(live()==before && successes(NativeAdrenoMethodBoFree)==freed+1);

        allocation=VK_NULL_HANDLE;
        inject(NativeAdrenoMethodBoMap,6,6);
        REQUIRE(vkAllocateMemory(device,&memoryInfo,nullptr,&allocation)==VK_ERROR_UNKNOWN);
        REQUIRE(allocation==VK_NULL_HANDLE && live()==before);
        REQUIRE(successes(NativeAdrenoMethodBoAlloc)==allocated+2 &&
                successes(NativeAdrenoMethodBoFree)==freed+2 && successes(NativeAdrenoMethodBoMap)==mapped+1);
        vkDestroyDevice(device,nullptr);vkDestroyInstance(instance,nullptr);
        REQUIRE(live()==0);
        std::puts("PASS: native 5 MiB BoMap reused one allocation through readiness retry and rolled back terminal NotReady once");
        return 0;
    }
    if (shortView || shortReply) {
        VkMemoryAllocateInfo mi={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize=65536,.memoryTypeIndex=(uint32_t)type};
        VkDeviceMemory allocation=VK_NULL_HANDLE;
        if (shortView) {
            auto viewUnmaps=(unsigned(*)())dlsym(RTLD_DEFAULT,"host_iokit_view_unmaps");
            REQUIRE(viewUnmaps);
            const unsigned views=viewUnmaps(), leases=successes(NativeAdrenoMethodBoCpuUnmap), objects=live();
            OK(vkAllocateMemory(device,&mi,nullptr,&allocation));
            void *address=nullptr;
            setenv("HOSTSIM_SHORT_CPU_VIEW","1",1);
            REQUIRE(vkMapMemory(device,allocation,0,VK_WHOLE_SIZE,0,&address)==VK_ERROR_MEMORY_MAP_FAILED);
            unsetenv("HOSTSIM_SHORT_CPU_VIEW");
            REQUIRE(viewUnmaps()==views+1 && successes(NativeAdrenoMethodBoCpuUnmap)==leases+1);
            vkFreeMemory(device,allocation,nullptr);
            REQUIRE(live()==objects);
        } else {
            char method[16];
            std::snprintf(method,sizeof method,"%u",unsigned(NativeAdrenoMethodBoAlloc));
            setenv("HOSTSIM_SHORT_REPLY",method,1);
            REQUIRE(vkAllocateMemory(device,&mi,nullptr,&allocation)==VK_ERROR_DEVICE_LOST);
            REQUIRE(allocation==VK_NULL_HANDLE);
            unsetenv("HOSTSIM_SHORT_REPLY");
        }
        vkDestroyDevice(device,nullptr);vkDestroyInstance(instance,nullptr);
        REQUIRE(live()==0);
        std::printf("PASS: deferred BO %s; native objects at close=0\n",argv[2]);
        return 0;
    }
    /* UniXNU-piano (Turnip 0009, 2026-11-12): "no-memory": a BoAlloc answered NoMemory twice is made after one or two waits (one when
     * the process's own cache had something to give back first); seven times, refused after the whole series of waits; once more within
     * the second after that, refused at once. "idle-trim" (run with
     * TU_DARWIN_BO_CACHE_AGE_MS=200 and the cache on): a freed BO stays cached, then goes back to the kernel with no further call. */
    const bool noMemory=!std::strcmp(argv[2],"no-memory"),idleTrim=!std::strcmp(argv[2],"idle-trim");
    if(noMemory||idleTrim||busyEviction){
        VkMemoryAllocateInfo mi={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=65536,.memoryTypeIndex=(uint32_t)type};
        const auto ms=[](std::chrono::steady_clock::time_point since) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-since).count();
        };
        if(noMemory){
            const unsigned made=successes(NativeAdrenoMethodBoAlloc);
            inject(NativeAdrenoMethodBoAlloc,4,2);   // fixture kIOReturnNoMemory
            VkDeviceMemory first=VK_NULL_HANDLE,refused=VK_NULL_HANDLE;
            auto since=std::chrono::steady_clock::now();
            OK(vkAllocateMemory(device,&mi,nullptr,&first));
            REQUIRE(successes(NativeAdrenoMethodBoAlloc)==made+1 && ms(since)>=4);   // a wait of 4 ms at least
            inject(NativeAdrenoMethodBoAlloc,4,7);
            since=std::chrono::steady_clock::now();
            REQUIRE(vkAllocateMemory(device,&mi,nullptr,&refused)==VK_ERROR_OUT_OF_DEVICE_MEMORY);
            REQUIRE(ms(since)>=124);   // 4 + 8 + 16 + 32 + 64 ms
            inject(NativeAdrenoMethodBoAlloc,4,1);
            since=std::chrono::steady_clock::now();
            REQUIRE(vkAllocateMemory(device,&mi,nullptr,&refused)==VK_ERROR_OUT_OF_DEVICE_MEMORY);
            REQUIRE(ms(since)<4);   // no wait within the second after a series failed
            inject(~0u,0,0);
            REQUIRE(successes(NativeAdrenoMethodBoAlloc)==made+1);
            vkFreeMemory(device,first,nullptr);
        } else if(idleTrim) {
            const unsigned frees=successes(NativeAdrenoMethodBoFree),before=live();
            const unsigned purges=calls(NativeAdrenoMethodBoSetPurgeable);
            const unsigned allocations=successes(NativeAdrenoMethodBoAlloc);
            VkDeviceMemory cached=VK_NULL_HANDLE;OK(vkAllocateMemory(device,&mi,nullptr,&cached));
            REQUIRE(live()==before+1);
            vkFreeMemory(device,cached,nullptr);   // no work in flight: reaped at once, into the cache
            REQUIRE(live()==before+1 && successes(NativeAdrenoMethodBoFree)==frees);
            OK(vkAllocateMemory(device,&mi,nullptr,&cached));
            REQUIRE(successes(NativeAdrenoMethodBoAlloc)==allocations+1 &&
                    calls(NativeAdrenoMethodBoSetPurgeable)==purges);
            vkFreeMemory(device,cached,nullptr);
            std::this_thread::sleep_for(std::chrono::milliseconds(1000));   // the age 200 ms, the timer's leeway 100 ms
            REQUIRE(successes(NativeAdrenoMethodBoFree)==frees+1 && live()==before);
        } else {
            // The 1 MiB small cache can fit only one of these backings.
            mi.allocationSize=1u<<20;
            VkDeviceMemory first,second,replacement;
            OK(vkAllocateMemory(device,&mi,nullptr,&first));
            OK(vkAllocateMemory(device,&mi,nullptr,&second));
            const unsigned allocs=successes(NativeAdrenoMethodBoAlloc);
            const unsigned frees=calls(NativeAdrenoMethodBoFree);
            vkFreeMemory(device,first,nullptr);
            inject(NativeAdrenoMethodBoFree,2,2);   // both the cached victim and the incoming BO defer their native free
            vkFreeMemory(device,second,nullptr);
            REQUIRE(calls(NativeAdrenoMethodBoFree)==frees+2);
            OK(vkAllocateMemory(device,&mi,nullptr,&replacement));
            REQUIRE(successes(NativeAdrenoMethodBoAlloc)==allocs+1); // neither lifetime can be revived
            vkFreeMemory(device,replacement,nullptr);
        }
        vkDestroyDevice(device,nullptr);vkDestroyInstance(instance,nullptr);
        REQUIRE(live()==0);
        std::printf("PASS: deferred BO %s; native objects at exit=%u; software control only, no shader execution\n",argv[2],live());
        return 0;
    }
    VkBufferCreateInfo bi={.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=4096,.usage=VK_BUFFER_USAGE_TRANSFER_DST_BIT,.sharingMode=VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer buffer;OK(vkCreateBuffer(device,&bi,nullptr,&buffer));
    VkMemoryRequirements req;vkGetBufferMemoryRequirements(device,buffer,&req);REQUIRE(req.memoryTypeBits&(1u<<type));
    VkMemoryAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=req.size,.memoryTypeIndex=(uint32_t)type};
    VkDeviceMemory used;OK(vkAllocateMemory(device,&ai,nullptr,&used));OK(vkBindBufferMemory(device,buffer,used,0));
    ai.allocationSize=16384;
    std::vector<VkDeviceMemory> unused(pressure?257:1);
    uint64_t oldIova=0;
    void *oldAddress=nullptr;
    for(auto &allocation:unused){
        OK(vkAllocateMemory(device,&ai,nullptr,&allocation));
        void *address=nullptr;
        OK(vkMapMemory(device,allocation,0,VK_WHOLE_SIZE,0,&address));
        if(!oldIova) {oldIova=lastIova();oldAddress=address;}
    }
    VkCommandPoolCreateInfo pi={.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,.queueFamilyIndex=(uint32_t)family};
    VkCommandPool pool;OK(vkCreateCommandPool(device,&pi,nullptr,&pool));
    VkCommandBufferAllocateInfo ci={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,.commandPool=pool,.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY,.commandBufferCount=1};
    VkCommandBuffer commands;OK(vkAllocateCommandBuffers(device,&ci,&commands));
    VkCommandBufferBeginInfo begin={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    if (bounded || boundedBytes) {
        /* UniXNU-piano (Mesa 0028, bounded deferral; the adversarial review's P1.1): the deferred queue's caps. TU_DARWIN_RETIRE_CAP
         * records ("bounded") or TU_DARWIN_RETIRE_PENDING_MB of BOs ("bounded-bytes") queue behind a pending fence without a wait and
         * without reaching the kernel; the next free waits for the oldest record's fence (the peer's 500 ms watchdog forces it), and
         * with the fence completed every one of them is freed. Before, the ring grew for as long as frees came. */
        const char *capText=getenv("TU_DARWIN_RETIRE_CAP"),*bytesText=getenv("TU_DARWIN_RETIRE_PENDING_MB");
        const unsigned limit=bounded?unsigned(atoi(capText?capText:"0")):(unsigned(atoi(bytesText?bytesText:"0"))<<20)/16384u;
        REQUIRE(limit>=2 && limit<=4096);
        ai.allocationSize=16384;
        std::vector<VkDeviceMemory> capped(limit+1);
        for(auto &allocation:capped){OK(vkAllocateMemory(device,&ai,nullptr,&allocation));void *address=nullptr;OK(vkMapMemory(device,allocation,0,VK_WHOLE_SIZE,0,&address));}
        OK(vkBeginCommandBuffer(commands,&begin));vkCmdFillBuffer(commands,buffer,0,4096,0x5a5a5a5a);OK(vkEndCommandBuffer(commands));
        const VkSubmitInfo submission={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.commandBufferCount=1,.pCommandBuffers=&commands};
        Peer peer(hold);
        OK(vkQueueSubmit(queue,1,&submission,VK_NULL_HANDLE));
        const unsigned beforeFree=successes(NativeAdrenoMethodBoFree),beforeLive=live();
        for(unsigned i=0;i<capped.size()-1;i++){
            vkFreeMemory(device,capped[i],nullptr);capped[i]=VK_NULL_HANDLE;
            REQUIRE(!peer.forced.load());
            REQUIRE(successes(NativeAdrenoMethodBoFree)==beforeFree);
        }
        REQUIRE(live()==beforeLive);
        peer.watchdog();
        vkFreeMemory(device,capped.back(),nullptr);capped.back()=VK_NULL_HANDLE;
        REQUIRE(peer.forced.load());   // the free at the cap waited for the oldest record's fence
        peer.finish();
        REQUIRE(successes(NativeAdrenoMethodBoFree)==beforeFree+capped.size());
        REQUIRE(live()==beforeLive-capped.size());
        for(VkDeviceMemory allocation:unused)if(allocation)vkFreeMemory(device,allocation,nullptr);
        vkDestroyCommandPool(device,pool,nullptr);vkDestroyBuffer(device,buffer,nullptr);vkFreeMemory(device,used,nullptr);
        vkDestroyDevice(device,nullptr);vkDestroyInstance(instance,nullptr);
        REQUIRE(live()==0);
        std::printf("PASS: deferred BO %s; %u frees queued behind a pending fence without a wait, the next waited for the oldest record's "
                    "fence; native objects at exit=%u\n",argv[2],unsigned(capped.size()-1),live());
        return 0;
    }
    if (sustainedReset)
        begin.flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
    OK(vkBeginCommandBuffer(commands,&begin));
    vkCmdFillBuffer(commands,buffer,0,4096,0x5a5a5a5a);OK(vkEndCommandBuffer(commands));
    VkSubmitInfo si={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.commandBufferCount=1,.pCommandBuffers=&commands};
    if (residentCache) {
        VkDeviceMemory reused,fresh;
        void *address=nullptr;
        const unsigned purges=calls(NativeAdrenoMethodBoSetPurgeable);
        vkFreeMemory(device,unused[0],nullptr);
        const unsigned allocs=calls(NativeAdrenoMethodBoAlloc);
        const unsigned gpuMaps=calls(NativeAdrenoMethodBoMap);
        const unsigned cpuMaps=calls(NativeAdrenoMethodBoCpuMap);
        const unsigned cpuUnmaps=calls(NativeAdrenoMethodBoCpuUnmap);
        Peer peer(hold);
        peer.watchdog();
        OK(vkQueueSubmit(queue,1,&si,VK_NULL_HANDLE));
        OK(vkAllocateMemory(device,&ai,nullptr,&reused));
        OK(vkMapMemory(device,reused,0,VK_WHOLE_SIZE,0,&address));
        REQUIRE(address==oldAddress);
        REQUIRE(calls(NativeAdrenoMethodBoAlloc)==allocs && calls(NativeAdrenoMethodBoMap)==gpuMaps);
        REQUIRE(calls(NativeAdrenoMethodBoCpuMap)==cpuMaps && calls(NativeAdrenoMethodBoCpuUnmap)==cpuUnmaps);
        vkFreeMemory(device,reused,nullptr);
        OK(vkAllocateMemory(device,&ai,nullptr,&fresh));
        REQUIRE(!peer.forced.load() && lastIova()!=oldIova); // map while the conservative retirement fence is still held
        REQUIRE(calls(NativeAdrenoMethodBoSetPurgeable)==purges);
        peer.finish();
        OK(vkDeviceWaitIdle(device));
        vkFreeMemory(device,fresh,nullptr);
        vkDestroyCommandPool(device,pool,nullptr);
        vkDestroyBuffer(device,buffer,nullptr);
        vkFreeMemory(device,used,nullptr);
        vkDestroyDevice(device,nullptr);
        vkDestroyInstance(instance,nullptr);
        REQUIRE(live()==0);
        std::puts("PASS: mapped BO reused across an unrelated pending fence, pending retirement excluded, fresh map completed before fence");
        return 0;
    }
    if (sustainedReset) {
        LOAD(vkCreateFence);LOAD(vkWaitForFences);LOAD(vkResetFences);LOAD(vkDestroyFence);
        constexpr unsigned depth = 3, rounds = 64;
        VkFence fences[depth] = {};
        VkFenceCreateInfo create = {.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        for (VkFence &fence : fences)
            OK(vkCreateFence(device, &create, nullptr, &fence));
        const unsigned initialSubmissions = submissions();
        const unsigned initialObjects = live();
        const VkSubmitInfo empty = {.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO};
        for (unsigned frame = 0; frame < rounds; ++frame) {
            for (VkFence fence : fences)
                OK(vkQueueSubmit(queue, 1, &si, fence));
            OK(vkWaitForFences(device, depth, fences, VK_FALSE, 1000000000ull));
            OK(vkWaitForFences(device, depth, fences, VK_TRUE, 1000000000ull));
            OK(vkResetFences(device, depth, fences));
        }
        REQUIRE(submissions() == initialSubmissions + rounds * depth);
        REQUIRE(live() == initialObjects);
        {
            Peer peer(hold);
            OK(vkQueueSubmit(queue, 1, &si, fences[0]));
            OK(vkQueueSubmit(queue, 1, &si, fences[1]));
            OK(vkQueueSubmit(queue, 1, &empty, fences[2]));
            REQUIRE(vkWaitForFences(device, 1, &fences[2], VK_TRUE, 0) == VK_TIMEOUT);
            REQUIRE(vkWaitForFences(device, depth, fences, VK_FALSE, 0) == VK_TIMEOUT);
            inject(NativeAdrenoMethodWaitFence, 9, 1); // fixture kIOReturnNotResponding
            REQUIRE(vkWaitForFences(device, depth, fences, VK_FALSE, 100000000ull) == VK_ERROR_DEVICE_LOST);
        }
        for (VkFence fence : fences)
            vkDestroyFence(device, fence, nullptr);
        for (VkDeviceMemory allocation : unused)
            vkFreeMemory(device, allocation, nullptr);
        vkDestroyCommandPool(device, pool, nullptr);
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, used, nullptr);
        vkDestroyDevice(device, nullptr);
        vkDestroyInstance(instance, nullptr);
        REQUIRE(live() == 0);
        std::printf("PASS: %u frames through a depth-%u fence loop; pending wait-any reports timeout then device loss; objects at close=0\n",
                    rounds * depth, depth);
        return 0;
    }
    Peer peer(hold);
    unsigned beforeSubmit=submissions();
    OK(vkQueueSubmit(queue,1,&si,VK_NULL_HANDLE));REQUIRE(submissions()>beforeSubmit);
    const unsigned beforeLive=live(),beforeFree=successes(NativeAdrenoMethodBoFree),beforeUnmap=successes(NativeAdrenoMethodBoCpuUnmap);
    if(fenceError)inject(NativeAdrenoMethodWaitFence,7,1); // fixture kIOReturnIOError, before mutation
    if(!pressure)peer.watchdog();
    for(unsigned i=0;i<(pressure?256u:1u);i++){
        vkFreeMemory(device,unused[i],nullptr);unused[i]=VK_NULL_HANDLE;
        REQUIRE(!peer.forced.load());
        REQUIRE(successes(NativeAdrenoMethodBoFree)==beforeFree);
        REQUIRE(successes(NativeAdrenoMethodBoCpuUnmap)==beforeUnmap);
    }
    REQUIRE(live()==beforeLive);
    VkDeviceMemory probe=VK_NULL_HANDLE,after=VK_NULL_HANDLE;
    if(cleanupError){
        inject(NativeAdrenoMethodBoMap,7,1);inject(NativeAdrenoMethodBoFree,2,1);
        VkDeviceMemory refused=VK_NULL_HANDLE;
        REQUIRE(vkAllocateMemory(device,&ai,nullptr,&refused)==VK_ERROR_DEVICE_LOST);
        REQUIRE(live()==beforeLive+1);
        REQUIRE(successes(NativeAdrenoMethodBoFree)==beforeFree);
        REQUIRE(successes(NativeAdrenoMethodBoCpuUnmap)==beforeUnmap);
    }
    if(!fatal && !pressure){OK(vkAllocateMemory(device,&ai,nullptr,&probe));REQUIRE(lastIova()!=oldIova);REQUIRE(successes(NativeAdrenoMethodBoFree)==beforeFree);}
    if(pressure){
        peer.watchdog();
        vkFreeMemory(device,unused.back(),nullptr);unused.back()=VK_NULL_HANDLE;
        REQUIRE(peer.forced.load());
        REQUIRE(successes(NativeAdrenoMethodBoFree)==beforeFree+257);
        REQUIRE(successes(NativeAdrenoMethodBoCpuUnmap)==beforeUnmap+257);
    }
    peer.finish();
    if(!pressure&&!busy&&!fatal){
        OK(vkDeviceWaitIdle(device));
        REQUIRE(successes(NativeAdrenoMethodBoFree)==beforeFree+1);
        REQUIRE(successes(NativeAdrenoMethodBoCpuUnmap)==beforeUnmap+1);
    }
    if(busy)inject(NativeAdrenoMethodBoFree,2,1); // temporary busy must retain the IOVA
    if(freeError)inject(NativeAdrenoMethodBoFree,7,1);
    if(leaseError)inject(NativeAdrenoMethodBoCpuUnmap,7,1);
    if(viewError)setenv("HOSTSIM_FAIL_USER_UNMAP","1",1);
    VkResult result=vkAllocateMemory(device,&ai,nullptr,&after);
    if(fatal){
        REQUIRE(result==VK_ERROR_DEVICE_LOST);
        REQUIRE(successes(NativeAdrenoMethodBoFree)==beforeFree);
        REQUIRE(successes(NativeAdrenoMethodBoCpuUnmap)==beforeUnmap+(freeError?1u:0u));
    } else {
        REQUIRE(result==VK_SUCCESS);
        if(busy){
            REQUIRE(lastIova()!=oldIova);REQUIRE(successes(NativeAdrenoMethodBoFree)==beforeFree);
            VkDeviceMemory retry;OK(vkAllocateMemory(device,&ai,nullptr,&retry));
            REQUIRE(successes(NativeAdrenoMethodBoFree)==beforeFree+1);
            REQUIRE(successes(NativeAdrenoMethodBoCpuUnmap)==beforeUnmap+1);
            vkFreeMemory(device,retry,nullptr);
        } else REQUIRE(successes(NativeAdrenoMethodBoFree)>=beforeFree+(pressure?257u:1u));
    }
    unsetenv("HOSTSIM_FAIL_USER_UNMAP");inject(~0u,0,0);
    if(!fatal)OK(vkDeviceWaitIdle(device));
    if(probe)vkFreeMemory(device,probe,nullptr);
    if(after)vkFreeMemory(device,after,nullptr);
    vkDestroyCommandPool(device,pool,nullptr);vkDestroyBuffer(device,buffer,nullptr);vkFreeMemory(device,used,nullptr);
    vkDestroyDevice(device,nullptr);vkDestroyInstance(instance,nullptr);
    // A failed fence/view/lease release retains native ownership in this narrow peer;
    // it deliberately does not manufacture a successful IOKit close or recovery.
    if(!fatal)REQUIRE(live()==0);
    std::printf("PASS: deferred BO %s; native objects at exit=%u; software control only, no shader execution\n",argv[2],live());
    return 0;
}
