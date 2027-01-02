// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Host substitutes for the kernel APIs used by the *real* VTHost translation
// unit. No alternative worker or cancellation implementation lives in the test.
#pragma once
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <cstring>
#include <cstdarg>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#ifndef __APPLE__
typedef uint32_t mach_port_t;
#endif
using task_t=void *;
using proc_t=void *;
using IOReturn=int;
using wait_result_t=int;
using thread_t=std::thread *;
// The paravirt user client's host build (tests/vt_contract_host.cpp builds the real
// PianoVideoVTParavirt.cpp over this shim) needs these kernel names too. mach_port_t is the
// SDK's own typedef; it needs no substitute here.
using vnode_t=void *;
using io_user_reference_t=uint64_t;
using UInt32=uint32_t;
using IOByteCount=uint64_t;
using IOOptionBits=uint32_t;
// The two lookup codes carry the kernel's own values (IOReturn.h: iokit_common_err(0x2e2) and iokit_common_err(0x2c2)):
// 27.3 answers a surface lookup miss with kIOReturnBadArgument, and a log line that prints the code reads as on the tablet.
constexpr int kIOReturnNotFound=-1,kIOReturnNoMemory=-3;
constexpr IOReturn kIOReturnNotPermitted=IOReturn(0xe00002e2),kIOReturnBadArgument=IOReturn(0xe00002c2);
constexpr int kIOReturnSuccess=0,kIOReturnUnsupported=-5,kIOReturnNotOpen=-6,
              kIOReturnNoResources=-7,kIOReturnNotReady=-8;
constexpr IOOptionBits kIOMemoryKernelUserShared=IOOptionBits(0x02000000),kIOMemoryPhysicallyContiguous=IOOptionBits(0x01000000),
                        kIOMemoryMapperNone=IOOptionBits(0xffffffff);
