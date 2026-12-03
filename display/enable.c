/*
 * Driver, PDEV, mode and surface management. DESIGN.md sections 9.1 and 9.2.
 *
 * There is no DrvResetPDEV: the PDEV holds nothing to carry across a mode
 * change, and GDI sets the pointer shape again on the new one.
 */

#include "driver.h"

static const DRVFN gadrvfn[] = {
    { INDEX_DrvEnablePDEV,          (PFN)DrvEnablePDEV          },
    { INDEX_DrvCompletePDEV,        (PFN)DrvCompletePDEV        },
    { INDEX_DrvDisablePDEV,         (PFN)DrvDisablePDEV         },
    { INDEX_DrvEnableSurface,       (PFN)DrvEnableSurface       },
    { INDEX_DrvDisableSurface,      (PFN)DrvDisableSurface      },
    { INDEX_DrvAssertMode,          (PFN)DrvAssertMode          },
    { INDEX_DrvGetModes,            (PFN)DrvGetModes            },
    { INDEX_DrvEscape,              (PFN)DrvEscape              },
    { INDEX_DrvGetDirectDrawInfo,   (PFN)DrvGetDirectDrawInfo   },
    { INDEX_DrvEnableDirectDraw,    (PFN)DrvEnableDirectDraw    },
    { INDEX_DrvDisableDirectDraw,   (PFN)DrvDisableDirectDraw   },
    { INDEX_DrvSetPointerShape,     (PFN)DrvSetPointerShape     },
    { INDEX_DrvMovePointer,         (PFN)DrvMovePointer         },
    { INDEX_DrvBitBlt,              (PFN)DrvBitBlt              },
    { INDEX_DrvCopyBits,            (PFN)DrvCopyBits            },
    { INDEX_DrvStretchBlt,          (PFN)DrvStretchBlt          },
    { INDEX_DrvStretchBltROP,       (PFN)DrvStretchBltROP       },
    { INDEX_DrvPlgBlt,              (PFN)DrvPlgBlt              },
    { INDEX_DrvTextOut,             (PFN)DrvTextOut             },
    { INDEX_DrvPaint,               (PFN)DrvPaint               },
    { INDEX_DrvLineTo,              (PFN)DrvLineTo              },
    { INDEX_DrvStrokePath,          (PFN)DrvStrokePath          },
    { INDEX_DrvFillPath,            (PFN)DrvFillPath            },
    { INDEX_DrvStrokeAndFillPath,   (PFN)DrvStrokeAndFillPath   },
    { INDEX_DrvAlphaBlend,          (PFN)DrvAlphaBlend          },
    { INDEX_DrvTransparentBlt,      (PFN)DrvTransparentBlt      },
    { INDEX_DrvGradientFill,        (PFN)DrvGradientFill        },
};

static const LOGFONTW glfSystem = {
    16, 7, 0, 0, 700, 0, 0, 0, ANSI_CHARSET, OUT_DEFAULT_PRECIS,
    CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY, VARIABLE_PITCH | FF_DONTCARE, L"System"
};
static const LOGFONTW glfAnsiVar = {
    12, 9, 0, 0, 400, 0, 0, 0, ANSI_CHARSET, OUT_DEFAULT_PRECIS,
    CLIP_STROKE_PRECIS, PROOF_QUALITY, VARIABLE_PITCH | FF_DONTCARE, L"MS Sans Serif"
};
static const LOGFONTW glfAnsiFix = {
    12, 9, 0, 0, 400, 0, 0, 0, ANSI_CHARSET, OUT_DEFAULT_PRECIS,
    CLIP_STROKE_PRECIS, PROOF_QUALITY, FIXED_PITCH | FF_DONTCARE, L"Courier"
};

BOOL
DrvEnableDriver(
    ULONG iEngineVersion,
    ULONG cj,
    PDRVENABLEDATA pded
    )
{
    if (iEngineVersion < DDI_DRIVER_VERSION_NT5_01 || cj < sizeof(DRVENABLEDATA)) {
        return FALSE;
    }

    pded->iDriverVersion = DDI_DRIVER_VERSION_NT5_01;
    pded->c = sizeof(gadrvfn) / sizeof(gadrvfn[0]);
    pded->pdrvfn = (DRVFN *)gadrvfn;
    vInitSimd();
    return TRUE;
}

