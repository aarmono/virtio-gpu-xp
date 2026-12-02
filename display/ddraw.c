/*
 * DirectDraw (DESIGN.md 9.5 and 12).
 *
 * DdMapMemory maps video memory (the framebuffer, and the off-screen heap
 * after it when the miniport could allocate one) into the application's
 * process, and the Lock/Unlock callbacks record what the application may have
 * written to the primary so that it is flushed to the host. Without them such
 * writes would bypass the drawing hooks and never reach the screen.
 *
 * With a heap, off-screen surfaces in the primary's format can live in video
 * memory, and DdBlt does colour fills, copies, stretches and source colour
 * keys between such surfaces and the primary in the guest CPU (12.5). Only
 * the capabilities for those cases are reported; DirectDraw emulates the rest.
 */

#include "driver.h"

/* The DirectDraw return codes are built on COM values the kernel headers lack. */
#define VIOGPU_DD_OK                    0x00000000
#define VIOGPU_DDERR_GENERIC            0x80004005
#define VIOGPU_DDERR_UNSUPPORTED        0x80004001
#define VIOGPU_DDERR_INVALIDPIXELFORMAT 0x88760091
#define VIOGPU_DDERR_INVALIDRECT        0x88760096

#define VIOGPU_RGB_MASK 0x00FFFFFF      /* the X byte of X8R8G8B8 is not compared */

static BOOL
bIsPrimary(
    PDD_SURFACE_LOCAL lpSurface
    )
{
    return lpSurface != NULL && (lpSurface->ddsCaps.dwCaps & DDSCAPS_PRIMARYSURFACE) != 0;
}

/* Map video memory into, or out of, the process using DirectDraw. */
static DWORD APIENTRY
DdMapMemory(
    PDD_MAPMEMORYDATA lpMapMemory
    )
{
    PPDEV ppdev = (PPDEV)lpMapMemory->lpDD->dhpdev;
    VIDEO_SHARE_MEMORY share;
    VIDEO_SHARE_MEMORY_INFORMATION info;
    ULONG cjReturned;

    share.ProcessHandle = lpMapMemory->hProcess;
    share.ViewOffset = 0;

    if (lpMapMemory->bMap) {
        share.ViewSize = ppdev->ulVramBytes;
        share.RequestedVirtualAddress = NULL;
        if (EngDeviceIoControl(ppdev->hDriver, IOCTL_VIDEO_SHARE_VIDEO_MEMORY,
                               &share, sizeof(share), &info, sizeof(info), &cjReturned) != 0) {
            LOG(("dd map memory failed\n"));
            lpMapMemory->ddRVal = VIOGPU_DDERR_GENERIC;
            return DDHAL_DRIVER_HANDLED;
        }
        lpMapMemory->fpProcess = (FLATPTR)info.VirtualAddress;
    } else {
        share.ViewSize = 0;
        share.RequestedVirtualAddress = (PVOID)lpMapMemory->fpProcess;
        EngDeviceIoControl(ppdev->hDriver, IOCTL_VIDEO_UNSHARE_VIDEO_MEMORY,
                           &share, sizeof(share), NULL, 0, &cjReturned);
    }

    lpMapMemory->ddRVal = VIOGPU_DD_OK;
    return DDHAL_DRIVER_HANDLED;
}

/* Note the area of the primary an application is about to write. */
static DWORD APIENTRY
DdLock(
    PDD_LOCKDATA lpLock
    )
{
    PPDEV ppdev = (PPDEV)lpLock->lpDD->dhpdev;
    RECTL rcl;

    /* Off-screen surfaces are not seen by the host, so their locks flush nothing. */
    if (bIsPrimary(lpLock->lpDDSurface) && (lpLock->dwFlags & DDLOCK_READONLY) == 0) {
        if (lpLock->bHasRect) {
            rcl = lpLock->rArea;
        } else {
            rcl.left = 0;
            rcl.top = 0;
            rcl.right = ppdev->cxScreen;
            rcl.bottom = ppdev->cyScreen;
        }

        /* Locks can overlap in time, so accumulate until an unlock. */
        if (ppdev->bDdLocked) {
            ppdev->rclDdLock.left = min(ppdev->rclDdLock.left, rcl.left);
            ppdev->rclDdLock.top = min(ppdev->rclDdLock.top, rcl.top);
            ppdev->rclDdLock.right = max(ppdev->rclDdLock.right, rcl.right);
            ppdev->rclDdLock.bottom = max(ppdev->rclDdLock.bottom, rcl.bottom);
        } else {
            ppdev->rclDdLock = rcl;
            ppdev->bDdLocked = TRUE;
        }
    }

    /* DirectDraw works out the surface pointer from the mapping itself. */
    return DDHAL_DRIVER_NOTHANDLED;
}

