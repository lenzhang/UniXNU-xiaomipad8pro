/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "../PianoSession.h"

#define STATIC static
#define CONST const
#define VOID void
#define ARRAY_SIZE(a) (sizeof(a)/sizeof(*(a)))
#define CompareMem memcmp
#define CopyMem memcpy
#define ZeroMem(dst, size) memset(dst, 0, size)
#define FreePool free
#define EFI_ERROR(code) ((code)!=0)
typedef uint8_t UINT8;
typedef uint32_t UINT32;
typedef unsigned UINTN, BOOLEAN, EFI_STATUS;
typedef uint64_t EFI_LBA;
typedef char CHAR8;
typedef __WCHAR_TYPE__ CHAR16;
typedef void *EFI_HANDLE;
enum {FALSE, TRUE, ByProtocol, PARTITION_TYPE_GPT, EFI_SUCCESS=0, EFI_NOT_FOUND=14};
typedef struct {
    int Type;
    struct {struct {UINT8 PartitionTypeGUID[16];CHAR16 PartitionName[36];} Gpt;} Info;
} EFI_PARTITION_INFO_PROTOCOL;
struct media {UINT32 BlockSize,IoAlign,MediaId,LastBlock; int MediaPresent,ReadOnly;};
typedef struct block EFI_BLOCK_IO_PROTOCOL;
typedef EFI_STATUS (*transfer)(struct block*,UINT32,EFI_LBA,UINTN,VOID*);
struct block {
    struct media *Media;
    transfer ReadBlocks, WriteBlocks;
    EFI_STATUS (*FlushBlocks)(struct block*);
};
static int gEfiPartitionInfoProtocolGuid,gEfiBlockIoProtocolGuid;
static UINT8 disk[2][4096];
static unsigned writes,flushes,fail;
static struct media media={512,4096,1,15,1,0};
static EFI_PARTITION_INFO_PROTOCOL part={PARTITION_TYPE_GPT,{{BOOT_GUARD_PART_TYPE_GPT,L"macos_nvram"}}};
static EFI_STATUS transfer_slot(struct block *b, UINT32 id, EFI_LBA lba,UINTN n,void *buf,int write)
{
    assert(b->Media==&media && id==1 && n==4096 && ((uintptr_t)buf%4096)==0);
    assert(lba==0 || lba*media.BlockSize==4096);
    UINT8 *slot=disk[lba!=0];
    if (!write) memcpy(buf,slot,n);
    else {
        for (unsigned i=64;i<n;++i) assert(!((UINT8*)buf)[i]);
        memcpy(slot,buf,n); writes++;
    }
    return 0;
}
static EFI_STATUS read_blocks(struct block *b,UINT32 id,EFI_LBA lba,UINTN n,void *buf)
{return transfer_slot(b,id,lba,n,buf,0);}
static EFI_STATUS write_blocks(struct block *b,UINT32 id,EFI_LBA lba,UINTN n,void *buf)
{return transfer_slot(b,id,lba,n,buf,1);}
static EFI_STATUS flush(struct block *b) {assert(b->Media==&media);flushes++;return fail;}
static struct block block={&media,read_blocks,write_blocks,flush};
static EFI_STATUS locate(int by,int *guid,void *key,UINTN *num,EFI_HANDLE **handles)
{
    assert(by==ByProtocol && guid==&gEfiPartitionInfoProtocolGuid && !key);
    *num=1; *handles=malloc(sizeof(EFI_HANDLE)); **handles=&block; return 0;
}
static EFI_STATUS handle(EFI_HANDLE obj,int *guid,void **p)
{
    assert(obj==&block);
    *p=guid==&gEfiBlockIoProtocolGuid?(void*)&block:(void*)&part;
    return 0;
}
static struct services {
    EFI_STATUS (*LocateHandleBuffer)(int,int*,void*,UINTN*,EFI_HANDLE**);
    EFI_STATUS (*HandleProtocol)(EFI_HANDLE,int*,void**);
} bs={locate,handle},*gBS=&bs;
#include "../PianoGuardStore.h"
int main(void)
{
    struct boot_guard_io io;
    part.Info.Gpt.PartitionTypeGUID[4]^=1;
    assert(PianoGuardInit(&io)==EFI_NOT_FOUND);
    part.Info.Gpt.PartitionTypeGUID[4]^=1;
    part.Info.Gpt.PartitionName[0]='x';
    assert(PianoGuardInit(&io)==EFI_NOT_FOUND);
    part.Info.Gpt.PartitionName[0]='m';
    media.LastBlock--;
    assert(PianoGuardInit(&io)==EFI_NOT_FOUND);
    media.LastBlock++;
    assert(!PianoGuardInit(&io));
    assert(boot_guard_note_linux(&io)==1);
    media.BlockSize=4096; media.LastBlock=1;
    assert(!PianoGuardInit(&io));
    assert(boot_guard_note_linux(&io)==2 && writes==2 && flushes==2);
    disk[1][19]^=1;
    struct boot_guard_state st;
    boot_guard_load(&io,&st);
    assert(st.g.linux_os==1 && st.slot==0);
    fail=1;
    assert(boot_guard_clear(&io)!=0 && flushes==3);
    puts("EFI journal: partition, size, transfer, torn slot and flush failure ok");
}
