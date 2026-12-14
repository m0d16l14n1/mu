/** @file
  Dynamic ACPI SSDT publisher for T8142 (J813/J815) external DisplayPort
  controller (\_SB.DPE0, ACPI\AURA8181 -> AppleDisplayExt.sys) and
  DisplayPort/HDMI Audio engines (admac-dispext0/1 + dart-dispext0/1-isoc +
  ced-ssw -> \_SB.DPAU, ACPI\AURA8183 -> AppleDpAudio.sys).

  Detects active dcpext0/dcpext1 ports directly from the live ADT. DPE0 has
  an empty _CRS (AppleDisplayExt maps dcpext0/1 directly with no resource
  conflict against GPU0), while DPAU carries the disjoint audio MMIO windows,
  ADMAC interrupts, and a reserved handoff page with live ADT ced/ssw tunables.

  Copyright (c) 2026 Aurora Silicon
  SPDX-License-Identifier: BSD-2-Clause-Patent OR MIT
**/

#include <Library/AmlLib/AmlLib.h>
#include <Library/AppleDTLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include "AuraDcpExtAcpiPublisher.h"

typedef struct _DPE_MMIO_WIN {
  UINT64  Base;
  UINT64  Size;
} DPE_MMIO_WIN;

STATIC CONST EFI_GUID  mDsdPropsGuid = {
  0xDAFFD814, 0x6EBA, 0x4D8C, { 0x8A, 0x91, 0xBC, 0x9B, 0xBF, 0x4A, 0xA3, 0x01 }
};

/* Port 0 DP/HDMI Audio (admac-dispext0 + isoc dart + ced/ssw + pmgr_adma). */
STATIC CONST DPE_MMIO_WIN  mT8142DpAudio0Wins[] = {
  { 0x0000000506140000ULL, 0x00024000ULL }, /* admac-dispext0 */
  { 0x0000000506180000ULL, 0x00020000ULL }, /* dart-dispext0-isoc (SID 30) */
  { 0x00000005062F4000ULL, 0x00004000ULL }, /* ced0 */
  { 0x00000005061A0000ULL, 0x00004000ULL }, /* ssw0 */
  { 0x0000000380700420ULL, 0x00000004ULL }, /* pmgr dispext0_adma */
};

/* Port 1 DP/HDMI Audio (admac-dispext1 + isoc dart + ced/ssw + pmgr_adma). */
STATIC CONST DPE_MMIO_WIN  mT8142DpAudio1Wins[] = {
  { 0x00000003AA140000ULL, 0x00024000ULL }, /* admac-dispext1 */
  { 0x00000003AA180000ULL, 0x00020000ULL }, /* dart-dispext1-isoc (SID 30) */
  { 0x00000003AA2F4000ULL, 0x00004000ULL }, /* ced1 */
  { 0x00000003AA1A0000ULL, 0x00004000ULL }, /* ssw1 */
  { 0x00000003807003B0ULL, 0x00000004ULL }, /* pmgr dispext1_adma */
};

STATIC
EFI_STATUS
AddDpeMmioRes (
  IN AML_OBJECT_NODE_HANDLE  Crs,
  IN UINT64                  Base,
  IN UINT64                  Length,
  IN BOOLEAN                 Cacheable
  )
{
  return AmlCodeGenRdQWordMemory (
           TRUE,
           TRUE,
           TRUE,
           TRUE,
           Cacheable ? AmlMemoryCacheable : AmlMemoryNonCacheable,
           TRUE,
           0,
           Base,
           Base + Length - 1ULL,
           0,
           Length,
           0,
           NULL,
           AmlAddressRangeMemory,
           TRUE,
           Crs,
           NULL
           );
}

STATIC
EFI_STATUS
AddDpeIrqRes (
  IN AML_OBJECT_NODE_HANDLE  Crs,
  IN UINT32                  Gsiv
  )
{
  return AmlCodeGenRdInterrupt (
           TRUE,
           FALSE,
           FALSE,
           FALSE,
           &Gsiv,
           1,
           Crs,
           NULL
           );
}