VOID
DrvDisableDriver(
    VOID
    )
{
}

/* ---- Modes -------------------------------------------------------------- */

/*
 * Fetch the miniport's mode list. The caller frees *ppInfo with EngFreeMem.
 * Returns the number of modes, or 0 on failure.
 */
static ULONG
cGetModes(
    HANDLE hDriver,
    PVIDEO_MODE_INFORMATION *ppInfo
    )
{
    VIDEO_NUM_MODES numModes;
    PVIDEO_MODE_INFORMATION pInfo;
    ULONG cjInfo;
    ULONG cjReturned;

    *ppInfo = NULL;
    if (EngDeviceIoControl(hDriver, IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES, NULL, 0,
                           &numModes, sizeof(numModes), &cjReturned) != 0 ||
        numModes.NumModes == 0 ||
        numModes.ModeInformationLength != sizeof(VIDEO_MODE_INFORMATION)) {
        return 0;
    }

    cjInfo = numModes.NumModes * sizeof(VIDEO_MODE_INFORMATION);
    pInfo = EngAllocMem(FL_ZERO_MEMORY, cjInfo, ALLOC_TAG);
    if (pInfo == NULL) {
        return 0;
    }
    if (EngDeviceIoControl(hDriver, IOCTL_VIDEO_QUERY_AVAIL_MODES, NULL, 0,
                           pInfo, cjInfo, &cjReturned) != 0) {
        EngFreeMem(pInfo);
        return 0;
    }

    *ppInfo = pInfo;
    return numModes.NumModes;
}

static BOOL
bUsableMode(
    const VIDEO_MODE_INFORMATION *pInfo
    )
{
    return pInfo->NumberOfPlanes == 1 && pInfo->BitsPerPlane == 32 &&
           (pInfo->AttributeFlags & VIDEO_MODE_GRAPHICS) != 0;
}

ULONG
DrvGetModes(
    HANDLE hDriver,
    ULONG cjSize,
    DEVMODEW *pdm
    )
{
    PVIDEO_MODE_INFORMATION pInfo;
    ULONG cModes;
    ULONG cjOut = 0;
    ULONG i;

    cModes = cGetModes(hDriver, &pInfo);
    if (cModes == 0) {
        return 0;
    }

    for (i = 0; i < cModes; i++) {
        if (!bUsableMode(&pInfo[i])) {
            continue;
        }
        if (pdm != NULL) {
            if (cjSize - cjOut < sizeof(DEVMODEW)) {
                break;
            }
            memset(pdm, 0, sizeof(DEVMODEW));
            memcpy(pdm->dmDeviceName, DLL_NAME, sizeof(DLL_NAME));
            pdm->dmSpecVersion = DM_SPECVERSION;
            pdm->dmDriverVersion = DM_SPECVERSION;
            pdm->dmSize = sizeof(DEVMODEW);
            pdm->dmDriverExtra = 0;
            pdm->dmBitsPerPel = 32;
            pdm->dmPelsWidth = pInfo[i].VisScreenWidth;
            pdm->dmPelsHeight = pInfo[i].VisScreenHeight;
            pdm->dmDisplayFrequency = pInfo[i].Frequency;
            pdm->dmDisplayFlags = 0;
            pdm->dmFields = DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT |
                            DM_DISPLAYFREQUENCY | DM_DISPLAYFLAGS;
            pdm++;
        }
        cjOut += sizeof(DEVMODEW);
    }

    EngFreeMem(pInfo);
    return cjOut;
}

