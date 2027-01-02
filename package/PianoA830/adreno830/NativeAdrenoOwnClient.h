/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_OWN_CLIENT_H
#define NATIVE_ADRENO_OWN_CLIENT_H
#include "NativeAdrenoABI.h"
#include <IOKit/IOTypes.h>

/* A connection to the GPU that the driver opens itself, for work it does on behalf of WindowServer (A830Mirror.h). It is a client like a
 * program's, with a place of its own, and submits, waits, sleeps and survives a reset as one. Two things differ: its jobs are the render
 * server's, so they go to the desktop's ring behind those in line, and it imports memory by its descriptor. */
class IOService;
class IOMemoryDescriptor;
struct NativeAdrenoOwnClient;
extern "C" {
/* owner: whose surfaces it names, and who pays for them. */
IOReturn native_adreno_own_open(IOService *provider,task_t owner,NativeAdrenoOwnClient **out);
/* One method of NativeAdrenoABI.h, as a program's call. */
IOReturn native_adreno_own_call(NativeAdrenoOwnClient *,uint32_t method,const void *input,size_t input_size,void *output,size_t output_size);
/* All of memory, whatever the request's address is. Mapped for reading only it takes nothing from the display's lease of the same memory
 * (NativeAdrenoVm::beginDisplayLease). */
IOReturn native_adreno_own_import(NativeAdrenoOwnClient *,IOMemoryDescriptor *,const NativeAdrenoAbiBoImport *,NativeAdrenoAbiBoAllocReply *);
/* Calls in progress return, later ones are refused. */
void native_adreno_own_close(NativeAdrenoOwnClient *);
/* After the close and the last call. */
void native_adreno_own_release(NativeAdrenoOwnClient *);
}
#endif
