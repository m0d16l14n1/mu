# SPDX-License-Identifier: BSD-2-Clause-Patent
"""AuroraHibernation tells the OS whether this boot can resume from hibernation.

The OS may leave an image behind only if the next boot can mark it used. The
variable must therefore follow the marker AppleNANDStorageDxe acts on, after
the sleep policy had its say, and must be written when the answer is no.
"""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1] / "Silicon/Apple/AppleSiliconPkg"
LIBRARY = ROOT / "Library/DeviceBootManagerLib/DeviceBootManagerLib.c"

FAKE = r"""
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>
typedef uint32_t UINT32; typedef size_t UINTN; typedef void VOID;
typedef uint16_t CHAR16; typedef UINTN EFI_STATUS; typedef int EFI_GUID;
#define STATIC static
#define CONST const
#define DEBUG(x) ((void)Status)
#define CopyMem memcpy
#define EFI_VARIABLE_NON_VOLATILE 1u
#define EFI_VARIABLE_BOOTSERVICE_ACCESS 2u
#define EFI_VARIABLE_RUNTIME_ACCESS 4u
typedef struct { const void *Value; UINTN Length; } dt_node_t;
static dt_node_t Node, *Chosen0;
static EFI_GUID gAuroraPlatformStateGuid;
static dt_node_t *dt_get (const char *Path) { assert (!strcmp (Path, "/chosen")); return Chosen0; }
static const void *dt_prop (dt_node_t *N, const char *Name, UINTN *Length) {
  assert (!strcmp (Name, "aura,windows-hiber-write-v1"));
  if (N->Value != NULL) *Length = N->Length;
  return N->Value;
}
static UINT32 Got; static int Writes;
static EFI_STATUS Set (CHAR16 *Name, EFI_GUID *Guid, UINT32 Attributes, UINTN Size, VOID *Data) {
  static const CHAR16 Want[] = L"AuroraHibernation";
  assert (!memcmp (Name, Want, sizeof (Want)) && Guid == &gAuroraPlatformStateGuid);
  assert (Attributes == (EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS));
  assert (Size == 4); memcpy (&Got, Data, 4); Writes++; return 0;
}
static struct { EFI_STATUS (*SetVariable)(CHAR16 *, EFI_GUID *, UINT32, UINTN, VOID *); } Rt = { Set }, *gRT = &Rt;
"""

MAIN = r"""
static UINT32 Published (dt_node_t *Chosen, const void *Value, UINTN Length) {
  Chosen0 = Chosen; Node.Value = Value; Node.Length = Length; Got = 0xffffffffu; Writes = 0;
  AuroraPublishHibernationSupport ();
  assert (Writes == 1);
  return Got;
}
int main (void) {
  static const UINT32 One = 1, Zero = 0, Two = 2; static const uint64_t Wide = 1;
  assert (Published (&Node, &One, 4) == 1);
  assert (Published (&Node, &Zero, 4) == 0);      /* revoked by the sleep policy */
  assert (Published (&Node, &Two, 4) == 0);
  assert (Published (&Node, &Wide, 8) == 0);
  assert (Published (&Node, &One, 1) == 0);
  assert (Published (&Node, NULL, 0) == 0);
  assert (Published (NULL, NULL, 0) == 0);
  return 0;
}
"""


def function(source, name):
    match = re.search(r"^STATIC\n[A-Z_]+\n" + name + r" \(\n[^;{]*?\)\n\{.*?^\}\n", source, re.M | re.S)
    assert match, name
    return match.group(0)


class HibernationVariable(unittest.TestCase):
    def test_value_follows_the_marker(self):
        body = function(LIBRARY.read_text(), "AuroraPublishHibernationSupport")
        with tempfile.TemporaryDirectory() as tmp:
            src, exe = Path(tmp, "var.c"), Path(tmp, "var")
            src.write_text(FAKE + body + MAIN)
            subprocess.run(["clang", "-std=gnu11", "-fshort-wchar", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            str(src), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_published_after_the_sleep_policy(self):
        source = LIBRARY.read_text()
        apply, publish = "AuroraApplyHardwareAndAcpiPolicies ();", "AuroraPublishHibernationSupport ();"
        self.assertEqual(source.count(publish), 1)
        self.assertLess(source.index(apply), source.index(publish))
        self.assertIn("AuroraApplySleepPolicy (", function(source, "AuroraApplyHardwareAndAcpiPolicies"))


if __name__ == "__main__":
    unittest.main()
