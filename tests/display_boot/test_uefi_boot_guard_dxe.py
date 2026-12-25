#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline host test suite for LiuqinBootGuardDxe (EDK II Stage 0 Multi-Boot Guard DXE Driver).

Verifies:
  1. Static validation of boot/menu/UniXNUPkg/Driver/LiuqinBootGuardDxe/LiuqinBootGuardDxe.inf
     (RFC 4122 FILE_GUID format & repo uniqueness, valid EDK II sections, library classes
     compatible with liuqin.dsc and UniXNUPkg.dsc, BuildOptions for GCC/CLANGPDB, Depex TRUE,
     and clean source hygiene with zero POSIX/float dependencies).
  2. Real EDK II CLANGPDB AARCH64 compile check (`clang -target aarch64-unknown-windows
     -ffreestanding -fno-builtin -mno-implicit-float -mstrict-align -DLIUQIN_BOOT_GUARD_EDK2
     -Wall -Wextra -Werror`) against the real UniXNUMenuPlugin.h and liuqin_boot_guard.h.
  3. Full behavioral + ASAN/UBSAN runtime tests under BOTH `cc` and `clang` with
     `-DLIUQIN_DXE_HOST_TEST -DLIUQIN_BOOT_GUARD_EDK2 -std=c11 -Wall -Wextra -Werror
     -fsanitize=address,undefined` against mocked UEFI protocols (Gop->Blt,
     gRT->GetVariable/SetVariable, ConIn, EFI_ABSOLUTE_POINTER_PROTOCOL):
       - Entry point installs UNIXNU_MENU_PLUGIN_PROTOCOL with valid signature/version/title
       - Dual-copy recovery (corrupt Copy A + valid Copy B) and immediate self-healing
       - Strict Content-bounds clipping audit across every Gop->Blt (EfiBltVideoFill) call
       - Volume-key navigation, Power/Enter/Esc handling, touch coordinate scaling & debounce
       - 3-strike counter reset, Safe Mode / Verbose / platform-sleep / touch-fw toggles
       - Portrait (1800x2880), Landscape (2880x1800), compact (<640x480), and headless-touch modes
       - Dual-copy 'LQBG' NVRAM persistence with CRC32 validation across both copies
