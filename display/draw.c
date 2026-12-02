/*
 * Drawing hooks and dirty-rectangle tracking. DESIGN.md sections 8 and 9.3.
 *
 * Every hook does the same three things: let the matching Eng routine draw
 * into the framebuffer, and if it succeeded and the destination was the
 * primary surface, merge the affected bounds into the dirty rectangle.
 */

#include "driver.h"

/* ---- Dirty rectangle and flush ------------------------------------------ */

/* The PDEV if pso is our primary surface, else NULL (screen is only a source). */
static PPDEV
ppdevPrimary(
    SURFOBJ *pso
    )
{
    /*
     * Identify the primary by its dhsurf, which is the PDEV itself; engine
     * bitmaps have none. iType is no use: after EngModifySurface the primary
     * reports STYPE_BITMAP, not STYPE_DEVICE.
     */
    if (pso == NULL || pso->dhpdev == NULL || pso->dhsurf != (DHSURF)pso->dhpdev) {
        return NULL;
    }
    return (PPDEV)pso->dhpdev;
}

/* Send the accumulated rectangle to the miniport. */
VOID
vFlush(
    PPDEV ppdev
    )
{
    VIOGPU_RECT rect;
    ULONG cjReturned;
    ULONG ulStatus;

    if (!ppdev->bDirty) {
        return;
    }

    rect.Left = ppdev->rclDirty.left;
    rect.Top = ppdev->rclDirty.top;
    rect.Right = ppdev->rclDirty.right;
    rect.Bottom = ppdev->rclDirty.bottom;
    ppdev->bDirty = FALSE;
    EngQueryPerformanceCounter(&ppdev->llLastFlush);

    ulStatus = EngDeviceIoControl(ppdev->hDriver, IOCTL_VIOGPU_FLUSH, &rect, sizeof(rect),
                                  NULL, 0, &cjReturned);
    if (ulStatus != 0) {
        LOG(("flush (%d,%d)-(%d,%d) status %u\n",
             rect.Left, rect.Top, rect.Right, rect.Bottom, ulStatus));
    }
}

/*
 * Merge a rectangle into the dirty state. prcl may be unordered (the stretch
 * calls) or NULL (meaning the whole screen); pco further limits it.
 */
static VOID
vDirty(
    PPDEV ppdev,
    const RECTL *prcl,
    CLIPOBJ *pco
    )
{
    RECTL rcl;
    LONGLONG llNow;

    if (prcl != NULL) {
        rcl.left = min(prcl->left, prcl->right);
        rcl.right = max(prcl->left, prcl->right);
        rcl.top = min(prcl->top, prcl->bottom);
        rcl.bottom = max(prcl->top, prcl->bottom);
    } else {
        rcl.left = 0;
        rcl.top = 0;
        rcl.right = ppdev->cxScreen;
        rcl.bottom = ppdev->cyScreen;
    }

    if (pco != NULL && pco->iDComplexity != DC_TRIVIAL) {
        rcl.left = max(rcl.left, pco->rclBounds.left);
        rcl.top = max(rcl.top, pco->rclBounds.top);
        rcl.right = min(rcl.right, pco->rclBounds.right);
        rcl.bottom = min(rcl.bottom, pco->rclBounds.bottom);
    }

    rcl.left = max(rcl.left, 0);
    rcl.top = max(rcl.top, 0);
    rcl.right = min(rcl.right, ppdev->cxScreen);
    rcl.bottom = min(rcl.bottom, ppdev->cyScreen);
    if (rcl.left >= rcl.right || rcl.top >= rcl.bottom) {
        return;
    }

    if (ppdev->bDirty) {
        ppdev->rclDirty.left = min(ppdev->rclDirty.left, rcl.left);
        ppdev->rclDirty.top = min(ppdev->rclDirty.top, rcl.top);
        ppdev->rclDirty.right = max(ppdev->rclDirty.right, rcl.right);
        ppdev->rclDirty.bottom = max(ppdev->rclDirty.bottom, rcl.bottom);
    } else {
        ppdev->rclDirty = rcl;
        ppdev->bDirty = TRUE;
    }

    /*
     * The first update after idle goes out now; a burst is left to accumulate
     * and DrvSynchronizeSurface sends whatever remains.
     */
    EngQueryPerformanceCounter(&llNow);
    if (llNow - ppdev->llLastFlush >= ppdev->llFlushInterval) {
        vFlush(ppdev);
    }
}

