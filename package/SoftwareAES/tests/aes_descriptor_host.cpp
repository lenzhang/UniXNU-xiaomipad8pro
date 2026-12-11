// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer aes_descriptor_host.cpp -o /tmp/aes_descriptor_host && /tmp/aes_descriptor_host
#include "../AesRequest.h"
#include <CommonCrypto/CommonCryptor.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace softwareaes;
using IOReturn = int;
using IOOptionBits = unsigned;
using task_t = unsigned;
constexpr task_t kernel_task = 1;
constexpr IOOptionBits kIOMapAnywhere = 1, kIOMapReadOnly = 2;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnBadArgument = -1, kIOReturnNoMemory = -2,
                   kIOReturnIOError = -3, kPrepareError = -4, kOutputCompleteError = -5, kInputCompleteError = -6;

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "AES descriptor line %d: %s\n", __LINE__, #expr); std::abort(); } } while (0)

enum class MapMode { Full, Null, Short, ZeroAddress };

struct IOTrace {
  unsigned prepared = 0, requiredPreparations = 0, liveMaps = 0, released = 0;
  unsigned allocations = 0, scrubs = 0, frees = 0;
  bool failAllocation = false;
  void *buffer = nullptr;
  std::vector<size_t> cipherSizes;
  std::vector<const void *> completed;
};

static IOTrace trace;
static unsigned descriptorRuns;

struct IOMemoryMap {
  const bool &prepared;
  uintptr_t address;
  size_t length;

  uintptr_t getVirtualAddress() const { CHECK(prepared); return address; }
  size_t getLength() const { CHECK(prepared); return length; }
  void release() {
    CHECK(prepared && trace.prepared == trace.requiredPreparations && trace.liveMaps > 0);
    --trace.liveMaps;
    ++trace.released;
    delete this;
  }
};

struct IOMemoryDescriptor {
  std::vector<unsigned char> data;
  size_t mapOffset, mapBytes;
  IOOptionBits mapOptions;
  MapMode mapMode = MapMode::Full;
  bool prepared = false;
  IOReturn prepareError = kIOReturnSuccess, completeError = kIOReturnSuccess;
  unsigned prepares = 0, maps = 0, reads = 0, writes = 0;

  size_t getLength() const { return data.size(); }
  IOReturn prepare() {
    CHECK(!prepared && prepares++ == 0 && trace.liveMaps == 0 && trace.allocations == 0);
    if (prepareError) return prepareError;
    prepared = true;
    ++trace.prepared;
    return kIOReturnSuccess;
  }
  IOReturn complete() {
    CHECK(prepared && trace.liveMaps == 0 && !trace.buffer);
    prepared = false;
    --trace.prepared;
    trace.completed.push_back(this);
    return completeError;
  }
  IOMemoryMap *createMappingInTask(task_t task, uintptr_t address, IOOptionBits options, size_t offset, size_t bytes) {
    CHECK(prepared && trace.prepared == trace.requiredPreparations && trace.allocations == 0 && maps++ == 0);
    CHECK(task == kernel_task && address == 0 && options == mapOptions);
    CHECK(offset == mapOffset && bytes == mapBytes && fits(data.size(), offset, bytes));
    if (mapMode == MapMode::Null) return nullptr;
    ++trace.liveMaps;
    const uintptr_t mappedAddress = mapMode == MapMode::ZeroAddress ? 0 : uintptr_t(data.data() + offset);
    return new IOMemoryMap{prepared, mappedAddress, mapMode == MapMode::Short ? bytes - 1 : bytes};
  }
  size_t readBytes(size_t offset, void *buffer, size_t bytes) {
    CHECK(prepared && trace.buffer == buffer && trace.liveMaps == 0 && fits(data.size(), offset, bytes));
    CHECK(offset == mapOffset + reads++ * kBufferBytes && bytes == std::min(kBufferBytes, mapBytes - (offset - mapOffset)));
    std::memcpy(buffer, data.data() + offset, bytes);
    return bytes;
  }
  size_t writeBytes(size_t offset, const void *buffer, size_t bytes) {
    CHECK(prepared && trace.buffer == buffer && trace.liveMaps == 0 && fits(data.size(), offset, bytes));
    CHECK(bytes && bytes <= kBufferBytes);
    ++writes;
    std::memcpy(data.data() + offset, buffer, bytes);
    return bytes;
  }
};

