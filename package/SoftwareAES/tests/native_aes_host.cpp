// SPDX-License-Identifier: BSD-2-Clause-Patent
// NativeAES.cpp itself on the host: the requests FairPlayIOKit and AppleImage4 make, with their device keys. IOKit, the device tree and
// libkern's crypto are stand-ins; the ciphers are CommonCrypto's. The kernel headers that NativeAES.cpp and OriginalAESABI.h name must be
// empty files on the include path (tooling/k27/build-native-software-aes.sh makes them). The chip identity here is invented.
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <mach/mach_time.h>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "NativeAES line %d: %s\n", __LINE__, #expr); std::abort(); } } while (0)

using IOReturn = int;
using IOOptionBits = unsigned;
using task_t = unsigned;
constexpr task_t kernel_task = 1;
constexpr IOOptionBits kIOMapAnywhere = 1, kIOMapReadOnly = 2;
enum { kIODirectionIn = 1, kIODirectionOut = 2, kIODirectionInOut = 3 };
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnBadArgument = -1, kIOReturnNoMemory = -2, kIOReturnIOError = -3, kIOReturnUnsupported = -4;

static char logged[4096];
static void IOLog(const char *format, ...)
{
  const size_t at = std::strlen(logged);
  va_list args;
  va_start(args, format);
  std::vsnprintf(logged + at, sizeof(logged) - at, format, args);
  va_end(args);
}
static void *IOMalloc(size_t bytes) { return std::malloc(bytes); }
static void IOFree(void *data, size_t) { std::free(data); }
static void cc_clear(size_t bytes, void *data) { std::memset(data, 0, bytes); }

struct IOMemoryMap {
  uintptr_t address;
  size_t length;
  uintptr_t getVirtualAddress() const { return address; }
  size_t getLength() const { return length; }
  void release() { delete this; }
};
#define OSSafeReleaseNULL(object) do { if (object) (object)->release(); (object) = nullptr; } while (0)
struct IOMemoryDescriptor {   // released through its own type: both are plain data of one size
  unsigned char *data;
  size_t length;
  bool owned;
  static IOMemoryDescriptor *withAddressRange(mach_vm_address_t address, size_t bytes, int, task_t)
  {
    return new IOMemoryDescriptor{reinterpret_cast<unsigned char *>(address), bytes, false};
  }
  size_t getLength() const { return length; }
  IOReturn prepare() { return 0; }
  IOReturn complete() { return 0; }
  size_t readBytes(size_t at, void *out, size_t bytes) { std::memcpy(out, data + at, bytes); return bytes; }
  size_t writeBytes(size_t at, const void *in, size_t bytes) { std::memcpy(data + at, in, bytes); return bytes; }
  IOMemoryMap *createMappingInTask(task_t, uintptr_t, IOOptionBits, size_t at, size_t bytes)
  {
    return new IOMemoryMap{reinterpret_cast<uintptr_t>(data + at), bytes};
  }
  void release() { if (owned) std::free(data); delete this; }
};
struct IOBufferMemoryDescriptor : IOMemoryDescriptor {
  static IOBufferMemoryDescriptor *withCapacity(size_t bytes, int)
  {
    return new IOBufferMemoryDescriptor{{static_cast<unsigned char *>(std::calloc(1, bytes)), bytes, true}};
  }
};

struct OSObject {};
struct OSData : OSObject {
  uint64_t value;
  size_t getLength() const { return sizeof(value); }
  const void *getBytesNoCopy() const { return &value; }
};
#define OSDynamicCast(type, object) static_cast<type *>(object)
static const int plane = 0, *const gIODTPlane = &plane;
static OSData chipId;
struct IORegistryEntry {
  static IORegistryEntry *fromPath(const char *path, const int *) { CHECK(!std::strcmp(path, "/chosen")); return new IORegistryEntry; }
  OSObject *getProperty(const char *name) { CHECK(!std::strcmp(name, "unique-chip-id")); return chipId.value ? &chipId : nullptr; }
  void release() { delete this; }
};

struct OSSymbol;
struct IOWorkLoop;
#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, parent)
struct IOService {
  virtual ~IOService() = default;
  virtual bool start(IOService *) { return true; }
  virtual IOWorkLoop *getWorkLoop() const { return nullptr; }
  virtual IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) { return kIOReturnUnsupported; }
  void setProperty(const char *, bool) {}
  void registerService() { ++registered; }
  unsigned registered = 0;
  unsigned char rest[0x88 - 0x10];   // OriginalAESABI.h checks the sizes
};
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-private-field"
#include "../OriginalAESABI.h"
#pragma clang diagnostic pop
// The parents' own methods, which the kernel's IOCryptoAcceleratorFamily has. None is reached.
const char *IOCryptoAccelerator::getAlgorithmName() { std::abort(); }
bool IOAESAccelerator::start(IOService *) { std::abort(); }
IOWorkLoop *IOAESAccelerator::getWorkLoop() const { std::abort(); }
IOReturn IOAESAccelerator::callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) { std::abort(); }
const char *IOAESAccelerator::getAlgorithmName() { std::abort(); }
IOReturn IOAESAccelerator::performAES(void *, void *, task_t, unsigned long long, IOAESIV *, IOAESOperation, IOAESKeyData *,
                                      IOAESCompletion, void *) { std::abort(); }