/* Pick the miniport mode that matches a DEVMODE; all-zero means "default". */
static BOOL
bFindMode(
    PPDEV ppdev,
    const DEVMODEW *pdm,
    PVIDEO_MODE_INFORMATION pFound
    )
{
    PVIDEO_MODE_INFORMATION pInfo;
    ULONG cModes;
    ULONG i;
    BOOL bDefault = pdm->dmBitsPerPel == 0 && pdm->dmPelsWidth == 0 && pdm->dmPelsHeight == 0;
    BOOL bFound = FALSE;

    cModes = cGetModes(ppdev->hDriver, &pInfo);
    for (i = 0; i < cModes && !bFound; i++) {
        if (!bUsableMode(&pInfo[i])) {
            continue;
        }
        if (bDefault ||
            (pdm->dmBitsPerPel == 32 &&
             pdm->dmPelsWidth == pInfo[i].VisScreenWidth &&
             pdm->dmPelsHeight == pInfo[i].VisScreenHeight &&
             (pdm->dmDisplayFrequency <= 1 || pdm->dmDisplayFrequency == pInfo[i].Frequency))) {
            *pFound = pInfo[i];
            bFound = TRUE;
        }
    }
    if (pInfo != NULL) {
        EngFreeMem(pInfo);
    }
    return bFound;
}

/* Ask the miniport to (re)establish ppdev->ulMode on the host. */
BOOL
bSetMode(
    PPDEV ppdev
    )
{
    ULONG cjReturned;

    return EngDeviceIoControl(ppdev->hDriver, IOCTL_VIDEO_SET_CURRENT_MODE,
                              &ppdev->ulMode, sizeof(ppdev->ulMode), NULL, 0, &cjReturned) == 0;
}

/* ---- PDEV --------------------------------------------------------------- */

DHPDEV
DrvEnablePDEV(
    DEVMODEW *pdm,
    LPWSTR pwszLogAddress,
    ULONG cPat,
    HSURF *phsurfPatterns,
    ULONG cjCaps,
    ULONG *pdevcaps,
    ULONG cjDevInfo,
    DEVINFO *pdi,
    HDEV hdev,
    LPWSTR pwszDeviceName,
    HANDLE hDriver
    )
{
    PPDEV ppdev;
    VIDEO_MODE_INFORMATION mode;
    GDIINFO gdi;
    DEVINFO devinfo;

    UNREFERENCED_PARAMETER(pwszLogAddress);
    UNREFERENCED_PARAMETER(cPat);
    UNREFERENCED_PARAMETER(phsurfPatterns);
    UNREFERENCED_PARAMETER(hdev);
    UNREFERENCED_PARAMETER(pwszDeviceName);

    ppdev = EngAllocMem(FL_ZERO_MEMORY, sizeof(PDEV), ALLOC_TAG);
    if (ppdev == NULL) {
        return NULL;
    }
    ppdev->hDriver = hDriver;

    if (!bFindMode(ppdev, pdm, &mode)) {
        LOG(("no mode for %ux%u %ubpp\n", pdm->dmPelsWidth, pdm->dmPelsHeight, pdm->dmBitsPerPel));
        EngFreeMem(ppdev);
        return NULL;
    }
    ppdev->ulMode = mode.ModeIndex;
    ppdev->cxScreen = mode.VisScreenWidth;
    ppdev->cyScreen = mode.VisScreenHeight;
    ppdev->lDelta = mode.ScreenStride;
    ppdev->ulRefresh = mode.Frequency;

    ppdev->hpalDefault = EngCreatePalette(PAL_BITFIELDS, 0, NULL,
                                          mode.RedMask, mode.GreenMask, mode.BlueMask);
    if (ppdev->hpalDefault == NULL) {
        EngFreeMem(ppdev);
        return NULL;
    }

    memset(&gdi, 0, sizeof(gdi));
    gdi.ulVersion = GDI_DRIVER_VERSION;
    gdi.ulTechnology = DT_RASDISPLAY;
    gdi.ulHorzSize = mode.XMillimeter;
    gdi.ulVertSize = mode.YMillimeter;
    gdi.ulHorzRes = mode.VisScreenWidth;
    gdi.ulVertRes = mode.VisScreenHeight;
    gdi.ulPanningHorzRes = 0;
    gdi.ulPanningVertRes = 0;
    gdi.cBitsPixel = 32;
    gdi.cPlanes = 1;
    gdi.ulNumColors = (ULONG)-1;
    gdi.ulVRefresh = mode.Frequency;
    gdi.ulBltAlignment = 1;
    gdi.ulLogPixelsX = pdm->dmLogPixels != 0 ? pdm->dmLogPixels : 96;
    gdi.ulLogPixelsY = gdi.ulLogPixelsX;
    gdi.flTextCaps = TC_RA_ABLE;
    gdi.ulDACRed = 8;
    gdi.ulDACGreen = 8;
    gdi.ulDACBlue = 8;
    gdi.ulAspectX = 0x24;
    gdi.ulAspectY = 0x24;
    gdi.ulAspectXY = 0x33;
    gdi.xStyleStep = 1;
    gdi.yStyleStep = 1;
    gdi.denStyleStep = 3;
    gdi.ulNumPalReg = 0;
    gdi.ciDevice.Red.x = 6700;
    gdi.ciDevice.Red.y = 3300;
    gdi.ciDevice.Green.x = 2100;
    gdi.ciDevice.Green.y = 7100;
    gdi.ciDevice.Blue.x = 1400;
    gdi.ciDevice.Blue.y = 800;
    gdi.ciDevice.Cyan.x = 1750;
    gdi.ciDevice.Cyan.y = 3950;
    gdi.ciDevice.Magenta.x = 4050;
    gdi.ciDevice.Magenta.y = 2050;
    gdi.ciDevice.Yellow.x = 4400;
    gdi.ciDevice.Yellow.y = 5200;
    gdi.ciDevice.AlignmentWhite.x = 3127;
    gdi.ciDevice.AlignmentWhite.y = 3290;
    gdi.ciDevice.RedGamma = 20000;
    gdi.ciDevice.GreenGamma = 20000;
    gdi.ciDevice.BlueGamma = 20000;
    gdi.ulPrimaryOrder = PRIMARY_ORDER_CBA;
    gdi.ulHTPatternSize = HT_PATSIZE_4x4_M;
    gdi.ulHTOutputFormat = HT_FORMAT_32BPP;
    gdi.flHTFlags = HT_FLAG_ADDITIVE_PRIMS;
    memcpy(pdevcaps, &gdi, min(cjCaps, sizeof(gdi)));

    memset(&devinfo, 0, sizeof(devinfo));
    devinfo.flGraphicsCaps = GCAPS_OPAQUERECT;
    devinfo.flGraphicsCaps2 = GCAPS2_ALPHACURSOR;
    devinfo.lfDefaultFont = glfSystem;
    devinfo.lfAnsiVarFont = glfAnsiVar;
    devinfo.lfAnsiFixFont = glfAnsiFix;
    devinfo.cFonts = 0;
    devinfo.iDitherFormat = BMF_32BPP;
    devinfo.cxDither = 8;
    devinfo.cyDither = 8;
    devinfo.hpalDefault = ppdev->hpalDefault;
    memcpy(pdi, &devinfo, min(cjDevInfo, sizeof(devinfo)));

    vEnableSimd(ppdev);
    LOG(("PDEV enabled: mode %u, %dx%d\n", ppdev->ulMode, ppdev->cxScreen, ppdev->cyScreen));
    return (DHPDEV)ppdev;
}

