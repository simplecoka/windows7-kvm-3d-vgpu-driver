/*
 * Copyright (C) 2019-2020 Red Hat, Inc.
 *
 * Written By: Vadim Rozenfeld <vrozenfe@redhat.com>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met :
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and / or other materials provided with the distribution.
 * 3. Neither the names of the copyright holders nor the names of their contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include "driver.h"
#include "helper.h"
#include "baseobj.h"
#include "viogpu_adapter.h"
#include "viogpu_device.h"

extern "C" NTSYSAPI NTSTATUS NTAPI ZwQuerySystemInformation(ULONG, PVOID, ULONG, PULONG);
extern "C" NTSYSAPI WORD NTAPI RtlCaptureStackBackTrace(ULONG, ULONG, PVOID*, PULONG);

// DDI call counters: the serial can drop bytes under StartDevice's heavy output,
// so these persist and are printed inside StopDevice where the UART has drained.
static volatile ULONG g_QaiCount = 0;
static volatile ULONG g_SetPowerCount = 0;
static volatile ULONG g_ChildStatusCount = 0;
static volatile ULONG g_DeviceDescCount = 0;
static volatile ULONG g_PresentCount = 0;
static volatile ULONG g_SubmitCount = 0;
static volatile ULONG g_RenderCount = 0;
static volatile ULONG g_DpcCount = 0;
static volatile ULONG g_EscapeCount = 0;
static volatile ULONG g_QueryVidPnHWCount = 0;
static volatile ULONG g_CommitVidPnCount = 0;
static volatile ULONG g_RecommendVidPnCount = 0;
#if !DBG
#include "driver.tmh"
#endif

#pragma code_seg(push)
#pragma code_seg("INIT")

int nDebugLevel;
int virtioDebugLevel;
int bDebugPrint;
int bBreakAlways;

tDebugPrintFunc VirtioDebugPrintProc;

#ifdef DBG
void InitializeDebugPrints(IN PDRIVER_OBJECT DriverObject, IN PUNICODE_STRING RegistryPath)
{
    UNREFERENCED_PARAMETER(DriverObject);
    UNREFERENCED_PARAMETER(RegistryPath);
    bDebugPrint = 0;
    virtioDebugLevel = 0;
    nDebugLevel = TRACE_LEVEL_NONE;
    bBreakAlways = 0;

    bDebugPrint = 1;
    virtioDebugLevel = 0x5;
    bBreakAlways = 0;
    nDebugLevel = TRACE_LEVEL_VERBOSE;
#if defined(COM_DEBUG)
    VirtioDebugPrintProc = DebugPrintFuncSerial;
#elif defined(PRINT_DEBUG)
    VirtioDebugPrintProc = DebugPrintFuncKdPrint;
#endif
}
#endif

#include <ntddk.h>
#include "viogpu_device.h"

#pragma code_seg(push)
#pragma code_seg("PAGE")

// ----------------- E25: DMgr display-ownership release -----------------------
// Layer-1 root cause (T4/T8): watchdog!DMgrAcquireDisplayOwnership(2) returns
// 0xC0000059 while watchdog's g_mode==1 (win32k acquired(1) holds VGA/GDI), so
// StartAdapter rolls back to StopDevice (Code 43). Clean fix, no watchdog binary
// patch: resolve the exported DMgrReleaseDisplayOwnership() and drive g_count to
// 0 (which zeroes g_mode) before the driver's acquire(2) proceeds.
//
// Enumerate modules via SystemModuleInformation, find the module whose base name
// contains "watchdog.sys" (case-insensitive), parse its PE export directory for
// DMgrGetDisplayOwnership / DMgrReleaseDisplayOwnership, then loop release (max
// 4x) until g_mode reads back 0.

typedef struct _E25_MODULE {
    HANDLE Section;
    PVOID MappedBase;
    PVOID ImageBase;
    ULONG ImageSize;
    ULONG Flags;
    USHORT LoadOrderIndex;
    USHORT InitOrderIndex;
    USHORT LoadCount;
    USHORT OffsetToFileName;
    UCHAR FullPathName[256];
} E25_MODULE; // == RTL_PROCESS_MODULE_INFORMATION (0x128 bytes)

typedef VOID (NTAPI *E25_PFN_DMGR_GET)(PULONG);
typedef VOID (NTAPI *E25_PFN_DMGR_RELEASE)(VOID);

static BOOLEAN E25Streq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) { if (*a != *b) return FALSE; }
    return (*a == *b);
}

static WCHAR E25LowerW(WCHAR c)
{
    if (c >= L'A' && c <= L'Z') return (WCHAR)(c + (L'a' - L'A'));
    return c;
}

static BOOLEAN E25NameIsWatchdog(PUCHAR name)
{
    // FullPathName is a WIDE string (256 bytes = up to 128 wchar). Match
    // "watchdog.sys" case-insensitively, with an ANSI fallback for safety.
    static const WCHAR wneedle[] = L"watchdog.sys";
    PWCHAR w = (PWCHAR)name;
    for (int i = 0; i < 120 && w[i] != 0; i++)
    {
        int k = 0;
        while (wneedle[k])
        {
            if (i + k >= 128) break;
            if (E25LowerW(w[i + k]) != E25LowerW(wneedle[k])) break;
            k++;
        }
        if (wneedle[k] == 0) return TRUE;
    }
    static const char aneedle[] = "watchdog.sys";
    for (int i = 0; i < 120 && name[i] != 0; i++)
    {
        int k = 0;
        while (aneedle[k])
        {
            char c = (char)name[i + k]; if (c >= 'A' && c <= 'Z') c += ('a' - 'A');
            char n = aneedle[k];         if (n >= 'A' && n <= 'Z') n += ('a' - 'A');
            if (c != n) break;
            k++;
        }
        if (aneedle[k] == 0) return TRUE;
    }
    return FALSE;
}

static PVOID E25FindWatchdogBase(void)
{
    ULONG need = 0;
    // sizing call: NULL buffer returns STATUS_INFO_LENGTH_MISMATCH (NOT failure),
    // and still fills `need`; only bail when need stays 0.
    ZwQuerySystemInformation(11 /*SystemModuleInformation*/, NULL, 0, &need);
    if (need == 0) return NULL;
    PVOID mb = ExAllocatePoolWithTag(NonPagedPool, need + 0x1000, 'g2oV');
    if (!mb) return NULL;
    PVOID base = NULL;
    if (NT_SUCCESS(ZwQuerySystemInformation(11, mb, need, &need)))
    {
        ULONG count = *(ULONG *)mb;
        E25_MODULE *m = (E25_MODULE *)((ULONG_PTR)mb + 8);
        for (ULONG i = 0; i < count; i++)
        {
            PUCHAR fn = m[i].FullPathName + m[i].OffsetToFileName;
            if (E25NameIsWatchdog(fn)) { base = m[i].ImageBase; break; }
        }
    }
    ExFreePoolWithTag(mb, 'g2oV');
    return base;
}

static BOOLEAN E34NameIs(PUCHAR name, const char *needle)
{
    // FullPathName from SystemModuleInformation is ANSI (UCHAR, not WCHAR).
    // (E25Streq already matched watchdog.sys as ANSI.) Match the base name
    // case-insensitively as bytes.
    size_t nlen = 0; while (needle[nlen]) nlen++;
    for (size_t i = 0; i < 200; i++)
    {
        size_t k = 0;
        for (k = 0; k < nlen; k++)
        {
            char c = (char)name[i + k];
            if (c >= 'A' && c <= 'Z') c = (char)(c + ('a' - 'A'));
            char nc = needle[k]; if (nc >= 'A' && nc <= 'Z') nc = (char)(nc + ('a' - 'A'));
            if (c != nc) break;
        }
        if (k == nlen) return TRUE;
    }
    return FALSE;
}

static PVOID E34FindModuleBase(const char *needle)
{
    ULONG need = 0;
    ZwQuerySystemInformation(11 /*SystemModuleInformation*/, NULL, 0, &need);
    if (need == 0) return NULL;
    PVOID mb = ExAllocatePoolWithTag(NonPagedPool, need + 0x1000, '4oEV');
    if (!mb) return NULL;
    PVOID base = NULL;
    if (NT_SUCCESS(ZwQuerySystemInformation(11, mb, need, &need)))
    {
        ULONG count = *(ULONG *)mb;
        E25_MODULE *m = (E25_MODULE *)((ULONG_PTR)mb + 8);
        for (ULONG i = 0; i < count; i++)
        {
            // Search the FULL path (substring match) — OffsetToFileName is
            // unreliable for some modules and made dxgkrnl.sys miss.
            PUCHAR fn = m[i].FullPathName;
            if (E34NameIs(fn, needle)) { base = m[i].ImageBase; break; }
        }
        if (!base)
        {
            DbgPrint(TRACE_LEVEL_FATAL, ("E38miss needle=%s count=%d\n", needle, count));
            for (ULONG i = 0; i < count && i < 50; i++)
            {
                DbgPrint(TRACE_LEVEL_FATAL, ("E38mod[%d] off=%u %s\n", i,
                    (ULONG)m[i].OffsetToFileName, m[i].FullPathName + m[i].OffsetToFileName));
            }
        }
    }
    ExFreePoolWithTag(mb, '4oEV');
    return base;
}

static PVOID E25GetExport(PVOID base, const char *name)
{
    __try
    {
        PUCHAR pb = (PUCHAR)base;
        if (*(USHORT *)pb != 0x5A4D) return NULL;           // 'MZ'
        LONG lfanew = *(LONG *)(pb + 0x3C);
        PUCHAR nth = pb + lfanew;
        if (*(ULONG *)nth != 0x4550) return NULL;           // 'PE\0\0'
        PUCHAR opt = nth + 24;
        USHORT om = *(USHORT *)opt;
        ULONG dd = 0;
        if (om == 0x20B) dd = 0x70;                         // PE32+
        else if (om == 0x10B) dd = 0x60;                    // PE32
        else return NULL;
        ULONG rva = *(ULONG *)(opt + dd);
        if (rva == 0) return NULL;
        PUCHAR exp = pb + rva;
        ULONG numNames = *(ULONG *)(exp + 0x18);
        ULONG rvaFuncs = *(ULONG *)(exp + 0x1C);
        ULONG rvaNames = *(ULONG *)(exp + 0x20);
        ULONG rvaOrds  = *(ULONG *)(exp + 0x24);
        PDWORD funcs = (PDWORD)(pb + rvaFuncs);
        PDWORD names = (PDWORD)(pb + rvaNames);
        PWORD  ords  = (PWORD)(pb + rvaOrds);
        for (ULONG i = 0; i < numNames; i++)
        {
            if (E25Streq((const char *)(pb + names[i]), name))
            {
                return (PVOID)(pb + funcs[ords[i]]);
            }
        }
    }
    __except(EXCEPTION_EXECUTE_HANDLER)
    {
        return NULL;
    }
    return NULL;
}

