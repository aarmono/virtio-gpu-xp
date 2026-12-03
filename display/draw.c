/*
 * Drawing hooks and dirty-rectangle tracking. DESIGN.md sections 8 and 9.3.
 *
 * Every hook does the same three things: let the matching Eng routine draw
 * into the framebuffer, and if it succeeded and the destination was the
 * primary surface, send the affected bounds to the miniport.
 *
 * There is no throttling here. The miniport keeps at most one flush in flight
 * and merges requests that arrive meanwhile, so the host round trip sets the
 * rate and nothing waits on a timer. (GDI's sync timer measured about 75 ms
 * in the XP SP3 test guest, too coarse to carry leftover rectangles.) While
 * the miniport is busy anyway, a rectangle goes into a shared slot it will
 * collect, which saves the IOCTL (DESIGN.md section 8).
 *
 * Every flush passes through vFlush, which is where an overlay is composited
 * (DESIGN.md 12.6).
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

/* Merge-able waste in pixels, as the miniport's pending list (VIOGPU_MERGE_SLACK). */
#define SHARED_MERGE_SLACK 4096

/*
 * Leave the rectangle in one of the miniport's shared slots instead of
 * sending an IOCTL (DESIGN.md section 8). Works only while the miniport has
 * them armed, which it does while a batch is in flight or the hold-off is
 * running; FALSE means the caller has to send the IOCTL. The rectangle goes
 * into the armed slot whose union with it wastes the fewest pixels, or an
 * empty one if that waste is large. Called under GDI's device lock, so this
 * is the only writer on this side; the miniport's DPC may change any slot at
 * any moment, which the compare-exchange catches.
 */
static BOOL
bFlushShared(
    PPDEV ppdev,
    const VIOGPU_RECT *prect
    )
{
    VIOGPU_FLUSH_SHARED *pShared = ppdev->pShared;
    LONG area = (prect->Right - prect->Left) * (prect->Bottom - prect->Top);
    ULONG cTries;

    if (pShared == NULL || prect->Right > VIOGPU_SLOT_COORD_MAX || prect->Bottom > VIOGPU_SLOT_COORD_MAX) {
        return FALSE;
    }

    for (cTries = 0; cTries < 8; cTries++) {
        LONGLONG allSlots[VIOGPU_SHARED_SLOTS];
        ULONG iBest = VIOGPU_SHARED_SLOTS;
        ULONG iEmpty = VIOGPU_SHARED_SLOTS;
        LONG lBestWaste = 0;
        ULONGLONG ullNew;
        ULONG i;

        for (i = 0; i < VIOGPU_SHARED_SLOTS; i++) {
            ULONGLONG s;
            LONG left;
            LONG top;
            LONG right;
            LONG bottom;
            LONG waste;

            /* An atomic read: it only writes when the slot is 0, and then writes 0. */
            allSlots[i] = _InterlockedCompareExchange64(&pShared->Slot[i], 0, 0);
            s = (ULONGLONG)allSlots[i];
            if (!(s & VIOGPU_SLOT_ARMED)) {
                continue;
            }
            if ((s & VIOGPU_SLOT_RECT_MASK) == 0) {
                if (iEmpty == VIOGPU_SHARED_SLOTS) {
                    iEmpty = i;
                }
                continue;
            }
            left = min(prect->Left, VIOGPU_SLOT_LEFT(s));
            top = min(prect->Top, VIOGPU_SLOT_TOP(s));
            right = max(prect->Right, VIOGPU_SLOT_RIGHT(s));
            bottom = max(prect->Bottom, VIOGPU_SLOT_BOTTOM(s));
            waste = (right - left) * (bottom - top) - area -
                    (VIOGPU_SLOT_RIGHT(s) - VIOGPU_SLOT_LEFT(s)) *
                    (VIOGPU_SLOT_BOTTOM(s) - VIOGPU_SLOT_TOP(s));
            if (iBest == VIOGPU_SHARED_SLOTS || waste < lBestWaste) {
                iBest = i;
                lBestWaste = waste;
            }
        }

        if (iBest == VIOGPU_SHARED_SLOTS ||
            (lBestWaste > SHARED_MERGE_SLACK && iEmpty != VIOGPU_SHARED_SLOTS)) {
            if (iEmpty == VIOGPU_SHARED_SLOTS) {
                return FALSE;   /* nothing armed */
            }
            iBest = iEmpty;
            ullNew = VIOGPU_SLOT_ARMED |
                     VIOGPU_SLOT_PACK(prect->Left, prect->Top, prect->Right, prect->Bottom);
        } else {
            ULONGLONG s = (ULONGLONG)allSlots[iBest];

            ullNew = VIOGPU_SLOT_ARMED |
                     VIOGPU_SLOT_PACK(min(prect->Left, VIOGPU_SLOT_LEFT(s)),
                                      min(prect->Top, VIOGPU_SLOT_TOP(s)),
                                      max(prect->Right, VIOGPU_SLOT_RIGHT(s)),
                                      max(prect->Bottom, VIOGPU_SLOT_BOTTOM(s)));
        }

        if (_InterlockedCompareExchange64(&pShared->Slot[iBest], (LONGLONG)ullNew, allSlots[iBest]) ==
            allSlots[iBest]) {
            pShared->Requests++;    /* only this side writes it */
            return TRUE;
        }
        /* The miniport collected or disarmed meanwhile: look again. */
    }
    return FALSE;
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

    /* With an overlay shown the host reads the composite region: bring it up to date first. */
    if (ppdev->bOverlay) {
        vOverlayComposite(ppdev, &ppdev->rclDirty);
    }

    if (bFlushShared(ppdev, &rect)) {
        return;
    }
    ulStatus = EngDeviceIoControl(ppdev->hDriver, IOCTL_VIOGPU_FLUSH, &rect, sizeof(rect),
                                  NULL, 0, &cjReturned);
    if (ulStatus != 0) {
        LOG(("flush (%d,%d)-(%d,%d) status %u\n",
             rect.Left, rect.Top, rect.Right, rect.Bottom, ulStatus));
    }
}