constexpr unsigned kIOServiceSynchronous=1;
constexpr unsigned long page_size=16384;
struct IOExternalMethodDispatch;
constexpr int kIOMapAnywhere=0,kIODirectionInOut=0,kIOExternalMethodArgumentsCurrentVersion=0,KERN_SUCCESS=0,THREAD_UNINT=0;
constexpr int kIOMapReadOnly=1,kIODirectionOut=2;
inline task_t kernel_task=nullptr;
struct IOLock {std::mutex mutex;std::condition_variable cv;};
inline IOLock *IOLockAlloc(){return new IOLock;}
inline void IOLockFree(IOLock *p);
inline thread_local std::function<void(IOLock *)> beforeLock,beforeLockFree;
inline void IOLockFree(IOLock *p){if(beforeLockFree)beforeLockFree(p);delete p;}
inline void IOLockLock(IOLock *p){if(beforeLock)beforeLock(p);p->mutex.lock();}
inline void IOLockUnlock(IOLock *p){p->mutex.unlock();}
inline void IOLockWakeup(IOLock *p,void *,bool){p->cv.notify_all();}
inline void IOLockSleep(IOLock *p,void *,int){std::unique_lock<std::mutex> l(p->mutex,std::adopt_lock);p->cv.wait(l);l.release();}
inline thread_local std::function<void()> beforeKernelSleep;
inline std::atomic<uint64_t> testClockMs{0};
inline void IOSleep(unsigned ms){if(beforeKernelSleep)beforeKernelSleep();std::this_thread::sleep_for(std::chrono::milliseconds(ms));}
inline void *IOMalloc(size_t n){return std::malloc(n);}
inline void *IOMallocZero(size_t n){return std::calloc(1,n);}
inline void IOFree(void *p,size_t){std::free(p);}
// Capture off by default (every existing case sees the no-op it was written against). A case that needs to read the
// kernel log points ioLogCapture at its own vector; only the thread that set it captures, and the worker threads do not.
inline thread_local std::vector<std::string> *ioLogCapture=nullptr;
inline thread_local std::vector<std::string> *workerLogCapture=nullptr;
#define PIANO_LOG_HAVE_IOLOG 1
inline void IOLog(const char *fmt,...){
  if(!ioLogCapture)return;
  char line[1024];va_list ap;va_start(ap,fmt);std::vsnprintf(line,sizeof line,fmt,ap);va_end(ap);
  ioLogCapture->emplace_back(line);
}
inline void clock_get_uptime(uint64_t *t){
  const uint64_t ms=testClockMs.load();
  const auto ticks=ms?std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::milliseconds(ms)):
    std::chrono::steady_clock::now().time_since_epoch();
  *t=uint64_t(ticks.count());
}
inline void absolutetime_to_nanoseconds(uint64_t t,uint64_t *ns){*ns=uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::duration(t)).count());}
inline thread_t current_thread(){return nullptr;}
inline void thread_set_thread_name(thread_t,const char *){}
inline void thread_terminate(thread_t){}
inline thread_local std::thread *kernelThreadJoinTarget=nullptr;
inline void thread_deallocate(thread_t t){
  if(kernelThreadJoinTarget)*kernelThreadJoinTarget=std::move(*t);
  else t->detach();
  delete t;
}
inline int kernel_thread_start(void (*f)(void *,wait_result_t),void *p,thread_t *t){auto *log=workerLogCapture;*t=new std::thread([=]{ioLogCapture=log;f(p,0);});return 0;}
// The boot command line as far as a case needs one: bootArguments names it ("name=value ...") and an argument read
// into a 4-byte integer is answered from it. No case sets it unless it says so: every other reader, as before,
// sees "not on the command line".
inline const char *bootArguments=nullptr;
inline bool PE_parse_boot_argn(const char *name,void *value,size_t size){
  if(!bootArguments||size!=4)return false;
  const size_t n=std::strlen(name);
  for(const char *p=bootArguments;(p=std::strstr(p,name));p+=n){
    if(p!=bootArguments&&p[-1]!=' ')continue;
    if(p[n]!='=')continue;
    char *end=nullptr;const unsigned long v=std::strtoul(p+n+1,&end,10);
    if(end==p+n+1||v>UINT32_MAX)continue;
    std::memcpy(value,&v,4);return true;
  }
  return false;
}
extern "C" inline int proc_selfpid(){return 1;}
inline int proc_name(int pid,char *name,unsigned n){
  using Real=int(*)(int,char*,unsigned);
  static const Real real=reinterpret_cast<Real>(dlsym(RTLD_NEXT,"proc_name"));
  return real?real(pid,name,n):0;
}
// Hashes are diagnostic only. Allow a stub digest when driving wire admission.
inline thread_local bool stubAdmissionHash=false;
inline thread_local unsigned admissionHashCalls=0;
struct SHA256_CTX {};
inline void SHA256_Init(SHA256_CTX *){assert(stubAdmissionHash);++admissionHashCalls;}
inline void SHA256_Update(SHA256_CTX *,const void *data,size_t bytes){assert(stubAdmissionHash&&data&&bytes);}
inline void SHA256_Final(uint8_t *digest,SHA256_CTX *){assert(stubAdmissionHash);std::memset(digest,0,32);}
class OSObject {
  std::atomic<unsigned> refs{1};
public:
  virtual ~OSObject()=default;
  virtual bool init(){return true;}
  virtual void free(){}
  virtual OSObject *metaCast(const char *){return nullptr;}
  void retain(){++refs;}
  void release(){if(!--refs)delete this;}
};
#define OSSafeReleaseNULL(p) do {if(p){(p)->release();(p)=nullptr;}} while(0)
#define OSDynamicCast(T,p) dynamic_cast<T *>(p)
class OSDictionary:public OSObject {};
class OSString:public OSObject {
  std::string text;   // a property a case publishes carries its text; a bare one still reads empty
public:
  OSString()=default;
  explicit OSString(const char *s):text(s){}
  const char *getCStringNoCopy(){return text.c_str();}
  unsigned getLength(){return unsigned(text.size());}
};
class OSIterator:public OSObject {
public:
  std::vector<OSObject *> items;   // the attached clients a case's service lists, in registry order
  size_t next=0;
  OSObject *getNextObject(){return next<items.size()?items[next++]:nullptr;}
};
struct IOExternalMethodArguments {
  unsigned version=0,selector=0,scalarInputCount=0,scalarOutputCount=0;
  const uint64_t *scalarInput=nullptr;
  uint64_t *scalarOutput=nullptr;
  const void *structureInput=nullptr;
  void *structureOutput=nullptr;
  size_t structureInputSize=0,structureOutputSize=0;
};
using IOExternalMethodArgumentsOpaque=IOExternalMethodArguments;
class IOUserClient;
class IOService:public OSObject {
public:
  inline static IOService *surfaceRoot=nullptr;   // the one service anything here looks for (VTSurfaceModel.h)
  static OSDictionary *nameMatching(const char *name){return surfaceRoot&&!std::strcmp(name,"IOSurfaceRoot")?new OSDictionary:nullptr;}
  static IOService *copyMatchingService(OSDictionary *matching){
    if(!matching)return nullptr;
    surfaceRoot->retain();return surfaceRoot;
  }
  static IOService *getResourceService(){static IOService resources;return &resources;}
  virtual bool start(IOService *){return true;}
  virtual IOReturn newUserClient(task_t,task_t,unsigned,void *,IOUserClient **){return -1;}
  bool attach(IOService *){return true;}
  void detach(IOService *){}
  void registerService(unsigned){}
  void setProperty(const char *,const char *){}
  void setProperty(const char *,uint64_t,unsigned){}
  virtual OSIterator *getClientIterator(){return nullptr;}
};