VOID
DrvCompletePDEV(
    DHPDEV dhpdev,
    HDEV hdev
    )
{
    ((PPDEV)dhpdev)->hdevEng = hdev;
}

VOID
DrvDisablePDEV(
    DHPDEV dhpdev
    )
{
    PPDEV ppdev = (PPDEV)dhpdev;

    vDisableSimd(ppdev);
    EngDeletePalette(ppdev->hpalDefault);
    EngFreeMem(ppdev);
}

/* ---- Escape ------------------------------------------------------------- */

/*
 * The resize helper's way in from user mode (DESIGN.md 5.6): ExtEscape with
 * VIOGPU_ESCAPE_GET_PREFERRED_MODE returns the miniport's preferred size.
 */
ULONG
DrvEscape(
    SURFOBJ *pso,
    ULONG iEsc,
    ULONG cjIn,
    PVOID pvIn,
    ULONG cjOut,
    PVOID pvOut
    )
{
    PPDEV ppdev = (PPDEV)pso->dhpdev;
    VIOGPU_PREFERRED_MODE preferred;
    ULONG cjReturned;

    switch (iEsc) {
    case QUERYESCSUPPORT:
        return cjIn >= sizeof(ULONG) && pvIn != NULL &&
               (*(ULONG *)pvIn == VIOGPU_ESCAPE_GET_PREFERRED_MODE ||
#if DBG
                *(ULONG *)pvIn == VIOGPU_ESCAPE_SET_SOURCE ||
#endif
                *(ULONG *)pvIn == VIOGPU_ESCAPE_FLUSH_CONTROL ||
                *(ULONG *)pvIn == VIOGPU_ESCAPE_SIMD_CONTROL ||
                *(ULONG *)pvIn == VIOGPU_ESCAPE_PROBE ||
                *(ULONG *)pvIn == VIOGPU_ESCAPE_GET_VIDEO_MEMORY);

    /* Timing only (ddtest ioctl): stamp the time stamp counter around the IOCTL. */
    case VIOGPU_ESCAPE_PROBE: {
        ULONGLONG escape = __rdtsc();
        ULONGLONG call;
        VIOGPU_PROBE probe;

        if (cjIn < sizeof(probe) || pvIn == NULL || cjOut < sizeof(probe) || pvOut == NULL) {
            return 0;
        }
        memcpy(&probe, pvIn, sizeof(probe));
        call = __rdtsc();
        if (EngDeviceIoControl(ppdev->hDriver, IOCTL_VIOGPU_PROBE, &probe, sizeof(probe),
                               &probe, sizeof(probe), &cjReturned) != 0) {
            return 0;
        }
        probe.Return = __rdtsc();
        probe.Escape = escape;
        probe.Call = call;
        memcpy(pvOut, &probe, sizeof(probe));
        return 1;
    }

#if DBG
    /* Testing only: point the host at another region of video memory (12.4). */
    case VIOGPU_ESCAPE_SET_SOURCE: {
        ULONG offset;

        if (cjIn < sizeof(offset) || pvIn == NULL) {
            return 0;
        }
        memcpy(&offset, pvIn, sizeof(offset));
        return EngDeviceIoControl(ppdev->hDriver, IOCTL_VIOGPU_SET_SOURCE, &offset, sizeof(offset),
                                  NULL, 0, &cjReturned) == 0;
    }
#endif

    case VIOGPU_ESCAPE_FLUSH_CONTROL: {
        VIOGPU_FLUSH_CONTROL control;
        VIOGPU_FLUSH_STATS stats;

        if (cjIn < sizeof(control) || pvIn == NULL || cjOut < sizeof(stats) || pvOut == NULL) {
            return 0;
        }
        memcpy(&control, pvIn, sizeof(control));
        if (EngDeviceIoControl(ppdev->hDriver, IOCTL_VIOGPU_FLUSH_CONTROL,
                               &control, sizeof(control),
                               &stats, sizeof(stats), &cjReturned) != 0) {
            return 0;
        }
        memcpy(pvOut, &stats, sizeof(stats));
        return 1;
    }

    case VIOGPU_ESCAPE_SIMD_CONTROL: {
        VIOGPU_SIMD_CONTROL control;
        VIOGPU_SIMD_STATE state;

        if (cjIn < sizeof(control) || pvIn == NULL || cjOut < sizeof(state) || pvOut == NULL) {
            return 0;
        }
        memcpy(&control, pvIn, sizeof(control));
        /* A change needs the miniport's tuning switch, as its own controls do. */
        if (control.Enable != VIOGPU_SIMD_KEEP || control.MinPixels != VIOGPU_SIMD_KEEP) {
            VIOGPU_FLUSH_CONTROL query;
            VIOGPU_FLUSH_STATS stats;

            query.HoldOffMs = VIOGPU_HOLDOFF_KEEP;
            query.Note = 0;
            query.BurstMaxMs = VIOGPU_HOLDOFF_KEEP;
            query.Shared = VIOGPU_HOLDOFF_KEEP;
            query.SharedCursor = VIOGPU_HOLDOFF_KEEP;
            if (EngDeviceIoControl(ppdev->hDriver, IOCTL_VIOGPU_FLUSH_CONTROL,
                                   &query, sizeof(query), &stats, sizeof(stats), &cjReturned) != 0 ||
                !stats.Tuning) {
                return 0;
            }
        }
        vSimdControl(ppdev, &control, &state);
        memcpy(pvOut, &state, sizeof(state));
        return 1;
    }

    case VIOGPU_ESCAPE_GET_VIDEO_MEMORY: {
        VIOGPU_VIDEO_MEMORY layout;

        if (cjOut < sizeof(layout) || pvOut == NULL ||
            EngDeviceIoControl(ppdev->hDriver, IOCTL_VIOGPU_GET_VIDEO_MEMORY, NULL, 0,
                               &layout, sizeof(layout), &cjReturned) != 0) {
            return 0;
        }
        memcpy(pvOut, &layout, sizeof(layout));
        return 1;
    }

    case VIOGPU_ESCAPE_GET_PREFERRED_MODE:
        if (cjOut < sizeof(preferred) || pvOut == NULL ||
            EngDeviceIoControl(ppdev->hDriver, IOCTL_VIOGPU_GET_PREFERRED_MODE, NULL, 0,
                               &preferred, sizeof(preferred), &cjReturned) != 0) {
            return 0;
        }
        memcpy(pvOut, &preferred, sizeof(preferred));
        return 1;

    default:
        return 0;
    }
}

