# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The slot files keep their clusters once both have their final size.

Windows keeps the ESP mounted, with its allocation table cached, across
hibernation and Fast Startup, and the resume boot flushes the variables again.
A delete, a create or a change of size there would move clusters behind the
back of the resumed system. This runs the driver's own file functions against
a small file system that counts those operations.
"""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

DRIVER = (Path(__file__).resolve().parents[1]
          / "Silicon/Apple/AppleSiliconPkg/Drivers/AppleEspNvramDxe/AppleEspNvramDxe.c")

FAKE = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t UINT8; typedef uint32_t UINT32; typedef uint64_t UINT64;
typedef size_t UINTN; typedef uint16_t CHAR16; typedef unsigned char BOOLEAN;
typedef void VOID; typedef UINTN EFI_STATUS;
#define STATIC static
#define CONST const
#define IN
#define OUT
#define TRUE 1
#define FALSE 0
#define EFI_SUCCESS 0
#define ERR(n) ((((UINTN)1) << 63) | (n))
#define EFI_ERROR(s) (((s) >> 63) != 0)
#define EFI_NOT_FOUND ERR(14)
#define EFI_DEVICE_ERROR ERR(7)
#define EFI_OUT_OF_RESOURCES ERR(9)
#define EFI_BUFFER_TOO_SMALL ERR(5)
#define EFI_FILE_MODE_READ 1ULL
#define EFI_FILE_MODE_WRITE 2ULL
#define EFI_FILE_MODE_CREATE (1ULL << 63)
#define EFI_FILE_DIRECTORY 0x10
#define APPLE_ESP_NVRAM_DIR_PATH L"dir"
#define DEBUG(x)
typedef struct { UINT64 FileSize; } EFI_FILE_INFO;
static int gEfiFileInfoGuid;
typedef struct F EFI_FILE_PROTOCOL;
struct F {
  EFI_STATUS (*Open)(EFI_FILE_PROTOCOL *, EFI_FILE_PROTOCOL **, CHAR16 *, UINT64, UINT64);
  EFI_STATUS (*Close)(EFI_FILE_PROTOCOL *);
  EFI_STATUS (*Delete)(EFI_FILE_PROTOCOL *);
  EFI_STATUS (*Write)(EFI_FILE_PROTOCOL *, UINTN *, VOID *);
  EFI_STATUS (*GetInfo)(EFI_FILE_PROTOCOL *, int *, UINTN *, VOID *);
  EFI_STATUS (*Flush)(EFI_FILE_PROTOCOL *);
  int Id; UINTN Pos;
};
static struct { int Exists; UINTN Size; UINT8 Data[4096]; } Disk[2];
static int Creates, Deletes, Grows, Handles, FailWriteAt = -1;
static void *AllocateZeroPool (UINTN n) { return calloc (1, n); }
static void FreePool (void *p) { free (p); }
static EFI_FILE_PROTOCOL *New (int Id);
static EFI_STATUS FOpen (EFI_FILE_PROTOCOL *R, EFI_FILE_PROTOCOL **Out, CHAR16 *Path, UINT64 Mode, UINT64 Attr) {
  (void)R;
  if (Attr & EFI_FILE_DIRECTORY) { *Out = New (-1); return EFI_SUCCESS; }
  int Id = Path[0] - L'0';
  if (!Disk[Id].Exists) {
    if (!(Mode & EFI_FILE_MODE_CREATE)) return EFI_NOT_FOUND;
    Disk[Id].Exists = 1; Disk[Id].Size = 0; Creates++;
  }
  *Out = New (Id); return EFI_SUCCESS;
}
static EFI_STATUS FClose (EFI_FILE_PROTOCOL *F) { Handles--; free (F); return EFI_SUCCESS; }
static EFI_STATUS FDelete (EFI_FILE_PROTOCOL *F) { Disk[F->Id].Exists = 0; Deletes++; return FClose (F); }
static EFI_STATUS FWrite (EFI_FILE_PROTOCOL *F, UINTN *Len, VOID *Buf) {
  if (*Len > 1000) *Len = 1000;                 /* short writes are allowed */
  if (FailWriteAt >= 0 && F->Pos >= (UINTN)FailWriteAt) return EFI_DEVICE_ERROR;
  memcpy (Disk[F->Id].Data + F->Pos, Buf, *Len);
  F->Pos += *Len;
  if (F->Pos > Disk[F->Id].Size) { Disk[F->Id].Size = F->Pos; Grows++; }
  return EFI_SUCCESS;
}
static EFI_STATUS FInfo (EFI_FILE_PROTOCOL *F, int *G, UINTN *Len, VOID *Info) {
  (void)G; (void)Len; ((EFI_FILE_INFO *)Info)->FileSize = Disk[F->Id].Size; return EFI_SUCCESS;
}
static EFI_STATUS FFlush (EFI_FILE_PROTOCOL *F) { (void)F; return EFI_SUCCESS; }
static EFI_FILE_PROTOCOL *New (int Id) {
  EFI_FILE_PROTOCOL *F = calloc (1, sizeof (*F));
  F->Open = FOpen; F->Close = FClose; F->Delete = FDelete; F->Write = FWrite;
  F->GetInfo = FInfo; F->Flush = FFlush; F->Id = Id; Handles++; return F;
}
"""

