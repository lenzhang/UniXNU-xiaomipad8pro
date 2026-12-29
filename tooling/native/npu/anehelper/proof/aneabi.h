// SPDX-License-Identifier: BSD-2-Clause-Patent
// Our own notes of the byte layouts the neural-engine clients use on the two IOKit paths, as far as they have been
// measured (in-process traces of our own test programs on a Mac) or read. Offsets only; every use is bounds-checked
// by the caller. "measured" rows were seen on the wire; "read" rows come from binary reading and await a live check.
#ifndef PIANO_ANEABI_H
#define PIANO_ANEABI_H

enum { kAnePathRegular = 0, kAnePathDirect = 1 };

// Statuses returned to the caller.
enum { kAneOK = 0, kAneUnsupported = 0xe00002c7u, kAneBadArgument = 0xe00002c2u, kAneNoMemory = 0xe00002bdu, kAneInternal = 0xe00002c9u };

// Regular path (the daemon).
enum { kAneRegOpen = 0, kAneRegClose = 1, kAneRegCreate = 2, kAneRegPopulate = 3, kAneRegPrepare = 4, kAneRegUnprepare = 5, kAneRegDestroy = 6,
       kAneRegStatus = 7 };
// Create: a 0x20-byte directory of two caller ranges (read).
enum { kAneDirArgsAddr = 0x00, kAneDirArgsLen = 0x08, kAneDirOutAddr = 0x10, kAneDirOutLen = 0x18, kAneDirBytes = 0x20,
       kAneCreateArgsBytes = 0xd88, kAneCreateOutBytes = 0xe8,
       kAneCreateOutHandle = 0x00, kAneCreateOutInputs = 0x48, kAneCreateOutOutputs = 0x90, kAneCreateOutProcedures = 0x94,
       kAneCreateOutBuffer = 0xd8, kAneCreateOutBufferBytes = 0xe0 };
// Create arguments (0xd88 bytes; read: the client library copies the daemon's strings into fixed 0x400-byte fields):
// the program's cache identifier ("<H1>_<H2>") at 0x184, an identifier for a prebuilt cache at 0x584 (usually empty),
// the model file path at 0x984. The helper searches the whole block for the identifier's shape, so these offsets are
// documentation and the simulator's layout, not something the helper depends on.
enum { kAneCreateArgsCacheId = 0x184, kAneCreateArgsPrebuiltCacheId = 0x584, kAneCreateArgsModelPath = 0x984, kAneCreateArgsText = 0x400 };
// Populate (selector 3, the same directory): the client has put a zeroed buffer of
// (inputs + outputs) * 0x294 + procedures * 0xb40 bytes at CreateOut +0xd8 / +0xe0 and expects it filled; it then
// derives its own pointers into it (read in the 27.3 client library: the wrapper after selector 2 and its pointer
// setup; checked by our own disassembly, see REA-create-output-layout-1222.md and the helper ledger).
//   per side (inputs first, then outputs), for n tensors, struct of arrays in this order:
//     u32 byte size [n]; 16 bytes [n]; 16 bytes [n]; u32 [n]; u32 [n]; name char[0x200] [n]; descriptor 0x68 bytes [n]
//   then per procedure 0xb40 bytes: name char[0x200]; u32 id at 0x200; u32 input symbol indices at 0x204 with their
//   count at 0x600; u32 output symbol indices at 0x604 with their count at 0xa00.
enum { kAneTensorBytes = 0x294, kAneTensorNames = 0x2c, kAneTensorDescs = 0x22c, kAneNameBytes = 0x200, kAneDescBytes = 0x68,
       kAneProcBytes = 0xb40, kAneProcId = 0x200, kAneProcInputs = 0x204, kAneProcInputCount = 0x600, kAneProcOutputs = 0x604,
       kAneProcOutputCount = 0xa00 };
// Prepare / unprepare: 0x38 bytes in (and out for prepare); the program handle at 0, prepare's reply names an
// intermediate buffer handle at 0x18 (0 was seen on a Mac for a small program). Status: 0x80 bytes out, the client
// reads a u32 at 0x10 (read).
enum { kAnePrepareBytes = 0x38, kAnePrepareHandle = 0x00, kAnePrepareReplyBuffer = 0x18, kAneStatusBytes = 0x80 };
// Open reply, regular path: byte 0x1c must be 1 or the client library refuses create / prepare / status before any
// call (read: the reply byte is kept and compared with 1 at the head of each wrapper).
enum { kAneOpenReplyRegularState = 0x1c };

// Direct path (the application): open, close, request (measured).
enum { kAneDirOpen = 0, kAneDirClose = 1, kAneDirRequest = 2 };
enum { kAneOpenBytes = 0x88, kAneOpenHandle = 0x00 };
enum { kAneReqBytes = 0xc50, kAneReqHandle = 0x00, kAneReqTransaction = 0x08, kAneReqInputCount = 0x20, kAneReqSurfaceIds = 0x24,
       kAneReqSymbolIndices = 0x420, kAneReqOutputCount = 0x81c, kAneReqMaxSurfaces = 255,
       kAneReqReplyBytes = 0x40, kAneReqReplyTransaction = 0x00, kAneReqReplyHandle = 0x08,
       // The client library's completion handling (27.3 cache, ANE::ANERequestReceiver::syncFrameDone 0x1b2586bcc and
       // FrameDone 0x1b2587554): the request succeeded only when the state word is kAneReqStateDone, anything else
       // becomes kIOReturnAborted ("request aborted"). The 27.2.1 library compares the same word with 1, which is
       // what a Mac driver of that version was seen to send: the value belongs to the OS version, not to us.
       kAneReqReplyFlags = 0x18, kAneReqReplyEvent = 0x20, kAneReqReplyState = 0x28, kAneReqStateDone = 4,
       // The other way a request is answered (scalar input 0 = do not wait): the call returns at once and the result
       // comes as a completion message of kAneAsyncArgs words to the function and refcon the application's open named.
       kAneOpenCallback = 0x08, kAneOpenRefcon = 0x10, kAneAsyncArgs = 13,
       kAneAsyncEvent = 0, kAneAsyncTransactionLow = 1, kAneAsyncTransactionHigh = 2, kAneAsyncHandleHigh = 3, kAneAsyncHandleLow = 4,
       kAneAsyncState = 7, kAneAsyncFlags = 8 };

#endif