#define OSSafeReleaseNULL(map) do { if (map) { (map)->release(); (map) = nullptr; } } while (0)

static void *IOMalloc(size_t bytes)
{
  CHECK(bytes == kBufferBytes && trace.allocations++ == 0 && trace.liveMaps == 0);
  CHECK(trace.prepared == trace.requiredPreparations);
  if (trace.failAllocation) return nullptr;
  trace.buffer = std::malloc(bytes);
  CHECK(trace.buffer);
  return trace.buffer;
}

static void cc_clear(size_t bytes, void *buffer)
{
  if (bytes == kBufferBytes) {
    CHECK(buffer == trace.buffer && trace.scrubs++ == 0);
  } else {
    CHECK(bytes == sizeof(IOAESKeyData));
  }
  std::memset(buffer, 0, bytes);
}

static void IOFree(void *buffer, size_t bytes)
{
  CHECK(buffer == trace.buffer && bytes == kBufferBytes && trace.scrubs == 1 && trace.frees++ == 0);
  const auto *data = static_cast<const unsigned char *>(buffer);
  CHECK(std::all_of(data, data + bytes, [](unsigned char byte) { return byte == 0; }));
  std::free(buffer);
  trace.buffer = nullptr;
}

#define SOFTWARE_AES_HOST_TEST
#include "../AesDescriptorRequest.h"

static constexpr IOAESKeyData key = {128, {0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,
                                         0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c}, 0};
static constexpr IOAESIV iv = {{0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15}};

static void aesCbc(CCOperation operation, const unsigned char *input, unsigned char *output,
                   size_t bytes, const unsigned char *chain, const IOAESKeyData &working)
{
  size_t moved = 0;
  CHECK(CCCrypt(operation, kCCAlgorithmAES, 0, working.bytes, working.bits / 8, chain,
                input, bytes, output, bytes, &moved) == kCCSuccess);
  CHECK(moved == bytes);
}

struct Request {
  static constexpr size_t inputOffset = 19;
  static constexpr unsigned char sentinel = 0xa5;
  const size_t bytes, outputOffset;
  IOMemoryDescriptor input, separateOutput;
  IOMemoryDescriptor &output;
  std::array<unsigned char, kBlockBytes> chain{};
  bool failCipher = false;

  Request(size_t bytes, bool shared, size_t outputOffset)
      : bytes(bytes), outputOffset(outputOffset),
        input{std::vector<unsigned char>((shared ? std::max(inputOffset, outputOffset) : inputOffset) + bytes + 13, sentinel),
              inputOffset, bytes, shared ? kIOMapAnywhere : kIOMapAnywhere | kIOMapReadOnly},
        separateOutput{std::vector<unsigned char>(shared ? 0 : outputOffset + bytes + 17, sentinel),
                       outputOffset, bytes, kIOMapAnywhere},
        output(shared ? input : separateOutput) {}

  DescriptorResult run(CCOperation operation, bool failAllocation = false) {
    ++descriptorRuns;
    trace = {};
    trace.requiredPreparations = &input == &output ? 1 : 2;
    trace.failAllocation = failAllocation;
    if (IOReturn validation = validateDescriptorRanges(&input, &output, bytes, inputOffset, outputOffset)) {
      return {validation, false};
    }
    auto outcome = transformDescriptors(&input, &output, bytes, inputOffset, outputOffset, iv, key, chain.data(),
        [&](const unsigned char *in, unsigned char *out, size_t count, unsigned char *chaining,
            const IOAESKeyData &working) {
          CHECK(trace.prepared == trace.requiredPreparations);
          if (trace.buffer) {
            CHECK(in == trace.buffer && out == trace.buffer && trace.liveMaps == 0);
          } else {
            CHECK(in == input.data.data() + inputOffset && out == output.data.data() + outputOffset);
            CHECK(count == bytes && trace.liveMaps == trace.requiredPreparations);
          }
          trace.cipherSizes.push_back(count);
          if (failCipher) return 1;
          std::array<unsigned char, kBlockBytes> next;
          if (operation == kCCDecrypt) std::memcpy(next.data(), in + count - kBlockBytes, kBlockBytes);
          aesCbc(operation, in, out, count, chaining, working);
          if (operation == kCCEncrypt) std::memcpy(next.data(), out + count - kBlockBytes, kBlockBytes);
          std::memcpy(chaining, next.data(), kBlockBytes);
          return 0;
        });
    CHECK(!input.prepared && !output.prepared && !trace.prepared && !trace.liveMaps && !trace.buffer);
    return outcome;
  }

