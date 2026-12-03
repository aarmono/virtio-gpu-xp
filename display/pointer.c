/*
 * Hardware pointer. DESIGN.md section 9.4.
 *
 * A shape is converted into the miniport's 64x64 B,G,R,A buffer and announced
 * with IOCTL_VIOGPU_SET_CURSOR. Shapes that cannot be expressed that way are
 * declined, and GDI then draws a software cursor through the drawing hooks.
 */

#include "driver.h"

#define OPAQUE_BLACK    0xFF000000
#define OPAQUE_WHITE    0xFFFFFFFF
#define CLEAR_PIXEL     0x00000000

static ULONG *
pulCursorRow(
    PPDEV ppdev,
    LONG y
    )
{
    return (ULONG *)(ppdev->pjCursor + y * VIOGPU_CURSOR_SIZE * 4);
}

/* Bit x of a 1bpp scan line, most significant bit first. */
static BOOL
bMaskBit(
    const BYTE *pjRow,
    LONG x
    )
{
    return (pjRow[x >> 3] & (0x80 >> (x & 7))) != 0;
}

static const BYTE *
pjScan(
    SURFOBJ *pso,
    LONG y
    )
{
    return (const BYTE *)pso->pvScan0 + y * pso->lDelta;
}

/* Hide the hardware cursor, or move it. */
static VOID
vSendMove(
    PPDEV ppdev,
    LONG x,
    LONG y,
    BOOL bVisible
    )
{
    VIOGPU_CURSOR_POS pos;
    ULONG cjReturned;

    pos.X = x;
    pos.Y = y;
    pos.Visible = bVisible;
    EngDeviceIoControl(ppdev->hDriver, IOCTL_VIOGPU_MOVE_CURSOR, &pos, sizeof(pos),
                       NULL, 0, &cjReturned);
}

/* The cursor queue's command is complete once the used index passes it. Gate BUSY. */
static VOID
vReclaimCursor(
    VIOGPU_CURSOR_SHARED *pc
    )
{
    if (pc->InFlight && *pc->UsedIdx != pc->LastUsed) {
        pc->LastUsed = *pc->UsedIdx;
        pc->InFlight = 0;
    }
}

/*
 * Send a move without the IOCTL (DESIGN.md 5.5): if the miniport has the
 * gate open, take the cursor queue and put a MOVE_CURSOR on it, or, if the
 * last command is still in flight, leave the position for the miniport,
 * which then gets an interrupt. Returns FALSE if the IOCTL must do it.
 */
static BOOL
bSharedMove(
    PPDEV ppdev,
    LONG x,
    LONG y
    )
{
    VIOGPU_CURSOR_SHARED *pc;
    LONGLONG llOld;
    LONGLONG llNew;
    LONGLONG llSeen;
    LONGLONG llFence = 0;
    BOOL bLeave = FALSE;
    USHORT usIdx;
    ULONG i;

    if (ppdev->pShared == NULL || x < 0 || y < 0 || x > VIOGPU_GATE_POS_MAX || y > VIOGPU_GATE_POS_MAX) {
        return FALSE;
    }
    pc = &ppdev->pShared->Cursor;

    /* Take the queue: OPEN and not BUSY, else the IOCTL. */
    llOld = _InterlockedCompareExchange64(&pc->Gate, 0, 0);
    for (;;) {
        if ((llOld & (LONGLONG)(VIOGPU_GATE_OPEN | VIOGPU_GATE_BUSY)) != (LONGLONG)VIOGPU_GATE_OPEN) {
            return FALSE;
        }
        llNew = (llOld & ~(LONGLONG)VIOGPU_GATE_POS_MASK) | (LONGLONG)VIOGPU_GATE_BUSY |
                (LONGLONG)VIOGPU_GATE_PACK(x, y);
        llSeen = _InterlockedCompareExchange64(&pc->Gate, llNew, llOld);
        if (llSeen == llOld) {
            break;
        }
        llOld = llSeen;
    }

    vReclaimCursor(pc);
    if (pc->InFlight) {
        /* Ask for an interrupt, then look again (the locked op orders the two). */
        *pc->AvailFlags = 0;
        _InterlockedCompareExchange64(&llFence, 0, 0);
        vReclaimCursor(pc);
        if (pc->InFlight) {
            bLeave = TRUE;
        }
    }

    if (!bLeave) {
        *pc->AvailFlags = VIOGPU_RING_NO_INTERRUPT;
        /* Descriptor 0 points at the command buffer; the miniport set it up. */
        for (i = 0; i < VIOGPU_MOVE_WORDS; i++) {
            pc->Command[i] = pc->Move[i];
        }
        pc->Command[VIOGPU_MOVE_X] = (ULONG)(x - (LONG)pc->Move[VIOGPU_MOVE_HOT_X]);
        pc->Command[VIOGPU_MOVE_Y] = (ULONG)(y - (LONG)pc->Move[VIOGPU_MOVE_HOT_Y]);
        usIdx = *pc->AvailIdx;
        pc->AvailRing[usIdx % pc->QueueSize] = 0;
        *pc->AvailIdx = (USHORT)(usIdx + 1);
        *pc->Notify = pc->QueueIndex;
        pc->InFlight = 1;
        pc->Moves++;
    } else {
        pc->Left++;
    }

    /*
     * Give the queue back. A move left behind is PENDING for the miniport's
     * DPC, unless the miniport already came by (WANT): then the IOCTL below
     * hands it the position directly. A move sent supersedes one left before.
     */
    llOld = llNew;
    for (;;) {
        llNew = llOld & ~(LONGLONG)(VIOGPU_GATE_BUSY | VIOGPU_GATE_WANT);
        if (!bLeave) {
            llNew &= ~(LONGLONG)VIOGPU_GATE_PENDING;
        } else if (!(llOld & (LONGLONG)VIOGPU_GATE_WANT)) {
            llNew |= (LONGLONG)VIOGPU_GATE_PENDING;
        }
        llSeen = _InterlockedCompareExchange64(&pc->Gate, llNew, llOld);
        if (llSeen == llOld) {
            break;
        }
        llOld = llSeen;
    }
    if (llOld & (LONGLONG)VIOGPU_GATE_WANT) {
        vSendMove(ppdev, x, y, TRUE);
    }
    return TRUE;
}

