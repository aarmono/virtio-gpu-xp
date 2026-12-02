/*
 * DirectDraw with no acceleration.
 *
 * The driver reports no hardware capabilities, so DirectDraw emulates every
 * operation. What it does provide is direct access to the primary surface:
 * DdMapMemory maps the framebuffer into the application's process, and the
 * Lock/Unlock callbacks record what the application may have written so that
 * it is flushed to the host. Without them such writes would bypass the
 * drawing hooks and never reach the screen.
 */

#include "driver.h"

/* The DirectDraw return codes are built on COM values the kernel headers lack. */
#define VIOGPU_DD_OK         0x00000000
#define VIOGPU_DDERR_GENERIC 0x80004005

static BOOL
bIsPrimary(
    PDD_SURFACE_LOCAL lpSurface
    )
{
    return lpSurface != NULL && (lpSurface->ddsCaps.dwCaps & DDSCAPS_PRIMARYSURFACE) != 0;
}

/* Map the framebuffer into, or out of, the process using DirectDraw. */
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
        share.ViewSize = ppdev->cyScreen * ppdev->lDelta;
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

    UNREFERENCED_PARAMETER(pvmList);
    UNREFERENCED_PARAMETER(pdwFourCC);

    /* No off-screen video memory and no FourCC formats. */
    *pdwNumHeaps = 0;
    *pdwNumFourCC = 0;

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

    /* No capabilities beyond having a primary surface: everything is emulated. */
    pHalInfo->ddCaps.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE;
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
    UNREFERENCED_PARAMETER(dhpdev);
    UNREFERENCED_PARAMETER(pPaletteCallBacks);

    pCallBacks->MapMemory = DdMapMemory;
    pCallBacks->dwFlags = DDHAL_CB32_MAPMEMORY;

    pSurfaceCallBacks->Lock = DdLock;
    pSurfaceCallBacks->Unlock = DdUnlock;
    pSurfaceCallBacks->dwFlags = DDHAL_SURFCB32_LOCK | DDHAL_SURFCB32_UNLOCK;
    return TRUE;
}

VOID
DrvDisableDirectDraw(
    DHPDEV dhpdev
    )
{
    PPDEV ppdev = (PPDEV)dhpdev;

    ppdev->bDdLocked = FALSE;
}