VOID
vDirtyAll(
    PPDEV ppdev
    )
{
    ppdev->rclDirty.left = 0;
    ppdev->rclDirty.top = 0;
    ppdev->rclDirty.right = ppdev->cxScreen;
    ppdev->rclDirty.bottom = ppdev->cyScreen;
    ppdev->bDirty = TRUE;
}

/* Bounds for calls that give none: the clip bounds, else the whole screen. */
static VOID
vDirtyClip(
    PPDEV ppdev,
    CLIPOBJ *pco
    )
{
    if (pco != NULL && pco->iDComplexity != DC_TRIVIAL) {
        vDirty(ppdev, &pco->rclBounds, NULL);
    } else {
        vDirty(ppdev, NULL, NULL);
    }
}

/* GDI's periodic and explicit sync points (GCAPS2_SYNCTIMER, GCAPS2_SYNCFLUSH). */
VOID
DrvSynchronizeSurface(
    SURFOBJ *pso,
    RECTL *prcl,
    FLONG fl
    )
{
    PPDEV ppdev = ppdevPrimary(pso);

    UNREFERENCED_PARAMETER(prcl);
    UNREFERENCED_PARAMETER(fl);

    if (ppdev != NULL) {
        vFlush(ppdev);
    }
}

/* ---- Hooks -------------------------------------------------------------- */

BOOL
DrvBitBlt(
    SURFOBJ *psoTrg,
    SURFOBJ *psoSrc,
    SURFOBJ *psoMask,
    CLIPOBJ *pco,
    XLATEOBJ *pxlo,
    RECTL *prclTrg,
    POINTL *pptlSrc,
    POINTL *pptlMask,
    BRUSHOBJ *pbo,
    POINTL *pptlBrush,
    ROP4 rop4
    )
{
    PPDEV ppdev = ppdevPrimary(psoTrg);
    BOOL b;

    b = EngBitBlt(psoTrg, psoSrc, psoMask, pco, pxlo, prclTrg, pptlSrc, pptlMask,
                  pbo, pptlBrush, rop4);
    if (b && ppdev != NULL) {
        vDirty(ppdev, prclTrg, pco);
    }
    return b;
}

BOOL
DrvCopyBits(
    SURFOBJ *psoDest,
    SURFOBJ *psoSrc,
    CLIPOBJ *pco,
    XLATEOBJ *pxlo,
    RECTL *prclDest,
    POINTL *pptlSrc
    )
{
    PPDEV ppdev = ppdevPrimary(psoDest);
    BOOL b;

    b = EngCopyBits(psoDest, psoSrc, pco, pxlo, prclDest, pptlSrc);
    if (b && ppdev != NULL) {
        vDirty(ppdev, prclDest, pco);
    }
    return b;
}

BOOL
DrvStretchBlt(
    SURFOBJ *psoDest,
    SURFOBJ *psoSrc,
    SURFOBJ *psoMask,
    CLIPOBJ *pco,
    XLATEOBJ *pxlo,
    COLORADJUSTMENT *pca,
    POINTL *pptlHTOrg,
    RECTL *prclDest,
    RECTL *prclSrc,
    POINTL *pptlMask,
    ULONG iMode
    )
{
    PPDEV ppdev = ppdevPrimary(psoDest);
    BOOL b;

    b = EngStretchBlt(psoDest, psoSrc, psoMask, pco, pxlo, pca, pptlHTOrg, prclDest,
                      prclSrc, pptlMask, iMode);
    if (b && ppdev != NULL) {
        vDirty(ppdev, prclDest, pco);
    }
    return b;
}