class IOUserClient:public IOService {
public:
  virtual bool initWithTask(task_t,void *,UInt32,OSDictionary *){return true;}
  virtual IOReturn callExternalMethod(uint32_t,IOExternalMethodArguments *){std::abort();}
  virtual IOReturn clientClose(){return 0;}
  virtual IOReturn externalMethod(uint32_t,IOExternalMethodArguments *,IOExternalMethodDispatch *,
                                  OSObject *,void *){return -9;}
  virtual IOReturn registerNotificationPort(mach_port_t,UInt32,io_user_reference_t){return 0;}
  virtual void terminate(){}
  bool isInactive(){return false;}
  static OSObject *copyClientEntitlement(task_t,const char *){return nullptr;}
  virtual OSObject *copyProperty(const char *){return nullptr;}
};
class IOUserClient2022:public IOUserClient {
public:
  using IOUserClient::externalMethod;
  virtual IOReturn externalMethod(uint32_t s,IOExternalMethodArgumentsOpaque *a){return callExternalMethod(s,a);}
};
class IOMemoryMap:public OSObject {
  uintptr_t base;
  uint64_t length;
public:
  IOMemoryMap(uintptr_t b,uint64_t n):base(b),length(n){}
  uintptr_t getVirtualAddress(){return base;}
  uintptr_t getAddress(){return base;}
  uint64_t getLength(){return length;}
};
class IOMemoryDescriptor:public OSObject {
protected:
  uintptr_t base=0;
  uint64_t length=0;
public:
  inline static bool shortSourceSegment=false, unalignedSourceSegment=false;
  inline static std::atomic<unsigned> prepares{0}, completes{0};
  inline static unsigned inOut=0;   // sub-ranges handed to the hardware to write
  std::atomic<unsigned> prepared{0};
  int prepareStatus=0;      // not 0: prepare() fails with it
  bool refuseMap=false;     // no kernel address space for it
  static IOMemoryDescriptor *over(uint64_t base,uint64_t bytes){
    auto *md=new IOMemoryDescriptor;
    md->base=base;md->length=bytes;
    return md;
  }
  uint64_t address()const{return base;}
  uint64_t getLength()const{return length;}
  unsigned segmentQueries = 0;
  uint64_t getPhysicalSegment(uint64_t offset, IOByteCount *bytes, IOOptionBits flags) {
    ++segmentQueries;
    assert(prepared && flags == kIOMemoryMapperNone && offset < length);
    if (bytes) *bytes = shortSourceSegment ? 4095 : length - offset;
    return 0x10000000 + offset + unalignedSourceSegment;
  }
  int prepare(){assert(base);if(prepareStatus)return prepareStatus;++prepared;++prepares;return 0;}
  int complete(){assert(base&&prepared);--prepared;++completes;return 0;}
  // Every kernel map the tests model asks for kIOMapAnywhere alone: the decoder's copyFrame, the encoder's staged
  // read and its direct-input map. A read-only mapping was the staged read's until s36p20 and is no map any more:
  // 27.3 refuses it on a pool-backed surface descriptor.
  virtual IOMemoryMap *createMappingInTask(task_t task,uint64_t,int flags,uint64_t offset=0,uint64_t bytes=0){
    assert(task==kernel_task&&flags==kIOMapAnywhere&&base);
    assert(offset <= length && bytes <= length - offset);
    if(refuseMap)return nullptr;
    return new IOMemoryMap(base+offset,bytes ? bytes : length-offset);
  }
};