/* Send what was locked for writing to the host. */
static DWORD APIENTRY
DdUnlock(
    PDD_UNLOCKDATA lpUnlock
    )
{
    PPDEV ppdev = (PPDEV)lpUnlock->lpDD->dhpdev;

    if (bIsPrimary(lpUnlock->lpDDSurface) && ppdev->bDdLocked) {
        ppdev->bDdLocked = FALSE;
        vFlushRect(ppdev, &ppdev->rclDdLock);
    }
    return DDHAL_DRIVER_NOTHANDLED;
}

/*
 * Video memory holds only surfaces in the primary's format, which is all
 * DdBlt handles. Anything else is refused here and lands in system memory.
 */
static DWORD APIENTRY
DdCanCreateSurface(
    PDD_CANCREATESURFACEDATA lpCanCreateSurface
    )
{
    DWORD caps = lpCanCreateSurface->lpDDSurfaceDesc->ddsCaps.dwCaps;

    if (lpCanCreateSurface->bIsDifferentPixelFormat && (caps & DDSCAPS_SYSTEMMEMORY) == 0) {
        lpCanCreateSurface->ddRVal = VIOGPU_DDERR_INVALIDPIXELFORMAT;
    } else {
        lpCanCreateSurface->ddRVal = VIOGPU_DD_OK;
    }
    return DDHAL_DRIVER_HANDLED;
}

/*
 * The kernel address of a surface's top-left pixel, or NULL if the surface
 * is not wholly inside video memory (a system-memory surface, which DdBlt is
 * never meant to see, or a bad description). Video-memory surfaces' fpVidMem
 * is an offset from the start of the framebuffer, like the primary's 0.
 */
static PBYTE
pjSurfaceBits(
    PPDEV ppdev,
    PDD_SURFACE_LOCAL lpSurface
    )
{
    PDD_SURFACE_GLOBAL gbl = lpSurface->lpGbl;
    ULONG start;
    ULONG bytes;

    if ((lpSurface->ddsCaps.dwCaps & DDSCAPS_SYSTEMMEMORY) != 0 || gbl->lPitch <= 0 ||
        gbl->wWidth == 0 || gbl->wHeight == 0 || (ULONG)gbl->lPitch < gbl->wWidth * 4) {
        return NULL;
    }
    start = (ULONG)gbl->fpVidMem;
    bytes = (gbl->wHeight - 1) * (ULONG)gbl->lPitch + gbl->wWidth * 4;
    if (start > ppdev->ulVramBytes || bytes > ppdev->ulVramBytes - start) {
        return NULL;
    }
    return ppdev->pjScreen + start;
}

static BOOL
bRectInSurface(
    const RECTL *prcl,
    PDD_SURFACE_LOCAL lpSurface
    )
{
    return prcl->left >= 0 && prcl->top >= 0 && prcl->left < prcl->right &&
           prcl->top < prcl->bottom && (ULONG)prcl->right <= lpSurface->lpGbl->wWidth &&
           (ULONG)prcl->bottom <= lpSurface->lpGbl->wHeight;
}

static VOID
vFill(
    PBYTE pjDst,
    LONG lDst,
    const RECTL *prcl,
    ULONG ulColor
    )
{
    LONG cx = prcl->right - prcl->left;
    LONG x;
    LONG y;

    pjDst += prcl->top * lDst + prcl->left * 4;
    for (y = prcl->top; y < prcl->bottom; y++, pjDst += lDst) {
        PULONG pul = (PULONG)pjDst;

        for (x = 0; x < cx; x++) {
            pul[x] = ulColor;
        }
    }
}