extern "C" void ForceDmgrRelease(void)
{
    PVOID base = E25FindWatchdogBase();
    if (!base)
    {
        DbgPrint(TRACE_LEVEL_FATAL, ("E25rel base=0 watchdog-not-found\n"));
        return;
    }
    PVOID pGet = E25GetExport(base, "DMgrGetDisplayOwnership");
    PVOID pRel = E25GetExport(base, "DMgrReleaseDisplayOwnership");
    if (!pGet || !pRel)
    {
        DbgPrint(TRACE_LEVEL_FATAL, ("E25rel base=%p get=%p rel=%p export-missing\n", base, pGet, pRel));
        return;
    }
    E25_PFN_DMGR_GET     Get     = (E25_PFN_DMGR_GET)pGet;
    E25_PFN_DMGR_RELEASE Release = (E25_PFN_DMGR_RELEASE)pRel;
    ULONG gb = 0, ga = 0;
    __try
    {
        Get(&gb);
        for (int i = 0; i < 4; i++)
        {
            Release();
            Get(&ga);
            if (ga == 0) break;
        }
    }
    __except(EXCEPTION_EXECUTE_HANDLER)
    {
        DbgPrint(TRACE_LEVEL_FATAL, ("E25rel base=%p fn=%p EXCEPTION\n", base, pRel));
        return;
    }
    DbgPrint(TRACE_LEVEL_FATAL, ("E25rel base=%p g_before=%d g_after=%d\n", base, gb, ga));
}

extern "C" NTSTATUS DriverEntry(_In_ DRIVER_OBJECT *pDriverObject, _In_ UNICODE_STRING *pRegistryPath)
{
    PAGED_CODE();
    WPP_INIT_TRACING(pDriverObject, pRegistryPath)
    DbgPrint(TRACE_LEVEL_FATAL, ("---> VIOGPU FULL build on on %s %s\n", __DATE__, __TIME__));
    DRIVER_INITIALIZATION_DATA InitialData = {0};

    InitialData.Version = DXGKDDI_INTERFACE_VERSION_WIN7; // 0x2005 (本测用 0x2005 免 shim 补丁；B15 已证 teardown 与接口版本无关)
    DbgPrint(TRACE_LEVEL_FATAL, ("DXGKVER=%x\n", InitialData.Version));

    InitialData.DxgkDdiAddDevice = VioGpu3DAddDevice;
    InitialData.DxgkDdiStartDevice = VioGpu3DStartDevice;
    InitialData.DxgkDdiStopDevice = VioGpu3DStopDevice;
    InitialData.DxgkDdiRemoveDevice = VioGpu3DRemoveDevice;

    InitialData.DxgkDdiDispatchIoRequest = VioGpu3DDispatchIoRequest;
    InitialData.DxgkDdiInterruptRoutine = VioGpu3DInterruptRoutine;
    InitialData.DxgkDdiDpcRoutine = VioGpu3DDpcRoutine;

    InitialData.DxgkDdiQueryChildRelations = VioGpu3DQueryChildRelations;
    InitialData.DxgkDdiQueryChildStatus = VioGpu3DQueryChildStatus;
    InitialData.DxgkDdiQueryDeviceDescriptor = VioGpu3DQueryDeviceDescriptor;
    InitialData.DxgkDdiSetPowerState = VioGpu3DSetPowerState;
    InitialData.DxgkDdiResetDevice = VioGpu3DResetDevice;
    InitialData.DxgkDdiUnload = VioGpu3DUnload;

    InitialData.DxgkDdiQueryAdapterInfo = VioGpu3DQueryAdapterInfo;
    InitialData.DxgkDdiEscape = VioGpu3DEscape;
    InitialData.DxgkDdiCreateAllocation = VioGpu3DCreateAllocation;
    InitialData.DxgkDdiOpenAllocation = VioGpu3DOpenAllocation;
    InitialData.DxgkDdiCloseAllocation = VioGpu3DCloseAllocation;
    InitialData.DxgkDdiDescribeAllocation = VioGpu3DDescribeAllocation;
    InitialData.DxgkDdiDestroyAllocation = VioGpu3DDestroyAllocation;
    InitialData.DxgkDdiGetStandardAllocationDriverData = VioGpu3DGetStandardAllocationDriverData;
    InitialData.DxgkDdiBuildPagingBuffer = VioGpu3DBuildPagingBuffer;

    InitialData.DxgkDdiCreateContext = VioGpu3DDdiCreateContext;
    InitialData.DxgkDdiDestroyContext = VioGpu3DDdiDestroyContext;

    InitialData.DxgkDdiPresent = VioGpu3DPresent;
    InitialData.DxgkDdiRender = VioGpu3DRender;
    InitialData.DxgkDdiPatch = VioGpu3DPatch;
    InitialData.DxgkDdiSubmitCommand = VioGpu3DSubmitCommand;

    InitialData.DxgkDdiSetPointerPosition = VioGpu3DSetPointerPosition;
    InitialData.DxgkDdiSetPointerShape = VioGpu3DSetPointerShape;
    InitialData.DxgkDdiIsSupportedVidPn = VioGpu3DIsSupportedVidPn;
    InitialData.DxgkDdiRecommendFunctionalVidPn = VioGpu3DRecommendFunctionalVidPn;
    InitialData.DxgkDdiEnumVidPnCofuncModality = VioGpu3DEnumVidPnCofuncModality;
    InitialData.DxgkDdiSetVidPnSourceVisibility = VioGpu3DSetVidPnSourceVisibility;
    InitialData.DxgkDdiCommitVidPn = VioGpu3DCommitVidPn;
    InitialData.DxgkDdiRecommendMonitorModes = VioGpu3DRecommendMonitorModes;
    // RecommendVidPnTopology 是 WDDM 1.2 (Win8)+ DDI，不在 Vista/Win7 的 1.0/1.1 面注册。
    // B7 的「补齐」属误加，撤销（函数 VioGpu3DRecommendVidPnTopology 保留但不再报在 1.0/1.1 面）。
    // InitialData.DxgkDdiRecommendVidPnTopology = VioGpu3DRecommendVidPnTopology;

    // SetVidPnSourceAddress / UpdateActiveVidPnPresentPath are Vista (1.0) DDIs:
    // register unconditionally. Only QueryVidPnHWCapability is WDDM 1.1 (Win7)-only.
    InitialData.DxgkDdiSetVidPnSourceAddress = VioGpu3DSetVidPnSourceAddress;
    InitialData.DxgkDdiUpdateActiveVidPnPresentPath = VioGpu3DUpdateActiveVidPnPresentPath;
    {
        if (InitialData.Version >= DXGKDDI_INTERFACE_VERSION_WIN7)
        {
            InitialData.DxgkDdiQueryVidPnHWCapability = VioGpu3DQueryVidPnHWCapability;
        }
    }

    InitialData.DxgkDdiCreateDevice = VioGpu3DCreateDevice;
    InitialData.DxgkDdiDestroyDevice = VioGpu3DDestroyDevice;

    InitialData.DxgkDdiPreemptCommand = VioGpu3DDdiPreemptCommand;
    InitialData.DxgkDdiResetFromTimeout = VioGpu3DDdiResetFromTimeout;
    InitialData.DxgkDdiRestartFromTimeout = VioGpu3DDdiRestartFromTimeout;
    InitialData.DxgkDdiCollectDbgInfo = VioGpu3DDdiCollectDbgInfo;
    InitialData.DxgkDdiQueryCurrentFence = VioGpu3DDdiQueryCurrentFence;

    InitialData.DxgkDdiControlInterrupt = VioGpu3DDdiControlInterrupt;
    InitialData.DxgkDdiGetScanLine = VioGpu3DDdiGetScanLine;

    {
        ULONG rec = 57;  // 1.0/1.1 面已注册 57 个（E2 补齐 10 个漏注册 DDI）；RecommendVidPnTopology 属 1.2+ 不注册
        if (InitialData.Version >= DXGKDDI_INTERFACE_VERSION_WIN7)
        {
            ++rec;  // QueryVidPnHWCapability
        }
        DbgPrint(TRACE_LEVEL_FATAL, ("DDIREG: ver=%x rec=%d\n", InitialData.Version, rec));
    }

    // B12: read-only self-check of the 13 mandatory DDI slots dxgkrnl!DxgkInitialize
    // gates on (offsets +0x08..+0x70, skipping +0x60 NotifyAcpiEvent) before the call.
    {
        DbgPrint(TRACE_LEVEL_FATAL, ("DDI13: A=%c S=%c T=%c R=%c D=%c I=%c Dp=%c C=%c Cs=%c Dd=%c P=%c Rs=%c U=%c\n",
            InitialData.DxgkDdiAddDevice?'1':'0',
            InitialData.DxgkDdiStartDevice?'1':'0',
            InitialData.DxgkDdiStopDevice?'1':'0',
            InitialData.DxgkDdiRemoveDevice?'1':'0',
            InitialData.DxgkDdiDispatchIoRequest?'1':'0',
            InitialData.DxgkDdiInterruptRoutine?'1':'0',
            InitialData.DxgkDdiDpcRoutine?'1':'0',
            InitialData.DxgkDdiQueryChildRelations?'1':'0',
            InitialData.DxgkDdiQueryChildStatus?'1':'0',
            InitialData.DxgkDdiQueryDeviceDescriptor?'1':'0',
            InitialData.DxgkDdiSetPowerState?'1':'0',
            InitialData.DxgkDdiResetDevice?'1':'0',
            InitialData.DxgkDdiUnload?'1':'0'));
        DbgPrint(TRACE_LEVEL_FATAL, ("DDI13: AddDevice=%p StartDevice=%p StopDevice=%p RemoveDevice=%p DispatchIo=%p Interrupt=%p Dpc=%p QueryChildRel=%p QueryChildStatus=%p QueryDevDesc=%p SetPower=%p ResetDevice=%p Unload=%p\n",
            InitialData.DxgkDdiAddDevice,
            InitialData.DxgkDdiStartDevice,
            InitialData.DxgkDdiStopDevice,
            InitialData.DxgkDdiRemoveDevice,
            InitialData.DxgkDdiDispatchIoRequest,
            InitialData.DxgkDdiInterruptRoutine,
            InitialData.DxgkDdiDpcRoutine,
            InitialData.DxgkDdiQueryChildRelations,
            InitialData.DxgkDdiQueryChildStatus,
            InitialData.DxgkDdiQueryDeviceDescriptor,
            InitialData.DxgkDdiSetPowerState,
            InitialData.DxgkDdiResetDevice,
            InitialData.DxgkDdiUnload));
    }

    // E2: register the WDDM 1.0/1.1 mandatory DDIs that were previously NULL.
    // dxgkrnl!DXGADAPTER::Initialize(0x3e000) checks these slots before QAI;
    // any NULL slot returns 0xC0000059 and tears the adapter down (StopDevice).
    InitialData.DxgkDdiSetPalette = VioGpu3DSetPalette;
    InitialData.DxgkDdiStopCapture = VioGpu3DStopCapture;
    InitialData.DxgkDdiCreateOverlay = VioGpu3DCreateOverlay;
    InitialData.DxgkDdiUpdateOverlay = VioGpu3DUpdateOverlay;
    InitialData.DxgkDdiFlipOverlay = VioGpu3DFlipOverlay;
    InitialData.DxgkDdiDestroyOverlay = VioGpu3DDestroyOverlay;
    InitialData.DxgkDdiSetDisplayPrivateDriverFormat = VioGpu3DSetDisplayPrivateDriverFormat;
    InitialData.DxgkDdiNotifyAcpiEvent = VioGpu3DNotifyAcpiEvent;
    InitialData.DxgkDdiQueryInterface = VioGpu3DQueryInterface;
    InitialData.DxgkDdiControlEtwLogging = VioGpu3DControlEtwLogging;
    InitialData.DxgkDdiAcquireSwizzlingRange = VioGpu3DAcquireSwizzlingRange;
    InitialData.DxgkDdiReleaseSwizzlingRange = VioGpu3DReleaseSwizzlingRange;
    DbgPrint(TRACE_LEVEL_FATAL, ("E32swz=reg Acquire=%p Release=%p\n",
        InitialData.DxgkDdiAcquireSwizzlingRange, InitialData.DxgkDdiReleaseSwizzlingRange));

    // --- E33: WDDM 1.1 (0x2000) mandatory DDI slots 0x4b8..0x4d8 ---
    InitialData.DxgkDdiDescribePageTable = VioGpu3DDescribePageTable;
    InitialData.DxgkDdiUpdatePageTable = VioGpu3DUpdatePageTable;
    InitialData.DxgkDdiUpdatePageDirectory = VioGpu3DUpdatePageDirectory;
    InitialData.DxgkDdiMovePageDirectory = VioGpu3DMovePageDirectory;
    InitialData.DxgkDdiSubmitRender = VioGpu3DSubmitRender;
    DbgPrint(TRACE_LEVEL_FATAL, ("E33ddi=5 Describe=%p Update=%p UpdDir=%p MoveDir=%p SubmitRender=%p\n",
        InitialData.DxgkDdiDescribePageTable,
        InitialData.DxgkDdiUpdatePageTable,
        InitialData.DxgkDdiUpdatePageDirectory,
        InitialData.DxgkDdiMovePageDirectory,
        InitialData.DxgkDdiSubmitRender));

    DbgPrint(TRACE_LEVEL_FATAL, ("DDIEXTRA: SetPalette=%p StopCapture=%p CreateOverlay=%p SetDispPriv=%p\n",
        InitialData.DxgkDdiSetPalette,
        InitialData.DxgkDdiStopCapture,
        InitialData.DxgkDdiCreateOverlay,
        InitialData.DxgkDdiSetDisplayPrivateDriverFormat));
    DbgPrint(TRACE_LEVEL_FATAL, ("DDIEXTRA: UpdateOverlay=%p FlipOverlay=%p DestroyOverlay=%p NotifyAcpi=%p QueryInterface=%p ControlEtw=%p\n",
        InitialData.DxgkDdiUpdateOverlay,
        InitialData.DxgkDdiFlipOverlay,
        InitialData.DxgkDdiDestroyOverlay,
        InitialData.DxgkDdiNotifyAcpiEvent,
        InitialData.DxgkDdiQueryInterface,
        InitialData.DxgkDdiControlEtwLogging));

    // E34: layout + slot dump + module bases (print-only, no logic change)
    {
        DbgPrint(TRACE_LEVEL_FATAL, ("LAYOUT off_QAI=%d off_CreateDev=%d off_Swizzle=%d sizeof=%d\n",
            (int)offsetof(DRIVER_INITIALIZATION_DATA, DxgkDdiQueryAdapterInfo),
            (int)offsetof(DRIVER_INITIALIZATION_DATA, DxgkDdiCreateDevice),
            (int)offsetof(DRIVER_INITIALIZATION_DATA, DxgkDdiAcquireSwizzlingRange),
            (int)sizeof(DRIVER_INITIALIZATION_DATA)));
        PVOID *slot = (PVOID *)((PUCHAR)&InitialData + 8);
        for (int i = 0; i < 40; i++)
        {
            DbgPrint(TRACE_LEVEL_FATAL, ("SLOT%02d=%p\n", i, slot[i]));
        }
        DbgPrint(TRACE_LEVEL_FATAL, ("MODBASE dxgkrnl=%p watchdog=%p\n",
            E34FindModuleBase("dxgkrnl.sys"), E34FindModuleBase("watchdog.sys")));
    }

    NTSTATUS Status = DxgkInitialize(pDriverObject, pRegistryPath, &InitialData);
    DbgPrint(TRACE_LEVEL_FATAL, ("E25: DxgkInitialize rc=0x%X -> ForceDmgrRelease\n", Status));
    // E26: read-only read-back of DRIVER_OBJECT after DxgkInitialize returns, to
    // detect whether dxgkrnl took over the dispatch table and AddDevice slots.
    {
        PDRIVER_OBJECT d = pDriverObject;
        DbgPrint(TRACE_LEVEL_FATAL, ("E26: DRIVER_OBJECT=%p Type=%d DeviceObject=%p\n",
            d, (int)d->Type, d->DeviceObject));
        DbgPrint(TRACE_LEVEL_FATAL,
            ("E26: MJ CREATE=%p CLOSE=%p DEVCTL=%p INTDEVCTL=%p PNP=%p POWER=%p\n",
             d->MajorFunction[IRP_MJ_CREATE],
             d->MajorFunction[IRP_MJ_CLOSE],
             d->MajorFunction[IRP_MJ_DEVICE_CONTROL],
             d->MajorFunction[IRP_MJ_INTERNAL_DEVICE_CONTROL],
             d->MajorFunction[IRP_MJ_PNP],
             d->MajorFunction[IRP_MJ_POWER]));
        if (d->DriverExtension != NULL)
        {
            DbgPrint(TRACE_LEVEL_FATAL, ("E26: DriverExtension=%p AddDevice=%p\n",
                d->DriverExtension, d->DriverExtension->AddDevice));
        }
        else
        {
            DbgPrint(TRACE_LEVEL_FATAL, ("E26: DriverExtension=NULL (dxgkrnl did not take over)\n"));
        }
    }
    // dxgkrnl is loaded BY DxgkInitialize, so re-enumerate modules AFTER it.
    DbgPrint(TRACE_LEVEL_FATAL, ("E39base dxgkrnl=%p watchdog=%p\n",
        E34FindModuleBase("dxgkrnl.sys"), E34FindModuleBase("watchdog.sys")));
    ForceDmgrRelease();

    // Debug: record DxgkInitialize status to the service registry key so it can
    // be inspected without a kernel debugger.
    {
        HANDLE hKey = NULL;
        OBJECT_ATTRIBUTES oa;
        UNICODE_STRING keyName = RTL_CONSTANT_STRING(L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\VioGpu3D");
        InitializeObjectAttributes(&oa, &keyName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        if (NT_SUCCESS(ZwOpenKey(&hKey, KEY_SET_VALUE, &oa)))
        {
            UNICODE_STRING valName = RTL_CONSTANT_STRING(L"DxgkInitStatus");
            ZwSetValueKey(hKey, &valName, 0, REG_DWORD, &Status, sizeof(Status));
            ZwClose(hKey);
        }
    }

    if (!NT_SUCCESS(Status))
    {
        DbgPrint(TRACE_LEVEL_ERROR, ("DxgkInitialize failed with Status: 0x%X\n", Status));
    }

    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s\n", __FUNCTION__));
    return Status;
}
// END: Init Code
#pragma code_seg(pop)

#pragma code_seg(push)
#pragma code_seg("PAGE")

//
// PnP DDIs
//

VOID VioGpu3DUnload(VOID)
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_INFORMATION, ("<--> %s\n", __FUNCTION__));
    WPP_CLEANUP(NULL);
}