/* ---- Surface ------------------------------------------------------------ */

HSURF
DrvEnableSurface(
    DHPDEV dhpdev
    )
{
    PPDEV ppdev = (PPDEV)dhpdev;
    VIDEO_MEMORY videoMemory;
    VIDEO_MEMORY_INFORMATION memoryInfo;
    HSURF hsurf;
    SIZEL sizl;
    ULONG cjReturned;

    if (!bSetMode(ppdev)) {
        LOG(("set mode %u failed\n", ppdev->ulMode));
        return NULL;
    }

    videoMemory.RequestedVirtualAddress = NULL;
    if (EngDeviceIoControl(ppdev->hDriver, IOCTL_VIDEO_MAP_VIDEO_MEMORY,
                           &videoMemory, sizeof(videoMemory),
                           &memoryInfo, sizeof(memoryInfo), &cjReturned) != 0) {
        LOG(("map video memory failed\n"));
        return NULL;
    }
    ppdev->pjScreen = memoryInfo.FrameBufferBase;

    /* Without the layout DirectDraw gets no heap, as before. */
    {
        VIOGPU_VIDEO_MEMORY layout;

        if (EngDeviceIoControl(ppdev->hDriver, IOCTL_VIOGPU_GET_VIDEO_MEMORY, NULL, 0,
                               &layout, sizeof(layout), &cjReturned) == 0 &&
            layout.HeapOffset + layout.HeapBytes <= layout.TotalBytes) {
            ppdev->ulVramBytes = layout.TotalBytes;
            ppdev->ulHeapOffset = layout.HeapOffset;
            ppdev->ulHeapBytes = layout.HeapBytes;
            ppdev->ulCompositeOffset = layout.CompositeOffset;
            ppdev->ulCompositeBytes = layout.CompositeBytes;
        } else {
            ppdev->ulVramBytes = memoryInfo.FrameBufferLength;
            ppdev->ulHeapOffset = 0;
            ppdev->ulHeapBytes = 0;
            ppdev->ulCompositeOffset = 0;
            ppdev->ulCompositeBytes = 0;
        }

        /* The overlay needs a heap for its surface and a composite region the screen fits in. */
        ppdev->bOverlayCaps =
            ppdev->ulHeapBytes != 0 && (ppdev->ulCompositeOffset & 3) == 0 &&
            ppdev->ulCompositeOffset >= ppdev->ulHeapOffset + ppdev->ulHeapBytes &&
            ppdev->ulCompositeBytes >= (ULONG)ppdev->lDelta * (ULONG)ppdev->cyScreen &&
            ppdev->ulCompositeOffset <= ppdev->ulVramBytes &&
            ppdev->ulCompositeBytes <= ppdev->ulVramBytes - ppdev->ulCompositeOffset;
        ppdev->bOverlay = FALSE;
        vFlipReset(ppdev);
        LOG(("video memory %u bytes, heap %u bytes at %x, composite %u bytes at %x, overlay %s\n",
             ppdev->ulVramBytes, ppdev->ulHeapBytes, ppdev->ulHeapOffset, ppdev->ulCompositeBytes,
             ppdev->ulCompositeOffset, ppdev->bOverlayCaps ? "available" : "not available"));
    }

    /* Without the cursor buffer every pointer shape is declined. */
    ppdev->bHwCursor = FALSE;
    if (EngDeviceIoControl(ppdev->hDriver, IOCTL_VIOGPU_GET_CURSOR_BUFFER, NULL, 0,
                           &ppdev->pjCursor, sizeof(ppdev->pjCursor), &cjReturned) != 0) {
        ppdev->pjCursor = NULL;
    }

    /* Without the shared slots every flush is an IOCTL, as with an older miniport. */
    if (EngDeviceIoControl(ppdev->hDriver, IOCTL_VIOGPU_GET_FLUSH_SHARED, NULL, 0,
                           &ppdev->pShared, sizeof(ppdev->pShared), &cjReturned) != 0 ||
        cjReturned < sizeof(ppdev->pShared)) {
        ppdev->pShared = NULL;
    }

    /*
     * A device-managed surface whose bits GDI may also touch directly: every
     * drawing call is hooked so the driver sees what changed, and each hook
     * hands the same SURFOBJ to the matching Eng routine.
     */
    sizl.cx = ppdev->cxScreen;
    sizl.cy = ppdev->cyScreen;
    hsurf = EngCreateDeviceSurface((DHSURF)ppdev, sizl, BMF_32BPP);
    if (hsurf == NULL) {
        LOG(("EngCreateDeviceSurface failed\n"));
        return NULL;
    }
    if (!EngModifySurface(hsurf, ppdev->hdevEng, FLUSH_HOOKS, 0, (DHSURF)ppdev,
                          ppdev->pjScreen, ppdev->lDelta, NULL)) {
        LOG(("EngModifySurface failed\n"));
        EngDeleteSurface(hsurf);
        return NULL;
    }

    ppdev->hsurf = hsurf;
    ppdev->bDirty = FALSE;
    LOG(("surface enabled: bits %p delta %d\n", ppdev->pjScreen, ppdev->lDelta));
    return hsurf;
}

