// SPDX-License-Identifier: BSD-2-Clause-Patent
// Only the fields touched by the Piano boot picture and its existing Mu fixture.
// No firmware ABI, device I/O or platform libraries are linked.
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#define STATIC static
#define CONST const
#define EFIAPI
#define STATIC_ASSERT _Static_assert
#define OFFSET_OF offsetof
#define MAX_UINT64 UINT64_MAX
#define EFI_ERROR(s) ((s) != EFI_SUCCESS)
#define EFI_TIMER_PERIOD_SECONDS(n) ((n) * 10000000ULL)
#define CopyMem memcpy
enum { DEBUG_INFO, DEBUG_ERROR };
static inline void log_debug(int level, const char *message, ...)
{
    (void)level;
    (void)message;
}
#define DEBUG(args) ((void)0)
typedef void VOID, *EFI_HANDLE, *EFI_EVENT, *EFI_EVENT_NOTIFY;
typedef uint8_t UINT8;
typedef uint16_t UINT16, CHAR16;
typedef char CHAR8;
typedef uint32_t UINT32;
typedef uint64_t UINT64, EFI_PHYSICAL_ADDRESS;
typedef size_t UINTN;
typedef ptrdiff_t INTN;
typedef int BOOLEAN, EFI_STATUS, EFI_TPL, EFI_TIMER_DELAY, EFI_LOCATE_SEARCH_TYPE;
enum { FALSE, TRUE };
enum { EFI_SUCCESS, EFI_NOT_FOUND, EFI_UNSUPPORTED, EFI_DEVICE_ERROR, EFI_BAD_BUFFER_SIZE,
       EFI_BUFFER_TOO_SMALL, EFI_NOT_READY, EFI_OUT_OF_RESOURCES, EFI_COMPROMISED_DATA };
enum { ByProtocol, EVT_TIMER, TimerRelative, TPL_APPLICATION, EFI_FILE_MODE_READ, EFI_FILE_DIRECTORY,
       PixelBlueGreenRedReserved8BitPerColor, PARTITION_TYPE_GPT, HARDWARE_DEVICE_PATH, HW_VENDOR_DP,
       MEDIA_DEVICE_PATH, MEDIA_HARDDRIVE_DP, END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE,
       SIGNATURE_TYPE_GUID, MBR_TYPE_EFI_PARTITION_TABLE_HEADER, EfiConventionalMemory, AllocateAddress, EfiLoaderCode };
typedef struct { UINT32 a; UINT16 b, c; UINT8 d[8]; } EFI_GUID;
#define EFI_BLOCK_IO_PROTOCOL_GUID {.a = 1}
#define EFI_PARTITION_INFO_PROTOCOL_GUID {.a = 2}
#define EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID {.a = 3}
#define EFI_FILE_INFO_ID {.a = 4}
#define EFI_PART_TYPE_EFI_SYSTEM_PART_GUID {.a = 5}
typedef struct { UINT8 Type, SubType, Length[2]; } EFI_DEVICE_PATH_PROTOCOL;
#define END_DEVICE_PATH_LENGTH sizeof(EFI_DEVICE_PATH_PROTOCOL)
typedef struct { EFI_DEVICE_PATH_PROTOCOL Header; EFI_GUID Guid; } VENDOR_DEVICE_PATH;
typedef struct {
    EFI_DEVICE_PATH_PROTOCOL Header;
    UINT32 PartitionNumber, MBRType, SignatureType;
} HARDDRIVE_DEVICE_PATH;
typedef struct {
    UINT32 Type;
    struct { struct { EFI_GUID PartitionTypeGUID; CHAR16 PartitionName[36]; } Gpt; } Info;
} EFI_PARTITION_INFO_PROTOCOL;
typedef struct { UINT32 HorizontalResolution, VerticalResolution, PixelFormat, PixelsPerScanLine; }
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;
typedef struct {
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info;
    UINTN SizeOfInfo, FrameBufferBase, FrameBufferSize;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;
typedef struct { EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *Mode; } EFI_GRAPHICS_OUTPUT_PROTOCOL;
typedef struct { UINT64 FileSize, Attribute; } EFI_FILE_INFO;
typedef struct file EFI_FILE_PROTOCOL;
struct file {
    EFI_STATUS (*Open)(struct file *, struct file **, CHAR16 *, UINT64, UINT64);
    EFI_STATUS (*Read)(struct file *, UINTN *, VOID *);
    EFI_STATUS (*GetInfo)(struct file *, EFI_GUID *, UINTN *, VOID *);
    EFI_STATUS (*Close)(struct file *);
};
typedef struct fs EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;
struct fs { EFI_STATUS (*OpenVolume)(struct fs *, struct file **); };
typedef struct {
    EFI_STATUS (*LocateHandleBuffer)(EFI_LOCATE_SEARCH_TYPE, EFI_GUID *, VOID *, UINTN *, EFI_HANDLE **);
    EFI_STATUS (*LocateDevicePath)(EFI_GUID *, EFI_DEVICE_PATH_PROTOCOL **, EFI_HANDLE *);
    EFI_STATUS (*HandleProtocol)(EFI_HANDLE, EFI_GUID *, VOID **);
    EFI_STATUS (*ConnectController)(EFI_HANDLE, EFI_HANDLE *, EFI_DEVICE_PATH_PROTOCOL *, BOOLEAN);
    EFI_STATUS (*CreateEvent)(UINT32, EFI_TPL, EFI_EVENT_NOTIFY, VOID *, EFI_EVENT *);
    EFI_STATUS (*SetTimer)(EFI_EVENT, EFI_TIMER_DELAY, UINT64);
    EFI_STATUS (*CheckEvent)(EFI_EVENT);
    EFI_STATUS (*CloseEvent)(EFI_EVENT);
    EFI_STATUS (*LocateProtocol)(EFI_GUID *, VOID *, VOID **);
    EFI_STATUS (*AllocatePages)(int, int, UINTN, UINT64 *);
} EFI_BOOT_SERVICES;
extern EFI_BOOT_SERVICES *gBS;
extern EFI_GUID gEfiBlockIoProtocolGuid, gEfiPartitionInfoProtocolGuid, gEfiSimpleFileSystemProtocolGuid;
extern EFI_GUID gEfiFileInfoGuid, gEfiPartTypeSystemPartGuid;
VOID *AllocatePool(UINTN);
VOID FreePool(VOID *);
VOID *ZeroMem(VOID *, UINTN);
INTN CompareMem(CONST VOID *, CONST VOID *, UINTN);
BOOLEAN CompareGuid(CONST EFI_GUID *, CONST EFI_GUID *);
UINTN Print(CONST CHAR16 *, ...);
VOID *WriteBackInvalidateDataCacheRange(VOID *, UINTN);
UINTN DevicePathNodeLength(CONST VOID *);
EFI_DEVICE_PATH_PROTOCOL *NextDevicePathNode(CONST VOID *);
UINT8 DevicePathType(CONST VOID *);
UINT8 DevicePathSubType(CONST VOID *);
BOOLEAN IsDevicePathEnd(CONST VOID *);
EFI_DEVICE_PATH_PROTOCOL *DevicePathFromHandle(EFI_HANDLE);