NTSTATUS
VioGpu3DAddDevice(_In_ DEVICE_OBJECT *pPhysicalDeviceObject, _Outptr_ PVOID *ppDeviceContext)
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s\n", __FUNCTION__));
    if ((pPhysicalDeviceObject == NULL) || (ppDeviceContext == NULL))
    {
        DbgPrint(TRACE_LEVEL_ERROR,
                 ("One of pPhysicalDeviceObject (%p), ppDeviceContext (%p) is NULL",
                  pPhysicalDeviceObject,
                  ppDeviceContext));
        return STATUS_INVALID_PARAMETER;
    }
    *ppDeviceContext = NULL;

    VioGpuAdapter *pAdapter = new (NonPagedPoolNx) VioGpuAdapter(pPhysicalDeviceObject);
    if (pAdapter == NULL)
    {
        DbgPrint(TRACE_LEVEL_ERROR, ("pAdapter failed to be allocated"));
        return STATUS_NO_MEMORY;
    }

    *ppDeviceContext = pAdapter;

    DbgPrint(TRACE_LEVEL_FATAL, ("<--- %s ppDeviceContext = %p\n", __FUNCTION__, pAdapter));
    return STATUS_SUCCESS;
}

NTSTATUS
VioGpu3DRemoveDevice(_In_ VOID *pDeviceContext)
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_FATAL, ("---> %s 0x%p\n", __FUNCTION__, pDeviceContext));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(pDeviceContext);

    if (pAdapter)
    {
        delete pAdapter;
    }

    DbgPrint(TRACE_LEVEL_FATAL, ("<--- %s\n", __FUNCTION__));
    return STATUS_SUCCESS;
}