VOID
DrvDisableSurface(
    DHPDEV dhpdev
    )
{
    PPDEV ppdev = (PPDEV)dhpdev;
    VIDEO_MEMORY videoMemory;
    ULONG cjReturned;

    if (ppdev->hsurf != NULL) {
        EngDeleteSurface(ppdev->hsurf);
        ppdev->hsurf = NULL;
    }
    ppdev->bDirty = FALSE;
    ppdev->pjCursor = NULL;
    ppdev->pShared = NULL;
    ppdev->bHwCursor = FALSE;
    ppdev->bOverlay = FALSE;            /* the composite region goes with the mapping */
    vFlipReset(ppdev);

    if (ppdev->pjScreen != NULL) {
        videoMemory.RequestedVirtualAddress = ppdev->pjScreen;
        EngDeviceIoControl(ppdev->hDriver, IOCTL_VIDEO_UNMAP_VIDEO_MEMORY,
                           &videoMemory, sizeof(videoMemory), NULL, 0, &cjReturned);
        ppdev->pjScreen = NULL;
    }
}

BOOL
DrvAssertMode(
    DHPDEV dhpdev,
    BOOL bEnable
    )
{
    PPDEV ppdev = (PPDEV)dhpdev;
    ULONG cjReturned;

    LOG(("assert mode %d\n", bEnable));

    if (!bEnable) {
        /*
         * Hand the display back (full-screen text, another PDEV taking over).
         * The mode set on the way back shows GDI's buffer, so forget any flip.
         */
        ppdev->bDirty = FALSE;
        vFlipReset(ppdev);
        return EngDeviceIoControl(ppdev->hDriver, IOCTL_VIDEO_RESET_DEVICE,
                                  NULL, 0, NULL, 0, &cjReturned) == 0;
    }

    if (!bSetMode(ppdev)) {
        return FALSE;
    }

    /* The miniport cleared the framebuffer; GDI repaints the desktop next. */
    vDirtyAll(ppdev);
    vFlush(ppdev);

    /* The mode set pointed the host back at the primary; a shown overlay needs the composite. */
    vOverlayAssertMode(ppdev);
    return TRUE;
}