/*
 * Monochrome pointer: psoMask holds the AND rows followed by the XOR rows.
 *   AND 0, XOR 0: black      AND 0, XOR 1: white
 *   AND 1, XOR 0: transparent AND 1, XOR 1: invert the screen
 *
 * Inversion has no B,G,R,A equivalent. It is approximated: an inverting pixel
 * becomes black, and the transparent pixels around it become white, so the
 * shape (the text I-beam, mostly) shows on any background. The outline needs
 * a pixel of room on every side, so such a shape is drawn one pixel down and
 * to the right; *pcShift tells the caller to move the hot spot to match.
 */
static BOOL
bConvertMono(
    PPDEV ppdev,
    SURFOBJ *psoMask,
    LONG *pcShift
    )
{
    LONG cx = psoMask->sizlBitmap.cx;
    LONG cy = psoMask->sizlBitmap.cy / 2;
    LONG cShift = 0;
    LONG x;
    LONG y;
    LONG dx;
    LONG dy;

    *pcShift = 0;
    if (psoMask->iBitmapFormat != BMF_1BPP || psoMask->pvScan0 == NULL ||
        cx > VIOGPU_CURSOR_SIZE || cy > VIOGPU_CURSOR_SIZE) {
        return FALSE;
    }

    for (y = 0; y < cy && cShift == 0; y++) {
        const BYTE *pjAnd = pjScan(psoMask, y);
        const BYTE *pjXor = pjScan(psoMask, y + cy);

        for (x = 0; x < cx; x++) {
            if (bMaskBit(pjAnd, x) && bMaskBit(pjXor, x)) {
                cShift = 1;
                break;
            }
        }
    }
    if (cShift != 0 && (cx + 2 > VIOGPU_CURSOR_SIZE || cy + 2 > VIOGPU_CURSOR_SIZE)) {
        return FALSE;
    }

    memset(ppdev->pjCursor, 0, VIOGPU_CURSOR_SIZE * VIOGPU_CURSOR_SIZE * 4);
    for (y = 0; y < cy; y++) {
        const BYTE *pjAnd = pjScan(psoMask, y);
        const BYTE *pjXor = pjScan(psoMask, y + cy);
        ULONG *pulDst = pulCursorRow(ppdev, y + cShift) + cShift;

        for (x = 0; x < cx; x++) {
            if (!bMaskBit(pjAnd, x)) {
                pulDst[x] = bMaskBit(pjXor, x) ? OPAQUE_WHITE : OPAQUE_BLACK;
            } else if (bMaskBit(pjXor, x)) {
                pulDst[x] = OPAQUE_BLACK;
            }
        }
    }

    if (cShift != 0) {
        /* White outline: every still-transparent neighbour of an inverting pixel. */
        for (y = 0; y < cy; y++) {
            const BYTE *pjAnd = pjScan(psoMask, y);
            const BYTE *pjXor = pjScan(psoMask, y + cy);

            for (x = 0; x < cx; x++) {
                if (!bMaskBit(pjAnd, x) || !bMaskBit(pjXor, x)) {
                    continue;
                }
                for (dy = -1; dy <= 1; dy++) {
                    ULONG *pulDst = pulCursorRow(ppdev, y + cShift + dy) + x + cShift;

                    for (dx = -1; dx <= 1; dx++) {
                        if (pulDst[dx] == CLEAR_PIXEL) {
                            pulDst[dx] = OPAQUE_WHITE;
                        }
                    }
                }
            }
        }
    }

    *pcShift = cShift;
    return TRUE;
}