/* A 1:1 copy. Source and destination may be the same surface and overlap. */
static VOID
vCopy(
    PBYTE pjDst,
    LONG lDst,
    const RECTL *prclDst,
    PBYTE pjSrc,
    LONG lSrc,
    const RECTL *prclSrc
    )
{
    LONG cx = prclDst->right - prclDst->left;
    LONG cy = prclDst->bottom - prclDst->top;
    LONG cj = cx * 4;
    LONG y;

    pjDst += prclDst->top * lDst + prclDst->left * 4;
    pjSrc += prclSrc->top * lSrc + prclSrc->left * 4;

    /* Moving down within one surface: go bottom up so rows are read before they are written. */
    if (pjDst > pjSrc) {
        pjDst += (cy - 1) * lDst;
        pjSrc += (cy - 1) * lSrc;
        lDst = -lDst;
        lSrc = -lSrc;
    }

    for (y = 0; y < cy; y++, pjDst += lDst, pjSrc += lSrc) {
        if (pjDst > pjSrc && pjDst < pjSrc + cj) {
            /* Same row moving right: copy from the end. */
            PULONG pulDst = (PULONG)pjDst;
            PULONG pulSrc = (PULONG)pjSrc;
            LONG x;

            for (x = cx - 1; x >= 0; x--) {
                pulDst[x] = pulSrc[x];
            }
        } else {
            memcpy(pjDst, pjSrc, cj);
        }
    }
}

/* A 1:1 copy that skips source pixels equal to the key. No overlap. */
static VOID
vCopyKey(
    PBYTE pjDst,
    LONG lDst,
    const RECTL *prclDst,
    PBYTE pjSrc,
    LONG lSrc,
    const RECTL *prclSrc,
    ULONG ulKey
    )
{
    LONG cx = prclDst->right - prclDst->left;
    LONG y;

    ulKey &= VIOGPU_RGB_MASK;
    pjDst += prclDst->top * lDst + prclDst->left * 4;
    pjSrc += prclSrc->top * lSrc + prclSrc->left * 4;

    for (y = prclDst->top; y < prclDst->bottom; y++, pjDst += lDst, pjSrc += lSrc) {
        PULONG pulDst = (PULONG)pjDst;
        PULONG pulSrc = (PULONG)pjSrc;
        PULONG pulEnd = pulSrc + cx;

        for (; pulSrc < pulEnd; pulSrc++, pulDst++) {
            ULONG ul = *pulSrc;

            if (((ul ^ ulKey) & VIOGPU_RGB_MASK) != 0) {
                *pulDst = ul;
            }
        }
    }
}

/*
 * Stretch or shrink with nearest-neighbour sampling, and skip source pixels
 * equal to the key if bKey. Source and destination must not overlap.
 */
static VOID
vStretch(
    PBYTE pjDst,
    LONG lDst,
    const RECTL *prclDst,
    PBYTE pjSrc,
    LONG lSrc,
    const RECTL *prclSrc,
    BOOL bKey,
    ULONG ulKey
    )
{
    LONG cxDst = prclDst->right - prclDst->left;
    LONG cyDst = prclDst->bottom - prclDst->top;
    /*
     * 16.16 fixed point. A source wider or taller than 65535 pixels would
     * overflow the step and sample the wrong pixels, but only inside its own
     * rectangle.
     */
    ULONG ulStepX = ((ULONG)(prclSrc->right - prclSrc->left) << 16) / (ULONG)cxDst;
    ULONG ulStepY = ((ULONG)(prclSrc->bottom - prclSrc->top) << 16) / (ULONG)cyDst;
    ULONG ulY = ulStepY / 2;
    LONG x;
    LONG y;

    ulKey &= VIOGPU_RGB_MASK;
    pjDst += prclDst->top * lDst + prclDst->left * 4;
    pjSrc += prclSrc->top * lSrc + prclSrc->left * 4;

    for (y = 0; y < cyDst; y++, pjDst += lDst, ulY += ulStepY) {
        PULONG pulDst = (PULONG)pjDst;
        PULONG pulSrc = (PULONG)(pjSrc + (ulY >> 16) * lSrc);
        ULONG ulX = ulStepX / 2;

        if (bKey) {
            for (x = 0; x < cxDst; x++, ulX += ulStepX) {
                ULONG ul = pulSrc[ulX >> 16];

                if ((ul & VIOGPU_RGB_MASK) != ulKey) {
                    pulDst[x] = ul;
                }
            }
        } else {
            for (x = 0; x < cxDst; x++, ulX += ulStepX) {
                pulDst[x] = pulSrc[ulX >> 16];
            }
        }
    }
}