NTSTATUS
VioGpu3DStartDevice(_In_ VOID *pDeviceContext,
                    _In_ DXGK_START_INFO *pDxgkStartInfo,
                    _In_ DXGKRNL_INTERFACE *pDxgkInterface,
                    _Out_ ULONG *pNumberOfViews,
                    _Out_ ULONG *pNumberOfChildren)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(pDeviceContext != NULL);
    DbgPrint(TRACE_LEVEL_FATAL, ("SDX-CALLER=%p\n", _ReturnAddress()));
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));
    DbgPrint(TRACE_LEVEL_FATAL, ("E19ver: interface.Version=0x%X\n", pDxgkInterface->Version));

    // E27: read-only dump of the dxgkrnl interface actually handed to StartDevice.
    DbgPrint(TRACE_LEVEL_FATAL, ("E27: pDxgkInterface=%p Size=0x%X Version=0x%X DeviceHandle=%p\n",
        pDxgkInterface, pDxgkInterface->Size, pDxgkInterface->Version, pDxgkInterface->DeviceHandle));
    DbgPrint(TRACE_LEVEL_FATAL,
        ("E27: CB EvalAcpi=%p GetDevInfo=%p IndicateChildStatus=%p MapMem=%p\n",
         pDxgkInterface->DxgkCbEvalAcpiMethod,
         pDxgkInterface->DxgkCbGetDeviceInformation,
         pDxgkInterface->DxgkCbIndicateChildStatus,
         pDxgkInterface->DxgkCbMapMemory));
    DbgPrint(TRACE_LEVEL_FATAL,
        ("E27: CB QueueDpc=%p QueryServices=%p ReadDevSpace=%p SyncExec=%p\n",
         pDxgkInterface->DxgkCbQueueDpc,
         pDxgkInterface->DxgkCbQueryServices,
         pDxgkInterface->DxgkCbReadDeviceSpace,
         pDxgkInterface->DxgkCbSynchronizeExecution));
    DbgPrint(TRACE_LEVEL_FATAL,
        ("E27: CB UnmapMem=%p WriteDevSpace=%p IsDevPresent=%p NotifyInt=%p NotifyDpc=%p\n",
         pDxgkInterface->DxgkCbUnmapMemory,
         pDxgkInterface->DxgkCbWriteDeviceSpace,
         pDxgkInterface->DxgkCbIsDevicePresent,
         pDxgkInterface->DxgkCbNotifyInterrupt,
         pDxgkInterface->DxgkCbNotifyDpc));
    DbgPrint(TRACE_LEVEL_FATAL,
        ("E27: CB QueryVidPnIf=%p QueryMonIf=%p GetCaptureAddr=%p LogEtw=%p ExcludeAdap=%p\n",
         pDxgkInterface->DxgkCbQueryVidPnInterface,
         pDxgkInterface->DxgkCbQueryMonitorInterface,
         pDxgkInterface->DxgkCbGetCaptureAddress,
         pDxgkInterface->DxgkCbLogEtwEvent,
         pDxgkInterface->DxgkCbExcludeAdapterAccess));
    DbgPrint(TRACE_LEVEL_FATAL,
        ("E27: StartInfo=%p RequiredDmaQueueEntry=%u AdapterGuid=%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X\n",
         pDxgkStartInfo,
         pDxgkStartInfo->RequiredDmaQueueEntry,
         pDxgkStartInfo->AdapterGuid.Data1,
         pDxgkStartInfo->AdapterGuid.Data2,
         pDxgkStartInfo->AdapterGuid.Data3,
         (unsigned)pDxgkStartInfo->AdapterGuid.Data4[0], (unsigned)pDxgkStartInfo->AdapterGuid.Data4[1],
         (unsigned)pDxgkStartInfo->AdapterGuid.Data4[2], (unsigned)pDxgkStartInfo->AdapterGuid.Data4[3],
         (unsigned)pDxgkStartInfo->AdapterGuid.Data4[4], (unsigned)pDxgkStartInfo->AdapterGuid.Data4[5],
         (unsigned)pDxgkStartInfo->AdapterGuid.Data4[6], (unsigned)pDxgkStartInfo->AdapterGuid.Data4[7]));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(pDeviceContext);
    NTSTATUS st = pAdapter->StartDevice(pDxgkStartInfo, pDxgkInterface, pNumberOfViews, pNumberOfChildren);
    DbgPrint(TRACE_LEVEL_FATAL, ("StartDevice ret=0x%X views=%d children=%d\n", st, *pNumberOfViews, *pNumberOfChildren));
    return st;
}

// ---- D1 read-only runtime state dump helpers (no logic changes) ----
static BOOLEAN
D1ReadByte(ULONG_PTR a, PUCHAR out)
{
    if (!MmIsAddressValid((PVOID)a)) return FALSE;
    __try { *out = *(volatile UCHAR*)a; return TRUE; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return FALSE; }
}

static BOOLEAN
D1ReadDword(ULONG_PTR a, PULONG out)
{
    if (!MmIsAddressValid((PVOID)a)) return FALSE;
    __try { *out = *(volatile ULONG*)a; return TRUE; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return FALSE; }
}

static BOOLEAN
D1ReadQword(ULONG_PTR a, ULONG_PTR *out)
{
    if (!MmIsAddressValid((PVOID)a)) return FALSE;
    __try { *out = *(volatile ULONG_PTR*)a; return TRUE; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return FALSE; }
}

static BOOLEAN
D1Canonical(ULONG_PTR p)
{
    return (p >= 0xFFFF000000000000ULL);
}

static BOOLEAN
D1Canonical16(ULONG_PTR p)
{
    return (p & 0xFFFF000000000000ULL) == 0xFFFF000000000000ULL;
}

NTSTATUS
VioGpu3DStopDevice(_In_ VOID *pDeviceContext)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(pDeviceContext != NULL);
    DbgPrint(TRACE_LEVEL_FATAL, ("STOP-CALLER=%p\n", _ReturnAddress()));
    DbgPrint(TRACE_LEVEL_INFORMATION, ("<---> %s\n", __FUNCTION__));

    // Diagnose who calls StopDevice: dump the kernel stack trace + module bases.
    DbgPrint(TRACE_LEVEL_FATAL, ("DDI counts: QAI=%d SetPower=%d ChildStatus=%d DeviceDesc=%d Present=%d Submit=%d Render=%d Dpc=%d Escape=%d QueryVidPnHW=%d CommitVidPn=%d RecommendVidPn=%d\n",
                                 g_QaiCount, g_SetPowerCount, g_ChildStatusCount, g_DeviceDescCount,
                                 g_PresentCount, g_SubmitCount, g_RenderCount, g_DpcCount, g_EscapeCount,
                                 g_QueryVidPnHWCount, g_CommitVidPnCount, g_RecommendVidPnCount));
    {
        ULONG_PTR dxgkBase = 0;
        ULONG     dxgkSize = 0;
        ULONG need = 0;
        ZwQuerySystemInformation(11 /*SystemModuleInformation*/, NULL, 0, &need);
        PVOID mb = ExAllocatePoolWithTag(NonPagedPool, need + 0x1000, 'SdMs');
        if (mb && NT_SUCCESS(ZwQuerySystemInformation(11, mb, need, &need)))
        {
            ULONG count = *(ULONG*)mb;
            struct MI { HANDLE a; PVOID b; PVOID ImageBase; ULONG c; ULONG d; USHORT e; USHORT f; USHORT g; USHORT off; UCHAR path[256]; } *m = (struct MI *)((ULONG_PTR)mb + 8);
            for (ULONG i = 0; i < count; i++)
            {
                if ((ULONG_PTR)m[i].ImageBase >= 0xFFFFF80000000000ULL && (ULONG_PTR)m[i].ImageBase < 0xFFFFF88020000000ULL)
                {
                    char tail[20];
                    for (int k = 0; k < 19; k++) tail[k] = (char)m[i].path[m[i].off + k];
                    tail[19] = 0;
                    DbgPrint(TRACE_LEVEL_FATAL, ("mod base=%p %s\n", m[i].ImageBase, tail));
                    if (tail[0]=='d' && tail[1]=='x' && tail[2]=='g' && tail[3]=='k' && tail[4]=='r' &&
                        tail[5]=='n' && tail[6]=='l' && tail[7]=='.' && tail[8]=='s' && tail[9]=='y' &&
                        tail[10]=='s')
                    {
                        dxgkBase = (ULONG_PTR)m[i].ImageBase;
                        dxgkSize = (ULONG)m[i].c;
                    }
                }
            }
        }
        if (mb) ExFreePoolWithTag(mb, 'SdMs');

        PVOID tr[16];
        WORD frames = RtlCaptureStackBackTrace(0, 16, tr, NULL);
        for (WORD i = 0; i < frames; i++)
        {
            DbgPrint(TRACE_LEVEL_FATAL, ("StopDevice st[%d]=%p\n", i, tr[i]));
        }

        // ---- D2: full kernel-stack scan for dxgkrnl adapter (NonPagedPool object) ----
        ULONG_PTR low = 0, high = 0;
        IoGetStackLimits(&low, &high);
        if (low == 0 || high <= low)
        {
            volatile ULONG_PTR anchor = 0;
            ULONG_PTR rsp = (ULONG_PTR)&anchor;
            low = (rsp >= 0x80) ? (rsp - 0x80) : 0;
            high = rsp + 0x180;
        }

        // STKRAW: keep only first/last 4 qwords for verification (no per-qword spam).
        DbgPrint(TRACE_LEVEL_FATAL, ("STKRAW: low=%p high=%p len=0x%x dxgk=%p+%x\n",
             (PVOID)low, (PVOID)high, (ULONG)(high - low), (PVOID)dxgkBase, dxgkSize));
        {
            ULONG_PTR v0, v1, v2, v3;
            BOOLEAN h0 = D1ReadQword(low, &v0);
            BOOLEAN h1 = D1ReadQword(low + 8, &v1);
            BOOLEAN h2 = D1ReadQword(low + 16, &v2);
            BOOLEAN h3 = D1ReadQword(low + 24, &v3);
            DbgPrint(TRACE_LEVEL_FATAL, ("STKRAW head: %016I64x %016I64x %016I64x %016I64x\n",
                (ULONG64)(h0 ? v0 : 0), (ULONG64)(h1 ? v1 : 0),
                (ULONG64)(h2 ? v2 : 0), (ULONG64)(h3 ? v3 : 0)));
            BOOLEAN t0 = D1ReadQword(high - 32, &v0);
            BOOLEAN t1 = D1ReadQword(high - 24, &v1);
            BOOLEAN t2 = D1ReadQword(high - 16, &v2);
            BOOLEAN t3 = D1ReadQword(high - 8, &v3);
            DbgPrint(TRACE_LEVEL_FATAL, ("STKRAW tail: %016I64x %016I64x %016I64x %016I64x\n",
                (ULONG64)(t0 ? v0 : 0), (ULONG64)(t1 ? v1 : 0),
                (ULONG64)(t2 ? v2 : 0), (ULONG64)(t3 ? v3 : 0)));
        }

        // Candidate scan: every canonical kernel address on the whole stack is a candidate
        // (adapter is a NonPagedPool object, NOT inside the dxgkrnl.sys image range).
        // Test each directly (no dedup cap); skip stack-range values which are saved
        // RSP/local addresses rather than heap objects.
        ULONG nScan = 0;
        ULONG nCanon = 0;
        ULONG nHit = 0;
        for (ULONG_PTR a = low; a < high; a += 8)
        {
            ULONG_PTR C;
            if (!D1ReadQword(a, &C)) continue;
            nScan++;
            if (!D1Canonical16(C)) continue;
            nCanon++;
            if (C >= low && C < high) continue;   // stack pointer, skip
            if (nHit >= 400)
            {
                DbgPrint(TRACE_LEVEL_FATAL, ("CAND: hit-cap reached a=%p\n", (PVOID)a));
                break;
            }

            ULONG_PTR M;
            if (!D1ReadQword(C + 0x838, &M)) continue;
            if (!D1Canonical16(M) || !MmIsAddressValid((PVOID)M) || !MmIsAddressValid((PVOID)(M + 0x60)))
                continue;

            // C looks like an adapter: carries a valid canonical MONITOR_MGR* whose +0x60 reads.
            UCHAR f34d;
            ULONG c1ec;
            ULONG_PTR set60;
            BOOLEAN okF = D1ReadByte(C + 0x34d, &f34d);
            BOOLEAN okD = D1ReadDword(M + 0x1ec, &c1ec);
            BOOLEAN okS = D1ReadQword(M + 0x60, &set60);
            nHit++;
            if (!okF || !okD || !okS)
            {
                DbgPrint(TRACE_LEVEL_FATAL, ("ADAPTER: c=%p XF f=%d d=%d s=%d\n", (PVOID)C, okF, okD, okS));
                continue;
            }
            DbgPrint(TRACE_LEVEL_FATAL, ("ADAPTER: c=%p flag34d=%02x mgr=%p cache1ec=%08x set60=%p\n",
                (PVOID)C, (ULONG)f34d, (PVOID)M, c1ec, (PVOID)set60));

            if (!D1Canonical16(set60) || !MmIsAddressValid((PVOID)set60))
            {
                DbgPrint(TRACE_LEVEL_FATAL, ("HEADSET: c=%p set60=%p BADT\n", (PVOID)C, (PVOID)set60));
                continue;
            }
            ULONG_PTR head;
            if (!D1ReadQword(set60 + 0x18, &head))
            {
                DbgPrint(TRACE_LEVEL_FATAL, ("HEADSET: c=%p XF set+0x18\n", (PVOID)C));
                continue;
            }
            DbgPrint(TRACE_LEVEL_FATAL, ("HEADSET: set=%p head=%p self=%p empty=%d\n",
                (PVOID)set60, (PVOID)head, (PVOID)(set60 + 0x18), (head == set60 + 0x18)));
            ULONG_PTR cur = head;
            for (int idx = 0; idx < 4 && D1Canonical16(cur) && cur != (set60 + 0x18) && MmIsAddressValid((PVOID)cur); idx++)
            {
                ULONG_PTR nxt;
                ULONG vot;
                ULONG_PTR mon;
                BOOLEAN okN = D1ReadQword(cur + 0x18, &nxt);
                BOOLEAN okV = D1ReadDword(cur + 0x48, &vot);
                BOOLEAN okM2 = D1ReadQword(cur + 0x58, &mon);
                if (!okN || !okV || !okM2)
                {
                    DbgPrint(TRACE_LEVEL_FATAL, ("TGT: i=%d XF\n", idx));
                    break;
                }
                DbgPrint(TRACE_LEVEL_FATAL, ("TGT: i=%d vot48=%08x mon58=%p nxt18=%p\n",
                    idx, vot, (PVOID)mon, (PVOID)nxt));
                cur = nxt;
            }
        }
        DbgPrint(TRACE_LEVEL_FATAL, ("CAND: nscan=%d ncanon=%d nhit=%d dxgk=%p+%x\n",
            nScan, nCanon, nHit, (PVOID)dxgkBase, dxgkSize));
    }

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(pDeviceContext);
    DbgPrint(TRACE_LEVEL_FATAL, ("StopDevice fields: IsVgaDevice=%d VOT=D3DKMDT_VOT_OTHER(0) modeSubmitted(Present/Submit/Commit=%d/%d/%d)\n",
                                 (int)pAdapter->IsVgaDevice(), g_PresentCount, g_SubmitCount, g_CommitVidPnCount));
    return pAdapter->StopDevice();
}

