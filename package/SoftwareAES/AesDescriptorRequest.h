// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "AesRequest.h"
#ifndef SOFTWARE_AES_HOST_TEST
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <corecrypto/cc.h>
#include <kern/task.h>
#endif

namespace softwareaes {

inline IOReturn validateDescriptorRanges(IOMemoryDescriptor *input, IOMemoryDescriptor *output,
                                        uint64_t bytes, uint64_t inputOffset, uint64_t outputOffset)
{
  if (!fits(input->getLength(), inputOffset, bytes) || !fits(output->getLength(), outputOffset, bytes) ||
      (input == output && !disjointOrInPlace(inputOffset, outputOffset, bytes))) return kIOReturnBadArgument;
  return kIOReturnSuccess;
}

inline unsigned char *mappedBytes(IOMemoryMap *map, uint64_t bytes)
{
  if (!map || map->getLength() < bytes) return nullptr;
  const auto address = map->getVirtualAddress();
  return address ? reinterpret_cast<unsigned char *>(address) : nullptr;
}

template <class Cipher>
IOReturn transformPreparedDescriptors(IOMemoryDescriptor *input, IOMemoryDescriptor *output,
                                      uint64_t bytes, uint64_t inputOffset, uint64_t outputOffset,
                                      unsigned char *chaining, Cipher cipher)
{
  const bool inPlace = input == output && inputOffset == outputOffset;
  // Same-descriptor disjoint ranges still use the bounce. The cipher's block count is unsigned.
  if ((inPlace || input != output) && bytes / kBlockBytes <= UINT32_MAX) {
    const IOOptionBits inputOptions = inPlace ? kIOMapAnywhere : kIOMapAnywhere | kIOMapReadOnly;
    IOMemoryMap *inputMap = input->createMappingInTask(kernel_task, 0, inputOptions, inputOffset, bytes);
    unsigned char *inputData = mappedBytes(inputMap, bytes);
    IOMemoryMap *outputMap = !inPlace && inputData
        ? output->createMappingInTask(kernel_task, 0, kIOMapAnywhere, outputOffset, bytes) : nullptr;
    unsigned char *outputData = inPlace ? inputData : mappedBytes(outputMap, bytes);
    const bool mapped = inputData && outputData;
    IOReturn result = kIOReturnSuccess;
    if (mapped && cipher(inputData, outputData, size_t(bytes), chaining)) result = kIOReturnIOError;
    OSSafeReleaseNULL(outputMap);
    OSSafeReleaseNULL(inputMap);
    if (mapped) return result;
  }

  unsigned char *buffer = static_cast<unsigned char *>(IOMalloc(kBufferBytes));
  if (!buffer) return kIOReturnNoMemory;
  const bool transformed = transform(bytes, buffer, chaining,
      [&](uint64_t offset, unsigned char *data, size_t count) { return input->readBytes(inputOffset + offset, data, count); },
      [&](uint64_t offset, const unsigned char *data, size_t count) { return output->writeBytes(outputOffset + offset, data, count); },
      [&](unsigned char *data, size_t count, unsigned char *chain) { return cipher(data, data, count, chain); });
  cc_clear(kBufferBytes, buffer);
  IOFree(buffer, kBufferBytes);
  return transformed ? kIOReturnSuccess : kIOReturnIOError;
}

struct DescriptorResult {
  IOReturn status;
  bool invokeCallback;
};

template <class Cipher>
DescriptorResult transformDescriptors(IOMemoryDescriptor *input, IOMemoryDescriptor *output,
                                      uint64_t bytes, uint64_t inputOffset, uint64_t outputOffset,
                                      const IOAESIV &iv, const IOAESKeyData &key,
                                      unsigned char *chaining, Cipher cipher)
{
  IOReturn result = input->prepare();
  if (result) return {result, false};
  if (output != input) result = output->prepare();
  if (result) {
    input->complete();
    return {result, false};
  }

  IOAESKeyData working = key;
  memcpy(chaining, iv.bytes, kBlockBytes);
  result = transformPreparedDescriptors(input, output, bytes, inputOffset, outputOffset, chaining,
      [&](const unsigned char *in, unsigned char *out, size_t count, unsigned char *chain) {
        return cipher(in, out, count, chain, working);
      });
  cc_clear(sizeof(working), &working);
  const IOReturn outputResult = output != input ? output->complete() : kIOReturnSuccess;
  const IOReturn inputResult = input->complete();
  if (result) return {result, result != kIOReturnNoMemory};
  return {outputResult ? outputResult : inputResult, true};
}

}  // namespace softwareaes