"""
from __future__ import annotations

from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DXE_DIR = ROOT / 'boot/menu/UniXNUPkg/Driver/LiuqinBootGuardDxe'
DXE_INF = DXE_DIR / 'LiuqinBootGuardDxe.inf'
DXE_C = DXE_DIR / 'LiuqinBootGuardDxe.c'
UNIXNU_INC = ROOT / 'boot/menu/UniXNUPkg/Include'
UNIXNU_DEC = ROOT / 'boot/menu/UniXNUPkg/UniXNUPkg.dec'
UNIXNU_DSC = ROOT / 'boot/menu/UniXNUPkg/UniXNUPkg.dsc'
LIUQIN_DSC = ROOT / 'boot/uefi/Platforms/Xiaomi/liuqinPkg/liuqin.dsc'
UNIXNUDXE_INF = ROOT / 'boot/menu/UniXNUPkg/Driver/UniXNUDxe/UniXNUDxe.inf'
BOOT_GUARD_H = ROOT / 'boot/menu/liuqin_boot_guard.h'

GUID_RE = re.compile(r'^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$')


def parse_inf_sections(path: Path) -> dict[str, list[str]]:
    sections: dict[str, list[str]] = {}
    current: str | None = None
    for raw_line in path.read_text(encoding='utf-8').splitlines():
        line = raw_line.split('#', 1)[0].strip()
        if not line:
            continue
        if line.startswith('[') and line.endswith(']'):
            current = line[1:-1].strip()
            sections.setdefault(current, [])
        elif current is not None:
            sections[current].append(line)
    return sections


def parse_kv(lines: list[str]) -> dict[str, str]:
    out: dict[str, str] = {}
    for line in lines:
        if '=' in line:
            k, v = line.split('=', 1)
            out[k.strip()] = v.strip()
    return out


def validate_inf_and_hygiene() -> None:
    assert DXE_INF.is_file(), f'Missing INF: {DXE_INF}'
    assert DXE_C.is_file(), f'Missing C source: {DXE_C}'
    assert BOOT_GUARD_H.is_file(), f'Missing header: {BOOT_GUARD_H}'

    sections = parse_inf_sections(DXE_INF)
    required_sections = {
        'Defines',
        'Sources',
        'Packages',
        'LibraryClasses',
        'Protocols',
        'BuildOptions',
        'Depex',
    }
    missing = required_sections - set(sections)
    assert not missing, f'LiuqinBootGuardDxe.inf missing sections: {sorted(missing)}'

    defines = parse_kv(sections['Defines'])
    assert defines.get('BASE_NAME') == 'LiuqinBootGuardDxe'
    assert defines.get('MODULE_TYPE') == 'DXE_DRIVER'
    assert defines.get('ENTRY_POINT') == 'LiuqinBootGuardDxeEntryPoint'
    assert re.match(r'^0x[0-9A-Fa-f]{8}$', defines.get('INF_VERSION', '')), defines.get('INF_VERSION')

    file_guid = defines.get('FILE_GUID', '')
    assert GUID_RE.match(file_guid), f'Invalid FILE_GUID format: {file_guid!r}'

    # Ensure FILE_GUID is unique across all INFs under boot/
    for other_inf in sorted((ROOT / 'boot').rglob('*.inf')):
        if other_inf.resolve() == DXE_INF.resolve():
            continue
        other_defs = parse_kv(parse_inf_sections(other_inf).get('Defines', []))
        assert other_defs.get('FILE_GUID', '').lower() != file_guid.lower(), (
            f'Duplicate FILE_GUID {file_guid} collides with {other_inf}'
        )

    sources = sections['Sources']
    assert 'LiuqinBootGuardDxe.c' in sources
    for src in sources:
        assert '..' not in Path(src).parts, f'EDK II forbids .. in [Sources]: {src}'
        assert (DXE_DIR / src).is_file(), f'Source listed in INF does not exist: {src}'

    packages = set(sections['Packages'])
    assert 'MdePkg/MdePkg.dec' in packages
    assert 'UniXNUPkg/UniXNUPkg.dec' in packages

    lib_classes = set(sections['LibraryClasses'])
    expected_libs = {
        'BaseLib',
        'BaseMemoryLib',
        'DebugLib',
        'MemoryAllocationLib',
        'PrintLib',
        'UefiBootServicesTableLib',
        'UefiDriverEntryPoint',
        'UefiRuntimeServicesTableLib',
    }
    assert expected_libs.issubset(lib_classes), f'Missing required LibraryClasses: {expected_libs - lib_classes}'

    # Cross-check every library class against UniXNUPkg.dsc and existing liuqin.dsc driver (UniXNUDxe.inf)
    unixnu_dsc_libs = {
        line.split('|', 1)[0].strip()
        for line in parse_inf_sections(UNIXNU_DSC).get('LibraryClasses', [])
        if '|' in line
    }
    unixnu_dxe_libs = set(parse_inf_sections(UNIXNUDXE_INF).get('LibraryClasses', []))
    liuqin_dsc_libs = {
        line.split('|', 1)[0].strip()
        for line in parse_inf_sections(LIUQIN_DSC).get('LibraryClasses', [])
        if '|' in line
    }
    known_safe_libs = unixnu_dsc_libs | unixnu_dxe_libs | liuqin_dsc_libs
    unknown_libs = lib_classes - known_safe_libs
    assert not unknown_libs, f'LibraryClasses not verified against liuqin.dsc/UniXNUPkg.dsc: {sorted(unknown_libs)}'

    protocols = set(sections['Protocols'])
    assert 'gUniXNUMenuPluginProtocolGuid' in protocols
    assert 'gEfiAbsolutePointerProtocolGuid' in protocols
    dec_text = UNIXNU_DEC.read_text(encoding='utf-8')
    assert 'gUniXNUMenuPluginProtocolGuid' in dec_text

    # Custom GUIDs must not be placed in [Guids] without a matching .dec entry
    assert 'gLiuqinBootGuardVarGuid' not in set(sections.get('Guids', []))

    build_opts = sections['BuildOptions']
    has_gcc_flag = any('GCC:' in ln and '-DLIUQIN_BOOT_GUARD_EDK2' in ln and '==' not in ln for ln in build_opts)
    has_clangpdb_flag = any('CLANGPDB' in ln and '-DLIUQIN_BOOT_GUARD_EDK2' in ln and '==' not in ln for ln in build_opts)
    assert has_gcc_flag, f'Missing GCC -DLIUQIN_BOOT_GUARD_EDK2 in [BuildOptions]: {build_opts}'
    assert has_clangpdb_flag, f'Missing CLANGPDB -DLIUQIN_BOOT_GUARD_EDK2 in [BuildOptions]: {build_opts}'

    assert sections['Depex'] == ['TRUE'], f'Expected [Depex] TRUE, got {sections["Depex"]}'

    # Source hygiene: zero POSIX/libc headers, zero floating point, valid relative header include
    c_src = DXE_C.read_text(encoding='utf-8')
    for forbidden_inc in ('<stdio.h>', '<stdlib.h>', '<string.h>', '<stdint.h>', '<stdbool.h>', '<unistd.h>'):
        assert forbidden_inc not in c_src, f'Forbidden host/POSIX include {forbidden_inc} in {DXE_C.name}'
    assert not re.search(r'\b(float|double)\b', c_src), 'Floating-point type found in DXE driver'

    inc_match = re.search(r'#include\s+"([^"]*liuqin_boot_guard\.h)"', c_src)
    assert inc_match, 'LiuqinBootGuardDxe.c must include liuqin_boot_guard.h'
    resolved_hdr = (DXE_DIR / inc_match.group(1)).resolve()
    assert resolved_hdr == BOOT_GUARD_H.resolve(), (
        f'Relative include {inc_match.group(1)!r} resolves to {resolved_hdr}, expected {BOOT_GUARD_H}'
    )

    print(
        f'PASS [INF]: LiuqinBootGuardDxe.inf valid (FILE_GUID={file_guid}, '
        f'{len(lib_classes)} LibraryClasses matched, relative include verified)'
    )


def write_edk2_stub_headers(inc_dir: Path, *, wchar_char16: bool) -> None:
    (inc_dir / 'Library').mkdir(parents=True, exist_ok=True)
    (inc_dir / 'Protocol').mkdir(parents=True, exist_ok=True)

    char16_typedef = '#include <stddef.h>\ntypedef wchar_t CHAR16;' if wchar_char16 else 'typedef UINT16 CHAR16;'

    (inc_dir / 'Base.h').write_text(
        f'''#ifndef STUB_BASE_H_
#define STUB_BASE_H_

typedef unsigned char       UINT8;
typedef signed char         INT8;
typedef unsigned short      UINT16;
typedef short               INT16;
typedef unsigned int        UINT32;
typedef int                 INT32;
typedef unsigned long long  UINT64;
typedef long long           INT64;
typedef UINT64              UINTN;
typedef INT64               INTN;
typedef unsigned char       BOOLEAN;
typedef char                CHAR8;
{char16_typedef}
typedef void                VOID;

#define TRUE   ((BOOLEAN)(1 == 1))
#define FALSE  ((BOOLEAN)(0 == 1))
#ifndef NULL
#define NULL   ((VOID *)0)
#endif

#define STATIC    static
#define CONST     const
#define IN
#define OUT
#define OPTIONAL
#define EFIAPI

#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

#define SIGNATURE_16(A, B)        ((A) | ((B) << 8))
#define SIGNATURE_32(A, B, C, D)  (SIGNATURE_16(A, B) | ((UINT32)SIGNATURE_16(C, D) << 16))

#define CHAR_NULL             ((CHAR16)0x0000)
#define CHAR_LINEFEED         ((CHAR16)0x000A)
#define CHAR_CARRIAGE_RETURN  ((CHAR16)0x000D)

typedef struct {{
  UINT32  Data1;
  UINT16  Data2;
  UINT16  Data3;
  UINT8   Data4[8];
}} GUID;

typedef GUID EFI_GUID;

#endif
''',
        encoding='utf-8',
    )

    (inc_dir / 'Protocol/SimpleTextIn.h').write_text(
        '''#ifndef STUB_SIMPLE_TEXT_IN_H_
#define STUB_SIMPLE_TEXT_IN_H_

#include <Base.h>

#define SCAN_NULL     0x0000
#define SCAN_UP       0x0001
#define SCAN_DOWN     0x0002
#define SCAN_RIGHT    0x0003
#define SCAN_LEFT     0x0004
#define SCAN_HOME     0x0005
#define SCAN_END      0x0006
#define SCAN_ESC      0x0017

typedef struct {
  UINT16  ScanCode;
  CHAR16  UnicodeChar;
} EFI_INPUT_KEY;

typedef struct _EFI_SIMPLE_TEXT_INPUT_PROTOCOL EFI_SIMPLE_TEXT_INPUT_PROTOCOL;
typedef UINTN EFI_STATUS;
typedef VOID *EFI_EVENT;

typedef EFI_STATUS (EFIAPI *EFI_INPUT_RESET)(
  IN EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  IN BOOLEAN                         ExtendedVerification
  );

typedef EFI_STATUS (EFIAPI *EFI_INPUT_READ_KEY)(
  IN  EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  OUT EFI_INPUT_KEY                   *Key
  );

struct _EFI_SIMPLE_TEXT_INPUT_PROTOCOL {
  EFI_INPUT_RESET     Reset;
  EFI_INPUT_READ_KEY  ReadKeyStroke;
  EFI_EVENT           WaitForKey;
};

#endif
''',
        encoding='utf-8',
    )

    (inc_dir / 'Protocol/GraphicsOutput.h').write_text(
        '''#ifndef STUB_GRAPHICS_OUTPUT_H_
#define STUB_GRAPHICS_OUTPUT_H_

#include <Base.h>

typedef UINTN EFI_STATUS;

typedef struct {
  UINT8  Blue;
  UINT8  Green;
  UINT8  Red;
  UINT8  Reserved;
} EFI_GRAPHICS_OUTPUT_BLT_PIXEL;

typedef enum {
  EfiBltVideoFill,
  EfiBltVideoToBltBuffer,
  EfiBltBufferToVideo,
  EfiBltVideoToVideo,
  EfiGraphicsOutputBltOperationMax
} EFI_GRAPHICS_OUTPUT_BLT_OPERATION;

typedef struct {
  UINT32  Version;
  UINT32  HorizontalResolution;
  UINT32  VerticalResolution;
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;

typedef struct {
  UINT32                                MaxMode;
  UINT32                                Mode;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  *Info;
  UINTN                                 SizeOfInfo;
  UINT64                                FrameBufferBase;
  UINTN                                 FrameBufferSize;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;

typedef struct _EFI_GRAPHICS_OUTPUT_PROTOCOL EFI_GRAPHICS_OUTPUT_PROTOCOL;

typedef EFI_STATUS (EFIAPI *EFI_GRAPHICS_OUTPUT_PROTOCOL_BLT)(
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL       *This,
  IN OUT EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *BltBuffer OPTIONAL,
  IN EFI_GRAPHICS_OUTPUT_BLT_OPERATION  BltOperation,
  IN UINTN                              SourceX,
  IN UINTN                              SourceY,
  IN UINTN                              DestinationX,
  IN UINTN                              DestinationY,
  IN UINTN                              Width,
  IN UINTN                              Height,
  IN UINTN                              Delta OPTIONAL
  );

struct _EFI_GRAPHICS_OUTPUT_PROTOCOL {
  VOID                               *QueryMode;
  VOID                               *SetMode;
  EFI_GRAPHICS_OUTPUT_PROTOCOL_BLT   Blt;
  EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE  *Mode;
};

#endif
''',
        encoding='utf-8',
    )

    (inc_dir / 'Protocol/AbsolutePointer.h').write_text(
        '''#ifndef STUB_ABSOLUTE_POINTER_H_
#define STUB_ABSOLUTE_POINTER_H_

#include <Base.h>

typedef UINTN EFI_STATUS;
typedef VOID *EFI_EVENT;

#define EFI_ABSP_TouchActive  0x00000001u

typedef struct {
  UINT64  AbsoluteMinX;
  UINT64  AbsoluteMinY;
  UINT64  AbsoluteMinZ;
  UINT64  AbsoluteMaxX;
  UINT64  AbsoluteMaxY;
  UINT64  AbsoluteMaxZ;
  UINT32  Attributes;
} EFI_ABSOLUTE_POINTER_MODE;

typedef struct {
  UINT64  CurrentX;
  UINT64  CurrentY;
  UINT64  CurrentZ;
  UINT32  ActiveButtons;
} EFI_ABSOLUTE_POINTER_STATE;

typedef struct _EFI_ABSOLUTE_POINTER_PROTOCOL EFI_ABSOLUTE_POINTER_PROTOCOL;

typedef EFI_STATUS (EFIAPI *EFI_ABSOLUTE_POINTER_RESET)(
  IN EFI_ABSOLUTE_POINTER_PROTOCOL  *This,
  IN BOOLEAN                        ExtendedVerification
  );

typedef EFI_STATUS (EFIAPI *EFI_ABSOLUTE_POINTER_GET_STATE)(
  IN  EFI_ABSOLUTE_POINTER_PROTOCOL  *This,
  OUT EFI_ABSOLUTE_POINTER_STATE     *State
  );

struct _EFI_ABSOLUTE_POINTER_PROTOCOL {
  EFI_ABSOLUTE_POINTER_RESET      Reset;
  EFI_ABSOLUTE_POINTER_GET_STATE  GetState;
  EFI_EVENT                       WaitForInput;
  EFI_ABSOLUTE_POINTER_MODE       *Mode;
};

extern EFI_GUID  gEfiAbsolutePointerProtocolGuid;

#endif
''',
        encoding='utf-8',
    )

    (inc_dir / 'Uefi.h').write_text(
        '''#ifndef STUB_UEFI_H_
#define STUB_UEFI_H_

#include <Base.h>
#include <Protocol/SimpleTextIn.h>

typedef UINTN EFI_STATUS;
typedef VOID *EFI_HANDLE;
typedef VOID *EFI_EVENT;
typedef UINTN EFI_TPL;

#define MAX_BIT                 (1ULL << 63)
#define ENCODE_ERROR(Status)    (MAX_BIT | (UINTN)(Status))
#define EFI_ERROR(A)            (((INTN)(A)) < 0)

#define EFI_SUCCESS             ((EFI_STATUS)0)
#define EFI_INVALID_PARAMETER   ENCODE_ERROR(2)
#define EFI_BUFFER_TOO_SMALL    ENCODE_ERROR(5)
#define EFI_NOT_READY           ENCODE_ERROR(6)
#define EFI_DEVICE_ERROR        ENCODE_ERROR(7)
#define EFI_OUT_OF_RESOURCES    ENCODE_ERROR(9)
#define EFI_NOT_FOUND           ENCODE_ERROR(14)

#define EFI_VARIABLE_NON_VOLATILE        0x00000001u
#define EFI_VARIABLE_BOOTSERVICE_ACCESS  0x00000002u
#define EFI_VARIABLE_RUNTIME_ACCESS      0x00000004u

#define EVT_TIMER                        0x80000000u
#define TPL_CALLBACK                     8u
#define EFI_TIMER_PERIOD_MILLISECONDS(m) ((UINT64)(m) * 10000ULL)

typedef enum {
  TimerCancel,
  TimerPeriodic,
  TimerRelative
} EFI_TIMER_DELAY;

typedef enum {
  EFI_NATIVE_INTERFACE
} EFI_INTERFACE_TYPE;

typedef VOID (EFIAPI *EFI_EVENT_NOTIFY)(IN EFI_EVENT Event, IN VOID *Context);

typedef struct {
  EFI_STATUS (EFIAPI *CreateEvent)(
    IN  UINT32            Type,
    IN  EFI_TPL           NotifyTpl,
    IN  EFI_EVENT_NOTIFY  NotifyFunction OPTIONAL,
    IN  VOID              *NotifyContext OPTIONAL,
    OUT EFI_EVENT         *Event
    );
  EFI_STATUS (EFIAPI *SetTimer)(
    IN EFI_EVENT        Event,
    IN EFI_TIMER_DELAY  Type,
    IN UINT64           TriggerTime
    );
  EFI_STATUS (EFIAPI *WaitForEvent)(
    IN  UINTN      NumberOfEvents,
    IN  EFI_EVENT  *Event,
    OUT UINTN      *Index
    );
  EFI_STATUS (EFIAPI *CloseEvent)(
    IN EFI_EVENT  Event
    );
  EFI_STATUS (EFIAPI *InstallProtocolInterface)(
    IN OUT EFI_HANDLE          *Handle,
    IN     EFI_GUID            *Protocol,
    IN     EFI_INTERFACE_TYPE  InterfaceType,
    IN     VOID                *Interface
    );
  EFI_STATUS (EFIAPI *LocateProtocol)(
    IN  EFI_GUID  *Protocol,
    IN  VOID      *Registration OPTIONAL,
    OUT VOID      **Interface
    );
} EFI_BOOT_SERVICES;

typedef struct {
  EFI_STATUS (EFIAPI *GetVariable)(
    IN     CHAR16    *VariableName,
    IN     EFI_GUID  *VendorGuid,
    OUT    UINT32    *Attributes OPTIONAL,
    IN OUT UINTN     *DataSize,
    OUT    VOID      *Data OPTIONAL
    );
  EFI_STATUS (EFIAPI *SetVariable)(
    IN CHAR16    *VariableName,
    IN EFI_GUID  *VendorGuid,
    IN UINT32    Attributes,
    IN UINTN     DataSize,
    IN VOID      *Data
    );
} EFI_RUNTIME_SERVICES;

typedef struct {
  EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *ConIn;
  EFI_RUNTIME_SERVICES            *RuntimeServices;
  EFI_BOOT_SERVICES               *BootServices;
} EFI_SYSTEM_TABLE;

#endif
''',
        encoding='utf-8',
    )

    (inc_dir / 'Library/BaseLib.h').write_text(
        '''#ifndef STUB_BASE_LIB_H_
#define STUB_BASE_LIB_H_
#include <Base.h>
UINTN EFIAPI StrLen (IN CONST CHAR16 *String);
UINTN EFIAPI AsciiStrLen (IN CONST CHAR8 *String);
#endif
''',
        encoding='utf-8',
    )

    (inc_dir / 'Library/BaseMemoryLib.h').write_text(
        '''#ifndef STUB_BASE_MEMORY_LIB_H_
#define STUB_BASE_MEMORY_LIB_H_
#include <Base.h>
VOID * EFIAPI CopyMem (OUT VOID *DestinationBuffer, IN CONST VOID *SourceBuffer, IN UINTN Length);
VOID * EFIAPI ZeroMem (OUT VOID *Buffer, IN UINTN Length);
#endif
''',
        encoding='utf-8',
    )

    (inc_dir / 'Library/DebugLib.h').write_text(
        '''#ifndef STUB_DEBUG_LIB_H_
#define STUB_DEBUG_LIB_H_
#include <Base.h>
#define DEBUG_INFO   0x00000040u
#define DEBUG_WARN   0x00000002u
#define DEBUG_ERROR  0x80000000u
VOID EFIAPI StubDebugPrint (IN UINTN ErrorLevel, IN CONST CHAR8 *Format, ...);
#define DEBUG(Expression) StubDebugPrint Expression
#endif
''',
        encoding='utf-8',
    )

    (inc_dir / 'Library/MemoryAllocationLib.h').write_text(
        '''#ifndef STUB_MEMORY_ALLOC_LIB_H_
#define STUB_MEMORY_ALLOC_LIB_H_
#include <Base.h>
VOID * EFIAPI AllocatePool (IN UINTN AllocationSize);
VOID EFIAPI FreePool (IN VOID *Buffer);
#endif
''',
        encoding='utf-8',
    )

    (inc_dir / 'Library/PrintLib.h').write_text(
        '''#ifndef STUB_PRINT_LIB_H_
#define STUB_PRINT_LIB_H_
#include <Base.h>
UINTN EFIAPI AsciiSPrint (OUT CHAR8 *StartOfBuffer, IN UINTN BufferSize, IN CONST CHAR8 *FormatString, ...);
UINTN EFIAPI UnicodeSPrint (OUT CHAR16 *StartOfBuffer, IN UINTN BufferSize, IN CONST CHAR16 *FormatString, ...);
#endif
''',
        encoding='utf-8',
    )

    (inc_dir / 'Library/UefiBootServicesTableLib.h').write_text(
        '''#ifndef STUB_UEFI_BS_LIB_H_
#define STUB_UEFI_BS_LIB_H_
#include <Uefi.h>
extern EFI_BOOT_SERVICES  *gBS;
extern EFI_SYSTEM_TABLE   *gST;
#endif
''',
        encoding='utf-8',
    )

    (inc_dir / 'Library/UefiRuntimeServicesTableLib.h').write_text(
        '''#ifndef STUB_UEFI_RT_LIB_H_
#define STUB_UEFI_RT_LIB_H_
#include <Uefi.h>
extern EFI_RUNTIME_SERVICES  *gRT;
#endif
''',
        encoding='utf-8',
    )


HOST_HARNESS_C = r'''
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/AbsolutePointer.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/UniXNUMenuPlugin.h>

#include "liuqin_boot_guard.h"

#ifndef SCAN_SUSPEND
#define SCAN_SUSPEND  0x0102
#endif

/* Symbols exported from LiuqinBootGuardDxe.c under -DLIUQIN_DXE_HOST_TEST */
typedef enum {
  LiuqinNvramFresh = 0,
  LiuqinNvramHealthy,
  LiuqinNvramRecoveredA,
  LiuqinNvramRecoveredB,
  LiuqinNvramCorruptReset
} LIUQIN_NVRAM_LOAD_STATE;

typedef struct {
  UINT32  X;
  UINT32  Y;
  UINT32  Width;
  UINT32  Height;
} LIUQIN_LOCAL_RECT;

extern EFI_GUID  gLiuqinBootGuardVarGuid;

extern EFI_STATUS EFIAPI LiuqinBootGuardDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  );

extern EFI_STATUS LiuqinLoadBootGuardRecord (
  OUT LiuqinBootGuardRecord    *OutRec,
  OUT LIUQIN_NVRAM_LOAD_STATE  *OutLoadState,
  OUT BOOLEAN                  *OutWriteBFirst
  );

extern EFI_STATUS LiuqinSaveBootGuardRecord (
  IN OUT LiuqinBootGuardRecord  *Rec,
  IN OUT BOOLEAN                *WriteBFirst
  );

extern VOID LiuqinComputeMenuGeometry (
  IN  CONST UNIXNU_PLUGIN_RECT  *Content,
  OUT LiuqinStage0Layout        *OutLayout,
  OUT LIUQIN_LOCAL_RECT         OutPills[4]
  );

extern BOOLEAN LiuqinMapTouchToScreen (
  IN  CONST EFI_ABSOLUTE_POINTER_PROTOCOL  *AbsPtr,
  IN  CONST EFI_ABSOLUTE_POINTER_STATE     *State,
  IN  UINT32                               ScreenW,
  IN  UINT32                               ScreenH,
  OUT UINT32                               *OutScreenX,
  OUT UINT32                               *OutScreenY
  );

/* -------------------------------------------------------------------------
 * EDK II library stubs
 * ------------------------------------------------------------------------- */

EFI_GUID  gUniXNUMenuPluginProtocolGuid = {
  0x1a9b2c4d, 0x5e6f, 0x4789, { 0xab, 0xcd, 0xef, 0x12, 0x34, 0x56, 0x78, 0x9a }
};

EFI_GUID  gEfiAbsolutePointerProtocolGuid = {
  0x8D59D32B, 0xC655, 0x4AE9, { 0x9B, 0x15, 0xF2, 0x59, 0x04, 0x99, 0x2A, 0x43 }
};

EFI_BOOT_SERVICES     *gBS = NULL;
EFI_RUNTIME_SERVICES  *gRT = NULL;
EFI_SYSTEM_TABLE      *gST = NULL;

UINTN EFIAPI StrLen (IN CONST CHAR16 *String)
{
  UINTN n = 0;
  while (String && String[n] != (CHAR16)0) {
    n++;
  }
  return n;
}

UINTN EFIAPI AsciiStrLen (IN CONST CHAR8 *String)
{
  return String ? (UINTN)strlen(String) : 0u;
}

VOID * EFIAPI CopyMem (OUT VOID *DestinationBuffer, IN CONST VOID *SourceBuffer, IN UINTN Length)
{
  if (Length == 0u) {
    return DestinationBuffer;
  }
  return memmove(DestinationBuffer, SourceBuffer, (size_t)Length);
}

VOID * EFIAPI ZeroMem (OUT VOID *Buffer, IN UINTN Length)
{
  if (Length == 0u) {
    return Buffer;
  }
  return memset(Buffer, 0, (size_t)Length);
}

VOID * EFIAPI AllocatePool (IN UINTN AllocationSize)
{
  return malloc((size_t)AllocationSize);
}

VOID EFIAPI FreePool (IN VOID *Buffer)
{
  free(Buffer);
}

VOID EFIAPI StubDebugPrint (IN UINTN ErrorLevel, IN CONST CHAR8 *Format, ...)
{
  (void)ErrorLevel;
  (void)Format;
}

static void append_ascii_char (CHAR8 *buf, size_t cap, size_t *pos, char c)
{
  if (cap > 0u && (*pos + 1u) < cap) {
    buf[*pos] = c;
    (*pos)++;
  }
}

static void append_u32_ascii (CHAR8 *buf, size_t cap, size_t *pos, uint32_t v)
{
  char tmp[16];
  int n = snprintf(tmp, sizeof(tmp), "%u", v);
  for (int i = 0; i < n; ++i) {
    append_ascii_char(buf, cap, pos, tmp[i]);
  }
}

UINTN EFIAPI AsciiSPrint (OUT CHAR8 *StartOfBuffer, IN UINTN BufferSize, IN CONST CHAR8 *FormatString, ...)
{
  if (!StartOfBuffer || BufferSize == 0u || !FormatString) {
    return 0u;
  }
  va_list ap;
  va_start(ap, FormatString);
  size_t pos = 0u;
  const size_t cap = (size_t)BufferSize;
  for (const CHAR8 *p = FormatString; *p != '\0'; ++p) {
    if (*p != '%') {
      append_ascii_char(StartOfBuffer, cap, &pos, *p);
      continue;
    }
    ++p;
    if (*p == '\0') {
      break;
    }
    if (*p == 'u') {
      append_u32_ascii(StartOfBuffer, cap, &pos, va_arg(ap, unsigned int));
    } else if (*p == 'a') {
      const char *s = va_arg(ap, const char *);
      if (!s) s = "(null)";
      while (*s) {
        append_ascii_char(StartOfBuffer, cap, &pos, *s++);
      }
    } else if (*p == 's') {
      const CHAR16 *ws = va_arg(ap, const CHAR16 *);
      if (!ws) ws = L"(null)";
      while (*ws) {
        append_ascii_char(StartOfBuffer, cap, &pos, (char)(*ws++ & 0x7F));
      }
    } else if (*p == '%') {
      append_ascii_char(StartOfBuffer, cap, &pos, '%');
    } else {
      append_ascii_char(StartOfBuffer, cap, &pos, '%');
      append_ascii_char(StartOfBuffer, cap, &pos, *p);
    }
  }
  StartOfBuffer[pos] = '\0';
  va_end(ap);
  return (UINTN)pos;
}

static void append_u16_char (CHAR16 *buf, size_t cap_chars, size_t *pos, CHAR16 c)
{
  if (cap_chars > 0u && (*pos + 1u) < cap_chars) {
    buf[*pos] = c;
    (*pos)++;
  }
}

UINTN EFIAPI UnicodeSPrint (OUT CHAR16 *StartOfBuffer, IN UINTN BufferSize, IN CONST CHAR16 *FormatString, ...)
{
  const size_t cap_chars = (size_t)BufferSize / sizeof(CHAR16);
  if (!StartOfBuffer || cap_chars == 0u || !FormatString) {
    return 0u;
  }
  va_list ap;
  va_start(ap, FormatString);
  size_t pos = 0u;
  for (const CHAR16 *p = FormatString; *p != (CHAR16)0; ++p) {
    if (*p != L'%') {
      append_u16_char(StartOfBuffer, cap_chars, &pos, *p);
      continue;
    }
    ++p;
    if (*p == (CHAR16)0) {
      break;
    }
    if (*p == L'u') {
      char tmp[16];
      int n = snprintf(tmp, sizeof(tmp), "%u", va_arg(ap, unsigned int));
      for (int i = 0; i < n; ++i) {
        append_u16_char(StartOfBuffer, cap_chars, &pos, (CHAR16)tmp[i]);
      }
    } else if (*p == L'a') {
      const char *s = va_arg(ap, const char *);
      if (!s) s = "(null)";
      while (*s) {
        append_u16_char(StartOfBuffer, cap_chars, &pos, (CHAR16)(unsigned char)*s++);
      }
    } else if (*p == L's') {
      const CHAR16 *ws = va_arg(ap, const CHAR16 *);
      if (!ws) ws = L"(null)";
      while (*ws) {
        append_u16_char(StartOfBuffer, cap_chars, &pos, *ws++);
      }
    } else if (*p == L'%') {
      append_u16_char(StartOfBuffer, cap_chars, &pos, L'%');
    } else {
      append_u16_char(StartOfBuffer, cap_chars, &pos, L'%');
      append_u16_char(StartOfBuffer, cap_chars, &pos, *p);
    }
  }
  StartOfBuffer[pos] = (CHAR16)0;
  va_end(ap);
  return (UINTN)pos;
}

/* -------------------------------------------------------------------------
 * Mock UEFI Protocols & Services
 * ------------------------------------------------------------------------- */

typedef struct {
  bool    present;
  CHAR16  name[64];
  EFI_GUID guid;
  UINT32  attrs;
  UINT8   data[256];
  UINTN   size;
  UINT32  writes;
} MockNvramVar;

static MockNvramVar gVars[8];

static bool guid_eq (const EFI_GUID *a, const EFI_GUID *b)
{
  return memcmp(a, b, sizeof(EFI_GUID)) == 0;
}

static bool wstr_eq (const CHAR16 *a, const CHAR16 *b)
{
  while (*a && *b && *a == *b) {
    a++;
    b++;
  }
  return *a == *b;
}

static void nvram_reset (void)
{
  memset(gVars, 0, sizeof(gVars));
}

static MockNvramVar *nvram_find (const CHAR16 *name, const EFI_GUID *guid)
{
  for (size_t i = 0; i < 8; ++i) {
    if (gVars[i].present && wstr_eq(gVars[i].name, name) && guid_eq(&gVars[i].guid, guid)) {
      return &gVars[i];
    }
  }
  return NULL;
}

static void nvram_seed (const CHAR16 *name, const EFI_GUID *guid, UINT32 attrs, const UINT8 *data, UINTN size)
{
  MockNvramVar *v = nvram_find(name, guid);
  if (!v) {
    for (size_t i = 0; i < 8; ++i) {
      if (!gVars[i].present) {
        v = &gVars[i];
        break;
      }
    }
  }
  assert(v != NULL);
  v->present = true;
  size_t n = 0;
  while (name[n] && n < 63) {
    v->name[n] = name[n];
    n++;
  }
  v->name[n] = 0;
  v->guid  = *guid;
  v->attrs = attrs;
  assert(size <= sizeof(v->data));
  memcpy(v->data, data, (size_t)size);
  v->size = size;
}

static EFI_STATUS EFIAPI mock_get_variable (
  IN     CHAR16    *VariableName,
  IN     EFI_GUID  *VendorGuid,
  OUT    UINT32    *Attributes OPTIONAL,
  IN OUT UINTN     *DataSize,
  OUT    VOID      *Data OPTIONAL
  )
{
  if (!VariableName || !VendorGuid || !DataSize) {
    return EFI_INVALID_PARAMETER;
  }
  MockNvramVar *v = nvram_find(VariableName, VendorGuid);
  if (!v) {
    return EFI_NOT_FOUND;
  }
  if (Attributes) {
    *Attributes = v->attrs;
  }
  if (*DataSize < v->size) {
    *DataSize = v->size;
    return EFI_BUFFER_TOO_SMALL;
  }
  *DataSize = v->size;
  if (Data && v->size > 0u) {
    memcpy(Data, v->data, (size_t)v->size);
  }
  return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_set_variable (
  IN CHAR16    *VariableName,
  IN EFI_GUID  *VendorGuid,
  IN UINT32    Attributes,
  IN UINTN     DataSize,
  IN VOID      *Data
  )
{
  if (!VariableName || !VendorGuid) {
    return EFI_INVALID_PARAMETER;
  }
  assert(Attributes == (EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS));
  nvram_seed(VariableName, VendorGuid, Attributes, (const UINT8 *)Data, DataSize);
  MockNvramVar *v = nvram_find(VariableName, VendorGuid);
  assert(v != NULL);
  v->writes++;
  return EFI_SUCCESS;
}

/* Mock GOP with strict Content-bounds Blt auditor */
typedef struct {
  UNIXNU_PLUGIN_RECT  expected_content;
  uint64_t            blt_calls;
  uint64_t            oob_calls;
  uint64_t            bad_op_calls;
} MockGopAudit;

static MockGopAudit gGopAudit;

static EFI_STATUS EFIAPI mock_gop_blt (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL       *This,
  IN OUT EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *BltBuffer OPTIONAL,
  IN EFI_GRAPHICS_OUTPUT_BLT_OPERATION  BltOperation,
  IN UINTN                              SourceX,
  IN UINTN                              SourceY,
  IN UINTN                              DestinationX,
  IN UINTN                              DestinationY,
  IN UINTN                              Width,
  IN UINTN                              Height,
  IN UINTN                              Delta OPTIONAL
  )
{
  (void)This;
  (void)SourceX;
  (void)SourceY;
  (void)Delta;
  assert(BltBuffer != NULL);
  gGopAudit.blt_calls++;
  if (BltOperation != EfiBltVideoFill) {
    gGopAudit.bad_op_calls++;
  }
  const UNIXNU_PLUGIN_RECT *c = &gGopAudit.expected_content;
  if (Width == 0u || Height == 0u ||
      DestinationX < c->X ||
      DestinationY < c->Y ||
      (DestinationX + Width) > ((UINTN)c->X + (UINTN)c->Width) ||
      (DestinationY + Height) > ((UINTN)c->Y + (UINTN)c->Height))
  {
    gGopAudit.oob_calls++;
  }
  return EFI_SUCCESS;
}

/* Mock scripted event queue: drives WaitForEvent, ReadKeyStroke, AbsPtr->GetState */
typedef enum {
  MockEvTimer = 0,
  MockEvKey   = 1,
  MockEvTouch = 2
} MockEventKind;

typedef struct {
  MockEventKind               kind;
  EFI_INPUT_KEY               key;
  EFI_ABSOLUTE_POINTER_STATE  touch;
} MockStep;

static MockStep gSteps[64];
static size_t   gStepCount = 0;
static size_t   gStepIdx   = 0;
static bool     gHasKey    = false;
static EFI_INPUT_KEY gPendingKey;
static bool     gHasTouch  = false;
static EFI_ABSOLUTE_POINTER_STATE gPendingTouch;

static int      gTimerDummy = 1;
static int      gKeyDummy   = 2;
static int      gTouchDummy = 3;
static uint32_t gTimerCreates = 0;
static uint32_t gTimerCloses  = 0;

static void script_reset (void)
{
  memset(gSteps, 0, sizeof(gSteps));
  gStepCount = 0;
  gStepIdx   = 0;
  gHasKey    = false;
  gHasTouch  = false;
}

static void script_push_key (UINT16 scan, CHAR16 ch)
{
  assert(gStepCount < 64);
  gSteps[gStepCount].kind            = MockEvKey;
  gSteps[gStepCount].key.ScanCode    = scan;
  gSteps[gStepCount].key.UnicodeChar = ch;
  gStepCount++;
}

static void script_push_touch (UINT64 x, UINT64 y, UINT32 buttons)
{
  assert(gStepCount < 64);
  gSteps[gStepCount].kind                = MockEvTouch;
  gSteps[gStepCount].touch.CurrentX      = x;
  gSteps[gStepCount].touch.CurrentY      = y;
  gSteps[gStepCount].touch.CurrentZ      = (buttons != 0u) ? 1u : 0u;
  gSteps[gStepCount].touch.ActiveButtons = buttons;
  gStepCount++;
}

static void script_push_timer (void)
{
  assert(gStepCount < 64);
  gSteps[gStepCount].kind = MockEvTimer;
  gStepCount++;
}

static EFI_STATUS EFIAPI mock_read_key (
  IN  EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  OUT EFI_INPUT_KEY                   *Key
  )
{
  (void)This;
  if (!gHasKey) {
    return EFI_NOT_READY;
  }
  *Key    = gPendingKey;
  gHasKey = false;
  return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_abs_reset (IN EFI_ABSOLUTE_POINTER_PROTOCOL *This, IN BOOLEAN Ext)
{
  (void)This;
  (void)Ext;
  return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_abs_get_state (
  IN  EFI_ABSOLUTE_POINTER_PROTOCOL  *This,
  OUT EFI_ABSOLUTE_POINTER_STATE     *State
  )
{
  (void)This;
  if (!gHasTouch) {
    return EFI_NOT_READY;
  }
  *State    = gPendingTouch;
  gHasTouch = false;
  return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_create_event (
  IN  UINT32            Type,
  IN  EFI_TPL           NotifyTpl,
  IN  EFI_EVENT_NOTIFY  NotifyFunction OPTIONAL,
  IN  VOID              *NotifyContext OPTIONAL,
  OUT EFI_EVENT         *Event
  )
{
  (void)Type;
  (void)NotifyTpl;
  (void)NotifyFunction;
  (void)NotifyContext;
  gTimerCreates++;
  *Event = &gTimerDummy;
  return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_set_timer (IN EFI_EVENT Event, IN EFI_TIMER_DELAY Type, IN UINT64 TriggerTime)
{
  (void)Event;
  (void)Type;
  (void)TriggerTime;
  return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_close_event (IN EFI_EVENT Event)
{
  assert(Event == &gTimerDummy);
  gTimerCloses++;
  return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_wait_for_event (
  IN  UINTN      NumberOfEvents,
  IN  EFI_EVENT  *Event,
  OUT UINTN      *Index
  )
{
  if (gStepIdx >= gStepCount) {
    return EFI_NOT_READY;
  }
  const MockStep *s = &gSteps[gStepIdx++];
  if (s->kind == MockEvKey) {
    gPendingKey = s->key;
    gHasKey     = true;
    for (UINTN i = 0; i < NumberOfEvents; ++i) {
      if (Event[i] == &gKeyDummy) {
        *Index = i;
        return EFI_SUCCESS;
      }
    }
    *Index = 0;
    return EFI_SUCCESS;
  }
  if (s->kind == MockEvTouch) {
    gPendingTouch = s->touch;
    gHasTouch     = true;
    for (UINTN i = 0; i < NumberOfEvents; ++i) {
      if (Event[i] == &gTouchDummy) {
        *Index = i;
        return EFI_SUCCESS;
      }
    }
    *Index = 0;
    return EFI_SUCCESS;
  }
  *Index = 0;
  return EFI_SUCCESS;
}

static UNIXNU_MENU_PLUGIN_PROTOCOL *gInstalledPlugin = NULL;
static EFI_HANDLE                   gInstalledHandle = NULL;
static EFI_GUID                     gInstalledGuid;
static EFI_ABSOLUTE_POINTER_PROTOCOL *gActiveAbsPtr  = NULL;

static EFI_STATUS EFIAPI mock_install_protocol (
  IN OUT EFI_HANDLE          *Handle,
  IN     EFI_GUID            *Protocol,
  IN     EFI_INTERFACE_TYPE  InterfaceType,
  IN     VOID                *Interface
  )
{
  assert(Handle != NULL && Protocol != NULL && Interface != NULL);
  assert(InterfaceType == EFI_NATIVE_INTERFACE);
  gInstalledHandle = *Handle;
  gInstalledGuid   = *Protocol;
  gInstalledPlugin = (UNIXNU_MENU_PLUGIN_PROTOCOL *)Interface;
  return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_locate_protocol (
  IN  EFI_GUID  *Protocol,
  IN  VOID      *Registration OPTIONAL,
  OUT VOID      **Interface
  )
{
  (void)Registration;
  if (guid_eq(Protocol, &gEfiAbsolutePointerProtocolGuid) && gActiveAbsPtr != NULL) {
    *Interface = gActiveAbsPtr;
    return EFI_SUCCESS;
  }
  *Interface = NULL;
  return EFI_NOT_FOUND;
}

/* Mock DrawStatus recorder */
static CHAR16   gLastStatusLine0[256];
static CHAR16   gLastStatusLine1[256];
static CHAR16   gFirstStatusLine0[256];
static uint32_t gStatusCalls = 0;
static uint32_t gStatusBadLines = 0;

static void status_reset (void)
{
  memset(gLastStatusLine0, 0, sizeof(gLastStatusLine0));
  memset(gLastStatusLine1, 0, sizeof(gLastStatusLine1));
  memset(gFirstStatusLine0, 0, sizeof(gFirstStatusLine0));
  gStatusCalls    = 0;
  gStatusBadLines = 0;
}

static VOID EFIAPI mock_draw_status (
  IN CONST UNIXNU_MENU_PLUGIN_PROTOCOL  *This,
  IN UINTN                              Line,
  IN CONST CHAR16                       *Text
  )
{
  assert(This != NULL && Text != NULL);
  gStatusCalls++;
  if (Line > 1u) {
    gStatusBadLines++;
    return;
  }
  CHAR16 *dst = (Line == 0u) ? gLastStatusLine0 : gLastStatusLine1;
  size_t n = 0;
  while (Text[n] && n < 255) {
    dst[n] = Text[n];
    n++;
  }
  dst[n] = 0;
  if (Line == 0u && gFirstStatusLine0[0] == 0) {
    memcpy(gFirstStatusLine0, dst, sizeof(gFirstStatusLine0));
  }
}

static bool wstr_contains (const CHAR16 *haystack, const CHAR16 *needle)
{
  const size_t nlen = (size_t)StrLen(needle);
  if (nlen == 0u) return true;
  for (size_t i = 0; haystack[i] != 0; ++i) {
    size_t j = 0;
    while (j < nlen && haystack[i + j] == needle[j]) {
      j++;
    }
    if (j == nlen) return true;
  }
  return false;
}

static UINT64 px_to_abs (UINT32 px, UINT32 screen_dim, UINT64 max_abs)
{
  return (((UINT64)px * max_abs) + (screen_dim / 2u)) / (UINT64)screen_dim;
}

static void assert_dual_nvram_consistent (LiuqinBootGuardRecord *out_rec)
{
  MockNvramVar *va = nvram_find(L"LiuqinBootGuardA", &gLiuqinBootGuardVarGuid);
  MockNvramVar *vb = nvram_find(L"LiuqinBootGuardB", &gLiuqinBootGuardVarGuid);
  assert(va != NULL && vb != NULL);
  assert(va->size == LIUQIN_BOOT_GUARD_RECORD_BYTES);
  assert(vb->size == LIUQIN_BOOT_GUARD_RECORD_BYTES);
  assert(memcmp(va->data, vb->data, LIUQIN_BOOT_GUARD_RECORD_BYTES) == 0);
  LiuqinBootGuardRecord ra, rb;
  assert(liuqin_boot_guard_deserialize(va->data, va->size, &ra) == LIUQIN_GUARD_OK);
  assert(liuqin_boot_guard_deserialize(vb->data, vb->size, &rb) == LIUQIN_GUARD_OK);
  assert(ra.boot_sequence == rb.boot_sequence && ra.crc32 == rb.crc32);
  if (out_rec) {
    *out_rec = ra;
  }
}

/* -------------------------------------------------------------------------
 * Test cases
 * ------------------------------------------------------------------------- */

static void test_touch_coordinate_mapping (void)
{
  EFI_ABSOLUTE_POINTER_MODE mode = { 0, 0, 0, 65535ULL, 65535ULL, 1ULL, 0 };
  EFI_ABSOLUTE_POINTER_PROTOCOL abs_p = { mock_abs_reset, mock_abs_get_state, &gTouchDummy, &mode };
  EFI_ABSOLUTE_POINTER_STATE st = { 32768ULL, 32768ULL, 1ULL, EFI_ABSP_TouchActive };
  UINT32 sx = 0, sy = 0;

  assert(LiuqinMapTouchToScreen(&abs_p, &st, 1800u, 2880u, &sx, &sy));
  assert(sx >= 899u && sx <= 901u && sy >= 1439u && sy <= 1441u);

  /* Clamping at min/max edges */
  st.CurrentX = 0ULL; st.CurrentY = 999999ULL;
  assert(LiuqinMapTouchToScreen(&abs_p, &st, 1800u, 2880u, &sx, &sy));
  assert(sx == 0u && sy == 2879u);

  /* Large >32-bit range (no 64-bit multiplication overflow) */
  mode.AbsoluteMinX = 0x100000000ULL;
  mode.AbsoluteMaxX = 0x300000000ULL;
  mode.AbsoluteMinY = 0x100000000ULL;
  mode.AbsoluteMaxY = 0x300000000ULL;
  st.CurrentX = 0x200000000ULL;
  st.CurrentY = 0x200000000ULL;
  assert(LiuqinMapTouchToScreen(&abs_p, &st, 2880u, 1800u, &sx, &sy));
  assert(sx == 1440u && sy == 900u);

  /* Mode == NULL fallback */
  abs_p.Mode = NULL;
  st.CurrentX = 500u; st.CurrentY = 5000u;
  assert(LiuqinMapTouchToScreen(&abs_p, &st, 1800u, 2880u, &sx, &sy));
  assert(sx == 500u && sy == 2879u);

  /* Invalid zero screen dims */
  assert(!LiuqinMapTouchToScreen(&abs_p, &st, 0u, 2880u, &sx, &sy));
  assert(!LiuqinMapTouchToScreen(NULL, &st, 1800u, 2880u, &sx, &sy));
}

int main (void)
{
  EFI_SIMPLE_TEXT_INPUT_PROTOCOL con_in = { NULL, mock_read_key, &gKeyDummy };
  EFI_BOOT_SERVICES bs = {
    mock_create_event,
    mock_set_timer,
    mock_wait_for_event,
    mock_close_event,
    mock_install_protocol,
    mock_locate_protocol
  };
  EFI_RUNTIME_SERVICES rt = {
    mock_get_variable,
    mock_set_variable
  };
  EFI_SYSTEM_TABLE st = { &con_in, &rt, &bs };

  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION gop_info = { 0, 1800u, 2880u };
  EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE gop_mode = { 1u, 0u, &gop_info, sizeof(gop_info), 0xB8000000ULL, 0x02B00000u };
  EFI_GRAPHICS_OUTPUT_PROTOCOL gop = { NULL, NULL, mock_gop_blt, &gop_mode };

  EFI_ABSOLUTE_POINTER_MODE abs_mode = { 0, 0, 0, 65535ULL, 65535ULL, 1ULL, 0 };
  EFI_ABSOLUTE_POINTER_PROTOCOL abs_ptr = { mock_abs_reset, mock_abs_get_state, &gTouchDummy, &abs_mode };

  int fake_image_tag = 0x55;
  EFI_HANDLE fake_handle = &fake_image_tag;

  /* 1. Entry point error guard & clean protocol installation */
  gBS = NULL; gRT = NULL; gST = NULL;
  assert(LiuqinBootGuardDxeEntryPoint(fake_handle, &st) == EFI_NOT_READY);

  gBS = &bs; gRT = &rt; gST = &st;
  assert(LiuqinBootGuardDxeEntryPoint(fake_handle, &st) == EFI_SUCCESS);
  assert(gInstalledPlugin != NULL);
  assert(gInstalledHandle == fake_handle);
  assert(guid_eq(&gInstalledGuid, &gUniXNUMenuPluginProtocolGuid));
  assert(gInstalledPlugin->Signature == UNIXNU_MENU_PLUGIN_PROTOCOL_SIGNATURE);
  assert(gInstalledPlugin->Version == UNIXNU_MENU_PLUGIN_PROTOCOL_VERSION);
  assert(gInstalledPlugin->Title != NULL && wstr_eq(gInstalledPlugin->Title, L"Liuqin Boot Guard & Multi-Boot"));
  assert(gInstalledPlugin->Run != NULL);

  /* Parameter validation on PluginRun */
  UNIXNU_PLUGIN_RECT bad_rect = { 0, 0, 0, 100 };
  assert(gInstalledPlugin->Run(gInstalledPlugin, NULL, &bad_rect, mock_draw_status) == EFI_INVALID_PARAMETER);
  assert(gInstalledPlugin->Run(gInstalledPlugin, &gop, NULL, mock_draw_status) == EFI_INVALID_PARAMETER);
  assert(gInstalledPlugin->Run(gInstalledPlugin, &gop, &bad_rect, mock_draw_status) == EFI_INVALID_PARAMETER);

  test_touch_coordinate_mapping();

  /* -----------------------------------------------------------------------
   * 2. Scenario A (Portrait 1800x2880):
   *    Corrupted Copy A + Valid Copy B (dual-copy recovery),
   *    Volume-key navigation + Safe Mode & touch-fw toggles + touch pill
   *    debounce + touch hit-test on Button 3 (Reset 3-Strike Counter / Back)
   * ----------------------------------------------------------------------- */
  nvram_reset();
  script_reset();
  status_reset();
  gActiveAbsPtr = &abs_ptr;

  LiuqinBootGuardRecord seed;
  liuqin_boot_guard_init(&seed);
  seed.default_target         = (lq_u8_t)LIUQIN_BOOT_TARGET_MACOS;
  seed.active_slot            = (lq_u8_t)LIUQIN_BOOT_SLOT_B;
  seed.boot_attempts          = 3u;
  seed.max_attempts           = 3u;
  seed.last_known_good_target = (lq_u8_t)LIUQIN_BOOT_TARGET_MACOS;
  seed.last_known_good_slot   = (lq_u8_t)LIUQIN_BOOT_SLOT_A;
  seed.fallback_reason        = (lq_u8_t)LIUQIN_FALLBACK_STRIKE_ANDROID;
  seed.slot_health_mask       = LIUQIN_SLOT_HEALTH_A;
  seed.flags                  = LIUQIN_BOOT_FLAG_PLATFORM_SLEEP | LIUQIN_BOOT_FLAG_FORCE_MENU;
  seed.boot_sequence          = 7ULL;

  UINT8 raw_b[LIUQIN_BOOT_GUARD_RECORD_BYTES];
  UINT8 corrupt_a[LIUQIN_BOOT_GUARD_RECORD_BYTES];
  assert(liuqin_boot_guard_serialize(&seed, raw_b, sizeof(raw_b)) == LIUQIN_GUARD_OK);
  memcpy(corrupt_a, raw_b, sizeof(corrupt_a));
  corrupt_a[17] ^= 0xFFu; /* Corrupt Copy A payload -> CRC mismatch */

  const UINT32 nv_attr = EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS;
  nvram_seed(L"LiuqinBootGuardA", &gLiuqinBootGuardVarGuid, nv_attr, corrupt_a, sizeof(corrupt_a));
  nvram_seed(L"LiuqinBootGuardB", &gLiuqinBootGuardVarGuid, nv_attr, raw_b, sizeof(raw_b));

  UNIXNU_PLUGIN_RECT portrait_content = { 0u, 520u, 1800u, 1960u };
  memset(&gGopAudit, 0, sizeof(gGopAudit));
  gGopAudit.expected_content = portrait_content;

  LiuqinStage0Layout layout;
  LIUQIN_LOCAL_RECT  pills[4];
  LiuqinComputeMenuGeometry(&portrait_content, &layout, pills);
  assert(!layout.is_landscape);
  assert(pills[1].Width > 0u && pills[2].Width > 0u);

  /* Script: Vol Down, Vol Up, Vol Up (wrap), 's' (Safe Mode ON), 't' (touch-fw=1),
     touch Pill 1 (VERB ON), touch-hold Pill 2 twice (SLEEP->0 once via debounce),
     release, then touch Button 3 (Reset 3-Strike Counter / Back) */
  script_push_key(SCAN_DOWN, 0);
  script_push_key(SCAN_UP, 0);
  script_push_key(SCAN_UP, 0);
  script_push_key(SCAN_NULL, L's');
  script_push_key(SCAN_NULL, L't');
  script_push_timer();

  UINT32 p1_sx = portrait_content.X + pills[1].X + pills[1].Width / 2u;
  UINT32 p1_sy = portrait_content.Y + pills[1].Y + pills[1].Height / 2u;
  script_push_touch(px_to_abs(p1_sx, 1800u, 65535ULL), px_to_abs(p1_sy, 2880u, 65535ULL), EFI_ABSP_TouchActive);
  script_push_touch(px_to_abs(p1_sx, 1800u, 65535ULL), px_to_abs(p1_sy, 2880u, 65535ULL), 0u);

  UINT32 p2_sx = portrait_content.X + pills[2].X + pills[2].Width / 2u;
  UINT32 p2_sy = portrait_content.Y + pills[2].Y + pills[2].Height / 2u;
  script_push_touch(px_to_abs(p2_sx, 1800u, 65535ULL), px_to_abs(p2_sy, 2880u, 65535ULL), EFI_ABSP_TouchActive);
  script_push_touch(px_to_abs(p2_sx, 1800u, 65535ULL), px_to_abs(p2_sy, 2880u, 65535ULL), EFI_ABSP_TouchActive); /* held -> debounced */
  script_push_touch(px_to_abs(p2_sx, 1800u, 65535ULL), px_to_abs(p2_sy, 2880u, 65535ULL), 0u);

  UINT32 b3_sx = portrait_content.X + layout.buttons[3].x + layout.buttons[3].width / 2u;
  UINT32 b3_sy = portrait_content.Y + layout.buttons[3].y + layout.buttons[3].height / 2u;
  script_push_touch(px_to_abs(b3_sx, 1800u, 65535ULL), px_to_abs(b3_sy, 2880u, 65535ULL), EFI_ABSP_TouchActive);

  assert(gInstalledPlugin->Run(gInstalledPlugin, &gop, &portrait_content, mock_draw_status) == EFI_SUCCESS);
  assert(gTimerCreates == gTimerCloses);
  assert(gGopAudit.blt_calls > 500u);
  assert(gGopAudit.oob_calls == 0u);
  assert(gGopAudit.bad_op_calls == 0u);
  assert(gStatusCalls >= 4u && gStatusBadLines == 0u);
  assert(wstr_contains(gFirstStatusLine0, L"Copy B"));
  assert(wstr_contains(gLastStatusLine0, L"reset"));

  LiuqinBootGuardRecord persisted;
  assert_dual_nvram_consistent(&persisted);
  assert(persisted.active_slot == LIUQIN_BOOT_SLOT_B);
  assert(persisted.boot_attempts == 0u);
  assert(persisted.fallback_reason == LIUQIN_FALLBACK_NONE);
  assert(persisted.slot_health_mask == (LIUQIN_SLOT_HEALTH_A | LIUQIN_SLOT_HEALTH_B));
  assert(persisted.flags == (LIUQIN_BOOT_FLAG_SAFE_MODE |
                             LIUQIN_BOOT_FLAG_VERBOSE |
                             LIUQIN_BOOT_FLAG_TOUCH_FW_VALID |
                             LIUQIN_BOOT_FLAG_TOUCH_FW_TIANMA));
  assert(persisted.boot_sequence == 12ULL);

  /* -----------------------------------------------------------------------
   * 3. Scenario B (Landscape 2880x1800 + Compact <640x480 viewport):
   *    Confirm macOS Safe Mode via Power key (SCAN_SUSPEND), then switch back
   *    to macOS 27.3 via touch hit-test in compact viewport.
   * ----------------------------------------------------------------------- */
  gop_info.HorizontalResolution = 2880u;
  gop_info.VerticalResolution   = 1800u;
  UNIXNU_PLUGIN_RECT landscape_content = { 0u, 260u, 2880u, 1280u };
  memset(&gGopAudit, 0, sizeof(gGopAudit));
  gGopAudit.expected_content = landscape_content;
  script_reset();
  status_reset();

  /* Current default_target is MACOS (0): Down -> 1 (Android), Down -> 2 (Safe Mode), Power -> Confirm */
  script_push_key(SCAN_DOWN, 0);
  script_push_key(SCAN_DOWN, 0);
  script_push_key(SCAN_SUSPEND, 0);

  assert(gInstalledPlugin->Run(gInstalledPlugin, &gop, &landscape_content, mock_draw_status) == EFI_SUCCESS);
  assert(gTimerCreates == gTimerCloses);
  assert(gGopAudit.blt_calls > 300u && gGopAudit.oob_calls == 0u && gGopAudit.bad_op_calls == 0u);
  assert(gStatusBadLines == 0u);

  assert_dual_nvram_consistent(&persisted);
  assert(persisted.default_target == LIUQIN_BOOT_TARGET_MACOS_SAFE_MODE);
  assert((persisted.flags & LIUQIN_BOOT_FLAG_SAFE_MODE) != 0u);
  assert((persisted.flags & LIUQIN_BOOT_FLAG_VERBOSE) != 0u);
  assert((persisted.flags & LIUQIN_BOOT_FLAG_PLATFORM_SLEEP) == 0u);
  assert((persisted.flags & LIUQIN_BOOT_FLAG_TOUCH_FW_TIANMA) != 0u);
  assert(persisted.fallback_reason == LIUQIN_FALLBACK_USER_SAFE_MODE);
  assert(persisted.boot_sequence == 13ULL);

  /* Compact viewport (<640x480) fallback layout + touch tap on Button 0 (macOS 27.3) */
  gop_info.HorizontalResolution = 600u;
  gop_info.VerticalResolution   = 400u;
  UNIXNU_PLUGIN_RECT compact_content = { 24u, 36u, 480u, 320u };
  memset(&gGopAudit, 0, sizeof(gGopAudit));
  gGopAudit.expected_content = compact_content;
  LiuqinComputeMenuGeometry(&compact_content, &layout, pills);
  script_reset();
  status_reset();

  UINT32 b0_sx = compact_content.X + layout.buttons[0].x + layout.buttons[0].width / 2u;
  UINT32 b0_sy = compact_content.Y + layout.buttons[0].y + layout.buttons[0].height / 2u;
  script_push_touch(px_to_abs(b0_sx, 600u, 65535ULL), px_to_abs(b0_sy, 400u, 65535ULL), EFI_ABSP_TouchActive);

  assert(gInstalledPlugin->Run(gInstalledPlugin, &gop, &compact_content, mock_draw_status) == EFI_SUCCESS);
  assert(gGopAudit.blt_calls > 100u && gGopAudit.oob_calls == 0u && gGopAudit.bad_op_calls == 0u);
  assert_dual_nvram_consistent(&persisted);
  assert(persisted.default_target == LIUQIN_BOOT_TARGET_MACOS);
  assert((persisted.flags & LIUQIN_BOOT_FLAG_SAFE_MODE) == 0u);
  assert((persisted.flags & LIUQIN_BOOT_FLAG_TOUCH_FW_TIANMA) != 0u);
  assert(persisted.boot_sequence == 14ULL);

  /* -----------------------------------------------------------------------
   * 4. Scenario C: Both copies corrupt + NO AbsolutePointer protocol +
   *    'r' strike reset + 'a' slot toggle + Esc clean exit
   * ----------------------------------------------------------------------- */
  nvram_reset();
  script_reset();
  status_reset();
  gActiveAbsPtr = NULL;

  UINT8 garbage[LIUQIN_BOOT_GUARD_RECORD_BYTES];
  memset(garbage, 0xEE, sizeof(garbage));
  nvram_seed(L"LiuqinBootGuardA", &gLiuqinBootGuardVarGuid, nv_attr, garbage, sizeof(garbage));
  nvram_seed(L"LiuqinBootGuardB", &gLiuqinBootGuardVarGuid, nv_attr, garbage, sizeof(garbage));

  gop_info.HorizontalResolution = 1800u;
  gop_info.VerticalResolution   = 2880u;
  memset(&gGopAudit, 0, sizeof(gGopAudit));
  gGopAudit.expected_content = portrait_content;

  script_push_key(SCAN_NULL, L'r');
  script_push_key(SCAN_NULL, L'a');
  script_push_key(SCAN_ESC, 0);

  assert(gInstalledPlugin->Run(gInstalledPlugin, &gop, &portrait_content, mock_draw_status) == EFI_SUCCESS);
  assert(gTimerCreates == gTimerCloses);
  assert(gGopAudit.oob_calls == 0u && gGopAudit.bad_op_calls == 0u && gStatusBadLines == 0u);
  assert(wstr_contains(gFirstStatusLine0, L"corrupt"));

  assert_dual_nvram_consistent(&persisted);
  assert(persisted.active_slot == LIUQIN_BOOT_SLOT_B);
  assert(persisted.boot_attempts == 0u);
  assert(persisted.fallback_reason == LIUQIN_FALLBACK_NONE);
  assert((persisted.flags & LIUQIN_BOOT_FLAG_FORCE_MENU) == 0u);
  assert(persisted.boot_sequence == 3ULL);

  puts("PASS [DXE Host ASAN/UBSAN]: entry point, dual-copy recovery, clipped GOP Blt, keys/touch, NVRAM persistence");
  return 0;
}
'''


def run_clangpdb_aarch64_compile_check() -> None:
    clang = shutil.which('clang')
    assert clang is not None, 'clang compiler required'
    with tempfile.TemporaryDirectory(prefix='liuqin-dxe-clangpdb-') as td:
        tmp = Path(td)
        inc_dir = tmp / 'edk2-inc'
        write_edk2_stub_headers(inc_dir, wchar_char16=False)
        obj = tmp / 'LiuqinBootGuardDxe.obj'
        cmd = [
            clang,
            '-target', 'aarch64-unknown-windows',
            '-ffreestanding',
            '-fno-builtin',
            '-mno-implicit-float',
            '-mstrict-align',
            '-DLIUQIN_BOOT_GUARD_EDK2',
            '-Wall',
            '-Wextra',
            '-Werror',
            '-Wstrict-prototypes',
            '-Wmissing-prototypes',
            '-Wcast-qual',
            '-Wundef',
            '-Wshadow',
            f'-I{UNIXNU_INC}',
            f'-I{inc_dir}',
            '-c',
            str(DXE_C),
            '-o',
            str(obj),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            raise AssertionError(f'CLANGPDB AARCH64 compile failed:\n{res.stderr}\n{res.stdout}')
        assert obj.is_file() and obj.stat().st_size > 0
    print('PASS [CLANGPDB AARCH64]: LiuqinBootGuardDxe.c compiled cleanly (-mno-implicit-float -Wall -Wextra -Werror)')


def run_host_asan_suite(compiler_name: str) -> None:
    compiler = shutil.which(compiler_name)
    assert compiler is not None, f'Required C compiler not found: {compiler_name}'
    with tempfile.TemporaryDirectory(prefix=f'liuqin-dxe-host-{compiler_name}-') as td:
        tmp = Path(td)
        inc_dir = tmp / 'host-inc'
        write_edk2_stub_headers(inc_dir, wchar_char16=True)
        harness = tmp / 'test_harness.c'
        harness.write_text(HOST_HARNESS_C, encoding='utf-8')
        exe = tmp / 'test_dxe'
        base_flags = [
            compiler,
            '-DLIUQIN_DXE_HOST_TEST',
            '-DLIUQIN_BOOT_GUARD_EDK2',
            '-std=c11',
            '-Wall',
            '-Wextra',
            '-Werror',
            '-fno-omit-frame-pointer',
            f'-I{UNIXNU_INC}',
            f'-I{ROOT / "boot/menu"}',
            f'-I{inc_dir}',
        ]
        san_cmd = [
            *base_flags,
            '-fsanitize=address,undefined',
            str(DXE_C),
            str(harness),
            '-o',
            str(exe),
        ]
        res = subprocess.run(san_cmd, capture_output=True, text=True)
        mode_note = 'ASAN+UBSAN'
        if res.returncode != 0:
            missing_clang_rt = (
                compiler_name == 'clang'
                and ('libclang_rt.asan' in res.stderr or 'libclang_rt.ubsan' in res.stderr)
            )
            if not missing_clang_rt:
                raise AssertionError(f'{compiler_name} compile failed:\n{res.stderr}\n{res.stdout}')
            # Minimal Ubuntu CI images (apt --no-install-recommends clang) omit libclang-rt-dev.
            # Still verify clang compiles LiuqinBootGuardDxe.c with -fsanitize=address,undefined -Werror,
            # then link and execute the full clang-compiled binary.
            obj_res = subprocess.run(
                [
                    *base_flags,
                    '-fsanitize=address,undefined',
                    '-c',
                    str(DXE_C),
                    '-o',
                    str(tmp / 'LiuqinBootGuardDxe.san.o'),
                ],
                capture_output=True,
                text=True,
            )
            if obj_res.returncode != 0:
                raise AssertionError(f'clang ASAN/UBSAN compile check failed:\n{obj_res.stderr}\n{obj_res.stdout}')
            link_res = subprocess.run(
                [*base_flags, str(DXE_C), str(harness), '-o', str(exe)],
                capture_output=True,
                text=True,
            )
            if link_res.returncode != 0:
                raise AssertionError(f'clang link failed:\n{link_res.stderr}\n{link_res.stdout}')
            mode_note = 'ASAN/UBSAN-compile + exec'

        run_res = subprocess.run([str(exe)], capture_output=True, text=True)
        if run_res.returncode != 0:
            raise AssertionError(f'{compiler_name} ({mode_note}) run failed:\n{run_res.stderr}\n{run_res.stdout}')
        print(f'PASS [{compiler_name} {mode_note}]: {run_res.stdout.strip()}')


def main() -> int:
    validate_inf_and_hygiene()
    run_clangpdb_aarch64_compile_check()
    for comp in ('cc', 'clang'):
        run_host_asan_suite(comp)
    print('PASS: LiuqinBootGuardDxe INF, CLANGPDB AARCH64 build, and cc/clang ASAN/UBSAN suite all passed')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