BOOL
DrvStretchBltROP(
    SURFOBJ *psoDest,
    SURFOBJ *psoSrc,
    SURFOBJ *psoMask,
    CLIPOBJ *pco,
    XLATEOBJ *pxlo,
    COLORADJUSTMENT *pca,
    POINTL *pptlHTOrg,
    RECTL *prclDest,
    RECTL *prclSrc,
    POINTL *pptlMask,
    ULONG iMode,
    BRUSHOBJ *pbo,
    DWORD rop4
    )
{
    PPDEV ppdev = ppdevPrimary(psoDest);
    BOOL b;

    b = EngStretchBltROP(psoDest, psoSrc, psoMask, pco, pxlo, pca, pptlHTOrg, prclDest,
                         prclSrc, pptlMask, iMode, pbo, rop4);
    if (b && ppdev != NULL) {
        vDirty(ppdev, prclDest, pco);
    }
    return b;
}

BOOL
DrvPlgBlt(
    SURFOBJ *psoTrg,
    SURFOBJ *psoSrc,
    SURFOBJ *psoMsk,
    CLIPOBJ *pco,
    XLATEOBJ *pxlo,
    COLORADJUSTMENT *pca,
    POINTL *pptlBrushOrg,
    POINTFIX *pptfx,
    RECTL *prcl,
    POINTL *pptl,
    ULONG iMode
    )
{
    PPDEV ppdev = ppdevPrimary(psoTrg);
    BOOL b;

    b = EngPlgBlt(psoTrg, psoSrc, psoMsk, pco, pxlo, pca, pptlBrushOrg, pptfx, prcl,
                  pptl, iMode);
    if (b && ppdev != NULL) {
        vDirtyClip(ppdev, pco);
    }
    return b;
}

BOOL
DrvTextOut(
    SURFOBJ *pso,
    STROBJ *pstro,
    FONTOBJ *pfo,
    CLIPOBJ *pco,
    RECTL *prclExtra,
    RECTL *prclOpaque,
    BRUSHOBJ *pboFore,
    BRUSHOBJ *pboOpaque,
    POINTL *pptlOrg,
    MIX mix
    )
{
    PPDEV ppdev = ppdevPrimary(pso);
    BOOL b;

    b = EngTextOut(pso, pstro, pfo, pco, prclExtra, prclOpaque, pboFore, pboOpaque,
                   pptlOrg, mix);
    if (b && ppdev != NULL) {
        vDirty(ppdev, &pstro->rclBkGround, pco);
        if (prclOpaque != NULL) {
            vDirty(ppdev, prclOpaque, pco);
        }
        /* prclExtra is an array terminated by an all-zero rectangle. */
        for (; prclExtra != NULL &&
               (prclExtra->left | prclExtra->top | prclExtra->right | prclExtra->bottom) != 0;
             prclExtra++) {
            vDirty(ppdev, prclExtra, pco);
        }
    }
    return b;
}

BOOL
DrvPaint(
    SURFOBJ *pso,
    CLIPOBJ *pco,
    BRUSHOBJ *pbo,
    POINTL *pptlBrushOrg,
    MIX mix
    )
{
    PPDEV ppdev = ppdevPrimary(pso);
    BOOL b;

    b = EngPaint(pso, pco, pbo, pptlBrushOrg, mix);
    if (b && ppdev != NULL) {
        vDirtyClip(ppdev, pco);
    }
    return b;
}

BOOL
DrvLineTo(
    SURFOBJ *pso,
    CLIPOBJ *pco,
    BRUSHOBJ *pbo,
    LONG x1,
    LONG y1,
    LONG x2,
    LONG y2,
    RECTL *prclBounds,
    MIX mix
    )
{
    PPDEV ppdev = ppdevPrimary(pso);
    BOOL b;

    b = EngLineTo(pso, pco, pbo, x1, y1, x2, y2, prclBounds, mix);
    if (b && ppdev != NULL) {
        vDirty(ppdev, prclBounds, pco);
    }
    return b;
}