class IOSubMemoryDescriptor {
public:
  static IOMemoryDescriptor *withSubRange(IOMemoryDescriptor *parent,uint64_t offset,uint64_t length,int direction){
    assert(parent&&length&&offset<=parent->getLength()&&length<=parent->getLength()-offset&&direction==kIODirectionInOut);
    ++IOMemoryDescriptor::inOut;
    return IOMemoryDescriptor::over(parent->address()+offset,length);
  }
};

#ifndef PIANO_VIDEO_VT_ENCODER_HOST_TEST
#include "../vt/PianoVideoNative.h"
extern "C" {
// Video multi-session (d): the native layer's concurrent-session limit as piano_video_native_session_limit() answers it in
// the kext. 1 (one lease, one owner) unless a case raises it.
inline std::atomic<unsigned> nativeSessionLimit{1};
inline unsigned piano_video_native_session_limit(){return nativeSessionLimit.load();}
inline bool piano_video_native_encoder_enabled(){return false;}
inline bool piano_video_native_encoder_hevc_enabled(){return false;}
inline bool piano_video_native_encoder_direct_enabled(){return false;}
// The VT host's encoder reservation: a case that exercises it installs the lease model; any other case never gets here.
inline std::function<int(uint32_t,uint32_t *)> encoderReserveModel;
inline int piano_video_native_encoder_reserve(uint32_t codec,uint32_t *sid){if(!encoderReserveModel)std::abort();return encoderReserveModel(codec,sid);}
inline std::function<int(uint32_t,const pianovideo::enc::Settings *,uint32_t,uint32_t)> encoderPrepareModel;
inline std::function<int(uint32_t)> encoderCloseModel;
inline int piano_video_native_encoder_prepare(uint32_t sid,const pianovideo::enc::Settings *s,uint32_t w,uint32_t h){
  if(!encoderPrepareModel)std::abort();return encoderPrepareModel(sid,s,w,h);
}
inline int piano_video_native_encoder_submit(uint32_t,const uint8_t *,uint32_t,uint64_t,const pianovideo::enc::FrameControl *){std::abort();}
inline int piano_video_native_encoder_submit_direct(uint32_t,pianovideo::enc::DirectInput **,uint32_t,uint64_t,const pianovideo::enc::FrameControl *){std::abort();}
inline int piano_video_native_encoder_retune(uint32_t,uint32_t,uint32_t,uint32_t){std::abort();}
inline int piano_video_native_encoder_poll(uint32_t){std::abort();}
inline int piano_video_native_encoder_take(uint32_t,uint8_t *,uint32_t,uint32_t *,uint64_t *){std::abort();}
inline int piano_video_native_encoder_drain(uint32_t){std::abort();}
inline int piano_video_native_encoder_drain_status(uint32_t){std::abort();}
inline int piano_video_native_encoder_resume(uint32_t){std::abort();}
inline int piano_video_native_encoder_close(uint32_t sid){
  if(!encoderCloseModel)std::abort();return encoderCloseModel(sid);
}
}
#endif

// EL0 on the Mac cannot clean a DMA cache line. Keep the worker's actual
// row copy and mapping; vt_surface_host independently checks publish ranges.
struct SurfacePublisher {
  void clean(const uint8_t *p,uint64_t bytes){assert(p&&bytes);}
  void finish(){}
};

