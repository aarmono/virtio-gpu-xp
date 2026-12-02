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
 *
 * Off-screen YUY2, UYVY and YV12 surfaces can live in the heap too, and DdBlt
 * converts them to the primary's format (BT.601, nearest-neighbour scaling)
 * in one pass straight into the destination (12.9 step 3).
 */

#include "driver.h"

/*
 * Free builds: omit frame pointers here, which gives the blit and conversion
 * loops EBP as a seventh register. The WDK forces /Oy- on x86 builds.
 */
#if !DBG
#pragma optimize("y", on)
#endif

/* The DirectDraw return codes are built on COM values the kernel headers lack. */
#define VIOGPU_DD_OK                    0x00000000
#define VIOGPU_DDERR_GENERIC            0x80004005
#define VIOGPU_DDERR_UNSUPPORTED        0x80004001
#define VIOGPU_DDERR_INVALIDPIXELFORMAT 0x88760091
#define VIOGPU_DDERR_INVALIDRECT        0x88760096

#define VIOGPU_RGB_MASK 0x00FFFFFF      /* the X byte of X8R8G8B8 is not compared */

#define VIOGPU_FOURCC(a, b, c, d) \
    ((DWORD)(BYTE)(a) | ((DWORD)(BYTE)(b) << 8) | ((DWORD)(BYTE)(c) << 16) | ((DWORD)(BYTE)(d) << 24))
#define FOURCC_YUY2 VIOGPU_FOURCC('Y', 'U', 'Y', '2')
#define FOURCC_UYVY VIOGPU_FOURCC('U', 'Y', 'V', 'Y')
#define FOURCC_YV12 VIOGPU_FOURCC('Y', 'V', '1', '2')

static const DWORD gadwFourCC[] = { FOURCC_YUY2, FOURCC_UYVY, FOURCC_YV12 };
#define NUM_FOURCC (sizeof(gadwFourCC) / sizeof(gadwFourCC[0]))

/* What DdBlt knows how to read or write. */
#define FMT_OTHER   0
#define FMT_RGB32   1                   /* the primary's format */
#define FMT_YUY2    2                   /* packed: Y0 U Y1 V */
#define FMT_UYVY    3                   /* packed: U Y0 V Y1 */
#define FMT_YV12    4                   /* planar: Y, then V and U at half size and half pitch */

#define FMT_IS_YUV(f) ((f) >= FMT_YUY2)

/* A video-memory surface, checked to lie wholly inside video memory. */
typedef struct _DDSURF {
    ULONG ulFormat;
    PBYTE pjBits;                       /* kernel address; the Y plane for YV12 */
    LONG lPitch;                        /* of the Y plane for YV12 */
    ULONG cx;
    ULONG cy;
} DDSURF;

static BOOL
bIsPrimary(
    PDD_SURFACE_LOCAL lpSurface
    )
{
    return lpSurface != NULL && (lpSurface->ddsCaps.dwCaps & DDSCAPS_PRIMARYSURFACE) != 0;
}

static ULONG
ulPixelFormat(
    const DDPIXELFORMAT *ppf
    )
{
    if (ppf->dwFlags & DDPF_FOURCC) {
        switch (ppf->dwFourCC) {
        case FOURCC_YUY2:
            return FMT_YUY2;
        case FOURCC_UYVY:
            return FMT_UYVY;
        case FOURCC_YV12:
            return FMT_YV12;
        }
        return FMT_OTHER;
    }
    if ((ppf->dwFlags & DDPF_RGB) != 0 && ppf->dwRGBBitCount == 32 &&
        ppf->dwRBitMask == 0x00FF0000 && ppf->dwGBitMask == 0x0000FF00 &&
        ppf->dwBBitMask == 0x000000FF) {
        return FMT_RGB32;
    }
    return FMT_OTHER;
}

/* A surface without a pixel format of its own has the primary's. */
static ULONG
ulSurfaceFormat(
    PDD_SURFACE_LOCAL lpSurface
    )
{
    if ((lpSurface->dwFlags & DDRAWISURF_HASPIXELFORMAT) == 0) {
        return FMT_RGB32;
    }
    return ulPixelFormat(&lpSurface->lpGbl->ddpfSurface);
}