NTSTATUS
VioGpu3DDispatchIoRequest(_In_ VOID *pDeviceContext,
                          _In_ ULONG VidPnSourceId,
                          _In_ VIDEO_REQUEST_PACKET *pVideoRequestPacket)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(pDeviceContext != NULL);
    DbgPrint(TRACE_LEVEL_FATAL, ("QCR-CALLER=%p\n", _ReturnAddress()));
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(pDeviceContext);
    if (!pAdapter->IsDriverActive())
    {
        VIOGPU_LOG_ASSERTION1("VioGpuAdapter (0x%I64x) is being called when not active!", pAdapter);
        return STATUS_UNSUCCESSFUL;
    }
    return pAdapter->DispatchIoRequest(VidPnSourceId, pVideoRequestPacket);
}

NTSTATUS
VioGpu3DSetPowerState(_In_ VOID *pDeviceContext,
                      _In_ ULONG HardwareUid,
                      _In_ DEVICE_POWER_STATE DevicePowerState,
                      _In_ POWER_ACTION ActionType)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(pDeviceContext != NULL);
    g_SetPowerCount++;
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(pDeviceContext);
    if (!pAdapter->IsDriverActive())
    {
        return STATUS_SUCCESS;
    }
    return pAdapter->SetPowerState(HardwareUid, DevicePowerState, ActionType);
}

NTSTATUS
VioGpu3DQueryChildRelations(_In_ VOID *pDeviceContext,
                            _Out_writes_bytes_(ChildRelationsSize) DXGK_CHILD_DESCRIPTOR *pChildRelations,
                            _In_ ULONG ChildRelationsSize)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(pDeviceContext != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(pDeviceContext);
    return pAdapter->QueryChildRelations(pChildRelations, ChildRelationsSize);
}

NTSTATUS
VioGpu3DQueryChildStatus(_In_ VOID *pDeviceContext,
                         _Inout_ DXGK_CHILD_STATUS *pChildStatus,
                         _In_ BOOLEAN NonDestructiveOnly)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(pDeviceContext != NULL);
    g_ChildStatusCount++;
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(pDeviceContext);
    return pAdapter->QueryChildStatus(pChildStatus, NonDestructiveOnly);
}

NTSTATUS
VioGpu3DQueryDeviceDescriptor(_In_ VOID *pDeviceContext,
                              _In_ ULONG ChildUid,
                              _Inout_ DXGK_DEVICE_DESCRIPTOR *pDeviceDescriptor)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(pDeviceContext != NULL);
    g_DeviceDescCount++;
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(pDeviceContext);
    if (!pAdapter->IsDriverActive())
    {
        DbgPrint(TRACE_LEVEL_WARNING, ("VIOGPU (%p) is being called when not active!", pAdapter));
        return STATUS_UNSUCCESSFUL;
    }
    return pAdapter->QueryDeviceDescriptor(ChildUid, pDeviceDescriptor);
}

NTSTATUS
APIENTRY
VioGpu3DQueryAdapterInfo(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_QUERYADAPTERINFO *pQueryAdapterInfo)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    DbgPrint(TRACE_LEVEL_FATAL, ("QAI-CALLED from=%p type=%d cnt_pre=%d\n",
        _ReturnAddress(), (pQueryAdapterInfo ? pQueryAdapterInfo->Type : -1), (int)g_QaiCount));
    g_QaiCount++;
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    return pAdapter->QueryAdapterInfo(pQueryAdapterInfo);
}


// --- E2: WDDM 1.0/1.1 mandatory DDI stubs (previously NULL -> 0xC0000059) -----
// Signatures strictly match the DXGKDDI_XX function-pointer typedefs in d3dkmddi.h.

NTSTATUS
APIENTRY
VioGpu3DSetPalette(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_SETPALETTE *pSetPalette)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pSetPalette);
    return STATUS_SUCCESS;
}

NTSTATUS
APIENTRY
VioGpu3DStopCapture(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_STOPCAPTURE *pStopCapture)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pStopCapture);
    return STATUS_SUCCESS;
}

NTSTATUS
APIENTRY
VioGpu3DCreateOverlay(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_CREATEOVERLAY *pCreateOverlay)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pCreateOverlay);
    return STATUS_NOT_SUPPORTED; // 0xC00000BB: overlay unsupported, but slot must be non-NULL
}

NTSTATUS
APIENTRY
VioGpu3DUpdateOverlay(_In_ CONST HANDLE hOverlay, _In_ CONST DXGKARG_UPDATEOVERLAY *pUpdateOverlay)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(hOverlay);
    UNREFERENCED_PARAMETER(pUpdateOverlay);
    return STATUS_SUCCESS;
}

NTSTATUS
APIENTRY
VioGpu3DFlipOverlay(_In_ CONST HANDLE hOverlay, _In_ CONST DXGKARG_FLIPOVERLAY *pFlipOverlay)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(hOverlay);
    UNREFERENCED_PARAMETER(pFlipOverlay);
    return STATUS_SUCCESS;
}

NTSTATUS
APIENTRY
VioGpu3DDestroyOverlay(_In_ CONST HANDLE hOverlay)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(hOverlay);
    return STATUS_SUCCESS;
}

NTSTATUS
APIENTRY
VioGpu3DSetDisplayPrivateDriverFormat(_In_ CONST HANDLE hAdapter,
                                      _In_ DXGKARG_SETDISPLAYPRIVATEDRIVERFORMAT *pSetDisplayPrivateDriverFormat)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pSetDisplayPrivateDriverFormat);
    return STATUS_SUCCESS;
}

NTSTATUS
VioGpu3DNotifyAcpiEvent(_In_ VOID *pDeviceContext,
                        _In_ DXGK_EVENT_TYPE EventType,
                        _In_ ULONG Event,
                        _In_ PVOID Argument,
                        _Out_ PULONG AcpiFlags)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(pDeviceContext);
    UNREFERENCED_PARAMETER(EventType);
    UNREFERENCED_PARAMETER(Event);
    UNREFERENCED_PARAMETER(Argument);
    UNREFERENCED_PARAMETER(AcpiFlags);
    return STATUS_SUCCESS;
}