/*
 * Blits between video-memory surfaces and the primary (DESIGN.md 12.5):
 * colour fill, SRCCOPY with or without stretching, and a source colour key.
 * On Windows 2000 and later DirectDraw sends one call per clip rectangle, so
 * IsClipped is always FALSE. A blit to the primary ends with one flush.
 * The ROP arrives as its index alone, 0x00CC0000 for SRCCOPY's 0x00CC0020.
 */
static DWORD APIENTRY
DdBlt(
    PDD_BLTDATA lpBlt
    )
{
    PPDEV ppdev = (PPDEV)lpBlt->lpDD->dhpdev;
    PDD_SURFACE_LOCAL lpDst = lpBlt->lpDDDestSurface;
    PDD_SURFACE_LOCAL lpSrc = lpBlt->lpDDSrcSurface;
    DWORD dwFlags = lpBlt->dwFlags;
    RECTL rclDst = lpBlt->rDest;
    RECTL rclSrc = lpBlt->rSrc;
    PBYTE pjDst;
    PBYTE pjSrc;
    BOOL bKey = FALSE;
    ULONG ulKey = 0;

    pjDst = pjSurfaceBits(ppdev, lpDst);
    if (pjDst == NULL) {
        return DDHAL_DRIVER_NOTHANDLED;
    }
    if (!bRectInSurface(&rclDst, lpDst)) {
        lpBlt->ddRVal = VIOGPU_DDERR_INVALIDRECT;
        return DDHAL_DRIVER_HANDLED;
    }

    if (dwFlags & DDBLT_COLORFILL) {
        vFill(pjDst, lpDst->lpGbl->lPitch, &rclDst, lpBlt->bltFX.dwFillColor);
    } else {
        if (lpSrc == NULL || (dwFlags & (DDBLT_KEYDEST | DDBLT_KEYDESTOVERRIDE | DDBLT_DDFX |
                                         DDBLT_DDROPS | DDBLT_ALPHADEST | DDBLT_ALPHASRC |
                                         DDBLT_ZBUFFER)) != 0 ||
            ((dwFlags & DDBLT_ROP) != 0 && ((lpBlt->bltFX.dwROP ^ SRCCOPY) & 0x00FF0000) != 0)) {
            LOG(("dd blt refused: flags %x rop %x rop flags %x source %p\n", dwFlags,
                 lpBlt->bltFX.dwROP, lpBlt->dwROPFlags, lpSrc));
            lpBlt->ddRVal = VIOGPU_DDERR_UNSUPPORTED;
            return DDHAL_DRIVER_HANDLED;
        }

        pjSrc = pjSurfaceBits(ppdev, lpSrc);
        if (pjSrc == NULL) {
            return DDHAL_DRIVER_NOTHANDLED;
        }
        if (!bRectInSurface(&rclSrc, lpSrc)) {
            lpBlt->ddRVal = VIOGPU_DDERR_INVALIDRECT;
            return DDHAL_DRIVER_HANDLED;
        }

        if (dwFlags & DDBLT_KEYSRCOVERRIDE) {
            bKey = TRUE;
            ulKey = lpBlt->bltFX.ddckSrcColorkey.dwColorSpaceLowValue;
        } else if (dwFlags & DDBLT_KEYSRC) {
            bKey = TRUE;
            ulKey = lpSrc->ddckCKSrcBlt.dwColorSpaceLowValue;
        }

        if (rclDst.right - rclDst.left == rclSrc.right - rclSrc.left &&
            rclDst.bottom - rclDst.top == rclSrc.bottom - rclSrc.top) {
            if (bKey) {
                vCopyKey(pjDst, lpDst->lpGbl->lPitch, &rclDst, pjSrc, lpSrc->lpGbl->lPitch,
                         &rclSrc, ulKey);
            } else {
                vCopy(pjDst, lpDst->lpGbl->lPitch, &rclDst, pjSrc, lpSrc->lpGbl->lPitch, &rclSrc);
            }
        } else {
            vStretch(pjDst, lpDst->lpGbl->lPitch, &rclDst, pjSrc, lpSrc->lpGbl->lPitch, &rclSrc,
                     bKey, ulKey);
        }
    }

    if (bIsPrimary(lpDst)) {
        vFlushRect(ppdev, &rclDst);
    }
    lpBlt->ddRVal = VIOGPU_DD_OK;
    return DDHAL_DRIVER_HANDLED;
}