// ---------------------------------------------------------------------------
// The paravirtualization user client's host surface. tests/vt_contract_host.cpp defines
// PIANO_VIDEO_VT_PARAVIRT_HOST_TEST and builds the real PianoVideoVTParavirt.cpp over this
// shim; only what that translation unit uses, under the same names the kernel headers
// carry, so the source itself needs no test branch of its own.
struct kmod_info_t { char name[64]; };
inline kmod_info_t g_kernel_kmod_info{{"PianoVideo"}};
// The two locks of a class registration (libkern/c++/OSMetaClass.cpp, OSKext.cpp): preModLoad() takes the stalled-classes lock and
// keeps it, postModLoad() looks the kext up under sKextLock and lets go. The kext loader holds sKextLock over all of it, for every
// kext it starts. Whoever registers classes without sKextLock takes the two the other way round and, met by a loader between two
// kexts, hangs both for good. loaderRuns: another thread is loading kexts. hung: that meeting happened.
struct OSMetaClass {
  static inline bool stalledLock=false, loaderRuns=false, hung=false;
  static inline unsigned registrations=0;
  static void *preModLoad(const char *){++registrations; stalledLock=true; return (void *)1;}
  static IOReturn postModLoad(void *){
    if(loaderRuns)hung=true;   // it has sKextLock and waits for the stalled-classes lock this thread keeps
    stalledLock=false;
    return 0;
  }
};
// The device tree's one node a case looks at: /arm-io, with the "compatible" it has, if any.
struct IORegistryPlane;
inline const IORegistryPlane *gIODTPlane=nullptr;
class IORegistryEntry:public OSObject {
public:
  inline static IORegistryEntry *bus=nullptr;
  std::string compatible;
  static IORegistryEntry *fromPath(const char *path,const IORegistryPlane *){
    if(!bus||std::strcmp(path,"/arm-io"))return nullptr;
    bus->retain();return bus;
  }
  OSObject *copyProperty(const char *name){assert(!std::strcmp(name,"compatible"));return compatible.empty()?nullptr:new OSString(compatible.c_str());}
  void setProperty(const char *name,void *bytes,unsigned size){
    assert(!std::strcmp(name,"compatible"));compatible.assign(static_cast<const char *>(bytes),size);
  }
};
#define OSTypeAlloc(type) new type
#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, superclass)
#define kOSBooleanTrue ((OSObject *)8)   // never null: a missing entitlement must not compare equal

// The sysctl_oid the registration writes. Only the fields it touches, and only the
// pieces the host needs of the handlers: registerService/sysctl never run in the tests.
#include <cerrno>
constexpr int CTLTYPE_INT=1,CTLFLAG_RD=int(1u<<31),CTLFLAG_RW=(1<<30),CTLFLAG_LOCKED=0x20000000,CTLFLAG_OID2=(1<<26),OID_AUTO=-1;
constexpr uint32_t SYSCTL_OID_VERSION=1;
struct sysctl_req { int newptr=0; };
struct sysctl_oid {
  struct sysctl_oid *oid_parent; int oid_number; uint32_t oid_kind; const char *oid_name;
  int (*oid_handler)(struct sysctl_oid *,void *,int,struct sysctl_req *);
  const char *oid_fmt; const char *oid_descr; uint32_t oid_version;
};
inline sysctl_oid sysctl__kern_children;
inline int sysctl_handle_int(struct sysctl_oid *,int *,int,struct sysctl_req *){return 0;}
inline void sysctl_register_oid(struct sysctl_oid *){}

// The owning task as the paravirt client reads it. The test's task struct names its pid through
// the hook; every other call is the quiet "not a WebKit GPU process" path.
inline int (*proc_pid_hook)(proc_t)=nullptr;
inline int proc_pid(proc_t p){return proc_pid_hook?proc_pid_hook(p):1;}
inline proc_t get_bsdtask_info(task_t t){return reinterpret_cast<proc_t>(t);}
inline const char *proc_best_name(proc_t){return "vt-xpc";}
inline const char *cs_identity_get(proc_t){return nullptr;}
inline bool csproc_get_platform_binary(proc_t){return false;}
inline const char *csproc_get_teamid(proc_t){return nullptr;}
inline const char *vnode_getname(vnode_t){return nullptr;}
inline void vnode_putname(const char *){}
inline void vnode_put(vnode_t){}
extern "C" inline vnode_t proc_getexecutablevnode(proc_t){return nullptr;}