/*
 * Merge a rectangle into the dirty state without sending it. prcl may be
 * unordered (the stretch calls) or NULL (meaning the whole screen); pco
 * further limits it.
 */
static VOID
vAccumulate(
    PPDEV ppdev,
    const RECTL *prcl,
    CLIPOBJ *pco
    )
{
    RECTL rcl;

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
}

/* Report one rectangle and send it. */
static VOID
vDirty(
    PPDEV ppdev,
    const RECTL *prcl,
    CLIPOBJ *pco
    )
{
    vAccumulate(ppdev, prcl, pco);
    vFlush(ppdev);
}

/* Send one rectangle that was written outside the drawing hooks. */
VOID
vFlushRect(
    PPDEV ppdev,
    const RECTL *prcl
    )
{
    vAccumulate(ppdev, prcl, NULL);
    vFlush(ppdev);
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

/*
 * Bounds for the path calls: the path's own bounds, grown by cGrow pixels for
 * the pen. A geometric (wide) pen is sized in world units and its joins can
 * reach well past the path, so plineattrs with LA_GEOMETRIC falls back to the
 * clip bounds; so does a path with no bounds.
 */
static VOID
vDirtyPath(
    PPDEV ppdev,
    PATHOBJ *ppo,
    CLIPOBJ *pco,
    LINEATTRS *plineattrs
    )
{
    RECTFX rcfx;
    RECTL rcl;
    LONG cGrow = 0;

    if (plineattrs != NULL) {
        if (plineattrs->fl & LA_GEOMETRIC) {
            vDirtyClip(ppdev, pco);
            return;
        }
        /* Cosmetic: one pixel wide, and the last pixel of a line is drawn. */
        cGrow = 2;
    }

    PATHOBJ_vGetBounds(ppo, &rcfx);
    if (rcfx.xLeft > rcfx.xRight || rcfx.yTop > rcfx.yBottom ||
        (rcfx.xLeft | rcfx.yTop | rcfx.xRight | rcfx.yBottom) == 0) {
        vDirtyClip(ppdev, pco);
        return;
    }

    /* 28.4 fixed point: round the near edges down and the far edges up. */
    rcl.left = (rcfx.xLeft >> 4) - cGrow;
    rcl.top = (rcfx.yTop >> 4) - cGrow;
    rcl.right = ((rcfx.xRight + 15) >> 4) + 1 + cGrow;
    rcl.bottom = ((rcfx.yBottom + 15) >> 4) + 1 + cGrow;
    vDirty(ppdev, &rcl, pco);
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
        vAccumulate(ppdev, &pstro->rclBkGround, pco);
        if (prclOpaque != NULL) {
            vAccumulate(ppdev, prclOpaque, pco);
        }
        /* prclExtra is an array terminated by an all-zero rectangle. */
        for (; prclExtra != NULL &&
               (prclExtra->left | prclExtra->top | prclExtra->right | prclExtra->bottom) != 0;
             prclExtra++) {
            vAccumulate(ppdev, prclExtra, pco);
        }
        vFlush(ppdev);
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
        vDirtyPath(ppdev, ppo, pco, plineattrs);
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
        vDirtyPath(ppdev, ppo, pco, NULL);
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
        vDirtyPath(ppdev, ppo, pco, plineattrs);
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