/* Blits finish before DdBlt returns. */
static DWORD APIENTRY
DdGetBltStatus(
    PDD_GETBLTSTATUSDATA lpGetBltStatus
    )
{
    lpGetBltStatus->ddRVal = VIOGPU_DD_OK;
    return DDHAL_DRIVER_HANDLED;
}

/* Mark the ROP in a DirectDraw ROP bit array. */
static VOID
vSetRop(
    DWORD *pdwRops,
    ULONG ulRop
    )
{
    ULONG ulIndex = (ulRop >> 16) & 0xFF;

    pdwRops[ulIndex / 32] |= 1UL << (ulIndex % 32);
}

BOOL
DrvGetDirectDrawInfo(
    DHPDEV dhpdev,
    DD_HALINFO *pHalInfo,
    DWORD *pdwNumHeaps,
    VIDEOMEMORY *pvmList,
    DWORD *pdwNumFourCC,
    DWORD *pdwFourCC
    )
{
    PPDEV ppdev = (PPDEV)dhpdev;
    BOOL bHeap = ppdev->ulHeapBytes != 0;

    UNREFERENCED_PARAMETER(pdwFourCC);

    /*
     * Called twice: first for the counts with pvmList NULL, then with room
     * for the list. The heap excludes surfaces DdBlt does not handle.
     */
    *pdwNumHeaps = bHeap ? 1 : 0;
    *pdwNumFourCC = 0;
    if (bHeap && pvmList != NULL) {
        pvmList->dwFlags = VIDMEM_ISLINEAR;
        pvmList->fpStart = ppdev->ulHeapOffset;
        pvmList->fpEnd = ppdev->ulHeapOffset + ppdev->ulHeapBytes - 1;
        pvmList->ddsCaps.dwCaps = DDSCAPS_OVERLAY | DDSCAPS_TEXTURE | DDSCAPS_ZBUFFER |
                                  DDSCAPS_3DDEVICE | DDSCAPS_EXECUTEBUFFER;
        pvmList->ddsCapsAlt.dwCaps = pvmList->ddsCaps.dwCaps;
    }

    /* GDI zero-initialises the structure; only non-zero fields are set. */
    pHalInfo->dwSize = sizeof(*pHalInfo);
    pHalInfo->vmiData.pvPrimary = ppdev->pjScreen;
    pHalInfo->vmiData.fpPrimary = 0;        /* offset within the mapping */
    pHalInfo->vmiData.dwDisplayWidth = ppdev->cxScreen;
    pHalInfo->vmiData.dwDisplayHeight = ppdev->cyScreen;
    pHalInfo->vmiData.lDisplayPitch = ppdev->lDelta;
    pHalInfo->vmiData.ddpfDisplay.dwSize = sizeof(DDPIXELFORMAT);
    pHalInfo->vmiData.ddpfDisplay.dwFlags = DDPF_RGB;
    pHalInfo->vmiData.ddpfDisplay.dwRGBBitCount = 32;
    pHalInfo->vmiData.ddpfDisplay.dwRBitMask = 0x00FF0000;
    pHalInfo->vmiData.ddpfDisplay.dwGBitMask = 0x0000FF00;
    pHalInfo->vmiData.ddpfDisplay.dwBBitMask = 0x000000FF;
    pHalInfo->vmiData.dwOffscreenAlign = 4;
    pHalInfo->vmiData.dwOverlayAlign = 4;
    pHalInfo->vmiData.dwTextureAlign = 4;
    pHalInfo->vmiData.dwZBufferAlign = 4;
    pHalInfo->vmiData.dwAlphaAlign = 4;

    pHalInfo->ddCaps.dwSize = sizeof(pHalInfo->ddCaps);
    pHalInfo->ddCaps.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE;
    if (bHeap) {
        /* Only what DdBlt implements: a claimed capability cannot be handed back. */
        pHalInfo->ddCaps.dwCaps = DDCAPS_BLT | DDCAPS_BLTCOLORFILL | DDCAPS_BLTSTRETCH |
                                  DDCAPS_COLORKEY;
        pHalInfo->ddCaps.dwCaps2 = DDCAPS2_WIDESURFACES;
        pHalInfo->ddCaps.dwCKeyCaps = DDCKEYCAPS_SRCBLT;
        pHalInfo->ddCaps.dwFXCaps = DDFXCAPS_BLTSTRETCHX | DDFXCAPS_BLTSTRETCHXN |
                                    DDFXCAPS_BLTSTRETCHY | DDFXCAPS_BLTSTRETCHYN |
                                    DDFXCAPS_BLTSHRINKX | DDFXCAPS_BLTSHRINKXN |
                                    DDFXCAPS_BLTSHRINKY | DDFXCAPS_BLTSHRINKYN;
        vSetRop(pHalInfo->ddCaps.dwRops, SRCCOPY);
        pHalInfo->ddCaps.ddsCaps.dwCaps |= DDSCAPS_OFFSCREENPLAIN;
    }
    return TRUE;
}