/* One source pixel in the surface's own format; FALSE for formats not handled. */
static BOOL
bReadPixel(
    SURFOBJ *pso,
    const BYTE *pjRow,
    LONG x,
    ULONG *pulPixel
    )
{
    switch (pso->iBitmapFormat) {
    case BMF_1BPP:
        *pulPixel = bMaskBit(pjRow, x) ? 1 : 0;
        return TRUE;
    case BMF_4BPP:
        *pulPixel = (x & 1) ? (pjRow[x >> 1] & 0x0F) : (pjRow[x >> 1] >> 4);
        return TRUE;
    case BMF_8BPP:
        *pulPixel = pjRow[x];
        return TRUE;
    case BMF_16BPP:
        *pulPixel = *(const USHORT UNALIGNED *)(pjRow + x * 2);
        return TRUE;
    case BMF_24BPP:
        *pulPixel = pjRow[x * 3] | (pjRow[x * 3 + 1] << 8) | (pjRow[x * 3 + 2] << 16);
        return TRUE;
    case BMF_32BPP:
        *pulPixel = *(const ULONG UNALIGNED *)(pjRow + x * 4);
        return TRUE;
    default:
        return FALSE;
    }
}

/*
 * GDI's alpha pointers are premultiplied: each colour channel has already
 * been scaled by the pixel's alpha. QEMU hands cursor pixels unchanged to its
 * display front ends (SDL, GTK), which take straight alpha, so undo the
 * scaling. Without this, partly transparent coloured pixels come out darker
 * than they should; black shadows look the same either way.
 */
static ULONG
ulStraightAlpha(
    ULONG ulPixel
    )
{
    ULONG ulAlpha = ulPixel >> 24;
    ULONG ulResult;
    ULONG ulChannel;
    INT iShift;

    if (ulAlpha == 0) {
        return CLEAR_PIXEL;
    }
    if (ulAlpha == 255) {
        return ulPixel;
    }

    ulResult = ulAlpha << 24;
    for (iShift = 0; iShift <= 16; iShift += 8) {
        ulChannel = (((ulPixel >> iShift) & 0xFF) * 255 + ulAlpha / 2) / ulAlpha;
        if (ulChannel > 255) {
            ulChannel = 255;
        }
        ulResult |= ulChannel << iShift;
    }
    return ulResult;
}

/*
 * Colour pointer. With bAlpha the source is 32bpp BGRA with premultiplied
 * per-pixel alpha, converted to straight alpha. Otherwise each pixel is
 * translated to the screen format and made opaque, or transparent where the
 * AND mask bit is set.
 */
static BOOL
bConvertColor(
    PPDEV ppdev,
    SURFOBJ *psoMask,
    SURFOBJ *psoColor,
    XLATEOBJ *pxlo,
    BOOL bAlpha
    )
{
    LONG cx = psoColor->sizlBitmap.cx;
    LONG cy = psoColor->sizlBitmap.cy;
    BOOL bTranslate = pxlo != NULL && (pxlo->flXlate & XO_TRIVIAL) == 0;
    ULONG ulPixel;
    LONG x;
    LONG y;

    if (psoColor->pvScan0 == NULL || cx > VIOGPU_CURSOR_SIZE || cy > VIOGPU_CURSOR_SIZE) {
        return FALSE;
    }
    if (bAlpha && psoColor->iBitmapFormat != BMF_32BPP) {
        return FALSE;
    }
    if (!bAlpha) {
        if (!bReadPixel(psoColor, pjScan(psoColor, 0), 0, &ulPixel)) {
            return FALSE;
        }
        /* The AND mask, when present, sits in the top half of psoMask. */
        if (psoMask != NULL &&
            (psoMask->iBitmapFormat != BMF_1BPP || psoMask->pvScan0 == NULL ||
             psoMask->sizlBitmap.cx < cx || psoMask->sizlBitmap.cy < cy)) {
            return FALSE;
        }
    }

    memset(ppdev->pjCursor, 0, VIOGPU_CURSOR_SIZE * VIOGPU_CURSOR_SIZE * 4);
    for (y = 0; y < cy; y++) {
        const BYTE *pjSrc = pjScan(psoColor, y);
        ULONG *pulDst = pulCursorRow(ppdev, y);

        if (bAlpha) {
            for (x = 0; x < cx; x++) {
                pulDst[x] = ulStraightAlpha(((const ULONG *)pjSrc)[x]);
            }
            continue;
        }

        for (x = 0; x < cx; x++) {
            if (psoMask != NULL && bMaskBit(pjScan(psoMask, y), x)) {
                pulDst[x] = CLEAR_PIXEL;
                continue;
            }
            bReadPixel(psoColor, pjSrc, x, &ulPixel);
            if (bTranslate) {
                ulPixel = XLATEOBJ_iXlate(pxlo, ulPixel);
            }
            pulDst[x] = ulPixel | OPAQUE_BLACK;
        }
    }
    return TRUE;
}