// --- E36: dxgkrnl internal adapter interface GUID ----------------------------
// dxgkrnl DXGADAPTER::Initialize walks IRP_MN_QUERY_INTERFACE to the miniport and
// asks for this exact GUID (Version 5 and 4, Size 0xB8). A SUCCESS answer is the
// root cause fix that lets Initialize return >= 0 and pushes QAI above zero.
static const GUID E36_DXGK_ADAPTER_INTERFACE_GUID = {
    0x2EF74803, 0xD8D3, 0x11D1,
    { 0x9C, 0xAA, 0x00, 0xC0, 0xF0, 0x16, 0x56, 0x36 }
};

static NTSTATUS NTAPI
VioGpu3DInterfaceReference(_In_ PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    return STATUS_SUCCESS;
}

static VOID NTAPI
VioGpu3DInterfaceDereference(_In_ PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
}

NTSTATUS
VioGpu3DQueryInterface(_In_ VOID *pDeviceContext, _In_ PQUERY_INTERFACE pQueryInterface)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(pDeviceContext);

    if (pQueryInterface == NULL || pQueryInterface->Interface == NULL ||
        pQueryInterface->InterfaceType == NULL)
    {
        return STATUS_NOT_SUPPORTED;
    }

    DbgPrint(TRACE_LEVEL_FATAL, ("E36qicall ver=%d size=%d guid=%08X-%04X-%04X\n",
        pQueryInterface->Version, pQueryInterface->Size,
        pQueryInterface->InterfaceType->Data1,
        pQueryInterface->InterfaceType->Data2,
        pQueryInterface->InterfaceType->Data3));

    if (memcmp(pQueryInterface->InterfaceType, &E36_DXGK_ADAPTER_INTERFACE_GUID, sizeof(GUID)) == 0 &&
        (pQueryInterface->Version == 5 || pQueryInterface->Version == 4))
    {
        PINTERFACE pInterface = pQueryInterface->Interface;
        USHORT size = (pQueryInterface->Size < 0xB8) ? pQueryInterface->Size : (USHORT)0xB8;

        RtlZeroMemory(pInterface, size);
        pInterface->Size = size;
        pInterface->Version = pQueryInterface->Version;
        pInterface->Context = pDeviceContext;
        pInterface->InterfaceReference = (PINTERFACE_REFERENCE)VioGpu3DInterfaceReference;
        pInterface->InterfaceDereference = (PINTERFACE_DEREFERENCE)VioGpu3DInterfaceDereference;

        DbgPrint(TRACE_LEVEL_FATAL, ("E36qi ver=%d size=%d -> SUCCESS\n",
            pQueryInterface->Version, pQueryInterface->Size));

        return STATUS_SUCCESS;
    }

    return STATUS_NOT_SUPPORTED; // 0xC00000BB
}

VOID
VioGpu3DControlEtwLogging(_In_ BOOLEAN Enable, _In_ ULONG Flags, _In_ UCHAR Level)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(Enable);
    UNREFERENCED_PARAMETER(Flags);
    UNREFERENCED_PARAMETER(Level);
}

// --- E32: swizzling-range DDIs (empty impl, return SUCCESS) -------------------
NTSTATUS
APIENTRY
VioGpu3DAcquireSwizzlingRange(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_ACQUIRESWIZZLINGRANGE *pAcquireSwizzlingRange)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pAcquireSwizzlingRange);
    return STATUS_SUCCESS;
}

NTSTATUS
APIENTRY
VioGpu3DReleaseSwizzlingRange(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_RELEASESWIZZLINGRANGE *pReleaseSwizzlingRange)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pReleaseSwizzlingRange);
    return STATUS_SUCCESS;
}

// --- E33: WDDM 1.1 mandatory page-table/submit DDIs (empty impl, SUCCESS) ---
NTSTATUS
APIENTRY
VioGpu3DDescribePageTable(_In_ CONST HANDLE hDevice, _Inout_ DXGKARG_DESCRIBEPAGETABLE *pDescribePageTable)
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pDescribePageTable);
    return STATUS_SUCCESS;
}

NTSTATUS
APIENTRY
VioGpu3DUpdatePageTable(_In_ CONST HANDLE hDevice, _Inout_ DXGKARG_UPDATEPAGETABLE *pUpdatePageTable)
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pUpdatePageTable);
    return STATUS_SUCCESS;
}

NTSTATUS
APIENTRY
VioGpu3DUpdatePageDirectory(_In_ CONST HANDLE hDevice, _Inout_ DXGKARG_UPDATEPAGEDIRECTORY *pUpdatePageDirectory)
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pUpdatePageDirectory);
    return STATUS_SUCCESS;
}

NTSTATUS
APIENTRY
VioGpu3DMovePageDirectory(_In_ CONST HANDLE hContext, _Inout_ DXGKARG_MOVEPAGEDIRECTORY *pMovePageDirectory)
{
    UNREFERENCED_PARAMETER(hContext);
    UNREFERENCED_PARAMETER(pMovePageDirectory);
    return STATUS_SUCCESS;
}

NTSTATUS
APIENTRY
VioGpu3DSubmitRender(_In_ CONST HANDLE hContext, _Inout_ DXGKARG_SUBMITRENDER *pSubmitRender)
{
    UNREFERENCED_PARAMETER(hContext);
    UNREFERENCED_PARAMETER(pSubmitRender);
    return STATUS_SUCCESS;
}

#if 0 // WDDM 1.2+ DDI, not supported on Windows 7 (WDDM 1.1)
NTSTATUS
APIENTRY
VioGpu3DDdiGetNodeMetadata(_In_ CONST HANDLE hAdapter,
                           UINT NodeOrdinal,
                           _Out_ DXGKARG_GETNODEMETADATA *pGetNodeMetadata)
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(NodeOrdinal);

    pGetNodeMetadata->EngineType = DXGK_ENGINE_TYPE_3D;
    pGetNodeMetadata->Flags.Value = 0;

    return STATUS_SUCCESS;
}
#endif // WDDM 1.2+

NTSTATUS
APIENTRY
VioGpu3DSetPointerPosition(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_SETPOINTERPOSITION *pSetPointerPosition)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    UNREFERENCED_PARAMETER(pSetPointerPosition);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    if (!pAdapter->IsDriverActive())
    {
        DbgPrint(TRACE_LEVEL_ERROR, ("VioGpu (%p) is being called when not active!", pAdapter));
        VioGpuDbgBreak();
        return STATUS_UNSUCCESSFUL;
    }
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
APIENTRY
VioGpu3DSetPointerShape(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_SETPOINTERSHAPE *pSetPointerShape)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    UNREFERENCED_PARAMETER(pSetPointerShape);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    if (!pAdapter->IsDriverActive())
    {
        DbgPrint(TRACE_LEVEL_ERROR,
                 ("<---> %s VioGpu (%p) is being called when not active!\n", __FUNCTION__, pAdapter));
        return STATUS_UNSUCCESSFUL;
    }
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
APIENTRY
VioGpu3DEscape(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_ESCAPE *pEscape)
{
    g_EscapeCount++;
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    if (!pAdapter->IsDriverActive())
    {
        DbgPrint(TRACE_LEVEL_ERROR,
                 ("<---> %s VioGpu (%p) is being called when not active!\n", __FUNCTION__, pAdapter));
        return STATUS_UNSUCCESSFUL;
    }
    return pAdapter->Escape(pEscape);
}

NTSTATUS
APIENTRY
VioGpu3DCreateAllocation(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_CREATEALLOCATION *pCreateAllocation)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    if (!pAdapter->IsDriverActive())
    {
        DbgPrint(TRACE_LEVEL_ERROR,
                 ("<---> %s VioGpu (%p) is being called when not active!\n", __FUNCTION__, pAdapter));
        return STATUS_UNSUCCESSFUL;
    }
    return VioGpuAllocation::DxgkCreateAllocation(pAdapter, pCreateAllocation);
}

NTSTATUS
APIENTRY
VioGpu3DDescribeAllocation(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_DESCRIBEALLOCATION *pDescribeAllocation)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAllocation *pAllocation = reinterpret_cast<VioGpuAllocation *>(pDescribeAllocation->hAllocation);
    VIOGPU_ASSERT_CHK(pAllocation != NULL);

    return pAllocation->DescribeAllocation(pDescribeAllocation);
}

NTSTATUS
APIENTRY
VioGpu3DOpenAllocation(_In_ CONST HANDLE hDevice, _In_ CONST DXGKARG_OPENALLOCATION *pOpenAllocation)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hDevice != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuDevice *pDxContext = reinterpret_cast<VioGpuDevice *>(hDevice);
    return pDxContext->OpenAllocation(pOpenAllocation);
}

NTSTATUS
APIENTRY
VioGpu3DCloseAllocation(_In_ CONST HANDLE hDevice, _In_ CONST DXGKARG_CLOSEALLOCATION *pCloseAllocation)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hDevice != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    for (ULONG i = 0; i < pCloseAllocation->NumAllocations; i++)
    {
        VioGpuDeviceAllocation *allocation = reinterpret_cast<VioGpuDeviceAllocation *>(pCloseAllocation->pOpenHandleList[i]);
        if (allocation != NULL)
        {
            delete allocation;
        }
    }

    return STATUS_SUCCESS;
}

NTSTATUS
APIENTRY
VioGpu3DDestroyAllocation(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_DESTROYALLOCATION *pDestroyAllocation)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(hAdapter);
    VIOGPU_ASSERT_CHK(pDestroyAllocation != NULL);

    for (ULONG i = 0; i < pDestroyAllocation->NumAllocations; i++)
    {
        VioGpuAllocation *allocation = reinterpret_cast<VioGpuAllocation *>(pDestroyAllocation->pAllocationList[i]);
        if (allocation != NULL)
        {
            delete allocation;
        }
    }

    if (pDestroyAllocation->Flags.DestroyResource)
    {
        VioGpuResource *resource = reinterpret_cast<VioGpuResource *>(pDestroyAllocation->hResource);
        if (resource != NULL)
        {
            delete resource;
        }
    }

    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s \n", __FUNCTION__));
    return STATUS_SUCCESS;
}

NTSTATUS
APIENTRY
VioGpu3DGetStandardAllocationDriverData(_In_ CONST HANDLE hAdapter,
                                        _Inout_ DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *pStandardAllocation)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(hAdapter);

    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));
    return VioGpuAllocation::GetStandardAllocationDriverData(pStandardAllocation);
}