BOOL
DrvEnableDirectDraw(
    DHPDEV dhpdev,
    DD_CALLBACKS *pCallBacks,
    DD_SURFACECALLBACKS *pSurfaceCallBacks,
    DD_PALETTECALLBACKS *pPaletteCallBacks
    )
{
    PPDEV ppdev = (PPDEV)dhpdev;

    UNREFERENCED_PARAMETER(pPaletteCallBacks);

    pCallBacks->MapMemory = DdMapMemory;
    pCallBacks->dwFlags = DDHAL_CB32_MAPMEMORY;

    pSurfaceCallBacks->Lock = DdLock;
    pSurfaceCallBacks->Unlock = DdUnlock;
    pSurfaceCallBacks->dwFlags = DDHAL_SURFCB32_LOCK | DDHAL_SURFCB32_UNLOCK;

    if (ppdev->ulHeapBytes != 0) {
        pCallBacks->CanCreateSurface = DdCanCreateSurface;
        pCallBacks->dwFlags |= DDHAL_CB32_CANCREATESURFACE;

        pSurfaceCallBacks->Blt = DdBlt;
        pSurfaceCallBacks->GetBltStatus = DdGetBltStatus;
        pSurfaceCallBacks->dwFlags |= DDHAL_SURFCB32_BLT | DDHAL_SURFCB32_GETBLTSTATUS;
    }
    return TRUE;
}

VOID
DrvDisableDirectDraw(
    DHPDEV dhpdev
    )
{
    PPDEV ppdev = (PPDEV)dhpdev;
    ULONG ulOffset = 0;
    ULONG cjReturned;

    ppdev->bDdLocked = FALSE;

    /* Whatever DirectDraw had the host showing, it is the primary again (12.4). */
    EngDeviceIoControl(ppdev->hDriver, IOCTL_VIOGPU_SET_SOURCE, &ulOffset, sizeof(ulOffset),
                       NULL, 0, &cjReturned);
}
