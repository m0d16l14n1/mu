# AppleEspNvramDxe

`AppleEspNvramDxe` persists UEFI non-volatile variables created or modified
during boot services to a dual-slot CRC32-verified binary store on an internal
GPT FAT32 EFI System Partition (`\EFI\Aurora\nvram_a.bin` and
`\EFI\Aurora\nvram_b.bin`).

## Scope & Post-`ExitBootServices` Limitation

Aurora Mu runs EDK2's variable runtime in emulated NV mode
(`PcdEmuVariableNvModeEnable = TRUE`) because Apple Silicon has no UEFI-owned
NOR flash variable store. `AppleEspNvramDxe` bridges that gap during Boot
Services:

- **What persists across reboots**: non-volatile (`EFI_VARIABLE_NON_VOLATILE |
  EFI_VARIABLE_BOOTSERVICE_ACCESS`) variables written **before**
  `ExitBootServices()` — including `AuroraBios` front-page setup settings,
  BDS `Boot####` / `BootOrder` / `Timeout` / `ConIn` / `ConOut` changes, and
  UEFI Shell `setvar` updates.
- **What does NOT persist across reboots**:
  - **OS-side runtime variable writes** after `ExitBootServices()` — including
    Linux `efibootmgr`, `systemctl reboot --firmware-setup` (`OsIndications`),
    and Windows runtime `SetVariable` updates. After `ExitBootServices()`, UEFI
    FAT32 SimpleFS is torn down so `AppleEspNvramDxe` cannot write to the ESP;
    OS runtime variable writes land in the RAM-backed emulated variable store
    only and are lost on reset.
  - Volatile variables (including Mu DXE/BDS/EBS phase indicators),
    authenticated / time-authenticated / hardware-error-record variables, and
    `MemoryTypeInformation`.

## Slot files are rewritten in place

Every slot file has one fixed size: `nvram_{a,b}.bin` are 256 KiB, the largest
snapshot, with zeros after the payload; `authvars_{a,b}.bin` are the store plus
its header. A flush rewrites the older slot in place. It never deletes, creates
or resizes a file that already has its size.

Windows keeps the ESP mounted, with its allocation table cached, across
hibernation and Fast Startup, and this driver runs on the boot that resumes it.
If a flush moved clusters there, the resumed system would write through a stale
table and damage the volume.

- The first flush gives both slots their size, even if no variable changed. Do
  not update this firmware while a hibernation image is pending.
- A torn write leaves a slot whose CRC or zero padding is wrong. The reader
  rejects it and uses the other slot.
- Firmware from before this change rejects padded slots. After a downgrade it
  starts without saved variables.

## Deterministic Internal ESP Volume Binding

To prevent external media from hijacking boot variables or handle enumeration
order from switching stores across boots:

1. Only **explicit GPT EFI System Partitions** (`PARTITION_TYPE_GPT` with
   `System == 1` or `gEfiPartTypeSystemPartGuid`) carrying a writable `\EFI`
   directory are eligible. Plain FAT volumes are never used.
2. Any handle reporting `BlockIo->Media->RemovableMedia == TRUE`,
   `ReadOnly == TRUE`, a USB/SD/eMMC messaging device-path node, or
   FV/CD-ROM/RAM-disk media is rejected before opening `SimpleFileSystem`, so
   plugged-in USB sticks are never read from or written to.
3. When multiple internal GPT ESPs exist (e.g., multi-OS Apple Silicon NVMe
   layouts), `AppleEspNvramSelectVolume()` deterministically selects the
   eligible internal GPT ESP with the **lowest GPT partition number**
   (`HARDDRIVE_DEVICE_PATH.PartitionNumber`), breaking ties lexicographically by
   `UniquePartitionGUID`.
4. The first successful `Load()` binds `mBoundPartitionGuid` and
   `mBoundPartitionNumber` and logs both. Every subsequent `Flush()` writes
   **only** to that bound partition and refuses to flush if no internal ESP was
   bound during `Load()`.