IOReturn IOAESAccelerator::performAES(IOMemoryDescriptor *, IOMemoryDescriptor *, unsigned long long, IOAESIV *, IOAESOperation,
                                      IOAESKeyData *, unsigned long long, unsigned long long, IOAESCompletion, void *) { std::abort(); }
bool IOAESAccelerator::isKeySupported(unsigned) { std::abort(); }
unsigned IOAESAccelerator::getSupportedOptions() { std::abort(); }
IOReturn IOAESAccelerator::performAESQuantum(IOAESAcceleratorCommand *) { std::abort(); }
void IOAESAccelerator::completeAESQuantum(IOAESAcceleratorCommand *) { std::abort(); }
IOReturn IOAESAccelerator::performImmediateAES(IOAESAcceleratorCommand *) { std::abort(); }
void IOAESAccelerator::disableHardwareKey(unsigned) { std::abort(); }
void IOAESAccelerator::createSpecialKeys() { std::abort(); }
IOReturn IOAESAccelerator::_queueLocked(IOAESAcceleratorCommand *) { std::abort(); }
void IOAESAccelerator::_startCommand() { std::abort(); }
void IOAESAccelerator::_completeAES(IOAESAcceleratorCommand *) { std::abort(); }

constexpr size_t SHA256_DIGEST_LENGTH = CC_SHA256_DIGEST_LENGTH;
using SHA256_CTX = CC_SHA256_CTX;
static void SHA256_Init(SHA256_CTX *context) { CC_SHA256_Init(context); }
static void SHA256_Update(SHA256_CTX *context, const void *data, size_t bytes) { CC_SHA256_Update(context, data, CC_LONG(bytes)); }
static void SHA256_Final(unsigned char *digest, SHA256_CTX *context) { CC_SHA256_Final(digest, context); }

struct aes_encrypt_ctx { unsigned char key[32]; size_t bytes; };
using aes_decrypt_ctx = aes_encrypt_ctx;
struct ccmode_cbc { size_t size, block_size; };
static const ccmode_cbc mode = {sizeof(aes_encrypt_ctx), 16};
static const struct { const ccmode_cbc *ccaes_cbc_encrypt, *ccaes_cbc_decrypt; } functions = {&mode, &mode}, *g_crypto_funcs = &functions;
static int aes_encrypt_key(const unsigned char *key, size_t bytes, aes_encrypt_ctx *context)
{
  std::memcpy(context->key, key, context->bytes = bytes);
  return 0;
}
static int aes_decrypt_key(const unsigned char *key, size_t bytes, aes_decrypt_ctx *context) { return aes_encrypt_key(key, bytes, context); }
static int crypt(CCOperation operation, const unsigned char *in, const unsigned char *iv, unsigned blocks, unsigned char *out, const aes_encrypt_ctx *context)
{
  size_t moved = 0;
  return CCCrypt(operation, kCCAlgorithmAES, 0, context->key, context->bytes, iv, in, blocks * 16ul, out, blocks * 16ul, &moved);
}
static int aes_encrypt_cbc(const unsigned char *in, const unsigned char *iv, unsigned blocks, unsigned char *out, const aes_encrypt_ctx *context)
{
  return crypt(kCCEncrypt, in, iv, blocks, out, context);
}
static int aes_decrypt_cbc(const unsigned char *in, const unsigned char *iv, unsigned blocks, unsigned char *out, const aes_decrypt_ctx *context)
{
  return crypt(kCCDecrypt, in, iv, blocks, out, context);
}

struct sysctl_req;
struct sysctl_oid {
  void *oid_parent;
  int oid_number, oid_kind;
  const char *oid_name;
  int (*oid_handler)(sysctl_oid *, void *, int, sysctl_req *);
  const char *oid_fmt, *oid_descr;
  int oid_version;
};
enum { OID_AUTO = -1, CTLTYPE_STRING = 3, CTLFLAG_RD = 8, CTLFLAG_LOCKED = 16, CTLFLAG_OID2 = 32, SYSCTL_OID_VERSION = 1 };
#define SYSCTL_DECL(name) static int sysctl_##name##_children
static char line[512];
static int SYSCTL_OUT(sysctl_req *, const void *text, size_t bytes) { CHECK(bytes <= sizeof(line)); std::memcpy(line, text, bytes); return 0; }
#define sysctl__machdep_children sysctl__machdep_children
static sysctl_oid *published;
static void sysctl_register_oid(sysctl_oid *oid) { published = oid; }
#define bzero(data, bytes) std::memset(data, 0, bytes)

