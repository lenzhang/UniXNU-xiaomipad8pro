# SPDX-License-Identifier: BSD-2-Clause-Patent
"""What the installer knows of this tablet (Xiaomi Pad 8 Pro, piano): the donor keeps the same facts in boards/erhai/board.toml."""
from pathlib import Path
import sys

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tooling/persist'))
import layout_pad2  # noqa: E402

DISK = '/dev/disk/internal'   # init links it to the disk with super, LUN 0
COMPATIBLE = 'xiaomi,piano'   # dts/piano.dts, and the board name every Linux DTB of this tablet carries
MODEL = dict(name='piano', product='Xiaomi Pad 8 Pro')
SLOT = 'a'
BOOT_BYTES = 100663296        # boot_a, boot_b: tooling/switch/pack-selector.py BOOT_PARTITION
ESP_GIB = 2                   # layout_pad2.ESP_BLOCKS
# The least each system can be given. Android's is layout_pad2's floor, Windows's leaves room for ARM64 Windows, and Linux's is
# layout_pad2's MIN_ROOT_BLOCKS. macOS's holds what the assembly needs at once: the 40 GiB it fills and the 24 GiB scratch filesystem
# behind it (assembly.py WORKSPACE, SCRATCH).
LEAST_GIB = dict(android=layout_pad2.USERDATA_GIB_MIN, windows=32, linux=layout_pad2.MIN_ROOT_BLOCKS // layout_pad2.GIB, shared=1, macos=64)
SHARED_GIB = 4                # Shared without Linux: two update packages of about 1 GiB (tooling/update), and room for files
ESP_LABEL = 'PIANOESP'        # tooling/persist/build-esp.py LABEL

# Entries 1-33 of LUN 0 as every unit of the model leaves the factory (tooling/persist/test_sku_storage.py STOCK): number, name,
# first and last block, type GUID. No layout moves them.
PROTECTED = (
    (1, 'switch', 6, 7, '6A4AFEF7-0D3F-453A-8A48-6373F67FFFF0'),
    (2, 'ssd', 8, 15, '2C86E742-745E-4FDD-BFD8-B6A7AC638772'),
    (3, 'dbg', 16, 23, '7B00B63B-DB10-4A44-B544-14D344F55DAC'),
    (4, 'bk01', 24, 31, '60CC1090-1FF1-4329-9FBA-7AA104F27F2B'),
    (5, 'secinfo', 32, 63, 'A2C69630-8BB1-4A8C-9D9F-38AB1D15C06C'),
    (6, 'bk03', 64, 127, '53E5B8DE-C6A6-4767-875F-6B72ECBED0B0'),
    (7, 'bk04', 128, 255, '30AEBF41-C0DB-4F61-B467-C454EFBE20C4'),
    (8, 'keystore', 256, 383, 'DE7D4029-0F5B-41C8-AE7E-F6C023A02B33'),
    (9, 'frp', 384, 511, '91B72D4D-71E0-4CBF-9B8E-236381CFF17A'),
    (10, 'countrycode_a', 512, 767, 'AE74A94E-A7D5-4A73-87C7-2A624E5C2733'),
    (11, 'countrycode_b', 768, 1023, 'A2B8E08C-9071-459E-8CE1-12D875CA2F20'),
    (12, 'misc', 1024, 2047, '82ACC91F-357C-4A68-9C8F-689E1B1A23A1'),
    (13, 'bk05', 2048, 4095, '148A567D-D92F-4E05-B2D0-D425171C07DB'),
    (14, 'logfs', 4096, 6143, 'BC0330EB-3410-4951-A617-03898DBE3372'),
    (15, 'ffu', 6144, 8191, '7C7E2B25-D52C-4829-BA6E-76408DF1B3CF'),
    (16, 'vm-persist', 8192, 17919, '15F54A44-CB65-4CC5-92DE-38B13485BFDF'),
    (17, 'vm-bootsys_a', 17920, 23039, '7B034C58-8AFC-4974-9444-B03FBEE85236'),
    (18, 'vm-bootsys_b', 23040, 28159, '77036CD4-03D5-42BB-8ED1-37E5A88BAA34'),
    (19, 'mbnconfig', 28160, 36351, 'D96AA8FC-3B97-D9E6-1447-95A39CA79EC3'),
    (20, 'metadata', 36352, 52735, '988A98C9-2910-4123-AAEC-1CF6B1BC28F9'),
    (21, 'devinfo', 52736, 52737, '65ADDCF4-0C5C-4D9A-AC2D-D90B5CBFCD03'),
    (22, 'vbmeta_system_a', 52738, 52769, '1344859D-3A6A-4C14-A316-9E696B3A5400'),
    (23, 'vbmeta_system_b', 52770, 52801, 'FE3AB853-5B66-4D4A-BF85-8D90AF1C2C4A'),
    (24, 'bk07', 52802, 54015, '18E5CA2F-A642-48B8-82D3-96E444258252'),
    (25, 'charger', 54016, 54271, 'DEFDB200-D1CB-ACF2-2CE0-A112423B87D3'),
    (26, 'blackbox', 54272, 96255, '048E9437-3C11-4ED5-A9C1-2C3F42E1383A'),
    (27, 'oops', 96256, 100351, 'C549751F-0A51-4334-A85E-7D3F4FDB3127'),
    (28, 'rawdump', 100352, 177151, '66C9B323-F7FC-48B6-BF96-6F32E335A428'),
    (29, 'opconfig', 177152, 182271, '6690B4CE-70E9-4817-B9F1-25D64D888357'),
    (30, 'mem', 182272, 183295, '421884ED-C87B-4E42-8A93-DBA45EFF4F5C'),
    (31, 'mtdblk', 183296, 191487, '765D015E-F055-4F21-A741-74914A7A924D'),
    (32, 'rescue', 191488, 224255, '5594C694-C871-4B5F-90B1-690A6F68E0F7'),
    (33, 'super', 224256, 3632127, '89A12DE1-5E41-4CB3-8B4C-B1441EB5DA38'),
)
# The type of a protected partition that tablets have two of: bk07's was read as the one above on the unit the table comes from, and is
# this one on the first tablet the installer ran on. Its place and size are the same.
ALSO = {'bk07': '18E5CA2F-A642-488B-82D3-96E444258252'}