MAIN = r"""
#define FULL 4096u
int main (void) {
  static UINT8 New1[FULL], New2[FULL];
  EFI_FILE_PROTOCOL *Root = New (-1);
  memset (New1, 0x11, sizeof (New1)); memset (New2, 0x22, sizeof (New2));

  /* files of the old, variable size, as an earlier firmware left them */
  Disk[0].Exists = 1; Disk[0].Size = 1879; memset (Disk[0].Data, 0xaa, 1879);
  Disk[1].Exists = 1; Disk[1].Size = 1955; memset (Disk[1].Data, 0xbb, 1955);
  assert (!EspFileHasSize (Root, L"0", FULL));

  /* the first flush settles both slots, whichever one it targets */
  assert (WriteEspFileAtomicSlot (Root, L"0", New1, FULL) == EFI_SUCCESS);
  assert (!memcmp (Disk[1].Data, "\xbb\xbb", 2));      /* the other slot was valid until here */
  SettleOtherSlotSize (Root, L"1", New1, FULL);
  assert (Disk[0].Size == FULL && Disk[1].Size == FULL);
  assert (!memcmp (Disk[0].Data, New1, FULL) && !memcmp (Disk[1].Data, New1, FULL));
  assert (Creates == 2 && Deletes == 2);

  /* every later flush only rewrites data */
  Creates = Deletes = Grows = 0;
  for (int i = 0; i < 6; i++) {
    UINT8 *Data = (i & 1) ? New1 : New2;
    CHAR16 *Target = (i & 1) ? L"0" : L"1", *Other = (i & 1) ? L"1" : L"0";
    assert (WriteEspFileAtomicSlot (Root, Target, Data, FULL) == EFI_SUCCESS);
    SettleOtherSlotSize (Root, Other, Data, FULL);
    assert (!memcmp (Disk[(i & 1) ? 0 : 1].Data, Data, FULL));
  }
  assert (Creates == 0 && Deletes == 0 && Grows == 0);

  /* a failed rewrite is reported and leaves the other slot alone */
  UINT8 Before[FULL]; memcpy (Before, Disk[0].Data, FULL);
  FailWriteAt = 2000;
  assert (WriteEspFileAtomicSlot (Root, L"1", New2, FULL) == EFI_DEVICE_ERROR);
  FailWriteAt = -1;
  assert (!memcmp (Before, Disk[0].Data, FULL));

  /* first use: neither file exists */
  Disk[0].Exists = Disk[1].Exists = 0;
  assert (WriteEspFileAtomicSlot (Root, L"0", New1, FULL) == EFI_SUCCESS);
  SettleOtherSlotSize (Root, L"1", New1, FULL);
  assert (Creates == 2 && Deletes == 0 && Disk[1].Size == FULL);

  Root->Close (Root);
  assert (Handles == 0);
  return 0;
}
"""


def function(source, name):
    match = re.search(r"^STATIC\n[A-Z_]+\n" + name + r" \(\n.*?^\}\n", source, re.M | re.S)
    assert match, name
    return match.group(0)


class EspSlotInPlace(unittest.TestCase):
    def test_settled_slots_are_only_rewritten(self):
        source = DRIVER.read_text()
        names = ("GetEspFileSize", "EspFileHasSize", "WriteEspFileAtomicSlot", "SettleOtherSlotSize")
        with tempfile.TemporaryDirectory() as tmp:
            src, exe = Path(tmp, "slot.c"), Path(tmp, "slot")
            src.write_text(FAKE + "\n".join(function(source, n) for n in names) + MAIN)
            subprocess.run(["clang", "-std=gnu11", "-fshort-wchar", "-Wall", "-Wextra", "-Werror",
                            "-Wno-incompatible-pointer-types-discards-qualifiers",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            str(src), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_unchanged_data_still_settles_both_files(self):
        # Otherwise the first flush after an update could wait for the boot
        # that resumes Windows.
        source = DRIVER.read_text()
        for unchanged, first, second in (
            ("PayloadCrc == mAuthVarsLastPayloadCrc", "AUTHVARS_SLOT_A_PATH", "AUTHVARS_SLOT_B_PATH"),
            ("PayloadCrc == mLastFlushedPayloadCrc", "NVRAM_SLOT_A_PATH", "NVRAM_SLOT_B_PATH"),
        ):
            condition = source.split(unchanged, 1)[1].split("{", 1)[0]
            self.assertRegex(condition, r"EspFileHasSize \(Root, APPLE_ESP_" + first)
            self.assertRegex(condition, r"EspFileHasSize \(Root, APPLE_ESP_" + second)


if __name__ == "__main__":
    unittest.main()