BOOL
DrvStrokePath(
    SURFOBJ *pso,
    PATHOBJ *ppo,
    CLIPOBJ *pco,
    XFORMOBJ *pxo,
    BRUSHOBJ *pbo,
    POINTL *pptlBrushOrg,
    LINEATTRS *plineattrs,
    MIX mix
    )
{
    PPDEV ppdev = ppdevPrimary(pso);
    BOOL b;

    b = EngStrokePath(pso, ppo, pco, pxo, pbo, pptlBrushOrg, plineattrs, mix);
    if (b && ppdev != NULL) {
        vDirtyClip(ppdev, pco);
    }
    return b;
}

BOOL
DrvFillPath(
    SURFOBJ *pso,
    PATHOBJ *ppo,
    CLIPOBJ *pco,
    BRUSHOBJ *pbo,
    POINTL *pptlBrushOrg,
    MIX mix,
    FLONG flOptions
    )
{
    PPDEV ppdev = ppdevPrimary(pso);
    BOOL b;

    b = EngFillPath(pso, ppo, pco, pbo, pptlBrushOrg, mix, flOptions);
    if (b && ppdev != NULL) {
        vDirtyClip(ppdev, pco);
    }
    return b;
}

BOOL
DrvStrokeAndFillPath(
    SURFOBJ *pso,
    PATHOBJ *ppo,
    CLIPOBJ *pco,
    XFORMOBJ *pxo,
    BRUSHOBJ *pboStroke,
    LINEATTRS *plineattrs,
    BRUSHOBJ *pboFill,
    POINTL *pptlBrushOrg,
    MIX mixFill,
    FLONG flOptions
    )
{
    PPDEV ppdev = ppdevPrimary(pso);
    BOOL b;

    b = EngStrokeAndFillPath(pso, ppo, pco, pxo, pboStroke, plineattrs, pboFill,
                             pptlBrushOrg, mixFill, flOptions);
    if (b && ppdev != NULL) {
        vDirtyClip(ppdev, pco);
    }
    return b;
}

BOOL
DrvAlphaBlend(
    SURFOBJ *psoDest,
    SURFOBJ *psoSrc,
    CLIPOBJ *pco,
    XLATEOBJ *pxlo,
    RECTL *prclDest,
    RECTL *prclSrc,
    BLENDOBJ *pBlendObj
    )
{
    PPDEV ppdev = ppdevPrimary(psoDest);
    BOOL b;

    b = EngAlphaBlend(psoDest, psoSrc, pco, pxlo, prclDest, prclSrc, pBlendObj);
    if (b && ppdev != NULL) {
        vDirty(ppdev, prclDest, pco);
    }
    return b;
}

BOOL
DrvTransparentBlt(
    SURFOBJ *psoDst,
    SURFOBJ *psoSrc,
    CLIPOBJ *pco,
    XLATEOBJ *pxlo,
    RECTL *prclDst,
    RECTL *prclSrc,
    ULONG iTransColor,
    ULONG ulReserved
    )
{
    PPDEV ppdev = ppdevPrimary(psoDst);
    BOOL b;

    b = EngTransparentBlt(psoDst, psoSrc, pco, pxlo, prclDst, prclSrc, iTransColor, ulReserved);
    if (b && ppdev != NULL) {
        vDirty(ppdev, prclDst, pco);
    }
    return b;
}

BOOL
DrvGradientFill(
    SURFOBJ *psoDest,
    CLIPOBJ *pco,
    XLATEOBJ *pxlo,
    TRIVERTEX *pVertex,
    ULONG nVertex,
    PVOID pMesh,
    ULONG nMesh,
    RECTL *prclExtents,
    POINTL *pptlDitherOrg,
    ULONG ulMode
    )
{
    PPDEV ppdev = ppdevPrimary(psoDest);
    BOOL b;

    b = EngGradientFill(psoDest, pco, pxlo, pVertex, nVertex, pMesh, nMesh, prclExtents,
                        pptlDitherOrg, ulMode);
    if (b && ppdev != NULL) {
        vDirty(ppdev, prclExtents, pco);
    }
    return b;
}