  void checkCompletion() const {
    std::vector<const void *> expected{&input};
    if (&input != &output) expected.insert(expected.begin(), &output);
    CHECK(trace.completed == expected);
  }
};

static void checkBounce(const Request &request)
{
  std::vector<size_t> expectedSizes;
  for (size_t remaining = request.bytes; remaining;) {
    const size_t count = std::min(kBufferBytes, remaining);
    expectedSizes.push_back(count);
    remaining -= count;
  }
  CHECK(trace.cipherSizes == expectedSizes);
  CHECK(trace.allocations == 1 && trace.scrubs == 1 && trace.frees == 1);
  CHECK(request.input.reads == expectedSizes.size() && request.output.writes == expectedSizes.size());
  request.checkCompletion();
}

static void testParity(size_t bytes, bool shared, CCOperation operation)
{
  std::vector<unsigned char> plaintext(bytes), ciphertext(bytes);
  for (size_t i = 0; i < bytes; ++i) plaintext[i] = static_cast<unsigned char>(i * 31 + i / 251);
  aesCbc(kCCEncrypt, plaintext.data(), ciphertext.data(), bytes, iv.bytes, key);
  const auto &input = operation == kCCEncrypt ? plaintext : ciphertext;
  const auto &output = operation == kCCEncrypt ? ciphertext : plaintext;
  const size_t offset = shared ? Request::inputOffset : 35;
  Request direct(bytes, shared, offset), bounce(bytes, shared, offset);
  bounce.input.mapMode = MapMode::Null;
  for (Request *request : {&direct, &bounce}) {
    std::copy(input.begin(), input.end(), request->input.data.begin() + Request::inputOffset);
    auto expected = request->output.data;
    std::copy(output.begin(), output.end(), expected.begin() + offset);
    auto outcome = request->run(operation);
    CHECK(outcome.status == kIOReturnSuccess && outcome.invokeCallback);
    CHECK(request->output.data == expected);
    if (!shared) CHECK(std::equal(input.begin(), input.end(), request->input.data.begin() + Request::inputOffset));
    CHECK(std::equal(request->chain.begin(), request->chain.end(), ciphertext.end() - kBlockBytes));
    if (request == &bounce) {
      CHECK(bounce.input.maps == 1 && (shared || bounce.output.maps == 0) && trace.released == 0);
      checkBounce(bounce);
    } else {
      CHECK(direct.input.maps == 1 && direct.output.maps == 1 && trace.released == (shared ? 1u : 2u));
      CHECK(direct.input.reads == 0 && direct.output.writes == 0);
      CHECK(trace.allocations == 0 && trace.scrubs == 0 && trace.frees == 0);
      CHECK(trace.cipherSizes == std::vector<size_t>{bytes});
      direct.checkCompletion();
    }
  }
  CHECK(direct.output.data == bounce.output.data && direct.chain == bounce.chain);
}

static void testMappingFailures()
{
  for (MapMode mode : {MapMode::Null, MapMode::Short, MapMode::ZeroAddress}) {
    for (unsigned failingMap : {0u, 1u, 2u}) {
      const bool shared = failingMap == 2;
      Request request(2 * kBufferBytes + kBlockBytes, shared, shared ? Request::inputOffset : 35);
      (failingMap == 1 ? request.output : request.input).mapMode = mode;
      std::vector<unsigned char> expected(request.bytes);
      aesCbc(kCCEncrypt, request.input.data.data() + Request::inputOffset, expected.data(), request.bytes, iv.bytes, key);
      auto outcome = request.run(kCCEncrypt);
      CHECK(outcome.status == kIOReturnSuccess && outcome.invokeCallback);
      CHECK(request.input.maps == 1 && request.output.maps == (shared || failingMap == 1 ? 1u : 0u));
      CHECK(trace.released == unsigned(failingMap == 1) + unsigned(mode != MapMode::Null));
      CHECK(std::equal(expected.begin(), expected.end(), request.output.data.begin() + request.outputOffset));
      CHECK(std::equal(request.chain.begin(), request.chain.end(), expected.end() - kBlockBytes));
      checkBounce(request);
    }
  }
}