STATIC
UINT64
BuildDpAudioHandoff (
  IN UINT32  PortMask
  )
{
  EFI_PHYSICAL_ADDRESS      Phys = 0;
  EFI_STATUS                Status;
  UINT8                     *Buf;
  AURA_DPAU_HANDOFF_HEADER  *Hdr;
  AURA_DPAU_SECTION         *Secs;
  UINT32                    Cursor;
  UINT32                    SecIdx = 0;
  UINT32                    p;

  Status = gBS->AllocatePages (
                  AllocateAnyPages,
                  EfiReservedMemoryType,
                  EFI_SIZE_TO_PAGES (AURA_DPAU_HANDOFF_SIZE),
                  &Phys
                  );
  if (EFI_ERROR (Status)) {
    return 0;
  }

  Buf = (UINT8 *)(UINTN)Phys;
  ZeroMem (Buf, AURA_DPAU_HANDOFF_SIZE);
  Hdr    = (AURA_DPAU_HANDOFF_HEADER *)Buf;
  Secs   = (AURA_DPAU_SECTION *)(Buf + sizeof (AURA_DPAU_HANDOFF_HEADER));
  Cursor = (UINT32)(sizeof (AURA_DPAU_HANDOFF_HEADER) +
                    AURA_DPAU_MAX_SECTIONS * sizeof (AURA_DPAU_SECTION));

  for (p = 0; p < 2U; p++) {
    CHAR8       NodeName[32];
    dt_node_t   *Node;
    CONST VOID  *Prop;
    size_t      PropLen = 0;

    if ((PortMask & (1U << p)) == 0) {
      continue;
    }

    AsciiSPrint (NodeName, sizeof (NodeName), "admac-dispext%u-ced-ssw", p);
    Node = dt_get (NodeName);
    if (Node == NULL) {
      continue;
    }

    Prop = dt_node_prop (Node, "ced-tunables", &PropLen);
    if ((Prop != NULL) && (PropLen > 0) && (SecIdx < AURA_DPAU_MAX_SECTIONS) &&
        (Cursor + PropLen <= AURA_DPAU_HANDOFF_SIZE))
    {
      CopyMem (Buf + Cursor, Prop, PropLen);
      Secs[SecIdx].Type   = AURA_DPAU_SEC_CED_TUNABLES;
      Secs[SecIdx].Port   = (UINT16)p;
      Secs[SecIdx].Offset = Cursor;
      Secs[SecIdx].Length = (UINT32)PropLen;
      Cursor              = (Cursor + (UINT32)PropLen + 7U) & ~7U;
      SecIdx++;
    }

    PropLen = 0;
    Prop    = dt_node_prop (Node, "ssw-tunables", &PropLen);
    if ((Prop != NULL) && (PropLen > 0) && (SecIdx < AURA_DPAU_MAX_SECTIONS) &&
        (Cursor + PropLen <= AURA_DPAU_HANDOFF_SIZE))
    {
      CopyMem (Buf + Cursor, Prop, PropLen);
      Secs[SecIdx].Type   = AURA_DPAU_SEC_SSW_TUNABLES;
      Secs[SecIdx].Port   = (UINT16)p;
      Secs[SecIdx].Offset = Cursor;
      Secs[SecIdx].Length = (UINT32)PropLen;
      Cursor              = (Cursor + (UINT32)PropLen + 7U) & ~7U;
      SecIdx++;
    }
  }

  Hdr->Magic        = AURA_DPAU_HANDOFF_MAGIC;
  Hdr->Version      = AURA_DPAU_HANDOFF_VERSION;
  Hdr->PortMask     = PortMask;
  Hdr->SectionCount = SecIdx;
  Hdr->TotalBytes   = Cursor;
  WriteBackDataCacheRange (Buf, AURA_DPAU_HANDOFF_SIZE);
  return (UINT64)Phys;
}