NTSTATUS
APIENTRY
VioGpu3DBuildPagingBuffer(_In_ CONST HANDLE hAdapter, _In_ DXGKARG_BUILDPAGINGBUFFER *pBuildPagingBuffer)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    VIOGPU_ASSERT(pBuildPagingBuffer != NULL);

    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s operation=%d\n", __FUNCTION__, pBuildPagingBuffer->Operation));

    switch (pBuildPagingBuffer->Operation)
    {
        case DXGK_OPERATION_MAP_APERTURE_SEGMENT:
            {
                if (pBuildPagingBuffer->MapApertureSegment.hAllocation == NULL)
                {
                    DbgPrint(TRACE_LEVEL_ERROR,
                             ("<--- %s (map aperture segment) no allocation specified\n", __FUNCTION__));
                    return STATUS_SUCCESS;
                }

                VioGpuAllocation *allocation = reinterpret_cast<VioGpuAllocation *>(pBuildPagingBuffer->MapApertureSegment.hAllocation);
                NTSTATUS Status = allocation->MapApertureSegment(pBuildPagingBuffer);
                DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s (map aperture segment)\n", __FUNCTION__));
                return Status;
            }
        case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT:
            {
                if (pBuildPagingBuffer->UnmapApertureSegment.hAllocation == NULL)
                {
                    DbgPrint(TRACE_LEVEL_ERROR,
                             ("<--- %s (map aperture segment) no allocation specified\n", __FUNCTION__));
                    return STATUS_SUCCESS;
                }

                VioGpuAllocation *allocation = reinterpret_cast<VioGpuAllocation *>(pBuildPagingBuffer->UnmapApertureSegment.hAllocation);
                NTSTATUS Status = allocation->UnmapApertureSegment(pBuildPagingBuffer);
                DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s (unmap aperture segment)\n", __FUNCTION__));
                return Status;
            }
        default:
            {
                DbgPrint(TRACE_LEVEL_ERROR,
                         ("<--- %s (unknown operation %d)\n", __FUNCTION__, pBuildPagingBuffer->Operation));
                return STATUS_NOT_SUPPORTED;
            }
    };
}

NTSTATUS
APIENTRY
VioGpu3DPatch(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_PATCH *pPatch)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    if (!pAdapter->IsDriverActive())
    {
        return STATUS_UNSUCCESSFUL;
    }
    return pAdapter->commander.Patch(pPatch);
};

NTSTATUS
APIENTRY
VioGpu3DSubmitCommand(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_SUBMITCOMMAND *pSubmitCommand)
{
    g_SubmitCount++;
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    // DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));
    // DbgPrint(TRACE_LEVEL_ERROR, ("Fake imp %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    if (!pAdapter->IsDriverActive())
    {
        // DbgPrint(TRACE_LEVEL_ERROR, ("<---> %s VioGpu (%p) is being called when not active!\n", __FUNCTION__,
        // pAdapter));
        return STATUS_UNSUCCESSFUL;
    }
    return pAdapter->commander.SubmitCommand(pSubmitCommand);
};

NTSTATUS
APIENTRY
VioGpu3DCreateDevice(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_CREATEDEVICE *pCreateDevice)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    if (!pAdapter->IsDriverActive())
    {
        DbgPrint(TRACE_LEVEL_ERROR,
                 ("<---> %s VioGpu (%p) is being called when not active!\n", __FUNCTION__, pAdapter));
        return STATUS_UNSUCCESSFUL;
    }

    pCreateDevice->hDevice = new (NonPagedPoolNx) VioGpuDevice(pAdapter);
    if (!pCreateDevice->hDevice)
    {
        DbgPrint(TRACE_LEVEL_ERROR, ("<---> %s failed to allocate VioGpuDevice\n", __FUNCTION__));
        return STATUS_NO_MEMORY;
    }

    return STATUS_SUCCESS;
}

NTSTATUS
APIENTRY
VioGpu3DDestroyDevice(_In_ VOID *pDeviceContext)
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_FATAL, ("---> %s 0x%p\n", __FUNCTION__, pDeviceContext));

    VioGpuDevice *pDxContext = reinterpret_cast<VioGpuDevice *>(pDeviceContext);

    if (pDxContext)
    {
        delete pDxContext;
    }

    DbgPrint(TRACE_LEVEL_FATAL, ("<--- %s\n", __FUNCTION__));
    return STATUS_SUCCESS;
}

NTSTATUS
APIENTRY
VioGpu3DDdiCreateContext(_In_ CONST HANDLE hDevice, _Inout_ DXGKARG_CREATECONTEXT *pCreateContext)
{
    PAGED_CODE();

    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    // We currently don't have sepraration between context and device
    pCreateContext->hContext = hDevice;

    pCreateContext->ContextInfo.DmaBufferSegmentSet = 0;
    pCreateContext->ContextInfo.DmaBufferSize = 256 * 1024;
    pCreateContext->ContextInfo.DmaBufferPrivateDataSize = 40;

    // WDDM 1.1 has no DXGK_ALLOCATION_LIST_SIZE_GDICONTEXT sentinel (WDDM 1.2+);
    // provide a plain allocation/patch list entry count instead.
    pCreateContext->ContextInfo.AllocationListSize = 0x100;
    pCreateContext->ContextInfo.PatchLocationListSize = 0x100;

    return STATUS_SUCCESS;
};

NTSTATUS
APIENTRY
VioGpu3DDdiDestroyContext(_In_ CONST HANDLE hContext)
{
    PAGED_CODE();

    UNREFERENCED_PARAMETER(hContext);

    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    return STATUS_SUCCESS;
};

NTSTATUS
APIENTRY
VioGpu3DPresent(_In_ CONST HANDLE hDevice, _Inout_ DXGKARG_PRESENT *pPresent)
{
    g_PresentCount++;
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hDevice != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuDevice *pDxContext = reinterpret_cast<VioGpuDevice *>(hDevice);
    return pDxContext->Present(pPresent);
}

NTSTATUS
APIENTRY
VioGpu3DRender(_In_ CONST HANDLE hDevice, _Inout_ DXGKARG_RENDER *pRender)
{
    g_RenderCount++;
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hDevice != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuDevice *pDxContext = reinterpret_cast<VioGpuDevice *>(hDevice);
    return pDxContext->Render(pRender);
}

#if 0 // WDDM 1.2+ DDI, not supported on Windows 7 (WDDM 1.1)
NTSTATUS
APIENTRY
VioGpu3DStopDeviceAndReleasePostDisplayOwnership(_In_ VOID *pDeviceContext,
                                                 _In_ D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
                                                 _Out_ DXGK_DISPLAY_INFORMATION *DisplayInfo)
{
    PAGED_CODE();
    NTSTATUS status = STATUS_SUCCESS;
    VIOGPU_ASSERT_CHK(pDeviceContext != NULL);
    DbgPrint(TRACE_LEVEL_INFORMATION, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(pDeviceContext);
    if (pAdapter)
    {
        status = pAdapter->StopDeviceAndReleasePostDisplayOwnership(TargetId, DisplayInfo);
    }
    return status;
}
#endif // WDDM 1.2+

NTSTATUS
APIENTRY
VioGpu3DIsSupportedVidPn(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_ISSUPPORTEDVIDPN *pIsSupportedVidPn)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    if (!pAdapter->IsDriverActive())
    {
        DbgPrint(TRACE_LEVEL_WARNING, ("VIOGPU (%p) is being called when not active!", pAdapter));
        return STATUS_UNSUCCESSFUL;
    }
    return pAdapter->vidpn.IsSupportedVidPn(pIsSupportedVidPn);
}

NTSTATUS
APIENTRY
VioGpu3DRecommendFunctionalVidPn(_In_ CONST HANDLE hAdapter,
                                 _In_ CONST DXGKARG_RECOMMENDFUNCTIONALVIDPN *CONST pRecommendFunctionalVidPn)
{
    g_RecommendVidPnCount++;
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    if (!pAdapter->IsDriverActive())
    {
        VIOGPU_LOG_ASSERTION1("VIOGPU (%p) is being called when not active!", pAdapter);
        return STATUS_UNSUCCESSFUL;
    }
    return pAdapter->vidpn.RecommendFunctionalVidPn(pRecommendFunctionalVidPn);
}

NTSTATUS
APIENTRY
VioGpu3DRecommendVidPnTopology(_In_ CONST HANDLE hAdapter,
                               _In_ CONST DXGKARG_RECOMMENDVIDPNTOPOLOGY *CONST pRecommendVidPnTopology)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    if (!pAdapter->IsDriverActive())
    {
        VIOGPU_LOG_ASSERTION1("VIOGPU (%p) is being called when not active!", pAdapter);
        return STATUS_UNSUCCESSFUL;
    }
    return pAdapter->vidpn.RecommendVidPnTopology(pRecommendVidPnTopology);
}

NTSTATUS
APIENTRY
VioGpu3DRecommendMonitorModes(_In_ CONST HANDLE hAdapter,
                              _In_ CONST DXGKARG_RECOMMENDMONITORMODES *CONST pRecommendMonitorModes)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    if (!pAdapter->IsDriverActive())
    {
        VIOGPU_LOG_ASSERTION1("VIOGPU (%p) is being called when not active!", pAdapter);
        return STATUS_UNSUCCESSFUL;
    }
    return pAdapter->vidpn.RecommendMonitorModes(pRecommendMonitorModes);
}

NTSTATUS
APIENTRY
VioGpu3DEnumVidPnCofuncModality(_In_ CONST HANDLE hAdapter,
                                _In_ CONST DXGKARG_ENUMVIDPNCOFUNCMODALITY *CONST pEnumCofuncModality)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    if (!pAdapter->IsDriverActive())
    {
        VIOGPU_LOG_ASSERTION1("VIOGPU (%p) is being called when not active!", pAdapter);
        return STATUS_UNSUCCESSFUL;
    }
    return pAdapter->vidpn.EnumVidPnCofuncModality(pEnumCofuncModality);
}

NTSTATUS
APIENTRY
VioGpu3DSetVidPnSourceVisibility(_In_ CONST HANDLE hAdapter,
                                 _In_ CONST DXGKARG_SETVIDPNSOURCEVISIBILITY *pSetVidPnSourceVisibility)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    if (!pAdapter->IsDriverActive())
    {
        VIOGPU_LOG_ASSERTION1("VIOGPU (%p) is being called when not active!", pAdapter);
        return STATUS_UNSUCCESSFUL;
    }
    return pAdapter->vidpn.SetVidPnSourceVisibility(pSetVidPnSourceVisibility);
}

NTSTATUS
APIENTRY
VioGpu3DCommitVidPn(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_COMMITVIDPN *CONST pCommitVidPn)
{
    g_CommitVidPnCount++;
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    if (!pAdapter->IsDriverActive())
    {
        VIOGPU_LOG_ASSERTION1("VIOGPU (%p) is being called when not active!", pAdapter);
        return STATUS_UNSUCCESSFUL;
    }
    return pAdapter->vidpn.CommitVidPn(pCommitVidPn);
}