static void testSharedRanges()
{
  constexpr size_t bytes = 64;
  Request shifted(bytes, true, Request::inputOffset + kBlockBytes);
  auto outcome = shifted.run(kCCEncrypt);
  CHECK(outcome.status == kIOReturnBadArgument && !outcome.invokeCallback);
  CHECK(shifted.input.prepares == 0 && shifted.input.maps == 0 && trace.completed.empty() && trace.allocations == 0);

  Request disjoint(bytes, true, Request::inputOffset + bytes);
  std::array<unsigned char, bytes> expected;
  const auto *input = disjoint.input.data.data() + Request::inputOffset;
  aesCbc(kCCEncrypt, input, expected.data(), bytes, iv.bytes, key);
  outcome = disjoint.run(kCCEncrypt);
  CHECK(outcome.status == kIOReturnSuccess && outcome.invokeCallback);
  CHECK(disjoint.input.maps == 0 && trace.released == 0);
  CHECK(std::equal(expected.begin(), expected.end(), disjoint.output.data.begin() + disjoint.outputOffset));
  CHECK(std::all_of(input, input + bytes, [](unsigned char byte) { return byte == Request::sentinel; }));
  checkBounce(disjoint);
}

static void testLifecycleFailures()
{
  for (bool failInput : {false, true}) {
    Request request(64, false, 35);
    (failInput ? request.input : request.output).prepareError = kPrepareError;
    auto outcome = request.run(kCCEncrypt);
    CHECK(outcome.status == kPrepareError && !outcome.invokeCallback);
    CHECK(request.input.prepares == 1 && request.output.prepares == unsigned(!failInput));
    CHECK(request.input.maps == 0 && request.output.maps == 0 && trace.allocations == 0);
    const auto expected = failInput ? std::vector<const void *>{} : std::vector<const void *>{&request.input};
    CHECK(trace.completed == expected);
  }
  for (IOReturn outputError : {kIOReturnSuccess, kOutputCompleteError}) {
    Request request(64, false, 35);
    request.output.completeError = outputError;
    request.input.completeError = kInputCompleteError;
    auto outcome = request.run(kCCEncrypt);
    CHECK(outcome.status == (outputError ? outputError : kInputCompleteError) && outcome.invokeCallback);
    CHECK(trace.released == 2 && trace.allocations == 0);
    request.checkCompletion();
  }
  for (bool shared : {false, true}) {
    Request request(64, shared, shared ? Request::inputOffset : 35);
    request.failCipher = true;
    auto outcome = request.run(kCCEncrypt);
    CHECK(outcome.status == kIOReturnIOError && outcome.invokeCallback);
    CHECK(trace.released == (shared ? 1u : 2u) && trace.allocations == 0 && trace.cipherSizes.size() == 1);
    request.checkCompletion();
  }
  Request noMemory(64, false, 35);
  noMemory.output.mapMode = MapMode::Short;
  auto outcome = noMemory.run(kCCEncrypt, true);
  CHECK(outcome.status == kIOReturnNoMemory && !outcome.invokeCallback);
  CHECK(trace.released == 2 && trace.allocations == 1 && trace.frees == 0 && trace.cipherSizes.empty());
  noMemory.checkCompletion();

  Request bounceError(64, false, 35);
  bounceError.output.mapMode = MapMode::Short;
  bounceError.failCipher = true;
  outcome = bounceError.run(kCCEncrypt);
  CHECK(outcome.status == kIOReturnIOError && outcome.invokeCallback);
  CHECK(trace.released == 2 && trace.allocations == 1 && trace.scrubs == 1 && trace.frees == 1);
  CHECK(bounceError.input.reads == 1 && bounceError.output.writes == 0);
  bounceError.checkCompletion();
}

int main()
{
  for (size_t bytes : {size_t(64), 2 * 16384 + kBlockBytes}) {
    for (bool shared : {false, true}) {
      for (CCOperation operation : {kCCEncrypt, kCCDecrypt}) testParity(bytes, shared, operation);
    }
  }
  testMappingFailures();
  testSharedRanges();
  testLifecycleFailures();
  std::printf("SoftwareAES host tests: %u descriptor requests passed\n", descriptorRuns);
}