STATIC
EFI_STATUS
InstallDcpExtSsdt (
  IN EFI_ACPI_TABLE_PROTOCOL  *AcpiTable,
  IN UINT32                   PortMask
  )
{
  AML_ROOT_NODE_HANDLE         Root = NULL;
  AML_OBJECT_NODE_HANDLE       Scope = NULL;
  AML_OBJECT_NODE_HANDLE       Dev = NULL;
  AML_OBJECT_NODE_HANDLE       Dsd = NULL;
  AML_OBJECT_NODE_HANDLE       DsdPkg = NULL;
  EFI_ACPI_DESCRIPTION_HEADER  *Table = NULL;
  UINTN                        TableHandle = 0;
  EFI_STATUS                   Status;

  Status = AmlCodeGenDefinitionBlock ("SSDT", "AURORA", "T8142DPE", 1, &Root);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlCodeGenScope ("\\_SB_", Root, &Scope);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlCodeGenDevice ("DPE0", Scope, &Dev);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlCodeGenNameString ("_HID", "AURA8181", Dev, NULL);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlCodeGenNameInteger ("_UID", 0, Dev, NULL);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlCodeGenNameInteger ("_CCA", 1, Dev, NULL);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlCodeGenNameInteger ("_STA", 0x0F, Dev, NULL);
  if (EFI_ERROR (Status)) { goto Done; }

  Status = AmlCodeGenNamePackage ("_DSD", Dev, &Dsd);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlAddDeviceDataDescriptorPackage (&mDsdPropsGuid, Dsd, &DsdPkg);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlAddNameIntegerPackage ("aura,dcpext-mask", PortMask, DsdPkg);
  if (EFI_ERROR (Status)) { goto Done; }

  Status = AmlSerializeDefinitionBlock (Root, &Table);
  if (EFI_ERROR (Status)) { goto Done; }

  Status = AcpiTable->InstallAcpiTable (AcpiTable, Table, Table->Length, &TableHandle);
  if (!EFI_ERROR (Status)) {
    DEBUG ((DEBUG_INIT | DEBUG_INFO, "Aura DcpExt ACPI: AURA8181 (DPE0) published mask=0x%x\n", PortMask));
  }

Done:
  if (Table != NULL) { FreePool (Table); }
  if (Root != NULL) { AmlDeleteTree (Root); }
  return Status;
}