#include "../NativeAES.cpp"

// What a client of KEY gets back for one block, and what it must be: AES-128-CBC under SHA-256(LABEL with its NUL, chip id)[0..15].
static IOReturn request(NativeAES &aes, uint32_t selector, uint32_t bits, IOAESOperation operation, const unsigned char *in, unsigned char *out)
{
  IOAESKeyData key = {};
  key.bits = bits;
  key.selector = selector;
  IOAESIV iv = {};
  return aes.performAES(const_cast<unsigned char *>(in), out, kernel_task, 16, &iv, operation, &key, nullptr, nullptr);
}

static void expected(const char *label, uint64_t chip, const unsigned char *in, unsigned char *out)
{
  unsigned char digest[32], iv[16] = {};
  CC_SHA256_CTX context;
  CC_SHA256_Init(&context);
  CC_SHA256_Update(&context, label, CC_LONG(std::strlen(label) + 1));
  CC_SHA256_Update(&context, &chip, sizeof(chip));
  CC_SHA256_Final(digest, &context);
  size_t moved = 0;
  CHECK(!CCCrypt(kCCEncrypt, kCCAlgorithmAES, 0, digest, 16, iv, in, 16, out, 16, &moved) && moved == 16);
}

int main()
{
  NativeAES aes;
  CHECK(aes.start(nullptr) && aes.registered == 1 && published);   // the known answers and the interface test of start()
  const unsigned char plain[16] = "synthetic state";
  unsigned char wrapped[4][16], back[16], want[16];
  const uint32_t selectors[] = {0x899, 0x89c, 0x89d, 0x8a4};

  // No identity in the device tree: no key, and nobody is told there is one.
  for (uint32_t selector : selectors) {
    CHECK(!aes.isKeySupported(selector));
    CHECK(request(aes, selector, 128, IOAESEncrypt, plain, back) == kIOReturnUnsupported);
  }
  const uint32_t refused = native_aes_unsupported_key;

  chipId.value = 0x0123456789abcdefull;
  for (unsigned i = 0; i < 4; ++i) {
    char label[40];
    std::snprintf(label, sizeof(label), "UniXNU software AES key 0x%x", selectors[i]);
    CHECK(aes.isKeySupported(selectors[i]));
    CHECK(!request(aes, selectors[i], 128, IOAESEncrypt, plain, wrapped[i]));
    expected(label, chipId.value, plain, want);
    CHECK(!std::memcmp(wrapped[i], want, 16));
    CHECK(!request(aes, selectors[i], 128, IOAESDecrypt, wrapped[i], back) && !std::memcmp(back, plain, 16));
    for (unsigned j = 0; j < i; ++j) CHECK(std::memcmp(wrapped[i], wrapped[j], 16));
  }
  CHECK(native_aes_fairplay_key_uses == 6 && native_aes_nonce_key_uses == 2 && native_aes_unsupported_key == refused);

  // Another tablet's identity does not open it.
  chipId.value ^= 1;
  CHECK(!request(aes, 0x89c, 128, IOAESDecrypt, wrapped[1], back) && std::memcmp(back, plain, 16));

  // Apple's shared and extended keys and any other operation stay refused, the output untouched, nothing counted as a key's use.
  std::memset(back, 0x5a, sizeof(back));
  for (uint32_t selector : {0x8a1u, 0xbb8u, 0xc1cu, 0xc1eu, 0x8000089cu}) {
    CHECK(!aes.isKeySupported(selector));
    CHECK(request(aes, selector, 128, IOAESEncrypt, plain, back) == kIOReturnUnsupported);
    CHECK(native_aes_last_unsupported_selector == selector);
  }
  CHECK(request(aes, 0x89c, 128, IOAESOperation(2), plain, back) == kIOReturnUnsupported && native_aes_last_unsupported_selector == 0x89c);
  CHECK(request(aes, 0x89d, 256, IOAESEncrypt, plain, back) == kIOReturnUnsupported);
  for (unsigned char byte : back) CHECK(byte == 0x5a);
  CHECK(native_aes_fairplay_key_uses == 7 && aes.getSupportedOptions() == 1);

  published->oid_handler(published, nullptr, 0, nullptr);
  CHECK(std::strstr(line, " fairplay_uses=7 nonce_0x8a4_uses=2 "));
  CHECK(std::strstr(logged, "device key 0x899 asked for (FairPlayIOKit") && !std::strstr(logged, "device key 0x89c asked"));
  std::puts("SoftwareAES host tests: NativeAES's device keys passed");
  return 0;
}