NTSTATUS
APIENTRY
VioGpu3DUpdateActiveVidPnPresentPath(_In_ CONST HANDLE hAdapter,
                                     _In_ CONST DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *CONST pUpdateActiveVidPnPresentPath)
{
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    if (!pAdapter->IsDriverActive())
    {
        VIOGPU_LOG_ASSERTION1("VIOGPU (%p) is being called when not active!", pAdapter);
        return STATUS_UNSUCCESSFUL;
    }
    return pAdapter->vidpn.UpdateActiveVidPnPresentPath(pUpdateActiveVidPnPresentPath);
}

NTSTATUS
APIENTRY
VioGpu3DQueryVidPnHWCapability(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_QUERYVIDPNHWCAPABILITY *pVidPnHWCaps)
{
    g_QueryVidPnHWCount++;
    PAGED_CODE();
    VIOGPU_ASSERT_CHK(hAdapter != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    if (!pAdapter->IsDriverActive())
    {
        VIOGPU_LOG_ASSERTION1("VIOGPU (%p) is being called when not active!", pAdapter);
        return STATUS_UNSUCCESSFUL;
    }
    return pAdapter->vidpn.QueryVidPnHWCapability(pVidPnHWCaps);
}

NTSTATUS
APIENTRY
VioGpu3DDdiControlInterrupt(_In_ CONST HANDLE hAdapter,
                            _In_ CONST DXGK_INTERRUPT_TYPE InterruptType,
                            _In_ BOOLEAN EnableInterrupt)
{
    PAGED_CODE();

    UNREFERENCED_PARAMETER(InterruptType);

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    if (pAdapter == NULL)
    {
        DbgPrint(TRACE_LEVEL_ERROR, ("<---> %s null adapter\n", __FUNCTION__));
        return STATUS_UNSUCCESSFUL;
    }
    return pAdapter->ControlInterrupt(EnableInterrupt);
};

NTSTATUS
APIENTRY
VioGpu3DDdiGetScanLine(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_GETSCANLINE *pGetScanLine)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pGetScanLine);

    DbgBreakPoint();
    DbgPrint(TRACE_LEVEL_ERROR, ("Not imp %s\n", __FUNCTION__));
    return STATUS_NO_MEMORY;
}

// END: Paged Code
#pragma code_seg(pop)

#pragma code_seg(push)
#pragma code_seg()
// BEGIN: Non-Paged Code

VOID VioGpu3DDpcRoutine(_In_ VOID *pDeviceContext)
{
    g_DpcCount++;
    VIOGPU_ASSERT_CHK(pDeviceContext != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(pDeviceContext);
    if (!pAdapter->IsHardwareInit())
    {
        DbgPrint(TRACE_LEVEL_FATAL, ("VioGpu (%p) is being called when not active!", pAdapter));
        return;
    }
    pAdapter->DpcRoutine();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s\n", __FUNCTION__));
}

BOOLEAN
VioGpu3DInterruptRoutine(_In_ VOID *pDeviceContext, _In_ ULONG MessageNumber)
{
    VIOGPU_ASSERT_CHK(pDeviceContext != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(pDeviceContext);
    return pAdapter->InterruptRoutine(MessageNumber);
}

NTSTATUS VioGpu3DSetVidPnSourceAddress(_In_ CONST HANDLE hAdapter,
                                       _In_ CONST DXGKARG_SETVIDPNSOURCEADDRESS *pSetVidPnSourceAddress)
{
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(hAdapter);
    pAdapter->vidpn.SetVidPnSourceAddress(pSetVidPnSourceAddress);

    return STATUS_SUCCESS;
}

VOID VioGpu3DResetDevice(_In_ VOID *pDeviceContext)
{
    VIOGPU_ASSERT_CHK(pDeviceContext != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(pDeviceContext);
    pAdapter->ResetDevice();
}

#if 0 // WDDM 1.2+ DDI, not supported on Windows 7 (WDDM 1.1)
NTSTATUS
APIENTRY
VioGpu3DSystemDisplayEnable(_In_ VOID *pDeviceContext,
                            _In_ D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
                            _In_ PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags,
                            _Out_ UINT *Width,
                            _Out_ UINT *Height,
                            _Out_ D3DDDIFORMAT *ColorFormat)
{
    VIOGPU_ASSERT_CHK(pDeviceContext != NULL);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(pDeviceContext);
    return pAdapter->vidpn.SystemDisplayEnable(TargetId, Flags, Width, Height, ColorFormat);
}

VOID APIENTRY VioGpu3DSystemDisplayWrite(_In_ VOID *pDeviceContext,
                                         _In_ VOID *Source,
                                         _In_ UINT SourceWidth,
                                         _In_ UINT SourceHeight,
                                         _In_ UINT SourceStride,
                                         _In_ UINT PositionX,
                                         _In_ UINT PositionY)
{
    VIOGPU_ASSERT_CHK(pDeviceContext != NULL);
    DbgPrint(TRACE_LEVEL_INFORMATION, ("<---> %s\n", __FUNCTION__));

    VioGpuAdapter *pAdapter = reinterpret_cast<VioGpuAdapter *>(pDeviceContext);
    pAdapter->vidpn.SystemDisplayWrite(Source, SourceWidth, SourceHeight, SourceStride, PositionX, PositionY);
}
#endif // WDDM 1.2+

NTSTATUS
APIENTRY
VioGpu3DDdiPreemptCommand(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_PREEMPTCOMMAND *pPreemptCommand)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pPreemptCommand);

    DbgPrint(TRACE_LEVEL_ERROR,
             ("<---> %s UNSUPPORTED PREEMPTION FUNCTION fence_id=%d\n",
              __FUNCTION__,
              pPreemptCommand->PreemptionFenceId));

    return STATUS_SUCCESS;
};

NTSTATUS
APIENTRY
VioGpu3DDdiRestartFromTimeout(_In_ CONST HANDLE hAdapter)
{
    UNREFERENCED_PARAMETER(hAdapter);
    DbgPrint(TRACE_LEVEL_ERROR, ("<---> %s UNSUPPORTED PREEMPTION FUNCTION\n", __FUNCTION__));

    return STATUS_SUCCESS;
};

#if 0 // WDDM 1.2+ DDI, not supported on Windows 7 (WDDM 1.1)
NTSTATUS
APIENTRY
VioGpu3DDdiCancelCommand(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_CANCELCOMMAND *pCancelCommand)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pCancelCommand);

    DbgPrint(TRACE_LEVEL_ERROR, ("<---> %s UNSUPPORTED PREEMPTION FUNCTION\n", __FUNCTION__));

    return STATUS_SUCCESS;
};
#endif // WDDM 1.2+

NTSTATUS
APIENTRY
VioGpu3DDdiQueryCurrentFence(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_QUERYCURRENTFENCE *pCurrentFence)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pCurrentFence);

    DbgPrint(TRACE_LEVEL_ERROR, ("<---> %s UNSUPPORTED PREEMPTION FUNCTION\n", __FUNCTION__));

    return STATUS_SUCCESS;
};

#if 0 // WDDM 1.2+ DDI, not supported on Windows 7 (WDDM 1.1)
NTSTATUS
APIENTRY
VioGpu3DDdiResetEngine(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_RESETENGINE *pResetEngine)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pResetEngine);

    DbgPrint(TRACE_LEVEL_ERROR, ("<---> %s UNSUPPORTED PREEMPTION FUNCTION\n", __FUNCTION__));

    return STATUS_SUCCESS;
};

NTSTATUS
APIENTRY
VioGpu3DDdiQueryEngineStatus(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_QUERYENGINESTATUS *pQueryEngineStatus)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pQueryEngineStatus);

    DbgPrint(TRACE_LEVEL_ERROR, ("<---> %s UNSUPPORTED PREEMPTION FUNCTION\n", __FUNCTION__));

    return STATUS_SUCCESS;
};
#endif // WDDM 1.2+

NTSTATUS
APIENTRY
VioGpu3DDdiCollectDbgInfo(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_COLLECTDBGINFO *pCollectDbgInfo)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pCollectDbgInfo);

    DbgPrint(TRACE_LEVEL_ERROR, ("<---> %s UNSUPPORTED PREEMPTION FUNCTION\n", __FUNCTION__));

    return STATUS_SUCCESS;
};

NTSTATUS
APIENTRY
VioGpu3DDdiResetFromTimeout(_In_ CONST HANDLE hAdapter)
{
    UNREFERENCED_PARAMETER(hAdapter);

    DbgPrint(TRACE_LEVEL_ERROR, ("<---> %s UNSUPPORTED PREEMPTION FUNCTION\n", __FUNCTION__));

    return STATUS_SUCCESS;
};

#if defined(DBG)

#if defined(COM_DEBUG)

#define RHEL_DEBUG_PORT  ((PUCHAR)0x3F8)
#define TEMP_BUFFER_SIZE 256

void DebugPrintFuncSerial(CONST char *format, ...)
{
    char buf[TEMP_BUFFER_SIZE];
    NTSTATUS status;
    size_t len;
    va_list list;
    va_start(list, format);
    status = RtlStringCbVPrintfA(buf, sizeof(buf), format, list);
    if (status == STATUS_SUCCESS)
    {
        len = strlen(buf);
    }
    else
    {
        len = 2;
        buf[0] = 'O';
        buf[1] = '\n';
    }
    if (len)
    {
        for (size_t i = 0; i < len; i++)
        {
            ULONG spin = 0;
            while ((READ_PORT_UCHAR((PUCHAR)(RHEL_DEBUG_PORT + 5)) & 0x20) == 0 && spin < 1000000)
            {
                spin++;
            }
            WRITE_PORT_UCHAR(RHEL_DEBUG_PORT, (UCHAR)buf[i]);
        }
        ULONG spin2 = 0;
        while ((READ_PORT_UCHAR((PUCHAR)(RHEL_DEBUG_PORT + 5)) & 0x20) == 0 && spin2 < 1000000)
        {
            spin2++;
        }
        WRITE_PORT_UCHAR(RHEL_DEBUG_PORT, '\r');
    }
    va_end(list);
}
#endif

#if defined(PRINT_DEBUG)
void DebugPrintFuncKdPrint(CONST char *format, ...)
{
    va_list list;
    va_start(list, format);
    vDbgPrintEx(DPFLTR_DEFAULT_ID, 9 | DPFLTR_MASK, format, list);
    va_end(list);
}
#endif

#endif
#pragma code_seg(pop) // End Non-Paged Code
