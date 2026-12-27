// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic subset of the pianoPkg descriptor interfaces. Feed stage.py the
// old Kernel row, a protected PIL, a partially mapped ramoops and the DXE
// heap whose lower edge is inside the image and whose middle covers hwfence.
STATIC EFI_MEMORY_REGION_DESCRIPTOR gMemoryDescriptor[] = {
  {"PIL_Reserved", 0x89e00000, 0x19700000, AddMem, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},
  {"Display_Demura", 0xa3500000, 0x200000, AddMem, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},
  {"CPU_Vectors", 0xa7600000, 0x1000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, WRITE_BACK_XN},
  {"Info_Blk", 0xa7601000, 0x1000, AddMem, SYS_MEM, SYS_MEM_CAP, RtData, WRITE_BACK_XN},
  {"Kernel", 0xa8000000, 0x10000000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN},
  {"DXE_Heap", 0xbd930000, 0x1a5d0000, AddMem, SYS_MEM, SYS_MEM_CAP, EfiConventionalMemory, WRITE_BACK_XN},
  {"Display_Reserved", 0xfc800000, 0x2b00000, AddMem, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},
};
VOID GetMemoryMap(EFI_MEMORY_REGION_DESCRIPTOR **out, UINT8 *count)
{
    *out = gMemoryDescriptor;
    *count = ARRAY_SIZE(gMemoryDescriptor);
}