STATIC
EFI_STATUS
InstallDpAudioSsdt (
  IN EFI_ACPI_TABLE_PROTOCOL  *AcpiTable,
  IN UINT32                   PortMask,
  IN UINT64                   HandoffBase
  )
{
  AML_ROOT_NODE_HANDLE         Root = NULL;
  AML_OBJECT_NODE_HANDLE       Scope = NULL;
  AML_OBJECT_NODE_HANDLE       Dev = NULL;
  AML_OBJECT_NODE_HANDLE       Crs = NULL;
  AML_OBJECT_NODE_HANDLE       Dsd = NULL;
  AML_OBJECT_NODE_HANDLE       DsdPkg = NULL;
  EFI_ACPI_DESCRIPTION_HEADER  *Table = NULL;
  UINTN                        TableHandle = 0;
  EFI_STATUS                   Status;
  UINTN                        i;

  Status = AmlCodeGenDefinitionBlock ("SSDT", "AURORA", "T8142DPA", 1, &Root);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlCodeGenScope ("\\_SB_", Root, &Scope);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlCodeGenDevice ("DPAU", Scope, &Dev);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlCodeGenNameString ("_HID", "AURA8183", Dev, NULL);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlCodeGenNameInteger ("_UID", 0, Dev, NULL);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlCodeGenNameInteger ("_CCA", 1, Dev, NULL);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlCodeGenNameInteger ("_STA", 0x0F, Dev, NULL);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlCodeGenNameResourceTemplate ("_CRS", Dev, &Crs);
  if (EFI_ERROR (Status)) { goto Done; }

  Status = AddDpeMmioRes (Crs, HandoffBase, AURA_DPAU_HANDOFF_SIZE, TRUE);
  if (EFI_ERROR (Status)) { goto Done; }

  if ((PortMask & 1U) != 0) {
    for (i = 0; i < ARRAY_SIZE (mT8142DpAudio0Wins); i++) {
      Status = AddDpeMmioRes (Crs, mT8142DpAudio0Wins[i].Base, mT8142DpAudio0Wins[i].Size, FALSE);
      if (EFI_ERROR (Status)) { goto Done; }
    }
    Status = AddDpeIrqRes (Crs, 894U);
    if (EFI_ERROR (Status)) { goto Done; }
  }
  if ((PortMask & 2U) != 0) {
    for (i = 0; i < ARRAY_SIZE (mT8142DpAudio1Wins); i++) {
      Status = AddDpeMmioRes (Crs, mT8142DpAudio1Wins[i].Base, mT8142DpAudio1Wins[i].Size, FALSE);
      if (EFI_ERROR (Status)) { goto Done; }
    }
    Status = AddDpeIrqRes (Crs, 969U);
    if (EFI_ERROR (Status)) { goto Done; }
  }

  Status = AmlCodeGenNamePackage ("_DSD", Dev, &Dsd);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlAddDeviceDataDescriptorPackage (&mDsdPropsGuid, Dsd, &DsdPkg);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlAddNameIntegerPackage ("aura,dcpext-mask", PortMask, DsdPkg);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlAddNameIntegerPackage ("aura,handoff-base", HandoffBase, DsdPkg);
  if (EFI_ERROR (Status)) { goto Done; }
  Status = AmlAddNameIntegerPackage ("aura,handoff-size", AURA_DPAU_HANDOFF_SIZE, DsdPkg);
  if (EFI_ERROR (Status)) { goto Done; }

  Status = AmlSerializeDefinitionBlock (Root, &Table);
  if (EFI_ERROR (Status)) { goto Done; }

  Status = AcpiTable->InstallAcpiTable (AcpiTable, Table, Table->Length, &TableHandle);
  if (!EFI_ERROR (Status)) {
    DEBUG ((DEBUG_INIT | DEBUG_INFO, "Aura DpAudio ACPI: AURA8183 (DPAU) published mask=0x%x handoff=0x%lx\n",
            PortMask, HandoffBase));
  }

Done:
  if (Table != NULL) { FreePool (Table); }
  if (Root != NULL) { AmlDeleteTree (Root); }
  return Status;
}

EFI_STATUS
AuraInstallDcpExtTables (
  IN EFI_ACPI_TABLE_PROTOCOL  *AcpiTable
  )
{
  UINT32      PortMask = 0;
  UINT32      AudioMask = 0;
  UINT64      HandoffBase;
  EFI_STATUS  Status;

  if (FixedPcdGet32 (PcdAppleSocIdentifier) != 0x8142U) {
    return EFI_NOT_FOUND;
  }

  if (dt_get ("dcpext0") != NULL) {
    PortMask |= 1U;
  }
  if (dt_get ("dcpext1") != NULL) {
    PortMask |= 2U;
  }
  if (PortMask == 0) {
    return EFI_NOT_FOUND;
  }

  Status = InstallDcpExtSsdt (AcpiTable, PortMask);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Aura DcpExt ACPI: DPE0 install failed: %r\n", Status));
  }

  if ((PortMask & 1U) != 0 && dt_get ("admac-dispext0") != NULL) {
    AudioMask |= 1U;
  }
  if ((PortMask & 2U) != 0 && dt_get ("admac-dispext1") != NULL) {
    AudioMask |= 2U;
  }
  if (AudioMask != 0) {
    HandoffBase = BuildDpAudioHandoff (AudioMask);
    if (HandoffBase != 0) {
      Status = InstallDpAudioSsdt (AcpiTable, AudioMask, HandoffBase);
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR, "Aura DpAudio ACPI: DPAU install failed: %r\n", Status));
      }
    }
  }

  return EFI_SUCCESS;
}