/*
 * Pitch and size for a YUV surface of cx by cy. Packed formats round the
 * width up to whole pixel pairs. YV12 needs an even height; its pitch is a
 * multiple of 8 so that the chroma planes' pitch (half of it) is a multiple
 * of 4, and its V and U planes follow the Y plane in that order, which is
 * where applications look for them.
 */
static BOOL
bYuvLayout(
    ULONG ulFormat,
    ULONG cx,
    ULONG cy,
    LONG *plPitch,
    ULONG *pcjSize
    )
{
    ULONG ulPitch;
    ULONGLONG cjSize;

    if (cx == 0 || cy == 0 || cx > 0xFFFF || cy > 0xFFFF) {
        return FALSE;
    }
    if (ulFormat == FMT_YV12) {
        if (cy & 1) {
            return FALSE;
        }
        ulPitch = (cx + 7) & ~7UL;
        cjSize = (ULONGLONG)ulPitch * cy + (ULONGLONG)(ulPitch / 2) * cy;
    } else {
        ulPitch = ((cx + 1) & ~1UL) * 2;
        cjSize = (ULONGLONG)ulPitch * cy;
    }
    if (cjSize > 0x40000000) {
        return FALSE;
    }
    *plPitch = (LONG)ulPitch;
    *pcjSize = (ULONG)cjSize;
    return TRUE;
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

    /*
     * DirectDraw works out the surface pointer from the mapping itself, but
     * a FourCC format has no bit count to step across a locked rectangle's
     * left edge with, so for YUV surfaces the driver does it: two bytes per
     * pixel for the packed formats, one into the Y plane for YV12.
     */
    if (lpLock->bHasRect && lpLock->lpDDSurface != NULL &&
        (lpLock->lpDDSurface->ddsCaps.dwCaps & DDSCAPS_SYSTEMMEMORY) == 0) {
        ULONG ulFormat = ulSurfaceFormat(lpLock->lpDDSurface);

        if (FMT_IS_YUV(ulFormat)) {
            PDD_SURFACE_GLOBAL gbl = lpLock->lpDDSurface->lpGbl;

            lpLock->lpSurfData = (LPVOID)(lpLock->fpProcess + gbl->fpVidMem +
                                          lpLock->rArea.top * gbl->lPitch +
                                          lpLock->rArea.left * (ulFormat == FMT_YV12 ? 1 : 2));
            lpLock->ddRVal = VIOGPU_DD_OK;
            return DDHAL_DRIVER_HANDLED;
        }
    }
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
 * Video memory holds only what DdBlt handles: surfaces in the primary's
 * format, and off-screen YUY2, UYVY and YV12 surfaces (YV12 with an even
 * height). Anything else is refused here and lands in system memory.
 */
static DWORD APIENTRY
DdCanCreateSurface(
    PDD_CANCREATESURFACEDATA lpCanCreateSurface
    )
{
    PDD_SURFACEDESC lpDesc = lpCanCreateSurface->lpDDSurfaceDesc;
    DWORD caps = lpDesc->ddsCaps.dwCaps;
    ULONG ulFormat = FMT_OTHER;
    LONG lPitch;
    ULONG cjSize;

    lpCanCreateSurface->ddRVal = VIOGPU_DD_OK;
    if (!lpCanCreateSurface->bIsDifferentPixelFormat || (caps & DDSCAPS_SYSTEMMEMORY) != 0) {
        return DDHAL_DRIVER_HANDLED;
    }

    if ((lpDesc->dwFlags & DDSD_PIXELFORMAT) != 0) {
        ulFormat = ulPixelFormat(&lpDesc->ddpfPixelFormat);
    }
    if (!FMT_IS_YUV(ulFormat) || (caps & DDSCAPS_OFFSCREENPLAIN) == 0 ||
        (caps & (DDSCAPS_PRIMARYSURFACE | DDSCAPS_OVERLAY | DDSCAPS_TEXTURE | DDSCAPS_ZBUFFER |
                 DDSCAPS_3DDEVICE | DDSCAPS_FLIP | DDSCAPS_COMPLEX)) != 0 ||
        (lpDesc->dwFlags & (DDSD_WIDTH | DDSD_HEIGHT)) != (DDSD_WIDTH | DDSD_HEIGHT) ||
        !bYuvLayout(ulFormat, lpDesc->dwWidth, lpDesc->dwHeight, &lPitch, &cjSize)) {
        lpCanCreateSurface->ddRVal = VIOGPU_DDERR_INVALIDPIXELFORMAT;
    }
    return DDHAL_DRIVER_HANDLED;
}

/*
 * DirectDraw does not know how big a FourCC surface is, so for the YUV
 * formats the driver gives the pitch and the size in bytes and lets the
 * heap place the block. Everything else is left to DirectDraw.
 */
static DWORD APIENTRY
DdCreateSurface(
    PDD_CREATESURFACEDATA lpCreateSurface
    )
{
    PDD_SURFACEDESC lpDesc = lpCreateSurface->lpDDSurfaceDesc;
    ULONG ulFormat = FMT_OTHER;
    DWORD i;

    if ((lpDesc->dwFlags & DDSD_PIXELFORMAT) != 0) {
        ulFormat = ulPixelFormat(&lpDesc->ddpfPixelFormat);
    }
    if (!FMT_IS_YUV(ulFormat)) {
        return DDHAL_DRIVER_NOTHANDLED;
    }

    for (i = 0; i < lpCreateSurface->dwSCnt; i++) {
        PDD_SURFACE_LOCAL lcl = lpCreateSurface->lplpSList[i];
        PDD_SURFACE_GLOBAL gbl = lcl->lpGbl;
        LONG lPitch;
        ULONG cjSize;

        if ((lcl->ddsCaps.dwCaps & DDSCAPS_SYSTEMMEMORY) != 0) {
            continue;
        }
        if (!bYuvLayout(ulFormat, gbl->wWidth, gbl->wHeight, &lPitch, &cjSize)) {
            lpCreateSurface->ddRVal = VIOGPU_DDERR_INVALIDPIXELFORMAT;
            return DDHAL_DRIVER_HANDLED;
        }
        gbl->lPitch = lPitch;
        gbl->fpVidMem = DDHAL_PLEASEALLOC_BLOCKSIZE;
        gbl->dwBlockSizeX = cjSize;
        gbl->dwBlockSizeY = 1;
        LOG(("dd create %.4s %lux%lu: pitch %ld, %lu bytes, flags %x\n",
             (const char *)&lpDesc->ddpfPixelFormat.dwFourCC, gbl->wWidth, gbl->wHeight,
             lPitch, cjSize, lcl->dwFlags));
    }
    return DDHAL_DRIVER_NOTHANDLED;
}

/*
 * Describe a video-memory surface, or return FALSE if it is not wholly
 * inside video memory (a system-memory surface, which DdBlt is never meant
 * to see, or a bad description) or in a format DdBlt does not read.
 * Video-memory surfaces' fpVidMem is an offset from the start of the
 * framebuffer, like the primary's 0.
 */
static BOOL
bGetSurface(
    PPDEV ppdev,
    PDD_SURFACE_LOCAL lpSurface,
    DDSURF *pSurf
    )
{
    PDD_SURFACE_GLOBAL gbl = lpSurface->lpGbl;
    ULONG ulFormat = ulSurfaceFormat(lpSurface);
    ULONG ulPitch = (ULONG)gbl->lPitch;
    ULONG cx = gbl->wWidth;
    ULONG cy = gbl->wHeight;
    ULONG cjRow;
    ULONGLONG cjSize;
    ULONG ulStart;

    if ((lpSurface->ddsCaps.dwCaps & DDSCAPS_SYSTEMMEMORY) != 0 || ulFormat == FMT_OTHER ||
        gbl->lPitch <= 0 || cx == 0 || cy == 0 || cx > 0xFFFF || cy > 0xFFFF) {
        return FALSE;
    }

    switch (ulFormat) {
    case FMT_RGB32:
        cjRow = cx * 4;
        cjSize = (ULONGLONG)(cy - 1) * ulPitch + cjRow;
        break;
    case FMT_YV12:
        /* Chroma pairs reach (cx + 1) / 2 bytes into each half-pitch row. */
        if ((cy & 1) != 0 || (ulPitch & 1) != 0) {
            return FALSE;
        }
        cjRow = (cx + 1) & ~1UL;
        cjSize = (ULONGLONG)ulPitch * cy + (ULONGLONG)(ulPitch / 2) * cy;
        break;
    default:
        cjRow = ((cx + 1) & ~1UL) * 2;
        cjSize = (ULONGLONG)(cy - 1) * ulPitch + cjRow;
        break;
    }

    ulStart = (ULONG)gbl->fpVidMem;
    if (ulPitch < cjRow || ulStart > ppdev->ulVramBytes || cjSize > ppdev->ulVramBytes - ulStart) {
        return FALSE;
    }

    pSurf->ulFormat = ulFormat;
    pSurf->pjBits = ppdev->pjScreen + ulStart;
    pSurf->lPitch = gbl->lPitch;
    pSurf->cx = cx;
    pSurf->cy = cy;
    return TRUE;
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

/*
 * A 1:1 copy of cjPixel-byte pixels. Source and destination may be the same
 * surface and overlap.
 */
static VOID
vCopy(
    PBYTE pjDst,
    LONG lDst,
    const RECTL *prclDst,
    PBYTE pjSrc,
    LONG lSrc,
    const RECTL *prclSrc,
    LONG cjPixel
    )
{
    LONG cy = prclDst->bottom - prclDst->top;
    LONG cj = (prclDst->right - prclDst->left) * cjPixel;
    LONG y;

    pjDst += prclDst->top * lDst + prclDst->left * cjPixel;
    pjSrc += prclSrc->top * lSrc + prclSrc->left * cjPixel;

    /* Moving down within one surface: go bottom up so rows are read before they are written. */
    if (pjDst > pjSrc) {
        pjDst += (cy - 1) * lDst;
        pjSrc += (cy - 1) * lSrc;
        lDst = -lDst;
        lSrc = -lSrc;
    }

    for (y = 0; y < cy; y++, pjDst += lDst, pjSrc += lSrc) {
        if (pjDst > pjSrc && pjDst < pjSrc + cj) {
            memmove(pjDst, pjSrc, cj);  /* same row moving right */
        } else {
            memcpy(pjDst, pjSrc, cj);
        }
    }
}

/*
 * A 1:1 copy between two surfaces in the same YUV format. Rectangles must
 * start on a pixel pair (and, for YV12, on an even row and end on one too),
 * since chroma is shared by pairs; FALSE if they do not.
 */
static BOOL
bCopyYuv(
    const DDSURF *pDst,
    const RECTL *prclDst,
    const DDSURF *pSrc,
    const RECTL *prclSrc
    )
{
    RECTL rclDstC;
    RECTL rclSrcC;
    PBYTE pjDstV;
    PBYTE pjSrcV;
    LONG lDstC;
    LONG lSrcC;

    if (((prclDst->left | prclSrc->left) & 1) != 0) {
        return FALSE;
    }
    if (pSrc->ulFormat != FMT_YV12) {
        vCopy(pDst->pjBits, pDst->lPitch, prclDst, pSrc->pjBits, pSrc->lPitch, prclSrc, 2);
        return TRUE;
    }

    if (((prclDst->top | prclSrc->top | prclDst->bottom | prclSrc->bottom) & 1) != 0) {
        return FALSE;
    }
    vCopy(pDst->pjBits, pDst->lPitch, prclDst, pSrc->pjBits, pSrc->lPitch, prclSrc, 1);

    /* The chroma planes: half the rectangle, rounding the width up to cover an odd last pixel. */
    rclDstC.left = prclDst->left / 2;
    rclDstC.top = prclDst->top / 2;
    rclDstC.right = (prclDst->right + 1) / 2;
    rclDstC.bottom = prclDst->bottom / 2;
    rclSrcC.left = prclSrc->left / 2;
    rclSrcC.top = prclSrc->top / 2;
    rclSrcC.right = rclSrcC.left + (rclDstC.right - rclDstC.left);
    rclSrcC.bottom = prclSrc->bottom / 2;
    lDstC = pDst->lPitch / 2;
    lSrcC = pSrc->lPitch / 2;
    pjDstV = pDst->pjBits + pDst->lPitch * pDst->cy;
    pjSrcV = pSrc->pjBits + pSrc->lPitch * pSrc->cy;
    vCopy(pjDstV, lDstC, &rclDstC, pjSrcV, lSrcC, &rclSrcC, 1);
    vCopy(pjDstV + lDstC * (pDst->cy / 2), lDstC, &rclDstC,
          pjSrcV + lSrcC * (pSrc->cy / 2), lSrcC, &rclSrcC, 1);
    return TRUE;
}

/*
 * BT.601 (DESIGN.md 12.5), studio range, 8 fraction bits, with
 * Y' = 298 (y - 16), u' = u - 128 and v' = v - 128:
 * R = (Y' + 409 v' + 128) >> 8, G = (Y' - 100 u' - 208 v' + 128) >> 8,
 * B = (Y' + 516 u' + 128) >> 8, each then clamped to 0..255. ddtest
 * computes the same integers, so its checks can expect exact pixels.
 *
 * The terms are multiplied, not looked up: under QEMU TCG every guest
 * memory access costs far more than a multiply, and on hardware the
 * difference is small. Only the clamp is a table. It is built once; every
 * build writes the same values, so a race between two callers is harmless.
 */
static ULONG gaulClamp[1024];           /* gaulClamp[384 + v] is v clamped to 0..255 */
static BOOL gbYuvTables;

static VOID
vInitYuvTables(
    VOID
    )
{
    LONG i;

    if (gbYuvTables) {
        return;
    }
    for (i = 0; i < 1024; i++) {
        gaulClamp[i] = i < 384 ? 0 : (i > 384 + 255 ? 255 : (ULONG)(i - 384));
    }
    gbYuvTables = TRUE;
}

/* The chroma terms of one pixel pair, and one pixel from its luma and those terms. */
#define YUV_CHROMA(u, v, lR, lG, lB)                \
    {                                               \
        LONG lU_ = (LONG)(u) - 128;                 \
        LONG lV_ = (LONG)(v) - 128;                 \
        (lR) = 409 * lV_ + 128;                     \
        (lG) = -100 * lU_ - 208 * lV_ + 128;        \
        (lB) = 516 * lU_ + 128;                     \
    }

#define YUV_PIXEL(y, lR, lG, lB)                                    \
    (gaulClamp[384 + ((298 * ((LONG)(y) - 16) + (lR)) >> 8)] << 16 | \
     gaulClamp[384 + ((298 * ((LONG)(y) - 16) + (lG)) >> 8)] << 8 |  \
     gaulClamp[384 + ((298 * ((LONG)(y) - 16) + (lB)) >> 8)])

/*
 * One destination row of a YUV to RGB conversion with a stretch or shrink.
 * ulX is the 16.16 source column of the first pixel's centre, absolute
 * within the surface, so that pixel pairs line up with the chroma samples.
 * cjY and cjC are the steps between luma samples and between chroma pairs;
 * inlining with constants makes one loop per layout.
 */
static __forceinline VOID
vYuvRow(
    PULONG pulDst,
    LONG cx,
    const BYTE *pjY,
    const BYTE *pjU,
    const BYTE *pjV,
    ULONG ulX,
    ULONG ulStepX,
    const LONG cjY,
    const LONG cjC
    )
{
    ULONG ulPair = 0xFFFFFFFF;
    LONG lR = 0;
    LONG lG = 0;
    LONG lB = 0;
    LONG x;

    for (x = 0; x < cx; x++, ulX += ulStepX) {
        ULONG ulSrcX = ulX >> 16;
        LONG lY;

        if ((ulSrcX >> 1) != ulPair) {
            ulPair = ulSrcX >> 1;
            YUV_CHROMA(pjU[ulPair * cjC], pjV[ulPair * cjC], lR, lG, lB);
        }
        lY = pjY[ulSrcX * cjY];
        pulDst[x] = YUV_PIXEL(lY, lR, lG, lB);
    }
}

/*
 * One row converted 1:1, starting at source column ulSrcX: a pair of pixels
 * per step with one chroma calculation, and a single pixel at either end if
 * the row does not start or end on a pair.
 */
static __forceinline VOID
vYuvRow1(
    PULONG pulDst,
    LONG cx,
    const BYTE *pjY,
    const BYTE *pjU,
    const BYTE *pjV,
    ULONG ulSrcX,
    const LONG cjY,
    const LONG cjC
    )
{
    const BYTE *pjYx = pjY + ulSrcX * cjY;
    const BYTE *pjUx = pjU + (ulSrcX >> 1) * cjC;
    const BYTE *pjVx = pjV + (ulSrcX >> 1) * cjC;
    PULONG pulEnd = pulDst + cx;
    LONG lR;
    LONG lG;
    LONG lB;

    if ((ulSrcX & 1) != 0 && pulDst < pulEnd) {
        YUV_CHROMA(*pjUx, *pjVx, lR, lG, lB);
        *pulDst++ = YUV_PIXEL(*pjYx, lR, lG, lB);
        pjYx += cjY;
        pjUx += cjC;
        pjVx += cjC;
    }
    for (; pulDst + 1 < pulEnd; pulDst += 2, pjYx += 2 * cjY, pjUx += cjC, pjVx += cjC) {
        YUV_CHROMA(*pjUx, *pjVx, lR, lG, lB);
        pulDst[0] = YUV_PIXEL(pjYx[0], lR, lG, lB);
        pulDst[1] = YUV_PIXEL(pjYx[cjY], lR, lG, lB);
    }
    if (pulDst < pulEnd) {
        YUV_CHROMA(*pjUx, *pjVx, lR, lG, lB);
        *pulDst = YUV_PIXEL(*pjYx, lR, lG, lB);
    }
}

/*
 * Convert a YUV rectangle to 32bpp RGB, stretching or shrinking with
 * nearest-neighbour sampling. Source and destination never overlap: they
 * are in different formats, so they are different surfaces.
 *
 * Each source pixel converts to the same RGB value wherever it lands, so
 * the work is kept to one conversion per source pixel used: a destination
 * row that samples the same source row as the one above is a copy of it,
 * and when stretching horizontally the source span is converted once into
 * a buffer and the destination sampled from that. Shrinking converts each
 * destination pixel directly, which is fewer conversions.
 */
static VOID
vConvertYuv(
    PBYTE pjDst,
    LONG lDst,
    const RECTL *prclDst,
    const DDSURF *pSrc,
    const RECTL *prclSrc
    )
{
    LONG cxDst = prclDst->right - prclDst->left;
    LONG cyDst = prclDst->bottom - prclDst->top;
    /* 16.16 fixed point; bGetSurface limits surfaces to 65535 pixels a side, so nothing overflows. */
    ULONG ulStepX = ((ULONG)(prclSrc->right - prclSrc->left) << 16) / (ULONG)cxDst;
    ULONG ulStepY = ((ULONG)(prclSrc->bottom - prclSrc->top) << 16) / (ULONG)cyDst;
    ULONG ulX = ((ULONG)prclSrc->left << 16) + ulStepX / 2;
    ULONG ulY = ((ULONG)prclSrc->top << 16) + ulStepY / 2;
    LONG lPitch = pSrc->lPitch;
    const BYTE *pjY = pSrc->pjBits;
    const BYTE *pjU;
    const BYTE *pjV;
    LONG lChroma;
    ULONG ulChromaShift;
    LONG cxSrc = prclSrc->right - prclSrc->left;
    PULONG pulSpan = NULL;
    PBYTE pjPrevRow = NULL;
    ULONG ulPrevSrcY = 0;
    LONG y;

    /* Without the buffer (allocation failed), every pixel is converted where it lands. */
    if (cxDst > cxSrc) {
        pulSpan = (PULONG)EngAllocMem(0, cxSrc * sizeof(ULONG), ALLOC_TAG);
    }

    switch (pSrc->ulFormat) {
    case FMT_YUY2:
        pjU = pjY + 1;
        pjV = pjY + 3;
        lChroma = lPitch;
        ulChromaShift = 0;
        break;
    case FMT_UYVY:
        pjU = pjY;
        pjV = pjY + 2;
        pjY = pjY + 1;
        lChroma = lPitch;
        ulChromaShift = 0;
        break;
    default:    /* FMT_YV12 */
        pjV = pjY + lPitch * pSrc->cy;
        lChroma = lPitch / 2;
        pjU = pjV + lChroma * (pSrc->cy / 2);
        ulChromaShift = 1;
        break;
    }

    pjDst += prclDst->top * lDst + prclDst->left * 4;
    for (y = 0; y < cyDst; y++, pjDst += lDst, ulY += ulStepY) {
        ULONG ulSrcY = ulY >> 16;
        LONG lOffY = ulSrcY * lPitch;
        LONG lOffC = (ulSrcY >> ulChromaShift) * lChroma;
        if (pjPrevRow != NULL && ulSrcY == ulPrevSrcY) {
            memcpy(pjDst, pjPrevRow, cxDst * 4);
            continue;
        }

        if (pulSpan != NULL || cxDst == cxSrc) {
            /* 1:1 into the span buffer, or straight into the destination. */
            PULONG pulOut = pulSpan != NULL ? pulSpan : (PULONG)pjDst;

            if (ulChromaShift == 0) {
                vYuvRow1(pulOut, cxSrc, pjY + lOffY, pjU + lOffC, pjV + lOffC, prclSrc->left, 2, 4);
            } else {
                vYuvRow1(pulOut, cxSrc, pjY + lOffY, pjU + lOffC, pjV + lOffC, prclSrc->left, 1, 1);
            }
        } else if (ulChromaShift == 0) {
            vYuvRow((PULONG)pjDst, cxDst, pjY + lOffY, pjU + lOffC, pjV + lOffC, ulX, ulStepX, 2, 4);
        } else {
            vYuvRow((PULONG)pjDst, cxDst, pjY + lOffY, pjU + lOffC, pjV + lOffC, ulX, ulStepX, 1, 1);
        }

        if (pulSpan != NULL) {
            /* Sample the converted span; its first entry is the rectangle's left column. */
            PULONG pulDst = (PULONG)pjDst;
            ULONG ulXSpan = ulStepX / 2;
            LONG x;

            for (x = 0; x < cxDst; x++, ulXSpan += ulStepX) {
                pulDst[x] = pulSpan[ulXSpan >> 16];
            }
        }
        pjPrevRow = pjDst;
        ulPrevSrcY = ulSrcY;
    }

    if (pulSpan != NULL) {
        EngFreeMem(pulSpan);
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
        } else if (y > 0 && (ulY >> 16) == ((ulY - ulStepY) >> 16)) {
            /* Same source row as the row above: copy that instead of sampling again. */
            memcpy(pjDst, pjDst - lDst, cxDst * 4);
        } else {
            for (x = 0; x < cxDst; x++, ulX += ulStepX) {
                pulDst[x] = pulSrc[ulX >> 16];
            }
        }
    }
}

/*
 * Blits between video-memory surfaces and the primary (DESIGN.md 12.5):
 * colour fill, SRCCOPY with or without stretching, and a source colour key,
 * all in the primary's format; YUV to RGB with stretching; and 1:1 copies
 * between surfaces of one YUV format.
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
    DDSURF dst;
    DDSURF src;
    BOOL bKey = FALSE;
    ULONG ulKey = 0;
    BOOL bSameSize;

    if (!bGetSurface(ppdev, lpDst, &dst)) {
        return DDHAL_DRIVER_NOTHANDLED;
    }
    if (!bRectInSurface(&rclDst, lpDst)) {
        lpBlt->ddRVal = VIOGPU_DDERR_INVALIDRECT;
        return DDHAL_DRIVER_HANDLED;
    }

    if (dwFlags & DDBLT_COLORFILL) {
        if (dst.ulFormat != FMT_RGB32) {
            goto Unsupported;
        }
        vFill(dst.pjBits, dst.lPitch, &rclDst, lpBlt->bltFX.dwFillColor);
    } else {
        if (lpSrc == NULL || (dwFlags & (DDBLT_KEYDEST | DDBLT_KEYDESTOVERRIDE | DDBLT_DDFX |
                                         DDBLT_DDROPS | DDBLT_ALPHADEST | DDBLT_ALPHASRC |
                                         DDBLT_ZBUFFER)) != 0 ||
            ((dwFlags & DDBLT_ROP) != 0 && ((lpBlt->bltFX.dwROP ^ SRCCOPY) & 0x00FF0000) != 0)) {
            goto Unsupported;
        }

        if (!bGetSurface(ppdev, lpSrc, &src)) {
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

        bSameSize = rclDst.right - rclDst.left == rclSrc.right - rclSrc.left &&
                    rclDst.bottom - rclDst.top == rclSrc.bottom - rclSrc.top;

        if (src.ulFormat == FMT_RGB32 && dst.ulFormat == FMT_RGB32) {
            if (!bSameSize) {
                vStretch(dst.pjBits, dst.lPitch, &rclDst, src.pjBits, src.lPitch, &rclSrc,
                         bKey, ulKey);
            } else if (bKey) {
                vCopyKey(dst.pjBits, dst.lPitch, &rclDst, src.pjBits, src.lPitch, &rclSrc, ulKey);
            } else {
                vCopy(dst.pjBits, dst.lPitch, &rclDst, src.pjBits, src.lPitch, &rclSrc, 4);
            }
        } else if (bKey) {
            goto Unsupported;           /* keys are only compared in RGB */
        } else if (FMT_IS_YUV(src.ulFormat) && dst.ulFormat == FMT_RGB32) {
            vInitYuvTables();
            vConvertYuv(dst.pjBits, dst.lPitch, &rclDst, &src, &rclSrc);
        } else if (src.ulFormat != dst.ulFormat || !bSameSize ||
                   !bCopyYuv(&dst, &rclDst, &src, &rclSrc)) {
            goto Unsupported;
        }
    }

    if (bIsPrimary(lpDst)) {
        vFlushRect(ppdev, &rclDst);
    }
    lpBlt->ddRVal = VIOGPU_DD_OK;
    return DDHAL_DRIVER_HANDLED;