#if DBG
/* Draw the first two accepted shapes, and the first outlined one, in the debug log. */
static VOID
vLogShape(
    PPDEV ppdev,
    LONG xHot,
    LONG yHot,
    FLONG fl,
    BOOL bOutlined
    )
{
    static ULONG cLogged;
    static BOOL bOutlineLogged;
    char sz[VIOGPU_CURSOR_SIZE + 1];
    LONG x;
    LONG y;

    if (cLogged >= 2 && (!bOutlined || bOutlineLogged)) {
        return;
    }
    cLogged++;
    if (bOutlined) {
        bOutlineLogged = TRUE;
    }

    LOG(("pointer shape %u: hot (%d,%d) fl %x\n", cLogged, xHot, yHot, fl));
    for (y = 0; y < 32; y++) {
        const ULONG *pulRow = pulCursorRow(ppdev, y);

        for (x = 0; x < 32; x++) {
            ULONG ul = pulRow[x];
            ULONG ulAlpha = ul >> 24;
            ULONG ulLight = (ul & 0xFF) + ((ul >> 8) & 0xFF) + ((ul >> 16) & 0xFF);

            sz[x] = ulAlpha == 0 ? '.' : ulAlpha < 255 ? '+' : ulLight > 384 ? 'O' : '#';
        }
        sz[32] = '\0';
        LOG(("%s\n", sz));
    }
}
#endif

ULONG
DrvSetPointerShape(
    SURFOBJ *pso,
    SURFOBJ *psoMask,
    SURFOBJ *psoColor,
    XLATEOBJ *pxlo,
    LONG xHot,
    LONG yHot,
    LONG x,
    LONG y,
    RECTL *prcl,
    FLONG fl
    )
{
    PPDEV ppdev = (PPDEV)pso->dhpdev;
    VIOGPU_CURSOR_SHAPE shape;
    ULONG cjReturned;
    BOOL bConverted;
    LONG cShift = 0;

    UNREFERENCED_PARAMETER(prcl);

    if (ppdev->pjCursor == NULL) {
        return SPS_DECLINE;
    }

    if (psoColor != NULL) {
        bConverted = bConvertColor(ppdev, psoMask, psoColor, pxlo, (fl & SPS_ALPHA) != 0);
    } else if (psoMask != NULL) {
        bConverted = bConvertMono(ppdev, psoMask, &cShift);
    } else {
        /* No shape at all: the pointer is switched off. */
        vSendMove(ppdev, 0, 0, FALSE);
        ppdev->bHwCursor = TRUE;
        return SPS_ACCEPT_NOEXCLUDE;
    }

    if (!bConverted) {
        /* GDI takes over with a software cursor; ours must not show as well. */
        vSendMove(ppdev, 0, 0, FALSE);
        ppdev->bHwCursor = FALSE;
        return SPS_DECLINE;
    }

#if DBG
    vLogShape(ppdev, xHot + cShift, yHot + cShift, fl, cShift != 0);
#endif

    shape.Pos.X = x;
    shape.Pos.Y = y;
    shape.Pos.Visible = (x != -1);
    shape.HotX = xHot + cShift;
    shape.HotY = yHot + cShift;
    if (EngDeviceIoControl(ppdev->hDriver, IOCTL_VIOGPU_SET_CURSOR, &shape, sizeof(shape),
                           NULL, 0, &cjReturned) != 0) {
        ppdev->bHwCursor = FALSE;
        return SPS_DECLINE;
    }

    ppdev->bHwCursor = TRUE;
    return SPS_ACCEPT_NOEXCLUDE;
}

VOID
DrvMovePointer(
    SURFOBJ *pso,
    LONG x,
    LONG y,
    RECTL *prcl
    )
{
    PPDEV ppdev = (PPDEV)pso->dhpdev;

    UNREFERENCED_PARAMETER(prcl);

    /* While a shape is declined the pointer is GDI's, not ours. */
    if (!ppdev->bHwCursor) {
        return;
    }

    /* x == -1 means hide, which the miniport does. */
    if (x != -1 && bSharedMove(ppdev, x, y)) {
        return;
    }
    vSendMove(ppdev, x, y, x != -1);
}