// The send-buffer and capture-region descriptor. The host map is the same allocation: which
// task it lands in never matters to a test, only that the client's message survives to be
// parsed out of it. `allocated` lets a case find its send buffer by the order selector0 built
// it in, so it can place its message bytes exactly where the kernel reads them.
class IOBufferMemoryDescriptor:public OSObject {
public:
  std::vector<uint8_t> data;
  inline static std::vector<IOBufferMemoryDescriptor *> allocated;
  explicit IOBufferMemoryDescriptor(uint64_t bytes):data(size_t(bytes)){allocated.push_back(this);}
  ~IOBufferMemoryDescriptor(){
    for(unsigned i=0;i<allocated.size();++i) if(allocated[i]==this) {allocated.erase(allocated.begin()+i);break;}
  }
  static IOBufferMemoryDescriptor *inTaskWithOptions(task_t,IOOptionBits,uint64_t bytes,uint64_t){
    return new IOBufferMemoryDescriptor(bytes);
  }
  static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(task_t,IOOptionBits,uint64_t bytes,uint64_t){
    return new IOBufferMemoryDescriptor(bytes);
  }
  void *getBytesNoCopy(){return data.data();}
  uint64_t getPhysicalSegment(uint64_t at,uint64_t *left,IOOptionBits){
    if(left)*left=data.size()-at;
    return 0x900000+at;
  }
  IOMemoryMap *createMappingInTask(task_t,uint64_t,int,uint64_t=0,uint64_t=0){
    return new IOMemoryMap(uintptr_t(data.data()),data.size());
  }
};

// The reply queue selector0 builds: an entry is its size and its bytes. It does not wrap round; it is as long as a test needs.
// From yzddmr6/onepluspad-2pro-macos drivers/soc/video/tests/EncHostFixture.h, d9c111473e6c0b8e6e48e4376e9ce4303ae370b7,
// BSD-2-Clause-Patent, Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors.
struct IODataQueueMemory { uint32_t queueSize,head,tail; uint8_t queue[1]; };
class QueueMemoryDescriptor:public IOMemoryDescriptor {
public:
  QueueMemoryDescriptor(uintptr_t at,uint64_t bytes){base=at;length=bytes;}
  IOMemoryMap *createMappingInTask(task_t,uint64_t,int,uint64_t=0,uint64_t=0) override{
    return new IOMemoryMap(base,length);
  }
};
class IOSharedDataQueue:public OSObject {
  std::vector<uint32_t> words;
protected:
  IODataQueueMemory *dataQueue=nullptr;
  virtual void sendDataAvailableNotification(){++notifications;}
public:
  inline static unsigned notifications=0;
  bool initWithCapacity(uint32_t size){
    words.assign((sizeof(IODataQueueMemory)+size+3)/4,0);
    dataQueue=reinterpret_cast<IODataQueueMemory *>(words.data());
    dataQueue->queueSize=size;
    return true;
  }
  IOMemoryDescriptor *getMemoryDescriptor(){return new QueueMemoryDescriptor(uintptr_t(words.data()),words.size()*4);}
  void setNotificationPort(mach_port_t){}
  uint8_t *at(uint32_t offset){return reinterpret_cast<uint8_t *>(dataQueue)+offsetof(IODataQueueMemory,queue)+offset;}
  bool enqueue(void *bytes,uint32_t size){
    IODataQueueMemory &q=*dataQueue;
    if(size>q.queueSize-q.tail||sizeof size>q.queueSize-q.tail-size)return false;
    std::memcpy(at(q.tail),&size,sizeof size);
    std::memcpy(at(q.tail)+sizeof size,bytes,size);
    const bool empty=q.head==q.tail;
    q.tail+=uint32_t(sizeof size)+size;
    if(empty)sendDataAvailableNotification();   // IOSharedDataQueue.cpp: no notification while anything is left
    return true;
  }
  const void *peek(){return dataQueue->head==dataQueue->tail?nullptr:at(dataQueue->head);}
};

#include "VTSurfaceModel.h"