Unsupported:
    LOG(("dd blt refused: flags %x rop %x source %p, formats %u to %u\n", dwFlags,
         lpBlt->bltFX.dwROP, lpSrc, lpSrc != NULL ? ulSurfaceFormat(lpSrc) : 0, dst.ulFormat));
    lpBlt->ddRVal = VIOGPU_DDERR_UNSUPPORTED;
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
    ULONG i;

    /*
     * Called twice: first for the counts with pvmList and pdwFourCC NULL,
     * then with room for the lists. The heap excludes surfaces DdBlt does
     * not handle; FourCC surfaces need the heap.
     */
    *pdwNumHeaps = bHeap ? 1 : 0;
    *pdwNumFourCC = bHeap ? NUM_FOURCC : 0;
    if (bHeap && pdwFourCC != NULL) {
        for (i = 0; i < NUM_FOURCC; i++) {
            pdwFourCC[i] = gadwFourCC[i];
        }
    }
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
                                  DDCAPS_COLORKEY | DDCAPS_BLTFOURCC;
        pHalInfo->ddCaps.dwNumFourCCCodes = NUM_FOURCC;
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
        pCallBacks->CreateSurface = DdCreateSurface;
        pCallBacks->dwFlags |= DDHAL_CB32_CANCREATESURFACE | DDHAL_CB32_CREATESURFACE;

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
